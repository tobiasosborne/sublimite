# v2-0fv.47: layout in four files

`layout.c` was one file of 1,860 lines. It is cut along its data flow: `load.c` reads the text, finds the display lines
and decodes their clusters; `plan.c` breaks lines into rows and chooses the rows of the picture; `emit.c` writes cells
and hits. A fourth file, `layout.c`, keeps the storage, the request with its phases and the pictures, because these
belong to none of the three and call all of them. Calls go downward only: `layout.c` → `emit.c`, `plan.c` → `load.c`.

The files share `src/layout/private.h`.

**A third picture.** `app_paint` used to copy the hits of the picture on the screen, because the next picture was written over
them before it was shown. Now layout itself keeps that past picture: a row's slots belong to at most two pictures, so one of
three places is always free to write to, and a click is answered from what the person sees by the one hit test. The price is a
full plane of cells that the past picture does not need: 13 MB at 3840x2160 (M, one run).
