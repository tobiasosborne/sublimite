# Saving and typing when the crash journal is unusable (proposal)

**Approved by the advisor on 2026-12-25 with conditions: A40 in [the amendments](wave0-plan-amendments.md), which wins where they differ (the start rule).**

Base v2 da53f7df, read beside t3/journal-rotation and t3/app-recovery (both with uncommitted work, 2026-12-25).
"Seen" was run in scratch copies; everything else is read from the code.

**Proposal: the journal moves into RAM.** When the disk refuses it, the image switch of t3/journal-rotation copies the
image record for record, but into an unnamed memory file (`memfd`). The writer goes on there, healthy. The old image
stays under its name, untouched. The row says "Crash recovery is off: <reason>", a save says "Saved. Crash recovery is
off: <reason>". Once there is room, the same switch copies the image back to disk under the journal's name.
Seen, with under 30 lines added to that branch (22 in its writer): a torn key, a half-written group and an open save went on in RAM; one
failed way back changed nothing; after the next one a restart found every text whole.

## 1. What each part needs

- **edit: nothing.** Typing, undo and redo are recorded as always, only in RAM. No phase changes, and undo by reference
  stays valid because declarations and embargoes move with the image.
- **savectl: no state and no call.** The questions for a changed and a protected file stay as they are. A save under way:
  - *before PREPARED*: a torn record waits and goes on after the move. After a lost writeback savectl withdraws
    (`SAVE_FAILED`, nothing replaced); L5 then admits the save once more without asking.
  - *after PREPARED*: the move completes the torn frame and answers the barrier; the rename follows.
  - *after the rename*: GENERATION and FINISHED go to the RAM image; the answer is SAVED.
- **journal**: `journal_move(j, to_memory)` and `journal_in_memory(j)`. Header: "While the image is in memory, DURABLE means
  only that the record is in it. A kill leaves the named image, an earlier state of every text."
- **L5**: the trigger, both messages, the way back, the start rule in 3. Quit first tries the way back. If that fails it asks
  about every unsaved text, and never counts on the journal to keep one.
- **If the move fails too** (no memory, or the image does not read back): typing is refused as today and the direct save of
  t3/app-recovery stays as the last resort, with its fault in 4 repaired.

**For the advisor:** this suspends A23 rule 2 (PREPARED on disk before the rename) while recovery is off.

## 2. When it is unusable, and the way back

Unusable: a torn record whose one retry failed; a lost writeback, an uncertain name or an unsynced directory once the
repair on disk has failed. Not: RECOVERING, an open command, or LIMIT (memory does not help; the rising limit does).

Way back: try at most every 5 s (G, app-recovery's repair interval), and only if the disk has room for the whole image plus the
largest unsaved text, so that a save still fits. Order cannot be lost: the image is copied whole and sequences continue.
**Nothing typed in between is lost, and undo history survives.** Cost: the image is written once (P). Typing waits during both
copies, its keys queued and not refused; how long is unmeasured. RAM: the image, plus at least 41 B per key (P, 32 + 8 + 1).

## 3. What the next start makes of the old image

It is always a true earlier state, never a mixture. This matters only after a kill or a power cut while recovery was off.

| Old image holds | Result | What keeps old text off the new file |
|---|---|---|
| a text resting on the replaced file, saved or typed on | UNRESOLVED (seen) | the file must prove itself: inode, size, times, CRC |
| the same in another tab | UNRESOLVED. While running, L5 refuses the save, at admission and in the fence, and names that tab | the same proof |
| an open PREPARED, that very save completed | finished properly, clean | CRC of the whole content |
| an open PREPARED, the file saved again since | conflict: checkpoint text or UNRESOLVED | the same CRC |
| **a text by value, or begun empty** | **the older text stands in the tab as "unsaved" (seen)** | **only the question before a save: Ctrl+Enter then puts the old text over the newer file (seen)** |

The last row needs a **start rule in L5**: if the target is not the recorded version, compare the bytes. Equal: the text is
clean. Different: open the file itself, and the journal's text beside it as a detached draft, "older text from the crash
journal". The same rule ends today's false alarm, where a text saved without a journal comes back as unsaved.

## 4. Simpler alternatives, and what defeats them

- **L5 writes the file itself, around savectl** (t3/app-recovery today). Seen there:
  - If the journal fails after the rename, the answer is SAVE_FAILED although the file holds the text, and the next save
    asks about our own file.
  - With two mapped hard links, saving one makes the other unsaveable (`ERR_SOURCE`): its text is trapped.
  - After the way back, undo and more typing, a kill leaves the text UNRESOLVED.
- **edit types on without records and resumes later.** Records have no revision, so recovery cannot see the gap. Seen: `A6Z789`
  with one unrecorded deletion came back as `A0Z123456789`, without a warning. Resuming would need a checkpoint of each
  text by value that closes while nobody types; a key recorded before it closed gave `o!ld` (seen).

## 5. The disk of the user's file is full

savectl on v2 already does all that is asked: seen on the journal double and the real writer, with room for 0 and for 3
bytes. The old file is whole, no temp is left, the error is `NOSPC`, the text is kept, and the next save works. **No test in the repo
shows it with a full disk.** The nearest is "temp sync refused" (`s_custody_handovers`: a failing fsync, no second save). The
probe's scenario should go in (about 35 lines with its fault hook). 2.14 does not use savectl yet, only the same temp writer in `file`.
If both are on one full disk, both messages show, and the text is only in RAM until there is room.

## 6. Size and order (E, from the prototype and the functions named)

About 70 lines in journal and os (memory file, free space, `journal_move`), 70 in L5, none in edit and savectl. Tests: the move at
each phase of a save and inside a group; a failing way back; a kill at each step of both moves; the rows of 3; the full disk of 5.

1. t3/journal-rotation lands. One fault to repair first: a failed copy leaves its partial `.new`, which on a full disk
   takes the last free space.
2. **Smallest version that never traps text**: the move into RAM, both messages, the quit rule, and the repaired last resort.
   Recovery then stays off until a restart.
3. The start rule. It is needed with every design, and t3/app-recovery needs it now.
4. The way back.
5. Its own bead: a start with an unreadable image, or on a full disk, ends with exit 1 today. It could begin in RAM and leave
   the old image alone.
