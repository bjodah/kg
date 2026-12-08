/* child.c -- see gui/child.h.  The Windows half: CreateProcessW with an
 * explicit handle list, and a thread per pipe so nothing on the UI thread
 * ever blocks.  Compiled in place of gui/child.c by build-windows.ps1. */

#include "child.h"

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define WRITE_SLICE 65536

static HWND notify_hwnd;
static UINT notify_message;

void gui_child_set_notify(HWND hwnd, UINT message)
{
	notify_hwnd = hwnd;
	notify_message = message;
}

/* ---- text conversion -------------------------------------------------- */

wchar_t *gui_utf8_to_wide(const char *text)
{
	int n = MultiByteToWideChar(CP_UTF8, 0, text, -1, NULL, 0);
	wchar_t *wide = n > 0 ? malloc((size_t)n * sizeof(*wide)) : NULL;

	if (wide && MultiByteToWideChar(CP_UTF8, 0, text, -1, wide, n) <= 0) {
		free(wide);
		return NULL;
	}
	return wide;
}

char *gui_wide_to_utf8(const wchar_t *text)
{
	int n = WideCharToMultiByte(CP_UTF8, 0, text, -1, NULL, 0, NULL, NULL);
	char *utf8 = n > 0 ? malloc((size_t)n) : NULL;

	if (utf8
	    && WideCharToMultiByte(CP_UTF8, 0, text, -1, utf8, n, NULL, NULL)
		<= 0) {
		free(utf8);
		return NULL;
	}
	return utf8;
}

/* ---- finding kg ------------------------------------------------------- */

static bool kg_beside_self(char *out, size_t size)
{
	wchar_t path[MAX_PATH * 2];
	DWORD n = GetModuleFileNameW(NULL, path, ARRAYSIZE(path) - 8);
	wchar_t *slash;
	char *utf8;

	if (n == 0 || n >= ARRAYSIZE(path) - 8) {
		return false;
	}
	slash = wcsrchr(path, L'\\');
	if (!slash) {
		return false;
	}
	wcscpy(slash + 1, L"kg.exe");
	if (GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES) {
		return false;
	}
	utf8 = gui_wide_to_utf8(path);
	if (!utf8) {
		return false;
	}
	snprintf(out, size, "%s", utf8);
	free(utf8);
	return true;
}

void gui_child_find_kg(char *out, size_t size)
{
	wchar_t env[MAX_PATH * 2];
	DWORD n = GetEnvironmentVariableW(L"KG_GUI_KG", env, ARRAYSIZE(env));
	char *utf8;

	if (n > 0 && n < ARRAYSIZE(env) && (utf8 = gui_wide_to_utf8(env))) {
		snprintf(out, size, "%s", utf8);
		free(utf8);
		return;
	}
	if (!kg_beside_self(out, size)) {
		snprintf(out, size, "kg.exe");
	}
}

/* ---- the command line ------------------------------------------------- */

/* One argument quoted for CommandLineToArgvW's rules: backslashes only
 * matter in front of a quote. */
static size_t quote_arg(const wchar_t *arg, wchar_t *out)
{
	size_t w = 0, slashes = 0;

	out[w++] = L'"';
	for (; *arg; arg++) {
		if (*arg == L'\\') {
			slashes++;
			out[w++] = *arg;
			continue;
		}
		if (*arg == L'"') {
			for (; slashes > 0; slashes--) {
				out[w++] = L'\\';
			}
			out[w++] = L'\\';
		}
		slashes = 0;
		out[w++] = *arg;
	}
	for (; slashes > 0; slashes--) {
		out[w++] = L'\\';
	}
	out[w++] = L'"';
	return w;
}

static bool append_arg(wchar_t *line, size_t *w, const char *arg)
{
	wchar_t *wide = gui_utf8_to_wide(arg);
	size_t n;

	if (!wide) {
		return false;
	}
	n = quote_arg(wide, line + *w);
	free(wide);
	line[*w + n] = L' ';
	*w += n + 1;
	return true;
}

static bool append_all_args(wchar_t *line, const char *kg, char *const *args)
{
	size_t w = 0, i;

	if (!append_arg(line, &w, kg) || !append_arg(line, &w, "-G")) {
		return false;
	}
	for (i = 0; args && args[i]; i++) {
		if (!append_arg(line, &w, args[i])) {
			return false;
		}
	}
	line[w - 1] = L'\0';
	return true;
}

/* "kg" -G args...: every character can grow to two, plus quotes and the
 * separator. */
