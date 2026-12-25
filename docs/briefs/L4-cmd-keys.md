Bead v2-4tr.7, thin cmd and keys, part A: the key table and the pure answers behind it. Opus. Part B, which runs the commands in
the window, follows in the same thread once the app layer's buffers (v2-0fv.34, parts 1 and 2) and app_paint (v2-4tr.6) have
headers.

Start: v2. Contract: CLAUDE.md; docs/PLAN_V2.md section 2 (L4 internal order: cmd < config; cmd includes no plat, x11 or
wayland header); src/viewport/viewport.h (motions), src/edit/edit.h (edit_replace, edit_apply_plan, edit_replay) and
src/indent/indent.h as the callers of your answers; A34 in docs/decisions/wave0-plan-amendments.md. Evidence:
/home/tobias/Projects/sublimite-v1-oracle/src/keys and its tests, and the command bodies in src/editor/commands.c there (read
only). v1 is the daily editor of the person who will use this, so a key does here what it does there.

Part A:
1. src/cmd/cmd.h and cmd.c: one table, and one function from (keysym, modifiers, inline text) to a command by value, or "text to
   insert", or "nothing here". Pure, no allocation, no state. A key without a binding never inserts a control character. Shift
   or Caps Lock on a letter, keypad keys, AltGr text (it is text, not Ctrl+Alt) and Shift+Tab (which X reports under another
   keysym) are tests of their own. Modifier and keysym values are named constants that a static assertion ties to plat's where
   both are visible (the test, not cmd.h).
2. The commands of the first trial, and no others:
   - insert, newline, tab, backspace, delete, word backspace, word delete, undo, redo, cut, copy, paste, select all;
   - left, right, up, down, word left, word right, line start and end, page up and down, document start and end, each also
     extending the selection;
   - new, open, save, save as, close tab, next and previous tab by recent use with the release that ends the hold, tab by
     number, tab left and right in the strip, quit;
   - find, find next, find previous as commands with no body here (v2-4tr.8); font larger, smaller, reset; escape.
   Compare every binding with v1's table in a test: list each one that is left out on purpose, so that nothing is missing by
   accident. The test reads a list you copy once into tests/, not the v1 tree.
3. The edit answers, pure functions over a read-only text (the span iterator of indent.h, or a piece snapshot if that is
   smaller), a caret and a selection, returning a splice:
   - backspace and delete take one whole grapheme cluster, both bytes of CRLF, and the selection if there is one;
   - word backspace and word delete use the same word rule as viewport's word walks (call or share it; do not write a second
     rule);
   - newline carries the indentation of the line as v1 does and keeps the file's line ending; tab inserts what the file's
     indentation style says; Tab and Shift+Tab over a selection of several lines indent and unindent them as one undo step.
   Bounded reads per call, with the bound named and derived; a line past the bound gets a defined answer, never a scan of the
   whole file on the typing path. Differential test against a flat model with v1's behaviour, and a fuzz target.
4. src/config: one setting for the trial, the font size in points, read once at start from v2's own config file through the
   existing toml reader and OS_APP_CONFIG (sublimite-v2; never v1's file). No file, an unknown key or a bad value: the default
   and one diagnosis for the status row, never a refusal to start. No watching, no writing, no other key.

Not in part A: running anything, the clipboard, prompts, menus, a palette, multiple carets, chords, user bindings, bindings for
features that do not exist.

Files you own: src/cmd/**, src/config/** (toml.c and toml.h unchanged), tests/cmd_*, tests/config_settings_test.c,
fuzz/cmd_*, fuzz/corpus/cmd_*/**, docs/decisions/v2-4tr.7.md. Additive lines only in Makefile, tests/lanes.mk,
tests/layer_L4_test.c, tools/export-reservations.txt.

Work rules: red-green TDD, the smallest code that meets the list. Commit in steps on your own branch, no push, no bd, no
subagents. No rm -rf, no mktemp with a clean-up trap, nothing outside your checkout and HOME; builds in build/. At most make -j3.
Total disk writes at most 1 GiB beyond the build. If a signed text is wrong, give the counter-example, go on with the rest.

Lanes: make check, make check-tsan, make fuzz-smoke, exit codes seen without a pipe, CONTRACT_CHECK_DISPLAYS=:240-:245.

Report: the table; the v1 bindings left out; red and green evidence per item; exit codes; line counts beside v1's keys.c; what
part B needs from app_buffers and app_paint, as a list of calls; branch, commit, checkout path.
