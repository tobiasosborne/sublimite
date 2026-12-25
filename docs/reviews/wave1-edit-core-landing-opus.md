# Edit-core landing review (v2-4ht, 445983ed)

**LAND.** No BLOCKER, no MAJOR. Reviewer: Opus, not the author.

The reviewer drove the real library with a program of its own: two buffers on one journal writer over one mapped file, with
torn writes, refused memory, a distrusted source, embargoing captures and lost writebacks. After every command it compared
text, caret, mark and change envelope with a flat model, and replayed the image from the landed reader's plan. 720,000
committed commands in 18,000 runs: no difference, no ASSERT. 22 mutants of `edit.c`, 17 caught; the other five have no
observable effect or are listed below. The isolated L2 link still catches upward references (a planted L3 call fails it).

Repaired before landing: `src/savectl/savectl.h` left the diff; `edit.h` now says what each phase means after SUSPENDED and
that a host looping on `*more` passes positive budgets.

Open, for the backlog: `before.redo_groups` in `edit_join` is redundant; only the fuzz seeds check that undo to an in-flight
cutoff restores its ID; "retry from the filled window" after WAIT is untested.

Open, for the advisor: strike the by-value path for an embargoed member (it fits a 24-byte literal only, and beginning again
always works); strike the bookmark rule for a joined endpoint (every capture seals the burst, so nothing reaches it).
