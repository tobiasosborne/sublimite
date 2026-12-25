Bead v2-4tr.6, app_paint: one frame from viewport, layout, tabs and a status row to render_submit. Sol.

Start: in your checkout `git merge origin/t3/implement-font-async` (font_async, under review, header final). You draw through
the null render driver; the XShm driver (v2-4tr.4) arrives later behind the same render.h.

Contracts, all signed: src/layout/layout.h, src/viewport/viewport.h, src/tabs/tabs.h, src/render/render.h,
src/render/render_types.h, src/font/font_async.h, and their specs docs/decisions/wave2-viewport-layout-spec.md (with
errata), wave2-render-spec.md ("L5 paint seam", hand-over section), wave2-font-spec.md (F1, R8, A16),
docs/decisions/v2-4tr.5.md and v2-4tr.2.md (questions 1 and 2 there are duties of app_paint). Donor and its known faults:
docs/decisions/wave2-L3-L4-harvest.md, "app_paint", and the table of integration witnesses; v1's src/editor/paint.c at
/home/tobias/Projects/sublimite-v1-oracle (read only). CLAUDE.md applies, L5 isolation above all: no x11, wayland, gl or
raster header.

What it is. One module, src/app/app_paint.[ch], that owns the composition of one window: the tab strip row, the text rows
with gutter, and one status row. It holds no buffer and no edit state. Its caller, the app loop (v2-0fv.34, being written by
someone else), hands in per frame: the buffer's owner, committed snapshot and content serials, caret and selection, the last
edit_change, the viewport intent, the tabs set, the facts of the status row, and the input sequence range the frame answers. You
design this small interface; keep it to what a caller must say. Two files of src/app are yours, app_paint.c and .h.

Requirements, each an acceptance test with a red run first:
1. One coherent frame. Layout view, tabs, status, colours, damage, hit transform and input range belong to the same
   composition stamp. Publish layout_present, font_async_activate and the saved pointer transform only for the exact candidate
   that render_submit accepted, in the same step. A BUSY, STALE or refused submit leaves the last frame, its hits and its
   damage intact, and loses no input range; the next frame carries both ranges.
2. The key's own frame. After an edit the submitted frame shows that edit and its caret, or the caller is told the frame is not
   ready (MORE or WAIT) and what to wait for. Never an older top or a zeroed row (R1, R2, R24, R25 of the harvest table).
3. Damage. Typing one character patches the changed rows; a caret move patches two; a settled character patches the rows
   that hold it; a tab switch, resize, first frame or unknown ancestry sends a full offer. Prove with an independent
   painter: after every step the accepted picture equals a fresh full composition.
4. Layout's caller duties: a relabel of a presented frame carries RESTORE with the answer's top and selection, never the
   old follow command; after a wake of the shared reader step every layout on it; sleep only when all say WAIT.
5. Characters. Build the font key from the original cluster and its L1 span, as v2-4tr.2 asks. A PRESSURE refusal is retried in
   screen order on the next eligible frame. The bind includes blank printable descriptors. The glyph adapter for tabs also
   receives ASCII, U+2022, U+2026 and U+FFFD.
6. Pointer. One function maps a window point to a tab, a text byte with its side, the gutter or nothing, from the accepted
   frame only. Caret snapping (A34) is one shared function of the app loop: take it as a parameter or return the raw byte with
   its cluster bounds; do not write a second one. Test a point inside a wide cluster, a wrapped row, a partly scrolled row,
   and past the end of a line.
7. Status row: file name, modified state, line and column (or an honest "not known yet" while the line count is inexact), and a
   notice with the three kinds the trial needs: save failed, file changed on disk, saved in place without crash safety. Text is
   cut at cluster edges and never runs into the next field.
8. Scroll: the text clip moves by the subcell offset while tabs and status stay put.
9. Law 2: zero allocations on the UI thread from the edit's published change through submit, guard active, in the release lane.
   Bench, tracked and never blocking: one typed character, one caret move, one full frame at 200 x 60 cells.

Look. One table of colours in one place, light by default as v1 ships it. Take v1's values, with the location you took each
from. No theme setting and no config key. The caret is a cell colour change in this bead, as v1 does it, no blink. Tobias judges
the look on the running window later; aim for quiet and exact, no decoration.

Not yours: input handling and keys (v2-4tr.7), find, close prompt, minimap, scrollbar, overlays, menus, syntax colour. Leave no
hooks for them.

Files you own: src/app/app_paint.c, src/app/app_paint.h, tests/app_paint_test.c, tests/law2_app_paint_test.c,
tests/support/app_paint_*, fuzz/app_paint_fuzz.c, fuzz/corpus/app_paint/**, bench/app_paint_bench.c,
docs/decisions/v2-4tr.6.md. Additive lines only in Makefile, tests/lanes.mk, tools/export-reservations.txt. Lower modules are not
yours: a fault there goes in the report with its counter-example.

Work rules: red-green TDD; the smallest code that meets the list. The render spec estimates the seam at 100 lines; tabs, status
and pointer come on top. No speculative options, no second way to do one thing. Commit in steps on your own branch, no push, no
bd, no subagents. No rm -rf, no mktemp with a clean-up trap, nothing outside your checkout and HOME; builds in build/. At most
make -j3. Total disk writes at most 1 GiB beyond the build. If a signed text is wrong, give the counter-example, go on with the
rest and put the question in the report.

Lanes: make check, make check-tsan, make fuzz-smoke, exit codes seen without a pipe, CONTRACT_CHECK_DISPLAYS=:230-:235.

Report: the interface with one example of a caller's frame; red and green evidence per requirement; exit codes; line counts
beside v1's paint.c (538); questions on signed text; branch, commit, checkout path.