static wchar_t *build_command_line(const char *kg, char *const *args)
{
	size_t cap = 2 * strlen(kg) + 16, i;
	wchar_t *line;

	for (i = 0; args && args[i]; i++) {
		cap += 2 * strlen(args[i]) + 4;
	}
	line = malloc(cap * sizeof(*line));
	if (!line) {
		return NULL;
	}
	if (!append_all_args(line, kg, args)) {
		free(line);
		return NULL;
	}
	return line;
}

/* ---- spawning --------------------------------------------------------- */

static bool make_pipe(HANDLE *parent, HANDLE *child, bool parent_reads)
{
	SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, TRUE };
	HANDLE r, w;

	if (!CreatePipe(&r, &w, &sa, 0)) {
		return false;
	}
	*parent = parent_reads ? r : w;
	*child = parent_reads ? w : r;
	/* Only the child's end may be inherited. */
	return SetHandleInformation(*parent, HANDLE_FLAG_INHERIT, 0) != 0;
}

static void close_handle(HANDLE *h)
{
	if (*h && *h != INVALID_HANDLE_VALUE) {
		CloseHandle(*h);
	}
	*h = NULL;
}

/* CreateProcessW with exactly three inheritable handles, so nothing else
 * of ours leaks into kg (or into what kg starts). */
static bool create_kg(wchar_t *line, HANDLE std[3], PROCESS_INFORMATION *pi)
{
	STARTUPINFOEXW si = { .StartupInfo = { .cb = sizeof(si) } };
	SIZE_T size = 0;
	bool ok = false;

	InitializeProcThreadAttributeList(NULL, 1, 0, &size);
	si.lpAttributeList = malloc(size);
	if (!si.lpAttributeList
	    || !InitializeProcThreadAttributeList(
		si.lpAttributeList, 1, 0, &size)) {
		free(si.lpAttributeList);
		return false;
	}
	si.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
	si.StartupInfo.hStdInput = std[0];
	si.StartupInfo.hStdOutput = std[1];
	si.StartupInfo.hStdError = std[2];
	if (UpdateProcThreadAttribute(si.lpAttributeList, 0,
		PROC_THREAD_ATTRIBUTE_HANDLE_LIST, std, 3 * sizeof(HANDLE),
		NULL, NULL)) {
		ok = CreateProcessW(NULL, line, NULL, NULL, TRUE,
			 CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT, NULL,
			 NULL, &si.StartupInfo, pi)
		    != 0;
	}
	DeleteProcThreadAttributeList(si.lpAttributeList);
	free(si.lpAttributeList);
	return ok;
}

/* ---- the threads ------------------------------------------------------ */

/* Post the wake-up message unless one is already on its way.  Lock held. */
static void wake_locked(struct gui_child *c)
{
	if (!c->wake_pending && notify_hwnd) {
		c->wake_pending = true;
		PostMessageW(notify_hwnd, notify_message, 0, 0);
	}
}

void gui_child_ack(struct gui_child *c)
{
	EnterCriticalSection(&c->lock);
	c->wake_pending = false;
	LeaveCriticalSection(&c->lock);
}

static size_t next_cap(size_t cur, size_t need)
{
	size_t bigger = cur ? cur : 16384;

	while (bigger < need) {
		if (bigger > SIZE_MAX / 2) {
			return need;
		}
		bigger *= 2;
	}
	return bigger;
}

static bool grow(char **buf, size_t *cap, size_t need)
{
	size_t bigger;
	char *grown;

	if (need <= *cap) {
		return true;
	}
	bigger = next_cap(*cap, need);
	grown = realloc(*buf, bigger);
	if (!grown) {
		return false;
	}
	*buf = grown;
	*cap = bigger;
	return true;
}

static void compact_buf(char **buf, size_t *off, size_t *len, size_t *cap)
{
	if (*off == *len) {
		*off = *len = 0;
		if (*cap > 65536) {
			free(*buf);
			*buf = NULL;
			*cap = 0;
		}
		return;
	}
	if (*off > 0) {
		size_t left = *len - *off;

		memmove(*buf, *buf + *off, left);
		*off = 0;
		*len = left;
	}
}

static bool append_buf(char **buf, size_t *off, size_t *len, size_t *cap,
    const void *data, size_t n)
{
	if (n == 0) {
		return true;
	}
	compact_buf(buf, off, len, cap);
	if (n > SIZE_MAX - *len || !grow(buf, cap, *len + n)) {
		return false;
	}
	memcpy(*buf + *len, data, n);
	*len += n;
	return true;
}

