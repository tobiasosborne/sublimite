# v2-0fv.34: minimal application layer, choices made while building it

Contract: `wave1-app-spec.md`. This file records only what the contract left open.

## Turn and wait

* One turn: drain the connection, repair the journal once, run the FIFO head once, route pool mail, service
  buffers, saves and session, flush. `app_work_pending` is true when the turn changed something, the pool has mail or
  the journal is runnable. A turn that changed nothing would change nothing when repeated, so the loop sleeps.
* `app_wait_fd` is added to `app_loop.h`: main has to nest the app's wait set and the signed declarations name no
  accessor.
* The head waits (a command stays first in the FIFO and nothing overtakes it) only for these, each with its end:

  | Waits for | Ended by |
  |---|---|
  | session start | the recovery request's terminal, or failure of the process |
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
  SELECT, every published change (typing, plans, undo, redo), reload and session restore.

## Counting and maintenance

* The newline table of a mapped original is owned by its job, one message per chunk, adopted only at an idle boundary.
* `maintain_more` stands in for the signed `more` of `edit_maintain` (v2-4ht). It is one function.

## Build

* `src/app/{app_loop,app_buffers,app_save,app_session,app_main}.c` stay out of `libapp.a` until savectl, recovery and
  rotation exist (`APP_CORE` in the Makefile). The shipped binary keeps its smoke stub. No lint is weakened: the core is
  compiled, include-linted and linked into every app suite.
