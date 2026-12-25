Bead v2-4tr.3: the X11 half of plat, first part: window, keyboard, pointer, surface, event order, close. Clipboard is the
next bead (v2-4tr.11). Drag and drop, and Wayland, come after the first trial. Neither is part of this one.

Contract (signed; implement it, do not redesign it): docs/decisions/wave2-plat-spec.md. This bead implements plat.h and
plat_native.h with every declaration as written there. The clipboard calls and the Wayland paths return
PLAT_UNSUPPORTED, take nothing from the caller, and have a test that says so. Also read: CLAUDE.md; amendments A12, A31,
A32, A36; docs/decisions/v2-he7.22.md (only os enters the kernel); src/os/os.h; src/render/render_driver.h (the consumer
of the native target); mk/layers.mk.

Harvest from v1 with `git show main:<path>`: src/x11/{x11,input,xcursor,xi2,x11_posix}.c and their headers,
src/editor/display_size.c, the DPI functions of src/editor/runtime.h, tests/x11_{input,order,xi2,stall,activate,live,
xcursor,font_size}_test.c, tests/window_size_test.c, tests/x11_xvfb.h, tests/xcursor_*, fuzz/x11_input_fuzz.c,
fuzz/xcursor_fuzz.c. Take the translation, the XI2 valuator handling, compose, cursor and DPI logic. Do not carry the v1
main loop, the UI-thread connection, the callback dispatch, or anything that includes an app or editor header.

What must be true:
1. One dedicated thread owns the window connection and makes every xcb call on it. The UI thread reads only prepaid
   records: plat_poll makes no system call on the display, takes no lock that the owner holds during I/O, and never
   allocates.
2. Every key is one complete record: code, keysym, modifiers, action, inline text, ingress time. Order is exact. When
   the 256 ordinary credits are used up the owner stops reading; it drops nothing.
3. Focus loss ends repeat, compose and held buttons. A keymap change is ordered before the keys that follow it.
4. SURFACE comes before any input and carries pixels, DPI, work area and a fresh serial, also for a change of DPI alone.
   plat never merges snapshots.
5. CLOSE and LOST are latched once, also with a full queue. plat_close is repeated until OK and never waits on the
   server without a bound. The window's close button gives CLOSE; it does not end the process.
6. plat_native: bind, target_get, unbind for X11 (display name, window, visual, screen, depth, argb). The raster driver
   opens its own connection to that window. arm and poll are unsupported on X11 and ready_fd is -1, as the spec says.

Acceptance, each a test, red first:
- The spec's rows "Atomic translation and pressure", "Pointer input and activation" and the X11 part of "Surface",
  against a real Xvfb with input injected through XTEST or a test hook; say which, and why it is the same path.
- Fill to the last credit, then down, repeat, keymap change, focus-out, up, configure and close during a stalled
  consumer: the exact sequence arrives, one CLOSE, no repeat after the focus change, no split text.
- Dead keys, compose, cancelled compose, AltGr text, and a compose result over eight bytes (PLAT_TEXT_TOO_LONG).
- Kill the X server (your own Xvfb) while idle and while the queue is full: one LOST, and plat_close reaches OK.
- DPI: Xft.dpi, physical size, and the fallback to 96; plat_em_px at its limits.
- A law2 suite: plat_poll over a full queue allocates nothing on the calling thread. v2-ze1, which counts by thread, is
  being written now. Until it lands use the present guard with the owner idle, and say so in the report.
- TSan over the owner and UI pair, with a stress run of input against polling and close.
- Fuzzers for the input state machine and for cursor files, with the v1 seeds, in the smoke lane.
- A bench: ingress to UI wake for a key, ordinary and after 1 s idle; p50 and p99; exits 0.
- Display tests start their own Xvfb with an explicit number from :200 to :215 and -noreset, and stop it by PID. A
  missing Xvfb is a failure, not a skip.
- make check, make check-tsan and make fuzz-smoke exit 0 with CONTRACT_CHECK_DISPLAYS=:190-:195.

Files you own: src/plat/**, src/x11/**, tests/plat_*, tests/x11_*, tests/xcursor_*, tests/law2_plat_test.c, fuzz/x11_*,
fuzz/xcursor_*, bench/plat_bench.c, docs/decisions/v2-4tr.3.md. Shared files, additive lines only: Makefile, mk/*.mk,
tests/lanes.mk, tests/layer_L3_test.c, tools/README.md, tools/export-reservations.txt, tools/system-symbols.txt. The xcb
and xkbcommon imports need grants for x11; an import that enters the kernel does not get one: use os (os_thread, os_wake,
os_waitset, os_now_ns, os_env_get). If os lacks something, stop at that point and ask in the report. Another worker is
changing src/base and tests/law2_*.c: do not touch those. Touch nothing in src/font, src/layout, src/edit, src/journal,
src/file, src/app.

Size: the spec prices this part at about 2,000 lines (E: front door 260, ordering 460, X window and keyboard 700,
pointer and display 560). More than that needs a reason in the decision file.

Work rules: red-green TDD, the smallest code that meets the contract, no speculative options. Commit wip steps on your
own branch (no push). No bd. No rm -rf, no mktemp with a clean-up trap, nothing outside your checkout, HOME and build
under build/. At most make -j4. Total disk writes at most 2 GiB beyond the build. Never touch display :0,
~/.local/bin/sublimite or v1's profile. If a signed text is wrong or missing something, record the counter-example, go on
with the rest and put the question in your report.

Report: done and not done against the six points, red and green evidence per acceptance line, exit codes, line counts,
contract questions, branch, commit and checkout path.
