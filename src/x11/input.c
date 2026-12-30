/* input.c - key/button translation, time mapping and repeat. Pure: no X
 * connection. */
#include "input.h"
#include <string.h>

#define NS_PER_MS UINT64_C(1000000)

uint64_t x11_clock_map(x11_clock *c, uint32_t x_ms, uint64_t now_ns) {
    if (x_ms == XCB_CURRENT_TIME) return now_ns;
    uint64_t stamp = now_ns;
    if (c->valid) {
        uint32_t ticks = x_ms - c->ref_ms;
        if (ticks <= INT32_MAX) {
            uint64_t ns = (uint64_t)ticks * NS_PER_MS;
            if (c->ref_ns <= now_ns && ns <= now_ns - c->ref_ns) stamp = c->ref_ns + ns;
        } else {
            uint64_t ns = ((uint64_t)UINT32_MAX + 1 - ticks) * NS_PER_MS;
            if (ns <= c->ref_ns && c->ref_ns - ns <= now_ns) stamp = c->ref_ns - ns;
        }
    }
    /* The next sample unwraps against this one. A stamp that would lie in the
     * future became now_ns, so the mapping follows the smallest delay seen. */
    *c = (x11_clock){true, x_ms, stamp};
    return stamp;
}

static const char *const mod_names[7] = {
    XKB_MOD_NAME_SHIFT, XKB_MOD_NAME_CTRL, XKB_MOD_NAME_ALT, XKB_MOD_NAME_LOGO,
    XKB_MOD_NAME_CAPS, XKB_MOD_NAME_NUM, "Mod5"
};

static void cache_mods(x11_input *in) {
    for (int i = 0; i < 7; i++) in->mod_idx[i] = xkb_keymap_mod_get_index(in->keymap, mod_names[i]);
}

int x11_input_init(x11_input *in, struct xkb_keymap *keymap, struct xkb_compose_table *ctab) {
    memset(in, 0, sizeof *in);
    in->rep_delay_ms = 400; in->rep_rate_hz = 30;
    in->ctab = ctab;
    if (ctab) in->cstate = xkb_compose_state_new(ctab, XKB_COMPOSE_STATE_NO_FLAGS);
    if ((ctab && !in->cstate) || x11_input_set_keymap(in, keymap) != 0) {      /* we were handed ctab: release it (keymap stays the caller's) */
        if (in->cstate) xkb_compose_state_unref(in->cstate);
        if (in->ctab) xkb_compose_table_unref(in->ctab);
        in->cstate = NULL; in->ctab = NULL;
        return -1;
    }
    return 0;
}

static void release_all(x11_input *in);

int x11_input_set_keymap(x11_input *in, struct xkb_keymap *keymap) {
    struct xkb_state *state = keymap ? xkb_state_new(keymap) : NULL;
    if (!state) return -1;
    if (in->state) release_all(in); /* a grab in progress keeps its two maps: keycodes stay */
    if (in->state) xkb_state_unref(in->state);
    if (in->keymap) xkb_keymap_unref(in->keymap);
    in->keymap = keymap; in->state = state;
    cache_mods(in);
    return 0;
}

void x11_input_destroy(x11_input *in) {
    if (in->cstate) xkb_compose_state_unref(in->cstate);
    if (in->ctab) xkb_compose_table_unref(in->ctab);
    if (in->state) xkb_state_unref(in->state);
    if (in->keymap) xkb_keymap_unref(in->keymap);
    memset(in, 0, sizeof *in);
}

/* Make in->state's effective modifiers/group equal those in a core event state word. */
static void sync_state(x11_input *in, uint32_t state) {
    uint32_t lock_mask = 0;
    for (unsigned i = 4; i <= 5; i++)
        if (in->mod_idx[i] < 8) lock_mask |= 1u << in->mod_idx[i];
    xkb_state_update_mask(in->state, state & 0xffu & ~lock_mask, 0, state & lock_mask,
                          0, 0, (state >> 13) & 3u);
}

static uint16_t mods_now(const x11_input *in) {
    uint16_t m = 0;
    for (int i = 0; i < 7; i++)
        if (in->mod_idx[i] != XKB_MOD_INVALID &&
            xkb_state_mod_index_is_active(in->state, in->mod_idx[i], XKB_STATE_MODS_EFFECTIVE) > 0)
            m = (uint16_t)(m | (1u << i));
    return m;
}

