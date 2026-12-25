# v2-0fv.29 (L2-2b-2): journal recovery and repair

Files: `src/journal/recover.c` (the session), `choose.c` (which text a buffer gets), `repair.c` (the image file),
`recover.h` (private), and the writer's half in `writer.c`. The calls are the signed ones: `journal_recover`,
`journal_recovery_next`. The public header changed only by L5 erratum 5 (the BUFFER member and its comment).

## 1. What each item's owner must do

Start: `journal_recover(&j, path, pool, reserve, &q)`. Until `journal_request_result(q).status` leaves WAIT, offer every
drained message to `journal_receive(j, m)` **before** `file_msg_decode`: recovery opens source files through the file
module and those messages are its own. Call `journal_service` each turn as always. Then drain `journal_recovery_next(q,
&item)`. Status OK, SOURCE (some text unresolved) and DAMAGED (an image was set aside) all yield a session. Every other
status yields no item, has lost nothing on disk, and leaves a journal that only `journal_close` accepts. After LIMIT, IO
(a full disk too) or NOMEM, L5 shows the journal's path and offers a retry on it. It never starts a fresh journal on
that path: the image there holds the only copy of the text. What to show during a long check, and how to close during
it: `v2-5ps.md` section 2.

Items come in this order: the damage EVIDENCE, one per image set aside and not yet reported; then each BUFFER, an
unresolved one followed at once by its own EVIDENCE; then the CONTROLs by position in the image. Names, images and
payloads live until `q` is released. EVIDENCE names no owner: its place in the order says whose it is.

| Item | Owner | Must do |
|---|---|---|
| BUFFER, tree set | L5, then edit | Take the tree; it has no undo history. `current_id` is its text now. `saved_id` is 0 (unknown, so dirty) or an id whose file was verified during this start. Equal ids mean clean. |
| BUFFER, tree NULL | L5 | Nothing may be shown as this buffer's text. Keep the owner id. The EVIDENCE that follows says why: SOURCE (its file is gone or changed; which of them: `v2-5ps.md` section 2) or LIMIT (no fault slot; the next start can succeed). Offer what the journal holds, see below. Keep the owner in TABS, or no later start delivers it. **Was anything typed?** `current_id` equals the content id in the buffer's newest BASE or FINISHED control exactly when nothing was typed since. On a BASE match reload the file from disk. On a FINISHED match reload it and tell the user that the file changed after the save. Without a match there is unsaved text. |
| BUFFER, `pending` set | savectl | An open save. The matching CONTROL is the SAVE(PREPARED) of this owner. Hand its path and witness to `file_temp_recover`. On a match: append GENERATION with PREPARED's new key from the file as it is now, always, then FINISHED, then `journal_sync(j, pending, position, ..)`, then `journal_cutoff_release`. On FILE_ERR_CHANGED or NOTREG with a tree: a checkpoint first, then CANCELLED naming it. BUFFER does not say which origin the tree stands on, and a CANCELLED with checkpoint 0 would remove the last one if that is this PREPARED. **With a NULL tree: keep the cutoff and write no CANCELLED** until a checkpoint of the buffer exists or the user discards the text. A file on an unmounted drive reads as CHANGED too, and CANCELLED would remove the last origin of the text for good. On FILE_ERR_IO keep the cutoff and retry. |
| CONTROL TABS | L5 | The order and the kept-closed buffers. A buffer that TABS leaves out and that was silent afterwards is not delivered, by this start or any later one, unless it has an open save. One that only TABS names comes as an empty BUFFER. |
| CONTROL VIEW, TARGET, BASE, SAVE | L5, savectl | Apply in the order given; a later one wins. |
| CONTROL GENERATION | edit | The file and key behind the BASE or FINISHED next to it. |
| EVIDENCE, reason DAMAGED | L5 | Tell the user where the original is (`name`), then release the request: the copy gets that name at the release, and the report is not made again. Size 0: the copy cannot be read. Nobody deletes it. |

