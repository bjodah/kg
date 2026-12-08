/* frontend.c -- `kg -G`; see frontend.h. */

#include "frontend.h"

#ifndef _WIN32
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <time.h>
#else
#include <fcntl.h>
#include <io.h>
#include <limits.h>
#include <stdlib.h>

#include "platform.h"
#endif

static bool frontend_active;

bool kg_frontend_active(void) { return frontend_active; }

void kg_frontend_enable(void)
{
	frontend_active = true;
	/* The terminal-mode gates (mouse, bracketed paste) and kg's own
	 * children read $TERM, and a desktop-launched GUI has none: say what
	 * kg-gui is, whatever it was started from. */
#ifdef _WIN32
	/* Without binary mode the CRT's _read() takes 0x1A (C-z) for EOF and
	 * rewrites \r\n. */
	(void)_setmode(0, _O_BINARY);
	(void)_setmode(1, _O_BINARY);
	(void)_putenv_s("TERM", "xterm-256color");
#else
	(void)setenv("TERM", "xterm-256color", 1);
	/* A GUI that went away leaves a pipe nobody reads.  EPIPE from
	 * tty_write() runs the normal shutdown; SIGPIPE would skip it. */
	(void)signal(SIGPIPE, SIG_IGN);
#endif
}

#ifndef _WIN32
static long long monotonic_ms(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0) {
		return 0;
	}
	return (long long)ts.tv_sec * 1000 + (long long)(ts.tv_nsec / 1000000);
}
#endif

/* Poll `fd` for readability, retrying across EINTR without extending the
 * deadline so a SIGCHLD from a subprocess cannot truncate an in-flight
 * escape sequence or drop the startup size handshake. */
static bool poll_readable(int fd, int timeout_ms)
{
	struct pollfd pfd = { .fd = fd, .events = POLLIN, .revents = 0 };
#ifndef _WIN32
	long long deadline = timeout_ms > 0 ? monotonic_ms() + timeout_ms : 0;
	int wait = timeout_ms;
	int rc;

	for (;;) {
		rc = poll(&pfd, 1, wait);
		if (rc >= 0 || errno != EINTR) {
			return rc > 0 && pfd.revents != 0;
		}
		if (timeout_ms > 0) {
			long long left = deadline - monotonic_ms();

			if (left <= 0) {
				return false;
			}
			wait = (int)left;
		}
	}
#else
	return poll(&pfd, 1, timeout_ms) > 0 && pfd.revents != 0;
#endif
}

int kg_frontend_bytes_ready(int fd, int timeout_ms)
{
	int queued = 0;

	if (!poll_readable(fd, timeout_ms)) {
		return 0;
	}
#ifndef _WIN32
	if (ioctl(fd, FIONREAD, &queued) != 0) {
		queued = 0;
	}
#else
	DWORD available = 0;

	if (PeekNamedPipe(
		(HANDLE)_get_osfhandle(fd), NULL, 0, NULL, &available, NULL)) {
		queued = available > INT_MAX ? INT_MAX : (int)available;
	}
#endif
	return queued > 0 ? queued : 1;
}
