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

Two tracks run side by side: Track A (Opus) is the journal and headless editor, Track B (Sol) is the window. Each bead
has a brief in `docs/briefs/`. `bd list --status in_progress` names what is running. Order of work:

- Track A: 2b-1 writer, finish edit-core, 2b-2 recovery, EDIT-INTEGRATION, 2b-3, L2-3, savectl, minimal L5, Wave 1 gate.
- Track B: layout, font, guard by thread, plat window (X11), font_async, XShm raster, plat clipboard, tabs and app_paint.
- Then cmd and keys, basic find, close prompt, first-trial gate.

| Branch | What it is |
|---|---|
| `t3/implement-x11-platform-window` e9d9d8c | X11 window (v2-4tr.3), in its send-back round on local `t3/land-plat-window` (`docs/briefs/W2-plat-window-sendback.md`). |
| `t3/implement-journal-writer` 827f675 | 2b-1 journal writer (v2-0fv.28), finished, in its send-back round on local `t3/land-journal-writer` (`docs/briefs/L2-2b1-journal-writer-sendback.md`, A37). The same reviewer re-checks it; what remains goes to the advisor. |
| (no push yet) | font_async (v2-4tr.2) and raster (v2-4tr.4), running. Ready to dispatch: clipboard (`docs/briefs/W2-plat-clipboard.md`) when the plat window lands, edit-core's finish (`docs/briefs/edit-core-finish.md`) when 2b-1 lands. |
| `t3/implement-edit-core` dd58ba7 | edit-core, to be finished after 2b-1. Only `tests/lanes.mk` conflicts. |
| `t3/journal-runtime` a94af15 | Journal runtime from before A28. A source of parts, not a base. |
| `t3/wip-2b1-append-bench` c0a571e | Append latency bench. **Its default run writes over 1 TB. Do not run or land it as it is.** |

Savectl's brief must carry: remove the file module's own async save pipeline (`file_save_begin` and its job slot);
WRITING checks custody's `file_temp.source` again (v2-4xk, F5); spec errata 1, 3, 5 and 8; the custody hand-over gap;
A37 (it passes its cutoff as payer to `journal_sync`, retries capture on WAIT, and leaves a full image through exceptional
recovery).

## Open with the advisor

- Nothing.

## Open for Tobias

- v2-b4y: when a mapped source is unverifiable or changed, offer to export what is on screen to a new name?

## How a landing works

1. One review by an agent that did not write the code (Opus or Sol; Sol for nothing that writes fault or kill tests,
   the Codex filter stops those jobs). A send-back needs a correctness counter-example. At most one send-back round.
   Notes go to one backlog bead per review.
2. Merge onto current v2. On the merged tree `make check`, `make check-tsan` and `make fuzz-smoke` exit 0, seen without
   a pipe. The lanes may run side by side once the binaries are built.
3. Commit `<wave>.<n>: <summary> (bd-xyz)`, push `v2`, close the bead with the evidence.
4. **Refresh the tracker backup.** In the canonical checkout run `python3 -B tools/export_beads.py` and commit
   `.beads/issues.jsonl`. The repository is public. The `owner` field is dropped on purpose, because it holds an email
   address. The tool refuses to write if any address is left in any field.
5. Delete the remote wip branch once its content is confirmed on v2. Never force-push. Never touch `main`.

**When a must-fix is open after the send-back round** (left by it or added by it), the coordinator may land their own
repair without asking the advisor only if all of these hold (advisor, 2026-12-25):

1. It is a few lines and changes no signed text, public header contract or wire format.
2. Its test failed first and passes now, and every lane exits 0 on the final tree.
3. The reviewer, who did not write it, has read the actual repair, not only the idea, and agrees.
4. It is not in the crash-safety chain: file, journal, undo, edit, savectl, app_session, or the `os` functions they use
   for writing, syncing and fault handling. Those go to the advisor.
5. It is the first such repair on that landing. If it uncovers or causes another must-fix, stop and bring the case.

Record each use in the review file, and list the uses in the next message to the advisor.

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
