**Verdict: DO NOT LAND.** Five must-fix items. Each has a run counter-example and a local fix.

# Layout landing review · v2-tk8

Reviewed at 43ff8ea (`git diff 59891d4 43ff8ea`). No source file was changed. Probes and patched copies of `layout.c` are under `build/review/` (untracked).

The core is good. Row boundaries, wrapping, cells, hits, repair, publication and the reader lease matched an independent oracle, apart from M2. The problems are in placement (M1, M5) and in the cost of the viewport port (M3, M4).

All timings below are (M), release build, battery "Not charging", load1 3 to 4. The arguments rest on the step counts. The times are only context.

## Must-fix

### M1. At the end of the file the last row is cut off, including the caret's row
`layout.c:1190-1194` (`place`)

The end-of-file clamp uses `settled = ceil(height / row height)`. When the text height is not a multiple of the row height, it pulls the top up until the last row is only partly inside the window. It also overrides a follow that had already placed the caret fully in view.

Input: 20 lines (`a\n` × 19, then `z`), row height 10 px, FOLLOW with the caret at EOF and saved top 20. At that top the caret's row is at y 90..100, fully visible.

| Text height | Expected top | Actual top | Caret row | Visible |
|---:|---:|---:|---|---:|
| 100 | 20 | 20 | 90..100 | 10 of 10 px |
| 103 | 20 | 18 | 100..110 | 3 of 10 px |
| 106 | 20 | 18 | 100..110 | 6 of 10 px |
| 109 | 20 | 18 | 100..110 | 9 of 10 px |

DOC_END, FOLLOW and a scroll to the bottom all end there, in clip and wrap (`cost.c`, height 105). The user cannot scroll the last line fully into view.

Contract: Q11, "Keep an already valid top for a fully visible caret inside the margin". v1 uses `floor` (`editor.c:746`).

Fix: `settled = max(1, height / row)`. Clamp only when fewer rows than that remain, or exactly that many remain with a nonzero subrow. With this patch, 34,455 random texts passed a check that the caret's row is fully visible after every follow. The unpatched code fails that check on the third text.

### M2. Scrolling up to an empty first line marks it as a fold: line number 1 disappears and its gutter click is refused
`layout.c:514-515` (`load_line`), with the stale flag from `layout.c:896`

A backward step calls `load_line(t, known = false, synthetic = next_synthetic)`. For `t == 0` the code enters `start_raw(l, t, synthetic)` and uses a flag that belongs to the following line.

Input: `\n` followed by 70,000 bytes without LF, clip, 3 gutter digits.

| Action | Top | Row 0 `approximate` | Gutter | Gutter click |
|---|---:|---:|---|---|
| RESTORE at byte 0 | 0 | 0 | `  1` | byte 0 |
| SCROLL −1 row from byte 1 | 0 | 1 | blank | refused |

The same text, geometry and top give two different rows, which breaks the signed invariant. The oracle found this independently from seeds 1 and 7.

Fix: `start_raw(l, t, known && synthetic)`. With it, no grid text fails.

### M3. Backward motions pay up to 4,096 credits for each byte
`layout.c:981-990` (`provider`, VP_WINDOW)

The window always starts at the requested byte. The viewport reads backwards, so its next byte is never in the window it holds. Every byte costs a new query, a copy and a debit of up to 4,096. S2 bounds LEFT by O(D) + F.

30,000 bytes of CJK on one line, clip, 80 × 40, 4,096 credits per step:

| Motion | Steps | Steps with the fix |
|---|---:|---:|
| FOLLOW at the end (F alone) | 56 | |
| LEFT at the end | 10,750 | 141 |
| WORD_LEFT at the end | 10,763 | 152 |
| SELECT_WORD at the end | 10,553 | 139 |

LEFT at the end of an 8,100-byte line takes 2,832 steps. SELECT_LINE on an unindexed mapped line of 80,000 ASCII bytes takes 29,687 steps, and 1,101 with the fix. If L5 runs one step per loop turn, one Left key takes thousands of turns.

Fix: return the resident block from its start. `viewport.h` allows this ("It may begin before that byte"). The patched copy passed 2,103 grid texts.

### M4. In wrap mode, every row visited replans the whole display line
`layout.c:703-706` and `757` (depth pass per target), `772-789` (`jump` pass per depth)

Each VP_ROW query with a new target reruns the depth pass over every cluster of the line. A word motion makes one such query per row, and a scroll makes one per row moved. The cost is rows × D. S2 says O(D + bytes traversed) + F for the word actions. S4 says "A predecessor query cannot restart the table".

One 64,000-byte line of letters (a base64 blob), 40 rows:

| Action | Steps | Time |
|---|---:|---:|
| FOLLOW at the end, wrap 80 | 181 | 2.4 ms |
| WORD_RIGHT from the start, wrap 80 | 25,201 | 227 ms |
| SELECT_WORD in the middle, wrap 80 | 36,976 | 129 ms |
| WORD_LEFT from the end, wrap 80 | 47,186 | 141 ms |
| WORD_RIGHT from the start, wrap 10 | 200,206 | 956 ms |
| SCROLL −3 rows, wrap 80 | 268 | 1.6 ms |
| SCROLL −300 rows, wrap 80 | 9,549 | 76 ms |

Double-clicking such a blob is the realistic case.

Fix: when the successor table is ready, walk the real chain once and store the row starts. A target is then a binary search and a displacement is index arithmetic. That removes the `depth`, `target`, `origin` and `jump` fields, the depth phase and `jump()`. Not tried here.

### M5. In wrap mode a paste of about one page throws the caret to the top of the window, and the top depends on what was shown before
`layout.c:1173-1181` (`place`) and `1128-1153` (`accepted_distance`)

For EDIT in wrap mode, the code uses minimum reveal only if it can prove that the old top is within two pages. When it has no proof, it assumes "far" and puts the caret's row at the top. The proof fails when the first retained row lies inside the pasted text.

Input: 60 lines `a\n`, 10-row window, margin 0, caret on row index 5, paste k one-letter lines.

| k | Clip: caret row | Wrap: caret row | v1's rule |
|---|---:|---:|---|
| 5 to 8 | 9 | 9 | 9 |
| 9 to 13 | 9 | **0** | 9 |
| 14 to 20 | 9 | 0 | 0 |

R24 names `cxho25_typing_jump` as the witness. Its judge calls the k = 9 to 13 case "JUMP: caret re-anchored on the top row" (`editor_test.c:6716`).

The top also depends on history. For k = 8, the same EDIT, text, geometry and anchor give top 28 if the previous frame was presented and top 46 if it was refused.

Fix: use minimum reveal always. S2 says FOLLOW "resolves minimum reveal", and no signed text has the two-page exception. This deletes about 50 lines. If Tobias wants v1's behaviour beyond two pages, it needs an erratum and a distance that is actually computed.

## The two contract questions

**(a) S8, rebuild on the first EDIT after BIND: the proposal is right.** A rebuild is always correct, and it costs one full emission. Later BINDs of the same text keep the revision (`layout.c:1351-1354`), so caret motions between keys do not trigger it again. Add one sentence to `layout.h`.

**(b) S7, the font guarantees ink for the sheet's `?`: the proposal is right.** Layout only needs a one-cell marker: an invalid or control byte, and the visible part of a clipped wide cluster. Unclipped clusters go through the glyph callback, where font F7 already supplies markers. F7 also already prepares a visible marker when the custom `?` is inkless. The amendment must say that this art goes into the **sheet entry** for `?`, because F7 mentions only the marker. A literal `?` in the text then shows the same art.

## Two more questions for the coordinator

**(c) `LAYOUT_MORE` hides VP_WAIT.** For SEEK_LINE on an unindexed file, `layout_step` returned MORE 107,512 times in 50 ms while it waited for the line index. The caller cannot tell "call again now" from "sleep until the reader wakes" or "sleep until line counts arrive". The author's own test needs the test hook (`rank_wait`) to know. E8 gives the retry rule to the driver that receives VP_WAIT, but L5 never sees it. I recommend a `LAYOUT_WAIT` result, or an equivalent query, before L5 is written.

**(d) Clip-mode typing in one very long line.** In a 4 MB single-line file in memory, each key takes 43 ms and 4,491 steps in clip, against 2.5 ms in wrap. `.js` and `.json` default to clip. S4 allows most of this, since 40 visible rows are 40 × 32 KB. The raw scan reads 6,522,445 bytes, while the S4 row for locating lines allows (2R−1)D + 2D = 5,308,740 (P, R = 40). The excess is the repaint pass plus reverse proofs that rescan blocks already known to have no LF. S4 asks for grid predicates to be cached, but the seam cache (`422-456`) stores only the six alignment bytes. The scan also goes byte by byte through `read_byte`. Scanning blocks with `memchr` and caching the predicate should remove most of the time (E).

## What I checked

