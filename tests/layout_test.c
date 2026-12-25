#include "layout/layout.h"
#include "utf8/utf8.h"
#include "piece_harness.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Flat oracle: walk from BOF, know every preceding LF, decode from the
 * actual text and take one real wrap at a time. No production tables. */
typedef struct oracle_row {
    uint64_t byte, end, next, line, col, endcol, indent, rank;
    bool soft, synthetic, newline;
} oracle_row;

static size_t flat_seam(const uint8_t *s, size_t n, size_t g)
{
    size_t i = g - 3;
    while (i < g) {
        utf8_step u = utf8_decode(s + i, n - i);
        if (u.valid && i + u.len > g)
            return i + u.len;
        ++i;
    }
    return s[g - 1] == '\r' && s[g] == '\n' ? g + 1 : g;
}

static size_t flat_find(const uint8_t *s, size_t n, size_t top, uint32_t width,
                        uint32_t tab, oracle_row *rows, size_t cap)
{
    size_t used = 0, line = 0, grid = VIEWPORT_GRID_BYTES, rank = 0;
    bool synthetic = false;
    while (used < cap) {
        size_t hard = line;
        while (hard < n && s[hard] != '\n')
            ++hard;
        size_t next = hard < n ? hard + 1 : n;
        bool fold = false;
        while (grid < next) {
            size_t g = grid;
            grid += VIEWPORT_GRID_BYTES;
            if (memchr(s + g - VIEWPORT_GRID_BYTES, '\n', VIEWPORT_GRID_BYTES))
                continue;
            size_t cut = flat_seam(s, n, g);
            if (cut < next) {
                next = cut;
                fold = true;
                break;
            }
        }
        bool newline = !fold && hard < n;
        size_t end = newline ? hard : next;
        if (newline && end > line && s[end - 1] == '\r')
            --end;
        size_t i = line, leading = line;
        uint64_t logical = 0, indent = 0;
        while (leading < end && (s[leading] == ' ' || s[leading] == '\t')) {
            if (s[leading] == ' ' && leading + 1 < end && s[leading + 1] >= 0x80) {
                utf8_cseg c = {0};
                size_t bytes;
                int cells;
                assert(utf8_cluster_step(&c, s + leading, end - leading, end - leading,
                                         1, &bytes, &cells) == UTF8_G_END);
                if (bytes != 1)
                    break;
            }
            indent += s[leading++] == ' ' ? 1 : tab - indent % tab;
        }
        if (indent > (width > 2 ? width / 2 : 0))
            indent = width > 2 ? width / 2 : 0;
        do {
            size_t begin = i, last = i;
            uint64_t startcol = logical, breakcol = logical;
            uint64_t inset = begin == line ? 0 : indent;
            while (i < end) {
                utf8_cseg c = {0};
                size_t bytes;
                int cells;
                assert(utf8_cluster_step(&c, s + i, end - i, end - i, 1, &bytes, &cells)
                       == UTF8_G_END);
                bool blank = bytes == 1 && (s[i] == ' ' || s[i] == '\t');
                uint64_t advance = s[i] == '\t' ? tab - logical % tab : (uint64_t)cells;
                bool full = width && inset + logical - startcol >= width;
                bool swallow = full && blank && i >= leading;
                if (width && !swallow && inset + logical - startcol + advance > width &&
                    (logical != startcol || full)) {
                    if (last > begin) {
                        i = last;
                        logical = breakcol;
                    }
                    break;
                }
                i += bytes;
                logical += advance;
                if (blank && i > leading) {
                    last = i;
                    breakcol = logical;
                }
            }
            uint64_t successor = i < end ? i : fold || newline ? next : UINT64_MAX;
            oracle_row r = {begin, i, successor, line, startcol, logical, inset, rank,
                            begin != line, synthetic, newline && i == end};
            if (top < successor || used)
                rows[used++] = r;
        } while (i < end && used < cap);
        if (!fold && !newline)
            break;
        line = next;
        synthetic = fold;
        rank += newline;
    }
    return used;
}

static void finish(layout *l, size_t grant, viewport_answer *answer, layout_view *view)
{
    layout_result result;
    do result = layout_step(l, grant, answer, view); while (result == LAYOUT_MORE);
    assert(result == LAYOUT_READY);
}

static layout_input input_for(piece_snapshot *snapshot, uint32_t wrap, uint64_t top)
{
    return (layout_input){
        .intent = {.key = {1, 1, 1}, .serial = 1, .action = VIEWPORT_RESTORE,
                   .origin = {.top.byte = top, .wrap = wrap != 0},
                   .selection.preferred_col = UINT64_MAX},
        .source = {.snapshot = snapshot, .rank_serial = 1},
        .geometry = {.cols = 8, .wrap_cols = wrap, .tab_cols = 4,
                     .cell_px = 1, .row_px = 1, .width_px = 8, .height_px = 3},
        .update = LAYOUT_BIND
    };
}

