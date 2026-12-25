"""What the text, caret, selection and undo history should be after a series of keys.

Written from the signed behaviour (src/cmd/cmd.h, src/viewport/viewport.h, src/indent/indent.h,
src/edit/edit.h), not from the code, over one flat bytes object.

Two things cannot be known from outside: whether two keys were less than 300 ms apart for the
editor (they then undo together), and where a click, a page key or a row of wrapped text lands.
So the model holds a set of states instead of one. An undo adds a state for every place the
group may have begun. An unknown caret is None until a probe (a marker typed and saved) shows
it. Saving throws away the states that disagree with the file; if none is left, that is a fault.
"""

from dataclasses import dataclass, replace
from itertools import zip_longest
from math import gcd
import re
import unicodedata

JOIN_S = 0.30          # (G) edit.h: the longest pause inside one undo group
MAX_WIDTH = 16         # indent.h INDENT_MAX_WIDTH
DEFAULT_WIDTH = 4      # indent.h INDENT_DEFAULT_WIDTH
PREFIX = 64 * 1024     # indent.h INDENT_PREFIX_BYTES
TAB_COLS = 4
EDIT_BYTES, CLUSTER_BYTES = 16384, 4096     # cmd.h: a longer selection is refused, with a message
SAME = -1              # a mark that is wherever the unknown caret is


# -- characters -----------------------------------------------------------------------------

def unit(text, at):
    """(code point or None if invalid, bytes used) at `at`."""
    lead = text[at]
    if lead < 0x80:
        return lead, 1
    size = 2 if 0xc2 <= lead <= 0xdf else 3 if 0xe0 <= lead <= 0xef else 4 if 0xf0 <= lead <= 0xf4 else 0
    if size:
        try:
            return ord(text[at:at + size].decode("utf-8")), size
        except (UnicodeDecodeError, TypeError):
            pass
    return None, 1


def _pictographic(cp):
    return (cp in (0xa9, 0xae, 0x203c, 0x2049, 0x2122, 0x2139, 0x3030, 0x303d, 0x3297, 0x3299)
            or 0x2194 <= cp <= 0x21aa or 0x231a <= cp <= 0x23ff or 0x25aa <= cp <= 0x25fe
            or 0x2600 <= cp <= 0x27bf or 0x2934 <= cp <= 0x2935 or 0x2b05 <= cp <= 0x2b55
            or (0x1f000 <= cp <= 0x1faff and not 0x1f1e6 <= cp <= 0x1f1ff
                and not 0x1f3fb <= cp <= 0x1f3ff))


def kind_of(cp):
    """The grapheme break class, for every character the corpus and the keyboard can produce."""
    if cp is None:
        return "control"
    if cp == 0x0d:
        return "cr"
    if cp == 0x0a:
        return "lf"
    if cp == 0x200d:
        return "zwj"
    if cp == 0x200c or 0x1f3fb <= cp <= 0x1f3ff:
        return "extend"
    if 0x1f1e6 <= cp <= 0x1f1ff:
        return "flag"
    category = unicodedata.category(chr(cp))
    if category in ("Mn", "Me"):
        return "extend"
    if category == "Mc":
        return "spacing"
    if category in ("Cc", "Cf", "Zl", "Zp", "Cs"):
        return "control"
    if _pictographic(cp):
        return "picture"
    return "other"


def _certain(text, at):
    """A place that is a cluster edge whatever stands before it: both neighbours ASCII."""
    return at <= 0 or at >= len(text) or (text[at - 1] < 0x80 and text[at] < 0x80
                                         and text[at - 1:at + 1] != b"\r\n")


def edges(text, start, stop):
    """Cluster edges from the certain edge `start` up to the first one at or past `stop`."""
    out, at, size = [start], start, len(text)
    while at < size and at < stop:
        cp, used = unit(text, at)
        before = kind_of(cp)
        flags, picture = before == "flag", before == "picture"
        at += used
        while at < size:
            cp, used = unit(text, at)
            now = kind_of(cp)
            if before == "cr" and now == "lf":
                pass
            elif before in ("cr", "lf", "control") or now in ("cr", "lf", "control"):
                break
            elif now in ("extend", "zwj", "spacing"):
                pass
            elif before == "zwj" and now == "picture" and picture:
                pass
            elif before == "flag" and now == "flag" and flags:
                flags = False
                before = now
                at += used
                continue
            else:
                break
            if now not in ("extend", "zwj"):
                picture = now == "picture"
            flags = False
            before = now
            at += used
        out.append(at)
    return out


