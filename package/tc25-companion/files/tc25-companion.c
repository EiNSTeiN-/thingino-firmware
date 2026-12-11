#define _DEFAULT_SOURCE

#include "tc25-modem.h"

#include <elf.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/file.h>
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
#define RESET_INPUT "/sys/class/gpio/gpio46/value"
#define RESET_ENABLE "/etc/tc25-reset-button.enabled"
/* The stock worker samples once per second and acts on the fourth low. */
#define RESET_HOLD_SAMPLES 4

struct uart_reply {
	uint8_t bytes[UINT8_MAX];
	size_t received;
};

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
		       struct tc25_modem *modem)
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
	if (modem)
		tc25_modem_ready(modem, data[4]);

	// Revision 2 requires an exact PIR mode report, absent from its READY reply.
	if (boot && ((data[0] & PIR_POWER_MASK) != PIR_POWER_ENABLED || data[4] == 2))
		return configure_pir(fd, deadline);
	return 0;
}

static void handle_companion_report(int fd, const uint8_t *frame, size_t length,
				    struct tc25_modem *modem)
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
			tc25_modem_ready(modem, frame[7]);
		return;
	default:
		return;
	}
	fflush(stdout);
}

static void handle_companion_frames(int fd, struct uart_reply *reply, int partial_expired,
				    struct tc25_modem *modem)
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
		handle_companion_report(fd, frame, length, modem);
		start += length;
	}
	reply->received -= start;
	memmove(reply->bytes, reply->bytes + start, reply->received);
}

static int monitor_companion(int fd, struct uart_reply *reply, struct tc25_modem *modem)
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
			handle_companion_frames(fd, reply, 1, modem);
			reply->received = 0;
		} else if (count > 0) {
			reply->received += (size_t)count;
			handle_companion_frames(fd, reply, 0, modem);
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

static int monitor_reset_button(void)
{
	int fd = open(RESET_INPUT, O_RDONLY | O_CLOEXEC);
	if (fd < 0) {
		perror(RESET_INPUT);
		return 1;
	}
	int enabled = access(RESET_ENABLE, F_OK) == 0;
	int seen_high = 0;
	unsigned low_samples = 0;
	for (;;) {
		char value;
		ssize_t count = pread(fd, &value, 1, 0);
		if (count < 0 && errno == EINTR)
			continue;
		if (count != 1 || (value != '0' && value != '1')) {
			if (count >= 0)
				errno = EIO;
			perror(RESET_INPUT);
			break;
		}
		if (value == '1') {
			if (!seen_high) {
				puts(enabled ? "PB14 idle high, reset enabled" : "PB14 idle high, monitoring only");
				fflush(stdout);
			}
			seen_high = 1;
			low_samples = 0;
		} else if (seen_high && low_samples < RESET_HOLD_SAMPLES) {
			low_samples++;
			printf("PB14 low sample %u of %u\n", low_samples, RESET_HOLD_SAMPLES);
			fflush(stdout);
			if (low_samples == RESET_HOLD_SAMPLES) {
				puts(enabled ? "PB14 reset hold detected, invoking firstboot" : "PB14 reset hold detected");
				fflush(stdout);
				if (enabled) {
					close(fd);
					execl("/usr/sbin/firstboot", "firstboot", "-f", (char *)NULL);
					perror("firstboot");
					return 1;
				}
			}
		}
		struct timespec delay = {.tv_sec = 1};
		while (nanosleep(&delay, &delay) < 0 && errno == EINTR)
			;
	}
	close(fd);
	return 1;
}

int main(int argc, char **argv)
{
	if (argc == 3 && strcmp(argv[1], "wifi-load") == 0)
		return wifi_load(argv[2]);
	if (argc == 2 && strcmp(argv[1], "modem-status") == 0)
		return tc25_modem_status();
	if (argc == 2 && strcmp(argv[1], "reset-button") == 0)
		return monitor_reset_button();

	int cycle = argc == 2 && strcmp(argv[1], "wifi-cycle") == 0;
	int boot = argc == 2 && strcmp(argv[1], "boot") == 0;
	int service = argc == 2 && strcmp(argv[1], "service") == 0;

	if (argc != 1 && !boot && !cycle && !service) {
		fprintf(stderr, "Usage: tc25-companion [boot|wifi-cycle|wifi-load MODULE|modem-status|reset-button]\n");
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
			struct tc25_modem modem = {0};
			if (service)
				tc25_modem_start(&modem);
			status = ready_probe(fd, &reply, start, boot || service, service ? &modem : NULL) < 0;
			if (service) {
				handle_companion_frames(fd, &reply, 0, &modem);
				close(guard);
				guard = -1;
				if (flock(fd, LOCK_UN) < 0 || monitor_companion(fd, &reply, &modem) < 0) {
					perror("companion monitor");
					status = 1;
				}
				tc25_modem_stop(&modem);
			}
		}
	}
	close(fd);
	if (guard >= 0)
		close(guard);
	return status;
}
