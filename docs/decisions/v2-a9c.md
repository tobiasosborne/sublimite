# v2-a9c: the journal's image in memory

A40 decides it, [the proposal](v2-savectl-without-journal.md) gives the reasons. This page says what is built and what the
application has to do. It rests on the image switch of [v2-0fv.30](v2-0fv.30.md).

## 1. The move (`journal_to_memory`, `journal_in_memory`)

The same switch with another target. A worker copies the image record for record into an unnamed memory file
(`os_file_memory`), with the frame the disk refused; the writer then serves from there. There is no rename and no directory
sync, and not one byte of the named image changes.

- **From where it can start:** a gap, a lost writeback, a name that cannot be seen, a directory that does not sync, or a
  healthy journal. It waits for a worker that still has the named image.
- **If it fails** (no memory, an image that does not read back) the call says so once. The journal is as it was, and a
  directory sync that was owed is owed again.
- **A sealed end that never went out** belonged to the image before, so the switch forgets it. Otherwise the next barrier
  would come back with an old epoch and count as a lost writeback.
- **In memory** a repair stays in memory, and LIMIT gives way with nothing open too: no rotation comes to make room.
  `journal_rotate` has to answer SUPERSEDED there (v2-0fv.30, ordinary rotation).
- **DURABLE** then means only that the record is in memory.

## 2. What the application does (v2-0fv.34 or after it; nothing of this is built)

| When | Call or rule |
|---|---|
| `journal_reconcile` left a GAP as it was, or answered IO or NOMEM for the other conditions | Keep the reason (`native_error` of the request that failed). Then `journal_to_memory` every turn until it is not WAIT. RECOVERING, an open command and LIMIT are no reason to move |
| WAIT | Typing and saves wait, keys stay queued. `app_journal_down` is false, or a save would take the direct path |
| OK | The row says "Crash recovery is off: <reason>" for as long as `journal_in_memory` is true |
| NOMEM or IO | Typing is refused with the reason and the direct save is the last resort. Try again by the repair clock |
| OK, and a save was under way | Call `savectl_resolve` if its controller is not idle. SAVED: say so. CANCELLED: the file was not replaced; begin the save again **once**, from the look at the file, so that a changed or protected file is asked about |
| A save ends SAVED in memory | "Saved. Crash recovery is off: <reason>" |
| Admission and fence of a save in memory | Refuse it if another text or a kept draft rests on that file. Name the text and what the user can do |
| Quit in memory | Ask about every unsaved text. Never count on the journal to keep one |
| A reply that promises durability | Not while `journal_in_memory` is true |
| Always | The descriptor of the `.lock` file stays open until the process ends. The journal never opens or renames that file |

## 3. Evidence

`tests/journal_memory_test.c` (release, ASan and TSan): the disk fills at each of 7 points of a session with an open save and
an open group, with room for 0, 1 and 40 bytes. After every move the named image is unchanged byte for byte and restarts to
the earlier text; the image in memory restarts to the whole one. Also: every refusal, each place where the disk repair gets
stuck, a checkpoint in the middle, two processes with the lock and a kill, and a process that can reserve nothing more.
`savectl_writer_test` moves the journal at five points of a real save.

What a save needs after the move, seen there: with PREPARED torn or its barrier lost it ends CANCELLED and the second request
saves. With the declaration or FINISHED torn it ends SAVED by itself; with FINISHED's barrier lost, after `savectl_resolve`.

**How long typing waits** (M, [AC], 2026-12-25, load 11, one run each, image in the page cache, `journal_bench --move`):

| Image | Typing waits | Written to disk |
|---|---|---|
| 64.6 MiB (v1's log budget of 64 MiB (G), the harvest's figure) | 149 ms | 64.6 MiB |
| 1034 MiB (what the 2 GB cap on test writes allows) | 2.0 s | 1034 MiB |

The box was busy, so these are upper observations and not limits. An image that must first be read from the disk takes longer.

## 4. What it does not cover

- **Memory that is really exhausted.** Linux rarely refuses memory; it kills. Seen: under a hard limit of 48 MiB, moving a
  64 MiB image ended the process by SIGKILL, without an error. The named image then holds everything but the record that the
  disk had refused. NOMEM comes only from a refused reservation, an exhausted descriptor table or strict overcommit.
- The start in memory and the way back are commits of their own.
