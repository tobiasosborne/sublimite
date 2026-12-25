# HANDOFF — sublimité v2

Read order: this file → `CLAUDE.md` → `docs/PLAN_V2.md` section 6 → `docs/decisions/wave0-plan-amendments.md` from A22 on.

## State (2026-12-26, after the wind-up)

- v2 replaces v1. v1 is in cold maintenance: no v1 work (A32).
- Work goes in steps Tobias can try (law 10). **Step 1, the preview, runs**: `make all`, then
  `build/sublimite-v2 [--font-size POINTS] [FILE]`. It opens, types, undoes, scrolls, saves and quits in an X11 window. Only
  Ctrl+Enter answers a question. It has **no crash recovery**, and no clipboard, find, tabs, open or Save As.
- **Step 2, crash recovery, is written but NOT on v2.** Three parts wait on pushed branches and land only together (below).
  Recovery, rotation and savectl are on v2, but the editor does not call them yet.
- All lanes were green on the merged tree of 1.51, the last code landing.
- What landed, with reviews: [worklog](docs/worklog/2026-12-25.md). `bd ready` is the live list.

## Order from here

1. **Finish step 2** (v2-0fv.34, then v2-a9c with its application part). The state and the next step are comments on the beads.
   1. v2-0fv.34, `t3/app-recovery`: one BLOCKER is open. After a full disk for one Ctrl+S and then a file directory that fails for
      a moment, the checkpoint by value is given up until the next save. The one-condition repair passes the reviewer's cases, but
      at 7 failed steps the two checkpoints revoke each other without end (test `shut_3`). Decide who may ask for a checkpoint
      while a controller is unwinding. The advisor decides on the design.
   2. v2-a9c, `t3/journal-in-memory`: the journal goes on in memory when its disk refuses it. Written, not reviewed.
   3. `t3/app-journal-care`: the application's part of rotation and of v2-a9c. Written, not reviewed; case `full_profile` is open.
      One fresh reviewer may read 2 and 3 together.
   - **Never land v2-0fv.34 alone**: without v2-a9c an unreadable journal ends the start with exit 1.
2. **The tester's round on step 2, before anyone uses it on real files.** Then v2-0fv.37, v2-ebd and v2-0fv.40, the check: kill the
   running editor and compare.
3. **Found in the preview or by the tester**: always ahead of every backlog. Open: v2-vh1 (a very long line), v2-43y (`right_behind`
   can go into check-drive now), v2-0pe.
4. **Step 3, daily use**: find v2-4tr.8, close prompt .9, clipboard .11, in-place save v2-0fv.33, Save As v2-xub, v2-mxx, v2-a8v,
   v2-0fv.36, v2-hy8, v2-1ph, v2-3wm; then v2-4tr.10, Tobias tries it.

| Branch (all pushed) | What it is |
|---|---|
| `t3/app-recovery` bb2e7f97 | Step 2, the application. WIP, NOT TO LAND: a red case. Its record: `docs/reviews/step2-app-recovery-landing-opus.md` there. |
| `t3/journal-in-memory` a7caf40e | Step 2, the journal in memory. Not reviewed. check green but for `unseen_question` (repaired in 1.50); check-tsan and fuzz-smoke not run on it. |
| `t3/app-journal-care` 7fbfd97a | Step 2, the application's part of both. Lacks the repairs of the two branches above. |
| `t3/displaced-peers` 0b037e4f | Red evidence for v2-mxx. WIP, not to land. |
| `t3/wip-2b1-append-bench` c0a571e | Append latency bench. **Its default run writes over 1 TB. Do not run or land it as it is.** |

## Known faults on v2

- No crash recovery: a kill loses what was not saved. The title says so.
- With the journal's disk full the row says "That change was not made", but the first such letter appears once there is room.
- A very long line shows wrongly (v2-vh1). A save asks once after a chmod (v2-3wm).
- While an X server hangs, the window may use a full CPU core as long as a question waits (v2-43y; from reading, not seen).
- Not tried on a real display with Cinnamon's window manager by a tester: the question rules of 2.16.

## Open with the advisor

- v2-0fv.34: who may ask for a checkpoint while a controller is unwinding (above).

**What the orchestrator decides alone.** Everything except the crash-safety chain (file, journal, undo, edit, savectl,
session), an item rejected after its last round, and what Tobias would notice in use or that changes scope. Fix a wrong signed
text in place and list it in the next report.

## Open for Tobias

- v2-b4y: when a mapped source is unverifiable or changed, offer to export what is on screen to a new name?
- Four files `~/.local/share/sublimite-v2/preview-*.journal` (14:36 to 14:56, 1.2 KB together) come from test runs of the preview on
  the live display. Nobody has deleted them.

## How a landing works

1. Review by risk, law 8. The reviewer did not write the code. Opus or Sol; Sol for nothing that writes fault or kill tests or
   forged replies (the Codex filter stops those jobs).
2. Merge onto current v2. On the merged tree `make check` (it includes `check-run`), `make check-tsan` and `make fuzz-smoke` exit 0,
   seen without a pipe. The lanes may run side by side once the binaries are built; `check-run` runs alone, since it measures G1 and
   idle CPU.
3. One commit `<wave>.<n>: <summary> (bd-xyz)` with its docs, the closed bead and the tracker export
   (`python3 -B tools/export_beads.py` in the canonical checkout). Push `v2`.
   The repository is public. The export drops the `owner` field on purpose, because it holds an email address.
4. Never force-push. Never touch `main`.

**A BLOCKER or MAJOR after the last round: rejected.** Send the advisor the finding and one recommendation (repair, reassign,
redesign or cut). The advisor decides once. If the answer is repair, the evidence is a test that failed first plus green lanes,
with no further review.

## Facts

- **Run `bd` only in `/home/tobias/Projects/sublimite-v2`.** In a linked T3 worktree it resolves to v1's tracker
  (prefix `edit`). The hooks' JSONL warnings are harmless; nothing is imported.
- A child in a T3 worktree starts from the dispatching checkout's commit. Fast-forward that checkout to v2 first, and
  have the child confirm its base.
- A failure that names `/tmp`, a corpus or a display is a reboot fault: rebuild and run again. Never weaken a test.
- Xvfb: an explicit unused display, `-noreset -nolisten tcp`, stopped by PID. **Never use `:0`: unset DISPLAY and WAYLAND_DISPLAY
  before running the editor by hand, and give it disposable XDG directories.** check-contract takes displays :120 to :199,
  check-run :270 to :279, check-drive :360 to :379.
- Off limits: `~/.local/bin/sublimite`, v1's config, profile and journals, and the working trees `sublimite`,
  `sublimite-v1-inspect` and `sublimite-v1-oracle`. Read v1 source with `git show main:<path>`.
- Do not delete worktrees or local branches. Cleanup waits for Tobias.
- A bench figure behind a must-fix or a design decision needs load1 below 2 and no lane running.
- Quota: read `quota` at a dispatch, never in a loop. Stay at or under uniform pace on Claude and Codex.
- **Every bench, fuzz or torture brief states a cap on TOTAL bytes written** (A36). No disk-saturating run on this laptop
  without the advisor.
- Worker briefs carry: no push, no landing, no `bd`, no bare `git stash`, no `rm -rf`, nothing outside the checkout, and `build/`
  for scratch files and HOME.
- History of sessions 1 and 2: [archive](docs/worklog/2026-11-handoff-archive.md).
