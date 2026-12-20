/*
 * libhakios-quiesce.dylib: quiesce crash-looping / respawn-storm / polling background daemons
 * before main() so they occupy 0.00% CPU, touch zero frameworks/APFS/hardware, never
 * crash, and stay registered in launchd so launchd never respawns them.
 *
 * Triggered ONLY on exact getprogname() match:
 *   - "bluetoothd"
 *   - "safetyalertsd"
 *   - "spaceattributiond"
 *   - "destinationd"
 *   - "navd"
 */
#include <fcntl.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static bool
hakios_should_quiesce(const char *prog)
{
	if (prog == NULL) {
		return false;
	}
	return strcmp(prog, "bluetoothd") == 0 ||
	       strcmp(prog, "safetyalertsd") == 0 ||
	       strcmp(prog, "spaceattributiond") == 0 ||
	       strcmp(prog, "destinationd") == 0 ||
	       strcmp(prog, "navd") == 0;
}

static void
quiesce_say(const char *prog, int pid)
{
	char line[160];
	int n = snprintf(line, sizeof(line), "hakios: quiesced %s[%d]\n", prog, pid);

	if (n <= 0) {
		return;
	}
	if (n > (int)sizeof(line) - 1) {
		n = (int)sizeof(line) - 1;
	}
#ifndef HAKIOS_HOST_TEST
	{
		int fd = open("/dev/console", O_WRONLY | O_NOCTTY);

		if (fd >= 0) {
			(void)write(fd, line, (size_t)n);
			close(fd);
			return;
		}
	}
#endif
	(void)write(2, line, (size_t)n);
}

static void
hakios_quiesce_park_forever(const char *prog)
{
	quiesce_say(prog, (int)getpid());
	signal(SIGTERM, _exit);
	signal(SIGINT, _exit);
	for (;;) {
		pause();
	}
}

#ifndef HAKIOS_HOST_TEST
__attribute__((constructor))
static void
hakios_quiesce_init(void)
{
	const char *prog = getprogname();

	if (!hakios_should_quiesce(prog)) {
		return;
	}
	hakios_quiesce_park_forever(prog);
}
#endif
