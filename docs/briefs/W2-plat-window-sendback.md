Bead v2-4tr.3, X11 window: the send-back round after the landing review. Review:
docs/reviews/wave2-plat-window-landing-opus.md, with the inputs and measurements for every item below. Your checkout is on
branch t3/land-plat-window now: your work merged with v2 (font, tabs) and with the review file. Go on there.

Must-fix, each with a test that fails first and then stays in the default suite:
- M1. Keyboard grabs (src/x11/input.c, x11_focus_relevant). Focus events of mode WhileGrabbed are real focus changes and
  are reported. FocusOut with mode Grab ends the repeat, the compose state and the held keys without a FOCUS event.
  Test with a second client that really takes GrabKeyboard, the four rows of the review's table. Afterwards PRESS and
  RELEASE still come in pairs: also cover a key that is still down when the grab ends, and a modifier held through a grab.
- M2. The first smooth scroll after the pointer comes back (src/x11/xi2.c). Scrolling done over other windows never
  reaches ours, on the first entry and on every later one. Clear the valuator history on EnterWindow. The first notch
  after entry must not be lost where the device's current value is known (XI2 device query or DeviceChanged) without a
  round trip on the typing path; v1's behaviour is acceptable if you show that it is the same.
- M3. Counts in replies. Every length, count or format taken from a server reply is checked against the bytes the reply
  really has before it is used: property values, RandR outputs, modes and CRTCs, Render formats, extension replies. Walk
  through all call sites and list them in the decision file. Test through a link wrapper that changes the counts, under
  ASan.
- T1 and T2. The two races in tests/plat_test.c (lines 132 and 180 of the reviewed tree). Repair the tests, not by
  waiting longer: make the sequence they need certain, and accept every legal answer. Then run plat_test 200 times each
  in release, ASan and TSan with no failure, eight at once at most.

Not in this round: the review's backlog list. If a must-fix turns out to be larger than its item says, stop and report.

Same work rules, owned files and caps as docs/briefs/W2-plat-window-followup.md. Commit on t3/land-plat-window, no push.
Update docs/decisions/v2-4tr.3.md. make check, make check-tsan and make fuzz-smoke exit 0 with
CONTRACT_CHECK_DISPLAYS=:190-:195. Report per item: red, green, the lines changed; then exit codes and the commit.
