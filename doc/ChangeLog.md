# Change Log

All relevant changes to the project are documented in this file.

## [UNRELEASED][] - unreleased

### Changes

- **kg can run in a window.**  `kg-gui`, an optional GTK4 front end
  (`make WITH_GUI=1`, installed by `make install-gui`), starts the
  editor as `kg -G` on pipes and draws what it sends, so every key,
  mode and init file works as in a terminal.  The system clipboard follows
  the kill ring (OSC 52 both ways, once per command, never echoed back;
  `(setq kg-gui-inhibit-clipboard t)` turns it off), the window title
  follows the buffer, and font and colours come from
  `~/.config/kg/gui.conf`.  `-G` itself is always built in and is not for
  interactive use: no termios, no `$TERM` gates, size in band as
  `CSI 8 ; rows ; cols t`, `C-z` refused, a closed pipe a normal exit.
  A new icon (CC0-1.0), `.desktop` file and AppStream metainfo for the
  application ID `se.bjodah.kg` ship with it; the portable half of the GUI
  (`gui/`) is unit-tested and fuzzed in every build.  See kg-gui(1).

- **Completion is vertico-shaped now.**  The `M-x`, `C-x C-f` and
  `C-x b` prompts used to narrow substring-style into an inline
  `{a | b}` list, ido-style.  Typing now narrows orderless -- every
  space-separated token must occur in the name, in any order, so
  `word up` reaches `upcase-word` -- and the matches show as a vertical
  popup of up to ten rows above the echo area, with the selection
  marked `>` and one annotation per row (each command's summary,
  `/` for directories, `open` for already-open files).
  `C-n`/`C-p` and Up/Down cycle alongside the historical Left/Right
  and `C-f`/`C-b` (in the path prompt `C-b`/`C-f` still move the
  cursor).  Lisp's `completing-read` keeps the inline list.
- **Errors read the way Emacs writes them.**  A failing editing
  primitive used to report the bare name of the condition it raised —
  `(goto-char "x")` said `wrong-type-argument` and nothing else.  It now
  says `Wrong type argument: integer-or-marker-p, "x"`, and
  `(signal 'error '("custom msg"))` says `custom msg`.  The rendering is
  Emacs' own rule, reachable from Lisp as
  `(error-message-string ERROR)`, and every condition symbol carries the
  `error-message` property Emacs gives it, so a package can `put` its
  own message over one.
- **kg can describe itself.**  `(require 'help-fns)` adds
  `describe-function`, `describe-variable` and `apropos`, each writing
  its report into `*Help*`.  They work on what you defined as well as on
  what kg ships: a `defun` with a docstring and an
  `(interactive ...)` declaration describes itself exactly as a built-in
  command does.  Every public definition in kg's prelude now carries a
  docstring, and `(documentation 'save-buffer)` answers with a built-in
  command's own one-line summary.
- **`(interactive-form COMMAND)`** returns the interactive declaration a
  command was defined with — including a *form* specification, which
  used to be stored only as the closure that evaluates it — and
  `commandp` now answers for a function object as well as for a name.
- A string containing a backslash **prints so that it reads back**:
  `(format "%S" (regexp-quote "a.b"))` is `"a\\.b"`, where it used to
  print an unescaped backslash that the reader then swallowed.

- The embedded Lisp gained **symbols as first-class values**: `intern`,
  `intern-soft`, `symbol-name`, `make-symbol`, `gensym`, and the
  property list `put`/`get`/`symbol-plist`.  `intern-soft` is a probe
  and never a constructor — it answers `nil` for a name nothing has
  interned and interns nothing while doing so, which is what lets the
  ordinary "loop until there is no such symbol" idiom terminate.
  `make-symbol` and `gensym` hand out *uninterned* symbols, the ones
  nothing can reach by name, which is how a macro gets a temporary a
  user's `defvar` cannot capture.  kg's own `save-excursion` and
  `with-current-buffer` are the first users: a body that assigned the
  name they used to hold their saved state in made the restoring cleanup
  raise, and the body's own error was lost with it.

- **Backslash escapes in symbol names**, as in Emacs: `a\ b` is the one
  symbol whose name is `a b`, `\1` is the symbol named `1` rather than
  the integer, and `\.` inside a list is an ordinary element rather than
  the dotted-pair marker.  `##` is the symbol with the empty name.  A
  symbol whose name would otherwise read back as something else now
  *prints* with the escapes that make it read back as itself, so
  `(intern "a b")` shows as `a\ b` and the symbol `.` shows as `\.`.
  Everything else the reader refuses — vectors, `#:`, the rest of the
  `#` dispatches, unknown string escapes — it still refuses by name.

