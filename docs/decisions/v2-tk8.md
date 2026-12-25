# v2-tk8 · Layout

The implementation uses the signed [Wave 2 contract](wave2-viewport-layout-spec.md) and [A29](wave0-plan-amendments.md). The source of a frame is a held piece snapshot. The viewport cursor consumes byte windows and geometric evidence. Layout owns row placement, paint, slot lifetime and final validation.

- Reverse discovery looks for a recent LF and tests the absolute raw grid blocks. Forward discovery starts from a known hard or synthetic boundary. A grid halo uses the strict decoder and distinguishes CRLF and actual EOF.
- Wrapped lines stage cumulative columns and whitespace breaks. The sliding fit edge builds the successor table. A single walk of that table saves integer starts with the staged line, so motion and placement can search or index them. Only the retained band forms placement certificates. Clip uses independent raw boundaries and stages columns through the paint edge or an explicit column demand. A private projection through a zero-width cluster at the right edge leaves the public clip certificate unchanged.
- The dedicated reader leases one prepaid slab. Superseding an intent cancels its job and preserves its argument and snapshot until physical retirement. LAYOUT_WAIT exposes reader retirement and missing rank evidence to L5. The UI checks the generation-matching fault epoch before exposing and accepting a candidate. The caller supplies live identity validation and authenticates the current key.
- Row slots stay at fixed absolute directory ordinals. Repair shares a verified prefix. Each changed row uses the other slot for its ordinal. Late rank can copy the directory with new labels and rewrite affected gutter cells. Accepted rows remain borrowable through MORE and refused submit.
- Paint stores cells and hits together. Hits for tabs and wide glyphs retain the full cluster and part index even when clipped. The font adapter receives original bytes and cell width, and the ASCII sheet supplies singleton printable ink.

## Contract rulings

The first EDIT after a BIND of new text rebuilds all rows. BIND supplies no predecessor revision. A BIND of the same text can retain its established revision.

The signed font erratum guarantees ink for the sheet's printable question-mark entry. Layout uses that one-cell art for invalid bytes and clipped wide clusters. The glyph adapter supplies span-specific markers for oversized source keys.

## Evidence

- Release Law 2 uses the active malloc interposer from piece Return through render submit and layout presentation. This worktree still has the edit-core stub and awaits the integrated L5 typing gate.
- The S6 geometry of 360 columns by 300 rows was measured with top-row edits and a 101-sample order statistic, including layout through presentation. The fixture uses plain ASCII and synthetic paint inputs. The battery reported Not charging, with load1 4.76 at both endpoints. The clip p50/p99 were 2.138/2.422 ms and wrap p50/p99 were 3.153/5.137 ms (M). These measurements are layout-only.


| Brief part | Red receipt | Green coverage |
|---|---|---|
| 1. Constructor and staging | The first flat fixture failed to link the missing layout entry points. | Scalar shifts, malformed continuation runs, LF/CRLF, EOF on a grid, wrapped whitespace and tiny grants. |
| 2. Viewport port | SEEK_LINE hit the unwired provider. Fractional EOF backfill and cold Return fixtures failed their top assertions. | The viewport action matrix, cold PageUp, late rank with stale observations, and minimum-reveal Return across hard and soft rows. |
| 3. Publication | A fault after READY passed presentation. | Closing fault poll, forged picture, old directory through MORE and refused submit, cancellation with the ordinary bulk worker held, and physical snapshot retirement. |
| 4. Edit repair | Consecutive edits replaced an unaffected prefix slot, including when a caret move was outside the prefix. | Prefix slot sharing, closed proof edges, changed-slot isolation and incremental versus fresh publication after two edit envelopes. |
| 5. Paint | The first hit fixture failed to link the missing hit entry point. | Style runs, direct ASCII, a combining-mark glyph, wide and tab halves, invalid fallback, partial scroll and stale hit rejection. |
| 6. Gates | Registration caught missing lane sources and seeds. The counter fixture failed to link the missing test meter. | Both 10 GiB fixtures, work counters, the seeded differential fuzzer, release Law 2 through render submit and the p50/p99 bench. |

The local tests exercise the layout boundary using the piece and render modules. End-to-end external navigation and the integrated G1 lane depend on L5. Each brief part has a red receipt. Some individual witnesses were added after their implementation, and the cost tests cover selected counters rather than an exhaustive assertion of every S2/S4 bound.


## Landing send-back

- EOF backfill uses whole rows, so a partial bottom slot cannot truncate the last row or override a fully visible caret. A backward seek to BOF treats an empty first line as hard.
- Byte windows include the covering block. Each staged wrapped line keeps a compact index of real starts. Neither repeated target lookup nor small row displacements rerun the successor planner. The test meter separates motion intervals from placement intervals.
- EDIT uses minimum reveal regardless of the previous presentation. The paste witness also covers edits beyond two pages.
- A cached LF-free proof applies only within its nominal grid block. Clip replay keeps its certified end and loads only the prefix needed by column lookup and paint. The 4 MB, 80 by 40 witness counted 6,522,445 raw bytes before and 3,901,005 after, against S4's 5,308,740. A paired release run of 20 keys averaged 84.555 ms before and 5.924 ms after (M), with battery Not charging and load1 3.74 to 3.93. The acceptance limit is a byte count.
- Reader completion, a newer rank observation, and superseding input each release a wait. Repeated calls during a held read or rank wait leave the work counters unchanged. Close waits for physical reader retirement.

## Fixes at the landing (coordinator)
The re-check of 5ee58b5 found two faults that the correction had added. Both tests are in tests/layout_test.c and failed
first.

- **M7.** RELABEL reused the displayed rows and so skipped the reveal of a follow command whose frame was not presented
  yet: DOWN on the last row left the caret below the window. Now a follow command never reuses rows. The reviewer's
  proposal, to reuse them when the caret has not moved, still fails for DOC_END with the caret already at end of file and
  scrolled off screen. The cost is a full emission for that one frame.
- **M8.** A step with zero credit returned WAIT although the reader had finished and its wake was spent. The reader is
  now retired before the credit is tested.
