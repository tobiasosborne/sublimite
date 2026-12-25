"""Scenarios that try to lose text or another program's version through the answer to a question,
and through links and full disks. edge.py runs them; questions.py has the rule and the simple cases.

The status row is read from the screen, so each step knows which question a person would see.
"""

import ctypes
import os
import random
import time

import numpy as np
from Xlib import X, error as xerror

from attack import ANSWER
from questions import ASKED, KINDS, TINY, Text, Wrong, away, grabbed, left, need, over
from screen import Screen

REPLACE, DISCARD, NOTHING = "Ctrl+Enter replaces it", "Ctrl+Enter discards", "Ctrl+S asks again"


def says(editor, *parts, seconds=3):
    """Waits until the status row holds one of `parts`; the row."""
    end = time.monotonic() + seconds
    while True:
        row = Screen(editor).status()
        if any(part in row for part in parts):
            return row
        if time.monotonic() > end:
            raise Wrong(f"the status row says {row!r}, not {' or '.join(parts)!r}")
        time.sleep(.01)


def asks(editor, t, how):
    """Up to a question that is on the screen: about the file, or about closing."""
    if how == "close":
        t.type()
        t.before = t.path.read_bytes()
        editor.key("ctrl+q")
        says(editor, DISCARD)
    else:
        t.due(how)
        editor.key("ctrl+s")
        says(editor, REPLACE)


def settled(editor, t, how, after):
    """The question was not answered, still stands, and a fresh ANSWER answers it."""
    time.sleep(.1)
    t.kept(after)
    says(editor, DISCARD if how == "close" else REPLACE)
    left(editor, f" after {after}") if how == "close" else t.answer(f" after {after}")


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
    for how in (*KINDS, "close"):
        for arrive in ARRIVALS:
            t = Text(editor, "held.c", mode=KINDS.get(how))
            asks(editor, t, how)
            arrive(editor)
            time.sleep(1.1)         # the server's repeats begin after 0.66 s (P, its default)
            what = f"{how}: {arrive.__name__}"
            t.kept(f"{what}: the key that was down before")
            up(editor)
            to(editor, editor.window)
            settled(editor, t, how, what)
            if how != "close":
                over(editor)
    return None, [f"{len(ARRIVALS) * 3} arrivals"]


def fresh_works(editor):
    """What passes by before a fresh ANSWER must not make the editor deaf to it."""
    def pointer_out(e):
        e.move(1600, 1100)
        e.server.x.sync()
        time.sleep(.05)
        e.move(300, 200)

    for name, act in (("the focus away and back", away), ("a keyboard grab", grabbed), ("the pointer out and in", pointer_out)):
        for how in (*KINDS, "close"):
            t = Text(editor, "fresh.c", mode=KINDS.get(how))
            asks(editor, t, how)
            act(editor)
            time.sleep(.1)
            settled(editor, t, how, name)
            if how != "close":
                over(editor)
    return None, []


def right_behind(editor):
    """ANSWER at every distance behind the request. It may count only if the question was on the
    screen when the server took the key: the row read right after the key must show it."""
    r, unseen, note = random.Random(4), [], []
    h = Screen(editor).letters["v2"].height
    last = 800 // h - 1
    for how in (*KINDS, "close"):
        taken = []
        for n in range(24):
            t = Text(editor, "behind.c", mode=KINDS.get(how))
            t.due(how) if how != "close" else (t.type(), time.sleep(.05))
            before = t.path.read_bytes()
            gap = r.uniform(0, .05)
            editor.key("ctrl+q" if how == "close" else "ctrl+s")
            time.sleep(gap)
            editor.key(ANSWER)
            editor.server.x.sync()              # the server has the key; what does it show now?
            seen, shown = None, np.zeros((800, 1200, 3), np.uint8)
            try:
                shown[last * h:last * h + h] = editor.picture(box=(0, last * h, 1200, h))
                seen = Screen(editor).status(shown) if shown.any() else None
            except (xerror.BadDrawable, xerror.BadMatch):       # it closed already
                pass
            time.sleep(ASKED)
            answered = not editor.alive() if how == "close" else t.path.read_bytes() != before
            if answered:
                taken.append(gap)
                if seen is not None and "Ctrl+Enter" not in seen:
                    unseen.append(f"{how} {gap * 1000:.1f} ms, the row said {seen!r}")
            if editor.alive():
                over(editor)
        note.append(f"{how}: {len(taken)} of 24 taken, from {min(taken) * 1000 if taken else 0:.0f} ms")
    return "answered before the question was on the screen: " + "; ".join(unseen) if unseen else None, note


