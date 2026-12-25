# v2-ze1 — Law-2 allocation counts by thread

[A31](wave0-plan-amendments.md#a31-the-law-2-guard-attributes-allocations-by-thread-advisor-2026-11-25-signed-with-the-plat-errata-at-ae7a836)
enforces zero allocation calls on the UI thread between ingest and submit. The
same thread opens and closes each window. Other threads can run through that
window and their combined count is reported.

The opening thread uses a thread-local count. The other threads share one
lock-free atomic count. `SIZE_MAX` marks a closed counter, so both counts
saturate at `SIZE_MAX - 1`. The compare-and-exchange increments and the closing
exchange are ordered on the same atomic counter. The release guard comes from
`libcore.a`, statically linked into the executable. Its TLS uses the local-exec
model and is reserved at thread startup. In the release object, `readelf -Wr`
shows `R_X86_64_TPOFF32` accesses to `guard_own`. In the linked test executable,
`readelf -Wl` shows the TLS segment and `objdump -d` shows fixed `%fs` offsets in
the interposer. The linked `build/sublimite-v2` shows the same fixed offsets
in all three allocator hooks. The guard object imports only the glibc allocator
entry points and the global offset table, so accessing the count needs no TLS
resolver.

## Caller migration

`base_malloc_guard_active()` and `base_malloc_guard_begin()` keep their signatures.
`size_t base_malloc_guard_end(void)` returned the process-wide total.
`size_t base_malloc_guard_end(size_t *other_count)` returns the opening thread's
count and writes the combined count for other threads. In Law-2 suites,
including layout, font and journal when they land, declare `size_t other;`, use
`size_t count = base_malloc_guard_end(&other);`, and print `other` after closing
the window. Keep enforcing `active && count == 0` for the guarded path.
Callers that only use the return value pass `NULL`. The sanitizer stub returns
zero and writes zero when given an output pointer.

## Red and green

The worker probes each make one allocation. The concurrent probe releases two
waiting workers at once and runs the same 1,000 allocations on each worker and
the owner. The loop count comes from the existing OS contention probe.
For the process-wide red run, a test-only adapter used the old return value
as the owner count and supplied zero for the other count.

| Case | Red | Green |
|---|---|---|
| Owner allocation (W0.9 finding 8) | Omitting the malloc hook reported zero and failed. | One owner call and zero other calls. |
| Non-owner allocation | The process-wide guard reported one owner call and zero other calls. | Zero owner calls and one other call. |
| Worker created before or inside the window | The process-wide guard produced the same incorrect split in both cases. | Both cases reported zero owner calls and one other call. |
| Concurrent allocation | The process-wide guard attributed all 3,000 calls to the owner. | Exactly 1,000 owner calls and 2,000 other calls. |
| malloc, calloc and realloc | Three independent hook-removal builds each reported zero for the missing hook and exited 1. | Each single-call probe reported one owner call and zero other calls. |
| Law-2 enforcement and reporting | All ten baseline suites lacked the other-thread field. | All ten suites passed and printed the other-thread field for their zero-owner windows. The lane fixtures rejected both missing-interposer variants. |

With `CONTRACT_CHECK_DISPLAYS=:180-:185`, `make check`, `make check-tsan` and
`make fuzz-smoke` each exited 0. TSan ran 15 threaded suites and fuzz smoke
replayed the seed corpora for 18 fuzzers. The counting probes also passed in a
separate TSan build with renamed allocation hooks so the sanitizer runtime
could keep its allocator entry points.
