Bead v2-4tr.3, X11 window: answers to the open questions in docs/decisions/v2-4tr.3.md, and what remains. This is not the
landing review; that follows. First `git merge v2`. The rulings are errata PE1 to PE4 at the end of
docs/decisions/wave2-plat-spec.md. Read them first.

1. PE1. Turn history-keymap and history-dpi into tests of the amended rule, and run them in the default suite: one ordered
   event per notification, consecutive sequences, the final map and the final DPI equal the server's, the click keeps its
   pixel position. Add the case that must still be exact: one change, then keys, with a full queue.
2. PE2. Add `void os_socket_abort(int fd)` to os: shutdown(2) in both directions, callable from any thread, no effect on a
   descriptor that is already closed at the peer. The owner publishes the descriptor under the lock after connecting and
   withdraws it under the lock before xcb_disconnect, so a close can never hit a reused number. stalled-close becomes
   green, joins the default suite, and checks that the server is still stopped when plat_close returns OK. Also run it
   with the owner blocked in the keymap loader.
3. SIGPIPE. libxcb writes with writev. If the server dies between its poll and its write, the signal ends the editor. In
   os, every thread that os_thread_start starts blocks SIGPIPE. Test: a write to a pipe without a reader, from such a
   thread, gives an error and the process lives. State it in os.h.
4. PE3. New module src/plat_factory with plat_open and nothing else. Add it to mk/layers.mk and to INTRA_RULES
   ("x11,wayland < plat_factory"), to PLAN_V2.md §2 in the L3 order, and name plat_open in check_symbols.py as the one
   exception, with a lint fixture that shows the rule still rejects any other foreign symbol. L5 must not include
   anything of plat_factory: plat_open stays declared in plat.h.
5. free. You may grant `free` to x11 in tools/system-symbols.txt, with the reason that XCB returns replies and events on
   the C heap. malloc, calloc and realloc stay refused.
6. Environment. Add DISPLAY, WAYLAND_DISPLAY, WAYLAND_SOCKET, LC_ALL, LC_CTYPE, LANG, XCURSOR_THEME and XCURSOR_SIZE to
   PRODUCT_ENV in tools/check_isolation.py with a comment that says what each is for. Remove EDIT_DISPLAY_SCALE (PE4).
7. The bench: p50 0.44 ms and p99 0.97 ms from ingress to UI wake is a large part of G1's 1 ms and 2 ms. Say where the
   time goes, as measured: XTEST's delivery by the server, the owner's wake, the UI's wake. If the owner makes a round
   trip or a wait that a key does not need, remove it. Do not tune beyond that; record the split.

You may now change, additively: src/os/os.h, src/os/os_posix.c, tests/os_test.c, tools/check_symbols.py,
tools/check_isolation.py, tools/check_dag.py, mk/layers.mk, tests/lint/**, docs/PLAN_V2.md §2 (one line). The font worker is
adding a different function to os at the same time: keep your section small and separate. Everything else as in
docs/briefs/W2-plat-window.md, with the same work rules and caps.

Acceptance: a red and a green run per item; every plat test in the default suite; make check, make check-tsan and make
fuzz-smoke exit 0 with CONTRACT_CHECK_DISPLAYS=:190-:195. Update docs/decisions/v2-4tr.3.md: the open questions section
becomes what was decided. Report as before.
