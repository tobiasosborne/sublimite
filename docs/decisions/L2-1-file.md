# L2-1 · file: acquisition, fault registration, change detection, the save transaction's file half, reload

Brief: `docs/briefs/L2-1-file.md` (round 1) and `docs/briefs/L2-1-file-round2.md` (round 2, advisor 2026-11-25).
Review: `docs/reviews/wave1-L2-1-opus.md` (ten MUST-FIX, N1–N9, 23 mutants). Header target: the signed errata §3, §4
and §5 of `docs/decisions/wave1-app-spec.md`, file.h and os.h parts only; the savectl and journal parts belong to their
own beads. Built against the real piece tree (1.23). The journal is not called anywhere: the seam is ordering, and the
caller writes SAVE(PREPARED) from `file_save_witness` between `FILE_MSG_SAVE_PREPARED` and `file_save_publish`.

Each mechanism below states its invariant, the simplest alternative, and the counter-example that defeats it.
Section 9 is the round-2 report: root cause, red and green per finding, the mutant table, sizes and lanes.

## 1. Acquisition and fault registration

**Mechanism.** One bulk job per open or reload (`acquire_work`): canonicalize, open by pinned directory + leaf
(non-blocking), fstat, verify that the canonical entry names the opened inode, read the prefix (≤ `FILE_PREFIX_MAX`,
2^20 B, (G) v1's bound), then copy below the threshold or map at or above it. A mapped view is registered with
`os_fault_register` before anything is published. Registration refusal disposes of the unpublished map and fd and
fails the open (`FILE_ERR_NOSPC`, Q12).

**Prefix custody (round 2, MF1).** The job record has a prefix part (arena, bytes, info, baseline, path, mode, size)
written before `FILE_MSG_PREFIX_READY` and never written again by the job. It also has a final part (backing,
status, oserr). Only the UI frees the record: decode on OPEN_FAILED, or close. The UI borrows the prefix at
PREFIX_READY (`FILE_OPEN_PREFIX`) and withdraws it at OPEN_FAILED (`file_prefix` returns NULL, 0). A failed job releases
only its unpublished backing.

**Invariant.** No readable byte exists outside a registered backing. No prefix reader outlives its bytes. Every
backing's final release retires its registration exactly once, before unmapping, on whichever thread drops the last
owner.

**Alternative defeated.** v1's two jobs (prefix, then open) defeat nothing but size. One job with an advisory prefix
message gives the same first-viewport latency. Round 1's "free the prefix on the worker when the job fails" is the
counter-example: the UI was reading those bytes (§9, MF1).

## 2. Identity: one expectation, one classifier

`file_expectation` is ABSENT or PRESENT(`os_stat`) (Q14). Observation returns ABSENT only for ENOENT/ENOTDIR; any other
failure is `FILE_ERR_IO` with the output untouched. `file_expectation_diff` is the only classifier. `os_stat` gained
`nlink` in round 2 (MF5 ruling). The classifier observes it but never compares it, because every link change already
moves ctime. `file_target` (erratum 3) is the borrowed path/expectation value; file defines it, and savectl copies it.

Path diagnosis (MF8, A15): a name never reaches an ASSERT. The results are:
- empty: `OS_E_INVAL`;
- trailing `/`, the root included: `OS_E_ISDIR` (`FILE_ERR_NOTREG` on open);
- `OS_PATH_MAX` bytes or more, or a leaf over NAME_MAX: `OS_E_NAMETOOLONG`.
A relative path resolves against the working directory. Round 1 accepted those, and the bench and tests use them.
Round 3 (review N-D): the async prepare rewrites the destination with its canonical directory on the worker, so a
relative or symlinked spelling of `file_path(f)` adopts its VERIFIED baseline exactly like the canonical one. The leaf
is kept: a symlink leaf is replaced, never followed, so it is another path.

## 3. Change detection, the validator, Keep

**file_check** combines three things:
- the path observation against the path baseline (both kinds; a failed observation is a change);
- for a MAPPED backing only, the held fd against the backing's baseline, through the same classifier, ctime included
  (MF6), plus TRUNCATED; a failed fd stat is a change (N3);
- for a MAPPED backing only, one closing fault poll.

A copy buffer's old inode backs nothing on screen, so it has no source leg (round 5, review MF-F). Since v2-4xk (owner
read O2) that holds by construction: a copy backing closes its original's descriptor at the end of acquisition, so
`file_check`, Keep and `file_source_validate` have nothing of a copy to observe. There is no mode test. Before round 5 the
fd leg ran for copies too, and Keep re-baselines only the path. So after any foreign change of a copy's original, a
chmod, an in-place rewrite or an atomic replace, every later check reported a change that no Keep could dismiss. The
path leg alone still reports every later change at the path (`t_r5_copy_keep_sticks`, second change).

**The one re-baselining point (MF5, advisor ruling).** The backing stores its acquisition stat immutably, plus one
`_Atomic int64_t ctime_ns`. The publish job does the following when its custody's source is the displaced inode (its
identity is the PRESENT expectation's):
- It fstats the source's held fd immediately before and immediately after its own rename.
- If the pair differs in ctime and a falling link count only, the after ctime becomes the baseline. That requires the
  before value to have been the baseline; otherwise the backing already fails validation, and stays failing.
- Any other difference, or an unobservable pair, is `FILE_PUB_CONFLICT`.
No other code path re-baselines. Round 1's Keep adoption of ctime is cut (MF6). ctime stays in every comparison,
because finding 6 needs it.

