"""Second starts: at once, beside one that hangs or dies, and files handed over onto recovered text."""
import signal, subprocess, time
from rig import main, EXE

def windows(ed): return [p for p in ed.procs if p.poll() is None]
def at_once(ed):
    for i in range(6): ed.file(f"n{i}", b"file %d\n" % i)
    for round_ in range(4):
        ed.procs = [subprocess.Popen([str(EXE), f"n{i}"], env=ed.env, cwd=ed.work, stderr=subprocess.PIPE) for i in range(6)]
        end = time.monotonic() + 15
        while len(windows(ed)) > 1 and time.monotonic() < end: time.sleep(.02)
        time.sleep(.3); left = windows(ed)
        said = [(p.returncode, p.stderr.read()[-120:]) for p in ed.procs if p.poll() is not None]
        assert len(left) == 1, f"{len(left)} editors live"
        assert all(c == 0 for c, _ in said), said
        ed.process, ed.window = left[0], ed._find_window(); ed.focus(True); ed.idle()
        if round_ == 0: print("   ", ed.shot())
        for i in range(6):
            ed.write(f"<{round_}{i}>"); ed.press("ctrl+s", "ctrl+Next")
        got = [ed.file(f"n{i}").read_bytes() for i in range(6)]
        assert all(g.count(b"<%d" % round_) == 1 for g in got), got
        ed.kill()
def hangs(ed):
    a, b = ed.file("a.txt", b"a\n"), ed.file("b.txt", b"b\n")
    ed.start(a); ed.write("typed "); ed.process.send_signal(signal.SIGSTOP)
    r = ed.run2(b); print("   ", r); assert r[0] == 1 and r[1] < 4 and "does not answer" in r[2]
    p = subprocess.Popen([str(EXE), str(b)], env=ed.env, cwd=ed.work); time.sleep(.5); ed.kill()     # it dies in the hand-over
    time.sleep(1); assert p.poll() is None, f"the waiting start ended with {p.returncode}"
    ed.process, ed.window = p, ed._find_window(); ed.focus(True); ed.idle(); print("   ", ed.shot())
    ed.press("ctrl+s", "ctrl+Next", "ctrl+s")
    assert a.read_bytes() == b"typed a\n", a.read_bytes()
def onto(ed):
    a, b = ed.file("a.txt", b"a\n"), ed.file("b.txt", b"b\n")
    ed.start(a); ed.write("mine "); ed.kill(); a.write_bytes(b"theirs, longer\n")
    ed.start(b); assert ed.run2(a)[0] == 0; ed.idle(); print("   ", ed.shot("-front"))
    ed.write("A"); ed.press("ctrl+s"); print("   ", ed.shot("-saved"))
    ed.press("ctrl+Next"); ed.press("ctrl+s"); print("   ", ed.shot("-beside"))
    have = {p.name: p.read_bytes() for p in ed.work.iterdir()}
    assert have.get("a.txt.recovered") == b"mine a\n" and b"theirs, longer\n" in have["a.txt"], have
def question(ed):
    """A file handed over while a question stands: the answer goes to nobody."""
    a, b = ed.file("a.txt", b"a\n"), ed.file("b.txt", b"b\n")
    ed.start(a); ed.write("mine "); ed.press("ctrl+q"); assert ed.run2(b)[0] == 0; ed.idle(); ed.press("ctrl+Return")
    assert ed.alive() and a.read_bytes() == b"a\n"
    ed.write("B"); ed.press("ctrl+s"); assert b.read_bytes() == b"Bb\n", b.read_bytes()
def links(ed):
    import os
    a = ed.file("a.txt", b"a\n"); os.link(a, ed.work / "l.txt")
    ed.start(a); ed.write("one "); assert ed.run2("l.txt")[0] == 0; ed.idle(); print("   ", ed.shot("-twin"))
    ed.press("ctrl+s"); ed.write("two "); ed.press("ctrl+s"); assert ed.run2("l.txt")[0] == 0; ed.idle(); ed.write("L"); ed.press("ctrl+s"); ed.kill()
    have = {p.name: p.read_bytes() for p in ed.work.iterdir()}
    assert have == {"a.txt": b"one two a\n", "l.txt": b"La\n"}, have
main({f.__name__: f for f in (at_once, hangs, onto, question, links)})
