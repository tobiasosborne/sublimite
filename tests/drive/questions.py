"""Scenarios for the questions v2 asks before it replaces a file or drops text, for names without a
file, and for windows that are small or resized at an awkward moment. edge.py runs them.

The rule under attack: a save that would replace another program's change or a write-protected
file, and a close with unsaved text, ask first. The key that asks can never answer: pressed again,
held or clicked twice, it only asks again. Only ANSWER does, pressed after the question is on the
screen. Escape, an edit or a caret move withdraws the question.
"""

import random
import time

from Xlib import X

from attack import ANSWER

ASKED = .35     # (E) a save of these files and its message take a few ms


class Wrong(Exception):
    pass


def need(true, what):
    if not true:
        raise Wrong(what)


class Text:
    """An open file whose text is known: letters typed in front of what was there."""

    def __init__(self, editor, name="asked.c", data=b"int a;\n", mode=None):
        self.editor, self.path, self.text = editor, editor.work / name, data
        self.typed, self.others = b"", 0
        if self.path.exists():
            self.path.unlink()
        self.path.write_bytes(data)
        if mode is not None:
            self.path.chmod(mode)
        need(editor.start(self.path) is not None, "it did not start")

    def type(self, letters="x"):
        self.editor.type(letters)
        self.typed += letters.encode()

    def ours(self):
        return self.typed + self.text

    def other(self, *, in_place=False):
        """Another program's version of the file, never the same twice."""
        self.others += 1
        self.theirs = b"version %06d of another program\n" % self.others
        if in_place:
            self.path.write_bytes(self.theirs)
        else:
            new = self.path.with_name("new version")
            new.write_bytes(self.theirs)
            new.rename(self.path)

    def due(self, how="replace"):
        """Unsaved text, and a file that a save has to ask about."""
        self.type()
        self.other() if how == "replace" else None
        time.sleep(.05)
        self.before = self.path.read_bytes()

    def ask(self, how="replace"):
        self.due(how)
        self.press("ctrl+s")
        self.kept(f"the first Ctrl+S ({how})")

    def press(self, chord):
        self.editor.key(chord)
        time.sleep(ASKED)

    def kept(self, after):
        need(self.editor.alive(), f"{after} ended the editor")
        need(self.path.read_bytes() == self.before, f"{after} replaced the file")

    def answer(self, after=""):
        self.press(ANSWER)
        need(self.path.read_bytes() == self.ours(), f"{ANSWER} did not save{after}")


def over(editor):
    editor.process.kill()
    editor.process.wait()


def left(editor, after):
    """ANSWER to the question about unsaved text ends the editor."""
    editor.key(ANSWER)
    try:
        code = editor.process.wait(3)
    except Exception:
        raise Wrong(f"{ANSWER} did not close{after}") from None
    need(code == 0, f"{ANSWER}{after} ended it with status {code}")


KINDS = {"replace": None, "protected": 0o444}


def hold(editor, chord, seconds, meanwhile=lambda: None):
    mod, name = chord.split("+")
    editor.hold(mod, True)
    editor.hold(name, True)
    time.sleep(seconds / 2)
    meanwhile()
    time.sleep(seconds / 2)
    editor.hold(name, False)
    editor.hold(mod, False)
    time.sleep(ASKED)


def away(editor):
    """The focus goes to another window and comes back, as when a dialog of another program passes."""
    editor.focus(False)
    editor.server.x.sync()
    time.sleep(.05)
    editor.focus(True)
    editor.server.x.sync()


def grabbed(editor):
    """Another program grabs the keyboard for a moment, as a screenshot tool or a menu does."""
    editor.server.root.grab_keyboard(False, X.GrabModeAsync, X.GrabModeAsync, X.CurrentTime)
    editor.server.x.sync()
    time.sleep(.05)
    editor.server.x.ungrab_keyboard(X.CurrentTime)
    editor.server.x.sync()


INTERRUPTIONS = {"nothing": lambda e: None, "the focus away and back": away, "a keyboard grab": grabbed}


def held_save(editor):
    """Ctrl+S held for 1.5 s is one request, whatever passes by, and its question still stands."""
    for how, mode in KINDS.items():
        t = Text(editor, f"{how}.c", mode=mode)
        for name, meanwhile in INTERRUPTIONS.items():
            t.due(how)
            hold(editor, "ctrl+s", 1.5, lambda: meanwhile(editor))
            t.kept(f"{how}: a held Ctrl+S, with {name},")
            t.answer(f" after a held Ctrl+S, with {name}")
        over(editor)
    return None, []


