# v2-4tr.6 · Compose one window frame

`app_paint_open` prepays the window's submit rows, damage runs and chrome storage in an arena. Use
`app_paint_font_sources` and `app_paint_identity` to wire the font and renderer at open. Stage their
shared binding with `app_paint_bind` after configure or a font replacement. The bound grid reserves
a tab row, a status row and one extra scrolling text row. The UI loop supplies one layout owner per
painter and can share one navigation reader among painters.

Use the work area of the target screen at the smallest allowed cell size to choose the largest
grid. The caller budgets `cols × (rows + 1)` live cells in font_async, including both fixed
rows and the overscan. The presenter checks this budget at open and checks the caller's slot
count against the renderer's capacity and each binding. Resizes inside the admitted grid reuse
the same storage. A larger grid returns RENDER_CAPACITY with the missing dimension, and needs
a new painter and font service sized off the input path. `font_async_caps.live_cells` is fixed
through that service's lifetime.

For an edit that inserts a byte at the caret, the caller's frame can look like this.

```c
app_paint_frame frame = {
    .intent = {
        .key = {buffer_owner, committed_text_serial, geometry_serial},
        .serial = input_intent_serial,
        .action = VIEWPORT_FOLLOW,
        .origin = rebased_viewport,
        .selection = edit_selection,
    },
    .source = {committed_snapshot, validate_backing, backing_context, rank_serial},
    .previous_text = predecessor_text_serial,
    .change = published_edit_change,
    .tabs = open_tabs,
    .status = {
        .caret = edit_selection.caret,
        .line = caret_line,
        .column = caret_column,
        .modified = true,
        .notice = APP_PAINT_NOTICE_NONE,
    },
    .gutter_cols = gutter_digits,
    .tab_cols = tab_stop,
    .margin_rows = reveal_margin,
    .input_first = event_sequence,
    .input_last = event_sequence,
};
layout_result ready = app_paint_begin(painter, &frame);
```

The loop advances a ready request with `app_paint_step`. After a shared reader wake it drains the
reader and steps every painter with `app_paint_step_all`. Layout MORE is immediately runnable.
Layout WAIT can use a reader wake or newer rank evidence. Renderer BUSY and WAIT use the
renderer wake and feedback. Keep the tab set stable during each pending request and begin again
when newer inputs supersede it. Consume the edit change after acceptance. Use the accepted answer
to install the viewport. For rank, chrome, pressure or ink repair, pass the same accepted intent
key and serial with a zero input range. A newer rank snapshot resumes a suspended seek with its
original action. A fresh request that needs relabeling retires pending layout work before
relabeling the displayed view. A presented seek, scroll or follow is repaired with RESTORE
and its accepted answer. A pressure result schedules one input-free retry, and later eligible frames revisit refused
artwork in screen order. Use `app_paint_cancel` before closing the layout.
`app_paint_hit_at` returns accepted buffer and tab owners and the L4 hit interval.
Within a cluster, `byte == hi` indicates the after edge. `trailing` carries viewport row affinity.

## Design choices

- Layout owns raw certified text rows. App paint compares the accepted and candidate rows and
  resolves the palette only for changed rows. A single submit borrows those rows and the prepared
  chrome. Damage is reconstructed against the accepted frame on every attempt. Full offers cover
  a tab switch, resize, staged binding and any edit whose immediate predecessor is unknown.
  Speculative damage and the joined input interval survive refusals.
- The accepted raw rows include the overscan when the viewport needs it. The renderer takes this
  row at the end of the source grid and clips it inside the text rectangle, leaving both chrome
  rows fixed. The same Q8 transform drives layout hits. The UI loop uses its own A34 snap for
  commands after resolving the returned boundary.
