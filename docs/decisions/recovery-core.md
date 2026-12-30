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
time.** Its failure never refuses or undoes an edit or a save; a save may wait for its write to end. Every repair is the same
operation: write a new one from the live text.

## Recovery files

- One file per unsaved text, `<data>/recover/<id>`. No shared image. A clean text has none.
- **Header:** format version, path ("" if untitled), BASE = the file the text rests on, time.
- **Identity of a file:** size and CRC where the whole content was read or written by us; otherwise inode, size and mtime. Never the
  device number (it changes over a reboot) nor ctime (a chmod changes nothing).
- **Records**, each with length, type and CRC:
  - TEXT: the whole text as runs, each a range of BASE or literal bytes. First record, once.
  - EDIT: replace [off, old_len) by runs; the caret after it.
  - SAVED{k, path, identity}: the text as of record k is exactly this file. It promises nothing about a rename.
- **Invariant:** the content named by TEXT or by any SAVED, plus the edits after it, is the text. So whichever of them the disk
  still holds, the answer is the same.
- **BASE always means the header's BASE.** Edits use ranges of it only while the tree's original is that file and no save has taken its
  snapshot since the file was made. From the first save on, every run is literal.
- A text up to JOURNAL_SELF_CONTAINED_LIMIT (keep its value and derivation) is written with literal runs only, so it needs no BASE.
- A clean text that is edited gets a TEXT of one run, all of its file, whatever its size (or literal, by the rule above).
- One function encodes every edit (typing, paste, undo, redo, compound) from `edit_change` and the new snapshot. `edit` knows
  nothing about it.
- Append after the commit, with one write, before the frame is submitted. Sync by an idle barrier, on a worker.
- **Every file is born as `<id>.tmp`**, locked, written, then renamed to `<id>`. The lock is on the file and held while its text is open.
  So two editors can run, and each has recovery for its own texts. A `.tmp` of our own that cannot be locked, or whose rename finds
  no file, is a failed rebuild: OFF and retry, never a write to it.
- **rebuild:** a worker writes `<id>.tmp` from a snapshot and syncs it; the UI appends the edits made meanwhile and renames it. It is the only
  answer to: a failed write or sync, a disk that has room again, a record too large for the typing path, a BASE that somebody
  replaced. Its BASE is the version we read or last saved, never one that another program just put there. If it would hold more literal bytes than the threshold above which files are mapped, it is not tried: OFF until the next save.
  There is no rebuild for growth: a save empties the file.
- **Only the UI renames or removes** a recovery file, and only when no job of that text runs. A discard waits for the job, unlinks,
  then releases the lock.
- **`recover/` itself is synced** after `<id>` by every barrier and by step 4 of a save, and after a removal. All syncs run on a worker.
- A clean text that is edited while it is being saved gets no `<id>` before the save ends; the state shows it at once.
- State, one enum: NONE, CURRENT (`<id>` holds every edit), REBUILDING, OFF(reason). Appends happen in CURRENT only, so nothing is ever
  written behind a hole. OFF shows "Crash recovery is off: <reason>" and retries by a timer while the text is unsaved.

## Saving

One operation, one struct, one enum. Per text at most one save or rebuild at a time. A save waits for a running rebuild; if that
takes longer than a moment the row says "Saving…".

1. UI: take snapshot S at record k, after that wait.
2. Worker: look at the destination (questions as today); write the temp file and sync it.
3. UI: if CURRENT, append SAVED{k, path, identity of the temp}.
4. Worker: sync `<id>` and `recover/`; check the destination again, rename the temp over it, sync its directory.
5. UI: saved and nothing typed since S: remove `<id>`. Otherwise it stays as it is. Until the directory sync has succeeded `<id>` is
   neither removed nor rebuilt.

- **Failed** means before the rename: the file is untouched and `<id>` still complete. A directory sync that fails after the rename is
  retried; the file is ours, nothing is undone.
