#!/usr/bin/env python3
"""Fixtures for tools/export_beads.py: the public export drops `owner`, and a
refused export leaves the tracked file byte-identical."""
import json
import os
import subprocess
import sys
import tempfile
import unittest

TOOL = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "..", "tools", "export_beads.py")
ADDRESS = "someone" + "@" + "example.org"
OLD = "the tracked export before this run\n"


def issue(**fields):
    return {"_type": "issue", "id": "v2-aaa", "title": "a title", "owner": ADDRESS, **fields}


class Export(unittest.TestCase):
    def export(self, *records, raw=None):
        with tempfile.TemporaryDirectory() as directory:
            source = os.path.join(directory, "in.jsonl")
            target = os.path.join(directory, "issues.jsonl")
            with open(source, "w", encoding="utf-8") as stream:
                stream.write(raw if raw is not None else "".join(json.dumps(r) + "\n" for r in records))
            with open(target, "w", encoding="utf-8") as stream:
                stream.write(OLD)
            done = subprocess.run([sys.executable, "-B", TOOL, "--input", source, "--output", target],
                                  capture_output=True, encoding="utf-8")
            with open(target, encoding="utf-8") as stream:
                text = stream.read()
            self.assertEqual(sorted(os.listdir(directory)), ["in.jsonl", "issues.jsonl"])
            return done, text

    def refused(self, reason, *records, raw=None):
        done, text = self.export(*records, raw=raw)
        self.assertNotEqual(done.returncode, 0)
        self.assertEqual(text, OLD)
        self.assertIn(reason, done.stderr)
        self.assertNotIn(ADDRESS, done.stderr)

    def test_owner_dropped_everything_else_kept(self):
        kept = issue(notes="caf\u00e9 at 100 %", comments=[{"author": "tobias", "text": "see @reviewer"}],
                     dependencies=[{"depends_on_id": "v2-bbb", "type": "blocks"}])
        done, text = self.export(kept, issue(id="v2-bbb"))
        self.assertEqual(done.returncode, 0, done.stderr)
        rows = [json.loads(line) for line in text.splitlines()]
        del kept["owner"]
        self.assertEqual(rows[0], kept)
        self.assertEqual([row["id"] for row in rows], ["v2-aaa", "v2-bbb"])
        self.assertNotIn(ADDRESS, text)

    def test_address_in_a_comment(self):
        self.refused("v2-aaa contains an email address",
                     issue(comments=[{"author": "x", "text": f"mail {ADDRESS} about it"}]))

    def test_address_in_any_text_field(self):
        for field in ("title", "description", "notes", "close_reason", "created_by"):
            with self.subTest(field=field):
                self.refused("contains an email address", issue(**{field: f"<{ADDRESS}>"}))

    def test_escaped_address(self):
        line = json.dumps(issue(notes=ADDRESS)).replace("@", "\\u0040")
        self.refused("contains an email address", raw=line + "\n")

    def test_memory_record(self):
        self.refused("not an issue", issue(), {"_type": "memory", "key": "k", "value": "v"})

    def test_foreign_tracker(self):
        self.refused("not a v2 issue", issue(id="edit-hagx"))

    def test_empty_and_malformed(self):
        self.refused("empty", raw="")
        self.refused("unchanged", raw="{\n")


if __name__ == "__main__":
    unittest.main()
