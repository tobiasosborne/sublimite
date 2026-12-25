# v2-0fv.32: savectl, and the end of file's own save pipeline

Brief: docs/briefs/L2-4-savectl.md. Contract: src/savectl/savectl.h (signed), docs/decisions/wave1-savectl-spec.md.

## 1. What left `src/file` (ruling O4)

Gone: `file_save_begin`, `_publish`, `_retry_barrier`, `_abandon`, `_busy`, `_phase_of`, `_witness`, `_outcome_of`;
`file_save_phase`, `file_save_op`; `FILE_MSG_SAVE_DONE` and `FILE_MSG_SAVE_PREPARED`; the save job slot, its inputs, custody
and outcome in `struct file`; the per-file step hook. `file_temp_*` and `file_save_write` stay, unchanged in signature.

**Added, because the removal forces it:** `file_temp_prepare_job`, which is `file_temp_prepare` with a `work_ctx` to poll.
Only the pipeline could reach the cancellation inside prepare. work.h asks a job to poll every 5 ms of CPU, and the
contract of prepare already says that a cancel discards the temp. Without it a close waits for the whole write.
`file_temp_prepare` keeps its signed signature and passes no context.

**A consequence for hosts:** `struct file` no longer learns about our own saves. `file_check` and `file_watch_poll` compare
with the acquisition's baseline, so after a save they say "changed". The verdict about the binding is savectl's: the host
takes the wake from the watch and calls `savectl_file_event`.

### The behaviours those tests proved, and where each is proved now

"file" is tests/file_test.c, on the synchronous core. "savectl" is tests/savectl_test.c.

| Removed or changed test | Behaviour | Now |
|---|---|---|
| `t_save_symlink` | the canonical target is saved, the link survives | file, same name |
| `t_save_async_cancel_blocked` | a cancelled write leaves no temp, no descriptor, an untouched destination | file, `t_prepare_job_cancel`; savectl, `t_close_each_phase` |
| `t_close_while_saving` | close returns at once; ready only after physical completion | savectl, `t_close_each_phase` |
| `t_r2_uncertain_rename`, async half | custody and evidence survive an uncertain rename | savectl, `t_custody_handovers`; the sync half stays in file |
| `t_r2_abandon_while_publishing` | a cancel during publish keeps the exposed effect | savectl, `t_close_each_phase` (WRITING) |
| `t_r2_validate_after_own_save` | our own rename leaves the mapped original valid | file, same name |
| `t_r2_cleanup_paths`, async half | no temp and no descriptor is left by a cancel before, during and after the write | savectl, `t_custody_handovers` |
| `t_r2_barrier_retry_async` | only the barrier is retried, never the rename; the installed file becomes the baseline | savectl, `t_dirsync_retry`; file keeps `t_save_dirsync_retry` |
| `t_r2_source_validation`, `t_r3_source_conflict`, `t_r3_rebaseline_needs_baseline`, `t_r4_copy_after_foreign_save`, `t_r4_mapped_still_refuses`, `t_r5_copy_pair`, `t_r5_mapped_saveas_pair`, `t_x_sides`, `t_x_pair_lifetime` | the classes of `file_temp_*` | file, same names, on the core |
| `t_r2_mapped_cancel_lease` | the mapped backing outlives every other owner until the job has physically ended | savectl, `t_mapped_lease` |
| `t_r3_rename_not_performed`, async half | nothing renamed: back to idle, no temp | savectl, `t_custody_handovers` |
| `t_r3_relative_own_path`, `t_x_canonical_spellings`, first half | another spelling of the own path is still the own path | gone: a `file_target` is canonical by contract. savectl refuses a relative name (`t_bad_paths`) |
| `t_x_canonical_spellings`, second half | FORCE replaces a symlink leaf, not what it names | file, `t_x_symlink_leaf_force` |
| `t_r3_saveas_keeps_baseline` | Save As moves no binding before it is verified | savectl, `t_save_as` |
| `t_r3_decode_identity` | decode accepts only the job its slot names | file, same name, on the open message |
| `t_r5_copy_keep_sticks`, save step | clean after a save over a kept file | savectl, `t_keep` |