- If SAVED cannot be appended or synced, the save goes on without it, the state is OFF, and `<id>` is removed in step 5.
- After every save, whatever its outcome: a text with unsaved edits whose file is not CURRENT is rebuilt.

In place (hard links, a file the user may write but does not own; step 3): never for a mapped text, whose own bytes would change
under it; offer Save As. Otherwise `<id>` is rebuilt with literal runs and synced first. If that fails the user is asked, with the
ordinary question, because a crash in mid-write would then destroy the file.

## Start

Delete each `<id>.tmp` that can be locked and is still the file at that name. For each `<id>` of which the same holds, alone (one without
a whole TEXT promised nothing and is deleted silently):
1. Read records up to the first that is not whole. A bad one with more behind it means damage: what came before is recovered, the file is
   kept aside, the user is told its path.
2. The newest SAVED whose file is at its path: the text is that file plus the edits after k. None: from TEXT.
3. Read from TEXT while a SAVED names another path than the header's (non-empty) one: always `.recovered`, named after that SAVED.
   Text equals the file: remove `<id>`. The file it rests on is at the path, or the path is free: an ordinary unsaved text. The file is
   another version: open the file, and make the text **an ordinary unsaved text named NAME.recovered** (the first free name), with a
   notice. No draft state exists beyond this.
4. BASE is needed and gone: show the user its path and why, then keep the file aside under another name. A kill between the two shows
   it twice, never not at all.
5. Every text brought back is rebuilt under the same `<id>`, with its new path and BASE, before its first append.
6. Before `<id>` is removed or rebuilt because of what a file holds, that file and its directory are synced: the rename that put it
   there may not be durable yet.
7. Two `<id>` for one path (two editors, both killed): the second is `.recovered`.

## Rules that hold by construction

- One text per file; Save As onto a file open in another tab is refused. So no text depends on another's save.
- No edit waits for a disk. No checkpoint revokes another: there is one writer per recovery file.
- A kill leaves the text before or after the last edit, never between: one write per edit, with a CRC.

## Accepted limits

- A large text whose BASE another program replaced before we noticed, then a kill: lost, as in A23. The file is kept and named.
- A mapped text with unsaved edits after a save, or typed during one, that needs a rebuild (one failed append, one huge undo): recovery is OFF until the
  next save, and says so. A rebuild on top of the saved file would need another mechanism; not worth it.
- SAVED could not be written (the row said OFF), then a kill between the rename and step 5: a saved text over the self-contained
  limit may be reported lost, and after a Save As it can come back under the old name.
- A mapped text that was clean and is edited while it is being saved: OFF until the next save.
- Edits typed while a rebuild runs, then a kill: lost. Two files whose size and CRC agree are taken for the same.
- Undo history does not survive a kill. The list of clean tabs does not either; a small separate file will hold it when tabs
  come back.

## Evidence

- Fork, SIGKILL before and after every system call that changes a file, in each sequence above, restart, compare with an oracle. The
  sequences are short, so this is exhaustive and not random.
- The same with a write, sync, rename or directory sync that fails once, and one that fails always.
- The random lives of `t3/app-recovery:tests/review/life.py`, and its window cases, on the shipped binary.
- Law 2 and G1 with recovery on.

## Changed after the adversarial read (2026-12-30)

The first version wrote a second recovery file in every save. It could let a torn file win, resurrect a discarded text, and overwrite a
mapped text's own bytes. The SAVED record replaced it (reader's proposal; its model found no loss in 33,620 states of kills and
power loss). That was the one design round.

The model of the amended page found eight more cases, each closed by one sentence above. With them, no kill or power loss in 351,634
editor states loses text without a failed write, sync, rename or lock (bounds: 2 saves and about 4 edits per life, one fault kind at a
time, one crash in Start). The model stays as the oracle of the C kill tests. The design is closed: from here a counterexample comes
from the running C code.
