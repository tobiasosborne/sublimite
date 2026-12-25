"""The part of the GUI attack that every landing makes: `make check-drive`.

    env -u DISPLAY -u WAYLAND_DISPLAY python3 -B tests/drive/lane.py --exe build/sublimite-v2

Plays every scenario of edge.py and questions.py and the random sessions SEEDS, several at a time,
each in a process of its own. The known faults in edge.EXPECTED have to fail, and in their own way:
one that passes makes the lane red, since its line, and its bead, are then out of date. A scenario or
session without a result is an error, and so are a process left behind and too many bytes written.
Exit status: 0, 1 for a verdict, 2 if the machine lacks something.
"""

import argparse
import ast
import ctypes
import importlib
import json
import os
from pathlib import Path
import shutil
import signal
import subprocess
import sys
import time

HERE = Path(__file__).resolve().parent
NEEDS = {"Xlib": "python3-xlib", "numpy": "numpy", "PIL": "PIL"}
# Chosen from 80:200 for the most different steps, files and changes by another program in the least
# time: 64 s together (M, load 6). Every kind of file but many-lines.
SEEDS = [115, 96, 85, 89, 177, 134, 175, 114, 110, 105, 118, 117, 183, 152, 165, 98, 196, 151, 181, 185]
RANDOM_JOBS = 2
FIRST = ["again_changed", "start_resize", "tiny_saving", "double_save", "withdrawn"]     # the longest, 54 to 21 s (M)
CAP = 1 << 30           # (G) the coordinator's cap on bytes written in one landing run
JOB_S = 600             # (E) ten times the longest job
STOP_S = 20             # (E) to clean up after SIGTERM
READ = 1 / 5            # (E) of the pictures judged, the share whose rows were read; 38 % (M, 200 sessions).
                        # Far fewer mean that the pixel check no longer finds the text.


class Job:
    def __init__(self, name, wants, argv):
        self.name, self.wants, self.argv = name, wants, argv
        self.process = self.begun = None


class Runner:
    """Runs jobs side by side, counts what they write and stops all that they leave."""

    def __init__(self, *, parallel, cap=CAP, limit=JOB_S, patience=STOP_S, served=None):
        self.parallel, self.cap, self.limit, self.served = parallel, cap, limit, served
        self.patience = patience
        self.running, self.problems = [], []
        self.base = written()
        self.bytes = 0
        ctypes.CDLL(None).prctl(36, 1, 0, 0, 0)     # PR_SET_CHILD_SUBREAPER: orphans come to us

    def run(self, jobs, ended):
        """Calls ended(job, exit status) for each job that ends by itself."""
        waiting = list(jobs)
        try:
            while waiting or self.running:
                while waiting and len(self.running) < self.parallel:
                    job = waiting.pop(0)
                    job.begun = time.monotonic()
                    job.process = subprocess.Popen(job.argv, stdin=subprocess.DEVNULL, start_new_session=True)
                    self.running.append(job)
                time.sleep(.05)
                self.count()
                if self.bytes > self.cap:
                    self.problems.append(f"stopped: {self.bytes >> 20} MiB were written, the cap is {self.cap >> 20} MiB; "
                                         f"at work were {', '.join(j.name for j in self.running)}")
                    return
                for job in list(self.running):
                    if job.process.poll() is not None:
                        self.running.remove(job)
                        ended(job, job.process.returncode)
                        self.sweep(job)
                    elif time.monotonic() - job.begun > self.limit:
                        self.running.remove(job)
                        self.problems.append(f"{job.name}: stopped after {self.limit} s")
                        self.stop(job)
        finally:
            for job in self.running:
                self.stop(job)
            self.count()

    def stop(self, job):
        """SIGTERM, so that it can clean up, then SIGKILL, for the job and all it started."""
        for sig in (signal.SIGTERM, signal.SIGKILL):
            if job.process.poll() is None:
                job.process.send_signal(sig)
            try:
                job.process.wait(self.patience)
                break
            except subprocess.TimeoutExpired:
                pass
        self.sweep(job)

    def sweep(self, job):
        """Nothing of a job that has ended may still run. An orphan is our child and in the job's session."""
        end = time.monotonic() + 1      # (E) an Xvfb or an editor that is on its way out
        while left := self.left(job):
            if time.monotonic() > end:
                self.problems.append(f"{job.name} left behind: {', '.join(name for _, name in left)}")
                for pid, _ in left:
                    os.kill(pid, signal.SIGKILL)
                    try:
                        os.waitpid(pid, 0)
                    except ChildProcessError:   # its own parent reaps it
                        pass
                return
            time.sleep(.02)

    def left(self, job):
        found = []
        for pid in descendants(os.getpid()):
            try:
                if os.getsid(pid) != job.process.pid or os.waitpid(pid, os.WNOHANG)[0]:
                    continue
            except ProcessLookupError:
                continue
            except ChildProcessError:
                pass
            found.append((pid, command(pid)))
        return found

    def count(self):
        """What the jobs gave to write(2) and its kin, on any file system, without what Xvfb sent us: the
        kernel adds a child's sum to its parent when it is reaped, and an Xvfb notes its own at its end."""
        total = written() - self.base
        for pid in descendants(os.getpid()):
            if command(pid) != "Xvfb":
                try:
                    total += written(pid)
                except OSError:         # it has just ended
                    pass
        if self.served and self.served.exists():
            total -= sum(map(int, self.served.read_text().split()))
        self.bytes = max(self.bytes, total)


