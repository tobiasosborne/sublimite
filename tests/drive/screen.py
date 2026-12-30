"""Reads the editor's window: where the caret is, and whether the rows show the text.

The caret is a filled block of one colour in both editors. The letters are learned from the
editor itself: a picture of a known line gives the shape of each character. So this finds rows
that show the wrong text, stale or half-drawn letters, but not a letter that is drawn wrongly
in the same way every time; a person looks at those.
"""

import time

import numpy as np

from model import cell_width, column_of, line_end, line_start, next_edge

CARET = {"v1": (112, 173, 234), "v2": (0x22, 0x6b, 0xc0)}
RIGHT = {"v1": 100, "v2": 0}      # v1's minimap, not text
WAIT_S = 2.5        # (E) v1 only: the picture may lag the keys this long under load; a blink is 1 s
INK = 28            # (E) grey levels: less contrast than this inside a cell is no ink
APART = .5          # (E) difference from the expected letter that counts as wrong, as a share of
                    # the ink of the fuller of the two: a missing letter is 1, any colour is 0
CHARS = "".join(map(chr, range(33, 127)))
UNREAD = "unread", "from this picture the start of the row cannot be told"


def shapes_of(cells):
    """Cells of any colours as ink between 0 and 1. cells: (n, height, width, 3)."""
    grey = cells.astype(np.float32) @ np.float32([.3, .59, .11])
    flat = grey.reshape(len(grey), -1)
    paper = np.median(np.concatenate([flat, flat[:, :1]], axis=1), axis=1)[:, None, None]
    ink = np.abs(grey - paper)
    most = ink.max(axis=(1, 2), keepdims=True)
    return np.where(most > INK, ink / np.maximum(most, 1), 0)


class Letters:
    """The shape of every printable ASCII character at one cell size, and the text's top row."""

    def __init__(self, editor, screen):
        """`editor` shows a file whose first line is CHARS; its caret is at the start."""
        first = screen.wait_caret()
        editor.key("Down")
        editor.settle()
        second = screen.wait_caret(other=first)
        if not first or not second:
            raise RuntimeError("calibration: no caret found")
        self.x, self.top, self.width, self.height = *first[:2], first[2], second[1] - first[1]
        picture = editor.settle()
        cells = [picture[self.top:self.top + self.height, x:x + self.width]
                 for x in range(self.x, self.x + self.width * len(CHARS), self.width)]
        blank = np.zeros((1, self.height, self.width), np.float32)
        self.table = np.concatenate([blank, shapes_of(np.stack(cells))])
        self.index = {c: i for i, c in enumerate(" " + CHARS)}
        # Letters must differ from each other, or this finds nothing.
        gaps = np.abs(self.table[:, None] - self.table[None]).mean(axis=(2, 3)) + np.eye(len(self.table))
        if gaps.min() < .01:
            raise RuntimeError("calibration: two characters look alike")


