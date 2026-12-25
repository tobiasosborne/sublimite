Bead v2-4tr.2: font_async, the UI-side owner of runtime glyphs: lookup, requests to the worker, tiles, eviction and the
two font banks. Implement src/font/font_async.{h,c} (split the .c if that helps).

Contract (signed; implement it, do not redesign it): docs/decisions/wave2-font-spec.md, from "Admission, pressure and
physical retirement" on. The header is declared there word for word, twelve functions. Also read: CLAUDE.md; amendments
A16 with its erratum, A31, A36; src/font/font.h as landed; docs/decisions/v2-4tr.1.md; src/work/work.h;
src/render/render.h and render_types.h; `layout_paint` in src/layout/layout.h, which calls the adapter.

v1's src/font/async.c, runtime.c and fallback.c (`git show main:<path>`) are evidence for behaviour and a source of
small parts. Do not carry its shelf cache, its two-slot fallback, polling, or its "?" for a pending glyph.

What must be true, in the order that matters for the first trial:
1. The first frame needs no worker: ASCII paints from the bootstrap sheet while discovery is held.
2. A key never waits. A lookup copies at most 124 bytes, probes at most 4 ways, allocates nothing and does no I/O. An
   unknown glyph paints background only until it is settled, then one paint serial change asks for one redecoration.
3. Nothing wrong is ever shown: a late result of an old bank, an evicted slot or a reused slot can never supply ink. Slot
   versions are never reused within a generation.
4. Under pressure the oldest glyph that is not on screen goes. A glyph on screen, overscan and chrome included, never
   goes. With every slot on screen the marker is stable and there is no eviction loop.
5. A size or font change prepares a second bank off the UI thread. The newest request wins, the old bank stays usable
   until activate, and a returned older bank never activates, also after A, B, A.
6. Discovery runs on WORK_BULK and parks only the keys that need it. Resident keys go on with WORK_FOREGROUND.
7. Close cancels, returns WAIT until the last job and message are retired, then OK.

Acceptance, each a test, red first:
- The witnesses table of the spec, the rows that font_async.h can decide with the null renderer: R5, A16 before and
  after settlement, occupied bulk, bounded lookup and pressure, the overscan row, stale candidate across MORE, newest
  serial after delayed results.
- Caps are asserted by counts (bytes hashed, ways probed, cells swept, jobs), not by time.
- A model test: random lookups, settlements, evictions, bank changes and delayed or lost wakes against a simple
  reference that knows for every slot which bytes it must show. At least 100,000 operations in the sanitizer lane.
- TSan with a real pool: a full mailbox, cancel at every state, close while discovery hangs.
- A law2 suite: lookup, tile, identity, event and step on a cold key with a live guard give 0 allocations on the UI
  thread, and it prints the other threads' count.
- A fuzzer over the operation sequence in the smoke lane. A bench: hit, miss with a free slot, miss with a sweep; and the
  CPU time of the worst admitted key, which font left open. Print p50 and p99, exit 0. If one key can hold a worker for
  more than 5 ms, lower the caps and say so.
- make check, make check-tsan and make fuzz-smoke exit 0 with CONTRACT_CHECK_DISPLAYS=:150-:155.

Files you own: src/font/font_async*, tests/font_async_test.c, tests/law2_font_test.c, fuzz/font_async_*,
bench/font_async_bench.c, docs/decisions/v2-4tr.2.md. src/font/font.h and the other font files only to fix a fault, with
its counter-example in the report. Shared files, additive lines only: Makefile, tests/lanes.mk, tests/layer_L3_test.c,
tools/README.md, tools/export-reservations.txt. Nothing in src/os, src/plat, src/x11, src/layout, src/render, src/tabs.

Size: the spec prices this at 650 lines (E). More needs a reason in the decision file.

Work rules: red-green TDD, the smallest code that meets the contract, no speculative options. Commit wip steps on your
own branch, no push. No bd, no subagents. No rm -rf, no mktemp with a clean-up trap, nothing outside your checkout, HOME
and build under build/. At most make -j4. Total disk writes at most 2 GiB beyond the build. Never touch display :0,
~/.local/bin/sublimite or v1's profile. If a signed text is wrong or missing something, record the counter-example, go on
with the rest and put the question in your report.

Report: done and not done against the seven points, red and green evidence per acceptance line, exit codes, line counts,
the caps you chose with their derivation, contract questions, branch, commit and checkout path.
