Bead v2-4tr.11, the X11 clipboard: CLIPBOARD and PRIMARY, copy and paste, and the hand-over at exit. It is the second half
of the X11 platform. Every copy, paste and middle click of the first trial goes through it.

Contract (signed; implement it, do not redesign it): docs/decisions/wave2-plat-spec.md, "Admission proof", "Transfer
ownership, deadlines and drag-and-drop" (without drag and drop, without Wayland), "Admission and service bounds", the
witness row "X selections", and errata PE1 to PE4. The calls are declared in src/plat/plat.h and today refuse:
plat_buf_new, plat_buf_bytes, plat_buf_release, plat_clip_set, plat_clip_request, plat_poll_reply, plat_cancel. Also
read: CLAUDE.md; A31, A32, A36 in docs/decisions/wave0-plan-amendments.md; src/plat/plat.c, plat_owner.h, src/x11/x11.c as
landed; docs/decisions/v2-4tr.3.md; the landing review docs/reviews/wave2-plat-window-landing-opus.md.

v1 (`git show main:<path>`): src/x11/clip.c, clip.h, tests/x11_clip_test.c, tests/x11_clip_review_test.c. It has served
Tobias daily, so its protocol behaviour (INCR, MULTIPLE, SAVE_TARGETS, Latin-1, timestamps) is evidence and a source of
parts. Do not carry: calls on the UI thread that read or write the connection, the private worker pool, the shared
last-drop pointer, malloc on completion.

Decided (coordinator, 2026-12-25):
- The window owner of src/x11 does all of it on its own connection. The UI moves sealed buffers and polls.
- New file src/x11/clip.{h,c}, included by x11.c only. What a Wayland backend would share (buffers, accounting,
  deadlines) goes to src/plat, no further than this bead needs. Build nothing for Wayland or drag and drop, but do not
  make the buffer type X11-specific.
- Buffer memory comes from os_vm_reserve or a base arena, never from malloc on the UI thread. A typing frame never waits
  for a copy: a large selection is filled off the typing path and moved by plat_clip_set in constant time.

What must be true, in the order that matters to a user:
1. Copy, then paste in another program, and the other way round, for text of 0 bytes to 64 MiB, byte for byte. NUL bytes
   and invalid UTF-8 survive a local copy and paste, and a wire transfer as UTF8_STRING.
2. PRIMARY and CLIPBOARD never influence each other. A middle click pastes PRIMARY or nothing.
3. Pasting our own selection does not go over the wire and gives the same bytes. A buffer someone still reads outlives a
   new copy.
4. Every request ends exactly once: result, empty success, timeout, refusal, cancelled or lost. OWNER_LOST comes once per
   publication that another program took.
5. A slow, silent, lying or vanished peer costs at most its own transfer: typing goes on, other transfers go on, at most
   256 KiB per owner turn, five seconds in total per exchange.
6. After closing the editor the text on CLIPBOARD is still there if a clipboard manager runs. A silent manager delays
   the exit by at most one second (the spec's exit handoff bound).
7. The stated caps hold: 64 MiB per payload, 128 MiB in all, the handle and cursor counts of the spec's table.

Acceptance, each a test, red first:
- Real Xvfb with a second X client written for the test: claim, fail, steal, per selection; read while confirming;
  replace while serving; stale and foreign replies; INCR at the threshold, at the cap and one byte above; MULTIPLE with
  bad pairs and at saturation; a peer that stops in the middle of INCR; a property with a false length or format.
- Exit with a manager that answers, one that is silent, and none.
- Buffers held across a replacement and released in reverse order; the accounting returns to zero after every case.
- A model test: random operations on both selections by the editor and two peers against a reference that knows who owns
  what and which bytes each read must give. At least 20,000 operations in the sanitizer lane, small sizes.
- xclip or xsel against the real thing, if one is installed on this machine; say if not. The test must not depend on it.
- Typing during a 64 MiB transfer: every key arrives in order. The law2 suite: the UI's clipboard calls allocate nothing.
- TSan with transfers, typing and plat_close at random moments. The window suites stay green.
- A fuzzer for the property decoders in the smoke lane, with v1's seeds if there are any.
- A bench: UI time of plat_clip_set at 64 MiB; key ingress to UI wake while a 64 MiB INCR runs, p50 and p99; exits 0.
- make check, make check-tsan and make fuzz-smoke exit 0 with CONTRACT_CHECK_DISPLAYS=:160-:165. Display tests use
  tests/x11_xvfb.h on displays :220 to :235, -noreset, stopped by PID. A missing Xvfb is a failure.

Files you own: src/x11/**, src/plat/**, tests/plat_*, tests/law2_plat_test.c, fuzz/x11_*, bench/plat_bench.c,
docs/decisions/v2-4tr.11.md. plat.h's declarations stay as they are. Shared files, additive lines only: Makefile,
tests/lanes.mk, tests/layer_L3_test.c, tools/README.md, tools/export-reservations.txt, tools/system-symbols.txt. Other workers
own src/raster and src/font, and one adds functions to src/os: do not touch those. If os lacks something, ask in the
report.

Size: the spec prices ICCCM without drops at 710 lines and the shared transfer pool at 335 (E). More needs a reason in the
decision file.

Work rules: red-green TDD, the smallest code that meets the contract, no speculative options. Commit wip steps on your
own branch, no push. No bd, no subagents. No rm -rf, no mktemp with a clean-up trap, nothing outside your checkout, HOME
and build under build/. At most make -j4. Total disk writes at most 2 GiB beyond the build. Never touch display :0 or its
clipboard, ~/.local/bin/sublimite or v1's profile. If a signed text is wrong or missing something, record the
counter-example, go on with the rest and put the question in your report.

Report: done and not done against the seven points, red and green evidence per acceptance line, exit codes, the bench
table, line counts, contract questions, branch, commit and checkout path.
