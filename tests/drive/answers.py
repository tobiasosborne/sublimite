"""Scenarios that try to lose text or another program's version through the answer to a question,
and through links and full disks. edge.py runs them; questions.py has the rule and the simple cases.

The status row is read from the screen, so each step knows which question a person would see.
"""

from contextlib import contextmanager
import ctypes
from itertools import cycle
import os
from pathlib import Path
import random
import signal
import time

from Xlib import X

from attack import ANSWER
from drive import DriveError
from questions import KINDS, TINY, Text, Wrong, away, grabbed, left, need, over
from screen import Screen

HOWS = (*KINDS, "close")        # what a question can be about
REPLACE, DISCARD, NOTHING = "Ctrl+Enter replaces it", "Ctrl+Enter discards", "Ctrl+S asks again"
HUMAN_S = .2    # (E) a person's quickest reaction to a sight; to read a question takes longer


def status(editor):
    return Screen(editor).status()


def says(editor, *parts):
    """Waits until the status row holds one of `parts`; the row. A question is then left on the screen
    for as long as a person needs at least, and until the editor has nothing left to do. The screen has
    the picture before the editor hears of it, and only a key after that is an answer (v2-34a)."""
    row = ""

    def said():
        nonlocal row
        row = status(editor)
        return any(part in row for part in parts)

    need(editor.comes(lambda: editor.alive() and said()), f"the status row says {row!r}, not {' or '.join(parts)!r}")
    if "Ctrl+Enter" in row:
        time.sleep(HUMAN_S)
        editor.idle()
    return row


def asks(editor, t, how):
    """Up to a question that is on the screen: about the file, or about closing."""
    if how == "close":
        t.type()
        t.before = t.path.read_bytes()
        t.press("ctrl+q")
        t.kept("Ctrl+Q")
        says(editor, DISCARD)
    else:
        t.ask(how)
        says(editor, REPLACE)


def settled(editor, t, how, after):
    """The question was not answered, still stands, and a fresh ANSWER answers it."""
    editor.idle()
    t.kept(after)
    says(editor, DISCARD if how == "close" else REPLACE)
    left(editor, f" after {after}") if how == "close" else t.answer(f" after {after}")


def pressed(editor, chord):
    """Presses `chord`; what the status row showed at that moment. The server serves nobody else
    from the picture to the key, so nothing can come between them."""
    editor.server.x.grab_server()
    try:
        row = status(editor)
        editor.key(chord)
    finally:
        editor.server.x.ungrab_server()
        editor.server.x.sync()
    return row


def too_early(editor, act, seen=lambda: None):
    """After `act`, ANSWER is pressed again and again until the question is on the screen: that is, once
    before each step the screen takes. None of them may count. The number of them, and the row at the
    one that ended the editor or changed the file, or None. Then `seen()` was done with the question on the
    screen, before the server took anything from an editor that has just heard of it.

    The server and the editor take turns here. While the editor runs, the server keeps what it asks for;
    then the editor stands still, as on a crowded machine, and the server does all that waits and takes
    the key first. So the key is always there before the editor hears that a picture is on the screen."""
    x, path = editor.server.x, Path(editor.process.args[-1])
    before, rows = path.read_bytes(), []
    x.grab_server()
    try:
        act()
        for _ in range(100):                # (E) the question came after 1 or 2 (M)
            editor.idle()
            if not editor.alive() or path.read_bytes() != before:
                return len(rows), rows[-1]
            row = status(editor)
            if "Ctrl+Enter" in row:
                seen()
                return len(rows), None
            editor.process.send_signal(signal.SIGSTOP)
            rows.append(row)
            editor.key(ANSWER)
            x.ungrab_server()
            editor.idle()
            x.grab_server()
            x.sync()
            editor.process.send_signal(signal.SIGCONT)
        raise Wrong(f"the question does not come: {rows[-1]!r}")
    finally:
        x.ungrab_server()
        x.sync()
        editor.process.send_signal(signal.SIGCONT)


# -- the key -------------------------------------------------------------------------------------