def _start(text, at):
    while not _certain(text, at):
        at -= 1
    return at


def next_edge(text, at):
    if at >= len(text):
        return len(text)
    # From the caret on: an edge is an edge whatever stood before it.
    return edges(text, at, at + 1)[1]


def prev_edge(text, at):
    if at <= 0:
        return 0
    found = [e for e in edges(text, _start(text, at - 1), at) if e < at]
    return found[-1]


def snap(text, at, up=False):
    """The cluster edge at or before `at`, or with `up` at or after it."""
    if _certain(text, at):
        return at
    edge = [e for e in edges(text, _start(text, at), at + 1) if e <= at][-1]
    return next_edge(text, edge) if up and edge != at else edge


SEPARATORS = set(b"./\\()\"'-:,.;<>~!@#$%^&*|+=[]{}`~?")
SPACES = {0x20, 9, 0xb, 0xc, 0x85, 0xa0, 0x1680, *range(0x2000, 0x200b), 0x2028, 0x2029, 0x202f,
          0x205f, 0x3000}


def word_class(text, at):
    cp, _ = unit(text, at)
    if cp in (0x0d, 0x0a):
        return "newline"
    if cp in SPACES:
        return "space"
    return "separator" if cp in SEPARATORS else "word"


def word_right(text, at):
    pos, wanted = at, None
    while pos < len(text):
        now = word_class(text, pos)
        if now == "newline":
            return next_edge(text, pos) if pos == at else pos
        if wanted and now != wanted:
            return pos
        if now != "space":
            wanted = now
        pos = next_edge(text, pos)
    return pos


def word_left(text, at):
    pos, wanted = at, None
    while pos > 0:
        before = prev_edge(text, pos)
        now = word_class(text, before)
        if wanted and now != wanted:
            return pos
        if now == "newline":
            return before if pos >= at else pos
        if now != "space":
            wanted = now
        pos = before
    return pos


def line_start(text, at):
    return text.rfind(b"\n", 0, at) + 1


def line_end(text, at):
    """Before the line break of the line that holds `at` (before a CRLF's CR)."""
    end = text.find(b"\n", at)
    if end < 0:
        return len(text)
    return end - 1 if end > 0 and text[end - 1] == 0x0d else end


def cell_width(text, at, column, tab=TAB_COLS):
    """Cells of the cluster at `at`, or None where the width is not this model's business."""
    byte = text[at]
    if byte == 9:
        return tab and tab - column % tab
    if 0x20 <= byte < 0x7f:
        return 1
    cp, _ = unit(text, at)
    if cp is not None and 0xa0 < cp < 0x250 and cp != 0xad:
        return 1
    return None


PLAIN = bytes(range(0x20, 0x7f))


def column_of(text, start, at, tab=TAB_COLS):
    if not text[start:at].translate(None, PLAIN):
        return max(0, at - start)       # a cell a byte: long lines need the shortcut
    column = 0
    while start < at:
        width = cell_width(text, start, column, tab)
        if width is None:
            return None
        column += width
        start = next_edge(text, start)
    return column


def at_column(text, start, column, tab=TAB_COLS):
    """The last edge of the line at `start` whose column is at most `column`; None if unknown."""
    end, now = line_end(text, start), 0
    if not text[start:end].translate(None, PLAIN):
        return start + min(column, end - start)
    while start < end:
        width = cell_width(text, start, now, tab)
        if width is None:
            return None
        if now + width > column:
            break
        now += width
        start = next_edge(text, start)
    return start


@dataclass(frozen=True)
class Style:
    tabs: bool
    width: int
    eol: bytes


