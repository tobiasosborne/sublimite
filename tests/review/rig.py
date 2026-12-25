"""The reviewer's rig for v2-0fv.34: the shipped binary, killed and started again on one profile, with the
faults of tests/preview_run_fault.c preloaded. Run from the root of the tree, DISPLAY unset."""
import os, sys, time, signal, subprocess, tempfile, shutil
from pathlib import Path
ROOT = Path(__file__).resolve().parents[2]
os.environ.setdefault("DRIVE_DISPLAYS", ":160-:164")
os.environ.setdefault("DRIVE_SCRATCH", "/dev/shm/review-34")
sys.path.insert(0, str(ROOT / "tests/drive"))
import drive

EXE = Path(os.environ.get("REVIEW_EXE", ROOT / "build/sublimite-v2"))
FAULTS = {"full": "PREVIEW_RUN_FULL_DISK", "nosync": "PREVIEW_RUN_FAIL_SYNC", "hold_save": "PREVIEW_RUN_HOLD_SAVE",
          "hold_sync": "PREVIEW_RUN_HOLD_SYNC", "fail_save": "PREVIEW_RUN_FAIL_SAVE"}


class Ed(drive.Editor):
    def __init__(self, server, name, size=(1300, 500)):
        self.server, self.size, self.name = server, size, name
        self.root = Path(tempfile.mkdtemp(prefix=f"{name}-", dir=server.dir))
        for d in ("home", "data", "config", "run", "cache", "state", "tmp", "work", "flags"):
            (self.root / d).mkdir(mode=0o700)
        self.work, self.flags = self.root / "work", self.root / "flags"
        self.journal = self.root / "data/sublimite-v2/session.journal"
        self.env = {"PATH": "/usr/bin:/bin", "HOME": str(self.root / "home"), "LANG": "C.UTF-8",
                    "XDG_DATA_HOME": str(self.root / "data"), "XDG_CONFIG_HOME": str(self.root / "config"),
                    "XDG_RUNTIME_DIR": str(self.root / "run"), "XDG_CACHE_HOME": str(self.root / "cache"),
                    "XDG_STATE_HOME": str(self.root / "state"), "TMPDIR": str(self.root / "tmp"),
                    "DISPLAY": server.name, "XAUTHORITY": str(server.dir / "Xauthority"),
                    "LD_PRELOAD": str(ROOT / "build/preview_run_fault.so")}
        self.env.update({v: str(self.flags / k) for k, v in FAULTS.items()})
        self.process = self.window = self.measured = None
        self.held_back, self.shots = False, 0

    def fault(self, name, on=True):
        (self.flags / name).touch() if on else (self.flags / name).unlink(missing_ok=True)

    def start(self, *args, window=True):
        log = (self.root / "stderr").open("ab")
        self.process = subprocess.Popen([str(EXE), "--font-size", "11", *map(str, args)], env=self.env, cwd=self.work,
                                        stdin=subprocess.DEVNULL, stdout=log, stderr=log, preexec_fn=drive.die_with_parent)
        if not window: return self
        end = time.monotonic() + 30
        self.window = None
        while self.window is None:
            if self.process.poll() is not None or time.monotonic() > end: return None
            self.window = self._find_window(); time.sleep(.01)
        while not self._painted() and self.process.poll() is None and time.monotonic() < end: time.sleep(.01)
        self.resize(*self.size); self.focus(True); self.idle()
        return self

    def run2(self, *args):
        """A second start beside this one: (status, seconds, stderr)."""
        t = time.monotonic()
        r = subprocess.run([str(EXE), *map(str, args)], env=self.env, cwd=self.work, capture_output=True, timeout=20)
        return r.returncode, time.monotonic() - t, r.stderr.decode()

    def press(self, *chords):
        for c in chords: self.key(c); self.idle()

    def write(self, text): self.type(text); self.idle()

    def kill(self):
        self.process.kill(); self.process.wait()

    def shot(self, what=""):
        self.shots += 1
        out = Path(os.environ.get("REVIEW_SHOTS", str(self.server.dir))) / f"{self.name}-{self.shots}{what}.png"
        self.screenshot(out); return out

    def file(self, name, data=None):
        p = self.work / name
        if data is not None: p.write_bytes(data)
        return p

    def done(self):
        if self.process and self.process.poll() is None: self.kill()
        shutil.rmtree(self.root)


def main(tests):
    names = sys.argv[1:] or list(tests)
    server = drive.Server(Path(tempfile.mkdtemp(prefix="review-", dir="/dev/shm")), screen=(1400, 700))
    bad = 0
    try:
        for n in names:
            ed = Ed(server, n)
            try:
                tests[n](ed); print("ok  ", n, flush=True)
            except AssertionError as e:
                bad = 1; print("FAIL", n, "--", e, flush=True)
            finally: ed.done()
    finally:
        d = server.dir; server.close(); shutil.rmtree(d, ignore_errors=True)
    sys.exit(bad)
