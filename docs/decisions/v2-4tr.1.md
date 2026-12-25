# v2-4tr.1 — font implementation

The signed six-function `font.h` is implemented in L3. The next bead owns
generation activation, pending cells, negative-key caching, and backend
publication. The baseline for this checkout was `f257904`.

## Implementation boundaries

- `font_bootstrap` selects static sheets at the two signed legacy pixel
  heights. `atlasbake` replays the pinned face-zero recipe independently of
  runtime preparation. It checks SHA-256, all pixel and marker bytes, the
  sheet geometry, and each ASCII metric. The embedded extent excludes the
  C string terminator.
- The face validator presents only verified ranges to the donor primitives.
  The CFF interpreter uses the actual lengths of its INDEX and DICT spans.
  It charges alias walks against eight table lengths, covering the five
  top-DICT scans, normal INDEX walks, and Private/FDSelect walks. Validated
  TrueType component trees use the pin's depth and component caps. The
  per-call donor assertion boundary is thread-local because stb's assertion
  callback has no userdata. Its allocation callback rewinds to the caller's
  entry mark after each outline.
- Preparation borrows the static sheet only for a matching face and sizing
  recipe. Other sheets are built in unpublished bank storage. S7's synthetic
  question mark occupies the ASCII slot and describes its ink bounds in the
  metric array. The wide marker has a transparent right half.
- Composition charges outlines, flattened points and shaping/expansion
  visits separately. The rasteriser receives the intersection of the
  signed-bearing glyph box and the destination cell. Scratch allocations use
  a view capped by the caller's byte grant. Printable coverage with zero
  bitmap bytes settles EMPTY. Compound coordinate transforms guard the
  conversion to donor vertices. GSUB uses immutable records and charges the
  work of a failed shaping attempt before trying projected art.
- Serialized BULK additions use an append-only face array. Each snapshot
  captures its own count. TTC indices can share immutable bytes, and exact
  face identity repeats spend zero persistent bytes. A resolver invocation
  tries one bounded Fontconfig answer per unresolved scalar and commits its
  new snapshot only after the key has coverage. Reply coverage is checked
  before spending the byte grant. The helper is physically reaped on both
  normal return and cancellation. After the landing review, process-group
  ownership, spawning, polling and reaping live in `os_run_capture`.

The `src/font/stb_truetype.h` alias points to the existing vendored header.
The lane runner's reduced fixture checkout copies `src/` and omits
`vendor/`. Its ordinary copy follows the alias and preserves the header
needed for the fixture's builds.

## Initial acceptance receipts

Run logs are under `build/font-receipts/` in the implementation checkout.

| Acceptance | Red receipt | Green receipt |
|---|---|---|
| Pinned bakes, digest, face index, metrics and all pixels | `01-red.log`, unresolved bootstrap API | `01-green.log`. `check-font-bakes` independently checks both recipes |
| sfnt/cmap/loca bounds, TTC index and CFF INDEXes | `02-red.log`, unresolved validator | `02-green.log`. `font_bounds_test` rejects out-of-range extents and accepts both plain and CID CFF seeds |
| Primary precedence, missing-family notice, changed bytes and sizing identity, arena rollback | `03-red.log`, unresolved prepare API | `03-green.log`. `font_selection_test` compares pinned and rebuilt sheets and checks one-byte scratch refusal |
| S7 marker, ASCII question slot and non-space EMPTY | `03-s7-red.log`, inkless question slot differs from marker | `04-green.log`. Both marker spans have ink, the synthetic slot matches its measured bounds, and a separate inkless printable glyph settles EMPTY |
| A16 presentation, joined emoji, RI, combining overlays and the Atomic key grants | `04-red.log`, unresolved compose API | `04-green.log` and the final sanitizer suites. The test enumerates 2,363 default-text pictographs and checks 82 against both overlapping faces. The GSUB fixture verifies exact glyphs and pixels for woman technologist and the Australian flag |
| System helper, ordered fallback, missing service and rollback | `05-red.log`, unresolved resolve API. `05-order-red.log`, shared TTC bytes exhausted. `05-coverage-red.log`, absent coverage misreported as capacity | `05-cancel-green.log`. Positions remain immutable across concurrent reads, TTC order survives a full byte grant, and the child is reaped after success and cancellation |
| Face and shaping fuzzers with v1 seeds | `06-fuzz-red.log`, smoke registry reports both missing corpora | `fuzz-smoke.final.log`. The corpus includes the embedded TTF and v1 plain/budget-exhausted/CID CFF seeds, plus the donor Noto GSUB extraction |
| Cold ASCII and composed-key bench | `06-bench-red.log`, missing archive link rule | `06-bench-final.log`. It reports CPU p50/p99, with the largest admitted fixture tile and the eight-outline fixture |

The final runs of `make check`, `make check-tsan`, and `make fuzz-smoke`
all exited 0 with `CONTRACT_CHECK_DISPLAYS=:150-:155`. They ran 41 sanitizer
binaries, 21 TSan suites, and 20 fuzz-smoke corpora. The harness reported
64 passing records.

The bench exited 0 on AC while the battery reported Charging, with a
one-minute load of 2.69 (M, `06-bench-final.log`). Each row uses 100
thread-CPU samples so the p99 rank has one observation above it.

