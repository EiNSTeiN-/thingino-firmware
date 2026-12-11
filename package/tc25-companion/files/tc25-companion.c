#define _DEFAULT_SOURCE

#include <arpa/inet.h>
#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#define UART "/dev/ttyS1"
#define COMPANION_LOCK "/run/lock/tc25-companion.lock"
#define READY_DATA_SIZE 6
#define READY_REPLY_MIN (READY_DATA_SIZE + 4)
#define READY_REPLY_COMMAND 0x9d
#define READY_TIMEOUT_MS (501 * 50)
#define INDICATOR_READY_THRESHOLD 5
#define INDICATOR_TICK_NS 100000000L /* The stock indicator worker sleeps for 100 ms. */
#define INDICATOR_PB7 "/sys/class/gpio/gpio39/value"
#define INDICATOR_PB30 "/sys/class/gpio/gpio62/value"
#define PIR_STARTUP_WAIT_MS 675 /* Stock sent its first PIR request about 0.67 s after READY. */
#define STOCK_PIR_MODE 3U
#define PIR_STATUS_COMMAND 0x95
#define PIR_POWER_MASK 3
#define PIR_POWER_ENABLED 1
#define POWER_REPORT_COMMAND 0x91
#define STANDBY_NOTICE_COMMAND 0x97
#define LOW_POWER_OFF_NOTICE_COMMAND 0xde
/* The stock receiver pauses for 500 ms between dispatches. A full frame
 * occupies less than 300 ms on the 9600-baud 8E1 link. */
#define UART_FRAME_TIMEOUT_MS 500
/* Give the monitor's short serial read/write a chance to finish. */
#define UART_LOCK_RETRY_US 20000
#define WIFI_POWER_OFF_SECONDS 2
#define MODEM_STATUS_TIMEOUT_MS 2000
#define MODEM_STATUS_REPLY_SIZE 0x4a

struct uart_reply {
	uint8_t bytes[UINT8_MAX];
	size_t received;
};

struct startup_indicator {
	pthread_t worker;
	atomic_int ready_value;
	int running;
	int pb7;
	int pb30;
};

static void *blink_startup_indicator(void *argument)
{
	struct startup_indicator *indicator = argument;
	char level;
	if (pread(indicator->pb30, &level, 1, 0) != 1 || (level != '0' && level != '1')) {
		fputs("Cannot read companion indicator PB30\n", stderr);
		return NULL;
	}

	for (;;) {
		int ready = atomic_load(&indicator->ready_value);
		if (ready < 0)
			return NULL;
		if (ready < INDICATOR_READY_THRESHOLD) {
			level = level == '1' ? '0' : '1';
			if (pwrite(indicator->pb30, &level, 1, 0) != 1 ||
			    pwrite(indicator->pb7, "0", 1, 0) != 1) {
				perror("companion indicators");
				return NULL;
			}
		}
		struct timespec delay = {.tv_nsec = INDICATOR_TICK_NS};
		while (nanosleep(&delay, &delay) < 0 && errno == EINTR)
			;
	}
}

static void update_startup_indicator(struct startup_indicator *indicator, uint8_t ready)
{
	atomic_store(&indicator->ready_value, ready);
	if (ready >= INDICATOR_READY_THRESHOLD || indicator->running)
		return;

	// S05gpio and S06modem already own the pad setup. Only change the values.
	indicator->pb7 = open(INDICATOR_PB7, O_WRONLY | O_CLOEXEC);
	if (indicator->pb7 < 0) {
		perror(INDICATOR_PB7);
		return;
	}
	indicator->pb30 = open(INDICATOR_PB30, O_RDWR | O_CLOEXEC);
	if (indicator->pb30 < 0) {
		perror(INDICATOR_PB30);
		close(indicator->pb7);
		return;
	}
	int error = pthread_create(&indicator->worker, NULL, blink_startup_indicator, indicator);
	if (error == 0) {
		indicator->running = 1;
		return;
	}
	fprintf(stderr, "companion indicator worker: %s\n", strerror(error));
	close(indicator->pb30);
	close(indicator->pb7);
}

