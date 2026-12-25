"""Drives a real editor through its X11 window, on a private Xvfb with a throwaway profile.

Input is XTest, so the editor sees what a keyboard and a mouse would send. The sandbox, the
server cookie and the stop routine are the contract suite's (tests/contract). Everything
started here is stopped here, by PID. Nothing runs while DISPLAY or WAYLAND_DISPLAY is set, and no
editor starts except on a display of DISPLAYS with every profile directory in its sandbox.

Nothing here waits for a fixed time and then judges. Editor.comes waits until something is true, or
until neither the editor nor its X server has run for STILL_S and none of their threads wants a
CPU: then nothing more will come, however slow the machine is.
"""

from contextlib import contextmanager
import ctypes
import hashlib
import os
from pathlib import Path
import re
import resource
import shutil
import signal
import subprocess
import sys
import time

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "contract"))


def refuse(why):
    print(f"refused: {why}", file=sys.stderr)
    sys.exit(2)


# The person's session must not be reachable from here, not even by a library default.
if {"DISPLAY", "WAYLAND_DISPLAY"} & os.environ.keys():
    refuse("DISPLAY or WAYLAND_DISPLAY is set. Start with: env -u DISPLAY -u WAYLAND_DISPLAY python3 ...")

import numpy as np  # noqa: E402
from Xlib import X, XK, Xatom, display as xdisplay, error as xerror, protocol  # noqa: E402
from Xlib.ext import damage, xtest  # noqa: E402
from PIL import Image  # noqa: E402

import sandbox as contract_sandbox  # noqa: E402
from runner import CAP, GONE, Job, Runner, descendants, tasks, written  # noqa: E402
from xserver import READY_S, STOP_S, available, cookie, read_display, stop  # noqa: E402


def displays(text):
    """":300-:359" as a range. Below :100 stand the displays of people."""
    match = re.fullmatch(r":(\d{3,4})-:(\d{3,4})", text)
    numbers = match and range(int(match[1]), int(match[2]) + 1)
    if not numbers or numbers[0] < 100:
        refuse(f"{text!r} is not a range of private displays such as :300-:359")
    return numbers


# Clear of the contract's :120-:199 and the workers' :2xx. The landing run (lane.py) has its own range.
DISPLAYS = displays(os.environ.get("DRIVE_DISPLAYS", ":300-:359"))
SCRATCH = Path(os.environ.get("DRIVE_SCRATCH", "/dev/shm/gui-fuzz"))    # memory, not the disk
START_S = 60        # (E) a window and its picture; 5 s was the longest (M, 95 MiB, load 33)
STILL_S = .15       # an idle editor and its Xvfb do not run at all for 5 s; while either has work left the
                    # longest pause is 66 ms (M, 150 arrow keys, one a picture, load 22)
BUSY_S = 90         # (E) work that lasts longer after the last input is an endless loop

# What the keyboard can type beyond the us layout: put on free keycodes once, before the
# editor starts, so that no keymap changes while it runs.
SPECIAL = {
    "umlauts": "äöüßÄÖÜéñç€",
    "combining": "\u0301\u0308\u20dd",
    "emoji": "😀🎉👍❤👩💻🏽",
    "joiners": "\u200d\ufe0f",
    "flags": "🇩🇪🇫🇷",
    "cjk": "漢字日本한",
    "rtl": "שלום\u0645\u0631",
    "odd": "\u00a0\u3000\U000f1234",  # no-break space, wide space, a character no font has
}
_KEYSYMS = {"ctrl": XK.XK_Control_L, "shift": XK.XK_Shift_L, "alt": XK.XK_Alt_L,
            "BackSpace": XK.XK_BackSpace, "Delete": XK.XK_Delete, "Return": XK.XK_Return,
            "Tab": XK.XK_Tab, "Escape": XK.XK_Escape, "Left": XK.XK_Left, "Right": XK.XK_Right,
            "Up": XK.XK_Up, "Down": XK.XK_Down, "Home": XK.XK_Home, "End": XK.XK_End,
            "Prior": XK.XK_Page_Up, "Next": XK.XK_Page_Down, "F3": XK.XK_F3}


def die_with_parent():
    """In a child: the kernel stops it if this process is killed before it can clean up."""
    ctypes.CDLL(None).prctl(1, signal.SIGTERM, 0, 0, 0)  # PR_SET_PDEATHSIG


