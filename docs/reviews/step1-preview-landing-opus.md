# Preview landing review (v2-g1m)

One review (Opus, not the author) of `6d2662c9`, repairs checked by the coordinator, no second review (law 8).

**Verdict on 6d2662c9: REJECT.** Every point below has a test that failed first and is now a case of `check-run`.

| Finding | Repair | Case |
|---|---|---|
| BLOCKER: a held or repeated Ctrl+S replaces another program's change without an answer | a second press counts only when received after an accepted frame with the question; key repeats never count | `replace_asks` |
| BLOCKER: two closes queued behind a frame discard unsaved text | the same rule | `discard_asks` |
| MAJOR: a name without a file can never be saved | the text is bound to the name, expected absent | `new_file` |
| MAJOR: a save asked for while one runs is dropped | it follows the running one | `save_behind` |
| Quitting on a slow disk spins | a drain does not wait on the barrier's clock | `slow_quit` |

The GUI tester (branch `t3/gui-fuzz`) found on earlier builds, repaired in the same landing: an exit on a resize during
startup (`early_resize`), a freeze below three rows (`small_sizes`), a missed result of a fast save (`saved_twice`), a
write-protected file replaced without asking (`write_protected`), a wrong font size in the row (`font_sizes`).

The faults the reviewer planted, and two more, each turn their case red. Lower layers changed with it: `os_dir_create`,
`PLAT_TITLE`, CLOSE latched until read (wave2-plat-spec corrected), the font marker for blank tiles, the notes of config.

MINORs are in v2-43y. Known and next: v2-dvw (a held arrow runs on; a quick click lands on the newer frame), v2-yah, v2-cac.
