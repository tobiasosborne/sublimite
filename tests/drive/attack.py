"""Random attack on the running editor, with replay and automatic shrinking.

    python3 -B tests/drive/attack.py run --exe build/sublimite-v2 --seeds 0:200 --jobs 4
    python3 -B tests/drive/attack.py replay --exe build/sublimite-v2 build/drive/<failure>/case.json
    python3 -B tests/drive/attack.py shrink --exe build/sublimite-v2 build/drive/<failure>/case.json

Exit status: 0 no failure, 1 the editor failed, 2 the harness failed.
"""

import argparse
import json
import multiprocessing
import os
from pathlib import Path
import signal
import subprocess
import sys
import time
import traceback

from PIL import Image

from drive import SCRATCH, Editor, Server, die_with_parent, np, reported, target_for
from gen import TABLES, make
from model import Model, Profile, Unmodelled
from screen import CHARS, Letters, Screen
import files

# The key that answers a question on the status row. None ends a session at its first question, for
# a preview without such a key.
ANSWER = "ctrl+Return"
READABLE = (900, 200)   # (E) shows the longest question, 71 columns (docs/decisions/v2-0fv.34.md), with room to spare
HANG_S = 6.0        # (E) v1 only: no answer for this long is a hang; a person has given up by then
SETTLED_S = 1.5     # (E) v1 only: a save that is still behind another one lands within this
RESAVE_S = 0.5      # (E) v1 can take a save for a conflict; it is asked again after this
SLOW_S = 1.0        # (E) a key that takes this long to show is counted as slow, not failed
IDLE_S = 2.0        # idle CPU is measured over this long
IDLE_SHARE = 0.10   # (E) share of one CPU: caret blinking needs well under 1 %, a spin 100 %
SPIN_S = 20.0       # (E) indexing the largest file here takes far less
GUTTER_PX = 90      # (E) no line number of these files reaches farther
GROWTH = 300 << 20  # (E) resident growth in one session that no text of ours explains

MOVES = {"Left": "Left", "Right": "Right", "Up": "Up", "Down": "Down", "Home": "Home", "End": "End",
         "Prior": "Prior", "Next": "Next", "ctrl+Left": "word-left", "ctrl+Right": "word-right",
         "ctrl+Home": "doc-start", "ctrl+End": "doc-end"}
CARET_KEYS = set(MOVES) | {"Return", "BackSpace", "Delete", "Tab"}


class Failure(Exception):
    def __init__(self, kind, detail, step=None):
        super().__init__(f"{kind}: {detail}")
        self.kind, self.detail, self.step = kind, detail, step


def difference(want, got):
    at = next((i for i, (a, b) in enumerate(zip(want, got)) if a != b), min(len(want), len(got)))
    lo = max(0, at - 30)
    return (f"first difference at byte {at}; expected {len(want)} bytes ...{want[lo:at + 40]!r}, "
            f"found {len(got)} bytes ...{got[lo:at + 40]!r}")


class Asked(Exception):
    """A question stands and ANSWER is None: the session is over, and nothing is wrong."""


THEIRS = b"written by another program\n"
LATER = b"written after the question\n"
KEEPS = {"ask", "answer", "other", "save", "check", "sleep", "wheel", "resize", "focus", "cover"}   # no withdrawal


