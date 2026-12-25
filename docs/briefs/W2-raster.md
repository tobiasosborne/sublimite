Bead v2-4tr.4, raster: the XShm presenter behind the render driver contract. It is the first backend that puts real
pixels in a window. Implement render_driver_xshm() in src/raster.

Contracts (signed; implement them, do not redesign them): src/render/render_driver.h, whole file, comments included;
src/render/render.h and render_types.h; docs/decisions/wave2-render-spec.md, Q4 to Q6, the lifecycle table and the
witnesses that name raster; docs/decisions/v2-jj1.md with its landing section (the notice rule); src/plat/plat_native.h
and errata PE1 to PE4 of docs/decisions/wave2-plat-spec.md. Also read: CLAUDE.md; A30, A31, A32, A36 in
docs/decisions/wave0-plan-amendments.md; src/render/render_null.c, the shortest complete driver; src/x11/x11.c for how
the window owner waits, shuts down and is freed from a stopped server.

v1 (`git show main:<path>`): src/raster/raster_kernel.c is to be harvested, scalar reference and SSE2 path.
src/raster/raster.c, tests/raster_test.c, tests/raster_scroll_test.c and fuzz/raster_fuzz.c are evidence and a source of
small parts. Do not carry: page and glyph tables, the caret-only call, the Wayland variant, metrics for the UI, the
UI-side submit and flush, strip jobs and fence jobs on the pool, SysV shared memory.

Decided (coordinator, 2026-12-25):
- One thread owns the presentation connection and draws. It is started in open with os_thread_start. It alone calls xcb:
  margins, regions, fences, Present, flush, teardown. The UI only calls the driver operations of render_driver.h, which
  never touch the connection.
- No worker pool in this bead. The owner draws all rows itself. Measure a full frame (acceptance below) and report it.
  Splitting rows over WORK_RASTER is a later step that the figure has to justify.
- Kernels: the scalar reference and one SSE2 path, equal pixel for pixel. No palette cache and no streaming path unless
  your own figure shows that a typing frame or the full frame needs it.
- Shared memory is a memfd passed with xcb_shm_attach_fd (MIT-SHM 1.2). It leaves nothing behind when the editor is
  killed. Only os may enter the kernel, so os gets one small pair of functions: create a shared, size-sealed mapping of
  n bytes and give its descriptor; release it. State their contract in os.h and test them in tests/os_test.c.
- A server without MIT-SHM 1.2, Present, Sync fences or a 32-bit-per-pixel TrueColor visual gives RENDER_UNSUPPORTED
  from open, with everything released. There is no slower fallback path in this bead.

What must be true:
1. Pixels. Exactly the integer rules in render_driver.h: coverage, inverse, underline, wide halves, Q8 scroll with the
   successor row, clip, margins in the background colour, then the fixed layers. Stale tile versions contribute no ink.
2. Damage. Only complete rows reach the server. A patch, a region-only, a margin-only, a tile-only and a zero-damage
   packet each leave the window equal to a full redraw of the same scene.
3. Evidence. ISSUED at the successful Present request; DEVICE_DONE at the matched server fence after the uploads;
   PRESENTED or DISCARDED only from the matching pixmap, window, serial and mode. Foreign, late and duplicate events do
   nothing. A frame's notices are withheld until its claim is released and RETIRE_FRAME would return OK.
4. Reuse. Neither the shared image nor the pixmap is written while the server may still read it.
5. Loss. A dead server, a failed request or missing evidence after the watchdog gives one LOST. A server that stops
   answering never blocks the UI thread, and STOP_EPOCH and close come to an end within a stated bound; os_socket_abort
   and erratum PE2 show the way. After a loss a new epoch works on the same window, if the window lives.
6. Lease. The plat_native_binding is bound by the caller and outlives the driver. The driver never destroys the window.

Acceptance, each a test, red first:
- Scalar against SSE2 and against an independent per-pixel model in the test: random scenes with wide cells, inverse,
  underline, cursor and selection attributes, empty and stale tiles, all Q8 offsets of one row, clips, fixed rows,
  regions, padding with sentinels around the target.
- On a real Xvfb through render.h and plat.h: random sequences of full and partial frames, each read back with
  xcb_get_image on the test's own connection and compared with a full redraw by the model.
- W0.9 finding 8: completions pending on the presentation connection, then margin, strip, region-only and cursor-only
  frames. A law2 suite with the live guard shows 0 allocations on the UI thread from offer to accepted submit, and
  prints the other threads' count.
- Events: discard before and after the fence, foreign serial, foreign window, duplicate, missing Present event
  (watchdog), through a link wrapper at the xcb event intake.
- Server stopped (SIGSTOP by PID, your own Xvfb) and server gone, while idle, while drawing, while waiting for the fence
  and during close. The UI's calls return at once; close reaches OK; no descriptor or mapping is left (count
  /proc/self/fd and /proc/self/maps lines before and after 100 open and close cycles).
- TSan over the UI and the owner with resizes, rebinds and closes at random moments.
- A fuzzer for the kernels over scene bytes, in the smoke lane, with v1's seeds where they still mean something.
- A bench: UI time of a submit; accepted to T4 and to T5 for one dirty row and for a full frame, at 1920x1200 and at
  3840x2160 (P: the sizes of a laptop panel and a 4K monitor); p50 and p99; exits 0. Target for the full frame: 5 ms
  (G3). Report a miss, do not chase it.
- make check, make check-tsan and make fuzz-smoke exit 0 with CONTRACT_CHECK_DISPLAYS=:190-:195. Display tests use the
  existing tests/x11_xvfb.h on displays :200 to :215, -noreset, stopped by PID. A missing Xvfb is a failure.

Files you own: src/raster/**, tests/raster_*, tests/law2_raster_test.c, fuzz/raster_*, bench/raster_bench.c,
docs/decisions/v2-4tr.4.md. Additive changes only: src/os/os.h, src/os/os_posix.c, tests/os_test.c (the shared mapping
pair), Makefile, tests/lanes.mk, tests/layer_L3_test.c, tools/README.md, tools/export-reservations.txt,
tools/system-symbols.txt. src/render, src/plat and src/x11 only to fix a fault, with its counter-example in the report.
Another worker owns src/font/font_async*: do not touch src/font.

Size: v1's kernel is 336 lines and its presenter 1,047 (M). Aim at 200 and 550 (E: one SSE2 path; no pool, Wayland or
UI-side half). More needs a reason in the decision file.

Work rules: red-green TDD, the smallest code that meets the contract, no speculative options. Commit wip steps on your
own branch, no push. No bd, no subagents. No rm -rf, no mktemp with a clean-up trap, nothing outside your checkout, HOME
and build under build/. At most make -j4. Total disk writes at most 2 GiB beyond the build. Never touch display :0,
~/.local/bin/sublimite or v1's profile. If a signed text is wrong or missing something, record the counter-example, go on
with the rest and put the question in your report.

Report: done and not done against the six points, red and green evidence per acceptance line, exit codes, the bench
table, line counts, contract questions, branch, commit and checkout path.