# 1 makes the kernel skip a core dump that goes to a program (core(5)): writing one keeps a
# crashed editor's window up for 7 s (M), and it would write to the disk.
resource.setrlimit(resource.RLIMIT_CORE, (1, resource.getrlimit(resource.RLIMIT_CORE)[1]))


def runs(pid):
    """(nanoseconds all threads have run, whether one of them runs, waits for a CPU or for a disk). A
    process that it has started counts too: a sanitizer reports through one, and stops the threads for it."""
    total, busy = 0, False
    for each in (pid, *descendants(pid)):
        for task in tasks(each):
            try:
                total += int((task / "schedstat").read_text().split()[0])
                busy |= (task / "stat").read_text().rsplit(")", 1)[1].split()[0] in "RDt"
            except GONE:
                pass
    return total, busy


class DriveError(RuntimeError):
    """The harness itself failed: never a verdict about the editor."""


class NumberTaken(DriveError):
    """Another process took the display between the look and the start."""


def reported(main):
    """main()'s exit status. What the machine lacks is one line and status 2, never a verdict. Outside
    the landing run the program runs once more under a Runner, which stops it at the cap."""
    if "DRIVE_SERVED" not in os.environ:
        return watched()
    try:
        return main()
    except DriveError as error:
        print(f"environment: {error}", file=sys.stderr)
        return 2


def watched():
    SCRATCH.mkdir(mode=0o700, parents=True, exist_ok=True)
    served, status = SCRATCH / f"xvfb-bytes-{os.getpid()}", []
    os.environ["DRIVE_SERVED"] = str(served)
    signal.signal(signal.SIGTERM, lambda *_: sys.exit(3))
    cap = int(os.environ.get("DRIVE_CAP_MIB", CAP >> 20)) << 20     # a longer run by hand states its own
    runner = Runner(parallel=1, cap=cap, served=served)
    try:
        runner.run([Job(Path(sys.argv[0]).name, [], [sys.executable, *sys.orig_argv[1:]])],
                   lambda job, code: status.append(code))
    finally:
        served.unlink(missing_ok=True)
        print(f"{runner.bytes >> 20} MiB of {cap >> 20} written", *runner.problems, sep="; ", file=sys.stderr)
    return 2 if runner.problems else status[0]