uint16_t x11_mods_from_state(x11_input *in, uint32_t state) {
    sync_state(in, state);
    in->rep_state = state & (0xffu | (3u << 13));
    return mods_now(in);
}

/* Keep only printable text: control characters (\r \t \x1b \x08 \x7f ...) are for keysym consumers. */
static void set_text(plat_key *key, const char *s, int n) {
    key->len = 0;
    memset(key->utf8, 0, sizeof key->utf8);
    key->text = PLAT_TEXT_NONE;
    if (n <= 0 || (key->mods & (PLAT_MOD_CTRL | PLAT_MOD_ALT | PLAT_MOD_SUPER))) return;
    if (n > (int)sizeof key->utf8) { key->text = PLAT_TEXT_TOO_LONG; return; }
    if ((uint8_t)s[0] < 0x20 || (uint8_t)s[0] == 0x7f) return;
    memcpy(key->utf8, s, (size_t)n);
    key->len = (uint8_t)n;
    key->text = PLAT_TEXT_INLINE;
}

static void translate(x11_input *in, uint32_t keycode, uint32_t state, plat_event *out) {
    char buf[PLAT_UTF8_MAX + 1];
    sync_state(in, state);
    out->kind = PLAT_EV_KEY;
    plat_key *key = &out->u.key;
    key->code = keycode;
    key->mods = mods_now(in);
    key->keysym = xkb_state_key_get_one_sym(in->state, keycode);
    int n = xkb_state_key_get_utf8(in->state, keycode, buf, sizeof buf);
    set_text(key, buf, n);
}

static bool is_down(const x11_input *in, uint32_t k) { return (in->down[(k >> 3) & 31] >> (k & 7)) & 1; }
static void set_down(x11_input *in, uint32_t k, bool d) {
    uint8_t m = (uint8_t)(1u << (k & 7));
    if (d) in->down[(k >> 3) & 31] |= m; else in->down[(k >> 3) & 31] &= (uint8_t)~m;
}

/* Modifier and lock keysyms never take part in a compose sequence (libxkbcommon ignores them too). */
static bool is_modifier_sym(uint32_t s) {
    return (s >= 0xffe1u && s <= 0xffeeu) || (s >= 0xfe01u && s <= 0xfe13u) || s == 0xff7eu || s == 0xff7fu;
}

bool x11_input_key(x11_input *in, const xcb_key_press_event_t *ev, bool press, uint64_t now_ns, plat_event *out) {
    uint32_t k = ev->detail;
    memset(out, 0, sizeof *out);
    if (press && is_down(in, k)) {
        (void)x11_mods_from_state(in, ev->state);
        return false;
    }     /* server autorepeat (detectable mode): ours replaces it */
    /* A release goes the way of its press. A press takes back the mark that
     * x11_input_ungrab left; compose below sets its own. */
    uint8_t bit = (uint8_t)(1u << (k & 7));
    bool swallowed = (in->swallowed[(k >> 3) & 31] & bit) != 0;
    in->swallowed[(k >> 3) & 31] &= (uint8_t)~bit;
    bool stale = press && (in->stale[(k >> 3) & 31] & bit) != 0;
    if (!press) in->stale[(k >> 3) & 31] &= (uint8_t)~bit;
    bool was_down = is_down(in, k);
    set_down(in, k, press);
    translate(in, k, ev->state, out);
    out->u.key.action = press ? PLAT_PRESS : PLAT_RELEASE;
    out->u.key.stale = stale;
    out->t0_ns = x11_clock_map(&in->clock, ev->time, now_ns);
    /* The core mask describes state before this transition. Apply the key to
     * xkb after translating it, then keep the post-event state for repeat. */
    if (!press && !was_down && is_modifier_sym(out->u.key.keysym))
        xkb_state_update_key(in->state, k, XKB_KEY_DOWN); /* held before focus arrived */
    xkb_state_update_key(in->state, k, press ? XKB_KEY_DOWN : XKB_KEY_UP);
    in->rep_state = (uint32_t)xkb_state_serialize_mods(in->state, XKB_STATE_MODS_EFFECTIVE) |
                   ((uint32_t)xkb_state_serialize_layout(in->state, XKB_STATE_LAYOUT_EFFECTIVE) << 13);
    if (!press) {
        set_text(&out->u.key, NULL, 0);
        if (in->rep_active && in->rep_key == k) x11_repeat_cancel(in);
        return !swallowed;
    }
    /* Compose / dead keys: feed the keysym; swallow while composing. */
    if (in->cstate && out->u.key.keysym != XKB_KEY_NoSymbol && !is_modifier_sym(out->u.key.keysym)) {
        xkb_compose_state_feed(in->cstate, (xkb_keysym_t)out->u.key.keysym);
        switch (xkb_compose_state_get_status(in->cstate)) {
        case XKB_COMPOSE_COMPOSING:
            x11_repeat_cancel(in);
            in->swallowed[(k >> 3) & 31] |= (uint8_t)(1u << (k & 7));
            return false;
        case XKB_COMPOSE_COMPOSED: {
            char b[PLAT_UTF8_MAX + 1];
            int n = xkb_compose_state_get_utf8(in->cstate, b, sizeof b);
            xkb_keysym_t cs = xkb_compose_state_get_one_sym(in->cstate);
            xkb_compose_state_reset(in->cstate);
            if (cs != XKB_KEY_NoSymbol) out->u.key.keysym = (uint32_t)cs;
            set_text(&out->u.key, b, n);
            x11_repeat_cancel(in);
            return true;
        }
        case XKB_COMPOSE_CANCELLED:
            xkb_compose_state_reset(in->cstate);
            in->swallowed[(k >> 3) & 31] |= (uint8_t)(1u << (k & 7));
            return false;                           /* the cancelling key is consumed (as Xlib/GTK do) */
        case XKB_COMPOSE_NOTHING: break;
        }
    }
    /* Arm repeat (modifiers and keys the keymap says don't repeat never do). */
    if (in->rep_rate_hz && xkb_keymap_key_repeats(in->keymap, k)) {
        in->rep_active = true; in->rep_key = k;
        in->rep_next_ns = now_ns + (uint64_t)in->rep_delay_ms * NS_PER_MS;
    } else if (!is_modifier_sym(out->u.key.keysym)) {
        x11_repeat_cancel(in);
    }
    return true;
}

