# v2-tk8 · Layout

The implementation uses the signed [Wave 2 contract](wave2-viewport-layout-spec.md) and [A29](wave0-plan-amendments.md). The source of a frame is a held piece snapshot. The viewport cursor consumes byte windows and geometric evidence. Layout owns row placement, paint, slot lifetime and final validation.

- Reverse discovery looks for a recent LF and tests the absolute raw grid blocks. Forward discovery starts from a known hard or synthetic boundary. A grid halo uses the strict decoder and distinguishes CRLF and actual EOF.
- Wrapped lines stage cumulative columns and whitespace breaks. The sliding fit edge, remaining-row table and depth lookup skip the undisplayed prefix. The retained band holds offsets and dependency intervals. Clip uses independent raw boundaries and stages columns through the paint edge or an explicit column demand. A private projection through a zero-width cluster at the right edge leaves the public clip certificate unchanged.
- The dedicated reader leases one prepaid slab. Superseding an intent cancels its job and preserves its argument and snapshot until physical retirement. The UI checks the generation-matching fault epoch before exposing and accepting a candidate. The caller supplies live identity validation and authenticates the current key.
- Row slots stay at fixed absolute directory ordinals. Repair shares a verified prefix. Each changed row uses the other slot for its ordinal. Late rank can copy the directory with new labels and rewrite affected gutter cells. Accepted rows remain borrowable through MORE and refused submit.
- Paint stores cells and hits together. Hits for tabs and wide glyphs retain the full cluster and part index even when clipped. The font adapter receives original bytes and cell width, and the ASCII sheet supplies singleton printable ink.

## Contract questions

- **S8 predecessor revision after BIND.** The layout input's change field is defined only for EDIT. For example, a BIND at text serial 50 followed by EDIT at text serial 51 and revision 20 is observationally the same whether BIND held revision 19 or revision 17. Consecutive revisions cannot be proved for that first EDIT. The implementation rebuilds it and can prove reuse on later consecutive envelopes. The advisor can specify whether BIND exposes a baseline revision.
- **S7 clipped or invalid marker.** The final font/render sheet has a distinct marker for each span. The layout paint value supplies printable ASCII templates and a glyph callback. Invalid one-byte units and a wide cluster clipped to one cell use the pinned inverse question mark or printable question-mark template, respectively. If the customized printable question mark is inkless, the distinct settled marker cannot be obtained from the ASCII templates. The font adapter can supply span-specific markers for oversized source keys through its existing callback. An explicit ruling is needed for an inkless printable question mark when layout itself needs replacement ink.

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