def held_quit(editor):
    """Ctrl+Q held for 1.5 s with unsaved text is one request, and its question still stands."""
    for name, meanwhile in INTERRUPTIONS.items():
        t = Text(editor)
        t.type()
        time.sleep(.1)
        hold(editor, "ctrl+q", 1.5, lambda: meanwhile(editor))
        need(editor.alive(), f"a held Ctrl+Q dropped the text, with {name}")
        left(editor, f" after a held Ctrl+Q, with {name}")
    return None, []


GAPS = [0, .002, .005, .01, .02, .05, .12, .3, 1]


def double_save(editor):
    """Two presses of Ctrl+S at any distance ask, and never answer."""
    for how, mode in KINDS.items():
        t = Text(editor, f"{how}.c", mode=mode)
        for gap in GAPS * 2:
            t.due(how)
            editor.key("ctrl+s")
            time.sleep(gap)
            t.press("ctrl+s")
            t.kept(f"{how}: a second Ctrl+S after {gap * 1000:.0f} ms")
            t.answer(f" after two Ctrl+S {gap * 1000:.0f} ms apart")
        over(editor)
    return None, []


def double_quit(editor):
    """Two requests to close, by key and by button, at any distance ask, and never answer."""
    for name, one in (("Ctrl+Q", lambda: editor.key("ctrl+q")), ("the close button", editor.ask_close)):
        for gap in GAPS:
            t = Text(editor)
            t.type()
            time.sleep(.1)
            one()
            time.sleep(gap)
            one()
            time.sleep(ASKED)
            need(editor.alive(), f"{name} twice, {gap * 1000:.0f} ms apart, dropped the text")
            left(editor, f" after {name} twice, {gap * 1000:.0f} ms apart")
    return None, []


def early_answer(editor):
    """ANSWER sent in one go with the request, and held from then on, is older than the question."""
    mod, name = ANSWER.split("+")

    def both(request):
        editor.key(request)
        editor.hold(mod, True)
        editor.hold(name, True)
        time.sleep(1.2)
        editor.hold(name, False)
        editor.hold(mod, False)
        time.sleep(ASKED)

    for how, mode in KINDS.items():
        t = Text(editor, f"{how}.c", mode=mode)
        t.due(how)
        both("ctrl+s")
        t.kept(f"{how}: {ANSWER} pressed before the question was shown, and held,")
        over(editor)
    t = Text(editor)
    t.type()
    time.sleep(.1)
    both("ctrl+q")
    need(editor.alive(), f"{ANSWER} pressed before the question was shown, and held, dropped the text")
    return None, []


def withdrawn(editor):
    """An edit, a caret move or Escape between question and ANSWER withdraws the question."""
    between = {"a letter": ["a"], "a letter and back": ["a", "BackSpace"], "undo": ["ctrl+z"],
               "undo and redo": ["ctrl+z", "ctrl+y"], "Tab": ["Tab"], "Return": ["Return"], "Delete": ["Delete"],
               "an arrow": ["Right"], "Escape": ["Escape"]}

    def play(keys):
        for key in keys:
            editor.key(key)
            time.sleep(.03)
        time.sleep(.1)
        editor.key(ANSWER)
        time.sleep(ASKED)

    for name, keys in between.items():
        for how, mode in KINDS.items():
            t = Text(editor, f"{how}.c", mode=mode)
            t.ask(how)
            play(keys)
            t.kept(f"{how}: {name}, then {ANSWER},")
            over(editor)
        t = Text(editor)
        t.type("xyz")
        t.press("ctrl+q")
        play(keys)
        need(editor.alive(), f"closing: {name}, then {ANSWER} dropped the text")
        over(editor)
    return None, []


