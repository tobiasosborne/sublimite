# Journal rotation landing review (v2-0fv.30)

Round 1, commit 65aa42cc on t3/journal-rotation. Reviewer: Opus, not the author.

**Verdict: REJECT.** Three BLOCKERs, one MAJOR. Each has a failing test in `tests/journal_rotate_review_test.c`; the first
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
