#include "support/app_paint_fixture.h"

#include <stdio.h>
#include <stdlib.h>

enum { COLS = 72, ROWS = 6 }; /* four text rows, with room for all status fields */
static render_cell picture[ROWS + 1][COLS];
static render_offer last;
static render_rc refusal;
static size_t observed;
static font_key expected_key;
static size_t key_matches;

render_rc __real_render_submit(render *, const render_offer *, const render_source *,
                               render_frame_id *, render_need *);
render_rc __wrap_render_submit(render *r, const render_offer *o, const render_source *s,
                               render_frame_id *id, render_need *need)
{
    if (refusal != RENDER_OK) return refusal;
    render_rc rc = __real_render_submit(r, o, s, id, need);
    if (rc != RENDER_OK) return rc;
    last = *o;
    ++observed;
    for (size_t i = 0; i < o->run_count; ++i) {
        render_strip run;
        assert(s->get_run(s->ctx, i, &run) == RENDER_OK);
        for (uint32_t j = run.first_row; j < run.first_row + run.row_count; ++j) {
            render_cell_span row;
            assert(s->get_row(s->ctx, j, &row) == RENDER_OK && row.count == o->cols);
            memcpy(picture[j], row.cells, row.count * sizeof *row.cells);
        }
    }
    if (o->overscan_dirty) {
        render_cell_span row;
        assert(s->get_row(s->ctx, o->rows, &row) == RENDER_OK && row.count == o->cols);
        memcpy(picture[o->rows], row.cells, row.count * sizeof *row.cells);
    }
    return rc;
}

font_async_rc __real_font_async_lookup(font_async *, font_async_version, font_key, render_cell *);
font_async_rc __wrap_font_async_lookup(font_async *f, font_async_version v, font_key k, render_cell *c)
{
    if (k.cluster.len == expected_key.cluster.len && expected_key.cluster.data &&
        !memcmp(expected_key.cluster.data, k.cluster.data, k.cluster.len)) {
        assert(k.span == expected_key.span && k.presentation == expected_key.presentation);
        ++key_matches;
    }
    return __real_font_async_lookup(f, v, k, c);
}

static unsigned ascii(render_cell c)
{
    if (!c.glyph_index) return ' ';
    if (c.atlas_slot < RENDER_ASCII_COUNT) return c.atlas_slot + ' ';
    return '?';
}

static app_paint_hit point(ap_fixture *f, uint32_t col, uint32_t row, uint32_t fraction)
{
    int64_t x = ((int64_t)col * RENDER_Q8_ONE + fraction) * f->binding.cell_width;
    int64_t y = ((int64_t)row * RENDER_Q8_ONE) * f->binding.cell_height;
    return app_paint_hit_at(f->paint, x, y);
}

static void flat(const char *text, uint64_t caret)
{
    /* Independent full painter for ASCII clip mode with a one-digit gutter.
     * The fixture uses no tabs, wrap, partial scroll or selection here. */
    size_t off = 0;
    for (size_t row = 1; row < ROWS - 1; ++row) {
        size_t remain = strlen(text + off);
        const char *lf = strchr(text + off, '\n');
        size_t n = lf ? (size_t)(lf - (text + off)) : remain;
        for (size_t col = 5; col < COLS; ++col) {
            size_t x = col - 5;
            unsigned want = x < n ? (unsigned char)text[off + x] : ' ';
            assert(ascii(picture[row][col]) == want);
            bool cursor = x <= n && off + x == caret;
            assert((picture[row][col].attrs & RENDER_ATTR_CURSOR) ==
                   (cursor ? RENDER_ATTR_CURSOR : 0));
        }
        off += n + (lf != NULL);
    }
}

