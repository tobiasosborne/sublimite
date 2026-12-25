"""Shows that the checks catch faults, and only faults: each planted one must be reported as its
kind, the same session without it must pass, and so must an editor that hardly gets a CPU.

    python3 -B tests/drive/selftest.py [--exe build/sublimite-v2]

The faults are made from outside a working editor: a key that is not sent, a byte changed in the
saved file, SIGSTOP, SIGSEGV, a small window over the text. A real AddressSanitizer and a real
UBSan report come from tests/drive/broken.c, a window that misbehaves at its first key.
"""

import argparse
from contextlib import contextmanager
import multiprocessing
import os
from pathlib import Path
import signal
import socket
import subprocess
import sys

import answers
import attack
from attack import GROWTH, calibrate, play, shrink
from drive import SCRATCH, DriveError, Editor, Server, X, die_with_parent, reported, target_for
import edge
from gen import make

STEPS = [["type", "one two"], ["key", "Return", 1], ["check"], ["key", "Left", 3],
         ["type", "three four"], ["check"], ["idle"], ["check"]]
CASE = {"seed": 1, "mode": "normal", "file": "source", "size": [1200, 800], "steps": STEPS}
SPIN = "while True: pass"
GROW = f"import time\nkeep = bytearray({GROWTH + (100 << 20)})\nkeep[::4096] = b'x' * len(keep[::4096])\ntime.sleep(600)"


def stand_in(code):
    return subprocess.Popen([sys.executable, "-c", code], preexec_fn=die_with_parent)


