"""Scenarios for the questions v2 asks before it replaces a file or drops text, for names without a
file, and for windows that are small or resized at an awkward moment. edge.py runs them.

The rule under attack: a save that would replace another program's change or a write-protected
file, and a close with unsaved text, ask first. A file both changed and protected gets one question.
The key that asks can never answer: pressed again, held or clicked twice, it only asks again. Only
ANSWER (Ctrl+Enter) does, with an Enter freshly pressed after the question is on the screen. An Enter
that was down when the window got the focus is not fresh until it has been released; the Ctrl may be
held. ANSWER never puts up a question: where the answered save finds a new fact, the row shows a
notice, nothing is replaced, and only Ctrl+S, Ctrl+Q or close asks again. Escape, an edit or a caret
move withdraws the question.
"""

import os
import random
import time

from Xlib import X

from attack import ANSWER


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
        """Another program's version of the file, never the same twice. False if our save took the name
        away between its open and its write: then it wrote into the old file, and nobody can help it."""
        self.others += 1
        self.theirs = b"version %06d of another program\n" % self.others
        if in_place:
            with self.path.open("wb", buffering=0) as stream:
                stream.write(self.theirs)
                return os.fstat(stream.fileno()).st_ino == self.path.stat().st_ino
        new = self.path.with_name("new version")
        new.write_bytes(self.theirs)
        new.rename(self.path)
        return True

    def due(self, how="replace"):
        """Unsaved text, and a file that a save has to ask about."""
        self.type()
        self.other() if how == "replace" else None
        self.before = self.path.read_bytes()

    def ask(self, how="replace"):
        self.due(how)
        self.press("ctrl+s")
        self.kept(f"the first Ctrl+S ({how})")

    def press(self, chord):
        self.editor.key(chord)
        self.editor.idle()

    def kept(self, after):
        need(self.editor.alive(), f"{after} ended the editor")
        need(self.path.read_bytes() == self.before, f"{after} replaced the file")

    def answer(self, after=""):
        self.press(ANSWER)
        need(self.path.read_bytes() == self.ours(), f"{ANSWER} did not save{after}")


def over(editor):
    """Ends the editor without a question. The next start is one with nothing to bring back: what a kill
    leaves is the business of make check-run and of tests/app_session_test.c."""
    editor.process.kill()
    editor.process.wait()
    (editor.sandbox.data_dir / "session.journal").unlink(missing_ok=True)


def left(editor, after):
    """ANSWER to the question about unsaved text ends the editor."""
    editor.key(ANSWER)
    code = editor.ends()
    need(code is not None, f"{ANSWER} did not close{after}")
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
    editor.idle()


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
            one()
            time.sleep(gap)
            one()
            editor.idle()
            need(editor.alive(), f"{name} twice, {gap * 1000:.0f} ms apart, dropped the text")
            left(editor, f" after {name} twice, {gap * 1000:.0f} ms apart")
    return None, []


def early_answer(editor):
    """ANSWER sent in one go with the request, and held from then on, is older than the question."""
    mod, name = ANSWER.split("+")

    def both(request):
        editor.idle()
        with editor.at_once():      # or a crowded machine shows the question before ANSWER is pressed
            editor.key(request)
            editor.hold(mod, True)
            editor.hold(name, True)
        time.sleep(1.2)
        editor.hold(name, False)
        editor.hold(mod, False)
        editor.idle()

    for how, mode in KINDS.items():
        t = Text(editor, f"{how}.c", mode=mode)
        t.due(how)
        both("ctrl+s")
        t.kept(f"{how}: {ANSWER} pressed before the question was shown, and held,")
        over(editor)
    t = Text(editor)
    t.type()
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
            editor.idle()
        editor.key(ANSWER)
        editor.idle()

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
    editor.idle()
    need(editor.alive(), "a question answered by saving closed over later text")
    over(editor)
    t = Text(editor, "both.c", mode=0o444)  # changed and protected: one question, one answer
    t.due()
    t.path.chmod(0o444)
    t.press("ctrl+s")
    t.kept("Ctrl+S on a changed and protected file")
    t.answer(" on a changed and protected file")
    need(t.path.stat().st_mode & 0o777 == 0o444, f"the mode is now {t.path.stat().st_mode & 0o777:o}")
    t.ask("protected")                      # the next save asks again
    t.path.chmod(0o644)                     # made writable meanwhile: that may count as a new fact
    t.press(ANSWER)
    if t.path.read_bytes() != t.ours():
        t.press(ANSWER)
        t.kept(f"a second {ANSWER} after the file became writable")
        t.press("ctrl+s")
        t.kept("Ctrl+S after that notice")
        t.answer(" after the notice and a new question")
    t.path.chmod(0o444)                     # and protected again behind its back
    t.ask("protected")
    return None, []


