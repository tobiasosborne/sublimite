Bead v2-4tr.2, font_async: the one fix round after the landing review. Review:
docs/reviews/wave2-font-async-landing-opus.md. Go on in your checkout on branch t3/land-font-async, which holds your work, v2
and the review. First `git merge v2`: it brings the erratum in section R-C of docs/decisions/wave2-font-spec.md.

Do these two things and nothing else:
1. M1, by the erratum. The reviewer's prototype is build/review/proto_async.c in
   /home/tobias/.t3/worktrees/sublimite/t3-7fe886cb-2b89605a7660ece2, with its app loop in loop.c and tabs.c (read only, copy
   what helps). Tests first, seen red, with a small app loop that decorates, publishes, steps and redecorates as app_paint will:
   - S+1 distinct characters reach a fixed picture, S with ink, one with the marker, and then no more jobs run.
   - The one left out gets its ink once others have scrolled away, with no edit and no resize.
   - The same with keys that settle EMPTY and MISSING among them, and after a switch between two screens.
   The "speculative entry" witness changes as the erratum says. The free list goes with it, if it falls away for free (m5).
2. A session that shows only ASCII must not pay for its slots. The trial gives font_async 8,192 slots per bank, so tiles, entries
   and ways are touched only as slots are used, not at open. Show it: resident memory after open and after 95 ASCII lookups, at
   512 and at 8,192 slots. If the arena contract needs the ways cleared, say what is touched and how many bytes.

Record the trial setting in docs/decisions/v2-4tr.2.md as a setting, not as contract: 8,192 slots per bank (advisor, 2026-12-25).
A full bucket of four refuses its key while other slots are free; with 2,048 distinct random CJK characters a mean of 4.2 keep
the marker at 4,096 slots and 0.0 at 8,192 (M, counts, mean of 10 runs, the review's table). A tile costs 2 x cell width x cell
height bytes (P).

The other findings are MINOR and go to a backlog bead; leave them. The same reviewer re-checks this once, and that is the last
look (law 8). Work rules and caps as in docs/briefs/W2-font-async.md. Commit on your branch, no push. make check, make check-tsan
and make fuzz-smoke exit 0, seen without a pipe, CONTRACT_CHECK_DISPLAYS=:150-:155. Report: red, green, the lines changed, the
resident figures, exit codes, commit.
