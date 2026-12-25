"""The window is left while a text of the last run is still compared with its file, whose reads are held: with room and
on a full disk, by Ctrl+Q and by the close button, with and without another text that is open already."""
import sys, time, shutil, tempfile
from pathlib import Path
import rig, drive
from life import Life, Bad
from leave import Win

def one(server, full, how, other):
    l = Life(1, 0)
    try:
        l.start(); f = l.root / "work/new"; f.touch(); text = b""
        if other: l.ask("NEW"); l.ask("REPLACE", 0, 0, b"other text")
        k, r = l.ask("OPEN", f)
        if k != "OPENED": raise Bad(f"not opened: {k} {r}")
        for i in range(60):
            part = (b"%02d line of text\n" % i) * 3000; k, r = l.ask("REPLACE", len(text), 0, part); text += part
            if k != "APPLY": raise Bad(f"not typed: {k} {r}")
        time.sleep(.3); l.p.kill(); l.p.wait(); l.s.close()
        f.write_bytes(text[:-2] + b"!\n")       # as long, and different at its end
        hold = l.root / "hold"; hold.touch(); l.env["PREVIEW_RUN_HOLD_READ"] = str(hold)
        if full: l.full.touch()
        w = Win(server, l); w.begin()
        if w.window: w.focus(True)
        time.sleep(.6)
        w.key("ctrl+q") if how == "ctrl+q" else w.ask_close()
        time.sleep(.4); asked = w.process.poll() is None and w._find_window() is not None
        # The answer gives up the open text and no other. In a window that is black yet it answers nothing.
        answered = asked and how == "ctrl+q"
        if answered: w.key("ctrl+Return"); time.sleep(.3)
        elif asked: w.process.kill()
        hold.unlink()
        for _ in range(300):
            if w.process.poll() is not None: break
            time.sleep(.01)
        code = w.process.poll()
        if code is None: w.process.kill(); w.process.wait()
        l.full.unlink(missing_ok=True); del l.env["PREVIEW_RUN_HOLD_READ"]; l.start()
        es, _ = l.listing(); have = [l.read(o) for o, k, _ in es if k != "UNRESOLVED"]
        print(f"   asked {asked}, exit {code}; back: {[(k, len(x)) for (_, k, _), x in zip(es, have)]}")
        if text not in have or other and not answered and b"other text" not in have: raise Bad("unsaved text is gone")
    finally: l.p.kill(); l.p.wait(); l.s.close(); shutil.rmtree(l.root)

if __name__ == "__main__":
    server = drive.Server(Path(tempfile.mkdtemp(prefix="review-", dir="/dev/shm")), screen=(1400, 700)); bad = 0
    try:
        for full in (False, True):
            for how in ("ctrl+q", "button"):
                for other in (False, True):
                    n = f"{'full' if full else 'room'} {how} {'other' if other else 'alone'}"
                    try: one(server, full, how, other); print("ok  ", n, flush=True)
                    except Bad as e: bad = 1; print("FAIL", n, "--", e, flush=True)
    finally: d = server.dir; server.close(); shutil.rmtree(d, ignore_errors=True)
    sys.exit(bad)
