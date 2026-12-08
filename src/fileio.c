/* =============================== File I/O ================================= */

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#ifdef _WIN32
#include "platform.h"
#else
#include <sys/types.h>
#include <time.h>
#include <unistd.h>
#endif

#include "bufhandle.h"
#include "bufmgr.h"
#include "def.h"
#include "edit.h"
#include "event.h"
#include "kbd.h"
#include "perf.h"
#include "syntax.h"

/* The comparison is a memcmp, which is only total if the identity carries no
 * padding.  Ordering the fields widest-first makes that so; assert it rather
 * than trust it. */
static_assert(
    sizeof(struct file_identity) == 6 * sizeof(uint64_t) + 2 * sizeof(uint32_t),
    "struct file_identity must be padding-free to be compared as bytes");

/* st_mtim/st_ctim are POSIX.1-2008; kg builds with _POSIX_C_SOURCE=200809L.
 * A platform offering only second-resolution st_mtime would need the
 * nanoseconds zeroed here, which weakens same-second rewrite detection to
 * device/inode/size/ctime alone. */
static void file_identity_from_stat(
    struct file_identity *id, const struct stat *st)
{
	id->present = 1;
	id->device = (uint64_t)st->st_dev;
	id->inode = (uint64_t)st->st_ino;
	id->size = (uint64_t)st->st_size;
#ifdef _WIN32
	/* The CRT's stat() and fstat() do not agree on the device of the same
	 * file, and neither has an inode: a buffer would read "(changed)" the
	 * moment it was loaded.  Size and times are what identify it here. */
	id->device = 0;
	id->inode = 0;
	id->mtime_sec = (int64_t)st->st_mtime;
	id->ctime_sec = (int64_t)st->st_ctime;
	id->mtime_nsec = 0;
	id->ctime_nsec = 0;
#else
#ifdef __APPLE__
#define KG_ST_MTIM st_mtimespec
#define KG_ST_CTIM st_ctimespec
#else
#define KG_ST_MTIM st_mtim
#define KG_ST_CTIM st_ctim
#endif
	id->mtime_sec = (int64_t)st->KG_ST_MTIM.tv_sec;
	id->ctime_sec = (int64_t)st->KG_ST_CTIM.tv_sec;
	id->mtime_nsec = (uint32_t)st->KG_ST_MTIM.tv_nsec;
	id->ctime_nsec = (uint32_t)st->KG_ST_CTIM.tv_nsec;
#endif
}

/* Sample what `path` names right now.  Returns 0 when the answer is known —
 * including "nothing is there", which stat() reports precisely — and -1 with
 * `out->valid` false when it could not be determined at all. */
int file_snapshot_path(const char *path, struct file_snapshot *out)
{
	struct stat st;

	memset(out, 0, sizeof(*out));
	if (path && stat(path, &st) == 0) {
		file_identity_from_stat(&out->id, &st);
		out->valid = true;
		return 0;
	}
	/* An absent file is a state we know.  EACCES, EIO, ELOOP and a
	 * buffer with no filename at all are states we do not. */
	out->valid = (path && errno == ENOENT);
	return out->valid ? 0 : -1;
}

/* Same, for a descriptor already open on the file. */
int file_snapshot_fd(int fd, struct file_snapshot *out)
{
	struct stat st;

	memset(out, 0, sizeof(*out));
	if (fstat(fd, &st) != 0) {
		return -1;
	}
	file_identity_from_stat(&out->id, &st);
	out->valid = true;
	return 0;
}

/* Compare what the buffer accepted against what is there now.  Anything we
 * could not sample is FILE_UNKNOWN: never FILE_SAME, because "unable to
 * check" is not "unchanged". */
enum file_change_state file_snapshot_compare(
    const struct file_snapshot *accepted, const struct file_snapshot *now)
{
	if (!accepted->valid || !now->valid) {
		return FILE_UNKNOWN;
	}
	return memcmp(&accepted->id, &now->id, sizeof(accepted->id)) == 0
	    ? FILE_SAME
	    : FILE_DIFFERENT;
}