fuzz/file_fuzz.c: the async operation became one on the custody core (discard at every state it reaches). The harness also
had an old hole, reproduced on c4896dc1 with the same unit: a mapped original written in place shows the foreign bytes by
design, and the flat model did not follow. The model now ends there.

## 2. The controller

**State.** The signed phase, the closing tag, and one operation slot: `operation` x `transport`
(IDLE, READY, BLOCKED, RUNNING, STOPPED). The operation names the actual next or running effect; the transport says who
moves it: the next tick (READY), a dependency that refused and is asked again every tick (BLOCKED), a worker or the
writer (RUNNING), or the user (STOPPED). `resolve` is accepted exactly in STOPPED, and in FINISHING over a torn record,
where it looks at the name again. What a transaction still owns is its cutoff, its requests by role and its temp; there
is no separate list of obligations.

**Custody.** A job owns `temp`, `snapshot`, `dest` and the report from a successful submit until `work_handle_finished`;
at every other moment the UI does. savectl's own jobs send no message, so none can be lost, repeated or late, and a full
mailbox cannot hold a save. `savectl_receive` routes only the acquisition of a reload, after comparing slot and epoch.

**F5 (v2-4xk) and A38 (d).** WRITING validates `file_temp.source`, which prepare took from the snapshot's own backing. The
controller has no path to a `struct file`, so it cannot acquire a newer one. That look is for a save over the own name
only: a Save As renames a temp that was proved when it was written, and adoption looks at the source and has the ordinary
check report it. Every save validates the source before the first byte as well (A38 e).

**Close.** What a stopped operation needs from the user, a closing controller cannot ask for. `waived` names what then falls
away: a look that failed, and a protection that its own source denies. In IDLE_CHANGED without a cutoff that needs no word;
after a complete FINISHED (IDLE_CHANGED, cutoff still held) it needs the user's word; with an open token only A38 (c) counts: the user's word through `savectl_discard`, and `renamed == NOT_RENAMED`. That is set at admission, and by
publish or recovery when they prove it. A restart starts from PERHAPS_RENAMED; only the displaced file, still in its place,
changes that. CANCELLED then names no checkpoint, and the reader finds a complete terminal that protects nothing.

**What a cancelled Save As leaves (A38 a).** `at_peace` reads the look at the names: if the destination alone is another
program's, the record says PRIOR_TARGET or UNTITLED and the buffer rests in IDLE_CLEAN with SAVE_FAILED, CHANGED and
OS_E_EXIST. The conflict checkpoint is still taken first: before that look nobody knows that the own file is untouched. An
own name that could not be seen ends the same way, with a check owed, which bars a save over it.

**A deleted file (A38 b).** The look says GONE, apart from DIFFERS, and GONE forgets the saved ID also of an unmodified
buffer. In IDLE_CHANGED a hint asks only that question, and only while there is a saved ID to lose. A reload that fails or
is superseded counts as a hint, because it had answered one. A mapped source that denies the protection does not end that
question: `denied` stops only if every hint that came has had its look, so each denial is worth one look per hint and none
without. What stays is the accepted limit in A38: gone and back between two looks reads as an ordinary replacement.

**Barriers.** Every `journal_sync` of a save names its cutoff (A37). A LIMIT before PREPARED fails the save with the disk
untouched. A LIMIT on the conflict checkpoint's own barrier with an open token goes on: CANCELLED lies behind that COMMIT,
and its barrier is always funded. A barrier counts only when DURABLE, in the record's image and through its end.

**One record a turn (A28).** Kept by a flag in the tick, because a fast worker can end a job within the tick that
submitted it. The first version relied on the job between two records and was wrong; `s_fast_worker` holds it now.

