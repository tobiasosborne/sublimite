Bead v2-4tr.5: tabs, the L4 tab set and its strip. A small, pure module: no I/O, no threads, no locks.

There is no signed header for tabs. This brief is the contract; you write src/tabs/tabs.h from it. Sources:
docs/PLAN_V2.md §2 (tabs line); docs/decisions/wave2-L3-L4-harvest.md, section tabs, Q14; A17; docs/decisions/
wave1-app-spec.md (L5 owns buffers, opening, closing and saving); docs/decisions/wave1-edit-spec.md (the edit kernel owns
the selection); src/viewport/viewport.h; src/render/render_types.h; src/layout/layout.h for the shape of the glyph
adapter. v1: `git show main:src/tabs/tabs.c`, tabs.h, tests/tabs_test.c, fuzz/tabs_fuzz.c, bench/tabs_bench.c.

Decided (coordinator, 2026-12-25):
- One tab per buffer. A tab is identified by its buffer's owner id (nonzero uint64_t). There is no second tab id, no
  tree or undo pointer, no path, and no tabs_replace: a reload keeps the owner id.
- A tab keeps what the edit kernel does not: the viewport_state (top anchor and wrap) and the preferred column. On a
  switch only these values are saved and loaded. Certified rows are rebuilt by layout (Q14, first option).
- Not in this bead: retained closed tabs, reopen and eviction (session work, Wave 3), dragging, titles made unique,
  colours chosen by theme, mouse handling beyond the hit function.

What it must do:
1. Storage from a caller's base_arena at init for a stated capacity; no allocation afterwards. A full set refuses an
   open and changes nothing.
2. open (append after the last tab and activate), select by index and by owner, close, reorder, rename, set_modified,
   and read access in tab order. Closing the active tab selects the most recently used survivor. Closing or opening the
   last or first tab leaves defined values. Every refusal leaves the set and the outputs unchanged.
3. Most-recently-used stepping, forward and reverse. The order stays frozen while the user holds the cycle, wraps, and
   the release promotes the final choice once. Any other structural call ends a held cycle first.
4. The title is copied, at most 256 bytes; a longer one is cut at a cluster edge. Bytes are arbitrary; an invalid byte
   or a control character is drawn as U+FFFD. The caller's title never becomes a pointer in the set.
5. The strip, one row of render_cell into a caller's span: a pure function of the set, the column count and the colours.
   Equal tab widths between a minimum and a maximum; the active tab is always visible; the marker • for a modified
   tab, which wins over the title at tiny widths; … when a title is cut. Wide clusters are never split and halves obey
   render_types.h. Glyphs come through an adapter like the one in layout_paint.
6. The hit function gives the tab under a column, or none, and agrees with the strip at every width from 0 to 400
   columns. If a close button is drawn, the hit says so; drawing one is optional for the trial. Leave it out if it
   costs more than a few lines.
7. Cost (A17): opening N tabs is O(N) in total. Assert it with a count of visited records, not with time. The strip
   costs O(columns) plus the visible titles, whatever the number of tabs.

Acceptance, each a test, red first:
- A model test: random open, select, close, reorder, rename, modify, step and release against a simple reference, with
  the strip and the hit compared at random widths; at least 100,000 operations in the sanitizer lane.
- Switch away after horizontal and fractional scrolling, switch back: the state is the same, bit for bit.
- Titles: empty, one wide cluster, combining marks, an emoji joined by ZWJ, five U+1F1E6, invalid bytes, NUL, exactly
  256 bytes and 257; at widths from 0 to 40 columns.
- The count of point 7 at 10, 1,000 and 4,096 tabs.
- A law2 suite: every call after init allocates nothing. base_malloc_guard_end takes a pointer now, see base.h.
- A fuzzer with v1's seeds where they still mean something, in the smoke lane. A bench: strip and switch, p50 and p99.
- make check, make check-tsan and make fuzz-smoke exit 0 with CONTRACT_CHECK_DISPLAYS=:170-:175.

Files you own: src/tabs/**, tests/tabs_test.c, tests/law2_tabs_test.c, fuzz/tabs_*, fuzz/corpus/tabs/**,
bench/tabs_bench.c, docs/decisions/v2-4tr.5.md. Shared files, additive lines only: Makefile, tests/lanes.mk,
tests/layer_L4_test.c, tools/export-reservations.txt, tools/README.md. Nothing else.

Size: v1 has 365 lines (M) with the closed stack and the paths. Aim below 300.

Work rules: red-green TDD, the smallest code that meets the contract. Commit wip steps on your own branch, no push. No bd,
no subagents. No rm -rf, no mktemp with a clean-up trap, nothing outside your checkout, HOME and build under build/. At
most make -j4. Total disk writes at most 1 GiB beyond the build. Never touch display :0, ~/.local/bin/sublimite or v1's
profile. If a decision above is wrong, give the counter-example, go on with the rest and put it in the report.

Report: the header, red and green evidence per point, exit codes, line counts, what you left out, branch, commit and
checkout path.
