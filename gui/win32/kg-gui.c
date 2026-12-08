/* kg-gui.c -- the Win32 front end: window, GDI text, input, clipboard.
 *
 * Everything that can be toolkit-free lives in the gui/ sources (the VT
 * grid, key and mouse encodings, gui.conf) and in gui/win32/child.c (kg on
 * pipes, with threads); this file only connects those to Win32.  Plain C23
 * and GDI (ClearType): DirectWrite's headers are C++ only.
 * doc/plans/2026-12-08-kg-gui.md section 2.3.  One window per process, so
 * the state is one file-scope struct. */

#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif
#include <windows.h>
#include <windowsx.h>

#include <shellapi.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "base64.h"
#include "child.h"
#include "config.h"
#include "keys.h"
#include "pointer.h"
#include "vtgrid.h"

#ifndef KG_VERSION_STRING
#define KG_VERSION_STRING "unknown"
#endif

#define WM_KG_WAKE (WM_APP + 1)
#define WM_KG_BANNER (WM_APP + 2)
#define TIMER_FRAME 1
#define TIMER_EXIT 2
/* A frame that has not finished (?25l without ?25h) is painted anyway
 * after this long, so a stalled kg cannot freeze the window. */
#define FRAME_TIMEOUT_MS 50
#define EXIT_RECHECK_MS 50
#define EXIT_RECHECK_MAX 40
#define CLIPBOARD_MAX ((size_t)8 * 1024 * 1024)
#define READ_CHUNK 65536
#define READS_PER_WAKE 16
#define ICON_RESOURCE 1
#define CELL_TEXT_MAX 32
#define MAX(a, b) ((a) > (b) ? (a) : (b))

struct app {
	HINSTANCE inst;
	HWND hwnd;
	struct gui_config cfg;
	struct vt_grid grid;
	struct gui_child child;
	char **args; /* NULL-terminated, forwarded to kg -G */
	bool child_live, quit_sent, altgr_text, frame_timer;
	int exit_tries;

	HFONT font, font_bold;
	UINT dpi;
	int cell_w, cell_h; /* device pixels */
	HDC mem;
	HBITMAP back, back_old;
	int back_w, back_h;
	int cur_x, cur_y;
	bool cur_vis;

	int mx, my; /* last pointer position, client pixels */
	int held; /* button held, or -1 */
	int wheel_x, wheel_y; /* accumulated wheel delta */
	DWORD clip_seq; /* GetClipboardSequenceNumber() last agreed with */
	char *clip_cache; /* last clipboard text exchanged with kg */
	wchar_t high_surrogate;
	char banner[GUI_CHILD_STDERR_MAX + 256];
};

static struct app app = { .held = -1, .dpi = 96 };

static void start_child(void);

/* ---- sending to kg ---------------------------------------------------- */

static void send_bytes(const void *data, size_t n)
{
	if (app.child_live && n > 0) {
		(void)gui_child_write(&app.child, data, n);
	}
}

static void send_size(void)
{
	char buf[48];
	int n = snprintf(
	    buf, sizeof(buf), "\x1b[8;%d;%dt", app.grid.rows, app.grid.cols);

	send_bytes(buf, (size_t)n);
}

/* ---- colours and font ------------------------------------------------- */

static COLORREF rgb_of(uint32_t rgb)
{
	return RGB((rgb >> 16) & 255, (rgb >> 8) & 255, rgb & 255);
}

static uint32_t blend(uint32_t a, uint32_t b)
{
	uint32_t r = (((a >> 16) & 255) + ((b >> 16) & 255)) / 2;
	uint32_t g = (((a >> 8) & 255) + ((b >> 8) & 255)) / 2;
	uint32_t l = ((a & 255) + (b & 255)) / 2;

	return (r << 16) | (g << 8) | l;
}

/* gui.conf's "Monospace" is the default on every platform; here that is
 * Consolas, which every supported Windows has. */
static void face_name(wchar_t *out, size_t count)
{
	wchar_t *wide = NULL;

	if (strcmp(app.cfg.font, "Monospace") != 0) {
		wide = gui_utf8_to_wide(app.cfg.font);
	}
	wcsncpy(out, wide ? wide : L"Consolas", count - 1);
	out[count - 1] = L'\0';
	free(wide);
}

static HFONT make_font(int weight)
{
	LOGFONTW lf = { 0 };

	lf.lfHeight = -(LONG)(app.cfg.font_size * app.dpi / 72.0 + 0.5);
	lf.lfWeight = weight;
	lf.lfCharSet = DEFAULT_CHARSET;
	lf.lfQuality = CLEARTYPE_QUALITY;
	lf.lfPitchAndFamily = FIXED_PITCH | FF_MODERN;
	face_name(lf.lfFaceName, ARRAYSIZE(lf.lfFaceName));
	return CreateFontIndirectW(&lf);
}

/* Cell metrics from the regular face, in whole device pixels. */
static void measure_cell(void)
{
	TEXTMETRICW tm;
	SIZE size = { 0, 0 };
	HGDIOBJ old = SelectObject(app.mem, app.font);

	GetTextMetricsW(app.mem, &tm);
	GetTextExtentPoint32W(app.mem, L"0", 1, &size);
	SelectObject(app.mem, old);
	app.cell_w = size.cx > 0 ? size.cx : tm.tmAveCharWidth;
	app.cell_h = tm.tmHeight + tm.tmExternalLeading;
	if (app.cell_w < 1 || app.cell_h < 1) {
		app.cell_w = 8;
		app.cell_h = 16;
	}
}

static void apply_font(void)
{
	if (app.font) {
		/* Deselect before deleting: GDI refuses to delete a font
		 * still selected into a DC. */
		SelectObject(app.mem, GetStockObject(SYSTEM_FONT));
		DeleteObject(app.font);
		DeleteObject(app.font_bold);
	}
	app.font = make_font(FW_NORMAL);
	app.font_bold = make_font(FW_BOLD);
	measure_cell();
}

