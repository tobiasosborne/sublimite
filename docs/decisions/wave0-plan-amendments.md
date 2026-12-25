# Wave 0: amendments to PLAN_V2 (2026-11-22)

Rule (advisor): the plan text is kept true; this file says why each line changed.

## A1. §2 L0 internal order: `base < ipc` (was `os < ipc`)

v1 `src/ipc/ipc.h` includes `base/base.h`: `ipc_args.arena` and `ipc_server.arena` are `edit_arena`, used by
`ipc_parse_args` / `ipc_args_read_stdin` (`src/ipc/args.c`), `ipc_client_send_display` and `setup_runtime`
(`src/ipc/ipc_posix.c`) at `6fec2e8` (docs/decisions/wave1-L0-harvest.md §0.1). An arena is what `base` is for;
rewriting ipc to avoid it would be churn. New order: `os < base < trace < work; base < ipc` (ipc may use os and
base, never trace or work). Changed in PLAN_V2 §2 and `tools/check_dag.py` `INTRA_RULES`. Approved by the advisor.

## A2. §3, §2 L1, §6: the 17-leaf piece root collapse is struck

The deciding test (docs/decisions/wave0-piece-root-probe.md, bead v2-he7.7) ran ten root grow/collapse shapes
against v1 at `6fec2e8` under ASan+UBSan with a reference model: 16→17 grow, left/right/boundary shrinks,
shrink-by-1, repeated grow/shrink cycles, height-2 collapse (257/300 pieces) with a live snapshot, checkpoint,
`insert_ref`, chunk build, and a random walk. All pass; a deliberate one-byte model flip is reported (harness
detects divergence). Outcome B: no bug, so no "failing test first" and no "fix root promotion" in Wave 1. The test
itself becomes an ordinary v2 `piece` regression test. Nobody had pointed at the bug in code, test, bead or review.

## A3. §6 expected-failure list (from M3, docs/decisions/wave0-known-bugs.md)

Two XFAIL specs remain: post-rename save conflict, `LINEIDX_EDIT_MAX_CHUNKS` delete+undo above 32 MiB
(512 × 64 KiB = 33,554,432 B (P)). Wayland clipboard copy is fixed in v1 by `73beeb4` and moves to green-on-v1,
mock-verified only; the real-compositor check stays a Wave 2 gate item. See also
docs/decisions/wave0-beads-and-oracle-pin.md §7.

## A4. §4.1 snapshot prepayment: 1,920 B/edit is (G), not (P)

From the lease specification (docs/decisions/wave1-os-fault-lease.md, "Plan corrections"): v1 `src/piece/piece.h`
MEMORY BOUND gives 1,920 B per edit with a live snapshot as a G10f allowance (G, frozen v1 header), and v1
`docs/decisions/P1.4e.md` ("Unresolved frozen contracts") shows a configured deeper path exceeds it before a private
ADD boundary is funded. Multiplying it by retained revisions proves nothing. The pool is sized by counting distinct
live revisions, their path/reserve classes and the boundary prepayment in `checkpoint_snapshot_storage`. Also, the
plan's `session.c:142` reference names two different retainers at the pin (`publish`'s leaf holds `saved_snapshot`;
`capture` holds `b->save_snapshot`), with different lifetimes.

## A5. §2, §3, §4.1, §6: "pinned os_fault lease" becomes generation-validated fault ids, no pins

PLAN_V2 asked for `os_fault_pin(slot, gen)` / `os_fault_unpin` + `os_fault_poll`. The Wave 1 spec
(docs/decisions/wave1-os-fault-lease.md, revision 40ba37b, signed off by the advisor) delivers validated lock-free
polling with no pins. Reason (Astra's answer to the advisor's question 1, by symbol at the pin): every production
reader of registered document bytes either owns the backing or borrows from an owner through its last access, so a
persistent pin count duplicates the backing refcount and prevents no further failure. Retire is owner-only at final
backing release; an unexpected "still in use" there is a contract violation (ASSERT; release builds keep the mapping).
Generation overflow: one comparison (ASSERT in debug, existing NOSPC in release) — the 584.5-year figure rests on an
(E) rate, so it is not a physical bound. CLAUDE.md's globals line said "pinned `os_fault_service`", meaning the fixed
global; reworded to "the fixed `os_fault_service` (... no pins)" so it cannot be read as the removed API.

## A6. §4.1 live revisions: add the edit/replay checkpoint and the current text of a published session leaf

From docs/decisions/wave1-piece-pool.md (correction b, accepted by the advisor): the plan's list of simultaneously
retained revisions also needs the forward-edit / undo-replay checkpoint (v1 `src/undo/undo.c` `begin_replay` is the
only production caller of `piece_checkpoint_begin` outside piece) and the published session leaf's current text.
The v2 holder list itself is being redone from PLAN_V2 §2/§4 (advisor challenge 3), not copied from v1's session graph.

## A7. §2 L1 piece: constant-time add-dir sharing at checkpoint begin is an acceptance condition

From the same file (correction c): at the pin `add_store_prefix` walks the chunk directory during checkpoint
**begin**, not per snapshot retain. O(1) directory sharing at begin is an acceptance condition of the Wave 1 piece
bead, tested so that a single linear-sized allocation or loop cannot hide behind an allocation-call count.

## A8. §6 X3 expected failure: v1 terminates, it does not save empty

Reproduced on the pinned stock build (bead v2-he7.15, docs/decisions/v2-he7.15.md): on a 33,619,968 B file
((512 + 1) × 65,536 (P), `LINEIDX_EDIT_MAX_CHUNKS` × `LINEIDX_CHUNK` + one chunk), Select All, Delete, Ctrl+Z makes
v1 exit with status 1 and print `sublimite: error -105` (over capacity): `replay_history` returns it
(`input.c:718`), the key handler propagates it (`input.c:1281`), the main loop treats any key error as fatal
(`editor.c:1376`), `main.c:342–344` exits 1. M3's "nothing happens, forever" is corrected in wave0-known-bugs.md.
The X3 XFAIL now names exactly this failure: exit status 1, stderr contains "error -105", no write to the file
(bytes and inode metadata unchanged), within the watchdog. Any other v1 outcome (hang, other error, a 0 B save,
harness ERROR) is not the expected failure. v2 expectation unchanged: undo succeeds, bytes round-trip (PASS).
X3 stays the sole XFAIL.

*Key sequence, amended 2026-11-23 (W0.7-B3/B4, bd-v2-he7.28).* The expected failure is an exit in Undo:
1. Select All, then Delete.
2. **Delete fence.** The session journal commit whose checkpoint holds `DELETE(0, 33,619,968)` for the buffer
   (v1 `checkpoint.c:124`).
3. Ctrl+Z.
4. **Undo fence, or exit.** The editor exits before v1's appended undo group (GROUP_BEGIN, INSERTs restoring
   [0, L), GROUP_COMMIT; `input.c` `replay_slice` `stage_tree`) appears, and before any Ctrl+S is sent. Exit status
   is 1, and the last stderr line is `sublimite: error -105; journal: <its session journal>`.

Ctrl+S goes only to a live editor after the undo group.
- *Why the two fences.* An acknowledged key proves delivery, not that the editor finished the key before it. Two
  stubs that were signed before their fence are now ERROR:
  - one dies processing Delete (signed at 2abe1cf);
  - one journals the undo and dies on Ctrl+S (signed with the Delete fence alone).