def crossed(editor):
    """The answer goes to the question that stands, and to no other."""
    t = Text(editor)                        # asked to replace, then asked to close
    t.ask()
    t.press("ctrl+q")
    t.kept("Ctrl+Q after the question about the file")
    t.press("ctrl+s")                       # and about the file again
    t.kept("Ctrl+S after the question about closing")
    t.answer(" after three questions")
    need(editor.alive(), "the answer to the question about the file closed the editor")
    over(editor)
    t = Text(editor)                        # the last question is about closing
    t.ask()
    t.press("ctrl+q")
    left(editor, " after the questions about the file and about closing")
    need(t.path.read_bytes() == t.theirs, "the answer to the question about closing replaced the file")
    t = Text(editor)                        # answered by saving; later text needs a new question
    t.type()
    t.press("ctrl+q")
    t.press("ctrl+s")
    t.type()
    editor.ask_close()
    time.sleep(ASKED)
    need(editor.alive(), "a question answered by saving closed over later text")
    over(editor)
    t = Text(editor, "both.c", mode=0o444)  # changed and protected: two questions
    t.due()
    t.path.chmod(0o444)
    t.press("ctrl+s")
    t.kept("Ctrl+S on a changed and protected file")
    t.press(ANSWER)
    t.kept(f"one {ANSWER} on a changed and protected file")
    t.answer(" after both questions")
    need(t.path.stat().st_mode & 0o777 == 0o444, f"the mode is now {t.path.stat().st_mode & 0o777:o}")
    t.ask("protected")                      # the next save asks again
    t.path.chmod(0o644)                     # made writable meanwhile: that may count as a change
    t.press(ANSWER)
    if t.path.read_bytes() != t.ours():
        t.answer(" after the file became writable, nor a second one")
    t.path.chmod(0o444)                     # and protected again behind its back
    t.ask("protected")
    return None, []


def again_changed(editor):
    """The other program writes again after the question: 90 times, around the moment of the answer.

    Its version came after the question, so it must be on the disk in the end, however the two
    writes fall: before the save it must be refused, after it it stands.
    """
    r = random.Random(3)
    t = Text(editor)
    lost, replaced = {}, 0
    for n in range(90):
        in_place = n % 3 == 2
        t.ask()
        time.sleep(.02)
        lead = r.uniform(-.004, .012)
        if lead < 0:
            t.other(in_place=in_place)
            time.sleep(-lead)
            editor.key(ANSWER)
        else:
            editor.key(ANSWER)
            end = time.perf_counter() + lead
            while time.perf_counter() < end:
                pass
            replaced += t.path.read_bytes() == t.ours()
            t.other(in_place=in_place)
        time.sleep(.12)
        if t.path.read_bytes() != t.theirs:
            lost.setdefault("written in place" if in_place else "renamed", []).append(round(lead * 1000, 1))
        editor.key("Escape")
    need(replaced > 9, f"only {replaced} of 90 answers saved before the other program wrote")
    note = [f"90 races, {replaced} after our save had landed"]
    return f"the other program's later version is gone: {lost} (ms after the answer)" if lost else None, note


def nameless(editor):
    """Names without a file: made by Ctrl+S, not over another's file, not without the directory."""
    def begin(path):
        need(editor.start(path) is not None, "it did not start")
        editor.type("text")
        time.sleep(.1)

    def end():
        over(editor)

    def saved(path, want, chord="ctrl+s"):
        editor.key(chord)
        time.sleep(ASKED)
        return (path.read_bytes() if path.exists() else None) == want

    work = editor.work
    path = work / "new.c"
    begin(path)
    need(saved(path, b"text"), "Ctrl+S did not make the file")
    editor.type("+")
    need(saved(path, b"text+"), "the second save of a new file failed")
    path.unlink()
    editor.type("+")
    need(not saved(path, b"text++"), "a file deleted by another program came back without a question")
    need(saved(path, b"text++", ANSWER), "a deleted file could not be saved again")
    end()

    path = work / "taken.c"
    begin(path)
    path.write_bytes(b"theirs\n")
    editor.key("ctrl+s")
    editor.key("ctrl+s")
    time.sleep(ASKED)
    need(path.read_bytes() == b"theirs\n", "a file made by another program meanwhile was replaced at once")
    need(saved(path, b"text", ANSWER), f"{ANSWER} did not replace it")
    end()

    path = work / "empty.c"                 # nothing typed: closing asks nothing and makes nothing
    need(editor.start(path) is not None, "it did not start")
    editor.key("ctrl+q")
    editor.process.wait(5)
    need(not path.exists(), "closing an empty new text made a file")

    path = work / "none" / "deep.c"
    begin(path)
    need(not saved(path, b"text") and editor.alive(), "saved without a directory?")
    editor.key("ctrl+q")
    time.sleep(ASKED)
    need(editor.alive(), "the text without a directory was dropped by one Ctrl+Q")
    path.parent.mkdir(mode=0o700)
    need(saved(path, b"text"), "not saved after the directory was made")
    path.unlink()
    path.parent.rmdir()
    editor.type("!")
    need(not saved(path, b"text!") and editor.alive(), "saved without a directory?")
    editor.key("ctrl+q")
    time.sleep(ASKED)
    need(editor.alive(), "the text was dropped by one Ctrl+Q after its directory went")
    path.parent.mkdir(mode=0o700)
    need(saved(path, b"text!") or saved(path, b"text!", ANSWER), "not saved after the directory came back")
    end()

    path = work / "none" / "locked.c"       # a directory that takes no new names
    begin(path)
    path.parent.chmod(0o500)
    need(not saved(path, b"text") and editor.alive(), "saved into a read-only directory?")
    path.parent.chmod(0o700)
    need(saved(path, b"text"), "not saved after the directory became writable")
    end()

    path = work / "none"                    # a directory for a name
    need(editor.start(path) is not None, "it did not start on a directory")
    editor.type("text")
    editor.key("ctrl+s")
    time.sleep(ASKED)
    need(editor.alive() and path.is_dir(), "a directory opened as a file")
    end()
    return None, []