- The embedded Lisp gained **special variables and dynamic binding**,
  which is the difference between an Emacs `init.el` doing what it says
  and doing something else quietly.  `defvar` and `defconst` now mark a
  symbol *special*, and a `let` over a marked name binds it dynamically:
  `(defvar case-sensitive-search nil)` and then
  `(let ((case-sensitive-search t)) (do-the-search))` is seen by
  `do-the-search`, exactly as in Emacs.  Before this, the binding was
  lexical and invisible to anything it called, so the ordinary
  temporary-setting idiom computed a different answer with no error and
  no warning.  The binding swaps the symbol's global value and puts the
  old one back on every way out — a normal return, an error, a `throw`,
  `C-g`, or an exhausted evaluation budget — and `(special-variable-p
  'NAME)` answers whether a name was marked.  A `lambda` or `defun`
  **parameter** named after a special still binds lexically, which is
  Emacs' own behaviour.  There are still no buffer-local variables.

- Quoted forms **print the way Emacs prints them**: `'x`, not
  `(quote x)`, recursively, so `M-:` and `%S` show `(a 'b c)`.
  Backquote forms still print the long way.

- An error inside a file loaded with `(load ...)` or `(require ...)` is
  now **catchable around the loader**: a `condition-case` written around
  the call sees the original condition, where the error used to escape
  past every handler to the top level.  `load` also answers `t` on
  success, as Emacs' does.

- A `throw` out of a `save-excursion` or `with-current-buffer` body now
  reaches the `catch` that names its tag, instead of turning into a
  `no-catch` error.  Hooks, process filters and sentinels are unchanged
  and still contain a throw.

- A `condition-case` or `ignore-errors` written **inside an
  `unwind-protect` cleanup** now handles what that cleanup raises.
  Before, every error inside a running cleanup behaved as if nothing
  could catch it: `(unwind-protect 'body (ignore-errors (car 6)))`
  aborted the whole evaluation where Emacs simply answers `body`, and a
  cleanup that tidied up with `ignore-errors` while an error was
  unwinding replaced that error with its own.  A cleanup error that
  nothing in the cleanup handles still replaces the completion being
  unwound, which is Emacs' rule too.

- **`(eval FORM)`** exists, and evaluates its form in the caller's own
  evaluation, so a condition, a `throw` or a `C-g` out of it reaches the
  handler, catch or cancellation the caller is standing in.  Its
  environment is the global one, which is what Emacs does when its
  optional LEXICAL argument is nil; a non-nil LEXICAL is refused by
  name.

- A `load` or `require` of a file that is not there raises Emacs' own
  **`file-missing`** condition, carrying the operation, the system error
  text and the path — `(file-missing "Cannot open load file" "No such
  file or directory" "/nowhere/x.el")` — instead of a generic error with
  the same information buried in prose.  A handler may name
  `file-missing`, its parent `file-error`, or `error`.  Uncaught, the
  message is Emacs' own rendering of that data.

- A one-argument `(defvar v)` — the arity that declares a name without
  giving it a value — is now scoped to the **file** it appears in, as in
  Emacs, instead of marking the name for the rest of the session.  A
  later file's `let` over the same name is an ordinary lexical binding
  again.

- `load` and `require` evaluate a file's forms **in the caller's own
  run**, one form at a time, as Emacs does: a `throw` out of a loaded
  file reaches a `catch` around the `load`, an error reaches an
  enclosing `condition-case`, `unwind-protect` cleanups in the loading
  frame run as either crosses, and a form runs before the *next* form's
  reader error is discovered.  (This landed in the phase's fix cycle;
  at the phase's first close a thrown value still arrived as
  `no-catch`.)

- Nested `save-excursion` runs 3.4× deeper (64 → 218 levels, measured):
  the adapter's object pool went from 64 records to 256, which costs
  16.5 KB and takes the pool out of the role of bounding how deeply
  Lisp can nest — the interpreter's frame limit is the bound now.
  `with-current-buffer` is unchanged: it was frame-limit-bound already.