def broken(server, source, build):
    """The real sanitizer path: compile the misbehaving window and press one key in it."""
    build.mkdir(parents=True, exist_ok=True)
    for flag, want, mark in (("OVERFLOW", 99, "heap-buffer-overflow"), ("UNDEFINED", 99, "signed integer overflow"),
                             ("LINGER=1", 0, ""), ("LINGER=600", "never", "")):
        exe = build / f"broken-{flag.lower()}"
        subprocess.run(["clang-18", "-g", "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                        f"-D{flag}", "-o", exe, source, "-lxcb"], check=True)
        editor = Editor(server, target_for("v2", exe), SCRATCH, sanitized=True)
        try:
            path = editor.work / "x"
            path.write_bytes(b"")
            editor.start(path, paints=False)
            editor.key("a")
            try:
                editor.comes(lambda: not editor.alive(), limit=15)
                code = editor.process.poll()
            except TimeoutError:
                code = "never"
            reports = editor.reports()
            yield f"sanitizer/{flag.lower()}", code == want and (any(mark in r for r in reports) if mark else not reports), \
                f"exit {code}, {len(reports)} report(s)"
        finally:
            editor.forget()


PLANTS = (
    ("dropped key", "wrong-text", {"kind": "drop", "at": 0}),
    ("dropped arrow", "wrong-text", {"kind": "drop", "at": 3}),
    ("wrong byte saved", "wrong-text", {"kind": "byte", "at": 5}),
    ("half a file saved", "wrong-text", {"kind": "tear", "at": 5}),
    ("hang", "hang", {"kind": "hang", "at": 4}),
    ("crash", "crash", {"kind": "crash", "at": 4}),
    ("sanitizer log", "sanitizer", {"kind": "report", "at": 4}),
    ("caret hidden", "caret-missing", {"kind": "hide-caret", "at": 7}),
    ("letters not drawn", "wrong-pixels", {"kind": "stale", "at": 7}),
    ("busy loop", "idle-cpu", {"kind": "measure", "at": 6, "code": SPIN}),
    ("memory growth", "memory", {"kind": "measure", "at": 7, "code": GROW}))


def simple(server, target):
    control, stats = play(CASE, server, target)
    yield "control", control is None and stats["read"] > 0, \
        f"{control or 'passes'}, {stats['read']} of {stats['looks']} pictures read, idle CPU {stats.get('idle', 1):.1%}"
    yield from plants(server, target, PLANTS[:6])


def plants(server, target, which=PLANTS[6:]):
    for name, want, plant in which:
        child = stand_in(plant["code"]) if "code" in plant else None
        try:
            failure, _ = play(CASE, server, target, plant={**plant, "pid": child and child.pid})
        finally:
            if child:
                child.kill()
                child.wait()
        yield name, failure is not None and failure.kind == want, failure or "not noticed"


def asking(server, target):
    """The model of the question that stands: with a key that never arrives it must contradict the editor."""
    asked = [["type", "one"], ["other", "replace"], ["ask", "save"]]
    for name, want, steps in (("a lost Escape", "overwrote", [["key", "Escape", 1], ["answer"], ["check"]]),
                              ("a lost answer", "no-answer", [["answer"], ["check"]])):
        case = {**CASE, "mode": "ask", "steps": asked + steps}
        clean, (failure, _) = play(case, server, target)[0], play(case, server, target, plant={"kind": "drop", "at": 3})
        yield name, clean is None and failure is not None and failure.kind == want, clean or failure or "not noticed"
    try:
        answers.fill(SCRATCH / f"filler{os.getpid()}")
        yield "a full disk for all", False, "it filled the machine's own"
    except DriveError as error:
        yield "a full disk for all", True, error
    finally:
        (SCRATCH / f"filler{os.getpid()}").unlink()


def cutting(server, target):
    """An editor that loses Delete after Return: found in a random session, replayed, cut down."""
    plant = {"kind": "swallow", "at": -1}

    def fails(case):
        failure = play(case, server, target, plant=plant)[0]
        return failure is not None and failure.kind == "wrong-text"

    for seed in range(1000, 1100):
        case = make(seed, files=["source"], mode="normal")
        steps = case["steps"][:60]
        for i in range(0, len(steps), 9):       # random sessions rarely hold the pair
            steps[i:i] = [["key", "Return", 1], ["key", "Delete", 1]]
        case = {**case, "steps": steps}
        if fails(case):
            break
    small, runs = shrink(case, fails, seconds=40)
    clean = play(small, server, target)[0]
    yield "replay and shrink", len(small["steps"]) <= 3 and clean is None, \
        f"{len(steps)} steps to {small['steps']} in {runs} runs; without the fault: {clean or 'passes'}"
    yield from broken(server, Path(__file__).with_name("broken.c"), Path("build/drive"))


@contextmanager
def crowded():
    """A CPU that a spinning process keeps busy. An editor on it at the idle priority gets a share
    of 3 in 1027 (P: the kernel's weights for SCHED_IDLE and nice 0)."""
    cpu = max(os.sched_getaffinity(0))
    child = stand_in(f"import os; os.sched_setaffinity(0, [{cpu}])\n{SPIN}")
    try:
        yield cpu
    finally:
        child.kill()
        child.wait()


def scenario(server, target, name, prepare):
    editor = Editor(server, target, SCRATCH)
    try:
        prepare(editor)
        return edge.played(next(f for f in edge.ALL if f.__name__ == name), editor)
    finally:
        editor.forget()


def slow(server, target):
    """An editor that is right but slow must pass."""
    with crowded() as cpu:
        failure, stats = play(CASE, server, target, plant={"kind": "starve", "at": -1, "cpu": cpu})
        yield "starved session", failure is None, failure or f"passes in {stats['seconds']:.0f} s"
        for name in ("undo_run", "crossed"):
            kind, wrong, _, took = scenario(server, target, name, lambda e: setattr(e, "starved", cpu))
            yield f"starved {name}", kind == "ok", wrong or f"passes in {took:.0f} s"


def deaf(server, target):
    """An editor that never gets a key must fail the scenario about it, and not as its known fault."""
    def without(key):
        def prepare(editor):
            code, fake = server.key_for(key)[0], editor._fake
            editor._fake = lambda kind, detail, **at: None if detail == code and kind in (
                X.KeyPress, X.KeyRelease) else fake(kind, detail, **at)
        return prepare

    for name, key in (("held_arrow", "Down"), ("hidden_indent", "End"), ("big_file", "Next"),
                      ("fast_saves", "x"), ("write_protected", "s"), ("news", "Return"), ("links", "s"),
                      ("mapping_cut", "s"), ("right_behind", "Return"), ("unseen_question", "Return")):
        kind, wrong, _, _ = scenario(server, target, name, without(key))
        known = name in edge.EXPECTED and edge.EXPECTED[name][1] in wrong
        yield f"{name} without {key}", kind != "ok" and not known, wrong or "passes"


def guards(server, target):
    """The driver refuses the person's session, and fails without a private display of its own."""
    def begin(code="import drive", **env):
        ran = subprocess.run([sys.executable, "-B", "-c", code], cwd=Path(__file__).parent,
                             env={**os.environ, **env}, capture_output=True, text=True)
        return ran.returncode, (ran.stderr.strip().splitlines() or ["it went on"])[-1]

    for name in ("DISPLAY", "WAYLAND_DISPLAY"):
        for value in (":0", ""):
            code, said = begin(**{name: value})
            yield f"{name}={value}", code != 0 and "refused" in said, said
    code, said = begin(DRIVE_DISPLAYS=":0-:5")
    yield "displays from :0", code != 0 and "refused" in said, said
    with socket.socket(socket.AF_UNIX) as taken:        # what a running server holds
        taken.bind("\0/tmp/.X11-unix/X399")
        code, said = begin("import drive; drive.Server(drive.SCRATCH / 'none')", DRIVE_DISPLAYS=":399-:399")
    yield "no free display", code != 0 and "no free display" in said, said
    ran = subprocess.run([sys.executable, "-B", Path(__file__).with_name("lane.py"), "--exe", "/bin/false", "--out",
                          "build/drive/selftest-lane"], capture_output=True, text=True)
    reds = ran.stdout.count("check-drive: FAIL")
    yield "the lane without an editor", ran.returncode == 1 and reds >= len(edge.ALL), f"{ran.returncode}, {reds} red"
    code = "import drive, sys; s = drive.Server(drive.SCRATCH / f'both-{drive.os.getpid()}'); " \
           "print(s.number, flush=True); sys.stdin.read(); s.close()"
    both = [subprocess.Popen([sys.executable, "-B", "-c", code], cwd=Path(__file__).parent, text=True,
                             stdin=subprocess.PIPE, stdout=subprocess.PIPE) for _ in range(6)]
    numbers = [child.stdout.readline().strip() for child in both]
    ended = [child.communicate("") and child.returncode for child in both]
    yield "six servers at once", len(set(numbers)) == 6 and "" not in numbers and not any(ended), \
        f"{numbers}, status {ended}"
    editor, number = Editor(server, target, SCRATCH), server.number
    try:
        server.number = 0
        editor.start(editor.work / "x")
        yield "another display", False, "it started"
    except DriveError as error:
        yield "another display", True, error
    finally:
        server.number = number
        editor.forget()


PARTS = {"simple": simple, "plants": plants, "cutting": cutting, "guards": guards, "slow": slow, "deaf": deaf,
         "asking": asking}
COUNT = len(PLANTS) + 31    # a part that ends early must not look like success


def part(job):
    name, role, exe = job
    die_with_parent()
    signal.signal(signal.SIGTERM, lambda *_: sys.exit(3))   # and clean up
    attack.SPIN_S = 3.0     # enough for this small file
    target = target_for(role, exe)
    server = Server(SCRATCH / f"self{os.getpid()}", offset=os.getpid() % 60)
    out = []
    try:
        calibrate(server, target)
        for name, good, note in PARTS[name](server, target):
            out.append(good)
            print(f"{'ok  ' if good else 'FAIL'} {name}: {str(note).splitlines()[0]}"[:160], flush=True)
    finally:
        server.close()
    return out


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--exe", default="build/sublimite-v2")
    parser.add_argument("--role", default="v2", choices=["v1", "v2"])
    args = parser.parse_args()
    names = [n for n in PARTS if args.role == "v2" or n not in ("slow", "deaf", "asking")]    # v1 is never still
    with multiprocessing.get_context("spawn").Pool(4) as pool:
        results = sum(pool.map(part, [(n, args.role, args.exe) for n in names], chunksize=1), [])
    count = COUNT if args.role == "v2" else COUNT - 16
    print(f"{sum(results)} of {count} as expected")
    return int(not all(results) or len(results) != count)


if __name__ == "__main__":
    sys.exit(reported(main))
