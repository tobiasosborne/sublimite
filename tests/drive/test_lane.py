"""The landing run's own rules, without an editor: what is red, what is accepted, and what it stops.

    env -u DISPLAY -u WAYLAND_DISPLAY python3 -B tests/drive/test_lane.py
"""

import errno
import io
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time
import unittest
from types import SimpleNamespace
from unittest import mock

import numpy as np

import drive
import lane
import runner
import screen

EXPECTED = {"arrow": ("v2-abc", "a picture a key")}
FAULT = ("fault", "300 pictures: a picture a key")
GOOD = {"arrow": FAULT, "save": ("ok", ""), 7: ("ok", "")}


def judge(**changes):
    results = {**GOOD, **{int(k[1:]) if k[1:].isdigit() else k: v for k, v in changes.items()}}
    return lane.verdict({k: v for k, v in results.items() if v}, ["arrow", "save"], [7], EXPECTED)


class Verdict(unittest.TestCase):
    def red(self, wrong, *words):
        self.assertEqual(len(wrong), 1, wrong)
        for word in words:
            self.assertIn(word, wrong[0])

    def test_known_fault_is_accepted_and_named(self):
        self.assertEqual(judge(), ([], ["arrow (v2-abc)"]))

    def test_known_fault_that_passes_names_its_bead(self):
        self.red(judge(arrow=("ok", ""))[0], "arrow", "PASSES", "v2-abc")

    def test_known_fault_that_fails_otherwise(self):
        self.red(judge(arrow=("fault", "the text is lost"))[0], "not as v2-abc says", "the text is lost")
        self.red(judge(arrow=("error", "it crashed: a picture a key"))[0], "not as v2-abc says")

    def test_other_failures(self):
        self.red(judge(save=("fault", "wrong text"))[0], "save: fault: wrong text")
        self.red(judge(s7=("harness", "Traceback"))[0], "seed 7: harness")

    def test_missing(self):
        for name in ("arrow", "save", "s7"):
            self.red(judge(**{name: None})[0], "missing from the run")

    def test_unknown_names(self):
        self.red(judge(other=("ok", ""))[0], "other", "nobody asked")
        self.red(lane.verdict({}, [], [], EXPECTED)[0], "no such scenario", "v2-abc")

    def test_scenario_that_no_list_names(self):
        with tempfile.TemporaryDirectory() as d:
            path = Path(d) / "s.py"
            path.write_text("def played(editor):\n    return None, []\n\ndef gone(editor):\n    return None, []\n\n"
                            "def helper(editor):\n    editor.key('a')\n")
            self.assertEqual(lane.unlisted(path, ["played"]), ["gone"])

    def test_scenarios_played_by_hand_are_named_and_exist(self):
        self.assertEqual(lane.chosen(["arrow", "race"], {"race": "long"}), (["arrow"], []))
        scenarios, wrong = lane.chosen(["arrow"], {"race": "long"})
        self.red(wrong, "race", "no such scenario")
        self.assertEqual(scenarios, ["arrow"])

    def test_a_known_fault_has_to_be_played(self):
        self.red(lane.verdict({}, lane.chosen(["arrow"], {"arrow": "long"})[0], [], EXPECTED)[0], "arrow", "no such")

    def test_no_two_sessions_share_a_seed(self):
        jobs = lane.plan("exe", Path("out"), [])
        seeds = [seed for job in jobs for seed in job.wants]
        self.assertEqual(sorted(seeds), sorted({*lane.SEEDS, *lane.ASKS}))

    def test_pictures_have_to_be_read(self):
        self.assertEqual(lane.legible([{"looks": 10, "read": 8}]), [])
        self.red(lane.legible([{"looks": 10, "read": 10}, {"looks": 5, "read": 1}]), "11 of 15")
        self.red(lane.legible([]), "0 of 0")


class Pictures:
    """An editor that shows one picture after the other, then has nothing left to do."""
    target = SimpleNamespace(role="v2")
    W, H, LEFT, SIZE = 9, 18, 63, (180, 450, 3)

    def __init__(self, *pictures):
        self.pictures, self.at = pictures, 0

    def picture(self):
        return self.pictures[self.at]

    def comes(self, true):
        for self.at in range(len(self.pictures)):
            if true():
                return True
        return False

    @classmethod
    def letters(cls):
        ink = np.float32(np.random.default_rng(1).random((len(screen.CHARS) + 1, cls.H, cls.W)) < .25)
        ink[0] = 0
        out = screen.Letters.__new__(screen.Letters)
        out.table, out.index = ink, {c: i for i, c in enumerate(" " + screen.CHARS)}
        out.x, out.top, out.width, out.height = cls.LEFT, 0, cls.W, cls.H
        return out

    @classmethod
    def show(cls, text, caret, letters, hidden=0):
        """One line in black on white, without its first `hidden` cells, and the caret in a column."""
        out = np.full(cls.SIZE, 255, np.uint8)
        for i, char in enumerate(text[hidden:]):
            x = cls.LEFT + i * cls.W
            out[:cls.H, x:x + cls.W] = 255 * (1 - letters.table[letters.index[char]])[:, :, None]
        x = cls.LEFT + (caret - hidden) * cls.W
        out[:cls.H, x:x + cls.W] = screen.CARET["v2"]
        return out


