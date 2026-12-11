#define _DEFAULT_SOURCE

#include "tc25-modem.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define TC25_STATUS_FILE "/run/tc25-modem.status"
#define READY_ORDINARY 5
#define READY_PENDING (-1)
#define READY_STOPPED (-2)
#define TICK_MS 100
#define MODEM_POLL_MS 1000
#define MODEM_LOST_MS 4000
#define MODEM_QUERY_TIMEOUT_MS 2000
#define MODEM_REPLY_SIZE 74

enum modem_state {
	MODEM_IDLE, MODEM_REGISTERING, MODEM_ONLINE, MODEM_NO_SERVICE,
	MODEM_ALTERNATE, MODEM_DISCONNECTED,
};

enum output_pin { PB7, PB30, PB17, PB18, PB27, OUTPUT_COUNT };

static const char *const gpio_values[OUTPUT_COUNT] = {
	[PB7] = "/sys/class/gpio/gpio39/value",
	[PB30] = "/sys/class/gpio/gpio62/value",
	[PB17] = "/sys/class/gpio/gpio49/value",
	[PB18] = "/sys/class/gpio/gpio50/value",
	[PB27] = "/sys/class/gpio/gpio59/value",
};

struct output {
	int fd;
	char value;
};

struct modem_report {
	int rssi;
	int rsrp;
	uint8_t status;
	uint8_t reason;
	uint8_t level;
	uint8_t sequence;
	uint8_t modem_type;
	uint8_t radio;
	uint16_t format;
};