def written(pid="self"):
    for line in Path(f"/proc/{pid}/io").read_text().splitlines():
        if line.startswith("wchar: "):
            return int(line[7:])
    raise OSError(f"no count of the bytes process {pid} wrote")


def descendants(pid):
    out = []
    for listing in Path(f"/proc/{pid}/task").glob("*/children"):
        try:
            children = [int(child) for child in listing.read_text().split()]
        except OSError:
            continue
        for child in children:
            out += [child, *descendants(child)]
    return out


def command(pid):
    try:
        return Path(f"/proc/{pid}/comm").read_text().strip()
    except OSError:
        return "?"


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
    for i in range(RANDOM_JOBS):
        seeds = SEEDS[i::RANDOM_JOBS]
        jobs.insert(2, Job(f"random-{i}", seeds, [
            *tool, str(HERE / "attack.py"), "run", "--exe", exe, "--seeds", ",".join(map(str, seeds)), "--jobs", "1",
            "--shrink", "0", "--seconds", str(JOB_S), "--out", str(out), "--json", str(out / f"random-{i}.json")]))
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
    os.environ.update(DRIVE_DISPLAYS=args.displays, DRIVE_SCRATCH=str(scratch))
    signal.signal(signal.SIGTERM, lambda *_: sys.exit(3))
    import drive        # refuses a person's DISPLAY and a range that is not private
    import edge
    import questions
    scenarios = [f.__name__ for f in edge.ALL]
    results, stats, wrong = {}, [], [f"{name}: a scenario that no list names" for f in (edge, questions)
                                     for name in unlisted(Path(f.__file__), scenarios)]
    out = args.out.resolve()
    shutil.rmtree(out, ignore_errors=True)      # an old result must not stand for a new one
    out.mkdir(parents=True)
    tidy(root)
    scratch.mkdir(mode=0o700, parents=True)
    begun, load = time.monotonic(), os.getloadavg()[0]
    runner = Runner(parallel=args.jobs, served=scratch / drive.SERVED)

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
    faults, known = verdict(results, scenarios, SEEDS, edge.EXPECTED)
    wrong += runner.problems + faults + legible(stats)
    print(f"check-drive: {len(scenarios)} scenarios and {len(SEEDS)} random sessions in {time.monotonic() - begun:.0f} s "
          f"at load {load:.1f} to {os.getloadavg()[0]:.1f}, {runner.bytes >> 20} of {CAP >> 20} MiB written; "
          f"known faults: {', '.join(known) or 'none'}")
    for line in wrong:
        print(f"check-drive: FAIL {line[:1500]}")
    if wrong:
        print(f"check-drive: evidence is in {args.out}; tests/drive/README.md says how to replay it")
    return int(bool(wrong))


if __name__ == "__main__":
    sys.exit(main())
