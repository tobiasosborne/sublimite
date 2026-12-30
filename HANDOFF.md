# HANDOFF — sublimité v2

Read order: this file → `CLAUDE.md` → `docs/PLAN_V2.md` section 6 → `docs/decisions/wave0-plan-amendments.md` from A22 on.

## State (2026-12-30, late afternoon, PAUSED: start nothing until Tobias resumes)

- v2 replaces v1. v1 is in cold maintenance: no v1 work (A32).
- Work goes in steps Tobias can try (law 10). **Step 1, the preview, runs**: `make all`, then
  `build/sublimite-v2 [--font-size POINTS] [FILE]`. It opens, types, undoes, scrolls, saves and quits in an X11 window. Only
  Ctrl+Enter answers a question. It has **no crash recovery**, and no clipboard, find, tabs, open or Save As.
- **The rebuild of the core** (Tobias, 2026-12-30: delete bad design, start from a core of good code). The journal and savectl are
  gone; one recovery file per unsaved text replaces them. The design is closed: [recovery-core](docs/decisions/recovery-core.md). A
  counterexample to it has to come from running C code.
- Landed on 2026-12-30: 1.52 to 1.57; [worklog](docs/worklog/2026-12-30.md). `bd ready` is the live list.

## Order

1. **Next: finish `src/recover` part 1** (v2-0fv.44), `t3/v2-0fv-44-src-recover-part-1` at 6add89b4: WIP, unreviewed, not to land. The
   module, its unit, two-process and kill tests and a fuzzer are written. Missing: mutants that show each suite red, a kill test sized
   for the lane, a test of `os_dir_list`, the fuzz corpus and ten minutes of it, one trimming pass (then the advisor accepts the size),
   every lane, the record limit on a quiet machine. Not seen green: the last fix of the two-process test, and the full kill test
   after the merge with main at 5a3fdd60. Then one review, one fix round, one re-check, and it lands on `main`.
2. Part 2: the one save operation and the start in the application, and the kill tests over the running editor. Afterwards remove what
   `os`, `file` and `undo` no longer need, and bring CLAUDE.md and PLAN_V2.md up to date. **Then stop and report to the advisor**, before
   the tester's round on crash recovery (v2-0fv.40), and before anyone uses it on real files.
3. **Parked until Tobias asks: the Lean trial, v2-o77.** Its first subject, the application states and the prompt module (v2-0fv.45),
   waits for it and is not redesigned the ordinary way.
4. Step 3 of the plan (find v2-4tr.8, close prompt .9, clipboard .11, Save As v2-xub, in-place save v2-0fv.33) comes after that.

Old branches stay and never land: `t3/app-recovery` (its `life.py` is for the tester's round), `t3/journal-in-memory`,
`t3/app-journal-care`, `t3/displaced-peers`, and the steps of the demolition. `t3/wip-2b1-append-bench`: **its default run writes over
1 TB. Do not run it.**

## Known faults on v2

- No crash recovery: a kill loses what was not saved. The title says so.
- A very long line shows wrongly (v2-vh1). A save asks once after a chmod: v2-3wm is closed, the repair is part 2 of v2-0fv.44.
- While an X server hangs, the window may use a full CPU core as long as a question waits (v2-43y; from reading, not seen).
- Not tried on a real display with Cinnamon's window manager by a tester: the question rules of 2.16.

**What the orchestrator decides alone.** Everything except the crash-safety chain (file, recover, undo, edit, the save and
the session), an item rejected after its last round, and what Tobias would notice in use or that changes scope. Fix a wrong signed
text in place and list it in the next report.

## Open for Tobias

- v2-b4y: when a mapped source is unverifiable or changed, offer to export what is on screen to a new name?
- Four files `~/.local/share/sublimite-v2/preview-*.journal` (14:36 to 14:56, 1.2 KB together) come from test runs of the preview on
  the live display. Nobody has deleted them.

## How a landing works

1. Review by risk, law 8. The reviewer did not write the code. On 2026-12-30 Tobias asked for Claude only, Opus 5.6 for work and
   review; ask the advisor whether that still holds. Sol writes no fault or kill tests and no forged replies in any case (the Codex
   filter stops those jobs).
2. Merge onto current `main`. On the merged tree `make check` (it includes `check-run`), `make check-tsan` and `make fuzz-smoke` exit 0,
   seen without a pipe. The lanes may run side by side once the binaries are built; `check-run` runs alone, since it measures G1 and
   idle CPU.
3. One commit `<wave>.<n>: <summary> (bd-xyz)` with its docs, the closed bead and the tracker export
   (`python3 -B tools/export_beads.py` in the canonical checkout). Push `main`; branch `v2` is frozen.
   The repository is public. The export drops the `owner` field on purpose, because it holds an email address.
4. Never force-push. Never touch branch `v1`, the archive of v1.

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