**Validator (erratum 5).** `file_backing_validate(ctx, backing)`. A non-null ctx is the struct file, whose installed
backing must be the supplied one. A null ctx selects the backing's own `file_source` through `piece_backing.ctx`, and
only for a backing file created (its acquire/release callbacks are file's). It does one poll and one fstat against the
baseline, takes no allocation and never waits.

**Keep.** A copy backing keeps any disk state. A mapped backing can keep a changed path only while the backing still
validates in full. Any ctime move of the mapped inode refuses Keep with the baseline preserved, and the caller reloads
(A23 rule 7).

**Counter-example that fixes the rule (the reviewer's `keep` probe, now `t_r2_keep_hardlink`).** Inode X has two names,
a and b. Rename c over a: X's link count falls 2 → 1 and its ctime moves. Write b in place at the same size and
restore its mtime: ctime moves again. The fd stat now shows a lower link count, the same size and mtime, and a moved
ctime. That is exactly what the dropped link alone shows.

**Simplest alternatives, defeated.** "Adopt any ctime move once the path names another inode" is round 1's rule, and
the trace defeats it. "Adopt a ctime move explained by a falling link count" is the review's suggestion, and the same
trace defeats it: the count did fall. A held descriptor defeats even "link count 0".

**Product consequence, named.** Keep after a foreign replace-by-rename of a mapped (large) file now always refuses.
So do Save and Save As of that buffer, because prepare's source validation refuses the same moved ctime. This is
MF-A (§10).

## 4. The save file half and temp custody (erratum 4)

**Custody states** (`file_temp_state`, each owning exactly what it says):

| State | What it holds and how it is reached |
|---|---|
| EMPTY | Nothing. |
| SYNCED | Prepare's handoff: a synced, unpublished temp. Publish renames only from here, at most once. |
| INSTALLED_UNSYNCED | The written fd and the original directory, after the directory barrier failed. The retry is barrier-only. |
| HELD | Both descriptors, after VERIFIED, RENAME_UNCERTAIN or CONFLICT, kept for verification, reconciliation or discard. |
| DONE | Nothing: discard or PRE_RENAME cleanup. |

Every owning state also holds the custody's retained `file_source`. Moving custody is a struct copy plus
`file_temp_forget`.

**Unlink authority.** Only `temp_unlink_own` removes a name. It runs only from SYNCED or a PRE_RENAME refusal, and only
while the temp name still names the held fd (identity check). An uncertain rename never unlinks the destination or a
reused temp name (MF2, M18).

**Prepare** does the following, in order:
1. It refuses a PRESENT expectation that is not a regular file, before any open (MF9).
2. It creates the temp `RDWR | CREATE | EXCL`. RDWR is new: verification reads the file back.
3. It writes S and computes the witness.
4. When S reads a mapped backing, it validates that backing's own source in full; the validation's poll is the
   closing poll. Since v2-4xk (owner read O1) the source is the snapshot's own and is not a parameter. Its
   `piece_backing.ctx` is the `file_source` of the file-created mapping (erratum 5); a mapped backing file did not
   create is refused (FILE_ERR_STATE) before any temp exists. The former NULL form let a mapped snapshot lose the
   in-place-rewrite check and write a mixed file with a valid witness (re-check 4, A5c). A changed source is
   FILE_ERR_SOURCE (review N-C). A copy buffer's bytes are private memory: its old inode backs nothing the save
   writes, so that inode's drift cannot corrupt the output, and a copy has no source (round 4, review MF-E). The rule, also in file.h: source
   validation protects bytes read from the source; destination expectation protects what is overwritten. Keep and the
   destination's own expectation remain the checks for what may be overwritten.
5. It applies metadata. The destination opens `READ | NONBLOCK | NOFOLLOW`. When that open is still the expected
   regular file, its metadata is copied (`os_file_copy_metadata`; the existing mode is kept). When it is another kind or
   another inode, the result is `FILE_ERR_CHANGED` without FORCE. When no copy happens, the mode comes from
   `os_file_set_perm`. A destination that exists keeps its observed mode: the expectation's for one the owner cannot
   open (MF-B, round 3: 0060 stays 0060), what is there now under FORCE. Only a name with no destination gets the
   new-file mode `0666 & ~os_creation_mask()` (MF7). Special bits travel only with the owner, that is through the copy.
6. It syncs and captures `fd_stat`.

**Mode (MF7, advisor ruling, a deliberate deviation from v1).** v1 gave a new file 0644 whatever the umask (v1
file.c:908/919 at 6fec2e8). v2 gives `0666 & ~mask`. The mask is captured once, by a constructor in os that runs before
main and so before any thread exists. Round 3 (advisor) replaced that: the mask is read once, at the first call, from
the `Umask:` line of `/proc/self/status`. A read changes nothing, so there is no window and no assumption about
threads or constructor order. If the line cannot be read, the mask is 077, the private side. No `umask(2)` call
remains in `src/`. A later change by the process is not seen. There is no os start entry point to hang the read on, and
a constructor would bring the ordering assumption back, so "at os start" is realized as "at os's first use of it". The two
modes agree under umask 022, and v2 never widens past the user's umask. The temp is created `0600 & ~m`, so it is never
wider than a new file's result (P: (0600 & ~m) ⊆ (0666 & ~m)). For an existing destination, the temp grants group and
other nothing the result lacks. It is owner read/write until the copy applies the predecessor's mode. Narrowing it
further would break the copy itself: setting a user xattr needs owner write on the inode, even through the fd.

**Publish** does the following, in order:
1. It rechecks the destination (unless FORCE).
2. It takes the before-stat of a displaced source.
3. It renames once, NOREPLACE for an absent expectation. EXIST and NOTSUP are PRE_RENAME: nothing was renamed, and the
   temp is cleaned up. Any other error is classified by observation, not by errno (round 3, review N-B):
   - the temp name still names the held fd and the destination is still what it was JUST BEFORE the rename: nothing
     was renamed, because a rename removes its source name. That is PRE_RENAME, and the temp is removed (still ours,
     definitely unpublished). The destination clause is round 4 (review R3-A). Without it, a rename that was
     performed, followed by a foreign rename moving the destination back onto our exact temp name, looked "not
     renamed", and file then unlinked that inode and left the destination absent. Round 5 (review R4-A): the baseline
     is an observation taken immediately before `os_rename_at`, in every mode. Without FORCE it is the recheck's,
     which equals the expectation. Under FORCE it is what the rename could displace, so a stale FORCE expectation
     no longer turns a definite "not renamed" into UNCERTAIN with a leaked temp. A failed pre-rename observation is
     a refusal before rename. No errno is trusted for any of this;
   - the destination names the held fd and the temp name is gone: the rename was performed despite the report, so
     publish continues;
   - anything else is RENAME_UNCERTAIN, and custody goes to HELD with nothing unlinked.
4. It runs the rebaseline pair (§3), for a MAPPED displaced source only (only a mapped snapshot has a source, O1). The verdict, `file_source_pair` OURS or
   FOREIGN, stays in custody. A copy's old inode is nobody's evidence: before round 5, a drift of it in the window
   turned our own installed text into CONFLICT (review R4-B, the third MF-E site, §14).
5. It syncs the directory, a FOREIGN pair included (round 3: the rename happened, so the barrier is owed). On
   failure, custody goes to INSTALLED_UNSYNCED.
6. It verifies that the path names the written fd, whose size and mtime still equal `fd_stat`. The rename moves only
   ctime, so a foreign in-place write into our installed inode is a CONFLICT (N2, answered: `fd_stat` is now used). A
   FOREIGN pair is CONFLICT at this and every later verification, so no retry turns it into VERIFIED. Custody goes to
   HELD.

**Retry** (`file_temp_retry_barrier`) only syncs the original directory and re-verifies. It never renames. From HELD,
after an uncertain rename, it first proves that the path names the held fd, and without that proof it syncs nothing.

**file_temp_verify** compares the named destination to the held fd. It then reads the fd back, checking identity, size
and the full content CRC32C against the prepared witness. Finally it re-takes the fd stat and the path identity, which
must be unchanged (a stable observation). It returns the post-rename expectation and the CRC32C over the first
min(size, 4096) bytes. 4096 is `FILE_WIRE_PREFIX_BYTES`, restating journal.h `JOURNAL_PREFIX_BYTES`, because
file < journal. The read-back buffer is 64 KiB: (E) the syscall count is size/65536, and the CRC dominates; it is not a
gate.

**file_temp_recover** opens a PREPARED's named candidate and its parent, non-blocking with no leaf follow. On a stable
match to the whole witness, it transfers them into INSTALLED_UNSYNCED. Otherwise it releases everything and leaves the
temp EMPTY. What the name is decides the class, never a retryable I/O error that savectl would repeat on every
start:
- a symlink or directory is FILE_ERR_NOTREG (round 3, review N-F);
- an absent name (NOENT, NOTDIR) or an unreadable one (ACCESS, for example an owner-unreadable 0060 file that MF-B
  installed) is FILE_ERR_CHANGED, a mismatch, with the oserr kept for the diagnosis (round 4, review R3-C). `file_save_write`, the one-shot form, discards retained custody before it returns.

**NOTSUP fallback (unchanged).** None. An absent target on a filesystem without atomic exclusion is refused, because
observe-then-REPLACE is the v1 race (Q14). N1 (the recheck-then-REPLACE window for a PRESENT target) stays open by
plain rename. Publish-by-exchange (`docs/decisions/wave1-publish-by-exchange.md`) is a later bead, by ruling.

## 5. Object lifecycle, messages, close

**FSMs (N4).** Every lifecycle is one enum handled by `switch` under `-Wswitch-enum`, with no `default:` on any of
them:
- `file_open_state`: NONE, PREFIX, READY, ATTACHED, FAILED. It replaces `prefix_ready`, `open_ready` and `attached`.
- `file_reload_state`: NONE, ACQUIRING, READY. It replaces `reload_pending`.
- `file_save_phase`: IDLE, PREPARING, PREPARED, PUBLISHING, UNSYNCED, HELD, CANCELLING. It replaces `save_abandoned`.
- `file_save_op`, which replaces round 1's `int` with `default: ASSERT`.
- `file_watch_state`, which replaces `watching`.
- `file_job_progress`, which is worker-private across continuations.
`tree_from_backing` lost its `default:`. The one remaining `default:` cases sit on `work_msg.kind` (a `uint32_t` wire
value, not an enum) in decode.

**Messages (N8).** Decode accepts a message only if its `work_msg` slot, epoch and generation equal the handle and
generation of the file slot it names. A superseded job, or a message to reused storage, is refused. `file_close_begin`
cancels every handle the file ever submitted, finished or not, so every undrained message of this file is stale in the
pool. Storage may then be freed after `file_close_finish`. The single-consumer rule for `file_msg_decode` stays as
file.h states it.

**Close (MF3).** Readiness is physical completion of every handle (`work_handle_finished`). It no longer requires a
decoded result. Finish disposes of undelivered records: the backing and the prefix of a dropped OPEN or RELOAD result.

**Async save phases (MF2, MF4).** SAVE_DONE settles by custody:
- PRE_RENAME: IDLE.
- INSTALLED_UNSYNCED: UNSYNCED.
- VERIFIED, RENAME_UNCERTAIN, CONFLICT: HELD. A VERIFIED save to `file_path(f)` adopts the installed baseline.
`file_save_begin` is BUSY while any custody is held. `file_save_abandon` discards from PREPARED, UNSYNCED or HELD.

With a job in flight, abandon cancels it, and the phase becomes CANCELLING. Once the handle is physically finished, the
next non-const call settles it from the job's record, exactly as its message would have:
- a synced, unpublished temp is discarded;
- every exposed effect is kept (the verified baseline is adopted; UNSYNCED or HELD custody stays for the caller).
The classified outcome stays readable.

**No I/O in const queries (N5).** `file_save_busy` and `file_save_phase_of` are pure. busy is
`!work_handle_finished` in CANCELLING, and phase_of reports the phase the settle will produce. The reap (unlink, close)
runs only from non-const entry points: abandon, begin, publish, retry, check, close.

**Alternative defeated.** Round 1 reaped from the const queries through a cast. That made a query an unlink. It also
discarded RENAME_UNCERTAIN evidence and skipped the VERIFIED adoption (MF4).

## 6. Reload and the watch

Unchanged from round 1, apart from the enums. Reload acquisition lives in file (§1.5(h)). `file_reload_tree` adopts the
new backing, and until then the old tree, registration and baseline are untouched. The watch is an owned `os_watch`,
one per file, with no process global.

## 7. What v1 kept, what was cut

Kept:
- the temp-name shape (the NUL is now counted for two 20-digit counters, N9);
- the six step hooks (`FILE_TEST_HOOKS` only);
- the prefix and EOL scan;
- the copy-versus-map threshold;
- metadata copy;
- the order write → sync → rename → dirsync → verify.
The mode rule changed deliberately (§4).

Cut:
- `file_id` and the second comparator;
- `file_snapshot_backing`;
- `file_attach`;
- the global watch registry;
- `_WIN32` blocks;
- the UI close spin and the worker publish sleep;
- round 1's Keep ctime adoption.
Round 1's "permission bits are not preserved / no fchmod seam" text is withdrawn. 1.28 copies the mode, and round 2
adds `os_file_set_perm` and `os_creation_mask`.

## 8. os changes carried by this bead

- `os_stat.nlink`.
- `os_file_set_perm` (fchmod through the descriptor; `fchmod` was already granted to os).
- `os_creation_mask`: read once from `/proc/self/status`, 077 if unreadable (round 3). The round 2 `umask` grant is
  withdrawn from `tools/system-symbols.txt`.
- Two process globals in `os_posix.c`: `creation_mask` and its `os_once` guard. They are written only inside the once
  and read only afterwards. This entry is the decision record CLAUDE.md requires for a global not named in PLAN.

Tests:
- `tests/os_test.c` `case_modes` covers the mask against the live umask (the test itself reads it with umask(2),
  outside src/), creation `0600 & ~m`, set_perm 0640 and 0600, and nlink 1 → 2 → 0.
- `tests/file_test.c` `t_r3_creation_mask` re-executes the suite twice. Under umask 027 the value is 027. With the
  `/proc/self/status` open refused (`--wrap=openat`), it is 077.

## 9. Round 2 report

Measurement stamp for the bench: (M)[AC] BAT0 = Not charging, load1 = 0.27, 2026-11-25 04:01 CET.
- open_copy_1MiB: p50 = 2,242,972 ns, p99 = 2,661,726 ns;
- open_mmap_1MiB: p50 = 992,194 ns, p99 = 1,619,466 ns;
- save_1MiB: p50 = 4,283,778 ns, p99 = 6,225,450 ns.
n = 100 each. These are tracked numbers, not gates.

### Red and green per finding

The red runs were on round 1 with the new tests (`build/r2/red-round1.log`), and the green runs on round 2
(`build/r2/green-round2.log`). Each test runs alone with `build/san/tests/file_test <name>`.

| # | Test | Red on round 1 | Root cause | Green |
|---|---|---|---|---|
| MF1 | `t_r2_prefix_after_failed_open` | `FAIL !file_prefix_ready(&f1)`: the borrowed prefix outlived its unmapped arena | The prefix had two owners. The UI borrowed it while the worker freed it on failure and rewrote the whole record (`*r = keep`). A coordinating boolean (`prefix_ready`) stayed true across OPEN_FAILED. | ok |
| MF2 | `t_r2_uncertain_rename` | `FAIL count_temps(dir) == 1`: discard unlinked the evidence, and async custody was unreachable | Custody had no state for "held after publish". RENAME_UNCERTAIN stayed SYNCED, which looked unpublished, so discard unlinked. The async phase dropped to IDLE with live descriptors. | ok (HELD; discard closes and never unlinks) |
| MF3 | `t_r2_close_after_dropped_result` | `FAIL os_now_ns() < deadline`: close never ready | Close readiness required the slot to be returned to IDLE, which only decode did. A result whose message cancellation or a full mailbox dropped could never be reached. Readiness was logical, not physical. | ok (readiness = `work_handle_finished`) |
| MF4 | `t_r2_abandon_while_publishing` | `FAIL !file_check(&f1, &reasons)`: our verified save read as foreign | The reaper treated every cancelled job as "nothing happened". It set IDLE and discarded whatever custody held, ignoring the classified outcome the job had already produced. | ok (settled from the record; HELD, baseline adopted, evidence kept) |
| MF5 | `t_r2_validate_after_own_save` | `FAIL file_backing_validate(&f1, b)` after our own VERIFIED save | Our rename drops the old inode's link, which moves its ctime. The validator compares ctime, and nothing re-baselined the backing for our own rename. | ok (the rename pair re-baselines) |
| MF6 | `t_r2_keep_hardlink` | `FAIL file_resolve_keep(&f1) == FILE_ERR_CHANGED`: foreign bytes kept | Keep inferred "the ctime move is the dropped link" from the path naming another inode. That inference is unsound (counter-example in §3). The fd leg of `file_check` omitted ctime. | ok (mapped Keep requires full validation; the fd leg uses the classifier) |
| MF7 | `t_r2_new_mode` | `FAIL ... == 0644` (it was 0600) | os had no seam for the creation default, so the temp's private 0600 became the file's mode. | ok (umask 022 → 0644; 077 → 0600; an existing 0640 is kept; the temp is never wider) |
| MF8 | `t_r2_bad_names` | the child died by SIGABRT, `file.c:35: ASSERT failed` | `split_path` treated input-shaped conditions (trailing slash, overlong leaf, the root on open) as invariants. | ok (OS_E_ISDIR, NAMETOOLONG, INVAL; NOTREG for "/") |
| MF9 | `t_r2_fifo_destination` | the child died by SIGALRM (blocked) | The metadata open was blocking, and the expectation's kind was never checked before it. | ok (NOTREG before any open; a swapped-in FIFO gives CHANGED without blocking) |
| MF10 | `t_r2_exist_race`, `t_r2_cleanup_paths`, `t_r2_barrier_retry_async`, `t_r2_check_fault_poll`, `t_r2_source_validation`, `t_r2_mapped_cancel_lease`, plus a rename counter in `t_save_dirsync_retry` | green on round 1 (these lines were implemented but untested); the red runs are the mutants below | No test reached the branches: NOREPLACE EXIST, leak counts, async retry, poll-only fault, source validation, MAPPED cancel with retire and unmap counts. | ok; every mutant is killed |

The MF10 fault-spec row runs on a MAPPED open (threshold 1, one registration counted). The running save blocks at
MID_WRITE. The tree and snapshot are dropped, and close begins, which cancels the job. While the job runs, there are 0
retires, 0 unmaps and a pristine poll. After physical completion, `file_close_finish` performs exactly 1 retire and
1 unmap of that backing, and the poll then gives NOENT. The spec's "assertion-enabled child" half does not apply:
`os_fault_retire` returns void, so there is no failed retire to report.

N2 was answered by using `fd_stat` (§4). N3: a failed fd stat is a change. N4, N5 and N8 are in §5. N9:
- The empty `if`, the unused parameters and the temp-name NUL are fixed.
- The garbled header comment was rewritten.
- `file_crc32c` still builds its table per call. It is a nit with no trace.

### Mutant table

`build/r2/mutate.py`, adapted from the reviewer's script, re-expresses each surviving mutant against the round-2 code.
Each one is applied, the san suite is rebuilt, the named test runs, and the mutant is reverted. `cmp` against the saved
base passed afterwards.

| # | Mutation | Killed by |
|---|---|---|
| M3 | leak the temp on a temp-fsync failure | `t_r2_cleanup_paths` (count_temps/fds) |
| M4 | leak the temp on NOREPLACE EXIST | `t_r2_exist_race` |
| M5 | leak the temp on a pre-rename CHANGED | `t_r2_cleanup_paths` |
| M7 | the reaper forgets an abandoned synced temp | `t_r2_cleanup_paths` |
| M8 | close_finish leaks custody | `t_r2_cleanup_paths` |
| M9 | the prepare failure path (cancel, write, source) leaks the temp | `t_r2_cleanup_paths` |
| M11a | the sync barrier retry renames again (error ignored) | `t_save_dirsync_retry` (rename counter) |
| M11b | the async barrier retry re-runs the whole publish (FORCE) | `t_r2_barrier_retry_async` |
| M12 | an absent target renamed with plain REPLACE | `t_r2_exist_race` |
| M15 | file_check drops the closing fault poll | `t_r2_check_fault_poll` |
| M18 | every rename error classed PRE_RENAME and the temp unlinked | `t_r2_uncertain_rename` |
| M20 | a verified async save does not adopt the baseline | `t_r2_barrier_retry_async` |
| M21 | prepare skips the retained-source validation | `t_r2_source_validation` |

13 of 13 were killed (P, a count of the rows). The brief says "twelve" but lists thirteen; all thirteen are here.

### Sizes

Changed lines against round 1 (`diff`, + added / − removed):

| File | Added | Removed |
|---|---|---|
| `src/file/file.c` | 901 | 544 |
| `src/file/file.h` | 304 | 171 |
| `src/os/os.h` | 13 | 0 |
| `src/os/os_posix.c` | 19 | 0 |
| `tests/file_test.c` | 846 | 29 |
| `tests/os_test.c` | 37 | 0 |
| `fuzz/file_fuzz.c` | 12 | 3 |
| `bench/file_bench.c` | 1 | 1 |
| `Makefile` | 1 | 1 |
| `tools/system-symbols.txt` | 1 | 0 |

Comment-free, non-blank lines (`build/r2/ncloc.py`):

| File | Before | After |
|---|---|---|
| `file.c` | 1,558 | 1,873 |
| `file.h` | 259 | 286 |
| `os.h` | 241 | 244 |
| `os_posix.c` | 1,286 | 1,301 |

Together, file.c and file.h now come to 2,159 lines, against v1's src/file core of 1,664 (given in the brief). Most of
the growth comes from three sources:
- the errata's new surface (`file_temp_verify`, `file_temp_recover`, the stable read-back witness check, the rename
  pair);
- the explicit-FSM rule (file.c now has 184 case labels);
- the metadata and mode split.
The tests grew more than the code.

## 10. Open items (advisor)

**MF-A: open, v2-hy8, design under signature (docs/decisions/wave1-file-source-witness.md).** The defect: edits to a
mapped file after a foreign replace-by-rename cannot be saved anywhere. A foreign rename
over the path drops the old inode's link and moves its ctime. The validator then refuses those intact bytes forever,
by the round 2 rule. So Keep, Save, Save As to a fresh name, and a conflict checkpoint that reads the mapped spans are
all refused; only reload remains, and it discards the edits. The reviewer's candidate is a content hash taken off path
after acquisition, re-checked on a ctime-only drift. Round 3 does not change this behaviour.

**MF-C: stated limit until v2-hy8, which closes it.** The limit: the rename pair can absorb a foreign rewrite inside
its window. The pair
re-baselines the displaced backing to a foreign rewrite exactly when all of these coincide:
1. The displaced inode is writable by another process through a second name (a hard link) or through a descriptor it
   already holds. The destination path itself names our new inode from the rename on.
2. That process writes it between our `rename(2)` returning and our after-fstat of the held descriptor. Those are two
   consecutive syscalls on the publish worker; only the test-only RENAMED step hook runs between them.
3. The write leaves the size unchanged.
4. The writer restores the mtime exactly (`touch -r`, `cp -p`, `rsync -t` and similar), so only ctime moves.
5. The write changes no kind, mode, owner or group, and adds no link: a link added in the window keeps the link count
   from falling, and that is refused (`t_r3_source_conflict`, relink case).

The pair then shows only "ctime moved, link count fell", which is exactly what our own rename shows. The after ctime
becomes the baseline, and the validator accepts the foreign bytes as original; undo by reference would restore them.
Without condition 2, prepare's source validation or the next validation refuses. Without condition 4, the pair is
FOREIGN. The window is the same class as N1 (recheck-then-REPLACE): inherent to plain rename plus a stat pair, not
to the code.

## 11. Round 3 report

Input: `docs/reviews/wave1-L2-1-opus-recheck.md`; the advisor's scope items 1–5. Red runs on the round 2 code are in
`build/r3/red-round2.log`, green runs in `build/r3/green-round3.log`. Each test runs alone with
`build/san/tests/file_test <name>`.

### Red and green per item

| Item | Test | Red on round 2 | Root cause | Green |
|---|---|---|---|---|
| 1 MF-B | `t_r3_unreadable_dest` | `FAIL ... == 0060`: an owner-unreadable 0060 destination became 0644, without and with FORCE | The fallback for "metadata not copied" was the new-file default, whatever the reason the copy did not happen. A destination that exists but cannot be opened was treated like no destination. | ok: the observed mode is kept; the default applies only to a name with no destination |
| 2 MF-D | `t_r3_verify`, `t_r3_recover`, `t_r3_held_retry_proof` | recover of a symlink: `FAIL ... == FILE_ERR_NOTREG` (it was IO, OS_E_LOOP). The other assertions were already green; their red is the mutants (X6, X7, X9, X13). | The NOFOLLOW open's ELOOP fell into the generic I/O path, so a foreign symlink read as "retry later". The rest was implemented but untested. | ok: content mismatch, re-stat mismatch, a name that moves between its two looks, symlink (CHANGED for verify, NOTREG for recover), and a HELD retry that syncs nothing until proven, then settles VERIFIED |
| 4a N-B | `t_r3_rename_not_performed` | `FAIL out.pub == FILE_PUB_PRE_RENAME`: EIO or EISDIR with nothing renamed gave RENAME_UNCERTAIN, HELD, and a temp left forever | The classification trusted the errno class: every error other than EXIST/NOTSUP was "uncertain". The kernel's own evidence was never looked at. | ok: classified by observation (§4); PRE_RENAME, temp removed, async IDLE, `file_check` clean |
| 4b N-C | `t_r3_source_conflict` | `FAIL calls_dir_sync == syncs + 1`: a FOREIGN pair skipped the barrier, and a retry then gave VERIFIED | The source verdict was a return path, not state: CONFLICT returned early, and custody kept no memory of why. | ok: the barrier runs; the verdict lives in custody (`file_source_pair`); retries stay CONFLICT; the validator stays false |
| 4c N-D | `t_r3_relative_own_path` | `FAIL file_baseline(..) == installed`: a relative self-save read as an external change | Own-path adoption compared spellings (`strcmp(save_dest, f->path)`), but `f->path` is canonical and the destination was not. | ok: the prepare job canonicalizes the directory |
| 5 umask | `t_r3_creation_mask` | `FAIL run_child("mask_fallback", ...)`: the constructor read the live mask, and nothing could make it fall back | The capture was a set-and-restore at constructor time, which no open failure can affect, and it rested on "no thread before main". | ok: `/proc/self/status`, read once; 077 when unreadable; under umask 027 the value is 027 |

Item 3 is the mutant table below. The round 2 tests `t_r2_uncertain_rename` and `t_r2_abandon_while_publishing` used
"EIO with nothing renamed" as their uncertain case, which round 3 reclassifies as before-rename. They now use a true
uncertain case: the temp is moved to a third name and EIO is returned, so neither name proves anything. Their
evidence assertion follows the temp to that name.

### Mutant table (item 3)

`build/r3/mutate3.py` re-expresses each surviving attack mutant of `build/review-probe/mutate2.py` against the round 3
code. Each one is applied, the san suite is rebuilt, the named test runs, and the mutant is reverted. `cmp` against
the saved base passed afterwards.

| # | Mutation | Killed by |
|---|---|---|
| X1 | the rebaseline accepts any pair difference | `t_r3_source_conflict` (grow case) |
| X2 | the rebaseline ignores the falling link count | `t_r3_source_conflict` (relink case) |
| X3 | the rebaseline does not require before == baseline | `t_r3_rebaseline_needs_baseline` |
| X4 | decode ignores the epoch | `t_r3_decode_identity` |
| X5 | decode ignores the generation | `t_r3_decode_identity` |
| X6 | the witness check skips the content CRC | `t_r3_verify` |
| X7 | the witness check skips the stable re-stat | `t_r3_verify` |
| X8 | `temp_unlink_own` drops the identity check | `t_r3_unlink_identity` |
| X9 | the HELD retry skips the installation proof | `t_r3_held_retry_proof` |
| X13 | the witness check skips the path stability recheck | `t_r3_verify` |
| X14 | VERIFIED adoption for a save to another path | `t_r3_saveas_keeps_baseline` |
| X15 | close readiness ignores the reload slot | `t_r3_close_waits_reload` |
| X16 | the installation proof ignores the `fd_stat` mtime (N2) | `t_r3_installed_touched` |
| X18 | the null-ctx validator accepts any backing | `t_r3_null_ctx_validator` |

14 of 14 were killed (P, a count of the rows).

### Sizes

Changed lines against round 2 (`diff`, + added / − removed):

| File | Added | Removed |
|---|---|---|
| `src/file/file.c` | 122 | 42 |
| `src/file/file.h` | 12 | 0 |
| `src/os/os.h` | 6 | 7 |
| `src/os/os_posix.c` | 45 | 7 |
| `tests/file_test.c` | 596 | 17 |
| `Makefile` | 1 | 1 |
| `tools/system-symbols.txt` | 0 | 1 |

Comment-free, non-blank lines (`build/r2/ncloc.py`):

| File | Before round 3 | After |
|---|---|---|
| `file.c` | 1,873 | 1,932 |
| `file.h` | 286 | 292 |
| `os.h` | 244 | 244 |
| `os_posix.c` | 1,301 | 1,332 |

## 11a. Round 4 report

Input: `docs/reviews/wave1-L2-1-opus-recheck2.md` (MF-E, R3-A, R3-C), with the advisor's rulings. Red runs on the
round 3 code are in `build/r4/red-round3-corrected.log`, green runs in `build/r4/green-round4.log`.

| Item | Test | Red on round 3 | Root cause | Green |
|---|---|---|---|---|
| 1 MF-E | `t_r4_copy_after_foreign_save` | the first Save after a foreign atomic save and Keep was refused with CHANGED (`file_test.c:1095`) | Prepare validated the lent source for every buffer, comparing the copy backing's held fd stat, ctime included, with its acquisition. A foreign rename-over moves that inode's ctime, and nothing re-baselines a copy, so every later save of a copy buffer was refused. The check protected nothing: a copy's text is private memory. | ok: Save, Save with FORCE and Save As each write the edited text; a non-FORCE save over an un-kept foreign change still refuses (the destination expectation) |
| 1 control | `t_r4_mapped_still_refuses` | green (as it must be) | — | ok: a mapped buffer still refuses Keep and Save As after the same foreign save (MF-A, v2-hy8) |
| 2 R3-A | `t_r4_rename_back` | PRE_RENAME, and our installed inode at the temp name was unlinked, leaving the destination absent | "Not renamed" was inferred from the temp name alone; a foreign rename could put our installed inode back there. | ok: RENAME_UNCERTAIN, HELD, nothing unlinked, before or after discard |
| 3 R3-C | `t_r4_recover_unreadable_absent` | FILE_ERR_IO (ACCESS), and the same for NOENT | The open's failure fell into the generic I/O path, which savectl retries on every start. | ok: FILE_ERR_CHANGED with oserr ACCESS, then NOENT; custody EMPTY and no fd leaked |

The first red run used a version of `t_r4_copy_after_foreign_save` whose last case wrongly expected PREPARED. Its
red, on the first Save, was re-taken with the corrected test on the round 3 code. The round 4 file.c was restored
byte-for-byte (`cmp`) afterwards.

Changed lines against round 3 (`diff`, + added / − removed):

| File | Added | Removed |
|---|---|---|
| `src/file/file.c` | 20 | 12 |
| `src/file/file.h` | 8 | 4 |
| `tests/file_test.c` | 152 | 1 |

Comment-free, non-blank lines (`build/r2/ncloc.py`):

| File | Before round 4 | After |
|---|---|---|
| `file.c` | 1,932 | 1,934 |
| `file.h` | 292 | 292 |

## 11b. Round 5 report

Input: `docs/reviews/wave1-L2-1-opus-recheck3.md` (MF-F, R4-A, the R4l survivor), with the advisor's rulings. Red runs
on the round 4 code are in `build/r5/red-round4.log`, green runs in `build/r5/green-round5.log`.

| Item | Test | Red on round 4 | Root cause | Green |
|---|---|---|---|---|
| 1 MF-F | `t_r5_copy_keep_sticks` | after a chmod and Keep, `file_check` still reported a change (`:2319`) | `file_check`'s source leg compared a copy's held fd with its acquisition stat. Keep re-baselines only the path, and nothing re-baselines a copy source, so a copy buffer stayed "changed" forever. This is MF-E's rule broken at a second site. | ok, for chmod, in-place rewrite and atomic replace: Keep sticks and stays clean after a Save, and a second foreign change at the path is reported again |
| 2 R4-A | `t_r5_force_not_renamed` | under FORCE with a stale expectation, EIO gave UNCERTAIN, HELD and a leaked temp (`:2364`) | Round 4 compared the after-look with the expectation, which FORCE never rechecked, so a definite "not renamed" could never be proved. | ok: EIO, EACCES and a real EISDIR (the name is now a directory) each give PRE_RENAME, DONE, no temp and no fd leaked |
| 3 R4l | `t_r5_recover_transient` | green on round 4; red is mutant B9b | The rule was implemented but no test pinned "every other error keeps the obligation". | ok: EIO and EMFILE on recover's open stay FILE_ERR_IO, and the next attempt recovers. The rule is in file.h, in one sentence. |
| 4 third site | `t_r5_copy_pair` | our installed text reported CONFLICT (`:2424`) | The rename pair compared a copy source's fd stat, which protects nothing (review R4-B). MF-E's rule broken at a third site, found by the enumeration. | ok: VERIFIED, the text installed, `file_check` clean |

## 12. Outside scope, reported only

- **MF-A and MF-C**: see §10 (v2-hy8).
- **Custody hand-over to savectl** (review N-H): the async object keeps custody in `f->save_temp` with no take
  call. That belongs to savectl's bead.
- **Publish backpressure spins.** `publish_or_continue` re-queues through `work_continue` on every invocation while the
  mailbox is full, so a bulk worker loops (CPU, not a sleep) until the UI drains. Round 1 behaved the same. It needs a
  wake-on-drain primitive in work.
- **Chown limitation:** bead v2-jh7 (Tobias). **Publish-by-exchange (N1):** a later bead, by ruling.
- **file_crc32c** rebuilds its 1 KiB table per call (N9 nit). There is no trace.
- **The reviewer's suggested separate "source drift" bit** in the outcome (N-C) is not added. Round 3 keeps CONFLICT
  for both a foreign destination and a FOREIGN pair, as the advisor scoped it. Savectl's CONFLICT_CANCEL therefore
  still conflates the two.
- **The rename pair for a COPY source** (review MF-E, last bullet; R4-B) was fixed in round 5: it is the third MF-E
  site (§14, A6).
- **Round 5 survivors and unpinned branches, by ruling elsewhere:**
  - the destination-comparison weakenings in `observe_rename` (presence only, identity only, metadata ignored;
    R4b–R4d), and R3-B: v2-4xk;
  - to the backlog:
    - the equivalent closing poll A5c;
    - recover NOTDIR (R4j);
    - recheck2's N13/N14 (`canonical_dest` spellings) and N16/N18 (the FORCE-over-another-inode mode, the
      vanished-name mode);
    - A12 (a diagnosis branch reachable only through a race);
    - the fd-stat failure branches of A2 and A8, which have no seam: a held fd's fstat fails only on device error.
