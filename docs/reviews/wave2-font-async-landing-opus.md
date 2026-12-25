# font_async (v2-4tr.2) · landing review, round 1

Reviewer: Opus, 2026-12-25. Reviewed at 7b89b661. The drivers are in `build/review/` of the review checkout. No benchmark
figures were taken.

**Verdict: DO NOT LAND.** One MAJOR. The code follows signed section R-C to the letter, so the advisor must settle the
rule before the author fixes it. The rest is sound: I found no lifetime fault and no wrong ink.

## MAJOR

### M1 · A screen that needs one glyph more than there are slots never gets any ink
`src/font/font_async.c:633-645` (`victim`), used at `:719-728`.

A sweep protects only cells of the accepted publication. A glyph that has just settled is not in one yet. The key that has
no slot evicts it during the very redecoration that would have shown it. The eviction moves the paint serial, so that
candidate is refused. The evicted key is now the one without a slot, and the next settlement starts the same cycle.

Run (`loop.c`): decorate all keys, publish if the paint serial held, step, and redecorate when the serial moves. Real pool,
real faces, 20,000 loop turns.

| Slots | Glyphs on screen | Result | Last frame |
|---:|---:|---|---|
| 64 | 64 | settles after 65 jobs | all inked or legitimately empty |
| 64 | 65 | never settles, 7,060 jobs | 0 ink, 1 marker, 64 blank |
| 64 | 80 | never settles, 9,185 jobs | 0 ink, 16 markers, 64 blank |
| 256 | 280 | never settles, 19,891 jobs | 0 ink, 24 markers, 256 blank |

The expected picture is S glyphs inked and the rest as stable markers. Instead every non-ASCII character except the markers
stays blank for good, while the app redecorates and composes without end. If the font lacks the glyphs, each re-admission
can also start `fc-match` again.

**Path.** app_paint, on the first paint of a screen (open, tab switch, or a size change, which starts an empty bank), when
the screen shows more distinct non-ASCII keys than `caps.slots`. The header sets no lower bound on `slots`, and no document
picks a value. With v1's figure (4,096 less the ASCII sheet) it takes a table of characters on a very large window. With a
few hundred slots an ordinary CJK page is enough. Brief point 4 and the "Bounded lookup and pressure" witness both require
stable markers and no eviction loop.

**Why the tests miss it.** `pressure()` puts the settled glyphs into the live rows by hand. The model picks live rows at
random and never asks whether a screen settles.

**What the advisor must decide.** R-C says a speculative lookup of the same paint may be evicted, and the witness table asks
for exactly that. The entry-state table says "settled, unstamped". They conflict here. Two remedies were tried:
- *In the module, four small edits* (`proto_async.c`): remember whether a sweep ever saw the entry live. Do not evict an entry
  that was never live and was looked up within the last `live_cells` lookups, which is at least one decoration. All the cases
  above settle, and so do the tab switches I tried (60 to 60, 60 to 3, 65 to 3, 80 to 200). It changes the "speculative
  entry" witness, and an entry that was never shown can hold its slot for up to `live_cells` further lookups. I did not run
  the author's suite on it. This is the one I recommend.
- *In the caller only*: `live_rows` also names the candidate being built. This settles when every key has ink. It still loops
  when one key is EMPTY (seen with U+00AD), because an empty cell names no slot. MISSING keys show the marker and have the
  same gap. Not enough alone.

Requiring `slots` to cover every visible cell is not affordable on a large window. The fix needs a test with an app loop:
S+1 keys must reach a fixed point with S inked.

## MINOR

- **m1 · Bootstrap glyphs wait behind a font request.** `font_async.c:530` comes before `:551`. If a configured family is
  requested at start, `font_prepare` holds the one BULK lane through `fc-match` (30 s deadline). Until it returns, é, which is
  in the embedded face, stays blank. Shown with a held helper (`misc.c`): still blank after 1 s. It heals by itself, and the
  helper is normally quick. Validating the embedded face before the first request goes out would remove it.
