# The recovery core: replace the journal and savectl

Advisor, 2026-12-30. Tobias: "aggressively deal with these poor design decisions. I totally don't mind completely deleted bad
stuff and starting from a core of truly good code."

This replaces `src/journal`, `src/savectl`, the journal half of `src/edit`, and the recovery, session and save code on
`t3/app-recovery`, `t3/journal-in-memory` and `t3/app-journal-care`. None of those three lands. It supersedes A22-A28, A33, A35 and
A37-A40 wherever they speak of the journal, savectl or the edit fence. Git keeps the old code.

## Why the old design was wrong

It made the journal the authority: an edit was admitted, staged, fenced and acknowledged by it. So a failing journal could refuse
typing, and every failure needed its own way out (credits, embargoes, the raise, rotation, the copy rotation, the image in memory,
the way back). One image shared by all texts tied unrelated files together. The save controller then had to agree with it.

## The one idea

**The text in memory is the truth. A recovery file is a copy derived from it, and can be thrown away and written again at any
time.** Its failure never refuses, delays or undoes an edit or a save. Every repair is the same operation: write a new one from the
live text.

## Recovery files

- One file per unsaved text, `<data>/recover/<id>`. No shared image. A clean text has none.
- **Header:** format version, path ("" if untitled), BASE = the file it rests on (device, inode, size, mtime, and CRC when the whole file was
  read), time. ctime is not part of it, so a chmod changes nothing.
- **Records**, each with length, type and CRC:
  - TEXT: the whole text as runs, each a range of BASE or literal bytes. First record, once.
  - EDIT: replace [off, old_len) by runs; the caret after it.
- A text up to JOURNAL_SELF_CONTAINED_LIMIT (keep its value and derivation) is written with literal runs only, so it needs no BASE.
- One function encodes every edit (typing, paste, undo, redo, compound) from `edit_change` and the new snapshot: original
  spans become BASE ranges while the tree's original IS the header's BASE, all else is literal. `edit` knows nothing about it.
- Append after the commit, with one write, before the frame is submitted. Sync by the existing idle barrier, on a worker.
- `rebuild(snapshot)`, on a worker: write `<id>.new` whole, sync it, append the edits made meanwhile, rename it over `<id>`. It is the only
  answer to: a failed write or sync, a full disk that has room again, a file grown much larger than its text, a record too large for
  the typing path, a BASE that somebody replaced.
- State of a recovery file, one enum: NONE, CURRENT, REBUILDING, OFF(reason). OFF shows "Crash recovery is off: <reason>" and retries
  by a timer while the text is unsaved.

## Saving

One operation, one struct, one enum. Per text at most one save or rebuild at a time; a save replaces a rebuild.

1. UI: take snapshot S. Edits from now on also go to a tail in memory.
2. Worker: look at the destination (questions as today); write the temp file and sync it; write `<id>.new` with BASE = the temp file's
   identity and TEXT = S; sync it and the directory.
3. UI: append the tail to `<id>.new`. Further edits go to both recovery files.
4. Worker: check the destination again, rename the temp over it, sync its directory.
5. UI: saved: rename `<id>.new` over `<id>`, or remove both if nothing was typed since S. Failed: remove `<id>.new`; `<id>` is complete.

If `<id>.new` cannot be written, the save goes on without it, `<id>` is removed after the rename, and recovery is OFF.

In place (hard links, a file the user may write but does not own; step 3): `<id>` is rebuilt with literal runs and synced first, then the
file is overwritten.

## Start

For each `<id>`, alone:
1. If `<id>.new` exists: the file at the path is its BASE: it wins. Otherwise `<id>` wins, and the temp file that `<id>.new` names goes if its
   inode matches.
2. Read records up to the first that is not whole. A bad one with more behind it means damage: what came before is recovered, the file is
   kept aside, the user is told its path.
3. Text equals the file: remove it. BASE is at the path, or the file is absent: an ordinary unsaved text. The file is another version:
   open the file, and make the text **an ordinary unsaved text named NAME.recovered** (the first free name), with a notice. No
   draft state exists beyond this.
4. BASE is needed and gone: keep the file aside under another name, tell the user its path and why, once.

## Rules that hold by construction

- One text per file; Save As onto a file open in another tab is refused. So no text depends on another's save.
- No edit waits for a disk. No checkpoint revokes another: there is one writer per recovery file.
- A kill leaves the text before or after the last edit, never between: one write per edit, with a CRC.

## Accepted limits

- A large text whose BASE another program replaced before we noticed, then a kill: lost, as in A23. The file is kept and named.
- A large file, saved, then an undo of more than a record may hold: recovery is OFF until the next save, and says so.
- Undo history does not survive a kill. The list of clean tabs does not either; a small separate file will hold it when tabs
  come back.

## Evidence

- Fork, SIGKILL before and after every system call that changes a file, in each sequence above, restart, compare with an oracle. The
  sequences are short, so this is exhaustive and not random.
- The same with a write, sync, rename or directory sync that fails once, and one that fails always.
- The random lives of `t3/app-recovery:tests/review/life.py`, and its window cases, on the shipped binary.
- Law 2 and G1 with recovery on.
