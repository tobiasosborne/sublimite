# tests/drive: the editor under a keyboard, a mouse and random attack

These tools use the shipped program as a person does: through its X11 window. They start it on a private Xvfb
(displays :300 to :359, or those in `DRIVE_DISPLAYS`) with throwaway directories in `/dev/shm/gui-fuzz`, and stop only
what they started. They refuse to run while `DISPLAY` or `WAYLAND_DISPLAY` is set, and to start an editor on any other
display or with a profile directory outside its sandbox. Needs python3-xlib, numpy, PIL. What the machine lacks, a
free display for example, is one line `environment: ...` and exit status 2, never a verdict. Runs may overlap: Xvfb's
own lock decides who gets a display, and the other run takes the next one.

| File | What it is |
|---|---|
| `drive.py` | Xvfb, keyboard, mouse, window, pictures, process figures, sanitizer reports |
| `model.py` | What text, caret, selection and undo history should be, written from the signed headers |
| `files.py` | The files to edit, each a function of a seed |
| `gen.py` | Random sessions: `normal` (a person at work), `hostile`, `disk` (another program changes the file), `ask` (questions answered, withdrawn, ignored or overtaken; only with `--mode ask`) |
| `screen.py` | Finds the caret and reads the rows back from pixels |
| `attack.py` | Runs, judges, replays and shrinks sessions |
| `hand.py` | Keeps one editor open and drives it step by step, with pictures |
| `san.mk` | Builds the program with ASan and UBSan |
| `edge.py` | Scripted scenarios, with those of the next two files |
| `questions.py` | Questions, new names and small windows |
| `answers.py` | Attacks on the answer key, links and full disks |
| `lane.py`, `test_lane.py` | The landing run, `make check-drive`, and the tests of its rules |
| `runner.py` | Runs programs, counts what they write, stops them at the cap, leaves no process behind |
| `selftest.py`, `broken.c` | Plants faults and shows that each is caught, and that a slow machine is not one |

    unset DISPLAY WAYLAND_DISPLAY
    python3 -B tests/drive/selftest.py --exe build/sublimite-v2
    python3 -B tests/drive/attack.py run --exe build/sublimite-v2 --seeds 0:500 --jobs 6 --seconds 600
    make -f tests/drive/san.mk build/san/sublimite-v2
    python3 -B tests/drive/attack.py run --exe build/san/sublimite-v2 --sanitized --seeds 500:700 --jobs 4
    python3 -B tests/drive/attack.py replay --exe build/sublimite-v2 build/drive/seed-17/case.json

Every tool here runs under a cap: when it and all it has started have written more than 1 GiB, it is stopped, with
status 2. That holds on any file system, and the last line says how much it was. State another cap for a longer run,
in MiB: `DRIVE_CAP_MIB=4096 python3 ...`. 200 sessions write about 450 MiB (M).

A failure leaves `build/drive/seed-N/` with the session, the picture, the logs, the expected and the found bytes, and
in `small/` the shortest session that still fails the same way. `--role v1` is for calibration against the v1 oracle.

## The landing run

`make check-drive`, part of `make check`, plays the scenarios and random sessions with fixed seeds, some of them with
`--mode ask`, on the release build, four at a time. `BY_HAND` in `lane.py` names the scenarios it leaves out, and why.
The long random run stays manual. The lane is red when

- a scenario or session fails, has no result, or is defined and not listed, or `BY_HAND` names one that is gone;
- a **known fault passes**. `EXPECTED` in `edge.py` holds the known faults: scenario, bead, and words its failure
  must contain. Such a failure is accepted, any other failure of that scenario is not. Whoever repairs the bead takes
  the line out in the same commit;
- a job leaves a process behind, or all jobs together write more than 1 GiB (counted by the kernel at `write`, on any
  file system, and stopped there). Nearly all of it goes to `/dev/shm`, not to the disk;
- fewer than four fifths of the pictures could be read: the number is fixed with the sessions (`READ` in `lane.py`);
- python3-xlib, numpy, PIL, Xvfb or a free display is missing.

`build/drive/lane/` holds the evidence. Play a scenario again with `edge.py --exe build/sublimite-v2 NAME`, a session
with `attack.py replay --exe build/sublimite-v2 build/drive/lane/seed-N/case.json`.