class Run:
    """One session: sends the steps, keeps the model beside them, and judges."""

    def __init__(self, case, server, target, *, sanitized=False, base=SCRATCH, plant=None, trace=None):
        self.case, self.target, self.plant, self.trace = case, target, plant or {}, trace
        self.v1 = target.role == "v1"
        self.sanitized = sanitized
        self.editor = Editor(server, target, base, sanitized=sanitized, size=case["size"])
        self.editor.starved = self.plant.get("cpu")
        name, _ = files.FILES[case["file"]]
        self.path = self.editor.work / "d" / name       # the directory can go away without the sandbox
        self.stats = {"events": 0, "checks": 0, "slowest": 0.0, "slow": 0, "odd": 0, "rss": 0,
                      "resaved": 0, "asked": 0, "drain": 0.0, "looks": 0, "read": 0,
                      "questions": 0, "replaced": 0, "left": 0, "nothing": 0, "stale": 0, "either": 0}
        self.probes = 0
        self.owed = False       # input that may take a while is on its way
        self.focused = True
        self.size = tuple(case["size"])
        self.others = 0
        self.conflict = None    # what another program did to the file since the last save
        self.standing = None    # the question that stands: "replace", "close" or None
        self.about = None       # the file as it was when the question about it was asked
        self.sure = True        # False where a step may or may not have withdrawn the question
        self.step = None
        self.last_key = None

    # -- the session --------------------------------------------------------------------

    def play(self):
        try:
            start = self.case.get("start", "file")
            if start != "no-directory":
                self.path.parent.mkdir(mode=0o700)
            if start == "file":
                self.path.write_bytes(files.content(self.case["file"], self.case["seed"]))
            self._launch()
            if start == "no-directory":
                self._refused("a save without a directory", "x")
                self.path.parent.mkdir(mode=0o700)
            elif start == "taken":
                self.path.write_bytes(THEIRS)
                self.conflict = "replace"
            for self.step, step in enumerate(self.case["steps"]):
                self._plant(before=True)
                if step[0] != "check" and self.model.crowded(len(step[1]) if step[0] == "type" else 1):
                    self.check()
                self._do(step)
                self._plant(before=False)
                if not self.editor.alive() and step[0] != "close-save":
                    self._dead()
            self.step = len(self.case["steps"])
            if self.editor.alive():
                self.check()
                self._quit()
            self._reports()
            return None
        except Asked:
            self.stats["asked"] += 1
            return None
        except Failure as failure:
            failure.step = self.step
            reports = self.editor.reports()
            if reports and failure.kind != "sanitizer":
                failure = Failure("sanitizer", reports[0][:4000], self.step)
            return failure

    def _launch(self):
        early = self.case.get("early", [])      # [ms, width, height], from before the first picture
        text = self.path.read_bytes() if self.path.exists() else b""
        if self.editor.start(self.path, paints=not early) is None:
            self._dead()
        begun = time.monotonic()
        for ms, *size in early:
            time.sleep(max(0, begun + ms / 1000 - time.monotonic()))
            self.editor.resize(*size)
        if early:
            self.editor.resize(*self.size)
        self.model = Model(text, profile=Profile(v1=self.v1),
                           wraps=self.case["file"] in files.WRAPPED)
        self.screen = Screen(self.editor)
        self.screen.digits = max(3, len(str(text.count(b"\n") + 1)))
        self.editor.settle(quiet=.03, timeout=3)
        self.stats["rss"] = self.first_rss = self.editor.usage()[1]

    def _dead(self):
        code = self.editor.process.wait()
        reports = self.editor.reports()
        if reports:
            raise Failure("sanitizer", reports[0][:4000])
        tail = b"".join(p.read_bytes()[-600:] for p in sorted(self.editor.logs.glob("stderr-*")))
        raise Failure("crash", f"the process ended by itself, status {code}; stderr: {tail!r}")

    def _reports(self):
        reports = self.editor.reports()
        if reports:
            raise Failure("sanitizer", reports[0][:4000])

    # -- steps --------------------------------------------------------------------------

    def _do(self, step):
        name, *rest = step
        if self.model.unknown_caret() and name in ("type", "key", "hold", "save") or \
                name == "click" and rest[2] and self.model.unknown_caret():
            self.probe()
        text = self._where()
        getattr(self, "do_" + name.replace("-", "_"))(*rest)
        if self.standing and name not in KEEPS:
            now = self._where()
            if name == "type" or step[:2] == ["key", "Escape"] or None not in (text, now) and text != now:
                self.standing = None
            else:
                self.sure = False

    def _where(self):
        """Text and caret where they are certain, or None."""
        if len(self.model.states) > 1 or self.model.unknown_caret():
            return None
        return self.model.states[0].text, self.model.states[0].caret

    def _send(self, act, *args, events=1, **more):
        self.stats["events"] += events
        if self.plant.get("kind") == "drop" and self.plant["at"] == self.step and not self.plant.get("done"):
            self.plant["done"] = True  # the model has it, the editor never gets it
            return
        act(*args, **more)

    def do_type(self, text):
        when = time.monotonic()
        text, sent = text.replace("\r", ""), ""
        for ch in text:
            if ch == "\n":
                self.model.newline(when)
            elif ch == "\t":
                if not self._modelled(self.model.tab, when):
                    ch = " "        # the column is not known here
                    self.model.insert(" ", when)
            else:
                self.model.insert(ch, when)
            sent += ch
        if self.plant.get("kind") == "drop" and self.plant["at"] == self.step:
            sent = sent[:-1]
        self._sent(sent)

    def _sent(self, text):
        self.stats["events"] += len(text)
        self.editor.type(text)
        self.last_key = "type"

    def _modelled(self, act, *args):
        try:
            act(*args)
            return True
        except Unmodelled:
            return False

    def _model_key(self, chord, when):
        parts = chord.split("+") if not chord.endswith("+") else ["ctrl", "+"]
        shift, ctrl, name = "shift" in parts[:-1], "ctrl" in parts[:-1], parts[-1]
        plain = ("ctrl+" if ctrl else "") + name
        model = self.model
        if plain in MOVES:
            model.move(MOVES[plain], extend=shift)
        elif chord in ("ctrl+z",):
            model.undo()
        elif chord in ("ctrl+y", "ctrl+shift+z"):
            model.redo()
        elif chord == "ctrl+a":
            model.select_all()
        elif name in ("BackSpace", "Delete"):
            model.erase(name == "Delete", ctrl, when)
        elif chord == "Return":
            model.newline(when)
        elif chord == "Tab":
            model.tab(when)
        elif chord == "shift+Tab":
            model.unindent(when)
        elif chord in ("ctrl+=", "ctrl+-", "ctrl+0", "Escape", "shift", "ctrl"):
            model.escape() if name == "Escape" else None
        elif len(name) == 1 and not ctrl:
            model.insert(name, when)
        else:
            raise Unmodelled(chord)

    def do_key(self, chord, count=1):
        if self.v1 and chord == "ctrl+y":
            chord = "ctrl+shift+z"      # v1's Ctrl+Y also repeats the last command
        when = time.monotonic()
        done = 0
        for done in range(1, count + 1):
            if not self._modelled(self._model_key, chord, when):
                done -= 1
                break
            if self.model.crowded():
                break
        if self.plant.get("kind") == "swallow" and chord == "Delete" and self.last_key == "Return":
            return      # stands for an editor that forgets Delete right after Return
        if done:
            self._send(self.editor.key, chord, done, events=done)
            self.last_key = chord
            self.owed = self.owed or done > 20

    def do_hold(self, name, ms):
        name = {"space": " "}.get(name, name)
        self.stats["events"] += 1
        self.owed = True
        self.editor.hold(name, True)
        time.sleep(ms / 1000)
        self.editor.hold(name, False)
        when = time.monotonic()
        most = 2 + ms // 20  # the server repeats at most 50 times a second, and starts late
        self.model.repeated(lambda: self._modelled(self._model_key, {" ": " "}.get(name, name), when), most)
        self.last_key = name if name in CARET_KEYS else "type"

    def do_sleep(self, ms):
        time.sleep(ms / 1000)

    def do_wheel(self, notches):
        w, h = self._inside(.5, .5)
        self.editor.move(w, h)
        self._send(self.editor.wheel, notches, events=abs(notches))
        if self.v1:
            time.sleep(.5)      # v1 scrolls on for a while

    def _inside(self, fx, fy):
        """A point of the window that is on the screen, inside the text area if there is one."""
        width, height = min(self.size[0], 1900), min(self.size[1], 1180)
        top = 40 if height > 120 else 0
        return int(fx * (width - 1)), int(top + fy * max(0, height - 2 * top - 1))

    def do_click(self, fx, fy, extend):
        x, y = self._inside(fx, fy)
        time.sleep(.45 if getattr(self, "last_click", None) else 0)  # never a double click
        self.last_click = True
        # On the line numbers a click may select the line.
        self.model.point(extend=extend, both=x < GUTTER_PX)
        self._send(self.editor.click, x, y, shift=extend)
        self.last_key = None

    def do_drag(self, fx, fy, gx, gy):
        time.sleep(.45 if getattr(self, "last_click", None) else 0)
        self.last_click = True
        self.model.point(both=True)
        self.editor.move(*self._inside(fx, fy))
        self.editor.button(1, True)
        for i in range(1, 9):
            self.editor.move(*self._inside(fx + (gx - fx) * i / 8, fy + (gy - fy) * i / 8))
        self.editor.button(1, False)
        self.stats["events"] += 10
        self.last_key = None

    def do_resize(self, width, height):
        self.size = (width, height)
        self._send(self.editor.resize, width, height)

    def do_focus(self, on):
        self.focused = on
        self.model.maybe_seal()     # src/edit/edit.h does not name the focus as an undo boundary
        self.editor.focus(on)

    def do_save(self):
        if self.v1:
            return  # see _save
        self.model.maybe_seal()     # not if it is refused, because another save runs
        self.owed = True
        if self.conflict or self._protected():      # it asks again; after "touch" it may save
            self.standing, self.about, self.sure = "replace", self._facts(), self.conflict != "touch"
        self._send(self.editor.key, "ctrl+s")

    def _drain(self):
        """Waits for the keys and the save still to be worked off. The longest wait is reported."""
        if self.v1 or not self.owed:
            return
        self.owed = False
        self.stats["drain"] = max(self.stats["drain"], self._until(lambda: False)[1])

    def _still(self):
        """The picture once the editor has nothing left to do."""
        if self.v1:
            return self.editor.settle(quiet=.3)
        self._until(lambda: False)
        return self.editor.picture()

    def _until(self, true):
        """(whether `true()` came before the editor had nothing left to do, seconds)."""
        begun = time.monotonic()
        if self.v1:         # it is never still
            while not true() and time.monotonic() - begun < 3:
                time.sleep(.05)
            return true(), time.monotonic() - begun
        try:
            return self.editor.comes(true), time.monotonic() - begun
        except TimeoutError as error:
            raise Failure("busy", str(error)) from None

    def do_check(self):
        self.check()

    def do_probe(self):
        self.probe()

    def do_cover(self):
        """Another window passes over this one. What it hid must come back."""
        if min(self.size) < 100 or self._late_letters():
            return
        before = self._still()
        root = self.editor.server.root
        other = root.create_window(20, 20, 500, 400, 0, self.editor.server.x.screen().root_depth,
                                   background_pixel=0xff00ff, override_redirect=True)
        other.map()
        self.editor.server.x.sync()
        time.sleep(.03)
        other.destroy()
        self.editor.server.x.sync()
        time.sleep(.05)
        self._same_picture(before, "after another window covered it")

    def _late_letters(self):
        """Letters of a fallback font come seconds after the text, so pictures cannot be compared."""
        return any(ord(c) > 0x17f and c != "\ufffd" for c in self.model.best().text.decode("utf-8", "replace"))

    def do_repaint(self):
        """A full repaint must give the picture that small updates have built up."""
        if min(self.size) < 100 or self.model.wraps or self._late_letters():
            return      # a wrapped text may rightly come back with another top row
        before = self._still()
        width, height = self.size
        self.editor.resize(width + 40, height)      # a new height may rightly bring another top row
        self.editor.settle()
        self.editor.resize(width, height)
        self._same_picture(before, "after a resize there and back")

    def _same_picture(self, before, what):
        box = None

        def same():
            nonlocal box
            now = self.editor.picture()
            if now.shape != before.shape:
                box = now.shape
                return False
            changed = (now != before).any(axis=2)
            rows = np.flatnonzero(changed.any(axis=1))
            columns = np.flatnonzero(changed.any(axis=0))
            if not len(rows):
                return True
            box = columns[0], rows[0], columns[-1] + 1, rows[-1] + 1
            return box[2] - box[0] <= 40 and box[3] - box[1] <= 40     # the caret in its other phase

        if self._until(same)[0]:
            return
        self.before = before        # kept as evidence beside the last picture
        raise Failure("stale-pixels", f"the picture differs {what}, in {tuple(map(int, box))}")

    def do_idle(self):
        """No CPU while nothing happens; work left over from opening a file may finish first."""
        self.editor.settle()
        end, share = time.monotonic() + SPIN_S, 1.0
        while share > IDLE_SHARE:
            if time.monotonic() > end:
                raise Failure("idle-cpu", f"{share:.0%} of a CPU, {SPIN_S:.0f} s after the last input")
            used, start = self.editor.usage()[0], time.monotonic()
            time.sleep(IDLE_S)
            if not self.editor.alive():
                self._dead()
            share = (self.editor.usage()[0] - used) / (time.monotonic() - start)
        self.stats["idle"] = share

    def do_disk(self, what):
        """Another program touches the file while it is open."""
        self.check()
        if self.v1:
            return
        if what == "directory":
            gone = self.path.parent.with_name("gone")
            self.path.parent.rename(gone)
            self._refused("a save while the directory was away", "x")
            gone.rename(self.path.parent)
            return
        if what == "delete":
            self.path.unlink()
        elif what == "touch":
            os.utime(self.path)
        elif what == "readonly":
            self.path.chmod(0o444)
        else:                       # "late:..." once more when the question stands: see _answered
            self._other(THEIRS)
            if what == "both":
                self.path.chmod(0o444)
        self.conflict = what

    def _other(self, data):
        """Another program's version takes the name."""
        other = self.path.with_name("other")
        other.write_bytes(data)
        other.rename(self.path)

    # -- questions ----------------------------------------------------------------------

    def _facts(self):
        """What the editor may compare. A chmod to the same mode also counts as a change."""
        changed = self.path.stat().st_ctime_ns if self.path.exists() else None
        return self._identity(), self._protected(), changed

    def do_other(self, what):
        """Another program changes the file, whether a question stands or not."""
        self._drain()
        time.sleep(.02)                     # a later time stamp than our own save: they step by a tick, at most 10 ms (P, HZ >= 100)
        self.others += 1
        letters = THEIRS + b"%d\n" % self.others
        old = self.path.read_bytes() if self.path.exists() else None
        if what == "readonly" and old is not None:
            self.path.chmod(0o444)
        elif what == "delete" and old is not None:
            self.path.unlink()
        elif what == "replace" or old is None:
            self._other(letters)
        else:                               # in place, as a shell's > and >> do
            mode = self.path.stat().st_mode & 0o777
            self.path.chmod(0o600)
            with self.path.open("ab" if what == "append" else "r+b") as f:
                if what == "rewrite":
                    f.write(bytes(b ^ 1 if b > 32 else b for b in old[:4096]) or letters)
                elif what == "cut":
                    f.truncate(len(old) // 2)
                    f.seek(0, os.SEEK_END)
                    f.write(b"!")
                else:
                    f.write(letters)
            self.path.chmod(mode)
        self.conflict = what

    def do_ask(self, how):
        """Asks for a save that needs an answer, or to close over unsaved text."""
        if not self.focused:
            self.do_focus(True)
        if how in ("quit", "button"):
            if self.model.unknown_caret():
                self.probe()
            self.model.insert("q", time.monotonic())
            self._sent("q")
            what, row = "close", "Ctrl+Enter discards"
        elif self.conflict in (None, "touch") and not self._protected():
            return self.check()
        else:
            what, row = "replace", "Ctrl+Enter replaces it"
        self._drain()
        before = self._facts()
        if how == "button":
            self.editor.ask_close()
        elif how == "held-save":
            self.editor.hold("ctrl", True)
            self.editor.hold("s", True)
            time.sleep(.9)                  # the server repeats a key after 660 ms
            self.editor.hold("s", False)
            self.editor.hold("ctrl", False)
        else:
            self.editor.key("ctrl+q" if how == "quit" else "ctrl+s", 5 if how == "saves" else 1)
        self.model.maybe_seal()
        self.stats["questions"] += 1
        self.owed = True
        self._drain()
        if not self.editor.alive():
            self._reports()
            raise Failure("lost-text", f"{how} ended the editor without an answer")
        if self._facts() != before:
            raise Failure("overwrote", f"{how} wrote without an answer ({self.conflict})")
        self._says(row)
        self.standing, self.about, self.sure = what, before, True

    def do_answer(self):
        """ANSWER counts for the question that stands, if the file is still as it was then."""
        if not self.focused:
            self.do_focus(True)
        self._drain()
        what, self.standing = self.standing, None
        sure = self.sure and self._roomy()
        facts = self._facts()
        self._send(self.editor.key, ANSWER)
        if what == "close":
            return self._left(facts, sure)
        due = what == "replace" and facts == self.about
        self.owed = True
        self._drain()
        if not self.editor.alive():
            self._dead()
        if self._facts() == facts:
            if due and sure:
                raise Failure("no-answer", f"{ANSWER} did not replace the file ({self.conflict})")
            if what and not due and sure:
                self.stats["stale"] += 1
                self._says("nothing replaced", "nothing written")
            else:
                self.stats["either" if due else "nothing"] += 1
                self._says("Ctrl+Enter", absent=True) if sure else None
            return
        if not due:
            raise Failure("overwrote", f"{ANSWER} wrote though " + (
                f"the file had changed since the question ({self.conflict})" if what else "no question stood"))
        data = self.path.read_bytes()
        if not self.model.saved(data):
            self._wrong(data)
        self.conflict = None
        self.stats["replaced"] += 1

    def _left(self, facts, sure):
        """The answer to the question about closing: the text goes, the file stays as it was."""
        code = self._ends()
        if code is None:
            if sure:
                raise Failure("no-answer", f"{ANSWER} did not close the editor")
            self.stats["either"] += 1
            return
        if code:
            self._dead()
        self._reports()
        if self._facts() != facts:
            raise Failure("overwrote", "closing without saving wrote the file")
        self.stats["left"] += 1
        self.conflict, self.owed, self.size = None, False, tuple(self.editor.size)
        self._launch()

    def _roomy(self):
        """Whether the row has room for every question. One that is cut cannot be answered."""
        return self.size[0] >= READABLE[0] and self.size[1] >= READABLE[1]

    def _says(self, *parts, absent=False):
        """The status row holds one of `parts`, or none of them."""
        screen = self.editor.server.root.get_geometry()
        if not self._roomy() or self.size[0] > screen.width or self.size[1] > screen.height:    # it cannot be read
            return
        if not self._until(lambda: any(part in self.screen.status() for part in parts) != absent)[0]:
            raise Failure("status", f"the row says {self.screen.status()!r}, {'still' if absent else 'not'} {parts}")

    def _refused(self, what, letter):
        """A save that cannot work: the editor lives, and later saves show that it kept the text."""
        self.model.insert(letter, time.monotonic())
        self.editor.key(letter)
        self.editor.key("ctrl+s")
        self.owed = True
        self._drain()
        if not self.editor.alive():
            self._dead()
        if self.path.exists():
            raise Failure("overwrote", f"{what} made a file")

    def do_reopen(self):
        self.check()
        if self.v1:
            return  # v1 restores its session, which this model does not follow
        self._quit()
        self._reports()
        self.focused = True
        self.size = tuple(self.editor.size)
        self._launch()

    def do_close_save(self):
        """Save, and close at once: the file must hold the old text or the new one."""
        old = self.path.read_bytes() if self.path.exists() else None
        if self.model.unknown_caret():
            self.probe()
        self.editor.key("ctrl+s")
        self.editor.ask_close()
        code = self._ends()
        if code is None:
            return  # refused, because the text was not saved yet: the usual end follows
        now = self.path.read_bytes() if self.path.exists() else b""
        if code:
            self._dead()
        if not self.model.matches(now):
            raise Failure("lost-text", "closed after a save without a refusal, but " + (
                "the file still holds the old text" if now == old else
                difference(self.model.best().text, now)))

    def do_close_dirty(self):
        """The first request to close with unsaved text must be refused, by key and by button."""
        if self.v1:
            return  # v1 keeps the unsaved text for its next start
        self.probe() if self.model.unknown_caret() else None
        for ask in (lambda: self.editor.key("ctrl+q"), self.editor.ask_close):
            self.model.insert("y", time.monotonic())
            self.editor.key("y")    # another key also withdraws the request before it
            ask()
            self.owed = True
            self._drain()
            if not self.editor.alive():
                raise Failure("lost-text", "the first request to close dropped unsaved text")

    def _ends(self):
        """The exit status, or None if the editor has nothing left to do and stays."""
        if self.v1:
            try:
                return self.editor.process.wait(timeout=HANG_S)
            except subprocess.TimeoutExpired:
                return None
        self._until(lambda: not self.editor.alive())
        return self.editor.process.poll()

    def _quit(self):
        self.editor.key("ctrl+q")
        code = self._ends()
        if code is None:
            raise Failure("hang", "Ctrl+Q on saved text did not end the process")
        if code:
            self._dead()
        if not self.model.matches(self.path.read_bytes()):
            raise Failure("lost-text", "after quitting: " + difference(
                self.model.best().text, self.path.read_bytes()))

    # -- judging ------------------------------------------------------------------------

    def _identity(self):
        try:
            info = self.path.stat()
            return info.st_ino, info.st_mtime_ns, info.st_size
        except FileNotFoundError:
            return None

    def _save(self, accept):
        """Ctrl+S, then the file's bytes once `accept` takes them, or those the editor left there."""
        if not self.focused:
            self.do_focus(True)
        self.standing = None        # by the letter typed before, or by this save
        if self.v1:
            return self._save_v1(accept)
        if self.conflict or self._protected():
            return self._answered(accept)
        before, read, data, shown = self._identity(), None, b"", False
        self.editor.clear_damage()

        def saved():
            nonlocal read, data, shown
            shown = shown or self.editor.wait_damage(0) is not None
            now = self._identity()
            if now is None or now == read:
                return False
            read, data = now, self.path.read_bytes()
            if now != before and self.plant.get("at") == self.step and self.plant.get("kind") in ("byte", "tear"):
                data = self._spoil(data)
                read = self._identity()
            return now != before and accept(data)

        self.editor.key("ctrl+s")
        came, waited = self._until(saved)
        if not self.editor.alive():
            self._dead()
        self.stats["slowest"] = max(self.stats["slowest"], waited)
        if not came and not shown and read == before and not accept(data):
            raise Failure("hang", "no file and no change on the screen after Ctrl+S, and nothing at work")
        return data

    def _spoil(self, data):
        """A planted fault: the file on the disk is not what the editor wrote."""
        half = len(data) // 2
        data = data[:half] + (bytes([data[half] ^ 1]) + data[half + 1:] if self.plant["kind"] == "byte" else b"")
        self.path.write_bytes(data)
        return data

    def _save_v1(self, accept):
        """v1 is never still, so this one goes by the clock. It presses again if nothing happens."""
        before = self._identity()
        self.editor.clear_damage()
        begun = time.monotonic()
        self.editor.key("ctrl+s")
        read, data, answered, changed, again = None, b"", False, begun, 0
        while True:
            now = self._identity()
            waited = time.monotonic() - begun
            answered = answered or self.editor.wait_damage(0) is not None
            if now is not None and now != read:
                read, data, changed = now, self.path.read_bytes(), time.monotonic()
                if self.plant.get("at") == self.step and self.plant.get("kind") in ("byte", "tear") and now != before:
                    data = self._spoil(data)
                    read = before = self._identity()
                    again = 9
            if read is not None and accept(data) and (now != before or waited > .4):
                self.stats["slowest"] = max(self.stats["slowest"], waited)
                time.sleep(.2)      # it takes a save at the end of another one for a conflict
                return data
            if not self.editor.alive():
                self._dead()
            if now is not None and now != before and time.monotonic() - changed > SETTLED_S and again >= 3:
                return data         # saved, and it stays wrong
            if waited > RESAVE_S * (1 + again) and again < 3:
                again += 1
                self.stats["resaved"] += 1
                self.editor.key("ctrl+s")
            if waited > HANG_S:
                if not answered and now == before:
                    raise Failure("hang", f"no file and no change on the screen {HANG_S} s after Ctrl+S")
                return data
            time.sleep(.004)

    def _protected(self):
        return not self.v1 and self.path.exists() and not self.path.stat().st_mode & 0o200

    def _answered(self, accept):
        """Ctrl+S where the editor has to ask first, and the one answer; the file's bytes at the end.
        With the conflict "late:..." the file changes once more while the question stands. Then the
        answer does nothing, the next one neither, and Ctrl+S asks again."""
        what, self.conflict = self.conflict or "protected", None
        if self._asks(what, accept):
            return self.path.read_bytes()
        if ANSWER is None:
            self.editor.key("ctrl+q")           # the text is unsaved, so this is refused as well
            self.owed = True
            self._drain()
            if not self.editor.alive():
                raise Failure("lost-text", "Ctrl+Q while a question stood dropped the text")
            self._reports()
            raise Asked
        if what.startswith("late:"):
            if what == "late:replace":
                self._other(LATER)
            elif what == "late:delete":
                self.path.unlink()
            else:
                self.path.chmod(0o444)
            before = self._identity()
            for n in ("the answer to an older question", f"a second {ANSWER}"):
                self._answer()
                if self._identity() != before:
                    raise Failure("overwrote", f"{n} wrote over a newer fact ({what})")
            self._asks(what, accept)
        before = self._identity()
        self._answer()
        now = self.path.read_bytes() if self.path.exists() else b""
        if accept(now) and self._identity() == before:  # the same bytes may have been there before
            raise Failure("wrong-text", f"{ANSWER} saved nothing ({what})")
        return now

    def _answer(self):
        """ANSWER, in a window that shows the whole question: only there it counts. The size comes back."""
        large = max(self.size[0], READABLE[0]), max(self.size[1], READABLE[1])
        self.editor.resize(*large)
        self.editor.idle()
        self._press(ANSWER)
        self.editor.resize(*self.size)
        self.editor.idle()

    def _asks(self, what, accept):
        """Ctrl+S may only ask. After a mere touch it may also save: then this is True."""
        before = self._identity()
        self._press("ctrl+s")
        if self._identity() == before:
            return False
        if what == "touch" and accept(self.path.read_bytes()):
            return True
        raise Failure("overwrote", f"Ctrl+S wrote without a question ({what})")

    def _press(self, chord):
        self.editor.key(chord)
        self.owed = True
        self._drain()
        if not self.editor.alive():
            self._dead()

    def check(self):
        self._drain()
        if self.model.unknown_caret():
            self.probe()
        self.stats["checks"] += 1
        self._answers()
        data = self._save(lambda d: bool(self.model.matches(d)))
        if not self.model.saved(data):
            self._wrong(data)
        self.stats["odd"] += min(self.model.best().odd, 1)
        self.model.states = [s.__class__(**{**s.__dict__, "odd": 0}) for s in self.model.states]
        self._reports()
        self._memory()
        self._look()

    def _wrong(self, data):
        best = self.model.best()
        note = " (a text that existed earlier in this session)" if data in self.model.seen else ""
        (self.editor.logs / "expected").write_bytes(best.text)
        (self.editor.logs / "found").write_bytes(data)
        raise Failure("wrong-text", difference(best.text, data) + note)

    def _answers(self):
        """A key must show on the screen. The key is part of the session, so the model has it."""
        if not self.focused:
            self.do_focus(True)
        if min(self.size) < 100:
            return
        self.editor.clear_damage()
        when = time.monotonic()
        self.model.insert("x", when)
        self.editor.key("x")
        if self.v1:
            took = self.editor.wait_damage(HANG_S)
        else:
            shown, took = self._until(lambda: self.editor.wait_damage(0) is not None)
            took = took if shown else None
        self.last_key = "type"
        if not self.editor.alive():
            self._dead()
        if took is None:
            raise Failure("hang", "a typed character did not change the window")
        self.stats["slowest"] = max(self.stats["slowest"], took)
        self.stats["slow"] += took > SLOW_S

    def _memory(self):
        rss = self.editor.usage()[1]
        self.stats["rss"] = max(self.stats["rss"], rss)
        text = len(self.model.best().text)
        if rss - self.first_rss > GROWTH + 8 * text:
            raise Failure("memory", f"resident memory went from {self.first_rss >> 20} to "
                                    f"{rss >> 20} MiB with a text of {text} bytes")

    def _look(self):
        """The caret is on the screen after a key that moves it, and the rows show the text."""
        if not self.focused or self.last_key not in CARET_KEYS | {"type"} or \
                self.size[0] < 300 or self.size[1] < 150 or self.size[0] > 1900 or self.size[1] > 1190:
            return
        at = self.model.best()
        if self.v1 and at.text[at.caret:at.caret + 1] > b"~":
            return  # v1 draws no caret on some characters
        if self.v1 and self.case["file"] in ("nul", "invalid"):
            return
        read = self.screen.read
        wrong = self.screen.judge(self.model.best(), self.model.wraps, self.model.tab_cols)
        self.stats["looks"] += 1
        self.stats["read"] += self.screen.read > read
        if wrong:
            raise Failure(*wrong)

    def probe(self):
        """Types a marker where the caret is, saves, and lets the model find it."""
        self._drain()
        self.probes += 1
        marker = f"zq{self.probes}j"
        texts = [s.text for s in self.model.states]
        while any(marker.encode() in t for t in texts):
            self.probes += 1
            marker = f"zq{self.probes}j"
        if not self.focused:
            self.do_focus(True)
        when = time.monotonic()
        self._sent(marker)
        data = self._save(lambda d: marker.encode() in d)
        wrong = self.model.probed(marker.encode(), data, when)
        if wrong:
            (self.editor.logs / "found").write_bytes(data)
            (self.editor.logs / "expected").write_bytes(texts[0])
            raise Failure("wrong-text", f"{wrong}; {difference(texts[0], data)}")
        self.model.saved(data)

    # -- planted faults -----------------------------------------------------------------

    def _plant(self, before):
        plant = self.plant
        if not plant or plant["at"] != self.step or not before:
            return
        pid = self.editor.process.pid
        if plant["kind"] == "hang":
            os.kill(pid, signal.SIGSTOP)
        elif plant["kind"] == "measure":
            self.editor.measured = plant["pid"]
        elif plant["kind"] == "crash":
            os.kill(pid, signal.SIGSEGV)
        elif plant["kind"] == "report":
            (self.editor.logs / "sanitizer.1").write_text("==1==ERROR: AddressSanitizer: planted\n")
        elif plant["kind"] in ("hide-caret", "stale"):
            self._overlay(plant["kind"])

    def _overlay(self, kind):
        """A small window over the editor stands for pixels the editor drew wrongly."""
        box = self.screen.caret()
        if box is None:
            raise RuntimeError("no caret to plant at")
        x, y, w, h = box
        x, w = (x, 6 * w) if kind == "hide-caret" else (x - 4 * w, 2 * w)
        g = self.editor.window.get_geometry()
        other = self.editor.server.root.create_window(
            g.x + x, g.y + y, w, h, 0, self.editor.server.x.screen().root_depth,
            background_pixel=self.screen.background(), override_redirect=True)
        other.map()
        self.editor.server.x.sync()


def calibrate(server, target, *, sanitized=False, base=SCRATCH):
    """Learns the letters from a picture of a known file."""
    editor = Editor(server, target, base, sanitized=sanitized)
    try:
        path = editor.work / "letters.c"
        path.write_bytes(CHARS.encode() + b"\n\n")
        editor.start(path)
        editor.settle()
        Screen.letters[target.role] = Letters(editor, Screen(editor))
    finally:
        editor.forget()


# -- running ------------------------------------------------------------------------------------

def play(case, server, target, *, sanitized=False, keep=None, plant=None):
    """(failure or None, statistics). With `keep`, a failure's evidence is copied there."""
    run = Run(case, server, target, sanitized=sanitized, plant=plant)
    begun = time.monotonic()
    try:
        failure = run.play()
        if failure and keep:
            keep.mkdir(parents=True, exist_ok=True)
            (keep / "case.json").write_text(json.dumps(case, ensure_ascii=False, indent=1))
            (keep / "failure.txt").write_text(f"step {failure.step}: {failure}\n")
            try:
                run.editor.screenshot(keep / "screen.png")
                if getattr(run, "before", None) is not None:
                    Image.fromarray(run.before).save(keep / "before.png")
            except Exception:
                pass  # the window is gone
            for path in run.editor.logs.iterdir():
                (keep / path.name).write_bytes(path.read_bytes())
        run.stats["seconds"] = time.monotonic() - begun
        return failure, run.stats
    finally:
        run.editor.forget()


def shrink(case, fails, *, budget=80, seconds=150):
    """The shortest case found that still satisfies `fails`, by cutting steps, then their size."""
    end, runs = time.monotonic() + seconds, 0

    def test(steps):
        nonlocal runs
        if runs >= budget or time.monotonic() > end:
            return False
        runs += 1
        return fails({**case, "steps": steps})

    steps = list(case["steps"])
    size = max(1, len(steps) // 2)
    while size:
        at, cut = 0, False
        while at < len(steps):
            less = steps[:at] + steps[at + size:]
            if test(less):
                steps, cut = less, True
            else:
                at += size
        if size == 1 and not cut:
            break
        size = max(1, size // 2) if size > 1 else 1
    changed = True
    while changed and runs < budget and time.monotonic() < end:
        changed = False
        for i, step in enumerate(steps):
            for smaller in _smaller(step):
                if test(steps[:i] + [smaller] + steps[i + 1:]):
                    steps[i], changed = smaller, True
                    break
    return {**case, "steps": steps}, runs


def _smaller(step):
    if step[0] == "type" and len(step[1]) > 1:
        half = len(step[1]) // 2
        return [["type", step[1][:half]], ["type", step[1][half:]], ["type", step[1][1:]],
                ["type", step[1][:-1]]]
    if step[0] == "key" and step[2] > 1:
        return [["key", step[1], n] for n in dict.fromkeys([1, step[2] // 2, step[2] - 1])]
    return []


def _worker(job):
    options, seeds = job
    die_with_parent()
    signal.signal(signal.SIGTERM, lambda *_: sys.exit(3))
    target = target_for(options["role"], options["exe"])
    base = SCRATCH / f"w{os.getpid()}"
    server = Server(base, offset=(os.getpid() * 7) % 60)
    results = []

    def fails_as(kind):
        def fails(case):
            try:
                found, _ = play(case, server, target, sanitized=options["sanitized"])
            except Exception:
                return False    # the harness broke on this cut; it says nothing
            return found is not None and found.kind == kind
        return fails

    try:
        calibrate(server, target, sanitized=options["sanitized"])
        for seed in seeds:
            if time.monotonic() > options["end"]:
                break
            case = make(seed, files=options["files"], mode=options["mode"])
            keep = Path(options["out"]) / f"seed-{seed}"
            try:
                failure, stats = play(case, server, target, sanitized=options["sanitized"], keep=keep)
            except Exception:
                results.append((seed, "harness", traceback.format_exc(), {}))
                continue
            if failure and options["shrink"]:
                full, fails = failure, fails_as(failure.kind)
                again = fails(case)
                stats["replays"] = again
                if again:
                    small, _ = shrink(case, fails, seconds=options["shrink"])
                    failure, _ = play(small, server, target, sanitized=options["sanitized"],
                                      keep=keep / "small")
                    failure = failure or full
            results.append((seed, failure.kind if failure else None, str(failure) if failure else "", stats))
            print(f"seed {seed} {case['mode']}/{case['file']}: "
                  f"{failure or 'ok'} {stats.get('seconds', 0):.1f} s"[:400], flush=True)
    finally:
        server.close()
    signal.signal(signal.SIGTERM, signal.SIG_DFL)
    return results


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("action", choices=["run", "replay", "shrink"])
    parser.add_argument("cases", nargs="*")
    parser.add_argument("--exe", required=True)
    parser.add_argument("--role", choices=["v1", "v2"], default="v2")
    parser.add_argument("--sanitized", action="store_true")
    parser.add_argument("--seeds", default="0:20", help="first:last+1, or a list: 3,17,20")
    parser.add_argument("--jobs", type=int, default=2)
    parser.add_argument("--seconds", type=float, default=600)
    parser.add_argument("--files", type=lambda s: s.split(","))
    parser.add_argument("--mode", choices=list(TABLES))
    parser.add_argument("--shrink", type=float, default=150, help="seconds per failure, 0 for none")
    parser.add_argument("--out", default="build/drive")
    parser.add_argument("--json", type=Path, help="write [[seed, kind or null, text, statistics], ...] here (lane.py)")
    args = parser.parse_intermixed_args()
    SCRATCH.mkdir(mode=0o700, exist_ok=True)
    options = {"exe": args.exe, "role": args.role, "sanitized": args.sanitized, "files": args.files,
               "mode": args.mode, "shrink": args.shrink, "out": args.out,
               "end": time.monotonic() + args.seconds}
    if args.action != "run":
        target = target_for(args.role, args.exe)
        server = Server(SCRATCH / f"w{os.getpid()}", offset=os.getpid() * 7 % 60)
        status = 0
        try:
            calibrate(server, target, sanitized=args.sanitized)
            for path in args.cases:
                case = json.loads(Path(path).read_text())
                failure, stats = play(case, server, target, sanitized=args.sanitized,
                                      keep=Path(args.out) / "replay")
                print(path, failure or "ok", stats)
                if failure and args.action == "shrink":
                    small, runs = shrink(case, lambda c: (play(c, server, target,
                                         sanitized=args.sanitized)[0] or failure.__class__("", "")).kind == failure.kind)
                    print(json.dumps(small, ensure_ascii=False), f"after {runs} runs")
                status |= failure is not None
        finally:
            server.close()
        return int(status)
    if ":" in args.seeds:
        seeds = range(*map(int, args.seeds.split(":")))
    else:
        seeds = [int(seed) for seed in args.seeds.split(",")]
    jobs = [(options, seeds[i::args.jobs]) for i in range(args.jobs)]
    with multiprocessing.get_context("spawn").Pool(args.jobs) as pool:
        results = [r for part in pool.map(_worker, jobs, chunksize=1) for r in part]
    if args.json:
        args.json.write_text(json.dumps(results))
    if len(results) < len(seeds):
        print(f"\nthe time was up: {len(seeds) - len(results)} of {len(seeds)} sessions were not played")
    done = [r for r in results if r[1] != "harness"]
    failed = [r for r in done if r[1]]
    total = {k: sum(r[3].get(k, 0) for r in done)
             for k in ("events", "checks", "slow", "odd", "resaved", "asked", "looks", "read",
                       "questions", "replaced", "left", "nothing", "stale", "either")}
    print(f"\n{len(done)} sessions, {total['events']} events, {total['checks']} checks, "
          f"{total['looks']} pictures judged and {total['read']} of them read; "
          f"{len(failed)} failed; slow answers {total['slow']}, "
          f"slowest {max((r[3].get('slowest', 0) for r in done), default=0):.2f} s, "
          f"undo groups against the clock {total['odd']}, saves pressed again {total['resaved']}, "
          f"ended at a question {total['asked']}, "
          f"{total['questions']} questions: {ANSWER} replaced {total['replaced']}, closed {total['left']}, "
          f"was refused after a new change {total['stale']}, rightly did nothing {total['nothing']}, "
          f"found it perhaps withdrawn {total['either']}, "
          f"largest {max((r[3].get('rss', 0) for r in done), default=0) >> 20} MiB")
    for seed, kind, text, _ in failed:
        print(f"  seed {seed}: {text[:300]}")
    harness = [r for r in results if r[1] == "harness"]
    for seed, _, text, _ in harness:
        print(f"  seed {seed}: HARNESS {text}")
    return 2 if harness else int(bool(failed))


if __name__ == "__main__":
    sys.exit(reported(main))
