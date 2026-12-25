# v2-0fv.34: minimal application layer, choices made while building it

Contract: `wave1-app-spec.md`. This file records only what the contract left open.

The preview (v2-g1m) is described at the end.

## Turn and wait

* One turn: drain the connection, care for the journal once, run the FIFO head once, route pool mail, service
  buffers, saves and session, flush. `app_work_pending` is true when the turn changed something, the pool has mail or
  the journal is runnable. A turn that changed nothing would change nothing when repeated, so the loop sleeps.
* `app_wait_fd` is added to `app_loop.h`: main has to nest the app's wait set and the signed declarations name no
  accessor.
* The head waits (a command stays first in the FIFO and nothing overtakes it) only for these, each with its end:

  | Waits for | Ended by |
  |---|---|
  | the active owner's open | OPENED, or its failure, which refuses the head with OPEN_FAILED |
  | an admitted edit's further slices | its last slice; a journal gap hands it over, reports SUSPENDED and frees the head |
  | a journal that is repaired or moves | the repair or the move; if both fail, the refusal |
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

## Saving

* **One save at a time**, in steps: settle what an earlier failure left, look at the file, cover, admit, run. savectl
  owns the transaction; the app owns the question, the look and the answer.
* **One look gives every fact that needs an answer** (`needs`), as in the preview. savectl's Keep would adopt whatever it
  finds when it runs, and has no signal of its end. So an agreed change replaces the *controller* by one that knows
  exactly the version agreed to. A version that comes after that is a new question.
* **Cover.** A text whose file no longer brings it back (another program changed it, or a direct save) is written into
  the journal by value before its file is replaced. Up to `JOURNAL_SELF_CONTAINED_LIMIT`; a larger text is saved without
  cover.
* **Dependents are refused** (`OTHER_DEPENDENT`, naming the owner): a save whose rename takes the file that another text
  still reads. That file is the inode of the text's own mapping, because a recovered text has no `source` and a saved one
  is bound to a newer inode than it reads. Asked at admission, in the fence and before a direct save. A text being closed
  does not count. The way out is always there: go to the other text, save it, close it. Its own save takes only the inode
  that it is bound to. The peer checkpoint of v2-27l's duty 2 has no caller.
* **A draft that only the file as it is could bring back asks instead** (advisor, 2026-12-25), since it can be neither
  shown nor saved (`APP_CONSENT_DRAFT`): why it failed is UNRESOLVED or LIMIT, and the inode of its declaration
  (`rests_on`) is the destination's. A draft whose file has changed, or is gone, holds nobody back. After the answer its
  records stay and it is listed as before. The stream agrees with a second SAVE, as to a changed file.
* **The tab's own key is always the displaced one**, also for a destination that does not exist yet: an undo behind that
  save is then journaled by value. No road of step 2 is known to need it (a mapped text whose file was renamed can no
  longer be read at all); Save As will.
* **A journal that fails behind the rename** does not make the save fail. savectl then stands in FINISHING, where only
  records are missing. The app proves the file by itself (`SAVE_PROVE`): the inode that the fence was told, the length
  and the CRC of the whole admitted text, through `file_temp_recover`. Without the proof the file is looked at anew.
* **Without a journal a save still works**: `SAVE_DIRECT` is `file_save_write`, with the same look and answers. The
  controller is then `apart` (it does not know the installed version) and is replaced at the next save.
  A kill before the journal works again loses nothing: the next start finds the file's bytes equal. Undo in such a text
  still names the replaced file; after more typing a kill can leave it a draft. This takes a full memory now.
* **`app_save_controllers` runs before everything that waits**, once a turn: a controller that stops signals nobody.
* **"The journal is down" is one question**, `app_journal_down`: neither the disk nor memory takes it. Only then is a save
  direct and an edit refused. While it is repaired or moves, both wait.
* **A transaction that failed has one way on** and nobody is asked: up to five resolves (P, the longest way out).
* **A discarded text whose transaction cannot end** is made empty, and only then: by the user's discard, never by an
  error, a time limit or the end of the session.
* A save waits for the journal's disk, since PREPARED must be durable before the rename. The preview's did not.
* SAVE_AS, KEEP, RELOAD and RESOLVE are UNSUPPORTED.

## Recovery

* **One lasting image**, `session.journal`. It is opened through `journal_recover` on a worker; the loop runs meanwhile
  and `app_session_checking` gives the path, the bytes done and the size. Commands of the stream wait in their FIFO.
* **The session is delivered in one turn**, so nothing meets half of it. Every text has one of these ends:

  | Found | End |
  |---|---|
  | saved, or never typed in, with a file | read from the file again under a new owner; the old one stays in TABS until then |
  | unsaved, or with a save under way | goes on under its own owner, `kept`; a save under way is settled by savectl first |
  | unsaved, and its file holds another version now | the start rule, below |
  | cannot be rebuilt | a draft: in the journal and in TABS, with the reason, and it can only be discarded |

  An empty text without a file has no end: it is dropped.