/* ---- painting --------------------------------------------------------- */

struct pen {
	uint32_t fg, bg;
};

static struct pen cell_pen(const struct vt_cell *c, bool invert)
{
	struct pen p = { app.cfg.foreground, app.cfg.background };

	if (c->fg) {
		p.fg = app.cfg.palette[(c->fg - 1) % GUI_PALETTE_SIZE];
	}
	if (c->attrs & VT_DIM) {
		p.fg = blend(p.fg, p.bg);
	}
	if (((c->attrs & VT_REVERSE) != 0) != invert) {
		uint32_t t = p.fg;

		p.fg = p.bg;
		p.bg = t;
	}
	return p;
}

static void fill_rect(HDC dc, const RECT *rc, uint32_t rgb)
{
	SetBkColor(dc, rgb_of(rgb));
	ExtTextOutW(dc, rc->left, rc->top, ETO_OPAQUE, rc, NULL, 0, NULL);
}

static void draw_cell(HDC dc, int row, int col, bool invert)
{
	const struct vt_cell *c = vt_grid_cell(&app.grid, row, col);
	struct pen p = cell_pen(c, invert);
	int span = c->wide == VT_WIDE_HEAD ? 2 : 1;
	RECT rc = { col * app.cell_w, row * app.cell_h,
		(col + span) * app.cell_w, (row + 1) * app.cell_h };
	wchar_t text[CELL_TEXT_MAX];
	int n = 0;

	if (c->wide == VT_WIDE_TAIL) {
		return;
	}
	if (c->len) {
		n = MultiByteToWideChar(
		    CP_UTF8, 0, c->text, c->len, text, ARRAYSIZE(text));
	}
	if (invert) {
		p.bg = app.cfg.cursor;
		p.fg = app.cfg.background;
	}
	SelectObject(dc, (c->attrs & VT_BOLD) ? app.font_bold : app.font);
	SetTextColor(dc, rgb_of(p.fg));
	SetBkColor(dc, rgb_of(p.bg));
	ExtTextOutW(
	    dc, rc.left, rc.top, ETO_OPAQUE | ETO_CLIPPED, &rc, text, n, NULL);
	if (c->attrs & VT_UNDERLINE) {
		rc.top = rc.bottom - 1;
		fill_rect(dc, &rc, p.fg);
	}
}

static void draw_row(HDC dc, int row)
{
	struct vt_grid *g = &app.grid;
	RECT margin = { g->cols * app.cell_w, row * app.cell_h, app.back_w,
		(row + 1) * app.cell_h };
	int col;

	for (col = 0; col < g->cols; col++) {
		draw_cell(dc, row, col,
		    g->cursor_visible && row == g->cy && col == g->cx);
	}
	if (margin.right > margin.left) {
		fill_rect(dc, &margin, app.cfg.background);
	}
}

static void mark_row_dirty(int row)
{
	if (row >= 0 && row < app.grid.rows) {
		app.grid.dirty[row] = 1;
	}
}

/* The cursor is painted into its cell, so moving or hiding it dirties the
 * row it left. */
static void note_cursor(void)
{
	struct vt_grid *g = &app.grid;

	if (g->cx != app.cur_x || g->cy != app.cur_y
	    || g->cursor_visible != app.cur_vis) {
		mark_row_dirty(app.cur_y);
		mark_row_dirty(g->cy);
	}
	app.cur_x = g->cx;
	app.cur_y = g->cy;
	app.cur_vis = g->cursor_visible;
}

static void render_dirty(void)
{
	int row;

	if (!app.back) {
		return;
	}
	note_cursor();
	for (row = 0; row < app.grid.rows; row++) {
		if (app.grid.dirty[row]) {
			RECT rc = { 0, row * app.cell_h, app.back_w,
				(row + 1) * app.cell_h };

			draw_row(app.mem, row);
			InvalidateRect(app.hwnd, &rc, FALSE);
		}
	}
	vt_grid_clear_dirty(&app.grid);
}

static void paint_window(void)
{
	PAINTSTRUCT ps;
	HDC dc = BeginPaint(app.hwnd, &ps);
	RECT *r = &ps.rcPaint;

	if (app.back) {
		BitBlt(dc, r->left, r->top, r->right - r->left,
		    r->bottom - r->top, app.mem, r->left, r->top, SRCCOPY);
	}
	EndPaint(app.hwnd, &ps);
}

static void mark_all_dirty(void)
{
	memset(app.grid.dirty, 1, (size_t)app.grid.rows);
}

static void new_backbuffer(int w, int h)
{
	HDC win = GetDC(app.hwnd);
	RECT rc = { 0, 0, MAX(w, 1), MAX(h, 1) };

	if (app.back) {
		SelectObject(app.mem, app.back_old);
		DeleteObject(app.back);
	}
	app.back_w = rc.right;
	app.back_h = rc.bottom;
	app.back = CreateCompatibleBitmap(win, rc.right, rc.bottom);
	app.back_old = SelectObject(app.mem, app.back);
	ReleaseDC(app.hwnd, win);
	fill_rect(app.mem, &rc, app.cfg.background);
}

/* ---- clipboard -------------------------------------------------------- */

/* Another process may hold the clipboard for a moment. */
static bool open_clipboard(void)
{
	int tries;

	for (tries = 0; tries < 10; tries++) {
		if (OpenClipboard(app.hwnd)) {
			return true;
		}
		Sleep(10);
	}
	return false;
}

static HGLOBAL finish_block(HGLOBAL mem, wchar_t *dst)
{
	if (!dst) {
		if (mem) {
			GlobalFree(mem);
		}
		return NULL;
	}
	*dst = L'\0';
	GlobalUnlock(mem);
	return mem;
}