static int serial_setup(int fd)
{
	struct termios port;

	if (tcgetattr(fd, &port) < 0)
		return -1;
	cfmakeraw(&port);
	port.c_cflag &= ~(PARODD | CSTOPB | CRTSCTS);
	port.c_cflag |= CLOCAL | CREAD | PARENB;
	port.c_iflag |= INPCK | IGNPAR;
	port.c_cc[VMIN] = 1;
	port.c_cc[VTIME] = 0;
	if (cfsetispeed(&port, B9600) < 0 || cfsetospeed(&port, B9600) < 0)
		return -1;
	return tcsetattr(fd, TCSAFLUSH, &port);
}

static int64_t monotonic_ms(void)
{
	struct timespec now;

	if (clock_gettime(CLOCK_MONOTONIC, &now) < 0)
		return -1;
	return (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

static int wait_for_port(int fd, short events, int64_t deadline)
{
	struct pollfd port = {.fd = fd, .events = events};

	for (;;) {
		int64_t now = monotonic_ms();
		if (now < 0)
			return -1;
		if (now >= deadline) {
			errno = ETIMEDOUT;
			return -1;
		}
		int ready = poll(&port, 1, (int)(deadline - now));
		if (ready < 0 && errno == EINTR)
			continue;
		if (ready < 0)
			return -1;
		if (ready == 0)
			continue;
		if (port.revents & events)
			return 0;
		errno = EIO;
		return -1;
	}
}

static int send_frame(int fd, const uint8_t *frame, size_t length, int64_t deadline)
{
	size_t sent = 0;

	while (sent < length) {
		if (wait_for_port(fd, POLLOUT, deadline) < 0)
			return -1;
		ssize_t count = write(fd, frame + sent, length - sent);
		if (count < 0 && (errno == EINTR || errno == EAGAIN))
			continue;
		if (count < 0)
			return -1;
		if (count == 0) {
			errno = EIO;
			return -1;
		}
		sent += (size_t)count;
	}
	return 0;
}

static uint8_t frame_xor(const uint8_t *frame, size_t length)
{
	uint8_t bcc = 0;

	for (size_t i = 0; i < length; i++)
		bcc ^= frame[i];
	return bcc;
}

static int ready_response(const uint8_t *reply, size_t length)
{
	return reply[0] == 0x7b && reply[1] == length && reply[2] == READY_REPLY_COMMAND &&
	       frame_xor(reply, length) == 0xff;
}

static int read_ready(int fd, struct uart_reply *reply, uint8_t *data, int64_t deadline)
{
	while (wait_for_port(fd, POLLIN, deadline) == 0) {
		uint8_t bytes[32];
		ssize_t count = read(fd, bytes, sizeof(bytes));
		if (count < 0 && (errno == EINTR || errno == EAGAIN))
			continue;
		if (count < 0)
			return -1;
		if (count == 0) {
			errno = EIO;
			return -1;
		}
		for (ssize_t i = 0; i < count; i++) {
			if (reply->received == sizeof(reply->bytes)) {
				reply->received--;
				memmove(reply->bytes, reply->bytes + 1, reply->received);
			}
			reply->bytes[reply->received++] = bytes[i];
			for (size_t start = 0; start + READY_REPLY_MIN <= reply->received; start++) {
				if (!ready_response(reply->bytes + start, reply->received - start))
					continue;
				memcpy(data, reply->bytes + start + 3, READY_DATA_SIZE);
				reply->received = (size_t)(count - i - 1);
				memcpy(reply->bytes, bytes + i + 1, reply->received);
				return 0;
			}
		}
	}
	return -1;
}

static int configure_pir(int fd, int64_t deadline)
{
	uint8_t frame[] = {0x7b, 6, 0x94, 1, STOCK_PIR_MODE, 0};
	frame[sizeof(frame) - 1] = 0xff ^ frame_xor(frame, sizeof(frame) - 1);
	if (send_frame(fd, frame, sizeof(frame), deadline) < 0 || tcdrain(fd) < 0) {
		perror("companion PIR setup");
		return -1;
	}
	printf("PIR mode %u requested\n", STOCK_PIR_MODE);
	fflush(stdout);
	return 0;
}

static int ready_probe(int fd, struct uart_reply *reply, int64_t start, int boot,
		       struct startup_indicator *indicator)
{
	static const uint8_t request[] = {0x7b, 0x04, 0xee, 0x6e};
	uint8_t data[READY_DATA_SIZE];
	int64_t deadline = start + READY_TIMEOUT_MS;
	int64_t ready_deadline = boot ? start + PIR_STARTUP_WAIT_MS : deadline;

	if (send_frame(fd, request, sizeof(request), deadline) < 0) {
		perror("companion READY");
		return -1;
	}
	int result = read_ready(fd, reply, data, ready_deadline);
	if (result < 0 && errno == ETIMEDOUT && boot) {
		// Stock applies its PIR default when the companion has yet to reply.
		if (configure_pir(fd, deadline) < 0)
			return -1;
		boot = 0;
		result = read_ready(fd, reply, data, deadline);
	}
	if (result < 0) {
		perror("companion READY");
		return -1;
	}
	printf("READY response %02x %02x %02x %02x %02x %02x\n",
	       data[0], data[1], data[2], data[3], data[4], data[5]);
	fflush(stdout);
	if (indicator)
		update_startup_indicator(indicator, data[4]);

	// Revision 2 requires an exact PIR mode report, absent from its READY reply.
	if (boot && ((data[0] & PIR_POWER_MASK) != PIR_POWER_ENABLED || data[4] == 2))
		return configure_pir(fd, deadline);
	return 0;
}

static void handle_companion_report(int fd, const uint8_t *frame, size_t length,
				    struct startup_indicator *indicator)
{
	switch (frame[2]) {
	case PIR_STATUS_COMMAND:
		if (length >= 5 && (frame[3] & PIR_POWER_MASK) != PIR_POWER_ENABLED) {
			int64_t now = monotonic_ms();
			if (now >= 0)
				configure_pir(fd, now + UART_FRAME_TIMEOUT_MS);
		}
		return;
	case POWER_REPORT_COMMAND:
		if (length < 6)
			return;
		// Keep the wire value until its scale can be checked on the board.
		printf("Power report raw=0x%02x%02x", frame[3], frame[4]);
		if (length >= 7)
			printf(" wake=0x%02x", frame[5]);
		putchar('\n');
		break;
	case STANDBY_NOTICE_COMMAND:
		puts("Companion requested standby");
		break;
	case LOW_POWER_OFF_NOTICE_COMMAND:
		puts("Companion reported low-power off");
		break;
	case READY_REPLY_COMMAND:
		if (length >= READY_REPLY_MIN)
			update_startup_indicator(indicator, frame[7]);
		return;
	default:
		return;
	}
	fflush(stdout);
}

static void handle_companion_frames(int fd, struct uart_reply *reply, int partial_expired,
				    struct startup_indicator *indicator)
{
	size_t start = 0;

	while (start < reply->received) {
		const uint8_t *frame = reply->bytes + start;
		if (frame[0] != 0x7b) {
			start++;
			continue;
		}
		if (reply->received - start < 2)
			break;
		size_t length = frame[1];
		if (length < 4) {
			start++;
			continue;
		}
		if (length > reply->received - start) {
			if (!partial_expired)
				break;
			start++;
			continue;
		}
		if (frame_xor(frame, length) != 0xff) {
			start++;
			continue;
		}
		handle_companion_report(fd, frame, length, indicator);
		start += length;
	}
	reply->received -= start;
	memmove(reply->bytes, reply->bytes + start, reply->received);
}

static int monitor_companion(int fd, struct uart_reply *reply, struct startup_indicator *indicator)
{
	struct pollfd port = {.fd = fd, .events = POLLIN};

	for (;;) {
		int ready = poll(&port, 1, reply->received ? UART_FRAME_TIMEOUT_MS : -1);
		if (ready < 0 && errno == EINTR)
			continue;
		if (ready < 0)
			return -1;
		if (ready > 0 && !(port.revents & POLLIN)) {
			errno = EIO;
			return -1;
		}
		if (flock(fd, LOCK_EX) < 0)
			return -1;
		ssize_t count = -1;
		if (ready > 0)
			count = read(fd, reply->bytes + reply->received,
				     sizeof(reply->bytes) - reply->received);
		int read_error = errno;
		if (ready == 0) {
			handle_companion_frames(fd, reply, 1, indicator);
			reply->received = 0;
		} else if (count > 0) {
			reply->received += (size_t)count;
			handle_companion_frames(fd, reply, 0, indicator);
		}
		if (flock(fd, LOCK_UN) < 0)
			return -1;
		if (count == 0) {
			errno = EIO;
			return -1;
		}
		if (ready > 0 && count < 0 && read_error != EINTR && read_error != EAGAIN) {
			errno = read_error;
			return -1;
		}
	}
}

static int lock_serial(int fd)
{
	if (flock(fd, LOCK_EX | LOCK_NB) == 0)
		return 0;
	if (errno != EWOULDBLOCK)
		return -1;
	usleep(UART_LOCK_RETRY_US);
	return flock(fd, LOCK_EX | LOCK_NB);
}

static int wifi_cycle(int fd, int64_t deadline)
{
	static const uint8_t power_off[] = {0x7b, 0x05, 0x8a, 0x00, 0x0b};
	static const uint8_t power_on[] = {0x7b, 0x05, 0x8a, 0x01, 0x0a};

	if (send_frame(fd, power_off, sizeof(power_off), deadline) < 0 || tcdrain(fd) < 0)
		return -1;
	for (unsigned int seconds = WIFI_POWER_OFF_SECONDS; seconds;)
		seconds = sleep(seconds);
	if (send_frame(fd, power_on, sizeof(power_on), deadline) < 0)
		return -1;
	return tcdrain(fd);
}

static int wifi_load(const char *path)
{
	static const char options[] = "irq_gpio=9";
	char magic[SELFMAG];
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		perror(path);
		return 1;
	}

	ssize_t size = pread(fd, magic, sizeof(magic), 0);
	if (size < 0) {
		perror(path);
		close(fd);
		return 1;
	}
	if (size != sizeof(magic) || memcmp(magic, ELFMAG, sizeof(magic)) != 0) {
		/* Leave non-ELF module formats to the existing loader. */
		close(fd);
		execl("/sbin/insmod", "insmod", path, options, (char *)NULL);
		perror("insmod");
		return 1;
	}

	/* A failed probe is terminal for this load on the TC25 kernel. */
	int status = syscall(SYS_finit_module, fd, options, 0) < 0;
	if (status)
		perror("HiChannel module");
	close(fd);
	return status;
}

static int signed_be16(const uint8_t *data)
{
	int value = (data[0] << 8) | data[1];
	return (value ^ 0x8000) - 0x8000;
}

static int query_modem_status(int fd)
{
	static const char interface[] = "usb0";
	// Stock package 122 sends this type-3 request at the start of awake polling.
	static const uint8_t request[20] = {
		0x00, 0x03, 0x00, 0x10, 0x01, 0x00, 0x01, 0x00, 0x3c, 0x03, 0x00, 0x00, 0x01,
	};
	const struct sockaddr_in camera = {
		.sin_family = AF_INET,
		.sin_port = htons(8802),
		.sin_addr.s_addr = inet_addr("192.168.225.100"),
	};
	const struct sockaddr_in modem = {
		.sin_family = AF_INET,
		.sin_port = htons(8801),
		.sin_addr.s_addr = inet_addr("192.168.225.1"),
	};

	if (setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, interface, sizeof(interface)) < 0 ||
	    bind(fd, (const struct sockaddr *)&camera, sizeof(camera)) < 0 ||
	    connect(fd, (const struct sockaddr *)&modem, sizeof(modem)) < 0)
		return -1;

	int64_t start = monotonic_ms();
	if (start < 0 || send(fd, request, sizeof(request), 0) < 0)
		return -1;

	while (wait_for_port(fd, POLLIN, start + MODEM_STATUS_TIMEOUT_MS) == 0) {
		uint8_t reply[MODEM_STATUS_REPLY_SIZE];
		ssize_t count = recv(fd, reply, sizeof(reply), MSG_TRUNC);
		if (count < 0 && (errno == EINTR || errno == EAGAIN))
			continue;
		if (count < 0)
			return -1;
		if (count < (ssize_t)sizeof(reply) || reply[0] != 0 || reply[1] != 4 ||
		    ((reply[2] << 8) | reply[3]) != count - 4)
			continue;
		printf("modem status=%u reason=%u rssi=%d rsrp=%d level=%u sequence=%u\n",
		       reply[4], reply[5], signed_be16(reply + 10), signed_be16(reply + 12),
		       reply[14], reply[0x49]);
		return 0;
	}
	return -1;
}