**Memory.** The object is one arena; a reload's `struct file` is its own reservation, `sizeof(struct file)` rounded up to
`os_page_size()`. Whoever takes a reload gives it back through `savectl_release_source`, which alone knows that extent.

**Rejected.** Messages from the jobs with a sequence check: the handle already answers the only question. A second
"cleanup" slot: every clean-up is an operation, and a queue of one is enough because each phase owes one effect at a time.

## 3. Tests

`tests/support/savectl_scenarios.h` holds the call sequences and literal expectations. `tests/savectl_test.c` runs them on
the flat double, `tests/savectl_writer_test.c` on the landed writer: the same numbers at every quiet point are the
comparison. The names in section 1 have the prefix `s_` there (`s_dirsync_retry`, ...).

| Acceptance | Where |
|---|---|
| 22 states, every action, nothing changed by a refusal | `s_states` with the hand-written table `answers` |
| T1 to T5, T5 in four variants | `s_t1_` ... `s_t5_*`, `s_possible_finished_saves`, `t_absent_records` |
| two at once; delayed, repeated, stale messages; a slot reused | `s_two_controllers`, `s_messages`, `s_custody_handovers` |
| close at every phase; destroy BUSY; holds balanced | `s_close_each_phase`; `rig_stop` after every scenario |
| close after every turn | `close_after_every_turn`: save, Save As, check, reload and a BUSY checkpoint x copy or mapped x nobody, replaced, written in place, deleted, directory unreadable x before the start or just before the close |
| A38 (a) to (e) | `s_save_as`, `s_deleted`, `s_discard` and `s_restarts`, `s_save_as_source`, `s_save_as_unseen` |
| hand-overs of the temp | `s_custody_handovers`, `s_mapped_lease`, `t_full_mailbox` |
| A37 refusals | `t_full_image` in both suites, `t_refusals`, `t_barriers` |
| Law 2 | `tests/law2_savectl_test.c`, on the writer |
| fuzz | `fuzz/savectl_fuzz.c`: actions, foreign programs, faults, journal answers, partial turns |

**A real restart** (`t_killed`, on the writer only): a process types, saves and is killed before or after the rename; the next
one starts through `journal_recover`, where `savectl_create` answers BUSY while the journal is RECOVERING, and ends the save;
a third start finds the text, the saved ID and no open save. `s_restarts` keeps the token made by hand, for the double and for
the answers of the disk that a kill cannot arrange. The test's host shows what L5 has to do with the controls: a later
FINISHED moves the target to its path and the identity of its GENERATION, and a checkpoint brings its own target (record 19).

**Skipped on the real writer** (the suite prints this list; the double covers all but the last):

- v2-0fv.30 (2b-3): exceptional recovery after a lost writeback, or of a full image with an open token
- v2-0fv.30 (2b-3): a barrier that ends in an older image epoch
- v2-0fv.30 (2b-3): a torn record that reconciles as absent; this writer completes it
- v2-0fv.31 (EDIT-INTEGRATION): kill and power cuts of the image beside a save

**Cuts left to L2-3 and EDIT-INTEGRATION:** a kill at each of the six temp steps; at PREPARED partial, complete and
synced; between rename, directory barrier and verification; after the declaration; at FINISHED and CANCELLED partial,
complete and synced; within the conflict checkpoint and before its barrier (the T5 restart interval); for T2 and T3, within
the peer's checkpoint and a reopen from durable TABS.

**Found by these tests:** the fuzzer found that a close during PREPARED's barrier leaked that barrier's request; a barrier
that ended short, or in another image, failed the save without naming an error; two records could land in one tick.

## 4. Red runs

One fault at a time was put into `savectl.c`, and both suites were run on it; the unchanged file is green in both. "Both"
means that each suite stopped at the named scenario.

