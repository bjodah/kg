/* kg-gui.c -- the GTK4 front end: window, font, paint, input, clipboard.
 *
 * Everything that can be toolkit-free lives in the gui/ sources (the VT grid,
 * key and mouse encodings, the child process, gui.conf); this file only
 * connects those to GTK.  doc/plans/2026-12-08-kg-gui.md section 2.3.
 * One window per process (the application is non-unique), so the state
 * is one file-scope struct. */

#include <glib-unix.h>
#include <gtk/gtk.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>

#include "base64.h"
#include "child.h"
#include "config.h"
#include "keys.h"
#include "pointer.h"
#include "vtgrid.h"

#ifndef KG_APP_ID
#define KG_APP_ID "se.bjodah.kg"
#endif
#ifndef KG_VERSION_STRING
#define KG_VERSION_STRING "unknown"
#endif

/* A frame that has not finished (?25l without ?25h) is painted anyway
 * after this long, so a stalled kg cannot freeze the window. */
#define FRAME_TIMEOUT_MS 50
#define CLIPBOARD_MAX ((size_t)8 * 1024 * 1024)
#define EXIT_RECHECK_MS 50
#define EXIT_RECHECK_MAX 40
#define READ_CHUNK 65536
#define READS_PER_WAKE 16

struct app {
	GtkWidget *win, *area, *banner, *banner_label;
	GtkIMContext *im;
	struct gui_config cfg;
	struct vt_grid grid;
	struct gui_child child;
	char **args; /* NULL-terminated, forwarded to kg -G */
	bool child_live;
	bool quit_sent;

	PangoFontDescription *font, *font_bold;
	double scale;
	int cell_w, cell_h; /* device pixels */
	cairo_surface_t *back;
	int back_w, back_h;
	int cur_x, cur_y;
	bool cur_vis;

	guint out_src, err_src, in_src, frame_timer, exit_timer;
	int exit_tries;
	double mx, my; /* last pointer position, device pixels */
	int held; /* button held, or -1 */
	double acc_x, acc_y; /* scroll accumulators */
	char *clip_cache; /* last clipboard text exchanged with kg */
	GCancellable *clip_cancel;
};

static struct app app = { .held = -1, .scale = 1 };

static void start_child(void);
static void relayout(void);

/* ---- sending to kg ---------------------------------------------------- */

static void arm_writer(void);

static gboolean on_stdin_ready(gint fd, GIOCondition cond, gpointer data)
{
	(void)fd;
	(void)cond;
	(void)data;
	if (gui_child_flush(&app.child) > 0) {
		return G_SOURCE_CONTINUE;
	}
	app.in_src = 0;
	return G_SOURCE_REMOVE;
}

static void arm_writer(void)
{
	if (app.in_src || !app.child_live) {
		return;
	}
	if (gui_child_flush(&app.child) > 0) {
		app.in_src = g_unix_fd_add(app.child.in_fd,
		    G_IO_OUT | G_IO_ERR | G_IO_HUP, on_stdin_ready, NULL);
	}
}

static void send_bytes(const void *data, size_t n)
{
	if (!app.child_live || n == 0) {
		return;
	}
	(void)gui_child_write(&app.child, data, n);
	arm_writer();
}

static void send_size(void)
{
	char buf[48];
	int n = snprintf(
	    buf, sizeof(buf), "\x1b[8;%d;%dt", app.grid.rows, app.grid.cols);

	send_bytes(buf, (size_t)n);
}

/* ---- colours and font ------------------------------------------------- */

static void set_rgb(cairo_t *cr, uint32_t rgb)
{
	cairo_set_source_rgb(cr, ((rgb >> 16) & 255) / 255.0,
	    ((rgb >> 8) & 255) / 255.0, (rgb & 255) / 255.0);
}

static uint32_t blend(uint32_t a, uint32_t b)
{
	uint32_t r = (((a >> 16) & 255) + ((b >> 16) & 255)) / 2;
	uint32_t g = (((a >> 8) & 255) + ((b >> 8) & 255)) / 2;
	uint32_t l = ((a & 255) + (b & 255)) / 2;

	return (r << 16) | (g << 8) | l;
}

static double current_scale(void)
{
#if GTK_CHECK_VERSION(4, 12, 0)
	GtkNative *native = gtk_widget_get_native(app.area);
	GdkSurface *surface = native ? gtk_native_get_surface(native) : NULL;

	if (surface) {
		return gdk_surface_get_scale(surface);
	}
#endif
	return gtk_widget_get_scale_factor(app.area);
}

static PangoFontDescription *make_font(PangoWeight weight)
{
	PangoFontDescription *fd
	    = pango_font_description_from_string(app.cfg.font);

	pango_font_description_set_weight(fd, weight);
	pango_font_description_set_size(
	    fd, (gint)(app.cfg.font_size * app.scale * PANGO_SCALE));
	return fd;
}

