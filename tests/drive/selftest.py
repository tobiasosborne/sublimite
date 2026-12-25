"""Shows that the attack's checks catch faults: each planted one must be reported as its kind,
and the same session without it must pass.

    python3 -B tests/drive/selftest.py --role v1 --exe /absolute/oracle/build/sublimite

The faults are made from outside a working editor: a key that is not sent, a byte changed in the
saved file, SIGSTOP, SIGSEGV, a small window over the text. A real AddressSanitizer and a real
UBSan report come from tests/drive/broken.c, a window that misbehaves at its first key.
"""

import argparse
import multiprocessing
import os
from pathlib import Path
import subprocess
import sys

import attack
from attack import GROWTH, SCRATCH, calibrate, play, shrink
from drive import DriveError, Editor, Server, die_with_parent, target_for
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
    for flag, mark in (("OVERFLOW", "heap-buffer-overflow"), ("UNDEFINED", "signed integer overflow")):
        exe = build / f"broken-{flag.lower()}"
        subprocess.run(["clang-18", "-g", "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                        f"-D{flag}", "-o", exe, source, "-lxcb"], check=True)
        editor = Editor(server, target_for("v2", exe), SCRATCH, sanitized=True)
        try:
            path = editor.work / "x"
            path.write_bytes(b"")
            editor.start(path, paints=False)
            editor.key("a")
            code = editor.process.wait(timeout=20)
            reports = editor.reports()
            yield f"sanitizer/{flag.lower()}", code == 99 and any(mark in r for r in reports), \
                f"exit {code}, {len(reports)} report(s)"
        finally:
            editor.close()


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


def guards(server, target):
    """The driver refuses the person's session: a set display, and a display not its own."""
    ran = subprocess.run([sys.executable, "-B", "-c", "import drive"], cwd=Path(__file__).parent,
                         env={**os.environ, "DISPLAY": ":0"}, capture_output=True, text=True)
    yield "DISPLAY is set", ran.returncode != 0 and "refused" in ran.stderr, ran.stderr or "it went on"
    editor, number = Editor(server, target, SCRATCH), server.number
    try:
        server.number = 0
        editor.start(editor.work / "x")
        yield "another display", False, "it started"
    except DriveError as error:
        yield "another display", True, error
    finally:
        server.number = number
        editor.close()


def part(job):
    name, role, exe = job
    die_with_parent()
    attack.SPIN_S = 3.0     # enough for this small file
    target = target_for(role, exe)
    server = Server(SCRATCH / f"self{os.getpid()}", offset=os.getpid() % 60)
    out = []
    try:
        calibrate(server, target)
        parts = {"simple": simple, "plants": plants, "cutting": cutting, "guards": guards}
        for name, good, note in parts[name](server, target):
            out.append(good)
            print(f"{'ok  ' if good else 'FAIL'} {name}: {str(note).splitlines()[0]}"[:240], flush=True)
    finally:
        server.close()
    return out


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--exe", required=True)
    parser.add_argument("--role", default="v2", choices=["v1", "v2"])
    args = parser.parse_args()
    SCRATCH.mkdir(mode=0o700, exist_ok=True)
    with multiprocessing.get_context("spawn").Pool(4) as pool:
        results = sum(pool.map(part, [(n, args.role, args.exe) for n in ("simple", "plants", "cutting", "guards")],
                               chunksize=1), [])
    print(f"{sum(results)} of {len(results)} as expected")
    return int(not all(results) or len(results) != len(PLANTS) + 6)


if __name__ == "__main__":
    sys.exit(main())
