# v2-4tr.5 · Tabs: the tab set and its strip

Contract: `docs/briefs/W2-tabs.md` and `src/tabs/tabs.h`. Tags: (P) derived, (M) measured, (E) estimate, (G) gate.

Calls for L5 and `app_paint`: `tabs_init`, `tabs_count`, `tabs_active`, `tabs_find`, `tabs_at`, `tabs_open`,
`tabs_select`, `tabs_close`, `tabs_reorder`, `tabs_rename`, `tabs_set_modified`, `tabs_step`, `tabs_release`,
`tabs_strip`, `tabs_hit`.

## Choices

- **Recent use is one stamp per tab, not a linked list.** A step moves the active tab and stamps nothing, so the order
  is frozen by itself. Release stamps the active tab. Invariant: outside a held cycle the active tab has the newest
  stamp. There is no "held" flag and no link to repair. The price: a step, and closing the active tab, look at every
  open tab. Closing already shifts the order, and a step is one key press. Opening and drawing never search.
- **Owner lookup is a bucket array.** `tabs_open` must refuse an owner that is already open. A scan would make N opens
  quadratic, which A17 forbids. The bucket is the owner id modulo the capacity. Consecutive ids, in any order, never
  collide. Limit: ids that all differ by multiples of the capacity share one bucket, and N opens are then quadratic
  again. The journal hands ids out in sequence, so a real session is a sparse part of a sequence.
- **Select by owner** is `tabs_select(t, tabs_find(t, owner), &live)`: `TABS_NONE` is a refused index.
- **One result type, `bool`.** Every refusal can be told apart beforehand with `tabs_count`, `tabs_find` and `tabs_at`.
- **Rename and set_modified do not end a held cycle.** A save that finishes while Ctrl is down must not change what
  the next Tab press selects.
- **The strip shows a page of whole tabs**, the one that holds the active tab. Alternative: scroll just far enough, or
  centre the active tab. Counter-example: both move the tabs under the pointer when a visible tab is clicked, and
  scrolling just far enough also needs a stored offset, so the strip is no longer a function of the set. The last page
  can have empty columns.
- **Widths.** Minimum 16 columns: v1's fixed width in daily use (M, `main:src/editor/paint.c:151`). Maximum 32 (P): a
  crowded strip `cols` wide holds `floor(cols / 16)` tabs, each narrower than 32, so the maximum matters only when all
  tabs fit. Below 16 columns the active tab gets the whole strip.
- **Title edge at 256 bytes.** The four bytes after the limit are read too, because the scalar there decides whether
  the limit is a cluster edge (a scalar has at most four bytes, P). A first cluster longer than 256 bytes leaves an
  empty title marked as cut, drawn as `…`.
- **Clusters are found again at each paint**, not cached. That is at most 256 bytes for each visible tab.
- **Control characters** are U+0000 to U+001F and U+007F to U+009F, as in v1. An orphan mark has no cell and is
  skipped.
- **No close button.** It would need a second hit result and a rule for narrow tabs.
- **Test-only global.** `tabs_test_visits` counts record accesses in the `TABS_TEST_HOOKS` variant. All record access
  goes through one function, so the count cannot miss one. No archive or shipped binary contains it.

## Evidence

- `tests/tabs_test.c` compares the set with `fuzz/tabs_model.h`, which holds plain arrays and titles written as lists of
  known clusters. It shares no code with `tabs.c` and segments no text.
- Red: all seven tests, the Law 2 suite and the fuzzer failed on a stub that refuses every call.
- `tabs.c` was then broken in 41 ways, one at a time, in private copies under `build/mut/`. The suite fails for all 41.
  The first round had three survivors. One showed a parameter that did nothing, now deleted. Two showed missing cases:
  a title that ends in an orphan mark, and a click test that always started at the same tab. A later mutant asked for a
  four-byte extender that starts at byte 256.
- Records touched (M): 4 for each open after the first at 10, 1,000 and 4,096 tabs, with owners ascending or
  descending. A 96-column strip touches 7 at each size.
