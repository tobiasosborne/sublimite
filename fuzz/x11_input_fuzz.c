/* Adapted from v1's X-server-free translator fuzzer. No filesystem writes. */
#include "x11/input.h"
#include "os/os.h"
#include <string.h>

static void check_key(const plat_event *e)
{
    ASSERT(e->kind == PLAT_EV_KEY);
    ASSERT(e->u.key.len <= PLAT_UTF8_MAX);
    ASSERT((e->u.key.text == PLAT_TEXT_INLINE) == (e->u.key.len > 0));
    if (e->u.key.action == PLAT_RELEASE) ASSERT(e->u.key.text == PLAT_TEXT_NONE);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);
int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    static struct xkb_context *ctx;
    static struct xkb_keymap *map;
    static struct xkb_compose_table *table;
    if (!ctx) {
        ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
        ASSERT(ctx);
        struct xkb_rule_names rules = {.rules = "evdev", .model = "pc105", .layout = "de"};
        map = xkb_keymap_new_from_names(ctx, &rules, XKB_KEYMAP_COMPILE_NO_FLAGS);
        static const char compose[] = "<dead_acute> <e> : \"\xc3\xa9\" eacute\n";
        table = xkb_compose_table_new_from_buffer(ctx, compose, sizeof compose - 1, "C",
            XKB_COMPOSE_FORMAT_TEXT_V1, XKB_COMPOSE_COMPILE_NO_FLAGS);
        ASSERT(map && table);
    }
    x11_input in;
    ASSERT(x11_input_init(&in, xkb_keymap_ref(map), xkb_compose_table_ref(table)) == 0);
    uint64_t now = 0;
    bool up[256] = {false}; /* released, and neither pressed nor listed as down since */
    for (size_t i = 0; size - i >= 4; i += 4) {
        plat_event e;
        uint8_t op = data[i];
        uint16_t state = (uint16_t)((uint16_t)data[i + 2] | ((uint16_t)(data[i + 3] & 3u) << 13));
        now += UINT64_C(1000000) * data[i + 3]; /* P: one byte of elapsed milliseconds. */
        xcb_key_press_event_t key = {.detail = data[i + 1], .state = state, .time = (uint32_t)(now / 1000000)};
        switch (op % 8) {
        case 0: case 1:
            if (x11_input_key(&in, &key, op % 2 == 0, now, &e)) {
                check_key(&e);
                ASSERT(!e.u.key.stale || (e.u.key.action == PLAT_PRESS && !up[key.detail]));
            }
            up[key.detail] = op % 2 != 0;
            break;
        case 2:
            if (x11_repeat_poll(&in, now, &e)) {
                check_key(&e);
                ASSERT(e.u.key.action == PLAT_REPEAT && x11_repeat_deadline(&in) > now);
            }
            break;
        case 3:
            x11_input_focus_reset(&in);
            x11_input_arrived(&in);
            memset(up, 0, sizeof up);
            ASSERT(!in.held_buttons && !x11_repeat_deadline(&in));
            break;
        case 4:
            x11_repeat_configure(&in, data[i + 1], data[i + 2], now);
            if (!data[i + 2]) ASSERT(!x11_repeat_deadline(&in));
            break;
        case 5: {
            xcb_button_press_event_t button = {.detail = key.detail, .state = key.state, .time = key.time};
            (void)x11_input_button(&in, &button, (op & 8u) != 0, now, &e);
            break;
        }
        case 6:
            x11_input_grab(&in);
            ASSERT(!x11_repeat_deadline(&in));
            break;
        case 7: {
            uint8_t keys[31];
            for (size_t k = 0; k < sizeof keys; k++) keys[k] = data[i + 1 + k % 3];
            x11_input_listed(&in, keys);
            for (size_t k = 0; k < sizeof keys * 8; k++) up[k + 8] = up[k + 8] && !((keys[k / 8] >> (k % 8)) & 1);
            x11_input_ungrab(&in, keys);
            /* The fate of every key that is still down is settled. */
            for (size_t k = 0; k < sizeof keys; k++) ASSERT((in.down[k + 1] | in.swallowed[k + 1]) == keys[k]);
            break;
        }
        }
    }
    xi2 xi = {.opcode = size > 1 ? data[1] : 0};
    (void)x11_xi2_parse_query_device(&xi, data, size);
    x11_xi2_enter(&xi);
    xi2_result r;
    plat_event events[2];
    if (x11_xi2_decode(&xi, data, size, false, &r)) (void)x11_xi2_events(&in, &r, now, events);
    if (x11_xi2_decode(&xi, data, size, true, &r)) (void)x11_xi2_events(&in, &r, now, events);
    x11_input_destroy(&in);
    return 0;
}