- **`file_save_begin` still lends a copy buffer's source.** The reference is now unused by prepare and publish. It is
  harmless (it pins one fd), and dropping it would change the custody contract that savectl's bead owns.
- **R3-B, R3-D, the 15 surviving round 3 mutants and X12** go to the post-landing test bead, by ruling.
- **Worklog and HANDOFF** were not written. Under Law 3 the worker does not touch session state; the coordinator does.

## 13. Lane results

Round 5 stamp: BAT0 = Charging, load1 0.19 at the check start and 0.78 at the tsan start (M), 2026-11-25
20:24–20:27 CET. Logs are in `build/r5/lane-*.log`.
- `nice make -j2 check CONTRACT_CHECK_DISPLAYS=:180-:189`: exit 0, `check: ok`.
  - check-layers: 6 isolated layer links;
  - check-san: 33 binaries, `file_test: ok (71 tests)`, `os_test: ok`;
  - check-law2: 9 release suites, `law2_file_test: ok`;
  - contract: PASS 64.
- `nice make -j2 check-tsan`: exit 0. 13 threaded suites passed, `file_test: ok (71 tests)`.
- `nice make -j2 fuzz-smoke`: exit 0. 16 fuzzers replayed their seeds.

Round 4 stamp: BAT0 = Not charging, load1 0.32 at the check start and 0.89 at the tsan start (M), 2026-11-25
06:47–06:50 CET. Logs are in `build/r4/lane-*.log`.
- `nice make -j2 check CONTRACT_CHECK_DISPLAYS=:180-:189`: exit 0, `check: ok`.
  - check-layers: 6 isolated layer links;
  - check-san: 33 binaries, `file_test: ok (60 tests)`, `os_test: ok`;
  - check-law2: 9 release suites, `law2_file_test: ok`;
  - contract: PASS 64.
