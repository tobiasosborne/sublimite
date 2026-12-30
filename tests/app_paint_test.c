#include "support/app_paint_fixture.h"

#include <stdio.h>
#include <sys/mman.h>
#include <unistd.h>

enum { COLS = 72, ROWS = 6 }; /* four text rows, with room for all status fields */
static render_cell picture[ROWS + 1][COLS];
static render_offer last;
static render_rc refusal;
static size_t observed, submitted_text_rows;
static font_key expected_key;
static size_t key_matches;
static bool force_pressure, track_keys;
static uint32_t key_log[COLS * ROWS];
static size_t key_count;
static layout_input begun;

layout_result __real_layout_begin(layout *, const layout_input *);
layout_result __wrap_layout_begin(layout *l, const layout_input *in)
{
    begun = *in;
    return __real_layout_begin(l, in);
}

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
    submitted_text_rows = 0;
    for (size_t i = 0; i < o->run_count; ++i) {
        render_strip run;
        assert(s->get_run(s->ctx, i, &run) == RENDER_OK);
        for (uint32_t j = run.first_row; j < run.first_row + run.row_count; ++j) {
            if (j > 0 && j < o->rows - 1) ++submitted_text_rows;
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
    if (track_keys) {
        assert(key_count < sizeof key_log / sizeof *key_log);
        key_log[key_count++] = utf8_decode(k.cluster.data, k.cluster.len).cp;
    }
    if (force_pressure && k.cluster.len > 1) {
        c->atlas_slot = RENDER_ASCII_COUNT + k.span - 1;
        c->glyph_index = 1;
        return FONT_ASYNC_PRESSURE;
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
        assert(ascii(picture[row][2]) == (unsigned)('0' + row));
        for (size_t col = 5; col < COLS; ++col) {
            size_t x = col - 5;
            unsigned want = x < n ? (unsigned char)text[off + x] : ' ';
            bool cursor = x <= n && off + x == caret;
            render_cell expected = {.glyph_index = want != ' ',
                .atlas_slot = want == ' ' ? RENDER_NO_SLOT : want - ' ',
                .fg = cursor ? 0xfbfbffu : 0x1d1d20u, .bg = cursor ? 0x226bc0u : 0xfbfbffu,
                .attrs = cursor ? RENDER_ATTR_CURSOR : 0};
            assert(!memcmp(&expected, &picture[row][col], sizeof expected));
        }
        off += n + (lf != NULL);
    }
}

static void admit_capacity(void)
{
    ap_fixture f;
    ap_open(&f, COLS, ROWS, 2, "");
    size_t cells = COLS * (ROWS + 1);
    render_limits limits = {.cols = COLS, .rows = ROWS, .cells = cells, .runtime_slots = 2};
    font_async_caps caps = {.slots = 2, .live_cells = cells - 1};
    render_need need;
    app_paint *out = f.paint;
    base_arena_mark_t mark = base_arena_mark(&f.paint_arena);
    assert(app_paint_open(&f.paint_arena, f.layout, &limits, &caps, &out, &need) == RENDER_CAPACITY);
    assert(need.field == RENDER_FIELD_CELLS && need.required == cells && need.supported == cells - 1);
    assert(out == f.paint && base_arena_mark(&f.paint_arena) == mark);

    caps.live_cells = cells;
    --limits.runtime_slots;
    assert(app_paint_open(&f.paint_arena, f.layout, &limits, &caps, &out, &need) == RENDER_CAPACITY);
    assert(need.field == RENDER_FIELD_RUNTIME && need.required == 2 && need.supported == 1);
    render_binding wrong = f.binding;
    --wrong.runtime.count;
    assert(app_paint_bind(f.paint, f.render, f.font, &wrong, &need) == RENDER_INVALID);
    assert(need.field == RENDER_FIELD_RUNTIME && need.required == 2 && need.supported == 1);
    wrong = f.binding;
    ++wrong.cols;
    assert(app_paint_bind(f.paint, f.render, f.font, &wrong, &need) == RENDER_CAPACITY);
    assert(need.field == RENDER_FIELD_COLS && need.required == COLS + 1 && need.supported == COLS);
    ap_submit(&f);
    ap_close(&f);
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
    assert(last.mode == RENDER_PATCH && submitted_text_rows == 1);
    render_counters counts;
    render_stats(f.render, &counts);
    assert(counts.rows == submitted_text_rows + 1 && last.stamp.input_first == 12);
    flat("XYZone\ntwo\nthree\nfour\nfive\nsix", 3);

    ++f.frame.intent.serial;
    f.frame.intent.selection = (viewport_selection){.caret = 8, .mark = 8};
    f.frame.input_first = f.frame.input_last = 0;
    ap_submit(&f);
    render_stats(f.render, &counts);
    assert(submitted_text_rows == 2 && counts.rows == submitted_text_rows + 1 &&
           last.mode == RENDER_PATCH && !last.stamp.input_first);
    flat("XYZone\ntwo\nthree\nfour\nfive\nsix", 8);

    tabs_view live;
    assert(tabs_open(f.tabs, 2, (const uint8_t *)"other", sizeof "other" - 1, false,
                     (tabs_view){0}, &live));
    assert(point(&f, 33, 0, 0).kind == APP_PAINT_NOWHERE);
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

/* One move from the state the one before it left, painted or not. */
static void move(ap_fixture *f, viewport_action action, bool painted)
{
    viewport_answer got;
    ++f->frame.intent.serial;
    f->frame.intent.action = action;
    if (painted) {
        got = ap_submit(f).answer;
    } else {
        layout_result rc;
        assert(app_paint_begin(f->paint, &f->frame) == LAYOUT_READY);
        while ((rc = app_paint_layout(f->paint, UTF8_GRAPHEME_BUDGET, &got)) == LAYOUT_MORE) {}
        assert(rc == LAYOUT_READY);
    }
    f->frame.intent.origin.top = got.top;
    f->frame.intent.selection = got.selection;
}

/* An answer is good without its frame, and a picture that was never
 * submitted leaves the one on the screen as it is. */
static void unpainted_moves(void)
{
    static const char text[] = "one\ntwo\nthree\nfour\nfive\nsix\nseven\neight\nnine\nten";
    static const viewport_action moves[] = { VIEWPORT_RIGHT, VIEWPORT_DOWN, VIEWPORT_END, VIEWPORT_PAGE_DOWN,
        VIEWPORT_LEFT, VIEWPORT_DOWN, VIEWPORT_WORD_LEFT, VIEWPORT_UP, VIEWPORT_DOWN, VIEWPORT_DOWN };
    static render_cell shown[ROWS + 1][COLS];
    viewport_intent end[2];
    uint32_t frames[2];
    for (int painted = 0; painted < 2; ++painted) {
        ap_fixture f;
        ap_open(&f, COLS, ROWS, 8, text);
        uint32_t first = ap_submit(&f).frame.frame;
        for (size_t i = 0; i < sizeof moves / sizeof *moves; ++i) move(&f, moves[i], painted);
        if (!painted) assert(point(&f, 6, 1, 0).byte == 1);
        app_paint_result r = painted ? ap_submit(&f) : ap_step(&f);
        while (!r.frame.frame) r = ap_step(&f);
        frames[painted] = r.frame.frame - first;
        end[painted] = f.frame.intent;
        if (!painted) memcpy(shown, picture, sizeof picture);
        ap_close(&f);
    }
    assert(frames[0] == 1 && frames[1] == sizeof moves / sizeof *moves + 1);
    assert(!memcmp(&end[0].selection, &end[1].selection, sizeof end[0].selection));
    assert(end[0].origin.top.byte == end[1].origin.top.byte && end[0].origin.top.byte > 0);
    assert(!memcmp(shown, picture, sizeof picture));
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
    assert(strstr(status, "draft") && strstr(status, "*") && strstr(status, "Ln 1, Col 1") &&
           strstr(status, "Save failed"));
    ap_close(&f);
    expected_key = (font_key){0};
}

typedef struct seen { app_paint_hit at[ROWS][COLS][4]; } seen; /* by quarters of a cell */

static void see(ap_fixture *f, seen *s)
{
    for (uint32_t row = 0; row < ROWS; ++row)
        for (uint32_t col = 0; col < COLS; ++col)
            for (uint32_t q = 0; q < 4; ++q) s->at[row][col][q] = point(f, col, row, q * RENDER_Q8_ONE / 4);
}

static size_t unlike(const seen *a, const seen *b)
{
    size_t n = 0;
    for (uint32_t row = 1; row < ROWS; ++row)
        for (uint32_t col = 0; col < COLS; ++col)
            for (uint32_t q = 0; q < 4; ++q) {
                app_paint_hit x = a->at[row][col][q], y = b->at[row][col][q];
                n += x.kind != y.kind || x.byte != y.byte || x.lo != y.lo || x.hi != y.hi ||
                    x.trailing != y.trailing || x.key.text != y.key.text || x.top.byte != y.top.byte ||
                    x.top.hscroll_cols != y.top.hscroll_cols || x.top.subrow_q8 != y.top.subrow_q8;
            }
    return n;
}

/* A point means the picture that is on the screen: the frame before, until
 * the accepted one is shown (v2-dvw). */
static void seen_picture(void)
{
    for (int wrap = 0; wrap < 2; ++wrap) {
        ap_fixture f;
        ap_open(&f, COLS, ROWS, 8, "one\n\ttwo 界 two\n\nthree and four and five and six and seven\n"
                                   "é\nsix\nseven\neight\nnine\nten\neleven\ntwelve\nthirteen\n");
        f.frame.intent.origin.wrap = wrap != 0;
        static seen before, now;
        ap_submit(&f);
        see(&f, &before);
        for (unsigned i = 0; i < 9; ++i) {
            switch (i % 3) {
            case 0: ap_replace(&f, 1, 0, i ? "z" : "ab\n", 2); break;   /* a row, or all below it */
            case 1:
                ++f.frame.intent.serial;
                f.frame.intent.action = VIEWPORT_SEEK_BYTE;
                f.frame.intent.target = i < 3 ? 4 : 0;
                if (!wrap) f.frame.intent.origin.top.hscroll_cols = i % 5;
                break;
            case 2: ap_replace(&f, 6, 2, "", 6); break;
            default: assert(false);
            }
            assert(app_paint_begin(f.paint, &f.frame) == LAYOUT_READY);
            app_paint_result r = ap_step(&f);
            assert(r.layout == LAYOUT_READY && r.render == RENDER_OK);
            f.frame.intent.origin.top = r.answer.top;
            f.frame.intent.action = VIEWPORT_RESTORE;
            see(&f, &now);
            assert(unlike(&before, &now) == 0);
            /* nor does laying the next one out change what is seen */
            app_paint_frame next = f.frame;
            next.intent.serial += 100;
            next.intent.action = VIEWPORT_SEEK_BYTE;
            next.intent.target = 30;
            viewport_answer answer;
            layout_result laid;
            assert(app_paint_begin(f.paint, &next) == LAYOUT_READY);
            do laid = app_paint_layout(f.paint, UTF8_GRAPHEME_BUDGET, &answer); while (laid == LAYOUT_MORE);
            assert(laid == LAYOUT_READY);
            see(&f, &now);
            assert(unlike(&before, &now) == 0);
            app_paint_cancel(f.paint);
            ap_retire(&f);
            see(&f, &now);
            assert((i % 3 == 1 || unlike(&before, &now)) &&
                   now.at[1][6][0].key.text == f.frame.intent.key.text &&
                   now.at[1][6][0].top.byte == r.answer.top.byte);
            before = now;
        }
        ap_close(&f);
    }
}

static uint32_t any(uint32_t below)
{
    static uint32_t seed = 11;
    seed = seed * 1664525u + 1013904223u;
    return (seed >> 8) % below;
}

/* Some change of the text, the place in it, the window or the gutter. */
static void change_view(ap_fixture *f)
{
    static const char *const put[] = { "", "x", "ab\n", "\t", "\r\n", "\n\n", "wide \xe7\x95\x8c", "e\xcc\x81",
        "\xff", "a line that is too long for the window, whatever its width, in both modes\n" };
    viewport_intent *in = &f->frame.intent;
    uint64_t length = piece_length(piece_snapshot_view(f->snapshot));
    in->action = VIEWPORT_RESTORE;
    switch (any(6)) {
    case 0: case 1: {
        uint64_t off = any((uint32_t)length + 1), most = length - off < 9 ? length - off : 9;
        const char *s = put[any(sizeof put / sizeof *put)];
        uint64_t del = any((uint32_t)most + 1);
        in->origin.top.byte = viewport_rebase(in->origin.top.byte, off, del, strlen(s), false);
        ap_replace(f, off, del, s, off + strlen(s));
        if (any(2)) in->action = VIEWPORT_FOLLOW;
        return;
    }
    case 2:
        in->action = VIEWPORT_SCROLL_Q8;
        in->pixels_q8 = (int64_t)any(6 * f->binding.cell_height * RENDER_Q8_ONE) -
                        3 * (int64_t)f->binding.cell_height * RENDER_Q8_ONE;
        break;
    case 3:
        in->action = VIEWPORT_SEEK_BYTE;
        in->target = any((uint32_t)length + 1);
        in->origin.top.hscroll_cols = in->origin.wrap ? 0 : any(9);
        break;
    case 4:
        in->action = VIEWPORT_FOLLOW;
        in->selection.caret = any((uint32_t)length + 1);
        break;
    case 5: {
        render_binding *b = &f->binding;
        ++b->geometry;
        b->cols = 12 + any(COLS - 11);
        b->rows = 3 + any(ROWS - 2);
        b->client_width = b->cols * b->cell_width;
        b->client_height = b->rows * b->cell_height;
        b->target_stride = (size_t)b->client_width * sizeof(uint32_t);
        ap_bind(f);
        in->key.geometry = b->geometry;
        in->action = VIEWPORT_REFLOW;
        in->origin.wrap = any(2) != 0;
        f->frame.gutter_cols = any(4);
        break;
    }
    default: assert(false);
    }
    ++in->serial;
}

/* The same over any sequence of edits, scrolls, wraps and sizes, with other
 * frames laid out and dropped between the picture and the point. */
static void seen_any_picture(void)
{
    static seen before, now;
    for (int round = 0; round < 12; ++round) {
        ap_fixture f;
        ap_open(&f, COLS, ROWS, 8, "one\n\ttwo \xe7\x95\x8c two\n\nthree and four and five and six\n\xc3\xa9\n");
        f.frame.intent.origin.wrap = round % 2 != 0;
        ap_submit(&f);
        see(&f, &before);
        for (int i = 0; i < 60; ++i) {
            change_view(&f);
            assert(app_paint_begin(f.paint, &f.frame) == LAYOUT_READY);
            app_paint_result r = ap_step(&f);
            assert(r.layout == LAYOUT_READY && r.render == RENDER_OK);
            f.frame.intent.origin.top = r.answer.top;
            f.frame.intent.selection = r.answer.selection;
            see(&f, &now);
            assert(unlike(&before, &now) == 0);
            app_paint_frame next = f.frame;
            for (uint32_t more = any(3); more; --more) {
                next.intent.serial += 100;
                next.intent.action = VIEWPORT_SEEK_BYTE;
                next.intent.target = any(200);
                assert(app_paint_begin(f.paint, &next) == LAYOUT_READY);
                viewport_answer answer;
                (void)app_paint_layout(f.paint, 1 + any(UTF8_GRAPHEME_BUDGET), &answer);
                see(&f, &now);
                assert(unlike(&before, &now) == 0);
            }
            app_paint_cancel(f.paint);
            ap_retire(&f);
            see(&f, &now);
            assert(now.at[1][COLS / 8][0].key.text == f.frame.intent.key.text);
            before = now;
        }
        ap_close(&f);
    }
}

static bool status_has(const char *text)
{
    char status[COLS + 1] = {0};
    for (size_t i = 0; i < COLS; ++i) status[i] = (char)ascii(picture[ROWS - 1][i]);
    const char *found = strstr(status, text);
    return found && (!found[strlen(text)] || found[strlen(text)] == ' ');
}

/* The frame says whether its row holds all of the message: its length, a
 * cell of the name, three spaces and the mark (P: draw_status). */
static void status_whole(void)
{
    static const char message[] = "Unsaved. Ctrl+Enter discards", narrow[] = "Widen the window";
    for (uint32_t mark = 0; mark < 2; ++mark) {
        for (uint32_t cols = 1; cols <= COLS; ++cols) {
            ap_fixture f;
            ap_open(&f, cols, ROWS, 8, "one");
            f.frame.status = (app_paint_status){.modified = mark, .message = message, .narrow = narrow};
            app_paint_result r = ap_submit(&f);
            char row[COLS + 1] = {0};
            for (size_t i = 0; i < cols; ++i) row[i] = (char)ascii(picture[ROWS - 1][i]);
            assert(r.whole_message == (strstr(row, message) != NULL));
            assert(r.whole_message == (cols >= sizeof message - 1 + 4 + mark));
            /* What does not fit gives its place to the other one, cut where that does not fit either. */
            assert((strstr(row, narrow) != NULL) == (!r.whole_message && cols >= sizeof narrow - 1 + 4 + mark));
            assert(r.whole_message || !strstr(row, "Uns"));
            ap_close(&f);
        }
    }
}

static void status_navigation(void)
{
    ap_fixture f;
    ap_open(&f, COLS, ROWS, 8, "one\n\t界word\nthree");
    ap_submit(&f);
    assert(status_has("Ln 1, Col 1"));

    static const viewport_action moves[] = {
        VIEWPORT_DOWN, VIEWPORT_RIGHT, VIEWPORT_RIGHT, VIEWPORT_END, VIEWPORT_HOME, VIEWPORT_HOME
    };
    static const char *const positions[] = {
        "Ln 2, Col 1", "Ln 2, Col 5", "Ln 2, Col 7", "Ln 2, Col 11", "Ln 2, Col 5", "Ln 2, Col 1"
    };
    for (size_t i = 0; i < sizeof moves / sizeof *moves; ++i) {
        ++f.frame.intent.serial;
        f.frame.intent.action = moves[i];
        app_paint_result r = ap_submit(&f);
        if (!status_has(positions[i]))
            fprintf(stderr, "motion %zu, caret %llu: expected %s\n", i,
                    (unsigned long long)r.answer.selection.caret, positions[i]);
        assert(status_has(positions[i]));
        f.frame.intent.origin.top = r.answer.top;
        f.frame.intent.selection = r.answer.selection;
    }
    ap_close(&f);
}

static void status_fields(void)
{
    ap_fixture f;
    ap_open(&f, COLS, ROWS, 8, "one");
    static const char exact[] = "Ln 42, Col 7";
    static const char in_place[] = "Saved in place without crash safety";
    /* One name cell remains before the modified mark at the boundary.
     * A two-cell cluster there must be cut as a unit. */
    size_t cut = COLS - sizeof exact - sizeof in_place - 2;
    uint8_t title[COLS];
    memset(title, 'T', cut);
    memcpy(title + cut, "界", sizeof "界" - 1);
    assert(tabs_rename(f.tabs, 0, title, cut + sizeof "界" - 1));
    f.frame.status = (app_paint_status){.caret = 0, .line = 42, .column = 7,
        .modified = true, .notice = APP_PAINT_SAVED_IN_PLACE};
    ap_submit(&f);
    char row[COLS + 1] = {0};
    for (size_t i = 0; i < COLS; ++i) row[i] = (char)ascii(picture[ROWS - 1][i]);
    assert(row[cut - 1] == 'T' && row[cut] == ' ' && row[cut + 1] == '*');
    assert(!(picture[ROWS - 1][cut].attrs & RENDER_ATTR_WIDTH));
    assert(strstr(row, exact) && strstr(row, in_place));

    f.frame.status.notice = APP_PAINT_DISK_CHANGED;
    ap_submit(&f);
    for (size_t i = 0; i < COLS; ++i) row[i] = (char)ascii(picture[ROWS - 1][i]);
    assert(strstr(row, exact) && strstr(row, "File changed on disk"));
    assert(last.mode == RENDER_PATCH && last.run_count == 1 && !last.overscan_dirty);
    ap_close(&f);
}

static void wrap_and_relabel(void)
{
    ap_fixture f;
    ap_open(&f, 18, ROWS, 8, "abcdefghijklmnopqrstuvwxyz\nline two\nthree\nfour\nfive\nsix");
    f.frame.intent.origin.wrap = true;
    ap_submit(&f);
    app_paint_hit wrapped = point(&f, 5, 2, 0);
    assert(wrapped.kind == APP_PAINT_TEXT && wrapped.byte == 13 && wrapped.hi == 14);
    f.frame.intent.action = VIEWPORT_SCROLL_Q8;
    f.frame.intent.pixels_q8 = (int64_t)f.binding.cell_height * RENDER_Q8_ONE;
    ++f.frame.intent.serial;
    app_paint_result scrolled = ap_submit(&f);
    assert(scrolled.answer.top.byte == 13 && scrolled.answer.selection.caret == 0);

    ++f.frame.source.rank_serial;
    app_paint_result relabel = ap_submit(&f);
    assert(begun.update == LAYOUT_RELABEL && begun.intent.action == VIEWPORT_RESTORE);
    assert(relabel.answer.top.byte == scrolled.answer.top.byte &&
           relabel.answer.selection.caret == scrolled.answer.selection.caret);
    assert(point(&f, 5, 1, 0).byte == 13);
    f.frame.intent.origin.top = relabel.answer.top;
    ap_replace(&f, 26, 0, "\n", 27);
    f.frame.intent.action = VIEWPORT_FOLLOW;
    f.frame.input_first = f.frame.input_last = 1;
    app_paint_result typed = ap_submit(&f);
    assert(typed.answer.top.byte == 13 && typed.answer.selection.caret == 27);
    assert(point(&f, 5, 2, 0).byte == 27 && (picture[2][5].attrs & RENDER_ATTR_CURSOR));
    ap_close(&f);
}

/* The painter hands over final colours: a flag the presenter also honours
 * would turn an undecodable byte's marker back, and hide the caret on it. */
static void markers_stand_out(void)
{
    ap_fixture f;
    ap_open(&f, COLS, ROWS, 2, "\xff\xff");
    (void)ap_submit(&f);
    render_cell caret = picture[1][5], other = picture[1][6];
    assert(caret.bg == 0x226bc0u && caret.fg == 0xfbfbffu && !(caret.attrs & RENDER_ATTR_INVERSE));
    assert(other.bg == 0x1d1d20u && other.fg == 0xfbfbffu && !(other.attrs & RENDER_ATTR_INVERSE));
    ap_close(&f);
}

static void pressure_and_chrome_keys(void)
{
    ap_fixture f;
    ap_open(&f, COLS, ROWS, 12, "© 〰 ®︎ ❤ ‼️ 🇦🇺 👩‍💻\nnext");
    uint8_t title[TABS_COLS_MAX + 3];
    memset(title, 'A', sizeof title);
    title[0] = 0xff; /* replacement precedes the visible ASCII and ellipsis */
    assert(tabs_rename(f.tabs, 0, title, sizeof title));
    assert(tabs_set_modified(f.tabs, 0, true));
    force_pressure = track_keys = true;
    expected_key = (font_key){{(const uint8_t *)"〰", sizeof "〰" - 1}, 2, FONT_TEXT};
    size_t matches = key_matches;
    app_paint_result r = ap_submit(&f);
    assert(r.retry_pressure && key_matches > matches);
    assert(key_count > 5 && key_log[0] == 0xfffd && key_log[1] == 'A');
    size_t end = 2;
    while (key_log[end] == 'A') ++end;
    assert(key_log[end++] == 0x2026 && key_log[end++] == 0x2022 && key_log[end] == 0x00a9);

    uint32_t first[COLS * ROWS];
    size_t n = key_count;
    memcpy(first, key_log, n * sizeof *first);
    key_count = 0;
    r = ap_submit(&f);
    assert(!r.retry_pressure && key_count == n && !memcmp(first, key_log, n * sizeof *first));
    expected_key = (font_key){0};
    key_count = 0;
    force_pressure = track_keys = false;
    ap_close(&f);
}

static void font_mail(const work_msg *m, void *ctx)
{
    assert(font_async_event(ctx, m));
}

static void settled_damage(void)
{
    ap_fixture f;
    ap_open(&f, COLS, ROWS, 8, "é\nplain\né\nplain\né\n");
    f.frame.intent.origin.top.subrow_q8 = f.binding.cell_height * RENDER_Q8_ONE / 2;
    ap_submit(&f);
    assert(ascii(picture[1][5]) == ' ');
    assert(app_paint_begin(f.paint, &f.frame) == LAYOUT_READY);
    refusal = RENDER_BUSY;
    assert(ap_step(&f).render == RENDER_BUSY);
    refusal = RENDER_OK;
    size_t before = observed;
    font_async_version v = {1, 1};
    uint64_t paint = font_async_paint_serial(f.font, v);
    uint64_t deadline = os_now_ns() + UINT64_C(10000000000);
    assert(os_waitset_add(&f.wait, os_wake_fd(work_pool_wake(&f.font_workers)), OS_WAIT_IN, 2) == OS_OK);
    for (;;) {
        work_mailbox_drain(&f.font_workers, font_mail, f.font);
        font_async_update update = {0};
        font_async_rc rc = font_async_step(f.font, 8, &update);
        assert(rc == FONT_ASYNC_MORE || rc == FONT_ASYNC_WAIT || rc == FONT_ASYNC_OK);
        if (font_async_paint_serial(f.font, v) != paint) break;
        if (rc == FONT_ASYNC_WAIT) ap_wait(&f, deadline);
    }
    app_paint_result stale = ap_step(&f);
    assert(stale.layout == LAYOUT_READY && stale.render == RENDER_STALE && !stale.frame.frame);
    assert(observed == before && ascii(picture[1][5]) == ' ');
    app_paint_result repaired = ap_step(&f);
    assert(repaired.layout == LAYOUT_READY && repaired.render == RENDER_OK && repaired.frame.frame);
    ap_retire(&f);
    render_counters counts;
    render_stats(f.render, &counts);
    assert(last.mode == RENDER_PATCH && last.run_count == 2 && last.overscan_dirty);
    assert(counts.rows == 3 && counts.tiles == 1 && picture[1][5].atlas_slot >= AP_SHEET);
    assert(picture[1][5].glyph_index == picture[3][5].glyph_index &&
           picture[1][5].glyph_index == picture[ROWS][5].glyph_index);
    assert(point(&f, 5, 1, 0).hi == sizeof "é" - 1);

    ++f.binding.geometry;
    ap_bind(&f);
    f.frame.intent.key.geometry = f.binding.geometry;
    ap_submit(&f);
    render_stats(f.render, &counts);
    assert(last.mode == RENDER_FULL && counts.tiles == 1); /* staged atlas also needs the resident tile */
    ap_close(&f);
}

static void over_capacity(void)
{
    /* Two runtime slots for the three distinct, single-cell text keys. */
    ap_fixture f;
    ap_open(&f, COLS, ROWS, 2, "éàç");
    assert(ap_submit(&f).retry_pressure);
    assert(!ap_submit(&f).retry_pressure);
    assert(os_waitset_add(&f.wait, os_wake_fd(work_pool_wake(&f.font_workers)), OS_WAIT_IN, 2) == OS_OK);
    uint64_t deadline = os_now_ns() + UINT64_C(10000000000);
    font_async_version v = {1, 1};
    render_image_id a, b;
    while (!font_async_identity(f.font, v, AP_SHEET, &a) ||
           !font_async_identity(f.font, v, AP_SHEET + 1, &b)) {
        work_mailbox_drain(&f.font_workers, font_mail, f.font);
        font_async_update update = {0};
        font_async_rc rc = font_async_step(f.font, 8, &update);
        assert(rc == FONT_ASYNC_MORE || rc == FONT_ASYNC_WAIT || rc == FONT_ASYNC_OK);
        if (rc == FONT_ASYNC_WAIT) ap_wait(&f, deadline);
    }
    uint64_t ink = font_async_paint_serial(f.font, v);
    assert(ap_submit(&f).retry_pressure);
    assert(!ap_submit(&f).retry_pressure);
    assert(font_async_paint_serial(f.font, v) == ink);
    assert(picture[1][5].atlas_slot == a.slot && picture[1][5].glyph_index == a.version);
    assert(picture[1][6].atlas_slot == b.slot && picture[1][6].glyph_index == b.version);
    assert(picture[1][7].atlas_slot == RENDER_ASCII_COUNT && picture[1][7].glyph_index == 1);
    work_mailbox_drain(&f.font_workers, font_mail, f.font);
    font_async_update update = {0};
    assert(font_async_step(f.font, 8, &update) == FONT_ASYNC_OK);
    assert(update.paint_serial == ink);
    ap_close(&f);
}

static void font_activation(void)
{
    ap_fixture f;
    ap_open(&f, COLS, ROWS, 8, "one");
    ap_submit(&f);
    font_async_version first = {1, 1};
    assert(font_async_request(f.font, 2, &(font_request){.px = 15}) == FONT_ASYNC_OK);
    uint64_t deadline = os_now_ns() + UINT64_C(10000000000);
    assert(os_waitset_add(&f.wait, os_wake_fd(work_pool_wake(&f.font_workers)), OS_WAIT_IN, 2) == OS_OK);
    font_async_update update = {0};
    while (update.request_serial != 2 || update.version.generation == first.generation) {
        work_mailbox_drain(&f.font_workers, font_mail, f.font);
        font_async_rc rc = font_async_step(f.font, 8, &update);
        assert(rc == FONT_ASYNC_MORE || rc == FONT_ASYNC_WAIT || rc == FONT_ASYNC_OK);
        if (rc == FONT_ASYNC_WAIT) ap_wait(&f, deadline);
    }
    assert(update.request_serial == 2 && update.version.generation > first.generation);
    f.binding.font.generation = update.version.generation;
    ap_bind(&f);
    assert(app_paint_begin(f.paint, &f.frame) == LAYOUT_READY);
    refusal = RENDER_BUSY;
    assert(ap_step(&f).render == RENDER_BUSY);
    assert(font_async_sheet(f.font, first));
    refusal = RENDER_OK;
    app_paint_result r = ap_step(&f);
    assert(r.layout == LAYOUT_READY && r.render == RENDER_OK && r.frame.frame);
    assert(last.stamp.font.generation == update.version.generation && !font_async_sheet(f.font, first));
    ap_retire(&f);
    ap_close(&f);
}

static bool mapped_ok(void *ctx, const piece_backing *b)
{
    return ctx == b->ctx;
}

static void keep_map(void *ctx) { (void)ctx; }

static void replace_with_map(ap_fixture *f, os_map *map, const char *text)
{
    size_t len = strlen(text);
    os_file file = {.fd = memfd_create("app-paint-rank", MFD_CLOEXEC)};
    assert(file.fd >= 0);
    assert(write(file.fd, text, len) == (ssize_t)len);
    assert(os_map_file(map, &file, 0, len) == OS_OK);
    os_file_close(&file);
    os_fault_id fault;
    assert(os_fault_register(map, &fault) == OS_OK);
    piece_snapshot_release(f->snapshot);
    piece_close(f->tree);
    piece_backing b = {.bytes = map->addr, .len = len, .fault = fault, .ctx = map,
        .acquire = keep_map, .release = keep_map};
    assert(piece_open_mapped(f->reserve, &b, &f->tree) == PIECE_OK);
    assert(piece_snapshot_take(f->tree, &f->snapshot) == PIECE_OK);
    f->frame.source = (layout_source){f->snapshot, mapped_ok, map, 1};
}

static void unexpected_mail(const work_msg *m, void *ctx)
{
    (void)m;
    (void)ctx;
    assert(false);
}

static void adopt_rank(ap_fixture *f)
{
    const piece_backing *b = piece_view_backing(piece_snapshot_view(f->snapshot));
    uint32_t count;
    assert(piece_lines_count(b, 0, &count, 1));
    assert(piece_lines_adopt(f->tree, b->fault, 0, &count, 1));
    bool more;
    assert(piece_lines_resolve(f->tree, PIECE_MAX_HEIGHT + 1, &more) == PIECE_OK && !more);
    piece_snapshot_release(f->snapshot);
    assert(piece_snapshot_take(f->tree, &f->snapshot) == PIECE_OK);
    f->frame.source.snapshot = f->snapshot;
    ++f->frame.source.rank_serial;
}

static void wait_reader(os_waitset *wait)
{
    uint64_t deadline = os_now_ns() + UINT64_C(10000000000); /* shared fixture watchdog */
    os_wait_event ev;
    size_t count = 0;
    assert(os_waitset_wait(wait, deadline, &ev, 1, &count) == OS_OK && count == 1);
}

static app_paint_result mapped_frame(ap_fixture *f, os_waitset *wait)
{
    for (;;) {
        work_mailbox_drain(&f->reader, unexpected_mail, NULL);
        app_paint_result r = ap_step(f);
        if (r.layout == LAYOUT_WAIT) {
            wait_reader(wait);
            continue;
        }
        assert(r.layout == LAYOUT_READY && r.render == RENDER_OK && r.frame.frame);
        ap_retire(f);
        return r;
    }
}

static void supersede_rank(bool movement)
{
    ap_fixture f;
    ap_open(&f, COLS, ROWS, 8, "");
    os_map map;
    replace_with_map(&f, &map, "a\nb\nc\nd\ne\nf");
    os_waitset wait = OS_WAITSET_INIT;
    assert(os_waitset_init(&wait) == OS_OK);
    assert(os_waitset_add(&wait, os_wake_fd(work_pool_wake(&f.reader)), OS_WAIT_IN, 1) == OS_OK);
    assert(app_paint_begin(f.paint, &f.frame) == LAYOUT_READY);
    mapped_frame(&f, &wait);

    f.frame.input_first = f.frame.input_last = 1;
    if (movement) {
        ++f.frame.intent.serial;
        f.frame.intent.action = VIEWPORT_SEEK_LINE;
        f.frame.intent.target = 4;
        work_mailbox_drain(&f.reader, unexpected_mail, NULL);
        assert(app_paint_begin(f.paint, &f.frame) == LAYOUT_READY);
        assert(ap_step(&f).layout == LAYOUT_WAIT);
        wait_reader(&wait);
        work_mailbox_drain(&f.reader, unexpected_mail, NULL);
        assert(ap_step(&f).layout == LAYOUT_WAIT);
        adopt_rank(&f);
        ++f.frame.intent.serial;
        f.frame.intent.action = VIEWPORT_DOWN;
        f.frame.input_first = f.frame.input_last = 2;
    } else {
        adopt_rank(&f);
        assert(app_paint_begin(f.paint, &f.frame) == LAYOUT_READY);
        layout_result pending = app_paint_step(f.paint, 1).layout;
        assert(pending == LAYOUT_MORE || pending == LAYOUT_WAIT);
        f.frame.status.notice = APP_PAINT_SAVE_FAILED;
    }

    assert(app_paint_begin(f.paint, &f.frame) == LAYOUT_READY);
    app_paint_result r = mapped_frame(&f, &wait);
    assert(r.answer.intent_serial == f.frame.intent.serial);
    assert(last.stamp.input_first == 1 && last.stamp.input_last == (movement ? 2u : 1u));
    if (movement) assert(r.answer.selection.caret == 2);
    else assert(status_has("Save failed"));

    os_fault_id fault = piece_view_backing(piece_snapshot_view(f.snapshot))->fault;
    os_waitset_close(&wait);
    ap_close(&f);
    os_fault_retire(fault);
    os_unmap(&map);
}

static void shared_reader(void)
{
    work_pool reader;
    assert(work_pool_init(&reader, 1, 0) == 0);
    ap_fixture first, second;
    ap_open_on(&first, COLS, ROWS, 8, "", &reader);
    ap_open_on(&second, COLS, ROWS, 8, "", &reader);
    os_map maps[2];
    const char *text = "a\nb\nc\nd\ne\nf";
    replace_with_map(&first, &maps[0], text);
    replace_with_map(&second, &maps[1], text);
    app_paint *painters[] = {first.paint, second.paint};
    app_paint_result results[2];
    first.frame.intent.action = second.frame.intent.action = VIEWPORT_SEEK_LINE;
    first.frame.intent.target = second.frame.intent.target = 1;
    assert(app_paint_begin(first.paint, &first.frame) == LAYOUT_READY);
    assert(app_paint_begin(second.paint, &second.frame) == LAYOUT_READY);
    while (app_paint_step_all(painters, 2, UTF8_GRAPHEME_BUDGET, results)) {}
    assert(results[0].layout == LAYOUT_WAIT && results[1].layout == LAYOUT_WAIT);
    assert(point(&first, 5, 1, 0).kind == APP_PAINT_NOWHERE);
    ap_fixture *fixtures[] = {&first, &second};
    for (size_t i = 0; i < 2; ++i) {
        ap_fixture *f = fixtures[i];
        adopt_rank(f);
        assert(app_paint_begin(f->paint, &f->frame) == LAYOUT_READY);
        assert(begun.update == LAYOUT_RELABEL && begun.intent.action == VIEWPORT_SEEK_LINE);
    }

    assert(os_waitset_add(&first.wait, os_wake_fd(work_pool_wake(&reader)), OS_WAIT_IN, 2) == OS_OK);
    uint64_t deadline = os_now_ns() + UINT64_C(10000000000);
    bool accepted[2] = {false};
    while (!accepted[0] || !accepted[1]) {
        work_mailbox_drain(&reader, unexpected_mail, NULL);
        bool more = app_paint_step_all(painters, 2, UTF8_GRAPHEME_BUDGET, results);
        for (size_t i = 0; i < 2; ++i) {
            if (accepted[i]) continue;
            if (results[i].frame.frame) {
                assert(results[i].layout == LAYOUT_READY && results[i].answer.top.byte == 2);
                accepted[i] = true;
            } else assert(results[i].layout == LAYOUT_WAIT || results[i].layout == LAYOUT_MORE);
        }
        if (!more && (!accepted[0] || !accepted[1])) ap_wait(&first, deadline);
    }
    assert(point(&first, 5, 1, 0).byte == 2 && point(&second, 5, 1, 0).byte == 2);
    const piece_backing *b1 = piece_view_backing(piece_snapshot_view(first.snapshot));
    const piece_backing *b2 = piece_view_backing(piece_snapshot_view(second.snapshot));
    os_fault_id ids[] = {b1->fault, b2->fault};
    ap_retire(&first);
    ap_retire(&second);
    ap_close_on(&first, false);
    ap_close_on(&second, false);
    work_pool_shutdown(&reader);
    for (size_t i = 0; i < 2; ++i) {
        os_fault_retire(ids[i]);
        os_unmap(&maps[i]);
    }
}

int main(int argc, char **argv)
{
    if (argc == 1 || !strcmp(argv[1], "capacity")) admit_capacity();
    if (argc == 1 || !strcmp(argv[1], "sequence")) sequence();
    if (argc == 1 || !strcmp(argv[1], "unpainted-moves")) unpainted_moves();
    if (argc == 1 || !strcmp(argv[1], "chrome-scroll")) chrome_scroll();
    if (argc == 1 || !strcmp(argv[1], "seen-picture")) seen_picture();
    if (argc == 1 || !strcmp(argv[1], "seen-any-picture")) seen_any_picture();
    if (argc == 1 || !strcmp(argv[1], "status-fields")) status_fields();
    if (argc == 1 || !strcmp(argv[1], "wrap-relabel")) wrap_and_relabel();
    if (argc == 1 || !strcmp(argv[1], "markers")) markers_stand_out();
    if (argc == 1 || !strcmp(argv[1], "pressure")) pressure_and_chrome_keys();
    if (argc == 1 || !strcmp(argv[1], "settlement")) settled_damage();
    if (argc == 1 || !strcmp(argv[1], "over-capacity")) over_capacity();
    if (argc == 1 || !strcmp(argv[1], "activation")) font_activation();
    if (argc == 1 || !strcmp(argv[1], "status-whole")) status_whole();
    if (argc == 1 || !strcmp(argv[1], "status-navigation")) status_navigation();
    if (argc == 1 || !strcmp(argv[1], "supersede-seek")) supersede_rank(true);
    if (argc == 1 || !strcmp(argv[1], "supersede-notice")) supersede_rank(false);
    if (argc == 1 || !strcmp(argv[1], "shared-reader")) shared_reader();
    puts("app_paint: frame, refusal, edit ancestry, row damage, font keys and settlement, reader, pointer, status and scroll");
}
