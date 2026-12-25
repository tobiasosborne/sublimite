# Viewport landing review · v2-1sg round 4

**Verdict: LAND.** No must-fix. One sentence of erratum E10, repeated in `viewport.h:56`, is false and needs an advisor ruling. The code does what the signed text says.

Reviewed at 6977a6d: `git show 318f5d2`, the N10 test (`git diff 86c827d 6977a6d`), and `src/viewport/viewport.c` in full. The source was never edited. Mutants are copies under `build/review/`, and `viewport.c` compared identical (`cmp`) to 6977a6d after the last run.

## For the advisor: E10's fourth bullet is false

E10 says an endpoint on a scalar boundary inside a cluster "needs nothing: forward segmentation from it ends at the true cluster end". The header says "requires no correction". That fails for the rules that need left context: regional-indicator pairs (GB12/13), emoji ZWJ (GB11) and Indic conjuncts (GB9c).

RIGHT, clip, no extend, caret = mark, on the flat port:

| Text | Clusters start at | Caret | Expected | Actual |
|---|---|---:|---:|---:|
| 5 × U+1F1E6 (20 bytes) | 0, 8, 16 | 4 | 8 | **12**, inside the second pair |
| U+1F469 U+200D U+1F4BB | 0 | 4 | 11 | **7**, still inside the cluster |
| U+0915 U+094D U+0915 | 0 | 3 | 9 | **6**, still inside the cluster |

SELECT_WORD has the same cause: on `.` U+0301 `ab` from caret 1 it returns mark 1, inside the first cluster. LEFT is correct, because it starts from a proof.

Why this does not block:

- The code matches the signed erratum and the brief ("needs nothing").
- The v1 pin also scans RIGHT forward from the raw cursor (`view.c`, `S_NEXT`).
- Contract Q10 already makes the owner snap a newly joined cluster to a legal edge, so L5 should not issue such a caret.
- Nothing is lost, hangs or aborts. The next motion accepts the offset.

Choose one: (a) keep the code, correct the sentence, and say in the header that the issuer snaps to a cluster edge; or (b) have the forward walks start from a backward proof when the endpoint is not a proved boundary. I recommend (a), before the layout brief goes out.

## 1. The five items

| Item | Result | Evidence |
|---|---|---|
| 1. E9 | Done | `admit_cluster` (`viewport.c:393`) classifies the first scalar before any grapheme step. 1 decoder byte, was 8,002. Backward, a rejected cluster can still be replayed from the proof. E9's "distance to the proof" allows that. |
| 2. LEFT over a synthetic seam | Done | Clip and 80-cell wrap; result, decoder bytes and row count asserted. |
| 3. LEFT at wrap width 1 | Done | Result, 2 decoder bytes and one row asserted. |
| 4. Rank evidence rule | Done | `viewport.h:179-186`. The cursor holds no port or snapshot pointer. |
| 5. E10 | Done as written | `ENDPOINT`, `SCALAR_LEAD`, `SCALAR_EDGE` (`viewport.c:638-678`): at most three bytes back, strict decode. The false bullet is above. |

The header gaps on interior-byte column evidence are closed (`viewport.h:129-142`): interior bytes, terminator bytes, EOF and the empty terminal row, the indent formula, clip rows without `end_column`, and the zero-width tie.

## 2. Correctness

No counter-example found on any caret at a cluster boundary, or on any caret E10 normalises to one.

- **Text motions.** 25.9 M random motions against an independent oracle written from the v1 pin's rules: LEFT, RIGHT, word left and right, Select Word, Home, End, Up, Down. 6.8 M carets needed E10. **0 mismatches.** Grids of 8, 16 and 32,768 bytes; clip and wrap widths 1 to 7; grants from 1 to 4,096; injected MORE and WAIT.
- **Carets inside a cluster.** 1.06 M of those motions started there, counted separately; 26,487 differ from the true cluster edge. The ones I inspected are all the E10 issue above.
- **Scroll, reflow, page, Select Line, Seek Line.** 41.8 M motions against arithmetic oracles, random rank knowledge. **0 mismatches.**
- **Borrows and stale evidence.** In the text-motion probe each window was a heap copy freed at the next query or step end, and evidence was overwritten with junk on MORE and WAIT. ASan and UBSan stayed clean.
- **Progress and bounds, by reading.** Every loop either debits a credit or changes to a phase that does. Decoding is capped at 4,096 bytes a step. `next == UINT64_MAX` is always clamped to `length` before arithmetic, and lengths are bounded by 2^60.

