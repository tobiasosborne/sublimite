# Journal rotation landing review (v2-0fv.30)

Reviewer: Opus, not the author.

**Round 2 (last look), commit 6324ab01: LAND.** All four findings are repaired at their cause. No new BLOCKER or MAJOR, two new
MINORs and a NIT. See "Round 2" at the end.

**Round 1, commit 65aa42cc: REJECT.** Three BLOCKERs, one MAJOR. Each has a failing test in `tests/journal_rotate_review_test.c`; the first
one was found by the random driver `tests/journal_storm_test.c`.

No product code calls `journal_rotate` yet, so the path in each case is that of the planned caller, the session (L5).

## Findings

**1. BLOCKER. A rotation makes a text that stood by value depend on another file again, and the text is then lost.**
`src/journal/compact.c:245-258` (`emit_buffer`), with `stands_alone` at 180. When the newest origin that serves is a finished
save, and the old image also holds the whole text by value, the new image gets the saved file by value and then every command
after the save's snapshot. One of these commands may be a range copied from a third file. The checkpoint that made the text
independent of that file is left out. `stands_alone` answers for the old image; what is written does not stand alone.
- Path: X is opened from F1 (above the self-contained size) and saved to F2. While the save runs the user undoes a deletion,
  which copies a range of F1. Another buffer Y is to be saved over F1, so the session first writes a checkpoint of X (A23
  rule 4). X's save finishes, the journal rotates, Y's save replaces F1, the editor dies. At the next start X is unresolved,
  although its text was acknowledged and durable by value.
- Test: `by_value`. `by_value_unrotated` is the same sequence without the rotation, and keeps the text. Storm seeds 67, 301
  and 715 show it as well.
- A fix that held in my runs: if a range follows the snapshot, write the checkpoint that stands alone, not the save. It costs
  the saved mark, as it already does for every checkpoint.

**2. BLOCKER. The redeclaration that journal.h asks for aborts the editor after a rotation.** `src/journal/writer.c:1039`.
A rotation takes the file's new ctime into the source table when the content proves the file. The caller is not told and no
call shows it the new times. When it then publishes the VALUE_ONLY redeclaration of its key, with the declaration it made at
open, the ASSERT on strict identity fails.
- Path: open a small file, another program does a chmod, the journal rotates, the user types the first key. The text beside
  `JOURNAL_SELF_CONTAINED_LIMIT` orders exactly this record. What another program does to a file is not a condition an ASSERT
  may test (A15).
- Test: `redeclare`.

**3. BLOCKER. A checkpoint request with the position of an earlier edit aborts the editor after a rotation.**
`src/journal/writer.c:1453-1456`. `journal_request_result` maps an older position to the end of the prefix the rotation wrote
(`carried`, 323). That is a position of this image, but it lies above the owner's own boundary. As `goal.minimum` it fails the
ASSERT. A position read before the rotation is handled, the same one read after it is not.
- Path: the session keeps an edit's request, the journal rotates, the session asks for a checkpoint that covers the edit. No
  code passes a nonempty minimum today; the header offers it for this use.
- Test: `minimum`.

**4. MAJOR. Quitting never ends while the directory cannot be synced, if a barrier was asked for meanwhile.**
`src/journal/writer.c:1933-1942`. After the rename `journal_sync` is admitted and waits for the directory. If that keeps
failing the request ends neither OK nor IO, and it lives on inside the journal after the caller let go of it. So
`journal_close` returns WAIT for ever. The decision record (section 3, Quitting) says that it does not wait in this state;
that holds only if the rotation's own request is the last one.
- Path: rotation, the directory's disk fails, quit: the drain asks for its last barrier and then loops on `journal_close`
  (`src/app/app_session.c:378`). No text is lost if the user kills it.
- Test: `quit_with_barrier`.

## MINOR

- The author's tests do not notice these faults, which I planted one at a time: positions reported DURABLE between the rename
  and the directory sync (two variants, `durable_at` and `rotation_route`; the storm finds both); the switch no longer
  compares open cutoffs and the generation high-water (both removed; the storm finds it); a VALUE_ONLY flag dropped; either
  high-water of the new preamble written as 0; an unfinished save no longer blocking. The storm does not find the last three
  kinds either.
- After a failed barrier, a kill before the copy is done and a new start, the next process reads the dropped pages from
  memory, its barrier succeeds, and a lost machine then shows a hole before records that were reported durable. It takes four
  faults in a row, and it was so before this commit. A copy at the first start after a kill would close it. The storm skips
  this case.
