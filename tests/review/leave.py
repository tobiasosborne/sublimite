"""The real window, left at a random moment of its start, with and without room on the journal's disk. A random life
over the command stream (life.py) makes the profile and dies; the window starts on it and gets Ctrl+Q or the close
button after 0 to 400 ms, or a kill; then the stream looks whether every unsaved text is there.
    python3 -B leave.py FIRST COUNT"""
import os, sys, time, subprocess, shutil, collections
import rig, drive
from rig import Ed
from life import Life, Bad
import tempfile
from pathlib import Path

class Win(Ed):
    def __init__(self, server, life):
        self.server, self.size, self.name = server, (1000, 400), "leave"
        self.root, self.work = life.root, life.root / "work"
        self.env = dict(life.env, DISPLAY=server.name, XAUTHORITY=str(server.dir / "Xauthority"), LANG="C.UTF-8")
        self.window = self.measured = None; self.held_back = False
    def begin(self, *args):
        self.process = subprocess.Popen([str(rig.EXE), *map(str, args)], env=self.env, cwd=self.work, stdin=subprocess.DEVNULL,
                                        stdout=subprocess.DEVNULL, stderr=(self.root / "stderr").open("ab"), preexec_fn=drive.die_with_parent)
        end = time.monotonic() + 15
        while time.monotonic() < end:
            if self.process.poll() is not None: return False
            self.window = self._find_window()
            if self.window: return True
            time.sleep(.001)
        raise Bad("no window in 15 s")

def one(server, seed, seen):
    l = Life(seed, 0)
    try:
        l.start(); l.back("the first start")
        for _ in range(l.r.choice((8, 15, 30, 60))): l.step()
        if l.full.exists(): l.full.unlink()
        while l.pending: l.ask("STATUS", 1); time.sleep(.01)
        for o, t in l.texts.items():
            if t.pop("reread", False): t["text"] = l.read(o)
        l.sudden = l.r.random() < .3
        if not l.sudden: time.sleep(.06)
        l.p.kill(); l.p.wait(); l.s.close()
        for _ in range(l.r.choice((0, 1, 2))): l.outside()
        full = l.r.random() < .75
        if full: l.full.touch()
        args = [l.r.choice(l.files)] if l.r.random() < .5 else []
        wait = l.r.choice((0, 0, .005, .02, .05, .1, .2, .4)); how = l.r.choice(("ctrl+q", "ctrl+q", "button", "kill"))
        w = Win(server, l)
        l.say("window", "full" if full else "room", *args, how, wait)
        dirty = any(t["dirty"] for t in l.texts.values())
        if not w.begin(*args): seen["ended by itself %s" % w.process.returncode] += 1
        else:
            try: w.focus(True)
            except Exception: pass
            time.sleep(wait)
            if how == "ctrl+q": w.key("ctrl+q")
            elif how == "button": w.ask_close()
            else: w.process.kill()
            for _ in range(60):
                if w.process.poll() is not None: break
                time.sleep(.01)
            code = w.process.poll()
            seen[f"{'full' if full else 'room'}, {'unsaved' if dirty else 'clean'}: {'a question' if code is None else 'killed' if code < 0 else f'exit {code}'}"] += 1
            if code is None:
                w.process.kill(); w.process.wait()
        l.full.unlink(missing_ok=True)
        l.start(); l.back("a window that was left"); return None
    except Bad as e: return f"seed {seed}: {e}\n   " + "\n   ".join(l.log[-16:])
    finally: l.p.kill(); l.p.wait(); l.s.close(); shutil.rmtree(l.root, ignore_errors=True)

if __name__ == "__main__":
    first, count = int(sys.argv[1]), int(sys.argv[2]); seen = collections.Counter(); bad = 0
    server = drive.Server(Path(tempfile.mkdtemp(prefix="review-", dir="/dev/shm")), screen=(1400, 700))
    end = time.monotonic() + float(os.environ.get("REVIEW_SECONDS", "55"))
    try:
        for seed in range(first, first + count):
            if time.monotonic() > end or bad > 3: break
            why = one(server, seed, seen)
            if why: bad += 1; print(why, flush=True)
    finally: d = server.dir; server.close(); shutil.rmtree(d, ignore_errors=True)
    print(f"{bad} bad, {sum(seen.values())} windows"); [print("  ", n, k) for k, n in seen.most_common()]
    sys.exit(bool(bad))
