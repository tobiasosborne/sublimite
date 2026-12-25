# Font lookup landing review · v2-cac

**Verdict: LAND.** No BLOCKER, no MAJOR, three MINORs. Reviewed at 4a207d60 (`git diff 9700691c 4a207d60`). The source was not
edited; mutants were copies outside the tree. It merges with v2 8cf36988 without a conflict (`git merge-tree`).

## 1. The claim: the set holds every character fc-match can return a font for

It holds for every configuration that does not edit `charset`, by the fontconfig source (2.15.0, the version installed here):

- `fc-list` (`FcFontList`) and `fc-match` (`FcFontMatch`) walk the same two sets, `FcSetSystem` and `FcSetApplication`, of a
  configuration loaded the same way. `selectfont`, rejected files, directories, scan rules and the cache act before that, on both.
- The pattern `:` excludes no font. Fonts are merged only when their sets are equal. A failed allocation gives no list, which is UNREADABLE.
- What `fc-match` prints is `FcFontRenderPrepare` of one of these fonts: its own charset, then the `target="font"` rules.
- Variable fonts, named instances, collection members and bitmap fonts are separate entries of the same sets.
- 2.17.1 has the same logic in both functions (compared without formatting).

Measured over every font, not a sample (M, fontconfig 2.15.0): the charset `FcFontRenderPrepare` returns for each of the 1401 faces,
with the editor's text and emoji patterns, has 0 characters outside the list's 86,113. The same 0 for the 1391 faces left when a
`selectfont` pattern rejects variable fonts and a glob rejects a directory.

The two exceptions are finding 1.

## 2. Findings

**MINOR 1. A fontconfig rule that edits `charset` can break the invariant** (`src/font/prepare.c:371`, `src/font/private.h:24`,
`docs/decisions/v2-cac.md`, "Invariant"). Shown with `fc-list` and `fc-match` under a configuration of my own:

| Rule | List has U+1F600 or U+100000 | fc-match prints it |
|---|---|---|
| `target="scan"`, `delete_all` of `charset` on Noto Emoji, DejaVu Sans Mono beside it | no (U+1F600) | yes, and the font has the glyph |
| `target="font"`, `charset` plus U+100000 to U+1000FF | no (U+100000) | yes |

In the first row the old code would draw the emoji and the new one settles it as missing. No rule under `/etc/fonts` or
`/usr/share/fontconfig` here names `charset`, and I know of no published one of either form, so there is no path a user reaches. The rule people do
write, a scan rule that takes characters away, acts on both programs alike. A scan rule that appends a second set prints a comma, which
is UNREADABLE and falls back. One sentence in the decision file would do.

**MINOR 2. Three parts of the test for a complete answer can be removed and `font_system_test` still passes**
(`src/font/discovery_posix.c:148`, `:130`). The code is right in each case; only the tests are missing.

| Removed | Answer that would show it |
|---|---|
| `!reply.line.after` | `printf '20-7e '` (cut after a separator) |
| `rc == OS_OK` | refused at a line's start: `echo 20-7e; echo ' 30'`; for a time-out, 30 s of `echo 20-7e; sleep 100` |
| the `continue` for an empty line | `echo; echo` (every font without characters) must stay UNREADABLE |

**MINOR 3. `same_font` does not notice when the set loses U+20000 to U+2FFFF** (`tests/font_system_test.c:464`) on this machine, although 𠀀 is
in its sample. A loss of kana or of Hebrew fails it.

## 3. The parser and the child

A harness of mine called `font_ask_coverage` with a shell in place of `fc-list` (ASan and UBSan):

- 300 random answers of 1 to 6 lines, some of many 512-byte reads: every bit equal to what the generator wrote, over a
  buffer first filled with ones.
- Range 0-10ffff, a range after it, a comma, upper case, a NUL, `20-`, `-20`, `20-20-20`, only empty lines, a cut line, SIGSEGV after a
  whole line, output closed early: all as the comment in `private.h` promises.
- Cancelled after 0.3 s, five children: silent, endless output, output closed, a grandchild that holds the pipe, SIGTERM ignored. Each
  returned CANCELLED within the 50 ms poll, state UNASKED, child reaped, process group gone. Descriptor count equal before and after.
- A child that never ends: UNREADABLE after 30.0 s.

## 4. Threads and lifetime

- The set is read and written only by the resolve job, one at a time per service; the UI hands the bank over only after
  `work_handle_finished`. A bank is freed only when no lease holds it, so a cancelled job cannot write into the next bank's set.
- The set is part of `sizeof(font_bank)`, which `measure` prepays. The law 2 suites pass; the clear and the fill run on BULK.
- The shipped binary with a fontconfig that never answers (its config file a FIFO): typing and saving worked; quit during the
  query took 85 ms, exit status 0, no child left.
- A font size change during the query waits for the query to end. 9700691c waits for its `fc-match` in the same way, so this is not
  new. After the FIFO was answered, the picture equalled one of a normal run, 0 pixels different.

## 5. Planted faults

22 mutants of `discovery_posix.c` and `prepare.c`: 17 killed, 5 survived (`!line.after`, `rc` twice, the empty line, U+20000 to
U+2FFFF; MINOR 2 and 3). Killed among others: exit status, cut line, both range ends, the token lost or a byte dropped at a read boundary, the clear,
cancel as UNREADABLE, the state not initialised, UNREADABLE read as missing, a narrower query, only the first line.

## 6. Suites, all passing

ASan and UBSan: the 7 font suites, `app`, `app_caret`, `app_conn`, `app_paint`, `app_stream`, `app_trail`. TSan: the 7 font suites, `app`,
`app_paint`. Law 2: all 20 release suites. Also `make all`.

## Not checked

- The figures of the decision file: I did not repeat the timings against the old binary.
- fontconfig versions other than 2.15.0 by running them; 2.17.1 by source only.
- `check-run`, `check-drive`, the fuzz lane, the lints as a whole, GL and Wayland.
- Close or a second size request while a new, not yet active bank runs its query: read in the code, not driven.
- No failing test is attached, as no finding makes the code fail on a path a user reaches.
