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

# Second look: `add1c5a9`, 2026-12-25

The last of the two looks. Reviewed: `git diff 5c562ea9 add1c5a9` without what came from v2 (`8cf36988`).

**Verdict: REJECT**, for one BLOCKER that the repair of finding 2 brought in. It is narrow: it needs a full disk and, on
top of that, an error of the file's own directory. One changed condition cured it in every test below. Findings 1, 2 and
3 themselves are repaired at their cause.

## BLOCKER: the cover is given up for good when the controller cannot tidy up

`src/app/app_session.c:256` (`return app_save_settle(b).status == APP_OK;`), with `src/app/app_save.c:176-190` (`unwind`
refuses after `RESOLVES` = 5 tries).

How a user gets there:

1. the journal's disk is full for one Ctrl+S; the save goes to the file and is reported saved, which is true;
2. when there is room again, the file's directory answers with an error for a moment. Shown with a directory without
   permissions (`OS_E_ACCES`). A network or USB mount that fails for a moment should do the same; that was not tried;
3. the directory is well again, the user goes on typing, and the editor or the machine dies before the next Ctrl+S.

The typed text cannot be brought back: the next start has a draft with `FILE_CHANGED`, which can only be given up.
Before the kill the row says nothing and STATUS says `HEALTHY` and `IDLE_CLEAN`.

Cause: the cover now waits until the controller rests. The five tries follow each other in consecutive turns, so that a
short error uses them all up. From then on `app_save_settle` answers REFUSED, `cover_may_start` takes that for "not yet",
and only the next save counts anew. A trace shows five tries in phase `RECOVERY_PENDING_CLEAN` with native error 3 and
no request for a cover after them.

Shown by `tests/review/given_up.py shut_for_a_moment`: FAIL in 2 of 2 runs, by `steps.py shut` in 2 of 2, and in the
window by `given_up_window.py`, 1 of 1. With the cover rule of `3940fc16` put back into `add1c5a9` the same steps bring
the text back in 5 of 5 runs, so that it is new. A directory that was renamed, renamed and back, or removed, and a file
that was removed or replaced, all bring the text back on `add1c5a9` too: "not there" is no error for the controller.

Trial change: `!= APP_WAIT` in place of `== APP_OK`. A controller that has given up is stopped and asks for nothing, so
that nobody revokes the cover. With it `given_up.py` passes in all seven cases, the window case passes,
`full_for_one_save` still needs 2 reads, `full_once` passes, and 63 random lives on a disk that flaps are clean. It was a
trial and is not in this commit.

## The three findings

| finding | repaired at its cause | what shows it |
|---|---|---|
| 1, Ctrl+Q deletes the only copy | yes | the old `full_start.py quit` passes. `listed` waiting for TABS again: `full_start` (check-run) fails and `full_start` (app_session_test) does not end; with the rule gone too, `full_start_left` fails |
| 2, endless revoking | yes, but see the BLOCKER | the old `brief_full.py`: 12 of 12 runs over six cases pass, where 5 of 9 and 2 of 5 failed. The old rule put back: `full_for_one_save` and `full_once` fail each time |
| 3, black window | yes | the old `full_start.py shown` passes. Without `SHOWS_STUCK`, or without `stand_in`, `full_start_file` fails |

**The one rule.** A text read from the journal is `BUF_OPENING` with `kept` in every step until it is shown, and `kept`
is cleared in one place only (`reopen`), when the file has the very same bytes. So the rule covers every step. A quit was
tried in the steps as well:

- `tests/review/leave.py`: a random life leaves a profile, the real window starts on it, three of four times on a full
  disk, and gets Ctrl+Q, the close button or SIGKILL 0 to 400 ms after it is mapped. 345 windows: every unsaved text was
  there at the next start.
- `tests/review/compared.py`: the window is left while a text of 2.9 MB is still compared with its file, whose reads are
  held; with room and on a full disk, by key and by button, alone and beside an open text. 8 of 8 keep it. With the rule
  counting only drafts there, 2 of 8 lose it. **No test of the author notices that fault**: this case should go into a
  lane.

**Opening without a new record.** An edit is refused and the row says so. A save goes to the file and is true. A kill, a
quit, a closed stream, or room again: the text is there. `life.py` has this now (`REVIEW_FULL_START=1`), and a disk that
is full and not full in turn behind a save (`REVIEW_FLAP=1`).

**Random lives.** About 470 on `add1c5a9`, none steered round anything (first look: about 240, steered): no text lost,
wrong or in the wrong file. In all of them the disk fills and empties; about 170 also had full starts or a flapping disk,
28 of those with mapped files. They have no failing directory, which is why they do not see the BLOCKER. All together wrote well under 2 GiB, by estimate. Failures on the
way were faults of the scripts or MINOR 1; the scripts were corrected and the same seeds run again.

`starts.py` (5 cases), `steps.py` (its 8 old cases) and `app_review_test` (rel) pass.

## New MINORs

1. **A text stands in for one that needs no record.** `stand_in` (`app_buffers.c:141`) also displaces a text of the last
   run that is only being compared and would be there a moment later. With an untitled unsaved text and an unsaved
   `a.txt`, `sublimite-v2 a.txt` on a full disk shows "untitled" (1/2) and stays there when there is room again
   (`standin_window.py`, each run). Nothing is lost, the title and the count are right, Ctrl+PageDown leads to `a.txt`.
   Over the command stream it is worse: the stand-in is not told to TABS, so that LIST goes on naming the other text as
   the active one, while an edit, a save or a CLOSE_DISCARD goes to the stand-in (`standin.py`, 3 of 3). Only test
   clients read LIST today. Leaving a `kept` text alone in `stand_in` cures `standin.py` and the start without a name, but
   not the start with one.
2. **On a full disk a text that was given up comes back.** Ctrl+Enter ends the editor, but the last TABS cannot be
   written while another text keeps the image. The safe direction.
3. **The window is black while the only thing to show is still compared with its file.** Ctrl+Q asks nothing visible then
   and Ctrl+Enter does nothing, until the comparison ends. A moment for ordinary files, longer for a large one on a slow
   disk.

## Not checked in this look

- A real network or USB file system, other errors than `OS_E_ACCES`, power loss, Wayland.
- The san build of anything new; `check-run`, `check-drive` and the other lanes as a whole. Single cases were run.
- What came from v2 in the merge, beyond the build and the runs above.

`leave.py`, `compared.py`, `given_up.py`, `given_up_window.py`, `standin.py` and `standin_window.py` are run like the
scripts above and belong to no lane.
