# v2-4tr.3 — X11 window and input

The two public headers follow the signed platform declarations. The X11 owner
opens, uses and disconnects the window connection. The UI polls prepaid
records and submits copied window commands. A mutex publishes queue state,
geometry IDs and command values. The owner releases it before calling XCB
or waiting. OS wakes separately cover ordered intake, owner commands and
credits, and close progress.

The producer assigns sequence and geometry together under the same mutex.
An XI2 packet can emit motion and wheel. With one credit left, the second
record occupies the paused cell. A dequeue moves the paused cell into the
credit it releases. The consumer compares the ordinary head with the close
and loss cells. The owner removes ordinary read interest at saturation and
keeps error and hangup readiness. A lease holds the window through native
retirement. The owner withdraws the descriptor before XCB disconnect. On deadline,
PE2 lets the UI shut down the pinned socket to interrupt a blocked owner. The process-wide atomic incarnation counter prevents IDs
on different windows from aliasing. Both ordinary credits and reserved
terminal cells use the signed capacity and envelope bounds.

The owner selects detectable XKB repeat, translates core key packets and
emits its own due repeat after draining physical packets. It filters XKB
notifications to the core keyboard. On Xvfb a single ChangeKeyboardMapping
produced notifications from the core device and two slaves (M, pressure
fixture). The core notification orders a reload before further translation.
Compose, timestamp mapping, XI2 valuators, resource DPI, cursor decoding and
theme inheritance come from v1. Cursor lookup uses OS files and base arenas.
The donor resource stage bounds each cursor file and the inheritance walk
at 512 KiB (G). Built-in cursor glyphs cover absent themes. ARGB targets are
identified by their server Render format. Window class and the default
legacy title use the v2 application identity.

## Acceptance and evidence

Tests use private Xvfb instances on the brief's :200–:215 range, with
`-noreset` and PID-owned cleanup. Missing Xvfb fails the fixture. The X
server delivers synthetic core SendEvent packets to the same XCB owner and
translator used for physical input. The pointer suite replaces a marker
from that connection with XCB-layout XI2 bytes, including DeviceChanged,
smooth motion and emulated wheel. Core SendEvent carries 32 bytes (P).
The bench injects key presses and releases with XTEST.

| Brief item | Evidence |
|---|---|
| 1. Exclusive off-UI XCB owner | Public fixtures drive the owner. The release guard records 0 UI allocations and 512 owner allocations (M, `law2_plat_test`) while the owner refills the FIFO. The initial fixture parked the owner for the global guard. The merged v2-ze1 guard counts each side during traffic. |
| 2. Atomic translation and pressure | `plat_test` verifies consecutive sequences and the exact down, repeat, keymap, focus-out, up, configure and close order after saturation, including modifiers and inline key text. The saturated disconnect also covers a motion consuming the last credit, a paused wheel and a reserved LOST. |
| 3. Focus and keymap | The pressure fixture sees no repeat after focus-out. `plat_input_test` covers dead keys, committed and cancelled compose, swallowed releases, AltGr, overlength, focus reset and timestamp wrap. The full-queue history fixtures cover PE1 with one change and with a superseded value. |
| 4. Surfaces | The live suite covers SURFACE first, work area, physical DPI, Xft-only DPI, exact resize snapshots, serials and negative click coordinates. The input unit test covers the 96 fallback and the PE4 XWayland default. The surface fixture covers em rounding and clamping. |
| 5. Terminal events and close | Two WM close messages yield one CLOSE. Idle and saturated disconnect each produce one LOST. Close reaches OK after disconnect, lease release and two stopped-server cases. An orderly close at the deadline keeps the healthy window while a render lease is outstanding. The deadline-overlap fixture reuses the X socket's descriptor before close observes retirement and verifies the replacement can still send and receive. The default TSan suite runs these fixtures plus a real X input sender racing UI polling and close. |
| 6. X11 target | The separate fixture connection resolves the window, visual, screen and drawable depth and observes the window preserved by its lease. X11 native arm and poll return UNSUPPORTED, and native readiness is -1. Explicit Wayland, AUTO selection and clipboard refusal are covered. |

The initial release fixture builds exited 2 with undefined platform calls.
The XKB/XI2 and cursor builds exited 2 with missing adapter headers. The
first live pressure run exited 1 after the second keymap event. Filtering
MapNotify to the core keyboard made that exact sequence pass. The smoke
inventory exited 2 for missing seed corpora. The v1 Git tree has the fuzzers
and embedded fixtures, which supplied the committed smoke seeds.

## Follow-up rulings and red-to-green results

