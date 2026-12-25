# X11 window and input, landing review · v2-4tr.3

**Verdict: DO NOT LAND.** Three must-fixes, all in `src/x11`. The front door (`src/plat`), the close protocol and the os change held up under everything I ran.

Reviewed at 25558b22 (`git diff v2...25558b22`). The module and its tests were not edited. Drivers, patched copies and logs are under `build/review/` in the review checkout.

## Must-fix

### M1. A keyboard grab leaves a key repeating for ever, and the window stops knowing whether it has focus

`x11_focus_relevant` (`src/x11/input.c:248`) drops focus events of mode Grab, Ungrab **and** WhileGrabbed. The server reports a focus change that happens during a grab only as WhileGrabbed. A key released during a grab goes to the grabber, so this window never sees the release.

Run on a live Xvfb with real XTEST keys, a real `GrabKeyboard` and a real `SetInputFocus` (`build/review/grab.c`; the packets are listed by `fmodes.c`):

| Input | Expected | Actual |
|---|---|---|
| Hold `a`; another client grabs the keyboard; release `a`; ungrab | No repeat after the release | **79 REPEAT events in 3 s**, still running. The server says the key is up. |
| Then press and release `a` | PRESS, RELEASE | **RELEASE only**, the press is swallowed as a server repeat |
| Hold `a`; grab; release; focus moves to another window; ungrab | FOCUS false, no repeat | **No FOCUS event, 79 repeats in 3 s** into a window without focus |
| Focus comes back during a grab; hold a key for 1.5 s | FOCUS true, PRESS, repeats | **No FOCUS event, no repeats**. Blink stays off for the same reason. |

A window switcher or a global shortcut that grabs the keyboard makes this sequence. Holding Backspace while switching windows would go on deleting text. It breaks "Focus loss ends repeat" (brief, item 3). v1 has the same filter, so v1 is no evidence that it is right.

Smallest fix, tried in a scratch copy of `src/x11`:
- `x11_focus_relevant` returns false for modes 1 and 2 only. WhileGrabbed is a real focus change.
- On FocusOut with mode Grab for this window, call `x11_input_focus_reset` and emit no FOCUS event.

With those two lines the four rows give: 0 repeats; PRESS and RELEASE; FOCUS false and 0 repeats; FOCUS true and 33 repeats. The suite needs a test with a real grab. The present fixtures only send synthetic FocusIn/FocusOut with mode Normal.

### M2. The first smooth scroll after the pointer returns includes everything scrolled elsewhere

XI2 scroll valuators are running totals of the device. `x11_xi2_decode` (`src/x11/xi2.c:201`) subtracts the last total this window saw, and nothing resets it when the pointer leaves or enters.

| Input | Expected | Actual |
|---|---|---|
| Two notches here; pointer to another window; 30 notches there; pointer back; one notch here | One notch (`dy_q8` 256), or none for the first packet | **`dy_q8` = 7936, 31 notches** |

The same happens on the first entry after `plat_open`, because the seed is read at setup and the pointer may scroll elsewhere before it enters.

What was run and what was not: the pointer moves and the LEAVE are real. The scroll packets are XI2 packets injected at `xcb_poll_for_event`, as the author's fixture does, because Xvfb has no device with scroll axes (`build/review/pointer.c`). That a real device's total moves while the pointer is over another window is XI2 behaviour that I know but did not run. v1 has the same code.

Smallest fix (not tried): select EnterWindow, and on EnterNotify clear `last_ok` and `rem` on every axis. The first packet after entry then sets the base.

### M3. Element counts in server replies are trusted, so a bad reply reads past the heap block

libxcb sizes the block from `length` and does not check the element count against it.

| Reply | Result (ASan, `build/review/hostile.c`) |
|---|---|
| `RESOURCE_MANAGER` with `value_len` larger than the body | heap-buffer-overflow READ in `x11_xft_dpi`, `src/x11/display.c:144` |
| `GetScreenResourcesCurrent` with `num_outputs` larger than the body | heap-buffer-overflow READ in `mode_interval`, `src/x11/display.c:46` |

`workarea` and `cursor_setup` use the same property lengths. The counts were changed in the reply after libxcb returned it, which leaves the same bytes a server could have sent. Only a hostile or broken server does this, so it ranks last, but the review brief names it. No write out of bounds was found.

Smallest fix (not tried): in `property()`, return NULL when `value_len * format / 8 > length * 4`. In `probe_outputs`, check that crtcs, outputs, modes and names fit in `length * 4` before using them. libxcb's own iterators and xkbcommon-x11 trust the server in the same way; that is outside this bead.

## Test defects to fix in the same round

`plat_test` failed 5 of 150 runs with other lanes active. Both causes are in the test. The module's order was correct each time.

