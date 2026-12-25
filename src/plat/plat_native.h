#ifndef PLAT_PLAT_NATIVE_H
#define PLAT_PLAT_NATIVE_H

#include "plat/plat.h"

/* Includes plat/plat.h. No XCB, GL, EGL or Wayland headers. */
typedef struct plat_native_binding plat_native_binding;
typedef struct { uint64_t epoch; uint32_t frame; } plat_frame_key;
typedef enum { PLAT_NATIVE_XSHM, PLAT_NATIVE_GL33 } plat_native_path;
typedef struct {
    plat_backend backend;
    union { struct { const char *display_name; uint32_t window, visual;
                     int screen; uint8_t depth; bool argb; } x11;
            struct { void *display, *egl_window; } wayland; } u;
} plat_native_target;
typedef enum { PLAT_FRAME_READY, PLAT_PRESENTED, PLAT_DISCARDED,
               PLAT_PRESENT_LOST } plat_notice_kind;
typedef enum { PLAT_TIME_UNKNOWN, PLAT_TIME_MONOTONIC } plat_clock;
typedef struct {
    plat_notice_kind kind; plat_frame_key key; plat_geometry geometry;
    plat_clock clock; uint64_t ns, msc; plat_result reason;
} plat_notice;

plat_result plat_native_bind(plat *p, plat_native_path path,
                             plat_geometry geometry, plat_native_binding **out);
plat_result plat_native_target_get(plat_native_binding *b, plat_native_target *out);
plat_result plat_native_arm(plat_native_binding *b, plat_frame_key key,
                            plat_geometry geometry);
int         plat_native_ready_fd(const plat_native_binding *b);
plat_result plat_native_poll(plat_native_binding *b, plat_notice *out);
void        plat_native_cancel(plat_native_binding *b, plat_frame_key key);
plat_result plat_native_unbind(plat_native_binding **inout);

#endif