## Scenarios

`python3 -B tests/drive/edge.py --exe build/sublimite-v2 [NAME ...]` plays what the random attack does not reach: a
95 MiB file, a 10 MB line, 4,000 keys at once, 1,500 undo steps, resizing and saving while typing, one scenario for
each fault found by hand, and those of `questions.py` and `answers.py`. Each prints `ok` or `FAIL` and leaves a
picture in `--out`.

Before a save replaces another program's change or a write-protected file, and before a close drops text, v2 asks. A
file both changed and write-protected gets one question, answered once. The rules under attack:

- The key that asks never answers. Ctrl+S, Ctrl+Q and the close button only ask again, however often or long they are
  pressed.
- Only `ANSWER` in `attack.py` (Ctrl+Enter) answers, with an Enter freshly pressed after the frame with the whole
  question was presented in a mapped window (`unmapped_question` and `small_question` of `make check-run`). What counts
  is when the X server took the key, not when the editor reads it: `right_behind` reads the row and presses the key in
  one step for the server. An Enter that was down when the window got the focus
  never answers until it has been released. A Ctrl that was down does not matter.
- The key that answers never asks. If the answered save finds a new fact (changed again, now write-protected, deleted,
  no longer a regular file), the row shows a notice, nothing is replaced, and the text stays unsaved. Ctrl+Enter
  does nothing then. Only Ctrl+S, Ctrl+Q or close asks again.
- Escape, an edit or a caret move withdraws the question.

## Waiting

No verdict here rests on a fixed time. `Editor.comes(what)` in `drive.py` waits until `what` is true, or until the
editor and its X server have not run for 150 ms and none of their threads wants a CPU. Then the editor has worked off
everything, however slow the machine, and what is not there will not come. An idle editor and its Xvfb do not run at
all (M, 5 s), and while work is left their longest pause was 66 ms (M, load 22). A caret that blinks more often than
every 150 ms, or any other steady timer, would break this: every wait would then end after 90 s as "still at work".
Input that has to arrive together goes into `with editor.at_once():`.

`full_disk` and `full_profile` mount a tmpfs of 1 MiB in a user namespace of their own; no root is needed, and they
refuse to fill anything larger. `link_race` counts how often a version that arrives between the last look at the name
and the rename is replaced, a known gap (N1 in `docs/decisions/L2-1-file.md`), and fails above 7 of 150 (E; 0 to 3
seen, M).

## Faults the attack steps around

`_drain` in `attack.py` waits for arrow keys to be worked off; `held_arrow` fails where each takes a picture of its own.
`ANSWER = None` ends a random session at its first question, for a preview without an answer key.

## What is checked

After every burst: the process lives; a typed character changes the window; the bytes saved with Ctrl+S are the
model's; no sanitizer or ASSERT output; resident memory has not grown by more than 300 MiB (E) beyond eight
times the text; the caret is in the window; every visible row of known characters shows the model's text. Some
sessions also check that an idle editor uses under 10 % (E) of a CPU, that the picture survives a covering window and
a resize there and back, that a save followed at once by a close loses nothing, that a close with unsaved text is
refused once, and that a file changed, deleted or write-protected by another program is not written before the question
is answered, nor by an answer when it changes once more while the question stands. A session may also begin with a name that has no file or no directory, or whose file another program makes
meanwhile, and with resizes in its first quarter of a second. The limits marked (E)
are wide on purpose: they separate a fault from a loaded machine, and are not performance targets.

## What the model does not know

Where the outside cannot tell, the model keeps every possibility and lets the saved file decide.
- Two keys undo together if the editor saw them less than 300 ms apart. An undo that contradicts the clock is accepted
  and counted ("undo groups against the clock"); many of them are a finding.
- Clicks, page keys and vertical moves over wrapped rows are followed by a probe: a marker is typed and saved, and must
  stand in an unchanged text at one place on the right side of the old caret. The exact row is not checked there.
- Rows are read only at the default font size and up to the first character outside ASCII, of a wrapped text only the
  caret's line, and only while it fits the window. How other scripts look needs eyes.
- v1 alone: a Ctrl+S that has no effect for 0.5 s is pressed again, up to three times, and counted ("saves pressed
  again"). In v2 a save without effect is a failure.