- Tab hits retain owner IDs from the rendered strip. The strip's glyph callback records original
  cluster bytes. Resolving the surviving cells left to right avoids admitting a clipped title
  cluster that the strip later overwrites with an ellipsis and orders a modified bullet after its
  title. Text glyph requests then follow layout's original clusters and L1 spans. The pinned
  Unicode 15.1 Emoji_Presentation ranges come from `vendor/ucd/emoji-data.txt`. They distinguish
  default-text wide characters such as U+3030 from default emoji. The bind describes every
  printable ASCII tile, including the blank space. It queues existing runtime ink for the staged
  epoch before the first full submit.
- The status row uses the active buffer's tab title and the caller's modified state and notice.
  Exact caller facts apply to their supplied caret. Otherwise the painter uses the candidate
  row certificate and cell hits to show the moved caret’s logical line and column on its first
  frame. It keeps an exact line even when a clipped or synthetic row cannot prove the column.
  Each field has its own cell extent and cuts at a cluster boundary. The palette uses the v1 light tokens in `src/config/theme.c:46–63` and the tab
  background choice in `src/editor/paint.c:151–152`. Cursor and selection colors are applied at
  the cell layer.

## Evidence

The first acceptance and Law 2 suites failed to link against the missing implementation
(`01-red.log`, `02-red.log`, make exit 2). The staged-atlas regression initially failed after a
resize (`08-settlement.log`, exit 134) and then passed after bind began queuing resident images.
The small fuzz fixture initially exhausted its arena. A budget accounting for deferred tab
keys fixed the seed replay and the generated run (`21-generated-fuzz.log`, exit 77,
and `22-generated-fuzz.log`, exit 0).
The targeted mutations below ran later, against the passing suite. Each mutant aborted at its
corresponding assertion (`13-mutants.log`, SIGABRT). Release tests use live layout, font and null
render, with wrappers at public boundaries to observe stamps and inject refusals.

| Brief requirement | Targeted red | Green release witness |
|---|---|---|
| Coherent frame and input range | Early layout publication invalidated the accepted hit during a refused frame. | BUSY, STALE and capacity preserve old hits. A real ink settlement stales a held candidate before acceptance. A burst combines both input sequences. The old font generation remains available across BUSY and retires on acceptance of the staged one. |
| Key's own frame | A wrong caret in the accepted answer failed the edit sequence. | A short slice returns MORE. Two superseding edits then display together. Wrapped Return retains its certified top and paints the new caret. |
| Damage | Always-FULL defeats the single-row typing offer. Resize initially dropped a settled runtime tile from the new epoch. | An independent full ASCII row painter matches the applied patches. Typing changes one text row and a cross-row caret move changes two. The status patches independently when its position changes. Settlement changes both real users and the overscan user. Tab switch, resize and unknown ancestry give FULL. |
| Relabel and shared reader | Reusing a prior scrolling action fails the required RESTORE check. | A keyed relabel keeps the presented top and selection. Two layouts on one reader both wait for rank, resume their original seek after adoption, then publish the correct row. |
| Original clusters, pressure, sheet | Forcing text presentation, dropping the pressure retry and giving space an empty tile extent each fail. | U+00A9 plus VS16 uses emoji and a two-cell span. Bare wide U+3030 uses text. The retry preserves replacement, ASCII, ellipsis and modified bullet order before text. Real render accepts the sheet and installs settled ink. |
| Pointer | Losing the original right edge fails the wide hit. | Wide halves, a wrapped continuation, a partial row, gutter, tab owner, fixed status and past-EOL positions are checked. |
| Status | Dropping the save-failure notice fails the chrome assertion. | The name, modified mark, exact and unknown positions and all three notices are checked. A wide name cluster at a field edge leaves both its halves out. |
| Scroll | Zeroing the submitted origin fails the subcell test. | Only the text clip moves, and accepted pointer geometry follows it. |
| Law 2 | A deliberate allocation in begin trips the active release guard. | Zero UI allocations through submit after publishing the piece change. |

