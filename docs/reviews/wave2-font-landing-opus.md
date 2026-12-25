**DO NOT LAND.** Three must-fixes, all small. The raster, placement, rollback and hostile-byte work held up.

# Wave 2 font landing review (v2-4tr.1)

Reviewer: Opus, 2026-12-25. Change: `git diff f257904 ceb533d` (t3/implement-font). No source file was changed.
Probes are in `build/review/p/` of the review checkout; they are not tracked. Times below are (M) [AC, battery Charging,
load 11 to 17], so they only show the order of size. The visit counts do not depend on load.

## Must-fix

### M1. Process spawning belongs in `os` (coordinator's decision (a)), and a valid reply is lost when SIGCHLD is ignored

`src/font/discovery_posix.c:13-55, 104-192` enters the kernel from `font` and adds 18 kernel or process grants to
`tools/system-symbols.txt`. That contradicts docs/decisions/v2-he7.22.md. It also has two defects that the move must fix:

- **Input:** SIGCHLD is `SIG_IGN`. A process inherits that across exec from its launcher, and nothing in `src/` resets it.
  Call `font_match_family("DejaVu Sans Mono")` with the real `/usr/bin/fc-match`.
  **Expected:** FONT_OK and `/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf`, as with the default disposition.
  **Actual:** FONT_MISSING. The kernel reaps the child itself, `waitpid` returns ECHILD, `reap` returns -1, and
  `capture` (line 168) turns the complete reply into MISSING. Every family and every fallback scalar is lost this way.
  The comment at line 164 (the PID stays reserved until EOF) is also false in this state, so the later `kill(-pid)` can
  reach a recycled group.
- `environ` is read without the lock that `os` uses for readers against `setenv` (by reading, not run).

Smallest API that serves this helper: one blocking call, so no handle can leak.

```c
/* Run argv[0] (absolute path) in its own process group: stdin and stderr are /dev/null, stdout is a pipe.
 * Calls step(ctx, bytes, n) for each chunk (n <= 512), and with n == 0 at least once per poll interval.
 * When step returns false or deadline_ns passes, kills the group. Always reaps before it returns.
 * OS_OK: the child closed stdout and exited, *exit_code is set. OS_E_NOENT: no such program. */
typedef bool (*os_run_step)(void *ctx, const char *bytes, size_t n);
os_err os_run_capture(const char *const argv[], uint64_t deadline_ns, os_run_step step, void *ctx, int *exit_code);
```

The charset parser and `work_should_stop` go into `step`. `os` owns the SIGCHLD disposition (reset it to SIG_DFL once at
start). `strncasecmp` and `sqrt` are not kernel entries and can become `*` grants.

### M2. A valid font is refused because of its U+FFFF end marker

`cmap_format4` (`src/font/face.c:129-149`) refuses the whole face when any mapped glyph number is at or above
`numGlyphs`. The last segment of every format 4 table is the end marker for U+FFFF. OpenType says that this segment need
not contain a valid mapping. The same loop also refuses the common `idRangeOffset = 0xFFFF` in that segment (by reading).

- **Input 1:** the embedded DejaVu Sans Mono with only the last segment's idDelta changed from 1 to 0x8001, as
  `file` with px 16. fontconfig accepts it as a monospaced TrueType font.
  **Expected:** `notice.primary == FONT_OK`. **Actual:** FONT_INVALID, and the embedded face is used.
- **Input 2:** three real fonts installed on this machine, `RotisSans/ROTSAN.TTF`, `ROTSANB.TTF`, `ROTSANI.TTF`, as
  `file:` fallbacks. **Expected:** loaded, first in order. **Actual:** `skipped_fallbacks == 1`. Their last segment is
  (0xFFFF, 0xFFFF, delta 0x8001) with 235 glyphs. They are the only TrueType or OpenType outline fonts among 1,234 faces
  that the validator refuses.

v1 checked the glyph number at lookup and treated an out-of-range one as missing (`font.c:glyph_checked`). Proposal: do
the same in `font_face_glyph`, and drop the per-code walk from `cmap_format4` and the glyph test from `cmap_groups`. That
is shorter and also covers a stray bad entry elsewhere. Keep the offset checks, except for the end-marker segment.

### M3. CFF validation has no bound for the whole face

`font_face_validate` (`face.c:397-401`) gives each glyph its own 100,000 visits (`FONT_CFF_LOAD_VISITS`). The contract
asks that bulk preparation charge "bounded validator visits separately". The only total here is 65,535 × 100,000 =
6.55 × 10^9 visits (P). Glyphs can share one subroutine, so the file stays small.

