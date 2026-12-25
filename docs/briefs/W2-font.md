Bead v2-4tr.1: font, the L3 module that validates font bytes, bakes ASCII and composes one glyph tile. font_async
(v2-4tr.2) is the next bead and is NOT part of this one.

Contract (signed; implement it, do not redesign it): docs/decisions/wave2-font-spec.md. This bead implements font.h and
its six functions exactly as declared there. Also read: CLAUDE.md; amendments A16, A30, A31, A32; src/render/render.h
and render_types.h (the consumers of the sheet and tiles); src/base/base.h; src/work/work.h; src/utf8/utf8.h; the donor
table at the end of the spec.

Harvest from v1 with `git show main:<path>`: src/font/{font,gsub,selection,discovery_posix,embedded,unicode}.c,
{identity,cff_guard}.h, the two baked atlases, tools/atlasbake.c, tools/embed_font.py, tests/font_{test,gsub_test,
selection_test,system_test}.c, fuzz/font_{fuzz,gsub_fuzz}.c, fuzz/font_cffseed.h and tests/fixtures/fonts. Take what the
contract keeps. Do not carry font_cache, font_runtime, the two-slot fallback, UI outline raster, Windows discovery or
DirectWrite.

Order, each part green and committed before the next:
1. font_embedded_data and font_bootstrap: the vendored face and the two baked ASCII sheets, with the check that the
   bakes match the pinned bytes (digest, index, metrics, all pixels). After this part a window can show ASCII without
   discovery, a worker or an outline.
2. The validator: every offset, count and depth is checked before stb_truetype sees the bytes; bounded scratch; a failed
   face rolls the arena back.
3. font_prepare and font_ascii: selection order, sizing, the full ASCII sheet, the notice, and the marker for each span.
4. font_compose: presentation, bounded GSUB, placement, EMPTY against MISSING, the caps of the "Atomic key" row.
5. font_resolve: bounded discovery through the reaped helper, the append-only face snapshot, ordered coverage.

Acceptance, each a test, red first:
- The rows of "Witnesses for signature" that font.h alone can decide: bounds, CFF, TTC, bake consistency, identity; the
  all-zero bitmap settles EMPTY; A16 bare against VS16 presentation; selection, missing family notice, fallback order.
- The marker (layout question S7, coordinator 2026-12-25): marker_r8[0] and [1] have visible ink for every sheet,
  including a custom face whose question mark has no ink.
  The sheet's own entry for `?` carries the same art in that case (font spec, erratum of 2026-12-25).
- Work caps are asserted by counts (outlines, edges, shaping visits, scratch bytes), never by time.
- Every refusal leaves the arena at its entry mark.
- Fuzzers for the face bytes and for shaping, with the v1 seeds, registered in the smoke lane.
- A bench for the cold ASCII sheet and one composed key: prints p50/p99, exits 0.
- tests that need system fonts skip nothing silently: a missing fixture is a failure with a clear message.
- make check, make check-tsan and make fuzz-smoke exit 0 with CONTRACT_CHECK_DISPLAYS=:150-:155.

Files you own: src/font/** (not font_async.*), tests/font_*.c, tests/fixtures/fonts/**, fuzz/font_*, bench/font_bench.c,
tools/atlasbake.c, tools/embed_font.py, docs/decisions/v2-4tr.1.md. Shared files, additive lines only: Makefile,
tests/lanes.mk, tools/README.md, tools/export-reservations.txt, tools/system-symbols.txt if a grant is needed,
tests/layer_L3_test.c. Touch nothing in src/layout, src/edit, src/journal, src/file, src/app.

Size: the spec budgets 1,950 + 650 lines of code for font (E). More than that needs a reason in the decision file.

Work rules: red-green TDD, the smallest code that meets the contract, no speculative options. Commit wip steps on your
own branch (no push). No bd. No rm -rf, no mktemp with a clean-up trap, nothing outside your checkout, HOME and build
under build/. At most make -j6; another agent measures latency on this box. Never touch display :0,
~/.local/bin/sublimite or v1's profile. If a signed text is wrong or missing something, record the counter-example, go on
with the rest and put the question in your report. Do not invent a local rule.

Report: done and not done against the five parts, red and green evidence per acceptance line, exit codes, line counts
of code and data separately, contract questions, branch, commit and checkout path.
