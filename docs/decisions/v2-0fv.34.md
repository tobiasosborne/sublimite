# v2-0fv.34: minimal application layer, choices made while building it

Contract: `wave1-app-spec.md`. This file records only what the contract left open.

Parts 1 and 2 are complete at commit `b0f70603`. Parts 3 to 5 (recovery, compaction, protected save) wait on branch
`t3/minimal-app-parts-3-5` for v2-0fv.29, .30 and .32. The preview (v2-g1m) is described at the end.

## Turn and wait

* One turn: drain the connection, repair the journal once, run the FIFO head once, route pool mail, service
  buffers, saves and session, flush. `app_work_pending` is true when the turn changed something, the pool has mail or
  the journal is runnable. A turn that changed nothing would change nothing when repeated, so the loop sleeps.
* `app_wait_fd` is added to `app_loop.h`: main has to nest the app's wait set and the signed declarations name no
  accessor.
* The head waits (a command stays first in the FIFO and nothing overtakes it) only for these, each with its end:

  | Waits for | Ended by |
  |---|---|
  | the active owner's open | OPENED, or its failure, which refuses the head with OPEN_FAILED |
  | an admitted edit's further slices | its last slice; a journal gap hands it over, reports SUSPENDED and frees the head |
  | a gap at the admission of a record | repair on any later turn |
  | room for a LIST or READ reply | the parent reading |

## Commands

* A command keeps its call (id and prepaid reply credits) until its final reply. Three credits of 512 bytes are taken
  before the command enters the FIFO, so no effect can lack room for its answer.
* A failed open that was active leaves the active slot in OPEN_FAILED: input is refused until SWITCH, NEW or OPEN.
* An edit the journal holds torn is answered SUSPENDED, then APPLY when the image has it whole. Meanwhile further
  edits of that owner are refused; other commands run.
* A decode refusal is answered in FIFO order, so replies to commands that complete at once stay in order.
* LIST whose reply exceeds half the connection buffer is refused with CAPACITY.

## Caret

* `app_caret_snap` is the one rule of A34. It snaps forward: what is typed next follows what was typed last. Callers:
  SELECT, every published change (typing, plans, undo, redo), and clicks.

## Counting and maintenance

* The newline table of a mapped original is owned by its job, one message per chunk, adopted only at an idle boundary.
* `edit_maintain`'s `more` is kept per buffer; a published change sets it again.

## Preview (v2-g1m)

* **The window is a second client of `app_buffers`.** `app_window.c` turns events into the same calls the stream
  makes. One loop serves both. A motion is answered by the layout it causes, so input behind a motion waits for that
  layout, not for its frame.
* **A fresh journal per run**, `preview-<clock>.journal` in v2's data directory, created exclusively. It is opened with
  `journal/writer.h`, whose header keeps it to the journal and its tests: the brief orders this exception, and
  `journal_recover` replaces it. A clean end removes the image, a crash leaves it. Nothing reads it yet, which is what
  the title says.
* **Text reaches the page cache with its key and the disk within a second.** The first text since the last barrier starts
  1 s (G); then one VIEW record and one sync cover everything before them. Text typed meanwhile is owed the next one.
* **A broken journal**: the row says so, every change is refused, and motions, save and quit work. A clean quit then
  leaves without the writer's own close, which would wait for a repair that cannot come, and removes the image.
* **Save** is `file_save_write` on a worker, against the state the file had when it was opened or last saved. The worker
  looks at the file first, and that one look gives both facts a request must agree to: it changed, and its owner may not
  write it (`needs`). A save that misses one ends HELD with nothing written. A request that agrees replaces exactly the
  version found, never by force, so another change in between is held again. What is no longer a regular file cannot be
  replaced by any answer, so nothing asks: the save fails. No journal record tells of the save until savectl does it.
