"""A start while the disk of the journal is full."""
import time
from rig import main

def quit_(ed):
    a = ed.file("a.txt", b"alpha\n")
    ed.start(a); ed.write("typed "); ed.kill()
    ed.fault("full"); ed.start(a); ed.shot()
    ed.write("zz"); ed.press("ctrl+q"); code = ed.ends(); ed.fault("full", False)
    assert ed.journal.exists(), f"Ctrl+Q asked nothing, ended with {code} and removed the journal with the only copy of the unsaved text"

def shown(ed):
    a = ed.file("a.txt", b"alpha\n")
    ed.start(a); ed.write("typed "); ed.kill()
    ed.fault("full"); ed.start(a); ed.shot("-nothing"); black = not ed.picture().any()
    ed.write("lost"); ed.fault("full", False); ed.press("Right", "Right"); time.sleep(.3); ed.idle(); ed.shot("-room")
    ed.press("ctrl+s"); print("   file after room and Ctrl+S:", a.read_bytes())
    assert not black, "the window stays black: no text, no row, no reason, and keys go nowhere"

main({"quit": quit_, "shown": shown})