- Fixed a heap buffer overflow in syntax highlighting, present since the
  editor's kilo ancestry: a line ending in a lone backslash inside an
  unterminated string — an ordinary shell continuation with a missing
  closing quote — wrote one byte past the highlight buffer, which glibc
  reported later as `malloc(): invalid next size`.

- Documentation: `doc/lisp-api.md` is at document version 5.

## [v1.1.0][] - 2026-05-26

> [!NOTE]
> Noteworthy additions since the last major release: *visual mark
> mode*, an ido-style picker for files/buffers/M-x, basic rectangle
> commands, C-u, and external shell commands.

### Changes

- Visual mark mode.  After C-Space the region between point and
  mark is now drawn in reverse video and tracks the cursor as it
  moves.  The highlight is per-buffer (it survives a C-x b switch
  and reappears when you return) and lines up across tabs.
  Following Emacs' transient-mark convention, the region
  deactivates on C-g, on the first edit, and after a region
  command (C-w, M-w) has consumed it; the mark itself stays set
  for the next C-x C-x.

- Shift-select and CUA clipboard shortcuts.  Shift+arrow,
  Shift+Home, and Shift+End drop the mark at point and extend
  the region as the cursor moves, so anyone coming from a
  modern GUI editor no longer has to remember C-Space first.
  The region is transient: a non-shifted key tears it down
  after the command runs, while region-consuming commands
  (C-w, M-w, C-x C-x) still see the mark intact during their
  dispatch.  Mixing styles works: an explicit C-Space mark stays
  sticky when extended with Shift+motion.

  The classic CUA clipboard trio is wired up alongside,
  mapping to the same kill ring as C-w / M-w / C-y:

      Shift+Delete   cut    (kill-region)
      Ctrl+Insert    copy   (kill-ring-save)
      Shift+Insert   paste  (yank)

  Note that some terminals (Terminator, gnome-terminal, ...)
  intercept Shift+Insert and Ctrl+Insert for their own
  clipboard handling; unbind them in the terminal preferences
  if you want kg to see them.

- Emacs ido-style picker for M-x, file, and buffer operations.
  In all three (M-x, C-x C-f, C-x b), type any fragment of the
  name to narrow the list (substring matching, with prefix matches
  ranked first).  Use backspace to go up a directory, arrow keys
  to select a file or descend a directory with enter.

- Rectangle mode and operations.  C-x SPC sets a rectangle
  mark at point and turns the highlight rectangular: every row
  in the row range gets reverse-video on the same column span,
  lined up across tabs.  The same transient-mark tear-down
  rules apply.

  C-x r prefixes a small set of column-wise operations:

      C-x r k    cut rectangle into the rect kill ring
      C-x r y    paste at point, padding short rows with
                 spaces and appending new rows when the
                 buffer is too short
      C-x r d    delete rectangle, no save
      C-x r c    clear rectangle, replacing chars with spaces
                 and padding short rows out

  Each op is one undo step; C-_ restores the entire affected
  range, including any padding or row appends.

  The Delete key also picks up region semantics: with an active
  mark it deletes the region (rectangle or linear) without
  saving, matching the muscle memory of every modern editor.
  Without a region it remains the usual forward-character
  delete.

- Run external shell commands and pipe regions through them.  M-!
  prompts for a command, runs it, and inserts its standard output at
  point.  M-| pipes the active region through the command and
  replaces the region with the output.  Standard error is discarded
  so it cannot disturb the editor display, and no terminal is shared
  with the child; these are for non-interactive filters (sort, fmt,
  jq, sed, ...).

- Tab completion in the minibuffer for the four filename prompts
  (C-x C-f, C-x C-r, C-x C-w, C-x i).  Matching directory entries
  appear live in the echo area as you type; Tab extends the typed
  text to the longest common prefix; a trailing '/' is appended on
  a sole directory match so the next Tab descends into it.
  Dotfiles stay hidden unless the typed prefix starts with '.'.

- Detect external changes to open files.  When something else
  rewrites a file you have open, kg now shows a "(changed)" tag in
  the mode line within a couple of seconds, no keystroke needed.
  C-x C-s against such a buffer prompts to confirm before
  overwriting.  Two new M-x commands turn the warning into
  Emacs-style auto-revert: auto-revert-mode for the current buffer,
  global-auto-revert-mode for all of them.  A clean buffer whose
  file has changed on disk is silently reloaded with cursor and
  viewport preserved; modified buffers are never auto-reverted.