- A large text that rests on a checkpoint and ranges of F1 rests on F2 as well after a save to F2 and a rotation. A later
  chmod of F2 leaves it unresolved. This follows from the documented limit for files longer than their prefix.

## What I ran

- The storm: random typing, undo by reference, opens, reloads, saves, cancels, closes, reopens, checkpoints and rotations, with
  torn and refused writes, failed barriers, renames and directory syncs, and changes by other programs, also while the worker
  writes. Sessions end in a kill at a random disk step, a lost machine (new or old image, with a torn tail) or a quit. Its
  truth is a log of acknowledged texts that uses no journal code.
- On the landing: 1,000 seeds, three failures, all of them finding 1. To look behind it I used a scratch copy with the fix
  above, not committed. 10,000 seeds with 79,995 starts and 46,786 rotations gave two failures, both errors of the driver, which
  I corrected; both seeds then pass. 500 further seeds under ASan and UBSan were clean.
- The author's suites. ASan and UBSan: journal codec, kill, ledger, recover, recover_model, rotate, save and journal,
  savectl_writer, and edit, edit_kill, edit_real, edit_integration, edit_savectl, edit_double. TSan: journal, recover,
  recover_model, rotate, savectl_writer, edit_integration. All pass; savectl_writer skips four cases in both.

**Bytes written.** On the SSD about 1.5 GiB (E: 0.6 GiB of build tree plus relinks, and the sizes the suites print times their
runs; the recovery suite prints none). The storm wrote only to memory (/dev/shm), about 8 GiB in total (E; 5,962 MiB counted in
the logs that I kept). If the limit of 2 GiB was meant to include memory, I exceeded it.

## Not checked

- `make check` as a whole, the fuzzers, the law 2 and G1 lanes, `check-run`.
- How long the switch blocks the UI thread (rename, closing a large old image, the directory sync). The load was above 15, so
  a figure would have meant nothing.
- Images near the 64 MiB budget, texts above 8 KiB in the storm, real power loss, file systems other than ext4 and tmpfs.
- LIMIT with an open save or command came up in the storm (7,920 refusals in 4,000 seeds), but I did not count how often the
  limit was raised.

## Code that could go without losing a guarantee (no verdict)

- `make_room`, `refused`, `ROTATION_BLOCKED` and the branch in `journal_reconcile`: the shipped binary has no limit
  (`INT64_MAX`), only tests set one. It would mean dropping item 2 of the bead.
- `rotation_matches`: `!live_cutoffs` and the generation high-water say the same thing, since every capture takes a key. One is
  enough.
- `rotation_matches`: `!syncs` and `barrier_state == BARRIER_IDLE`. The storm runs clean without them (1,000 seeds); a pending
  barrier is served by the new image. The reasoning needs a second look before they go.
- `emit_file`: the CRC over the bytes read. `journal_recovery_fetch` already checks the identity after every read.
- `keep_keys`: keeping declarations that no carried record needs. Callers must handle SOURCE for a forgotten key anyway, and
  the storm runs clean without it (1,000 seeds).

# Round 2

Commit 6324ab01 on t3/journal-rotation. `src/journal` is the same there as in 189ae3c5. **Verdict: LAND.**

## The four findings

All my cases of round 1 pass. For each finding I put a fault back and looked at which test fails.

| finding | repaired by | fault put back | caught by |
|---|---|---|---|
| 1 `by_value` | the rule in `way_to_carry`: a rotation adds no file to what a text rests on | six variants of the choice; also the whole old code | `journal_rotate` all six; the new chain test two of them and the old code |
| 2 `redeclare` | the ASSERT accepts the times from before the rotation, the record gets those of the image | the strict ASSERT; the caller's times written | `journal_rotate` both; `redeclare` the first |
| 3 `minimum` | a position from before the rotation asks for nothing | `<` for `<=` at the boundary | `journal_rotate` and `minimum` |
| 4 `quit_with_barrier` | closing does not count barriers that only the journal still holds | those the caller holds are not counted either | `quit_held` (new); `journal_rotate` does not notice |

`rotate_durable` now catches both variants of "durable too early" that no suite of the author's caught in round 1. `rotate_empty`
catches the empty buffer.

**Closing without waiting never reports too much.** While the directory is not synced, a barrier that the caller holds stays WAIT
and VISIBLE, and `journal_close` returns WAIT until the caller lets go of it (`quit_held`). It turns DURABLE only when the
directory sync has worked (`quit_held_again`). A barrier that closing drops has no holder who could read a result from it. A
session that never releases its own last barrier still waits; that is the caller's affair.

