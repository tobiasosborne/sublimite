# v2-0fv.28 stage 1 · how long one journal append can hold the UI thread

Measured 2026-12-25 with `bench/journal_append_bench.c`. No runtime code and no design change.

**The bench is not on `v2`.** It is on branch `t3/wip-2b1-append-bench`. Its default run writes more than 1 TB to the SSD
(P: 9 loaded arms x at least 30 s x 3.8 GiB/s), and this session's runs wrote about 3 TB. Do not run it without
`--idle` or `--rate`. 2b-1's own bench measures the real append with a total byte cap.

## Answer

1. **Cause.** A stalled append sleeps in the kernel function `do_get_write_access`: ext4 needs to update the journal
   file's metadata while the filesystem's commit thread is still writing its log to a saturated disk. Every ext4 append
   can meet this, whatever the file layout. Dirty-page throttling is a second cause, seen mainly near the dirty limit.
2. **Size.** Idle, no append in any probative cell took 8 ms (max 6.3 ms). Under a writer that saturates the SSD, single
   appends took up to 298 ms on ext4 layouts written with `pwrite`, and 648 ms through a mapping. Held at the dirty limit
   on purpose, one took 2.05 s.
3. **Frequency.** With the disk saturated, 47 of 1,068 keys at typing pace waited more than 8 ms: **44 per 1,000 keys,
   26 per minute**. With a writer at 500 MiB/s it was 0 of 542.
4. **Recommendation.** Keep A28 as it is. Change the fallback A22 names: a shared mapping stalls too. The only
   layout tested that did not stall is a tmpfs tail that a worker copies to ext4.

## Conditions

- (M)[AC] BAT0 "Not charging"; kernel 7.0.0-44-generic; 12 CPUs. load1 is stamped per run, before the writer starts.
- ext4 on LVM on dm-crypt on one NVMe SSD (KIOXIA KXG8AZNV2T04). Mount `rw,relatime,errors=remount-ro`; also in effect:
  `commit=5`, `data=ordered`, `delalloc`, `dioread_nolock`, `i_version`. `dirty_ratio` 20, `dirty_background_ratio` 10.
- A run starts only with load1 below 2 and no compiler, linker, make or suite running. A cell is "probative: no" if such
  a process appeared during it. Where a cell was repeated, the table shows the probative attempt.
- **Load.** A child rewrites one 2 GiB file in 1 MiB writes and starts the writeback of each at once. Uncapped it wrote
  3,800 to 7,500 MiB/s. "Buffered" leaves writeback to the kernel's dirty limits.
