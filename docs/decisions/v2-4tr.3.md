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
retirement. XCB disconnect releases the native resources without an explicit
server round trip. The process-wide atomic incarnation counter prevents IDs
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
from that connection with the XCB-layout XI2 bytes, including DeviceChanged,
smooth motion and emulated wheel. Core SendEvent can carry only 32 bytes
(P). The bench injects key presses and releases with XTEST.

| Brief item | Evidence |
|---|---|
| 1. Exclusive off-UI XCB owner | Public fixtures drive the owner. The release guard records 0 UI allocations and 512 owner allocations (M, `law2_plat_test`) while the owner refills the FIFO. The initial global-guard fixture parked the owner before v2-ze1 landed, then the fixture moved to the per-thread guard. |
| 2. Atomic translation and pressure | `plat_test pressure` verifies consecutive sequences and the exact down, repeat, keymap, focus-out, up, configure and close order after queue saturation, with modifiers and inline key text. `plat_test lost` also covers a motion consuming the last credit, a paused wheel and a reserved LOST. |
| 3. Focus and keymap | The pressure fixture sees no repeat after focus-out. `x11_input_test` covers dead keys, committed and cancelled compose, swallowed releases, AltGr, overlength, focus reset and timestamp wrap. See the historical keymap question below. |
| 4. Surfaces | `plat_test surface` covers SURFACE first, work area, physical DPI, Xft-only DPI, exact resize snapshots, serials and negative click coordinates. `x11_input_test` covers 96 and XWayland scale. Em rounding and clamping are covered in the surface fixture. See the historical DPI question below. |
| 5. Terminal events and close | Pressure sends two WM close messages and receives one CLOSE. Idle and saturated disconnect each produce one LOST. Close reaches OK after disconnect and after a presentation lease retires. The stalled-server case remains red. |
| 6. X11 target | The surface fixture checks the display name, window, visual, screen, drawable depth, geometry validation and lease. The fixture's separate connection resolves the window while a lease keeps close BUSY. Native arm and poll return UNSUPPORTED and native readiness is -1. Explicit Wayland, AUTO selection and clipboard refusal are covered by `plat_test unsupported`. |

Initial release fixture builds exited 2 with undefined platform entry points.
The XKB/XI2 and cursor builds exited 2 with missing donor adapter headers.
The initial live pressure fixture then exited 1 after the second keymap
event. Filtering the notifications to the core keyboard made that exact
sequence pass. Smoke inventory exited 2 for missing seed corpora before
the seeds were added. The v1 Git tree has the fuzzers and embedded X11 and
cursor fixtures. The smoke seeds are derived from those fixtures.
The bench initially exited 2 at link before its rule and exited 1 when
it assumed every ready wake immediately had a key. It now rechecks and
measures the wake paired to the delivered press.

The bench printed the following numbers and exited 0 (M, AC online and
BAT0 Charging, starting load 3.94/8.13/7.93). The empirical ranks use
100 samples per scenario (E, 99th rank leaves one sample above it).
The interval is native ingress to observed UI wake.

| XTEST scenario | p50 | p99 |
|---|---:|---:|
| Ordinary | 444,353 ns | 966,741 ns |
| First press after one second idle | 599,018 ns | 1,113,039 ns |

The benchmark writes no data files. Smoke replays the committed fixtures
with `-runs=0`. The cursor inheritance suite uses under 300 B of fixture
payload under `build/` (P, one ≤256 B cursor and one short inheritance line).

## Lane results

With `CONTRACT_CHECK_DISPLAYS=:190-:195`, `make -j4 all`,
`check-tsan` (17 suites), `fuzz-smoke` (21 fuzzers), `check-san`
(40 suites), `check-law2` (12 suites), `check-layers`,
`check-includes` and the standalone `check-contract` each exited 0. TSan ran the same saturated
intake and disconnect cases plus an input sender racing UI polling and
close. `make -j4 check` exited 2 at the symbol audit. Standalone isolation
exited 1 on nine product-environment reads. The three explicitly selected
contract reproductions below each exited 1 after cleaning up their Xvfb.

## Open contract and integration questions

- **Bounded interruption of X I/O.** `plat_test stalled-close` stops its
  Xvfb just before a real GetProperty reply wait. Close returns BUSY after
  the signed one-second handoff interval. Resuming the same PID lets it
  reach OK. The UI call returns promptly. Libxcb requests and the
  xkbcommon-X11 map loader can wait inside the owner. The landed OS API
  has no operation to shut down or interrupt that connection while the
  owner is blocked inside those libraries. A full local socket reports
  HUP on disconnect. The current OS wait set ties TCP half-close interest
  to input readiness, which also needs consideration for remote displays.
  Which OS cancellation and supervision seam should own the deadline?
- **Historical keyboard state.** `plat_test history-keymap` fills the FIFO,
  changes keycode 38 to Z, sends its press, and restores A before returning
  credits. The ordered MapNotify marks a change but carries no historical
  keymap bytes. A later GetMap sees A, so the intervening key comes out
  as A (M). The one-change pressure case is green. What should the
  contract require when the native server has already superseded the map?
- **Historical surface state.** `plat_test history-dpi` fills the FIFO,
  changes Xft.dpi from 96 to 144, sends a click, and restores 96 before
  returning credits. PropertyNotify carries the atom and time. The later
  GetProperty sees 96, and the click arrives without the 144 snapshot (M).
  Each observed coherent snapshot is published independently. What rule
  should govern intermediate metadata values absent from the X event?
- **Factory, ownership and environment checks.** The signed API requires
  `plat_open` and the landed DAG orders plat below x11. The factory has
  to select a linked X11 implementation while preserving that edge.
  The current X11 leaf definition is rejected by the prefix check. Which
  factory placement should the architecture permit? Libxcb's event and
  reply buffers require the C allocator's `free`. The OS API has no
  matching foreign-allocation release entry point, and the brief forbids
  a kernel-capable import grant. Which boundary should release these
  library-owned buffers? The isolation allowlist also needs the product's
  display, locale, cursor and XWayland scale inputs listed explicitly.
  The two checker files and OS are outside this bead's write scope.

The implementation has 2,158 comment-free nonblank production lines
(M, C and header files only), including 521 in plat and 1,637 in x11.
It is 158 lines over the signed 2,000-line estimate. The X11 side also
contains bounded cursor file lookup, a glyph fallback, Render visual
verification and the per-command credit lifecycle.