def other_window(editor):
    root = editor.server.root
    other = root.create_window(1300, 20, 200, 60, 0, editor.server.x.screen().root_depth,
                               background_pixel=0x808080, override_redirect=True, event_mask=X.KeyPressMask)
    other.map()
    editor.server.x.sync()
    return other


def to(editor, window, revert=X.RevertToParent):
    editor.server.x.set_input_focus(window, revert, X.CurrentTime)
    editor.server.x.sync()
    time.sleep(.03)


def down(editor):
    mod, name = ANSWER.split("+")
    editor.hold(mod, True)
    editor.hold(name, True)
    editor.server.x.sync()


def up(editor):
    mod, name = ANSWER.split("+")
    editor.hold(name, False)
    editor.hold(mod, False)
    editor.server.x.sync()


def focus_comes(editor):
    """ANSWER is held in another window when the focus comes here."""
    other = other_window(editor)
    to(editor, other)
    down(editor)
    time.sleep(.1)
    to(editor, editor.window)
    other.destroy()


def window_closes(editor):
    """ANSWER closes a dialog in front, and the focus falls back here with the key still down."""
    other = other_window(editor)
    to(editor, other, X.RevertToPointerRoot)
    editor.move(400, 300)
    down(editor)
    other.destroy()
    editor.server.x.sync()
    to(editor, editor.window)


def focus_flickers(editor):
    """Pressed elsewhere; the focus comes, goes and comes while it is down."""
    other = other_window(editor)
    to(editor, other)
    down(editor)
    for _ in range(4):
        to(editor, editor.window)
        to(editor, other)
    to(editor, editor.window)
    other.destroy()


def grab_ends(editor):
    """Pressed while another program has the keyboard, and still down when it lets go."""
    editor.server.root.grab_keyboard(False, X.GrabModeAsync, X.GrabModeAsync, X.CurrentTime)
    down(editor)
    time.sleep(.1)
    editor.server.x.ungrab_keyboard(X.CurrentTime)
    editor.server.x.sync()


def pointer_brings_it(editor):
    """The focus follows the pointer, which comes in while ANSWER is down."""
    editor.server.x.set_input_focus(X.PointerRoot, X.RevertToPointerRoot, X.CurrentTime)
    editor.move(1500, 1100)
    editor.server.x.sync()
    time.sleep(.03)
    down(editor)
    editor.move(400, 300)
    editor.server.x.sync()


ARRIVALS = (focus_comes, window_closes, focus_flickers, grab_ends, pointer_brings_it)


def key_was_down(editor):
    """ANSWER went down somewhere else: it answers nothing here until it is released and pressed anew."""
    for arrive, how in zip(ARRIVALS, cycle(HOWS)):      # how the key comes and what is asked are independent
        t = Text(editor, "held.c", mode=KINDS.get(how))
        asks(editor, t, how)
        arrive(editor)
        time.sleep(1.1)             # the server's repeats begin after 0.66 s (P, its default)
        what = f"{how}: {arrive.__name__}"
        t.kept(f"{what}: the key that was down before")
        up(editor)
        to(editor, editor.window)
        settled(editor, t, how, what)
        over(editor)
    return None, []


def fresh_works(editor):
    """What passes by before a fresh ANSWER must not make the editor deaf to it."""
    def pointer_out(e):
        e.move(1600, 1100)
        e.server.x.sync()
        time.sleep(.05)
        e.move(300, 200)

    passing = {"the focus away and back": away, "a keyboard grab": grabbed, "the pointer out and in": pointer_out}
    for (name, act), how in zip(passing.items(), HOWS):
        t = Text(editor, "fresh.c", mode=KINDS.get(how))
        asks(editor, t, how)
        act(editor)
        settled(editor, t, how, name)
        over(editor)
    return None, []


