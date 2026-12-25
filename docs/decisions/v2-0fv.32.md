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

**F5 (v2-4xk).** WRITING validates `file_temp.source`, which prepare took from the snapshot's own backing. The controller
has no path to a `struct file`, so it cannot acquire a newer one.

**Barriers.** Every `journal_sync` of a save names its cutoff (A37). A LIMIT before PREPARED fails the save with the disk
untouched. A LIMIT on the conflict checkpoint's own barrier with an open token goes on: CANCELLED lies behind that COMMIT,
and its barrier is always funded. A barrier counts only when DURABLE, in the record's image and through its end.

**One record a turn (A28).** Kept by a flag in the tick, because a fast worker can end a job within the tick that
submitted it. The first version relied on the job between two records and was wrong; `s_fast_worker` holds it now.

**Memory.** The object is one arena; a reload's `struct file` is its own reservation, `sizeof(struct file)` rounded up to
`os_page_size()`. Whoever takes a reload calls `file_close_finish` and then `os_vm_release` with that extent.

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
| hand-overs of the temp | `s_custody_handovers`, `s_mapped_lease`, `t_full_mailbox` |
| A37 refusals | `t_full_image` in both suites, `t_refusals`, `t_barriers` |
| Law 2 | `tests/law2_savectl_test.c`, on the writer |
| fuzz | `fuzz/savectl_fuzz.c`: actions, foreign programs, faults, journal answers, partial turns |

**Skipped on the real writer** (the suite prints this list; the double covers all but the first and the last):

- v2-0fv.29 (2b-2): a restart through `journal_recover`; the suite makes the open token by hand instead
- v2-0fv.29 (2b-2): `savectl_create` while the journal is RECOVERING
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