def row(editor):
    """The status row's pixels."""
    return editor.picture()[-18:]


def new_facts(editor):
    """The answered save finds a new fact: a notice, nothing replaced, and no question by ANSWER."""
    def directory(path):
        path.unlink()
        path.mkdir(mode=0o700)

    def pipe(path):
        path.unlink()
        os.mkfifo(path, 0o600)

    facts = {"changed again": None, "write-protected": lambda p: p.chmod(0o444), "deleted": lambda p: p.unlink(),
             "a directory": directory, "a pipe": pipe}

    def state(path):
        try:
            info = path.lstat()
        except FileNotFoundError:
            return None
        return info.st_ino, info.st_mode, info.st_size, info.st_mtime_ns

    for how, mode in KINDS.items():
        for name, change in facts.items():
            if how == "protected" and name == "write-protected":
                continue            # that is what the question was about
            t = Text(editor, "facts.c", mode=mode)
            t.ask(how)
            asked = row(editor)
            t.other() if change is None else change(t.path)
            fact, what = state(t.path), f"{how}, then {name}"
            t.press(ANSWER)
            need(editor.alive() and state(t.path) == fact, f"{what}: {ANSWER} replaced it")
            told = row(editor)
            need((told != asked).any(), f"{what}: the row still shows the question")
            t.press(ANSWER)
            need(editor.alive() and state(t.path) == fact, f"{what}: a second {ANSWER} replaced it")
            t.press("Escape")
            need((told != row(editor)).any(), f"{what}: the row showed no notice")
            t.press("ctrl+q")
            need(editor.alive(), f"{what}: the text counts as saved")
            if name in ("a directory", "a pipe"):       # it goes away again
                t.path.rmdir() if name == "a directory" else t.path.unlink()
                fact = state(t.path)
            t.press("ctrl+s")
            need(state(t.path) == fact, f"{what}: the next Ctrl+S did not ask")
            t.answer(f" after a new question ({what})")
            over(editor)
            t.path.unlink()
    return None, []


def held_enter(editor):
    """An Enter that is down when the window gets the focus answers only after its release. A Ctrl that
    is down does not matter."""
    mod, name = ANSWER.split("+")

    def play(what, ask, kept, answered):
        for enter in (True, False):         # Enter held as well, or Ctrl alone
            t = Text(editor, "held.c")
            ask(t)
            editor.focus(False)
            editor.server.x.sync()
            editor.hold(mod, True)
            editor.hold(name, enter)
            editor.focus(True)
            time.sleep(1.2)                 # the server repeats a held key after 0.66 s
            editor.hold(name, False)
            editor.idle()
            kept(t, f"{what}: {ANSWER} held while the window got the focus, and its release,")
            editor.hold(name, True)
            editor.hold(name, False)
            editor.hold(mod, False)
            answered(t, f" with a fresh Enter and a Ctrl held since before the focus ({what})")

    def closes(t):
        t.type()
        t.press("ctrl+q")

    def stays(t, after):
        need(editor.alive(), f"{after} dropped the text")

    def closed(t, after):
        need(editor.ends() == 0, f"it did not close{after}")

    def saved(t, after):
        need(editor.comes(lambda: t.path.read_bytes() == t.ours()), f"it did not save{after}")
        over(editor)

    play("a save", lambda t: t.ask(), lambda t, after: t.kept(after), saved)
    play("a close", closes, stays, closed)
    return None, []


