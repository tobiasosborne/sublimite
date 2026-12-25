# The answer mark (v2-34a): landing review

One reviewer (Opus), not the author. Commit 98757bf9, read as the diff from 9700691c.

**Verdict: REJECT.** One BLOCKER, which the base does not have. No MAJOR.

## BLOCKER: a key held back by another program's grab answers a question that came after it

`src/x11/x11.c:539` (the comparison), `src/plat/plat.h:37`, `docs/decisions/v2-0fv.34.md` ("No clock takes part").

A sequence number says when the server *sent* a key. While a program holds a synchronous keyboard grab, the server keeps the
keys that follow and sends them when that program lets go. They then carry a sequence number behind the mark, but the time at
which they were pressed. `stale` does not catch them: they are not down in the KeymapNotify that comes before them.

Path: unsaved text; Ctrl+Q; a hotkey of another program; Ctrl+Enter before the question is painted; that program lets go after
the question is presented. The editor discards the text and closes. With Ctrl+S on a file another program changed, the same
Ctrl+Enter overwrites that change. Cinnamon's window manager takes each of its hotkeys with such a grab (`XIGrabModeSync`, muffin
master, `src/core/keybindings.c:1524`), and Cinnamon runs on this box. It needs the hotkey's program to be slower than the
question, so it is rare, as was the late read this bead is about; the loss is the same.

Shown by `frozen_answer` in `tests/preview_run.c`, on the unchanged release binary: nothing in the editor is held back, only the
hotkey program is slow. Red here for the discard and for the overwrite (the overwrite run by itself, since the case stops at its first
failure), and for the discard whether the grab ends by AsyncKeyboard or ReplayKeyboard. **Green on 9700691c**, whose clock comparison used the server's own time of the key.

A repair that was tried in a scratch copy: the mark is a zero-length property append, whose PropertyNotify brings the server's time;
a press carries the mark if that event has come and the press's own server time is later. Both times are the server's, so a late
reader changes nothing. `frozen_answer`, `late_answer`, `early_answer`, `unmapped_question`, `questions` and `cut_short` pass with it.

## MINOR

1. `src/app/app_window.c`, `title` with `asked`: a question in the title whose PLAT_MARK is refused as BUSY never gets one. `title`
   returns early on the next turn, since the title is already right, and `services` retries only for a frame. The title says
   Ctrl+Enter discards, and it does nothing until the next Ctrl+Q, size or map. Path: a mapped file cut short by another program,
   unsaved text, and a second close, Ctrl+Q or size that the window's thread reads between the title and its mark. Without any
   hold: 2 of 12 rounds in one run (two Ctrl+Q 0 and 1 ms apart), 0 of 24 in two more, 0 of 36 with bursts of sizes; never at 2 ms
   or more, hence not MAJOR. `title_twice` shows it each time with the thread held at that point; green on the base. Calling
   `asked(w, w->title_asks)` before the early return repairs it (tried). One line, worth taking with the BLOCKER.
2. `src/plat/plat.h:37,71`: the contract does not say that a mark refused with PLAT_BUSY is not taken and must be sent again, and
   "larger each time" is not checked. "The server took the mark before the key" is not true of a key held back by a grab.
3. `asked` turns without a pause while the mark before is still queued. That is microseconds, unless the window's thread waits for
   a reply (a new keymap) of a server that hangs: then one CPU is busy until it answers. `title` had this before. By reading.

## The questions of the brief

- **Order.** Replaced, withdrawn and asked again, resized, unmapped and mapped, a save ending in between, keys read late, a press
  made for the question before: each question and each new showing gets its own number, and `agree` wants exactly that one. No
  wrong answer found by reading or by the cases. Focus lost and regained, and the grabbed key itself when replayed, are
  `stale`'s (`held_in_window` and `held_in_grab` pass; the replay by reading). Repeats
  and releases carry 0. Before any mark `mark` is 0 and `agree` refuses. The difference is taken in 32 bits, and xcb widens the 16
  of the wire; a wrong sign needs 2^31 requests after one mark. An obscured window counts as shown, as before.
- **An end to `moved`.** INVALID cannot come (the number starts at 1). STOPPED comes with LOST, which the same step reads, and
  the app ends: the server killed 0, 5, 20 and 60 ms after Ctrl+Q, exit status 1 within 30 ms each time. BUSY: MINOR 1 and 3.
- **Threads.** `mark` and `mark_at` are touched by the window's thread alone. A second PLAT_MARK is refused as BUSY until the
  first has been sent, so none is overwritten; commands keep their order, so the mark follows its title.
- **Wayland** needs `wl_display.sync` on the queue of the `wl_keyboard`; a press carries the number only once the `done` of the
  newest mark has come. That has the same gap for a key the compositor holds back, and `wl_keyboard.key`'s time has no defined
  base to compare with. The contract should say which of the two it promises.

## Run (load 8 to 31, so no timing here is a verdict)

- `preview_run` on :170-:174, all cases but `large` and `idle`: pass. (Five stopped at first because `preview_run_settled` was not
  built, and `private_display` for want of a second display; all six pass with those in place.)
- `plat_test` with ASan and UBSan, and with TSan, built by hand from the modules it needs; `law2_plat_test`, `law2_app_test`,
  `app_test` in release: pass.
- Planted faults, each caught: every press marked, 16-bit comparison (`plat_test marks`); any mark accepted, `say` keeping the
  mark (`early_answer`); a new size or map keeping it (`unmapped_question`); an unshown frame keeping it (`small_question`).
  `late_answer` is red on 9700691c, so it shows what the bead repairs.

## Not checked

A real display, compositor or window manager; muffin itself; Wayland; the sanitizers on the window's code and on `app_test`;
`check-drive`, `check-lints` and the other lanes; `large` and `idle`. `frozen_answer` and `title_twice` are red on this commit.