/* UTF-8 with LF line ends -> UTF-16 with CRLF, malloc'd, in a movable block
 * ready for SetClipboardData. */
static HGLOBAL clipboard_block(const char *text)
{
	wchar_t *wide = gui_utf8_to_wide(text);
	size_t i, n, extra = 0;
	HGLOBAL mem = NULL;
	wchar_t *dst;

	if (!wide) {
		return NULL;
	}
	n = wcslen(wide);
	for (i = 0; i < n; i++) {
		extra += wide[i] == L'\n' && (i == 0 || wide[i - 1] != L'\r');
	}
	mem = GlobalAlloc(GMEM_MOVEABLE, (n + extra + 1) * sizeof(wchar_t));
	dst = mem ? GlobalLock(mem) : NULL;
	for (i = 0; dst && i < n; i++) {
		if (wide[i] == L'\n' && (i == 0 || wide[i - 1] != L'\r')) {
			*dst++ = L'\r';
		}
		*dst++ = wide[i];
	}
	free(wide);
	return finish_block(mem, dst);
}

static bool clipboard_set(const char *text)
{
	HGLOBAL mem = clipboard_block(text);
	bool ok = false;

	if (!mem) {
		return false;
	}
	if (open_clipboard()) {
		EmptyClipboard();
		ok = SetClipboardData(CF_UNICODETEXT, mem) != NULL;
		CloseClipboard();
	}
	if (!ok) {
		GlobalFree(mem);
	}
	return ok;
}

/* Drop the CR of every CRLF, in place. */
static void strip_cr(char *text)
{
	char *w = text;

	for (; *text; text++) {
		if (!(text[0] == '\r' && text[1] == '\n')) {
			*w++ = *text;
		}
	}
	*w = '\0';
}

/* The clipboard's text as UTF-8 with LF line ends, or NULL. */
static char *clipboard_get(void)
{
	wchar_t *copy = NULL;
	wchar_t *src;
	char *utf8 = NULL;
	HANDLE h;

	if (!IsClipboardFormatAvailable(CF_UNICODETEXT) || !open_clipboard()) {
		return NULL;
	}
	h = GetClipboardData(CF_UNICODETEXT);
	src = h ? GlobalLock(h) : NULL;
	if (src) {
		copy = _wcsdup(src);
		GlobalUnlock(h);
	}
	CloseClipboard();
	if (copy) {
		utf8 = gui_wide_to_utf8(copy);
		free(copy);
	}
	if (utf8) {
		strip_cr(utf8);
	}
	return utf8;
}

/* What kg put on its kill ring, for Windows' clipboard. */
static void clipboard_from_kg(void)
{
	size_t len, i, w = 0;
	unsigned char *clip = vt_grid_take_clipboard(&app.grid, &len);

	if (!clip) {
		return;
	}
	for (i = 0; i < len; i++) { /* NULs cannot go in a C string */
		if (clip[i]) {
			clip[w++] = clip[i];
		}
	}
	clip[w] = '\0';
	if (MultiByteToWideChar(
		CP_UTF8, MB_ERR_INVALID_CHARS, (char *)clip, -1, NULL, 0)
		> 0
	    && clipboard_set((char *)clip)) {
		free(app.clip_cache);
		app.clip_cache = _strdup((char *)clip);
		app.clip_seq = GetClipboardSequenceNumber();
	}
	free(clip);
}

static void send_osc52(const char *text)
{
	size_t len = strlen(text);
	char *b64;
	size_t n;

	if (len == 0 || len > CLIPBOARD_MAX) {
		return;
	}
	b64 = malloc(KG_B64_ENCODED_LEN(len));
	if (!b64) {
		return;
	}
	n = kg_b64_encode((const unsigned char *)text, len, b64);
	send_bytes("\x1b]52;c;", 7);
	send_bytes(b64, n);
	send_bytes("\x1b\\", 2);
	free(b64);
}

/* On focus: if another program changed the clipboard since kg and we last
 * agreed on it, its text goes to kg's kill ring.  The sequence number makes
 * the common case (nothing changed) free of any OpenClipboard. */
static void clipboard_to_kg(void)
{
	DWORD seq = GetClipboardSequenceNumber();
	char *text;

	if (seq == app.clip_seq) {
		return;
	}
	app.clip_seq = seq;
	text = clipboard_get();
	if (text && (!app.clip_cache || strcmp(text, app.clip_cache) != 0)) {
		free(app.clip_cache);
		app.clip_cache = _strdup(text);
		send_osc52(text);
	}
	free(text);
}

/* Strip ESC bytes from pasted text so clipboard content can never forge
 * the bracketed-paste end marker (\x1b[201~) and run editor commands. */
static void send_paste_body(const char *text, size_t len)
{
	const char *p = text, *end = text + len;

	while (p < end) {
		const char *esc = memchr(p, '\x1b', (size_t)(end - p));
		size_t chunk = esc ? (size_t)(esc - p) : (size_t)(end - p);

		if (chunk > 0) {
			send_bytes(p, chunk);
		}
		p = esc ? esc + 1 : end;
	}
}

static void paste_text(void)
{
	char *text = clipboard_get();
	size_t len = text ? strlen(text) : 0;

	if (app.grid.paste_on && len > 0 && len <= CLIPBOARD_MAX) {
		send_bytes("\x1b[200~", 6);
		send_paste_body(text, len);
		send_bytes("\x1b[201~", 6);
	}
	free(text);
}

/* ---- the feed and the child's lifetime -------------------------------- */

static void set_title(void)
{
	wchar_t *wide = gui_utf8_to_wide(app.grid.title);

	SetWindowTextW(app.hwnd, wide ? wide : L"kg");
	free(wide);
}

