# v2-0fv.47: layout in four files

`layout.c` was one file of 1,860 lines. It is cut along its data flow: `load.c` reads the text, finds the display lines
and decodes their clusters; `plan.c` breaks lines into rows and chooses the rows of the picture; `emit.c` writes cells
and hits. A fourth file, `layout.c`, keeps the storage, the request with its phases and the pictures, because these
belong to none of the three and call all of them. Calls go downward only: `layout.c` → `emit.c`, `plan.c` → `load.c`.

The files share `src/layout/private.h`. A call between files is an exported symbol, and `tools/check_exports.py` wants a
caller in another module or a reservation, so these are reserved: `layout_load_retire`, `layout_load_abandon`,
`layout_load_read`, `layout_load_window`, `layout_load_logical`, `layout_load_line`, `layout_load_clip`,
`layout_load_at`, `layout_load_clusters`, `layout_plan_query`, `layout_plan_band`, `layout_plan_place`,
`layout_plan_reveal`, `layout_emit_row`.
