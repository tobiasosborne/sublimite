# v2-0fv.38 · Checkpoint abort under memory refusal, with a concurrent reader

The Wave 1 exit gate (PLAN §6) for the PLAN 4.1 invariant: an abort keeps every byte a live snapshot can reach.
Test: `t_abort_refused` in `tests/piece_test.c` (san and tsan lanes). **No fault was found; `src/piece/piece.c` is
unchanged.** Tags: (P) derived, (M) measured.

## 1. Where memory can be refused

`piece.c` reaches base at three places: `piece_memory`, `base_pool_init` in `piece_extent_new`, and
`base_arena_init` in `piece_original_setup` (open only). On the checkpoint, mutate, abort and commit paths that
leaves the rows below. "Before" is what the suites at c22758b did, from gcov line and branch counts of `piece_test`
and `piece_shape_test` (M). None of them had a reader thread running at a refusal: `t_threads` has readers and
never refuses. So every row needed the test; the single-threaded tests stay as they are.

| # | Refused request | Site in `piece.c` | Before (no reader) | Case in `t_abort_refused` |
|---|---|---|---|---|
| 1 | begin, header extent | `piece_checkpoint_begin` → `piece_snapshot_take` → `piece_admit` | never run | begin |
| 2 | take inside a checkpoint, header extent | `piece_snapshot_take` → `piece_admit` | `t_nomem`, `resolve_rollback` | inside take |
| 3 | edit, first extent (delete, insert, compound and span plans) | `piece_admit` | `exact_claims`, `large_replay` | delete; span batch 1; replace 1; inserts 1 |
| 4 | edit, a later extent, earlier ones bought | `piece_admit`, the trim of `bought` | none directed | span batch 2, 3 |
| 5 | edit, the ADD chunk, extents bought | `piece_dir_append` | `step4_edit_refusal_returns_extent` | replace 2; inserts 2 |
| 6 | edit, a second chunk, the first chunk and its directory built | `piece_add_prepare` | `t_nomem` refuses only the first | insert into chunks 2 and 3, request 4; 65 and 66, request 5 |
| 7 | the new root when the directory grows | `piece_dir_append` | `step4_capture_refusal_returns_chunk` | capture 2; replace 3; 65 and 66, request 4 |
| 8 | a right-edge node below a new root | `piece_dir_put` | never run | 65 and 66, request 3 |
| 9 | the copy of a shared level-1 node | `piece_dir_put` | never run | chunk 67, request 3 |
| 10 | the copy of a shared level-2 node, its child already copied | `piece_dir_put`, the drop of `new_child` | never run | chunk 67, request 4 |
| 11 | capture, chunk then directory root | `piece_capture` → `piece_admit_fixed` | `step4_capture_refusal_returns_chunk` | capture 1, 2 |
| 12 | resolve, the leaf copy | `piece_resolve_node` | `resolve_rollback` | resolve, the leaf copy |
| 13 | resolve, a branch copy, the leaf's copy discarded | `piece_resolve_node` | `astra2_h_discard_keeps_revision` | resolve, the root copy |
| 14 | resolve, a later copy; the earlier ones stay and the call is OK | `piece_resolve_node` | none directed | resolve, a later leaf |
| – | abort, commit | none: no request | `ph_op_end` | every abort and commit, base refusing all, no slot free (abort) |

Outside these paths: `piece_reserve_create`, `piece_open` (before any checkpoint) and `piece_replenish` (maintenance
after a submitted command); `t_nomem` refuses each.

## 2. The test

- **One table row per call: its base requests, in order, in pages (P).** For each request k, base gets one page less
  than the first k need, so k and only k is refused; the test asserts the refusal came at request k, and that the
  same call with exactly its list granted succeeds in exactly that many requests. 27 refused requests.
  Alternative: refuse everything (`ph_refuse`). Counter-example: it reaches only the first request of each call, so
  rows 4 and 6 to 10, where something must be given back, never run.