class Server:
    """One Xvfb, its keyboard and one client connection for input and pictures."""

    def __init__(self, directory, screen=(1920, 1200), offset=0):
        self.dir = Path(directory)
        SCRATCH.mkdir(mode=0o700, parents=True, exist_ok=True)
        self.dir.mkdir(mode=0o700, exist_ok=True)
        numbers = list(DISPLAYS)
        for number in numbers[offset % len(numbers):] + numbers[:offset % len(numbers)]:
            if available(number):
                try:
                    return self._start(screen, number)
                except NumberTaken:     # Xvfb's own lock decides between two runs that saw it free
                    continue
        raise DriveError(f"no free display in :{numbers[0]} to :{numbers[-1]}")

    def _start(self, screen, number):
        self.number = number
        self.name = f":{self.number}"
        self.cookie = cookie(self.number)
        auth = self.dir / "Xauthority"
        auth.write_bytes(self.cookie)
        auth.chmod(0o600)
        read_fd, write_fd = os.pipe()
        if not shutil.which("Xvfb"):
            raise DriveError("Xvfb is not installed")
        with (self.dir / "Xvfb.log").open("wb") as log:
            self.process = subprocess.Popen(
                ["Xvfb", self.name, "-displayfd", str(write_fd), "-noreset", "-nolisten", "tcp",
                 "-auth", str(auth), "-screen", "0", f"{screen[0]}x{screen[1]}x24", "-dpi", "96"],
                env={"PATH": os.environ["PATH"], "XAUTHORITY": str(auth), "TMPDIR": str(self.dir)},
                pass_fds=(write_fd,), stdin=subprocess.DEVNULL, stdout=log, stderr=log,
                preexec_fn=die_with_parent)
        os.close(write_fd)
        try:
            if read_display(read_fd, READY_S * 4) != f"{self.number}\n".encode():
                said = " ".join((self.dir / "Xvfb.log").read_text(errors="replace").split())
                if available(number):   # nobody else has it either
                    raise DriveError(f"Xvfb does not start on {self.name}: {said[-300:]}")
                raise NumberTaken
            os.environ["XAUTHORITY"] = str(auth)
            try:
                self.x = xdisplay.Display(self.name)
            except xerror.DisplayConnectionError as error:
                raise DriveError(str(error)) from None
            self.x.set_error_handler(lambda *_: None)  # a window can vanish under a request
            self.root = self.x.screen().root
            self.x.damage_query_version()
            self._map_keys()
            # Another program's window. With the focus on the root, keys still go to the window under the pointer.
            self.elsewhere = self.root.create_window(0, 0, 1, 1, 0, 0, X.InputOnly, X.CopyFromParent)
            self.elsewhere.map()
        except BaseException:
            stop(self.process, STOP_S * 4)
            raise
        finally:
            os.close(read_fd)

    def _map_keys(self):
        low, high = self.x.display.info.min_keycode, self.x.display.info.max_keycode
        rows = self.x.get_keyboard_mapping(low, high - low + 1)
        self.keys = {}
        free = []
        for code, row in enumerate(rows, low):
            if not any(row) or 0x1008fe00 <= row[0] <= 0x1008ffff:  # unused, or a media key
                free.append(code)
                continue
            for level in (0, 1):
                if row[level] and row[level] not in self.keys:
                    self.keys[row[level]] = (code, level == 1)
        wanted = [ord(ch) if 0xa0 <= ord(ch) < 0x100 else 0x1000000 + ord(ch)
                  for ch in dict.fromkeys("".join(SPECIAL.values()))]
        wanted = [sym for sym in wanted if sym not in self.keys]
        while wanted:  # two characters a key: plain and with Shift
            if not free:
                raise DriveError("no free keycode left")
            code, pair = free.pop(), wanted[:2]
            del wanted[:2]
            self.x.change_keyboard_mapping(code, [(pair[0], pair[-1])])
            for level, sym in reversed(list(enumerate(pair))):
                self.keys[sym] = (code, level == 1)
        self.x.sync()

    def key_for(self, name):
        """(keycode, needs shift) of a character or a named key."""
        sym = _KEYSYMS.get(name)
        if sym is None:
            cp = ord(name)
            sym = {9: XK.XK_Tab, 10: XK.XK_Return}.get(cp, cp if cp < 0x100 else 0x1000000 + cp)
        if sym not in self.keys:
            raise DriveError(f"no key for {name!r}")
        return self.keys[sym]

    def close(self):
        try:
            self.x.close()
        except Exception:  # the server may be gone already
            pass
        if "DRIVE_SERVED" in os.environ and self.process.poll() is None:    # its pictures and answers to us
            with open(os.environ["DRIVE_SERVED"], "a") as ledger:
                ledger.write(f"{written(self.process.pid)}\n")
        stop(self.process, STOP_S * 4)
        for name in ("Xauthority", "Xvfb.log"):
            (self.dir / name).unlink(missing_ok=True)
        if not any(self.dir.iterdir()):
            self.dir.rmdir()


class Sandbox(contract_sandbox.Sandbox):
    """The contract sandbox, plus named extra variables (sanitizer options, v1's backend)."""

    def __init__(self, base, target, *, display, extra):
        super().__init__(base, target, display=display)
        self._env.update(extra)
        self.env = self._env.copy()

    @property
    def _socket_leaf(self):
        """The one socket that may stand in the runtime directory. v2 names its own after the inode
        and device of its journal's lock (app_alone.c, endpoint_of), v1 after the display."""
        if self._target.role != "v2" or not hasattr(self, "data_dir"):
            return self._display_leaf
        try:
            lock = os.stat(self.data_dir / "session.lock", follow_symlinks=False)
        except FileNotFoundError:
            return self._display_leaf
        words = lock.st_ino >> 16, (lock.st_ino & 0xffff) << 32 | lock.st_dev & 0xffffffff
        name = "".join(chr(ord("0") + (word >> shift & 63)) for word in words for shift in range(42, -1, -6))
        return f"{self._app_id}-{self._uid}-d{name.encode('ascii').hex()}.sock"

    @_socket_leaf.setter
    def _socket_leaf(self, leaf):
        self._display_leaf = leaf


def target_for(role, executable):
    executable = Path(executable).resolve(strict=True)
    with executable.open("rb") as stream:
        digest = hashlib.file_digest(stream, "sha256").hexdigest()
    return contract_sandbox.RunTarget(role, executable, executable.parent, digest)


SANITIZER = {
    # abort_on_error=0 and a private exit code: a report is told from an ordinary crash.
    "ASAN_OPTIONS": "abort_on_error=0:exitcode=99:detect_leaks=1:handle_abort=1:"
                    "allocator_may_return_null=1:log_path={log}",
    "UBSAN_OPTIONS": "print_stacktrace=1:halt_on_error=1:exitcode=99:log_path={log}",
}


