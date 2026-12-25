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
  normal return and cancellation. The process-group, spawn, pipe setup and
  poll imports are scoped to `font`. Stream reads and file I/O use `os`.

The `src/font/stb_truetype.h` alias points to the existing vendored header.
The lane runner's reduced fixture checkout copies `src/` and omits
`vendor/`. Its ordinary copy follows the alias and preserves the header
needed for the fixture's builds.

## Acceptance receipts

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

- A16 says that all bare default-text Extended_Pictographic characters have
  width one. The pinned L1 width calculation gives width two to twelve of
  them, including U+3030 WAVY DASH. Font preserves the span supplied in the
  signed key. The test records the discrepancies while checking presentation
  and comparisons for both spans. The width rule belongs to layout/L1.
- The interface passes presentation per key and lacks explicit per-face
  presentation metadata. The implementation uses the v1 monochrome
  U+1F600 coverage probe and successful whole-cluster GSUB as evidence.
  A text font can also cover U+1F600. This leaves an ambiguous projected
  choice for custom text faces with incidental emoji coverage.
- Exact family matching verifies the Fontconfig answer. A strong user
  substitution can shadow an installed exact family. The v1 library code
  used a second query without configuration substitution for that case.
  The signed helper contract gives no equivalent second-pass instruction.
- The v2 OS interface removed process spawning and reaping, and this
  bead's file scope excludes `src/os`. The implementation registers the
  v1 helper's process imports for `font`. The ownership of a shared OS
  process primitive remains a boundary question.
- The CPU benchmark samples fixed fixture grants. Worst-case CPU over the
  entire range of caller-supplied tile and work grants remains unverified.

## Inventory

The harvest's `gcc -x c -fpreprocessed -dD -E -P` nonblank count gives
2,579 lines of module C and headers, excluding the existing vendor-header
alias. This fits the signed 1,950 + 650 estimate. Embedded and atlas data
total 14,616 lines by the same method. The signed 14,495-line baseline
grows by 121 data lines for both tight marker spans at both sizes. The
two regeneration tools account for 158 further code lines with their
comments and blank lines excluded.