- **Input:** a CFF font of 624,720 bytes with 65,535 glyphs. Each glyph is two bytes that call one shared subroutine of
  just under 100,000 bytes. **Expected:** an answer after work proportional to the file.
  **Actual:** no answer after 115 s (the probe's limit). It is linear: 1,024 glyphs took 2.3 s and 4,096 took 8.8 s,
  and both faces were then accepted.

During that time the bulk worker is held. If such a font is installed and fontconfig picks it, every `font_resolve` pays
again. Cancellation does work between glyphs. v1 did not walk all glyphs at load, so this is new in v2.

Proposal: one visit budget per face, `8 × CFF length + 100,000`. Measured over the 554 installed CFF faces, the largest
need is 3.09 visits per byte (M, count) and 29.5 million visits in total, so all of them pass with more than twice the
room.

## What I checked

| Area | Result |
|---|---|
| Font suites | 6 suites × release, sanitizer, tsan: 18 of 18 exit 0. `atlasbake` exit 0. |
| Real fonts, validator | 1,234 installed faces (no Type 1). Refused: 3 Rotis (M2), 11 WOFF, 1 colour-only font. |
| Character lookup against stb | 18.4 million lookups, 0 differences. |
| Glyph pixels against plain stb | 237,350 glyphs, including composites and CFF, at 24 px, from all installed fonts except the CJK collections. 79 differ, each by at most 1 level of 255. |
| ASCII sheets, 6 to 72 px, both sizing modes | 6,700 sheets and 636,500 cells from the installed monospaced fonts. Cell size always equal. Largest pixel difference 1. |
| Structured mutation, sanitizers | 8 runs of 40 to 45 s on 7 fonts: 2.27 million inputs, 929,000 accepted and then drawn or shaped. No report. |
| Both fuzz targets, 55 s each | 68,671 and 585,483 inputs. No crash, leak or timeout. Output kept in `build/review/`. |
| Rollback | 11,288 forced runs over arena size, face count, face bytes, scratch, edges, visits and outlines. Every refusal was back at its entry mark. |
| setjmp boundary | Read: no local is changed between setjmp and use, no nesting, target is thread-local. 4 threads × 4,000 compositions mixed with forced jumps under tsan: 0 wrong tiles, no race report. |
| fc-match helper | 15 cases. One fails: ignored SIGCHLD (M1). The others: garbage, endless zeros, endless ranges, ignored TERM, stdout closed early, grandchild holding the pipe, failed exit, cancellation, closed stdin and stdout. All bounded: 200 ms for cancellation, 30 s for a hang. No descriptor and no process left. |
| System coverage | 1,073 scalars. 522 resolved, one of them to an inkless glyph (EMPTY). For the 551 MISSING ones no installed outline font has the character. All default-text and emoji-presentation samples resolved. |
| Exact family | 485 installed families asked by name: 485 correct, 0 refused. |

I first saw a crash in `sfnt_offset`. It came from my probe, which passed an uninitialised start offset; the module's
own caller sets it to 0.

## Coordinator's decisions

- **(a)** Agree. See M1.
- **(b)** Agree: the cell width comes from L1. A16 still says width 1 for the whole set, so it needs an erratum that
  names the East Asian Wide exception. Otherwise the signed text and the test disagree.
- **(c)** Agree for both parts. On this machine no installed family is shadowed (485 of 485), and `file:` is a way out.

## Backlog (one bead)

1. A colour font without usable outlines, given as an explicit `file:` fallback, wins text requests and paints blank:
   `compose.c:61` (`text_art`) ignores `face->color`. Run: U+1F600 U+FE0E gave EMPTY from the colour face, although the
   next fallback has ink. The family route is safe, because it refuses colour fonts.
2. Contract question: with no monochrome emoji font installed, ❤ + U+FE0F ends as MISSING ("?"), although the primary
   has ❤. The contract's rule against the primary preempting an emoji request explains it. A last-resort text glyph
   would be better than "?".
3. `family = "monospace"` is reported missing, because the reply names another family. v1 accepted this generic name.
   The contract says "exact", so this needs a decision.
4. A path whose own name contains `#` (`a#b.ttf`) is refused as a bad index (`prepare.c:19-34`). v1 did the same.
5. fontconfig can answer with a WOFF or Type 1 file, which the validator refuses, and there is only one answer per
   scalar. Adding a format to the pattern would avoid that.
6. A refused system font is loaded and validated again for each new key. The large CJK faces take about 0.2 s each (M).
7. The wait loop wakes every 1 ms for up to 30 s. The child inherits the editor's stdin. M1's API removes the second.
8. The CPU cost of the worst admitted key is not measured (the author says so). It depends on the caps that v2-4tr.2 picks.
9. `font_system_test` leaves one `build/font-system-*` directory per run (16 KB here).

**Dead or duplicate code.** None of it hides a bug.
- `cff_guard.h:64-330` is a second copy of the CFF interpreter that `vendor/stb_truetype.h:2012` already patches with
  a step limit.
- `prepare.c:224`: the first `rc == FONT_OK` is always true there.
- `prepare.c:360`: `attempts == FONT_KEY_MAX_BYTES` cannot be reached, because each attempt needs a different scalar of
  a key with at most 124.
- `face.c:242`: the `default` case cannot be reached after validation.
- `prepare.c:124`: `markers` takes `r8`, which is `s->r8.data`.
- `identity.h:4-5` keeps the v1 guard name `EDIT_FONT_IDENTITY_H`.

**The `src/font/stb_truetype.h` symlink** is not a good idea, but it does no harm today. It exists because the lane
fixture does not copy `vendor/`. It hides a vendored file from the rules for `vendor/`, and a checkout without symlink
support gets a one-line text file. Better: `-isystem vendor` for `font`, as the `atlasbake` rule already does, and let
the fixture copy that one header.

## Re-check at e707239e

**DO NOT LAND.** M1, M2 and M3 are fixed. The fix for M4 causes one new wrong glyph (M5), which takes about three lines to repair.

**M5. A colour face now loses its blank characters.** `font_face_text_glyph` (`src/font/face.c:354`) asks every glyph of a
colour face for ink. NBSP, em space and narrow NBSP never have any, so the face that maps them counts as missing.
- **Input:** the embedded DejaVu Sans Mono with one table tag renamed to `COLR`, as `file`, px 16, `limits.faces = 1`.
  Key U+00A0, span 1, FONT_TEXT. **Expected** (contract: a valid glyph without coverage settles as EMPTY, and ceb533d
  returns it): FONT_EMPTY. **Actual:** `font_compose` gives FONT_NEED_FACE, then `font_resolve` gives FONT_CAPACITY,
  which the service paints as "?". U+2003 and U+202F do the same. With no fonts known to fontconfig the result is INVALID.
- **Reach:** narrow. It needs a monospaced primary with a colour table (none is installed here) and a full face grant or
  no usable discovery. Otherwise the key costs one needless discovery and then settles EMPTY.
- **Proposal:** skip the ink test for the blank characters U+0020, U+00A0, U+1680, U+2000 to U+200A, U+202F, U+205F,
  U+2800 and U+3000. I built that in a copy: the input gives EMPTY again and `font_system_test` passes, M4's case
  included. With this fix and its test, I see no need for another review round.

| Check | Result |
|---|---|
| M1 inputs | Ignored SIGCHLD and SA_NOCLDWAIT both return the DejaVu path. All 15 earlier cases are bounded. No descriptor or process left. |
| M1, two threads | 80 mixed calls (reply, stop, killed child, deadline), with SIGCHLD first ignored: 0 wrong, 0 left over. Same under tsan, no report. |
| `os_run_capture`, read | The leader is watched with WNOWAIT, so its PID and group stay reserved until after the kill, then it is reaped. On ECHILD nothing is signalled. Each end has its own result. The disposition is reset before every spawn, as os.h says. |
| M2 inputs | The changed embedded face and all three Rotis fonts load. No outline font on this machine is refused now. |
| M2, lookup paths | All callers go through `font_face_glyph`, which checks the range in 64 bits. GSUB results are checked in `shape`, composite parts at load, and `font_face_draw` checks again. |
| M3 | My three hostile fonts, the 65,535-glyph one included, end in FONT_LIMIT. All 554 installed CFF faces pass. Composition charges the caller's visit grant, the new ink test included. |
| M4 input | The text key now draws from the next face that has ink. |
| Pixels and lookups | 238,050 glyphs and 6,700 ASCII sheets against plain stb: largest difference 1 of 255. 18.4 million lookups: 0 differences. |
| Structured mutation, sanitizers | 4.78 million inputs on 5 fonts, 1.98 million accepted and drawn. 8 more runs with the colour path forced on. No report in `src/font`. |
| Fuzz targets, 55 s each | 244,778 and 1,098,236 inputs. No crash, leak or timeout. |
| Suites | 18 font runs (release, sanitizer, tsan), `os_test` in release and sanitizer, the bake check, check-symbols and check-exports: exit 0. |
| Rollback | 11,288 forced runs, 0 off the entry mark. |

**Backlog, new:**
1. After stdout closes, a child that has not quite exited is only seen at the next 50 ms wake: 5 of 40 `fc-match` calls and
   30 of 40 `/bin/echo` calls took over 50 ms (M) [mains, load about 6]. Waiting on a pidfd would remove this.
2. `os_environment_mu` has one user. `getenv` in `os_env_get` and `os_app_dir` does not take it. No code in `src/` writes the
   environment, so nothing can go wrong today; the lock has no effect.
3. The older os.h comment "Child processes (spawn, kill, wait) were removed" now contradicts the function below it.

## M5 repaired at the landing

The coordinator repaired M5 in a2a21b9f, with the advisor's agreement: the 17 characters of category Zs and U+2800 skip
the ink test. `color_blanks` in `tests/font_system_test.c` failed first. The reviewer read that commit and agrees: the
list is complete, the test aborts without the fix, and the exemption never forces a blank. U+1680, which usually has ink,
is still drawn, checked with four installed fonts. The Hangul fillers U+3164 and U+FFA0 are default-ignorable, so
`font_plan_key` returns EMPTY before it asks a face (run on the same colour face). Verdict: **LAND**.
