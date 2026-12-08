/* child.c -- see child.h.  POSIX half only. */

#include "child.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>
#if defined(__FreeBSD__)
#include <sys/sysctl.h>
#elif defined(__APPLE__)
#include <mach-o/dyld.h>
#endif

extern char **environ;

static void dirname_of(char *path)
{
	char *slash = strrchr(path, '/');

	if (slash) {
		*slash = '\0';
	}
}

/* This executable's absolute path, or -1.  Each system spells it its own
 * way; there is no /proc/self/exe on FreeBSD (unless linprocfs is mounted)
 * or macOS. */
static int self_exe_path(char *path, size_t size)
{
#if defined(__FreeBSD__)
	int mib[4] = { CTL_KERN, KERN_PROC, KERN_PROC_PATHNAME, -1 };
	size_t len = size;

	return sysctl(mib, 4, path, &len, NULL, 0) == 0 && len > 1 ? 0 : -1;
#elif defined(__APPLE__)
	uint32_t len = (uint32_t)size;

	return _NSGetExecutablePath(path, &len) == 0 ? 0 : -1;
#else
	ssize_t n = readlink("/proc/self/exe", path, size - 1);

	if (n <= 0) {
		return -1;
	}
	path[n] = '\0';
	return 0;
#endif
}

static bool kg_beside_self(char *out, size_t size)
{
	char self[4096];
	int n;

	if (self_exe_path(self, sizeof(self)) != 0) {
		return false;
	}
	dirname_of(self);
	n = snprintf(out, size, "%s/kg", self);
	return n > 0 && (size_t)n < size && access(out, X_OK) == 0;
}

void gui_child_find_kg(char *out, size_t size)
{
	const char *env = getenv("KG_GUI_KG");

	if (env && env[0]) {
		snprintf(out, size, "%s", env);
		return;
	}
	if (kg_beside_self(out, size)) {
		return;
	}
	snprintf(out, size, "kg");
}

static int make_pipe(int fds[2])
{
	if (pipe(fds) != 0) {
		return -1;
	}
	fcntl(fds[0], F_SETFD, FD_CLOEXEC);
	fcntl(fds[1], F_SETFD, FD_CLOEXEC);
	return 0;
}

static void close_pair(int fds[2])
{
	close(fds[0]);
	close(fds[1]);
}

static void set_nonblocking(int fd)
{
	int flags = fcntl(fd, F_GETFL);

	if (flags >= 0) {
		fcntl(fd, F_SETFL, flags | O_NONBLOCK);
	}
}

/* kg's argv: kg -G args... */
static char **build_argv(const char *kg, char *const *args)
{
	size_t n = 0, i;
	char **argv;

	while (args && args[n]) {
		n++;
	}
	argv = calloc(n + 3, sizeof(*argv));
	if (!argv) {
		return NULL;
	}
	argv[0] = (char *)kg;
	argv[1] = (char *)"-G";
	for (i = 0; i < n; i++) {
		argv[2 + i] = args[i];
	}
	return argv;
}

static char **current_environ(void)
{
	static char *empty[] = { NULL };

	return environ ? environ : empty;
}

/* The inherited environment, with TERM supplied when unset so `shell` and
 * `compile` children see a sane one (a desktop launch has none). */
static char **build_environ(void)
{
	char **src = current_environ();
	size_t n = 0, w = 0;
	bool has_term = false;
	char **env;

	while (src[n]) {
		has_term |= strncmp(src[n], "TERM=", 5) == 0;
		n++;
	}
	env = calloc(n + 2, sizeof(*env));
	if (!env) {
		return NULL;
	}
	for (n = 0; src[n]; n++) {
		env[w++] = src[n];
	}
	if (!has_term) {
		env[w++] = (char *)"TERM=xterm-256color";
	}
	return env;
}