def detect(text, v1=False):
    """The indentation and line break of a file, from its first 64 KiB. v2 takes the most frequent
    change of leading spaces from line to line, v1 what divides all of them."""
    whole = len(text) <= PREFIX
    lines = text[:PREFIX].split(b"\n")
    crlf = sum(line.endswith(b"\r") for line in lines[:-1])
    lf = len(lines) - 1 - crlf
    if not whole:
        lines = lines[:-1]
    tabs = spaces = divisor = 0
    before, changes = None, [0] * (MAX_WIDTH + 1)
    for line in lines:
        body = line.lstrip(b" \t")
        lead = line[:len(line) - len(body)]
        if not body.strip(b" \t\r"):
            continue
        if b"\t" in lead:
            tabs += 1
            continue
        spaces += bool(lead)
        divisor = gcd(divisor, len(lead))
        if before is not None and 2 <= abs(len(lead) - before) <= MAX_WIDTH:
            changes[abs(len(lead) - before)] += 1
        before = len(lead)
    width = divisor if v1 else changes.index(max(changes)) if any(changes) else 0
    return Style(tabs > spaces, width if 0 < width <= MAX_WIDTH else DEFAULT_WIDTH,
                 b"\r\n" if crlf > lf else b"\n")


# -- state ----------------------------------------------------------------------------------

@dataclass(frozen=True, eq=False)
class Node:
    """One edit. The nodes of a history form a chain through `parent`."""
    parent: object
    off: int
    removed: bytes
    inserted: bytes
    before: tuple   # caret and mark
    after: tuple
    kind: str       # "type", "backspace", "delete", or "other", which never joins
    hard: bool      # an undo group certainly begins here
    when: float


@dataclass(frozen=True, eq=False)
class State:
    text: bytes
    caret: int = 0      # None: unknown until a probe
    mark: int = 0
    column: object = None   # the column that Up and Down keep, or "unknown"
    node: object = None
    redo: tuple = ()        # tops of the groups that redo brings back
    groups: tuple = ()      # (base, top) of the groups an undo or redo has shown
    sealed: bool = True     # the next edit begins a new undo group
    odd: int = 0            # how often this path split or joined a group against the clock
    within: object = None   # (least, most) place of an unknown caret

    def key(self):
        return self.text, self.caret, self.mark, self.column, id(self.node), \
            tuple(map(id, self.redo)), tuple((id(a), id(b)) for a, b in self.groups), self.sealed


@dataclass
class Profile:
    """Where v1, the calibration target, differs from v2."""
    v1: bool = False