class Screen:
    letters = {}    # role -> Letters, learned once a process

    def __init__(self, editor):
        self.editor, self.role = editor, editor.target.role
        self.read = 0       # pictures whose rows were compared
        self.digits = 3     # v2 has room for three line numbers at least, and never takes room back
        self.colour = np.array(CARET[self.role], np.uint8)

    def background(self):
        r, g, b = map(int, self.editor.picture()[-60, 4])
        return r << 16 | g << 8 | b

    def caret(self, picture=None):
        """(x, y, width, height) of the caret block, or None."""
        picture = self.editor.picture() if picture is None else picture
        hit = (picture == self.colour).all(axis=2)
        rows = np.flatnonzero(hit.any(axis=1))
        if not len(rows):
            return None
        columns = np.flatnonzero(hit.any(axis=0))
        x, y = int(columns[0]), int(rows[0])
        width, height = int(columns[-1]) + 1 - x, int(rows[-1]) + 1 - y
        if height < 6 or width < 3 or hit[y:y + height, x:x + width].mean() < .3:
            return None
        return x, y, width, height

    def status(self, picture=None):
        """The text of v2's last row as it is on the screen, or "" where there is no such row."""
        letters = self.letters[self.role]
        picture = self.editor.picture() if picture is None else picture
        w, h = letters.width, letters.height
        rows, columns = picture.shape[0] // h, picture.shape[1] // w
        if rows < 3 or not columns:
            return ""
        row = picture[(rows - 1) * h:rows * h, :columns * w]
        found = shapes_of(row.reshape(h, columns, w, 3).swapaxes(0, 1))
        away = np.abs(found[:, None] - letters.table[None]).mean(axis=(2, 3))
        return "".join((" " + CHARS)[i] for i in away.argmin(axis=1)).strip()

    def wait_caret(self, other=None, timeout=20):
        end = time.monotonic() + timeout
        while time.monotonic() < end:
            box = self.caret()
            if box and box != other:
                return box
            time.sleep(.02)
        return None

    def judge(self, state, wraps=False, tab=4):
        """None, or (kind, detail) if the caret stays away or a row shows other text. A picture that cannot
        be read may only be an early one, without the last keys: it counts once no later one comes."""
        wrong = None

        def right():
            nonlocal wrong
            picture = self.editor.picture()
            box = self.caret(picture)
            if box is None:     # or blinking: what was wrong while it showed says more
                wrong = wrong or ("caret-missing", "no caret in the window after a key that moves it")
                return False
            wrong = self._rows(picture, box, state, wraps, tab)
            return wrong is None

        if self.role != "v1":
            try:
                self.editor.comes(right)
            except TimeoutError as error:
                return "busy", str(error)
        else:
            end = time.monotonic() + WAIT_S
            while not right() and time.monotonic() < end:
                time.sleep(.02)
        if wrong is UNREAD:
            return None
        self.read += wrong is None
        return wrong

    def _cells(self, text, start, most, tab):
        """The characters of a line, one a cell: " " for a tab's cells; None from the first
        character whose picture is not known."""
        out, end = [], line_end(text, start)
        while start < end and len(out) < most:
            width = cell_width(text, start, len(out), tab)
            if width is None or text[start] >= 0x7f or \
                    next_edge(text, start) > start + 1 and text[start] != 13:    # a combined letter
                return out + [None]
            out += " " * width if text[start] == 9 else chr(text[start])
            start = next_edge(text, start)
        return out

    def _rows(self, picture, box, state, wraps, tab):
        letters = self.letters.get(self.role)
        if letters is None or box[3] > letters.height + 2 or box[3] < letters.height - 4:
            return UNREAD       # not calibrated for this font size
        x, y, w, h = box[0], box[1], letters.width, letters.height
        text, start = state.text, line_start(state.text, state.caret)
        column = column_of(text, start, state.caret, tab)
        if column is None:
            return UNREAD       # a character of unknown width before the caret
        left = x - column * w
        digits = max(1, len(str(text.count(b"\n") + 1)))
        if self.role == "v2":
            self.digits = max(self.digits, digits)
            digits = self.digits - 2
        hidden, rest = divmod(letters.x + (digits - 1) * w - left, w)    # cells scrolled away on the left
        if wraps and hidden:
            return UNREAD       # the caret is in a later row of its line
        if rest or hidden < 0:
            return "caret-place", f"the caret is at x={x}, which is no place for column {column + 1}"
        across = (picture.shape[1] - RIGHT[self.role] - left) // w
        if wraps and line_end(text, start) - start > across - 2:
            return UNREAD
        rows = [(y, start)]
        if not wraps:
            above, at = y - h, start
            while above >= letters.top and at > 0:
                at = line_start(text, at - 1)
                rows.append((above, at))
                above -= h
            below, at = y + h, start
            while below + h <= picture.shape[0] - 3 * h:
                at = text.find(b"\n", at) + 1
                if at == 0:
                    break
                rows.append((below, at))
                below += h
        wanted, cells, places = [], [], []
        for top, at in rows:
            if top < letters.top:
                continue
            line = self._cells(text, at, across, tab)
            known = line[:-1] if line and line[-1] is None else line + [" "] * (across - len(line))
            for i, char in enumerate(known):
                if i >= hidden and (top, i) != (y, column):
                    wanted.append(letters.index[char])
                    cells.append(picture[top:top + h, left + i * w:left + (i + 1) * w])
                    places.append((top, i, char, at))
        if not cells:
            return None
        found = shapes_of(np.stack(cells))
        want = letters.table[wanted]
        ink = np.maximum(want.mean(axis=(1, 2)), found.mean(axis=(1, 2)))
        away = np.abs(found - want).mean(axis=(1, 2)) / np.maximum(ink, .02)
        bad = np.flatnonzero(away > APART)
        if not len(bad):
            return None
        top, i, char, at = places[bad[0]]
        nearest = np.abs(letters.table - found[bad[0]]).mean(axis=(1, 2)).argmin()
        return "wrong-pixels", (f"{len(bad)} cells do not show the text; the first is column {i + 1} of the row at "
                                f"y={top}: expected {char!r}, looks like {(' ' + CHARS)[nearest]!r}, in line "
                                f"{text[at:line_end(text, at)][:80]!r}")
