# v2-0fv.30 (L2-2b-3): image switches

One mechanism puts another image under the journal's name: a worker builds and syncs `<leaf>.new`, the UI compares,
renames and routes (`switch_state` in `writer.c`), a worker syncs the directory. Between the rename and that sync
nothing new is admitted, so neither of the two images a lost machine may show ever holds a record the other lacks.

## 1. After a lost writeback

A failed barrier says that the kernel may have dropped dirty pages, and no later barrier on that inode can vouch for
them. `journal_reconcile` then builds a copy, record for record, from what the image reads back now.

- **Why a copy and not a new journal of the live state.** An open PREPARED, a command group and a checkpoint slot go on
  after the switch, and their holders keep tokens, cursors and positions. The same records at the same offsets keep all
  of that valid; only `image_epoch` moves, and the writer translates older positions (`carried`).
- **Why a copy from the damaged inode is safe.** Every offset of an image is written with one value only (a retry of a
  held frame repeats it). The worker decodes each record in its place (CRC, sequence, stream position), so what it
  accepts is what was written there. A page that reads back as anything else refuses the copy; the old image stays.
- **The held frame.** A torn frame's bytes are in `journal.frame`. The copy appends it whole, and the switch then
  publishes it once under its original request. So a record that was torn never reconciles as absent: this writer always
  completes it. That covers a FINAL_PENDING with a lost writeback too (v2-0fv.31, Open).
- **Durability.** The copy is sealed with PAD and synced before the rename. After the directory sync everything in it is
  durable, and every waiting barrier is answered.
- **Failure.** A failed attempt answers IO once; the next call tries again. After a rename that reported an error the
  name is looked at: it shows the candidate (route), the old image (discard) or nothing readable
  (`JOURNAL_NAME_UNCERTAIN`, look again at the next call).
- **A barrier in an older image.** The writeback is lost only when the running barrier has come back, and no barrier is
  sent while a switch is under way. So no barrier can end in an image that no longer serves.
- A writer opened without a name (`journal_writer_open`, used by tests) cannot switch; there a loss stays.

What the caller does: call `journal_reconcile` whenever `journal_state` is not HEALTHY, including `WRITEBACK_LOST`,
`NAME_UNCERTAIN` and `PARENT_PENDING`, and after `IO` from it wait for something to change before the next call.

What a kill can leave: `<leaf>.new`, which the next start unlinks and the next switch truncates.

Not covered: on file systems where pages that failed to be written read back as good (dirty pages marked clean, still
cached), the copy is right. Where they read back as the older disk content, the CRC refuses the copy and the journal
stays suspended. That second case needs text from RAM and has its own bead.

