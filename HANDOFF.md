# HANDOFF — sublimité v2

Read order: this file → `CLAUDE.md` → `docs/PLAN_V2.md` → `docs/decisions/wave0-plan-amendments.md` from A22 on.

## State (2026-12-25)

- v2 replaces v1. v1 is in cold maintenance: no v1 work (A32).
- **Goal:** the earliest X11 editor Tobias can use, without giving up crash safety. The scope of the first trial is A32.
- Landed on 2026-12-25: 1.34 file follow-up, 1.35 checkpoint abort, 2.2 render, 2.3 viewport, 2.4 layout, 2.5 guard by
  thread, 2.6 font, 2.7 tabs. Details are in the [worklog](docs/worklog/2026-12-25.md).
- All Wave 1 and Wave 2 contracts are signed. Do not write a new spec where one exists. If code shows a signed text is
  wrong, amend it with the evidence.

| Track | Order | Worker |
|---|---|---|
| A, crash safety | v2-0fv.28 2b-1 writer → v2-4ht edit-core finish → v2-0fv.29 2b-2 recovery → v2-0fv.31 EDIT-INTEGRATION → v2-0fv.30 2b-3 rotation → v2-0fv.25 L2-3 → v2-0fv.32 savectl → v2-0fv.34 minimal L5 → v2-0fv.40 Wave 1 gate | Opus |
| B, window | v2-tk8 layout → v2-4tr.1 font → v2-4tr.2 font_async → v2-ze1 guard by thread → v2-4tr.3 plat (X11) → v2-4tr.4 raster → v2-4tr.5 tabs → v2-4tr.6 app_paint | Sol |
| Both met | v2-4tr.7 cmd and keys → v2-4tr.8 find, v2-4tr.9 close prompt → v2-4tr.10 trial | |

`bd ready` is the live list. Track B does not touch Track A's files.

## In flight

Work runs in parallel against signed headers and LANDS in dependency order (advisor, 2026-12-25). No signed, unblocked bead
waits for a worker. Wave 1 beads that need code not yet on v2 start from branch `t3/wave1-base` (v2, the journal writer, the
edit-core wip, the signed `savectl.h`); it is never landed itself. Each bead has a brief in `docs/briefs/`.
`bd list --status in_progress` names what is running. Landing order:

- Track A: 2b-1 writer, finish edit-core, 2b-2 recovery, EDIT-INTEGRATION, 2b-3, L2-3, savectl, minimal L5, Wave 1 gate.
- Track B: layout, font, guard by thread, plat window (X11), font_async, XShm raster, plat clipboard, tabs and app_paint.
- Then cmd and keys, basic find, close prompt, first-trial gate.

| Branch | What it is |
|---|---|
| `t3/wave1-base` 867aca85 | Common starting point for Wave 1 jobs. Never landed. Refresh it from v2 once 2b-1 and edit-core land. `journal_sync` has A37's payer in the signature, not its crediting. |
| `t3/implement-x11-platform-window` 3bffca01 | X11 window (v2-4tr.3), in its one fix round, now on Opus: the Codex filter stopped Sol (`docs/briefs/W2-plat-window-sendback.md`). |
| `t3/implement-journal-writer` 874dff7c | 2b-1 journal writer (v2-0fv.28), fixed and merged with v2; the last look and the lanes run. Lands as 1.36 if both pass, after one text change the advisor ruled on: WAIT answers the empty position of a request without a result, whatever the writer holds. Local `t3/land-journal-writer` (`docs/briefs/L2-2b1-journal-writer-sendback.md`, A37). |
| (no push yet) | Running from `t3/wave1-base`: edit-core finish (v2-4ht, `edit-core-finish.md`), savectl (v2-0fv.32, `L2-4-savectl.md`), minimal L5 (v2-0fv.34, `L5-minimal.md`). Running from v2: app_paint (v2-4tr.6, `W2-app-paint.md`, on top of font_async). |
| `t3/implement-xshm-raster` 4f681d20 | XShm presenter (v2-4tr.4), finished, in landing review round 1. It stands on the unlanded window (824298a5): land the window first, then merge v2 and run the lanes. Known: full frames miss 5 ms (tracked); a server stopped inside the first connect holds close up (backlog). |
| `t3/implement-font-async` 7b89b661 | font_async (v2-4tr.2), finished and merged with v2, round 1 done: one MAJOR (more characters than slots never settle). Lanes were green at 7b89b661. In its one fix round (`docs/briefs/W2-font-async-sendback.md`, erratum in section R-C of the font spec). The trial gets 8,192 slots per bank, a setting. |
| (not started) | Running from v2: keys and commands part A (v2-4tr.7, `L4-cmd-keys.md`); part B follows in the same thread when L5's buffers and app_paint have headers. Next in line: 2b-2 (v2-0fv.29) once 2b-1's structures stop moving, clipboard (`W2-plat-clipboard.md`) when the window lands. |
| `t3/implement-edit-core` dd58ba7 | edit-core's first pass, already merged into `t3/wave1-base`. |
| `t3/journal-runtime` a94af15 | Journal runtime from before A28. A source of parts, not a base. |
| `t3/wip-2b1-append-bench` c0a571e | Append latency bench. **Its default run writes over 1 TB. Do not run or land it as it is.** |