# -- windows that do not show the question ---------------------------------------------------------

def unseen_question(editor):
    """A question counts only once a mapped window has shown its whole text. Unmapping and a new size
    take that back until the next picture. A covered window is accepted as it is."""
    wrong, sizes = [], []

    def begin():
        t = Text(editor)
        t.type()
        t.before = t.path.read_bytes()
        time.sleep(.1)

    def back(how):
        """The window comes back and ANSWER follows at once, mostly before the question shows."""
        editor.window.map()
        editor.server.x.sync()
        editor.focus(True)
        editor.server.x.sync()
        seen = Screen(editor).status()
        editor.key(ANSWER)
        time.sleep(ASKED)
        if editor.alive():
            says(editor, DISCARD)
            left(editor, f" after the window came back ({how})")
        elif "Ctrl+Enter" not in seen:
            wrong.append(f"{how}: ANSWER counted as the window came back, when the row said {seen!r}")

    begin()
    editor.window.unmap()
    editor.server.x.sync()
    editor.ask_close()
    time.sleep(.5)
    need(editor.alive(), "a close request to a minimised window dropped the text")
    back("asked while minimised")
    begin()
    editor.key("ctrl+q")
    editor.window.unmap()
    editor.server.x.sync()
    time.sleep(.5)
    back("minimised right after the request")
    for size in TINY:
        for first in ("small", "asked"):        # which comes first
            begin()
            for act in (first, "asked" if first == "small" else "small"):
                if act == "small":
                    editor.resize(*size)
                    time.sleep(.2)
                else:
                    editor.key("ctrl+q")
                    time.sleep(ASKED)
            need(editor.alive(), f"{size}: one Ctrl+Q dropped the text")
            editor.key(ANSWER)
            time.sleep(ASKED)
            if not editor.alive():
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
            for press in (ANSWER, ANSWER):
                editor.key(press)
                time.sleep(ASKED)
                need(editor.alive(), f"{what}: {ANSWER} ended the editor")
                now = os.lstat(t.path) if os.path.lexists(t.path) else None
                need((was is None and now is None) or was and now and
                     (was.st_ino, was.st_size, was.st_mtime_ns) == (now.st_ino, now.st_size, now.st_mtime_ns),
                     f"{what}: {ANSWER} replaced what came after the question")
            regular = change in (again, in_place, protected, deleted)
            says(editor, NOTHING if regular else "No longer a regular file")
            editor.key("ctrl+s")
            says(editor, REPLACE if regular else "No longer a regular file")
            time.sleep(.05)
            if regular:
                t.answer(f" after {what}")
            else:
                editor.key(ANSWER)
                time.sleep(ASKED)
                need(not t.path.is_file() or t.path.is_symlink(), f"{what}: it was replaced in the end")
                need(not t.path.with_name("nowhere").exists(), f"{what}: a file was made at the end of the link")
                if change is link:
                    need(t.path.with_name("somebody").read_bytes() == keep, f"{what}: the other file was written")
                t.path.rmdir() if change is directory else t.path.unlink()
                editor.key("ctrl+s")        # and with the name free again the text can be saved
                says(editor, REPLACE)
                time.sleep(.05)
                t.answer(f" after {what} was gone")
            over(editor)
    return None, []


def mixed_requests(editor):
    """Random saves, closes, answers, edits and other programs, for 75 s. Before each ANSWER the
    status row is read; what the row says decides what may happen."""
    r = random.Random(editor.server.number)
    end, rounds, done, answers = time.monotonic() + 75, 0, 0, {"replaced": 0, "left": 0, "nothing": 0, "news": 0}
    while time.monotonic() < end:
        rounds += 1
        t = Text(editor, f"mixed{rounds % 3}.c", mode=r.choice([None, None, 0o444]))
        trail = []
        for _ in range(r.randint(4, 30)):
            done += 1
            act = r.choice(["type", "type", "ctrl+s", "ctrl+s", "ctrl+q", "close", "other", "mode", "delete", "Escape",
                            "answer", "answer", "answer", "news"])
            trail.append(act)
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
                time.sleep(.12)
                if not editor.alive():
                    break
                row, before = Screen(editor).status(), t.path.read_bytes() if t.path.exists() else None
                if act == "news":
                    t.other()
                    before = t.theirs
                editor.key(ANSWER)
                time.sleep(.2)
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
        time.sleep(.1)
        if editor.alive():
            editor.key("Escape")
            t.type("z")                 # unsaved for certain, and no question stands
            time.sleep(.15)             # what the row said before is gone
            t.before = t.path.read_bytes() if t.path.exists() else None
            editor.key("ctrl+s")
            row = says(editor, "Saved", REPLACE)
            time.sleep(.05)
            if REPLACE in row:
                editor.key(ANSWER)
                says(editor, "Saved")
            need(t.path.read_bytes() == t.ours(), f"the text is not whole after {trail}: {t.path.read_bytes()!r}")
            over(editor)
        else:
            # It may end by an answer to the question about closing, or by a close with saved text.
            need(editor.process.wait() == 0, f"it ended with an error after {trail}")
            last = trail[-1]
            need(last in ("answer", "news") or t.path.exists() and t.path.read_bytes() == t.ours() or
                 t.typed == b"" or t.others or "mode" in trail or "delete" in trail,
                 f"it ended with unsaved text after {trail}")
    return None, [f"{rounds} rounds, {done} acts, answers {answers}"]