- **Barrier.** The worker syncs after 64 KiB or 1 s, whichever comes first (G, v1's policy at the pin).
- **Paces.** *Probe*: one append per 2 ms for 20 s, so that any blocked window longer than 2 ms is hit. *Burst*: back to
  back for 5 s or 8,000,000 appends. *Typing*: gaps of 50 to 150 ms, mean 100 ms, which is 10 keys/s
  (P: 120 words/min x 5 characters / 60 s).
- Latency is the time from entering `os_file_pwrite_once` to its return. Percentiles are nearest rank.

## The arms

Arms 1 to 5 are the brief's. Arms 6 and 7 are additions, made so that both fallbacks are measured and not argued: 6 is the
comparison A22 names, and 7 is the tmpfs floor made durable by a worker.

| arm | load | pace | n | p50 us | p99 us | p99.9 us | max ms | >1 ms | >8 ms | >50 ms | start / load1 | probative |
|---|---|---|---|---|---|---|---|---|---|---|---|---|
| 1-append+fdatasync | idle | burst | 8000000 | 0.3 | 1.1 | 3.0 | 0.416 | 0 | 0 | 0 | 11:02 / 1.92 | no |
| 1-append+fdatasync | idle | probe-2ms | 9999 | 4.0 | 15.5 | 119.9 | 1.097 | 1 | 0 | 0 | 11:02 / 1.92 | yes |
| 1-append+fdatasync | loaded | burst | 5896544 | 0.3 | 1.4 | 5.7 | 19.932 | 280 | 31 | 0 | 11:03 / 1.38 | yes |
| 1-append+fdatasync | loaded | probe-2ms | 9481 | 7.5 | 37.2 | 53714.0 | 133.300 | 19 | 17 | 10 | 11:03 / 1.38 | yes |
| 2-append-nosync | idle | burst | 8000000 | 0.2 | 1.0 | 2.1 | 0.525 | 0 | 0 | 0 | 11:04 / 1.91 | yes |
| 2-append-nosync | idle | probe-2ms | 9995 | 3.7 | 15.6 | 35.6 | 6.155 | 2 | 0 | 0 | 11:04 / 1.91 | yes |
| 2-append-nosync | loaded | burst | 6082315 | 0.6 | 1.4 | 5.4 | 0.274 | 0 | 0 | 0 | 11:04 / 1.36 | yes |
| 2-append-nosync | loaded | probe-2ms | 9836 | 7.9 | 37.8 | 217.2 | 105.946 | 8 | 4 | 2 | 11:04 / 1.36 | yes |
| 3-zeroed+fdatasync | idle | burst | 7400478 | 0.5 | 0.9 | 2.9 | 0.181 | 0 | 0 | 0 | 11:05 / 1.87 | yes |
| 3-zeroed+fdatasync | idle | probe-2ms | 9995 | 4.1 | 20.1 | 62.0 | 6.299 | 2 | 0 | 0 | 11:05 / 1.87 | yes |
| 3-zeroed+fdatasync | loaded | burst | 4284106 | 0.8 | 2.9 | 7.5 | 25.245 | 8 | 2 | 0 | 11:06 / 1.31 | yes |
| 3-zeroed+fdatasync | loaded | probe-2ms | 9668 | 15.3 | 43.8 | 690.2 | 285.907 | 8 | 7 | 4 | 11:06 / 1.31 | yes |
| 3f-fallocated+fdatasync | idle | burst | 8000000 | 0.3 | 1.0 | 2.9 | 0.563 | 0 | 0 | 0 | 11:08 / 1.98 | yes |
| 3f-fallocated+fdatasync | idle | probe-2ms | 9999 | 3.7 | 19.2 | 44.9 | 0.115 | 0 | 0 | 0 | 11:08 / 1.98 | yes |
| 3f-fallocated+fdatasync | loaded | burst | 5878221 | 0.3 | 1.2 | 4.3 | 116.411 | 32 | 22 | 12 | 11:08 / 1.56 | yes |
| 3f-fallocated+fdatasync | loaded | probe-2ms | 8331 | 8.8 | 35.1 | 213254.0 | 297.781 | 15 | 15 | 15 | 11:50 / 1.04 | yes |
| 4-append+sync_file_range | idle | burst | 8000000 | 0.3 | 1.1 | 2.7 | 0.444 | 0 | 0 | 0 | 11:49 / 1.08 | yes |
| 4-append+sync_file_range | idle | probe-2ms | 9997 | 4.0 | 17.2 | 35.8 | 6.101 | 1 | 0 | 0 | 11:49 / 1.08 | yes |
| 4-append+sync_file_range | loaded | burst | 3042873 | 1.1 | 3.1 | 13.6 | 66.518 | 4 | 1 | 1 | 11:15 / 1.52 | yes |
| 4-append+sync_file_range | loaded | probe-2ms | 9962 | 9.8 | 49.8 | 175.8 | 22.870 | 6 | 2 | 0 | 11:15 / 1.52 | yes |
| 4d-append+second-fd | idle | burst | 8000000 | 0.3 | 1.1 | 2.9 | 1.675 | 1 | 0 | 0 | 11:16 / 1.94 | yes |
| 4d-append+second-fd | idle | probe-2ms | 9999 | 3.8 | 14.0 | 27.9 | 0.055 | 0 | 0 | 0 | 11:49 / 0.87 | yes |
| 4d-append+second-fd | loaded | burst | 4573213 | 0.3 | 1.4 | 6.7 | 241.336 | 291 | 37 | 3 | 11:16 / 1.47 | yes |
| 4d-append+second-fd | loaded | probe-2ms | 8582 | 6.8 | 35.7 | 201660.8 | 234.028 | 19 | 15 | 13 | 11:16 / 1.47 | yes |
| 5-tmpfs | idle | burst | 8000000 | 0.2 | 0.8 | 1.7 | 0.453 | 0 | 0 | 0 | 11:18 / 1.86 | yes |
| 5-tmpfs | idle | probe-2ms | 9999 | 1.9 | 13.4 | 32.4 | 0.035 | 0 | 0 | 0 | 11:18 / 1.86 | yes |
| 5-tmpfs | loaded | burst | 7841705 | 0.3 | 1.1 | 3.1 | 0.601 | 0 | 0 | 0 | 11:19 / 1.33 | yes |
| 5-tmpfs | loaded | probe-2ms | 9979 | 4.9 | 17.5 | 89.4 | 0.128 | 0 | 0 | 0 | 11:19 / 1.33 | yes |
| 6-zeroed+map+fdatasync | idle | burst | 8000000 | 0.0 | 0.4 | 3.8 | 0.286 | 0 | 0 | 0 | 11:22 / 1.44 | yes |
| 6-zeroed+map+fdatasync | idle | probe-2ms | 9999 | 0.1 | 15.4 | 40.2 | 0.089 | 0 | 0 | 0 | 11:22 / 1.44 | yes |
| 6-zeroed+map+fdatasync | loaded | burst | 6919704 | 0.0 | 0.0 | 3.4 | 648.312 | 127 | 49 | 7 | 11:22 / 1.11 | yes |
| 6-zeroed+map+fdatasync | loaded | probe-2ms | 9860 | 0.3 | 39.1 | 67.8 | 98.503 | 3 | 3 | 3 | 11:22 / 1.11 | no |
| 7-tmpfs+worker-copy | idle | burst | 8000000 | 0.2 | 0.8 | 2.5 | 0.535 | 0 | 0 | 0 | 11:49 / 0.88 | yes |
| 7-tmpfs+worker-copy | idle | probe-2ms | 9999 | 1.9 | 17.9 | 27.8 | 0.141 | 0 | 0 | 0 | 11:49 / 0.88 | yes |
| 7-tmpfs+worker-copy | loaded | burst | 8000000 | 0.3 | 1.0 | 3.0 | 2.136 | 2 | 0 | 0 | 11:28 / 1.13 | yes |
| 7-tmpfs+worker-copy | loaded | probe-2ms | 9906 | 3.4 | 17.5 | 41.9 | 0.126 | 0 | 0 | 0 | 11:28 / 1.13 | yes |

Arm 1 at other loads, with arms 2 and 7 where run. At typing pace n is below 1,000, so p99.9 is the maximum.

| arm | load | pace | n | p50 us | p99 us | p99.9 us | max ms | >1 ms | >8 ms | >50 ms | start / load1 | probative |
|---|---|---|---|---|---|---|---|---|---|---|---|---|
| 1-append+fdatasync | uncapped | typing-100ms | 537 | 20.2 | 1410.3 | 102445.5 | 102.446 | 6 | 4 | 4 | 11:40 / 1.87 | yes |
| 1-append+fdatasync | uncapped | typing-100ms | 531 | 17.1 | 179617.8 | 230080.8 | 230.081 | 43 | 43 | 34 | 11:43 / 1.92 | yes |
| 1-append+fdatasync | 500 MiB/s | typing-100ms | 537 | 7.9 | 37.6 | 60.4 | 0.060 | 0 | 0 | 0 | 11:45 / 1.89 | no |
| 1-append+fdatasync | 500 MiB/s | typing-100ms | 542 | 7.5 | 42.4 | 51.1 | 0.051 | 0 | 0 | 0 | 11:46 / 0.95 | yes |
| 1-append+fdatasync | 500 MiB/s | probe-2ms | 9999 | 4.5 | 18.3 | 32.4 | 0.051 | 0 | 0 | 0 | 11:30 / 1.85 | yes |
| 1-append+fdatasync | 500 MiB/s | burst | 8000000 | 0.3 | 1.1 | 3.2 | 0.305 | 0 | 0 | 0 | 11:30 / 1.85 | yes |
| 7-tmpfs+worker-copy | 500 MiB/s | probe-2ms | 9999 | 2.2 | 10.0 | 22.9 | 0.045 | 0 | 0 | 0 | 11:31 / 1.79 | yes |
| 7-tmpfs+worker-copy | 500 MiB/s | burst | 6658664 | 0.4 | 1.5 | 2.6 | 0.252 | 0 | 0 | 0 | 11:31 / 1.79 | no |
| 1-append+fdatasync | 1000 MiB/s | probe-2ms | 9999 | 4.1 | 23.2 | 101.0 | 0.234 | 0 | 0 | 0 | 11:48 / 0.69 | yes |
| 1-append+fdatasync | 1000 MiB/s | burst | 8000000 | 0.3 | 1.1 | 3.7 | 0.280 | 0 | 0 | 0 | 11:48 / 0.69 | yes |
| 1-append+fdatasync | 2000 MiB/s | probe-2ms | 9999 | 2.7 | 19.7 | 31.7 | 0.229 | 0 | 0 | 0 | 11:48 / 1.39 | no |
| 1-append+fdatasync | 2000 MiB/s | burst | 8000000 | 0.3 | 1.2 | 3.1 | 4.286 | 6 | 0 | 0 | 11:48 / 1.39 | yes |
| 1-append+fdatasync | buffered | probe-2ms | 8883 | 7.0 | 34.4 | 99529.3 | 281.850 | 22 | 20 | 16 | 11:32 / 1.93 | yes |
| 1-append+fdatasync | buffered | burst | 5986754 | 0.4 | 1.4 | 5.6 | 114.530 | 20 | 8 | 6 | 11:32 / 1.93 | yes |
| 2-append-nosync | buffered | probe-2ms | 9084 | 11.4 | 35.0 | 901.4 | 209.043 | 9 | 6 | 5 | 11:34 / 1.88 | no |
| 2-append-nosync | buffered | burst | 4899371 | 0.5 | 1.7 | 6.9 | 34.020 | 54 | 16 | 0 | 11:34 / 1.88 | no |
| 2-append-nosync | buffered, 3 GiB memory group | probe-2ms | 7436 | 14.7 | 3010.2 | 114833.8 | 2050.902 | 2933 | 13 | 12 | 11:37 / 1.87 | yes |
| 2-append-nosync | buffered, 3 GiB memory group | burst | 2675701 | 0.4 | 1.6 | 9.4 | 467.945 | 912 | 5 | 4 | 11:37 / 1.87 | no |

## How often a typing user would feel it

Arm 1, uncapped writer, typing pace, two runs of 54.1 s: 1,068 keys in 108.2 s (M).

| stall | keys | per 1,000 keys | per minute of typing | run 1 (537 keys) | run 2 (531 keys) |
|---|---|---|---|---|---|
| > 8 ms | 47 | 44.0 | 26.1 | 4 | 43 |
| > 50 ms | 38 | 35.6 | 21.1 | 4 | 34 |

(P: 47 / 1,068 x 1,000; 47 / (108.2 / 60).) The runs differ tenfold because the disk did: median barrier 7 ms in run 1 and
258 ms in run 2, under the same writer. Read the rate as "between 7 and 81 per 1,000".

The probe gives an independent estimate. A key arriving at random inside a blocked window waits out the rest of it, so the
share above T is sum(max(0, L - T)) / duration (P). For arm 1 that is 42.9 (> 8 ms) and 14.5 (> 50 ms) per 1,000 from 19
windows, and 91.7 and 54.5 from 22 windows with the buffered writer.

**The dense paces understate the tail.** At the 2 ms probe one stall delays one key and the next 50 keys are never issued,
so arm 1 shows p99 = 37 us. At typing pace run 2 has p99 = 180 ms.

**Below saturation the stalls vanish.** 500 MiB/s: 0 of 542 typing keys and 0 of 9,999 probes above 1 ms.
1,000 MiB/s: 0 of 9,999 probes. 2,000 MiB/s: 6 of 8,000,000 burst appends above 1 ms, max 4.3 ms (its probe cell is
non-probative). The onset lies between 2,000 MiB/s and the uncapped rate and was not located.

**What share of ordinary use is this load?** For typing time, I cannot tell. For calendar time there is a bound. ext4
counted 18.5 TB written to this filesystem from its creation (2026-10-25) to the current boot (2026-12-22), before any of
these runs (M, `lifetime_write_kbytes` minus `session_write_kbytes`). At 2,000 MiB/s or faster, that volume fits in 2.4 h
of 58 days: **at most 0.18 %**, if stalls above
8 ms need at least that rate, as the runs above suggest (P: 18.47e12 B / 2.097e9 B/s = 8,800 s; / 5.02e6 s). If typing were independent of heavy
writing, about 0.08 keys per 1,000 would wait more than 8 ms (E: 44 x 0.0018). It may not be: people do type during
builds and copies.

## Cause, with evidence

A second thread read `/proc/self/task/<tid>/wchan` of the appending thread every 50 us once an append was 200 us old, and
the state of the commit thread (`jbd2/dm-1-8`) at the same moment.

| cell (probe pace, writer uncapped) | waits > 1 ms | in `do_get_write_access` | of those, commit thread in D | during our own barrier | in `folio_wait_bit_common` |
|---|---|---|---|---|---|
| 1 as designed | 19 | 19 | 19 | 15 | 0 |
| 2 no sync | 8 | 8 | 8 | none issued | 0 |
| 3 zeroes written ahead | 8 | 7 | 7 | 0 | 1 (286 ms) |
| 3f `fallocate` ahead | 15 | 13 | 13 | 12 | 2 |
| 4 `sync_file_range` | 6 (1 unsampled) | 5 | 5 | 1 | 0 |
| 4d second descriptor | 19 | 17 | 17 | 11 | 2 |

- **Commit wait (dominant).** `do_get_write_access` is the jbd2 step that obtains a metadata block for change. It waits if
  the running commit is writing that block to the log. The function name and the commit thread's state are observed. That
  the block is the one holding our inode is a deduction: in arm 3 an append changes neither size nor blocks, only the
  file times, and it still waits there.
- **Our own barrier causes most, not all.** `fdatasync` on a grown file forces a commit. Without it (arm 2) waits fell from
  19 to 8, because the filesystem also commits every 5 s and for every other process's sync.
- **Page wait (second).** `folio_wait_bit_common` is a wait on the page being appended to. `wchan` does not say whether for
  its lock or its writeback; the devices report `stable_pages_required` 0, which points to the lock.
- **Dirty throttling (`balance_dirty_pages`).** A 2 GiB writer stays under this box's global limit (about 3.9 GiB), and one
  such wait of 106 ms was sampled, in the buffered burst. To provoke it, one run was confined to a 3 GiB memory group: 2,924
  of 2,933 waits were there, max 2.05 s, with no sync on the file. A real copy larger than the limit would reach it too.
- **November's 98 and 154 ms** are in the range of the commit waits here. That run took no wait channel, so its cause
  is not proven.

## Arms 3 and 4 in detail

- **Arm 3 does not fix it, and the signed wire forbids it.** A reader that scans for the end would meet zeroes where a
  record should start. `journal_record_decode` requires `SJR1`, so it returns INVALID, not a clean end or a torn tail, and
  section 8 then preserves the file as damaged. PAD cannot cover the space: it has one legal length per offset.
- **Arm 4 has fewer waits (2 above 8 ms against 17) because it stops asking for a commit.** That is also why it is not a
  barrier: `sync_file_range` writes neither the new file size nor a device flush, so synced text could be lost on power
  failure. A second descriptor on the same inode changes nothing.
- **No non-blocking attempt exists.** `pwritev2(RWF_NOWAIT)` on a buffered ext4 file returned "Operation not supported"
  here (M), so the UI cannot try and hand over to a worker on refusal.

## Cost against G1

G1 is 1.0 ms p50 and 2 ms p99, input to present, with UI slices of at most 0.5 ms (G).

- Idle and up to 1,000 MiB/s: arm 1 costs 4.0 to 4.5 us at p50 and 16 to 23 us at p99 at probe pace. G1 is not at risk.
- Disk saturated: **the append alone fails G1's p99.** 49 of 1,068 typing keys (4.6 %) waited more than 1 ms, so the pooled
  p99 is above 50 ms. One of the two runs would have passed on its own (p99 1.4 ms).

## Recommendation

**Keep A28 rule 1: the UI thread appends to the named journal. Accept the stall under a saturated disk as a known
exception to G1.** It loses no text, it needs multi-GB/s writing, and that covers at most 0.18 % of calendar time here.

**Simplest alternative: allocate the file ahead (arm 3).** It loses because it still stalled for 286 ms, and it needs a wire
change so that a zero tail reads as a clean end.

**The alternative that works: arm 7.** The UI appends to a tmpfs file and a worker copies it to ext4 and syncs. No append
took 1 ms at probe pace (max 0.13 ms); 2 of 8,000,000 did in burst (max 2.1 ms). It loses today on cost. Recovery must join
two files. The tail needs a name that outlives the process, because a memfd (used here) dies with it, and
`XDG_RUNTIME_DIR` is emptied at logout: a kill followed by a logout would lose the uncopied tail.

**Which rule changes.** None in A28. In **A22 (Q6)**, "the comparison is a preallocated shared mapping of the journal
segment, not a worker" should become "the comparison is a tmpfs tail that a worker copies to the named journal". The
mapping stalled 127 times above 1 ms in burst (max 648 ms), in the same two wait functions. If arm 7 is ever taken, A28 rule 1 changes with it: the worker, not the UI, would write the named journal.

**When to reopen.** A trace from real use showing an append above 8 ms. That needs a trace span around the append.

## Not established

- The write rate at which stalls begin, between 2,000 MiB/s and saturation.
- The share of *typing* time spent under such a load.
- Many small syncs from other processes (package installs, databases), which commit often at a low byte rate. The 0.18 %
  bound does not cover them. The 6 ms waits seen idle are of this kind or the 5 s periodic commit.
- Full kernel stacks: `/proc/<tid>/stack` needs root, so the evidence is the wait function, not the call path.
- Other disks, battery power, and arm 7 under memory pressure (tmpfs pages can be swapped).
- A probative 20 s probe of arm 6 under load: another build overlapped both attempts (3 waits each, max 99 and 156 ms).

## Reproduce

`make build/rel/bench/journal_append_bench`, then from the checkout root:

- no option: the arm table, 28 minutes with quiet waits (M)
- `--typing 2 --arm 1-append+fdatasync`: the typing rates; `--rate 500` caps the writer
- `--loaded --buffered`, inside `systemd-run --user --scope -p MemoryMax=3G`: dirty throttling

An uncapped loaded run writes about 5 GB/s. This session's runs wrote roughly 3 TB to the SSD in all (M, ext4's counter,
other processes included).
