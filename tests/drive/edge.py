"""Scenarios the random attack does not reach: large files, storms of input, races.

    python3 -B tests/drive/edge.py --exe build/sublimite-v2 [--sanitized] [NAME ...]

Each prints one line: ok or FAIL, what was measured, and a picture. Texts are compared byte for byte.
"""

import argparse
import multiprocessing
import os
from pathlib import Path
import random
import shutil
import signal
import sys
import time

import answers
from attack import SCRATCH, calibrate, difference
from drive import DISPLAYS, Editor, Server, die_with_parent, target_for
import questions

BIG = 100_000_000


def wait_file(path, want, seconds=20):
    """None, or how the file differs from `want` when the time is up."""
    end = time.monotonic() + seconds
    while time.monotonic() < end:
        if path.stat().st_size == len(want) and path.read_bytes() == want:
            return None
        time.sleep(.05)
    return difference(want, path.read_bytes())


def answer(editor, act, seconds=30):
    """Seconds from an input to the first change of the window, or None."""
    editor.settle(quiet=.1)
    editor.clear_damage()
    act()
    return editor.wait_damage(seconds)


def opened(editor, name, data):
    path = editor.work / name
    path.write_bytes(data)
    took = editor.start(path)
    if took is None:
        raise AssertionError("it did not start")
    return path, took