def right_behind(editor):
    """ANSWER before each step up to the question, and at random distances behind the request. It may
    count only if the question was on the screen when the server took the key."""
    r, unseen, note = random.Random(4), [], []
    for how in HOWS:
        request = "ctrl+q" if how == "close" else "ctrl+s"

        def begin():
            t = Text(editor, "behind.c", mode=KINDS.get(how))
            t.due(how) if how != "close" else t.type()
            t.before = t.path.read_bytes()
            editor.idle()
            return t

        t = begin()
        steps, row = too_early(editor, lambda: editor.key(request))
        if row is None:
            settled(editor, t, how, f"{steps} early presses ({how})")
        else:
            unseen.append(f"{how}, press {steps}, the row said {row!r}")
        over(editor)
        taken = []
        for _ in range(8):
            t, gap = begin(), r.uniform(0, .05)
            editor.key(request)
            time.sleep(gap)
            row = pressed(editor, ANSWER)
            editor.idle()
            if not editor.alive() if how == "close" else t.path.read_bytes() != t.before:
                taken.append(gap)
                if "Ctrl+Enter" not in row:
                    unseen.append(f"{how}, {gap * 1000:.1f} ms, the row said {row!r}")
            over(editor)
        note.append(f"{how}: {steps} early presses, {len(taken)} of 8 later ones taken")
    return "ANSWER counted before the question was on the screen: " + "; ".join(unseen) if unseen else None, note


# -- windows that do not show the question ---------------------------------------------------------

def unseen_question(editor):
    """A question counts only once a mapped window has shown its whole text. Unmapping and a new size
    take that back until the next picture. A covered window is accepted as it is."""
    wrong, sizes = [], []

    def begin():
        t = Text(editor)
        t.type()
        t.before = t.path.read_bytes()
        editor.idle()

    def back(how):
        """The window comes back, and ANSWER is pressed until the question shows, and once more at that
        moment. The editor cannot know yet that this one came after the picture, so it may count or not.
        If not, the question still stands, and the next one, a person's time later, has to count."""
        def comes():
            editor.window.map()
            editor.focus(True)

        steps, row = too_early(editor, comes, lambda: editor.key(ANSWER))
        if row is None:
            code = editor.ends()
            need(code in (None, 0), f"ANSWER after the window came back ({how}) ended it with status {code}")
            if code is None:
                says(editor, DISCARD)
                left(editor, f" a person's time after the window came back ({how})")
        else:
            wrong.append(f"{how}: ANSWER counted as the window came back, at press {steps}, when the row said {row!r}")

    begin()
    editor.window.unmap()
    editor.server.x.sync()
    editor.ask_close()
    editor.idle()
    need(editor.alive(), "a close request to a minimised window dropped the text")
    back("asked while minimised")
    begin()
    editor.key("ctrl+q")
    editor.window.unmap()
    editor.idle()
    back("minimised right after the request")
    for size, first in zip(TINY, cycle(("small", "asked"))):    # and which comes first
        begin()
        for act in (first, "asked" if first == "small" else "small"):
            editor.resize(*size) if act == "small" else editor.key("ctrl+q")
            editor.idle()
        need(editor.alive(), f"{size}: one Ctrl+Q dropped the text")
        editor.key(ANSWER)
        if editor.ends() is not None:
            sizes.append(f"{size[0]}x{size[1]} ({first} first)")
            continue
        editor.resize(900, 500)
        says(editor, DISCARD)
        left(editor, f" after {size} became large")
    if sizes:
        wrong.append("ANSWER counted where the question does not fit: " + ", ".join(sizes))
    return "; ".join(wrong) or None, []


# -- news between the question and the answer ------------------------------------------------------

