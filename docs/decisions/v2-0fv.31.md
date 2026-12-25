# v2-0fv.31: the edit kernel on the real journal

Test only: `src/` is unchanged. Four suites carry it.

| Suite | What it proves |
|---|---|
| `tests/edit_real_test.c` (san, tsan) | `edit_test`'s own cases, unchanged, on the journal writer |
| `tests/edit_kill_test.c` (san) | SIGKILL at each record and reply of nine commands |
| `tests/edit_integration_test.c` (san, tsan) | files that change, branches across saves, fair turns, long lines, a slow reader |
| `tests/law2_edit_test.c` (law2) | the typing path on a real mapped file with `file_backing_validate` |

## Choices

- **One set of unit cases, two journals.** `edit_real_test.c` implements the double's `ej_*` interface on the writer and links
  `edit_test`'s object. A case cannot exist for one and not the other. Conditions that need a second image (`ej_fresh_image`)
  answer false there and the case ends early.
- **Two judges for each kill.** The landed reader counts whole commands of each buffer, `journal_recover` rebuilds the text. SIGKILL
  keeps the page cache, so the count is exact: every acknowledged command, and at most the one in flight.
- **Kills inside and after a step, not before.** Nothing is written between two steps, so "after" is "before the next". The step
  before the first is killed once.
- **A long group is sampled.** `torn-undo-group` is killed inside every step, but after only each 16th and the last four.
- **Restored runs of 16 B a piece or more.** Below that, undo keeps one copy (`prepare_inverse`) and no command holds two
  adjacent restores. The first version cut 10 and 20 bytes and did not notice a record written at the wrong place.
- **Saves by hand.** The branch case uses the recovery fixture's save records and a real rename. It becomes savectl's when that lands.
- **Any foreign ctime move refuses.** A foreign rename over the open file leaves the mapped bytes intact and still gives
  `EDIT_CONFLICT`: `file.h` compares the ctime. The test states it as the signed rule.
- **A peer behind a torn record gets SUSPENDED**, not WAIT, and its text stays; it types after the repair.

## Written bytes

(G) 64 MiB for the kill campaign and 48 MiB for the integration suite; both abort past it. (M) 47.1 MB and 20.3 MB.

## Red runs

The kernel already behaved, so each line was shown red by a mutant of a copy of `src/`.

| Mutant | Red in |
|---|---|
| a final counted as written while torn | kill `key`, `undo`; `revoked-final`; `edit_real_test` |
| the file looked at again on adoption | `revoked-final` |
| validator always true | `file-changes` |
| saved state kept in a discarded redo; a replay always takes a new id | `branch` |
| two records a call | `fair` |
| spans of one restore all at its start | kill `undo`, `undo-by-value` |
| slices of one literal all at its start | kill `paste`; `fair` |
| commit one member early | kill `undo`, `replace` (the writer's ASSERT) |
| an embargoed group refused, not begun again | kill `undo-begun-again`; `edit_real_test` |
| a splice, or Enter, refused by line length | `long-line` |
| maintenance never quiet; quiet with work left | `slow-reader` |
| malloc in a forward edit | `law2_edit_test` |

## Open

- Needs rotation (2b-3): `FINAL_PENDING` with a lost writeback, and a fresh image that replaces the lost one while a command was open.
- Needs savectl: the discarded redo with a rejected FINISHED, and a save that embargoes while an undo of the same file runs in
  another tab.
- Needs savectl: the way out of a tab that cannot close. After a completed save whose source was then refused, only the user's
  explicit discard supplies an empty new tree.