static void compare_flat(layout *l, piece_reserve *reserve, const uint8_t *bytes, size_t n,
                         uint32_t wrap, uint64_t top, size_t grant)
{
    piece_tree *tree;
    piece_snapshot *snapshot;
    assert(piece_open_copy(reserve, bytes, n, &tree) == PIECE_OK);
    assert(piece_snapshot_take(tree, &snapshot) == PIECE_OK);
    piece_close(tree);
    layout_input in = input_for(snapshot, wrap, top);
    oracle_row rows[3];
    size_t count = flat_find(bytes, n, top, wrap, 4, rows, 3);
    if (count < 3 && rows[0].byte) {
        /* EOF backfill, where needed, is tested separately with known rows. */
        in.geometry.height_px = (uint32_t)count;
    }
    viewport_answer answer = {0};
    layout_view view = {0};
    assert(layout_begin(l, &in) == LAYOUT_READY);
    assert(layout_step(l, 0, &answer, &view) == LAYOUT_MORE && !view.owner);
    finish(l, grant, &answer, &view);
    assert(answer.top.byte == rows[0].byte);
    for (uint32_t i = 0; i < count; ++i) {
        layout_row row;
        assert(layout_row_at(&view, i, &row));
        viewport_row_cert c = row.cert;
        oracle_row r = rows[i];
        assert(c.byte == r.byte && c.end == r.end && c.next == r.next && c.line_start == r.line);
        assert(c.col == r.col && c.indent == r.indent && c.ordinal == i);
        assert(c.continuation == r.soft && c.approximate == r.synthetic && c.newline == r.newline);
        assert(c.has_exact_line && c.exact_line == r.rank);
        if (wrap || r.endcol <= in.geometry.cols)
            assert(c.end_column == r.endcol);
        else
            assert(c.end_column == UINT64_MAX);
    }
    layout_row padding;
    assert(!layout_row_at(&view, (uint32_t)count, &padding));
    assert(layout_present(l, &view));
    piece_snapshot_release(snapshot);
}

static void motion_cases(layout *l, piece_reserve *reserve)
{
    const uint8_t bytes[] = "ab cd ef\r\n\tX\n\xc2\xa2Z\n";
    piece_tree *tree;
    piece_snapshot *snapshot;
    assert(piece_open_copy(reserve, bytes, sizeof bytes - 1, &tree) == PIECE_OK);
    assert(piece_snapshot_take(tree, &snapshot) == PIECE_OK);
    piece_close(tree);
    layout_input in = input_for(snapshot, 4, 0);
    viewport_answer answer;
    layout_view view;
    in.intent.action = VIEWPORT_SEEK_LINE;
    in.intent.target = 1;
    assert(layout_begin(l, &in) == LAYOUT_READY);
    finish(l, 1, &answer, &view);
    assert(answer.top.byte == 10);
    assert(layout_present(l, &view));

    in.intent.action = VIEWPORT_DOWN;
    in.intent.selection = (viewport_selection){2, 1, UINT64_MAX};
    in.intent.extend = true;
    ++in.intent.serial;
    assert(layout_begin(l, &in) == LAYOUT_READY);
    finish(l, 1, &answer, &view);
    assert(answer.selection.caret == 5 && answer.selection.mark == 1 &&
           answer.selection.preferred_col == 2);
    assert(layout_present(l, &view));

    in.intent.action = VIEWPORT_END;
    in.intent.selection.caret = 1;
    ++in.intent.serial;
    assert(layout_begin(l, &in) == LAYOUT_READY);
    finish(l, 1, &answer, &view);
    assert(answer.selection.caret == 3 && answer.top.visual_end);
    assert(layout_present(l, &view));

    in.intent.action = VIEWPORT_RIGHT;
    in.intent.selection.caret = 14; /* Inside the cent sign. */
    in.intent.selection.mark = 14;
    ++in.intent.serial;
    assert(layout_begin(l, &in) == LAYOUT_READY);
    finish(l, 1, &answer, &view);
    assert(answer.selection.caret == 16 && answer.selection.mark == 14);
    assert(layout_present(l, &view));
    piece_snapshot_release(snapshot);
}

static bool validate(void *ctx, const piece_backing *backing)
{
    return ctx == backing->ctx;
}

