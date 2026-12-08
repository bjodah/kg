/* frontend.c -- `kg -G`; see frontend.h. */

#include "frontend.h"

#ifndef _WIN32
#include <poll.h>
#include <signal.h>
#include <stdlib.h>
#include <sys/ioctl.h>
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

int kg_frontend_bytes_ready(int fd, int timeout_ms)
{
	struct pollfd pfd = { .fd = fd, .events = POLLIN, .revents = 0 };
	int queued = 0;

	if (poll(&pfd, 1, timeout_ms) <= 0 || pfd.revents == 0) {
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