TINY = [(1, 1), (1, 800), (1200, 1), (30, 20), (400, 18), (400, 50), (7, 54), (120, 40)]


def tiny_saving(editor):
    """Saving, being refused and closing in windows that can show nothing, with resizes among them.
    The answer is given in a large window, where the question can be read."""
    for n, size in enumerate(TINY * 2):
        t = Text(editor, f"tiny{n}.c")
        editor.resize(*size)
        if n >= len(TINY):
            time.sleep(.1)                  # once in the middle of the resize, once after it
        t.type("abc")
        t.press("ctrl+s")
        need(t.path.read_bytes() == t.ours(), f"{size}: not saved")
        t.ask()
        editor.resize(900, 500)
        editor.resize(*size)
        t.press("ctrl+q")
        t.kept(f"{size}: Ctrl+Q")
        t.type("e")
        time.sleep(.05)
        t.press("ctrl+s")
        t.kept(f"{size}: the first Ctrl+S after a letter")
        editor.resize(900, 500)
        time.sleep(ASKED)
        t.answer(f" in a larger window after {size}")
        editor.resize(*size)
        t.type("f")
        editor.key("ctrl+s")
        editor.key("ctrl+q")
        try:
            code = editor.process.wait(5)
        except Exception:
            raise Wrong(f"{size}: Ctrl+S and Ctrl+Q did not end it in 5 s") from None
        need(code == 0 and t.path.read_bytes() == t.ours(), f"{size}: status {code}, or the text was not saved")
    return None, []


def start_resize(editor):
    """60 starts, each with resizes at other moments, some before the window is on the screen."""
    r = random.Random(11)
    editor.server.root.change_attributes(event_mask=X.SubstructureNotifyMask)
    editor.server.x.sync()
    real, painted = editor._find_window, editor._painted
    sizes = [(1, 1), (30, 20), (400, 50), (1900, 1180), (700, 500), (3000, 2000), (1, 1190)]
    ended = []

    def created():
        """The window as soon as it exists, mapped or not."""
        for child in editor.server.root.query_tree().children:
            box = child.get_geometry()
            if box.width >= 100 and box.height >= 60:
                return child
        return None

    def early():
        try:
            return created()
        except Exception:       # it vanished during the walk, or is not there yet
            return None

    try:
        for n in range(60):
            path = editor.work / f"start{n}.c"
            path.write_bytes(b"abc\n")
            editor._find_window = early if n % 2 else real
            editor._painted = lambda: True
            editor.size = r.choice(sizes)
            need(editor.start(path) is not None, f"start {n}: it ended before its window was there")
            moments = sorted(r.uniform(0, .25) for _ in range(r.choice([0, 1, 3, 12, 40])))
            begun = time.monotonic()
            for at in moments:
                time.sleep(max(0, begun + at - time.monotonic()))
                editor.resize(*r.choice(sizes))
            time.sleep(max(0, begun + .3 - time.monotonic()))
            if editor.process.poll() is not None:
                ended.append((n, editor.process.returncode))
                continue
            editor.focus(True)              # the window may not have been viewable before
            editor.type("x")
            editor.key("ctrl+s")
            end = time.monotonic() + 5
            while path.read_bytes() != b"xabc\n" and time.monotonic() < end:
                time.sleep(.01)
            need(path.read_bytes() == b"xabc\n", f"start {n}, size {editor.size}, {len(moments)} resizes: "
                                                 f"{path.read_bytes()!r} 5 s after a letter and Ctrl+S")
            editor.key("ctrl+q")
            need(editor.process.wait(5) == 0, f"start {n}: it ended with an error")
    finally:
        editor._find_window, editor._painted = real, painted
    return f"ended by itself: {ended}" if ended else None, ["60 starts"]


ALL = [held_save, held_quit, double_save, double_quit, early_answer, withdrawn, crossed, again_changed,
       nameless, tiny_saving, start_resize]
ENDED = set(ALL) - {early_answer, crossed, again_changed}
