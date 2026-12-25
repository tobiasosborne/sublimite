# Journal recovery landing review (v2-0fv.29)

Two rounds, two reviewers (Opus), neither the author.

**Round 1 (ee5cfba5): REJECT**, two MAJORs, no BLOCKER.
1. If the start that sets a damaged image aside died or failed after the second rename, no later start reported the damage
   or named the copy. Now the copy is `<journal>.unreported-i` until the session has drained the reports and released the
   request; every start looks for such copies.
2. The decision table told savectl to append CANCELLED for a buffer whose tree is NULL, which removed text that would have
   come back with the file. Row and journal.h corrected.

**Round 2 (fe73215e): LAND.** 3,000 chains of 37,554 starts with a kill or failure at every disk step, a full disk, repeated
damage and foreign files under those names: no copy lost, every untaken report came again. 4,600 random sessions with
39,199 starts on the real writer and real files against the reviewer's model: no wrong text. The changed reader rule is
A39.

MINORs in v2-1tf. Known limit: a chmod after a finished save, followed by a kill, leaves the text unresolved (strict file
identity); to be solved before step 2 is shown.
