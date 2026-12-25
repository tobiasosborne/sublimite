# v2-4tr.7 · Keys, part A: the key table and the answers behind it

Contract: `docs/briefs/L4-cmd-keys.md`, `src/cmd/cmd.h`, `src/config/config.h`. Tags: (P) derived, (M) measured,
(G) gate. v1 is the oracle pin 6fec2e8.

Calls for L5: `cmd_key`, `cmd_key_up`, `cmd_insert`, `cmd_newline`, `cmd_tab`, `cmd_unindent`, `cmd_backspace`,
`cmd_delete`, `cmd_word_delete`, `config_load`.

## Choices

- **Word delete is handed the walked caret.** The word rule must be viewport's, but the L4 include order has no
  `viewport < cmd`, so cmd cannot call it. L5 asks viewport for `VIEWPORT_WORD_LEFT` or `VIEWPORT_WORD_RIGHT` and passes
  the answer to `cmd_word_delete`. So Ctrl+Backspace deletes exactly what Ctrl+Shift+Left selects. Alternative: a second
  rule in cmd, which the brief forbids, or a new edge in `tools/check_dag.py`, which this bead does not own.
- **The caller hands in the line start** (the ruling of v2-0fv.12). An unknown one is allowed. Each call names its answer.
- **The table is scanned from the top.** One row per binding, and v1's canonical forms (capitals, keypad, `ISO_Left_Tab`)
  are undone before the scan. A binding wins over text. AltGr matches no binding.
- **cmd names its own keysyms.** `src/` builds without `vendor/` (the fixtures of `tests/lanes/run.py`). No static
  assertion can see names private to `cmd.c`, so `every_key` compares the behaviour of every keysym with the system's
  xkbcommon header. The modifiers are in `cmd.h` and are asserted.
- **Block indent is one splice** over whole lines, from the first line's start to the last line's indentation. L5 applies
  it as one step. An empty line is indented too, and a line that the selection only touches at its start is not. Both are
  v1's behaviour.
- **One setting, one note.** No file is silent (a new user would read the note at every start). Any problem gives the default for the whole file. The parser's room follows from the one name,
  so any other key is refused by size or by name.

## Bounds

- `CMD_EDIT_BYTES` 16,384. The worst text costs 19.6 ns per byte ((M)[AC], `INDENT_BLANK_BYTES`) and the UI slice is
  0.5 ms (G), so 25,510 bytes fit (P). This is the largest power of two below that. v1 stopped at 4,096. The figure
  comes from indent's bench and was not measured again for cmd.
- `CMD_CLUSTER_BYTES` 4,096 is `UTF8_GRAPHEME_BUDGET`. It also bounds the text whose columns Tab counts: the slowest
  cluster step costs 28.7 ns per byte ((M), v2-0fv.11), so 0.12 ms (P), and reading 16,384 bytes 0.32 ms (P). Together
  that is below 0.5 ms (G).
- Past a bound, Enter gives a bare line break, Tab a whole level, backspace and delete a part of the cluster. A block over
  the bound is refused with `CMD_EDIT_TOO_LONG`, for the status row. Backspace after an unbroken row of more than 1,024
  flag halves pairs them from the caret, so after an odd row it takes two halves where one is right.

## Different from v1

- Tab follows the file's indentation style, and over several lines it indents them. v1 always typed a tab.
- Enter writes the file's line break, not the one of the current line.
- An unknown key in the configuration is reported. v1 ignored it.

## v1 bindings left out

`tests/cmd_keys_test.c` holds the list with a reason per action, and fails if a row of v1 has no decision.

- The Ctrl+K and Ctrl+J chords and all that stands behind them.
- Ctrl+] and Ctrl+[: Tab and Shift+Tab do it.
- Ctrl+Up and Ctrl+Down (scroll without the caret), subword motion, select line, Insert (overwrite).
- Soft undo and redo, the repeat half of Ctrl+Y, reopen closed tab, add next occurrence.
- Line commands: delete to either end, delete, duplicate, insert before and after, join, move, sort, comment, transpose.
- Bracket commands, go to line, the palette, replace and the other find extras, find in files.
- Every row that v1 has but does not execute.

## Evidence

- Red: with stub bodies all three suites and the fuzzer failed (`cmd_edits_test` bounds: 25 failed checks; `against_v1`
  failed in round 0). Green with the code.
- `cmd_keys_test`: every row of v1, then every keysym in 0..0xffff and 0x1008fe00..0x1008ffff with every set of the four
  shortcut modifiers against v1's table.
- `cmd_edits_test`: 20,000 generated texts against the flat model, word deletes through viewport's own walk, and a count of
  the bytes read at each bound over one-byte spans.
- Hand-made faults in the code: 30 tried. 27 were caught by a test. Three changed nothing, because the code they touched
  was not needed. It was removed.
