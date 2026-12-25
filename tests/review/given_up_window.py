"""given_up.py in the window."""
import time
from rig import main
def shut(ed):
    d = ed.work / "project"; d.mkdir(); a = d / "a.txt"; a.write_bytes(b"alpha\n")
    ed.start(a); ed.fault("full"); ed.press("ctrl+s"); time.sleep(.3); print("    file saved:", ed.shot("-saved"))
    d.chmod(0); ed.fault("full", False); ed.press("Right", "Left"); time.sleep(.3); ed.idle(); d.chmod(0o700)
    ed.write("typed for a while "); time.sleep(1.6); print("    typed:", ed.shot("-typed"))
    ed.kill(); ed.start(a); time.sleep(.3); ed.idle(); print("    next start:", ed.title(), ed.shot("-next"))
    ed.press("ctrl+Next"); time.sleep(.2); print("    behind it:", ed.title(), ed.shot("-behind"))
    ed.press("ctrl+Prior", "ctrl+s", "ctrl+Next", "ctrl+s"); time.sleep(.3)
    have = {p.name: p.read_bytes() for p in d.iterdir()}
    assert any(b"typed for a while" in x for x in have.values()), f"typed text cannot be brought back: {have}"
main({"shut": shut})