uint64_t x11_repeat_deadline(const x11_input *in) { return in->rep_active ? in->rep_next_ns : 0; }

void x11_repeat_cancel(x11_input *in) { in->rep_active = false; in->rep_next_ns = 0; }

bool x11_repeat_poll(x11_input *in, uint64_t now_ns, plat_event *out) {
    if (!in->rep_active || !in->rep_rate_hz || now_ns < in->rep_next_ns) return false;
    uint32_t rate = in->rep_rate_hz > X11_REPEAT_MAX_HZ ? X11_REPEAT_MAX_HZ : in->rep_rate_hz;
    uint64_t iv = UINT64_C(1000000000) / rate;
    memset(out, 0, sizeof *out);
    translate(in, in->rep_key, in->rep_state, out);
    out->u.key.action = PLAT_REPEAT;
    out->t0_ns = now_ns;
    in->rep_next_ns = now_ns + iv - (now_ns - in->rep_next_ns) % iv;   /* Skip missed periods. */
    return true;
}

void x11_repeat_configure(x11_input *in, uint32_t delay_ms, uint32_t rate_hz, uint64_t now_ns) {
    in->rep_delay_ms = delay_ms;
    in->rep_rate_hz = rate_hz > X11_REPEAT_MAX_HZ ? X11_REPEAT_MAX_HZ : rate_hz;
    if (!rate_hz) x11_repeat_cancel(in);
    else if (in->rep_active) in->rep_next_ns = now_ns + (uint64_t)delay_ms * NS_PER_MS;
}

uint32_t x11_input_buttons(const x11_input *in, uint32_t state) {
    return ((state >> 8) & 0x1fu) | in->held_buttons;
}

static bool pointer_button(x11_input *in, uint32_t button, bool press, plat_event *out) {
    plat_pointer *p = &out->u.pointer;
    if (button >= 4 && button <= 7) {
        if (!press) return false;
        out->kind = PLAT_EV_WHEEL;
        if (button == 4) p->dy_q8 = -PLAT_WHEEL_UNIT;
        else if (button == 5) p->dy_q8 = PLAT_WHEEL_UNIT;
        else if (button == 6) p->dx_q8 = -PLAT_WHEEL_UNIT;
        else p->dx_q8 = PLAT_WHEEL_UNIT;
        return true;
    }
    if (!button || button > 32) return false;
    out->kind = PLAT_EV_BUTTON;
    p->button = button;
    p->down = press;
    uint32_t bit = 1u << (button - 1);
    p->buttons = press ? p->buttons | bit : p->buttons & ~bit;
    in->held_buttons = p->buttons & ~0x1fu;
    return true;
}