def news(editor):
    """The file becomes something else after the question. ANSWER must replace nothing and say so,
    must not count again, and Ctrl+S asks anew."""
    keep = b"a file of somebody else\n"

    def again(t):
        t.other()

    def in_place(t):
        t.other(in_place=True)

    def protected(t):
        t.path.chmod(0o444)

    def deleted(t):
        t.path.unlink()

    def directory(t):
        t.path.unlink()
        t.path.mkdir()

    def pipe(t):
        t.path.unlink()
        os.mkfifo(t.path)

    def link(t):
        t.path.unlink()
        t.path.with_name("somebody").write_bytes(keep)
        t.path.symlink_to("somebody")

    def dangling(t):
        t.path.unlink()
        t.path.symlink_to("nowhere")

    for how, mode in KINDS.items():
        for change in (again, in_place, protected, deleted, directory, pipe, link, dangling):
            if how == "protected" and change in (protected, in_place):
                continue
            t = Text(editor, "news.c", mode=mode)
            asks(editor, t, how)
            change(t)
            was = os.lstat(t.path) if os.path.lexists(t.path) else None
            what = f"{how}, then {change.__name__}"
            for _ in range(2):
                t.press(ANSWER)
                need(editor.alive(), f"{what}: {ANSWER} ended the editor")
                now = os.lstat(t.path) if os.path.lexists(t.path) else None
                need((was is None and now is None) or was and now and
                     (was.st_ino, was.st_size, was.st_mtime_ns) == (now.st_ino, now.st_size, now.st_mtime_ns),
                     f"{what}: {ANSWER} replaced what came after the question")
            regular = change in (again, in_place, protected, deleted)
            says(editor, NOTHING if regular else "No longer a regular file")
            t.press("ctrl+q")
            need(editor.alive(), f"{what}: the text counts as saved")
            says(editor, DISCARD)
            t.press("ctrl+s")
            says(editor, REPLACE if regular else "No longer a regular file")
            if regular:
                t.answer(f" after {what}")
            else:
                t.press(ANSWER)
                need(not t.path.is_file() or t.path.is_symlink(), f"{what}: it was replaced in the end")
                need(not t.path.with_name("nowhere").exists(), f"{what}: a file was made at the end of the link")
                if change is link:
                    need(t.path.with_name("somebody").read_bytes() == keep, f"{what}: the other file was written")
                t.path.rmdir() if change is directory else t.path.unlink()
                t.press("ctrl+s")           # and with the name free again the text can be saved
                need(not os.path.lexists(t.path), f"{what} was gone: Ctrl+S did not ask")
                says(editor, REPLACE)
                t.answer(f" after {what} was gone")
            over(editor)
    return None, []


def mixed_requests(editor):
    """Random saves, closes, answers, edits and other programs, 30 rounds. Before each ANSWER the
    status row is read; what the row says decides what may happen."""
    r = random.Random(5)
    done, answers = 0, {"replaced": 0, "left": 0, "nothing": 0, "news": 0}
    for n in range(30):
        t = Text(editor, f"mixed{n % 3}.c", mode=r.choice([None, None, 0o444]))
        trail, asked = [], set()        # the texts at the requests to close
        for _ in range(r.randint(4, 30)):
            done += 1
            act = r.choice(["type", "type", "ctrl+s", "ctrl+s", "ctrl+q", "close", "other", "mode", "delete", "Escape",
                            "answer", "answer", "answer", "news"])
            trail.append(act)
            asked |= {t.ours()} if act in ("close", "ctrl+q") else set()
            if act == "type":
                t.type(r.choice("abc"))
            elif act in ("ctrl+s", "ctrl+q", "Escape"):
                editor.key(act, r.choice([1, 1, 2]))
            elif act == "close":
                editor.ask_close()
            elif act == "other":
                t.other(in_place=r.random() < .3 and t.path.exists() and os.access(t.path, os.W_OK))
            elif act == "mode" and t.path.exists():
                t.path.chmod(r.choice([0o444, 0o644]))
            elif act == "delete" and t.path.exists():
                t.path.unlink()
            elif act in ("answer", "news"):
                editor.idle()
                if not editor.alive():
                    break
                row, before = status(editor), t.path.read_bytes() if t.path.exists() else None
                if act == "news":
                    t.other()
                    before = t.theirs
                t.press(ANSWER)
                now, where = t.path.read_bytes() if t.path.exists() else None, f"after {trail}, the row said {row!r}"
                if DISCARD in row:
                    need(not editor.alive(), f"{ANSWER} did not close {where}")
                    need(now == before, f"closing wrote the file {where}")
                    answers["left"] += 1
                elif REPLACE in row and act == "answer":
                    # The row can be older than the last change of the file; then nothing may be written.
                    need(editor.alive() and now in (before, t.ours()), f"wrong bytes {where}: {now!r}")
                    answers["replaced" if now == t.ours() else "news"] += 1
                else:
                    need(editor.alive(), f"{ANSWER} without a question closed the editor {where}")
                    need(now == before, f"{ANSWER} wrote the file {where}")
                    answers["news" if act == "news" else "nothing"] += 1
            time.sleep(r.choice([0, 0, .003, .01, .03, .15]))
            if not editor.alive():
                break
        editor.idle()
        if editor.alive():
            editor.key("Escape")
            t.type("z")                 # unsaved for certain, and no question stands
            editor.idle()               # what the row said before is gone
            t.before = t.path.read_bytes() if t.path.exists() else None
            t.press("ctrl+s")
            if REPLACE in says(editor, "Saved", REPLACE):
                t.press(ANSWER)
                says(editor, "Saved")
            need(t.path.read_bytes() == t.ours(), f"the text is not whole after {trail}: {t.path.read_bytes()!r}")
            editor.key("ctrl+q")
            need(editor.ends() == 0, f"Ctrl+Q on saved text did not end it after {trail}")
        else:
            # By an answer to the question about closing, or by a close when the text was saved.
            need(editor.process.wait() == 0, f"it ended with an error after {trail}")
            changed = t.others or "mode" in trail or "delete" in trail      # after a save, so the file does not tell
            need(trail[-1] in ("answer", "news") or changed or t.text in asked or
                 t.path.exists() and t.path.read_bytes() in asked, f"it ended with unsaved text after {trail}")
    return None, [f"30 rounds, {done} acts, answers {answers}"]