* **The key that asks never answers** (advisor, 2026-12-25; it replaces "the same request again"). Close over unsaved
  text, save over another program's change and save over a file whose owner may not write (its mode is kept) each ask,
  and only **Ctrl+Enter**, on either Enter key, answers. Another Ctrl+S, Ctrl+Q or close asks anew, at any speed, so a
  double press of them, or one held over a change of the focus, gives nothing up.
  * The answer counts when the question was **presented** (render's PRESENTED for the accepted frame that shows it, or
    a later one) and the key went down after that, by the X server's own clock (v2-34a). Once PRESENTED is known, plat
    adds nothing to a property of the window (`PLAT_MARK`), and the PropertyNotify brings the server's time. A press
    carries the mark (`plat_key.mark`) if it is read after that notice and its own time is later. Both times are the
    server's, so neither a late reader nor a grab matters: while another program holds the keyboard the server keeps
    keys back and sends them later, but with the time of the press. The place of a key among the requests, tried
    first, tells only when it was sent, and let such a key answer (docs/reviews/step1-answer-marker-landing-opus.md).
    Times count whole milliseconds and wrap after 2^32 of them, 49.7 days (P). The same millisecond does not count,
    which costs one more press at worst. A time of 0 is none, so a program that sends made-up key events without a time
    cannot answer. A question left standing for 24.8 days has to be asked again. Wayland gives a key's time no defined
    base (wl_keyboard.key), so its backend will need another way to keep plat.h's promise for keys the compositor holds
    back. Before the mark Ctrl+Enter does nothing: it neither answers, edits nor
    withdraws, and it is not remembered. A mark whose notice is late or lost leaves the question to be withdrawn or
    asked again, as does a frame the server discards; one that plat refuses as BUSY is sent again.
  * **The key that answers never asks** (advisor, 2026-12-25). What an answered save finds beyond the agreed facts (the
    file changed again, is now write-protected, or is gone) is a notice in the row. Nothing is replaced, the text stays
    unsaved, and Ctrl+Enter then does nothing, so a double press cannot answer what its first half caused. Ctrl+S asks
    for everything that holds by then. A Ctrl+S, Ctrl+Q or close made while the answered save runs asks at its end.
  * The answer is a press known to be made here. After a focus change or another program's keyboard grab the X server
    repeats a key that is still down, and the repeat of a key pressed elsewhere looks like a new press. plat therefore
    marks such presses `stale`: from every FocusIn and EnterNotify each key counts as down already, until the server's
    list (KeymapNotify, which follows both) leaves it out or its release is told. A layout change marks the keys it
    forgets. A missing or late list so costs one press more and never gives an answer. A Ctrl held before is fine.
    It stays a PLAT_PRESS, and only the answer looks at the mark. Where a hotkey program grabs Ctrl+Enter and replays
    it, the press is stale too, since the server sends nothing that tells the two apart: there the question cannot be
    answered, only withdrawn.
  * It withdraws with its message: Esc, any edit, a caret move by key or click, or another command.
  * It holds for the facts the question named and the version of the file that was found (`found`), no newer one. A file
    both changed and protected has one question that names both, and one answer.
  * Ctrl+Enter is not in `cmd`'s table and means nothing without a question. `app_window` takes "an Enter key" from the
    table and adds the Ctrl.
  * It can be answered only while the window shows all of it. The painter tells whether the row held the whole message, and
    a window lower than three rows has no such row. Every new size, map or unmap takes "shown" back until the next frame
    with the question is presented: X reports a frame as presented for an unmapped window too (M, Xvfb: mode COPY). A window
    behind another one counts as shown. What cannot be answered can be withdrawn, or answered once the window is larger.
  * Where the text cannot be painted, the window's title is the place of the question; it counts as presented once plat
    has taken it, since X gives no word on a title; the mark follows it on the same connection. It is told again after
    each new size or map. It does not stand in for a row that is too narrow.
  * The row keeps the question before the position and the name. It needs its own length and 5 cells (the name's first
    cell, the modified mark, three spaces): 71 columns for the longest, 64 for a file changed and
    protected, 44 for the two others. Narrower, the row says "Widen the window to answer"
    in its place and Ctrl+Enter does nothing.
  * The command stream has one parent that decides, so its SAVE agrees to the mode at once. A mouse alone cannot
    discard until the prompt of step 3.
* **A save asked for while one runs follows it**, without consent, when the first left something unsaved or failed. A
  close that waits, waits for both.
