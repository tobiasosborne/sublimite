"""Random sessions. A session is a list of small JSON steps, so it can be kept, replayed and cut."""

import random

from files import FILES

WORDS = ("the quick brown fox jumps over lazy dogs while (i < n) { x += 1; } return foo_bar(a, b); "
         "// TODO: why? \"quoted\" it's 3.14 naive end").split()
MOTIONS = ["Left", "Right", "Up", "Down", "Home", "End", "Prior", "Next", "ctrl+Left", "ctrl+Right",
           "ctrl+Home", "ctrl+End"]
GRAPHEMES = ["é", "ü", "ß", "e\u0301", "a\u0308", "o\u20dd", "😀", "👍🏽", "👩\u200d💻", "❤\ufe0f",
             "🇩🇪", "🇫🇷", "🇩", "漢", "字", "日本", "한", "שלום", "\u0645\u0631", "\u00a0", "\u3000",
             "\U000f1234", "\u200d", "\u0301"]
SIZES = [(1200, 800), (1200, 800), (800, 600), (640, 200), (1920, 1160), (300, 1000)]
TINY = [(1, 1), (1, 1), (1, 800), (1200, 1), (30, 20), (400, 18), (400, 50)]
EXTREME = [(1, 1), (30, 20), (120, 40), (3000, 2000), (8000, 90), (90, 6000), (1919, 1199)]


def _text(r, most=6):
    return " ".join(r.choices(WORDS, k=r.randint(1, most))) + r.choice(["", " ", ".", ";"])


def _count(r, most=6):
    return r.choice([1, 1, 1, 2, 3, r.randint(1, most)])


def writing(r):
    """A person at work: words, corrections, small moves."""
    out = []
    for _ in range(r.randint(2, 7)):
        roll = r.random()
        if roll < .40:
            out.append(["type", _text(r)])
        elif roll < .52:
            out.append(["key", "BackSpace", _count(r, 12)])
        elif roll < .60:
            out.append(["key", "Return", _count(r, 3)])
        elif roll < .66:
            out.append(["key", r.choice(["Tab", "Tab", "shift+Tab"]), 1])
        elif roll < .86:
            out.append(["key", r.choice(MOTIONS), _count(r, 10)])
        elif roll < .92:
            out.append(["key", r.choice(["ctrl+BackSpace", "Delete", "ctrl+Delete"]), _count(r)])
        else:
            out.append(["sleep", r.choice([20, 120, 400])])
    return out


def selecting(r):
    out = [["key", "shift+" + r.choice(MOTIONS), _count(r, 8)] for _ in range(r.randint(1, 3))]
    if r.random() < .12:
        out = [["key", "ctrl+a", 1]]
    out.append(r.choice([["type", r.choice(["x", "}", "ab c", "é"])], ["key", "BackSpace", 1],
                         ["key", "Delete", 1], ["key", "Tab", 1], ["key", "shift+Tab", 1],
                         ["key", "Return", 1], ["key", r.choice(["Left", "Right", "Escape"]), 1]]))
    return out


def undoing(r):
    out = []
    for _ in range(r.randint(1, 4)):
        out.append(["key", r.choice(["ctrl+z", "ctrl+z", "ctrl+shift+z", "ctrl+y"]), _count(r, 15)])
    if r.random() < .5:
        out.append(["type", _text(r, 2)])
    return out


def scripts(r):
    return [["type", "".join(r.choices(GRAPHEMES + [" ", "a"], k=r.randint(1, 12)))],
            ["key", r.choice(["Left", "Right", "BackSpace", "Delete", "shift+Left", "ctrl+Left"]),
             _count(r, 8)]]


def mouse(r):
    spot = [round(r.random(), 3), round(r.random(), 3)]
    return [r.choice([["click", *spot, False], ["click", *spot, True], ["wheel", r.randint(-9, 9)],
                      ["wheel", r.choice([-60, 60])],
                      ["drag", *spot, round(r.random(), 3), round(r.random(), 3)]])]


def brackets(r):
    return [["type", r.choice(["if (x) {", "{", "for (;;) {"])], ["key", "Return", 1],
            ["key", "Tab", r.randint(0, 2)], ["type", r.choice(["}", "x", "}}", "])"])],
            ["key", "Return", r.randint(0, 2)]]


# -- hostile ----------------------------------------------------------------------------------

def key_flood(r):
    return [r.choice([["hold", r.choice(["a", "space", "BackSpace", "Return", "Left", "Down", "Delete"]),
                       r.choice([300, 900, 1500])],
                      ["key", r.choice(["a", "Return", "BackSpace", "Delete", "Down", "Right", "Prior"]),
                       r.choice([100, 400, 1000])]])]


def resize_storm(r):
    return [["resize", r.randint(1, 1900), r.randint(1, 1190)] for _ in range(r.randint(5, 40))] + \
        [["resize", *r.choice(SIZES)]]


def extreme_window(r):
    return [["resize", *r.choice(EXTREME)], *writing(r)[:3], ["check"], ["resize", *r.choice(SIZES)]]


def small_saves(r):
    """Typing and saving while the window can show next to nothing."""
    return [["resize", *r.choice(TINY)], ["type", _text(r, 2)], ["save"], ["resize", *r.choice(TINY)],
            *writing(r)[:2], ["check"], ["resize", *r.choice(SIZES)]]


def undo_storm(r):
    return [["key", "ctrl+z", r.choice([30, 200])], ["key", "ctrl+shift+z", r.choice([30, 200])],
            ["key", "ctrl+z", r.randint(1, 40)]]


