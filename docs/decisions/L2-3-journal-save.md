# L2-3 (v2-0fv.25): the save order on the journal's public calls

Brief: `docs/briefs/L2-3-journal-save.md` with its CORRECTION (A33). savectl drives the order; this bead proves it at
journal level. K is a killed process, M a lost machine (`wave1-L2-q2-protocol.md`).

## 1. Acceptance lines and their proof

Written before any code. "Before" is what proved the line at 86c62063, or in savectl's suites (branch
`t3/implement-safe-savectl-controller`, 6091485b). "Missing" is what no test showed; only that gets a test. The new
tests are the traces of `tests/journal_save_test.c`, each killed before, inside and after every disk step.

Names: `R` = `tests/journal_recover_test.c`, `W` = `tests/journal_test.c`, `K` = `tests/journal_kill_test.c`,
`M` = `tests/journal_recover_model_test.c`, `S` = savectl's `savectl_scenarios.h` (live, no kill unless stated),
`SW` = `savectl_writer_test.c`, `E` = `tests/edit_kill_test.c` (v2-0fv.31, `t3/edit-integration` at 22ff553f).

| # | Line | Before | Missing | New |
|---|---|---|---|---|
| 1a | T1, one buffer | R `t_save`: every record boundary and five torn lengths, before and after the rename. K `save`: kills with typing. SW `t_killed`: before and after the rename, through savectl | A kill in the temp's own steps and at the directory sync; the old name after a lost machine with a longer journal; CANCELLED partial, whole and synced | `own`, `cancel` |
| 1b | T2, Save As over a dirty peer | S `s_t2_save_as_over_a_peer`: the order, no kill. W `t_fair_service`: a checkpoint lets keys through | Every stop | `peer` |
| 1c | T3, closed but kept | S `s_t3_unavailable_owner`: savectl waits for it. R `t_tabs`: a buffer that TABS names comes back | Every stop, with the peer CLOSED_KEPT and known only from the last session's journal | `kept` |
| 1d | T4, undo while the temp is written | E `undo-by-value`: the command alone, killed at each record. S `s_t4_undo_while_the_temp_is_written`; W `t_capture_embargo`: the reference is refused | Every stop, with an undo of several records | `undo` |
| 2 | T5, another program replaces the file after us | R `t_save_conflict`: no checkpoint and a whole one. R `t_foreign_base`: evidence and literals, nothing applied. SW `t_killed`: a foreign file | Stops inside the conflict checkpoint, before its sync, and at CANCELLED | `conflict` |
| 2' | A buffer up to the self-contained size loses nothing | R `t_save_conflict`, `t_foreign_base`: a text with a checkpoint survives the foreign file | Its checkpoint made before the save, with edits since | `small`. **Open, 2b-3:** the size itself and the session's duty to make that checkpoint |
| 3 | FINISHED adopts file and cutoff together; a GENERATION alone binds nothing | R `t_save` (its `end_open_save` with and without the declaration, and all cuts of both records) for the text; R `t_staged_foreign` | That the saved id and the end of the open save appear at the same cut and not before | checked at every stop of every trace |
| 4 | Typing goes on in every phase | W `t_fair_service`: a third buffer's key during a checkpoint. E: keys of two other buffers between the records of a command, with kills | Keys of the saver and of the peer, and the other phases | `peer`: counted in records and turns |
| 5 | Select All, Delete, Save empty, Undo, restart; old and new generation differ; a generation does not match | R `t_cut_commands`: restores from the BASE's own generation | All of it | `empty`, `empty_as` |
| 6 | A peer's undo by reference is under way at the capture | W `t_capture_provisional_reference`: the capture waits until it is committed or aborted. `edit_test` `t_embargo`: edit begins it again by value. E `undo-begun-again`: the same command, killed at each record, without a save | Every later stop without the replaced file | `reference` |
| 7 | Each result class | absent: W `t_one_checkpoint_per_buffer`; possible: W `t_failed_append`; visible: the same after its repair; durable: W `t_sync_watermark`; continuity loss: W `t_sync_failure` | Nothing | **Open, 2b-3:** a torn record that turns out absent (in the double: `savectl_test` `t_absent_records`) |
| 8 | The oracle's generator emits every record type and role | M: counts per type over 600 images, and a zero fails | Nothing | none; counts in section 3 |
| 9 | Law 2 | No call is added | Nothing | none |
| 10 | This file | | | section 2 |

Scope of the brief that is not an acceptance line:

| Part | Proof |
|---|---|
| Keep and a foreign replacement use the same checkpoint | One call, `journal_checkpoint_request`. With TARGET: W `t_failed_checkpoint_records`; from Keep: S `s_keep`; after a foreign file: `conflict` |
| Membership fence | The session's and savectl's: S `s_t2_save_as_over_a_peer` (the fence answers BUSY). The journal's share is that a capture waits for an open reference: line 6 |

