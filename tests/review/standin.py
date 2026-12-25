"""A start on a full disk with two unsaved texts: an untitled one and, active, one of a file. The second is there a
moment after the first (its file is compared), and the first stands in for it for good; TABS and LIST do not hear of it."""
import sys, time, shutil
from life import Life, Bad
import rig

def stream():
    l = Life(1, 0); l.start()
    try:
        f = l.files[0]; l.put(f, b"alpha\n")
        l.ask("NEW"); l.ask("REPLACE", 0, 0, b"x")
        l.ask("OPEN", f); l.ask("REPLACE", 0, 0, b"y"); time.sleep(.1)
        l.p.kill(); l.p.wait(); l.s.close()
        l.full.touch(); l.start(); l.ask("STATUS", 1); time.sleep(.3); l.full.unlink()
        for _ in range(3): l.ask("STATUS", 1); time.sleep(.05)
        es, active = l.listing(); print("   LIST", es, "active", active)
        k, rest = l.ask("REPLACE", 0, 0, b"z"); print("   an edit goes to", int(rest[0]))
        time.sleep(1.3); print("   LIST later: active", l.listing()[1])
        if int(rest[0]) != active: raise Bad("a command went to another text than LIST names as the active one")
    finally: l.p.kill(); l.p.wait(); l.s.close(); shutil.rmtree(l.root)

if __name__ == "__main__":
    bad = 0
    for _ in range(3):
        try: stream(); print("ok")
        except Bad as e: print("FAIL", e); bad = 1
    sys.exit(bad)