static int modem_status(void)
{
	int fd = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
	if (fd < 0) {
		perror("modem status socket");
		return 1;
	}
	int status = query_modem_status(fd) < 0;
	if (status)
		perror("modem status on usb0");
	close(fd);
	return status;
}

int main(int argc, char **argv)
{
	if (argc == 3 && strcmp(argv[1], "wifi-load") == 0)
		return wifi_load(argv[2]);
	if (argc == 2 && strcmp(argv[1], "modem-status") == 0)
		return modem_status();

	int cycle = argc == 2 && strcmp(argv[1], "wifi-cycle") == 0;
	int boot = argc == 2 && strcmp(argv[1], "boot") == 0;
	int service = argc == 2 && strcmp(argv[1], "service") == 0;

	if (argc != 1 && !boot && !cycle && !service) {
		fprintf(stderr, "Usage: tc25-companion [boot|wifi-cycle|wifi-load MODULE|modem-status]\n");
		return 2;
	}

	int guard = -1;
	if (service) {
		guard = open(COMPANION_LOCK, O_WRONLY | O_CREAT | O_CLOEXEC, 0666);
		if (guard < 0 || flock(guard, LOCK_EX) < 0) {
			perror(COMPANION_LOCK);
			return 1;
		}
	}
	int fd = open(UART, O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
	if (fd < 0) {
		perror(UART);
		return 1;
	}
	int status = 1;

	if (lock_serial(fd) < 0 || serial_setup(fd) < 0) {
		perror(UART);
	} else {
		int64_t start = monotonic_ms();
		if (start < 0) {
			perror("companion startup clock");
		} else if (cycle) {
			if (wifi_cycle(fd, start + READY_TIMEOUT_MS) < 0)
				perror("companion Wi-Fi power");
			else
				status = 0;
		} else {
			struct uart_reply reply = {0};
			struct startup_indicator indicator = {.ready_value = INDICATOR_READY_THRESHOLD};
			status = ready_probe(fd, &reply, start, boot || service, service ? &indicator : NULL) < 0;
			if (service) {
				handle_companion_frames(fd, &reply, 0, &indicator);
				close(guard);
				guard = -1;
				if (flock(fd, LOCK_UN) < 0 || monitor_companion(fd, &reply, &indicator) < 0) {
					perror("companion monitor");
					status = 1;
				}
				if (indicator.running) {
					atomic_store(&indicator.ready_value, -1);
					pthread_join(indicator.worker, NULL);
					close(indicator.pb30);
					close(indicator.pb7);
				}
			}
		}
	}
	close(fd);
	if (guard >= 0)
		close(guard);
	return status;
}