static void arm_frame_timer(void)
{
	if (!app.frame_timer) {
		app.frame_timer = true;
		SetTimer(app.hwnd, TIMER_FRAME, FRAME_TIMEOUT_MS, NULL);
	}
}

static void cancel_frame_timer(void)
{
	if (app.frame_timer) {
		app.frame_timer = false;
		KillTimer(app.hwnd, TIMER_FRAME);
	}
}

static void after_feed(void)
{
	if (app.grid.title_changed) {
		app.grid.title_changed = false;
		set_title();
	}
	clipboard_from_kg();
	if (app.grid.in_frame) {
		arm_frame_timer();
		return;
	}
	cancel_frame_timer();
	render_dirty();
}

static void stop_child(void)
{
	cancel_frame_timer();
	KillTimer(app.hwnd, TIMER_EXIT);
	app.child_live = false;
	gui_child_close(&app.child);
}

static void show_banner(const char *exit_line)
{
	char tail[GUI_CHILD_STDERR_MAX + 1];

	gui_child_copy_err(&app.child, tail, sizeof(tail));
	snprintf(app.banner, sizeof(app.banner), "kg exited (%s)\n\n%s\n\n%s",
	    exit_line, tail, "Restart kg?");
	PostMessageW(app.hwnd, WM_KG_BANNER, 0, 0);
}

/* kg has gone: a clean exit closes the window, anything else says why. */
static void exited(void)
{
	char line[128];

	KillTimer(app.hwnd, TIMER_EXIT);
	app.child_live = false;
	render_dirty();
	if (app.child.status == 0) {
		DestroyWindow(app.hwnd);
		return;
	}
	gui_child_describe_exit(&app.child, line, sizeof(line));
	show_banner(line);
}

static void recheck_exit(void)
{
	if (gui_child_reap(&app.child, false)) {
		exited();
	} else if (++app.exit_tries > EXIT_RECHECK_MAX) {
		gui_child_reap(&app.child, true);
		exited();
	}
}

static void child_gone(void)
{
	if (!app.child_live || app.exit_tries) {
		return;
	}
	app.exit_tries = 1;
	if (gui_child_reap(&app.child, false)) {
		exited();
		return;
	}
	SetTimer(app.hwnd, TIMER_EXIT, EXIT_RECHECK_MS, NULL);
}

/* Something happened on one of the child's pipes. */
static void on_wake(void)
{
	char buf[READ_CHUNK];
	ssize_t n = 0;
	int i;

	gui_child_ack(&app.child);
	for (i = 0; i < READS_PER_WAKE; i++) {
		n = gui_child_read(&app.child, buf, sizeof(buf));
		if (n <= 0) {
			break;
		}
		vt_grid_feed(&app.grid, buf, (size_t)n);
	}
	after_feed();
	if (n > 0) { /* more may be waiting: no one will post for it */
		PostMessageW(app.hwnd, WM_KG_WAKE, 0, 0);
	} else if (n < 0 || gui_child_flush(&app.child) < 0) {
		child_gone();
	}
}

static void start_child(void)
{
	char kg[4096];

	gui_child_find_kg(kg, sizeof(kg));
	app.exit_tries = 0;
	app.quit_sent = false;
	gui_child_set_notify(app.hwnd, WM_KG_WAKE);
	if (gui_child_spawn(&app.child, kg, app.args) != 0) {
		snprintf(app.banner, sizeof(app.banner),
		    "Could not start %s\n(set KG_GUI_KG to the kg to run)\n\n"
		    "Try again?",
		    kg);
		PostMessageW(app.hwnd, WM_KG_BANNER, 0, 0);
		return;
	}
	app.child_live = true;
	send_size(); /* before anything else: kg waits for it to lay out */
}

static void on_banner(void)
{
	wchar_t *wide = gui_utf8_to_wide(app.banner);
	int answer = MessageBoxW(app.hwnd, wide ? wide : L"kg exited",
	    L"kg-gui", MB_YESNO | MB_ICONERROR);

	free(wide);
	if (answer != IDYES) {
		DestroyWindow(app.hwnd);
		return;
	}
	stop_child();
	vt_grid_resize(&app.grid, app.grid.rows, app.grid.cols);
	mark_all_dirty();
	render_dirty();
	start_child();
}

/* A close request asks kg to quit (C-x C-c) so unsaved buffers get their
 * prompt; kg's exit then closes the window.  A second request, or one with
 * no kg behind the window, closes it for real. */
static void on_close(void)
{
	if (!app.child_live || app.quit_sent) {
		DestroyWindow(app.hwnd);
		return;
	}
	app.quit_sent = true;
	send_bytes("\x18\x03", 2);
}

/* ---- size and scale --------------------------------------------------- */

static void relayout(int w, int h)
{
	int rows, cols;

	if (w <= 0 || h <= 0 || !app.mem) {
		return;
	}
	new_backbuffer(w, h);
	rows = MAX(h / app.cell_h, 1);
	cols = MAX(w / app.cell_w, 1);
	if (rows != app.grid.rows || cols != app.grid.cols) {
		if (vt_grid_resize(&app.grid, rows, cols) != 0) {
			return;
		}
		send_size();
	}
	mark_all_dirty();
	render_dirty();
}

/* The window that gives a 80x24 grid at this DPI. */
static void default_window_size(int *w, int *h)
{
	RECT rc = { 0, 0, 80 * app.cell_w, 24 * app.cell_h };

	AdjustWindowRectExForDpi(&rc, WS_OVERLAPPEDWINDOW, FALSE, 0, app.dpi);
	*w = rc.right - rc.left;
	*h = rc.bottom - rc.top;
}