class Judge(unittest.TestCase):
    TEXT = "the quick brown fox"

    def judged(self, *pictures, wraps=False, text=TEXT):
        letters = Pictures.letters()
        editor = Pictures(*[Pictures.show(*p[:2], letters, *p[2:]) for p in pictures])
        with mock.patch.object(screen.Screen, "letters", {"v2": letters}):
            judge = screen.Screen(editor)
            wrong = judge.judge(SimpleNamespace(text=text.encode(), caret=len(text.encode())), wraps)
        return wrong and wrong[0], judge.read

    def test_an_early_picture_is_not_the_last_word(self):
        self.assertEqual(self.judged((self.TEXT[:-3], 16), (self.TEXT, 19)), (None, 1))
        self.assertEqual(self.judged((self.TEXT[:-3], 16), (self.TEXT[:-3], 16)), ("wrong-pixels", 0))

    def test_a_row_scrolled_sideways_is_read(self):
        self.assertEqual(self.judged((self.TEXT, 19, 6)), (None, 1))
        self.assertEqual(self.judged(("the quick brawn fox", 19, 6)), ("wrong-pixels", 0))

    def test_a_caret_in_the_wrong_place(self):
        self.assertEqual(self.judged((self.TEXT, 18)), ("wrong-pixels", 0))
        self.assertEqual(self.judged((self.TEXT, 20)), ("caret-place", 0))

    def test_what_cannot_be_compared_is_not_counted(self):
        self.assertEqual(self.judged((self.TEXT, 19), text=self.TEXT[:-1] + "\u6f22"), (None, 0))
        self.assertEqual(self.judged((self.TEXT, 19), (self.TEXT, 3), wraps=True, text=self.TEXT * 5), (None, 0))


class Collect(unittest.TestCase):
    def wrong(self, rows, status, wants=("a",)):
        with tempfile.TemporaryDirectory() as d:
            path = Path(d) / "r.json"
            if rows is not None:
                path.write_text(json.dumps(rows))
            return lane.collect(lane.Job("job", list(wants), []), status, path)[2]

    def test_results_and_status_agree(self):
        self.assertEqual(self.wrong([["a", "ok", ""]], 0), [])
        self.assertEqual(self.wrong([["a", "fault", "x"]], 1), [])
        self.assertEqual(self.wrong([[3, None, "", {}]], 0, [3]), [])

    def test_no_results(self):
        self.assertIn("no results", self.wrong(None, 0)[0])

    def test_contradictions(self):
        self.assertIn("contradicts", self.wrong([["a", "ok", ""]], 1)[0])
        self.assertIn("contradicts", self.wrong([["a", "fault", "x"]], 0)[0])
        self.assertIn("contradicts", self.wrong([["a", "fault", "x"]], -9)[0])

    def test_some_or_other_results(self):
        self.assertIn("instead of", self.wrong([["a", "ok", ""]], 0, ["a", "b"])[0])
        self.assertIn("instead of", self.wrong([["a", "ok", ""], ["a", "ok", ""]], 0)[0])


class Run(unittest.TestCase):
    def play(self, *codes, **limits):
        """Runs shell lines as jobs: (runner, exit statuses, seconds)."""
        runner, statuses = lane.Runner(parallel=2, **limits), {}
        begun = time.monotonic()
        runner.run([lane.Job(f"job{i}", [], ["sh", "-c", code]) for i, code in enumerate(codes)],
                   lambda job, status: statuses.update({job.name: status}))
        return runner, statuses, time.monotonic() - begun

    def test_all_jobs_run_and_nothing_is_wrong(self):
        runner, statuses, _ = self.play("exit 0", "exit 1", "exit 0")
        self.assertEqual((runner.problems, statuses), ([], {"job0": 0, "job1": 1, "job2": 0}))

    def test_bytes_are_counted_while_and_after_they_are_written(self):
        for hold in ("", "; sleep 1"):
            runner, _, _ = self.play(f"head -c 5000000 /dev/zero | cat > /dev/null{hold}")
            self.assertEqual(runner.problems, [])
            self.assertTrue(10_000_000 <= runner.bytes < 10_100_000, runner.bytes)   # head and cat, once each

    def test_the_cap_stops_everything(self):
        endless = "head -c 1G /dev/zero > /dev/null; sleep 60"
        runner, statuses, took = self.play(endless, "sleep 60", "exit 0", cap=1 << 26)
        self.assertIn("the cap is 64 MiB", runner.problems[0])
        self.assertEqual(statuses, {})
        self.assertLess(took, 15)
        self.assertEqual(lane.descendants(os.getpid()), [])

    def test_what_an_xvfb_noted_does_not_count(self):
        with tempfile.TemporaryDirectory() as d:
            served = Path(d) / "served"
            runner, _, _ = self.play(f"head -c 5000000 /dev/zero > /dev/null; echo 5000000 > {served}", served=served)
            self.assertLess(runner.bytes, 100_000)

    def test_a_job_that_hangs(self):
        runner, statuses, took = self.play("trap '' TERM; exec sleep 60", limit=1, patience=2)
        self.assertEqual((runner.problems, statuses), (["job0: stopped after 1 s"], {}))
        self.assertGreater(took, 1 + 2)             # SIGTERM first, so that a job can clean up
        self.assertEqual(lane.descendants(os.getpid()), [])

    def test_a_process_left_behind(self):
        runner, statuses, _ = self.play("sleep 60 & exit 0")
        self.assertEqual((runner.problems, statuses), (["job0 left behind: sleep"], {"job0": 0}))
        self.assertEqual(lane.descendants(os.getpid()), [])


