Bead v2-4ht, second pass: finish edit-core. The kernel that turns a keystroke or command into text, undo history and
journal records is written (branch t3/implement-edit-core, dd58ba7), but its run was cut before the last lanes. Bring it
onto v2, close the gaps, and make it ready to land.

Contract (signed): docs/briefs/edit-core.md, whole file: its scope, acceptance and rules stand, with the changes below.
docs/decisions/wave1-edit-spec.md is the interface. src/journal/journal.h is the runtime header with a real writer
behind it (v2-0fv.28; docs/decisions/v2-0fv.28.md). Also read CLAUDE.md, and A13, A15, A19, A26 to A28, A31 and
A34 to A37 in docs/decisions/wave0-plan-amendments.md.

Order of work:
1. In your checkout, which starts at v2: `git merge origin/t3/wave1-base`. It holds v2, the 2b-1 writer (still in its fix
   round; the crediting of A37 is not in it) and dd58ba7 with the conflicts resolved, and it builds. It is a common
   starting point and is never landed itself. src/savectl/savectl.h in it belongs to another job.
2. Read the whole of src/edit/edit.c against the spec before you change it. You did not write it. List what you find.
3. The two parts of L5 item 8 that dd58ba7 lacks: the `bool *more` result of edit_maintain, and one ready journal record
   per opportunity with MORE. Red first.
4. The signed errata of the brief (FORGOTTEN, the abort order, restores through piece_snapshot_read_span): check that
   each has a test that fails without its rule. Where one does not, write it.
5. The answers of the journal writer that its header leaves to the caller: journal_command_member returns JOURNAL_SOURCE
   for an embargoed reference and consumes nothing, so edit encodes that member by value or aborts the command; a
   command that refers to a generation may delay a capture (JOURNAL_WAIT). A37 rules on both: by value if the
   literal fits the claim, otherwise abort before the RAM commit and begin again. Teach the flat double the same
   behaviour, and test both paths of edit.
6. The double and the writer must not drift: run the same recorded command sequences through both and compare the
   results edit sees (return codes, counts of members, bytes of the frames). That is a test, not a tool. Kill cuts,
   torn writes and recovery on the real journal remain EDIT-INTEGRATION's.
7. The guard: base_malloc_guard_end takes a pointer now. Every row of the spec's proof table runs under it.

Files you own: src/edit/**, tests/edit_*, tests/law2_edit_test.c, tests/support/edit_*, fuzz/edit_*, fuzz/corpus/edit/**,
bench/edit_bench.c, docs/decisions/v2-4ht.md (new: the choices, and what you found in step 2). Additive lines only in
Makefile, tests/lanes.mk, tests/layer_L2_test.c, tools/export-reservations.txt. src/piece, src/undo and src/journal
only to fix a fault, with its counter-example in the report, and then the smallest change.

Work rules: red-green TDD; the smallest code that meets the contract. Commit steps on your own branch, no push. No bd, no
subagents. No rm -rf, no mktemp with a clean-up trap, nothing outside your checkout, HOME and build under build/. At most
make -j3. Total disk writes at most 2 GiB beyond the build; journal images in tests are memfds where possible. Never
touch display :0, ~/.local/bin/sublimite or v1's profile and journals. If a signed text is wrong, give the
counter-example, go on with the rest and put the question in the report.

Lanes: make check, make check-tsan, make fuzz-smoke, each exit code seen without a pipe,
CONTRACT_CHECK_DISPLAYS=:170-:175. The final record of a compound command and every refusal path matter more than size.

Report: what step 2 found; red and green evidence per acceptance line of edit-core.md and per step above; exit codes;
line counts beside v1's (src/editor/input.c edit paths, src/view/edits.c); the cases listed for EDIT-INTEGRATION;
questions on signed text; branch, commit and checkout path.
