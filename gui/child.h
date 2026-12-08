#ifndef KG_GUI_CHILD_H
#define KG_GUI_CHILD_H

/* child.h -- the `kg -G` process on pipes.
 *
 * kg-gui spawns kg with its stdin and stdout on pipes and keeps both
 * non-blocking: a large paste must never wait for a full pipe while kg
 * waits for the GUI to read its frame.  Writes are queued and flushed
 * when the toolkit says the pipe is writable; the child's stderr is kept
 * (last GUI_CHILD_STDERR_MAX bytes) for the "kg exited" banner.
 *
 * Two implementations behind one set of calls: gui/child.c (POSIX, pipes and
 * posix_spawn) and gui/win32/child.c (Windows, below).  On Windows anonymous
 * pipes cannot be non-blocking, so a reader thread per output pipe and a
 * writer thread for stdin do the blocking calls, and the UI thread is woken
 * by one posted message (gui_child_set_notify()) and then asks the same
 * questions as on POSIX.
 *
 * Self-contained so `make header-check` can compile it on its own. */

#include <stddef.h>
#ifdef _WIN32
#include <windows.h>

typedef SSIZE_T ssize_t;
#else
#include <sys/types.h>
#endif

#define GUI_CHILD_STDERR_MAX 4096

#ifdef _WIN32
/* Bytes of kg's output held for the UI thread before the reader thread
 * waits: the pipe's own back-pressure takes over from there. */
#define GUI_CHILD_OUT_MAX ((size_t)4 * 1024 * 1024)

struct gui_child {
	HANDLE process, in_w, out_r, err_r;
	HANDLE th_in, th_out, th_err;
	CRITICAL_SECTION lock; /* everything below */
	CONDITION_VARIABLE room; /* out_q has space, or we are stopping */
	CONDITION_VARIABLE work; /* queue has bytes, or we are stopping */
	char *out_q; /* kg's stdout, read ahead by its thread */
	size_t out_len, out_off, out_cap;
	bool out_eof;
	char *queue; /* bytes not yet written to kg's stdin */
	size_t queue_len, queue_off, queue_cap;
	bool open; /* the lock exists; close once */
	bool in_broken, stopping, wake_pending;
	char err_tail[GUI_CHILD_STDERR_MAX];
	size_t err_len;
	bool err_eof;
	bool exited;
	int status; /* exit code once exited */
};

/* The window and message the threads post when there is something to look
 * at (new output, end of output, a broken stdin).  One message is
 * outstanding at a time: gui_child_ack() lets the next one through, and
 * the handler then reads everything. */
void gui_child_set_notify(HWND hwnd, UINT message);
void gui_child_ack(struct gui_child *c);

/* kg's stderr tail, copied under the lock. */
size_t gui_child_copy_err(struct gui_child *c, char *out, size_t size);

/* UTF-8 <-> UTF-16, malloc'd; NULL on failure. */
wchar_t *gui_utf8_to_wide(const char *text);
char *gui_wide_to_utf8(const wchar_t *text);
#else
struct gui_child {
	pid_t pid;
	int in_fd; /* kg's stdin, non-blocking */
	int out_fd; /* kg's stdout, non-blocking */
	int err_fd; /* kg's stderr, non-blocking */
	char *queue; /* bytes not yet accepted by in_fd */
	size_t queue_len, queue_off, queue_cap;
	char err_tail[GUI_CHILD_STDERR_MAX];
	size_t err_len;
	bool exited;
	int status; /* wait status once exited */
};
#endif

/* Where kg is: $KG_GUI_KG, else `kg` (`kg.exe`) beside this executable, else
 * "kg" ("kg.exe"), found through PATH by spawn.  UTF-8.  Always NUL-terminated
 * within `size`. */
void gui_child_find_kg(char *out, size_t size);

/* Spawn `kg -G args...`.  `args` is NULL-terminated and may be NULL.  The
 * environment is inherited, with TERM=xterm-256color supplied if unset.
 * 0 on success, -1 with errno set. */
int gui_child_spawn(struct gui_child *c, const char *kg, char *const *args);

/* Queue bytes for kg's stdin and write what the pipe takes.  -1 only when
 * the queue cannot grow. */
int gui_child_write(struct gui_child *c, const void *data, size_t n);

/* Write queued bytes while the pipe accepts them; returns bytes still
 * queued, or -1 when the pipe is gone. */
long gui_child_flush(struct gui_child *c);

/* Read what kg's stdout has: bytes read, 0 when there is nothing now, -1
 * at end of file or on error. */
ssize_t gui_child_read(struct gui_child *c, void *buf, size_t n);

/* Drain stderr into the tail buffer; false once it is at end of file. */
bool gui_child_pump_stderr(struct gui_child *c);

/* Reap without blocking (or, with `block`, wait).  True once exited. */
bool gui_child_reap(struct gui_child *c, bool block);

/* Describe the exit in a sentence ("kg exited with status 1", "kg was
 * killed by signal 11"). */
void gui_child_describe_exit(const struct gui_child *c, char *out, size_t size);

/* Close the pipes and free the queue; kills a child still running. */
void gui_child_close(struct gui_child *c);

#endif /* KG_GUI_CHILD_H */