enum file_change_state file_snapshot_compare_path(
    const char *path, const struct file_snapshot *accepted)
{
	struct file_snapshot now;

	/* A failed sample leaves now.valid false, which compare reads as
	 * FILE_UNKNOWN. */
	(void)file_snapshot_path(path, &now);
	return file_snapshot_compare(accepted, &now);
}

/* Refresh the on-disk snapshot for the active buffer.  Called after a
 * successful open or save so the auto-revert poll and the save conflict
 * check have a baseline. */
void editor_snapshot_disk(void)
{
	bcur()->disk_changed = 0;
	(void)file_snapshot_path(bcur()->filename, &bcur()->disk);
}

/* Function pointer for write syscall, allows mocking in unit tests. */
ssize_t (*editor_write_fn)(int fd, const void *buf, size_t count) = write;
int (*editor_fsync_fn)(int fd) = fsync;
int (*editor_close_fn)(int fd) = close;
int (*editor_rename_fn)(const char *oldpath, const char *newpath) = rename;
ssize_t (*editor_read_fn)(int fd, void *buf, size_t count) = read;

/* Loop until all bytes are written, retrying on EINTR and handling short
 * writes. */
ssize_t write_all(int fd, const char *buf, size_t len)
{
	size_t total = 0;
	while (total < len) {
		ssize_t n = editor_write_fn(fd, buf + total, len - total);
		if (n == -1) {
			if (errno == EINTR) {
				continue;
			}
			return -1;
		}
		if (n == 0) {
			errno = EIO;
			return -1;
		}
		total += n;
	}
	return (ssize_t)total;
}

/* Injected between the last identity check and the rename, so a test can
 * replace the destination in exactly that window instead of racing for it.
 * NULL in every build; only the unit tests set it. */
void (*editor_pre_rename_hook_fn)(const char *path) = NULL;

/* Write row storage atomically to filename.  Returns 0 on success, 1 on error
 * with errno set.  `accepted`, when non-NULL and valid, is the on-disk state
 * the caller agreed to replace: the destination is checked against it once
 * more just before the swap and the write fails with ESTALE if some other
 * process got there first. */
