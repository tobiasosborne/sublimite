# HANDOFF — sublimité v2

Read order: this file → `CLAUDE.md` → `docs/PLAN_V2.md` section 6 → `docs/decisions/wave0-plan-amendments.md` from A22 on.

## State (2026-12-25, evening)

- v2 replaces v1. v1 is in cold maintenance: no v1 work (A32).
- Work goes in steps Tobias can try (law 10). **Step 1, the preview, runs**: `make all`, then
  `build/sublimite-v2 [--font-size POINTS] [FILE]`. It opens, types, undoes, scrolls, saves and quits in an X11 window.
  It has no crash recovery and no clipboard, find, tabs, open or Save As; the title says "PREVIEW, no crash recovery".
- What landed today, with reviews: [worklog](docs/worklog/2026-12-25.md).
- `bd ready` and `bd list --status in_progress` are the live lists.

## Order from here

1. **Found in the preview, ahead of everything**: v2-dvw (a held arrow runs on after release; a click after a key lands on the
   newer picture), v2-yah (Home leaves the view scrolled), v2-cac (late CJK and emoji), v2-p00 (land the GUI tester's
   driver from `t3/gui-fuzz`; a short fixed-seed run joins the landing run). Anything Tobias or the tester finds goes here.
2. **Step 2, crash recovery**: v2-t30 with v2-5ps (journal reader and chmod, running) → v2-0fv.32 savectl →
   v2-0fv.31 the edit kernel on the real journal → v2-0fv.25 L2-3 → v2-0fv.34 the rest of minimal L5 (parked parts:
   `t3/minimal-app-parts-3-5`) → v2-0fv.37 → v2-0fv.40, the check: kill the running editor and compare.
3. **Step 3, daily use**: find v2-4tr.8, close prompt .9, clipboard .11, rotation v2-0fv.30, in-place save .33, v2-0fv.36,
   v2-hy8, v2-1ph, v2-3wm; then v2-4tr.10, Tobias tries it.

| Branch | What it is |
|---|---|
| `t3/implement-safe-savectl-controller` 951bdec7 | savectl, REJECTED in round 2 with two narrow MAJORs. The advisor decides (see below). |
| `t3/journal-identity-followup` | v2-t30 and v2-5ps, running; the advisor's conditions are on the beads. |
| `t3/gui-fuzz` | The GUI tester's driver, model and scenarios. The advisor's agent owns it. |
| `t3/minimal-app-parts-3-5` | Parked parts of minimal L5 for step 2. |
| `t3/wip-2b1-append-bench` c0a571e | Append latency bench. **Its default run writes over 1 TB. Do not run or land it as it is.** |

## Open with the advisor

- savectl, v2-0fv.32: the two MAJORs of round 2, the wording for CANCELLED with checkpoint 0 in journal.h, and whether a close
  after FINISHED with a refused source needs the discard word.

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
  check-run :270 to :279.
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