| Where | Failures | Cause | Reproduced |
|---|---:|---|---|
| `tests/plat_test.c:132` (`pressure`) | 4 | The owner can fill the queue again between the two dequeues at lines 114-115. `f_owner_idle(2)` is then already true, and the keymap change overtakes the 1 ms repeat. The queue correctly gives KEYMAP. | A 200 µs pause between the two dequeues: 25 of 25 give KEYMAP |
| `tests/plat_test.c:180` (`pointer`) | 1 | The window manager's message arrives before the owner returns the command slot, so BUSY is legal. | A 2 ms delay before `plat_owner_command_done`: 5 of 5 fail at line 180 |

Lines 187 and 188 submit after an observed effect in the same way.

## Backlog

- LEAVE is emitted for crossing modes Grab and Ungrab too, so a grabbing window manager can make hover flicker.
- With focus PointerRoot and no window manager, server repeats are dropped and ours are off, so a held key does not repeat.
- After a layout change with a key held, the next server repeat is delivered as a second PRESS (one extra, seen with `setxkbmap fr`).
- `ScreenChangeNotify` sizes are swapped by the server for 90° and 270°. They are used unswapped, only when no output answers.
- HUP ends the owner before unread packets are taken. LOST says so. 200 synced keys all arrived in 12 of 12 server kills.
- If the keymap load fails while the server is alive, the window is LOST. 640 keymap events from three writers did not cause it.
- `plat_open` on a stopped server waits without a bound. PE2 allows it.

## What I looked for and did not find

- **Shared fields.** `phase`, `setup`, `socket_*`, `geometry`, `seq`, `queue`, `paused`, `head`, `count`, `close`, `lost`, `commands`, `order`, `command_*` and `leased` are guarded by `lock`. `close_deadline` is used by the UI only. `target` and `binding` are written under the lock before a lease can be taken. `cfg`, `dispatch` and `incarnation` do not change after start.
- **Wakes.** The ordered wake is sent when the queue goes from empty to not empty, and again by every `plat_poll` that leaves something. The owner wake is sent for a returned credit, a command, close and unbind, and the owner checks all of them again between draining and waiting. I found no state with work queued and nobody woken.
- **Saturation.** At most one event follows the last credit, except motion plus wheel, which use the last credit and the paused cell. CLOSE and LOST have their own cells.
- **UI thread.** It never waits for X. The longest `plat_close` was 0.6 ms (TSan) and the longest `plat_window` 1.5 ms on a loaded machine. The owner makes round trips after open only for keymap, RandR, resources, desktop and work area changes. Keys wait behind those, the UI does not.
- **os.** The child's empty signal mask, the SIGPIPE block and `os_socket_abort` are correct as written. `os_run_capture` holds the only spawn in `src`.

## Runs

Suites, each run separately; the failures are the five above:

| Suite | Release | ASan + UBSan | TSan |
|---|---:|---:|---:|
| `plat_test` | 48/50 | 49/50 | 48/50 |
| `plat_input_test`, `plat_xi2_test`, `plat_xcursor_test` | 50/50 each | 50/50 each | not in that lane |
| `law2_plat_test` | 50/50 | | |

No data race was reported. The two TSan exits with 66 are the thread left by the test's `exit(1)` at line 132.

My drivers, all exit 0 unless listed under Must-fix:

| Driver | Build | Result |
|---|---|---|
| `stress` (random consumer, commands, resize, two closes, leases) | rel 40, san 30, tsan 25 rounds | 61,382 events, every sequence number and button in order, no lost wake, no lost command slot |
| `keys` (random XTEST keys at 200 Hz repeat, normal focus changes) | san, tsan | 5,472 keys, exact order, none after the last release |
| `blocked` (server stopped while the owner asks for display state, half with a lease) | rel 24, tsan 20 | Owner blocked in 43 of 44, longest close 1,005 ms, server still stopped at OK |
| `closer` (stopped or dead server × lease × full queue) | rel, tsan | 8 of 8 each; exactly one LOST on a dead server |
| `lease` (unbind on another thread against `plat_close`) | san 60, tsan 60 | clean |
| `layout` (us/de group, AltGr, dead key, caps, shift during repeat, layout change) | rel | correct, except the backlog note |
| `pointer` (drag to negative coordinates, core wheel, buttons 1 and 8) | rel | correct, no double count, except M2 |
| `cur` (Adwaita, four Bibata themes, default) | rel | 24 of 24 cursors loaded |
| Fuzzers `x11_input`, `xcursor`, 45 s each | fuzz | 719,018 and 2,497,466 runs, exit 0 |

`os_test` passed 10 of 10 in each of the three builds. `make check-lints` exits 0.

## Not checked

The full `make check`, `check-tsan` and `fuzz-smoke` (the coordinator runs them), the bench, a real window manager, a real touchpad, RandR rotation, XWayland, and X over TCP or ssh. No display outside Xvfb was touched.