**Several rotations in a row.** New test `journal_chain_test`: one text over three files, each in its own folder, with random
saves, ranges, checkpoints, rotations and restarts, and files that are away for a while. Before and after each rotation it starts
copies of the image with each of the 8 sets of missing folders. A set that kept the text before the rotation must keep it
afterwards. Apart from the first MINOR below I found nothing, in particular no checkpoint of an earlier rotation that a later one
drops. The lane runs 150 texts.

**The change to my driver is right.** In seed 3304 the driver itself had let go of the cutoff of a save, for a buffer that was
closed and never typed in, so nobody was left who could end that save. The exemption covers only such buffers and only in that
session. It hides nothing: the driver now really ends half of these saves (CANCELLED) and releases the others as the author's does.
The case is rare; it did not come up in the 1,200 seeds whose counters I read.

## MINOR

**1. The recorded exception is not the only one.** The same thing happens when a file is away during the rotation:
- The text is held by a checkpoint and ranges of F1, F1 is away while the journal rotates, and the text was saved to F2. Before
  the rotation F2 was enough, or F1 once it is back. Afterwards F2 is needed, for small texts too.
- Cause: `way_by_value` does not serve at that moment, and the loop in `way_to_carry` skips ways without a file of their own. So
  this way is never counted, although the decision record says that a file that does not prove itself counts as a way as well.
- Repeat it with `CHAIN_STRICT=1 CHAIN_SEEDS=300705,1` (or `500056,1`). By default the test counts it as a known gap.
- Why it is no MAJOR: a small text gets a checkpoint of its own before it may rest on ranges like that, and a large one accepts
  the same dependence on F2 already. I found no path of a session that loses text which the recorded exception would not lose.
- A change that held in a scratch copy (2,700 texts, 4,605 rotations): if a way by value exists but does not serve now, let each
  other way count as "adds nothing" only if it needs no more files than that one.

The description of the exception is otherwise right. Three words could change: the limit is the size of the *saved file*, it
holds for more than two files as well, and `ocrsf` is no exception *as long as F1 is there during the rotation*. A pointer to
the limit in section 3 (a later chmod of a large saved file) would help, since it hits the same texts.

**2. Faults the author's suites still do not notice**, planted one at a time:
- `attested` not asked for in `emit_file`. My new case `middle` catches it.
- The caller's own barriers not counted by `journal_close`. My new case `quit_held` catches it.
- A VALUE_ONLY flag dropped, the buffer high-water of the new preamble written as 0, an unfinished save that no longer blocks. As
  in round 1; nothing catches these three.

**NIT.** `says_text` in `choose.c` was put between `known_sources` and the comment that describes it.

## The sentence for journal.h

"A redeclaration may still carry the mtime and ctime from before a rotation; the journal writes those its image has." It is right:
`redeclare`, `redeclare_start`, `redeclare_start_rotated` and `rotate_held` cover it. It holds within the process that rotated;
after a start the times are those of the image. In practice only the ctime can differ, because a proof wants the same mtime.
Section 5 says "only with identical identity" and could point to the sentence.

## What I ran (all on 6324ab01)

- The driver on fresh seeds, all above 10,200: 5,680 seeds (from 30001, 40001 and 50001) with my extended version and 200 (from
  20001) with the author's. No failure.
- The chain test: 8,000 texts with 7,207 rotations in its first version, which had fewer kinds of steps, and 700 with 1,187 in the
  present one: no failure, one known gap. With the self-contained size made tiny, so that every text counts as large: 4,000 texts,
  3,641 rotations, 15 exceptions, all of the recorded kind.
- ASan and UBSan: my three tests and the author's journal, rotate, recover, recover_model, save, ledger, kill, savectl_writer (four
  cases skipped), edit, edit_real, edit_savectl, edit_kill, edit_integration. TSan: rotate. All pass.
- `make all`, `check-suites`, `check-includes`.

**Bytes written.** SSD about 1 GiB (E: the build tree is 551 MiB, plus relinks, about 185 MB from the suites, and 10 MiB of
compressed core dumps that systemd kept from planted faults and from tests that abort on purpose). /dev/shm about 4.2 GiB in
total (M, from the write counters, less the core dumps, which those count too), and well below 512 MiB at any one time.

## Not checked in round 2

`make check` as a whole, the fuzzers, the law 2 and G1 lanes, `check-run`, the other TSan suites, how long the switch blocks the UI
thread, and what round 1 lists as not checked.