# -- links -----------------------------------------------------------------------------------------

def links(editor):
    """Names that are links: a save keeps the link and writes only the file it led to."""
    note, work = [], editor.sandbox.root.parent / "links"     # the sandbox itself takes no links
    work.mkdir(mode=0o700)

    def begin(path, letters="x"):
        need(editor.start(path) is not None, f"it did not start on {path.name}")
        editor.type(letters)
        time.sleep(.1)

    def save():
        editor.key("ctrl+s")
        time.sleep(ASKED)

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
    editor.key(ANSWER)
    time.sleep(ASKED)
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
        row = Screen(editor).status()
        save()
        need(editor.alive() and path.is_symlink() and os.readlink(path) == target, f"{kind}: the link was replaced")
        need(not (work / "nowhere").exists(), f"{kind}: a file was made where the link leads")
        after = Screen(editor).status()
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
    row = Screen(editor).status()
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
        t.due()
        editor.key("ctrl+s")
        says(editor, REPLACE)
        time.sleep(.01)
        kind = n % 3
        if kind == 0:
            new.symlink_to("far.c")
        elif kind == 1:
            new.symlink_to("nowhere")
        else:
            new.write_bytes(b"later %d\n" % n)
        want = os.lstat(new).st_ino
        editor.key(ANSWER)
        end = time.perf_counter() + r.uniform(0, .004)
        while time.perf_counter() < end:
            pass
        before = t.path.read_bytes()
        new.rename(t.path)
        landed, refused = landed + (before == t.ours()), refused + (before != t.ours())
        time.sleep(.06)
        need(far.read_bytes() == b"far\n", f"round {n}: a save followed the link")
        need(not (work / "nowhere").exists(), f"round {n}: a save made a file at the end of a dangling link")
        if os.lstat(t.path).st_ino != want:
            lost.append(("a link", "a dangling link", "a file")[kind])
        t.path.unlink()
        t.path.write_bytes(b"next %d\n" % n)
        editor.key("Escape")
    editor.key("ctrl+s")
    says(editor, REPLACE)
    time.sleep(.05)
    t.answer(" after 150 turns of the name")
    names = sorted(p.name for p in work.iterdir())
    need(names == ["far.c", "race.c"], f"files were left behind: {names}")
    # Between the last look at the name and the rename there is a gap that a plain rename cannot
    # close (docs/decisions/L2-1-file.md, N1), so a few in the worst milliseconds are known.
    return f"replaced what came after the question: {lost}" if len(lost) > 7 else None, [
        f"150 turns, {landed} after our save had landed, {refused} before; the known gap N1 hit {len(lost)} times {lost}"]


# -- a disk that is full -----------------------------------------------------------------------------

def small_disk(base, play):
    """The parent for the sandbox of `play`, and a full-able tmpfs at `base`/small that only this
    process and its children see. No root needed: the mount lives in a user namespace."""
    uid, gid = os.getuid(), os.getgid()
    os.unshare(os.CLONE_NEWUSER | os.CLONE_NEWNS)
    for name, text in (("setgroups", "deny"), ("uid_map", f"{uid} {uid} 1"), ("gid_map", f"{gid} {gid} 1")):
        with open(f"/proc/self/{name}", "w") as f:
            f.write(text)
    small = base / "small"
    small.mkdir(mode=0o700, exist_ok=True)
    if ctypes.CDLL(None, use_errno=True).mount(b"none", bytes(small), b"tmpfs", 0, b"size=1m,nr_inodes=60,mode=0700"):
        raise OSError(ctypes.get_errno(), "mount")
    return small if play is full_profile else base