# -- links -----------------------------------------------------------------------------------------

def links(editor):
    """Names that are links: a save keeps the link and writes only the file it led to."""
    note, work = [], editor.sandbox.root.parent / "links"     # the sandbox itself takes no links
    work.mkdir(mode=0o700)

    def begin(path, letters="x"):
        need(editor.start(path) is not None, f"it did not start on {path.name}")
        editor.type(letters)
        editor.idle()

    def save(chord="ctrl+s"):
        editor.key(chord)
        editor.idle()

    real, name = work / "real.c", work / "name.c"
    real.write_bytes(b"real\n")
    name.symlink_to("real.c")
    begin(name)
    save()
    need(name.is_symlink() and os.readlink(name) == "real.c", "the link was replaced by a file")
    need(real.read_bytes() == b"xreal\n", f"the file behind the link holds {real.read_bytes()!r}")
    other = work / "other.c"                # the link leads somewhere else now
    other.write_bytes(b"other\n")
    name.unlink()
    name.symlink_to("other.c")
    editor.type("y")
    save()
    save(ANSWER)
    need(other.read_bytes() == b"other\n", "a save went into a file that was never opened")
    note.append(f"link turned elsewhere: the first file holds {real.read_bytes()!r}")
    need(editor.alive(), "it ended")
    over(editor)

    for kind, target in (("dangling", "nowhere"), ("loop", "loop.c"), ("two-link loop", "back.c")):
        path = work / "loop.c"
        path.unlink(missing_ok=True)
        path.symlink_to(target)
        if target == "back.c":
            (work / "back.c").symlink_to("loop.c")
        begin(path, "text")
        row = status(editor)
        save()
        need(editor.alive() and path.is_symlink() and os.readlink(path) == target, f"{kind}: the link was replaced")
        need(not (work / "nowhere").exists(), f"{kind}: a file was made where the link leads")
        after = status(editor)
        editor.key("ctrl+q")
        says(editor, DISCARD)
        note.append(f"{kind}: {row!r}, then {after!r}")
        left(editor, f" with a {kind} link")

    inside = work / "dir1"
    inside.mkdir(mode=0o700)
    (work / "dir2").mkdir(mode=0o700)
    for d in ("dir1", "dir2"):
        (work / d / "f.c").write_bytes(d.encode())
    (work / "dir").symlink_to("dir1")       # a directory on the way is a link, and is turned
    begin(work / "dir" / "f.c")
    (work / "dir").unlink()
    (work / "dir").symlink_to("dir2")
    save()
    need((work / "dir2" / "f.c").read_bytes() == b"dir2", "a save went through a turned directory link")
    note.append(f"directory link turned: the opened file holds {(inside / 'f.c').read_bytes()!r}")
    over(editor)

    one, two = work / "one.c", work / "two.c"
    one.write_bytes(b"hard\n")
    one.chmod(0o640)
    os.link(one, two)
    begin(one)
    save()
    row = status(editor)
    need(one.read_bytes() == b"xhard\n", "a hard link was not saved")
    need(two.read_bytes() in (b"hard\n", b"xhard\n"), f"the other name holds {two.read_bytes()!r}")
    need(one.stat().st_mode & 0o777 == 0o640, "the mode changed")
    note.append(f"hard link: {'still one file' if one.samefile(two) else 'the other name keeps the old text'}, {row!r}")
    two.write_bytes(b"changed through the other name\n")
    editor.type("y")
    save()
    if one.samefile(two):
        need(one.read_bytes() == b"changed through the other name\n", "a change through the other name was replaced")
    over(editor)
    return None, note