- `nice make -j2 check-tsan`: exit 0. 13 threaded suites passed, `file_test: ok (60 tests)`.
- `nice make -j2 fuzz-smoke`: exit 0. 16 fuzzers replayed their seeds.

Round 3 stamp: BAT0 = Not charging, load1 1.30 at the check start and 1.92 at the tsan start (M), 2026-11-25
05:14–05:17 CET. Logs are in `build/r3/lane-*.log`.
- `nice make -j2 check CONTRACT_CHECK_DISPLAYS=:180-:189`: exit 0, `check: ok`.
  - check-layers: 6 isolated layer links;
  - check-san: 33 binaries, `file_test: ok (56 tests)`, `os_test: ok`;
  - check-law2: 9 release suites, `law2_file_test: ok`;
  - contract: PASS 64.
- `nice make -j2 check-tsan`: exit 0. 13 threaded suites passed, `file_test: ok (56 tests)`.
- `nice make -j2 fuzz-smoke`: exit 0. 16 fuzzers replayed their seeds.

The first `check` attempt failed at check-symbols. The release build's fortify turned the `/proc/self/status`
`read` into `__read_chk`, which is not granted. The read now goes through `os_file_read` / `os_file_close`, and all
three lanes were rerun from the start.

Round 2 (for the record):

