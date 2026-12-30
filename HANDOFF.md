# HANDOFF — sublimité v2

Read order: this file → `CLAUDE.md` → `docs/PLAN_V2.md` section 6 → `docs/decisions/wave0-plan-amendments.md` from A22 on.

## State (2026-12-30, PAUSED by Tobias: start nothing until the advisor writes that Tobias resumes)

- v2 replaces v1. v1 is in cold maintenance: no v1 work (A32).
- Work goes in steps Tobias can try (law 10). **Step 1, the preview, runs**: `make all`, then
  `build/sublimite-v2 [--font-size POINTS] [FILE]`. It opens, types, undoes, scrolls, saves and quits in an X11 window. Only
  Ctrl+Enter answers a question. It has **no crash recovery**, and no clipboard, find, tabs, open or Save As.
- **The rebuild of the core** (Tobias, 2026-12-30: delete bad design, start from a core of good code). The journal and savectl go;
  one recovery file per unsaved text replaces them. The design is closed: [recovery-core](docs/decisions/recovery-core.md). A
  counterexample to it has to come from running C code.
- Landed on 2026-12-30: 1.52 comments give reasons; 1.53 the picture check of check-drive waits for the last picture, and 192 of 229
  are read in every run; **1.54 (e70fae53) demolition 2**, whose nine lanes exit 0, with one rejected case for each guard
  (`make check-guards`). **It is the last code on v2**; what comes after it is documents. Journal and savectl are still on v2,
  unused by the editor.
- `bd ready` is the live list.

## Order on resuming

1. **Finish and land the demolition.**
   1. Demolition 1 (v2-0fv.41): measure undo on a quiet machine (load1 below 2, the command is on the bead), then land
      `t3/demolition-1-merged`. If only documents have landed on v2 since e70fae53, its lanes still count.
   2. The document deletion (v2-0fv.43), right after it: `git merge-tree --merge-base=420309f3 HEAD t3/docs-demolition` is clean.
      Comments in `src/app/{app,app_conn,app_loop,app_stream,app_window}.h` and `tests/drive/attack.py` point at two deleted pages and
      change in the same commit; the script is `build/ctl/docs.sh` in the orchestrator's worktree.
2. **Then the Lean trial, v2-o77.** Agents settle and prove a design in Lean first and write the C from it. First subject: the
   application states and the prompt module (v2-0fv.45), which **wait for it and are not redesigned the ordinary way**. The bead
   says what stays and what may follow.
3. **`src/recover` (v2-0fv.44) goes on as it is, outside the trial**: finish part 1, then part 2, the one save operation and the start
   in the application, with one review, one fix round and one re-check. Afterwards remove what `os`, `file` and `undo` no longer
   need, and bring CLAUDE.md and PLAN_V2.md up to date.
4. The layout split (v2-0fv.47) lands after the demolition, once its lanes are green on the merged tree.
5. Then the tester's round on crash recovery with the shipped binary (v2-0fv.40), before anyone uses it on real files, and a report.
   Step 3 of the plan (find v2-4tr.8, close prompt .9, clipboard .11, Save As v2-xub, in-place save v2-0fv.33) does not start before.

| Branch (all pushed) | What it is, and what is missing |
|---|---|
| `t3/demolition-1-merged` d66f0f38 | Demolition 1 on e70fae53, as it is to land: 1,966 lines added, 37,257 deleted. Nine lanes exit 0 on this tree (421a7943). Reviewed: one BLOCKER, repaired, re-check says lands. **Missing: the undo measurement.** |
| `t3/docs-demolition` 3a8bfdbc | 54 documents and 14 sections less, 7,076 lines. No review needed. **Missing: demolition 1 before it, and the comments above.** |
| `t3/v2-0fv-47-layout-viewport-one-hit-test` 622bce72 | Layout as load, plan, emit; viewport by phase; one hit test. Reviewed: lands. Merged onto demolition 1. **Missing: a build and all lanes on that merge.** |
| `t3/v2-0fv-44-src-recover-part-1` 4c1167a2 | `src/recover` part 1, WIP, on 99ee1ee3 with the protocol model. Kill test 0 wrong in 46,843 kills; appending allocates nothing. **Missing: unit, two-process and fuzz tests, a red run, every lane, the record limit on a quiet machine.** |
| `t3/v2-0fv-41-demolition-1-journal-savectl` 467df39a, `t3/v2-0fv-42-demolition-2-opus-dnd-regex` a9276810, `t3/demolition-2-merged` f5549e52, `t3/recover-protocol-model` f5342ca5 | The steps behind the above. Nothing of them is missing elsewhere. |
| `t3/app-recovery` bb2e7f97, `t3/journal-in-memory` a7caf40e, `t3/app-journal-care` 7fbfd97a, `t3/displaced-peers` 0b037e4f | The old step 2, given up with the journal. Never to land. `life.py` in the first is for the tester's round. |
| `t3/wip-2b1-append-bench` c0a571e | Append latency bench. **Its default run writes over 1 TB. Do not run or land it.** |

## Known faults on v2

- No crash recovery: a kill loses what was not saved. The title says so.
- **If the directory's sync fails after a save has replaced the file, Ctrl+Z makes the lost text count as saved, and the editor closes
  without a question.** Repaired on `t3/demolition-1-merged`, not on v2.
- With the journal's disk full the row says "That change was not made", but the first such letter appears once there is room.
- A very long line shows wrongly (v2-vh1). A save asks once after a chmod: v2-3wm is closed, the repair is part 2 of v2-0fv.44.
- While an X server hangs, the window may use a full CPU core as long as a question waits (v2-43y; from reading, not seen).
- Not tried on a real display with Cinnamon's window manager by a tester: the question rules of 2.16.

## Open with the advisor

- The tripwire of `src/recover`: 1,461 lines by `wc`, about 1,130 without blanks and comments, against about 1,200 (E). The header has
  295 and Start 315. Trim or accept?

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