def link_race(editor):
    """Around the answer, another program turns the opened name into a link to a file, a link to
    nowhere, or a new file. The far file is never written and no version made later is replaced."""
    work, r = editor.sandbox.root.parent / "links", random.Random(8)
    work.mkdir(mode=0o700)
    t = Text(editor, "race.c")
    editor.sandbox.work.joinpath("race.c").rename(work / "race.c")
    over(editor)
    t.path, far, new = work / "race.c", work / "far.c", work / "turn"
    far.write_bytes(b"far\n")
    need(editor.start(t.path) is not None, "it did not start")
    landed = refused = 0
    lost = []
    for n in range(150):
        t.ask()
        says(editor, REPLACE)
        kind = n % 3
        if kind == 0:
            new.symlink_to("far.c")
        elif kind == 1:
            new.symlink_to("nowhere")
        else:
            new.write_bytes(b"later %d\n" % n)
        want = os.lstat(new).st_ino
        editor.key(ANSWER)
        if n % 10 == 0:                 # on a crowded machine too, some come after our save
            need(editor.comes(lambda: t.path.read_bytes() == t.ours()), f"round {n}: {ANSWER} did not save")
        else:
            end = time.perf_counter() + r.uniform(0, .004)
            while time.perf_counter() < end:
                pass
        before = t.path.read_bytes()
        new.rename(t.path)
        landed, refused = landed + (before == t.ours()), refused + (before != t.ours())
        editor.idle()
        need(far.read_bytes() == b"far\n", f"round {n}: a save followed the link")
        need(not (work / "nowhere").exists(), f"round {n}: a save made a file at the end of a dangling link")
        if os.lstat(t.path).st_ino != want:
            lost.append(("a link", "a dangling link", "a file")[kind])
        t.path.unlink()
        t.path.write_bytes(b"next %d\n" % n)
        editor.key("Escape")
    t.press("ctrl+s")
    says(editor, REPLACE)
    t.answer(" after 150 turns of the name")
    names = sorted(p.name for p in work.iterdir())
    need(names == ["far.c", "race.c"], f"files were left behind: {names}")
    # Between the last look at the name and the rename there is a gap that a plain rename cannot
    # close (docs/decisions/L2-1-file.md, N1), so a few in the worst milliseconds are known.
    return f"replaced what came after the question: {lost}" if len(lost) > 7 else None, [
        f"150 turns, {landed} after our save had landed, {refused} before; the known gap N1 hit {len(lost)} times {lost}"]


# -- a disk that is full -----------------------------------------------------------------------------

SMALL = 1 << 20