Stamp: BAT0 = Not charging, load1 0.09 at the start and 0.73 at the tsan start (M), 2026-11-25 04:04–04:09 CET. Logs
are in `build/r2/lane-*.log`.
- `nice make -j2 check CONTRACT_CHECK_DISPLAYS=:180-:189`: exit 0, `check: ok`.
  - check-layers: 6 isolated layer links;
  - check-san: 33 binaries, `file_test: ok (41 tests)`, `os_test: ok`;
  - check-law2: 9 release suites, `law2_file_test: ok`;
  - contract: PASS 64.
- `nice make -j2 check-tsan`: exit 0. 13 threaded suites passed, `file_test: ok (41 tests)`.
- `nice make -j2 fuzz-smoke`: exit 0. 16 fuzzers replayed their seeds, `file_fuzz` included.

## 14. The enumeration: every source and destination check in file.c (round 5; revised by v2-4xk)

Method: every site in `src/file/file.c` that reads, compares or requires the identity or state of (a) the original
source, the acquisition's inode, held fd or mapping; or (b) the destination, the name being saved to, recovered or
watched. Each site gets one mutant (`build/r5/mutate5.py`) that removes or weakens it. The named test must fail; the
results are in `build/r5/mutations-all.txt`, and the v2-4xk mutants are in `build/v4xk/mutations-all.txt`. Line
numbers are file.c as of round 5, with v2-4xk's moved sites noted. The rule from the MF-E ruling decides the kinds
column: a source check applies only where bytes are read from the source, which means MAPPED. Since v2-4xk (O1, O2)
that is by construction. A copy has no source in custody and holds no original descriptor after acquisition, so
COPY appears for a source check only at acquisition, where the copy's bytes are read from that fd.

