# Keys part A landing review (v2-4tr.7, 48eb4fce)

**LAND.** No BLOCKER, no MAJOR. Reviewer: Opus, not the author.

18 real XKB layouts with all 128 modifier sets: 16,272 typed texts, none swallowed or changed. The reviewer's own line model
of Enter, Tab and Shift+Tab: 60,000 texts, no difference. Backspace and delete against a full cluster walk: 220,705 carets,
none wrong. Config contents, odd file kinds and 800 mutated files: no hang, no crash. 34 of 38 mutants caught.

MINORs, in the backlog bead: Return, Backspace and arrows do nothing while AltGr is held; Alt+digit on French and Czech and
Ctrl+letter on Russian and Greek layouts do nothing (as in v1); Ctrl with keypad plus, minus and 0; the Ctrl+Tab cycle with
`caps:ctrl_modifier`; font sizes of more than nine characters and files over 4,096 bytes get a wrong note; a dangling
config.toml link gives no note. Pasted text must not go through `cmd_insert`: a lone `}` would lose one indent stop.