@contextmanager
def small_disk(base):
    """`base`/small is a tmpfs of SMALL bytes that only this process and its children see. No root
    needed: the mount lives in a user namespace. The Xvfb has to be started in here as well, or this
    process may not read its figures."""
    uid, gid, libc, small = os.getuid(), os.getgid(), ctypes.CDLL(None, use_errno=True), base / "small"
    small.mkdir(mode=0o700, parents=True)
    try:
        os.unshare(os.CLONE_NEWUSER | os.CLONE_NEWNS)
        for name, text in (("setgroups", "deny"), ("uid_map", f"{uid} {uid} 1"), ("gid_map", f"{gid} {gid} 1")):
            with open(f"/proc/self/{name}", "w") as f:
                f.write(text)
        if libc.mount(b"none", bytes(small), b"tmpfs", 0, b"size=%d,nr_inodes=60,mode=0700" % SMALL):
            raise OSError(ctypes.get_errno(), "mount")
    except OSError as error:
        raise DriveError(f"no small disk in a user namespace: {error}") from None
    try:
        yield
    finally:
        libc.umount2(bytes(small), 2)       # MNT_DETACH: the directory can go


def fill(path, spare=0):
    """Takes every free block of the disk but `spare` bytes."""
    fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
    try:
        info = os.fstatvfs(fd)
        if info.f_blocks * info.f_frsize > SMALL:   # never the machine's own
            raise DriveError(f"{path} is on a disk of {info.f_blocks * info.f_frsize >> 20} MiB, not on the small one")
        os.write(fd, bytes(max(0, info.f_bavail * info.f_bsize - spare)))
    except OSError:     # somebody else took a block meanwhile: it is full
        pass
    finally:
        os.close(fd)


def full_disk(editor):
    """The file's disk is full: the old file stays whole, the row says so, and the text is kept."""
    small, note = editor.sandbox.root.parent / "small", set()
    data = bytes(97 + i % 26 if i % 80 else 10 for i in range(200_000))
    path, filler = small / "file.c", small / "filler"

    def press(chord):
        editor.type(chord) if chord == "new" else editor.key(chord)
        editor.idle()

    def whole(want, what):
        need(editor.alive(), f"{what}: it ended")
        need(path.read_bytes() == want, f"{what}: the file is not whole, {path.stat().st_size} bytes")
        rest = sorted(p.name for p in small.iterdir() if p not in (path, filler) and not p.name.startswith("i"))
        need(not rest, f"{what}: left behind {rest}")

    for spare in (0, 4096, 100_000, 196_608, 200_704):
        filler.unlink(missing_ok=True)
        path.write_bytes(data)
        need(editor.start(path) is not None, "it did not start")
        fill(filler, spare)
        press("new")
        press("ctrl+s")
        row = says(editor, "aved")
        if "Not saved" in row or "ailed" in row:
            whole(data, f"{spare} bytes free")
            note.add(row)
            press("ctrl+q")
            says(editor, DISCARD)
            press("Escape")
            filler.unlink()
            press("ctrl+s")
            says(editor, "Saved")
            whole(b"new" + data, "after room was made")
        else:
            whole(b"new" + data, f"{spare} bytes free and {row!r}")
            note.add(f"saved with {spare} bytes free")
        over(editor)
    filler.unlink(missing_ok=True)
    path.write_bytes(data)                  # no room for another name
    need(editor.start(path) is not None, "it did not start")
    made = []
    try:
        for n in range(100):
            (small / f"i{n}").touch()
            made.append(small / f"i{n}")
    except OSError:
        pass
    press("new")
    press("ctrl+s")
    row = says(editor, "aved")
    note.add("no inodes: " + row)
    whole(b"new" + data if "Not" not in row else data, "without inodes")
    for p in made:
        p.unlink()
    press("ctrl+s")
    says(editor, "Saved")
    whole(b"new" + data, "after names were free")
    r, results = random.Random(2), {"saved": 0, "refused": 0}
    text = b"new" + data                    # the room goes while the save runs
    for n in range(20):
        press("k")
        text = text[:3 + n] + b"k" + text[3 + n:]
        old = path.read_bytes()
        editor.key("ctrl+s")
        time.sleep(r.uniform(0, .004))
        fill(filler)
        editor.idle()
        got = path.read_bytes()
        need(got in (old, text), f"round {n}: {len(got)} bytes, neither the old text nor the new")
        need("Saved" not in status(editor) or got == text, f"round {n}: it says Saved, and is not")
        results["saved" if got == text else "refused"] += 1
        filler.unlink()
        press("ctrl+s")
        need(path.read_bytes() == text, f"round {n}: not saved after room was made")
    note.add(f"the room went during a save: {results}")
    return None, sorted(note)