- *Re-measured on the pin.* Runs `20261123T200354Z-512694`, `20261123T200410Z-513344` and
  `20261123T200427Z-513937` (BAT0 Not charging [AC], load 4.8-7.4):
  - the over's delete commit came 0.997-1.004 s (M) after Delete;
  - the exit, status 1 with that line, came 21-23 ms (M) after Ctrl+Z, during the undo wait;
  - no Ctrl+S was sent, and the destination identity was unchanged;
  - the twin's undo group committed 2.03-2.21 s (M) after Ctrl+Z, and the twin round-tripped (PASS).

## A9. Wave 2 acceptance line for the input path: events apply in the order sent, across an in-progress open

Observed in W0.6h's red run on the pinned build: while a file is still opening, Ctrl+S can overtake keys v1 holds
back and the save silently does nothing (`editor.c:1064–1086`, `session.c:591`). v2 contract: input events are
applied in the order sent, including across an in-progress open. The contract navigation bead (v2-he7.12) carries
the case once the snapshot adapter exists; no case is added now.

## A10. §6 wave order: L0/L1 harvest starts once the scaffold blockers are closed

Advisor, 2026-11-23 10:10 (Tobias: "so are we working on v2 at all or what?"). The Wave 0 gate exists so behaviour
is specified before it is built. L0 (os, base, trace, work, ipc) and L1 have no behaviour the contract suite
specifies; their acceptance is their own unit suites, the linters and the lanes, and every scaffold finding that
blocked Wave 1 is closed (W0.3a/b/c, W0.4). New order: **L0 and L1 harvest beads may start once the scaffold
blockers are closed; L2 and minimal-L5 beads, and the Wave 1 exit, wait for the Wave 0 gate.** Wave 0 continues
in parallel and is still declared passed only by its gate.

## A11. Wave 2 acceptance line for viewport/layout: caret follow after Select All is independent of document length

From v1 finding 7 (W0.6h, docs/decisions/v2-he7.15.md): v1 spent 0.78 s quiet and 32.6 s under load before saving
an emptied 33.6 MB buffer, 78 % of samples in the caret follow after Select All on a wrapped view
(finish_move → fresh_follow → follow_rows → layout_wrap_follow_edit_anchored → layout_visual_row_fresh → scan_row,
which zeroes a whole layout per one-row query, wrap.c:548). v2 acceptance for the viewport and layout rewrite: the
cost of a caret follow after Select All does not depend on document length — stated as a bound on the number of rows
laid out, and tested by counting rows laid out, not by timing.

## A12. Wave 2 acceptance line for L3 X11 present: no UI-thread read from a server connection between ingress and submit

From v1 finding 8 (W0.9, docs/decisions/v2-he7.23.md): in backend submit, v1's cpu_paint_margins
(src/raster/raster.c:411) calls xcb_flush on the UI thread; libxcb read_packet then mallocs 36 + 16 B per pending
Present packet on the raster connection. v2 rule, owned by the L3 X11 present bead: between ingress and submit the UI
thread performs **no libxcb call that can read from a connection (flush included)** — stated as "no read", and tested
with the live allocation guard, not by inspection. The v1 adapter patch is not changed; on v1 the count stays recorded.

## A13. §6 Wave 1 exit: bounded-copy delete/undo gate replaces ">32 MiB delete+undo"

