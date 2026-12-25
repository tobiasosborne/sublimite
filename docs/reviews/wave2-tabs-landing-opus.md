# Tabs landing review · v2-4tr.5

**Verdict: LAND.** No must-fix. Four notes for one backlog bead.

Reviewed: 0a3b91b3 merged into v2 at 2c9095a4 (merge 4422967d). Neither the module nor its tests were changed. Drivers and
mutants stayed under `build/rev/` and are not committed. All figures are (M) from this review. The machine was loaded, so
the times say little and the bench was not run.

## What was checked, and how

The main driver shares no code with `fuzz/tabs_model.h`. It has its own recent-use list, its own table of 30 clusters with
widths stated by hand, and its own drawing of the strip from the brief, `tabs.h` and `render_types.h`.

| Question | Result |
|---|---|
| Set, recent-use order, `live` | 462,000 random operations at capacities 1, 2, 5 and 60, of which 198,000 under ASan and UBSan. 0 mismatches. Every capacity was filled. The order, owners, views, titles and flags are compared after each operation. |
| Held cycle | Steps both ways with opens, selects, closes, reorders, renames and refused calls between them. A refused call does not end the hold. |
| Refusals | Compared byte for byte over the whole arena, and `live` by value: index past the end, `TABS_NONE`, owner 0, owner already open, full set. Nothing changes. |
| Last close | `live` is zero with `preferred_col` unset, as the header says. |
| Strip and hit | One random width from 0 to 400 after each operation, one in three from 0 to 40, up to 60 tabs. All 20 bytes of each cell are compared. Wide, combining, ZWJ, flag, keycap, Hangul, control and invalid titles, modified or not. The buffer is an exact heap block, so ASan sees a write past it. Hit agrees at every column. |
| Small widths by eye | Widths 1 to 9 and 16 for four titles, modified and not. The marker wins at 1 and 2 columns. No wide cluster is split. |
| Title cut at 256 bytes | 400,000 titles of joiners, flags, jamo, conjuncts and raw bytes around the limit. The kept length is always the last cluster edge of the whole title at or below 256; 186,312 cuts fell short of 256. |
| Owner index | Included above, with owners in sequence, owners that are multiples of the capacity, and owners that differ only in the high half. |
| Allocation | `tabs.o` imports only the three arena calls, `memmove`, `utf8_cluster_step` and the stack check. |
| The author's fuzzer | 40 s of generated input on top of the seeds: no failure. |

The driver can fail: five mutants of `tabs.c` (no stamp on release, a strip that starts at the active tab, no wide halves,
`live` not reset, no look past byte 256) were each caught.

## Opening N tabs

Records visited per open, by owner ids:

| Owner ids | N = 10 | N = 1,000 | N = 4,096 |
|---|---:|---:|---:|
| in sequence, or that sequence shuffled | 3.8 | 4.0 | 4.0 |
| every second id | 4.8 | 5.0 | 5.0 |
| gaps of about 7 | 4.4 | 4.8 | 4.9 |
| random 64 bit | 6.0 | 6.0 | 6.0 |
| differ only in the high 32 bits | 4.8 | 11.0 | **4,099** |
| multiples of the capacity | 12.8 | 1,003 | **4,099** |

So the claim holds for every order and for realistic gaps, and fails for ids that are congruent modulo the capacity. The
decision record says so; `tabs.h` does not. This is not a must-fix. `journal_new_owner` hands out ids from a high-water
mark, so N open ids that all collide need a span of N times the capacity: 16.8 million buffers for 4,096 tabs (P). The
worst case took 55 ms for all 4,096 opens, and nothing goes wrong except the time.

## Notes for the backlog bead

1. `tabs.c`, `bucket`: linear cost depends on how owner ids are issued. Mix the id before the remainder, or state the
   condition in `tabs.h`.
2. `tabs.c`, `tabs_init`: `capacity * 2 * sizeof *index` multiplies in 32 bits first, so it wraps from a capacity of 2^31.
   Write `(size_t)capacity * 2`. Found by reading. It needs an arena of hundreds of GiB, so no real caller reaches it.
3. Format characters such as U+202E, U+200B and U+2028 reach the glyph adapter unchanged, one cell wide. Layout does the
   same. The brief's "control character" is read as C0, DEL and C1. The font decides what such a cell shows.
4. CR LF in a title is one cluster and is drawn as one U+FFFD, not two.

## Lanes on the merged tree

`CONTRACT_CHECK_DISPLAYS=:180-:185`, the three side by side, each exit code read without a pipe, no rerun.

| Lane | Exit | |
|---|---:|---|
| `make check` | 0 | 159 s, contract runner 64 PASS |
| `make check-tsan` | 0 | 45 s, 16 suites (`tabs_test` is not in this lane: the module has no threads) |
| `make fuzz-smoke` | 0 | 2 s |

## Not checked

The bench, by instruction. The strip through the real font, raster or window, since `app_paint` does not exist yet. The
author's 41 mutants were not repeated.