- **m2 · The cell cap is below v1's largest font.** `font_async.c:129` refuses more than 32 × 60. v1 allows 62 em pixels, a
  37 × 73 cell with the embedded face. `measure` returns LIMIT for a 38 × 73 cap, so a caller cannot provide for it, and the
  embedded face stops at 52 em pixels (61 rows at 53). The brief lowers caps only if a key exceeds 5 ms. The author's worst
  key took 0.116 ms.
- **m3 · A discovery that timed out is permanent.** `font_async.c:421`. `fc-match` past its deadline gives FONT_LIMIT, which
  settles LIMITED with no way to retry until the entry is evicted or the bank replaced. The state table asks for a retry
  condition.
- **m4 · Tests.** No test looks up a key in a READY bank, although staging does so. My stress did it only about ten times per
  run.
- **m5 · Code that can go without losing a requirement.**
  - `font_async_bank.free` and `font_entry.next` as a free list (`:44`, `:537`, `:719-731`): the only push is popped a few
    lines later in the same call, so the list is always empty between calls. Use `fresh < slots ? fresh++ : victim()`. About
    8 lines. `next` stays for the queues.
  - `can_step` (`:511`), `advance` (`:526`) and the WAIT test (`:583-586`) each spell out what work exists. One function that
    returns the next job for a lane would serve all three. About 20 lines.
  - `order` and `first_bank` (`:316`, `:497`) keep one FIFO across two banks. Active bank first is simpler and better for the
    user, but the spec says "oldest admitted key", so it needs the advisor's word. About 8 lines.
  - Zero slots (`:235`, `:684`) could be INVALID at `measure`. About 3 lines.

## NIT

- **n1** With zero credits `step` returns MORE while its only work is a cancelled job that has not returned yet
  (`:575`, 1,000 of 1,000 calls). Correct with one credit or more. A caller must not spin on a zero-credit probe.

## Contract note for the coordinator (signed F3, not a finding)

A full bucket refuses its key even when free slots remain, and the refusal lasts until something else evicts from that
bucket. Measured through `font_async_lookup` with random CJK keys, mean of 10 (M, counts, `bucket.c`):

| Slots | Distinct keys | Keys left as "?" |
|---:|---:|---:|
| 1,024 | 512 | 2.4 |
| 1,024 | 1,024 | 34.3 |
| 4,096 | 2,048 | 4.2 |
| 4,096 | 3,072 | 30.2 |
| 8,192 | 2,048 | 0.0 |

A long Chinese document would show a few permanent question marks. The number of slots for app_paint should be chosen with
this table in view.

## Checked and sound

- **Leases.** A result is read only after `work_handle_finished`. A bank is reused only when neither lease holds it. Messages
  match on slot, epoch, generation, request and incarnation. Each lane has one lease, so each scratch arena has one writer.
- **Wakes.** Physical completion is stored before the pool signals, and a blocked retirement is tried again on every step.
- **Banks.** A new request retires the READY bank at once, so an older one cannot activate, also for A, B, A.
- **Close.** It cancels both leases and waits for both. A message left in the mailbox is stale by epoch and holds no pointer
  into the arena.
- **Typing path.** Lookup hashes and copies at most 124 bytes, probes 4 ways, and sweeps at most once. Identity and tile are
  constant time. No lock or allocation in any of them. `step` takes only the pool's short submit mutex.
- **Runs.** `stress.c` compares every lent tile with one composed separately for the same size and key. It mixes sizes,
  bank swaps, READY lookups, lost wakes and close at any point, and requires live cells never to go stale. Release: 1,737
  sessions, 5.2 million operations, 17,165 tiles, 178,919 evictions. ThreadSanitizer: 1,738 sessions, 5.1 million operations,
  no report. Composed "A" equals the sheet's "A" at 15 and 30 px. `font_async_test` and `law2_font_test` pass in release. I
  did not run the full lanes.

## The author's four questions

1. **No callback for a PRESSURE refusal.** A duty of the caller, not a defect: after accepting a publication whose decoration
   saw PRESSURE, decorate once more. This belongs in the app_paint brief. Until M1 is fixed, that retry also feeds the loop.
2. **Descriptors for inkless ASCII.** A duty of the caller. `font_async_sheet` lends all that `render_bind` needs, and no cell
   ever names an inkless slot.