static int64_t now_ms(void)
{
	struct timespec now;
	if (clock_gettime(CLOCK_MONOTONIC, &now) < 0)
		return -1;
	return (int64_t)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

static void sleep_tick(void)
{
	struct timespec delay = {.tv_nsec = TICK_MS * 1000000L};
	while (nanosleep(&delay, &delay) < 0 && errno == EINTR)
		;
}

static int open_status_socket(void)
{
	static const char interface[] = "usb0";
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
	int fd = socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
	if (fd < 0)
		return -1;
	if (setsockopt(fd, SOL_SOCKET, SO_BINDTODEVICE, interface, sizeof(interface)) == 0 &&
	    bind(fd, (const struct sockaddr *)&camera, sizeof(camera)) == 0 &&
	    connect(fd, (const struct sockaddr *)&modem, sizeof(modem)) == 0)
		return fd;
	int saved_error = errno;
	close(fd);
	errno = saved_error;
	return -1;
}

static int send_status_query(int fd, uint8_t sequence)
{
	// Stock type-3 request. Byte 11 increments on each awake poll.
	const uint8_t request[20] = {
		0x00, 0x03, 0x00, 0x10, 0x01, 0x00, 0x01, 0x00, 0x3c, 0x03, 0x00, sequence, 0x01,
	};
	return send(fd, request, sizeof(request), 0) == (ssize_t)sizeof(request) ? 0 : -1;
}

static int read_status_report(int fd, struct modem_report *report)
{
	uint8_t reply[MODEM_REPLY_SIZE];
	ssize_t count = recv(fd, reply, sizeof(reply), MSG_TRUNC);
	if (count < 0)
		return -1;
	if (count < (ssize_t)sizeof(reply) || reply[0] != 0 || reply[1] != 4 ||
	    ((reply[2] << 8) | reply[3]) != count - 4)
		return 0;
	// The stock receiver reads two signed BE16 measurements and logs the raw level.
	int rssi = (reply[10] << 8) | reply[11];
	int rsrp = (reply[12] << 8) | reply[13];
	*report = (struct modem_report){
		.rssi = (rssi ^ 0x8000) - 0x8000,
		.rsrp = (rsrp ^ 0x8000) - 0x8000,
		.status = reply[4], .reason = reply[5], .level = reply[14], .sequence = reply[73],
		.modem_type = reply[16], .radio = reply[17], .format = (reply[18] << 8) | reply[19],
	};
	return 1;
}

static int write_report(int fd, const struct modem_report *report)
{
	return dprintf(fd, "modem status=%u reason=%u rssi=%d rsrp=%d level=%u sequence=%u\n",
		report->status, report->reason, report->rssi, report->rsrp, report->level, report->sequence);
}

static void publish_status(const struct modem_report *report, int64_t now)
{
	char temporary[] = TC25_STATUS_FILE ".XXXXXX";
	int fd = mkstemp(temporary);
	if (fd < 0)
		return;
	int written = dprintf(fd, "%" PRId64 "\n", now) >= 0 && write_report(fd, report) >= 0;
	int closed = close(fd);
	if (!written || closed < 0 || rename(temporary, TC25_STATUS_FILE) < 0)
		unlink(temporary);
}

static int print_recent_status(void)
{
	int64_t now = now_ms();
	if (now < 0)
		return -1;
	int64_t deadline = now + MODEM_QUERY_TIMEOUT_MS;
	do {
		FILE *file = fopen(TC25_STATUS_FILE, "r");
		if (file) {
			int64_t stamp;
			char line[96];
			int valid = fscanf(file, "%" SCNd64 "\n", &stamp) == 1 &&
				    fgets(line, sizeof(line), file) && stamp <= now &&
				    stamp >= now - MODEM_QUERY_TIMEOUT_MS;
			fclose(file);
			if (valid) {
				fputs(line, stdout);
				return 0;
			}
		}
		sleep_tick();
		now = now_ms();
	} while (now >= 0 && now < deadline);
	errno = ETIMEDOUT;
	return -1;
}

static void set_output(struct output *output, char value)
{
	if (output->fd < 0 || output->value == value)
		return;
	if (pwrite(output->fd, &value, 1, 0) == 1) {
		output->value = value;
		return;
	}
	perror("TC25 indicator GPIO");
	close(output->fd);
	output->fd = -1;
}

static char inverted(const struct output *output)
{
	return output->value == '1' ? '0' : '1';
}

static void update_indicators(struct output outputs[], int ready, enum modem_state state, unsigned tick)
{
	if (ready < READY_ORDINARY) {
		set_output(&outputs[PB30], inverted(&outputs[PB30]));
		set_output(&outputs[PB7], '0');
		return;
	}
	switch (state) {
	case MODEM_REGISTERING:
	case MODEM_NO_SERVICE:
		set_output(&outputs[PB30], '0');
		set_output(&outputs[PB7], inverted(&outputs[PB7]));
		break;
	case MODEM_ONLINE: {
		char next = inverted(&outputs[PB7]);
		set_output(&outputs[PB7], next);
		set_output(&outputs[PB30], next);
		break;
	}
	case MODEM_ALTERNATE:
		if (tick % 5 == 0) {
			char next = inverted(&outputs[PB7]);
			set_output(&outputs[PB7], next);
			set_output(&outputs[PB30], next == '1' ? '0' : '1');
		}
		break;
	case MODEM_DISCONNECTED:
		set_output(&outputs[PB7], '0');
		if (tick == 0)
			set_output(&outputs[PB30], inverted(&outputs[PB30]));
		break;
	case MODEM_IDLE:
		break;
	}
}

static enum modem_state update_state(enum modem_state current, uint8_t status)
{
	// Ordinary awake branch of stock ubia_4g_handle. Online retains state 2 on status 3.
	static const uint8_t transitions[] = {
		[MODEM_IDLE] = 0,
		[MODEM_REGISTERING] = (1 << MODEM_ONLINE) | (1 << MODEM_NO_SERVICE),
		[MODEM_ONLINE] = (1 << MODEM_IDLE) | (1 << MODEM_REGISTERING) | (1 << MODEM_ALTERNATE),
		[MODEM_NO_SERVICE] = 1 << MODEM_IDLE,
		[MODEM_ALTERNATE] = 0x3f,
		[MODEM_DISCONNECTED] = 0x3f,
	};
	if (status <= MODEM_DISCONNECTED && (transitions[current] & (1 << status)))
		return status;
	return current;
}

static uint8_t signal_level(const struct modem_report *report, uint8_t modem_type)
{
	// Stock ubia_4g_handle uses the saved modem type before updating it from this reply.
	if ((modem_type >= 10 && modem_type <= 19) || (modem_type >= 22 && modem_type <= 29) ||
	    (modem_type >= 52 && modem_type <= 100) || report->format > 39 || report->radio > 1) {
		int rsrp = report->rsrp;
		if (!rsrp)
			return 1;
		if (rsrp >= -64)
			return 5;
		if (rsrp >= -84)
			return 4;
		if (rsrp >= -94)
			return 3;
		return rsrp >= -104 ? 2 : 1;
	}
	int rssi = report->rssi;
	if (rssi < 16 || rssi == 99)
		return 1;
	if (rssi < 19)
		return 2;
	if (rssi < 22)
		return 3;
	return rssi < 26 ? 4 : 5;
}

static void update_signal(struct output outputs[], uint8_t level)
{
	if (level == 0)
		return;
	set_output(&outputs[PB18], level >= 4 ? '1' : '0');
	set_output(&outputs[PB27], level == 2 || level == 3 ? '1' : '0');
	set_output(&outputs[PB17], level == 1 ? '1' : '0');
}

static void *monitor_modem(void *argument)
{
	struct tc25_modem *modem = argument;
	struct output outputs[OUTPUT_COUNT];
	unlink(TC25_STATUS_FILE);
	// The boot scripts already configure the pins. Open only their value files.
	for (unsigned pin = 0; pin < OUTPUT_COUNT; pin++) {
		outputs[pin].fd = open(gpio_values[pin], O_RDWR | O_CLOEXEC);
		outputs[pin].value = 0;
		if (outputs[pin].fd >= 0 && pread(outputs[pin].fd, &outputs[pin].value, 1, 0) != 1)
			outputs[pin].value = 0;
	}
	int fd = -1;
	int64_t last_report = -1, next_poll = 0;
	uint8_t sequence = 0, modem_type = 0;
	unsigned tick = 0;
	enum modem_state state = MODEM_DISCONNECTED;
	for (int ready; (ready = atomic_load(&modem->ready)) != READY_STOPPED; sleep_tick()) {
		int64_t now = now_ms();
		if (now < 0)
			break;
		struct modem_report report;
		if (fd >= 0 && read_status_report(fd, &report) > 0) {
			last_report = now;
			state = update_state(state, report.status);
			update_signal(outputs, signal_level(&report, modem_type));
			modem_type = report.modem_type;
			publish_status(&report, now);
		}
		if (last_report >= 0 && now - last_report >= MODEM_LOST_MS) {
			state = MODEM_DISCONNECTED;
			last_report = -1;
			unlink(TC25_STATUS_FILE);
		}
		if (ready != READY_PENDING && now >= next_poll) {
			next_poll = now + MODEM_POLL_MS;
			if (fd < 0)
				fd = open_status_socket();
			if (fd >= 0 && send_status_query(fd, sequence++) < 0) {
				close(fd);
				fd = -1;
			}
		}
		update_indicators(outputs, ready, state, tick);
		tick = (tick + 1) % (MODEM_POLL_MS / TICK_MS);
	}
	if (fd >= 0)
		close(fd);
	unlink(TC25_STATUS_FILE);
	for (unsigned pin = 0; pin < OUTPUT_COUNT; pin++) {
		if (outputs[pin].fd >= 0)
			close(outputs[pin].fd);
	}
	return NULL;
}

static void start_worker(struct tc25_modem *modem)
{
	if (modem->running)
		return;
	int error = pthread_create(&modem->worker, NULL, monitor_modem, modem);
	if (error == 0)
		modem->running = 1;
	else
		fprintf(stderr, "TC25 modem worker: %s\n", strerror(error));
}

void tc25_modem_start(struct tc25_modem *modem)
{
	/* The stock fast indicator runs while UART1 READY is still pending. */
	atomic_init(&modem->ready, READY_PENDING);
	start_worker(modem);
}

void tc25_modem_ready(struct tc25_modem *modem, uint8_t ready)
{
	atomic_store(&modem->ready, ready);
	start_worker(modem);
}

void tc25_modem_stop(struct tc25_modem *modem)
{
	if (modem->running) {
		atomic_store(&modem->ready, READY_STOPPED);
		pthread_join(modem->worker, NULL);
	}
}

static int query_status(int fd)
{
	int64_t start = now_ms();
	if (start < 0 || send_status_query(fd, 0) < 0)
		return -1;
	struct pollfd socket = {.fd = fd, .events = POLLIN};
	for (;;) {
		int64_t now = now_ms();
		if (now < 0)
			return -1;
		if (now - start >= MODEM_QUERY_TIMEOUT_MS)
			break;
		int ready = poll(&socket, 1, (int)(start + MODEM_QUERY_TIMEOUT_MS - now));
		if (ready == 0)
			break;
		if (ready < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		struct modem_report report;
		int received = read_status_report(fd, &report);
		if (received > 0)
			return write_report(STDOUT_FILENO, &report) < 0 ? -1 : 0;
		if (received < 0 && errno != EINTR && errno != EAGAIN)
			return -1;
	}
	errno = ETIMEDOUT;
	return -1;
}

int tc25_modem_status(void)
{
	int fd = open_status_socket();
	int status = -1;
	if (fd >= 0) {
		status = query_status(fd);
		int saved_error = errno;
		close(fd);
		errno = saved_error;
	} else if (errno == EADDRINUSE) {
		// The companion service owns the stock UDP port when awake.
		status = print_recent_status();
	}
	if (status < 0)
		perror("modem status on usb0");
	return status < 0;
}