static void sequence(void)
{
    ap_fixture f;
    ap_open(&f, COLS, ROWS, 8, "one\ntwo\nthree\nfour\nfive\nsix");
    ap_submit(&f);
    flat("one\ntwo\nthree\nfour\nfive\nsix", 0);
    assert(last.mode == RENDER_FULL && point(&f, 0, 0, 0).tab == 1);
    assert(point(&f, 2, 1, 0).kind == APP_PAINT_GUTTER);

    ap_replace(&f, 0, 0, "X", 1);
    f.frame.intent.action = VIEWPORT_FOLLOW;
    f.frame.input_first = f.frame.input_last = 10;
    assert(app_paint_begin(f.paint, &f.frame) == LAYOUT_READY);
    assert(app_paint_step(f.paint, 1).layout == LAYOUT_MORE);
    assert(point(&f, 6, 1, 0).byte == 1);
    size_t old = observed;
    const render_rc failures[] = {RENDER_BUSY, RENDER_STALE, RENDER_CAPACITY};
    for (size_t i = 0; i < sizeof failures / sizeof *failures; ++i) {
        refusal = failures[i];
        app_paint_result r = ap_step(&f);
        assert(r.layout == LAYOUT_READY && r.render == refusal && !r.frame.frame);
        app_paint_hit hit = point(&f, 6, 1, 0);
        assert(hit.kind == APP_PAINT_TEXT && hit.key.text == 1 && hit.byte == 1);
        assert(observed == old);
    }
    refusal = RENDER_OK;
    ap_replace(&f, 1, 0, "Y", 2);
    f.frame.input_first = f.frame.input_last = 11;
    app_paint_result r = ap_submit(&f);
    assert(r.answer.top.byte == 0 && r.answer.selection.caret == 2);
    assert(last.stamp.input_first == 10 && last.stamp.input_last == 11 && last.mode == RENDER_FULL);
    flat("XYone\ntwo\nthree\nfour\nfive\nsix", 2);

    ap_replace(&f, 2, 0, "Z", 3);
    f.frame.input_first = f.frame.input_last = 12;
    ap_submit(&f);
    assert(last.mode == RENDER_PATCH && last.run_count == 1);
    render_counters counts;
    render_stats(f.render, &counts);
    assert(counts.rows == 1 && last.stamp.input_first == 12);
    flat("XYZone\ntwo\nthree\nfour\nfive\nsix", 3);

    ++f.frame.intent.serial;
    f.frame.intent.selection = (viewport_selection){.caret = 8, .mark = 8};
    f.frame.input_first = f.frame.input_last = 0;
    ap_submit(&f);
    render_stats(f.render, &counts);
    assert(counts.rows == 2 && last.mode == RENDER_PATCH && !last.stamp.input_first);
    flat("XYZone\ntwo\nthree\nfour\nfive\nsix", 8);

    tabs_view live;
    assert(tabs_open(f.tabs, 2, (const uint8_t *)"other", sizeof "other" - 1, false,
                     (tabs_view){0}, &live));
    f.frame.intent.key.buffer = 2;
    ap_submit(&f);
    assert(last.mode == RENDER_FULL && point(&f, 33, 0, 0).tab == 2);
    ++f.binding.geometry;
    --f.binding.cols;
    ap_bind(&f);
    f.frame.intent.key.geometry = f.binding.geometry;
    ap_submit(&f);
    assert(last.mode == RENDER_FULL);
    ap_close(&f);
}

static void chrome_scroll(void)
{
    ap_fixture f;
    ap_open(&f, COLS, ROWS, 8, "a©️b\nsecond\nthird\nfourth\nfifth\nsixth");
    f.frame.intent.origin.wrap = true;
    f.frame.intent.origin.top.subrow_q8 = f.binding.cell_height * RENDER_Q8_ONE / 2;
    f.frame.status = (app_paint_status){.modified = true, .notice = APP_PAINT_SAVE_FAILED};
    expected_key = (font_key){{(const uint8_t *)"©️", sizeof "©️" - 1}, 2, FONT_EMOJI};
    ap_submit(&f);
    assert(key_matches > 0);
    assert(last.scroll.first_source_row == 1 && last.scroll.source_rows == ROWS - 2);
    assert(last.scroll.origin_y_q8 == -(int64_t)f.frame.intent.origin.top.subrow_q8);
    assert(last.scroll.clip.y == f.binding.cell_height &&
           last.scroll.clip.height == (ROWS - 2) * f.binding.cell_height);
    app_paint_hit a = point(&f, 6, 1, 64), b = point(&f, 7, 1, 64);
    assert(a.kind == APP_PAINT_TEXT && a.byte == 1 && a.lo == 1 && a.hi == 6);
    assert(b.kind == APP_PAINT_TEXT && b.byte == 6 && b.lo == a.lo && b.hi == a.hi);
    assert(point(&f, 31, 1, 0).byte == 7);
    assert(point(&f, 1, ROWS - 1, 0).kind == APP_PAINT_NOWHERE);
    char status[COLS + 1] = {0};
    for (size_t i = 0; i < COLS; ++i) status[i] = (char)ascii(picture[ROWS - 1][i]);
    assert(strstr(status, "draft") && strstr(status, "*") && strstr(status, "unknown") &&
           strstr(status, "Save failed"));
    ap_close(&f);
    expected_key = (font_key){0};
}

int main(int argc, char **argv)
{
    if (argc == 1 || !strcmp(argv[1], "sequence")) sequence();
    if (argc == 1 || !strcmp(argv[1], "chrome-scroll")) chrome_scroll();
    puts("app_paint: frame, refusal, edit ancestry, row damage, font key, pointer, status and scroll");
}