static int dup_stdio(
    posix_spawn_file_actions_t *fa, int in[2], int out[2], int err[2])
{
	return posix_spawn_file_actions_adddup2(fa, in[0], 0)
	    || posix_spawn_file_actions_adddup2(fa, out[1], 1)
	    || posix_spawn_file_actions_adddup2(fa, err[1], 2);
}

static int add_actions(
    posix_spawn_file_actions_t *fa, int in[2], int out[2], int err[2])
{
	if (posix_spawn_file_actions_init(fa) != 0) {
		return -1;
	}
	if (dup_stdio(fa, in, out, err) != 0) {
		posix_spawn_file_actions_destroy(fa);
		return -1;
	}
	return 0;
}

static int spawn_with(struct gui_child *c, const char *kg, char *const *args,
    int in[2], int out[2], int err[2])
{
	posix_spawn_file_actions_t fa;
	char **argv = build_argv(kg, args), **env = build_environ();
	int rc = ENOMEM;

	if (argv && env && add_actions(&fa, in, out, err) == 0) {
		rc = posix_spawnp(&c->pid, kg, &fa, NULL, argv, env);
		posix_spawn_file_actions_destroy(&fa);
	}
	free(argv);
	free(env);
	return rc;
}

static int make_pipes(int in[2], int out[2], int err[2])
{
	if (make_pipe(in) != 0) {
		return -1;
	}
	if (make_pipe(out) != 0) {
		close_pair(in);
		return -1;
	}
	if (make_pipe(err) != 0) {
		close_pair(in);
		close_pair(out);
		return -1;
	}
	return 0;
}

int gui_child_spawn(struct gui_child *c, const char *kg, char *const *args)
{
	int in[2], out[2], err[2], rc;

	memset(c, 0, sizeof(*c));
	c->in_fd = c->out_fd = c->err_fd = -1;
	(void)signal(SIGPIPE, SIG_IGN);
	if (make_pipes(in, out, err) != 0) {
		return -1;
	}
	rc = spawn_with(c, kg, args, in, out, err);
	close(in[0]);
	close(out[1]);
	close(err[1]);
	if (rc != 0) {
		close(in[1]);
		close(out[0]);
		close(err[0]);
		errno = rc;
		return -1;
	}
	c->in_fd = in[1];
	c->out_fd = out[0];
	c->err_fd = err[0];
	set_nonblocking(c->in_fd);
	set_nonblocking(c->out_fd);
	set_nonblocking(c->err_fd);
	return 0;
}

static void queue_compact(struct gui_child *c)
{
	if (c->queue_off == c->queue_len) {
		c->queue_off = c->queue_len = 0;
		if (c->queue_cap > 65536) {
			free(c->queue);
			c->queue = NULL;
			c->queue_cap = 0;
		}
		return;
	}
	if (c->queue_off > 0) {
		size_t left = c->queue_len - c->queue_off;

		memmove(c->queue, c->queue + c->queue_off, left);
		c->queue_off = 0;
		c->queue_len = left;
	}
}

static size_t next_cap(size_t cur, size_t need)
{
	size_t cap = cur ? cur : 4096;

	while (cap < need) {
		if (cap > SIZE_MAX / 2) {
			return need;
		}
		cap *= 2;
	}
	return cap;
}

static int queue_grow(struct gui_child *c, size_t extra)
{
	size_t need, cap;
	char *grown;

	queue_compact(c);
	if (extra > SIZE_MAX - c->queue_len) {
		return -1;
	}
	need = c->queue_len + extra;
	if (need <= c->queue_cap) {
		return 0;
	}
	cap = next_cap(c->queue_cap, need);
	grown = realloc(c->queue, cap);
	if (!grown) {
		return -1;
	}
	c->queue = grown;
	c->queue_cap = cap;
	return 0;
}

static void queue_drop(struct gui_child *c)
{
	c->queue_off = c->queue_len = 0;
	queue_compact(c);
}

