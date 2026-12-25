# v2-5ps: the file's mode changed after a finished save, then the editor died

Conditions: the advisor, 2026-12-25. Code: `content_attested` in `src/journal/choose.c`, `journal_recovery_abandon` in
`recover.c`. No wire change and no new record.

**Problem.** A GENERATION proves its file by a strict identity that includes ctime. `chmod`, `chown` or a new hard link
moves ctime and no byte. If the editor then dies, the text that stands on the saved file was called unresolved although
the file held all of it.

## 1. What recovery does now

If volume, inode, size and mtime match, ctime alone differs, **and** the image knows the CRC of the whole content, the
worker reads the file once, whole, through one descriptor. Descriptor and name are looked at before and after, and all
four must show the same identity and times. On a match the file counts as the recorded one, with the ctime of the
descriptor after the read. Every later check in this start compares with that ctime.

Who knows the whole content:

| Origin of the text | Whole CRC from | chmod, then kill |
|---|---|---|
| FINISHED save, any size | the witness of its PREPARED, which stays in the image | resolves |
| opened, never saved, at most 4,096 bytes | the GENERATION's prefix CRC, which covers all of it | resolves |
| opened, never saved, over 4,096 bytes | nobody | **unresolved** |
| saved, then the journal was rotated, over 4,096 bytes | nobody: PREPARED is gone | **unresolved** (see 4) |

Every other start reads what it read before. A file that differs in inode, size or mtime is not read at all.

Cost, only in the case above: one read of the file. 100 MiB took 248 to 284 ms cold and 68 to 74 ms warm (M, 2026-12-25,
[AC], load 10.6, so an upper figure and no gate); 10 GiB would be 25 to 29 s cold (E, times 102.4). Each start pays it
again until the next save, because nothing is recorded.

## 2. What L5 has to do

1. `journal_recover` as before. While the request is at WAIT the window may open and draw.
2. Each turn: receive, service, then `journal_recovery_checking(q, &now)`. True: say "Checking `now.path`", `now.done` of
   `now.size` bytes. False: no file to name. The first note comes when a read begins, then one every 64 MiB. A full
   mailbox drops a note; the next one says more.
3. The user closes the window during the check: `journal_request_release(q)`, then receive and service until
   `journal_close(j)` returns OK. The read stops at its next 1 MiB window and the image is untouched. This holds for
   every step before the image is changed. Once the last step has begun (cut a torn tail, set a damaged image aside), it
   is brought to its end, and the next start finds that.
4. An unresolved buffer (tree NULL, EVIDENCE with reason SOURCE): keep its owner id in TABS (as CLOSED_KEPT if it has no
   tab). **A buffer that TABS leaves out is not handed out by any later start**, unless it has a later record of its own
   or an open save. Its records are still in the image, but no call returns them.
5. Tell the user why. Take the buffer's newest BASE or FINISHED control and the GENERATION control of its key, and
   compare that identity with the file now:

| The file now | What to say |
|---|---|
| gone | the file is missing |
| inode, size or mtime differs | another program changed or replaced the file |
| ctime alone differs, whole content known (the first two rows of section 1) | the file's content is not the saved one: recovery read all of it. It says the same if the read failed or the file changed during it, so try the next start before the user gives the draft up |
| ctime alone differs, whole content not known (the last two rows) | the file's attributes changed, and whether its content did cannot be checked |

   Known means: the control is a FINISHED whose SAVE(PREPARED) is still in the image, or the GENERATION's `prefix_len`
   equals its `identity.size`.

6. Opening the file again is a new owner and a new key. It neither deletes nor overwrites the draft, which later starts
   deliver again as in 4.

## 3. Choices

- **Releasing the request is the way to stop.** Nobody can take an item after that, so the rebuilt texts have no reader
  and going on would only repair an image behind the user's back. A separate call would leave a trap: whoever only
  releases waits half a minute for a 10 GiB read. Before this, release at WAIT let the start run to its end; no caller
  outside the tests did that.
- **Compared is what the save wrote**, not the prefix CRC of the GENERATION: buffer and undo history stand on the saved
  text.
- **The writer keeps the recorded identity**, not the accepted one: a key may be declared again only with the identity it
  has in the image.
- **The name is looked at as well as the descriptor.** A rename already moves the inode's ctime. A folder that is renamed
  above the file does not, and then the text would come from a file the user no longer has under that name.

## 4. Not covered

- The two unresolved rows above. Closing them needs a whole-content CRC for files that were only opened, which is a read
  of every opened file, or a wire change.
- **For rotation (2b-3).** Rotation drops PREPARED, so a file that this start accepted by its content would be unresolved
  after the next kill. Rotation has to declare such a file in the new image with the times it has when rotation looks.
- savectl compares ctime with its own TARGET. After a chmod it may still ask "changed on disk" at the next save. That is
  a prompt, not a loss.
- A shared writable mapping can change bytes that were already read without moving a time until writeback. The strict
  check has the same gap.
