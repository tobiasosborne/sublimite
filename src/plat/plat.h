#ifndef PLAT_PLAT_H
#define PLAT_PLAT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
enum { PLAT_MOD_SHIFT = 1u << 0, PLAT_MOD_CTRL = 1u << 1,
       PLAT_MOD_ALT = 1u << 2, PLAT_MOD_SUPER = 1u << 3,
       PLAT_MOD_CAPS = 1u << 4, PLAT_MOD_NUM = 1u << 5,
       PLAT_MOD_ALTGR = 1u << 6, PLAT_WHEEL_UNIT = 256, PLAT_UTF8_MAX = 8 };
typedef struct plat plat;
typedef struct plat_transfer_buf plat_transfer_buf;
typedef enum { PLAT_AUTO, PLAT_X11, PLAT_WAYLAND } plat_backend;
typedef enum { PLAT_OK, PLAT_EMPTY, PLAT_BUSY, PLAT_UNSUPPORTED,
               PLAT_NO_DISPLAY, PLAT_NO_EGL, PLAT_NO_FEEDBACK, PLAT_CAPACITY,
               PLAT_STALE, PLAT_CANCELLED, PLAT_TIMEOUT, PLAT_INVALID,
               PLAT_IO, PLAT_STOPPED } plat_code;
typedef struct { plat_code code; plat_backend backend; int native_error; } plat_result;
typedef enum { PLAT_CLIPBOARD, PLAT_PRIMARY } plat_selection;
typedef enum { PLAT_PRESS, PLAT_REPEAT, PLAT_RELEASE } plat_key_action;
typedef enum { PLAT_VISIBLE, PLAT_SUSPENDED } plat_drawable;
typedef struct { uint64_t incarnation, serial; } plat_geometry;
typedef struct {
    plat_geometry id;
    uint32_t logical_w, logical_h, pixel_w, pixel_h, scale120;
    double dpi;
    uint32_t work_w_px, work_h_px, max_w_px, max_h_px;
    uint64_t refresh_ns;             /* zero if unknown */
    plat_drawable drawable;
} plat_surface;
typedef enum { PLAT_TEXT_NONE, PLAT_TEXT_INLINE, PLAT_TEXT_TOO_LONG } plat_text;
typedef struct {
    uint32_t code, keysym; uint16_t mods;
    plat_key_action action; plat_text text; uint8_t len, utf8[PLAT_UTF8_MAX];
    bool stale;                      /* a PRESS that may only be the repeat of a key already down when
                                      * the keyboard came or the layout changed; false after its release */
    uint64_t mark;                   /* of a PRESS: the number of the newest PLAT_MARK if the key is known to have
                                      * gone down after the server took the mark, however late either arrives;
                                      * else 0, as for a press in the same millisecond or without a time */
} plat_key;
typedef struct {
    int32_t x_px, y_px, dx_q8, dy_q8;
    uint32_t button, buttons; uint16_t mods; bool down, smooth;
} plat_pointer;
typedef enum { PLAT_READ, PLAT_CLAIM, PLAT_OWNER_LOST, PLAT_DROP } plat_op;
typedef struct {
    uint64_t id; plat_op op; plat_selection selection; plat_result result;
    plat_transfer_buf *buf;          /* moved by poll_reply on READ or poll on DROP, on success */
    int32_t drop_x_px, drop_y_px;    /* saved at drop; selection unused for drop */
} plat_transfer;
typedef enum { PLAT_EV_KEY, PLAT_EV_KEYMAP, PLAT_EV_FOCUS, PLAT_EV_BUTTON,
               PLAT_EV_MOTION, PLAT_EV_WHEEL, PLAT_EV_LEAVE, PLAT_EV_SURFACE,
               PLAT_EV_EXPOSE, PLAT_EV_BLINK, PLAT_EV_TRANSFER, PLAT_EV_CLOSE,
               PLAT_EV_LOST } plat_event_kind;
typedef struct {
    uint64_t seq, t0_ns; plat_geometry geometry; plat_event_kind kind;
    union { plat_key key; plat_pointer pointer; plat_surface surface;
            plat_transfer transfer; plat_result loss; bool focused; } u;
} plat_event;
typedef struct {
    plat_backend backend; const char *title; uint32_t initial_w_px, initial_h_px;
} plat_config;
typedef enum { PLAT_MAP, PLAT_ACTIVATE, PLAT_THEME, PLAT_CURSOR,
               PLAT_BLINK_TIMER, PLAT_KEY_REPEAT, PLAT_TITLE, PLAT_MARK } plat_window_op;
typedef enum { PLAT_CURSOR_DEFAULT, PLAT_CURSOR_TEXT } plat_cursor;
typedef struct {
    plat_window_op op;
    union { struct { const char *token, *startup_id; } activation;
            bool dark; plat_cursor cursor; uint32_t blink_ms;
            struct { uint32_t delay_ms, rate_hz; } repeat;
            const char *title; /* copied; under IPC_ACTIVATION_CAP bytes */
            uint64_t mark;     /* not 0, and the caller makes it larger each time; replaces the mark before,
                                * see plat_key.mark. After PLAT_BUSY it was not taken: send it again */ } u;
} plat_window_cmd;

plat_result plat_open(plat **out, const plat_config *cfg);
plat_result plat_window(plat *p, const plat_window_cmd *cmd);
typedef enum { PLAT_ORDERED_READY, PLAT_REPLY_READY } plat_interest;
int         plat_ready_fd(plat *p, plat_interest interest);
plat_result plat_poll_reply(plat *p, plat_transfer *out);
plat_result plat_poll(plat *p, plat_event *out);
uint32_t    plat_em_px(double points, double dpi, uint32_t max_px);
plat_result plat_buf_new(plat *p, size_t len, plat_transfer_buf **out,
                         uint8_t **writable);
const uint8_t *plat_buf_bytes(const plat_transfer_buf *buf, size_t *len);
void        plat_buf_release(plat_transfer_buf **buf);
plat_result plat_clip_set(plat *p, plat_selection which,
                          plat_transfer_buf **inout, uint64_t *id);
plat_result plat_clip_request(plat *p, plat_selection which, uint64_t *id);
plat_result plat_cancel(plat *p, uint64_t id);
plat_result plat_close(plat **inout);

#endif
