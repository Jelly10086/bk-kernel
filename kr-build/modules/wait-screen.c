// SPDX-License-Identifier: GPL-2.0-only
#include <nolibc.h>

#define PANEL "/sys/class/backlight/panel0-backlight/"
#define POLLPRI 0x0002

int main(void)
{
	struct pollfd event = { .events = POLLPRI };
	char value[32];
	int fd, n;

	event.fd = open(PANEL "actual_brightness", O_RDONLY, 0);
	if (event.fd < 0 || read(event.fd, value, sizeof(value)) <= 0)
		return 1;

	/* Close the race with a wakeup before the notification was armed. */
	fd = open(PANEL "brightness", O_RDONLY, 0);
	if (fd < 0)
		return 1;
	n = read(fd, value, sizeof(value));
	if (n <= 0)
		return 1;
	if (value[0] != '0')
		return 0;

	n = poll(&event, 1, 12000);
	return n < 0 || (n > 0 && !(event.revents & POLLPRI));
}
