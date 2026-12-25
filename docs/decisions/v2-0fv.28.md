# v2-0fv.28 (L2-2b-1): the journal writer

Design: A28, A35, `wave1-journal-write-model.md`, the signed runtime section of
`journal.h`. This page records only the choices the texts left open.

## Started clean

The wip writer (`a94af15`) is built around a worker lease and one global group.
Only the held-frame idea survives, and it is a few lines. So nothing of the wip
writer enters the branch, and there is nothing to delete.

## Choices

1. **One write function.** `write_frame()` is the only caller of
   `os_file_pwrite_once`. It is bracketed by `TRACE_JOURNAL_APPEND_BEGIN/END`
   (frame id: low 32 bits of the sequence) and keeps the A35 counters.
2. **Every record is encoded at append, header and CRC together.** The sequence
   is global and known only then. The worker prepares checkpoint payloads; the
   UI copies and sums at most 4,096 B a record. CRC combination would save that
   sum and add a second encoder.
3. **The held frame is the frame buffer itself.** After a failed write nothing
   overwrites it, because nothing else is admitted. `journal_reconcile` calls
   `write_frame()` again: same bytes, same offset. Effects are applied by
   `publish()` only, once, when the record is whole.
4. **A ledger of promises.** `claim {bytes, sequences, requests}` is taken in
   full before the first record of a command, checkpoint, barrier or save, and
   every later record spends it. Free capacity is the limit minus the image
   minus all promises, so a funded final cannot be refused.
5. **Checkpoint producer.** A worker reads 16 slices at a time (P: one 64 KiB
   piece chunk), and closes the source check after each batch, before the UI
   may append any of it. A revoked producer keeps its memory until the worker's
   delivery arrives, so a late delivery always finds the state that rejects it.
6. **Join or restart.** A request joins the live instance when that covers the
   minimum, the last by-reference boundary and the same saved id and target.
   A changed decision ends the old instance even if the new one is refused;
   mere lack of coverage does not.
7. **Capture waits for a live reference.** The reader judges a reference again
   at its command's final record. A capture while an open command refers to the
   displaced generation returns `JOURNAL_WAIT`: the embargo would otherwise
   make a funded command unresolved.
8. **A refused member consumes nothing.** `journal_command_member` returns
   `JOURNAL_SOURCE` for an embargoed key. The command was begun for a reference
   of 60 bytes, so the same member goes by value only if the literal fits what
   is left of that claim. Otherwise the caller aborts and begins again with a
   claim for the literal; both ways are in `t_refused_member_by_value`. (A38: edit no longer uses this and always begins again.)
9. **A seal is written once.** After a full pool or a torn PAD, the barrier is
   resubmitted for the end already sealed. A second PAD would need credit that
   nobody reserved (found in self-review; `t_sealed_once`).
10. **Tables are bounded by the TABS record** (P: (1 MiB - 40) / 12 = 87,378).
    Generation keys are not recycled inside one image, so after that many
    sources and saves an acquisition returns `JOURNAL_LIMIT`; rotation (2b-3)
    starts a new image.
11. **A capture funds seals and slots apart** (A37). A barrier needs bytes for
    its PAD and a request slot, and either can be short alone. The cutoff
    therefore keeps three of each, and rules (a) to (d) hold for each kind by
    itself. A barrier for a position that is already durable takes a slot and
    no seal. A seal granted and not used returns whole to the cutoff it came
    from, or becomes free if that cutoff was released.
12. **A BASE overtakes every older checkpoint of its buffer**, at capture too:
    the ended ones report `JOURNAL_SUPERSEDED`, and no request joins across a
    BASE. A second BASE is a new reload; it is not joined to the first.
13. **Nothing joins behind a held record of the same buffer** (`record_held`).
    A held BASE, TARGET, SAVE or by-reference final changes what a join must
    cover, and the change is applied only when the record is whole. The request
    returns `JOURNAL_WAIT`. Every other reader of such state stands after
    `admission()`, which refuses while any record is held.
14. **A held record has no position to sync.** The runtime gives its position
    when it is published. `journal_sync` of the empty position a caller got
    with `JOURNAL_HELD` returns `JOURNAL_WAIT`; a retry can reach it, so it is
    no caller error. The signed text did not name this case.

## Every ASSERT, asked: can a short or failed write reach it?

Two could, and are changed:

| where | was | now |
|---|---|---|
| `journal_capture` | the displaced generation is ACTIVE, asked before admission; a declaration still held leaves it DECLARING | asked after `admission()`; a held record gives `JOURNAL_WAIT` (`t_capture_of_a_torn_declaration`) |
| `journal_sync` | the position belongs to this image; the result of a held record does not | an empty position gives `JOURNAL_WAIT`; a foreign one is still a caller error |

The others stand. They fall into five kinds:

- arguments: NULL, sizes, enum ranges, handles of another journal;
- codec results for bytes this module encoded itself, within bounds checked
  just before;
- the ledger: a promise is taken whole or not at all, so spending more than
  one holds is a defect of this file, whatever the disk does;
- states read after `admission()`, when no record is held;
- checkpoint, barrier and job states that only this file sets, from deliveries.

`journal_command_final` asserts a healthy journal. That is the header's
contract: the caller reads `journal_state` before its RAM commit and returns to
the event loop only after the final, and no write lies between the two.

## State axes

| enum | independent because |
|---|---|
| `append_state` | a torn write is repaired by retry while barriers and workers go on |
| `writeback_state` | a lost writeback outlives any retry; both can hold at once |
| `barrier_state` | one job at the disk, whatever the appends do meanwhile |
| `checkpoint_state` | one per producer; merges "who moves" and "what comes next" |
| `source_state` | a generation's life outlasts the save that made it |
| `cutoff_phase` | one per save; its order is the wire's section 7 |
| `job_phase` | private to the worker between submission and delivery |

## Not part of this bead

`journal_recover`, `journal_recovery_next` (2b-2) and `journal_rotate` (2b-3)
stay declared and have no definition: a premature caller fails at link.
`journal_writer_open` in `src/journal/writer.h` is module-private; recovery and
rotation will call it, and until then the suites do.

## Tests

`journal_test` and `journal_ledger_test` (san, tsan), `law2_journal_test`
(law2), `journal_writer_fuzz`.

`journal_ledger_test` is the landing reviewer's random driver in house style.
It knows the header and nothing of the writer: it keeps its own ledger of free
capacity and of each save's credits, predicts every `JOURNAL_LIMIT`, and at the
end asks for exactly what is free and then for one byte more. It fails if a
situation it is there for did not occur in the fixed 600 seeds. It finds each
of the review's five must-fix defects and the loss of each rule of A37 when that
rule is put out of force as a whole. The last look found three narrower breaks
of the credit rules that it and journal_test miss (bead v2-2x9); the writer
keeps all three. Its images are memfds, at most 1 GiB in all (G); 600 seeds
write 8.4 MiB (P: 8,599 KiB counted by the run).

The fuzzer replays each image with the landed reader and compares every origin
with a plain text model; its image is a memfd, so it writes no disk (A36).

## Figures

(M)[AC] 2026-12-25, `bench/journal_bench.c`, real writer, 10 keys/s, a barrier
each second. Every arm started at load1 < 2 with no build or suite running;
other work began during the page+fsync arm (load1 5.4 at its end).

| arm | keys | p50 | p99 | p99.9 | max | > 8 ms | written |
|---|---|---|---|---|---|---|---|
| idle (load 1.92) | 596 | 22.0 µs | 155.2 µs | 187.7 µs | 187.7 µs | 0 | 0.2 MiB |
| child at 200 MiB/s (load 1.93) | 254 | 20.6 µs | 158.9 µs | 226.0 µs | 226.0 µs | 0 | 5,607 MiB |
| child page+fsync loop (load 0.92) | 3,086 | 15.9 µs | 52.9 µs | 104.5 µs | 154.4 µs | 0 | 9,000 MiB |

The 200 MiB/s arm has 254 keys: it can show a 1 in 100 event, not a 1 in 1,000
one. The page+fsync child is charged four pages a loop (E); the device counter
agrees (P: 8.52 GiB of all writers on the disk against 8.79 GiB charged).

One-page literal limit, checkpoint of 64 MiB, load 0.92, three runs: 258.6
records and as many UI writes per MiB, 0.99 % overhead, 744 to 760 MiB/s
appended when the UI does nothing else, 1.8 to 1.9 µs a turn, UI busy 36 %.

All bench runs of the bead wrote 14.8 GiB (P: 401.8 + 0.2 + 193.9 + 9,000.0 +
5,607.1 MiB) of the 20 GiB allowed. Fuzzing writes no disk.
