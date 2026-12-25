Bead v2-0fv.28 (2b-1), stage 1: measure the append before the writer's design is locked.

Goal: figures the advisor can use to confirm or change one decision. A28 has the UI thread issue one
os_file_pwrite_once per journal record. In November the old wip (a94af15) saw single appends block for 98-154 ms under
heavy writeback. Find out how often this happens, what causes it, and whether a small change of file handling avoids it.

Read: CLAUDE.md; docs/decisions/wave0-plan-amendments.md A22 and A28; docs/decisions/wave1-journal-write-model.md;
src/os/os.h (os_file_pwrite_once, os_file_sync_data, os_file_set_size); the old measurement on branch
t3/journal-runtime (git show, read only).

Deliver ONE bench, bench/journal_append_bench.c (registered like the other benches; exits 0), and a report file
docs/decisions/v2-0fv.28-append.md. No runtime code.

Measure ingress to return of one 41-byte append (P: 32 B header + 8 B destination + 1 B literal), p50, p99, p99.9, max,
and the count above 1 ms, 8 ms and 50 ms. Pace the appends like typing and also run them back to back. Run each arm
idle and under a bounded writer that keeps the disk in writeback. Arms:
1. as designed: append at the file end, with a worker fdatasync on the same file every so often (state your interval and
   why);
2. the same without any sync on that file (separates balance_dirty_pages throttling from waiting on a page or inode);
3. blocks and size allocated ahead, so an append changes neither. Say what this does to a reader that finds the end of
   the log by scanning, and whether the signed wire permits it (PAD, zero tail). If it does not, report the figure only;
4. as 1, but the sync goes through sync_file_range or a second descriptor if you can show that it changes who waits;
5. tmpfs, as the floor.
Identify the cause of the long waits with evidence (for example /proc/<tid>/stack or wchan sampling of the waiting
thread by another thread, or perf trace if it needs no privilege). Do not guess it from the numbers.

Rules for the run: ext4 on this box; load1 below 2 before each run, and no other lane; stamp power, load, kernel and
mount options. The writer rewrites one file of at most 2 GiB under build/, stops after at most 60 s per run, is a child
the bench owns and reaps, and its file is unlinked at the end. Another agent builds on this box: if load1 stays above
2, wait for a quiet window in the bench itself (at most 5 minutes) and label the run non-probative if none comes.

Report: the table, the cause, what A28's "append on the UI thread" costs in the tail against G1, and ONE
recommendation with the simplest alternative and why it loses. If the evidence says A28 should change, say which rule
and to what. Do not implement it.

Limits: no git writes, no bd, no rm -rf, no mktemp with a clean-up trap, nothing outside your checkout, HOME and build
under build/. Never touch display :0, ~/.local/bin/sublimite or v1's profile. Stop after the report.