* **A name without a file is an empty text bound to it**, expected absent; a file that appears first is a change like any
  other, and a directory that does not exist is told by the save. Anything else that cannot be opened leaves an untitled text, and the title claims no name.
* **An outcome is told by its count, not by its state** (`saves_ended`): a save can start and end between two looks, and
  two in a row can end alike. The other comparisons in `outcomes` and `title` are of states that are shown, where only
  the latest counts; a failed open is a state that the next open leaves; the stream answers each command by its call.
* **A new character is a repaint, a new message too.** A frame that is already begun shows what held then, so whatever
  changes behind it asks for another (`FRAME_AGAIN`).
* **A mapped file changed by another program** can no longer be painted, and the status row belongs to the same frame. So
  the window's title says it. Each key tries once more; nothing repeats by itself. `check-run` has the case with a small
  file, on a machine the preloaded library makes look small.
* **The size may change before the window is built.** The lease is the first startup step, because it alone names a size
  and plat refuses an old one as STALE. plat numbers a size and queues its event under one lock, so the newer one is on
  its way and is the retry.
* **Size, damage and the loss of the display overtake input; input and close keep their order.** `receive` reads plat
  dry into a ring of plat's own capacity (P: 256, one paused, one close). A full ring stops listening to plat, which
  would otherwise wake every wait. Taking nothing from the ring is no progress, so a waiting editor sleeps.
* **No command waits for a size.** A window with less than two chrome rows and one of text is bound as if it had them,
  and the server clips. Without a layout a motion gets no answer and everything behind it waits.
* **What the front of the ring may wait for**, and why the end of the wait never stands behind it: the surface (read
  ahead); the renderer's opening, a pending answer (a layout: the reader's wake, and the renderer's or font's before
  it can begin; after 3 failed bindings (G) the motion is given up); the open of the file (its worker and the journal;
  when the journal cannot record it, keys are dropped); a healthy journal's edit (the journal's own turns). On a
  journal that is not healthy an edit that must wait is refused, since the repair may never come. One wait has no
  bound: an open on a file system that never answers. No text of the user exists then, but a close pressed after a
  letter waits with it.
* **The close button works more than once.** plat latched CLOSE for the window's life (wave2-plat-spec, terminal cells),
  which assumes that a close is never refused. It is now latched until it is read.
* **Closing has a limit of 2 s (G)** from the moment the window begins to shut, twice plat's own. Past it the memory that
  other threads may still touch is left to the end of the process.
* **The font size in the row is the one in use**: `config_settings.note` ends before the size, because `--font-size` and
  the limits of the display come after it. Ctrl+0 returns to the size at the start.
* **A motion's answer is installed when the layout has it, painted or not.** Queued moves are then applied in one go and
  only the last state is painted. After an accepted frame the window catches up with what is held at that moment, no
  further, so a key that repeats still gives a frame each time.
* **A frame draws the lines that changed.** The scene tags pixel lines as it tags rows, from the rows and from up to five
  areas that change whatever the rows do (layers, old and new clip, old and new region). XShm draws and sends runs of
  tagged lines; the bounding rectangle stays for a backend that wants one. Presenting still copies the whole pixmap.
* **A click means the text that was on the screen when it came.** Its place is looked up on receipt, in the last accepted
  picture once the renderer reports it shown, until then in the one before, of which the painter keeps the rows that
  changed. The event then waits its turn like a key and is never dropped. Edits made before that turn carry the place along
  (`app_trail`): the character that was hit, or the end of the line that was. When the view has moved meanwhile, it
  scrolls just far enough to show the place. Moves in a row count as the last one.
* **`--trace PATH`** records every key's receipt and submit and counts allocations between them, in the shipped binary.
  `check-run` uses it for Law 2 and G1. Without the option nothing is recorded or counted.
* **Small changes in lower layers**, each with its test: `os_dir_create` (nothing else makes the data directory),
  `PLAT_TITLE` (the mark of unsaved text), and in font: only a space may be blank, and C1 controls are no text.

Not there: clipboard, open, find, tabs, wrapping, syntax colours, bidirectional and shaped text, crash recovery. The first
four say so in the status row.