int editor_write_rows_to_file(const char *filename, erow *rows, int numrows,
    int *out_len, const struct file_snapshot *accepted)
{
	char *buf = NULL;
	int len = 0;
	char resolved_path[PATH_MAX];
	const char *target_path = filename;
	char dir[PATH_MAX];
	char temp_template[PATH_MAX + 32];
	int temp_fd = -1;
	int temp_opened = 0;
	int temp_created = 0;
	struct stat st;

	if (out_len) {
		*out_len = 0;
	}
	buf = editor_rows_to_string(rows, numrows, &len);
	if (!buf) {
		errno = ENOMEM;
		return 1;
	}

	/* lstat(), not stat(): a symlink is resolved and its *target* is the
	 * file replaced, so saving through a link keeps the link. */
	if (lstat(filename, &st) == 0 && S_ISLNK(st.st_mode)) {
		if (realpath(filename, resolved_path) != NULL) {
			target_path = resolved_path;
		}
	}

	/* The temp file is created beside the target so the rename stays
	 * within one filesystem. */
	if (snprintf(dir, sizeof(dir), "%s", target_path) >= (int)sizeof(dir)) {
		errno = ENAMETOOLONG;
		goto err_cleanup;
	}
	if (path_parent_dir(dir) != 0) {
		strcpy(dir, ".");
	}

	/* "/.kgtempXXXXXX" needs 14 bytes including its NUL; the extra 32
	 * leaves room beyond PATH_MAX for the generated template. */
	int snprintf_res = snprintf(
	    temp_template, sizeof(temp_template), "%s/.kgtempXXXXXX", dir);
	if (snprintf_res < 0 || (size_t)snprintf_res >= sizeof(temp_template)) {
		errno = ENAMETOOLONG;
		goto err_cleanup;
	}

	/* Call mkstemp() to open the temp file */
	temp_fd = mkstemp(temp_template);
	if (temp_fd == -1) {
		goto err_cleanup;
	}
	temp_opened = 1;
	temp_created = 1;

	/* Replacements retain ordinary permissions only.  Atomic rename creates
	 * a new inode, so ownership, ACLs, xattrs, hard links, and special mode
	 * bits are not preserved.  A new file follows the process umask like
	 * open(2).
	 */
#ifndef _WIN32
	mode_t mode;
	struct stat target_st;
	if (stat(target_path, &target_st) == 0) {
		mode = target_st.st_mode & 0777;
	} else {
		mode_t mask = umask(0);
		umask(mask);
		mode = 0666 & ~mask;
	}

	/* Apply permissions using fchmod() */
	if (fchmod(temp_fd, mode) == -1) {
		goto err_cleanup;
	}
#endif

	/* Write entire content to temp file */
	if (write_all(temp_fd, buf, len) == -1) {
		goto err_cleanup;
	}

	/* Flush file data before rename.  Filesystems that reject fsync()
	 * report save failure. */
	if (editor_fsync_fn(temp_fd) == -1) {
		goto err_cleanup;
	}

	/* Close the temp file */
	/* Do not retry close after an error: the descriptor may already be
	 * closed. The pathname is still unlinked by the common failure cleanup.
	 */
	int close_fd = temp_fd;
	temp_fd = -1;
	temp_opened = 0;
	if (editor_close_fn(close_fd) == -1) {
		goto err_cleanup;
	}

	if (editor_pre_rename_hook_fn) {
		editor_pre_rename_hook_fn(target_path);
	}

	/* Last look before the swap: the object about to be replaced must
	 * still be the one whose replacement was agreed to.  This narrows the
	 * window to the microseconds between here and the rename; without a
	 * renameat2(RENAME_EXCHANGE) it cannot be closed entirely, and the
	 * long, interesting window — the one containing a user prompt — is
	 * the one this covers. */
	if (accepted && accepted->valid
	    && file_snapshot_compare_path(target_path, accepted) != FILE_SAME) {
		errno = ESTALE;
		goto err_cleanup;
	}

	/* Rename temp file over target_path */
	if (editor_rename_fn(temp_template, target_path) == -1) {
		goto err_cleanup;
	}

	/* Flush the directory entry so the rename itself survives a crash.
	 * Best effort by design: fsync() on a directory descriptor is EINVAL
	 * on several filesystems, and a directory that cannot be opened or
	 * flushed does not make the rename that already happened any less
	 * done — the data was fsync()ed before the swap either way. */
	int dirfd = open(dir,
	    O_RDONLY
#ifdef O_DIRECTORY
		| O_DIRECTORY
#endif
#ifdef O_CLOEXEC
		| O_CLOEXEC
#endif
	);
	if (dirfd >= 0) {
		(void)editor_fsync_fn(dirfd);
		close(dirfd);
	}

	free(buf);
	if (out_len) {
		*out_len = len;
	}
	return 0;

err_cleanup: {
	int saved_errno = errno;
	if (temp_opened) {
		close(temp_fd);
	}
	if (temp_created) {
		unlink(temp_template);
	}
	free(buf);
	errno = saved_errno;
	return 1;
}
}

/* The staged array is edit.h's row builder: these rows belong to no
 * buffer yet, so building them raw is not the same claim as writing a
 * live buffer's text by hand. */
static int load_append_row(
    struct temp_load_result *res, const char *line, size_t linelen)
{
	if (!kg_row_builder_add_line(
		&res->row, &res->numrows, &res->row_capacity, line, linelen)) {
		return -1;
	}
	return 0;
}

