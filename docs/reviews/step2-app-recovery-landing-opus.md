# Landing review: the app keeps text through a kill (v2-0fv.34), Opus

Reviewed: `3940fc16` on `t3/app-recovery`, against v2 `9700691c`, 2026-12-25. First look of the two that law 8 allows.
The reviewer did not write the code.

**Verdict: REJECT.** Two BLOCKERs and one MAJOR. All three need the disk of the journal to be full at one moment. In
each BLOCKER typed text is gone although the disk had, or got, room for it, and nothing on the window says so.

Every figure below is (M), from this review's runs on a loaded machine, rel build. They show an effect, they are not
benchmarks. A line is one of `3940fc16`.

## Findings

### 1. BLOCKER: Ctrl+Q after a start on a full disk deletes the only copy of unsaved text

`src/app/app_session.c:412-423` (`keep_or_omit`), then `:435` (`drain_stuck` unlinks the image).

How a user gets there:

1. type into a file, do not save; the editor or the machine dies;
2. start the editor again while the disk with `~/.local/share` is full;
3. the window is empty (finding 3), so press Ctrl+Q.

The editor asks nothing, exits 0 and removes `session.journal`. The text was in there and nowhere else.

Cause: the recovered text has its edit already, but it waits in `BUF_OPENING`/`OPEN_LISTED` for a TABS record that the
full disk refuses (`app_buffers.c:793`, `:825`). `keep_or_omit` keeps a text without an edit, or a LIVE one. This one is
neither. `app_buffers_places` (`app_buffers.c:137`) counts only LIVE texts, so `quit` does not ask either.

Shown by `tests/review/full_start.py quit`: FAIL in 3 of 3 runs. Cause checked: with `!b->edit` in that condition
replaced by `b->state != BUF_LIVE`, the case passes (1 run). That was a trial, not a reviewed repair; the missing
question is still missing with it.

### 2. BLOCKER: one Ctrl+S on a full disk can leave the journal unable to keep anything afterwards

