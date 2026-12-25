# v2-4tr.4 · XShm presenter

The renderer takes the caller's X11 lease through the signed `render_driver_xshm` descriptor. It uses one owner thread,
one size-sealed memfd staging image and one retained server pixmap. The UI publishes and retracts render commands and
consumes typed notices. XCB stays on the presentation owner. STOP can call `os_socket_abort` on the pinned socket without
entering XCB. The caller still owns the lease and the window.

| Contract | Implementation |
|---|---|
| Pixels | One scalar reference and one SSE2 R8 resolve, with exact integer rounding. The scroll samples resolved RGB across source-row and overscan boundaries. Physical margins and untransformed cells outside the text clip are retained, and the opaque fixed RGB region wins last. Missing or older tile versions have no ink. |
| Damage | Common scene apply supplies the damage footprint. Raster paints its vertical interval as full client rows and sends them with one PutImage, or sends zero uploads for empty damage. The full retained pixmap is the Present source even after a discard. |
| Evidence | One COPY Present per accepted flight. The upload-order Sync fence is triggered after PutImage, awaited, then queried on the same connection. The matched query reply records T5. Complete authenticates extension, observer, window, serial, kind and mode. Idle additionally authenticates the pixmap. A zero target MSC imposes no numerical constraint on the server's reported MSC. The protocol does not identify a clock domain for UST, so this backend emits untimed PRESENTED. All notices become visible after the command claim is released. |
| Reuse | A successful flight waits for both the matched triggered fence and matched Present Idle. Those separately release the shared image and server pixmap. An abandoned connection loses access to both local resources. If a stopped server still owns the shared file, recovery uses a fresh anonymous file, never that backing. |
| Loss | One LOST for the failed live epoch, after matched request errors, disconnect or an expired native obligation. Established-socket STOP aborts the pinned transport immediately and waits for physical owner release. The Xvfb close cases enforce the signed one-second exit handoff (G, PE2). A later full frame reconnects and reinstalls the atlas. The pre-socket handshake exception is below. |
| Lease | The native binding outlives render close. The renderer never maps, destroys or changes geometry of the leased window. Its StructureNotify selection and Present observer belong to its own connection. |

The memfd API is `os_shared_map_create` / `os_shared_map_release`. Linux prepays the extent through fallocate and seals
growth, shrinkage and further seal changes. The returned descriptor has separate ownership from the mapping. XCB consumes
the descriptor for AttachFd. At setup raster validates the fixed extension replies and bounds the variable visual setup
counts by the bytes in the setup. It requires MIT-SHM 1.2, Present, Sync 3.1 fences and a 32-bpp TrueColor visual with the
native RGB8 masks used by the window. It stores the declared pitch when SHM can express it as a 16-bit pixel count. For
other legal declared pitches, it stages into a tight native view within the same prepaid byte limit. The supported masks
permit direct integer RGB readback. A wider color visual would need a separate pixel-encoding decision.

An initially triggered device fence is required. Sync ResetFence returns BadMatch on an untriggered fence, which the
first live test observed. AwaitFence before QueryFence provides a real trigger witness even if X delays the trigger to
wait for rendering. There are no UI X calls, worker pool, palette cache or streaming variant. Production source is
542 lines in the driver and 143 in the kernel (M, `wc -l` on the bead sources).

## Gates and open questions

- `make check` returns 2 in `check-symbols`. The required public spelling and source module are explicit in the signed
  render spec. `tools/check_symbols.py` currently classifies `render_driver_xshm` as a render-owned definition and rejects
  the raster archive member. The exhibit is `build/raster-make-check.log`. The window factory encountered the equivalent
  conflict for `plat_open` and has a narrow exception. The scope of this bead does not include editing that checker.
- A cold `xcb_connect` can block before libxcb exposes its descriptor. If the server is stopped after the window lease is
  bound and before raster connects, opening returns WAIT and a subsequent close still returns WAIT at the one-second
  handoff. Resuming Xvfb makes close complete. `build/raster-repro/opening_stop.c` reproduces this with a real SIGSTOP,
  and `build/raster-opening-stop.log` records it. The same setup interval exists on reconnect. PE2 explicitly permits
  the window's cold open to wait, but the raster brief also asks for bounded STOP. Achieving that bound in this interval
  requires a cancellable authenticated X connection setup that can publish a pinned descriptor before the setup reply.
- The tests cover the standard Xvfb visual and the absence of the required SHM version. Other native TrueColor mask
  layouts, authenticated remote X transports and compositor-specific Present behavior were outside the live tests.

