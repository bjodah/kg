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
 * POSIX only so far; the Win32 half (CreateProcessW with a handle list,
 * reader and writer threads) is not written.
 *
 * Self-contained so `make header-check` can compile it on its own. */

#include <stddef.h>
#include <sys/types.h>

#define GUI_CHILD_STDERR_MAX 4096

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

/* Where kg is: $KG_GUI_KG, else `kg` beside this executable, else "kg"
 * (found through PATH by spawn).  Always NUL-terminated within `size`. */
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