class Model:
    def __init__(self, text, *, profile=Profile(), wraps=False, limit=600):
        self.profile, self.wraps, self.limit = profile, wraps, limit
        self.style = detect(text, profile.v1)
        self.tab_cols = None if profile.v1 else self.style.width     # v1 guesses it from the file
        self.states = [State(text)]
        self.seen = {text}      # every text since the last confirmed save

    # -- the set ------------------------------------------------------------------------

    def _each(self, step):
        out, keys = [], set()
        for state in self.states:
            for after in step(state):
                key = after.key()
                if key not in keys:
                    keys.add(key)
                    out.append(after)
        self.states = out
        if sum(len(s.text) for s in out[:50]) < 2_000_000:
            self.seen.update(s.text for s in out)

    def repeated(self, step, most):
        """`step` happened between 0 and `most` times: a held key."""
        every = list(self.states)
        for _ in range(most):
            step()
            every += self.states
        self.states = every
        self._each(lambda s: [s])

    def ambiguous(self):
        return len(self.states) > 1

    def crowded(self, keys=1):
        """Too many states to follow `keys` more keys through in a few seconds: a check thins them out."""
        size = sum(len(s.text) for s in self.states)
        return len(self.states) > self.limit or size > 64_000_000 or len(self.states) > 1 and size * keys > 4e9

    def unknown_caret(self):
        return any(s.caret is None for s in self.states)

    def matches(self, data):
        return [s for s in self.states if s.text == data]

    def saved(self, data):
        """The file holds `data` after a save. False if no state agrees."""
        agree = self.matches(data)
        if not agree:
            return False
        least = min(s.odd for s in agree)
        places = {}     # if some have to go, not all states with the caret at one place
        for s in agree:
            if s.odd == least:
                places.setdefault((s.caret, s.mark), []).append(replace(s, sealed=True))
        turns = zip_longest(*places.values())
        self.states = [s for turn in turns for s in turn if s is not None][:self.limit]
        self.seen = {data}
        return True

    def best(self):
        return min(self.states, key=lambda s: s.odd)

    # -- edits --------------------------------------------------------------------------

    def _splice(self, s, off, remove, new, kind, when, caret=None, mark=None):
        if not remove and not new:
            return s
        old = s.text[off:off + remove]
        text = s.text[:off] + new + s.text[off + remove:]
        caret = off + len(new) if caret is None else caret
        mark = caret if mark is None else mark
        up = not self.profile.v1        # inside a cluster v2 takes its end, v1 its start
        caret, mark = snap(text, caret, up), snap(text, mark, up)
        if s.caret != s.mark:
            kind = "other"
        prior, joins = s.node, False
        if not s.sealed and prior is not None and kind == prior.kind and kind != "other":
            end = prior.off + len(prior.inserted)
            joins = {"type": off == end, "delete": off == prior.off,
                     "backspace": off + remove == prior.off}[kind]
        node = Node(prior, off, old, new, (s.caret, s.mark), (caret, mark), kind, not joins, when)
        return State(text, caret, mark, None, node, (), s.groups, False, s.odd)

    def _range(self, s):
        return min(s.caret, s.mark), max(s.caret, s.mark)

    def insert(self, char, when):
        new = char.encode()

        def step(s):
            lo, hi = self._range(s)
            if new == b"}":
                lo = self._brace(s.text, lo, hi)
            kind = "type" if lo == self._range(s)[0] else "other"
            yield self._splice(s, lo, hi - lo, new, kind, when)
        self._each(step)

    def _brace(self, text, lo, hi):
        """A } on a blank line takes back one indent stop."""
        start = line_start(text, lo)
        lead, tail = text[start:lo], text[hi:line_end(text, hi)]
        if lead.strip(b" \t") or tail.strip(b" \t"):
            return lo
        stops, column = [start], 0
        for i, byte in enumerate(lead, start + 1):
            column = self.style.width if byte == 9 else column + 1
            if column == self.style.width:
                stops.append(i)
                column = 0
        if column:
            return stops[-1]
        return stops[-2] if len(stops) > 1 else start

    def newline(self, when):
        def step(s):
            lo, hi = self._range(s)
            start = line_start(s.text, lo)
            lead = s.text[start:lo]
            lead = lead[:len(lead) - len(lead.lstrip(b" \t"))]
            eol = self.style.eol
            if self.profile.v1:
                end = s.text.find(b"\n", lo)
                end = s.text.rfind(b"\n", 0, lo) if end < 0 else end
                eol = b"\r\n" if end > 0 and s.text[end - 1:end] == b"\r" else b"\n"
            yield self._splice(s, lo, hi - lo, eol + lead, "other", when)
        self._each(step)

    def tab(self, when):
        def step(s):
            lo, hi = self._range(s)
            start = line_start(s.text, lo)
            whole = hi - start <= EDIT_BYTES
            if not self.profile.v1 and hi - lo > EDIT_BYTES:
                yield s
                return
            if b"\n" in s.text[lo:hi] and not self.profile.v1:
                yield self._shift(s, lo, hi, True, when) if whole else s
                return
            new = b"\t"
            if not self.style.tabs and not self.profile.v1:
                column = column_of(s.text, start, lo) if whole and lo - start <= CLUSTER_BYTES else 0
                if column is None:
                    raise Unmodelled("Tab after a character of unknown width")
                new = b" " * (self.style.width - column % self.style.width)
            yield self._splice(s, lo, hi - lo, new, "type" if self.profile.v1 else "other", when)
        self._each(step)

    def unindent(self, when):
        self._each(lambda s: [self._shift(s, *self._range(s), False, when)])

    def _shift(self, s, lo, hi, deeper, when):
        """One level more or less at the start of every line of the selection."""
        start = at = line_start(s.text, lo)
        if hi - start > EDIT_BYTES and not self.profile.v1:
            return s
        out, caret, mark, change = b"", s.caret, s.mark, 0
        while True:
            end = s.text.find(b"\n", at)
            stop = len(s.text) if end < 0 else end + 1
            line = s.text[at:stop]
            taken, column = 0, 0
            added = (b"\t" if self.style.tabs else b" " * self.style.width) if deeper else b""
            if not deeper:
                while taken < len(line) and column < self.style.width and line[taken] in b" \t":
                    column = self.style.width if line[taken] == 9 else column + 1
                    taken += 1
            moved = []
            for old, now in ((s.caret, caret), (s.mark, mark)):
                if old >= at:
                    now = at + change + len(added) + max(0, old - at - taken)
                moved.append(now)
            caret, mark = moved
            out += added + line[taken:]
            change += len(added) - taken
            at = stop
            if end < 0 or stop >= hi:
                break
        if out == s.text[start:at] or len(out) - len(line) > EDIT_BYTES \
                and not self.profile.v1:
            return s
        # One splice over whole lines: what matters outside is the text and one undo step.
        node = Node(s.node, start, s.text[start:at], out, (s.caret, s.mark), (caret, mark),
                    "other", True, when)
        return State(s.text[:start] + out + s.text[at:], caret, mark, None, node, (), s.groups,
                     False, s.odd)

    def erase(self, forward, word, when):
        def step(s):
            lo, hi = self._range(s)
            if lo == hi:
                if forward:
                    hi = (word_right if word else next_edge)(s.text, lo)
                else:
                    lo = (word_left if word else prev_edge)(s.text, lo)
            kind = "other" if word and not self.profile.v1 else "delete" if forward else "backspace"
            yield self._splice(s, lo, hi - lo, b"", kind, when)
        self._each(step)

    # -- undo ---------------------------------------------------------------------------

    def undo(self):
        def step(s):
            if s.node is None:
                yield s
                return
            known = s.groups[-1] if s.groups and s.groups[-1][1] is s.node else None
            text, node, odd = s.text, s.node, s.odd
            while True:
                text = text[:node.off] + node.removed + text[node.off + len(node.inserted):]
                base = node.parent
                pause = 0 if node.hard or base is None else node.when - base.when
                if known:
                    ends = base is known[0]
                else:
                    ends = True
                if ends:
                    split = 0 if known or node.hard or pause > JOIN_S / 3 else 1
                    groups = s.groups[:-1] if known else s.groups
                    yield State(text, *node.before, None, base, s.redo + (s.node,), groups, True,
                                odd + split)
                    if known or node.hard:
                        return
                odd += pause > JOIN_S * 2
                node = base
                if node is None:
                    return
        self._each(step)

    def redo(self):
        def step(s):
            if not s.redo:
                return [s]
            top, chain, text = s.redo[-1], [], s.text
            node = top
            while node is not s.node:
                chain.append(node)
                node = node.parent
            for node in reversed(chain):
                text = text[:node.off] + node.inserted + text[node.off + len(node.removed):]
            return [State(text, *top.after, None, top, s.redo[:-1], s.groups + ((s.node, top),),
                          True, s.odd)]
        self._each(step)

    # -- motion -------------------------------------------------------------------------

    def move(self, name, extend=False):
        if self.unknown_caret():
            return self.point(extend=extend)
        if name in ("Prior", "Next") or (self.wraps and name in ("Home", "End", "Up", "Down")):
            return self.point(extend=extend, name=name)

        def step(s):
            lo, hi = self._range(s)
            text, caret, column = s.text, s.caret, None
            if name == "Left":
                to = lo if lo != hi and not extend else prev_edge(text, caret)
            elif name == "Right":
                to = hi if lo != hi and not extend else next_edge(text, caret)
            elif name == "word-left":
                to = word_left(text, caret)
            elif name == "word-right":
                to = word_right(text, caret)
            elif name == "doc-start":
                to = 0
            elif name == "doc-end":
                to = len(text)
            elif name in ("Home", "End"):
                to = self._home(text, caret) if name == "Home" else line_end(text, caret)
            elif name in ("Up", "Down"):
                to, column = self._vertical(s, -1 if name == "Up" else 1)
            else:
                raise Unmodelled(name)
            mark = s.mark if extend else SAME if to is None else to
            moved = to != caret or mark != s.mark
            yield replace(s, caret=to, mark=mark, column=column,
                          sealed=s.sealed or moved or to is None)
        self._each(step)

    def _home(self, text, caret):
        start, end = line_start(text, caret), line_end(text, caret)
        at = start
        while at < end and word_class(text, at) == "space":
            at = next_edge(text, at)
        return start if at == caret else at

    def _vertical(self, s, way):
        start = line_start(s.text, s.caret)
        column = s.column if s.column is not None else column_of(s.text, start, s.caret, self.tab_cols)
        column = "unknown" if column is None else column
        if way < 0:
            if start == 0:
                return 0, column
            to = line_start(s.text, start - 1)
        else:
            end = s.text.find(b"\n", s.caret)
            if end < 0:
                return len(s.text), column
            to = end + 1
        return (None if column == "unknown" else at_column(s.text, to, column, self.tab_cols)), column

    def select_all(self):
        self._each(lambda s: [replace(s, caret=len(s.text), mark=0, column=None, sealed=True)])

    def point(self, *, extend=False, both=False, name=None):
        """The caret went somewhere: by a click, or by the motion `name` over rows this model
        does not lay out. With `both` (a drag) the mark did too."""
        def step(s):
            within = None
            if name and s.caret is not None:
                within = {"Up": (0, s.caret), "Prior": (0, s.caret),
                          "Down": (s.caret, len(s.text)), "Next": (s.caret, len(s.text)),
                          "Home": (line_start(s.text, s.caret), line_end(s.text, s.caret)),
                          "End": (s.caret, line_end(s.text, s.caret))}[name]
            mark = None if both else s.mark if extend else SAME
            yield replace(s, caret=None, mark=mark, column=None, sealed=True, within=within)
            if not s.sealed:    # it may have gone nowhere, which ends no undo group
                yield replace(s, caret=None, mark=mark, column=None, within=within)
        self._each(step)

    def escape(self):
        """In v2 it changes nothing; v1 may let go of the selection."""
        if not self.profile.v1:
            return
        self._each(lambda s: [replace(s, sealed=True), replace(s, mark=s.caret, sealed=True)])

    def seal(self):
        self._each(lambda s: [replace(s, sealed=True)])

    def maybe_seal(self):
        self._each(lambda s: [replace(s, sealed=True), s])

    # -- probes -------------------------------------------------------------------------

    def probed(self, marker, data, when):
        """`marker` was typed where the caret was unknown, and saved as `data`. An error text,
        or None and the caret is known again."""
        # A lone joiner or accent after the caret combines with the first letter, and the caret
        # then stands behind both.
        found = list(re.finditer(marker[:1] + rb"((?:[\xcc\xcd].|\xe2\x80\x8d|\xe2\x83\x9d|\xef\xb8\x8f)*)"
                                 + marker[1:], data, re.DOTALL))
        if len(found) != 1:
            return "the probe is not in the file exactly once"
        at, rest = found[0].start(), found[0][1] + data[found[0].end():]
        out = []
        for s in self.states:
            hi = len(s.text) - len(rest)
            if hi < at or s.text[:at] != data[:at] or s.text[hi:] != rest:
                continue
            if s.mark is not None and (at != hi if s.mark == SAME else s.mark not in (at, hi)):
                continue
            to = hi if s.mark == at else at
            if s.within and not s.within[0] <= to <= s.within[1]:
                continue
            if snap(s.text, at) != at or snap(s.text, hi) != hi:
                continue
            whole = replace(s, caret=to, mark=at + hi - to, within=None)
            new = marker
            for i in range(len(new)):
                whole = self._splice(whole, *((at, hi - at) if not i else (whole.caret, 0)),
                                     new[i:i + 1], "type", when)
                self.seen.add(whole.text)
            if whole.text == data:
                out.append(whole)
        if not out:
            return "the text around the probe is not the text before it, or it is out of place"
        self.states = out
        self.seen.update(s.text for s in out)
        return None


class Unmodelled(Exception):
    """The generator asked for something whose answer the model does not know."""