/* Render every staged row, then prepare the backend's whole-buffer state
 * against all of them at once, with the syntax the staged filename selects.
 * That order is the point of the staged load (Phase 4 of
 * doc/plans/kg-tree-sitter-plan.md): a backend that parses the document
 * rather than scanning it row by row has to be shown the finished text, and
 * it has to be shown it before anything is published.
 *
 * Syntax selection happens once here rather than once per row.  It reads
 * only the filename, but for a file with no recognised extension it
 * re-opens the file to look for a hash-bang, so the old per-row call
 * opened and read the file once per line.
 *
 * The prepared state stays in `res` until commit_load_result() hands it to
 * the buffer that adopts the rows, or free_load_result() throws it away
 * with them.
 *
 * Returns 0, or -1 with errno set when a row could not be rendered or the
 * preparation ran out of memory. */
static int load_stage_rows(struct temp_load_result *res)
{
	struct editor_buffer probe = { 0 };
	int ok = 0;

	editor_select_syntax_highlight(&probe, res->filename);
	if (kg_row_builder_render(res->row, res->numrows) != 0) {
		return -1;
	}
	res->syntax_state = syntax_prepare_rows(
	    res->row, res->numrows, probe.syntax, res->filename, &ok);
	if (!ok) {
		errno = ENOMEM;
		return -1;
	}
	return 0;
}

/* Roll a partial load back and report it.  free_load_result() must not
 * be allowed to disturb the errno the caller has to see. */
static int load_failed(struct temp_load_result *res, int saved_errno)
{
	free_load_result(res);
	errno = saved_errno;
	return -1;
}

/* Read `fp` line by line into staged rows, dropping one trailing '\n' or
 * '\r' per line and opening a final empty row when the file ended with
 * one.  Returns 0, or -1 with errno set; the caller still has to ask
 * ferror() whether the read itself ended badly. */
static int load_read_rows(FILE *fp, struct temp_load_result *res)
{
	char *line = NULL;
	size_t linecap = 0;
	ssize_t linelen;
	int ended_with_newline = 0;
	int rc = 0;

	while ((linelen = getline(&line, &linecap, fp)) != -1) {
		ended_with_newline = 0;
		if (linelen > 0
		    && (line[linelen - 1] == '\n'
			|| line[linelen - 1] == '\r')) {
			line[--linelen] = '\0';
			ended_with_newline = 1;
		}

		if (load_append_row(res, line, (size_t)linelen) != 0) {
			rc = -1;
			break;
		}
	}
	if (rc == 0 && ended_with_newline) {
		rc = load_append_row(res, "", 0);
	}
	free(line);
	return rc;
}

int load_file_transactional(const char *filename, struct temp_load_result *res)
{
	FILE *fp;
	int saved_errno;

	KG_PERF_INC(KG_PERF_LOAD);
	memset(res, 0, sizeof(*res));
	res->filename = strdup(filename);
	if (!res->filename) {
		errno = ENOMEM;
		return -1;
	}

	fp = fopen(filename, "r");
	if (!fp) {
		if (errno == ENOENT) {
			/* Visiting a file that is not there is Emacs' new
			 * file, and "nothing is there" is a state we know:
			 * record it as such rather than leaving the
			 * snapshot unsampled, which the save path would
			 * read as "cannot verify" and ask about.  Recorded
			 * from what this fopen() just observed, not from a
			 * second stat(): a file that appears in between is
			 * one this buffer never accepted, and the save is
			 * meant to notice it. */
			res->disk.valid = true;
			return 0;
		}
		free(res->filename);
		res->filename = NULL;
		return -1;
	}

	(void)file_snapshot_fd(fileno(fp), &res->disk);

	if (load_read_rows(fp, res) != 0) {
		saved_errno = errno;
		fclose(fp);
		return load_failed(res, saved_errno);
	}
	if (ferror(fp)) {
		saved_errno = errno ? errno : EIO;
		fclose(fp);
		return load_failed(res, saved_errno);
	}
	if (fclose(fp) != 0) {
		return load_failed(res, errno);
	}

	/* One render and highlight pass over the staged rows, after the
	 * file is closed: the shebang probe in syntax selection opens it
	 * again. */
	if (load_stage_rows(res) != 0) {
		return load_failed(res, errno);
	}

	return 0;
}

