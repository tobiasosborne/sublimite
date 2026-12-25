Preview window, v2-g1m (top priority, Tobias 2026-12-25). The first v2 editor Tobias opens and types in. No crash recovery yet.

**What.** `sublimite-v2 FILE` opens a window on the file; without a name, an empty text. L5's own loop and buffers are the core;
the window is a second client of app_buffers beside the headless stream, with no second loop. Path of a key: plat event → cmd
table → motion through layout, or splice through edit → published change → app_paint → render_submit, all in one turn.

It does: type, newline, tab, arrows, word and line motions, pages, selection with Shift, click to place the caret, backspace,
delete, undo, redo, select all, wheel and key scrolling, save, quit, font larger and smaller. Commands without a body here (open,
find, clipboard, tabs) say so in the status row instead of doing nothing.
- **Save** runs file_save_write on a worker with the published snapshot; the row shows saving, saved or the reason it failed. If the
  file changed on disk, say so and write only when save is pressed a second time.
- **Quit with unsaved text**: the first close or Ctrl+Q is refused with "Unsaved changes. Save, or close again to discard."; any
  other key withdraws it.
- **Title**: "FILE — sublimité v2 PREVIEW, no crash recovery", with a mark when modified.
- **Journal**: a fresh one per run under v2's data directory, opened through the module-private writer open. Clean quit removes it; a
  crash leaves it. When the writer refuses records (failed sync, full image), the row says so, input that changes text is refused,
  and save, motion and quit still work.
- **Text**: readable at the screen's DPI (plat_em_px); font size from v2's config or `--font-size POINTS`. A character no font has shows
  a visible "?" marker and is saved with its bytes unchanged; the same for invalid UTF-8 and control characters.
- Only v2's names and directories. `--headless-fd` keeps working.

**Files owned.** src/app/** (app_paint.* goes to you once merged), src/main.c, tests/app_*, tests/support/app_*, tests/preview_run*,
fuzz/app_*, docs/decisions/v2-0fv.34.md. Additive lines in Makefile, tests/lanes.mk, tools/*.txt, tools/README.md. A fault in a
lower module: report it with the counter-example, repair it if it is a few lines.

**Pieces to merge**: v2, then t3/land-raster (window and presenter), t3/implement-edit-core-kernel, t3/key-table-pure-answers,
t3/compose-window-frame (app_paint). All are local branches of this repository; the coordinator lands them one by one, so merge v2 again when told.

**Acceptance**
1. Lane `check-run`, on every landing from now on: the shipped binary on a private Xvfb, driven by real key events as another client
   would send them: open, type (ASCII, é, a CJK character, an emoji, one no font has), undo, save, compare the bytes; quit refused
   once with unsaved text; a file with invalid bytes saved unchanged. It also reads back pixels: text appears where typed.
2. A failed sync, injected: message, input refused, save still writes the text.
3. Law 2 live from key event to submit in the release build. G1: input to submit p50/p99 measured in the real program (report it; no
   gate while load is above 2).
4. No busy loop: idle for ten seconds uses no measurable CPU.
5. Start on a 100 MB file: window and typing usable while it indexes.
6. A screenshot from the private Xvfb at 1920x1200 in build/, with real source code and mixed scripts on screen.

Report: commit, command line, what works, what does not, the screenshot's path, exit codes.