def fill(path, spare=0):
    """Takes every free block of the disk but `spare` bytes."""
    fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
    try:
        info = os.fstatvfs(fd)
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
        editor.type("new")
        time.sleep(.1)
        editor.key("ctrl+s")
        row = says(editor, "aved")
        if "Not saved" in row or "ailed" in row:
            whole(data, f"{spare} bytes free")
            note.add(row)
            editor.key("ctrl+q")
            says(editor, DISCARD)
            editor.key("Escape")
            filler.unlink()
            editor.key("ctrl+s")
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
    editor.type("new")
    time.sleep(.1)
    editor.key("ctrl+s")
    row = says(editor, "aved")
    note.add("no inodes: " + row)
    whole(b"new" + data if "Not" not in row else data, "without inodes")
    for p in made:
        p.unlink()
    editor.key("ctrl+s")
    says(editor, "Saved")
    whole(b"new" + data, "after names were free")
    r, results = random.Random(2), {"saved": 0, "refused": 0}
    text = b"new" + data                    # the room goes while the save runs
    for n in range(40):
        editor.type("k")
        text = text[:3 + n] + b"k" + text[3 + n:]
        old = path.read_bytes()
        editor.key("ctrl+s")
        time.sleep(r.uniform(0, .004))
        fill(filler)
        time.sleep(.12)
        got = path.read_bytes()
        need(got in (old, text), f"round {n}: {len(got)} bytes, neither the old text nor the new")
        need("Saved" not in Screen(editor).status() or got == text, f"round {n}: it says Saved, and is not")
        results["saved" if got == text else "refused"] += 1
        filler.unlink()
        editor.key("ctrl+s")
        time.sleep(.1)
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
    editor.type("before ")
    time.sleep(1.5)
    fill(small / "filler")
    letters = "abcdefghij" * 400
    for i in range(0, len(letters), 40):
        editor.type(letters[i:i + 40])
        time.sleep(.02)
    time.sleep(1.5)
    need(editor.alive(), "it ended")
    row = Screen(editor).status()
    editor.key("ctrl+s")
    time.sleep(1)
    need(editor.alive(), "it ended after Ctrl+S")
    after, got, want = Screen(editor).status(), path.read_bytes(), b"before " + letters.encode() + b"old\n"
    note.append(f"disk full: {row[-70:]!r}, after Ctrl+S {after[-70:]!r}, {len(got)} of {len(want)} bytes in the file")
    need(got == b"old\n" or got.endswith(b"old\n") and want.startswith(got[:-4]), f"neither text: {got[:60]!r}")
    if got != want:
        need("Saved" not in row and len(row) > 60, f"{note[0]}: letters were dropped without a word")
    (small / "filler").unlink()
    time.sleep(1)
    editor.type("!")
    time.sleep(.3)
    editor.key("ctrl+s")
    time.sleep(1)
    note.append(f"room again: {Screen(editor).status()[-70:]!r}, {len(path.read_bytes())} bytes")
    return None, note


def mapping_cut(editor):
    """Another program cuts a large open file short in place. Its text cannot be shown any more; the
    editor lives, writes nothing wrong, and asks before it closes."""
    note = []
    for size in (400_000, 30_000_000):
        line = b"0123456789abcde\n"
        t = Text(editor, "large.log", data=line * (size // 16))
        t.type("mine")
        time.sleep(.3)
        with t.path.open("r+b") as f:
            f.truncate(1000)
        t.before = t.path.read_bytes()
        editor.key("ctrl+End")
        time.sleep(.5)
        need(editor.alive(), f"{size} bytes cut short: it ended")
        editor.key("ctrl+s")
        time.sleep(.5)
        t.kept("Ctrl+S after the file was cut short")
        note.append(f"{size}: row {Screen(editor).status()!r}, title {editor.title()!r}")
        editor.key("ctrl+q")
        time.sleep(.5)
        t.kept("Ctrl+Q after the file was cut short")
        note.append(f"asked: {Screen(editor).status()!r}, title {editor.title()!r}")
        editor.key("ctrl+q")
        time.sleep(.3)
        t.kept("a second Ctrl+Q after the file was cut short")
        left(editor, " after the file was cut short")
        need(t.path.read_bytes() == t.before, "closing wrote the file")
    return None, note


ALL = [key_was_down, fresh_works, right_behind, unseen_question, news, mixed_requests, links, link_race,
       full_disk, full_profile, mapping_cut]
ENDED = set(ALL) - {link_race, full_disk, full_profile}
SMALL_DISK = {full_disk, full_profile}