def full_profile(editor):
    """The disk of the editor's own data is full, the file's is not: what the editor takes can be
    saved, and what it does not take it says."""
    small, note = editor.sandbox.root.parent, []
    path = small.parent / "text.c"
    path.write_bytes(b"old\n")
    need(editor.start(path) is not None, "it did not start")

    def save(what):
        editor.key("ctrl+s")
        editor.idle()
        need(editor.alive(), f"{what}: it ended")
        row, got = says(editor, "Saved"), path.read_bytes()
        note.append(f"{what}: {row[-40:]!r}, {len(got)} bytes")
        return got

    def synced():
        """After the journal's timer: it takes the text to the disk within a second (G, v2-0fv.34)."""
        time.sleep(1.1)
        editor.idle()

    editor.type("before ")
    synced()
    need(save("with room") == b"before old\n", f"not saved with room: {path.read_bytes()!r}")
    fill(small / "filler")
    letters = "abcdefghij" * 400
    for i in range(0, len(letters), 40):
        editor.type(letters[i:i + 40])
        time.sleep(.02)
    synced()
    need(editor.alive(), "it ended on a full disk")
    row = status(editor)
    note.append(f"typed on a full disk: {row[-75:]!r}")
    got = save("full")
    taken = got.removeprefix(b"before ").removesuffix(b"old\n")
    need(got == b"before " + taken + b"old\n" and letters.encode().startswith(taken), f"neither text: {got[:60]!r}")
    if len(taken) < len(letters):
        need("was not made" in row, f"{note[-2]}, {len(taken)} of {len(letters)} letters taken: the rest dropped "
                                    "without a word")
    (small / "filler").unlink()
    synced()
    editor.type("!")
    editor.idle()
    got = save("room again")
    need(got.endswith(b"!old\n"), f"with room again a letter is not taken: {got[:60]!r}")
    note.append(f"the text at the end is {got[:20]!r}")
    return None, note


def mapping_cut(editor):
    """Another program cuts a large open file short in place. Its text cannot be shown any more; the
    editor lives, writes nothing wrong, and asks before it closes."""
    note = []
    for size in (400_000, 30_000_000):
        line = b"0123456789abcde\n"
        t = Text(editor, "large.log", data=line * (size // 16))
        t.type("mine")
        editor.idle()
        with t.path.open("r+b") as f:
            f.truncate(1000)
        t.before = t.path.read_bytes()
        t.press("ctrl+End")
        need(editor.alive(), f"{size} bytes cut short: it ended")
        t.press("ctrl+s")
        t.kept("Ctrl+S after the file was cut short")
        note.append(f"{size}: {says(editor, REPLACE)!r}, title {editor.title()!r}")
        for n in ("Ctrl+Q", "a second Ctrl+Q"):
            t.press("ctrl+q")
            t.kept(f"{n} after the file was cut short")
            says(editor, DISCARD)
        left(editor, " after the file was cut short")
        need(t.path.read_bytes() == t.before, "closing wrote the file")
    return None, note


ALL = [key_was_down, fresh_works, right_behind, unseen_question, news, mixed_requests, links, link_race,
       full_disk, full_profile, mapping_cut]
ENDED = set(ALL) - {link_race, full_disk, full_profile}
SMALL_DISK = {full_disk: "", full_profile: "small"}      # and where their sandbox lives
