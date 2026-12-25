"""Runs programs, counts the bytes that they and all they start write, stops them at a cap, and leaves
no process behind. The landing run (lane.py) plays its jobs with it, and drive.reported puts every
other tool here under it, so that no wrong path can fill a file system that others use."""

import ctypes
import os
from pathlib import Path
import signal
import subprocess
import time

CAP = 1 << 30           # (G) the coordinator's cap on the bytes written in one run
STOP_S = 20             # (E) to clean up after SIGTERM


class Job:
    def __init__(self, name, wants, argv):
        self.name, self.wants, self.argv = name, wants, argv
        self.process = self.begun = None


class Runner:
    """Runs jobs side by side, counts what they write and stops all that they leave."""

    def __init__(self, *, parallel, cap=CAP, limit=float("inf"), patience=STOP_S, served=None):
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
    """Bytes this process and the children it has reaped gave to write(2) and its kin."""
    for line in Path(f"/proc/{pid}/io").read_text().splitlines():
        if line.startswith("wchar: "):
            return int(line[7:])
    raise OSError(f"no count of the bytes process {pid} wrote")


GONE = FileNotFoundError, ProcessLookupError    # a process or a thread that has ended


def tasks(pid):
    """The directories of its threads; none if it has ended. (Path.glob hides some errors and raises this one.)"""
    try:
        return [Path(f"/proc/{pid}/task/{name}") for name in os.listdir(f"/proc/{pid}/task")]
    except GONE:
        return []


def descendants(pid):
    out = []
    for task in tasks(pid):
        try:
            children = [int(child) for child in (task / "children").read_text().split()]
        except GONE:
            continue
        for child in children:
            out += [child, *descendants(child)]
    return out


def command(pid):
    try:
        return Path(f"/proc/{pid}/comm").read_text().strip()
    except OSError:
        return "?"