def again_changed(editor):
    """The other program writes again after the question: 90 times, around the moment of the answer.

    Its version came after the question, so it must be on the disk in the end, however the two
    writes fall: before the save it must be refused, with a notice that no second answer takes for
    a question; after the save it stands.
    """
    r = random.Random(3)
    t = Text(editor)
    lost, asked, replaced, unjudged = {}, 0, 0, 0
    for n in range(90):
        in_place = n % 3 == 2
        t.ask()
        lead = r.uniform(-.004, .012)
        if lead < 0:
            stands = t.other(in_place=in_place)
            time.sleep(-lead)
            editor.key(ANSWER)
        else:
            editor.key(ANSWER)
            if n % 9 == 0:                  # on a crowded machine too, some come after our save
                need(editor.comes(lambda: t.path.read_bytes() == t.ours()), f"{ANSWER} did not save")
            else:
                end = time.perf_counter() + lead
                while time.perf_counter() < end:
                    pass
            replaced += t.path.read_bytes() == t.ours()
            stands = t.other(in_place=in_place)
        editor.idle()
        now = t.path.read_bytes()
        if not stands:
            unjudged += 1
        elif now != t.theirs:
            lost.setdefault("written in place" if in_place else "renamed", []).append(round(lead * 1000, 1))
        else:
            t.press(ANSWER)
            asked += t.path.read_bytes() != t.theirs
        editor.key("Escape")
    need(replaced > 4, f"only {replaced} of 90 answers saved before the other program wrote")
    note = [f"90 races, {replaced} after our save had landed, {unjudged} where the two writes overlapped"]
    if asked:
        return f"{asked} times {ANSWER} alone replaced the version that a save had just been refused for", note
    return f"the other program's later version is gone: {lost} (ms after the answer)" if lost else None, note


def nameless(editor):
    """Names without a file: made by Ctrl+S, not over another's file, not without the directory."""
    def begin(path):
        need(editor.start(path) is not None, "it did not start")
        editor.type("text")

    def end():
        over(editor)

    def saved(path, want, chord="ctrl+s"):
        editor.key(chord)
        editor.idle()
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
    editor.idle()
    need(path.read_bytes() == b"theirs\n", "a file made by another program meanwhile was replaced at once")
    need(saved(path, b"text", ANSWER), f"{ANSWER} did not replace it")
    end()

    path = work / "empty.c"                 # nothing typed: closing asks nothing and makes nothing
    need(editor.start(path) is not None, "it did not start")
    editor.key("ctrl+q")
    need(editor.ends() == 0, "Ctrl+Q on an empty new text did not end it")
    need(not path.exists(), "closing an empty new text made a file")

    path = work / "none" / "deep.c"
    begin(path)
    need(not saved(path, b"text") and editor.alive(), "saved without a directory?")
    editor.key("ctrl+q")
    editor.idle()
    need(editor.alive(), "the text without a directory was dropped by one Ctrl+Q")
    path.parent.mkdir(mode=0o700)
    need(saved(path, b"text"), "not saved after the directory was made")
    path.unlink()
    path.parent.rmdir()
    editor.type("!")
    need(not saved(path, b"text!") and editor.alive(), "saved without a directory?")
    editor.key("ctrl+q")
    editor.idle()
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
    editor.idle()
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
            editor.idle()                   # once in the middle of the resize, once after it
        t.type("abc")
        t.press("ctrl+s")
        need(t.path.read_bytes() == t.ours(), f"{size}: not saved")
        t.ask()
        editor.resize(900, 500)
        editor.resize(*size)
        t.press("ctrl+q")
        t.kept(f"{size}: Ctrl+Q")
        t.type("e")
        t.press("ctrl+s")
        t.kept(f"{size}: the first Ctrl+S after a letter")
        editor.resize(900, 500)
        editor.idle()
        t.answer(f" in a larger window after {size}")
        editor.resize(*size)
        t.type("f")
        editor.key("ctrl+s")
        editor.key("ctrl+q")
        code = editor.ends()
        need(code is not None, f"{size}: Ctrl+S and Ctrl+Q did not end it")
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
            editor.idle()
            if editor.process.poll() is not None:
                ended.append((n, editor.process.returncode))
                continue
            editor.focus(True)              # the window may not have been viewable before
            editor.type("x")
            editor.key("ctrl+s")
            need(editor.comes(lambda: path.read_bytes() == b"xabc\n"), f"start {n}, size {editor.size}, {len(moments)} resizes: "
                                                 f"{path.read_bytes()!r} after a letter and Ctrl+S")
            editor.key("ctrl+q")
            need(editor.ends() == 0, f"start {n}: Ctrl+Q gave status {editor.process.poll()}")
    finally:
        editor._find_window, editor._painted = real, painted
    return f"ended by itself: {ended}" if ended else None, ["60 starts"]


ALL = [held_save, held_quit, held_enter, double_save, double_quit, early_answer, withdrawn, crossed, new_facts,
       again_changed, nameless, tiny_saving, start_resize]
ENDED = set(ALL) - {early_answer, crossed, again_changed}
