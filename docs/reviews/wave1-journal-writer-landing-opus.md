# Landing review: L2-2b-1 journal writer, v2-0fv.28 (Opus)

Change: `git diff v2...e6eb9d7b`. Read: `writer.c` completely, `journal.h`, `writer.h`, `reader.c`, the amendments and
decision texts the brief names, savectl and app specs, tests, fixture, fuzzer. (M) stamps: [AC], load 3.8 to 5.1.

## Verdict: DO NOT LAND

Five must-fix items, each reproduced. Four have a correction of one to three lines. MF1 needs a decision by the advisor,
because the airtight correction adds one call to the signed header. The rest is sound: append, held frame, ledger
arithmetic, stale deliveries and sync watermark held against an independent driver.

## Must-fix

**MF1. A barrier that belongs to no save, or to another save, spends the credit a save needs to finish.**
`journal_sync` (writer.c:1116-1126) takes a seal from the first cutoff past CAPTURED, whoever asks.
| Input, image full of typed keys | Expected | Actual |
|---|---|---|
| Saves A and B are both PREPARED. A syncs PREPARED and FINISHED and releases its cutoff. Typing fills what A returned. B appends FINISHED and syncs. Only the saves ever ask for a barrier. | OK | LIMIT |
| One save, PREPARED. A draft of another buffer syncs (L5 erratum 9). A second sync names a position that is already durable; it writes nothing, yet moves a seal to free capacity. The save syncs FINISHED. | OK | LIMIT |
| One save alone, under 4,127 B free (P: PAD_MAX): sync PREPARED, conflict checkpoint and its sync, CANCELLED and its sync. savectl asks for all three; capture funds two. | OK | LIMIT |

The save cannot become durable, its cutoff may not be released, and a live cutoff defers rotation: no way out.
In the random driver 490 of the saves' own first two barriers were refused in 35,086 runs.
Smallest airtight correction, tested: `journal_cutoff_sync(cutoff, through, out)` spends only that cutoff's credit;
`journal_sync` uses free capacity only; capture funds three seals and five requests. 0 refusals in 30,234 runs.
Without a new call, matching `through` with the save's own last record nearly works: 2 refusals in 40,007 runs, because
every later checkpoint of the same buffer arms the credit again.

**MF2. A checkpoint of the old text commits after a reload and becomes the newest origin.**
`publish` for BASE (writer.c:430) does not end the live checkpoint; `restatement_stale` looks only at TARGET and SAVE.
- Input: BASE(G1); checkpoint of `OLD` begins; the reload appends BASE(G2); key `!`; service.
- Expected: checkpoint SUPERSEDED; recovery starts from G2. Actual: checkpoint OK. The reader lists it first (covered 2),
  before BASE(G2) (covered 6), and it gives `!OLD`: old text, with the new key replayed on it.
- A new TARGET after the BASE does not help: the restatement is omitted and COMMIT is still written.
- Reachable: savectl requests a conflict checkpoint in IDLE_CHANGED, and reload starts from that state under the same
  owner. Recovery (2b-2) is not written, but the signed order is newest first in physical order.
- The fuzzer excludes the case ("BASE opens a buffer; it does not reload one", journal_writer_fuzz.c:59).
- Correction, tested: `e->who->saved = e->at.sequence;` in the BASE case.

**MF3. A short write followed by a capture aborts the editor.** writer.c:821 asserts that the displaced source is ACTIVE
before it asks `admission`.
- Input: `journal_source_key` whose GENERATION is torn returns OK and key 1; `journal_capture(.., displaced 1, ..)`.
- Expected: WAIT, outputs unchanged. Actual: ASSERT, SIGABRT. A15 forbids an ASSERT that a failed write can reach.
- Correction, tested: move the ASSERT below the admission check.

**MF4. A request joins a checkpoint whose suffix the writer already knows to be dependent.** `by_reference` moves only at
`publish`, and the join (writer.c:1062) runs before `admission`.
- Input: live checkpoint; an undo by reference whose final record is torn; request with the all-zero minimum.
- Expected: WAIT; after the repair the same request correctly starts a new instance. Actual: OK, joined. It later reports
  VISIBLE while the suffix still holds RESTORE_BASE_RANGE from the file. If that file is replaced, the undone text is lost
  although its protection was reported complete.
- Correction, tested: do not join while the held frame is a by-reference final of this buffer.