void commit_load_result(struct temp_load_result *res)
{
	/* kg_buffer_adopt_rows() is the one publication point: it frees
	 * whatever bcur() held, installs the staged rows, and leaves
	 * res->row an empty (still valid) staged array. */
	kg_buffer_adopt_rows(
	    bcur(), &res->row, &res->numrows, &res->row_capacity);

	free(bcur()->filename);
	bcur()->filename = res->filename;
	res->filename = NULL;
	bcur()->disk = res->disk;
	bcur()->disk_changed = 0;

	/* The staged pass (load_stage_rows()) already rendered and
	 * highlighted every row in order, with the syntax this filename
	 * selects, so re-highlighting here would recompute the same hl and
	 * hl_oc for every row -- two full passes over the buffer on every
	 * open.  The selection itself stays: the staged pass made it on a
	 * throwaway buffer record, and this is the one that keeps the rows.
	 *
	 * test_load_highlight_is_final() in test/test_perf.c is the proof:
	 * it compares every row's hl bytes and hl_oc after a load against a
	 * from-scratch editor_rehighlight_all(). */
	editor_select_syntax_highlight(bcur(), bcur()->filename);

	/* The staged pass's backend state, transferred last -- after the
	 * rows it was prepared against and after the mode it was prepared
	 * under.  Ordering, not identity comparison, is what makes that
	 * safe: kg_buffer_adopt_rows() above releases whatever state the
	 * outgoing content had, and mode selection is the other release
	 * point, so putting the adopt after both of them means no release
	 * can run between the handover and the next edit.  (The mode
	 * selected here is by construction the one the staged pass used --
	 * same function, same filename -- so a "did the mode change" test
	 * would answer no; but that is a property of two calls agreeing,
	 * and this ordering holds even if one day they do not.) */
	syntax_state_adopt(bcur(), res->syntax_state);
	res->syntax_state = NULL;
}

void free_load_result(struct temp_load_result *res)
{
	if (!res) {
		return;
	}
	free(res->filename);
	res->filename = NULL;
	/* An abandoned load: the state was prepared against rows no buffer
	 * will ever hold.  NULL here after a commit, which took it. */
	syntax_state_discard(res->syntax_state);
	res->syntax_state = NULL;
	kg_row_builder_free(&res->row, &res->numrows, &res->row_capacity);
}

/* Load the specified program in the editor memory and returns 0 on success
 * or 1 on error. */
int editor_open(char *filename)
{
	struct temp_load_result res;

	/* A directory is not an error: it lists, as in Emacs.  The listing
	 * replaces the current buffer's contents without touching the buffer
	 * table, so every caller keeps owning the slot it loads into. */
	if (path_is_dir(filename)) {
		return dired_fill_current(filename);
	}

	if (load_file_transactional(filename, &res) != 0) {
		editor_set_status_message(
		    "Error opening %s: %s", filename, strerror(errno));
		free_load_result(&res);
		return 1;
	}
	commit_load_result(&res);
	free_load_result(&res);
	undo_mark_clean(); /* Mark initial file state as clean */
	return 0;
}

/* The decision an ordinary save needs: the object on disk must still be the
 * one this buffer accepted.  Returns 1 to proceed.  A "save anyway" answer
 * moves `accepted` on to the state the user just agreed to overwrite, which
 * is what the write then guards against — otherwise the guard would refuse
 * the very save that was authorised. */
int confirm_save_over_accepted(
    int fd, const char *path, struct file_snapshot *accepted)
{
	struct file_snapshot now;
	enum file_change_state state;
	int answered;

	(void)file_snapshot_path(path, &now);
	state = file_snapshot_compare(accepted, &now);
	if (state == FILE_SAME) {
		return 1;
	}
	if (state == FILE_UNKNOWN) {
		answered = editor_confirm_yn(
		    fd, "Cannot verify %s on disk.  Save anyway? (y/n) ", path);
	} else {
		answered = editor_confirm_yn(
		    fd, "File %s changed on disk.  Save anyway? (y/n) ", path);
	}
	if (!answered) {
		return 0;
	}
	*accepted = now;
	return 1;
}