| Check | Result |
|---|---|
| Own oracle, unmodified code, short texts in memory and mapped (release, ASan+UBSan, TSan) | 85,027 texts, 510,468 edits, 6,660,580 rows, 58,795,068 cells, 28,526,580 hits, 126,849 motions: no difference |
| Own oracle, texts around the 32,768 grid, unmodified code | fails with M2 in 2 of 3 runs |
| Same, with M2 patched | 8,320 texts, 16,755 edits, 282,473 rows: no difference |
| Validator or fault poll failing at every call, 5 actions, both modes | 140 of 140 refused with CONFLICT, displayed view intact, no lease left |
| Cancel or supersede at varying points, mapped | 3,000 times, one owner left at the end (release, ASan, TSan) |
| Relabel after a late line count, with gutter | right digits, no row repainted, text cells and hits identical, both modes |
| `layout_test` in release, sanitizer and TSan builds | pass |
| `law2_layout_test` in release | pass, guard active, zero allocations |
| `layout_fuzz`, seeds 9101 and 9102, 56 s each | 31,297 runs, no finding |

- **Oracle.** It is written from S1, S5, S7 and v1's `wrap.c`, not from the author's oracle. It uses the landed decoder and cluster step for segmentation and width. It covers scalars across a seam, CRLF across a seam, LF at and one before a grid, continuation runs, tabs, wide and zero-width clusters, hidden whitespace, wrap widths from 1, empty terminal rows, lengths at multiples of S, gutters, sidebars, styles, selection and cursor. It compares every candidate, and every fresh layout at the settled top.
- **Edits.** Sequences mix BIND, EDIT, scroll, resize, DECORATE and motions, with some frames refused.
- **Motions.** Destinations were checked for UP, DOWN and END only. Other motions were checked for rows and cost.
- **S4 counters.** On FOLLOW, RESTORE and DOC_END: at most 2R−1 intervals, R painted rows, one rank query and 2 staging passes held on 34,455 random texts (patched copy). At 10 GiB in one line, the interval, row and rank limits held for DOC_END, FOLLOW, UP, PAGE_UP and RIGHT, clip and wrap.
- **Not run.** The full lanes, the bench, and the external navigation case.

## Can L5 be written from `layout.h` alone?

Not yet. Besides (c), the header does not say:

- `wrap_cols == 0` selects clip, and it must agree with `intent.origin.wrap`.
- `gutter_cols` is the digit count, and layout adds four cells to it. `cols` includes gutter and sidebar.
- `rows` in `layout_view` counts padding rows. `layout_row_at` returns false for them, so L5 paints them blank.
- For GUTTER, INDENT and EOL hits, `lo` is absolute. UINT64_MAX means "no target".
- RELABEL for a pending request needs the same key and serial and a strictly larger `rank_serial`. Otherwise it returns STALE.
- The first EDIT after a BIND of new text rebuilds every row.
- After a false `layout_present` caused by a backing fault, the caller must cancel or begin again.
- The caret should be on a cluster edge (A34). Layout tolerates others and paints the cursor on the containing cluster.

## Backlog

**Dead or duplicate code**

1. `lo` in `display_line`, `row_plan` and `row_slot` (`40, 53, 59, 465, 667, 1580, 1632`) is written and never read. In M2 it even underflows unnoticed.
2. Padding rows (`1736-1745`) are painted, but no public function can read them. End emission at `p->real`.
3. `PH_PLACE` returns CAPACITY without cancelling (`1704-1706`). It is unreachable, because the subrow only shrinks there.
4. `relabel_only` (`1687`) is a special case of the per-row sharing that `decorate_only` does. One flag is enough.
5. The two-page exception: `entry.origin`, `origin_distance`, `accepted_distance` (`48, 152, 759-760, 1061-1062, 1100-1101, 1128-1153, 1174-1181`). It goes with M5.
6. `depth`, `target`, `jump` and their phases (`749-764, 772-789`). They go with M4.

Items 5 and 6 are where size hid bugs: M5 and M4 live in them. Item 1 hid a symptom of M2. Together the six items are roughly 150 lines (E). A larger cut is possible: a forward greedy walk gives all row starts of a line in O(D), without the all-starts table. S4 prescribes that table and caps enumerated rows, so this needs an erratum.

**Performance**

7. Mapped files: each key costs about 7 to 9 reader round trips, because no window survives from the previous intent. Begin to READY took 0.13 to 0.17 ms in a 200 KB file, against 0.09 to 0.11 ms in memory. Watch this under G1.

**Tests**

8. Add M1 to M5 as witnesses. The author's fixtures use a row height of 1 px, so M1 could not appear.
9. The author's 10 GiB test allows three times the S4 raw-byte bound. State the real bound.
10. The gutter relabel copy (`1595-1605`) has no check of its digits. My probe can be ported.
11. `row_query` builds rows without counting them as intervals (`907`), so the interval counter misses motion queries.
