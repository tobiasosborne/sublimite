#!/usr/bin/env python3
"""Write the tracked, public export of the v2 tracker: .beads/issues.jsonl.

The repository is public, so every record's `owner` (an email address) is
dropped on purpose, and the tool fails closed: on any problem it exits
non-zero and leaves the tracked file as it was. It refuses
  - an email address left in any key or string of any record,
  - a record that is not an issue (memories stay private),
  - an issue without the v2- prefix: in a linked worktree `bd` resolves to
    v1's database, so run this in the canonical v2 checkout.
"""
import argparse
import json
import os
import re
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
EMAIL = re.compile(r"[\w.+%'-]+@[\w-]+(?:\.[\w-]+)+")


def strings(value):
    """Every string in a decoded JSON value, keys included."""
    if isinstance(value, str):
        yield value
    elif isinstance(value, dict):
        for key, item in value.items():
            yield key
            yield from strings(item)
    elif isinstance(value, list):
        for item in value:
            yield from strings(item)


def public_records(text):
    """The public form of a `bd export` stream; ValueError when it has none."""
    out = []
    for number, line in enumerate(text.splitlines(), 1):
        record = json.loads(line)
        ident = record.get("id", "")
        if record.get("_type") != "issue":
            raise ValueError(f"record {number}: not an issue ({record.get('_type')!r})")
        if not ident.startswith("v2-"):
            raise ValueError(f"record {number}: {ident!r} is not a v2 issue; "
                             "run this in the canonical v2 checkout")
        record.pop("owner", None)
        # The address itself is not printed: the message may be pasted publicly.
        if any(EMAIL.search(s) for s in strings(record)):
            raise ValueError(f"record {number}: {ident} contains an email address")
        out.append(json.dumps(record, ensure_ascii=False))
    if not out:
        raise ValueError("the export is empty")
    return "\n".join(out) + "\n"


def main():
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--input", help="read this `bd export` file instead of running bd")
    parser.add_argument("--output", default=os.path.join(ROOT, ".beads", "issues.jsonl"))
    args = parser.parse_args()
    temporary = args.output + ".tmp"
    try:
        if args.input:
            with open(args.input, encoding="utf-8") as stream:
                text = stream.read()
        else:
            text = subprocess.run(["bd", "export"], cwd=ROOT, check=True,
                                  stdout=subprocess.PIPE, encoding="utf-8").stdout
        public = public_records(text)
        with open(temporary, "w", encoding="utf-8") as stream:
            stream.write(public)
        os.replace(temporary, args.output)
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        print(f"export_beads: {error}; {args.output} is unchanged", file=sys.stderr)
        return 1
    print(f"export_beads: {public.count(chr(10))} issues -> {args.output}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
