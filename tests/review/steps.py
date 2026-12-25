"""Fixed conversations over the command stream, found by life.py."""
import sys, time
from life import Life, Bad
import shutil

def life():
    l = Life(1, 0); l.start(); l.f = l.files[0]; l.put(l.f, b"alpha\n"); l.sudden = False
    return l
def direct(l, first=b""):
    """A save that goes to the file while the journal's disk is full, then room again."""
    k, rest = l.ask("OPEN", l.f); l.o = int(rest[0])
    if first: l.ask("REPLACE", 0, 0, first)
    time.sleep(.1); l.full.touch()
    if l.held: print("   a selection held:", l.ask("SWITCH", l.o, wait=False))
    print("   SAVE", l.ask("SAVE")); l.full.unlink(); print("   ", l.ask("STATUS", l.o)); time.sleep(.2)
def restart(l):
    l.p.kill(); l.p.wait(); l.s.close(); l.start()
def quits(l, first=b"", typed=b"x", held=False):
    l.held = held; direct(l, first)
    if typed: print("   ", l.ask("REPLACE", 0, 0, typed))
    time.sleep(.2); t = time.monotonic()
    l.s.settimeout(8); print("    QUIT", l.ask("QUIT"), round(time.monotonic() - t, 2))
def back(l, first=b"", held=False):
    l.held = held; direct(l, first); print("   ", l.ask("REPLACE", 0, 0, b"x")); time.sleep(1.5); restart(l)
    es, _ = l.listing(); print("   ", es)
    if es[0][1] == "UNRESOLVED": raise Bad("unsaved text is a draft for good: " + str(l.ask("STATUS", es[0][0])))
    if l.read(es[0][0]) != b"x" + first + b"alpha\n": raise Bad("wrong text")
def giving_up(l, shut):
    """The controller cannot tidy up behind the direct save, because its directory is shut for a while."""
    k, rest = l.ask("OPEN", l.f); l.o = int(rest[0]); time.sleep(.1); l.full.touch(); print("   SAVE", l.ask("SAVE"))
    d = l.f.parent
    if shut: d.chmod(0)
    l.full.unlink()
    for _ in range(12): k, st = l.ask("STATUS", l.o); time.sleep(.05)
    print("   shut:", st); d.chmod(0o700); print("   ", l.ask("REPLACE", 0, 0, b"x")); time.sleep(1.5); print("   open:", l.ask("STATUS", l.o)[1])
    restart(l); es, _ = l.listing(); print("   ", es)
    if es[0][1] == "UNRESOLVED": raise Bad("unsaved text is a draft for good: " + str(l.ask("STATUS", es[0][0])))
    if b"xalpha\n" not in [l.read(e[0]) for e in es if e[1] != "UNRESOLVED"]: raise Bad("text lost")
tests = {"shut": lambda l: giving_up(l, True), "not_shut": lambda l: giving_up(l, False), "quit_clean": lambda l: quits(l, typed=b""), "quit_typed": quits, "quit_edited_before": lambda l: quits(l, b"1"),
         "quit_held": lambda l: quits(l, held=True), "quit_held_edited": lambda l: quits(l, b"1", held=True),
         "back": back, "back_edited_before": lambda l: back(l, b"1"), "back_held": lambda l: back(l, held=True)}
bad = 0
for name in sys.argv[1:] or tests:
    l = life()
    try: print(name); tests[name](l); print("ok  ", name)
    except Bad as e: bad = 1; print("FAIL", name, "--", e)
    finally: l.p.kill(); l.p.wait(); l.s.close(); shutil.rmtree(l.root)
sys.exit(bad)