All ten traces passed at every stop with the journal as it was: no fault was found in journal, file or savectl's order,
and this bead changes no production code of the save.

**Open, all for 2b-3 (v2-0fv.30):** the self-contained size; a barrier that ends in an older image; a torn record that
reconciles as absent; recovery of a full image or a lost writeback with an open save; the save order across a rotation.

## 2. Mechanisms

| Mechanism | Invariant | Simplest alternative | What defeats it |
|---|---|---|---|
| The peer's checkpoint, by value, before the rename | From our rename on, no text needs the file it replaces | Rename at once and checkpoint after | B holds `!` typed before X, and X is only in the file. Killed after the rename, B has the `!` and no X |
| A barrier over PREPARED before the rename | Whoever finds the new file under the name also finds the record that explains it | Append PREPARED and rename | The machine stops: the new name is on the disk, PREPARED is not. A's older origin is the file that is gone |
| Capture puts the old file under embargo, for all buffers | After the capture nobody writes a new reference to it | Embargo the saver's own origin only | Save As: B deletes X after its checkpoint and undoes it by reference. After the rename the reference points nowhere |
| Capture waits for a group that already refers to the file | A reference is either whole before the capture, and then the checkpoint holds its text, or it is refused | Capture, and let the group end | The checkpoint begins between the member and the group's end, so it lacks the undone text, and the end comes after it with a reference to a file that then goes |
| FINISHED adopts file, saved id and end of the save in one record | At every cut the save is either open or over | The GENERATION adopts the file, FINISHED only ends the save | A stop between them: the buffer counts as saved although the save is open and the name may already be another program's |
| CANCELLED after the checkpoint's barrier, naming it | The save ends only once the text stands alone | End it when the conflict is seen | A stop after CANCELLED: PREPARED was the last origin, and the text is gone for good |
| A checkpoint goes out one record per turn | A key waits for at most one record | The whole group in one turn | A peer of 100 MiB is about 25,900 records (P, 104,857,600 / 4,056) before the next key |

## 3. The suite

`tests/journal_save_test.c` drives the public calls and the file module's own temp (`file_temp_prepare`, `_publish`,
`_verify`, `_recover`). A child process dies by SIGKILL at each disk step. The step wrappers moved out of
`journal_kill_test.c` into `tests/journal_kill.h`, which both suites use.

- **Expected text.** The child logs every text in the order of its records. The judge counts the final records in the
  image: n finals mean the n-th text. So a command in flight is either there or not, by its record, and no table of cuts
  is written by hand.
- **K:** the image and the names as the kill left them.
- **M:** at each barrier or rename the image is also cut at every record boundary since the last finished barrier. A
  second run delays every rename until its directory barrier, so that a stop in between leaves the old name.
- **After each start** the judge ends the open save as `v2-0fv.29.md` section 1 asks, and starts once more.

| Trace | Steps | Images judged |
|---|---|---|
| `own` / `cancel` | 36 / 21 | 165 / 85 |
| `peer` / `kept` | 58 / 21 | 251 / 76 |
| `undo`, ending in the temp's sync / after PREPARED / after the rename | 21 each | 84 / 88 / 90 |
| `conflict`, the foreign file after our directory barrier / before it | 26 each | 95 / 94 |
| `small`, before / after FINISHED | 13 / 20 | 47 / 82 |
| `empty` / `empty_as` | 19 / 18 | 72 / 67 |
| `reference`, ended by reference / begun again by value | 26 / 28 | 100 / 106 |

**Bytes written:** 39 MiB for the whole suite (M, its own count); it stops at 1 GiB (G, about 26 times that count).

**Red.** The code was right, so each trace was shown to fail by planted faults, 24 in all, in the journal or in the
order of the driver's calls. Every one was caught. Per trace, one example: `own` renames before PREPARED's barrier; `cancel` keeps the save
open after CANCELLED; `peer` and `reference` leave out the peer's checkpoint; `kept` forgets the closed peer; `undo`
starts the suffix after PREPARED; `conflict` takes the foreign file for ours; `small` asks only the newest origin;
`empty` runs the older commands again on the saved file; `empty_as` accepts ranges only from the text's own origin.

**Record types in the oracle's images** (line 8; `journal_recover_model_test`, 600 seeds, images that contain the type):
PAD 339, GENERATION 525, BASE 484, TARGET 531, INSERT 573, DELETE 325, RESTORE_BASE_RANGE 246, COMMAND_BEGIN 583,
COMMAND_COMMIT 129, COMMAND_INSERT 409, COMMAND_DELETE 139, COMMAND_RESTORE_BASE_RANGE 106, CHECKPOINT_BEGIN 596,
CHECKPOINT_BY_VALUE 536, CHECKPOINT_INSERT 292, CHECKPOINT_TARGET 321, CHECKPOINT_COMMIT 376, VIEW 540, TABS 545,
SAVE(PREPARED) 492, SAVE(FINISHED) 60, SAVE(CANCELLED) 204.
