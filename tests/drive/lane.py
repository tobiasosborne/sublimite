"""The part of the GUI attack that every landing makes: `make check-drive`.

    env -u DISPLAY -u WAYLAND_DISPLAY python3 -B tests/drive/lane.py --exe build/sublimite-v2

Plays the scenarios of edge.py, questions.py and answers.py but those in BY_HAND, and the random
sessions SEEDS and ASKS, several at a time, each in a process of its own. The known faults in
edge.EXPECTED have to fail, and in their own way: one that passes makes the lane red, since its line,
and its bead, are then out of date. A scenario or session without a result is an error, and so are a
process left behind and too many bytes written.
Exit status: 0, 1 for a verdict, 2 if the machine lacks something.
"""

import argparse
import ast
import importlib
import json
import os
from pathlib import Path
import shutil
import signal
import sys
import time

from runner import CAP, Job, Runner, descendants  # noqa: F401 (test_lane.py)

HERE = Path(__file__).resolve().parent
NEEDS = {"Xlib": "python3-xlib", "numpy": "numpy", "PIL": "PIL"}
# Chosen from 80:200 for the most different steps, files and changes by another program in the least
# time: 64 s together (M, load 6). Every kind of file but many-lines.
SEEDS = [115, 96, 85, 89, 177, 134, 175, 114, 110, 105, 118, 117, 183, 152, 165, 98, 196, 151, 181, 185]
RANDOM_JOBS = 2
# The same with --mode ask, from 1000:1040: every kind of request and of change by another program, and most of what
# can come between a question and its answer. 34 s together (M, load 10).
ASKS = [1036, 1010, 1009, 1002, 1004]
BY_HAND = {             # scenario: why it is not in the lane
    "right_behind": "v2-34a: a race that fails in most runs, not in all, so EXPECTED cannot hold it. Its repair "
                    "takes this line out",
    "link_race": "two minutes, and it measures the known gap N1 of docs/decisions/L2-1-file.md",
    "mixed_requests": "a minute, for what the ASKS do against a model",
}
# The longest, 60 to 23 s (M, load 12).
FIRST = ["again_changed", "start_resize", "tiny_saving", "news", "withdrawn", "full_disk", "double_save"]
JOB_S = 600             # (E) ten times the longest job
READ = 4 / 5            # (G) of the pictures judged, the share whose rows were read. The sessions are fixed, and so is
                        # the number: 192 of 229 (M, 3 runs at load 3 to 9). The other 37 hold a character of unknown
                        # width before the caret, or a wrapped line. If one of the three processes of sessions learns
                        # no letters, 96, 115 or 173 are left, and all are fewer than four fifths, 184.


# -- judging --------------------------------------------------------------------------------------

def verdict(results, scenarios, seeds, expected):
    """(what is wrong, which known faults showed) from {name or seed: (kind, text)}."""
    wrong, known = [], []
    for name in expected.keys() - set(scenarios):
        wrong.append(f"{name}: expected to fail ({expected[name][0]}), but there is no such scenario")
    for name in results.keys() - set(scenarios) - set(seeds):
        wrong.append(f"{name}: played, but nobody asked for it")
    for name in [*scenarios, *seeds]:
        label = name if isinstance(name, str) else f"seed {name}"
        if name not in results:
            wrong.append(f"{label}: missing from the run")
            continue
        kind, text = results[name]
        bead, words = expected.get(name, (None, None))
        if bead and kind == "ok":
            wrong.append(f"{label}: PASSES, but {bead} says it fails. If {bead} is repaired, take the line "
                         "out of EXPECTED in tests/drive/edge.py")
        elif bead and kind == "fault" and words in text:
            known.append(f"{label} ({bead})")
        elif bead:
            wrong.append(f"{label}: failed, but not as {bead} says ({words!r}): {kind}: {text}")
        elif kind != "ok":
            wrong.append(f"{label}: {kind}: {text}")
    return wrong, known


def chosen(names, by_hand):
    """(the scenarios to play, what is wrong with the list of the others)."""
    return [name for name in names if name not in by_hand], [
        f"{name}: to be played by hand, but there is no such scenario" for name in by_hand.keys() - set(names)]


def unlisted(path, listed):
    """Scenarios of a file that no list names: functions of an editor alone that return a verdict and notes."""
    out = []
    for f in ast.parse(path.read_text()).body:
        if isinstance(f, ast.FunctionDef) and [a.arg for a in f.args.args] == ["editor"] and f.name not in listed and \
                any(isinstance(n, ast.Return) and isinstance(n.value, ast.Tuple) for n in ast.walk(f)):
            out.append(f.name)
    return out


