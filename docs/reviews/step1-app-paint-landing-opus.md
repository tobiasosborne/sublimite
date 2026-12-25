# app_paint landing review (v2-4tr.6, 1f6da5ed)

**REJECT**, two MAJORs, no BLOCKER. Both repaired in 36be55b2 with tests that failed first (exit 134, then 0); by law 8 there
was no second review. Reviewer: Opus, not the author.

1. A begin that superseded pending work could come back STALE, so a key press after goto line, or a notice during a relabel,
   was dropped. Now the pending layout is cancelled before a fresh relabel.
2. Every keyboard caret move showed "Line/column unknown" for one frame. The position now comes from the accepted rows.

The reviewer's random caller (edits, motions, scrolls, resizes, tab switches, refused frames, 2 to 64 font slots) checked
every text cell against the text through the accepted hits: about 880,000 frames, no fault. On the repaired tree 58,847 more.
After a mapped file is truncated between submit and present the picture is right but clicks are lost until a reload.
MINORs: v2-za3.
