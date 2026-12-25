"""Scenarios the random attack does not reach: large files, storms of input, races.

    python3 -B tests/drive/edge.py --exe build/sublimite-v2 [--sanitized] [NAME ...]

Each prints one line: ok or FAIL, what was measured, and a picture. Texts are compared byte for byte.
A scenario returns (what is wrong or None, notes), or raises Wrong. Any other end of it is an error.
"""

import argparse
from contextlib import contextmanager, nullcontext
import json
import multiprocessing
import os
from pathlib import Path
import random
import shutil
import signal
import sys
import time

from Xlib import error as xerror

import answers
from attack import calibrate, difference
from drive import SCRATCH, Editor, Server, die_with_parent, reported, target_for
import questions
from questions import Wrong, need

BIG = 100_000_000

# Known faults: scenario -> (bead, words its failure must contain). The landing run (lane.py) accepts
# these failures and no other, and is red as soon as one of them passes: then its line goes.
EXPECTED = {
    "big_line": ("v2-vh1", "End typed at byte"),
}


def differs(editor, path, want):
    """None once the file holds `want`, or how it differs when the editor has nothing left to do."""
    def same():
        return path.stat().st_size == len(want) and path.read_bytes() == want
    return None if editor.comes(same) else difference(want, path.read_bytes())


def answer(editor, act, what):
    """Seconds from an input to the first change of the window, which has to come."""
    editor.idle()
    editor.clear_damage()
    begun = time.monotonic()
    act()
    need(editor.comes(lambda: editor.wait_damage(0) is not None), f"{what}: nothing changed on the screen")
    return time.monotonic() - begun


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
        note.append(f"{name} {answer(editor, act, name) * 1000:.0f} ms")
    want = b"x" + data + b"y"
    begun = time.monotonic()
    editor.key("ctrl+s")
    wrong = differs(editor, path, want)
    note.append(f"saved in {time.monotonic() - begun:.1f} s, {editor.usage()[1] >> 20} MiB resident")
    editor.key("ctrl+a")
    editor.type("z")
    editor.key("ctrl+z")
    editor.key("ctrl+z", 2)
    editor.key("ctrl+s")
    after = differs(editor, path, data)
    return wrong or after and "after undoing everything: " + after, note


def big_line(editor):
    data = b"head\n" + b"abcdefghi " * 1_000_000 + b"\ntail\n"
    path, took = opened(editor, "line.c", data)
    note = [f"{len(data) >> 20} MiB in one line opened in {took:.2f} s"]
    for name, act in (("down", lambda: editor.key("Down")), ("end", lambda: editor.key("End")),
                      ("type", lambda: editor.type("X")), ("home", lambda: editor.key("Home")),
                      ("type", lambda: editor.type("Y"))):
        note.append(f"{name} {answer(editor, act, name) * 1000:.0f} ms")
    editor.key("ctrl+s")
    wrong = differs(editor, path, b"head\nY" + data[5:-6] + b"X\ntail\n")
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
    editor.idle()
    note = [f"4000 keys sent in {sent:.1f} s, shown after {time.monotonic() - begun:.1f} s"]
    editor.key("ctrl+s")
    return differs(editor, path, want.encode()), note


def undo_run(editor):
    """1,500 separate edits, all undone, all redone, and undone again half way."""
    path, _ = opened(editor, "undo.txt", b"base\n")
    texts = [b"base\n"]
    for i in range(1500):
        editor.key("Return") if i % 2 else editor.key("Tab")
    # Tab puts four spaces in front of "base", Return leaves them behind and copies them.
    full = b"".join(b" " * n + b"\n" for n in range(4, 3001, 4)) + b" " * 3000 + b"base\n"
    editor.key("ctrl+s")
    wrong = differs(editor, path, full)
    if wrong:
        return f"after 1500 keys: {wrong}", []
    begun = time.monotonic()
    for want, act in ((texts[0], "ctrl+z"), (full, "ctrl+y"), (texts[0], "ctrl+z")):
        editor.key(act, 1600)
        editor.key("ctrl+s")
        wrong = differs(editor, path, want)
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
    editor.key("ctrl+s")
    return differs(editor, path, want.encode()), []