**MF5. `journal_close` returns OK and drops a held key.** writer.c:1325 leaves a request with only the internal reference out
of the count.
- Input: key with a short write, request released, close. Expected by the header: WAIT ("while any request lives,
  including ... an internally retained request"); the app spec allows "no successful close reply" here.
- Actual: OK; the reader finds a torn tail and 0 commands. `t_close_waits` asserts the opposite of the signed text.
- Correction, tested: count every live request. If the author's rule is wanted, the advisor has to amend the header.

## The promise ledger

| Producer | Claimed | Spent | Returned |
|---|---|---|---|
| singleton | frame, 1 seq, 1 request | final | abort: all |
| group | members + 64 B, count + 2 seqs, 1 request | BEGIN, members, final | abort: the unspent rest |
| checkpoint | text + 40 B a slice + 132 B + TARGET, slices + 3 (+ 1) seqs, 1 request | each record | COMMIT: an omitted TARGET; revoked: at once, or at the worker's delivery |
| capture | installed GENERATION, FINISHED, 2 PAD_MAX, embargo; 2 (+ 1) seqs, 4 requests | embargo at once, then declaration, terminal, seals | release: the rest. **MF1** |
| PREPARED, control, source | frame, 1 seq, 1 request | at once | nothing left; refused with no trace |
| barrier | PAD_MAX, 1 request | one PAD, oldest request only | at completion |

A held frame is spent when issued and never again, also across abort, supersession and release. Outside MF1 the sum of my
own model equalled the writer's ledger after every call, and image plus promises never passed a limit.

## The seven questions

1. **`journal_writer_open` private:** agree. No signed call can yield a journal yet, and a public opener would invite a
   caller to skip recovery.
2. **A35 counters:** leave them in `writer.h` now. The session must read them for the trial, so the bead that reports them
   needs one signed accessor then.
3. **`native_error` as os_err:** agree; os.h is the only OS vocabulary L2 may use. See the backlog for its stale value.
4. **Capture returns WAIT on a live reference:** agree, and it is needed. Without it my driver produced a funded command
   that the reader marks UNRESOLVED (seed 77).
5. **JOURNAL_SOURCE consumes nothing:** agree. But "encodes the same member by value" (decision 8) holds only when the
   literal fits the claim: a restore of 5,000 B funded as one 64 B member must be aborted and begun again. Correct the text.
6. **Whose credit `journal_sync` spends:** yes, a foreign barrier can take it, and so can another save. Must-fix, MF1.
7. **Refusing all records after a lost writeback:** agree; the header demands a fresh image. Until 2b-3 one failed sync ends
   journaling for the session, so 2b-3 must land before daily use.

## Backlog

- `native_error` keeps the failure after a successful retry, and is 0 while a short write is held.
- A PAD after sequence UINT64_MAX makes the reader report SEQUENCE (by reading; not reachable in practice).
- `t_final_reserved` and the fuzzer do not cover two open saves, a full request table or a reload.
- The source table rounds up to a page, so a few entries beyond the bound share the location arena's reserve (by reading).
- A queued barrier behind a permanent gap keeps close at WAIT. This follows the header; the app exits with failure.

## What ran

| Run | Count | Result |
|---|---|---|
| `journal_test` san / tsan, `law2_journal_test` | 30 each | 90 of 90 exit 0 |
| `journal_writer_fuzz` | 398,747 inputs, 241 s | exit 0, no artifact |
| counter-example driver, ASan + UBSan | 10 cases, twice | MF1 to MF5 reproduced both times |
| random driver, ASan + UBSan | 35,086 images, 1,249,289 writes, 114,329 replays | exit 0; 490 refusals of MF1 |
| random driver, TSan | 10,358 images | exit 0, no race |
| snapshot and validator context freed at terminal status, ASan and TSan | 6,334 and 1,121 images | no use after free, no race |
| fairness: 64 checkpoints, a key a turn, barriers | 1,408 turns | all finished; longest barrier 166 turns, no refused submit, no spin |

The random driver keeps its own ledger, checks offset and bytes of every write and retry, compares each credit with what
was whole when the sync began, and replays every origin through the landed reader. It uses limits from 700 B, request tables
from 4 entries, starts near the sequence limit, torn, zero and failed writes, refused submits and failed syncs. Five
mutants of the writer (embargo wait, returned claim, abandoned key, credited end, covered sequence) all fail it; two
survived its first version, which I corrected before the counted runs. The runtime section of `journal.h` is the signed
text plus errata 2 and 8, word for word.

Images of my drivers are memfds. The drivers are under `build/review/` of the review checkout and are not committed.

## Not checked

The full lanes and the bench (as told), a real power cut, a real full disk or EIO (all injected), files of many GiB, more
than 64 buffers with producers, journal_recover, journal_recovery_next, journal_rotate. The corrections ran against my
drivers only, not against the suites; the MF5 correction needs `t_close_waits` changed.