Signed piece-pool spec (docs/decisions/wave1-piece-pool.md, 10(b)): delete and undo of a mapped range of any length
copy at most min(length, 16 × spans) ORIGINAL bytes and complete with O(spans) inverse storage, with a one-byte
literal and a one-span large range as discriminating fixtures; the 513-chunk `lineidx` degraded/regrowth regression is
kept. Advisor addition: for a one-span delete and its undo on a mapped range, the UI thread reads at most the two
partial boundary chunks of ORIGINAL, ≤ 2 × 65,536 = 131,072 B (P, one partial chunk at each end; interior chunks take
newline counts from the index or the inexact geometry of §4.3), tested by counting mapped bytes read — otherwise an
implementation could copy nothing and still fault in 10 GiB (v1's delete_part scans newlines before history capture).

## A14. Consequences of the span-sequence inverse outside L1 (acceptance lines for the owning L2 beads)

(a) journal: a versioned record for a BASE-range restore plus the durable generation declaration; the v2 journal is
never offered to a v1 parser. (b) savectl/edit: generation retention across saves — an undo naming a pre-save
generation needs that generation durable before it is acknowledged, which can cost a file-sized on-disk copy off the
typing path. Option for the owning bead to evaluate (not a requirement): before the save's rename replaces the path,
hard-link the old inode into a retention directory on the same filesystem (O(1), no copy); fall back to reflink, then
copy, across filesystems; the bead states which and why. (c) checkpoint-diff consumers can no longer assume ORIGINAL
spans appear once in increasing order. (d) the L1 dossier's piece and undo sections are superseded where the spec
says so. Each becomes an acceptance line of the L2 bead that owns it (journal, savectl or edit), written when those
beads are prepared after the Wave 0 gate.

## A15. One always-on ASSERT; exhaustion is a return code (advisor, 2026-11-23)

Raised by L0-2 (fault ids): "ASSERT in debug, NOSPC in release" had no meaning because no lane defines NDEBUG, and os
sits below base. Rule (now in CLAUDE.md code conventions): one ASSERT macro for the whole tree, defined in os, always
compiled in; a failure writes a fixed message async-signal-safely and aborts (an invariant violation means memory
state is not what the code believes; aborting leaves the last journaled state for recovery). ASSERT only for
conditions no input, file content, resource exhaustion or timing can produce; everything else is a return code.
Expensive checks use a second macro compiled only in the sanitizer lanes, each use saying why. base's own assert is
removed or becomes this one; only os imports abort (the per-module allowlist expresses it). Consequence for the fault
spec: generation overflow is one comparison returning OS_E_NOSPC in every build (no ASSERT), testable at full width
through a test-build-only setter for the next generation (one registration at UINT64_MAX − 1).

## A16. Wave 2 acceptance line for font and layout: text presentation by default for Emoji_Presentation=No

From L1 utf8 (v2-0fv.11): v2 now classifies © U+00A9 and ® U+00AE as Extended_Pictographic. That is a segmentation
property, not a presentation property; both have Emoji_Presentation = No, so their default presentation is text.
Acceptance for the Wave 2 font and layout beads: a bare © or ® (no U+FE0F) is drawn from the text font at width 1;
it takes the emoji font and width 2 only when followed by U+FE0F. The same rule holds for every Extended_Pictographic
code point whose Emoji_Presentation is No (❤ and ‼ among them), and the test enumerates that set from the tables,
not from a hand list. If v1 at the pin sends bare ❤ or ‼ to the emoji font, that is a v1 rendering difference to
record, not a behaviour to carry.

Erratum (coordinator, 2026-12-25, accepted by the advisor; evidence docs/decisions/v2-4tr.1.md). "Width 1" cannot hold for the whole set. Twelve
code points with Emoji_Presentation = No, U+3030 WAVY DASH among them, are East Asian Wide, and L1 gives them width 2 as
Unicode does. Cell width always comes from L1. The rule on the font stands: bare, they are drawn from the text font.

## A17. Wave 3 acceptance line for session restore and tabs: opening or restoring N tabs is O(N) total

From R4 (v2-he7.17, docs/decisions/v2-he7.17.md, measured (M) [AC, load 0.67]): v1's per-open handoff cost grows
linearly with the live tab count — 128-path handoffs took 0.3, 0.6, 0.9, 1.2, 1.5 and about 1.8 s at 1, 129, 257, 385,
513 and 641 tabs, and timed out at 769 — so filling 1000 tabs is quadratic. The worker measured the growth but did not
name the per-tab operation responsible; the Wave 3 session-restore/tabs bead first identifies it by symbol at the pin
(starting from src/editor/buffers.c editor_open_request), then states the acceptance: opening or restoring N tabs
performs O(N) work in total, tested by counting that per-tab operation, not by timing.

## A18. Fault-service chain and install cut to their one client; seq_cst throughout (advisor, 2026-11-23)

The advisor's earlier signature of the spec's chain section "as in v1" was v1 structure by the back door; Astra's
must-fixes 1 and 4 on the L0-2 diff were its price. The chain keeps only what its one named client needs (a callable
prior SIGBUS handler: the sanitizer runtime and libFuzzer); SIG_IGN emulation, SA_RESETHAND emulation, mask/flag
inheritance, the second cell/selector and the install-race machinery are cut. Memory orders in the fault service are
seq_cst throughout with no _explicit forms (x86-64 cost derivation in the spec). Spec rewritten:
docs/decisions/wave1-os-fault-lease.md, section "Chain and install (A18)".

## A19. Line counts live in the piece tree; PLAN §4.3 superseded (advisor, 2026-11-23, at the piece.h freeze read)

Newline counts are a monoid annotation (bytes, newlines, unknown) on the piece tree's leaf and branch entries, keyed by
source coordinates and maintained in O(h) by each edit; ORIGINAL is counted off path per 64 KiB chunk into a core-owned,
revision-independent table. Design, invariants and suite contract: docs/decisions/wave1-piece-lines.md (Lines section
under Astra review until frozen). Consequences:
- PLAN §4.3 is superseded: no incremental cap (`LINEIDX_EDIT_MAX_CHUNKS`), no degraded mode, no off-path regrowth, no
  resumable goto-line continuation.
- §6 Wave 1 exit (A13's last sentence): the 513-chunk `lineidx` degraded/regrowth regression is replaced by: "after
  ORIGINAL is counted, line queries are exact after any edit or undo of any size, in O(h) node visits, counted; fixture:
  the 513-chunk delete and its undo, with line queries checked against the model before, between and after".
- `lineidx` (v2-0fv.18) is rescoped to the off-path chunk counter and the estimate used while a prefix is unknown; v2-0fv.9
  follows it.
- After Astra's review (docs/reviews/wave1-piece-lines-astra.md; advisor rulings the same day): counts travel with
  spans in an optional 8 B (head, tail) record kept by undo, never inside the 16 B piece_span; piece_replace_spans reads
  no byte; edit-path cuts scan only the shorter half of a counted descriptor. One replace reads at most 2 × 32,768 =
  65,536 B of mapped text (P). A one-span delete plus its undo reads at most 131,072 B, A13's signed figure (advisor,
  withdrawing an unforced tightening to 65,536): undo describes the range first, scanning up to 32,768 B at each end
  inside a counted descriptor, and the delete repeats that scan, so bytes read are at most 2 × 2 × 32,768 = 131,072 (P)
  while distinct mapped bytes touched stay at most 65,536 (P). Removing the repeat would need a combined
  describe-and-delete primitive or a cut that is an edit of its own, reopening the frozen Editing section for no
  input-visible gain. The test counts bytes read against 131,072. The text length is held at or below a named maximum 2^60 by an ASSERT at every edit
  (the 2^47-byte address-space argument holds only on 4-level paging). Undo literal threshold stays 16 × spans > length;
  the in-memory inverse entry is 24 B.
- At the Lines freeze (advisor, 1.18): `lineidx` has nothing left to own and is removed from L1 (mk/layers.mk, the DAG
  rules, PLAN §2/§3); v2-0fv.18 closed as superseded. Its two remaining duties go to their callers: scheduling the
  piece_lines_count job is an acceptance line of the L5 buffers bead (after the Wave 0 gate); the estimate shown while a
  prefix is unknown belongs to the layout bead, with one line: one rank per frame for the first visible row, never one
  per row. v2-0fv.9 is held until L5 buffers lands the counting job. Post-submit maintenance (resolve, replenish,
  reclaim, in that order, from one function that is their only caller) is an acceptance line of v2-0fv.15.
- The fault-read rule is one closing poll after the last dependent load (epoch 0, generation match); the opening poll
  was cut at the freeze (wave1-os-fault-lease.md "Read bytes", amended).

## A20. Memory and count gates carried from v1 are replaced by v2's own exact derivation (advisor, 2026-11-23, at 7b)

A memory or count gate carried from a v1 fixture is replaced by the v2 design's own exact (P) derivation for that
fixture, asserted exactly where the quantity is a count (slots, extents) and by stated derivation where it is bytes; the
v1 figure becomes a recorded comparison, not an assertion. A loose outer (G) bound may stay as a second check but never
as the only one: a bound with large slack lets a real leak pass. First application, v1 `version_headers` under 7b: live
slots == 950 + 5,000 × 5 = 25,950 (P: 833 leaves + 104 + 12 + 1 branches for 10,000 uncoalescable pieces at the signed
fanouts; one leaf-to-root path of 4 slots and one header per held version); extents ceil(25,950 / 10) × 4,096 =
10,629,120 B, plus the page-rounded ADD chunk 69,632 B, plus the fixed terms each with its own derivation; the signed
11,608,382 B outer bound also holds; v1's runtime formula at the actual 10,000 pieces (10,648,382 B) is recorded as a
comparison (v2 is 0.47 % above it: the 96 B per page a 400 B slot leaves). Re-deriving the slot geometry to win that
50 KB, or charging requested bytes instead of mappings, were both rejected.

## A21. Later-wave leaves may start early; the TOML parser owns no pool (advisor, 2026-11-23, after the Wave 0 gate)

- Extension of A10: a later-wave leaf module may start when everything it includes has landed on v2 and its dossier
  section exists (docs/decisions/wave1-L2-L5-harvest.md §8). Its wave's exit gate still gates integration, and it is in
  that wave's whole-wave Astra read like the rest. Nothing that touches a display, and nothing whose design the gate or
  the piece implementation could still change. First uses: LF-1 `dnd` (L4) and LF-2 the config TOML parser.
- PLAN §2's "transactional TOML parser + private pool" was written before anyone read the parser. If v1's parser
  allocates nothing (it reports into caller storage or through callbacks), it is harvested that way with no pool; if it
  needs memory for the parsed result, the caller passes a base arena and the parser owns nothing. In neither case does
  the parser own a pool (a pool it does not need is state). PLAN §2 corrected.

## A22. Rulings on the L2 derivations (advisor, 2026-11-23; docs/decisions/wave1-L2-derivations.md)

- Q6 accepted as the design: one os_file_pwrite_once per encoded journal record on the UI thread (the contract is that a
  drawn edit survives a kill; a worker design must fence the draw on the worker's write anyway). Wave 1 exit number:
  input-to-submit median and tail with the append, during ordinary typing and under heavy writeback from another
  process, stamped [bat]/[AC] + load. (Amended by A35: ~~If the tail fails G1, the comparison is a preallocated shared
  mapping of the journal segment, not a worker.~~ The mapping stalled for up to 648 ms.)
- Q12 accepted: on OS_E_NOSPC a mapped open or reload is refused visibly. OS_FAULT_SLOTS = 256 is derived from the copy
  threshold (only files at or above it are mapped; v1 256 MiB, so a 257th distinct mapping needs at least 64 GiB of
  open files (P)), written beside the constant in os.h; L2 file's copy threshold carries the note that the slot count
  is derived from it.
- Q3 accepted as the design; its 10 GiB measurement (peak ADD extents, nodes, scratch, RSS, temporary disk) is an
  acceptance line of L2-2.
- Q2, Q4, Q11 NOT settled: challenged by the advisor (no retention of the old file at all: (a) a synced save-prepared
  record naming the written temporary's identity and the journal position of the save snapshot; (b) from the moment a
  save of generation G is prepared, restores from G are journaled by value; (c) in-place rewrite of a mapped file as
  already decided). Back to Astra for a kill-at-every-step trace. os_file_clone and os_link_at are not built until it
  is decided. It gates L2-2's record set and L2-3, not L2-0a or L2-1.
- The other ten (Q1, Q5, Q7, Q8, Q9, Q10, Q13, Q14, Q15, Q16) accepted as one-liners; each is read again in its
  bead's brief.

## A23. The save protocol: no retention; rules 1–7; T5 is a stated product contract (advisor, 2026-11-23)

Astra's two crash-consistency passes (docs/decisions/wave1-L2-q2-crash-consistency.md, wave1-L2-q2-protocol.md).
Rules, decided:
1. No retention of a replaced file: no clone, no retention artifacts, no startup retirement scan of them. os_file_clone
   goes on v2-0fv.21's deletion list; os_link_at is not built.
2. The saving buffer: one synced SAVE(PREPARED) record before the rename carries the synced temporary's identity (fd
   witness) and the journal position of the save snapshot S; recovery picks old replay or replay from S by the target's
   actual binding.
3. From the capture of S for a save of generation G, and ever after, a restore by reference from G is journaled by value.
4. Before a rename replaces G, every other journal-recorded buffer state whose BASE is G, live or closed-but-kept, has a
   durable self-contained checkpoint (CHECKPOINT_BY_VALUE, synced). Worst case file-sized, paid only when such a state
   exists.
5. The same self-contained checkpoint is what a buffer writes when the file owner detects a foreign replacement of its
   BASE: one mechanism, two triggers.
6. One buffer per file identity (device and inode) for open, Save As, restore and reopen, through one index; recovery may
   still produce two drafts of one target (v1 at the pin deliberately does), and those are peers under rule 4.
7. In-place rewrite of a mapped inode: detected, conflicted, reload into a fresh tree and history; zero bytes copied at
   detection.
T1–T4 hold (Astra). T5 (a foreign rename after our rename, then our death before the conflict checkpoint) breaks; ruled
(b), a stated product contract, with a shrinking rule:
- Self-contained size: a buffer whose text is at or below a stated size is made self-contained in the journal
  (CHECKPOINT_BY_VALUE of its text) once it has an acknowledged edit, written off the typing path by the worker; from then
  on nothing it needs can be replaced by anyone. Only larger buffers stay BASE-relative and carry T5's exposure and the
  ordinary external-replacement one. (Derivation SUPERSEDED by L5 erratum 9, see A33.) The size is derived (measured journal append rate and what a worker may write per
  checkpoint without delaying other journal work; v1's whole-text versus delta split at the pin cited as evidence), in
  L2-2's brief. Until that checkpoint is durable the first edits are BASE-relative as designed; the typing path does not
  change.
- Contract sentence (PLAN and Tobias): "For a file above the self-contained size, if another program replaces the file
  and the editor is killed before it has written its conflict checkpoint, the unsaved difference can be lost; the
  conflict is always detected and reported, never silently applied to the wrong file."
- Recovery refuses to replay BASE-relative records onto a file whose identity does not match, in every path; L2-2
  acceptance line with T5 as its test (expect a reported unresolved BASE and the literal bytes the journal does hold
  offered to the user).
Consequences: Q2 (retention) answered by rules 1–5; Q4 (ack across a save) by rule 3 (acknowledge an undo from G once its
by-value group is accepted); Q11 (buffers sharing a path) by rules 4 and 6. L2-3 is ordered preparation, peer
checkpointing, finish and cancel. L2-2's record set: SJNL preamble + PAD, GENERATION, BASE, TARGET, INSERT, DELETE,
RESTORE_BASE_RANGE, GROUP_BEGIN/COMMIT, CHECKPOINT_BY_VALUE, SAVE(PREPARED/FINISHED/CANCELLED), VIEW, TABS.

## A24. 7b source-read rulings (advisor, 2026-11-24; docs/reviews/wave1-piece-7b-source-astra.md)

- E: piece_lines_resolve funds its copies from the core's free slots, the reserve and base, and never walks the
  retirement queue; when those do not suffice it returns PIECE_ERR_NOMEM with nothing changed, and the caller's next
  piece_reclaim (its own budget) frees what is queued. "One call visits at most budget nodes" then holds as written.
  The post-submit maintenance order becomes: piece_reclaim, piece_lines_resolve, piece_replenish, then undo_maintain,
  from one function that is their only caller (corrects A19's "resolve, replenish, reclaim"; v2-0fv.15).
- D: ownership decided on the visited path, so an update that needs no slot never asks for one.
- F: core ownership and snapshot owner counts become 64-bit; every owner occupies storage of its own, so 2^64 owners
  cannot exist in a 2^47 or 2^56-byte address space (P); the overflow ASSERT stays as the statement of that bound,
  with the precondition in the header. No saturation logic.
- C: no shorter-side logic for private cuts; a cut inside private storage scans at most 511 B (P, one 512 B prefix block
  less one); the Lines text is corrected where it says PIECE_CHUNK / 2 per end for private sources.
- A, B, G as Astra states them; for A the rule beside the code is the header's sentence: NOMEM exactly when base refused
  the remainder, the remainder computed after the last funding step that can change it.

## A25. Piece admission as a fixpoint over the exact plan; resolve's time bound (advisor, 2026-11-24; Astra's 7b re-read)

- Admission: base is never asked for the scalar over-estimate. (1) Fast path: the scalar claim from local sources only
  (core free slots, then the reserve's whole extents); if they cover it, proceed with no plan and no base call — the
  typing path after a successful replenish. (2) Otherwise the exact plan: slots and companion storage (ADD chunks, the
  boundary chunk, directory nodes) as one requirement. (3) Funded as a fixpoint: remainder from current availability;
  zero -> proceed; drain retirement, take the reserve's offer, recompute; ask base for exactly the remainder; on refusal
  re-read availability and go round again if anything changed since the remainder was computed; PIECE_ERR_NOMEM only
  when base refused a remainder computed from availability that did not change afterwards. Terminates: each round
  reduces the remainder or ends. Replaces A24's "keep the admission order" and the decision file's invariants 1 and 2
  (invariant 3 stands); the scalar-claim extent purchase and its "returned by the next replenish" excuse are deleted.
- Resolve's contract: one call descends into at most budget nodes; each branch it copies also updates the reference counts
  of that branch's children, at most 16 per copy (P, the branch fanout), so a call touches at most 17 x budget nodes.
- The sweep's state is restored as a whole (copy, count, cursor, flag) when a tentative copy is discarded.
- A bound that justifies an ASSERT is structural or address-space, never installed memory (node reference counts:
  widened if the signed node prefix allows, else saturating at UINT32_MAX — a never-freed node, never an abort).

## A26. Piece admission: exact at quiescence, a sequence not a loop (advisor, 2026-11-24; supersedes A25's fixpoint)

Reason: a point-in-time refusal cannot be made exact against concurrent release — a worker can always free storage one
instruction after base has refused us (Astra's third 7b read, finding I); no ordering of signals and no supply epoch
closes that window, a fixpoint only narrows it. Four rounds on A25's rule were the signal.
Contract (piece.h STORAGE): exactness is promised at quiescence. With no release by another thread in flight, a call
returns PIECE_ERR_NOMEM only when base refused the exact remainder after every local source was used. While another
thread is releasing storage, a call may be refused that an immediate retry would not be; nothing latches, the next call
tries afresh.
Procedure (at most two plan computations and one base request per call):
1. Fast path: the scalar claim AND the companion storage the command needs (ADD chunks) are both
   present locally: proceed, no plan, no base call. (D1', 2026-11-24: the private boundary chunk is deleted.)
2. Otherwise compute the exact plan; if its remainder is zero, proceed (no drain).
3. Otherwise use every local source once: drain this tree's retirement queue, take what the reserve and its inbox offer,
   then compute the exact plan again, once (the drain can remove the sharing that made copies necessary); if the
   remainder is now zero, proceed.
4. Return to base every whole free extent beyond the exact slot need, then ask base for exactly the remainder:
   granted -> proceed; refused -> PIECE_ERR_NOMEM, nothing changed. Amended (advisor, 2026-11-24, on Astra's
   admission read, step 4): "once" is about the plan, not the number of calls. (a) The base requests of one call are
   a fixed list taken from the single exact plan of step 3: the missing extents, then the companion objects (ADD
   chunks and their directory nodes). No plan is recomputed
   after any request, no request is repeated, the order is fixed. (b) All requests come before publication; any
   refusal returns every object this call took back to base (not into the tree's reserve), and the call returns
   PIECE_ERR_NOMEM with the tree and base's available bytes as they were before the call, apart from what steps 3
   and 4 returned to base on purpose (retired storage, surplus extents), which stays returned. (c) Replacement bound
   (D1', advisor 2026-11-24; docs/decisions/wave1-piece-span-reader.md, D1' pass): from the final exact plan,
   request missing extents first, then the new ADD chunks and their directory nodes, each once before publication.
   The list contains at most ceil(S / e) + 9 x k objects (P), where S is the planned slot count, e the slots per
   extent ((page - sizeof(piece_extent)) / PIECE_SLOT, 10 at a 4,096 B page with PIECE_SLOT = 400 B; piece.c,
   asserted in piece_shape_test) and k the number of new ADD chunks. ADD offsets are below 2^63 (the enforced
   ASSERT(mark < PIECE_SPAN_ADD - n), PIECE_SPAN_ADD = 2^63), so 2^16-byte chunk indices use at most 47 bits. A
   64-way directory needs at most ceil(47 / 6) = 8 levels. Each new chunk can require one chunk and up to eight
   directory nodes. For k = 0 only the extent term remains: a cache miss has S = 1 and k = 0 and may need one
   missing extent. The private-boundary term of the earlier bound, 9 x max(k, 1), is deleted with the boundary.
   Derivation in docs/decisions/v2-0fv.17.md §8.10. Erratum at landing (advisor, 2026-11-24): the first wording assumed ADD
   offsets below 2^47 from the address space, which nothing enforces. Rule from here: a bound in a header that
   names 2^47 or 2^48 is struck on sight unless an ASSERT in the code enforces it.
Tests: I's and A(1)'s traces assert the contract (refused during the race, the identical retry succeeds, nothing
latched); J and K test steps 4, 2 and 1. piece_fund_exact's loop and its predicates are deleted (a deletion round).

## Reopened, not yet amended (advisor, 2026-11-24; joint read of savectl 62c1441 and edit aa25e91)
- A27 (savectl's PLAN 4.4 "orthogonal four axes" are observables, not stored fields) is DRAFTED in
  docs/decisions/wave1-savectl-spec.md and waits for W1.
- (RESOLVED by A28 below.) The wire's group-contiguity rule (2.1, src/journal/journal.h) and Q7 (A22's "finish uses an exclusive lease and a
  current complete checkpoint") are REOPENED by the advisor, with W1 as the proposal (docs/briefs/W1-journal-write-model.md;
  Astra's answer in docs/decisions/wave1-journal-write-model.md). Nothing lands on the wire until the advisor signs.
- Signed the same day: the undo replay erratum (edit spec E1; owner-called commit/abort; undo_undo/undo_redo deleted),
  the default history cap 32,768 x c with c = 2 x sizeof(undo_slot) + 1 (529 B on LP64, a test asserts it; E5), and
  E3's principle (a by-value restore is streamed from pinned stores, never copied whole; scratch of at most one record).
  The piece.h reader for a provenanced span in pinned stores is filed only once the edit header is signed.

## A28. The journal write model (advisor, 2026-11-24; W1 with repair (a); docs/decisions/wave1-journal-write-model.md)
Supersedes Q7's exclusive sections (A22) and the wire's group-contiguity rule (2.1). Signed after Astra's §1.3 broke
W1 as first written (two open checkpoints of one buffer share an indistinguishable COMMIT).
1. One writer. Only the UI thread writes the named journal, one complete record per single-attempt write. Workers
   encode from pinned snapshots and sync through a captured offset on the named inode. They never write or truncate it.
2. Slots. Each buffer has one command slot and one checkpoint slot.
   - A BEGIN opens a fresh instance of its slot and abandons the uncommitted instance of the same kind.
   - A final marker closes the latest BEGIN of its (buffer, kind).
   - A live command is abandoned only by its owner's abort.
   - Records of other buffers, and the same buffer's commands among its checkpoint members, may lie anywhere between
     members.
3. Checkpoint requests. One is in flight per buffer.
   - A request that the in-flight checkpoint satisfies (coverage and binding) coalesces with it.
   - A request it cannot satisfy restarts it with a new BEGIN.
   - No queue and no waiting.
   - The UI rejects members and completions of an abandoned instance by producer identity before appending.
4. Not repair (b): no group-instance id on members. Nothing needs two open checkpoints of one buffer, and (a) costs zero
   wire bytes (P, Astra §2.2) and at most 2B slots of reader state (P, §2.6).
5. The checkpoint boundary is at BEGIN, of a published snapshot only (§2.3). The RAM commit is bracketed (W1 d).
   Save phases are append-only with the reader meaning of §2.4: the installed generation's declaration and the saver's
   cutoff take effect together at a complete FINISHED, and an orphan declaration binds nothing.
6. Fair service (§1.9). Each loop turn serves input first, then at least one ready record of each producer class in
   rotation, then ready barriers. Admitted operations have reserved capacity to close. The claim is isolation and
   progress, never elapsed time.
7. Rotation is the only image switch. It is exact-match, performed by the writer, and deferred while any token, pinned
   cutoff or open group is live (§2.7).
8. Owner work assigned:
   (i) §2.8: the PAD seal aligns the absolute FILE end, not the stream offset. This is a defect in landed 2.1, fixed in
       the wire amendment.
   (ii) §5.4: exceptional recovery after writeback loss, or sequence/budget exhaustion, while a token or group is live.
       A fresh complete image with acknowledgments suspended is acceptable there, because typing has already stopped.
       It is specified in the runtime brief, with headroom checked before a capture or group start.
   (iii) SUPERSEDED (advisor, 2026-12-25, A33): the size is L5 erratum 9's constant, v1's whole-text/delta split,
   reduced only if one framed checkpoint plus margin exceeds the rotation budget. The old text was: ~~§4.7: the
   self-contained size is re-derived from fair append service, not from lease occupancy.~~
Remaining seams:
- The three file handoffs (L2-1 brief).
- The generation-membership fence (§1.7): a session-owner rule, which goes into the L5 app_buffers brief and savectl's
  contract.
- Classified journal publication results (narrowed, §3.7).
- An inode-specific sync receipt (§3.8).
Next:
- N1: Astra writes the wire amendment, edit.h and savectl.h redrawn on A28 (all three to the advisor together).
- N2: once signed, Sol takes the wire amendment plus the pure two-pass reader as one bead.
- N3: the coordinator rewrites the L2-2b and L2-3 briefs on A28 (advisor reads both before dispatch).
A28 additions at signature of the wire amendment (advisor, 2026-11-24; docs/decisions/wave1-journal-wire-amendment.md):
- The wire amendment and the pure reader contract (journal_plan_read: a pure function of the image bytes with caller
  workspace) are SIGNED, and N2 is filed for Sol.
- A saved association is adopted only together with a verified binding, live and in recovery. A complete FINISHED
  whose installed file is not at the path yields an origin candidate, never a saved id.
- Live outcome of that case: SAVE_FAILED with CHANGED, the saved id unknown, the buffer dirty, the conflict checkpoint
  written. No second terminal record, because the token is already consumed.
  Reason: a clean, changed-on-disk buffer is eligible for the silent reload of unmodified text, which would replace the
  text the user just saved with the foreign bytes.
- The runtime section (1b) is not signed. R1–R6 go back to Astra; edit.h and savectl.h follow in the same pass.

## A27. savectl's state: four observables, one stored tag (advisor, 2026-11-24; signed with savectl.h at 48c608c)
PLAN §4.4's "orthogonal four axes" are observables, not stored fields.
- savectl stores one exhaustive phase tag of eleven values under -Wswitch-enum (IDLE clean/changed, RELOADING,
  PREPARING, WRITING, VERIFYING, DIRSYNC_RETRY, FINISHING, RECOVERY_PENDING clean/changed, CONFLICT_CANCEL), plus an
  open/close-pending enum. That gives 22 reachable states.
- External change is projected from the tag.
- The journal lease axis does not exist: A28 has no lease, and journal reports append suspension to the session.
- No RETIRED state: savectl_destroy returns BUSY until the controller is closing, idle and free of obligations.
- A complete FINISHED whose installed binding fails verification goes to IDLE_CHANGED at once. The outcome is
  SAVE_FAILED/CHANGED, the saved id unknown, and the same conflict checkpoint as an idle detection is requested.
- Full text: docs/decisions/wave1-savectl-spec.md "Draft A27".

## Signatures of 2026-11-24 (advisor's full read at 48c608c)
- edit.h is SIGNED: 5 phases, with FINAL_PENDING the only post-commit state. Textual cuts applied by the coordinator:
  - edit_direction deleted (edit_replay takes undo_replay_direction);
  - edit_create takes const edit_options *.
- savectl.h is SIGNED: 22 states. Textual cuts applied by the coordinator:
  - savectl_failure.detail became int service_error;
  - the checkpoint callback's owner argument was cut. Every call site in the spec (Keep, idle detection, failed
    verification, CONFLICT_CANCEL) passes the controller's own buffer; peers are protected by the session under fence.
- Unblocked:
  - the piece.h reader for pinned stores (S3): Astra writes the proposal;
  - edit splits into EDIT-CORE (Sol, after N2, with a flat journal double) and EDIT-INTEGRATION (Claude/Muse, after
    2b-1).
- savectl's bead waits for L2-1 and L2-3.
- (Advisor, later the same day.) The fence and release_fence callbacks lose their saver argument: ctx identifies the
  controller. token and displaced_key stay, because they change per save.
- The edit-core and edit-integration briefs are SIGNED. EDIT-CORE is developed against the double after N2, v2-bkz and
  the piece reader erratum, and lands after 2b-1, with its landing reads done on the wip.

## Wave 1 L5 contract signed (advisor, 2026-11-25 20:25 CET)
docs/decisions/wave1-app-spec.md, read in full at a53a0f6 (body and errata), is SIGNED as the minimal Wave 1 L5
contract: 22 commands, 20 public functions (loop 5, buffers 8, save 3, session 4), zero L5 save phases (A27), and step
3's fairness per A28(6).
Where each erratum goes:
- 2b-1: erratum 2 (without its restart and rotation sentences), the journal.h part of 8, and erratum 9's "existing
  checkpoint slot".
- 2b-2: the journal.h part of 5, and erratum 2's restart sentence.
- 2b-3: erratum 9's constant and derivation, and the high-waters through rotation.
- savectl brief: erratum 1, the savectl parts of 3 and 5, and savectl_runnable from 8.
- EDIT-CORE finishing pass: confirm the edit.h parts of 1 and 8.
- L5 brief: erratum 9's session policy, plus three corrections:
  (1) intake against an intersecting claim is always REFUSED, busy, naming the holder. The FIFO head may wait only on
      something that completes without later input from the same stream, and the worker lists every head wait and
      what ends it;
  (2) the active owner is defined at the ADMISSION of CLOSE_DISCARD;
  (3) app_next_deadline_ns returns OS_DEADLINE_NEVER in Wave 1 unless a real deadline source is named.

## A29. Display lines on a byte grid (advisor, 2026-11-25 22:10 CET; docs/decisions/wave2-viewport-layout-spec.md at 16ffada)
Amends PLAN §4.5.
- In both modes, display lines break at BOF, after each LF, and at the aligned interior grid starts, at a fixed grid
  spacing S = 32,768 bytes. The maximum display-line span is D = 2S + 4 = 65,540 bytes.
- S is derived from the G5 cold placement: an ordinary wrapped placement stages at most two display lines, and
  2(2S + 4) x 30.87 ns <= 5,000,000 ns gives S <= 40,490, whose largest power of two is 32,768. That is a 4.046 ms
  two-line scan estimate; the whole viewport is unmeasured.
- Decoder, grapheme, column, indentation and wrap state reset at each start. The local upward row cache is kept.
  Absolute grid arithmetic replaces long-line checkpoints.
- In a row certificate, `line_start` is the current display-line start, and `approximate` means "this display line
  starts synthetically"; all its rows have exact geometry under this rule.
- Logical line numbers still count LF only, with knowledge expressed separately by has_exact_line.
- The byte anchor is preserved, and the same rows are certified on every restore.
- Visible behaviour (for Tobias): physical lines longer than S fold at the grid with wrap on or off, and tabs,
  indentation and grapheme segmentation restart at a fold. Valid UTF-8 scalars and CRLF stay intact.

## L2-1 landed (1.33; advisor's owner read, 2026-11-25)
Findings, none blocking:
- O1 (v2-4xk, code): remove the `source` parameter of file_temp_prepare and file_save_write. Prepare takes and retains
  the source from the snapshot's backing (erratum 5: piece_backing.ctx is the file_source of a file-created mapping),
  and refuses a mapped backing that file did not create. This also removes file_save_begin's loan of a copy source, the
  save_source field, and one column of §14.
- O2 (v2-4xk, code): a copy backing closes its original fd at the end of acquisition (R5-B). After that, the copy case
  of source_displaced and of file_check's source leg is gone by construction.
- O3 (on the N1 bead, P2): the uniform form of the rename-window check is a before/after fstat pair on an fd of the
  DESTINATION opened at publish, for every save over a present destination. Evaluate it together with
  publish-by-exchange.
- O4 (a ruling for savectl's brief): savectl drives the file_temp_* core from its own operation slot. The file object's
  asynchronous save pipeline is DELETED in savectl's bead: eight functions, file_save_phase, file_save_op, the save
  fields and their tests. A reason to keep it is a counter-argument for the advisor before the brief is signed.
- O5 (Wave 1 deletion review): decide whether struct file, file_acquired and file_job_slot become opaque.
- O6 (note): witness_check keeps a 65,536-byte buffer on the stack; revisit only with a small-stack thread.
- Survivors R5f, R5h and R5i/j go to v2-4xk. R5i/j needs a decision there: either os distinguishes EMFILE from EIO, or
  the recover rule is restated in terms of what os can report.

## A30. Render, GL and font: backend-owned atlas with tile deltas (advisor, 2026-11-25; docs/decisions/wave2-render-spec.md at af0e95e)
Amends PLAN §4.6, and the font row of §2 to match.
> **PLAN §4.6, Render & GL & Font.** Keep depth-one T5/device and terminal presentation retirement, with quiescent restart on loss. Shared render_submit_prep admits a common physical frame capacity and snapshots changed cells, fixed-region damage and bounded, tight R8 tile deltas into prepaid frame storage. The backend applies deltas to its private atlas before drawing. A cell waiting for its current tile keeps its geometry and paints background until delivery. Rebuild backend residency from the active font generation on restart. Keep identical pixel-Q8 sampling on GL and XShm, baked ASCII cold start, high-DPI admission and font_async as sole runtime glyph source. Font retention follows CPU publications and physical font jobs. Backend fences retire backend resources. Measure the GL 3.3-compatible direct-cell/TBO upload candidates and ship one baseline-compatible winner.
The atomic inline PLAT_EV_KEY, the coherent PLAT_EV_SURFACE, X11 GL/XShm and Wayland EGL-only decisions in §4.6 stand.
Signed with the Wave 2 render frame contract and the Wave 2 font contract (docs/decisions/wave2-font-spec.md at
af0e95e).

## A31. The Law-2 guard attributes allocations by thread (advisor, 2026-11-25; SIGNED with the plat errata at ae7a836)
- The guard attributes allocations by thread.
- The enforced count is the UI thread's, between ingest and submit: the v2 typing path (ingest of prepaid records,
  mutation, layout, submit) runs on the UI thread.
- Other threads' counts in the same window are recorded and reported, not enforced.
- A worker job that a key's frame waits for before submit is not permitted by design; if one is ever introduced, it
  joins the enforced set.
- W0.9's finding 8, an allocation on the UI thread, is still caught.
- No production threading is shaped to fit the guard: no phase handoff per key.
A31's implementation is base bead v2-ze1. It must land before the first Wave 2 bead whose acceptance runs the guard with
native traffic, which is the first backend bead (not render's null driver).

## A32. First trial, platforms and in-place save (Tobias, 2026-12-25)
Tobias's decisions of 2026-12-25. They override older text in this repository.
- v1 is in cold maintenance. v2 replaces it. No v1 work is planned.
- The first editor Tobias can try is X11 with CPU presentation (XShm raster). It also has basic find, the key commands
  needed for daily editing, and a close prompt for unsaved text.
- GL, Wayland and the minimap come after the first trial. Their signed contracts stand.
- v2 does not need a Windows build before it replaces v1. The `os.h` / `plat.h` seams stay (CLAUDE.md law 5).
- A file the user can write but does not own is saved IN PLACE, because a rename would change its owner. The save shows a
  visible notice that this save was not crash-safe. This settles v2-jh7. It adds one path beside A23's rename protocol
  and changes nothing in it.
- Workers and reviewers are Opus and Sol. A review named "Astra" or "Fable" in an older document is done by a fresh Opus
  or Sol reviewer who did not write the code. Design rulings come from the advisor.

## A33. Contradictions between signed texts, resolved (advisor, 2026-12-25)
- **savectl.h.** The header in wave1-savectl-spec.md now carries L5 errata 1, 3, 5 and 8. It is the text to implement.
- **edit.h.** The edit spec and the edit-core brief now carry L5 erratum 8: `edit_maintain` reports `more`, and one edit
  call issues at most one ready journal record. edit-core's finishing pass implements it.
- **L2-3.** Its brief expected prepare, finish and cancel calls that the signed runtime does not have. The runtime wins.
  savectl drives the sequence through `journal_capture`, `journal_append` and `journal_sync`. L2-3 proves the order and
  the kill cuts at journal level.
- **`journal_capture`** had no owner. 2b-1 owns it, with `journal_cutoff_release`.
- **The self-contained size (2b-3).** L5 erratum 9 and the 2b-3 brief stand (advisor, 2026-12-25). They replace the
  derivation from append service in A23 and A28 rule 8(iii), which are older (2026-11-24 against 2026-11-25). The
  constant is v1's whole-text/delta split, reduced only if one framed checkpoint plus a stated margin exceeds the
  rotation budget. Under A28 a checkpoint no longer delays typing, so the append rate does not bound the size, and a
  constant from one machine's rate is not portable. 2b-3 still measures and reports the time to durability at the limit
  under fair service, because files above the limit are the ones exposed to A23's accepted loss window.
- **Viewport E10.** One sentence was false (forward segmentation from inside a cluster). It is corrected in
  wave2-viewport-layout-spec.md with the counter-example. The code did not change. The advisor accepted the correction and
  keeps the walker (2026-12-25). The issuer's duty is A34.

## A34. Every caret source snaps to a cluster edge (advisor, 2026-12-25)
The viewport walker accepts a caret inside a cluster and does not correct it (E10), so correctness rests on the issuer.
- L5 snaps every caret to a cluster edge before it stores it. The sources are: edits that join clusters, undo and redo,
  reload, session restore, `file:line:col` jumps, mouse hits and find results.
- ONE shared function does the snap. No caller has its own.
- Minimal L5 (v2-0fv.34) owns the function and the sources it has. app_paint (mouse hits), cmd and keys, and find use the
  same function for the sources that first enter there.
- Acceptance includes five U+1F1E6 with the caret at byte 4, arriving once through an edit and once through session
  restore.

## A35. The append stays on the UI thread; a saturated disk is a recorded exception to G1 (advisor, 2026-12-25; docs/decisions/v2-0fv.28-append.md)
- A28 rule 1 stands: the UI thread appends to the named journal. When another process saturates the disk, an append can
  stall for 100 ms or more (M). That delays text and loses none. The G1 regression test runs without a saturating writer
  and says so.
- A22 (Q6): the shared mapping is struck. It stalled for up to 648 ms (M), in the same kernel waits.
- A tmpfs tail that a worker copies to the named journal is the only tested candidate that avoided the stall. It is NOT
  the agreed fallback. Recovery would join two files, and a kill followed by a logout could lose the uncopied tail, so it
  weakens the crash contract. Taking it needs a new design and the advisor's signature. If it is reopened, compare it
  with a worker that appends to the named journal under a bounded, stated lag.
- The writer appends through one internal function with a trace span. It also keeps a per-session count of appends above
  8 ms and the maximum, so that a stall survives the trace ring wrapping and the trial can report it. One such append is
  a data point to look at with its load. It does not reopen the design by itself.
- Not yet measured: many small syncs from other processes (git, package installs, databases), the ordinary developer
  load. 2b-1's bench has an arm for it. It goes to the advisor if more than 1 in 1,000 keys waits above 8 ms.

## A36. Every bench, fuzz or torture job states a cap on total bytes written (advisor, 2026-12-25)
A cap on file size and run time is not enough: the runs behind A35 wrote about 3 TB. Every brief gives a total. No further
disk-saturating run on Tobias's laptop without the advisor's agreement.

## A37. Who pays for a barrier, and two answers of the journal's runtime header (advisor, 2026-12-25; docs/reviews/wave1-journal-writer-landing-opus.md)
Amends the signed runtime section of journal.h. The header must say all of this.
- **Signature:** `journal_sync(journal *, journal_cutoff *payer, journal_position through, journal_request **out)`. There
  is no second call and no matching by position.
- **(a) Free capacity first**, for both forms. With a cutoff as payer, a barrier takes free capacity if there is any, and
  that save's credit only when there is none. With NULL it uses free capacity only and may return LIMIT. (If a save
  always spent its own credit, one with many peer checkpoints would get LIMIT in an image with plenty of room.)
- **(b) Credits serve from PREPARED on.** Before PREPARED a cutoff's credits cannot be spent. LIMIT there is a definite
  pre-prepare failure: the save is refused and nothing on disk has changed.
- **(c) The last credit belongs to the terminal.** Capture funds three barriers (PREPARED, conflict checkpoint, terminal)
  and five requests (declaration, terminal, three barriers). The last credit can be spent only by a sync whose `through`
  covers this cutoff's appended FINISHED or CANCELLED. An extra conflict barrier may get LIMIT; the terminal never does.
- **(d) Nothing is spent for nothing.** A sync at an already durable position spends no seal. When one PAD serves several
  requests, an unspent credit goes back to its own cutoff, or to free capacity if that cutoff has been released.
- **Invariant:** from PREPARED on, whatever other producers do, the terminal and its barrier are always funded.
- `journal_capture` returns WAIT while an open command refers to the displaced generation. Nothing is claimed, the
  outputs are unchanged and no embargo is installed. savectl retries capture before new references to that generation
  are admitted, so repeated undo cannot starve a save.
- `journal_command_member` returns SOURCE for an embargoed reference and consumes nothing. The caller encodes the member
  by value if the literal fits the claim. Otherwise it aborts, before the RAM commit, and begins again.
- `journal_close` stays as signed: WAIT while any request lives.
- **Consequence for 2b-3 and savectl.** A conflict checkpoint is as large as the text, so capture cannot prefund it. In a
  full image it returns LIMIT while the token is live, and ordinary rotation defers on that token. The way out is A28
  5.4, exceptional recovery on budget exhaustion with a live token. 2b-3's acceptance: a full image, an open PREPARED
  token and a conflict checkpoint refused with LIMIT end in a durable CANCELLED through that path, with a kill at each
  step.
- 2b-3 lands before daily use, because after one failed sync the writer refuses all records until rotation exists.

## A38. Seven corrections to the save and edit rules (advisor, 2026-12-25; reviews of v2-0fv.32 and v2-4ht)

savectl:
- **(a) Save As onto a name that appears before the rename** ends in IDLE_CLEAN if the buffer's own file is untouched.
  IDLE_CLEAN means "no conflict", not "saved": saved ID and unsaved state stay, the settlement is SAVE_FAILED, the user is
  told that the name exists, the other program's file is untouched.
- **(b) The buffer's file is deleted:** the saved ID becomes unknown, so the buffer counts as unsaved. If the file
  reappears the ordinary check decides; the old saved ID is never restored because the name is back.
- **Accepted limit of (b):** a file deleted and made anew between two looks cannot be told from an ordinary replacement, so an
  unmodified buffer reloads silently, as A28 intends; the same holds if the look itself fails. A finding here counts only if
  a deletion was seen, or a hint for it arrived, and was then lost.
- **(c) Close with an open token and a stale mapped source:** a protection refused with SOURCE counts as secured and
  CANCELLED is written, only if the user chose to discard and this save's rename is known not to have happened. An unknown
  rename outcome is resolved first. CANCELLED does not claim the refused checkpoint, and recovery does not treat the
  discarded text as protected.
- **(d) Save As:** the source look just before the rename goes. The validation after the temp is written stays; a temp that
  failed it is never published. The recheck of the destination stays, and after the rename a changed source is reported.
- **(e) A failed look at the buffer's own path** no longer bars Save As elsewhere. The source is still validated through the
  held descriptor before and after the write; if that fails, Save As refuses (v2-b4y is Tobias's decision).

edit (replaces the by-value sentence of A37):
- **(f) An embargoed member** always makes the command abort before the RAM commit and begin again. By value fitted a 24-byte
  literal only. LIMIT then leaves text and undo history as they were and is reported.
- **(g) The bookmark rule for a joined endpoint** is struck: every capture seals the burst, so nothing reaches it.

## A39. A second staged declaration of a saved file (advisor, 2026-12-25; docs/reviews/step2-journal-recovery-landing-opus.md)

- **Rule.** Of two staged GENERATION records for one key the reader takes the newer. An active one is never replaced.
- **Why.** The editor dies after GENERATION, the file's mode is changed, and the next session declares again and finishes
  the save. The first declaration's ctime no longer matches, so the old reader called a text unresolved that the file
  held whole: 39 of 1,000 random sessions (M), and none with this rule. No text came back wrong with either.
- **Narrower form, a follow-up before step 2 is shown.** The newer record replaces the older one only if they differ in
  mtime and ctime alone, and it brings its own flags. PREPARED fixes inode, size, content and path, so an honest second
  declaration differs in nothing else. Tests: a declaration after chmod resolves; one that differs in inode, size or path
  is ignored and the first still resolves the text.

## A40. The journal when its disk refuses it, rotation's two exceptions, and the start rule (advisor, 2026-12-25; [proposal](v2-savectl-without-journal.md))

- **A full disk or a broken journal never traps text** (v2-a9c). Typing, undo and saving go on. The image moves into a memory
  file by rotation's image switch; the named image stays as it was, an earlier true state of every text. The row says "Crash
  recovery is off: <reason>", a save "Saved. Crash recovery is off: <reason>".
  - The lock on the named journal stays held meanwhile. A save admitted again after a lost writeback goes through the ordinary
    checks, questions included. Without memory: typing is refused with the reason, and a direct save is the last resort.
  - A23 rules 2 and 4 are suspended only while the image is in memory. A save over a file that another text rests on is then
    refused, closed-but-kept drafts included; the message names the text and what the user can do.
  - The editor also starts this way when it cannot use the image. The way back never overwrites an image whose contents this
    session did not take over completely: such a one exchanges names with the new image in one step and is kept as
    `.damaged-N`, replacing nothing, and the user is told its path. (Corrected 2026-12-25: "first renamed aside" left no
    journal at a kill between the two renames, and the next start began empty.) If that fails, there is no way back in this
    session. Past an image of this session a plain rename is enough; it is known by its inode, and kept open so
    that no other file can get that number.
  - The directory is synced before the image in memory is let go and before the row says that recovery is on again. If that
    fails, the session stays in memory. The lock covers the journal's name throughout.
  - No start and no later copy deletes or overwrites a file beside the journal because it looks like our unfinished one. It
    goes only if its records prove that; otherwise it gets its `.damaged-N` name and the user is told ([v2-a9c](v2-a9c.md)
    section 3).
  - How long typing waits during the copy is measured before it lands; no limit is set in advance.
- **A full image with a save or command open** (v2-0fv.30): the limit is raised in place by exactly the room the refused claim
  needs. The terminal credits stay untouched, the wire does not change, and an ordinary rotation is due once both are closed.
  ENOSPC stays an error of its own and never raises the number.
- **A buffer that rotation cannot carry over** (v2-0fv.30): its text is checkpointed by value first if it can be read without
  the missing file. Otherwise the request ends with SOURCE and the old image stays. No retry loop: again only when the file is
  proven, a checkpoint landed, the buffer left TABS, or typing went quiet after SUPERSEDED. Typing goes on, the raise above
  applies, and the user is told once that the recovery file grows and which file is missing.
- **The start rule** (v2-0fv.34; it corrects section 3 of the proposal). If the journal holds a text by value and its target is
  not the recorded version, the bytes are compared. Equal: clean. Different: the file is opened, and the journal's text stands
  beside it as a draft, "Unsaved text from <time>. The file has changed since", never "older", without a time if none is
  recorded. The draft is shown or reachable by a key the row names. Ctrl+S on it creates NAME.recovered, or NAME.recovered-2
  and so on, and replaces nothing. It stays in the journal until it is saved or explicitly discarded. File gone: as before,
  unsaved text under its name.
- **Pages the kernel dropped after a failed sync** (v2-a8v): a bead of its own before daily use. It starts from the live
  buffers, not from an in-memory tail.
