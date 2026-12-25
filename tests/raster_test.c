#include "raster_fixture.h"
#include "raster_model.h"

static void compare_window(raster_fixture *x, const raster_scene *s)
{
    const render_binding *b = s->binding;
    xcb_get_image_cookie_t cookie = xcb_get_image(x->probe, XCB_IMAGE_FORMAT_Z_PIXMAP,
        x->target.u.x11.window, 0, 0, (uint16_t)b->client_width, (uint16_t)b->client_height, UINT32_MAX);
    xcb_get_image_reply_t *r = xcb_get_image_reply(x->probe, cookie, NULL);
    ASSERT(r && (uint64_t)r->length == (uint64_t)b->client_width * b->client_height);
    const uint32_t *pixels = (const uint32_t *)(r + 1);
    for (uint32_t y = 0; y < b->client_height; ++y)
        for (uint32_t col = 0; col < b->client_width; ++col)
            ASSERT(pixels[(size_t)y * b->client_width + col] == model_pixel(s, col, y));
    free(r);
}

static uint32_t random_value(uint32_t *seed)
{
    *seed = *seed * UINT32_C(1664525) + UINT32_C(1013904223);
    return *seed >> 8;
}

static void random_row(render_fixture *f, uint32_t y, uint32_t *seed)
{
    rf_wide(f, y, f->sheet.marker[1]);
    f->cells[y][0].fg = f->cells[y][1].fg = random_value(seed);
    f->cells[y][0].bg = f->cells[y][1].bg = random_value(seed);
    f->cells[y][0].attrs |= RENDER_ATTR_INVERSE;
    f->cells[y][1].attrs |= RENDER_ATTR_INVERSE;
    f->cells[y][2].bg = random_value(seed);
    f->cells[y][2].attrs = RENDER_ATTR_CURSOR;
}

static void pixels(raster_fixture *x)
{
    render_fixture *f = &x->f;
    uint8_t atlas[RF_SHEET + RF_SLOTS][RF_TILE] = {{0}};
    render_resident tiles[RF_SHEET + RF_SLOTS] = {{0}};
    for (size_t i = 0; i < RF_SHEET; ++i) {
        const render_tile_view *v = &f->sheet_tiles[i];
        tiles[i] = (render_resident){v->image.version, v->rect.width, v->rect.height, 0};
        for (uint32_t y = 0; y < v->rect.height; ++y)
            for (uint32_t col = 0; col < v->rect.width; ++col)
                atlas[i][(size_t)y * v->rect.width + col] = (uint8_t)(col * 61u + y * 23u);
    }
    const render_rect clips[] = {{0, 0, 6, 4}, {1, 1, 5, 4}, {0, 2, 4, 4}};
    uint32_t seed = 49, rgb[4] = {0};
    raster_scene s = {.binding = &f->binding, .view = {.cells = f->cells[0], .installed = tiles, .region_rgb = rgb},
        .atlas = atlas[0], .tile_stride = RF_TILE,
        .alpha = x->target.u.x11.argb ? UINT32_C(0xff000000) : 0};
    /* One pass through each patch type per seed, with periodic full packets. */
    for (uint32_t i = 0; i < 24; ++i) {
        bool full = i % 12 == 0;
        rf_offer(f, full ? RENDER_FULL : RENDER_PATCH);
        f->offer.background = i ? s.background : random_value(&seed);
        if (i) f->offer.scroll = s.scroll;
        if (full) {
            for (uint32_t y = 0; y <= RF_ROWS; ++y) random_row(f, y, &seed);
            if (i == 0) {
                for (uint32_t y = 0; y < RF_H; ++y)
                    memcpy(f->pages[0] + (y + 1u) * RF_PAGE_STRIDE + 1, atlas[RF_SHEET - 1] + y * 2u * RF_W,
                           2u * RF_W);
            }
        } else {
            /* Cursor/strip, margins, region replacement/move/removal, no
             * damage, clip movement, or an overscan-only row update. */
            switch (i % 12) {
            case 1: case 4: case 9: {
                uint32_t y = random_value(&seed) % RF_ROWS;
                f->offer.run_count = 1;
                f->runs[0] = (render_strip){y, 1};
                random_row(f, y, &seed);
                break;
            }
            case 2: f->offer.background = random_value(&seed); break;
            case 3: case 5:
                f->offer.region = RENDER_REPLACE;
                f->region.rect.x = random_value(&seed) % RF_COLS;
                f->region.rect.y = random_value(&seed) % RF_ROWS;
                for (size_t k = 0; k < sizeof f->rgb / sizeof f->rgb[0]; ++k)
                    f->rgb[k] = random_value(&seed);
                break;
            case 6: f->offer.region = RENDER_REMOVE; break;
            case 7: break;
            case 8: case 10:
                f->offer.scroll.clip = clips[random_value(&seed) % 3u];
                f->offer.scroll.origin_y_q8 = -(int64_t)(random_value(&seed) % (RF_H * RENDER_Q8_ONE));
                break;
            case 11:
                f->offer.overscan_dirty = true;
                random_row(f, RF_ROWS, &seed);
                break;
            default: ASSERT(false); break;
            }
        }
        if (i == 0) ASSERT(render_bind(f->r, &f->binding, &f->sheet, NULL) == RENDER_OK);
        if (f->offer.region == RENDER_REPLACE) {
            s.view.region = f->region.rect;
            for (size_t y = 0; y < 2; ++y) memcpy(rgb + y * 2, f->rgb + y * f->region.stride, 2 * sizeof *rgb);
        } else if (f->offer.region == RENDER_REMOVE) {
            s.view.region = (render_rect){0};
        }
        s.scroll = f->offer.scroll;
        s.background = f->offer.background;
        render_frame_id id;
        ASSERT(rf_submit(f, &id, NULL) == RENDER_OK);
        (void)raster_finish(f, RENDER_NOTICE_PRESENTED);
        compare_window(x, &s);
    }
}

int main(void)
{
    raster_fixture_server();
    raster_fixture x = {0};
    raster_fixture_window(&x);
    ASSERT(raster_fixture_open(&x) == RENDER_OK);
    pixels(&x);
    raster_fixture_release(&x);
    puts("raster_test: retained XShm pixels match full model redraws");
    return 0;
}