- **Two variants per request**: the reader holds the header begin restores from and the call is the checkpoint's first; or
  the reader holds an older version and the call follows an edit. The test first had all four pairings. The landing review
  showed that these two fail every mutant that the four do, at about half the time. The opposite two do not: they miss a
  refusal that rewrites a shared ADD byte.
  Each variant aborts right after the refusal, then again after refusal and success of the same call.
- **The reader** walks bytes, description, line queries and the whole ADD prefix against truth fixed before it
  starts. Inside the refused request and after the abort the UI waits for one whole walk. The progress counter is
  relaxed on purpose: an acquire there would order the UI's writes for TSan and hide the races it is here to find.
- **Retained memory**: a refused call leaves slots, extents, chunks, directory nodes and base bytes exactly as they
  were. After abort, reclaim and replenish they equal the values before begin; chunks and directory nodes also equal
  what the model's ADD length gives, and base's bytes equal the sum of the objects the tree counts. The reader
  outlives the tree at the end and base gets every byte back.

## 3. Red evidence

`piece.c` broken one way at a time in a private copy under `build/mut/`, linked with a `main` that runs only
`t_abort_refused` (sanitizer build). The unbroken copy exits 0. All 21 mutants fail:

| Broken | First failure |
|---|---|
| refused begin returns OK | begin: refused begin returned 0 |
| refused take returns OK | inside take: null snapshot |
| a refusal ends the snapshot cache | delete: the refused call ended the cache |
| a refused edit shortens the length | delete: length after the refusal |
| bought extents not returned | span batch, request 2: retained extents |
| `piece_add_prepare` keeps the partial directory | chunks 2 and 3, request 4: retained memory |
| `piece_add_prepare` drops the shared directory | the reader thread faults |
| `piece_dir_append` keeps the chunk | capture, request 2: retained memory |
| `piece_dir_append` keeps the right edge | capture, request 2: retained memory |
| `piece_dir_put` keeps the copied child | 65 and 66, request 3: retained memory |
| `piece_dir_put` writes a shared node in place | chunk 67: request count, then model chunk count |
| a refused capture moves the ADD length | capture, request 1: ADD length |
| a refused resolve returns OK | resolve, the leaf copy |
| resolve keeps the discarded copy | resolve, the root copy: retained slots |
| a partial resolve keeps the old root | resolve, a later leaf: retained slots |
| abort takes no owner of the saved root | begin: description after the abort |
| abort takes no owner of the saved ADD directory | the reader thread faults |
| abort keeps the aborted ADD directory | capture, request 1: chunks against the model |
| abort does not restore the tail's newline total | replace, request 1: rank against the model |
| abort clears the 512 B block that holds the mark | text after the abort; the reader's bytes and ADD |
| commit keeps the restore view | the reserve ASSERTs a live core |

Each of the 27 refused requests fails under at least one of them. An abort that rewrites 16 bytes of the shared tail
with the same values passes the sanitizer build and is reported by TSan as a data race with the reader.

## 4. Not covered

- A third directory level: it starts at chunk 4,097 (P, 64 × 64 + 1), 256 MiB of ADD. The code is the same recursion
  as rows 8 to 10.
- Another thread's last release landing inside a refusal while a checkpoint is open. `astra2_a1` and `astra3_i` cover
  it without a checkpoint.
- An ADD mark exactly on a chunk edge, a live iterator across an abort, and the resolve cursor after a refusal. The
  landing review's mutants S1 to S3 survive there; the shipped code is right in all three.

## 5. Gates

2026-12-25, ThinkPad, BAT0 Charging [AC], load1 4 to 7, the three run side by side (M): `make -j2 check
CONTRACT_CHECK_DISPLAYS=:160-:165`, `make check-tsan` and `make fuzz-smoke` each exit 0. Whole `piece_test` run alone
beside its other lane: 4.1 s before and 9.1 s after in the sanitizer build, 10.7 s and 26.4 s under TSan (M).
These times are from before the variants were halved at the landing.
