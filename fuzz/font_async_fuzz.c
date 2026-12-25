#include "font/font_async.h"
#include <assert.h>

#define BYTES(s) { (const uint8_t *)(s), sizeof(s) - 1 }

static void event(const work_msg *message, void *ctx)
{
    (void)font_async_event(ctx, message);
}

int LLVMFuzzerTestOneInput(const uint8_t *input, size_t size)
{
    if (!size) return 0;
    /* Keep mutation in memory. Four entries reach all ways of a bucket and
     * the fixed font grants are those exercised by bench/font_bench.c. */
    font_async_caps caps = {{2, 0, 1u << 16, 8, 512, 32768, 16, 30}, 1u + input[0] % 4u, 0};
    const font_key keys[] = {
        {BYTES("é"), 1, FONT_TEXT}, {BYTES("å"), 2, FONT_TEXT}, {BYTES("©"), 1, FONT_TEXT},
        {BYTES("¶"), 1, FONT_TEXT}, {BYTES("α"), 2, FONT_TEXT}, {BYTES(" "), 1, FONT_TEXT},
        {BYTES("ý"), 2, FONT_TEXT}, {BYTES("A"), 1, FONT_TEXT},
    };
    font_async_size extent;
    base_arena arena;
    work_pool pool = {0};
    os_waitset wait = OS_WAITSET_INIT;
    font_async *a = NULL;
    assert(font_async_measure(&caps, &extent) == FONT_ASYNC_OK);
    assert(base_arena_init(&arena, extent.service_bytes) == 0);
    assert(work_pool_init_foreground(&pool, 1, 0) == 0);
    assert(os_waitset_init(&wait) == OS_OK);
    assert(os_waitset_add(&wait, os_wake_fd(work_pool_wake(&pool)), OS_WAIT_IN, 1) == OS_OK);
    assert(font_async_open(&arena, &pool, 1, &caps, (font_async_sources){0}, font_bootstrap(15), &a) ==
           FONT_ASYNC_OK);
    font_async_update u;
    assert(font_async_step(a, 0, &u) == FONT_ASYNC_OK);
    font_async_version active = u.version, last = {0};
    render_image_id expected = {RENDER_NO_SLOT, 0};
    /* LibFuzzer can grow inputs indefinitely. One operation per command,
     * capped at eight passes over the worker's fixed message capacity. */
    size_t end = size < 8u * WORK_MAILBOX_CAP ? size : 8u * WORK_MAILBOX_CAP;
    for (size_t i = 1; i < end; ++i) {
        uint8_t op = input[i];
        switch (op & 7u) {
        case 0:
        case 1:
        case 2: {
            render_cell c = {0};
            font_key key = keys[(op >> 3u) % (sizeof keys / sizeof *keys)];
            if (op & 128u) key.cluster = (font_bytes){NULL, FONT_KEY_MAX_BYTES + 1u};
            font_async_rc rc = font_async_lookup(a, active, key, &c);
            assert(rc == FONT_ASYNC_OK || rc == FONT_ASYNC_PRESSURE || rc == FONT_ASYNC_LIMIT);
            if (c.glyph_index) {
                expected = (render_image_id){c.atlas_slot, c.glyph_index};
                last = active;
            } else assert(c.atlas_slot == RENDER_NO_SLOT);
            break;
        }
        case 3:
            (void)work_mailbox_drain(&pool, event, a);
            break;
        case 4:
            if (font_async_step(a, op >> 6u, &u) == FONT_ASYNC_OK && u.request_serial && (op & 32u)) {
                font_async_activate(a, u.version);
                active = u.version;
            }
            break;
        case 5: {
            font_request req = {.px = op & 8u ? 30u : 15u};
            assert(font_async_request(a, i, &req) == FONT_ASYNC_OK);
            break;
        }
        case 6:
        case 7: {
            render_tile_view view;
            render_image_id id;
            bool exists = font_async_identity(a, last, expected.slot, &id);
            font_async_rc rc = font_async_tile(a, last, expected, &view);
            assert((rc == FONT_ASYNC_OK) == (exists && id.version == expected.version));
            if (rc == FONT_ASYNC_OK) assert(view.image.slot == id.slot && view.rect.height && view.rect.width);
            break;
        }
        }
    }
    (void)work_mailbox_drain(&pool, event, a);
    /* No system font I/O in this corpus. A held lease can only be local CPU
     * work, so a finite timeout makes lost physical retirement fail closed. */
    uint64_t deadline = os_now_ns() + UINT64_C(3000000000);
    while (font_async_close(a) == FONT_ASYNC_WAIT) {
        os_wait_event ev;
        size_t count = 0;
        assert(os_waitset_wait(&wait, deadline, &ev, 1, &count) == OS_OK && count == 1);
        (void)work_mailbox_drain(&pool, event, a);
    }
    assert(base_arena_mark(&arena) == 0);
    work_pool_shutdown(&pool);
    os_waitset_close(&wait);
    base_arena_free(&arena);
    return 0;
}
