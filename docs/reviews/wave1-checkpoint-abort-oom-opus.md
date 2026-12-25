**LAND.** v2-0fv.38, `t_abort_refused` at 2b9f93d, base c22758b. No must-fix. Reviewer: Opus, 2026-12-25.

All figures (M), ThinkPad, BAT0 Charging [AC], other lanes running (load1 5 to 18). Mutants and probes were run in
`build/review/` (untracked); no tracked file changed but this one.

## Must-fix

None. `piece.c` shows no fault on these paths, and no claim in the record that I checked is false.

## What I checked

1. **Refusal points.** Backtraces taken inside the refused request, one per request: 27 of 27 are at the site the record
   names. Row 8 is `piece_dir_put` under `piece_dir_append` (piece.c:726); row 9 is the nested `piece_dir_put` (:689);
   row 10 is the outer one (:738); rows 12 and 14 are :2585; row 13 is :2619.
2. **The reader runs at the same time.** Counters in a private copy of the test: 212 refusals, and in 212 of them a whole
   walk began and ended inside the refused request. 212 aborts, and at 212 the reader was mid-walk just before or
   just after the abort call.
3. **"Before" column.** gcov of both suites at c22758b: the refused return of begin, and the refusal branch of
   `piece_dir_put` (:704), were never run. The other "never run" and "refuses only the first" entries agree.
4. **The author's mutants**, rebuilt from the record's wording: 21 of 21 fail. The same-value rewrite of the tail passes the
   sanitizer build and TSan reports it. With "abort takes no owner of the saved root", each of the 27 requests fails
   when run alone.
5. **Flakes.** Whole `piece_test`: 30 of 30 sanitizer runs and 10 of 10 TSan runs exit 0, two at a time, all with other
   load running. No quiet-box run.
6. **My mutants**, 14. Ten are caught: abort restores the tail total only if the tail chunk did not change; abort keeps
   the new tail pointer; abort keeps the resolve cursor; abort never releases the restore header; the new directory
   root takes no owner of the old one; a copied directory node takes no owner of its siblings; a refusal returns one
   bought extent too few; a refused chunk keeps the bought extents; a discarded resolve copy keeps its rewrite count;
   a refusal rewrites the last shared ADD byte with the same value (TSan only). Four survive:
   - **S1** abort zeroes the tail total also when the ADD mark is on a chunk edge.
   - **S2** abort does not advance the live revision.
   - **S3** a resolve refused at a leaf moves its cursor past that leaf.
   - **S4** a refusal returns every free extent, not only those it bought. `piece_shape_test` catches this one.

   None of the four is equivalent. S1 to S3 also pass all of `piece_test` and `piece_shape_test`; I did not try the fuzzer.
   Probes: S1 reports 65,536 newlines as exact where the text has 131,072. S2 lets a stale iterator read on until a
   later ASSERT. S3 leaves a leaf uncounted, while resolve reports no work left, until an edit or abort. The shipped code is right in all
   three. They are not must-fix: the record says the mark is unaligned and claims neither iterators nor the cursor.

## `piece_replenish` refused partway

Harmless; **change the header, not the code**. A refused call has fewer than W(h) slots available, so it can keep at most
ceil(W/10) - 1 extents, 19 at the height limit (P). Probe at height 2, W = 22: one page granted, then refused: 1 extent
kept, text, ADD length and revision unchanged; 1,000 more refused calls add nothing; with one page granted per call it
stops at 3 = ceil(22/10). Every byte is back in base after destroy. Keeping them helps the next command. The call
also drains the retirement queue. Suggested text: "PIECE_ERR_NOMEM when base refused: extents already bought stay in the
reserve, below the target, and retired storage is reclaimed; text, snapshots and checkpoint are unchanged."

## Running time

Half of it can go. Keep two of the four variants: (reader on the restore view, first call) and (older snapshot, after an
edit). `t_abort_refused` alone: 2.7 s to 1.5 s in the sanitizer build, about 10 s to 4 s under TSan. All 32 mutants that
the full test catches still fail. **Do not keep the opposite pair**: it is as fast but misses the refusal that rewrites a
shared byte. "Refuse, succeed, abort" must also stay: without it three mutants survive.

## Backlog (one bead)

- Three cases for S1 to S3: a mark on a chunk edge, a live iterator across an abort, resolve to the end after a refusal.
- The `piece_replenish` header text above; the variant cut above.
- Record section 4 should list the chunk-edge mark, the iterator and the cursor as not covered.