| Fault | Red in |
|---|---|
| the custody's source is not rechecked (F5) | both, custody source |
| adoption does not look at the name again (v1's bug 2) | both, T5 complete FINISHED; fuzzer |
| neither publish nor verify sees the foreign rename | both, T5 at RENAMED |
| conflict protection waits for resolve | both, T5 at RENAMED |
| a complete FINISHED is not recognised after the conflict | both, T5 possible FINISHED; fuzzer |
| the claim is released before the protection is durable | both, T5 possible FINISHED |
| a directory retry publishes again | both, T5 in directory retry |
| the barrier's epoch and end are not compared | double, barrier ends; the writer cannot make one yet |
| syncs name no payer (A37) | both, nearly full image |
| the fence is not asked again before the rename | both, T1 |
| resolve is accepted in WRITING | both, state 4 |
| a save during close answers BUSY | both, closing states |
| destroy ignores a protection in flight | both, idle detection |
| a refused submit counts as submitted | both, refused submits |
| a message of an older epoch in the same slot is taken | both, messages |
| a reload survives an edit | both, reload; fuzzer |
| a restart cancels without looking for an installed file | both, restarts |
| an absent PREPARED is cancelled | double, absent records |
| two records in one turn | double, fast worker, mapped lease |

The fix round, each new or changed scenario first run alone on the controller as reviewed (8c2a0183), on both journals:

| Scenario | On the reviewed controller |
|---|---|
| `close_after_every_turn` | red: the token of a closed buffer never ends |
| `s_discard` | red: CANCELLED is never written |
| `s_save_as` (a) | red: IDLE_CHANGED, CANCELLED, no OS_E_EXIST |
| `s_deleted` (b) | red: the saved ID survives the deletion |
| `s_save_as_source` (d) | red: the second look refuses the rename |
| `s_save_as_unseen` (e) | red: FILE_IO at admission |
| `s_reload` | red: BUSY without memory |
| `savectl_writer_test` under tsan, before the rig asked the handles | red in 4 of 4 runs; 0 of 8 after |

Its tests for faults that had survived, and one fault for every condition of A38. All are red in both suites:

| Fault | Red in |
|---|---|
| Keep on an unmodified buffer leaves it clean | keep of an unmodified buffer |
| Keep ignores a change during its checkpoint | keep of an unmodified buffer |
| Keep ignores a stale source | keep with a source that changes |
| a failed Keep does not renew the protection | keep |
| CANCELLED claims a saved association for a changed file | CANCELLED for a changed file |
| adoption accepts a look that failed | adoption sees nothing |
| FINISHED without the look before it | the look before FINISHED |
| a hint during a check is lost | a hint during a check |
| a stopped look, or a stopped idle protection, outlives the close | close after every turn; source changed while the copy is written |
| a waived operation is not runnable | close after a failed look; discard |
| (a) ends IDLE_CHANGED; or IDLE_CLEAN although the own file changed; or without OS_E_EXIST | save as; own name unseen, taken |
| (b) deleted counts as changed; no check in IDLE_CHANGED; a failed reload swallows the change | deleted, in three variants |
| (c) a close alone counts as the word | discard before the rename |
| (c) the word counts whatever the rename did | discard after the rename |
| (c) a restart counts as not renamed; an absent prior file proves it | restart, discard |
| (d) Save As looks at the source again; a later change is not reported | source changed after the copy was validated |
| (e) the source is not validated before the first byte | own name unseen, stale source |
| (e) an unseen own name blocks the cancel; its saved ID is claimed; the look is no longer owed | own name unseen, four variants |

Round 3, first run on the controller before each repair, on both journals:

| Scenario | Before the repair |
|---|---|
| `s_rotated`, `s_hints_while_unseen`, `s_discard_after_finished` (951bdec7) | red: saved ID kept after the deletion; Save As refused; closed without the word |
| `s_deleted_behind_a_look` (a2d7ee76) | red: dirty 0, expected 1 |
| `s_looks_counted` (a2d7ee76) | red: a hint during a look brings no further look |
| `t_killed`, two faults: no BUSY while RECOVERING; a file that is not ours counts as installed | red, each |

The writer has the gap of `s_deleted_behind_a_look` as well. A first probe missed it there: it waited for the one job that
the hint started, which on the writer is the refused checkpoint; the look is the next job. The double refuses at once.

Taking the conflict out of `land_publish` alone stays green: OP_VERIFY reads the same name again and finds it.

## 5. Questions on signed text

Answered by the advisor as A38 and built: Save As onto a taken name (a), the saved ID after a deletion (b), a stale source
under an open token (c), the look before a Save As's rename (d), Save As while the own name cannot be seen (e). Answered in
`savectl.h`: who frees a taken reload, NOMEM from `savectl_reload`, a capture that must WAIT. Answered in `journal.h`: what
zero means in a CANCELLED after a discard, and that recovery hands out an open save right after its PREPARED.

Open:

1. **What A38 (c) leaves.** After a rename, or with its outcome unknown, a stale source still holds the token, the claim and
   destroy until the host has text that does not read that source. It takes a mapped source that somebody changes in place
   in the same moment (`s_discard`, second half). EDIT-INTEGRATION has to make that text.
2. **The tick that lands a reload builds the tree on the UI thread** (`file_open_tree`; piece's reserve is UI-only).
   Section 6 has its time. It is the open path's cost, not a save's.

## 6. Bench

`bench/savectl_bench.c`, on the landed writer; (M)[AC], load 6.19 (other jobs ran, so this is a tracked figure and decides
nothing), 2026-12-25.

| UI call | 64 KiB, 200 saves | 16 MiB, 6 saves |
|---|---|---|
| tick with work due | p50 1.33 us, p99 15.17 us, max 23.14 us | p50 2.03 us, max 40.25 us |
| tick with none due | p50 0.03 us, p99 0.07 us | p50 0.03 us, p99 0.13 us |
| save_request | p50 7.67 us, p99 16.57 us | p50 10.45 us, max 15.91 us |
| receive (reload only, 6 calls) | p50 0.92 us, max 1.38 us | p50 1.33 us, max 3.95 us |
| the tick that lands a reload (3) | max 44.51 us | max 7750.40 us |

The fix round ran it again at load 21 beside other agents' lanes. Those figures are not probative and are not recorded.

## 7. Lanes, 2026-12-25, after the fix round

On the merge with v2 at 6b4bb4e4, each lane by its own exit code: `check-lints` 0, `check-layers` 0 (6), `check-san` 0
(61), `check-law2` 0 (19), `check-contract` 0 with displays `:192-:197` (64 PASS), `check-tsan` 0, `fuzz-smoke` 0. These
are the parts of `make check`, run separately. `savectl_writer_test` under tsan, repeated: 0 of 12 runs failed. The fuzzer ran 32,445
inputs clean on its final oracle; one earlier alarm was the oracle's, which took the deletion of an absent file for a
foreign act (seed `keep-of-a-deleted-file`).

**After round 3**, on the merge with v2 at e502059a, commit 6091485b, displays `:170-:175`: `check-tsan` 0 (36 suites),
`fuzz-smoke` 0 (34 fuzzers), `make check` 2, 2 and 0 in three full runs (M)[AC], load 8 to 37 from other agents' lanes:

- run 1 stopped at `tests/plat_test.c:148`, `f_quiet`: an event within 150 ms where none should come. Seen once.
- run 2 stopped in `check-run`, `new_file`, line 1194: 20 s without the expected caret, while the picture saved at that moment
  shows it in the right place. Not seen again in 20 runs here and 20 on v2 at e502059a, side by side.
- run 3 passed: `check-san` 68, `check-law2` 20, contract and `check-run` whole.

Neither cause is established. Neither binary holds savectl's code, and the plat sources are v2's. The preview does link the
changed `src/file`, but no save of that file had been asked for. `calibrate` in
tests/preview_run.c accepts a half-drawn caret (4 x 8 px), which would explain run 2.