/* Cell metrics, snapped to whole device pixels. */
static void measure_cell(void)
{
	PangoContext *pc
	    = pango_font_map_create_context(pango_cairo_font_map_get_default());
	PangoFontMetrics *m = pango_context_get_metrics(pc, app.font, NULL);
	int w = pango_font_metrics_get_approximate_char_width(m);
	int h = pango_font_metrics_get_ascent(m)
	    + pango_font_metrics_get_descent(m);

	app.cell_w = MAX(1, (w + PANGO_SCALE / 2) / PANGO_SCALE);
	app.cell_h = MAX(1, (h + PANGO_SCALE - 1) / PANGO_SCALE);
	pango_font_metrics_unref(m);
	g_object_unref(pc);
}

static void apply_font(void)
{
	if (app.font) {
		pango_font_description_free(app.font);
		pango_font_description_free(app.font_bold);
	}
	app.font = make_font(PANGO_WEIGHT_NORMAL);
	app.font_bold = make_font(PANGO_WEIGHT_BOLD);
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

static void draw_cell(
    cairo_t *cr, PangoLayout *layout, int row, int col, bool invert)
{
	const struct vt_cell *c = vt_grid_cell(&app.grid, row, col);
	int span = c->wide == VT_WIDE_HEAD ? 2 : 1;
	struct pen p = cell_pen(c, invert);
	double x = (double)col * app.cell_w, y = (double)row * app.cell_h;

	if (c->wide == VT_WIDE_TAIL) {
		return;
	}
	if (p.bg != app.cfg.background || invert) {
		set_rgb(cr, invert ? app.cfg.cursor : p.bg);
		cairo_rectangle(
		    cr, x, y, (double)span * app.cell_w, app.cell_h);
		cairo_fill(cr);
	}
	if (c->len == 0) {
		return;
	}
	set_rgb(cr, invert ? app.cfg.background : p.fg);
	pango_layout_set_font_description(
	    layout, (c->attrs & VT_BOLD) ? app.font_bold : app.font);
	pango_layout_set_text(layout, c->text, c->len);
	cairo_move_to(cr, x, y);
	pango_cairo_show_layout(cr, layout);
	if (c->attrs & VT_UNDERLINE) {
		cairo_rectangle(
		    cr, x, y + app.cell_h - 1, (double)span * app.cell_w, 1);
		cairo_fill(cr);
	}
}

static void draw_row(cairo_t *cr, PangoLayout *layout, int row)
{
	struct vt_grid *g = &app.grid;
	int col;

	set_rgb(cr, app.cfg.background);
	cairo_rectangle(
	    cr, 0, (double)row * app.cell_h, app.back_w, app.cell_h);
	cairo_fill(cr);
	for (col = 0; col < g->cols; col++) {
		draw_cell(cr, layout, row, col,
		    g->cursor_visible && row == g->cy && col == g->cx);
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

static void paint_dirty_rows(void)
{
	cairo_t *cr = cairo_create(app.back);
	PangoLayout *layout = pango_cairo_create_layout(cr);
	int row;

	for (row = 0; row < app.grid.rows; row++) {
		if (app.grid.dirty[row]) {
			draw_row(cr, layout, row);
		}
	}
	g_object_unref(layout);
	cairo_destroy(cr);
	vt_grid_clear_dirty(&app.grid);
	gtk_widget_queue_draw(app.area);
}

static void render_dirty(void)
{
	if (!app.back) {
		return;
	}
	note_cursor();
	if (!vt_grid_any_dirty(&app.grid)) {
		return;
	}
	paint_dirty_rows();
}

static void draw_func(
    GtkDrawingArea *area, cairo_t *cr, int w, int h, gpointer data)
{
	(void)area;
	(void)w;
	(void)h;
	(void)data;
	if (!app.back) {
		return;
	}
	cairo_scale(cr, 1 / app.scale, 1 / app.scale);
	cairo_set_source_surface(cr, app.back, 0, 0);
	cairo_paint(cr);
}

static void mark_all_dirty(void)
{
	memset(app.grid.dirty, 1, (size_t)app.grid.rows);
}

static void new_backbuffer(int w, int h)
{
	cairo_t *cr;

	if (app.back) {
		cairo_surface_destroy(app.back);
	}
	app.back_w = MAX(w, 1);
	app.back_h = MAX(h, 1);
	app.back = cairo_image_surface_create(
	    CAIRO_FORMAT_ARGB32, app.back_w, app.back_h);
	cr = cairo_create(app.back);
	set_rgb(cr, app.cfg.background);
	cairo_paint(cr);
	cairo_destroy(cr);
}

/* ---- frame coalescing and the feed ------------------------------------ */

static gboolean frame_timeout(gpointer data)
{
	(void)data;
	app.frame_timer = 0;
	render_dirty();
	return G_SOURCE_REMOVE;
}

static void cancel_frame_timer(void)
{
	if (app.frame_timer) {
		g_source_remove(app.frame_timer);
		app.frame_timer = 0;
	}
}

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
	if (g_utf8_validate((char *)clip, (gssize)w, NULL)) {
		gdk_clipboard_set_text(
		    gtk_widget_get_clipboard(app.area), (char *)clip);
		g_free(app.clip_cache);
		app.clip_cache = g_strdup((char *)clip);
	}
	free(clip);
}

static void sync_title(void)
{
	if (!app.grid.title_changed) {
		return;
	}
	app.grid.title_changed = false;
	if (g_utf8_validate(app.grid.title, -1, NULL)) {
		gtk_window_set_title(GTK_WINDOW(app.win), app.grid.title);
	}
}

static void after_feed(void)
{
	sync_title();
	clipboard_from_kg();
	if (app.grid.in_frame) {
		if (!app.frame_timer) {
			app.frame_timer = g_timeout_add(
			    FRAME_TIMEOUT_MS, frame_timeout, NULL);
		}
		return;
	}
	cancel_frame_timer();
	render_dirty();
}

/* ---- the child's lifetime --------------------------------------------- */

static void show_banner(void)
{
	char text[GUI_CHILD_STDERR_MAX + 160];
	char exit_line[128];
	char tail[GUI_CHILD_STDERR_MAX + 1];
	char *valid;

	gui_child_describe_exit(&app.child, exit_line, sizeof(exit_line));
	memcpy(tail, app.child.err_tail, app.child.err_len);
	tail[app.child.err_len] = '\0';
	snprintf(text, sizeof(text), "kg exited (%s)\n%s", exit_line, tail);
	valid = g_utf8_make_valid(text, -1);
	gtk_label_set_text(GTK_LABEL(app.banner_label), valid);
	g_free(valid);
	gtk_widget_set_visible(app.banner, TRUE);
}

static void drop_source(guint *id)
{
	if (*id) {
		g_source_remove(*id);
		*id = 0;
	}
}

static void exited(void)
{
	drop_source(&app.exit_timer);
	cancel_frame_timer();
	(void)gui_child_pump_stderr(&app.child);
	drop_source(&app.err_src);
	app.child_live = false;
	drop_source(&app.in_src);
	render_dirty();
	if (WIFEXITED(app.child.status) && WEXITSTATUS(app.child.status) == 0) {
		gtk_window_destroy(GTK_WINDOW(app.win));
		return;
	}
	show_banner();
}

static gboolean recheck_exit(gpointer data)
{
	(void)data;
	if (gui_child_reap(&app.child, false)) {
		app.exit_timer = 0;
		exited();
		return G_SOURCE_REMOVE;
	}
	if (++app.exit_tries > EXIT_RECHECK_MAX) {
		app.exit_timer = 0;
		gui_child_reap(&app.child, true);
		exited();
		return G_SOURCE_REMOVE;
	}
	return G_SOURCE_CONTINUE;
}

static void child_gone(void)
{
	(void)gui_child_pump_stderr(&app.child);
	if (app.exit_timer || !app.child_live) {
		return;
	}
	app.exit_tries = 0;
	if (gui_child_reap(&app.child, false)) {
		exited();
		return;
	}
	app.exit_timer = g_timeout_add(EXIT_RECHECK_MS, recheck_exit, NULL);
}

static gboolean on_stdout(gint fd, GIOCondition cond, gpointer data)
{
	char buf[READ_CHUNK];
	ssize_t n = 0;
	int i;

	(void)fd;
	(void)cond;
	(void)data;
	for (i = 0; i < READS_PER_WAKE; i++) {
		n = gui_child_read(&app.child, buf, sizeof(buf));
		if (n <= 0) {
			break;
		}
		vt_grid_feed(&app.grid, buf, (size_t)n);
	}
	after_feed();
	if (n < 0) {
		app.out_src = 0;
		child_gone();
		return G_SOURCE_REMOVE;
	}
	return G_SOURCE_CONTINUE;
}

static gboolean on_stderr(gint fd, GIOCondition cond, gpointer data)
{
	(void)fd;
	(void)cond;
	(void)data;
	if (gui_child_pump_stderr(&app.child)) {
		return G_SOURCE_CONTINUE;
	}
	app.err_src = 0;
	return G_SOURCE_REMOVE;
}

static void start_child(void)
{
	char kg[4096];

	gui_child_find_kg(kg, sizeof(kg));
	memset(&app.child, 0, sizeof(app.child));
	if (gui_child_spawn(&app.child, kg, app.args) != 0) {
		gtk_label_set_text(GTK_LABEL(app.banner_label),
		    "kg exited (could not start kg: check KG_GUI_KG)");
		gtk_widget_set_visible(app.banner, TRUE);
		return;
	}
	app.child_live = true;
	app.quit_sent = false;
	gtk_widget_set_visible(app.banner, FALSE);
	app.out_src = g_unix_fd_add(
	    app.child.out_fd, G_IO_IN | G_IO_HUP | G_IO_ERR, on_stdout, NULL);
	app.err_src = g_unix_fd_add(
	    app.child.err_fd, G_IO_IN | G_IO_HUP | G_IO_ERR, on_stderr, NULL);
	send_size(); /* before anything else: kg waits for it to lay out */
}

static void stop_child(void)
{
	drop_source(&app.out_src);
	drop_source(&app.err_src);
	drop_source(&app.in_src);
	drop_source(&app.exit_timer);
	cancel_frame_timer();
	app.child_live = false;
	gui_child_close(&app.child);
}

static void on_restart(GtkButton *b, gpointer data)
{
	(void)b;
	(void)data;
	stop_child();
	vt_grid_resize(&app.grid, app.grid.rows, app.grid.cols);
	mark_all_dirty();
	render_dirty();
	start_child();
}

static void on_close_clicked(GtkButton *b, gpointer data)
{
	(void)b;
	(void)data;
	gtk_window_destroy(GTK_WINDOW(app.win));
}

/* A close request asks kg to quit (C-x C-c) so unsaved buffers get their
 * prompt; kg's exit then closes the window.  A second request, or one
 * with no kg behind the window, closes it for real. */
static gboolean on_close_request(GtkWindow *w, gpointer data)
{
	(void)w;
	(void)data;
	if (!app.child_live || app.quit_sent) {
		stop_child();
		return FALSE;
	}
	app.quit_sent = true;
	send_bytes("\x18\x03", 2);
	return TRUE;
}

/* ---- size and scale --------------------------------------------------- */

static void relayout(void)
{
	int w = gtk_widget_get_width(app.area),
	    h = gtk_widget_get_height(app.area);
	int pw = (int)(w * app.scale + 0.5), ph = (int)(h * app.scale + 0.5);
	int rows = MAX(ph / app.cell_h, 1), cols = MAX(pw / app.cell_w, 1);

	if (w <= 0 || h <= 0) {
		return;
	}
	new_backbuffer(pw, ph);
	if (rows != app.grid.rows || cols != app.grid.cols) {
		if (vt_grid_resize(&app.grid, rows, cols) != 0) {
			return;
		}
		send_size();
	}
	mark_all_dirty();
	render_dirty();
}

static void update_scale(void)
{
	double s = current_scale();

	if (s != app.scale) {
		app.scale = s;
		apply_font();
	}
}

static void on_resize(GtkDrawingArea *area, int w, int h, gpointer data)
{
	(void)area;
	(void)w;
	(void)h;
	(void)data;
	update_scale();
	relayout();
}

static void on_scale(GObject *obj, GParamSpec *pspec, gpointer data)
{
	double s = current_scale();

	(void)obj;
	(void)pspec;
	(void)data;
	if (s == app.scale) {
		return;
	}
	app.scale = s;
	apply_font();
	relayout();
}

static void on_realize(GtkWidget *w, gpointer data)
{
	GtkNative *native = gtk_widget_get_native(w);

	(void)data;
	app.scale = current_scale();
	apply_font();
#if GTK_CHECK_VERSION(4, 12, 0)
	if (native) {
		g_signal_connect(gtk_native_get_surface(native),
		    "notify::scale", G_CALLBACK(on_scale), NULL);
	}
#endif
	(void)native;
}

/* ---- keyboard --------------------------------------------------------- */

static unsigned gui_mods(GdkModifierType state)
{
	return ((state & GDK_SHIFT_MASK) ? GUI_MOD_SHIFT : 0)
	    | ((state & GDK_CONTROL_MASK) ? GUI_MOD_CTRL : 0)
	    | ((state & GDK_ALT_MASK) ? GUI_MOD_ALT : 0);
}

struct named_map {
	guint keyval;
	enum gui_named named;
};

static const struct named_map named_keys[] = {
	{ GDK_KEY_Up, GUI_KEY_UP },
	{ GDK_KEY_KP_Up, GUI_KEY_UP },
	{ GDK_KEY_Down, GUI_KEY_DOWN },
	{ GDK_KEY_KP_Down, GUI_KEY_DOWN },
	{ GDK_KEY_Left, GUI_KEY_LEFT },
	{ GDK_KEY_KP_Left, GUI_KEY_LEFT },
	{ GDK_KEY_Right, GUI_KEY_RIGHT },
	{ GDK_KEY_KP_Right, GUI_KEY_RIGHT },
	{ GDK_KEY_Home, GUI_KEY_HOME },
	{ GDK_KEY_KP_Home, GUI_KEY_HOME },
	{ GDK_KEY_End, GUI_KEY_END },
	{ GDK_KEY_KP_End, GUI_KEY_END },
	{ GDK_KEY_Page_Up, GUI_KEY_PAGE_UP },
	{ GDK_KEY_KP_Page_Up, GUI_KEY_PAGE_UP },
	{ GDK_KEY_Page_Down, GUI_KEY_PAGE_DOWN },
	{ GDK_KEY_KP_Page_Down, GUI_KEY_PAGE_DOWN },
	{ GDK_KEY_Insert, GUI_KEY_INSERT },
	{ GDK_KEY_KP_Insert, GUI_KEY_INSERT },
	{ GDK_KEY_Delete, GUI_KEY_DELETE },
	{ GDK_KEY_KP_Delete, GUI_KEY_DELETE },
	{ GDK_KEY_BackSpace, GUI_KEY_BACKSPACE },
	{ GDK_KEY_Tab, GUI_KEY_TAB },
	{ GDK_KEY_Return, GUI_KEY_RETURN },
	{ GDK_KEY_KP_Enter, GUI_KEY_RETURN },
	{ GDK_KEY_Escape, GUI_KEY_ESCAPE },
};

static enum gui_named named_for(guint keyval)
{
	size_t i;

	if (keyval >= GDK_KEY_F1 && keyval <= GDK_KEY_F12) {
		return (enum gui_named)(GUI_KEY_F1 + (keyval - GDK_KEY_F1));
	}
	for (i = 0; i < G_N_ELEMENTS(named_keys); i++) {
		if (named_keys[i].keyval == keyval) {
			return named_keys[i].named;
		}
	}
	return GUI_KEY_NONE;
}

static bool is_modifier_key(guint keyval)
{
	return (keyval >= GDK_KEY_Shift_L && keyval <= GDK_KEY_Hyper_R)
	    || keyval == GDK_KEY_ISO_Level3_Shift
	    || keyval == GDK_KEY_Mode_switch;
}

static void send_key(const struct gui_key *key)
{
	char out[GUI_KEY_BYTES_MAX];
	size_t n = gui_key_encode(key, out);

	send_bytes(out, n);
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

static void paste_text(const char *text)
{
	size_t len = text ? strlen(text) : 0;

	if (!app.grid.paste_on || len == 0 || len > CLIPBOARD_MAX) {
		return;
	}
	send_bytes("\x1b[200~", 6);
	send_paste_body(text, len);
	send_bytes("\x1b[201~", 6);
}

static void paste_ready(GObject *src, GAsyncResult *res, gpointer data)
{
	char *text
	    = gdk_clipboard_read_text_finish(GDK_CLIPBOARD(src), res, NULL);

	(void)data;
	paste_text(text);
	g_free(text);
}

static void request_paste(void)
{
	gdk_clipboard_read_text_async(gtk_widget_get_clipboard(app.area),
	    app.clip_cancel, paste_ready, NULL);
}

static bool is_paste_chord(guint keyval, GdkModifierType state)
{
	return (state & GDK_CONTROL_MASK) && (state & GDK_SHIFT_MASK)
	    && (keyval == GDK_KEY_V || keyval == GDK_KEY_v);
}

static gboolean on_key_pressed(GtkEventControllerKey *ctrl, guint keyval,
    guint keycode, GdkModifierType state, gpointer data)
{
	struct gui_key key = { named_for(keyval), 0, gui_mods(state) };
	GdkEvent *event;

	(void)keycode;
	(void)data;
	if (is_modifier_key(keyval)) {
		return TRUE;
	}
	if (state & (GDK_SUPER_MASK | GDK_HYPER_MASK)) {
		return FALSE;
	}
	app.quit_sent = false;
	if (is_paste_chord(keyval, state)) {
		request_paste();
		return TRUE;
	}
	if (keyval == GDK_KEY_ISO_Left_Tab) {
		key.named = GUI_KEY_TAB;
		key.mods |= GUI_MOD_SHIFT;
	}
	if (key.named == GUI_KEY_NONE && !(key.mods & ~GUI_MOD_SHIFT)) {
		event = gtk_event_controller_get_current_event(
		    GTK_EVENT_CONTROLLER(ctrl));
		if (event && gtk_im_context_filter_keypress(app.im, event)) {
			return TRUE;
		}
	}
	key.unicode = gdk_keyval_to_unicode(keyval);
	if (key.named != GUI_KEY_NONE || key.unicode) {
		send_key(&key);
	}
	return TRUE;
}

static void on_key_released(GtkEventControllerKey *ctrl, guint keyval,
    guint keycode, GdkModifierType state, gpointer data)
{
	GdkEvent *event = gtk_event_controller_get_current_event(
	    GTK_EVENT_CONTROLLER(ctrl));

	(void)keyval;
	(void)keycode;
	(void)state;
	(void)data;
	if (event) {
		(void)gtk_im_context_filter_keypress(app.im, event);
	}
}

static void on_commit(GtkIMContext *im, const char *text, gpointer data)
{
	(void)im;
	(void)data;
	app.quit_sent = false;
	send_bytes(text, strlen(text));
}

/* ---- mouse ------------------------------------------------------------ */

static void send_mouse(enum gui_mouse_event ev, int button, unsigned mods)
{
	char out[GUI_MOUSE_BYTES_MAX];
	int col, row;
	size_t n;

	if (!app.grid.mouse_on) {
		return;
	}
	gui_mouse_cell(app.mx, app.my, app.cell_w, app.cell_h, app.grid.rows,
	    app.grid.cols, &col, &row);
	n = gui_mouse_encode(ev, button, mods, col, row, out);
	send_bytes(out, n);
}

static void track_pointer(double x, double y)
{
	app.mx = x * app.scale;
	app.my = y * app.scale;
}

static int button_for(guint gtk_button)
{
	switch (gtk_button) {
	case GDK_BUTTON_PRIMARY:
		return GUI_MOUSE_LEFT;
	case GDK_BUTTON_MIDDLE:
		return GUI_MOUSE_MIDDLE;
	case GDK_BUTTON_SECONDARY:
		return GUI_MOUSE_RIGHT;
	default:
		return -1;
	}
}

static void on_pressed(
    GtkGestureClick *g, int n, double x, double y, gpointer data)
{
	int button = button_for(
	    gtk_gesture_single_get_current_button(GTK_GESTURE_SINGLE(g)));
	GdkModifierType st = gtk_event_controller_get_current_event_state(
	    GTK_EVENT_CONTROLLER(g));

	(void)n;
	(void)data;
	gtk_widget_grab_focus(app.area);
	track_pointer(x, y);
	if (button < 0) {
		return;
	}
	app.held = button;
	send_mouse(GUI_MOUSE_PRESS, button, gui_mods(st));
}

static void on_released(
    GtkGestureClick *g, int n, double x, double y, gpointer data)
{
	int button = button_for(
	    gtk_gesture_single_get_current_button(GTK_GESTURE_SINGLE(g)));
	GdkModifierType st = gtk_event_controller_get_current_event_state(
	    GTK_EVENT_CONTROLLER(g));

	(void)n;
	(void)data;
	track_pointer(x, y);
	if (button < 0) {
		return;
	}
	app.held = -1;
	send_mouse(GUI_MOUSE_RELEASE, button, gui_mods(st));
}

static void on_motion(
    GtkEventControllerMotion *c, double x, double y, gpointer data)
{
	GdkModifierType st = gtk_event_controller_get_current_event_state(
	    GTK_EVENT_CONTROLLER(c));

	(void)data;
	track_pointer(x, y);
	if (app.held >= 0) {
		send_mouse(GUI_MOUSE_MOTION, app.held, gui_mods(st));
	}
}

/* Whole steps out of an accumulator, so a touchpad's small smooth deltas
 * add up to wheel clicks and a wheel's discrete ones pass straight. */
static int take_steps(double *acc, double delta)
{
	int steps;

	*acc += delta;
	steps = (int)*acc;
	*acc -= steps;
	return steps;
}

static void wheel(int steps, int negative, int positive, unsigned mods)
{
	int i, button = steps < 0 ? negative : positive;

	for (i = 0; i < (steps < 0 ? -steps : steps); i++) {
		send_mouse(GUI_MOUSE_PRESS, button, mods);
	}
}

static gboolean on_scroll(
    GtkEventControllerScroll *c, double dx, double dy, gpointer data)
{
	unsigned mods = gui_mods(gtk_event_controller_get_current_event_state(
	    GTK_EVENT_CONTROLLER(c)));

	(void)data;
	if (!app.grid.mouse_on) {
		return FALSE;
	}
	wheel(take_steps(&app.acc_y, dy), GUI_MOUSE_WHEEL_UP,
	    GUI_MOUSE_WHEEL_DOWN, mods);
	wheel(take_steps(&app.acc_x, dx), GUI_MOUSE_WHEEL_LEFT,
	    GUI_MOUSE_WHEEL_RIGHT, mods);
	return TRUE;
}

/* ---- focus and the clipboard ------------------------------------------ */

static void send_osc52(const char *text)
{
	size_t len = strlen(text);
	char *b64;
	size_t n;

	if (len == 0 || len > CLIPBOARD_MAX) {
		return;
	}
	b64 = g_malloc(KG_B64_ENCODED_LEN(len));
	n = kg_b64_encode((const unsigned char *)text, len, b64);
	send_bytes("\x1b]52;c;", 7);
	send_bytes(b64, n);
	send_bytes("\x1b\\", 2);
	g_free(b64);
}

static void clipboard_ready(GObject *src, GAsyncResult *res, gpointer data)
{
	char *text
	    = gdk_clipboard_read_text_finish(GDK_CLIPBOARD(src), res, NULL);

	(void)data;
	if (text && g_strcmp0(text, app.clip_cache) != 0) {
		g_free(app.clip_cache);
		app.clip_cache = g_strdup(text);
		send_osc52(text);
	}
	g_free(text);
}

/* Wayland only lets a focused client read the clipboard, so this is the
 * moment: a foreign owner's text goes to kg's kill ring. */
static void on_focus_enter(GtkEventControllerFocus *c, gpointer data)
{
	GdkClipboard *clip = gtk_widget_get_clipboard(app.area);

	(void)c;
	(void)data;
	gtk_im_context_focus_in(app.im);
	if (!gdk_clipboard_is_local(clip)) {
		gdk_clipboard_read_text_async(
		    clip, app.clip_cancel, clipboard_ready, NULL);
	}
}

static void on_focus_leave(GtkEventControllerFocus *c, gpointer data)
{
	(void)c;
	(void)data;
	app.held = -1;
	gtk_im_context_focus_out(app.im);
}

/* ---- window ----------------------------------------------------------- */

static void add_controllers(GtkWidget *area)
{
	GtkEventController *key = gtk_event_controller_key_new();
	GtkGesture *click = gtk_gesture_click_new();
	GtkEventController *motion = gtk_event_controller_motion_new();
	GtkEventController *scroll = gtk_event_controller_scroll_new(
	    GTK_EVENT_CONTROLLER_SCROLL_BOTH_AXES);
	GtkEventController *focus = gtk_event_controller_focus_new();

	g_signal_connect(key, "key-pressed", G_CALLBACK(on_key_pressed), NULL);
	g_signal_connect(
	    key, "key-released", G_CALLBACK(on_key_released), NULL);
	gtk_gesture_single_set_button(GTK_GESTURE_SINGLE(click), 0);
	g_signal_connect(click, "pressed", G_CALLBACK(on_pressed), NULL);
	g_signal_connect(click, "released", G_CALLBACK(on_released), NULL);
	g_signal_connect(motion, "motion", G_CALLBACK(on_motion), NULL);
	g_signal_connect(scroll, "scroll", G_CALLBACK(on_scroll), NULL);
	g_signal_connect(focus, "enter", G_CALLBACK(on_focus_enter), NULL);
	g_signal_connect(focus, "leave", G_CALLBACK(on_focus_leave), NULL);
	gtk_widget_add_controller(area, key);
	gtk_widget_add_controller(area, GTK_EVENT_CONTROLLER(click));
	gtk_widget_add_controller(area, motion);
	gtk_widget_add_controller(area, scroll);
	gtk_widget_add_controller(area, focus);
}

static GtkWidget *make_banner(void)
{
	GtkWidget *box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
	GtkWidget *restart = gtk_button_new_with_label("Restart");
	GtkWidget *close = gtk_button_new_with_label("Close");

	app.banner_label = gtk_label_new("");
	gtk_label_set_wrap(GTK_LABEL(app.banner_label), TRUE);
	gtk_label_set_xalign(GTK_LABEL(app.banner_label), 0);
	gtk_widget_set_hexpand(app.banner_label, TRUE);
	gtk_widget_add_css_class(box, "osd");
	gtk_box_append(GTK_BOX(box), app.banner_label);
	gtk_box_append(GTK_BOX(box), restart);
	gtk_box_append(GTK_BOX(box), close);
	gtk_widget_set_halign(box, GTK_ALIGN_FILL);
	gtk_widget_set_valign(box, GTK_ALIGN_END);
	gtk_widget_set_visible(box, FALSE);
	g_signal_connect(restart, "clicked", G_CALLBACK(on_restart), NULL);
	g_signal_connect(close, "clicked", G_CALLBACK(on_close_clicked), NULL);
	return box;
}

static void warn(const char *message) { g_printerr("kg-gui: %s\n", message); }

static void load_config(void)
{
	char path[1024];

	gui_config_defaults(&app.cfg);
	gui_config_path(path, sizeof(path));
	if (path[0]) {
		(void)gui_config_load(&app.cfg, path, warn);
	}
}

static GtkWidget *make_area(void)
{
	GtkWidget *area = gtk_drawing_area_new();

	app.area = area;
	gtk_widget_set_hexpand(area, TRUE);
	gtk_widget_set_vexpand(area, TRUE);
	gtk_widget_set_focusable(area, TRUE);
	gtk_widget_set_can_focus(area, TRUE);
	gtk_drawing_area_set_draw_func(
	    GTK_DRAWING_AREA(area), draw_func, NULL, NULL);
	g_signal_connect(area, "resize", G_CALLBACK(on_resize), NULL);
	g_signal_connect(area, "realize", G_CALLBACK(on_realize), NULL);
	g_signal_connect(
	    area, "notify::scale-factor", G_CALLBACK(on_scale), NULL);
	app.im = gtk_im_context_simple_new();
	gtk_im_context_set_client_widget(app.im, area);
	g_signal_connect(app.im, "commit", G_CALLBACK(on_commit), NULL);
	add_controllers(area);
	return area;
}

static void build_window(GApplication *gapp)
{
	GtkWidget *overlay = gtk_overlay_new();

	load_config();
	if (vt_grid_init(&app.grid, 24, 80) != 0) {
		g_printerr("kg-gui: out of memory\n");
		return;
	}
	app.clip_cancel = g_cancellable_new();
	app.win = gtk_application_window_new(GTK_APPLICATION(gapp));
	gtk_window_set_title(GTK_WINDOW(app.win), "kg");
	gtk_window_set_icon_name(GTK_WINDOW(app.win), KG_APP_ID);
	gtk_overlay_set_child(GTK_OVERLAY(overlay), make_area());
	app.banner = make_banner();
	gtk_overlay_add_overlay(GTK_OVERLAY(overlay), app.banner);
	gtk_window_set_child(GTK_WINDOW(app.win), overlay);
	apply_font();
	gtk_window_set_default_size(GTK_WINDOW(app.win),
	    (int)(80 * app.cell_w / app.scale),
	    (int)(24 * app.cell_h / app.scale));
	g_signal_connect(
	    app.win, "close-request", G_CALLBACK(on_close_request), NULL);
	start_child();
	gtk_window_present(GTK_WINDOW(app.win));
	gtk_widget_grab_focus(app.area);
}

static void activate(GApplication *gapp, gpointer data)
{
	(void)data;
	build_window(gapp);
}

static void cleanup_app(void)
{
	if (app.clip_cancel) {
		g_cancellable_cancel(app.clip_cancel);
		g_clear_object(&app.clip_cancel);
	}
	stop_child();
	if (app.back) {
		cairo_surface_destroy(app.back);
		app.back = NULL;
	}
	if (app.font) {
		pango_font_description_free(app.font);
		pango_font_description_free(app.font_bold);
		app.font = app.font_bold = NULL;
	}
	g_clear_object(&app.im);
	vt_grid_free(&app.grid);
	g_clear_pointer(&app.clip_cache, g_free);
	g_clear_pointer(&app.args, g_free);
}

/* ---- command line ----------------------------------------------------- */

static int print_version(void)
{
	char kg[4096], *out = NULL;
	char *argv[] = { kg, (char *)"-V", NULL };

	printf("kg-gui %s (GTK %u.%u.%u)\n", KG_VERSION_STRING,
	    gtk_get_major_version(), gtk_get_minor_version(),
	    gtk_get_micro_version());
	gui_child_find_kg(kg, sizeof(kg));
	if (g_spawn_sync(NULL, argv, NULL,
		G_SPAWN_SEARCH_PATH | G_SPAWN_STDERR_TO_DEV_NULL, NULL, NULL,
		&out, NULL, NULL, NULL)
	    && out) {
		printf("%s", out);
	}
	g_free(out);
	return 0;
}

static int usage(void)
{
	printf("Usage: kg-gui [-QR] [file ...]\n"
	       "       kg-gui -V | -h\n\n"
	       "Runs kg in a window.  Other arguments go to kg unchanged;\n"
	       "KG_GUI_KG=/path/to/kg picks the kg to run.\n");
	return 0;
}

int main(int argc, char **argv)
{
	GtkApplication *gapp;
	char *prog[] = { argv[0], NULL };
	int i, status;

	for (i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--") == 0) {
			break;
		}
		if (strcmp(argv[i], "-V") == 0) {
			return print_version();
		}
		if (strcmp(argv[i], "-h") == 0) {
			return usage();
		}
	}
	app.args = g_new0(char *, (gsize)argc);
	for (i = 1; i < argc; i++) {
		app.args[i - 1] = argv[i];
	}
	g_set_prgname(KG_APP_ID);
	gapp = gtk_application_new(KG_APP_ID, G_APPLICATION_NON_UNIQUE);
	g_signal_connect(gapp, "activate", G_CALLBACK(activate), NULL);
	status = g_application_run(G_APPLICATION(gapp), 1, prog);
	g_object_unref(gapp);
	cleanup_app();
	return status;
}
