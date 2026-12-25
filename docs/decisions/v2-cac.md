# v2-cac: one question for the characters no font has

**Before.** Every character the loaded faces lack started one `fc-match`, also when no font on the machine has it. A file
with 256 such characters started 256 processes, one after the other.

**Now.** The first missing character of a font bank starts one `fc-list -f '%{charset}\n' : charset` on the BULK worker. Its
answer becomes one bit per code point (0x110000 / 8 = 136 KiB (P), prepaid in the bank). A character outside the set is
settled MISSING without a process. For every other character `fc-match` is asked as before, once per face that joins.

**Invariant.** The set contains every character `fc-match` can return a font for, and it never chooses a font. So the font
that wins is the one fontconfig names, and an error in the set's favour costs only the old question.
A user's fontconfig rule that edits `charset` itself can break this: a character it hides from `fc-list` but not from
`fc-match` shows as missing. No rule installed here does so (review, MINOR 1).

**Why the list does not choose.** The bead asked for one list with coverage and fontconfig's order. `fc-list` has no
order. `fc-match -a` has one, but it is not the order of a match: "the first font in it with the character" differed from
`fc-match` for 52 of 528 sampled characters (M, fontconfig 2.15, 1401 faces), among them kana and Han (AR PL UMing by match,
Droid Sans Fallback by list). The likely cause, not proven, is that a sorted answer weighs the language differently.

**Which list.** Asking for the charset element alone makes fontconfig print equal sets once: 0.64 MB in 99 ms against
2.19 MB in 239 ms for one line per face (M, [AC], medians of 15, load 19 to 24). Both hold the same 86,113 characters as
`fc-match -a`, and the same 1,487 for the variable font of the fixture.

**When the answer is no use.** Exit status, a cut line, a malformed or descending range, no line at all, a time-out or no
`fc-list`: the bank's set is UNREADABLE and each character is asked for as before. A cancelled question leaves the set
UNASKED, and the next character asks again.

**What waits.** Nothing on the UI thread. A waiting character paints background only, as F7 of the font spec has it; the
question mark is for settled refusals.

**Fonts installed while the editor runs.** The set is as old as its bank. A new font's characters are found after the next
change of the font size, which makes a new bank, or after a restart. Before, a character not yet seen in the window
could find a new font at once.

**Figures** (M, [AC], load 4.7 to 5.6, old and new in turn, the shipped binary, file opened to last change of the picture)

| Text | Before | After |
|---|---|---|
| 256 characters no font has, 2 runs | 15.0 s, 13.1 s | 0.22 s, 0.21 s |
| 1440 Han, median of 5 | 0.75 s | 0.83 s |
| Han, Hebrew, emoji, Hangul, median of 5 | 0.45 s | 0.52 s |
| the same with an empty font cache, 1 run | 3.11 s | 3.16 s |

Text whose characters do have a font pays the one question, 0.07 to 0.08 s here and about 0.15 s at load 13 to 15. The last
pictures of old and new are equal pixel for pixel in every row, and for private-use characters. The load was above the rule's 2,
so the small differences are indicative only.

**Tests** (`tests/font_system_test.c`): `one_query` failed first with 0 `fc-list` and 256 `fc-match`; `unreadable_query`;
`same_font` holds each joining face against `fc-match`'s own answer on the machine's fonts, kana first and Han first. It
needs a font with kana and Han and fails without one.