RESTORE, FOLLOW, SEEK_BYTE and the document actions were checked by reading and the unit suite only.

## 3. Tests

| Test | Red on | Pristine |
|---|---|---|
| `rejected-word`, `rejected-select` | round 3 source, and a decide-at-cluster-end mutant: 8,002 bytes | green |
| `synthetic-clip`, `synthetic-wrap` | N4: caret 32767, expected 32768 | green |
| `active-proof` | N3: 8,000 bytes for a 2-byte LEFT | green |
| `rank-wake` | V5: MORE instead of WAIT | green |
| `emoji-endpoint` | round 3 source: caret 2, expected 4 | green |
| `paste-endpoint` | round 3 source: caret 2, expected 3 | green |
| `scalar-edges` | round 3 source: caret 3, expected 6 | green |
| `interior_columns` | round 3 fixture: empty terminal row left its credit unspent | green |
| **`ascii-pair-proof-offset` (N10)** | **N10 rebuilt: caret 2, expected 1** | **green** |

N10 starts the parse one byte past the ASCII-pair proof whenever that is still before the cursor. The new test is the one that kills it, as the earlier audit reported.

Two E10 mutants survive the suite. Both are test gaps; the current code is right in each case.

- Look back two bytes instead of three. Missing input: U+1F600 with caret 3 (current code returns 4).
- Skip the strict-validity check. Missing input: an invalid lead before a continuation, such as `F5 80 z` with caret 1 (current code returns 2).

## 4. Dead or duplicated code

No dead function, field or phase. Four conditions can never take their other value, all harmless:

- `viewport.c:477`: `!m->row.newline` is always true there. A terminator cluster always ends the motion first.
- `viewport.c:319`: `m->cursor <= min_u64(m->row.next, m->length)` is always true once `cursor > row.byte`.
- `viewport.c:355` and `:783`: `left` is never 0 and `n` is never 0, because the last unit of a segment always returns END.

One duplicate: the collapse test (LEFT or RIGHT, `low != high`, not `extend`) appears at `viewport.c:209-211` and again at `:241-242`.

## 5. Could layout's author work from `viewport.h` alone?

Yes for the port. One false statement and three omissions:

- **False:** `viewport.h:56`, "A scalar boundary inside a cluster requires no correction."
- **Missing:** the answer's `top.byte` need not be a row start. SEEK_BYTE, RESTORE and FOLLOW return the clamped byte, and layout must resolve its row.
- **Missing:** only the walked caret is normalised. A mark kept by `extend`, and the selection in RESTORE, REFLOW and FOLLOW, come back unchanged and may be inside a scalar.
- **Missing:** whitespace hidden at a soft wrap belongs to `[byte,end)`, so `end_column` and `screen_column` can exceed the text width.

## Runs

- `viewport_test`, release and ASan/UBSan, from the make targets: both `ok`.
- Fuzzer: linked directly against `viewport.c`, `utf8.c` and `libcore.a`, not through the make target. The four seeds replayed, then three 50-second campaigns made 1,005,098 runs with no crash.
- Full lanes and benchmarks not run, as instructed.

## Backlog

- Add the two missing E10 inputs from section 3.
- The fuzzer never generates a caret inside a scalar or a cluster (`viewport_fuzz.c`, the caret comes from `flat_col`).
- No test in the suite frees a window after its step, so a retained borrow would pass.
- `docs/decisions/v2-1sg-report.md` still lists N10 as a survivor (30 of 31).
- Remove the redundant conditions and the duplicate in section 4.
- Add the three header omissions in section 5.
