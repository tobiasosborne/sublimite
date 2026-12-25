# Wave 2 raster landing review, round 1 (v2-4tr.4, 824298a5..4f681d20)

**LAND.** No BLOCKER and no MAJOR. Four MINORs and three NITs for the backlog bead. Two of the MINORs deserve attention
first: m1 is a one-number fix for an abort, and m2 is wider than the exception already granted.

Reviewer: Opus, not the author. Read against `render_driver.h`, Q4 to Q6 and the lifecycle table of the render spec, PE1
to PE4 and the brief. The window code under it was not reviewed. No benchmark was run.

## What I ran

My driver is `build/review/drv.c` (untracked). It has its own window, its own copy of the scene and its own pixel model.
It uses none of the author's fixture or model. Xvfb ran on :250 to :254 with `-noreset`. "Equal" means every client pixel
read back with `xcb_get_image` on a second connection.

| Run | Result |
|---|---|
| Random scenes, depth 24, release, 1,200 frames | Equal after every frame. Cells 1x1 to 20x24, grids to 64x40, odd pitches, clips at any offset, all scroll fractions, short overscan rows, wide pairs, stale and future tile versions, partial tiles, region put, moved and removed, margin-only, tile-only and zero-damage frames, rebind with and without a size change, close and reopen. |
| Same, depth 32, 1,200 frames | Equal, alpha 255 everywhere. |
| Same, ASan and UBSan, 250 frames | Equal, no report. |
| Large targets: 32280x44, 25x32740, 2280x970 with a pitch over 65,535 pixels, 5120x1960 | Equal on the readable part (screen 4900x2600), full and sparse frame each. |
| Unmapped window, then mapped | Both frames PRESENTED within 0.02 s. Equal after the map. |
| Window destroyed while idle, then a frame on the dead window | One LOST each, no second one. A new window then works. Also clean under TSan. |
| Server stopped at a random moment of a flight, then close: 60 cycles release, 25 TSan | Worst close 0.007 s. Descriptors 12 before and after, memfd mappings 1 before and after. One real 3 s watchdog in each run gave one LOST. |
| Resize, rebind and close at random moments: 1,033 frames release, 600 TSan, 500 ASan | No report, no hang, no wrong pixel. |
| Three mutants: damage one row short, underline ignores inverse, overscan row ignored | All caught, at frames 3, 0 and 15. The model can see these faults. |
| Author's `raster_kernel_test`, `raster_test`, `raster_transport_test` (also `real-watchdog`), `law2_raster_test`, `os_test`, release | All exit 0. law2: 0 UI allocations. |

I did not run `make check`, the fuzzer or the full sanitizer lanes. All live runs were on Xvfb: no compositor, no real
display driver.

## Read and found sound

- Threads: every xcb call is on the owner. The UI takes `socket_lock` only to abort the socket, and the owner never holds
  it inside libxcb. The descriptor is unpublished before `xcb_disconnect`, so a late abort cannot hit a reused number.
- Wakes: the owner drains the wake before it reads the control state and the command, so no signal is lost. STOPPED to
  RUNNING needs no wake, because the next submit or close signals.
- Reuse: a flight ends only with the fence reply, the matching Idle and the matching Complete. Any other end drops the
  connection and the mapping, and the next connection gets a new memfd.
- Events: replies and events are both drained after either read, so neither can sit in libxcb while the owner sleeps.
- UI calls: no allocation, no X call and no wait in submit, event, bind or quiesce. The longest UI call against a hung
  server was 0.029 ms (M, one run on a busy box, only to show that nothing waits).

## MINOR

**m1. The notice ring is one short, and overflowing it aborts the editor** (`src/raster/raster.c:18-21`, ASSERT at `:349`).
The comment allows three notices and one LOST. Five can be queued:
1. The presentation connection drops while idle in epoch E: LOST(E).
2. The UI has not drained it and submits the first full frame of a staged rebind, epoch E+1. The owner reconnects and
   publishes three notices.
3. The connection drops again: LOST(E+1).

Shown by `drv ring`, which cuts the connection twice with `XKillClient`: `raster.c:349: ASSERT failed`, exit 134. MINOR
because it needs two cuts of that one connection while the server and the window live, with an undrained UI in between.
I found no ordinary cause: a dead server or window fails the reconnect, which gives two notices, not five. xkill picks
the window's client, which is another connection. The ASSERT still breaks the rule that timing must never fire one. Five
is the maximum, since E+2 cannot be submitted before E+1's terminal notice is consumed. Fix: capacity 8 (it must divide
2^32, as the counters wrap) and correct the comment.

**m2. After a loss, a hung server blocks the reconnect, and then neither LOST nor close comes** (`src/raster/raster.c:166`,
reached from `:394`). The accepted exception speaks of the first `xcb_connect`. The same wait exists on every reconnect,
where it is easier to reach: the server hangs for 3 s, the watchdog gives LOST, and the app rebinds and submits, as it
should. `drv reconn`: LOST after 3.003 s; the next frame has no notice after 5 s; `render_close` still returns WAIT after
3 s and finishes 0.001 s after SIGCONT. A backtrace shows the owner in `xcb_connect_to_fd`, in `poll` without a timeout.
UI calls keep returning at once, and nothing is lost. I rate it MINOR like the first connect, because cause and effect are
the same. The backlog entry should name both, and the app loop must not wait for close without a limit of its own.

**m3. The real watchdog test is in no lane** (`tests/raster_transport_test.c:328`). `real-watchdog` is the only case that
waits out the true 3 s deadline, and the only one where the server is stopped during a flight and the frame must end in
LOST. No Makefile rule passes the argument, so `make check` runs only the version with a shifted clock. It passes by hand.
Fix: run it in one lane, or drop it and say so.

**m4. The live pixel test never reaches the SSE2 path** (`tests/raster_test.c`, `tests/render_fixture.h`). Cells are 2x2,
so a covered run is at most two pixels and `ink` needs four (`src/raster/raster_kernel.c:33`). The kernel test and the
fuzzer do cover SSE2, and my larger scenes found no fault, so only the test's reach is short. A second cell size of 5 or
more pixels would close it.

## NIT

- n1. `docs/decisions/v2-4tr.4.md`, "Gates" and "Verification", still say that `make check` exits 2 on the symbol owner.
  4f681d20 changed that checker.
- n2. `raster_finish` (`tests/raster_fixture.h`) returns at the first LOST, so no test would notice a second one.
- n3. `memfd_create` without `MFD_NOEXEC_SEAL` (`src/os/os_posix.c`, `os_shared_map_create`) is refused where
  `vm.memfd_noexec` is 2. Open then gives CAPACITY. This box has 0.

I have no simplification to propose that would remove a meaningful number of lines.