static void publication_cases(layout *l, piece_reserve *reserve, work_pool *reader)
{
    static const uint8_t bytes[] = "one\ntwo\nthree";
    ph_mapping map;
    piece_tree *tree;
    piece_snapshot *snapshot;
    assert(ph_map_open(&map, bytes, sizeof bytes - 1));
    assert(piece_open_mapped(reserve, &map.b, &tree) == PIECE_OK);
    assert(piece_snapshot_take(tree, &snapshot) == PIECE_OK);
    piece_close(tree);
    layout_input in = input_for(snapshot, 0, 0);
    in.source.validate = validate;
    in.source.ctx = &map;
    in.intent.key.buffer = 2;
    viewport_answer answer;
    layout_view view;
    assert(layout_begin(l, &in) == LAYOUT_READY);
    finish(l, 4, &answer, &view);
    layout_view wrong = view;
    ++wrong.frame.height_px;
    assert(!layout_present(l, &wrong));
    ph_poll_set(PH_POLL_FAULTED);
    assert(!layout_present(l, &view));
    ph_poll_set(PH_POLL_REAL);
    assert(layout_present(l, &view));
    piece_snapshot_release(snapshot);
    assert(atomic_load(&map.owners) == 2);

    assert(layout_begin(l, &in) == LAYOUT_READY);
    finish(l, 4, &answer, &wrong);
    layout_row row;
    assert(layout_row_at(&view, 0, &row) && row.cert.byte == 0);
    assert(layout_row_at(&wrong, 1, &row) && row.cert.byte == 4);
    layout_cancel(l);
    assert(!layout_row_at(&wrong, 0, &row) && layout_row_at(&view, 0, &row));
    while (layout_close(l) == LAYOUT_MORE)
        work_mailbox_drain(reader, NULL, NULL);
    assert(atomic_load(&map.owners) == 1);
    ph_map_unref(&map);
}

static void repair_cases(layout *l, piece_reserve *reserve)
{
    static const uint8_t bytes[] = "one\ntwo\nthree\nfour";
    piece_tree *tree;
    piece_snapshot *snapshot;
    assert(piece_open_copy(reserve, bytes, sizeof bytes - 1, &tree) == PIECE_OK);
    assert(piece_snapshot_take(tree, &snapshot) == PIECE_OK);
    layout_input in = input_for(snapshot, 0, 0);
    in.intent.key.buffer = 3;
    viewport_answer answer;
    layout_view view;
    assert(layout_begin(l, &in) == LAYOUT_READY);
    finish(l, 4, &answer, &view);
    assert(layout_present(l, &view));
    piece_snapshot_release(snapshot);

    for (uint64_t rev = 1; rev <= 3; ++rev) {
        assert(piece_replace(tree, 8, 1, (const uint8_t *)"T", 1) == PIECE_OK);
        assert(piece_snapshot_take(tree, &snapshot) == PIECE_OK);
        in.source.snapshot = snapshot;
        ++in.intent.serial;
        ++in.intent.key.text;
        in.update = LAYOUT_EDIT;
        in.change = (edit_change){8, 1, 1, rev};
        layout_view newer;
        layout_row prefix, touched, a, b;
        assert(layout_row_at(&view, 0, &prefix));
        assert(layout_row_at(&view, 1, &touched));
        assert(layout_begin(l, &in) == LAYOUT_READY);
        finish(l, 1, &answer, &newer);
        assert(layout_row_at(&newer, 0, &a) && layout_row_at(&newer, 1, &b));
        if (rev > 1)
            assert(a.cells == prefix.cells && a.hits == prefix.hits);
        assert(b.cells != touched.cells); /* Insertion at/replace from a closed proof edge. */
        assert(layout_present(l, &newer));
        view = newer;
        piece_snapshot_release(snapshot);
    }
    piece_close(tree);
}

typedef struct paint_fixture {
    unsigned styles, glyphs;
} paint_fixture;

static uint64_t test_style(void *ctx, uint64_t byte, uint64_t limit, render_cell *cell)
{
    paint_fixture *f = ctx;
    ++f->styles;
    assert(byte < limit);
    cell->fg = 0xff;
    return limit;
}

static void test_glyph(void *ctx, const uint8_t *bytes, size_t n, uint32_t width,
                       render_cell *cell)
{
    paint_fixture *f = ctx;
    ++f->glyphs;
    assert((bytes[0] == 'A' && n == 3 && width == 1) ||
           (bytes[0] == 0xe7 && n == 3 && width == 2));
    cell->glyph_index = 23;
    cell->atlas_slot = 24;
}