A candidate that does not get the name removes its file, at a failed step or when it is given up: on a full disk a partial
copy would keep the last free bytes (found by savectl's author).

## 2. A full image while something is open (A40)

- `claim_take` notes the bytes of the last claim that the limit refused. `journal_reconcile` raises the limit so that this
  claim fits and nothing else does: new limit = end + every promise + the refused bytes (P). Promised credits stay promises.
- It does so only while a cutoff or a command is open, or after a rotation that ended with SOURCE. Otherwise LIMIT stands
  and rotation is the answer.
- A barrier that a cutoff's credit pays for was not refused, so it raises nothing.
- ENOSPC and every other failed write leave a held frame. That is a gap, not a LIMIT, and the number does not move.
- LIMIT cannot occur at the terminal record: from PREPARED on its bytes, request and barrier are reserved (A37). The test
  fills the image to the last byte and ends the save without a raise.

## 3. Ordinary rotation

`journal_rotate` lends the image to a worker, which writes what a start needs of it into `<leaf>.new` (`compact.c`). The old
image serves on; only the switch itself, from the rename to the directory sync, admits nothing.

- **One opinion on what an image means.** The worker reads the old image with the reader and the rule of choice of a start,
  writes the result, and reads its own image back through them. The writer takes its tables from that second reading, as a
  start would. So rotation cannot differ from recovery without both being wrong.
- **When it is refused or given up.** WAIT while a save, command, checkpoint or barrier is open. SUPERSEDED if anything was
  admitted while the worker wrote: the end of the image, both high-waters and every open thing are compared before the rename.
- **What a text rests on.** After a rotation no text needs a file that it did not need before (below).
- **A saved text's mark is dropped where a checkpoint is carried.** To carry it, the image would need a BASE of another text
  at the same boundary, and the next PREPARED would then be unresolved. Unknown costs a prompt.
- **What is left behind.** Finished and cancelled saves, buffers the newest TABS leaves out, keys nothing refers to. The
  header says what SOURCE means afterwards.
- **Positions.** Whatever a position named before the rotation is in the prefix the rotation wrote, so it maps to the end of
  that prefix. What was durable stays durable during the switch, since both images hold it. What was not durable before is
  durable only after the directory sync (`rotate_durable`).
- **What a caller may still hold.** A rotation tells its caller nothing about what it read, so nothing from before it is an
  ASSERT afterwards. A position, read before or after the rotation: any checkpoint covers it, so as `goal.minimum` it asks for
  nothing. A key: carried, or forgotten and then SOURCE. A declaration: a redeclaration must name the same file, prefix and
  location, but may bring the old mtime and ctime. The journal writes the times that its image has, since the reader refuses
  two identities under one key. `rotate_held` tries every call that takes one of the three, also after a second rotation and
  after a lost writeback.
- **Quitting.** `journal_close` waits for a rotation under way. It does not wait where the name or the directory never
  answers: both images hold every record. That goes for the rotation's own request and for barriers asked for since the rename,
  as long as only the journal holds them. A request that the caller still holds makes it wait, as always.
- **The limit** counts from the end of the new image, as at a start.

**What a carried text rests on.** Every origin that serves is one way to have the text. A way needs its own file, if it has
one, and each file that a command after it copies from. A text needs a file if all its ways do. The rotation carries one way, so
it takes one whose files every other way needs too. In this order:

1. The newest, as a start would. It leaves least to carry and keeps the saved mark.
2. The same with its file written out as a checkpoint. Allowed up to 1 MiB (`JOURNAL_SELF_CONTAINED_LIMIT`), or if the image
   holds a way without a file of its own, for then it held the text by value already.
3. The way without a file that covers most, with the commands after it.
4. Another file's way.

A file that does not prove itself during the rotation counts as a way as well: it may be on a disk that comes back. So 1 to 3
are first tried against every way, then against those that serve now. A file whose place the newest way's file has does not
count. The buffer's own save replaced it, and no rename away kept it.

How each origin meets the rule:

| Newest origin | Carried as | Why no file is added |
|---|---|---|
| the empty text, a checkpoint, a BASE without a key | the text by value, then the later commands | it has no file, and no way covers more: a save that ends revokes an older checkpoint |
| an opened file (BASE with a key), nothing older by value | GENERATION and BASE | the only way, needed before |
| an opened file or a finished save, and a way without a file | the file as a checkpoint; or the other way, if it covers more and the commands in between copy from a file (a save ends long after its snapshot, `by_value`) | a checkpoint needs no file, and the later commands belong to the other way too |
| a finished save, and an older file elsewhere | the saved file as a checkpoint up to 1 MiB; above that see the exception | as above |
| an expected binding | never carried as an origin | the older origins speak for it |

The empty text counts only if no origin stands without a file. The checkpoint a rotation writes covers sequence 0, as the empty
text does, and must win (`rotate_rests`; the reviewer's driver found this in my first repair).

**Two exceptions.**

1. A text whose saved file is above 1 MiB, that two or more files could each restore, and that no checkpoint holds: opened from F1,
   saved to F2. Either file sufficed before. Afterwards F2 must be there, or F1 if F2 was away during the rotation. Writing out a
   file of any size at a rotation would be the alternative, and v2-1ph is the bead for it. `rotate_rests` holds the exception to
   this case (`osif`, `osify`). A large text on a checkpoint and ranges of F1, then saved to F2, is no exception as long as F1 is
   there during the rotation: the image held it without F2, so F2 is written out by value (`ocrsf`).
2. A text of any size that rests on a checkpoint and ranges of F1, was saved to F2, and whose F1 is away during the rotation. Before,
   F2 sufficed, or F1 once it was back; afterwards F2 is needed. `way_to_carry` does not count a way by value that does not serve at
   that moment. Found in the second review (MINOR 1, with a change that held in a scratch copy); it is in v2-4al.

The limit at the end of this section (a later chmod of a large saved file) hits the same texts.

**An empty buffer whose save was cancelled** (found by the driver, seeds 6398 and 6500; the delivered version had it too). After
a restart the save counted as a text of the buffer. The rotation did not carry it, so the writer took the text for forgotten
and refused every later record with SOURCE. Now only a record that says the text counts (`says_text`, test `rotate_empty`).

**The random driver** (`journal_storm_test`) on this state: seeds 1 to 10,200, 81,600 starts, 48,174 rotations, no failure;
2,765 MiB written, all in memory (M). It ran 2,550 seeds in each of four processes. One mutant stays green: without the second
pass over the ways that serve now, the choice falls through to step 4 and is the same on every image this writer makes. The
pass stays, since it states the rule for the files that are there.

**Redundant checks.** The review lists five that could go. All stay: for none of them did I prove that another one covers it on
every path, and a storm that stays clean is no proof.

The advisor's rulings of 2026-12-25 on this section (they complete A40):

1. `journal_rotation_blocked` lends `path` until the rotation request is released. For a request that did not end with SOURCE it
   returns false and leaves `*out` untouched.
2. The declaration in the new image may differ from the old one in mtime and ctime (the exception to section 6 of the header)
   only if the file is proven: its identity matches strictly, or its whole content was read through one descriptor and matched a
   recorded whole-content witness, with equal stats before and after. A stat alone never brings new times into the image. A file
   with neither proof is the SOURCE case.
3. The 64 MiB of growth count from the size right after the last successful rotation. After SOURCE or SUPERSEDED growth alone
   triggers nothing. My addition: a start does not know that size and counts from 0. Otherwise a user who types less than
   64 MiB a day would never rotate. The cost is one rotation per start for an image that is honestly larger.
4. Not here: a rotation is refused while the image is in memory (v2-a9c).

A limit of this design: a saved file longer than its witness prefix has no CRC of its whole content after a rotation, because
GENERATION carries only the prefix. If its ctime moves later (chmod, a hard link), the next start cannot prove it. Before the
rotation the PREPARED could. The wire has no place for that CRC, and this bead does not change the wire.

## 4. The self-contained size

`JOURNAL_SELF_CONTAINED_LIMIT` is v1's split at the pin, `FILE_PREFIX_MAX` = 1 MiB inclusive (G). One such checkpoint is
1,059,068 B framed (P), and 63 of them fit into the rotation budget, so nothing calls for a smaller number. What the session does
with it is erratum 9, now in the header; the journal itself does not act on it.

Tracked, not a source of the constant: from the key to the durable COMMIT p50 7.6 ms, max 8.2 ms, 40 runs with a key every
millisecond (M)[AC, load 11.4], 41 MiB written of a 64 MiB cap (`journal_bench --small 40 --cap-mib 64`).

## 5. Where the inherited open items stand

- **A barrier that ends in an older image** cannot happen: no switch starts while a barrier runs, and none runs during a switch.
- **A torn record that reconciles as absent** does not happen in this writer: it holds the frame and completes it, in the old
  image or in the copy.
- **Recovery with an open save** is a start's business (v2-0fv.29). Rotation waits until the save is closed.
- **The save order across a rotation**: `rotate_then_save` and the kill trace `rotate` save before and after a rotation.
- **A chmod before and after a rotation** (v2-5ps): `rotate_chmod` and `rotate_proof`.
- **The edit kernel on a fresh image** (v2-0fv.31, Open): its suite gets a real one now. A command that the loss ended begins
  again in it, and a FINAL_PENDING whose record was torn when the writeback was lost is adopted once, by its first request.
