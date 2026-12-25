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