def collect(job, status, path):
    """The results of one job as {name: (kind, text)}, the statistics of its sessions, and what is wrong with them."""
    try:
        rows = json.loads(path.read_text())
    except (OSError, ValueError):
        return {}, [], [f"{job.name}: ended with status {status} and no results"]
    found = {row[0]: ("ok", "") if row[1] in ("ok", None) else (row[1], row[2]) for row in rows}
    wrong = []
    if len(rows) != len(found) or set(found) != set(job.wants):
        wrong.append(f"{job.name}: results for {sorted(map(str, found))} instead of {sorted(map(str, job.wants))}")
    if (status == 0) != all(kind == "ok" for kind, _ in found.values()) or status not in (0, 1, 2):
        wrong.append(f"{job.name}: status {status} contradicts its results")
    return found, [row[3] for row in rows if len(row) > 3], wrong


def legible(stats):
    looks, read = (sum(s.get(k, 0) for s in stats) for k in ("looks", "read"))
    return [] if looks and read >= READ * looks else [
        f"the text was read in {read} of {looks} pictures: the pixel check finds nothing to check"]


# -- the lane -------------------------------------------------------------------------------------

def missing():
    out = []
    for module, package in NEEDS.items():
        try:
            importlib.import_module(module)
        except ImportError as error:
            out.append(f"{package} ({error})")
    return out


def plan(exe, out, scenarios):
    tool = [sys.executable, "-B"]
    jobs = [Job(name, [name], [*tool, str(HERE / "edge.py"), "--exe", exe, "--out", str(out), "--json",
                               str(out / f"{name}.json"), name])
            for name in sorted(scenarios, key=lambda n: FIRST.index(n) if n in FIRST else len(FIRST))]
    sessions = {f"random-{i}": (SEEDS[i::RANDOM_JOBS], []) for i in range(RANDOM_JOBS)}
    sessions["random-ask"] = (ASKS, ["--mode", "ask"])
    for name, (seeds, mode) in sessions.items():
        jobs.insert(2, Job(name, seeds, [
            *tool, str(HERE / "attack.py"), "run", "--exe", exe, "--seeds", ",".join(map(str, seeds)), *mode, "--jobs", "1",
            "--shrink", "0", "--seconds", str(JOB_S), "--out", str(out), "--json", str(out / f"{name}.json")]))
    return jobs


def tidy(root):
    """Removes what a killed lane has left in memory."""
    for old in root.glob("lane-*"):
        if not Path("/proc", old.name[5:]).exists():
            shutil.rmtree(old, ignore_errors=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--exe", required=True)
    parser.add_argument("--displays", default=":360-:379", help="clear of the :300-:359 of runs by hand")
    parser.add_argument("--jobs", type=int, default=4)
    parser.add_argument("--out", type=Path, default=Path("build/drive/lane"))
    args = parser.parse_args()
    if lack := missing():
        print(f"check-drive: cannot run without {', '.join(lack)}", file=sys.stderr)
        return 2
    root = Path("/dev/shm/gui-fuzz")
    scratch = root / f"lane-{os.getpid()}"
    served = scratch / "xvfb-bytes"
    os.environ.update(DRIVE_DISPLAYS=args.displays, DRIVE_SCRATCH=str(scratch), DRIVE_SERVED=str(served))
    signal.signal(signal.SIGTERM, lambda *_: sys.exit(3))
    import answers      # drive.py refuses a person's DISPLAY and a range that is not private
    import edge
    import questions
    names = [f.__name__ for f in edge.ALL]
    scenarios, wrong = chosen(names, BY_HAND)
    results, stats = {}, []
    wrong += [f"{name}: a scenario that no list names" for f in (edge, questions, answers)
              for name in unlisted(Path(f.__file__), names)]
    out = args.out.resolve()
    shutil.rmtree(out, ignore_errors=True)      # an old result must not stand for a new one
    out.mkdir(parents=True)
    tidy(root)
    scratch.mkdir(mode=0o700, parents=True)
    begun, load = time.monotonic(), os.getloadavg()[0]
    runner = Runner(parallel=args.jobs, cap=CAP, limit=JOB_S, served=served)

    def ended(job, status):
        found, more, bad = collect(job, status, out / f"{job.name}.json")
        results.update(found)
        stats.extend(more)
        wrong.extend(bad)

    try:
        runner.run(plan(str(Path(args.exe).resolve()), out, scenarios), ended)
    finally:
        shutil.rmtree(scratch, ignore_errors=True)
        if root.exists() and not any(root.iterdir()):
            root.rmdir()
    faults, known = verdict(results, scenarios, SEEDS + ASKS, edge.EXPECTED)
    wrong += runner.problems + faults + legible(stats)
    print(f"check-drive: {len(scenarios)} scenarios and {len(SEEDS + ASKS)} random sessions "
          f"in {time.monotonic() - begun:.0f} s at load {load:.1f} to {os.getloadavg()[0]:.1f}, {runner.bytes >> 20} of {CAP >> 20} MiB written; "
          f"known faults: {', '.join(known) or 'none'}; not played: {', '.join(BY_HAND)}")
    for line in wrong:
        print(f"check-drive: FAIL {line[:1500]}")
    if wrong:
        print(f"check-drive: evidence is in {args.out}; tests/drive/README.md says how to replay it")
    return int(bool(wrong))


if __name__ == "__main__":
    sys.exit(main())
