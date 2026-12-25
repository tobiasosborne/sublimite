# Held keys, clicks and questions: landing review (v2-dvw, v2-yah, v2-svi)

One reviewer (Opus), not the author. Commit d5b45dc5; read as the plain diff from 8ac6880c, since the rest of the three-dot diff is landed.

**Verdict: LAND.** No BLOCKER, no MAJOR.

## Shown (load 17 to 44 throughout, so no timing here is a verdict)

- `check-run` on :380-:389: exit 0, all cases. 150 queued moves in 3 frames; Law 2 guard active, 199 keys, 0 allocations on the UI
  thread; idle 0 ticks in 10 s.
- ASan and UBSan: app_paint, app_trail, raster_transport, layout, render, app. Seven rel suites, five of them Law 2.
- Two editors, the same keys queued and one by one, compared by pixels, and against a full repaint: no difference in 410
  rounds and 138 repaints; 61 rounds had each frame held back 25 ms, 60 ran under ASan.
- Clicks queued behind edits against a model where each character has a name: 158 rounds with the loop held, 104 with the frame
  accepted but not presented, all bytes right. (One mismatch was the harness: two clicks at one place are a double click.)
- The window shrinks, then the question, then Ctrl+Enter 0 to 40 ms later, half with a font change: 625 rounds, never answered.
- The tester's scenarios: only the known `big_line` fails. Random sessions: 68 played, 5 failed, all because the tool answers in a
  window too small for the question; replayed with a wide window all 5 pass.
- Planted faults. check-run catches: no trail, message always whole, size or map not clearing, low window. The unit suites catch: a
  row's last line untagged, the accepted picture taken for the one shown.

## MINOR

1. `src/app/app_window.c:1172,1184`: `receive` just before the submit can take a new size, which clears "shown"; the frame of the old
   width is then accepted and sets it again until the next binding. A user would need Ctrl+Enter within that gap. By reading, not
   shown. `!w->bind_due` in the condition closes it.
2. `src/app/app_paint.c:628`: a question that does not fit is shown cut, not left out, and still names Ctrl+Enter, which then does
   nothing and says nothing. Steps: 960 px wide, Ctrl++ six times, type, Ctrl+Q: the row ends in "Ctrl+S sa". Widening, Esc and Ctrl+S
   work. The decision record says "cut", the brief says "not shown".
3. `src/app/app_window.c:1172`: what `receive` takes there does not count as progress. If the submit is then BUSY, that input waits for
   the renderer's wake or the next event. By reading.
4. A click is looked up when the window receives it. Behind more than about 514 waiting events (ring and plat queue) that is a later
   picture than the user saw. By reading.
5. No test found for the bound in `catches_up`: with it removed `queued_moves` still passes (the other cases were not tried).
6. `docs/decisions/v2-0fv.34.md:47,116,118` still say that input behind a motion waits for its frame.

For the landing of `t3/drive-land`: its lane goes red on this commit. `held_arrow`, `quick_click` and `hidden_indent` now pass and must
leave `EXPECTED`, and `attack.py` has to widen the window before it answers.

## Not checked

A real display (vsync, compositor, window manager), GL and Wayland, TSan, the fuzzers, `check-layers`, `check-contract`, the full
`check-san` and `check-law2`, timing, DPI changes. `check-lints` was stopped in its last
step, the lanes' self-test (`tests/lanes/run.py`); all before it passed. The harness scripts were not kept.
