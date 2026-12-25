"""The journal's disk is full for the moment of one Ctrl+S, then has room again."""
import time
from rig import main

def brief(ed, before, after, wait=1.2):
    a = ed.file("a.txt", b"alpha\n")
    ed.start(a)
    if before: ed.write(before); time.sleep(1.3); ed.idle()     # and its barrier
    ed.fault("full"); ed.press("ctrl+s")
    assert a.read_bytes() == before.encode() + b"alpha\n", "Ctrl+S did not save"
    ed.fault("full", False)
    ed.key("Right"); time.sleep(.3); ed.key("Left"); time.sleep(.3)
    if after: ed.type(after); time.sleep(.2)
    s0 = ed.journal.stat().st_size; c0 = ed.usage()[0]; time.sleep(wait)
    s1 = ed.journal.stat().st_size; c1 = ed.usage()[0]
    print(f"    journal {s0} -> {s1} bytes in {wait} s, {c1 - c0:.2f} s of CPU", ed.shot())
    return a, s1 - s0, c1 - c0

def growth(before):
    def test(ed):
        _, grown, cpu = brief(ed, before, "xyz", 4)
        assert grown < 100_000, f"nobody types, and the journal grows by {grown // 4} bytes a second"
    return test
def killed(before):
    def test(ed):
        a, _, _ = brief(ed, before, "xyz")
        ed.kill(); ed.start(a); print("   ", ed.shot("-back"))
        ed.press("ctrl+s", "ctrl+Next", "ctrl+s"); print("   ", ed.shot("-next"))
        have = {p.name: p.read_bytes() for p in ed.work.iterdir()}
        assert any(b"xyz" in x for x in have.values()), f"typed text cannot be brought back: {have}"
    return test
def quits(before, keys=("ctrl+s", "ctrl+q")):
    def test(ed):
        brief(ed, before, "xyz")
        for k in keys: ed.key(k); time.sleep(.4)
        for _ in range(80):
            if ed.process.poll() is not None: return
            time.sleep(.1)
        print("    second start:", ed.run2("b.txt"))
        assert False, "8 s after Ctrl+Q the program still runs without a window, and holds the lock"
    return test
main({"discard": quits("", ("ctrl+q", "ctrl+Return")), "close": quits("", ("ctrl+w", "ctrl+Return", "ctrl+q"))} | {f"{n}_{'typed' if b else 'clean'}": f(b) for n, f in (("growth", growth), ("killed", killed), ("quits", quits)) for b in ("", "q")})
