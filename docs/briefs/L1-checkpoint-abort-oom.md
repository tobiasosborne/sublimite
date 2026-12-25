Bead v2-0fv.38: piece checkpoint abort under memory refusal, with a concurrent snapshot reader. Tests first; code only if
a test shows a fault.

Why: the Wave 1 exit gate (docs/PLAN_V2.md section 6) asks for failing-then-passing regression tests for a checkpoint
abort under OOM while another thread reads a snapshot. PLAN 4.1 states the invariant: chunk directories are shared, and
an abort must keep every byte a live snapshot can reach.

Read: CLAUDE.md; docs/PLAN_V2.md 4.1; src/piece/piece.h; the allocation and abort paths in src/piece/piece.c;
docs/decisions/wave1-piece-pool.md; tests/piece_test.c and tests/piece_model.h (the model); amendments A24 to A26.

Do:
1. List every point in the checkpoint, mutate, abort and commit paths where memory can be refused. Say which existing
   test already covers each. Do not write a second test for a covered point.
2. For the rest: with a reader thread walking a held snapshot, open a checkpoint, mutate, refuse memory at that point,
   abort, then compare the reader's bytes, the tree's bytes, its line counts and its retained memory with the model.
   Repeat after capacity returns. Run under ASan/UBSan and TSan.
3. Show that each new test can fail: break the code it guards in a private copy, see it go red, and record that.
4. If the shipped code is wrong somewhere, keep the red test, make the smallest fix in src/piece/piece.c, and say so at
   the top of the report.

Files you own: tests/piece_test.c, tests/support/** if a helper is needed, src/piece/** for a proven fault only,
docs/decisions/v2-0fv.38.md. Shared, additive only: Makefile, tests/lanes.mk.

Acceptance: the table of refusal points with its covering test, the red evidence per new test, and make check, make
check-tsan and make fuzz-smoke exit 0 with CONTRACT_CHECK_DISPLAYS=:160-:165. Keep any new suite under about 20 s in the
sanitizer build.

Work rules: no push, no bd, no rm -rf, no mktemp with a clean-up trap, nothing outside your checkout, HOME and build
under build/, at most make -j4. No long or repeated disk writes: total at most 1 GiB beyond the build. Never touch display
:0, ~/.local/bin/sublimite or v1's profile. Commit on your own branch.
