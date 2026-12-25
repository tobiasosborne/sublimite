**LAND.** v2-ze1, malloc guard by thread, at 2e7ab22. Read by the coordinator (Opus), who did not write it, 2026-12-25.

- The owner's count is thread-local with the local-exec model, so it is reserved at thread start and read at a fixed
  offset. The hooks call nothing but the glibc entry points. No lazy allocation is possible.
- The other threads share one lock-free counter. An increment that races with the close either lands before the exchange
  or sees SIZE_MAX and stops, so none leaks into the next window.
- A thread owns a window only between its own begin and end. The header says that the owner must close a window before
  any thread opens another; every caller does.
- The probes check exact totals: 1,000 calls by the owner and 2,000 by two workers, a worker started before the window
  and one started inside it, and malloc, calloc and realloc each alone.
- As before, memalign, posix_memalign and aligned_alloc are not counted. Nothing in src calls them.

No must-fix, no backlog.