## Measurement

Release build on AC, BAT0 Not charging, load1 2.24 to 2.67 (M, from `raster_bench`). Each row summarizes 100 identical-size
samples (P, minimum for a whole-percent empirical p99) after initial provisioning. Time is microseconds, p50/p99.
The 640×480 Xvfb display clips the visible copy. Client, staging and pixmap dimensions are the full sizes listed.
“Accepted” is the first UI timestamp after submit returned, so the owner can already be runnable. The bench writes only
stdout and exited 0.

| Client | Damage | UI submit | Accepted → T4 | Accepted → T5 |
|---|---|---:|---:|---:|
| 1920×1200 | One row | 6.361 / 11.053 | 123.012 / 219.947 | 263.914 / 369.996 |
| 1920×1200 | Full | 86.281 / 103.559 | 5320.158 / 5707.463 | 6852.112 / 7323.535 |
| 3840×2160 | One row | 7.901 / 13.131 | 208.505 / 267.562 | 309.745 / 424.971 |
| 3840×2160 | Full | 305.849 / 361.149 | 20954.959 / 23922.782 | 26360.802 / 30182.401 |

Both full-frame results miss the signed 5 ms G3 target. The bead keeps row work on the single owner.

## Verification

The starting commit was `4dcdddf4` and the window handoff merged at `824298a5`. The branch is
`t3/xshm-render-presenter`. Build output and diagnostics are under `build/` in this checkout.

| Acceptance witness | Red evidence | Green evidence |
|---|---|---|
| Shared size-sealed mapping | `os_test.c` initially failed to compile because the OS types and functions were absent (2). | Shared writes are visible via the fd, shrink and grow fail with EPERM, and the mapping survives descriptor close. Release passed 100/100 repetitions. ASan and TSan exercised the case in their lanes. |
| Scalar, SSE2 and per-pixel Q8 | Initial kernel test failed to link without `raster_draw_row` (2). | Kernel parity and model test check margins, fixed rows, wide pairs, stale versions, underline and both ends of the padded target. |
| Live full and sparse readback | Live test initially failed to link without the factory (2). Its first native request failed with BadMatch on ResetFence. A scratch build dropping sparse SHM uploads failed the image comparison (134). | Model readback passed 100/100 through release, ASan/UBSan and TSan. The run exercises retained cursor/strip, margin, region, tile-only, clip and zero-damage updates, then resizes, rebinds and closes during randomized flights. |
| Law 2 | The guard is required active, and the suite holds an actual native completion while the UI attempts a BUSY submit. | 100/100 runs. `make check-law2` reported 0 UI allocations and 26 other-thread allocations (M, one lane run). |
| Present identity, order and watchdog | A scratch build with no serial/window validation accepted a foreign skip and failed the expected notice assertion (134). | Foreign serial/window/observer, duplicate and short event, both discard orders, malformed fence reply and failed request passed. Suppressed Present and a stopped server also hit the real three-second watchdog. Both recovered on the same window. |
| Stop, server death and resource release | The pre-socket handshake reproducer still exceeds the exit bound, as noted above. | Transport suite passed 100/100 through release, ASan/UBSan and TSan. Established close returned in under the asserted one-second bound in the tested phases. The release resource check saw 108 map lines and 14 fd entries before and after each 100-cycle run, with zero leaked shared mappings. |
| TSan, fuzz and bench | Full-frame benchmark misses G3. | `make check-tsan` 0, 25 suites. `make fuzz-smoke` 0, 25 fuzzers. The kernel seeds adapt donor cell/coverage cases because main has no checked-in raster corpus. The bench exit was 0. |

`make all`, `make check-layers`, `make check-law2` and `make check-contract` each exited 0.
The latter used `CONTRACT_CHECK_DISPLAYS=:190-:195` and recorded 64 passing results. The native suites use the existing
Xvfb fixture on its reserved :200–:215 range, with `-noreset`. `make check` exited 2 on the symbol ownership diagnostic.
The standalone `make check-san` exited 2 at the existing platform repeat-order assertion in `tests/plat_test.c:132`,
the pressure case documented in the platform landing review. Direct raster ASan runs passed during repetition.

The initial repeat pass exposed two test fixture assumptions. Resize can return a legal discard, so the resize stress
accepts either outcome and readback waits for a displayed picture. Killing Xvfb with SIGKILL left socket files in the
fixture's reserved range. The server-gone test now terminates its Xvfb by PID with SIGTERM and waits for process exit,
which tests the connection failure and lets Xvfb clean up its socket.
