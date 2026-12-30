#ifndef PLAT_PLAT_NATIVE_H
#define PLAT_PLAT_NATIVE_H

#include "plat/plat.h"

/* Includes plat/plat.h. No XCB, GL, EGL or Wayland headers. */
typedef struct plat_native_binding plat_native_binding;
typedef enum { PLAT_NATIVE_XSHM, PLAT_NATIVE_GL33 } plat_native_path;
typedef struct {
    plat_backend backend;
    union { struct { const char *display_name; uint32_t window, visual;
                     int screen; uint8_t depth; bool argb; } x11;
            struct { void *display, *egl_window; } wayland; } u;
} plat_native_target;

plat_result plat_native_bind(plat *p, plat_native_path path,
                             plat_geometry geometry, plat_native_binding **out);
plat_result plat_native_target_get(plat_native_binding *b, plat_native_target *out);
plat_result plat_native_unbind(plat_native_binding **inout);

#endif