# What the editors are started with: v1 as itself, v2 as the preview is to be started.
ARGS = {"v1": ["--new-instance"], "v2": ["--font-size", "11"]}


class Editor:
    """One editor process, its window and its files."""

    def __init__(self, server, target, base, *, args=None, sanitized=False, size=(1200, 800)):
        self.server, self.target = server, target
        self.args = list(ARGS[target.role] if args is None else args)
        extra = {}
        self.sandbox = Sandbox(base, target, display=server.name, extra={})
        self.logs = self.sandbox.root.parent / (self.sandbox.root.name + "-logs")
        self.logs.mkdir(mode=0o700)
        if sanitized:
            extra = {k: v.format(log=self.logs / "sanitizer") for k, v in SANITIZER.items()}
        if target.role == "v1":
            extra["EDIT_BACKEND"] = "raster"
        self.sandbox._env.update(extra)
        self.sandbox.env = self.sandbox._env.copy()
        (self.sandbox.root / "Xauthority").write_bytes(server.cookie)
        self.work = self.sandbox.work
        self.size = size
        self.process = self.window = self.damage = None
        self.measured = None    # the self-test measures a stand-in process here
        self.starved = None     # and makes the editor wait for this crowded CPU
        self.held_back = False
        self.launches = 0

    # -- life ---------------------------------------------------------------------------

    def _private(self):
        """Refuses a display of somebody else, and a profile outside the sandbox."""
        env = self.sandbox._env
        homes = [k for k in ("HOME", "XDG_CONFIG_HOME", "XDG_DATA_HOME", "XDG_STATE_HOME", "XDG_CACHE_HOME",
                             "XDG_RUNTIME_DIR") if not Path(env.get(k, "/")).is_relative_to(self.sandbox.root)]
        if self.server.number not in DISPLAYS or env.get("DISPLAY") != self.server.name or \
                "WAYLAND_DISPLAY" in env or homes:
            raise DriveError(f"refused to start on {env.get('DISPLAY')!r}, outside the sandbox: {homes}")

    def start(self, path, *, timeout=START_S, paints=True):
        self._private()
        log = (self.logs / f"stderr-{self.launches}").open("wb")
        self.launches += 1
        begun = time.monotonic()
        launch = self.sandbox.start if self.sandbox._primary is None else self._again
        with log:
            self.process = launch([*self.args, str(path)], stdout=log, stderr=log)
        if self.starved is not None:
            os.sched_setaffinity(self.process.pid, {self.starved})
            os.sched_setscheduler(self.process.pid, os.SCHED_IDLE, os.sched_param(0))
        self.window = None
        while self.window is None:
            if self.process.poll() is not None:
                return None
            if time.monotonic() - begun > timeout:
                raise TimeoutError(f"no window within {timeout} s")
            self.window = self._find_window()
            if self.window is None:
                time.sleep(0.005)
        self.damage = self.window.damage_create(damage.DamageReportRawRectangles)
        # A resize before the first picture is a scenario of its own (edge.py, early-resize).
        while paints and not self._painted():
            if self.process.poll() is not None:
                return None
            if time.monotonic() - begun > timeout:
                raise TimeoutError(f"no picture within {timeout} s")
            time.sleep(0.005)
        self.resize(*self.size)
        self.focus(True)
        return time.monotonic() - begun

    def _again(self, argv, **streams):
        """A second run on the same profile, after the first process has been reaped."""
        with self.sandbox._checked() as env:
            if self.process.poll() is None:
                raise DriveError("the editor still runs")
            child = self.sandbox._spawn(argv, env, stdin=subprocess.DEVNULL, pass_fds=(), **streams)
            self.sandbox._primary = child
            return child

    def _find_window(self):
        best = None
        try:
            for child in self.server.root.query_tree().children:
                attributes = child.get_attributes()
                if attributes.map_state != X.IsViewable or attributes.win_class != X.InputOutput:
                    continue
                box = child.get_geometry()
                if box.width >= 100 and box.height >= 60:
                    best = child
        except (xerror.XError, AttributeError):
            return None  # a child vanished during the walk
        return best

    def alive(self):
        return self.process.poll() is None

    def close(self):
        """Stops the process if it still runs, and removes the sandbox. Logs stay."""
        if self.process is not None and self.process.poll() is None:
            self.process.send_signal(signal.SIGCONT)
            try:
                stop(self.process, 3.0)
            except Exception:  # it is killed and reaped by then
                pass
        for path in self.sandbox.root.rglob("*"):
            if path.is_dir() and not path.is_symlink():
                path.chmod(0o700)
        self.sandbox.close()

    def forget(self):
        """close(), and the logs go too."""
        self.close()
        shutil.rmtree(self.logs)

    # -- input --------------------------------------------------------------------------

    def _fake(self, kind, detail, x=0, y=0):
        xtest.fake_input(self.server.x, kind, detail, x=x, y=y)

    def _flush(self):
        if not self.held_back:
            self.server.x.flush()

    @contextmanager
    def at_once(self):
        """The keys and clicks inside reach the editor together, however slow this process is."""
        self.held_back = True
        try:
            yield
        finally:
            self.held_back = False
            self._flush()

    def key(self, chord, count=1):
        """chord: "a", "Left", "ctrl+shift+Left"; count repeats the last key with the
        modifiers held down, as a person does."""
        *mods, name = chord.split("+") if chord != "+" else ["+"]
        if name == "" and mods:  # "ctrl++"
            mods, name = [m for m in mods if m], "+"
        code, shifted = self.server.key_for(name)
        if shifted and "shift" not in mods:
            mods.append("shift")
        codes = [self.server.key_for(m)[0] for m in mods]
        for c in codes:
            self._fake(X.KeyPress, c)
        for _ in range(count):
            self._fake(X.KeyPress, code)
            self._fake(X.KeyRelease, code)
        for c in reversed(codes):
            self._fake(X.KeyRelease, c)
        self._flush()

    def type(self, text):
        shift = self.server.key_for("shift")[0]
        down = False
        for ch in text:
            code, shifted = self.server.key_for(ch)
            if shifted != down:
                self._fake(X.KeyPress if shifted else X.KeyRelease, shift)
                down = shifted
            self._fake(X.KeyPress, code)
            self._fake(X.KeyRelease, code)
        if down:
            self._fake(X.KeyRelease, shift)
        self._flush()

    def hold(self, name, down):
        code, _ = self.server.key_for(name)
        self._fake(X.KeyPress if down else X.KeyRelease, code)
        self._flush()

    def move(self, x, y, box=None):
        """`box`: the window's geometry if it is known; asking for it sends what is held back."""
        box = box or self.window.get_geometry()
        self._fake(X.MotionNotify, 0, x=box.x + int(x), y=box.y + int(y))
        self._flush()

    def button(self, number, down):
        self._fake(X.ButtonPress if down else X.ButtonRelease, number)
        self._flush()

    def click(self, x, y, *, button=1, shift=False, count=1, box=None):
        self.move(x, y, box)
        if shift:
            self.hold("shift", True)
        for _ in range(count):
            self.button(button, True)
            self.button(button, False)
        if shift:
            self.hold("shift", False)

    def wheel(self, notches):
        for _ in range(abs(notches)):
            self.button(5 if notches > 0 else 4, True)
            self.button(5 if notches > 0 else 4, False)

    # -- window -------------------------------------------------------------------------

    def resize(self, width, height):
        self.window.configure(width=max(1, int(width)), height=max(1, int(height)))
        self.server.x.flush()

    def focus(self, on):
        if on:
            self.server.x.set_input_focus(self.window, X.RevertToParent, X.CurrentTime)
        else:
            self.server.x.set_input_focus(self.server.elsewhere, X.RevertToParent, X.CurrentTime)
        self.server.x.flush()

    def ask_close(self):
        """What a window manager sends when the close button is pressed."""
        protocols, delete = (self.server.x.intern_atom(n) for n in ("WM_PROTOCOLS", "WM_DELETE_WINDOW"))
        self.window.send_event(protocol.event.ClientMessage(
            window=self.window, client_type=protocols, data=(32, [delete, X.CurrentTime, 0, 0, 0])))
        self.server.x.flush()

    def title(self):
        for name, kind in (("_NET_WM_NAME", "UTF8_STRING"), ("WM_NAME", None)):
            atom = self.server.x.intern_atom(name)
            value = self.window.get_full_property(atom, self.server.x.intern_atom(kind) if kind else Xatom.STRING)
            if value is not None:
                return value.value.decode("utf-8", "replace") if isinstance(value.value, bytes) else value.value
        return ""

    # -- pictures -----------------------------------------------------------------------

    def picture(self, box=None):
        """The window as the person sees it (from the screen, so overlapping windows count),
        clipped to the screen: an array of rows, columns, RGB."""
        g = self.window.get_geometry()
        screen = self.server.root.get_geometry()
        x, y, w, h = box or (0, 0, g.width, g.height)
        left, top = max(0, g.x + x), max(0, g.y + y)
        right, bottom = min(screen.width, g.x + x + w), min(screen.height, g.y + y + h)
        if right <= left or bottom <= top:
            return np.zeros((0, 0, 3), np.uint8)
        raw = self.server.root.get_image(left, top, right - left, bottom - top, X.ZPixmap, 0xffffffff)
        flat = np.frombuffer(raw.data, np.uint8).reshape(bottom - top, right - left, 4)
        return flat[:, :, 2::-1].copy()

    def _painted(self):
        try:
            shown = self.picture()
        except (xerror.BadDrawable, xerror.BadWindow, xerror.BadMatch):
            return False
        return shown.size and bool((shown != shown[0, 0]).any())

    def screenshot(self, path):
        Image.fromarray(self.picture()).save(path)
        return path

    def clear_damage(self):
        """Forgets every change of the window up to now."""
        self.server.x.sync()
        while self.server.x.pending_events():
            self.server.x.next_event()

    def wait_damage(self, timeout):
        """Seconds until the window's content changes, or None. Call clear_damage first."""
        begun = time.monotonic()
        while True:
            while self.server.x.pending_events():
                if type(self.server.x.next_event()).__name__ == "DamageNotify":
                    return time.monotonic() - begun
            if time.monotonic() - begun > timeout or not self.alive():
                return None
            time.sleep(0.001)

    def settle(self, quiet=0.06, timeout=5.0):
        """Waits until two pictures `quiet` apart are equal; the last picture."""
        last, end = self.picture(), time.monotonic() + timeout
        while time.monotonic() < end:
            time.sleep(quiet)
            now = self.picture()
            if now.shape == last.shape and np.array_equal(now, last):
                return now
            last = now
        return last

    # -- process ------------------------------------------------------------------------

    def usage(self):
        """(CPU seconds used so far, resident bytes, threads)."""
        fields = Path(f"/proc/{self.measured or self.process.pid}/stat").read_text().rsplit(")", 1)[1].split()
        ticks = os.sysconf("SC_CLK_TCK")
        return ((int(fields[11]) + int(fields[12])) / ticks,
                int(fields[21]) * os.sysconf("SC_PAGE_SIZE"), int(fields[17]))

    def comes(self, true, limit=BUSY_S):
        """True as soon as `true()` is. False when the editor has worked off everything sent so far
        and it still is not. TimeoutError if the editor is at work for `limit` seconds. One whose window
        is gone is at work until its process ends, for a sanitizer looks for leaks after that."""
        self.server.x.sync()        # the server has passed on what was sent
        begun = quiet = time.monotonic()
        before = None
        while True:
            if true():
                return True
            if not self.alive():
                return bool(true())
            server = runs(self.server.process.pid)[0]
            time.sleep(.005)
            try:
                editor = runs(self.process.pid)
            except FileNotFoundError:
                continue
            now, (served, serving) = time.monotonic(), runs(self.server.process.pid)
            if editor != before or editor[1] or serving or served != server:
                before, quiet = editor, now
            elif now - quiet > STILL_S and not self._closed():
                return bool(true())
            if now - begun > limit:
                raise TimeoutError(f"still at work {limit} s after the last input")

    def idle(self):
        """Waits until the editor has worked off everything; the seconds that took."""
        begun = time.monotonic()
        self.comes(lambda: False)
        return time.monotonic() - begun

    def ends(self):
        """The exit status once the editor ends, or None if it has nothing left to do and stays."""
        self.comes(lambda: not self.alive())
        return self.process.poll()

    def _closed(self):
        try:
            self.window.get_geometry()
            return False
        except (xerror.BadDrawable, xerror.BadWindow):
            return True

    def reports(self):
        """Sanitizer output and failed assertions, from the log files and stderr."""
        found = []
        for path in sorted(self.logs.iterdir()):
            text = path.read_text(errors="replace")
            if path.name.startswith("sanitizer") and text.strip():
                found.append(f"{path}:\n{text}")
            elif any(mark in text for mark in ("AddressSanitizer", "runtime error:", "ASSERT",
                                               "LeakSanitizer", "ThreadSanitizer")):
                found.append(f"{path}:\n{text}")
        return found