static ssize_t write_queued(struct gui_child *c)
{
	return c->in_fd < 0 ? -1
			    : write(c->in_fd, c->queue + c->queue_off,
				  c->queue_len - c->queue_off);
}

static void queue_trim_empty(struct gui_child *c)
{
	if (c->queue_off == c->queue_len) {
		queue_compact(c);
	}
}

long gui_child_flush(struct gui_child *c)
{
	while (c->queue_off < c->queue_len) {
		ssize_t n = write_queued(c);

		if (n < 0 && errno == EINTR) {
			continue;
		}
		if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
			break;
		}
		if (n <= 0) {
			queue_drop(c);
			return -1;
		}
		c->queue_off += (size_t)n;
	}
	queue_trim_empty(c);
	return (long)(c->queue_len - c->queue_off);
}

static int queue_append(struct gui_child *c, const void *data, size_t n)
{
	if (n == 0) {
		return 0;
	}
	if (queue_grow(c, n) != 0) {
		return -1;
	}
	memcpy(c->queue + c->queue_len, data, n);
	c->queue_len += n;
	return 0;
}

int gui_child_write(struct gui_child *c, const void *data, size_t n)
{
	if (queue_append(c, data, n) != 0) {
		return -1;
	}
	(void)gui_child_flush(c);
	return 0;
}

ssize_t gui_child_read(struct gui_child *c, void *buf, size_t n)
{
	ssize_t got;

	do {
		got = read(c->out_fd, buf, n);
	} while (got < 0 && errno == EINTR);
	if (got > 0) {
		return got;
	}
	if (got < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
		return 0;
	}
	return -1;
}

static void keep_tail(struct gui_child *c, const char *data, size_t n)
{
	if (n >= sizeof(c->err_tail)) {
		data += n - sizeof(c->err_tail);
		n = sizeof(c->err_tail);
		c->err_len = 0;
	} else if (c->err_len + n > sizeof(c->err_tail)) {
		size_t drop = c->err_len + n - sizeof(c->err_tail);

		memmove(c->err_tail, c->err_tail + drop, c->err_len - drop);
		c->err_len -= drop;
	}
	memcpy(c->err_tail + c->err_len, data, n);
	c->err_len += n;
}

bool gui_child_pump_stderr(struct gui_child *c)
{
	char buf[1024];
	ssize_t n;

	for (;;) {
		n = read(c->err_fd, buf, sizeof(buf));
		if (n > 0) {
			keep_tail(c, buf, (size_t)n);
		} else if (n < 0 && errno == EINTR) {
			continue;
		} else {
			return n < 0
			    && (errno == EAGAIN || errno == EWOULDBLOCK);
		}
	}
}

bool gui_child_reap(struct gui_child *c, bool block)
{
	pid_t got;

	if (c->exited) {
		return true;
	}
	do {
		got = waitpid(c->pid, &c->status, block ? 0 : WNOHANG);
	} while (got < 0 && errno == EINTR);
	c->exited = got == c->pid;
	return c->exited;
}

void gui_child_describe_exit(const struct gui_child *c, char *out, size_t size)
{
	if (WIFSIGNALED(c->status)) {
		snprintf(out, size, "kg was killed by signal %d",
		    WTERMSIG(c->status));
	} else {
		snprintf(out, size, "kg exited with status %d",
		    WEXITSTATUS(c->status));
	}
}

void gui_child_close(struct gui_child *c)
{
	if (c->in_fd >= 0) {
		close(c->in_fd);
	}
	if (c->out_fd >= 0) {
		close(c->out_fd);
	}
	if (c->err_fd >= 0) {
		close(c->err_fd);
	}
	c->in_fd = c->out_fd = c->err_fd = -1;
	if (c->pid > 0 && !c->exited) {
		kill(c->pid, SIGTERM);
		gui_child_reap(c, true);
	}
	free(c->queue);
	c->queue = NULL;
	c->queue_len = c->queue_off = c->queue_cap = 0;
}