* **The start rule** (advisor, 2026-12-25; it replaces section 3 of v2-savectl-without-journal.md). A text that is there,
  by value or begun empty, while the target is not the recorded version (inode, size, mtime): the bytes are compared on
  a worker. *Equal*: the text is in the file, which is read as a clean one. *Different*: the file itself is opened and
  shown, and behind it stands the text, `beside` (LIST: RECOVERED). *Gone or not readable*: unsaved text under its name.
  * ctime alone tells of a mode or a link too: then the file counts as the recorded one and a save asks, as before.
  * A text beside its file is one like any other: it can be typed on. The journal goes on naming the version it was
    typed over, also in a checkpoint, so each start decides anew and nothing records the state.
  * Its save goes to `NAME.recovered`, then `-2` and on, to the first free name and never over anything: the target is
    expected absent, which makes the rename exclusive. A name taken in between is passed over. A long NAME is cut
    between characters. After the save it is the text of that file.
  * No record has a time, so its label has none.
  * Every entry for the same file, opened by this start or later, takes its place in front of the text before it can be
    seen: one Ctrl+PageDown leads to the text, and the window that shows the file says that the text is there.
* **The reason of a draft** is found by looking at the declared file: FILE_GONE, FILE_CHANGED, FILE_TOUCHED (same bytes as
  far as size and times tell, other ctime), LIMIT, or UNRESOLVED. Opening the draft's file makes a new entry beside it.
* **A caret** is clamped to the text and snapped by A34's rule, because its VIEW may be older than the text.
* **The expectation of a recovered file** is the recorded identity. If the file is not that version, the next save asks.
  This is one `stat` per recovered text on the UI thread.
