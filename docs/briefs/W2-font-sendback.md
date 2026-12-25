Bead v2-4tr.1, font: the one send-back round. The review is docs/reviews/wave2-font-landing-opus.md. Its raster, placement,
rollback and hostile-byte findings are good. Four things must change. First `git merge v2` into your branch.

M1. Process spawning moves behind `os`; font enters the kernel nowhere (docs/decisions/v2-he7.22.md).
- Add one blocking call to src/os/os.h and its implementation to src/os. The coordinator accepts the reviewer's shape:
  typedef bool (*os_run_step)(void *ctx, const char *bytes, size_t n);
  os_err os_run_capture(const char *const argv[], uint64_t deadline_ns, os_run_step step, void *ctx, int *exit_code);
  argv[0] is an absolute path. Own process group. stdin and stderr are /dev/null, stdout is a pipe. step gets each chunk
  of at most 512 bytes, and n == 0 at least once per poll interval, so that the caller can cancel. When step returns
  false or the deadline passes, the group is killed. The child is always reaped before the call returns. Give each end a
  distinct result: finished, stopped by step, deadline, no such program.
- An inherited ignored SIGCHLD, or SA_NOCLDWAIT, must not lose a reply or let a kill reach a recycled PID. os_run_capture
  puts SIGCHLD back to its default before it spawns and says so in os.h. No other module uses SIGCHLD.
- `environ` is read under os's own environment lock.
- Do not wake every 1 ms. Wait on the pipe; the poll interval only bounds how late a cancel is seen. State its value and
  derivation.
- Delete font's grants for process, pipe, poll, signal and clock calls. strncasecmp and sqrt may become `*` grants.
- Tests in the os suite, red first: ignored SIGCHLD (the review's input), a child that ignores TERM, a grandchild that
  holds the pipe, stdout closed early, no such program, cancel by step, deadline. No descriptor and no process is left.

M2. A valid font is refused because of its U+FFFF end marker. Check the glyph number at lookup, as v1 did, and treat one
that is out of range as missing. Drop the per-code walk from cmap_format4 and the glyph test from cmap_groups. Keep every
offset check except for the end-marker segment. Red: the embedded face with the last idDelta changed to 0x8001 (primary
must be FONT_OK). The three Rotis fonts are this machine's evidence, not a fixture.

M3. CFF validation needs one budget for the whole face: 8 × CFF length + 100,000 visits. Derivation: the largest need over
554 installed CFF faces is 3.09 visits per byte (M, count). Red: 65,535 glyphs that share one long subroutine; the test
asserts the visit count, not the time.

M4. A colour font without usable outlines, given as an explicit `file:` fallback, wins a text request and paints blank
(review, backlog item 1). That is wrong text on screen. text_art must not take a face that cannot give ink for the
request. Red: U+1F600 U+FE0E with a colour face before a face that has ink. Generate the colour face in the test.

Also, because they are deletions: the unreachable conditions and duplicates listed under "Dead or duplicate code", except
the second CFF interpreter. For that one, say whether cff_guard.h can go now that the vendored header has its own step
limit. Delete it if the hostile-font tests and fuzzers stay green without it and the face budget still holds.

Decided: cell width comes from L1 (erratum in A16). Everything else in the backlog stays there.

Files you own: as in docs/briefs/W2-font.md, plus src/os/os.h, src/os/os_posix.c and tests/os_test.c, additive. No other
module may change. The work rules of that brief hold. Total disk writes at most 2 GiB beyond the build.

Acceptance: a red and a green run for each item; the review's own inputs pass; make check, make check-tsan and make
fuzz-smoke exit 0 with CONTRACT_CHECK_DISPLAYS=:150-:155. Report: evidence per item, the line count before and after, what
you deleted, the grants that remain, branch, commit and checkout path.
