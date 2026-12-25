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
  `journal_rotate` answers SUPERSEDED there.
- **A rotation under way** ends first: the move says WAIT until `journal_service` has given the rotation up or finished it. If
  the rotation is stuck at a name nobody can see, its request ends with IO; if at its directory, with OK, like every barrier.
- **DURABLE** then means only that the record is in memory.

## 2. The start in memory (`journal_recover_to_memory`)

The same recovery with the same items, for an image that `journal_recover` answered with IO. It only reads the disk, opens
the image for reading alone, and puts the whole part of it into memory. The writer goes on from there.

- **Whole, torn at the end, or write-protected:** everything is delivered, open saves included. Status OK.
- **Damaged, or not readable to its end:** what is whole in front is delivered. Status DAMAGED, with one evidence under the
  journal's own path, because the image stays there. This also holds when the reading stops exactly between two records,
  where nothing in the bytes shows it.
- **Not readable at all:** an empty session and the same evidence with size 0. **No image, or no directory:** an empty one
  without evidence.
- Copies an earlier start set aside are neither reported nor renamed. Renaming would put the oldest copy over the journal,
  because the report here carries the journal's own name.
- NOMEM stays a refusal.

One fault of the start on the disk is repaired with it: a new image that could not be written whole left its part under
`<journal>.new`, and on a full disk that keeps the last free bytes.

## 3. The way back (`journal_to_disk`, `journal_kept_aside`)

The same switch once more: a worker writes and syncs `<journal>.new`, the UI gives it the journal's name, a worker syncs the
directory. Typing waits as on the way in.

- **Room first.** The caller says how many bytes must stay free after the image (its largest unsaved text). If the disk says
  it has less, the answer is LIMIT before a byte is written (`os_dir_space`).
- **A failure up to the rename** changes nothing: the image in memory serves on. A rename that says it failed is looked at. If
  the name cannot be seen, memory goes on too: under the name is then the old image or the copy, both of this session.
- **A directory that does not sync** is the one failure after the name has changed. The answer is IO, `journal_in_memory` is
  false, typing waits, and `journal_to_memory` ends that as always. Until OK, no record counts as DURABLE.
- **What may be replaced:** only a file whose contents this session has taken over whole. The journal knows it by its inode:
  the image it moved from, or the one a start read as whole or torn at the end. Anything else under the name is kept, also a
  file that came later.

**One correction to A40.** It asks for the foreign image to be renamed aside *first*. Counter-example, run as a mutant: a kill
between the two renames leaves no file under the journal's name. The next start takes that for a first start and begins
empty, while before it found the damaged image, saved its whole part and said so. So the names are exchanged:

1. `<journal>.new` becomes `<journal>.unreported-N`, the next free number, replacing nothing.
2. It and the journal exchange names in one step (`OS_RENAME_EXCHANGE`).
3. `<journal>.unreported-N`, now the foreign image, becomes `<journal>.damaged-M`, replacing nothing. This is the name to tell.

A kill at any point leaves a readable or reported image under the name, and the foreign one in one of these files. If 1 or 2
fails, the answer is DAMAGED for the rest of the session, as A40 wants. If 3 fails, the first name is told, and the next start
tells it again.

## 4. What the application does (v2-0fv.34 or after it; nothing of this is built)