The benchmark uses 100 wall-clock samples per operation, enough for a nearest-rank p99, at the
brief's 200 × 60 cells. It measures from published input or frame facts through submit, with
retirement and bind outside the timed interval. The bound image uses ASCII to avoid timing worker
font settlement. All readings below are non-probative due to load above 2.

| Operation | p50 ns | p99 ns | Conditions |
|---|---:|---:|---|
| Typed character | 1,271,073 | 1,359,622 | AC online, BAT0 Not charging, load1 12.22–12.22 |
| Caret move | 69,175 | 78,019 | AC online, BAT0 Not charging, load1 12.22–12.22 |
| Full frame | 1,273,348 | 1,401,633 | AC online, BAT0 Not charging, load1 12.22–12.22 |

## Signed boundary questions

- `layout_present` checks the mapped backing fault after `render_submit` has committed the
  packet and input watermark. A worker fault on the same backing between those calls can make
  layout refuse a packet that the renderer already accepted. App paint reports the accepted
  frame ID with LAYOUT_CONFLICT, drops the now-mismatched hit map and requires FULL on the next
  begin. The two public calls need a shared commit guarantee for that race if an accepted
  render packet must always have a presented layout.
- The S+1 witness gives two font slots to three distinct text glyphs. It fails on the original
  font_async (exit 134) and passes after merging the fix landed in `c466c6a5` (exit 0). Two glyphs
  settle, the third keeps a marker, and a repeat decoration runs without more admissions or
  paint changes. The independent
  retry-order witness injects PRESSURE and checks title, bullet and text ordering.
- The prescribed contract display range `:230–:235` is refused by the base checkout's
  `tests/contract/sandbox.py` validator, which permits `:120–:199`. The unmodified runner
  returns 2 before starting Xvfb. The requested range needs an upstream reservation.

## Lane results and footprint

The full `make check` returned 2 in the lint fixtures. The live suite registration passes. Two
existing fixture expectations depend on `base_test` and `law2_base_test` sorting first. The
missing-suite fixture inserts `absent_test` before `base_test`, which is now after `app_paint_test`.
The inert-guard fixture expects the old base suite to reject first, and `law2_app_paint_test`
now rejects the inert guard first. The fixtures reported 29 of 31 passing. Their source is outside
this bead's ownership.

After merging the landed font service, `make check-layers` and `make check-law2` returned
0 with six isolated links and 15 release suites. `make check-san` returned 0 with 47
ASan/UBSan binaries, `make check-tsan` returned 0 with 26 threaded suites, and
`make fuzz-smoke` returned 0 with 25 corpus replays. The app fuzzer also returned 0 after
96 generated runs with at most 24 operation bytes per input, four runs per command position.
The release binary and the direct inventory, include, symbol and app export checks returned 0.
The app export reservations name all nine entry points for the L5 loop.

`make check-contract` and the standalone runner display probe returned 2. A scratch copy of the harness with its
range validator set to the prescribed `:230–:235` returned 0 with 64 passing records on
`:230`, `:231` and `:232`. The harness starts each Xvfb with `-noreset` and reaps it by PID.
The tracked harness is the source of the official display refusal.

Using the harvest's GCC preprocessed count, with comments and blanks removed, the producer
has 769 C lines and 56 public header lines. The v1 donor has 538 C lines by the same method.
Raw counts are 851 C and 91 header lines beside 622 for the donor. The v2 implementation adds
the render offer and ancestry, font bind and directory adapters, fixed status fields and an
accepted-frame hit map. Those span more code than the render spec's 100-line estimate for the
L5 submit seam alone.


## Landing review repairs

The mapped seek superseded by Down, the save notice superseding a pending relabel, and
the first counted Down frame each failed their directed release test before the repair.
Each now passes. The supersession tests also verify the accepted input range. The status
test checks the original logical column across a tab, a wide cluster, End and both Home stops.
The reviewer's random caller exited 0 in two consecutive seed ranges covering 58,847 accepted
frames and 17,742 refused submissions. It reported no stale cells or lost input.