`src/app/app_session.c:253` (`cover_may_start`: `if (b->apart || !b->ctl) return true;`), with
`src/app/app_save.c:36` (savectl's checkpoint) and `src/journal/writer.c:1042` (the newer request revokes the older).

How a user gets there: the disk is full while Ctrl+S is pressed, then has room again. The save goes directly to the file
and is reported saved, which is true. After that the user goes on typing.

The controller is in `SAVECTL_RECOVERY_PENDING_CHANGED` and asks for a protecting checkpoint. The app asks for its own
cover of the same text with another target. Each request revokes the other's (`JOURNAL_SUPERSEDED`), each side asks
again, and neither is ever committed. A temporary trace of the requests shows exactly this alternation. Whether it
starts depends on timing, so some runs pass. Consequences:

- **Text typed afterwards does not come back after a kill.** `brief_full.py killed_clean`: 5 of 9 runs lost it. The row
  shows no warning and STATUS says HEALTHY.
- **The editor cannot end.** Ctrl+Q, Ctrl+Enter, or closing the tab first, leaves a process without a window that holds
  the lock: `discard` 2 of 5, `close` 2 of 5 runs. The next start ends with exit 1, "another editor has … open and does
  not answer".
- **The journal grows with nobody typing**, by 0.9 to 1.4 MB a second, with well over half of one core (`growth_clean`,
  `growth_typed`), on a disk that was just full.

Cause checked with two trial builds. Letting the cover wait until the controller rests (dropping `b->apart ||`): 15 of
15 runs of the eight cases pass, and `life.py` seeds 2002 and 2026, which fail on `3940fc16`, pass. Letting the cover
wait in `CONFLICT_CANCEL` and not in `RECOVERY_PENDING`: 9 of 9 runs fail. The repair needs a test that fails first and
that does not depend on luck, for example by holding the writer between the two requests.

### 3. MAJOR: after a start on a full disk the window is black, says nothing and drops keys

`src/app/app_window.c:994-999` (`waits`), `src/app/app_buffers.c:793`.

Same start as finding 1, with a text to bring back. The window stays black: no text, no row, no reason. `waits` answers
`RUN_DONE` when no text is live and the journal is unhealthy, so typed keys are discarded. When the disk has room again
the recovered text appears, the keys typed meanwhile are gone, and nothing says so. A first start on a full disk, with
nothing to recover, behaves well: exit 1 and `session: JOURNAL IO E_NOSPC`.

Shown by `tests/review/full_start.py shown`: FAIL in every run. The trial change for finding 1 does not help here.

### MINOR (one backlog bead; none holds the landing)

- **CLOSE never answers after a failed fsync of the journal and a direct save** (`life.py` with `REVIEW_FAULT=nosync
  REVIEW_HELD=1`, seeds 9006 and 9009). Separate from finding 2: the trial change does not cure it. Only over the command
  stream; in the window the same steps end with exit 0 (`tests/review/nosync.py`, four cases). Part of "a broken journal
  is not replaced", which is known.
- After a direct save of an edited text, a kill can bring the later text back beside its file and not as that file's
  text (`steps.py back_edited_before`). Nothing is lost. That case prints FAIL because it looks at the first entry only.
- `dependent` (`app_save.c`) knows mapped texts and drafts. An unmapped text over 64 KiB that would have to be rebuilt
  from an inode is not protected when another text's save displaces that inode. It takes an outside `mv`, a consent and a
  kill. From reading, not shown.
- A file handed over by a second start just before the first shuts down is acknowledged and then not opened. From
  reading, not shown.
- `docs/decisions/v2-0fv.34.md` says that larger texts are saved without a cover; `app_cover_due` in the save paths has
  no size limit. The document or the code is wrong.

## The author's tests

Fourteen faults were planted in `src/app`, one at a time, each run against one case. All seven cases pass on the clean
binary. Ten faults were caught:

| case | fault | result |
|---|---|---|
| `draft_question` | a draft never raises the question | fails |
| `blocked` | a save never refuses for another text | fails |
| `saves_apart` | the row does not name the other file | fails |
| `saves_apart` | the next waiting save is dropped | fails |
| `damaged` | told as said before it was shown | fails |
| `damaged` | never told as said | fails |
| `new_after_kill` | the recovered text wins over the file asked for | fails |
| `no_answer` | a holder that does not answer counts as one that did | fails |
| `slow_quit` | quitting does not wait for a save under way | fails |
| `slow_quit` | the loop spins while a save is under way | fails, 100 of 100 ticks |

So each of them can fail. The other four, in the drain, in `quit` and in the barrier's deadline, did not make `slow_quit`
fail: it covers a quit that waits for a **save**, not the drain's own last sync, where a spin would go unseen.

The changes to `tests/drive/drive.py` and `questions.py` weaken no check that I could find. `over()` now deletes the
journal, so those conversations do not see recovery; the lane has other cases for that.

None of the lanes has the journal's disk full during a start with something to recover, or full for one save and then
well again with a kill or a quit after it. Findings 1 to 3 all sit there.

## What was run and held

- `tests/review/life.py`: random lives with typing, undo, saves, switches, closes, quits, kills, other programs' writes,
  renames, links and modes, against an oracle of its own. About 190 lives of 120 steps with a disk that fills and
  empties (`REVIEW_HELD=1` keeps away from finding 2): no text lost, wrong or in the wrong file. About 50 more with files
  over 1 MiB mapped: one stop, a reply the script did not know, no fault of the editor.
- `tests/review/starts.py`: six starts at once, four times; a holder that is stopped (exit 1 after 2 s); a holder killed
  during the hand-over; a file handed over onto recovered text; a hand-over while a question stands; hard links.
- `tests/app_review_test.c`: undo to the original after a direct save, then a kill; typing after a direct save of a
  larger file, read and mapped; two failures in a row. All pass, they stay as regression cases.
- When the journal refuses a typed key the row says "That change was not made: the crash journal cannot be written.
  Saving still works". The exception is finding 3.

## Not checked

- A failing or slow disk under the user's own file beyond the author's cases; NFS and other remote file systems.
- Power loss. A kill keeps the page cache, so a missing fsync would not show in any run here.
- Rotation and the image limit (not wired in), 32 and more texts at once, very large files in the window.
- Wayland. Every window run was X11 under Xvfb.
- The author's lanes were not repeated. The new C suite ran in rel only: its
  san build was stopped after ten minutes of compiling the vendored parsers.

## Could go without losing a guarantee (no verdict)

- `cover_may_start`'s exception for `apart`: it is finding 2, and every case passes without it.
- `apart` beside the controller's own phase: both say "the controller does not know the installed version". One of them
  would do once the cover follows the phase.
- The rule for what the last TABS keeps and the rule for what `quit` asks about (`keep_or_omit`, `app_buffers_places`,
  `app_buffer_unsaved`): one predicate for both would have made finding 1 impossible.

## Running the scripts

From the root of the tree, after `make all` and with `build/preview_run_fault.so` built:

    env -u DISPLAY -u WAYLAND_DISPLAY python3 -B tests/review/full_start.py [quit|shown]
    env -u DISPLAY -u WAYLAND_DISPLAY python3 -B tests/review/brief_full.py [CASE]
    env -u DISPLAY -u WAYLAND_DISPLAY python3 -B tests/review/life.py FIRST COUNT [STEPS]

`REVIEW_SHOTS` names a directory for the pictures, `REVIEW_EXE` another binary. They use Xvfb on :160 to :164 and
`/dev/shm`, and belong to no lane.

Since the fix round `full_start.py` and `brief_full.py` are cases of `check-run` (`full_start`, `full_start_left`,
`full_start_file`, `full_once`) and of `app_session_test` (`full_start`, `full_for_one_save`), and the scripts are gone.
