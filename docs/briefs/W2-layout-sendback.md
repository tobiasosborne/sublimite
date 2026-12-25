Bead v2-tk8, layout: the one send-back round. Base: your branch t3/implement-v2-layout at 43ff8ea. First merge the local
branch `v2` into it (documents only), then work.

The findings, with inputs, expected and actual results, are in docs/reviews/wave2-layout-landing-opus.md. Read it whole.
The probes are under /home/tobias/.t3/worktrees/sublimite/t3-7271c35e-5108624719e8bd88/build/review/ (read only).
Each item below starts with its counter-example as a failing test in your suite.

Must fix:
- M1: the end-of-file clamp cuts off the last row and the caret on it when the height is no multiple of the row height.
- M2: a backward step to an empty first line inherits the next line's synthetic flag.
- M3: the viewport window starts at the requested byte, so every backward byte costs a new query.
- M4: every VP_ROW target replans the whole display line in wrap mode. Plan a line once, keep its row starts, answer
  targets by search and displacements by index. Remove the depth, target, origin and jump machinery.
- M5: an EDIT places by minimum reveal, always (spec, erratum E12). Remove the two-page exception and what serves it.
- M6: clip-mode typing in one 4 MB line inspects 6,522,445 raw bytes per key where S4 allows 5,308,740 (R = 40), and
  takes 43 ms. Cache the grid predicate with the seam, never rescan a block known to have no LF, and scan blocks with
  memchr instead of byte by byte. Assert the byte count. Report the time per key before and after.
- E11: LAYOUT_WAIT (spec, erratum E11). Test: a wait does no work and is left by each of its three wakes.

Also in this round, because they sit in the same code:
- The review's backlog items 1 to 4 (dead or duplicate code), 9 (state the real 10 GiB bound), 10 (gutter digits) and 11
  (count motion rows as intervals).
- Your test fixtures use a row height of 1 px. Give the suite a height that is not a multiple of the row height.
- layout.h: add the statements the review lists under "Can L5 be written from layout.h alone?", briefly.
- The decision file: contract question 1 is accepted as you built it (the first EDIT after a BIND of new text rebuilds).
  Question 2 is settled by the font erratum: the sheet's `?` always has ink.

Do not add anything else. The module should get smaller, not larger.

Acceptance: red then green for M1 to M6 and E11; step or byte counts for M3, M4 and M6 at the review's sizes, asserted
against the S2 and S4 bounds; the existing suite, the fuzzer and Law 2 stay green; make check, make check-tsan and make
fuzz-smoke exit 0 with CONTRACT_CHECK_DISPLAYS=:140-:145.

The work rules and file list of docs/briefs/W2-layout.md still apply. Commit on your branch, do not push.

Report: per item the red and green evidence with counts, lines removed and added in src/layout, exit codes, and the
commit.