class ByHand(unittest.TestCase):
    """edge.py, attack.py and the others outside the lane: drive.reported watches over them."""

    def begin(self, body, **env):
        code = f"import os, subprocess, sys, drive\ndef main():\n    {body}\nsys.exit(drive.reported(main))"
        begun = time.monotonic()
        ran = subprocess.run([sys.executable, "-B", "-c", code], cwd=Path(lane.__file__).parent, text=True,
                             env={**os.environ, **env}, capture_output=True)
        return ran.returncode, ran.stdout + ran.stderr, time.monotonic() - begun

    def test_the_status_and_the_bytes(self):
        for status in (0, 1):
            code, said, _ = self.begin(f"return {status}")
            self.assertEqual(code, status, said)
            self.assertIn("MiB of 1024 written", said)

    def test_the_cap_holds_there_too(self):
        for body in ("subprocess.run('head -c 1G /dev/zero > /dev/null; sleep 60', shell=True)",
                     "[os.write(1, bytes(1 << 20)) for _ in range(2000)]"):
            code, said, took = self.begin(body, DRIVE_CAP_MIB="64")
            self.assertEqual(code, 2, said)
            self.assertIn("the cap is 64 MiB", said)
            self.assertLess(took, 20)

    def test_what_the_machine_lacks(self):
        code, said, _ = self.begin("raise drive.DriveError('no such thing')")
        self.assertEqual(code, 2)
        self.assertIn("environment: no such thing", said)


class Ending(unittest.TestCase):
    """A process may end while /proc is being read. That is no error, and nothing else is hidden."""

    def reading(self, read, error, below):
        """read(own pid), where every look at a path of /proc/PID that ends in `below` gives `error`."""
        def failing(real):
            def look(path, *args, **more):
                if str(path).startswith(f"/proc/{os.getpid()}/task") and str(path).endswith(below):
                    raise error
                return real(path, *args, **more)
            return look

        with mock.patch("os.stat", failing(os.stat)), mock.patch("os.scandir", failing(os.scandir)), \
                mock.patch("os.listdir", failing(os.listdir)), mock.patch("io.open", failing(io.open)):
            return read(os.getpid())

    def test_a_process_that_has_ended(self):
        for error in (ProcessLookupError(errno.ESRCH, "ended"), FileNotFoundError(errno.ENOENT, "ended")):
            for below in ("task", "children", "schedstat"):
                self.assertEqual(self.reading(runner.descendants, error, below), [])
                total, busy = self.reading(drive.runs, error, below)
                self.assertEqual((total, busy) == (0, False), below != "children")

    def test_other_errors_stay_errors(self):
        for read, below in ((runner.descendants, ("task", "children")), (drive.runs, ("task", "children", "schedstat"))):
            for each in below:
                with self.assertRaises(OSError, msg=f"{read.__name__} {each}"):
                    self.reading(read, OSError(errno.EMFILE, "too many open files"), each)


class Environment(unittest.TestCase):
    def begin(self, *more, **env):
        with tempfile.TemporaryDirectory() as out:
            ran = subprocess.run([sys.executable, "-B", lane.__file__, "--exe", "/bin/false", "--out", out, *more],
                                 env={**os.environ, **env}, capture_output=True, text=True)
        return ran.returncode, ran.stdout + ran.stderr

    def test_a_missing_module_fails_with_its_name(self):
        for module, package in lane.NEEDS.items():
            with tempfile.TemporaryDirectory() as d:
                (Path(d) / f"{module}.py").write_text(f'raise ImportError("no {module}")\n')
                status, said = self.begin(PYTHONPATH=d)
            self.assertEqual(status, 2, said)
            self.assertIn(f"cannot run without {package}", said)

    def test_the_persons_display_is_refused(self):
        for env in ({"DISPLAY": ":0"}, {"WAYLAND_DISPLAY": "wayland-0"}):
            status, said = self.begin(**env)
            self.assertEqual(status, 2)
            self.assertIn("refused", said)
        self.assertEqual(self.begin("--displays", ":0-:9")[0], 2)


if __name__ == "__main__":
    unittest.main()
