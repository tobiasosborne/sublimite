/* The window: the second client of app_buffers beside the command stream
 * (docs/decisions/v2-0fv.34.md, Preview). A key goes plat event -> cmd ->
 * motion through layout or splice through edit -> app_paint -> submit in the
 * turn that received it. UI thread only. */
#ifndef APP_APP_WINDOW_H
#define APP_APP_WINDOW_H

#include "app/app.h"

/* What --trace asks for: every key's receipt and submit go to the trace
 * ring, and the allocator is watched from the one to the other. */
typedef struct app_measure {
    uint64_t keys;          /* measured spans that ended with a submit */
    size_t own, other;      /* allocations in them, on this thread and on others */
} app_measure;

typedef struct app_window_options {
    const char *path;       /* NULL: an empty text */
    double font_points;
    const char *note;       /* first message of the status row, or NULL */
    app_measure *measure;   /* outlives the window; NULL: nothing is measured */
} app_window_options;

/* Opens the window over a serving app and asks for the file. */
app_result app_window_open(app *a, const app_window_options *options);

#endif