* **A recovery without memory ends the program** (NOMEM, and LIMIT, which only a test's limit can give; exit 1). The image
  may hold the only copy, so nothing is begun in its place. After IO the session starts
  in memory, see below. More texts than entries (1016) ends the same way. What this start was asked to open gives way
  first.
* **Damage is told, not repaired.** `EVIDENCE DAMAGED name` on the stream. The copy that recovery made stays until the
  parent or the window has been told (`app_session_told`); a session that ends before it is ABANDONED, so the next
  start tells it again.
* **The end keeps the image only for a draft or an unsaved, not discarded, non-empty text**, and the last TABS name only
  those. Otherwise it is removed. This is narrower than the contract's QUIT, which keeps the order of all.
* **A full image** (`journal` refuses with LIMIT): the edit is refused and says so; saving and quitting work.
* **Known remainder**: a kill between a save's temporary file and its rename leaves `.name.sublimite-v2-*.tmp` beside the
  user's file. No record names it, so no start may remove it.

## The care of the journal (v2-0fv.30, v2-a9c; `app_journal.c`)

What is built of section 4 of v2-a9c.md, and what that page leaves to the application.

* **One FSM, one step a turn**: idle, repair, into memory, down, back to the disk; the two copies have a step before them in
  which the row may say so. Rotation is no step of it, because the journal serves meanwhile.
* **Into memory at once** when a torn record is refused again, or when a new image cannot be written. The reason is the first
  native error seen. edit does not pass on that of its own record, so for a gap the free space is asked: less than a page
  counts as a full disk.
* **Back every 5 s (G)**, doubled after each IO, only when no save is under way and no input is waiting; else at the next
  interval. The spare room asked for is the largest unsaved text. After DAMAGED never again.
* **The row speaks before a copy from 16 MiB on.** (G) 100 ms are noticed; (M) [AC, load 24] 64.6 MiB take 245 ms onto the
  disk, so 26 MiB take 100 ms; (G) 16 for slower disks. The copy waits for the frame, at most 250 ms (G).
* **Keys pressed meanwhile wait in the window's ring** and are applied in order. A word deletion whose turn it was is walked
  again, because its range came from an older layout.
* **A save that the move cancelled begins once more**, from the look at the file, so that a changed file is asked about.
* **In memory a draft's file is not replaced at all**, also not after an answer: only the image that the disk refused has the
  draft. An unsaved text needs no such rule. If its file is replaced, the text that a kill brings back is older than the file.
* **In memory CLOSE_DISCARD closes and answers REFUSED** with the journal's reason, since CLOSED says that the text does not
  come back.
* **The end.** The window offers the disk the journal once more and then asks as always. The stream's QUIT does the same, says
  SUSPENDED if an unsaved text would be left behind, and tries again by the clock. With nothing unsaved the image goes: it
  would bring back texts that are saved.
* **A start whose lock cannot be made for a reason of the disk** (no room, no permission) goes on in memory to its end. Another
  editor may own the file under the name, so this one never writes or removes it. A lock held by another refuses as before.
* **Rotation** when the image has grown by `JOURNAL_ROTATION_BUDGET` since the last one; a start counts from 0. It begins when
  no save, edit, barrier or change of TABS is open or due, so in the first second without a key. Every record admitted while the
  worker writes makes its work vain. A burst without such a second lets the image grow past the budget. COMPACT asks for one
  at any size and answers COMPACTED or REFUSED.
* **After SOURCE** the text named is recorded by value if it can be read without its file, once for each version it was saved
  as; the next rotation then carries it. If it cannot, the next one waits until that text was saved or closed.
* **After IO or NOMEM** the next rotation waits 5 s, doubled each time.
* **A text carried by value loses its saved mark**, so the next start asks about it once although it is saved.

Tests: `tests/app_journal_test.c` (the clock is moved), `moves` in `tests/app_cuts_test.c` (killed at each disk step of a trip
into memory, back and into a new image), six cases of `check-run` on RAM disks of their own (`unshare` and tmpfs), and a disk
that fills and empties in `fuzz/app_command_fuzz.c`.

## One editor

* **The lock is `session.lock` beside the image**, empty and never removed: with removal two starts could lock two files
  of one name. The kernel frees it with the process, so a kill leaves nothing stale.
* **The endpoint is made from the lock's inode and device**, not from the display: an editor with its own data directory
  never answers for another. 16 characters fit ipc's leaf.
* **A second start** gives its absolute path to the holder and exits 0. It repeats claim and hand-over for up to 2 s (G),
  since the holder may just be ending or starting. Then `another editor has ... open and does not answer`, exit 1. It
  has written nothing but, at most, the empty lock file.
* A path handed over whose file does not exist becomes an empty text with that name, as at a first start.
* **A file handed over opens behind the text that is shown** and comes to the front when it is there. An open that hangs
  so never takes the keyboard from a text the user has. The window is raised at once.

## Preview (v2-g1m)

* **The window is a second client of `app_buffers`.** `app_window.c` turns events into the same calls the stream
  makes. One loop serves both. A motion is answered by the layout it causes, so input behind a motion waits for that
  layout, not for its frame.
* **Text reaches the page cache with its key and the disk within a second.** The first text since the last barrier starts
  1 s (G); then one VIEW record and one sync cover everything before them. Text typed meanwhile is owed the next one.
* **A journal that is down**: the row says so, every change is refused, and motions, save and quit work. A clean quit then
  leaves without the writer's own close, which would wait for a repair that cannot come, and removes the image.
* **Several texts, no tab bar.** Ctrl+PageDown and Ctrl+PageUp go round all open texts and drafts in session order; with
  more than one the row shows "2/3" before the position. Each keeps its scroll position. A switch withdraws a question,
  because that was about the text left behind. Ctrl+W closes the text shown: a saved one at once, an unsaved one or a
  draft after its question. It never ends the program: after the last text comes an empty one.
* **Quitting asks once, for all**, with the number of unsaved texts. The answer covers exactly that number: when it
  changes, the question is withdrawn. Drafts, and texts still on their way from the journal, are not asked about and stay
  in the image; nobody has seen them, so nobody can have given them up.
* **A page is an empty text of the window's own**, without caret and position: for a draft, whose reason the row gives, and
  while recovery reads a file ("Checking NAME for unsaved text: 120 of 500 MB"). Keys pressed on a draft's page do
  nothing, but switching, closing and quitting. Keys pressed while recovery reads wait for the text; Ctrl+Q ends at
  once and leaves the image as it was.
* **What the last run left is said once**: at the first look at a text that it is back, or stands beside its file; then,
  each as the row becomes free, that the journal was damaged (with the copy's name; recovery hears that it was told when
  a presented frame had it) and that there is a draft.
* **The end of a save is told for the text it belongs to**, by name when another one is shown. A question is asked only
  over its own text; for another one the row says to go there. One more Ctrl+S, for any text, can wait for a running save.
* **A save first looks at the file on a worker**, and that one look gives both facts a request must agree to: it changed,
  and its owner may not write it (`needs`). A save that misses one ends HELD with nothing written. A request that agrees
  replaces exactly the version found, never by force, so another change in between is held again. What is no longer a
  regular file cannot be replaced by any answer, so nothing asks: the save fails.
* **The key that asks never answers** (advisor, 2026-12-25; it replaces "the same request again"). Close over unsaved
  text, save over another program's change and save over a file whose owner may not write (its mode is kept) each ask,
  and only **Ctrl+Enter**, on either Enter key, answers. Another Ctrl+S, Ctrl+Q or close asks anew, at any speed, so a
  double press of them, or one held over a change of the focus, gives nothing up.
  * The answer counts when the question was **presented** (render's PRESENTED for the accepted frame that shows it, or a
    later one) and the key went down after the window learnt that. Before that Ctrl+Enter does nothing: it neither
    answers, edits nor withdraws. A question whose frame the server discards has to be asked again.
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
    has taken it, since X gives no word on a title, and is told again after each new size or map. It does not stand in for
    a row that is too narrow.
  * The row keeps the question before the position and the name. It needs its own length and 5 cells (the name's first
    cell, the modified mark, three spaces): 71 columns for closing over one unsaved text, 86 with a draft in the way (96
    with all three facts), 64 for a file changed and protected, 44 for the two others. Narrower, the row says "Widen the
    window to answer" in its place and Ctrl+Enter does nothing.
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
  when the journal is down, keys are dropped); an edit (the journal's own turns, its repair or its move). When the
  journal is down an edit is refused, since the repair may never come. One wait has no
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

Not there: clipboard, open, find, a tab bar, wrapping, syntax colours, and bidirectional and shaped text. The first
four say so in the status row.