A tree's ORIGINAL, if it has one, is the generation of the buffer's last BASE or FINISHED, or of its `pending` save.
`journal_range_allowed(j, key)` says whether edit may still refer to it; when it says no, edit writes the literal.

**Example.** The image holds: GENERATION 1 (`/w/a.c`), buffer 7: BASE key 1 id 40, INSERT, SAVE(PREPARED token 2, id
41), VIEW; the process died after the rename. The cursor gives

1. BUFFER {owner 7, current 41, saved 0, tree, pending}: the text of the installed `/w/a.c`;
2. CONTROL GENERATION 1, CONTROL BASE, CONTROL SAVE(PREPARED), CONTROL VIEW.

savectl calls `file_temp_recover`, appends GENERATION 2 and FINISHED token 2, syncs with `pending` as payer and releases
it. The buffer is then clean at id 41. Had another program replaced `/w/a.c`: BUFFER {tree NULL, pending}, EVIDENCE
{SOURCE, the journal's path, the whole image}. savectl then keeps `pending` and writes nothing.

**Offering the literals.** The evidence is the image itself, so the reader is the codec: `journal_plan_read` over it,
find the owner, walk `commands` through `next_owner_command`, and show the bytes of each INSERT frame.

## 2. Choices

- **Nothing on disk changes until everything has succeeded in memory.** The order is: read the image whole, choose,
  rebuild all texts, fund the open saves, then touch the disk. So no memory, an unreadable file or a
  small budget leave the image as it was. A disk step that fails later leaves the old image or the new one, with the copy
  kept and still to report. A start can always be repeated.
- **One rule for the text.** Origins newest first. One serves if it covers the newest BASE, its file proves itself, and
  a dry run of the commands after it succeeds, with every range on a proven file. The dry run is why a half-applied text
  cannot exist: after it, only memory can refuse. Without a BASE the empty text at sequence 0 is the last origin.
- **Two kinds of proof.** A declared generation: strict identity with ctime, and its prefix CRC; if ctime alone moved, the
  whole content instead, where the image knows its CRC (`v2-5ps.md`). The temp of an open
  PREPARED: inode, size and the CRC of the whole content, since our own rename moved the times. The bytes are read
  between two observations of one descriptor. The file module's baseline must equal the proven identity when the tree is
  opened; otherwise the proof is withdrawn and the choice is made again.
- **Ranges stay ranges.** A buffer on a checkpoint whose later commands copy from its own file gets a tree over that
  file, emptied first. Ranges of any other file are copied, at most 1 MiB at a time, by the worker.
- **Torn means exactly one append that stopped.** The tail must agree with the record that had to come next in every
  byte present, no complete record may follow, and it must not be a whole record whose length field was hit. All else is
  damage.
- **Damage is copied aside, then replaced.** `<journal>.new` gets the whole original, is synced and renamed to
  `<journal>.unreported-i`; the directory is synced; then a new image from the valid prefix is synced and renamed over
  the journal. Renaming the original away first is simpler and wrong: a kill between two renames would leave no journal,
  and the next start would open empty without a word. The price is one image of temporary disk. A start that finds its
  own image already kept makes no second copy.
- **A report is made until somebody has had it.** Without this, a start that died after the new image was in place left
  a sound journal, and no later start named the copy. Every start looks for unreported copies and reports them, oldest
  first, with status DAMAGED. The rename to `<journal>.damaged-N` happens when the request is released with the reports
  taken, last copy first, so the numbers never have a gap in front of a copy still to report. At least once, never zero
  times.
- **Unresolved text stays in the image.** The session goes on in the same image, so a later start succeeds if the file
  comes back. The journal never rewrites or drops those records.
- **Saved ids are only kept, never believed.** BASE and FINISHED tie an id to a file. A checkpoint or CANCELLED may keep
  that id; if it names another one, the association is unknown. A TARGET bound elsewhere also makes it unknown. Unknown
  costs a prompt, a wrong "clean" could cost text.
- **An open save comes back right after PREPARED**, with its key claimed and undeclared, even if the image has a staged
  GENERATION. Its owner has to look at the file again anyway, and the file's ctime may have moved since. This needed one
  correction in the header and the reader (sections 2 and 7): a newer staged declaration of the same file replaces an older one (A39, `v2-t30.md`).
  Counter-example to the old text: the process dies after GENERATION, somebody changes the file's mode, the next session
  declares and finishes. The old rule kept the first declaration, whose ctime was gone, so the start after that called
  a text unresolved that lay whole in the file. An active declaration is still never replaced.
- **A terminal ends its own PREPARED only.** Of two open saves on one buffer the newest is handed out.
- **Fresh ids** are numbered past every id a complete record mentions, across all buffers.
- **A37.** Recovery funds, for every open save, GENERATION, FINISHED and one barrier. If those do
  not fit under the byte limit the start is refused with LIMIT. Then a second and third barrier per save as far as there
  is room. The first part fits in the image of a writer with the same limit that died before its GENERATION. A death
  after it has spent those bytes, so each such death in an image without room can end in LIMIT. The public call has no
  such limit.
- **Keys.** A generation that did not prove itself in this start, and the one displaced by an open save, is by-value
  from now on. Staged keys of abandoned saves are never usable.
- **Memory.** The image is read, not mapped: the writer cuts and extends the same file while items still borrow the
  bytes.

## 3. For 2b-3 (rotation)

- A buffer that is unresolved must have its records carried over, or rotation destroys the only copy of its text.
- A rotated buffer that is clean needs its GENERATION and BASE in the new image: recovery takes a saved id from those,
  not from a checkpoint alone.
- An open save whose GENERATION is already in the image needs room for another one. With a budget, rotation is the way
  out of the LIMIT.
- `journal_recover_within` is the call with a byte limit. The public call has none.

## 4. Measurement 2

`bench/journal_recover_bench.c` (`make build/rel/bench/journal_recover_bench`, then run it), 2026-12-25, gcc -O2,
[AC, charging], load 9.6 to 10.3. Two sparse sources of 10 GiB each (G, the brief's class), 832.7 GiB free at the start,
checked against the 1 GiB + 1 MiB the bench asks for. The fixtures are under `build/journal-tests` and are removed on
success, failure and signal. Counts do not depend on load. **Times are left out: the load was never below 2.**

| | buffer on its file, 64 moves of 128 MiB | buffer on a checkpoint, 64 ranges of its own file and 64 x 4 MiB of the other |
|---|---|---|
| text (M) | 18.00 GiB = 10 + 64 x 128 MiB | 8.25 GiB = 64 x 128 MiB + 64 x 4 MiB |
| spans (M) | 128 | 192 |
| descriptors, one per 64 KiB and one per cut (M) | 294,975 (18 GiB / 64 KiB = 294,912) | 135,296 (8.25 GiB / 64 KiB = 135,168) |
| ADD (M) | 0 | 256.0 MiB in 4,097 chunks of 64 KiB (64 x 4 MiB = 4,096 chunks) |

- Peak RSS (M): 286.9 MiB above the 2.1 MiB before the call. 256 MiB of it is ADD; 1 MiB the window, the other 29.9 MiB
  the 430,271 descriptors and the rest, so at most 73 bytes each.
- Scratch: one window of 1 MiB (P, a constant), the image (13,052 bytes here) and its plan.
- Temporary disk: none for a sound or torn image. For a damaged one the image once more, plus its valid prefix (P).
- So only ranges of **another** file cost memory in proportion to their bytes. Ranges of the buffer's own file cost
  descriptors.
- Verifying an open save reads the installed file once, whole, because its content CRC is the only witness (P).
