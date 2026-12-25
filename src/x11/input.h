/* input.h - X-server-free input translation (P2.2): xcb key events + xkb state -> plat_event,
 * X time -> CLOCK_MONOTONIC mapping, our own key repeat, owner-local state. */
#ifndef EDITOR_X11_INPUT_H
#define EDITOR_X11_INPUT_H
#include "plat/plat.h"
#include "xi2.h"
#include <xcb/xcb.h>
#include <xkbcommon/xkbcommon.h>
#include <xkbcommon/xkbcommon-compose.h>

#define X11_REPEAT_MAX_HZ 1000u /* configuration is clamped; interval is always nonzero */

/* X server time (32-bit ms, wraps ~49.7 d) -> monotonic ns. See docs/decisions/P2.2.md. */
typedef struct x11_clock {
    bool     valid;
    uint32_t ref_ms;
    uint64_t ref_ns;
} x11_clock;
uint64_t x11_clock_map(x11_clock *c, uint32_t x_ms, uint64_t now_ns);

typedef struct x11_input {
    struct xkb_keymap *keymap;      /* owned */
    struct xkb_state  *state;       /* owned; re-synchronised from each event's core state */
    struct xkb_compose_table *ctab; /* owned or NULL */
    struct xkb_compose_state *cstate;
    uint32_t mod_idx[7];            /* PLAT_MOD bit order; XKB_MOD_INVALID if absent */
    x11_clock clock;
    uint8_t down[32];               /* keycode bitmap: keys currently held (drops server repeats) */
    uint8_t swallowed[32];          /* keycodes whose press never reached the consumer: their release is consumed too */
    uint8_t stale[32];              /* keycodes that may have been down before we could know, until their release */
    uint8_t grab_down[32], grab_swallowed[32]; /* the two maps as another client's keyboard grab began */
    uint32_t rep_delay_ms, rep_rate_hz;
    bool     rep_active;
    uint32_t rep_key;               /* keycode being repeated */
    uint32_t rep_state;             /* current post-transition core modifiers/group */
    uint32_t held_buttons;          /* extended buttons, separate from core state/group */
    uint64_t rep_next_ns;
} x11_input;

/* Consumes ctab (may be NULL) even on failure. Owns keymap only on success; caller keeps it on failure. Returns 0 or -1. */
int  x11_input_init(x11_input *in, struct xkb_keymap *keymap, struct xkb_compose_table *ctab);
int  x11_input_set_keymap(x11_input *in, struct xkb_keymap *keymap); /* cancels repeat */
void x11_input_destroy(x11_input *in);

/* Core event state bits (X): shift 1, lock 2, control 4, mod1..5 = 8,16,32,64,128, buttons 256.., group <<13. */
uint16_t x11_mods_from_state(x11_input *in, uint32_t state);

/* Translate one key press/release. Returns true and fills *out when an event should be delivered
 * (false: server-side autorepeat dup, or swallowed by a compose sequence). Updates repeat state. */
bool x11_input_key(x11_input *in, const xcb_key_press_event_t *ev, bool press, uint64_t now_ns, plat_event *out);
/* Pure part: keysym/utf8/mods for a keycode+state (no repeat or compose side effects). */

/* Our repeat timer. Deadline of next repeat in ns (0 = none). */
uint64_t x11_repeat_deadline(const x11_input *in);
/* Emits one repeat event if due and skips missed periods. */
bool x11_repeat_poll(x11_input *in, uint64_t now_ns, plat_event *out);
void x11_repeat_cancel(x11_input *in);
void x11_repeat_configure(x11_input *in, uint32_t delay_ms, uint32_t rate_hz, uint64_t now_ns);
/* Core masks carry only buttons 1..5; retain separately observed extended buttons. */
uint32_t x11_input_buttons(const x11_input *in, uint32_t state);

/* Button translation (core events). Buttons 4-7 become wheel notches. */
bool x11_input_button(x11_input *in, const xcb_button_press_event_t *ev, bool press, uint64_t now_ns,
                      plat_event *out);

/* Focus events of mode NotifyGrab/Ungrab or pointer-only detail do not change keyboard focus: false for those.
 * mode/detail are the X FocusIn/FocusOut fields. */
bool x11_focus_relevant(uint8_t mode, uint8_t detail);
/* The keyboard came: a FocusIn or an EnterNotify of any mode. Every key counts as down already, and its next press
 * as stale, until the server's list or a release tells otherwise. */
void x11_input_arrived(x11_input *in);
/* Any KeymapNotify: the keycodes 8..255 that are down now. A key it leaves out is up, so its next press is new. */
void x11_input_listed(x11_input *in, const uint8_t keys[31]);
/* Forget held keys, repeat and compose state (real focus change). */
void x11_input_focus_reset(x11_input *in);
/* Another client took the keyboard (FocusOut, mode Grab): the same reset, but the keys held now are remembered. */
void x11_input_grab(x11_input *in);
/* The grab ended with focus still here. keys is KeymapNotify's map of keycodes 8..255, which the server sends right
 * after the FocusIn. A remembered key that is still down gives no second press, no repeat, and its release. The
 * release of any other key that is down is consumed, unless a press comes first. */
void x11_input_ungrab(x11_input *in, const uint8_t keys[31]);
/* Turn a decoded XI2 event into a button or motion-then-wheel; returns count (0..2). XI_DeviceChanged carries no
 * input modifiers and yields 0 events without touching the clock map or xkb state. */
int x11_xi2_events(x11_input *in, const xi2_result *r, uint64_t now_ns, plat_event out[2]);

#endif
