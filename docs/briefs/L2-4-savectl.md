Bead v2-0fv.32, L2-4 savectl: the save controller behind its signed header. Opus.

Start: in your checkout `git merge origin/t3/wave1-base` (v2, the 2b-1 journal writer, the unfinished edit-core, the signed
src/savectl/savectl.h, journal_sync with the A37 payer). That branch is a common starting point and is never landed. You
work against signed headers while the modules below are still being repaired. If a landed module changes under you, the
coordinator says so.

Contract (signed): docs/decisions/wave1-savectl-spec.md, whole file; the header wins over its prose. Also:
docs/decisions/wave1-app-spec.md, "Signed lower-header errata" 1, 3, 5 and 8; the runtime sections of src/journal/journal.h;
src/file/file.h; CLAUDE.md; A13, A15, A19, A23, A26 to A28, A33 and A37 in docs/decisions/wave0-plan-amendments.md.
Evidence, not a model: v1's savectl.c and its tests in /home/tobias/Projects/sublimite-v1-oracle (read only).
docs/decisions/wave0-known-bugs.md, Bug 2, is what this design exists to prevent.

What the contract leaves for you to get right:
1. A37. Pass this save's cutoff as payer to every journal_sync that belongs to it. Before PREPARED a LIMIT is a definite
   refusal: the save fails and nothing on disk changed. After PREPARED an extra conflict barrier may get LIMIT; the
   terminal's never does, so assert nothing about the former and rely on the latter. journal_capture returning WAIT claims
   nothing: retry it before new references to that generation are admitted, so repeated undo cannot starve a save. A full
   image with an open token leaves through exceptional recovery, which is the session's; stay in the documented state and
   report it.
2. Delete the file module's own asynchronous save pipeline (ruling O4): file_save_begin, _publish, _retry_barrier, _abandon,
   _busy, their job slot, message kinds and phases, with the tests that cover only them. One controller owns saves. The
   file_temp calls and file_save_write stay. First list the behaviours those tests prove; each one savectl needs reappears
   as a savectl or file_temp test. Report the lines removed.
3. WRITING rechecks the source held in custody, `file_temp.source` (v2-4xk, F5). Never file_source_acquire(f) again: the
   file may have been reloaded since capture. A test that reloads in between must fail without this.
4. Temp custody across jobs (the GAP rows of the seam table): the descriptor, temp name, witness and duty to clean up have
   exactly one owner at every moment, including a refused submit, a full mailbox and close. Test each hand-over.
5. Zero allocations on the UI thread while a save is in flight (Law 2, tests/law2_savectl_test.c, active == 1 and
   count == 0, own and other threads explained).

Doubles. The journal double lives in tests/support/savectl_journal_double.* and follows the signed contract's refusals, not
only its successes: WAIT, LIMIT (with A37's rules a to d), SOURCE, IO after a lost writeback, POSSIBLE effects that need
journal_reconcile, stale epochs. It is a flat model: a list of records with classes, no copy of the writer. Then run the
same call sequences against the real writer of the base branch in a second suite and compare what savectl sees. Where the
real writer cannot do it yet (journal_recover, rotation, credits), say so in the test's skip list by bead number, and
have the suite print the list; no silent pass. File effects are real files under build/, with faults from -Wl,--wrap or os_fault.

Acceptance, each with a red run first:
- All 22 states reached through public calls; in each state every out-of-order user action gives the signed answer and
  changes nothing. The expected answers come from the flat oracle of the spec, never from the controller's own tables.
- T1 to T5 at controller level, T5 with all of its variants (directory retry, possible FINISHED, complete FINISHED
  before adoption). Kill cuts on the journal are L2-3's and EDIT-INTEGRATION's; list the cases you leave to them.
- Two controllers saving at once; delayed, duplicated and stale messages; a slot reused; close at every phase; destroy
  BUSY until everything is retired; holds balanced at the end.
- A fuzz target driving random user actions, message orders and faults against the oracle.
- Bench (tracked, never blocking): UI-thread time of savectl_tick and savectl_receive.

Files you own: src/savectl/**, src/file/** (only the removal of item 2 and what it forces), tests/savectl_*,
tests/file_test.c, tests/law2_savectl_test.c, tests/law2_file_test.c, tests/support/savectl_*, fuzz/savectl_*,
fuzz/file_fuzz.c, fuzz/corpus/savectl/**, bench/savectl_bench.c, docs/decisions/v2-0fv.32.md. Additive lines only in
Makefile, tests/lanes.mk, tests/layer_L2_test.c, tools/export-reservations.txt and tools/system-symbols.txt. Not
src/journal, src/edit, src/piece or src/app: a fault there goes in the report with its counter-example.

Work rules: red-green TDD, and the smallest code that meets the contract. Commit in steps on your own branch, no push, no
bd, no subagents. No rm -rf, no mktemp with a clean-up trap, nothing outside your checkout and HOME; builds in build/. At
most make -j3: other jobs share the box. Total disk writes of all tests, fuzz and bench runs together at most 4 GiB beyond the
build. Never touch display :0, ~/.local/bin/sublimite or v1's profile and journals. If a signed text is wrong, give the
counter-example, go on with the rest and put the question in the report.

Lanes on your branch: make check, make check-tsan, make fuzz-smoke, exit codes seen without a pipe,
CONTRACT_CHECK_DISPLAYS=:200-:205.

Report: red and green evidence per acceptance line; what item 2 removed and where each behaviour went; the skip list; exit
codes; line counts beside v1's savectl.c (893 lines); questions on signed text; branch, commit, checkout path.