def big_file(editor):
    line = b"%07d the quick brown fox jumps over the lazy dog, again and again and again\n"
    data = b"".join(line % i for i in range(BIG // len(line % 0)))
    path, took = opened(editor, "big.log", data)
    note = [f"{len(data) >> 20} MiB opened in {took:.2f} s"]
    for name, act in (("type", lambda: editor.type("x")), ("end", lambda: editor.key("ctrl+End")),
                      ("type at end", lambda: editor.type("y")), ("start", lambda: editor.key("ctrl+Home")),
                      ("page", lambda: editor.key("Next")), ("wheel", lambda: editor.wheel(40))):
        note.append(f"{name} {(answer(editor, act) or -1) * 1000:.0f} ms")
    want = b"x" + data + b"y"
    begun = time.monotonic()
    editor.key("ctrl+s")
    wrong = wait_file(path, want, 60)
    note.append(f"saved in {time.monotonic() - begun:.1f} s, {editor.usage()[1] >> 20} MiB resident")
    editor.key("ctrl+a")
    editor.type("z")
    editor.key("ctrl+z")
    editor.key("ctrl+z", 2)
    editor.key("ctrl+s")
    return wrong or wait_file(path, data, 60) and "after undoing everything: " + str(wait_file(path, data, 1)), note


def big_line(editor):
    data = b"head\n" + b"abcdefghi " * 1_000_000 + b"\ntail\n"
    path, took = opened(editor, "line.c", data)
    note = [f"{len(data) >> 20} MiB in one line opened in {took:.2f} s"]
    for name, act in (("down", lambda: editor.key("Down")), ("end", lambda: editor.key("End")),
                      ("type", lambda: editor.type("X")), ("home", lambda: editor.key("Home")),
                      ("type", lambda: editor.type("Y"))):
        note.append(f"{name} {(answer(editor, act) or -1) * 1000:.0f} ms")
    editor.settle(timeout=10)
    editor.key("ctrl+s")
    wrong = wait_file(path, b"head\nY" + data[5:-6] + b"X\ntail\n", 5)
    if wrong:
        wrong = f"End typed at byte {path.read_bytes().find(b'X')}; {wrong}"
    return wrong, note


def key_storm(editor):
    """4,000 keys as fast as the server takes them, with saves among them."""
    path, _ = opened(editor, "storm.c", b"")
    r, want = random.Random(editor.server.number), ""
    begun = time.monotonic()
    for i in range(80):
        word = "".join(r.choice("abcdefgh ij;") for _ in range(50))
        editor.type(word)
        want += word
        if i % 8 == 7:
            editor.key("Return")
            indent = len(want.rsplit("\n", 1)[-1]) - len(want.rsplit("\n", 1)[-1].lstrip(" "))
            want += "\n" + " " * indent
        if i % 5 == 4:
            editor.key("ctrl+s")
    sent = time.monotonic() - begun
    editor.settle(quiet=.3, timeout=20)
    note = [f"4000 keys sent in {sent:.1f} s, shown after {time.monotonic() - begun:.1f} s"]
    editor.key("ctrl+s")
    time.sleep(.5)
    editor.key("ctrl+s")
    return wait_file(path, want.encode()), note


def undo_run(editor):
    """1,500 separate edits, all undone, all redone, and undone again half way."""
    path, _ = opened(editor, "undo.txt", b"base\n")
    texts = [b"base\n"]
    for i in range(1500):
        editor.key("Return") if i % 2 else editor.key("Tab")
    editor.settle(quiet=.3, timeout=30)
    editor.key("ctrl+s")
    time.sleep(1)
    full = path.read_bytes()
    if full.count(b"\n") != 751:
        return f"750 lines were typed, {full.count(10) - 1} are there", []
    begun = time.monotonic()
    for want, act in ((texts[0], "ctrl+z"), (full, "ctrl+y"), (texts[0], "ctrl+z")):
        editor.key(act, 1600)
        editor.settle(quiet=.3, timeout=30)
        editor.key("ctrl+s")
        wrong = wait_file(path, want)
        if wrong:
            return f"after 1600 {act}: {wrong}", []
    return None, [f"3 runs of 1500 steps in {time.monotonic() - begun:.1f} s"]


def resize_typing(editor):
    path, _ = opened(editor, "resize.txt", b"")
    r, want = random.Random(5), ""
    for i in range(150):
        word = f"word{i} "
        editor.type(word)
        want += word
        editor.resize(r.randrange(1, 1900), r.randrange(1, 1100))
    editor.resize(1000, 700)
    editor.settle(quiet=.3, timeout=20)
    editor.key("ctrl+s")
    return wait_file(path, want.encode()), []


def held_key(editor):
    """A key held for 2 s: about 1.7 s of repeats at 40 Hz, then nothing."""
    path, _ = opened(editor, "held.txt", b"")
    editor.hold("a", True)
    time.sleep(2)
    editor.hold("a", False)
    editor.settle(quiet=.3)
    editor.key("ctrl+s")
    time.sleep(.5)
    n = len(path.read_bytes())
    time.sleep(1)
    editor.key("ctrl+s")
    time.sleep(.5)
    later = len(path.read_bytes())
    return None if later == n and 45 <= n <= 95 else f"{n} letters, {later} after a second", [f"{n} letters"]


def save_typing(editor):
    """Types into 20 MB while saves run; the last save must hold everything."""
    data = b"0123456789abcde\n" * (20_000_000 // 16)
    path, _ = opened(editor, "busy.log", data)
    want = ""
    for i in range(40):
        editor.key("ctrl+s")
        for _ in range(5):
            editor.type(f"w{i} ")
            want += f"w{i} "
            time.sleep(.02)
        kept = path.read_bytes()
        if not kept.endswith(data[-1000:]) or len(kept) < len(data):
            return "a save in place left a short or wrong file while it ran: " + difference(data, kept), []
    editor.settle(quiet=.3)
    for _ in range(3):
        time.sleep(1)
        editor.key("ctrl+s")
    return wait_file(path, want.encode() + data), []


def quit_saving(editor):
    """Ctrl+S and Ctrl+Q at once: it ends by itself, and the file holds the text."""
    data = b"0123456789abcde\n" * (20_000_000 // 16)
    path, _ = opened(editor, "quit.log", data)
    editor.type("last words")
    editor.key("ctrl+s")
    editor.key("ctrl+q")
    code = editor.process.wait(20)
    return wait_file(path, b"last words" + data, 1) or (f"status {code}" if code else None), []


def early_resize(editor):
    """Resized as the window appears, 20 times."""
    editor._painted = lambda: True
    ended = []
    for _ in range(20):
        path = editor.work / "early.c"
        path.write_bytes(b"abc\n")
        editor.start(path)
        time.sleep(.4)
        if editor.process.poll() is not None:
            ended.append(editor.process.returncode)
        else:
            editor.key("ctrl+q")
            editor.process.wait(5)
    said = {p.read_text()[-80:] for p in editor.logs.glob("stderr-*")} - {""}
    return f"{len(ended)} of 20 starts ended by themselves, {said}" if ended else None, []


def small_window(editor):
    """An arrow and a letter while the window is too low for three rows, then a large window."""
    path, _ = opened(editor, "small.c", b"abc\n")
    editor.type("Q")
    editor.settle()
    editor.resize(400, 50)
    time.sleep(.3)
    editor.key("End")
    editor.type("R")
    time.sleep(.3)
    editor.resize(1200, 800)
    time.sleep(1)
    editor.key("ctrl+s")
    return wait_file(path, b"QabcR\n", 5), []


def held_arrow(editor):
    """Down held for 3 s in a full-screen window: the caret must stop with the key."""
    editor.size = (1900, 1180)
    path, _ = opened(editor, "arrow.c", b"    int number = 12345; /* a line of ordinary length */\n" * 3000)
    editor.settle(quiet=.2)
    editor.hold("Down", True)
    time.sleep(3)
    editor.hold("Down", False)
    released = last = time.monotonic()
    editor.clear_damage()
    while editor.wait_damage(.5) is not None:
        last = time.monotonic()
    late = last - released
    return f"it moved on for {late:.2f} s" if late > .2 else None, [f"stopped {late:.2f} s after release"]


def fast_saves(editor):
    """After a save the unsaved dot goes, also when the save is over in a moment (a file on tmpfs)."""
    path, _ = opened(editor, "fast.c", b"int a;\n")
    stuck = 0
    for n in range(1, 41):
        editor.type("x")
        time.sleep(.05)
        editor.key("ctrl+s")
        time.sleep(.5)
        dot = (editor.picture((266, 2, 18, 14)).astype(int).sum(axis=2) < 400).sum() > 2
        stuck += bool(dot and path.read_bytes().count(b"x") == n)
    return f"{stuck} of 40 saves still showed as unsaved half a second later" if stuck else None, []


def hidden_indent(editor):
    """End and Home on a long line, then a click on a short one: the rows must look as before."""
    editor.size = (900, 400)
    opened(editor, "wide.c", b"int main(void)\n{\n    int wide = " + b"value + " * 100 + b"0;\n" + b"    line();\n" * 30)
    editor.settle()
    editor.click(600, 18 * 8 + 9)
    before = editor.settle(quiet=.2)
    editor.click(600, 18 * 3 + 9)
    editor.key("End")
    editor.key("Home")
    time.sleep(.5)
    editor.click(600, 18 * 8 + 9)
    after = editor.settle(quiet=.2)
    changed = (before != after).any(axis=2)[18:360].any(axis=1).sum()
    return f"{changed} of 342 pixel rows differ: the view is still scrolled sideways" if changed else None, []


def quick_click(editor):
    """A click right after a letter must move the caret."""
    editor.size = (900, 400)
    path, _ = opened(editor, "click.c", b"line\n" * 40)
    editor.settle()
    missed = 0
    for i in range(20):
        row = 3 + i % 12
        editor.type("a")
        editor.click(700, 18 * row + 9)
        editor.type("Q")
        time.sleep(.1)
        editor.key("ctrl+s")
        time.sleep(.3)
        data = path.read_bytes()
        missed += data[:data.find(b"Q")].count(b"\n") + 1 != row
        editor.key("BackSpace")
    return f"{missed} of 20 clicks did nothing" if missed else None, []


def write_protected(editor):
    """Ctrl+S on a file without write permission must not replace it without a word."""
    path = editor.work / "locked.c"
    path.write_bytes(b"text\n")
    path.chmod(0o444)
    editor.start(path)
    editor.type("N")
    editor.key("ctrl+s")
    time.sleep(1)
    return "the first Ctrl+S replaced it" if path.read_bytes() != b"text\n" else None, []


def new_name(editor):
    """Started with the name of a file that does not exist: the text can be saved there."""
    path = editor.work / "new.c"
    editor.start(path)
    editor.type("text")
    editor.key("ctrl+s")
    time.sleep(1)
    return None if path.exists() else "Ctrl+S made no file", []


ALL = [big_file, big_line, key_storm, undo_run, resize_typing, held_key, save_typing, quit_saving, early_resize,
       small_window, held_arrow, fast_saves, hidden_indent, quick_click, write_protected, new_name,
       *questions.ALL, *answers.ALL]
ENDED = {quit_saving, early_resize, *questions.ENDED, *answers.ENDED}     # these end the editor themselves


def one(job):
    name, exe, sanitized, out = job
    die_with_parent()
    signal.signal(signal.SIGTERM, lambda *_: sys.exit(3))
    play = next(f for f in ALL if f.__name__ == name)
    base = SCRATCH / f"edge-{name}-{os.getpid()}"       # two runs at once share nothing
    server = Server(base, offset=(ALL.index(play) + os.getpid()) % len(DISPLAYS))
    target = target_for("v2", exe)
    if play in answers.ALL:
        calibrate(server, target)
    if play in answers.SMALL_DISK:
        base = answers.small_disk(base, play)
    editor = Editor(server, target, base, sanitized=sanitized)
    begun, wrong = time.monotonic(), "not finished"
    try:
        try:
            wrong, note = play(editor)
        except questions.Wrong as error:
            wrong, note = str(error), []
        except Exception as error:
            wrong, note = f"{type(error).__name__}: {error}", []
        if editor.process and editor.process.poll() is None:
            try:
                editor.screenshot(out / f"{name}.png")
            except Exception as error:      # the window is closing
                note = [*note, f"no picture: {type(error).__name__}"]
        elif not wrong and play not in ENDED:
            wrong = "it ended"
        reports = editor.reports()
        if reports:
            wrong = f"{wrong}; {reports[0][:3000]}"
        return name, wrong, note, time.monotonic() - begun
    finally:
        editor.close()
        server.close()
        if not wrong:
            shutil.rmtree(base, ignore_errors=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("names", nargs="*", default=[])
    parser.add_argument("--exe", required=True, type=lambda s: Path(s).resolve())
    parser.add_argument("--sanitized", action="store_true")
    parser.add_argument("--jobs", type=int, default=3)
    parser.add_argument("--out", type=Path, default=Path("build/drive/edge"))
    args = parser.parse_intermixed_args()
    args.out.mkdir(parents=True, exist_ok=True)
    jobs = [(n, args.exe, args.sanitized, args.out) for n in args.names or [f.__name__ for f in ALL]]
    failed = 0
    with multiprocessing.get_context("spawn").Pool(args.jobs, maxtasksperchild=1) as pool:
        for name, wrong, note, took in pool.imap_unordered(one, jobs):
            failed += bool(wrong)
            print(f"{'FAIL' if wrong else 'ok  '} {name} ({took:.0f} s): {'; '.join(note)} {wrong or ''}", flush=True)
    return failed != 0


if __name__ == "__main__":
    sys.exit(main())
