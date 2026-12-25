"""The same start in the window."""
import time
from rig import main
def two(ed, args):
    """An untitled unsaved text and an unsaved a.txt, which was the one shown."""
    a = ed.file("a.txt", b"alpha\n")
    ed.start(); ed.write("untitled"); time.sleep(.2); print("    second start:", ed.run2(a)); time.sleep(.5); ed.idle()
    ed.write("typed "); time.sleep(1.3); print("    before:", ed.title(), ed.shot("-before")); ed.kill()
    ed.fault("full"); ed.start(*args(a)); time.sleep(.5); ed.idle(); print("    full:", ed.title(), ed.shot("-full")); t = ed.title()
    ed.fault("full", False); ed.press("Right"); time.sleep(.5); ed.idle(); ed.write("Z"); print("    room, and a key:", ed.title(), ed.shot("-room"))
    return a, t
def asked(ed):
    a, t = two(ed, lambda a: (a,)); assert "a.txt" in t, f"asked for a.txt, whose text is there, and the window shows {t}"
def plain(ed):
    a, t = two(ed, lambda a: ()); assert "a.txt" in t, f"a.txt was shown before the kill, and the window shows {t}"
def last_closed(ed):
    a = ed.file("a.txt", b"alpha\n"); ed.start(a); ed.fault("full"); ed.press("x", "ctrl+w"); print("    ", ed.shot("-w1"))
    ed.press("ctrl+Return"); print("    ", ed.shot("-w2")); ed.fault("full", False); ed.press("Right"); time.sleep(.3); ed.idle(); ed.write("K"); print("    ", ed.shot("-w3")); print("   file", a.read_bytes())
main({"asked": asked, "plain": plain, "last_closed": last_closed})
