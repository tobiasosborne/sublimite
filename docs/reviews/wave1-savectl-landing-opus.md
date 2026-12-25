# savectl: landing reviews (v2-0fv.32)

Two rounds, two reviewers (Opus), neither the author; then one repair on the advisor's decision, without a third review (law 8).

**Round 1: REJECT**, one MAJOR: repaired in 951bdec7 and confirmed in round 2.

**Round 2 (951bdec7): REJECT**, two MAJORs, both in behaviour new under A38. About 100,000 save, close and fault runs on real files and the
real writer gave no wrong text.
1. A mapped file whose protection its source denied stayed "saved" after it was deleted, so a new file under the name replaced the
   last copy without a question. Now a hint asks first whether the file is gone, also when it arrives during a look.
2. A second hint during a failing look left Save As elsewhere BUSY. Now the look runs again.

**Decided by the advisor with it:** CANCELLED with checkpoint 0 after a discard (A38 c, journal.h); a close after FINISHED needs the discard
word while the save holds its cutoff; a file deleted and recreated between two looks is an ordinary replacement (stated under A38).

Each repair has a test that failed first on both journals. Open: v2-27l (the edit session with savectl, and the way out of a tab that
cannot close), v2-3wm (a needless question after a chmod), v2-0fv.30 (rotation).

**Landing run:** two checks in `tests/file_test.c` (`t_x_sides`, `t_r4_copy_after_foreign_save`) failed about once in 40 runs. Both assume a
new file never gets the inode number of the one it replaced; prepare compares only that number (file.h), publish compares everything
(`t_save_changed_refused`). Each now holds the expected file open, so its number stays taken. No change to the code.
