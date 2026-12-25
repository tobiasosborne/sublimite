# Wave 2 render landing review (v2-jj1, ea4b825)

**DO NOT LAND yet: one MUST-FIX (M1), which a sentence in `render_driver.h` closes.** It needs no production code change and no further review round. I found no data loss, crash, data race or wrong-pixel path in the common service or the stock null driver. Question 2 is not clean: two unreachable conditions, plus a few second copies.

Reviewed `4820416..ea4b825` against the signed render contract, RV-1..RV-5 (on origin/v2) and A30. Reviewer: Opus. Probes and logs are under `build/probe/` in this worktree. No benchmark was run.

## Test runs

| Check | Result |
|---|---|
| `render_test` rel, san, tsan | Built from the Makefile. All three exit 0. |
| `build/probe/stress` (mine), stock null driver, 12 s per seed | tsan seeds 1 and 2, san seed 3: exit 0, no report. 915,958 frames, 304,838 epoch losses at random points, 73,466 staged rebinds, 31,051 opens, some closed with a frame in flight. Producer cells and tile bytes are overwritten as soon as submit returns; each completed frame's sampled ink is checked. |
| `git merge-tree` with origin/v2 | No conflicts. |

I did not repeat mutants A, C or D, and did not run the full lanes.

## 1. Correctness

### M1 · MUST-FIX · After a retirement wait, `render_pending` stays at "waiting" and an owed glyph is never offered

- **Where:** `src/render/render.c:447-453` reports `waiting` from the cached `r->progress`. Only submit, bind and close re-poll quiescence (`render_idle`, `render.c:158`). `render_event` polls it once, at `render.c:423`.
- **Interleaving:**
  1. A tile is owed. The driver delivers ISSUED, DEVICE_DONE and PRESENTED while it still holds the packet claim. `render_driver.h:61-66` and `:139-141` allow this: the claim lasts until every worker has finished, and RETIRE_FRAME may return WAIT.
  2. `render_event` enters RETIRING, quiesce returns WAIT, and every event call returns OK.
  3. The driver releases the claim and signals the UI wake once.
  4. The UI drains the wake, finds no feedback and asks `render_pending`. The answer is waiting=1, runnable=0, delivery=0. No further wake comes.
- **Wrong result:** `build/probe/retire_probe.c` shows state RETIRING, `queued=1`, no wake in a further 300 ms, and the cell sampling background. An unprompted repair submit then succeeds and shows the ink. A UI that follows `render_pending` leaves the glyph blank until unrelated input arrives. The suite's own consumer loop, `rf_finish_public`, would time out here.
- **Contract:** spec Delivery step 1 ("Wake on retirement while pending") and RV-2 (`render_pending` tells L5 that a repair offer is wanted).
- **Reach today:** the stock null driver cannot trigger it, because `null_receive` hides notices while the claim is held (`render_null.c:81-82`). That rule is written nowhere, so the X11 XShm author can miss it.
- **Smallest fix:** state null's rule in `render_driver.h`, beside the evidence rules:
  > Withhold a frame's notices from UI until its claim is released and RETIRE_FRAME would return OK. The common service rechecks a WAIT only on the next submit, bind or close, and `render_pending` cannot see that it has cleared. Timestamps keep the original evidence time.
- **Alternative:** have the service re-poll quiescence when asked for pending work. That changes the signed `const render *` signature, so I do not recommend it.

### Paths traced without a finding

- **Submit and take:** the packet is written only when idle, then published with release and claimed with an acquire CAS. A refused submit changes neither the queue, frame number, region, scroll nor background.
- **Loss and close:** UI retracts READY; a TAKEN packet makes quiesce WAIT. In null, READY feedback is cleared only after the claim is released, so an old batch cannot reach the next epoch.
- **Null close:** the owner thread is joined before the arena is reset, so its last wake signal precedes the free.
- **Rebind:** the staged sheet and queue are separate from the active ones. Epoch-tagged nodes cannot leak between banks, and adoption clears installed versions.
- **Bounds:** sheet copy, packed cells, runs, region and tile bytes all stay within what open reserved and measure admitted.
- **Damage:** the Q8 row range is right at whole-row, fractional and overscan positions, by derivation from the sampling rule.

## 2. Dead or duplicated code

**Dead (two conditions).** I replaced each with an ASSERT of the opposite in a private copy. `render_test` passed in rel and san, and so did 1.9 million stress frames in rel. The stress does not reach frame exhaustion, so the first row rests on the argument given.

| Place | Why it cannot be true |
|---|---|
| `render.c:334`, `r->stats.accepted.frame == UINT32_MAX` | At that frame `render_idle` goes from RETIRING to QUIESCING to UNBOUND (`:163-172`), so submit has already returned WAIT, and bind refuses (`:219`). Keep the ordinal half of the test. |
| `render_submit_prep.h:195`, `bank != &r->active` | `render.c:332-333` picks the staged bank only for FULL, so a non-FULL offer always has the active bank. |

