Bead v2-ze1: the Law 2 malloc guard counts allocations by thread (amendment A31).

Contract: A31 in docs/decisions/wave0-plan-amendments.md, and Law 2 in CLAUDE.md. The enforced count is that of the
thread that opened the window: the UI thread, between ingest and submit. Allocations of other threads in the same window
are recorded and reported, not enforced.

Today src/base/malloc_guard.c has one process-wide counter, so a worker or the X11 presenter that allocates during a key
fails the lane, and nothing says whose allocation it was.

Do, in src/base/malloc_guard.c and src/base/base.h only:
- The window belongs to the thread that calls begin. end, called on the same thread, returns that thread's count and
  gives the count of all other threads as a second value.
- Keep the properties of the present guard: active() is true only where the interposer is linked, counts saturate, a
  window is closed before the next opens, no allocation and no lazy TLS allocation inside the interposer itself (state
  how you know: the archive is linked statically), no lock on the allocation path, clean under TSan.
- Decide the smallest API change. The callers are the law2 suites and the tests listed by
  `grep -rl base_malloc_guard tests bench src`. Change every caller that must change; add no compatibility shim.

Acceptance, each a test, red first:
- An allocation on the owning thread is counted (W0.9 finding 8 must still be caught).
- An allocation on another thread during the window is reported in the second value and not in the first.
- A thread created before the window and one created inside it are both attributed correctly.
- Two threads that allocate at once never lose or misattribute a count (a stress run with exact expected totals).
- malloc, calloc and realloc each.
- Every law2 suite still asserts active && own count == 0, and prints the other threads' count.
- make check, make check-tsan and make fuzz-smoke exit 0 with CONTRACT_CHECK_DISPLAYS=:180-:185.

Files you own: src/base/malloc_guard.c, src/base/base.h (guard section), tests/law2_*.c and the other guard callers,
docs/decisions/v2-ze1.md. Nothing else in src. Suites on unlanded branches (layout, font, journal) will be adapted at
their landings: say in the report exactly what a caller must change.

Work rules: the smallest code that meets the contract. Commit on your own branch, no push, no bd, no rm -rf, no mktemp
with a clean-up trap, nothing outside your checkout, HOME and build under build/, at most make -j4, total disk writes at
most 1 GiB beyond the build. Never touch display :0, ~/.local/bin/sublimite or v1's profile.

Report: red and green per line, the API before and after, exit codes, branch, commit, checkout path.
