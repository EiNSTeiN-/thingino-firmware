#define _DEFAULT_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/file.h>
#include <termios.h>
#include <time.h>
#include <unistd.h>

#define UART "/dev/ttyS1"
#define READY_DATA_SIZE 6
#define READY_REPLY_MIN (READY_DATA_SIZE + 4)
#define READY_TIMEOUT_MS (501 * 50)
#define WIFI_POWER_OFF_SECONDS 2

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

static int ready_response(const uint8_t *reply, size_t length)
{
	uint8_t bcc = 0;

	if (reply[0] != 0x7b || reply[1] != length || reply[2] != 0x9d)
		return 0;
	for (size_t i = 0; i < length; i++)
		bcc ^= reply[i];
	return bcc == 0xff;
}

static int read_ready(int fd, uint8_t *data, int64_t deadline)
{
	uint8_t reply[UINT8_MAX];
	size_t received = 0;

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
			if (received == sizeof(reply)) {
				received--;
				memmove(reply, reply + 1, received);
			}
			reply[received++] = bytes[i];
			for (size_t start = 0; start + READY_REPLY_MIN <= received; start++) {
				if (!ready_response(reply + start, received - start))
					continue;
				memcpy(data, reply + start + 3, READY_DATA_SIZE);
				return 0;
			}
		}
	}
	return -1;
}

static int ready_probe(int fd, int64_t deadline)
{
	static const uint8_t request[] = {0x7b, 0x04, 0xee, 0x6e};
	uint8_t data[READY_DATA_SIZE];

	if (send_frame(fd, request, sizeof(request), deadline) < 0 || read_ready(fd, data, deadline) < 0)
		return -1;
	printf("READY response %02x %02x %02x %02x %02x %02x\n",
	       data[0], data[1], data[2], data[3], data[4], data[5]);
	return 0;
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

int main(int argc, char **argv)
{
	int cycle = argc == 2 && strcmp(argv[1], "wifi-cycle") == 0;

	if (argc != 1 && !cycle) {
		fprintf(stderr, "Usage: tc25-companion [wifi-cycle]\n");
		return 2;
	}

	int fd = open(UART, O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
	if (fd < 0) {
		perror(UART);
		return 1;
	}
	int status = 1;

	if (flock(fd, LOCK_EX | LOCK_NB) < 0 || serial_setup(fd) < 0) {
		perror(UART);
	} else {
		int64_t start = monotonic_ms();
		int64_t deadline = start + READY_TIMEOUT_MS;
		if (start < 0 || (cycle ? wifi_cycle(fd, deadline) : ready_probe(fd, deadline)) < 0)
			perror(cycle ? "companion Wi-Fi power" : "companion READY");
		else
			status = 0;
	}
	close(fd);
	return status;
}
