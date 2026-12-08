/* test.c — global definitions for the test harness */

#include "test.h"
#include "../src/def.h"
#include <stdlib.h>
#include <string.h>

/* No-op defaults for binaries that do not link marker.o/decor.o; the real
 * definitions override them.  A weak *definition* resolves everywhere,
 * where an undefined weak reference is rejected by Mach-O's ld. */
void __attribute__((weak)) kg_marker_store_free(struct editor_buffer *b)
{
	(void)b;
}

void __attribute__((weak)) kg_decor_store_free(struct editor_buffer *b)
{
	(void)b;
}

int tests_run = 0;
int tests_failed = 0;

void free_all_rows(void)
{
	int i;

	for (i = 0; i < bcur()->numrows; i++) {
		editor_free_row(&bcur()->row[i]);
	}
	free(bcur()->row);
	/* The row array carries a capacity (editor_rows_reserve()), so
	 * dropping the rows has to drop it too: a stale capacity over a
	 * freed pointer is what the next editor_insert_row() would write
	 * through.  The dirty flag goes with them: it used to be cleared by
	 * the memset(&editor, ...) every setup() does, and it no longer
	 * lives in that struct. */
	bcur()->row = NULL;
	bcur()->numrows = 0;
	bcur()->row_capacity = 0;
	bcur()->dirty = 0;
}

/* Reset the current buffer: drop its rows and its undo history, and clear
 * every field a buffer owns.  Test setups used to get this for free from
 * `memset(&editor, 0, sizeof(editor))`; a buffer's state no longer lives in
 * that struct, so a flag one test set (read-only, say) would otherwise
 * still be set in the next.  The slot keeps its identity: these tests never
 * switch buffers, and handing out a fresh id per setup would only churn. */
void reset_current_buffer(void)
{
	struct editor_buffer *b = bcur();
	struct editor_buffer keep = *b;

	free_all_rows();
	kg_decor_store_free(b);
	kg_marker_store_free(b);
	memset(b, 0, sizeof(*b));
	/* A slot holding a buffer has an identity, or no view can attach to
	 * it: buf_resolve() reads id 0 as "no buffer".  bufmgr.c's counter
	 * is private and not every suite links it, so a harness-made buffer
	 * mints its own -- it only has to be nonzero, since these tests
	 * never hand the slot to a second buffer. */
	b->id = keep.id ? keep.id : 1;
	b->generation = keep.generation;
	/* The undo chain stays put: setups pair this with undo_free() and
	 * undo_init(), and a stack dropped here would be a stack leaked. */
	b->undostack = keep.undostack;
	b->readonly_override = -1;
	b->active = 1;
	b->truncate_lines = 1;
	b->saved_truncate_lines = 1;
}

/* Reset the selected window's view: point, scroll and goal column.  Its
 * geometry is left alone, because setups set that themselves.  Like
 * reset_current_buffer(), this used to be part of what
 * `memset(&editor, 0, sizeof(editor))` did; the view now belongs to the
 * window. */
void reset_current_view(void)
{
	struct editor_window *w = wcur();

	w->cx = 0;
	w->cy = 0;
	w->rowoff = 0;
	w->coloff = 0;
	w->rowoff_visual = 0;
	w->desired_visual_col = -1;
}

struct kg_buffer_handle __attribute__((weak)) buf_handle(int slot)
{
	struct kg_buffer_handle h = { -1, 0, 0 };
	if (slot >= 0 && slot < MAX_BUFFERS && buflist[slot].active
	    && buflist[slot].id != 0) {
		h.slot = slot;
		h.id = buflist[slot].id;
		h.generation = buflist[slot].generation;
	}
	return h;
}

struct kg_buffer_handle __attribute__((weak)) buf_handle_of(
    const struct editor_buffer *b)
{
	int i;

	for (i = 0; b && i < MAX_BUFFERS; i++) {
		if (b == &buflist[i]) {
			return buf_handle(i);
		}
	}
	return (struct kg_buffer_handle) { -1, 0, 0 };
}

struct editor_buffer *__attribute__((weak)) buf_resolve(
    struct kg_buffer_handle handle)
{
	struct editor_buffer *b;

	if (handle.slot < 0 || handle.slot >= MAX_BUFFERS) {
		return NULL;
	}
	b = &buflist[handle.slot];
	if (!b->active || handle.id == 0 || b->id != handle.id
	    || b->generation != handle.generation) {
		return NULL;
	}
	return b;
}

/* Weak stand-in for kg_lisp_variable_string(): the suites that never
 * link the Lisp adapter still link spell_core.o (TEST_SRCS_OBJS, for
 * editor_cleanup()'s spell_shutdown()), and that object reads
 * `spell-language' on every check.  Weak so the suites that DO link
 * Lisp keep the real reader; strong here would collide with it. */
size_t __attribute__((weak)) kg_lisp_variable_string(
    const char *name, char *out, size_t outsize)
{
	(void)name;
	if (out && outsize > 0) {
		out[0] = '\0';
	}
	return 0;
}

/* Weak stand-in for kg_frontend_osc_in(): tty.o hands kg -G's clipboard
 * strings to it, and no suite but test_frontend (which runs the real
 * kg) has the kill ring and the Lisp adapter behind it. */
void __attribute__((weak)) kg_frontend_osc_in(const char *payload, size_t len)
{
	(void)payload;
	(void)len;
}