/* The decision adopting a name needs: prompts whenever `path` names an
 * existing object that is not the exact file this buffer already accepted.
 * Metadata equality is never allowed to answer "does this destination
 * exist?" — only the absence of an object is. */
static int confirm_destination_exists(
    int fd, const char *path, const struct file_snapshot *accepted)
{
	struct file_snapshot dest;

	(void)file_snapshot_path(path, &dest);
	if (!dest.valid) {
		return editor_confirm_yn(
		    fd, "Cannot verify %s on disk.  Save anyway? (y/n) ", path);
	}
	if (!dest.id.present
	    || file_snapshot_compare(accepted, &dest) == FILE_SAME) {
		return 1;
	}
	return editor_confirm_yn(
	    fd, "File %s exists.  Overwrite? (y/n) ", path);
}

/* The write itself, plus this producer's two lifecycle events around it:
 * before-save is reserved and published ahead of the write, so a full
 * event queue refuses the whole save with the file untouched; after-save
 * is reserved only once the write has run, since only then is its
 * success/failure payload known.  That second reservation is the one
 * refusal this producer cannot make -- the write has already committed
 * (or definitively failed) by the time it is taken, so a lost reservation
 * there can only cost the after-save event, never undo the write.  Rolls
 * `bcur()->filename`/`syntax` back to `old_filename`/`old_syntax` on a
 * failed write when `name_changed`, matching editor_save_named()'s prior
 * inline behaviour.  Returns 0 on success, 1 on failure, status message
 * already set either way. */
static int editor_save_commit(int name_changed, char *old_filename,
    struct editor_syntax *old_syntax, const struct file_snapshot *accepted)
{
	struct kg_buffer_handle handle = buf_handle_of(bcur());
	struct kg_event_reservation res = kg_event_reserve_lifecycle();
	int len = 0;
	int write_failed;
	int saved_errno;

	if (!res.valid) {
		editor_set_status_message(
		    "Too many pending events; %s not saved", bcur()->filename);
		return 1;
	}
	kg_event_publish_lifecycle(&res, kg_event_make_before_save(handle));

	write_failed = editor_write_rows_to_file(
	    bcur()->filename, bcur()->row, bcur()->numrows, &len, accepted);
	saved_errno = errno;

	res = kg_event_reserve_lifecycle();
	if (res.valid) {
		kg_event_publish_lifecycle(
		    &res, kg_event_make_after_save(handle, !write_failed));
	}

	if (write_failed) {
		if (name_changed) {
			free(bcur()->filename);
			bcur()->filename = old_filename;
			bcur()->syntax = old_syntax;
		}
		if (saved_errno == ESTALE) {
			/* The guard in editor_write_rows_to_file() refused: say
			 * what happened rather than render ESTALE as "Stale
			 * file handle". */
			editor_set_status_message("%s changed on disk during "
						  "the save; nothing written",
			    bcur()->filename);
			return 1;
		}
		editor_set_status_message("Error writing %s: %s",
		    bcur()->filename, strerror(saved_errno));
		return 1;
	}

	if (name_changed) {
		free(old_filename);
		/* The buffer now stands for a file on disk, whatever it stood
		 * for before.  Cleared here rather than at the assignment
		 * above so the rollback branch has nothing to undo. */
		bcur()->no_file = 0;
		for (int i = 0; i < bcur()->numrows; i++) {
			editor_update_syntax(bcur(), &bcur()->row[i]);
		}
	}

	bcur()->dirty = 0;
	undo_mark_clean(); /* Mark this state as clean for undo tracking */
	editor_snapshot_disk();
	editor_set_status_message("Wrote %s (%d bytes)", bcur()->filename, len);
	return 0;
}

