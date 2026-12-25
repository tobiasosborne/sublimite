Bead v2-tk8: layout, the L4 module that turns a snapshot and a viewport into certified rows and painted cells.

Contract (signed; implement it, do not redesign it): docs/decisions/wave2-viewport-layout-spec.md in full, including the
errata E1-E10, and amendment A29. The layout header is its "Public header proposals" section. Its S9 lists the tests.
Also read: CLAUDE.md; src/viewport/viewport.h and docs/decisions/v2-1sg.md (landed; layout implements the port);
src/render/render_types.h (landed; layout emits its cells and style runs); src/piece/piece.h (snapshot reads, line
rank and select); src/utf8/utf8.h; src/work/work.h; docs/reviews/wave2-viewport-landing-opus.md section 5.

Starting point: the draft on branch t3/wip-layout-draft, docs/drafts/layout/ (read it with git show origin/...). It has
storage types, arena prepayment, span reads, the reader pool, window borrowing and a first red test. It has no layout
step. Take what is right and drop the rest.

Pending, in this order:
1. the A29 display-line constructor and row staging, against a flat oracle written first;
2. the viewport port (VP_ROW, VP_COLUMN, neighbours, windows, VP_WAIT and late rank per Q10);
3. publication: complete directory swap, dependencies, source validation (Q13);
4. repair after an edit (S6), with the exact envelope;
5. paint into render cells through the layout_paint callbacks (S7, final since the font signature);
6. the S9 differential tests, the fuzzer, Law 2 on the typing path, and the bench.

Files you own: src/layout/**, tests/layout_test.c, tests/law2_layout_test.c, fuzz/layout_fuzz.c (and corpus),
bench/layout_bench.c, docs/decisions/v2-tk8.md. Shared files, additive lines only: Makefile, tests/lanes.mk,
tools/README.md, tools/export-reservations.txt, tests/layer_L4_test.c. One exception outside: src/edit/edit.h is a stub
until edit-core lands. Add only the edit_change typedef, copied verbatim from docs/decisions/wave1-edit-spec.md. Touch
nothing else in src/edit, src/journal, src/file or src/app. Another agent works there.

Facts that will bite:
- The answer's top.byte from SEEK_BYTE, RESTORE and FOLLOW need not be a row start. Layout resolves its row.
- end_column and screen_column can exceed the text width, because whitespace hidden at a soft wrap belongs to
  [byte,end).
- Only the walked caret is normalized. A mark can sit inside a scalar.
- E10 was corrected on 2026-12-25: a forward walk from inside a cluster may stop inside it. The issuer snaps carets.

Acceptance: each S9 witness and each S2/S4 bound is a test, red first. Costs are asserted by counts (bytes, rows,
decoder steps), never by time. Law 2 under the live release guard (active && count == 0). The bench prints p50/p99 and
exits 0. Then `make check`, `make check-tsan` and `make fuzz-smoke` exit 0 in your checkout with
CONTRACT_CHECK_DISPLAYS=:140-:145.

Work rules: red-green TDD. The smallest code that meets the contract, no speculative options. Commit wip steps on your
own branch with plain messages (no push). No bd. No rm -rf, no mktemp with a clean-up trap, nothing outside your
checkout, HOME and build under build/. At most make -j6, because another agent measures latency on this box: run
long builds in one go and do not loop them. Never touch display :0, ~/.local/bin/sublimite or v1's profile. If a signed
text is wrong or missing something, stop on that point, give the counter-example in your report and continue with the
rest. Do not invent a local rule.

Report: what is done and what is not, red and green evidence per acceptance line, line counts, any contract question,
and the branch and commit.