static void paint_cases(layout *l, piece_reserve *reserve)
{
    static const uint8_t bytes[] = "A\xcc\x81\t\xe7\x95\x8c" "a\xff\n";
    render_cell ascii[0x7f - 0x20] = {0};
    ascii['a' - 0x20] = (render_cell){.glyph_index = 3, .atlas_slot = 4};
    ascii['?' - 0x20] = (render_cell){.glyph_index = 5, .atlas_slot = 6};
    piece_tree *tree;
    piece_snapshot *snapshot;
    assert(piece_open_copy(reserve, bytes, sizeof bytes - 1, &tree) == PIECE_OK);
    assert(piece_snapshot_take(tree, &snapshot) == PIECE_OK);
    piece_close(tree);
    paint_fixture paint = {0};
    layout_input in = input_for(snapshot, 0, 0);
    in.intent.key.buffer = 4;
    in.geometry.height_px = 2;
    in.paint = (layout_paint){&paint, 1, ascii, test_style, test_glyph};
    viewport_answer answer;
    layout_view view;
    assert(layout_begin(l, &in) == LAYOUT_READY);
    finish(l, 1, &answer, &view);
    layout_row row;
    assert(layout_row_at(&view, 0, &row) && row.cert.end == 9);
    assert(row.cells[0].glyph_index == 23 && row.cells[0].fg == 0xff);
    assert(row.cells[4].attrs & RENDER_ATTR_WIDE_LEFT);
    assert(row.cells[5].attrs & RENDER_ATTR_WIDE_RIGHT);
    assert(row.cells[6].glyph_index == 3 && row.cells[7].glyph_index == 5);
    assert(row.hits[1].lo == 3 && row.hits[3].hi == 4 &&
           row.hits[1].width == 3 && row.hits[3].part == 2);
    assert(paint.glyphs == 2 && paint.styles == 1);

    uint64_t byte = UINT64_MAX;
    bool trailing = true;
    assert(!layout_hit_at(&view, in.intent.key, 0, 0, &byte, &trailing));
    assert(layout_present(l, &view));
    assert(layout_hit_at(&view, in.intent.key, 1 * 256, 0, &byte, &trailing));
    assert(byte == 3 && !trailing);
    assert(layout_hit_at(&view, in.intent.key, 3 * 256, 0, &byte, &trailing));
    assert(byte == 4 && !trailing);
    assert(layout_hit_at(&view, in.intent.key, 5 * 256, 0, &byte, &trailing));
    assert(byte == 7 && !trailing);
    viewport_key stale = in.intent.key;
    ++stale.text;
    assert(!layout_hit_at(&view, stale, 0, 0, &byte, &trailing) && byte == 7);
    piece_snapshot_release(snapshot);
}

int main(void)
{
    base_arena arena;
    work_pool reader;
    piece_reserve *reserve;
    layout *l;
    assert(base_arena_init(&arena, (size_t)VIEWPORT_DISPLAY_MAX * 192) == 0);
    assert(work_pool_init(&reader, 1, 0) == 0);
    assert(piece_reserve_create(&reserve) == PIECE_OK);
    assert(layout_open(&arena, (layout_limits){4, 8, UTF8_GRAPHEME_BUDGET}, &reader, &l)
           == LAYOUT_READY);
    const uint8_t short_text[] = "ab\r\ncd\n";
    compare_flat(l, reserve, short_text, sizeof short_text - 1, 0, 0, 1);
    const uint8_t wrap_text[] = "  abc de    f\tgh\n\xff" "A\xcc\x81\n";
    compare_flat(l, reserve, wrap_text, sizeof wrap_text - 1, 4, 7, 1);

    size_t g = VIEWPORT_GRID_BYTES, n = 2 * g + 6;
    uint8_t *text = malloc(n);
    assert(text);
    memset(text, 'x', n);
    text[0] = '\n'; /* Blocks the first grid. A valid scalar shifts the second by three. */
    memcpy(text + 2 * g - 1, "\xf0\x9f\x87\xa6", 4);
    compare_flat(l, reserve, text, n, 0, 2 * g, 9);
    compare_flat(l, reserve, text, n, 1, 2 * g + 4, 17);
    memset(text, 0x80, n); /* Invalid continuation runs never shift the grid. */
    compare_flat(l, reserve, text, n, 0, g, 13);
    text[g - 1] = '\r';
    text[g] = '\n';
    compare_flat(l, reserve, text, n, 0, g + 1, 17);
    compare_flat(l, reserve, text, g, 0, g, 17); /* EOF on a grid. */
    free(text);
    motion_cases(l, reserve);
    repair_cases(l, reserve);
    paint_cases(l, reserve);
    publication_cases(l, reserve, &reader);
    assert(layout_close(l) == LAYOUT_READY);
    piece_reserve_destroy(reserve);
    base_arena_free(&arena);
    work_pool_shutdown(&reader);
    puts("layout_test: flat oracle ok");
    return 0;
}
