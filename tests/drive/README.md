# tests/drive: the editor under a keyboard, a mouse and random attack

These tools use the shipped program as a person does: through its X11 window. They start it on a private Xvfb
(displays :300 to :359) with throwaway directories in `/dev/shm/gui-fuzz`, and stop only what they started.
`DISPLAY` is dropped before anything else runs, so the real desktop cannot be reached. Needs python3-xlib, numpy, PIL.

| File | What it is |
|---|---|
| `drive.py` | Xvfb, keyboard, mouse, window, pictures, process figures, sanitizer reports |
| `model.py` | What text, caret, selection and undo history should be, written from the signed headers |
| `files.py` | The files to edit, each a function of a seed |
| `gen.py` | Random sessions: `normal` (a person at work), `hostile`, `disk` (another program changes the file) |
| `screen.py` | Finds the caret and reads the rows back from pixels |
| `attack.py` | Runs, judges, replays and shrinks sessions |
| `hand.py` | Keeps one editor open and drives it step by step, with pictures |
| `san.mk` | Builds the program with ASan and UBSan |
| `selftest.py`, `broken.c` | Plants faults and shows that each is caught |

    python3 -B tests/drive/selftest.py --exe build/sublimite-v2
    python3 -B tests/drive/attack.py run --exe build/sublimite-v2 --seeds 0:500 --jobs 6 --seconds 600
    make -f tests/drive/san.mk build/san/sublimite-v2
    python3 -B tests/drive/attack.py run --exe build/san/sublimite-v2 --sanitized --seeds 500:700 --jobs 4
    python3 -B tests/drive/attack.py replay --exe build/sublimite-v2 build/drive/seed-17/case.json

A failure leaves `build/drive/seed-N/` with the session, the picture, the logs, the expected and the found bytes, and
in `small/` the shortest session that still fails the same way. `--role v1` is for calibration against the v1 oracle.

## Scenarios

`python3 -B tests/drive/edge.py --exe build/sublimite-v2 [NAME ...]` plays what the random attack does not reach: a
95 MiB file, a 10 MB line, 4,000 keys at once, 1,500 undo steps, resizing and saving while typing, and one scenario for
each fault found by hand. Each prints `ok` or `FAIL` and leaves a picture in `--out`.

## Faults the attack steps around

These are faults of the preview 9b6874cf that would hide others. Take the exception out of `attack.py` or `screen.py`
when the fault is repaired, and let `edge.py` guard it.

| fault | exception | scenario |
|---|---|---|
| a window under three rows can freeze it | `SMALLEST` | `small_window` |
| the caret fills no block on a control character or invalid byte | `_look` | none |
| "Saving" can stay after a fast save | the masked rows in `_same_picture` | `fast_saves` |
| arrow keys are worked off slowly | `_drain` | `held_arrow` |

## What is checked

After every burst: the process lives; a typed character changes the window within 6 s (E); the bytes saved with Ctrl+S
are the model's; no sanitizer or ASSERT output; resident memory has not grown by more than 300 MiB (E) beyond eight
times the text; the caret is in the window; every visible row of known characters shows the model's text. Some
sessions also check that an idle editor uses under 10 % (E) of a CPU, that the picture survives a covering window and
a resize there and back, that a save followed at once by a close loses nothing, that a close with unsaved text is
refused once, and that a file changed by another program is not overwritten by the first save. The limits marked (E)
are wide on purpose: they separate a fault from a loaded machine, and are not performance targets.

## What the model does not know

Where the outside cannot tell, the model keeps every possibility and lets the saved file decide.
- Two keys undo together if the editor saw them less than 300 ms apart. An undo that contradicts the clock is accepted
  and counted ("undo groups against the clock"); many of them are a finding.
- Clicks, page keys and vertical moves over wrapped rows are followed by a probe: a marker is typed and saved, and must
  stand in an unchanged text at one place on the right side of the old caret. The exact row is not checked there.
- Rows are read only without sideways scrolling, at the default font size, and up to the first character outside ASCII.
  How other scripts look needs eyes.
- A Ctrl+S that has no effect for 0.5 s is pressed again, up to three times, and counted ("saves pressed again").