static void on_dpi_changed(WPARAM wp, LPARAM lp)
{
	const RECT *r = (const RECT *)lp;
	RECT cr;

	app.dpi = HIWORD(wp);
	apply_font();
	SetWindowPos(app.hwnd, NULL, r->left, r->top, r->right - r->left,
	    r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
	GetClientRect(app.hwnd, &cr);
	relayout(cr.right - cr.left, cr.bottom - cr.top);
}

/* ---- keyboard --------------------------------------------------------- */

static bool key_is_down(int vk) { return (GetKeyState(vk) & 0x8000) != 0; }

static unsigned current_mods(void)
{
	return (key_is_down(VK_SHIFT) ? GUI_MOD_SHIFT : 0)
	    | (key_is_down(VK_CONTROL) ? GUI_MOD_CTRL : 0)
	    | (key_is_down(VK_MENU) ? GUI_MOD_ALT : 0);
}

static const struct {
	WORD vk;
	enum gui_named named;
} named_keys[] = {
	{ VK_UP, GUI_KEY_UP },
	{ VK_DOWN, GUI_KEY_DOWN },
	{ VK_LEFT, GUI_KEY_LEFT },
	{ VK_RIGHT, GUI_KEY_RIGHT },
	{ VK_HOME, GUI_KEY_HOME },
	{ VK_END, GUI_KEY_END },
	{ VK_PRIOR, GUI_KEY_PAGE_UP },
	{ VK_NEXT, GUI_KEY_PAGE_DOWN },
	{ VK_INSERT, GUI_KEY_INSERT },
	{ VK_DELETE, GUI_KEY_DELETE },
	{ VK_BACK, GUI_KEY_BACKSPACE },
	{ VK_TAB, GUI_KEY_TAB },
	{ VK_RETURN, GUI_KEY_RETURN },
	{ VK_ESCAPE, GUI_KEY_ESCAPE },
};

static enum gui_named named_for(WPARAM vk)
{
	size_t i;

	if (vk >= VK_F1 && vk <= VK_F12) {
		return (enum gui_named)(GUI_KEY_F1 + (vk - VK_F1));
	}
	for (i = 0; i < ARRAYSIZE(named_keys); i++) {
		if (named_keys[i].vk == vk) {
			return named_keys[i].named;
		}
	}
	return GUI_KEY_NONE;
}

static bool is_modifier_vk(WPARAM vk)
{
	return vk == VK_SHIFT || vk == VK_CONTROL || vk == VK_MENU
	    || vk == VK_LWIN || vk == VK_RWIN || vk == VK_CAPITAL
	    || vk == VK_NUMLOCK || vk == VK_SCROLL;
}

/* The character `vk` types under `state`, or 0 (no character, or a dead
 * key).  Flag 4 keeps the call from consuming a pending dead key. */
static wchar_t typed_char(WPARAM vk, LPARAM lp, const BYTE state[256])
{
	wchar_t out[4] = { 0 };
	UINT scan = (lp >> 16) & 0xff;
	int n = ToUnicodeEx((UINT)vk, scan, state, out, ARRAYSIZE(out), 4,
	    GetKeyboardLayout(0));

	return n == 1 ? out[0] : 0;
}

/* Is this Ctrl+Alt really AltGr?  On a layout with AltGr glyphs Windows
 * holds a synthetic Left Ctrl beside Right Alt, and the key types a
 * printable character with both down; a real C-M-x types a control
 * character or nothing. */
static bool is_altgr_char(WPARAM vk, LPARAM lp, const BYTE state[256])
{
	wchar_t ch = typed_char(vk, lp, state);

	return ch >= 0x20 && ch != 0x7f;
}

/* The character the key types with shift but without Ctrl or Alt. */
static wchar_t chord_char(WPARAM vk, LPARAM lp, const BYTE state[256])
{
	BYTE plain[256];

	memcpy(plain, state, sizeof(plain));
	plain[VK_CONTROL] = plain[VK_LCONTROL] = plain[VK_RCONTROL] = 0;
	plain[VK_MENU] = plain[VK_LMENU] = plain[VK_RMENU] = 0;
	return typed_char(vk, lp, plain);
}

static void send_key(const struct gui_key *key)
{
	char out[GUI_KEY_BYTES_MAX];

	send_bytes(out, gui_key_encode(key, out));
}

/* A character key with Ctrl or Alt held.  False leaves it to WM_CHAR. */
static bool chord_key(WPARAM vk, LPARAM lp, unsigned mods)
{
	BYTE state[256];
	struct gui_key key = { GUI_KEY_NONE, 0, mods };

	GetKeyboardState(state);
	if ((mods & GUI_MOD_CTRL) && (mods & GUI_MOD_ALT)
	    && is_altgr_char(vk, lp, state)) {
		app.altgr_text = true;
		return false;
	}
	key.unicode = chord_char(vk, lp, state);
	if (key.unicode) {
		send_key(&key);
	}
	return true;
}

static bool win_key_down(void)
{
	return key_is_down(VK_LWIN) || key_is_down(VK_RWIN);
}

static bool is_paste_vk(WPARAM vk, unsigned mods)
{
	return vk == 'V' && (mods & GUI_MOD_CTRL) && (mods & GUI_MOD_SHIFT);
}

/* WM_KEYDOWN / WM_SYSKEYDOWN.  True when handled here; false hands the key
 * to TranslateMessage, which turns plain, shifted, dead and AltGr keys into
 * WM_CHAR text. */
static bool key_down(WPARAM vk, LPARAM lp)
{
	unsigned mods = current_mods();
	struct gui_key key = { named_for(vk), 0, mods };

	if (is_modifier_vk(vk)) {
		return true;
	}
	if (win_key_down() || (vk == VK_F4 && (mods & GUI_MOD_ALT))) {
		return false; /* OS / Alt+F4 shortcuts */
	}
	app.quit_sent = false;
	if (is_paste_vk(vk, mods)) {
		paste_text();
		return true;
	}
	if (key.named != GUI_KEY_NONE) {
		send_key(&key);
		return true;
	}
	if (!(mods & (GUI_MOD_CTRL | GUI_MOD_ALT))) {
		return false;
	}
	return chord_key(vk, lp, mods);
}

/* Append the UTF-8 of one scalar. */
static size_t utf8_put(uint32_t cp, char *out)
{
	if (cp < 0x80) {
		out[0] = (char)cp;
		return 1;
	}
	if (cp < 0x800) {
		out[0] = (char)(0xC0 | (cp >> 6));
		out[1] = (char)(0x80 | (cp & 0x3F));
		return 2;
	}
	if (cp < 0x10000) {
		out[0] = (char)(0xE0 | (cp >> 12));
		out[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
		out[2] = (char)(0x80 | (cp & 0x3F));
		return 3;
	}
	out[0] = (char)(0xF0 | (cp >> 18));
	out[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
	out[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
	out[3] = (char)(0x80 | (cp & 0x3F));
	return 4;
}

/* The scalar for a WM_CHAR unit, or 0 while a surrogate pair is half
 * received. */
static uint32_t scalar_of(wchar_t ch)
{
	uint32_t high = app.high_surrogate;

	app.high_surrogate = 0;
	if (ch >= 0xD800 && ch < 0xDC00) {
		app.high_surrogate = ch;
		return 0;
	}
	if (ch >= 0xDC00 && ch < 0xE000) {
		return high ? 0x10000 + ((high - 0xD800) << 10) + (ch - 0xDC00)
			    : 0;
	}
	return ch;
}

static bool char_blocked(unsigned mods)
{
	return win_key_down()
	    || ((mods & (GUI_MOD_CTRL | GUI_MOD_ALT)) && !app.altgr_text);
}

/* WM_CHAR / WM_SYSCHAR: text.  Control characters are the named keys and
 * chords handled at key-down; text typed with Ctrl or Alt held was sent
 * there too, unless it is an AltGr character. */
static void on_char(wchar_t ch)
{
	unsigned mods = current_mods();
	uint32_t cp = scalar_of(ch);
	char out[4];

	if (cp < 0x20 || cp == 0x7f || char_blocked(mods)) {
		return;
	}
	app.altgr_text = false;
	app.quit_sent = false;
	send_bytes(out, utf8_put(cp, out));
}

/* ---- mouse ------------------------------------------------------------ */

static void send_mouse(enum gui_mouse_event ev, int button, unsigned mods)
{
	char out[GUI_MOUSE_BYTES_MAX];
	int col, row;

	if (!app.grid.mouse_on) {
		return;
	}
	gui_mouse_cell(app.mx, app.my, app.cell_w, app.cell_h, app.grid.rows,
	    app.grid.cols, &col, &row);
	send_bytes(out, gui_mouse_encode(ev, button, mods, col, row, out));
}

static int button_of(UINT msg)
{
	switch (msg) {
	case WM_LBUTTONDOWN:
	case WM_LBUTTONUP:
		return GUI_MOUSE_LEFT;
	case WM_MBUTTONDOWN:
	case WM_MBUTTONUP:
		return GUI_MOUSE_MIDDLE;
	case WM_RBUTTONDOWN:
	case WM_RBUTTONUP:
		return GUI_MOUSE_RIGHT;
	default:
		return -1;
	}
}

static void track_pointer(LPARAM lp)
{
	app.mx = GET_X_LPARAM(lp);
	app.my = GET_Y_LPARAM(lp);
}

static void dispatch_button(bool press, int button)
{
	if (button < 0) {
		return;
	}
	if (press) {
		SetFocus(app.hwnd);
		SetCapture(app.hwnd);
	} else {
		ReleaseCapture();
	}
	app.held = press ? button : -1;
	send_mouse(press ? GUI_MOUSE_PRESS : GUI_MOUSE_RELEASE, button,
	    current_mods());
}

static void on_button(UINT msg, LPARAM lp)
{
	bool press = msg == WM_LBUTTONDOWN || msg == WM_MBUTTONDOWN
	    || msg == WM_RBUTTONDOWN;

	track_pointer(lp);
	dispatch_button(press, button_of(msg));
}

static void on_motion(LPARAM lp)
{
	track_pointer(lp);
	if (app.held >= 0) {
		send_mouse(GUI_MOUSE_MOTION, app.held, current_mods());
	}
}

/* Whole 120-unit wheel clicks out of an accumulator. */
static void wheel(int *acc, int delta, int up, int down)
{
	int steps, i;

	*acc += delta;
	steps = *acc / WHEEL_DELTA;
	*acc -= steps * WHEEL_DELTA;
	for (i = 0; i < (steps < 0 ? -steps : steps); i++) {
		send_mouse(
		    GUI_MOUSE_PRESS, steps > 0 ? up : down, current_mods());
	}
}

static void on_wheel(UINT msg, WPARAM wp, LPARAM lp)
{
	POINT pt = { GET_X_LPARAM(lp), GET_Y_LPARAM(lp) };
	int delta = GET_WHEEL_DELTA_WPARAM(wp);

	if (!app.grid.mouse_on) {
		return;
	}
	ScreenToClient(app.hwnd, &pt);
	app.mx = pt.x;
	app.my = pt.y;
	if (msg == WM_MOUSEWHEEL) {
		wheel(&app.wheel_y, delta, GUI_MOUSE_WHEEL_UP,
		    GUI_MOUSE_WHEEL_DOWN);
	} else {
		wheel(&app.wheel_x, delta, GUI_MOUSE_WHEEL_RIGHT,
		    GUI_MOUSE_WHEEL_LEFT);
	}
}

/* ---- the window ------------------------------------------------------- */

static LRESULT on_message_key(UINT msg, WPARAM wp, LPARAM lp)
{
	switch (msg) {
	case WM_KEYDOWN:
	case WM_SYSKEYDOWN:
		if (key_down(wp, lp)) {
			return 0;
		}
		return DefWindowProcW(app.hwnd, msg, wp, lp);
	case WM_CHAR:
	case WM_SYSCHAR:
		on_char((wchar_t)wp);
		return 0;
	case WM_DEADCHAR:
	case WM_SYSDEADCHAR:
		return 0;
	default:
		return DefWindowProcW(app.hwnd, msg, wp, lp);
	}
}

static LRESULT on_message_mouse(UINT msg, WPARAM wp, LPARAM lp)
{
	switch (msg) {
	case WM_MOUSEMOVE:
		on_motion(lp);
		return 0;
	case WM_MOUSEWHEEL:
	case WM_MOUSEHWHEEL:
		on_wheel(msg, wp, lp);
		return 0;
	default:
		on_button(msg, lp);
		return 0;
	}
}

static void on_timer(WPARAM id)
{
	if (id == TIMER_FRAME) {
		cancel_frame_timer();
		render_dirty();
	} else if (id == TIMER_EXIT) {
		recheck_exit();
	}
}

static void reset_input_state(void)
{
	app.held = -1;
	app.high_surrogate = 0;
	app.altgr_text = false;
}

static void cleanup_resources(void)
{
	if (app.mem && app.back) {
		SelectObject(app.mem, app.back_old);
		DeleteObject(app.back);
		app.back = NULL;
	}
	if (app.mem) {
		SelectObject(app.mem, GetStockObject(SYSTEM_FONT));
		DeleteDC(app.mem);
		app.mem = NULL;
	}
	if (app.font) {
		DeleteObject(app.font);
		DeleteObject(app.font_bold);
		app.font = app.font_bold = NULL;
	}
	vt_grid_free(&app.grid);
	free(app.clip_cache);
	app.clip_cache = NULL;
}

static LRESULT on_message_app(UINT msg, WPARAM wp, LPARAM lp)
{
	switch (msg) {
	case WM_KG_WAKE:
		on_wake();
		return 0;
	case WM_KG_BANNER:
		on_banner();
		return 0;
	case WM_TIMER:
		on_timer(wp);
		return 0;
	case WM_SETFOCUS:
		clipboard_to_kg();
		return 0;
	case WM_KILLFOCUS:
	case WM_CAPTURECHANGED:
		reset_input_state();
		return 0;
	case WM_DPICHANGED:
		on_dpi_changed(wp, lp);
		return 0;
	default:
		return DefWindowProcW(app.hwnd, msg, wp, lp);
	}
}

static bool is_key_message(UINT msg)
{
	return msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN || msg == WM_CHAR
	    || msg == WM_SYSCHAR || msg == WM_DEADCHAR || msg == WM_SYSDEADCHAR;
}

static bool is_mouse_message(UINT msg)
{
	return (msg >= WM_LBUTTONDOWN && msg <= WM_MBUTTONUP)
	    || msg == WM_MOUSEMOVE || msg == WM_MOUSEWHEEL
	    || msg == WM_MOUSEHWHEEL;
}

static LRESULT CALLBACK window_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
	if (!app.hwnd) {
		app.hwnd = hwnd;
	}
	if (is_key_message(msg)) {
		return on_message_key(msg, wp, lp);
	}
	if (is_mouse_message(msg)) {
		return on_message_mouse(msg, wp, lp);
	}
	switch (msg) {
	case WM_PAINT:
		paint_window();
		return 0;
	case WM_ERASEBKGND:
		return 1;
	case WM_SIZE:
		relayout(LOWORD(lp), HIWORD(lp));
		return 0;
	case WM_SYSCOMMAND:
		/* Alt must not steal focus into the system menu. */
		if ((wp & 0xFFF0) == SC_KEYMENU) {
			return 0;
		}
		return DefWindowProcW(hwnd, msg, wp, lp);
	case WM_CLOSE:
		on_close();
		return 0;
	case WM_DESTROY:
		stop_child();
		cleanup_resources();
		PostQuitMessage(0);
		return 0;
	default:
		return on_message_app(msg, wp, lp);
	}
}

static void warn(const char *message)
{
	fprintf(stderr, "kg-gui: %s\n", message);
}

static void load_config(void)
{
	char path[1024];

	gui_config_defaults(&app.cfg);
	gui_config_path(path, sizeof(path));
	if (path[0]) {
		(void)gui_config_load(&app.cfg, path, warn);
	}
}

static bool register_class(HINSTANCE inst)
{
	WNDCLASSEXW wc = { .cbSize = sizeof(wc) };

	wc.lpfnWndProc = window_proc;
	wc.hInstance = inst;
	wc.hCursor = LoadCursorW(NULL, IDC_IBEAM);
	wc.lpszClassName = L"KgGuiWindow";
	wc.hIcon = LoadImageW(inst, MAKEINTRESOURCEW(ICON_RESOURCE), IMAGE_ICON,
	    GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), 0);
	wc.hIconSm = LoadImageW(inst, MAKEINTRESOURCEW(ICON_RESOURCE),
	    IMAGE_ICON, GetSystemMetrics(SM_CXSMICON),
	    GetSystemMetrics(SM_CYSMICON), 0);
	return RegisterClassExW(&wc) != 0;
}

/* Create the window at the system DPI, learn the DPI it really lands on,
 * and only then size it: the font depends on it. */
static bool create_window(HINSTANCE inst, int show)
{
	int w, h;
	HDC dc;

	app.hwnd
	    = CreateWindowExW(0, L"KgGuiWindow", L"kg", WS_OVERLAPPEDWINDOW,
		CW_USEDEFAULT, CW_USEDEFAULT, 640, 480, NULL, NULL, inst, NULL);
	if (!app.hwnd) {
		return false;
	}
	dc = GetDC(app.hwnd);
	app.mem = CreateCompatibleDC(dc);
	ReleaseDC(app.hwnd, dc);
	app.dpi = GetDpiForWindow(app.hwnd);
	apply_font();
	if (vt_grid_init(&app.grid, 24, 80) != 0) {
		return false;
	}
	default_window_size(&w, &h);
	SetWindowPos(app.hwnd, NULL, 0, 0, w, h, SWP_NOMOVE | SWP_NOZORDER);
	start_child();
	ShowWindow(app.hwnd, show);
	SetFocus(app.hwnd);
	return true;
}

/* ---- command line ----------------------------------------------------- */

/* A GUI-subsystem process has no console: borrow the parent's for -V and
 * -h, unless stdout was redirected somewhere already. */
static HANDLE console_out(void)
{
	HANDLE h = GetStdHandle(STD_OUTPUT_HANDLE);

	if (h && h != INVALID_HANDLE_VALUE) {
		return h;
	}
	if (!AttachConsole(ATTACH_PARENT_PROCESS)) {
		return NULL;
	}
	return CreateFileW(L"CONOUT$", GENERIC_WRITE, FILE_SHARE_WRITE, NULL,
	    OPEN_EXISTING, 0, NULL);
}

static void say(HANDLE out, const char *text)
{
	DWORD done;

	if (out && out != INVALID_HANDLE_VALUE) {
		WriteFile(out, text, (DWORD)strlen(text), &done, NULL);
	}
}

/* What `kg -V` prints, or "" if kg cannot be run. */
static void kg_version(char *out, size_t size)
{
	SECURITY_ATTRIBUTES sa = { sizeof(sa), NULL, TRUE };
	STARTUPINFOW si = { .cb = sizeof(si), .dwFlags = STARTF_USESTDHANDLES };
	PROCESS_INFORMATION pi;
	HANDLE r, w;
	char kg[4096];
	wchar_t *line, *wide;
	DWORD got = 0;

	out[0] = '\0';
	gui_child_find_kg(kg, sizeof(kg) - 8);
	strcat(kg, "\" -V");
	wide = gui_utf8_to_wide(kg);
	line = wide ? malloc((wcslen(wide) + 3) * sizeof(*line)) : NULL;
	if (!line || !CreatePipe(&r, &w, &sa, 0)) {
		free(wide);
		free(line);
		return;
	}
	SetHandleInformation(r, HANDLE_FLAG_INHERIT, 0);
	swprintf(line, wcslen(wide) + 3, L"\"%ls", wide);
	si.hStdOutput = si.hStdError = w;
	si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
	if (CreateProcessW(NULL, line, NULL, NULL, TRUE, CREATE_NO_WINDOW, NULL,
		NULL, &si, &pi)) {
		CloseHandle(w);
		w = NULL;
		ReadFile(r, out, (DWORD)size - 1, &got, NULL);
		WaitForSingleObject(pi.hProcess, 5000);
		CloseHandle(pi.hThread);
		CloseHandle(pi.hProcess);
	}
	out[got] = '\0';
	if (w) {
		CloseHandle(w);
	}
	CloseHandle(r);
	free(wide);
	free(line);
}

static int print_version(void)
{
	HANDLE out = console_out();
	char text[256], kg[256];

	snprintf(text, sizeof(text), "kg-gui %s (Win32)\n", KG_VERSION_STRING);
	say(out, text);
	kg_version(kg, sizeof(kg));
	say(out, kg);
	return 0;
}

static int usage(void)
{
	say(console_out(),
	    "Usage: kg-gui [-QR] [file ...]\n"
	    "       kg-gui -V | -h\n\n"
	    "Runs kg in a window.  Other arguments go to kg unchanged;\n"
	    "KG_GUI_KG=C:\\path\\to\\kg.exe picks the kg to run.\n");
	return 0;
}

/* argv[1..] as UTF-8, NULL-terminated, for kg -G; NULL on failure. */
static char **utf8_args(int argc, wchar_t **argv)
{
	char **args = calloc((size_t)argc + 1, sizeof(*args));
	int i;

	for (i = 1; args && i < argc; i++) {
		args[i - 1] = gui_wide_to_utf8(argv[i]);
	}
	return args;
}

static int run(HINSTANCE inst, int show)
{
	MSG msg;

	load_config();
	if (!register_class(inst) || !create_window(inst, show)) {
		MessageBoxW(NULL, L"Could not create the window.", L"kg-gui",
		    MB_OK | MB_ICONERROR);
		return 1;
	}
	while (GetMessageW(&msg, NULL, 0, 0) > 0) {
		TranslateMessage(&msg);
		DispatchMessageW(&msg);
	}
	return (int)msg.wParam;
}

static void free_utf8_args(char **args)
{
	size_t i;

	for (i = 0; args && args[i]; i++) {
		free(args[i]);
	}
	free(args);
}

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE prev, PWSTR cmd, int show)
{
	int argc, i, rc;
	wchar_t **argv = CommandLineToArgvW(GetCommandLineW(), &argc);

	(void)prev;
	(void)cmd;
	app.inst = inst;
	for (i = 1; argv && i < argc; i++) {
		if (wcscmp(argv[i], L"--") == 0) {
			break;
		}
		if (wcscmp(argv[i], L"-V") == 0) {
			LocalFree(argv);
			return print_version();
		}
		if (wcscmp(argv[i], L"-h") == 0) {
			LocalFree(argv);
			return usage();
		}
	}
	app.args = argv ? utf8_args(argc, argv) : NULL;
	LocalFree(argv);
	rc = run(inst, show);
	free_utf8_args(app.args);
	app.args = NULL;
	return rc;
}
