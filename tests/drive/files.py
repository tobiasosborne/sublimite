"""The files the attack edits. Each is a function of a seed, so a failure can name it."""

import random

SOURCE = b'''#include <stdio.h>

/* Adds what is given on the command line. */
int main(int argc, char **argv)
{
    long sum = 0;
    for (int i = 1; i < argc; i++) {
        if (argv[i][0] == '-') {
            fprintf(stderr, "no options: %s\\n", argv[i]);
            return 1;
        }
        sum += strtol(argv[i], NULL, 10);
    }

    printf("%ld\\n", sum);
    return 0;
}
'''
PROSE = ("The morning ferry left without them. Nobody on the quay seemed surprised, least of all the "
         "harbour master, who had watched the pair argue about tickets for a quarter of an hour.\n\n"
         "\"There is another at noon,\" he said, \"and it is seldom full.\"\n\n"
         "They walked back through the market, past the crates of plums and the radio that nobody "
         "had switched off, and sat down where the wall was warm.\n").encode()
MIXED = ("Grüße aus Köln, naïve café, Straße\n"
         "combining: e\u0301 a\u0308 o\u20dd n\u0303o\n"
         "emoji: 😀 👍🏽 👩‍💻 ❤️ 👨‍👩‍👧‍👦 end\n"
         "flags: 🇩🇪🇫🇷🇯🇵 end\n"
         "CJK: 漢字かな交じり文 한국어 end\n"
         "RTL: שלום עולם and مرحبا بالعالم end\n"
         "plain line\n").encode()


def _lines(rng, count, words=8):
    vocabulary = "alpha beta gamma_1 delta(x) == {epsilon} zeta; eta, theta->iota \"kappa\"".split()
    return [" " * (4 * rng.randrange(4)) + " ".join(rng.choices(vocabulary, k=rng.randrange(words)))
            for _ in range(count)]


def _invalid(rng):
    broken = [b"\xff", b"\xfe", b"\xc3", b"\xe2\x82", b"\xf0\x9f\x98", b"\xed\xa0\x80", b"\xc0\xaf",
              b"\x80", b"\xf5\x80", b"\xc3\xa9"]
    return b"\n".join(b"ok " + b" mid ".join(rng.choices(broken, k=3)) + b" end" for _ in range(20)) + b"\n"


# name -> (file name, content). The extension decides whether v2 wraps: .txt does, .c does not.
FILES = {
    "empty": ("empty.c", lambda r: b""),
    "source": ("source.c", lambda r: SOURCE),
    "tabs": ("tabs.c", lambda r: SOURCE.replace(b"    ", b"\t")),
    "prose": ("prose.txt", lambda r: PROSE),
    "no-newline": ("nonl.c", lambda r: b"first\n  second line\nlast without newline"),
    "crlf": ("crlf.c", lambda r: SOURCE.replace(b"\n", b"\r\n")),
    "mixed-eol": ("mixed.c", lambda r: b"".join(
        line.encode() + r.choice([b"\n", b"\r\n", b"\r\n", b"\r", b"\n\r\n"]) for line in _lines(r, 30))),
    "long-line": ("long.c", lambda r: b"before\n" + b" ".join(b"word%05d" % i for i in range(20000)) + b"\nafter\n"),
    "long-solid": ("solid.txt", lambda r: b"x" * 100_000 + b"\nafter\n"),
    "many-lines": ("many.c", lambda r: "\n".join(_lines(r, 100_000)).encode() + b"\n"),
    "invalid": ("invalid.c", _invalid),
    "nul": ("nul.c", lambda r: b"a\0b\0\0c\n\0\nplain\n\x01\x02\x1b[31mred\x7f\n"),
    "mixed-scripts": ("scripts.c", lambda r: MIXED),
    "mixed-wrapped": ("scripts.txt", lambda r: MIXED * 3 + PROSE),
    "blank": ("blank.c", lambda r: b"\n" * 200),
    "spaces": ("spaces.c", lambda r: b"        \n    \t  \n\t\t\n   x\n        y  \n"),
}
SMALL = [n for n in FILES if n not in ("long-line", "long-solid", "many-lines")]
WRAPPED = {n for n, (name, _) in FILES.items() if name.endswith(".txt")} | {"long-line"}


def content(name, seed):
    return FILES[name][1](random.Random(f"{name}/{seed}"))