/* Save the current file on disk. Return 0 on success, 1 on error.
 * A buffer that visits no file -- one of kg's *special* ones, or one
 * created by name -- prompts for a name, which is Emacs' save-buffer
 * falling through to write-file.
 * `destination_decided` is set by write-file, which has already asked about
 * the destination it is adopting; asking again here would double-prompt.
 * Write-file also adopts the destination -- name and `no_file` both --
 * before calling, so the buffer it hands over already visits a file and
 * never reaches the prompt above. */
static int editor_save_named(int fd, int destination_decided)
{
	char *newfilename;
	char *old_filename = NULL;
	struct editor_syntax *old_syntax = NULL;
	int name_changed = 0;
	/* The state the write may replace.  NULL whenever the buffer is
	 * adopting a name rather than rewriting its own file: bcur()->disk
	 * then still describes the file it came from, which says nothing
	 * about the destination. */
	const struct file_snapshot *accepted = &bcur()->disk;

	if (destination_decided) {
		accepted = NULL;
	}

	if (!buf_visits_file(bcur())) {
		char newname[256];

		editor_prompt_prefill_dir(newname, sizeof(newname));
		if (editor_read_line_path(
			fd, "Write file: ", newname, sizeof(newname))
			!= MINIBUF_ACCEPTED
		    || !newname[0]) {
			return 1;
		}

		/* Ask *before* mutating the buffer's filename or syntax so a
		 * "no" answer leaves the buffer untouched. */
		if (!confirm_destination_exists(fd, newname, &bcur()->disk)) {
			editor_set_status_message("Save aborted");
			return 1;
		}

		newfilename = strdup(newname);
		if (!newfilename) {
			editor_set_status_message("Out of memory");
			return 1;
		}

		old_filename = bcur()->filename;
		old_syntax = bcur()->syntax;
		name_changed = 1;

		bcur()->filename = newfilename;
		editor_select_syntax_highlight(bcur(), bcur()->filename);
		accepted = NULL;
	} else if (!destination_decided
	    && !confirm_save_over_accepted(
		fd, bcur()->filename, &bcur()->disk)) {
		editor_set_status_message("Save aborted");
		return 1;
	}

	return editor_save_commit(
	    name_changed, old_filename, old_syntax, accepted);
}

int editor_save(int fd) { return editor_save_named(fd, 0); }

/* Prompt for a new filename, write the buffer there, and adopt that name.
 * This is Emacs C-x C-w (write-file / save as). */
void editor_write_file(int fd)
{
	char newname[256];
	char *newfilename;

	editor_prompt_prefill_dir(newname, sizeof(newname));
	if (editor_read_line_path(fd, "Write file: ", newname, sizeof(newname))
		!= MINIBUF_ACCEPTED
	    || !newname[0]) {
		return;
	}

	/* The destination question belongs here, against the typed name and
	 * before it is adopted: once bcur()->filename says the buffer owns the
	 * name, a save can only ask whether that file changed, which is a
	 * different question about a different file. */
	if (!confirm_destination_exists(fd, newname, &bcur()->disk)) {
		editor_set_status_message("Save aborted");
		return;
	}

	newfilename = strdup(newname);
	if (!newfilename) {
		editor_set_status_message("Out of memory");
		return;
	}

	char *old_filename = bcur()->filename;
	struct editor_syntax *old_syntax = bcur()->syntax;
	struct file_snapshot old_disk = bcur()->disk;
	int old_no_file = bcur()->no_file;

	/* The destination is adopted whole before the write: the buffer
	 * visits a file from here on, which is what keeps editor_save_named()
	 * from opening a second "Write file:" prompt for a buffer that
	 * visited nothing a moment ago. */
	bcur()->filename = newfilename;
	bcur()->no_file = 0;
	editor_select_syntax_highlight(bcur(), bcur()->filename);

	if (editor_save_named(fd, 1) != 0) {
		/* Save failed: restore the previous name, syntax and snapshot
		 * together — a buffer left holding another file's metadata
		 * would measure its next save against the wrong file. */
		free(bcur()->filename);
		bcur()->filename = old_filename;
		bcur()->syntax = old_syntax;
		bcur()->disk = old_disk;
		bcur()->no_file = old_no_file;
	} else {
		/* Save succeeded: free the old filename and update syntax of
		 * rows */
		free(old_filename);
		for (int i = 0; i < bcur()->numrows; i++) {
			editor_update_syntax(bcur(), &bcur()->row[i]);
		}
	}
}