def paste_sized(r):
    size = r.choice([300, 2000, 6000])
    text = ""
    while len(text) < size:
        text += _text(r, 12) + r.choice([" ", "\n", "\n\n", "\t"])
    return [["type", text]]


def wheel_while_typing(r):
    out = []
    for _ in range(r.randint(3, 10)):
        out += [["type", _text(r, 2)], ["wheel", r.randint(-30, 30)]]
    return out


def save_while_typing(r):
    out = []
    for _ in range(r.randint(2, 8)):
        out += [["type", _text(r, 2)], ["save"]]
    return out


def focus_games(r):
    return [["focus", False], ["sleep", r.choice([0, 50])], ["focus", True], *writing(r)[:2]]


def cover(r):
    return [["cover"]]


def fonts(r):
    return [["key", r.choice(["ctrl+=", "ctrl+-"]), _count(r, 5)], *writing(r)[:2], ["key", "ctrl+0", 1]]


# "both" is changed and write-protected. "late:..." changes once more after the question.
DISK_KINDS = ["replace", "delete", "readonly", "touch", "both", "late:replace", "late:delete", "late:readonly",
              "directory", "directory"]


def disk(r):
    return [["disk", r.choice(DISK_KINDS)], *writing(r)[:2]]


OTHERS = ["replace", "replace", "append", "rewrite", "cut", "delete", "readonly"]


def question(r):
    """Another program or a close request makes v2 ask; the answer comes, comes late, or never."""
    withdraw = r.choice([["key", "Escape", 1], ["type", r.choice(["a", "x y", "\n"])], ["key", "Left", 1],
                         ["key", "Right", 2], ["key", "ctrl+z", 1], ["key", "ctrl+End", 1], ["key", "BackSpace", 1],
                         ["click", round(r.random(), 3), round(r.random(), 3), False]])
    keep = r.choice([["wheel", 3], ["resize", *r.choice(SIZES)], ["cover"], ["sleep", 400], ["save"]])
    save, close = ["ask", r.choice(["save", "save", "saves", "held-save"])], ["ask", r.choice(["quit", "button"])]
    other, more = ["other", r.choice(OTHERS)], ["other", r.choice(OTHERS)]
    out = [other, *writing(r)[:r.randint(0, 2)]]
    return out + r.choice([
        [save, ["answer"]], [save, ["answer"], ["answer"]], [save, keep, ["answer"]],
        [save, withdraw, ["answer"]], [save, withdraw, ["answer"], save, ["answer"]],
        [save, more, ["answer"], ["answer"]], [save, more, ["answer"], save, ["answer"]],
        [save, more, save, ["answer"]], [save, withdraw], [save], [["answer"]],
        [save, close, ["answer"]], [close, save, ["answer"]], [save, close, withdraw, ["answer"]],
        [close, withdraw, ["answer"], save, ["answer"]], [close, ["answer"]], [close, more, ["answer"]],
        [close, keep, save, more, ["answer"]], [save, *save_while_typing(r), ["answer"]],
    ]) + writing(r)[:r.randint(0, 3)]


NORMAL = [(writing, 10), (selecting, 4), (undoing, 4), (scripts, 2), (mouse, 2), (brackets, 2), (cover, 1)]
HOSTILE = [(writing, 5), (selecting, 3), (undoing, 2), (scripts, 2), (mouse, 3), (key_flood, 3),
           (resize_storm, 2), (extreme_window, 1), (small_saves, 2), (undo_storm, 2), (paste_sized, 1),
           (wheel_while_typing, 2), (save_while_typing, 3), (focus_games, 1), (fonts, 1), (cover, 1)]

DISK = [(writing, 4), (disk, 3), (undoing, 1), (save_while_typing, 1), (small_saves, 1)]
ASK = [(question, 9), (writing, 2), (undoing, 2), (selecting, 1), (scripts, 1), (mouse, 1), (save_while_typing, 1),
       (small_saves, 1), (focus_games, 1)]
TABLES = {"normal": NORMAL, "hostile": HOSTILE, "disk": DISK, "ask": ASK}     # "ask" only by --mode


def make(seed, *, bursts=14, files=None, mode=None):
    r = random.Random(f"session/{seed}")
    name = r.choice(files or [n for n in FILES for _ in range(1 if n in ("many-lines", "long-line",
                                                                       "long-solid") else 3)])
    mode = mode or r.choice(["normal", "normal", "hostile", "hostile", "disk", "disk"])
    table = TABLES[mode]
    steps = []
    for _ in range(r.randint(bursts // 2, bursts)):
        burst = r.choices([f for f, _ in table], [w for _, w in table])[0]
        steps += [*burst(r), *([["check"]] if mode != "ask" or r.random() < .4 else [])]
    steps += r.choice([[], [], [["idle"]], [["reopen"], *writing(r), ["check"]], [["close-save"]],
                       [["resize", *r.choice(TINY)], ["close-save"]],
                       [["resize", *r.choice(TINY)], ["close-dirty"], ["check"]], [["repaint"]],
                       [["close-dirty"], ["check"]]])
    case = {"seed": seed, "mode": mode, "file": name, "size": list(r.choice(SIZES)), "steps": steps}
    if mode == "disk" and r.random() < .4:
        case["start"] = r.choice(["absent", "absent", "taken", "no-directory"])
    if r.random() < .25:
        case["early"] = sorted([r.randint(0, 250), *r.choice(TINY + SIZES + EXTREME)]
                               for _ in range(r.randint(1, 12)))
    return case

