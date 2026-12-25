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