def held_key(editor):
    """A key held for 2 s: 1.3 s of repeats at 40 Hz, then nothing."""
    path, _ = opened(editor, "held.txt", b"")
    begun = time.monotonic()
    editor.hold("a", True)
    time.sleep(2)
    editor.hold("a", False)
    editor.server.x.sync()
    held = time.monotonic() - begun
    editor.idle()
    editor.key("ctrl+s")
    editor.idle()
    n = len(path.read_bytes())
    time.sleep(1)
    editor.key("ctrl+s")
    editor.idle()
    later = len(path.read_bytes())
    # A crowded server repeats less often, and one more second of holding brings 50 at most (E).
    right = later == n and 10 <= n <= 2 + 50 * held and path.read_bytes() == b"a" * n
    return None if right else f"{n} letters in {held:.1f} s, {later} after another second", [f"{n} letters"]


def save_typing(editor):
    """Types into 20 MB while saves run; the last save must hold everything."""
    data = b"0123456789abcde\n" * (20_000_000 // 16)
    path, _ = opened(editor, "busy.log", data)
    want = ""
    for i in range(10):         # each writes the 20 MB again, and a landing has a cap on that
        editor.key("ctrl+s")
        for _ in range(5):
            editor.type(f"w{i} ")
            want += f"w{i} "
            time.sleep(.02)
        kept = path.read_bytes()
        if not kept.endswith(data[-1000:]) or len(kept) < len(data):
            return "a save in place left a short or wrong file while it ran: " + difference(data, kept), []
    editor.idle()
    editor.key("ctrl+s")
    return differs(editor, path, want.encode() + data), []


def quit_saving(editor):
    """Ctrl+S and Ctrl+Q at once: it ends by itself, and the file holds the text."""
    data = b"0123456789abcde\n" * (20_000_000 // 16)
    path, _ = opened(editor, "quit.log", data)
    editor.type("last words")
    editor.key("ctrl+s")
    editor.key("ctrl+q")
    code = editor.ends()
    need(code is not None, "it did not end")
    return differs(editor, path, b"last words" + data) or (f"status {code}" if code else None), []


def early_resize(editor):
    """Resized as the window appears, 20 times."""
    editor._painted = lambda: True
    ended = []
    for _ in range(20):
        path = editor.work / "early.c"
        path.write_bytes(b"abc\n")
        editor.start(path)
        editor.idle()
        if editor.process.poll() is not None:
            ended.append(editor.process.returncode)
        else:
            editor.key("ctrl+q")
            need(editor.ends() == 0, f"Ctrl+Q: status {editor.process.poll()}")
    said = {p.read_text()[-80:] for p in editor.logs.glob("stderr-*")} - {""}
    return f"{len(ended)} of 20 starts ended by themselves, {said}" if ended else None, []


def small_window(editor):
    """An arrow and a letter while the window is too low for three rows, then a large window."""
    path, _ = opened(editor, "small.c", b"abc\n")
    editor.type("Q")
    editor.idle()
    editor.resize(400, 50)
    editor.idle()
    editor.key("End")
    editor.type("R")
    editor.idle()
    editor.resize(1200, 800)
    editor.idle()
    editor.key("ctrl+s")
    return differs(editor, path, b"QabcR\n"), []


def held_arrow(editor):
    """Arrow keys that come faster than pictures: the caret must not lag behind by a picture a key.

    A held Down ran on for 0.4 s to 9 s after its release (M, load 9 and 33). So many seconds say as
    much about the machine as about the editor. The number of pictures does not."""
    editor.size = (1900, 1180)
    path, _ = opened(editor, "arrow.c", b"int number;\n" * 3000)
    editor.idle()
    editor.clear_damage()
    keys, pictures, begun = 300, 0, time.monotonic()
    editor.key("Down", keys)

    def count():
        nonlocal pictures
        while editor.wait_damage(0) is not None:
            pictures += 1
        return False

    editor.comes(count)
    note = [f"{pictures} pictures for {keys} keys in {time.monotonic() - begun:.1f} s"]
    editor.type("Q")
    editor.key("ctrl+s")
    wrong = differs(editor, path, b"int number;\n" * keys + b"Q" + b"int number;\n" * (3000 - keys))
    need(not wrong, f"the caret is not {keys} rows down: {wrong}")
    return f"{pictures} pictures for {keys} keys: one picture a key" if pictures > keys / 2 else None, note


def fast_saves(editor):
    """After a save the unsaved dot goes, also when the save is over in a moment (a file on tmpfs)."""
    path, _ = opened(editor, "fast.c", b"int a;\n")
    stuck = 0

    def dot():
        return (editor.picture((266, 2, 18, 14)).astype(int).sum(axis=2) < 400).sum() > 2

    editor.idle()
    need(not dot(), "a dot before anything was typed")
    for n in range(1, 41):
        editor.type("x")
        need(editor.comes(dot), "no dot after a letter: this scenario looks at the wrong place")
        editor.key("ctrl+s")
        stuck += not editor.comes(lambda: not dot())
        wrong = differs(editor, path, b"x" * n + b"int a;\n")
        need(not wrong, f"save {n}: {wrong}")
    return f"{stuck} of 40 saves still show as unsaved" if stuck else None, []


def hidden_indent(editor):
    """End and Home on a long line, then a click on a short one: the rows must look as before."""
    editor.size = (900, 400)
    opened(editor, "wide.c", b"int main(void)\n{\n    int wide = " + b"value + " * 100 + b"0;\n" + b"    line();\n" * 30)

    def rows():
        editor.idle()
        return editor.picture()[18:360]

    rows()
    editor.click(600, 18 * 8 + 9)
    before = rows()
    editor.click(600, 18 * 3 + 9)
    rows()
    editor.key("End")
    need((rows() != before).any(axis=2).any(axis=1).sum() > 100, "End on the long line did not scroll sideways")
    editor.key("Home")
    rows()
    editor.click(600, 18 * 8 + 9)
    changed = (rows() != before).any(axis=2).any(axis=1).sum()
    return f"{changed} of 342 pixel rows differ: the view is still scrolled sideways" if changed else None, []


def quick_click(editor):
    """A click right after a letter must move the caret. Both reach the editor together: a click on a
    text that is already painted is no question."""
    editor.size = (900, 400)
    path, _ = opened(editor, "click.c", b"line\n" * 40)
    editor.idle()
    box = editor.window.get_geometry()
    missed = 0
    for i in range(20):
        row = 3 + i % 12
        with editor.at_once():
            editor.type("abcd")
            editor.click(700, 18 * row + 9, box=box)
        editor.idle()
        editor.type("Q")
        editor.key("ctrl+s")
        need(editor.comes(lambda: b"Q" in path.read_bytes()), "Ctrl+S did not save")
        data = path.read_bytes()
        missed += data[:data.find(b"Q")].count(b"\n") + 1 != row
        editor.key("BackSpace")
        editor.key("ctrl+s")
        need(editor.comes(lambda: b"Q" not in path.read_bytes()), "BackSpace and Ctrl+S did not save")
        editor.click(700, 18 * 14 + 9, box=box)     # no click repeats the last one
        editor.idle()
    return f"{missed} of 20 clicks did nothing" if missed else None, []


def write_protected(editor):
    """Ctrl+S on a file without write permission must not replace it without a word."""
    path = editor.work / "locked.c"
    path.write_bytes(b"text\n")
    path.chmod(0o444)
    editor.start(path)
    editor.type("N")
    editor.idle()
    editor.clear_damage()
    editor.key("ctrl+s")
    need(editor.comes(lambda: editor.wait_damage(0) is not None), "Ctrl+S changed nothing on the screen")
    editor.idle()
    return "the first Ctrl+S replaced it" if path.read_bytes() != b"text\n" else None, []


def new_name(editor):
    """Started with the name of a file that does not exist: the text can be saved there."""
    path = editor.work / "new.c"
    editor.start(path)
    editor.type("text")
    editor.key("ctrl+s")
    need(editor.comes(path.exists), "Ctrl+S made no file")
    return differs(editor, path, b"text"), []


ALL = [big_file, big_line, key_storm, undo_run, resize_typing, held_key, save_typing, quit_saving, early_resize,
       small_window, held_arrow, fast_saves, hidden_indent, quick_click, write_protected, new_name,
       *questions.ALL, *answers.ALL]
ENDED = {quit_saving, early_resize, *questions.ENDED, *answers.ENDED}     # these end the editor themselves


@contextmanager
def stage(base, play):
    """An Xvfb in a directory of its own, for some with a small disk beside it. All of it goes."""
    try:
        with answers.small_disk(base) if play in answers.SMALL_DISK else nullcontext():
            server = Server(base, offset=ALL.index(play))
            try:
                yield server
            finally:
                server.close()
    finally:
        shutil.rmtree(base, ignore_errors=True)


def one(job):
    """(name, kind, what is wrong, notes, seconds). The kind is "ok", "fault" for what the scenario
    itself found, or "error" for everything else that ended it."""
    name, exe, sanitized, out = job
    die_with_parent()
    signal.signal(signal.SIGTERM, lambda *_: sys.exit(3))
    play = next(f for f in ALL if f.__name__ == name)
    base = SCRATCH / f"edge-{name}-{os.getpid()}"
    with stage(base, play) as server:
        target = target_for("v2", exe)
        if play in answers.ALL:             # they read the status row
            calibrate(server, target, sanitized=sanitized, base=base)
        editor = Editor(server, target, base / answers.SMALL_DISK.get(play, ""), sanitized=sanitized)
        try:
            kind, wrong, note, took = played(play, editor)
            if editor.alive():
                try:
                    editor.screenshot(out / f"{name}.png")
                except (xerror.BadDrawable, xerror.BadWindow, xerror.BadMatch) as error:    # the window is gone
                    note = [*note, f"no picture: {type(error).__name__}"]
            if kind != "ok":
                for log in editor.logs.iterdir():
                    shutil.copyfile(log, out / f"{name}-{log.name}")
            return name, kind, wrong, note, took
        finally:
            editor.close()


def played(play, editor):
    begun, note = time.monotonic(), []
    try:
        wrong, note = play(editor)
        kind = "fault" if wrong else "ok"
    except Wrong as error:
        kind, wrong = "fault", str(error)
    except Exception as error:
        kind, wrong = "error", f"{type(error).__name__}: {error}"
    if kind == "ok" and play not in ENDED and not editor.alive():
        kind, wrong = "error", f"the editor ended, status {editor.process.returncode}"
    reports = editor.reports()
    if reports:
        kind, wrong = "error", f"{wrong}; {reports[0][:3000]}"
    return kind, wrong or "", note, time.monotonic() - begun


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("names", nargs="*", default=[])
    parser.add_argument("--exe", required=True, type=lambda s: Path(s).resolve())
    parser.add_argument("--sanitized", action="store_true")
    parser.add_argument("--jobs", type=int, default=3)
    parser.add_argument("--out", type=Path, default=Path("build/drive/edge"))
    parser.add_argument("--json", type=Path, help="write [[name, kind, what is wrong], ...] here (lane.py)")
    args = parser.parse_intermixed_args()
    names = [f.__name__ for f in ALL]
    if unknown := set(args.names) - set(names):
        parser.error(f"no such scenario: {', '.join(sorted(unknown))}")
    args.out.mkdir(parents=True, exist_ok=True)
    jobs = [(n, args.exe, args.sanitized, args.out) for n in args.names or names]
    results = []
    alone = len(jobs) == 1      # in this process: a pool's threads would forbid the user namespace of small_disk
    with nullcontext() if alone else multiprocessing.get_context("spawn").Pool(args.jobs, maxtasksperchild=1) as pool:
        for name, kind, wrong, note, took in map(one, jobs) if alone else pool.imap_unordered(one, jobs):
            results.append((name, kind, wrong))
            known = f" (known: {EXPECTED[name][0]})" if name in EXPECTED else ""
            print(f"{'ok  ' if kind == 'ok' else 'FAIL'} {name} ({took:.0f} s){known}: {'; '.join(note)} {wrong}",
                  flush=True)
    if args.json:
        args.json.write_text(json.dumps(results))
    return int(any(kind != "ok" for _, kind, _ in results))


if __name__ == "__main__":
    sys.exit(reported(main))