## Open with the advisor

- Nothing.

**What the orchestrator decides alone (advisor, 2026-12-25).** A signed text and a brief disagree, or code shows a signed text to
be wrong, and no text can be lost: take your recommendation, fix the text in place, list it in the next report. Go to the
advisor only for the crash-safety chain (file, journal, undo, edit, savectl, session), an item rejected after round 2, or
something Tobias would notice in use or that changes scope.

Decided this way, for the next report: the symbol lint lets raster define the signed name `render_driver_xshm`.

## Open for Tobias

- Preview window without crash recovery, yes or no? The path and what it throws away went to the advisor on 2026-12-25, who agrees with it. Do not file or build its bead before Tobias answers.
- v2-b4y: when a mapped source is unverifiable or changed, offer to export what is on screen to a new name?

## How a landing works

1. One review by an agent that did not write the code (Opus or Sol; Sol for nothing that writes fault or kill tests or
   forged replies, the Codex filter stops those jobs). Law 8 of CLAUDE.md has the severities and the two-round limit.
   Round 1 with only MINORs and NITs: land. Otherwise one fix round and one re-check, by the same reviewer. Round 2 reads
   the fixes and what they touch; it does not reopen the module. No review for docs, briefs and test-only changes.
2. Merge onto current v2. On the merged tree `make check`, `make check-tsan` and `make fuzz-smoke` exit 0, seen without
   a pipe. The lanes may run side by side once the binaries are built.
3. Commit `<wave>.<n>: <summary> (bd-xyz)`, push `v2`, close the bead with the evidence.
4. **Refresh the tracker backup.** In the canonical checkout run `python3 -B tools/export_beads.py` and commit
   `.beads/issues.jsonl`. The repository is public. The `owner` field is dropped on purpose, because it holds an email
   address. The tool refuses to write if any address is left in any field.
5. Delete the remote wip branch once its content is confirmed on v2. Never force-push. Never touch `main`.

**A BLOCKER or MAJOR after round 2: rejected.** It does not land and does not go round again. Send the advisor the finding
and one recommendation: repair, reassign, redesign or cut. The advisor decides once. If the answer is repair, the evidence
is a test that failed first plus green lanes, with no further review. (Tobias, 2026-12-25. This replaces the one-send-back
rule and the coordinator's standing authority.)

## Facts

- **Run `bd` only in `/home/tobias/Projects/sublimite-v2`.** In a linked T3 worktree it resolves to v1's tracker
  (prefix `edit`). The hooks' JSONL warnings are harmless; nothing is imported.
- A child in a T3 worktree starts from the dispatching checkout's commit. Fast-forward that checkout to v2 first, and
  have the child confirm its base.
- A failure that names `/tmp`, a corpus or a display is a reboot fault: rebuild and run again. Never weaken a test.
- Xvfb: an explicit unused display, `-noreset -nolisten tcp`, stopped by PID. Never use `:0`.
- Off limits: `~/.local/bin/sublimite`, v1's config, profile and journals, and the working trees `sublimite`,
  `sublimite-v1-inspect` and `sublimite-v1-oracle`. The oracle may be read. Read v1 source with `git show main:<path>`.
- Do not delete worktrees or local branches. Cleanup waits for Tobias.
- A bench figure behind a must-fix or a design decision needs load1 below 2 and no lane running.
- Quota: read `quota` at a dispatch, never in a loop. Stay at or under uniform pace on Claude and Codex.
- **Every bench, fuzz or torture brief states a cap on TOTAL bytes written** (A36). No disk-saturating run on this laptop
  without the advisor.
- Worker briefs carry: no `git`, no `bd`, no `rm -rf`, no `mktemp` with a clean-up trap, nothing outside the checkout,
  build and HOME under `build/`.
- History of sessions 1 and 2: [archive](docs/worklog/2026-11-handoff-archive.md).
