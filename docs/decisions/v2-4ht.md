# v2-4ht (EDIT-CORE): the edit kernel

Contract: `wave1-edit-spec.md` (signed `edit.h`), `docs/briefs/edit-core.md`, `docs/briefs/edit-core-finish.md`, A13, A19,
A26 to A28, A31, A37, A38. This page records what the texts left open, and what the second pass found in `dd58ba7`.

## Found when reading dd58ba7 against the spec

| # | Fault | Path that reaches it | Now |
|---|---|---|---|
| 1 | **A late embargo aborted the editor.** The restore policy was read once, when the group was prepared. A singleton restore then reached the journal's final, which asserts that its generation is still eligible. | Undo of a one-span deletion yields after preparation; another buffer's save over the same file captures the generation; undo goes on. | Policy is read again in the dispatch that begins. |
| 2 | `JOURNAL_SOURCE` from a member became `EDIT_CONFLICT`: the undo was refused although its bytes were readable. | The same, with a group whose BEGIN is out. | A37, below. |
| 3 | Up to two records in a call: BEGIN with the first member, the last member with COMMIT. | Every grouped command. | One. |
| 4 | `edit_maintain` had no `more`. Storage released by its own snapshot exchange stayed queued. | Mapped file, idle after its last resolve slice. | L5 item 8. |
| 5 | A lost writeback left an uncommitted command open for ever: no caret motion, no save, no destroy, and a live command in the journal. The same loss seen by a member call aborted instead. | A failed sync during a paste or undo of several records. | Uncommitted commands abort; a repairable gap still keeps them. |
| 6 | `edit.h` was older than the signed text (item 8, `original_generation`, maintenance). | | The header became the spec's block, byte for byte; A38 has since changed one sentence of it. |

The rest of `edit.c` agreed with the spec: admission, join, change envelope, mark motion, bookmark identity, the abort order,
the closing check, publication and adoption of a repaired final.

## Choices

1. **A call issues BEGIN, or one member, or the final.** So a command of n members takes n + 2 calls, a singleton one. The
   call that commits is the only one that issues COMMIT; health check, owner commit and final share it.
2. **A refused reference begins again (A38).** Edit aborts the journal command and plans the still prepared group once more,
   by value. Undo's checkpoint and the candidate snapshot stay, so no text is replayed twice. The embargo is permanent, so a
   command begins at most twice. The second begin needs a claim of its own, and the first BEGIN has used its bytes, so a nearly
   full image can answer LIMIT. Then the undo is refused whole: text, caret, selection, mark and history are as before the call.
   The former path, a literal in the refused member's place, fitted 24 bytes only (P: 64 - 40, the reference frame less a
   literal's framing and offset) and is gone.
3. **`more`** is true after a slice that left retired storage, that replaced the published snapshot (its release queues
   storage behind this slice's reclaim), whose resolve has eligible work and was not refused, or whose undo budget was positive
   and fully used. If a reader still holds the old snapshot, one probe slice finds nothing.
4. **A pause in an admitted command** is `SUSPENDED` for every condition but healthy, not `MORE`: the host then waits for
   journal progress and does not spin.
5. **No bookmark rule for a joined endpoint (A38).** Every capture seals the burst, so a bookmark never lies on an endpoint
   that a join replaces. `edit_forward` asserts this before it changes anything.

## The double and the writer

`tests/support/edit_journal.c` stands for the writer in `edit_test` and `edit_fuzz`. It now answers as the writer does for
an embargoed member, an embargo during a live reference (WAIT), a window while any frame is held, a lost writeback and the
status of a held final. `edit_double_test` runs edit on the writer and makes every call on the double too: return codes,
windows, request results and each record's type, owner and bytes must agree. It covers torn records at every position, exact
byte and sequence limits, a peer's keys, captures at every point, a lost writeback, and 150 recorded runs of 40 commands.
The image is a memfd.

`law2_edit_test` and `edit_bench` run on the writer itself, not on the double.

## Tests that hold the errata

Each rule was removed from `edit.c` on its own (41 mutants, seven of them of the double) and a suite had to fail. One rule
has no observable effect and so no test: a bookmark in evicted history, whose position cannot come back.

| Rule | Test |
|---|---|
| FORGOTTEN clears only saved, twice is once, needs no cutoff; INSTALLED, RELEASED | `bookmarks-burst` |
| journal abort, candidate, undo abort; a live candidate dies | `abort-order` |
| literals by source coordinate | `source-coordinates`, `E3`, `MUST-FIX-2` |
| one record a call | `one-record`, and every fuzz step |
| `more` | `more` |
| A37, A38 | `embargo`, `embargo-limit` (a full image, each member refused), `embargo-external`, `edit_double_test`, `edit_fuzz` |
| replay to an in-flight cutoff restores its ID | `bookmarks-burst` |

## For EDIT-INTEGRATION

- Process kills at every record and marker of undo, redo, replacement and paste, before and after the reply, with peers'
  keys between; `torn_undo_group` with 262,144 B against 1 B; the image judged by the landed reader and by recovery.
- A mapped file truncated or rewritten at the same size during preparation, between members and before the closing check.
  Here only the validator's answer changes.
- A torn final after the backing has been revoked, reconciled on a real file, and a loss after RAM commit (`FINAL_PENDING`
  with a lost writeback), which needs rotation (2b-3).
- A command that is open when a fresh image replaces the lost one: edit has aborted it, recovery must not need it.
- The save and discarded-redo branch fixture with savectl, including a rejected FINISHED; saves that embargo while an undo of
  the same file runs in another tab, through the session.
- Fair service of a one-byte key in B during a large paste or undo in A, counted in records and turns.
- The host's budgets for `edit_maintain`, and the snapshot that a slow reader keeps.

## Figure

(M)[AC, load1 8.92] `bench/edit_bench.c`, one typed key from `edit_replace` to submit, writer on an unlinked file, three runs of 1,000
keys: p50 3076 ns, p99 8228 ns; p50 3433 ns, p99 8634 ns; p50 3503 ns, p99 8919 ns. The box was not quiet, so the figures decide nothing.
