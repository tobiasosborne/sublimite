"""The journal's disk is full for one Ctrl+S, which goes to the file. Before there is room again something happens to
the file's directory, so that the controller cannot tidy up behind itself. Then there is room, everything is as it was
again (or not), text is typed, and the editor is killed.    python3 -B given_up.py [CASE]"""
import os, sys, time, shutil
from life import Life, Bad

def one(what, back):
    l = Life(1, 0); l.start()
    try:
        d = l.root / "work/project"; d.mkdir(); f = d / "a.txt"; l.put(f, b"alpha\n"); away = l.root / "work/renamed"
        k, rest = l.ask("OPEN", f); l.o = int(rest[0]); time.sleep(.1)
        l.full.touch(); k, _ = l.ask("SAVE")
        if k != "SAVED": raise Bad(k)
        if what == "shut": d.chmod(0)
        elif what == "renamed": d.rename(away)
        elif what == "removed": shutil.rmtree(d)
        elif what == "file removed": f.unlink()
        elif what == "file replaced": (d / "n").write_bytes(b"newer\n"); (d / "n").rename(f)
        l.full.unlink()
        for _ in range(8): l.ask("STATUS", l.o); time.sleep(.03)
        if back and what == "shut": d.chmod(0o700)
        if back and what == "renamed": away.rename(d)
        for i, c in enumerate(b"typed for a while"): l.ask("TYPE", bytes([c]))
        time.sleep(1.6); st = l.ask("STATUS", l.o)[1]
        l.p.kill(); l.p.wait(); l.s.close()
        if what == "shut": d.chmod(0o700)
        l.start(); es, _ = l.listing()
        have = [l.read(o) for o, k, _ in es if k != "UNRESOLVED"]
        if not any(b"typed for a while" in x for x in have):
            raise Bad(f"the typed text is gone; STATUS had said {st[9].decode()}; now {[k for _, k, _ in es]} {l.ask('STATUS', es[0][0])[1][-3:] if es else ''}")
    finally: l.p.kill(); l.p.wait(); l.s.close(); shutil.rmtree(l.root)
cases = {"nothing": ("", True), "shut_for_a_moment": ("shut", True), "renamed_and_back": ("renamed", True), "renamed": ("renamed", False),
         "removed": ("removed", False), "file_removed": ("file removed", False), "file_replaced": ("file replaced", False)}
bad = 0
for n in sys.argv[1:] or cases:
    try: one(*cases[n]); print("ok  ", n, flush=True)
    except Bad as e: bad = 1; print("FAIL", n, "--", e, flush=True)
sys.exit(bad)
