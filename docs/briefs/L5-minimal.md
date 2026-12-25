Bead v2-0fv.34, minimal L5: app_loop, app_buffers, app_save, app_session and the headless stream. Opus.

Start: in your checkout `git merge origin/t3/wave1-base` (v2, the 2b-1 journal writer, the unfinished edit-core, the signed
src/savectl/savectl.h). That branch is a common starting point and is never landed. edit-core, savectl, recovery and
rotation are being written at the same time by others; you work against their signed headers.

Contract (signed): docs/decisions/wave1-app-spec.md, whole file, body and errata. Below it: src/edit/edit.h,
src/savectl/savectl.h, src/journal/journal.h, src/file/file.h, src/work/work.h, src/os/os.h; CLAUDE.md (layers, app isolation,
sublimite-v2 namespace); A9, A15, A19, A23, A26 to A28 and A33 to A37 in docs/decisions/wave0-plan-amendments.md.

Build and commit in this order, each part with its own tests, so that a cut-off leaves usable work:
1. The netstring stream codec (pure, fuzzed: partial input at every byte, bad framing, bad arity, range and duplicate-ID
   refusals before any effect), then the FIFO with prepaid reply capacity, then app_step and the wait set.
2. app_buffers: NEW, OPEN, SWITCH, SELECT, TYPE, DELETE, REPLACE, UNDO, REDO, CLOSE_DISCARD, READ, LIST, STATUS,
   LINE_BEFORE, LINE_START; counts; the three maintenance budgets, derived as the spec says. Here a parent process can
   already open, edit and read back through the real kernel and the real writer: say so in a commit of its own.
3. app_session: metadata, small-draft protection, shutdown and close.
4. app_buffers_destination and app_save: admission, claims, fence, callbacks, reply correlation, KEEP, RELOAD, RESOLVE.
5. Installing a recovered image.

Rules that are easy to miss:
- A9: input order holds across an open in progress. Later input never overtakes a head that waits for the opening owner; a
  failed open refuses that input visibly.
- A34, the caret duty: ONE function snaps a caret to a cluster edge before it is stored, for edits that join clusters, undo
  and redo, reload, session restore and later file:line:col jumps. Test: five U+1F1E6 with the caret at byte 4, once
  through an edit and once through session restore.
- savectl_content_identity runs in the same decision that publishes a revision, also when undo returns to an equal ID.
- The loop sleeps when only a worker, an explicit retry or a blocked socket is outstanding. Test it: count the turns
  during a blocked sync. A busy loop is a failure even if every answer is right.
- OTHER_DEPENDENT is decided before savectl is called and leaves no trace: no capture, temp or journal record.
- Another owner's refusals reach the parent with origin, service code and native error, never as a generic failure.

What does not exist yet and how to stand in for it:
- savectl: a double in tests/support/app_savectl_double.* behind the signed header, with its refusals (BUSY, CLOSED, failure
  under a request ID, possible effects pending), not only its successes.
- journal_recover, journal_recovery_next, journal_rotate: a double in tests/support/app_recovery_double.*. It may open the
  live writer through the module-private open of src/journal/writer.h, in tests only. It delivers scripted BUFFER, CONTROL
  and EVIDENCE entries, DAMAGED and SOURCE results, and rotation's WAIT.
- JOURNAL_SELF_CONTAINED_LIMIT comes with rotation (2b-3). Use one named stand-in constant in one place, with a comment
  naming v2-0fv.30, and report where.
- Doubles are never linked into build/rel/sublimite-v2. If the shipped program cannot link before the others land, keep the
  smoke stub in the shipped binary, link the headless driver as a test program, and say so. Do not weaken a lint for it.

Acceptance: the "Acceptance traces" of the spec, except the parts that need the real savectl, recovery or rotation. For
those write the fixture against the double where it means something, and list what remains by bead number. Drive them from
a separate parent process over the stream, against an independent flat byte model. Law 2: zero allocations on the UI thread
from TYPE to the published change, in the release lane, guard active. A fuzz target for the codec and one for random command
sequences against the flat model.

Not yours: drawing, layout, plat, keys (v2-4tr.6 and .7), the inspector (v2-0fv.35), in-place save (v2-0fv.33). A window
will later drive the same app_buffers and app_step as the stream does, so keep the stream a client of them, with no
editing logic inside the codec.

Files you own: src/app/**, src/main.c, tests/app_*, tests/law2_app_test.c, tests/support/app_*, fuzz/app_*,
fuzz/corpus/app_*/**, docs/decisions/v2-0fv.34.md. Additive lines only in Makefile, tests/lanes.mk,
tools/export-reservations.txt and tools/system-symbols.txt. Lower modules are not yours: a fault there goes in the report with
its counter-example, and you go on.

Work rules: red-green TDD, and the smallest code that meets the contract. No speculative configuration, no second way to do
one thing. Commit in steps on your own branch, no push, no bd, no subagents. No rm -rf, no mktemp with a clean-up trap, nothing
outside your checkout and HOME; builds in build/; tests use disposable XDG_DATA_HOME, XDG_CONFIG_HOME and XDG_RUNTIME_DIR
under build/. At most make -j3: other jobs share the box. Total disk writes of all tests and fuzz runs together at most
4 GiB beyond the build. Never touch display :0, ~/.local/bin/sublimite or v1's profile and journals. If a signed text is
wrong, give the counter-example, go on with the rest and put the question in the report.

Lanes on your branch: make check, make check-tsan, make fuzz-smoke, exit codes seen without a pipe,
CONTRACT_CHECK_DISPLAYS=:210-:215.

Report: what a parent process can do today, with a transcript; red and green evidence per part; the list of what waits for
which bead; every double and stand-in; exit codes; line counts; questions on signed text; branch, commit, checkout path.