3. **No field for the required size after a failed preparation.** Not a defect: the signed update has none. The request serial
   and the exact `font_rc` in `notice.primary` are enough to report the refusal and keep the old size.
4. **A used-up incarnation counter gives LIMIT.** Not a defect. It needs 2³² − 1 admissions in one generation, and refusing is
   the right answer.

# Round 2 (last look)

Reviewed at 0f45c717, the fix only, 2026-12-25. Drivers are in `build/review/`. No benchmark figures were taken.

**Verdict: LAND.** M1 is fixed and no BLOCKER or MAJOR is left. One MINOR for the backlog bead, next to m1 to m4 of round 1.
The free list of m5 is gone.

## The four checks

1. **M1 is gone.** `loop.c` and `tabs.c`, unchanged from round 1, now settle in every case.

   | Slots | Glyphs on screen | Round 1 | Round 2 |
   |---:|---:|---|---|
   | 64 | 65 | never, 0 ink | settles after 65 jobs: 64 ink, 1 marker |
   | 64 | 80 | never, 0 ink | settles after 65 jobs: 63 ink, 1 empty (U+00AD), 16 markers |
   | 256 | 280 | never, 0 ink | settles after 257 jobs: 255 ink, 1 empty, 24 markers |

   A new driver (`walk.c`) shows random screens and gives each newly accepted picture that saw PRESSURE one further
   decoration. With `live_cells` equal to the screen it settled about 136,000 screens. Each time only the keys beyond the
   slot count kept a marker. `walk2.c` adds steps in the middle of a decoration, a restart whenever the stamp moves, and
   size changes: about 113,000 more screens and 2,257 bank changes, with the same result.
2. **The rule can protect too much in one narrow state** (r1 below). The clock is sound. It counts lookups for the whole
   service, so an entry's last lookup is never ahead of it. A new bank writes every entry afresh, with the "never seen" mark
   reset. It stops at a third of the 64-bit range and then refuses new keys, so it does not wrap.
3. **Nothing unwritten is read.** Entries are read only below `fresh` and are fully written on admission. A bucket's four
   ways are cleared on its first admission, and its bit survives a bank reuse, where the generation check takes over. Tiles
   are lent only after composition wrote the lent rectangle. The pixel-comparing stress ran with the arena marked
   uninitialised before every open: MemorySanitizer, ThreadSanitizer and ASan/UBSan each gave no report over 2.2 to 2.8
   million operations. As a control, removing the clearing of the ways makes MemorySanitizer report at once.
4. **The author's edge is real, and wider than reported.** See r1. I cannot reach it with ordinary text at 8,192 slots.

`font_async_test` and `law2_font_test` pass in release (0 UI allocations). I did not run the full lanes.

## MINOR

- **r1 · A refused key can keep its marker after the signed extra decoration, with inked glyphs too.** `src/font/font_async.c:644`.
  "Seen" is recorded only by a pressure sweep, not when a frame is accepted. Glyphs that were on screen while no lookup was
  under pressure therefore count as never shown. Sequence: a screen fills the table without pressure, an ASCII screen is
  accepted, then a screen brings one new character. All slots are still in the grace period, so it gets the marker, and the
  extra decoration does not help if `live_cells` is much larger than the screen. Shown with 3 slots, a screen of 4 and a
  `live_cells` of 40: 7,197 of 73,553 screens settled with a marker too many. It is not permanent: every lookup, ASCII too,
  ages the grace period, and at most 4 more decorations healed it there.
  - *Reach.* Every slot must hold a different key looked up within the last `live_cells` lookups. At 8,192 slots that is
    about 8,192 distinct non-ASCII characters in quick succession. Ordinary Chinese text uses far fewer (E). It takes paging
    through a character table on a large window and then jumping to an ASCII page. The same count applies to EMPTY and MISSING
    keys. Hence MINOR.
  - *For the app_paint brief.* It cannot happen if `slots` is at least twice `live_cells`. Otherwise keep `live_cells` close to
    the real grid, not to the largest window ever possible.
  - *Text.* The erratum's "A refusal is never permanent" holds. "Decorate once more" is not always enough. The "Contract edge"
    paragraph in `docs/decisions/v2-4tr.2.md` should not be limited to inkless keys.

## NIT

None new.