- C-q quoted-insert.  Reads the next byte from the terminal
  verbatim and inserts it, bypassing auto-indent and bracket
  completion.  Useful for embedding a literal Tab, Escape, or
  other control byte when editing terminfo, sendmail.cf, or any
  file where a specific byte the regular key bindings would
  intercept matters.

- C-u universal-argument.  C-u alone runs the next command four
  times; stack more C-u presses to multiply by four each (C-u C-u
  for 16, C-u C-u C-u for 64); follow C-u with digits for an
  explicit count (C-u 80 - inserts eighty dashes).  Cursor motion,
  character and word deletion, line opening, kill-line, yank,
  undo, join-line, word-case, and plain character insertion all
  honour the count.  C-g cancels a half-typed prefix; the echo
  area shows what has been accumulated.  Kill-line and yank batch
  their N iterations under a single undo record so one C-_
  reverses the whole operation.

- More Emacs-style cursor motion: M-< / M-> jump to start/end of
  buffer; M-{ / M-} walk paragraphs (aliases for C-up / C-down);
  M-m goes to the first non-whitespace character on the current
  line; M-a / M-e walk by sentence; M-r cycles the cursor through
  top, middle, and bottom of the visible window without scrolling.

- The mode line now shows only the file's basename, Emacs-style,
  rather than truncating a long path at 30 characters.  The
  directory part is still available via C-x C-b.

### Bug Fixes

- Fix a crash when opening any Markdown file that contains an
  unmatched `**` marker.  The highlighter wrote one byte past the
  row's highlight buffer; opening `doc/TODO.md` itself was a
  reliable repro.

- Fix two memory-safety bugs surfaced by AddressSanitizer: an
  out-of-bounds read in the C keyword matcher on short lines, and
  a use-after-free in the undo handler for join-line where
  editor_insert_row's realloc could leave a stale row pointer.

- Pasting a block whose lines already have leading whitespace no
  longer produces a staircase: auto-indent now defers to the raw
  newline path when a paste is in progress.

## [v1.0.1][] - 2026-03-26

### Bug Fixes

- Fix `q` quitting the editor when typed in a lone `*scratch*` buffer;
  `q` now only closes special buffers when another buffer is available

## [v1.0.0][] - 2026-03-26

First release of kg, a small terminal text editor with Emacs key
bindings, based on [kilo][] by Salvatore Sanfilippo.

### Changes

- Emacs-style key bindings for navigation, editing, search, and file
  operations; see [kg.1][] for the full reference
- Multiple buffers (C-x b, C-x C-b) with a shared kill ring
- Split-window support (C-x 2 / C-x 3, cycle with C-x o)
- Syntax highlighting for C/C++, Python, Shell, Ruby, Lua, JavaScript,
  TypeScript, React, Vue, Angular, Svelte, HTML, Markdown, and Makefile;
  language detected by file extension and `#!` shebang line; includes
  hexadecimal (0x), binary (0b), and octal (0o) integer literals
- Multi-level undo (C-_)
- Incremental search (C-s / C-r) and query-replace (M-%)
- Paragraph reflow to 72 columns (M-q)
- Auto-indent and bracket/quote autocompletion
- Suspend to shell (C-z)
- C-l recenters the view; repeated presses cycle top/center/bottom;
  also probes terminal size, useful on serial console connections
- M-x command dispatcher with interactive Tab completion
- Keyboard macros: record with C-x ( or F3, stop with C-x ) or F4,
  replay with C-x e or F4
- Comment-dwim (M-;), join-line (M-^), word-case (M-u / M-l / M-c)
- Exchange-point-and-mark (C-x C-x) and open-line (C-o)
- Write-file (C-x C-w), insert-file (C-x i), revert-buffer (M-x revert-buffer)
- Built-in key binding reference (C-h)
- Man page ([kg.1][]) and `make install` / `make uninstall` support

[UNRELEASED]: https://github.com/troglobit/kg/compare/v1.1.0...HEAD
[v1.1.0]:     https://github.com/troglobit/kg/compare/v1.0.0...v1.1.0
[v1.0.1]:     https://github.com/troglobit/kg/compare/v1.0.0...v1.0.1
[v1.0.0]:     https://github.com/troglobit/kg/releases/tag/v1.0.0
[kg.1]:       https://man.troglobit.com/man1/kg.1.html
[kilo]:       https://github.com/antirez/kilo
