Bead v2-0fv.28, the journal writer: the send-back round after the landing review. Review:
docs/reviews/wave1-journal-writer-landing-opus.md, with inputs, expected and actual results for every item. Your
checkout is on branch t3/land-journal-writer now: your work merged with v2 and with the review file. Go on there.

Must-fix, each with a test that fails first, in journal_test or the fuzzer, and stays:
- MF1. Barrier credits. Implement amendment A37 (end of docs/decisions/wave0-plan-amendments.md): the payer parameter,
  rules (a) to (d), the invariant, and the sentences on capture's WAIT and the member's SOURCE, all in journal.h. In a
  commit of its own.
- MF2. A new BASE ends every older checkpoint of its buffer and every request that would join one. Teach the fuzzer
  reloads: a BASE on a live buffer is legal.
- MF3. No ASSERT that a short or failed write can reach (A15). Walk through every ASSERT of writer.c with that question
  and list in the decision file those you changed.
- MF4. A checkpoint request never joins an instance while a by-reference final of that buffer is held. Look for the same
  mistake elsewhere: every decision taken from state that only publish() updates, while a frame is held.
- MF5. journal_close returns WAIT while any request lives, as the signed header says, one with only the internal
  reference included. Correct t_close_waits.
- Decision 8's text: encoding the refused member by value works only when the literal fits the claim; otherwise the
  caller aborts and begins again. A test for both.

The reviewer's own random driver found what the author's model could not, because it shares nothing with the writer:
/home/tobias/.t3/worktrees/sublimite/t3-21272168-74b17dd554cca8ef/build/review/rnd.c (cx.c beside it holds the ten
counter-examples). Bring it into the tree as tests/journal_ledger_test.c, cleaned up to house style, with a fixed seed
range that runs in a few seconds in the sanitizer and the TSan lane. Keep its independent ledger; do not rewrite it in
terms of the writer. Extend it with two or more open saves, syncs that belong to no save, a full request
table, reloads, and a replacement conflict checkpoint. Images stay in memfds, with a cap on total bytes. It must find each
of MF1 to MF5 in the old writer, or say which it cannot. Do not change that
checkout.

Each of MF1 to MF5 has a NAMED test that fails on e6eb9d7b, and rules (a) to (d) of A37 have one each. Show the red run of
each. The same reviewer re-checks your changes once. The driver must cover two open saves, syncs that belong to no save
and reloads before landing; if the full request table or the replacement conflict checkpoint would hold you up, leave them
out and say so.

Not in this round: the review's backlog list. If an item turns out to be larger than it says, stop and report.

Same work rules, owned files and caps as docs/briefs/L2-2b1-journal-writer.md; new disk writes at most 1 GiB. Commit on
t3/land-journal-writer, no push. Update docs/decisions/v2-0fv.28.md. make check, make check-tsan and make fuzz-smoke exit
0 with CONTRACT_CHECK_DISPLAYS=:170-:175. Report per item: red, green, the lines changed; then exit codes and the commit.