/* Read everything `fd` will give into one fresh allocation.  Returns 0 with
 * *out and *out_len set (the caller frees), or -1 with errno set and nothing
 * allocated.  A short read is a read, not an end; EINTR is a retry, not a
 * failure; and the buffer grows through the checked helpers, so an
 * impossible length fails loudly instead of wrapping. */
int file_read_all(int fd, char **out, size_t *out_len)
{
	char *buf = NULL;
	size_t len = 0, cap = 0;
	char tmp[4096];
	ssize_t n;

	while ((n = editor_read_fn(fd, tmp, sizeof(tmp))) != 0) {
		size_t need, want;
		char *newbuf;

		if (n < 0) {
			if (errno == EINTR) {
				continue;
			}
			goto fail;
		}
		/* n is at most sizeof(tmp), so only `len` can overflow. */
		if (!checked_add_size_t(&need, len, (size_t)n + 1)) {
			errno = EOVERFLOW;
			goto fail;
		}
		/* !buf is implied by need > cap on the first pass; spelling it
		 * out keeps gcc's analyzer from reading the memcpy below as a
		 * possible NULL destination. */
		if (!buf || need > cap) {
			if (!checked_mul_size_t(&want, need, 2)) {
				want = need;
			}
			newbuf = realloc(buf, want);
			if (!newbuf) {
				errno = ENOMEM;
				goto fail;
			}
			buf = newbuf;
			cap = want;
		}
		memcpy(buf + len, tmp, (size_t)n);
		len += (size_t)n;
	}
	*out = buf;
	*out_len = len;
	return 0;

fail: {
	int saved_errno = errno;
	free(buf);
	errno = saved_errno;
	return -1;
}
}

/* Prompt for a filename and insert its contents at point.
 * This is Emacs C-x i (insert-file). */
void editor_insert_file(int fd)
{
	char filename[256];
	char *buf = NULL;
	size_t buflen = 0;
	int buflen_int;
	int filefd;

	editor_prompt_prefill_dir(filename, sizeof(filename));
	if (editor_read_line_path(
		fd, "Insert file: ", filename, sizeof(filename))
		!= MINIBUF_ACCEPTED
	    || !filename[0]) {
		return;
	}

	filefd = open(filename,
	    O_RDONLY
#ifdef O_CLOEXEC
		| O_CLOEXEC
#endif
	);
	if (filefd < 0) {
		editor_set_status_message(
		    "Cannot open %s: %s", filename, strerror(errno));
		return;
	}

	/* Nothing below this point touches the buffer or the undo stack until
	 * the whole file is staged, so every failure leaves both untouched. */
	if (file_read_all(filefd, &buf, &buflen) != 0) {
		int saved_errno = errno;

		close(filefd);
		editor_set_status_message(
		    "Error reading %s: %s", filename, strerror(saved_errno));
		return;
	}
	close(filefd);

	/* Strip a single trailing newline to avoid inserting a spurious blank
	 * line — most text files end with \n but we're inserting mid-buffer.
	 * A file that was nothing but that newline is then empty, and says so
	 * rather than pushing an undo record for no bytes. */
	if (buflen > 0 && buf[buflen - 1] == '\n') {
		buflen--;
	}
	if (buflen == 0) {
		free(buf);
		editor_set_status_message("(empty file)");
		return;
	}
	if (!checked_size_to_int(&buflen_int, buflen)) {
		free(buf);
		editor_set_status_message(
		    "%s is too large to insert", filename);
		return;
	}

	editor_insert_text_at_point(buf, buflen_int);
	free(buf);

	editor_set_status_message("Inserted %s", filename);
}
