# v2-4tr.2 · Runtime glyph ownership

The checkout started at `5f4b486f`. The shipped L3 interface is the signed
twelve-function header. All calls are serialized on the UI. The owner and
pool stay paired through final close. Dispatch uses the existing real pool
and mailbox protocol.

## Storage and service

- The printable ASCII range starts at slot zero in code order. The two
  span-specific markers follow, then the reserved runtime slots. Sheet and
  marker versions are one within their generation. Inkless ASCII has a
  zero ink pair. A renderer binding still includes its blank printable
  descriptor, constructed from `font_async_sheet`.
- Open prepays both banks, one foreground scratch region, and two copies
  of the selection settings. `bank_bytes` includes the index, runtime
  entries, tile bytes and the family's storage for one bank.
  `service_bytes` covers the full arena reservation, including both banks
  and worst entry alignment. `source_bytes` prices the caller's live-cell
  spans at 20 bytes per admitted cell. The adapter owns any row metadata.
- Entry and way arrays are touched at open. A bank reset changes its
  generation namespace and its fresh and free cursors in constant time.
  Workers fill only private tiles. The owner reserves a checked stride
  of twice the maximum cell width. An export supplies the settled span
  and actual cell dimensions, with the reserved pitch.
- The bootstrap sheet is available at open. The first dynamic admission
  triggers validation of the resident embedded family on BULK. One
  FOREGROUND lease composes at a time, and one BULK lease prepares a bank
  or resolves a parked key. The independent leases allow resident keys
  through while discovery waits. Fallback publication uses the append-only
  snapshot from the landed font module and requeues the parked key once.
- A lease records owner, full bank generation, request serial, incarnation,
  and pool slot and epoch. Event records receipt. Step reads the staged
  result only after physical completion. A continuation after a full
  mailbox repeats publication without composing again. On cancel the pool
  invalidates the old message epoch, and close waits for physical finish.
  Cancelled queue heads and their tiles remain bank-owned until retirement.
- Each step credit pays for one dispatch or retirement head. If an attempted
  head is blocked, the call can still use its other lane. A settlement
  batch advances each affected bank's paint stamp once, before notifying
  render. An eviction advances the stamp synchronously before the new key
  is stamped. An upper caller retries the same service after every pool
  drain, using MORE for immediate progress and WAIT for a pool edge.
- At most the active bank and a preparing, ready or retiring replacement
  exist. A newer serial invalidates an older replacement even if its
  settings recur. READY is visible for staging and a full offer. Activate
  is the transaction's UI commit, and detaches the old publication in the
  same step. Renderer retention has its own copied bytes. Preparation
  errors report the failed serial and retain the current bank.

## Grants

The signed four ways and `ceil(S/2)` buckets are enforced. A one-slot guard
forces full pressure. The two-slot model isolates victim choice from hash
pressure, the five-slot collision case leaves one free entry outside the
full bucket, and the A16 examples have two slots per input. The key budget
is 124 bytes. A free-slot miss hashes and copies up to 124 bytes and
inspects up to four ways. Exact full-hash collisions compare at most
four times 124 bytes. A pressure miss adds one sweep of at most the
admitted V cells and S entries. The row bound is also V, and an adapter
that exceeds either bound makes the attempted eviction fail closed.
Publication walks are confined to misses with an insertion way and no
free entry.
The accepted overscan and chrome are ordinary members of the live adapter.
Sweep and touch counters are non-wrapping. The incarnation ceiling is
2³²−1 admissions in a generation, which also bounds the paint increments
below 2³³.

Each settings field has 4,095 bytes, the landed selection path's 4,096-byte
record less its terminator. The first-trial atomic work envelope admits
up to a 32 × 60 cell, twice each larger bootstrap-bake dimension rounded
to that bake's storage width. Maximum coverage is therefore 3,840 bytes
per tile. The landed font bench's grants supply 512 flattened edges and
32,768 shape/expansion visits. Allow 31 outlines and up to 31 resident faces
from the one-starter plus 30-mark stream-safe construction. These ceilings
bound dimensions and work counts independently of the caller's tighter
memory and work grants. The weighted raster bound is the one in the
signed spec. The bench measures a real large-tile fixture, and a
hardware-independent 5 ms bound for arbitrary admitted validated faces
remains unverified.

The new fuzzer, bench, model and physical-lease tests write zero files
themselves. Lane artifacts and receipts are kept under `build/`. The added fuzz trial
uses four runs per mailbox position, 1,024 total, with a 512-byte input
cap. An input saved on every run would write at most 512 KiB of corpus
content in that directory.

## Contract questions for the coordinator

- The signed header has no publication-change callback for a PRESSURE
  refusal. The service emits no wake for a repeated refusal. Its caller
  revisits these lookups in screen order on the next eligible decoration,
  including when accepting a publication frees a formerly visible user.
- The packet bind requires descriptors for every printable ASCII slot,
  also an inkless one. `sheet` exports the full R8 backing for binding;
  `identity` and `tile` export only ink. The app supplies presentation
  from the original cluster and the L1 span when implementing layout's
  callback. That wiring belongs to app_paint. This bead tests the
  specified font-key boundary and the landed font suite enumerates A16.
- A preparation failure reports the request serial and font status.
  The update has no separate fields for required layout, surface or
  renderer storage. Their adapters retain the corresponding measure
  and refusal evidence.
- A saturated incarnation counter refuses further admissions with LIMIT.
  Replacement generations come from caller-issued requests.
  The generation can still display its existing identities until the
  caller requests and activates a fresh bank.