| Workload | p50 | p99 | Maximum |
|---|---:|---:|---:|
| Cold ASCII sheet, 16 px | 473.5 µs | 698.7 µs | 761.6 µs |
| One composed key | 1.90 µs | 4.38 µs | 12.36 µs |
| Full double-cell tile, eight outlines | 3.80 µs | 4.76 µs | 7.65 µs |
| Full double-cell tile, RGI ZWJ | 7.54 µs | 11.89 µs | 22.16 µs |

## Contract questions

- The interface passes presentation per key and lacks explicit per-face
  presentation metadata. The implementation uses the v1 monochrome
  U+1F600 coverage probe and successful whole-cluster GSUB as evidence.
  A text font can also cover U+1F600. This leaves an ambiguous projected
  choice for custom text faces with incidental emoji coverage.
- Exact family matching verifies the Fontconfig answer. A strong user
  substitution can shadow an installed exact family. The v1 library code
  used a second query without configuration substitution for that case.
  The signed helper contract gives no equivalent second-pass instruction.
- The CPU benchmark samples fixed fixture grants. Worst-case CPU over the
  entire range of caller-supplied tile and work grants remains unverified.

## Initial inventory

The harvest's `gcc -x c -fpreprocessed -dD -E -P` nonblank count gives
2,579 lines of module C and headers, excluding the existing vendor-header
alias. This fits the signed 1,950 + 650 estimate. Embedded and atlas data
total 14,616 lines by the same method. The signed 14,495-line baseline
grows by 121 data lines for both tight marker spans at both sizes. The
two regeneration tools account for 158 further code lines with their
comments and blank lines excluded.


## Landing review send-back

The A16 erratum settles the cell width question. Font takes the span from
L1, including the twelve East Asian Wide default-text pictographs. The
presentation rule still chooses text for a bare pictograph.

| Item | Red | Green |
|---|---|---|
| M1 Child capture | `m1-red.log` records the real Fontconfig reply being discarded with ignored SIGCHLD. The OS witness failed to compile before the new API existed. | `os_test.green.log` covers inherited SIG_IGN and SA_NOCLDWAIT, a successful child exit and early stdout closure, no such program, stop by callback, a child ignoring TERM, and a grandchild holding the pipe past the deadline. The tests count descriptors and verify both reaps. `review-real.log` confirms the expected DejaVu Sans Mono pathname. |
| M2 Cmap sentinel | `font_selection_test.red.log` fails primary selection after changing the U+FFFF delta to 0x8001. | `font_selection_test.green.log` admits that delta and the 0xFFFF range offset. All three of the review's installed Rotis faces are admitted in `review-real.log`. Out-of-range glyphs settle as missing when looked up. |
| M3 CFF visits | `font_bounds_test.red.log` shows that a 65,535-glyph face needing 3,407,820 interpreter visits was accepted over its 3,246,496-visit ceiling. | `font_bounds_test.green.log` rejects that face with FONT_LIMIT and admits the companion witness with 3,211,215 visits below its 3,246,472 ceiling. The per-face grant covers every executed charstring and shared subroutine. The table parser retains its separate byte-walk bound. |
| M4 Text from colour fonts | `m4-red.log` shows U+1F600 U+FE0E settling EMPTY despite a later outline. | `font_system_test.green.log` verifies that the generated COLR face yields to the later outline for U+1F600 and retains priority for a glyph with an ordinary outline. |

These receipts live in `build/font-sendback/`. Child capture uses an
absolute deadline and a 50 ms cancellation poll ceiling, one quarter of
the review's 200 ms cancellation envelope. Pipe readiness wakes immediately.
The process-group leader stays waitable until cleanup, and the inherited
SIGCHLD disposition is normalized before spawn. The environment vector is
read under the OS spawn lock.

Removed the font module's process and pipe grants, its wait loop, the cmap
glyph enumeration, the unreachable cmap default and retry-count check, and
the redundant validation result check. Marker construction has one mutable
R8 view, and the identity header uses its v2 name. The guarded CFF
interpreter remains because stb's per-glyph cap cannot debit a face or
composition grant, and it lacks this path's coordinate and CID checks.

The font module went from 2,579 to 2,532 code lines. Its 14,616 data lines
are unchanged. The OS header and POSIX implementation add 123 code lines
under the same comment- and blank-stripped inventory method. Font-specific
grants remaining are `__longjmp_chk`, `__memmove_chk`, `_setjmp`, `sqrt`
and `strncasecmp`.

With `CONTRACT_CHECK_DISPLAYS=:150-:155` and at most four build jobs,
`make check`, `make check-tsan`, and `make fuzz-smoke` all exited 0.
The merged tree passed 42 sanitizer binaries, 22 TSan suites, 21
fuzzer corpora, and 64 harness records.

## Fix at the landing (coordinator)
The re-check of e707239e found that M4's fix asked every glyph of a colour face for ink, so NBSP, em space and narrow NBSP
counted as missing there (M5). The space separators (category Zs) and the blank braille pattern U+2800 are exempt: no ink
is their right picture. Test: color_blanks in tests/font_system_test.c, red first.