/* Append what kg wrote, waiting while the UI thread is far behind. */
static bool out_put(struct gui_child *c, const char *data, size_t n)
{
	bool ok = false;

	EnterCriticalSection(&c->lock);
	while (c->out_len - c->out_off >= GUI_CHILD_OUT_MAX && !c->stopping) {
		SleepConditionVariableCS(&c->room, &c->lock, INFINITE);
	}
	if (!c->stopping) {
		ok = append_buf(
		    &c->out_q, &c->out_off, &c->out_len, &c->out_cap, data, n);
		if (ok) {
			wake_locked(c);
		}
	}
	LeaveCriticalSection(&c->lock);
	return ok;
}

static DWORD WINAPI out_thread(LPVOID arg)
{
	struct gui_child *c = arg;
	char buf[16384];
	DWORD got;

	while (ReadFile(c->out_r, buf, sizeof(buf), &got, NULL) && got > 0) {
		if (!out_put(c, buf, got)) {
			break;
		}
	}
	EnterCriticalSection(&c->lock);
	c->out_eof = true;
	wake_locked(c);
	LeaveCriticalSection(&c->lock);
	return 0;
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

static DWORD WINAPI err_thread(LPVOID arg)
{
	struct gui_child *c = arg;
	char buf[1024];
	DWORD got;

	while (ReadFile(c->err_r, buf, sizeof(buf), &got, NULL) && got > 0) {
		EnterCriticalSection(&c->lock);
		keep_tail(c, buf, got);
		LeaveCriticalSection(&c->lock);
	}
	EnterCriticalSection(&c->lock);
	c->err_eof = true;
	LeaveCriticalSection(&c->lock);
	return 0;
}

/* Take up to WRITE_SLICE bytes off the queue, waiting for some.  Returns
 * the count, 0 when we are stopping. */
static size_t take_queued(struct gui_child *c, char *slice)
{
	size_t n = 0;

	EnterCriticalSection(&c->lock);
	while (c->queue_off == c->queue_len && !c->stopping) {
		SleepConditionVariableCS(&c->work, &c->lock, INFINITE);
	}
	if (!c->stopping) {
		n = c->queue_len - c->queue_off;
		n = n < WRITE_SLICE ? n : WRITE_SLICE;
		memcpy(slice, c->queue + c->queue_off, n);
		c->queue_off += n;
	}
	LeaveCriticalSection(&c->lock);
	return n;
}

static bool write_all_pipe(HANDLE h, const char *buf, size_t n)
{
	size_t off = 0;

	while (off < n) {
		DWORD done = 0;

		if (!WriteFile(h, buf + off, (DWORD)(n - off), &done, NULL)
		    || done == 0) {
			return false;
		}
		off += done;
	}
	return true;
}

static DWORD WINAPI in_thread(LPVOID arg)
{
	struct gui_child *c = arg;
	char *slice = malloc(WRITE_SLICE);
	size_t n;

	while (slice && (n = take_queued(c, slice)) > 0) {
		if (!write_all_pipe(c->in_w, slice, n)) {
			break;
		}
	}
	free(slice);
	EnterCriticalSection(&c->lock);
	c->in_broken = true;
	wake_locked(c);
	LeaveCriticalSection(&c->lock);
	return 0;
}

static bool start_threads(struct gui_child *c)
{
	c->th_out = CreateThread(NULL, 0, out_thread, c, 0, NULL);
	c->th_err = CreateThread(NULL, 0, err_thread, c, 0, NULL);
	c->th_in = CreateThread(NULL, 0, in_thread, c, 0, NULL);
	return c->th_out && c->th_err && c->th_in;
}

int gui_child_spawn(struct gui_child *c, const char *kg, char *const *args)
{
	HANDLE std[3] = { NULL, NULL, NULL };
	wchar_t *line = build_command_line(kg, args);
	PROCESS_INFORMATION pi;
	bool ok;

	memset(c, 0, sizeof(*c));
	InitializeCriticalSection(&c->lock);
	c->open = true;
	InitializeConditionVariable(&c->room);
	InitializeConditionVariable(&c->work);
	ok = line && make_pipe(&c->in_w, &std[0], false)
	    && make_pipe(&c->out_r, &std[1], true)
	    && make_pipe(&c->err_r, &std[2], true) && create_kg(line, std, &pi);
	free(line);
	close_handle(&std[0]);
	close_handle(&std[1]);
	close_handle(&std[2]);
	if (!ok) {
		errno = ENOENT;
		gui_child_close(c);
		return -1;
	}
	CloseHandle(pi.hThread);
	c->process = pi.hProcess;
	if (!start_threads(c)) {
		errno = EAGAIN;
		gui_child_close(c);
		return -1;
	}
	return 0;
}

/* ---- talking to kg ---------------------------------------------------- */

static bool queue_put_locked(struct gui_child *c, const void *data, size_t n)
{
	if (c->in_broken || c->stopping) {
		return false;
	}
	if (!append_buf(&c->queue, &c->queue_off, &c->queue_len, &c->queue_cap,
		data, n)) {
		return false;
	}
	if (n > 0) {
		WakeConditionVariable(&c->work);
	}
	return true;
}

int gui_child_write(struct gui_child *c, const void *data, size_t n)
{
	bool ok;

	EnterCriticalSection(&c->lock);
	ok = queue_put_locked(c, data, n);
	LeaveCriticalSection(&c->lock);
	return ok ? 0 : -1;
}

long gui_child_flush(struct gui_child *c)
{
	long left;

	EnterCriticalSection(&c->lock);
	left = c->in_broken ? -1 : (long)(c->queue_len - c->queue_off);
	LeaveCriticalSection(&c->lock);
	return left;
}

ssize_t gui_child_read(struct gui_child *c, void *buf, size_t n)
{
	ssize_t got = 0;

	EnterCriticalSection(&c->lock);
	if (c->out_len > c->out_off) {
		got = (ssize_t)(c->out_len - c->out_off);
		got = got < (ssize_t)n ? got : (ssize_t)n;
		memcpy(buf, c->out_q + c->out_off, (size_t)got);
		c->out_off += (size_t)got;
		WakeConditionVariable(&c->room);
	} else if (c->out_eof) {
		got = -1;
	}
	LeaveCriticalSection(&c->lock);
	return got;
}

bool gui_child_pump_stderr(struct gui_child *c)
{
	bool open;

	EnterCriticalSection(&c->lock);
	open = !c->err_eof;
	LeaveCriticalSection(&c->lock);
	return open;
}

static size_t copy_err_locked(struct gui_child *c, char *out, size_t size)
{
	size_t n;

	if (size == 0) {
		return 0;
	}
	n = c->err_len < size - 1 ? c->err_len : size - 1;
	memcpy(out, c->err_tail + c->err_len - n, n);
	out[n] = '\0';
	return n;
}

size_t gui_child_copy_err(struct gui_child *c, char *out, size_t size)
{
	size_t n;

	EnterCriticalSection(&c->lock);
	n = copy_err_locked(c, out, size);
	LeaveCriticalSection(&c->lock);
	return n;
}

/* ---- the end ---------------------------------------------------------- */

bool gui_child_reap(struct gui_child *c, bool block)
{
	DWORD code = 0;

	if (c->exited) {
		return true;
	}
	if (!c->process
	    || WaitForSingleObject(c->process, block ? INFINITE : 0)
		!= WAIT_OBJECT_0) {
		return false;
	}
	GetExitCodeProcess(c->process, &code);
	c->status = (int)code;
	c->exited = true;
	return true;
}

void gui_child_describe_exit(const struct gui_child *c, char *out, size_t size)
{
	if ((unsigned)c->status >= 0xC0000000u) {
		snprintf(out, size, "kg crashed (exception 0x%08X)",
		    (unsigned)c->status);
	} else {
		snprintf(out, size, "kg exited with status %d", c->status);
	}
}

/* Wait for a thread to see the pipes close, then give up on it. */
static void join_thread(HANDLE *th)
{
	if (*th && WaitForSingleObject(*th, 1000) != WAIT_OBJECT_0) {
		CancelSynchronousIo(*th);
		WaitForSingleObject(*th, 1000);
	}
	close_handle(th);
}

void gui_child_close(struct gui_child *c)
{
	if (!c->open) {
		return;
	}
	c->open = false;
	EnterCriticalSection(&c->lock);
	c->stopping = true;
	WakeAllConditionVariable(&c->room);
	WakeAllConditionVariable(&c->work);
	LeaveCriticalSection(&c->lock);
	if (c->process && !gui_child_reap(c, false)) {
		TerminateProcess(c->process, 1);
		gui_child_reap(c, true);
	}
	/* kg's ends of the pipes are gone with it, so its readers see EOF. */
	join_thread(&c->th_in);
	join_thread(&c->th_out);
	join_thread(&c->th_err);
	close_handle(&c->in_w);
	close_handle(&c->out_r);
	close_handle(&c->err_r);
	close_handle(&c->process);
	free(c->queue);
	free(c->out_q);
	c->queue = c->out_q = NULL;
	c->queue_len = c->queue_off = c->queue_cap = 0;
	c->out_len = c->out_off = c->out_cap = 0;
	DeleteCriticalSection(&c->lock);
}