bool x11_input_button(x11_input *in, const xcb_button_press_event_t *ev, bool press, uint64_t now_ns,
                      plat_event *out) {
    *out = (plat_event){.t0_ns = x11_clock_map(&in->clock, ev->time, now_ns),
        .u.pointer = {.x_px = ev->event_x, .y_px = ev->event_y,
            .mods = x11_mods_from_state(in, ev->state), .buttons = x11_input_buttons(in, ev->state)}};
    return pointer_button(in, ev->detail, press, out);
}

bool x11_focus_relevant(uint8_t mode, uint8_t detail) {
    /* WhileGrabbed is a real change: the server never reports it again. */
    if (mode == XCB_NOTIFY_MODE_GRAB || mode == XCB_NOTIFY_MODE_UNGRAB) return false;
    if (detail == XCB_NOTIFY_DETAIL_POINTER || detail == XCB_NOTIFY_DETAIL_POINTER_ROOT) return false;
    return true;
}

void x11_input_arrived(x11_input *in) { memset(in->stale, 0xff, sizeof in->stale); }

void x11_input_listed(x11_input *in, const uint8_t keys[31]) {
    for (uint32_t i = 1; i < sizeof in->stale; i++) in->stale[i] &= keys[i - 1];
}

/* No release was told of these keys: what comes of them next may be a repeat. */
static void release_all(x11_input *in) {
    for (uint32_t k = 0; k < 256; k++)
        if (is_down(in, k)) xkb_state_update_key(in->state, k, XKB_KEY_UP);
    sync_state(in, 0);
    in->rep_state = 0;
    for (uint32_t i = 0; i < sizeof in->down; i++) in->stale[i] |= in->down[i];
    memset(in->down, 0, sizeof in->down);
    memset(in->swallowed, 0, sizeof in->swallowed);
    in->held_buttons = 0;
    x11_repeat_cancel(in);
    if (in->cstate) xkb_compose_state_reset(in->cstate);
}

void x11_input_focus_reset(x11_input *in) {
    release_all(in);
    memset(in->grab_down, 0, sizeof in->grab_down);
    memset(in->grab_swallowed, 0, sizeof in->grab_swallowed);
}

void x11_input_grab(x11_input *in) {
    memcpy(in->grab_down, in->down, sizeof in->down);
    memcpy(in->grab_swallowed, in->swallowed, sizeof in->swallowed);
    release_all(in);
}

void x11_input_ungrab(x11_input *in, const uint8_t keys[31]) {
    for (uint32_t i = 1; i < sizeof in->down; i++) {
        uint8_t now = keys[i - 1], kept = now & in->grab_down[i];
        in->down[i] = kept;
        /* A key pressed during the grab is not marked down: when a client
         * replays the grabbed press, it arrives after this snapshot. */
        in->swallowed[i] = now & (uint8_t)(in->grab_swallowed[i] | (uint8_t)~in->grab_down[i]);
        for (uint32_t bit = 0; bit < 8; bit++)
            if ((kept >> bit) & 1) xkb_state_update_key(in->state, i * 8 + bit, XKB_KEY_DOWN);
    }
    memset(in->grab_down, 0, sizeof in->grab_down);
    memset(in->grab_swallowed, 0, sizeof in->grab_swallowed);
}

int x11_xi2_events(x11_input *in, const xi2_result *r, uint64_t now_ns, plat_event out[2]) {
    if (r->device_changed) return 0;
    plat_pointer p = {.x_px = r->x, .y_px = r->y, .buttons = r->buttons,
        .mods = x11_mods_from_state(in, r->mods)};
    uint64_t t0 = x11_clock_map(&in->clock, r->time_ms, now_ns);
    in->held_buttons = r->buttons & ~0x1fu;
    if (r->button) {
        out[0] = (plat_event){.t0_ns = t0, .u.pointer = p};
        return pointer_button(in, r->detail, r->press, out) ? 1 : 0;
    }
    int n = 0;
    if (r->motion) out[n++] = (plat_event){.kind = PLAT_EV_MOTION, .t0_ns = t0, .u.pointer = p};
    if (r->wheel) {
        p.dx_q8 = r->dx;
        p.dy_q8 = r->dy;
        p.smooth = true;
        out[n++] = (plat_event){.kind = PLAT_EV_WHEEL, .t0_ns = t0, .u.pointer = p};
    }
    return n;
}
