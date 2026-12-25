"""One failed fsync of the journal, then the disk is well again."""
import time
from rig import main

def lost(keys, save=True, typed=True):
    def test(ed):
        a = ed.file("a.txt", b"alpha\n")
        ed.start(a)
        ed.fault("nosync"); ed.write("q"); time.sleep(1.5); print("    broken:", ed.shot("-broken"))
        if save: ed.press("ctrl+s"); print("    file:", a.read_bytes())
        ed.fault("nosync", False)
        if typed: ed.type("xyz"); time.sleep(.3)
        time.sleep(1); print("    well:", ed.shot("-well"))
        for k in keys: ed.key(k); time.sleep(.6)
        for _ in range(120):
            if ed.process.poll() is not None: print("    exit", ed.process.returncode, "journal", ed.journal.exists(), a.read_bytes()); return
            time.sleep(.1)
        print("    after 12 s:", ed.shot("-stays") if "ctrl+q" not in keys else "", "second start:", ed.run2("b.txt"))
        assert False, "12 s later the program still runs"
    return test
main({"quit": lost(("ctrl+q", "ctrl+Return")), "close": lost(("ctrl+w", "ctrl+Return", "ctrl+q")),
      "close_clean": lost(("ctrl+w", "ctrl+q"), typed=False), "quit_unsaved": lost(("ctrl+q", "ctrl+Return"), save=False)})
