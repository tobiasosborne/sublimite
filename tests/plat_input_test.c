#include "x11/input.h"
#include "x11/display.h"
#include "os/os.h"
#include <stdio.h>
#include <string.h>
#include <xkbcommon/xkbcommon-keysyms.h>

static bool key(x11_input *in, uint8_t kc, bool down, uint16_t mods, plat_event *e)
{
    return x11_input_key(in, &(xcb_key_press_event_t){.detail = kc, .state = mods}, down, os_now_ns(), e);
}

int main(void)
{
    struct xkb_context *ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
    ASSERT(ctx);
    struct xkb_rule_names rules = {.rules = "evdev", .model = "pc105", .layout = "de"};
    struct xkb_keymap *map = xkb_keymap_new_from_names(ctx, &rules, XKB_KEYMAP_COMPILE_NO_FLAGS);
    ASSERT(map);
    static const char compose[] =
        "<dead_acute> <e> : \"\xc3\xa9\" eacute\n"
        "<dead_acute> <space> : \"123456789\"\n";
    struct xkb_compose_table *table = xkb_compose_table_new_from_buffer(ctx,
        compose, sizeof compose - 1, "C", XKB_COMPOSE_FORMAT_TEXT_V1, XKB_COMPOSE_COMPILE_NO_FLAGS);
    ASSERT(table);
    x11_input in;
    ASSERT(x11_input_init(&in, map, table) == 0);
    plat_event e;
    /* P: evdev's German map places dead acute, E, space, X and Q at these codes. */
    ASSERT(!key(&in, 21, true, 0, &e) && !key(&in, 21, false, 0, &e));
    ASSERT(key(&in, 26, true, 0, &e) && e.u.key.keysym == XKB_KEY_eacute &&
           e.u.key.text == PLAT_TEXT_INLINE && e.u.key.len == 2 && !memcmp(e.u.key.utf8, "\xc3\xa9", 2));
    ASSERT(key(&in, 26, false, 0, &e) && e.u.key.text == PLAT_TEXT_NONE && e.u.key.len == 0);
    ASSERT(!key(&in, 21, true, 0, &e) && !key(&in, 21, false, 0, &e));
    ASSERT(key(&in, 65, true, 0, &e) && e.u.key.text == PLAT_TEXT_TOO_LONG && !e.u.key.len);
    ASSERT(key(&in, 65, false, 0, &e) && e.u.key.text == PLAT_TEXT_NONE);
    ASSERT(!key(&in, 21, true, 0, &e) && !key(&in, 21, false, 0, &e));
    ASSERT(!key(&in, 53, true, 0, &e) && !key(&in, 53, false, 0, &e));
    ASSERT(key(&in, 53, true, 0, &e) && e.u.key.utf8[0] == 'x');
    ASSERT(key(&in, 24, true, XCB_MOD_MASK_5, &e) && e.u.key.mods == PLAT_MOD_ALTGR && e.u.key.utf8[0] == '@');
    ASSERT(x11_repeat_deadline(&in));
    x11_input_focus_reset(&in);
    ASSERT(!x11_repeat_deadline(&in) && !in.held_buttons);

    /* Another client's keyboard grab. It ends repeat. Afterwards
     * Shift is still down: its release comes, with the modifier gone after it. */
    ASSERT(key(&in, 50, true, 0, &e) && key(&in, 24, true, XCB_MOD_MASK_SHIFT, &e) && x11_repeat_deadline(&in));
    x11_input_grab(&in);
    ASSERT(!x11_repeat_deadline(&in));
    uint8_t held[31] = {0}; /* P: KeymapNotify leaves out keycodes 0 to 7. */
    held[50 / 8 - 1] = 1u << (50 % 8);
    held[53 / 8 - 1] |= 1u << (53 % 8);
    x11_input_ungrab(&in, held);
    ASSERT(!key(&in, 50, true, XCB_MOD_MASK_SHIFT, &e));
    ASSERT(!key(&in, 53, false, XCB_MOD_MASK_SHIFT, &e)); /* pressed in the grab */
    ASSERT(key(&in, 50, false, XCB_MOD_MASK_SHIFT, &e) && !in.rep_state);
    /* It ends a compose sequence, and a dead key held through it stays consumed. */
    ASSERT(!key(&in, 21, true, 0, &e));
    x11_input_grab(&in);
    memset(held, 0, sizeof held);
    held[21 / 8 - 1] = 1u << (21 % 8);
    x11_input_ungrab(&in, held);
    ASSERT(!key(&in, 21, true, 0, &e) && !key(&in, 21, false, 0, &e));
    ASSERT(key(&in, 26, true, 0, &e) && e.u.key.utf8[0] == 'e' && key(&in, 26, false, 0, &e));

    /* A layout hotkey changes the map inside its own grab. */
    ASSERT(key(&in, 50, true, 0, &e));
    x11_input_grab(&in);
    ASSERT(x11_input_set_keymap(&in, xkb_keymap_ref(map)) == 0);
    memset(held, 0, sizeof held);
    held[50 / 8 - 1] = 1u << (50 % 8);
    x11_input_ungrab(&in, held);
    ASSERT(key(&in, 50, false, XCB_MOD_MASK_SHIFT, &e));

    /* A key that was down as the keyboard came gives a stale press, and new
     * ones after its release. Without the server's list every key may be one. */
    x11_input_focus_reset(&in);
    x11_input_arrived(&in);
    ASSERT(key(&in, 26, true, 0, &e) && e.u.key.stale && e.u.key.action == PLAT_PRESS);
    ASSERT(key(&in, 26, false, 0, &e) && !e.u.key.stale);
    ASSERT(key(&in, 26, true, 0, &e) && !e.u.key.stale && key(&in, 26, false, 0, &e));
    x11_input_listed(&in, held); /* Shift */
    ASSERT(key(&in, 24, true, XCB_MOD_MASK_SHIFT, &e) && !e.u.key.stale);
    ASSERT(key(&in, 50, true, XCB_MOD_MASK_SHIFT, &e) && e.u.key.stale);
    /* So does one that is still down as the layout changes. */
    ASSERT(x11_input_set_keymap(&in, xkb_keymap_ref(map)) == 0);
    ASSERT(key(&in, 24, true, 0, &e) && e.u.key.stale && key(&in, 24, false, 0, &e));
    ASSERT(key(&in, 24, true, 0, &e) && !e.u.key.stale && key(&in, 24, false, 0, &e));

    /* 32-bit ms wrap: four elapsed ticks, with observation later still. */
    x11_clock clock = {0};
    ASSERT(x11_clock_map(&clock, UINT32_MAX - 1, 10000000) == 10000000);
    ASSERT(x11_clock_map(&clock, 2, 20000000) == 14000000);
    ASSERT(x11_clock_map(&clock, XCB_CURRENT_TIME, 21000000) == 21000000);
    ASSERT(x11_dpi(0, false, 0, 0, 0, 0) == 96);
    ASSERT(x11_dpi(0, true, 640, 480, 160, 120) == 96);
    x11_input_destroy(&in);
    xkb_context_unref(ctx);
    puts("x11 input: dead keys, compose, cancellation, overlength, AltGr, grabs, stale keys, time wrap and DPI fallback passed");
}