| When | Call or rule |
|---|---|
| `journal_reconcile` left a GAP as it was, or answered IO or NOMEM for the other conditions | Keep the reason (`native_error` of the request that failed). Then `journal_to_memory` every turn until it is not WAIT. RECOVERING, an open command and LIMIT are no reason to move |
| `journal_recover` answered IO | Close that journal, then `journal_recover_to_memory` with the same path and the lock still held. Take its items as always. The row says that crash recovery is off, and why. A DAMAGED evidence with the journal's own path: "The recovery file <path> cannot be used and was left as it is". NOMEM: refuse the start as today |
| The lock is taken | Refuse as today. A start in memory needs the lock too, or two editors would later claim one name |
| `journal_to_memory`: WAIT | Typing and saves wait, keys stay queued. `app_journal_down` is false, or a save would take the direct path |
| `journal_to_memory`: OK | The row says "Crash recovery is off: <reason>" for as long as `journal_in_memory` is true |
| `journal_to_memory`: NOMEM or IO | Typing is refused with the reason and the direct save is the last resort. Try again by the repair clock |
| OK, and a save was under way | Call `savectl_resolve` if its controller is not idle. SAVED: say so. CANCELLED: the file was not replaced; begin the save again **once**, from the look at the file, so that a changed or protected file is asked about |
| A save ends SAVED in memory | "Saved. Crash recovery is off: <reason>" |
| Admission and fence of a save in memory | Refuse it if another text or a kept draft rests on that file. Name the text and what the user can do |
| In memory, and nothing else to do | `journal_to_disk(j, <bytes of the largest unsaved text>)` every turn until it is not WAIT, at most every 5 s (G, the repair interval of t3/app-recovery). Not while a save is under way: its PREPARED would count as on the disk before the directory is synced |
| `journal_to_disk`: OK | The row's message goes. If `journal_kept_aside` is not NULL: "The recovery file that could not be used was kept as <path>" |
| `journal_to_disk`: LIMIT or NOMEM | The message stays, try again by the clock: it cost nothing |
| `journal_to_disk`: IO | Not in memory: `journal_to_memory` at once. In either case double the interval after each IO. A disk that takes the writes and then refuses the sync would otherwise cost 64 MiB every 5 s, that is 45 GiB an hour (P: 720 × 64 MiB) |
| `journal_to_disk`: DAMAGED | Do not try again. The message stays until the end |
| Quit in memory | First `journal_to_disk`, whatever the clock says. If that is not OK: ask about every unsaved text. Never count on the journal to keep one |
| A reply that promises durability | Not while `journal_in_memory` is true |
| Always | The descriptor of the `.lock` file stays open until the process ends. The journal never opens or renames that file |

## 5. Evidence

`tests/journal_memory_test.c` (release, ASan and TSan): the disk fills at each of 7 points of a session with an open save and
an open group, with room for 0, 1 and 40 bytes. After every move the named image is unchanged byte for byte and restarts to
the earlier text; the image in memory restarts to the whole one. Also: every refusal, each place where the disk repair gets
stuck, a checkpoint in the middle, two processes with the lock and a kill, and a process that can reserve nothing more.
The start has a case for each line of section 2, and one for memory that fails at each write.
`savectl_writer_test` moves the journal at five points of a real save, and does each once more with the way back before the
save goes on.

The way back: after each of the 21 cases of the full disk, and at once inside each of the 7 points; a failure at every write,
sync and rename in turn; the rename that lies, seen and unseen; three kinds of foreign file with a failure at each of the three
renames; and a copy of the directory in front of every step, started from as after a kill. 14 planted faults were all found.
A rotation in front of the move is tried at four points, and
one more after the way back.
`journal_writer_fuzz` has both moves as calls (11,394 runs without a finding, 2026-12-25).

What a save needs after the move, seen there: with PREPARED torn or its barrier lost it ends CANCELLED and the second request
saves. With the declaration or FINISHED torn it ends SAVED by itself; with FINISHED's barrier lost, after `savectl_resolve`.

**How long typing waits** (M, [AC], 2026-12-25, load 11, one run each, image in the page cache, `journal_bench --move`):

| Image | Typing waits | Written to disk |
|---|---|---|
| 64.6 MiB (v1's log budget of 64 MiB (G), the harvest's figure) | 149 ms | 64.6 MiB |
| 1034 MiB (what the 2 GB cap on test writes allows) | 2.0 s | 1034 MiB |
| 64.6 MiB, in and back in one run, load 24 | 163 ms in, 245 ms back | 129 MiB |

On the way back one UI turn took 20 ms. That turn renames and gives back the memory of the old image (E: the latter
takes most of it, since it grows with the image). It is part of the 245 ms in which typing waits anyway.

The box was busy, so these are upper observations and not limits. An image that must first be read from the disk takes longer.

## 6. What it does not cover

- **Memory that is really exhausted.** Linux rarely refuses memory; it kills. Seen: under a hard limit of 48 MiB, moving a
  64 MiB image ended the process by SIGKILL, without an error. The named image then holds everything but the record that the
  disk had refused. NOMEM comes only from a refused reservation, an exhausted descriptor table or strict overcommit.
- **A filesystem that cannot exchange two names** (`OS_E_NOTSUP`): no way back past a foreign image. Past our own, a plain
  rename is enough.
- **A quota** that the filesystem does not count in its free space: the attempt then fails while it writes, and typing waits for
  that long at each try.