## Verification

The seven first-trial requirements have service-level witnesses.

| Requirement | Witness |
|---|---|
| 1. First-frame ASCII | The initial sheet, ASCII identity and pixels exist with zero prepare or compose jobs. |
| 2. Bounded cold lookup | 124-byte exact keys and four-way collisions are metered. A 125-byte key reads zero bytes. A pending cell is inkless and settlement advances one stamp. |
| 3. No stale ink | A speculative cell from an evicted slot fails identity validation and null submit. Slot reuse has a different incarnation. Full mailbox delivery and bank retirement keep private bytes until physical completion. |
| 4. Pressure | A three-cell publication protects its overscan-only glyph. The oldest eligible key is reclaimed, and an all-visible refusal keeps its marker and stamp stable. |
| 5. Two-bank preparation | A published, physically held A result is superseded by B and A. Only the newest serial becomes READY. An oversized request reports its serial and leaves the last activated bank usable. |
| 6. Foreground progress | A held BULK resolver parks its key while a resident key settles on FOREGROUND. |
| 7. Close | Queued, running, delivered, full-mailbox and discovery leases exercise cancellation and WAIT/OK on a real pool. |

Receipts are in `build/font-async-receipts/` in this checkout. The initial
API test and the explicit work-cap and packed-storage regressions ran red
before their implementation. The fault variants below are subsequent
sensitivity checks of the completed suites.

| Acceptance | Red evidence | Green evidence |
|---|---|---|
| R5, A16, overscan, stale submit, occupied bulk, newest request | `01-red.log` fails to link the new API. `pending-marker.red.log`, `overscan-omitted.red.log` and `stale-paint.red.log` detect the injected faults. | The font_async suite exercises A16's key boundary before and after settlement, including VS15, joined emoji, RI and a wide default-text pictograph. The landed font suite enumerates the default-text property set. Null render accepts the injected all-zero U+F227 fallback through buffer changes, refuses a malformed sheet extent and rejects the candidate across eviction. |
| Counted caps | `07-cap-red.log` accepted a 513-edge grant. `09-packed-red.log` accepted one byte below the measured reservation. `hash-only.red.log` rejects a false exact-key hit. | `07-cap-green.log` and `09-packed-green.log`. The counters cover hashed, copied and compared bytes, ways, visited publication cells and entries, job submissions and step heads. |
| Model over random operations and lost wakes | `model-aliased-tiles.red.log` detects two slots lending the same R8 backing. | The release, ASan/UBSan and TSan suites each ran the 100,000-command model 100 times. Each run checks the two-slot reference across settlements, victims, generation changes and skipped wake handling. |
| TSan and physical retirement | `mailbox-no-continuation.red.log` times out after publication is refused. `early-adoption.red.log` fails with the physical finish check removed. | The real pool suite runs a full foreground mailbox, cancellation while queued, composing, delivered, mailbox-parked and resolving, and cancellation of obsolete preparation. |
| Law 2 | `02-red.log` lacks the new target. `law2-allocation.red.log` catches an injected UI allocation. | The live guard reports UI allocations **0**, other-thread allocations **0** for lookup, tile, identity, routed event and step in the cold-key window, including a sweep with every slot visible. |
| Operation fuzzer and bench | The initial smoke invocation refused the misplaced registry entries. `bench-target.red.log` fails to link with the baseline Makefile. | Two operation corpora replay in the smoke lane. The 1,024-run generated trial and the release bench exit 0. |

The threaded font_async, Law-2 and L3 suites exhausted prior mailbox or
renderer wakes before each explicitly staged wait. Their repetitions are
recorded in `*.verified100.log` and `font_async_test.*.land100.log`.
`make check`, `make check-tsan` and `make fuzz-smoke` each exited 0 with
`CONTRACT_CHECK_DISPLAYS=:150-:155`. The final `*.land.log` receipts include
43 ASan/UBSan binaries, 12 release Law-2 suites, 64 passing contract
records, 23 TSan suites and 22 replayed fuzzer corpora.

The bench exited 0 (M, AC online, BAT0 Not charging, load1 1.69). Each
reported percentile uses 100 thread-CPU observations. The sweep visits
2,080 source cells from 80 columns × (24 text rows + chrome + overscan).
The compose scan tries every printable non-space base with 30 copies of
each mark in the first combining-mark block on a 62 × 60 tile. The most
expensive admitted observation across that scan was **115,656 ns**,
below the 5 ms cancellation interval. The table resamples the selected
key and separately measures the donor RGI ZWJ cluster.

| Workload | p50 ns | p99 ns | Maximum ns |
|---|---:|---:|---:|
| Resident hit | 264 | 289 | 833 |
| Miss with a free slot | 271 | 302 | 857 |
| Miss with a sweep | 1,835 | 2,413 | 5,095 |
| Most expensive admitted text fixture, resampled | 30,511 | 34,937 | 38,372 |
| RGI ZWJ | 17,566 | 26,679 | 46,960 |

The spec's 650-line estimate is exceeded. The harvest method counts 762
lines in the implementation translation unit including compiled-out test
instrumentation, plus 49 in the signed header. Raw counts are 821 + 51
and another 11 for the test-hook header. The extra code covers explicit
overflow-checked sizing of all bank and family regions, ASCII ink
detection at preparation, and distinct ready-bank and physical-lease
lifecycle steps. The test, guard, fuzzer and bench have 936, 107, 99 and
227 raw lines respectively.