| Item | Red | Green |
|---|---|---|
| PE1 history | Before the errata the two-change probes showed that the intervening key arrived as `a` after the server superseded `z`, and the click saw 96 DPI after 144 was superseded. With the new assertions the keymap sequence already passed. The DPI case exited 1 because both unchanged-value notifications were suppressed. | The default live suite sees one ordered observation for every relevant notification. Two changes yield the server's final map and DPI. A single change followed by a key or click through a saturated queue yields the changed map or DPI. Click coordinates stay unchanged. |
| PE2 bounded close | The stopped-property fixture exited 1 with close still BUSY. A test binary wrapping `os_socket_abort` as a no-op exited 1 with the stopped-keymap loader. | Both default fixtures reach OK before resuming the Xvfb PID, in release and TSan. The closing call at or after the one-second deadline shuts down the connection once through OS. |
| PE2 descriptor reuse | A test binary with the owner's socket withdrawal removed exited 1 because shutdown reached the replacement socket and its send failed. The healthy-lease case exited 1 when withdrawal followed the lease wait. | The owner withdraws the descriptor after leaving native I/O and before waiting on a lease. The closer wins shutdown only from the open state and keeps the lock through the OS call. The default fixture closes the owner FD, reuses that number and tests exactly the deadline using an injected clock. The replacement round-trips a byte. |
| SIGPIPE | `os_test` exited 141 when an OS-created thread wrote to a pipe without readers under the default SIGPIPE disposition. | The OS trampoline blocks SIGPIPE before entering the callback. The same write returns EPIPE, and the suite exits 0. |
| PE3 factory | The prefix fixture exited 1 for the valid `plat_factory/plat_open` combination before the exception. | The sole exemption associates `plat_open` with `plat_factory`. The lint fixtures reject `plat_window` in the factory, reject `plat_open` in x11, and forbid a factory-private include from L5. |
| C heap release grant | The symbol audit rejected `free` in all three XCB consumers. | The x11 scope can free XCB-owned replies, errors and events. The audit passes with the existing allocator restrictions. |
| Product environments and PE4 | Isolation exited 1 on nine product reads, including the former XWayland scale override. | The audit accepts the eight allowed display, locale and cursor inputs. `EDIT_DISPLAY_SCALE` is absent, and the XWayland fixture with physical dimensions uses 96 DPI in the absence of Xft.dpi. |
| Bench split | The earlier bench had only the aggregate mapped-ingress figure. | The release benchmark exits 0 and prints XTEST delivery, owner wake and service, and UI handoff intervals. |

The lane inventory's sorted-order fixture names `work_test.c` as its
last suite. It exited 2 with the new decoder tests listed after it under
X11 and Xcursor names. Moving the decoder suites to `tests/plat_*` kept
the suites in the default lanes and preserved the fixture's test shape.

## Final gates

With `CONTRACT_CHECK_DISPLAYS=:190-:195`, `make -j4 check`,
`make -j4 check-tsan` and `make -j4 fuzz-smoke` each exited 0.
The combined check passed 14 dependency fixtures, the factory exception
fixture, 31 lane fixtures, 6 isolated layer links, 40 sanitizer binaries,
12 release allocation-guard suites and 64 contract harness outcomes.
TSan passed 17 threaded suites, including both stopped-server paths and
the descriptor-reuse and healthy-lease cases. Fuzz smoke replayed 21
committed corpora.

## Latency

M, AC online and BAT0 Not charging, starting load 2.91/4.13/5.17.
The idle sampling overlapped build and test activity. Each scenario uses 100 samples (E, 99th rank leaves one sample above it).
Values are in microseconds. The split uses a measured socket-ready timestamp
and an event-publication attempt timestamp, both recorded by bench-only
link wraps. Every sample had a socket wake in the measured interval.

| Interval | Ordinary p50 / p99 | After one second idle p50 / p99 |
|---|---:|---:|
| Mapped native ingress to observed UI wake | 488.975 / 952.678 | 621.045 / 1,104.406 |
| XTEST submit to owner handoff | 18.096 / 22.488 | 187.213 / 2,831.119 |
| XTEST submit to X server event, estimated | 0 / 18.304 | 0 / 2,678.586 |
| X server event to owner wake, estimated | 14.887 / 17.727 | 155.441 / 482.994 |
| Owner wake to handoff | 3.129 / 4.184 | 22.951 / 34.070 |
| Handoff to UI wake | 4.271 / 5.074 | 32.803 / 170.204 |

The X timestamp advances in one-millisecond ticks (P). The estimated
server boundary projects that mapped timestamp into the measured interval
from XTEST submission to owner readiness. A zero estimate means the stamp
falls at or before submission at that resolution. Such a sample gives a
bound on the server step. The ordinary mapped-ingress percentile mainly
reflects that granularity. After idle, the measured XTEST-to-owner interval
also includes server delivery and wake scheduling, with a long upper tail
ahead of translation. The ordinary key path has one native readiness wait
when idle, then completes XCB packet retrieval, local XKB translation and
publication in that owner turn.

The benchmark writes no data files. Smoke replays the committed fixtures
with `-runs=0`. The cursor inheritance suite uses under 300 B of fixture
payload under `build/` (P, one ≤256 B cursor and one short inheritance line).

The final platform implementation has 2,199 comment-free nonblank production
lines (M, C and header files only), including 552 in plat, 1,622 in x11 and
25 in plat_factory. It has 2,438 physical lines in the same perimeter.
The 199 lines above the signed estimate cover bounded cursor lookup, glyph
fallback, Render visual verification, per-command credit retirement and
the PE2 socket lifetime and PE3 factory. OS adds 22 source and header lines
outside the platform budget.

## At the landing (coordinator)
Font discovery (v2-4tr.1) landed first and starts `fc-match` with `os_run_capture` from a worker. With this bead every
`os` thread blocks SIGPIPE, and a child inherits the mask of the thread that starts it. `os_run_capture` therefore gives
the child an empty mask. Test: `capture_signal_mask` in `tests/os_test.c`, red first.