### (a) The original source

| # | file.c | Function | Kinds | What it reads or requires | Killed by (mutant) |
|---|---|---|---|---|---|
| A1 | 267 | `backing_poll_changed` | mapped (copy: none) | the fault epoch of the registration | `t_r2_check_fault_poll` (A1: never polls) |
| A2 | 329 (v2-4xk: 326) | `file_source_validate` | mapped. A copy holds no original and validates by construction (O2). | the held fd's stat equals the baseline (ctime included), and the poll is pristine | `t_change_in_place` (A2: fd stat ignored); `t_x_copy_holds_no_fd` (O2b: a copy observed) |
| A3 | 340–352 (v2-4xk: 340–359) | `file_backing_validate` | mapped (copies have no piece backing) | the supplied backing is this acquisition: ctx, callbacks, bytes and len, fault id; then A2 | `t_r3_null_ctx_validator` (A3a ctx, A3b callbacks, A3c bytes/len, A3d fault id) |
| A5 | 610–620 (v2-4xk: 526, 535, 621) | `temp_prepare_core` | mapped (MF-E; O1) | the source is the snapshot's own: a file-created mapping, retained, validated in full after the write (its poll is the closing poll); a mapping file did not create is refused | `t_r2_source_validation` (A5a: skipped); `t_x_mapped_snapshot_source` (O1b: skipped); `t_x_foreign_mapped_backing` (O1a: foreign accepted). A5b (copy validated too) can no longer be expressed: a copy has no source. A5c is deleted in v2-4xk: with O1 every mapped snapshot has its source, whose validation polls the same fault id first, so the separate poll was unreachable-distinct. That holds because prepare requires the backing's bytes, length and fault id to be its source's own (§17, `t_x_spliced_backing`). |
| A6 | 721–732, 823–825 (v2-4xk: 728) | `source_displaced`, and the rename pair's before-stat in `temp_publish_core` | mapped, by construction since v2-4xk (a copy has no source; no mode test) | the custody's source is the displaced inode (identity equals the PRESENT expectation's). A copy is not checked, so a foreign write into the destination during our rename goes unreported (R5-A, a sub-window of N1) | `t_r5_copy_pair` (copy installs VERIFIED); `t_r5_mapped_saveas_pair` (A6b: identity dropped). A6a (the mode gate) is gone: there is no gate left to drop. |
| A7 | 740–758 | `source_rebaseline` | mapped | the before/after fstat pair of the displaced source; before equals the baseline | `t_r2_validate_after_own_save` (A7a: never stores); `t_r3_source_conflict` (A7b any difference, A7c link count); `t_r3_rebaseline_needs_baseline` (A7d) |
| A8 | 1908–1927 (v2-4xk: 1915) | `file_check` (source leg) | mapped, by construction since v2-4xk (the leg runs while the backing holds the original's descriptor; a copy closed its own) | the held fd's stat against the baseline, TRUNCATED, the fault poll | `t_r5_copy_keep_sticks` (copy Keep sticks); `t_r2_keep_hardlink` (A8b: ctime); `t_r2_check_fault_poll` (A8c: poll); `t_sigbus` (A8d: TRUNCATED); `t_x_copy_holds_no_fd` (O2a: a copy keeps its descriptor) |
| A9 | 1955–1960 (v2-4xk: 1960) | `file_resolve_keep` | mapped; a copy validates by construction (A2) and keeps anything | the backing still validates in full (A2) | `t_change_in_place` (A9: skipped) |
| A10 | 1224–1234 | `acquire_work` (before the read) | both | the opened fd is a regular file, and the canonical name names the opened inode | `t_r5_open_identity` (A10a identity, A10b kind) |
| A11 | 1333–1340 (v2-4xk: 1333–1355) | `acquire_work` (after the read or map) | both: a copy's bytes ARE read from this fd | the fd's stat is unchanged by the read, and the name still names the inode. Then only a mapped backing keeps the descriptor (O2) | `t_r5_open_identity` (A11a name, A11b fd stat); `t_x_copy_holds_no_fd` (O2a) |
| A12 | 1192 | `acquire_work` (canonicalization failed) | both | a plain stat of the requested name, for the diagnosis only (NOTREG versus IO) | not pinned. It is reached only when `realpath` fails on an existing non-regular name, which needs a race. Diagnosis only; backlog. |

### (b) The destination

| # | file.c | Function | Kinds | What it reads or requires | Killed by (mutant) |
|---|---|---|---|---|---|
| B1 | 516 | `temp_prepare_core` | both | a PRESENT expectation must be a regular file (NOTREG before any open) | `t_r2_fifo_destination` (B1; the child now requires NOTREG) |
| B2 | 465–492 | `temp_metadata` | both | opens the destination non-blocking, without following the leaf. It copies metadata when the destination is the expected regular file, refuses a different one (non-FORCE), and otherwise picks the mode: the observed one, or new-file only when there is no destination. | `t_save_metadata_xattr` (B2a: no copy); `t_r2_fifo_destination` (B2b: blocking open); `t_r4_copy_after_foreign_save` (B2c: no early refusal); `t_r3_unreadable_dest` (B2d: unreadable mode). FORCE-over-another-inode's mode and the vanished-name mode are not pinned (recheck2 N16/N18, backlog); R3-B is in v2-4xk. |
| B3 | 807–820 | `temp_publish_core` | both | the observation just before the rename: it equals the expectation without FORCE; it is the baseline for "not renamed" | `t_save_changed_refused` (B3a: no recheck); `t_r5_force_not_renamed` (B3b: stale expectation under FORCE) |
| B4 | 825–829 | `temp_publish_core` | both | NOREPLACE when the expectation is ABSENT | `t_r2_exist_race` (B4) |
| B5 | 830–837 | `temp_publish_core` | both | EXIST/NOTSUP: definitely not renamed; the temp is removed | `t_r2_exist_race` (B5) |
| B6 | 771–786 | `observe_rename` | both | after a failed rename: is the temp name ours, is the destination ours, is the destination still the pre-rename observation | `t_r4_rename_back` (B6a); `t_r5_renamed_despite_eio` (B6b); `t_r2_uncertain_rename` (B6c); `t_r5_temp_name_swapped` (B6d). Presence-only, identity-only and metadata-ignoring weakenings of the destination comparison are v2-4xk. |
| B7 | 655–664, 873 | `temp_proven`, `temp_retry_core` | both | the name names the written fd, with the size and mtime captured after the sync; the HELD retry needs that proof | `t_save_foreign_after_rename` (B7a); `t_r3_installed_touched` (B7b); `t_r3_held_retry_proof` (B7c) |
| B8 | 895–947 | `witness_check` | both | the regular-file kind, name → fd, witness identity and size, full CRC, a stable re-stat, and the name re-checked | `t_r5_recover_fifo` (B8d kind); `t_r3_recover` (B8e identity); `t_r3_verify` (B8a CRC, B8b re-stat, B8c name) |
| B9 | 1026–1037 | `file_temp_recover` | both | what the open's error says about the name: NOENT, NOTDIR or ACCESS is CHANGED; LOOP or ISDIR is NOTREG; anything else is IO | `t_r4_recover_unreadable_absent` (B9a); `t_r5_recover_transient` (B9b); `t_r3_recover` (B9c). NOTDIR is in the backlog by ruling (R4j). |
| B10 | 1394–1410, 1423 | `canonical_dest` | both | the destination's directory, resolved, so the own-path test compares like with like | `t_r3_relative_own_path` (B10). recheck2 N13/N14 are backlog. |
| B11 | 1507–1508 | `save_settle` | both | VERIFIED adoption only for a save to `file_path(f)` | `t_r3_saveas_keeps_baseline` (B11a); `t_r2_barrier_retry_async` (B11b) |
| B12 | 1895–1902 | `file_check` (path leg) | both | the path against the path baseline; a failed observation is a change | `t_r5_copy_keep_sticks` (B12: leg dropped); `t_r5_check_unobservable` (B12b: failure not a change) |
| B13 | 1943–1949 | `file_resolve_keep` | both | the path observed (a failure refuses), and a non-regular path refused | `t_r5_check_unobservable` (B13b: failure adopted); `t_r5_keep_kind` (B13) |
| B14 | 2034 | `file_watch_poll` | both | an event for our leaf, the directory itself, or an overflow runs `file_check` | `t_watch` (B14: never matches) |
| B15 | 418–419 | `temp_unlink_own` | both | the temp name still names our fd before any unlink | `t_r3_unlink_identity` (B15) |
| B16 | 1155 | `read_exact` | both | a premature EOF while reading the source is an error, not a short text | not pinned (re-check 4: missing row) |
| B17 | 1205, 1213 | `acquire_work` | both | ISDIR at the requested name classified NOTREG | not pinned (re-check 4: missing row) |

57 mutants in all (P; re-check 4 corrected the count: `mutations-all.txt` plus `mutations.txt` hold 59 rows, two of which are reruns): 56 killed by their named test, and A5c is equivalent.
Two early "kills" were fixture artefacts: B13b failed on a directory a failed B12b run had left closed, and a FIFO left
by a failed B13 run hung the suite. Both tests now clear their fixtures first, and those mutants were re-run with
genuine kills.

**Third site found and fixed:** A6, the rename pair, for a copy source (review R4-B, `t_r5_copy_pair`). No other
source check protects nothing for copies:
- A10 and A11 guard the read that fills a copy;
- A2 and A3 are reached for copies only by a public caller;
- A9 already skips copies.

Changed lines against round 4 (`diff`, + added / − removed):

| File | Added | Removed |
|---|---|---|
| `src/file/file.c` | 48 | 26 |
| `src/file/file.h` | 12 | 8 |
| `tests/file_test.c` | 382 | 2 |

Comment-free, non-blank lines (`build/r2/ncloc.py`):

| File | Before round 5 | After |
|---|---|---|
| `file.c` | 1,934 | 1,943 |
| `file.h` | 292 | 292 |


## 15. Landing (1.33, advisor's owner read, 2026-11-25)
- MF-A is open (v2-hy8). MF-C is a stated limit until v2-hy8, which closes it.
- Re-check 4 corrections are folded in above: the two missing rows B16 and B17, A6 extended to the rename pair's
  before-stat, the A5c condition, and the mutant count 57.
- The owner read's findings O1–O6 are recorded in docs/decisions/wave0-plan-amendments.md, "L2-1 landed".

## 16. v2-4xk: the file follow-up (owner read "L2-1 landed")

Input: the advisor's owner-read findings O1, O2 and N-C, and the survivors of re-checks 2, 3 and 4. Red runs on 1.33
are in `build/v4xk/red-1.33.log`, green runs in `build/v4xk/green-items.log`, and the mutants in
`build/v4xk/mutations-all.txt` (`build/v4xk/mutate_x.py`). Not in scope: O3 (v2-7ev), O4 (savectl's bead deletes the
object's async pipeline; it is untouched here), O5 and O6.

### Red and green per item

| Item | Test | Red on 1.33 | Root cause | Green |
|---|---|---|---|---|
| O1 hole | `t_x_mapped_snapshot_source` | a mapped snapshot saved through the one-shot form with NULL, after a same-size in-place rewrite (mtime restored), WROTE (`:2703`) | The source was a caller's loan. NULL meant "no source", and for a mapped snapshot the closing poll alone cannot see a rewrite that raises no fault. | FILE_ERR_SOURCE, PRE_RENAME, nothing written. The parameter is gone; the source is the snapshot's own. |
| O1 refusal | `t_x_foreign_mapped_backing` | a mapped backing the test created (not file) was saved (`:2738`) | Prepare could not tell a backing it can validate from one it cannot. | FILE_ERR_STATE before any temp; nothing created |
| O2 | `t_x_copy_holds_no_fd` | a copy open held one descriptor; the public validator on a copy reported CHANGED after a foreign save (`:2757`) | The copy kept its original's fd for its whole life, though nothing reads it after acquisition. It pinned the displaced original's blocks and kept a meaningless comparison alive. | 0 descriptors for a copy (1 for a mapped open); the validator gives OK for a copy |
| N-C | `t_x_sides` | publish 12/12, verify 0/5, prepare 5/5: source and destination indistinguishable (`:2842`) | One error code per verdict class, whatever the side. | FILE_ERR_SOURCE for a source drift (publish, verify, prepare) versus FILE_ERR_CONFLICT / FILE_ERR_CHANGED for the destination. A verify that finds the destination fine but the pair FOREIGN fills its outputs and names the source. |

Also removed: `file_save_begin`'s loan of a copy source, the `save_source` field, and the separate closing poll in
prepare (A5c: unreachable-distinct after O1, §14). savectl's custody and the async pipeline are otherwise untouched (O4).

### Survivors and new-code mutants

| # | Mutation | Killed by |
|---|---|---|
| N1 | the temp naming our fd alone gives NOT_DONE | `t_x_both_names_ours` (both names hard-linked to our fd) |
| N4 | DONE treated as UNKNOWN | `t_r5_renamed_despite_eio` |
| N5 | the temp's presence counts without identity | `t_r5_temp_name_swapped` |
| N7 | an unobservable name gives NOT_DONE | `t_x_unobservable_after_rename` |
| N10b | the INSTALLED_UNSYNCED retry clears the verdict | `t_x_pair_lifetime` |
| N11 | the verdict survives `temp_reset` into the next save | `t_x_pair_reset` |
| N13 | `canonical_dest` only for relative spellings | `t_x_canonical_spellings` (absolute, through a symlinked directory) |
| N14 | `canonical_dest` follows the leaf too | `t_x_canonical_spellings` (a symlink leaf replaced under FORCE) |
| N16 | FORCE over another inode gets the new-file mode | `t_x_fallback_modes` |
| N17 | special bits travel on the unreadable path | `t_x_fallback_modes` |
| N18 | a vanished destination keeps the old mode | `t_x_fallback_modes` |
| U2 | umask: no newline terminator required | `t_x_status_parser` (a fixture served as /proc/self/status) |
| U3 | umask: a missing line gives 0 | `t_x_status_parser` |
| U5 | umask: an empty value gives 0 | `t_x_status_parser` |
| U6 | umask: the key matches without its leading newline | `t_x_status_parser` ("Umask:" inside the Name line) |
| R4b | destination check: presence only | `t_x_destination_moved` (another file at the name) |
| R4c | destination check: identity only | `t_x_destination_moved` (the same inode appended to) |
| R4d | destination check: metadata ignored | `t_x_destination_moved` (the same inode chmod'ed) |
| R5f | FORCE: a failed pre-rename observation proceeds | `t_x_pre_observation` |
| R5h | an absent pre never proves NOT_DONE | `t_x_pre_observation` (Save As, nothing renamed: only our temp is removed) |
| R5i | recover classes NOMEM as CHANGED | `t_x_recover_classes` |
| R5j | recover classes AGAIN and BUSY as CHANGED | `t_x_recover_classes` |
| O1a | prepare accepts a mapped backing file did not create | `t_x_foreign_mapped_backing` (ASan: the foreign ctx read as a file_source) |
| O1b | prepare skips the snapshot source's validation | `t_x_mapped_snapshot_source` |
| O2a | a copy keeps its original's descriptor | `t_x_copy_holds_no_fd` |
| O2b | the validator observes a copy that holds no original | `t_x_copy_holds_no_fd` |
| NCa | publish names a FOREIGN pair as a destination conflict | `t_x_sides` |
| NCb | verify ignores the FOREIGN pair | `t_x_sides` |
| NCc | prepare names a source drift CHANGED | `t_x_sides` |

29 of 29 were killed (P, the rows of `build/v4xk/mutations-all.txt`). The 15 round-3 survivors are N1, N4, N5, N7,
N10b, N11, N13, N14, N16, N17, N18, U2, U3, U5 and U6; N4 and N5 had already been pinned in round 5. One early N18
"kill" was a fixture artefact: a failed N17 run left the file unwritable. The test now clears it first, and N17 and
N18 were re-run with genuine kills. Two of the round-5 survivors are gone by construction rather than pinned: R5n,
the copy pair's verdict (a copy has no source now), and A5c, the closing poll (deleted).

### The R5i/j decision: restate the rule in os terms; no os change

The recover rule in file.h now classifies by the os_err the open reports, nothing finer:
- OS_E_NOENT, OS_E_NOTDIR and OS_E_ACCESS are CHANGED;
- OS_E_LOOP and OS_E_ISDIR are NOTREG;
- every other os_err is FILE_ERR_IO and keeps the obligation. That includes OS_E_IO (which carries EMFILE and ENFILE
  as well as EIO), OS_E_NOMEM, OS_E_AGAIN, OS_E_BUSY and OS_E_NOSPC.

`t_x_recover_classes` pins one errno per class os can report: ENOMEM, EAGAIN, EBUSY and ENOSPC, beside
`t_r5_recover_transient`'s EIO and EMFILE. EINTR cannot reach file: os restarts an interrupted open.

Why not an os change:
- file's decision has two outcomes, "the named file is not the candidate" and "try again later". EMFILE and EIO are
  both the second. A distinct os_err for EMFILE would give file nothing to decide differently.
- It would widen the L0 enum that every module's `-Wswitch-enum` switch on `os_err` must then handle.
- The bead that needs to report descriptor exhaustion to the user adds that enumerator with its client.

### Sizes

Changed lines against 1.33 (`diff`, + added / − removed):

| File | Added | Removed |
|---|---|---|
| `src/file/file.c` | 84 | 86 |
| `src/file/file.h` | 56 | 34 |
| `tests/file_test.c` | 579 | 32 |
| `fuzz/file_fuzz.c` | 1 | 1 |
| `bench/file_bench.c` | 1 | 1 |

No os file changed.

Comment-free, non-blank lines (`build/r2/ncloc.py`):

| File | Before (1.33) | After |
|---|---|---|
| `file.c` | 1,943 | 1,923 |
| `file.h` | 292 | 291 |
| `os.h` | 244 | 244 |
| `os_posix.c` | 1,332 | 1,332 |

### Outside scope (report only)

- **The worktree's Makefile predates v2.** v2's Makefile lists two more `os_waitset_*` symbols in an exports line, from
  another bead's landing. This bead did not touch it; the coordinator's rebase will reconcile.
- **Not done here, by ruling:**
  - the async save pipeline (O4: savectl's bead deletes it);
  - O3, the destination fstat pair (v2-7ev);
  - O5, opacity;
  - O6, the 64 KiB stack buffer.
- **The bench was taken under load from other work on the box** (open_copy p50 4.7 ms, save p50 12.0 ms). These are
  tracked numbers, not gates.

### Lanes

Stamp: BAT0 = Charging. load1 was 25.73 at the check start and 24.52 at the tsan start (M); other work was running on
the box. 2026-11-25 21:34–21:43 CET. Logs are in `build/v4xk/lane-*.log`.
- `nice make -j2 check CONTRACT_CHECK_DISPLAYS=:180-:189`: exit 0, `check: ok`.
  - check-layers: 6 isolated layer links;
  - check-san: 33 binaries, `file_test: ok (85 tests)`, `os_test: ok`;
  - check-law2: 9 release suites, `law2_file_test: ok`;
  - contract: PASS 64.
- `nice make -j2 check-tsan`: exit 0. 13 threaded suites passed, `file_test: ok (85 tests)`.
- `nice make -j2 fuzz-smoke`: exit 0. 16 fuzzers replayed their seeds.

## 17. v2-4xk landing: review F1, the spliced backing (2026-12-25)

Review: docs/reviews/wave1-v2-4xk-opus.md, F1 (must-fix, contract). `backing_is_ours` tested only file's callbacks and a
non-NULL ctx. A copy of file's own backing with another mapping's bytes, length and fault id kept both, so prepare
validated ctx's mapping while the snapshot read the other one.

- Red: `t_x_spliced_backing` on dd28e63, `file_test.c:2790`: the save of a spliced backing was not refused with
  FILE_ERR_STATE.
- Fix: `backing_is_ours` also requires the bytes, the length and both halves of the fault id to be the source's own.
  `file_backing_validate` uses the same function, so the identity rule exists once. With a file ctx it first compares the
  pointers, before it reads through the backing's ctx (`t_r3_null_ctx_validator` pins that order).
- Green: 86 tests under ASan/UBSan. Each of the four comparisons removed alone is killed (bytes and slot by
  `t_x_spliced_backing`, length and generation by `t_r3_null_ctx_validator`).
- The new test also checks that a refused save leaks no descriptor (review F6).
- Re-check of the fix (a fresh Opus, 2026-12-25): LAND, no must-fix.
- Backlog, one bead (v2-4xk review): F2 (order of the SOURCE verdict), F3 (`file_mode` switch instead of the open-fd test), F4 (prepare
  drops the source's os_err), and the two missing §14 rows. F5 is a line in savectl's brief.