**Second copies.**

| Place | Copy |
|---|---|
| `render.c:98-99`, `render.c:55`, `render_null.c:44`, `render_test.h:39` | The largest-tile size, 2 x width x height, is spelled four times. |
| `render_submit_prep.h:7,236` | `render_stage.runs` copies `offer.run_count`. |
| `render_internal.h:88` | `RENDER_REFUSE` has two users (`render.c:220-221`); the other zero-detail refusals call `render_reason(..., 0, 0)` directly. |
| `render.c:438-440` | The active and staged backlog tests are written out twice. |
| `render_types.h`, `render_region_view.mode` | Repeats `offer.region`; anything but REPLACE is refused (`render_submit_prep.h:125`). Signed field. |
| `render.h`, `render_offer.cols/rows` | Repeat the binding and are only compared with it (`render_submit_prep.h:197`). Signed fields. |
| `render_driver.h:169`, the `sheet` parameter of `bind` | Unread by null (`render_null.c:42`). The sheet is installed by `apply` (`render_scene.h:90-98`) from `packet->sheet`. See H1. |

**No production caller yet, but signed or meant for the next backend. Not counted as dead.**

- `RENDER_UNSUPPORTED`: no producer.
- `render_setup.native` and `.workers`: no reader.
- `render_scene_ink` (`render_driver.h:102`): called only by `render_test.h`.
- The `bind`, `consume` and `poll` table entries: production only checks that they are non-NULL (`render.c:116`); tests call through them.
- `render_driver_xshm` and `render_driver_gl33`: declared, not defined.
- The BOLD, ITALIC, UNDERLINE, INVERSE, CURSOR and SELECTION attribute names: read by layout and backends.

I found no unused function. `cancelling` in `render_null.c` looked redundant; removing it fails `stop_with_taken_packet`, so it stays.

**Reservations.** All ten names are right. The text for `render_event` in `tools/export-reservations.txt` is out of date: it says the call "pumps recovery", which RV-2 moved into submit.

For the advisor's size condition: the two dead conditions are sub-expressions, and the copies come to a handful of lines. None of this explains the overrun.

## 3. Headers

A backend author could nearly work from the headers alone. Beyond M1, these need correcting. H1 is false; the others are missing.

| # | Place | Problem | Consequence |
|---|---|---|---|
| H1 | `render_driver.h:118-119` | Says bind completes the first packet's sheet before consume. In the code, `apply` installs the sheet through the install callback during consume. | A backend uploads the sheet twice, or omits sheet handling in its install callback. |
| H2 | `render_driver.h:116-125` | Never says that the driver starts its own owner, and that the service calls only query_caps, open, quiesce and close. | An author can wait for the service to call bind, consume and poll. |
| H3 | `render_driver.h:46` | The install callback's byte pointer already includes `delta.offset` (`render_scene.h:102`). | Adding the offset again reads the wrong tile or past the payload. |
| H4 | `render_driver.h:116-117` | Open must set `*state` before returning MORE or WAIT if it holds anything. `render_close` skips the driver when the state is NULL (`render.c:486`). | `build/probe/open_probe.c`: open returned WAIT holding a resource, close returned OK, and driver close was never called. |
| H5 | `render_types.h`, `render_stamp` | Rules enforced at `render_submit_prep.h:191-195` are unstated: `base` must equal `render_stats().accepted` even for FULL (zeros at first), `composition` must exceed the last accepted one, and buffer, layout_owner, layout_serial and paint must be nonzero. | Layout or L5 gets STALE with only the field name STAMP. |

## 4. RV-1 full-frame exception

`docs/decisions/v2-jj1.md` does not state it, and `v2-jj1-report.md` still calls the figure outstanding. Add to `v2-jj1.md`:

> A full-frame submit at the largest grid is accepted under RV-1's exception. At 360x300 plus overscan, full-runtime submit took 235/504 µs p50/p99 of thread CPU and full-sheet 198/593 µs (M, 10,000 samples, quiet box, load1 1.69 to 1.91, AC, 2026-11-26, ea4b825), against the 500 µs UI slice (G). Such a frame is a resize, a tab switch or a first frame, governed by G3's 5 ms, not G1. Slicing returns only on lag Tobias observes, with a repro.

The full-sheet p99 comes from the same run in origin/v2 `HANDOFF.md`. It is above the full-runtime figure quoted in the brief, so the sentence should carry both.

## Backlog

- Remove the two dead conditions and fold the second copies when the file is next touched.
- `render_bind` leaves `need` unwritten when it returns BUSY, WAIT or INVALID from `render_idle` (`render.c:212-213`).
- Null uses three atomic flags beside the command enum. CLAUDE.md asks for explicit enums over coordinating booleans.
- No test reaches frame-number exhaustion.
- State that backends ignore BOLD and ITALIC, and clip a two-cell tile to one cell when the cell is not a wide pair.
- Correct the `render_event` reservation text.
