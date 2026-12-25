# tests/drive: the editor under a keyboard, a mouse and random attack

These tools use the shipped program as a person does: through its X11 window. They start it on a private Xvfb
(displays :300 to :359) with throwaway directories in `/dev/shm/gui-fuzz`, and stop only what they started.
They refuse to run while `DISPLAY` or `WAYLAND_DISPLAY` is set, and to start an editor on any other display or with a
profile directory outside its sandbox. Needs python3-xlib, numpy, PIL.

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
| `edge.py`, `questions.py`, `answers.py` | Scripted scenarios; the second file has those about questions, new names and small windows, the third the attacks on the answer key, links and full disks |
| `selftest.py`, `broken.c` | Plants faults and shows that each is caught |

    unset DISPLAY WAYLAND_DISPLAY
    python3 -B tests/drive/selftest.py --exe build/sublimite-v2
    python3 -B tests/drive/attack.py run --exe build/sublimite-v2 --seeds 0:500 --jobs 6 --seconds 600
    make -f tests/drive/san.mk build/san/sublimite-v2
    python3 -B tests/drive/attack.py run --exe build/san/sublimite-v2 --sanitized --seeds 500:700 --jobs 4
    python3 -B tests/drive/attack.py replay --exe build/sublimite-v2 build/drive/seed-17/case.json

A failure leaves `build/drive/seed-N/` with the session, the picture, the logs, the expected and the found bytes, and
in `small/` the shortest session that still fails the same way. `--role v1` is for calibration against the v1 oracle.

## Scenarios

`python3 -B tests/drive/edge.py --exe build/sublimite-v2 [NAME ...]` plays what the random attack does not reach: a
95 MiB file, a 10 MB line, 4,000 keys at once, 1,500 undo steps, resizing and saving while typing, one scenario for
each fault found by hand, and those of `questions.py` and `answers.py`. Each prints `ok` or `FAIL` and leaves a picture in `--out`.

The questions follow one rule: the key that asks can never answer. Before a save replaces another program's change or a
write-protected file, and before a close drops text, v2 asks. Ctrl+S, Ctrl+Q and the close button only ask again,
however often or long they are pressed. `ANSWER` in `attack.py` (Ctrl+Enter), pressed after the question is on the
screen, is the answer. Escape, an edit or a caret move withdraws the question. The preview e502059a still takes a
second press as the answer, so there every scenario that has to answer fails.

`full_disk` and `full_profile` mount a 1 MiB tmpfs in a user namespace of their own; no root is needed. `link_race`
counts how often a version that arrives between the last look at the name and the rename is replaced, a known gap (N1
in `docs/decisions/L2-1-file.md`), and fails above 7 of 150 (E, 1 to 3 seen (M)).

## Faults the attack steps around

`_drain` in `attack.py` waits for arrow keys to be worked off, one a picture; `held_arrow` guards that. `ANSWER = None`
ends a random session at its first question, for a preview without an answer key.

## What is checked

After every burst: the process lives; a typed character changes the window within 6 s (E); the bytes saved with Ctrl+S
are the model's; no sanitizer or ASSERT output; resident memory has not grown by more than 300 MiB (E) beyond eight
times the text; the caret is in the window; every visible row of known characters shows the model's text. Some
sessions also check that an idle editor uses under 10 % (E) of a CPU, that the picture survives a covering window and
a resize there and back, that a save followed at once by a close loses nothing, that a close with unsaved text is
refused once, and that a file changed, deleted or write-protected by another program is not written before the question
is answered. A session may also begin with a name that has no file or no directory, or whose file another program makes
meanwhile, and with resizes in its first quarter of a second. The limits marked (E)
are wide on purpose: they separate a fault from a loaded machine, and are not performance targets.

## What the model does not know

Where the outside cannot tell, the model keeps every possibility and lets the saved file decide.
- Two keys undo together if the editor saw them less than 300 ms apart. An undo that contradicts the clock is accepted
  and counted ("undo groups against the clock"); many of them are a finding.
- Clicks, page keys and vertical moves over wrapped rows are followed by a probe: a marker is typed and saved, and must
  stand in an unchanged text at one place on the right side of the old caret. The exact row is not checked there.
- Rows are read only without sideways scrolling, at the default font size, and up to the first character outside ASCII.
  How other scripts look needs eyes.
- v1 alone: a Ctrl+S that has no effect for 0.5 s is pressed again, up to three times, and counted ("saves pressed
  again"). In v2 a save without effect is a failure.
