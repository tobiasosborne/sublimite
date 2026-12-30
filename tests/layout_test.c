#include "layout/layout_test.h"
#include "utf8/utf8.h"
#include "piece_harness.h"

#include <assert.h>
#include <poll.h>
#include <stdio.h>
#include <sched.h>
#include <semaphore.h>
#include <stdlib.h>
#include <string.h>

/* Flat oracle: walk from BOF, know every preceding LF, decode from the
 * actual text and take one real wrap at a time. No production tables. */
typedef struct oracle_row {
    uint64_t byte, end, next, line, col, endcol, lastcol, indent, rank;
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
            uint64_t startcol = logical, breakcol = logical, lastcol = logical;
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
                lastcol = logical;
                logical += advance;
                if (blank && i > leading) {
                    last = i;
                    breakcol = logical;
                }
            }
            uint64_t successor = i < end ? i : fold || newline ? next : UINT64_MAX;
            oracle_row r = {begin, i, successor, line, startcol, logical, lastcol, inset, rank,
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
    do {
        result = layout_step(l, grant, answer, view);
        if (result == LAYOUT_WAIT)
            sched_yield();
    } while (result == LAYOUT_MORE || result == LAYOUT_WAIT);
    assert(result == LAYOUT_READY);
}

/* A 10 px row with one pixel clipped from the third row by default. */
enum { TEST_ROW_PX = 10, TEST_ROW_Q8 = TEST_ROW_PX * RENDER_Q8_ONE };

static layout_input input_for(piece_snapshot *snapshot, uint32_t wrap, uint64_t top)
{
    return (layout_input){
        .intent = {.key = {1, 1, 1}, .serial = 1, .action = VIEWPORT_RESTORE,
                   .origin = {.top.byte = top, .wrap = wrap != 0},
                   .selection.preferred_col = UINT64_MAX},
        .source = {.snapshot = snapshot, .rank_serial = 1},
        .geometry = {.cols = 8, .wrap_cols = wrap, .tab_cols = 4,
                     .cell_px = 1, .row_px = TEST_ROW_PX, .width_px = 8, .height_px = 3 * TEST_ROW_PX - 1},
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
        in.geometry.height_px = (uint32_t)count * TEST_ROW_PX - 1;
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
        if (wrap || r.byte == r.end || r.lastcol < in.geometry.cols)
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

static void unexpected_mail(const work_msg *message, void *ctx)
{
    (void)message;
    (void)ctx;
    assert(false);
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
    layout_row row;
    wrong = view;
    ++wrong.serial;
    layout_result result;
    while ((result = layout_step(l, 1, &answer, &wrong)) == LAYOUT_MORE || result == LAYOUT_WAIT) {
        assert(layout_row_at(&view, 0, &row) && row.cert.byte == 0);
        assert(!layout_row_at(&wrong, 0, &row));
    }
    assert(result == LAYOUT_READY);
    assert(layout_row_at(&view, 0, &row) && row.cert.byte == 0);
    assert(layout_row_at(&wrong, 1, &row) && row.cert.byte == 4);
    layout_cancel(l);
    assert(!layout_row_at(&wrong, 0, &row) && layout_row_at(&view, 0, &row));
    while (layout_close(l) == LAYOUT_WAIT)
        work_mailbox_drain(reader, unexpected_mail, NULL);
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
        in.intent.selection.caret = in.intent.selection.mark = 8 + rev;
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
    in.geometry.height_px = 2 * TEST_ROW_PX;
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

static void sparse_fixture(ph_mapping *map, size_t n)
{
    memset(map, 0, sizeof *map);
    int fd = memfd_create("layout_sparse", MFD_CLOEXEC);
    assert(fd >= 0);
    assert(ftruncate(fd, (off_t)n) == 0);
    assert(pwrite(fd, "TAIL", 4, (off_t)n - 4) == 4);
    map->f.fd = fd;
    assert(os_map_file(&map->map, &map->f, 0, n) == OS_OK);
    assert(os_fault_register(&map->map, &map->id) == OS_OK);
    atomic_init(&map->owners, 1);
    atomic_init(&map->acquires, 0);
    atomic_init(&map->releases, 0);
    map->b = (piece_backing){map->map.addr, n, map->id, map, ph_map_acquire, ph_map_release};
}

static void bounded_follow(layout *l, piece_reserve *reserve)
{
    /* S4's sparse 10 GiB one-line gate, no deep prefix initialization. */
    const uint64_t n = UINT64_C(10) << 30;
    ph_mapping map;
    sparse_fixture(&map, (size_t)n);
    piece_tree *tree;
    piece_snapshot *snapshot;
    assert(piece_open_mapped(reserve, &map.b, &tree) == PIECE_OK);
    assert(piece_snapshot_take(tree, &snapshot) == PIECE_OK);
    piece_close(tree);
    for (uint32_t wrap = 0; wrap <= 1; ++wrap) {
        layout_input in = input_for(snapshot, wrap, 0);
        in.intent.key.buffer = 5;
        in.geometry.height_px = 3 * TEST_ROW_PX;
        in.intent.action = wrap ? VIEWPORT_SELECT_ALL : VIEWPORT_DOC_END;
        in.source = (layout_source){snapshot, validate, &map, 1};
        viewport_answer answer;
        layout_view view;
        assert(layout_begin(l, &in) == LAYOUT_READY);
        finish(l, 31, &answer, &view);
        uint64_t rows = view.rows, d = VIEWPORT_DISPLAY_MAX;
        layout_meter count = layout_test_meter(l);
        assert(rows == 3 && answer.selection.caret == n);
        assert(count.intervals <= 2 * rows - 1 && count.rows <= rows);
        assert(count.line_stages <= 2 * (2 * rows - 1));
        assert(count.staged_bytes <= 2 * (2 * rows - 1) * d);
        assert(count.decoder_steps <= 2 * (2 * rows - 1) * d);
        assert(count.probes <= count.staged_bytes + count.line_stages);
        assert(count.raw_bytes <= (2 * rows + 1) * d); /* S4: band plus two edge proofs */
        assert(count.rank_queries == 1);
        layout_row last;
        assert(layout_row_at(&view, 2, &last) && last.cert.end == n && last.cert.approximate);
        assert(layout_present(l, &view));
        if (wrap)
            assert(answer.top.byte == n - 3);
        else
            assert(answer.top.byte == n - 3 * VIEWPORT_GRID_BYTES);
    }
    piece_tree *blank;
    piece_snapshot *empty;
    assert(piece_open_copy(reserve, NULL, 0, &blank) == PIECE_OK);
    assert(piece_snapshot_take(blank, &empty) == PIECE_OK);
    layout_input in = input_for(empty, 0, 0);
    viewport_answer answer;
    layout_view view;
    assert(layout_begin(l, &in) == LAYOUT_READY);
    finish(l, 64, &answer, &view);
    assert(layout_present(l, &view));
    piece_snapshot_release(empty);
    piece_close(blank);
    piece_snapshot_release(snapshot);
    ph_map_unref(&map);
}

static void late_rank(layout *l, piece_reserve *reserve)
{
    static const uint8_t bytes[] = "one\ntwo\nthree\nfour";
    ph_mapping map;
    piece_tree *tree;
    piece_snapshot *old, *newer;
    assert(ph_map_open(&map, bytes, sizeof bytes - 1));
    assert(piece_open_mapped(reserve, &map.b, &tree) == PIECE_OK);
    assert(piece_snapshot_take(tree, &old) == PIECE_OK);
    layout_input in = input_for(old, 0, 0);
    in.source = (layout_source){old, validate, &map, 1};
    in.intent.key.buffer = 6;
    in.intent.action = VIEWPORT_SEEK_LINE;
    in.intent.target = 1;
    in.geometry.height_px = 2 * TEST_ROW_PX;
    viewport_answer answer = {0};
    layout_view view = {0};
    assert(layout_begin(l, &in) == LAYOUT_READY);
    while (!layout_test_meter(l).rank_wait) {
        layout_result result = layout_step(l, 4, &answer, &view);
        assert(result == LAYOUT_MORE || result == LAYOUT_WAIT);
    }
    assert(layout_step(l, 4, &answer, &view) == LAYOUT_WAIT);
    assert(layout_test_meter(l).rank_queries == 1 && !view.owner && !answer.intent_serial);

    in.update = LAYOUT_RELABEL;
    assert(layout_begin(l, &in) == LAYOUT_STALE);
    ++in.source.rank_serial;
    ++in.intent.serial;
    assert(layout_begin(l, &in) == LAYOUT_STALE);
    --in.intent.serial;
    uint32_t count;
    assert(piece_lines_count(&map.b, 0, &count, 1) && count == 3);
    assert(piece_lines_adopt(tree, map.id, 0, &count, 1));
    bool more;
    assert(piece_lines_resolve(tree, PIECE_MAX_HEIGHT + 1, &more) == PIECE_OK && !more);
    assert(piece_snapshot_take(tree, &newer) == PIECE_OK);
    in.source.snapshot = newer;
    assert(layout_begin(l, &in) == LAYOUT_READY);
    finish(l, 4, &answer, &view);
    layout_row row;
    assert(answer.top.byte == 4 && layout_row_at(&view, 0, &row) &&
           row.cert.has_exact_line && row.cert.exact_line == 1);
    assert(layout_test_meter(l).rank_queries == 3); /* failed select, exact select, visible label */
    layout_cancel(l);
    piece_snapshot_release(newer);
    piece_snapshot_release(old);
    piece_close(tree);
    ph_map_unref(&map);
}

typedef struct delayed_read {
    sem_t entered, resume;
    const ph_mapping *map;
    atomic_bool done;
} delayed_read;

static bool delay_validation(void *ctx, const piece_backing *backing)
{
    delayed_read *d = ctx;
    if (!atomic_exchange(&d->done, true)) {
        assert(sem_post(&d->entered) == 0);
        assert(sem_wait(&d->resume) == 0);
    }
    return backing->ctx == d->map;
}

static void hold_bulk(work_ctx *worker)
{
    delayed_read *d = worker->arg;
    assert(sem_post(&d->entered) == 0);
    assert(sem_wait(&d->resume) == 0);
}

typedef enum { RESUME_READ, SUPERSEDE_READ, CLOSE_READ } reader_wake;

static void reader_wait_case(layout *l, piece_reserve *reserve, work_pool *reader, reader_wake mode)
{
    static const uint8_t bytes[] = "old\n";
    ph_mapping map;
    delayed_read delayed = {.map = &map};
    delayed_read occupied = {0};
    assert(sem_init(&delayed.entered, 0, 0) == 0 && sem_init(&delayed.resume, 0, 0) == 0);
    assert(sem_init(&occupied.entered, 0, 0) == 0 && sem_init(&occupied.resume, 0, 0) == 0);
    work_pool ordinary;
    assert(work_pool_init(&ordinary, 1, 0) == 0);
    assert(work_submit(&ordinary, (work_job){.fn = hold_bulk, .arg = &occupied, .cls = WORK_BULK}).epoch);
    assert(sem_wait(&occupied.entered) == 0);
    assert(ph_map_open(&map, bytes, sizeof bytes - 1));
    piece_tree *tree;
    piece_snapshot *snapshot;
    assert(piece_open_mapped(reserve, &map.b, &tree) == PIECE_OK);
    assert(piece_snapshot_take(tree, &snapshot) == PIECE_OK);
    piece_close(tree);
    layout_input in = input_for(snapshot, 0, 0);
    in.source = (layout_source){snapshot, delay_validation, &delayed, 1};
    in.intent.key.buffer = 7;
    viewport_answer answer;
    layout_view view = {0};
    assert(layout_begin(l, &in) == LAYOUT_READY);
    assert(layout_step(l, 8, &answer, &view) == LAYOUT_WAIT);
    assert(sem_wait(&delayed.entered) == 0); /* Dedicated reader ran while ordinary bulk is held. */
    layout_meter stopped = layout_test_meter(l);
    assert(layout_step(l, 8, &answer, &view) == LAYOUT_WAIT && !view.owner);
    layout_meter still = layout_test_meter(l);
    assert(stopped.raw_bytes == still.raw_bytes && stopped.copied_bytes == still.copied_bytes &&
           stopped.line_stages == still.line_stages && stopped.rank_queries == still.rank_queries);

    if (mode == RESUME_READ) {
        /* Drain the wakes of earlier cases while this read is held. The next
         * wake is this reader's only one. A zero credit step must not hide it (E11). */
        struct pollfd wake = {.fd = os_wake_fd(work_pool_wake(reader)), .events = POLLIN};
        work_mailbox_drain(reader, unexpected_mail, NULL);
        assert(poll(&wake, 1, 0) == 0);
        assert(layout_step(l, 0, &answer, &view) == LAYOUT_WAIT);
        assert(sem_post(&delayed.resume) == 0);
        assert(poll(&wake, 1, -1) == 1);
        work_mailbox_drain(reader, unexpected_mail, NULL);
        assert(layout_step(l, 0, &answer, &view) == LAYOUT_MORE);
        finish(l, 2, &answer, &view);
        assert(view.key.buffer == 7);
        layout_cancel(l);
    } else if (mode == CLOSE_READ) {
        assert(layout_close(l) == LAYOUT_WAIT);
        assert(layout_close(l) == LAYOUT_WAIT);
        assert(sem_post(&delayed.resume) == 0);
        while (layout_close(l) == LAYOUT_WAIT)
            work_mailbox_drain(reader, unexpected_mail, NULL);
    } else {
        layout_cancel(l);
        assert(atomic_load(&map.owners) == 2);
        piece_tree *fresh;
        piece_snapshot *replacement;
        assert(piece_open_copy(reserve, (const uint8_t *)"new", 3, &fresh) == PIECE_OK);
        assert(piece_snapshot_take(fresh, &replacement) == PIECE_OK);
        piece_close(fresh);
        in = input_for(replacement, 0, 0);
        in.intent.key.buffer = 8;
        assert(layout_begin(l, &in) == LAYOUT_READY);
        finish(l, 2, &answer, &view);
        assert(view.key.buffer == 8);
        assert(layout_present(l, &view));
        piece_snapshot_release(replacement);
        assert(sem_post(&delayed.resume) == 0);
        piece_snapshot_release(snapshot);
        snapshot = NULL;
        while (atomic_load(&map.owners) != 1) {
            work_mailbox_drain(reader, unexpected_mail, NULL);
            layout_cancel(l);
            sched_yield();
        }
        layout_row row;
        assert(layout_row_at(&view, 0, &row) && row.cert.end == 3);
    }
    if (snapshot)
        piece_snapshot_release(snapshot);
    ph_map_unref(&map);
    assert(sem_post(&occupied.resume) == 0);
    work_pool_shutdown(&ordinary);
    assert(sem_destroy(&occupied.entered) == 0 && sem_destroy(&occupied.resume) == 0);
    assert(sem_destroy(&delayed.entered) == 0 && sem_destroy(&delayed.resume) == 0);
}

static void partial_eof(layout *l, piece_reserve *reserve)
{
    static const uint8_t bytes[] = "a\nb\nc\nd\n";
    piece_tree *tree;
    piece_snapshot *snapshot;
    assert(piece_open_copy(reserve, bytes, sizeof bytes - 1, &tree) == PIECE_OK);
    assert(piece_snapshot_take(tree, &snapshot) == PIECE_OK);
    piece_close(tree);
    layout_input in = input_for(snapshot, 0, 0);
    in.intent.key.buffer = 9;
    in.geometry.height_px = 3 * TEST_ROW_PX;
    in.intent.action = VIEWPORT_RESTORE;
    in.intent.origin.top.byte = 6;
    in.intent.origin.top.subrow_q8 = TEST_ROW_Q8 / 2;
    viewport_answer answer;
    layout_view view;
    assert(layout_begin(l, &in) == LAYOUT_READY);
    finish(l, 1, &answer, &view);
    layout_row row;
    assert(answer.top.byte == 4 && answer.top.subrow_q8 == 0);
    assert(view.rows == 3 && layout_row_at(&view, 2, &row) && row.cert.byte == 8);
    layout_cancel(l);
    piece_snapshot_release(snapshot);
}

static void dense_eof(layout *l, piece_reserve *reserve)
{
    /* Repeat an indexed ORIGINAL chunk by descriptor, without writing ten
     * GiB to disk or allocating ten GiB of process memory. */
    const uint64_t n = UINT64_C(10) << 30;
    size_t repeats = (size_t)(n / PIECE_CHUNK - 1);
    uint8_t *bytes = malloc(PIECE_CHUNK);
    piece_span *spans = malloc(repeats * sizeof *spans);
    piece_span_nl *lines = malloc(repeats * sizeof *lines);
    assert(bytes && spans && lines);
    memset(bytes, '\n', PIECE_CHUNK);
    piece_tree *tree;
    piece_snapshot *snapshot;
    assert(piece_open_copy(reserve, bytes, PIECE_CHUNK, &tree) == PIECE_OK);
    free(bytes);
    piece_iter iter;
    piece_iter_init(&iter, piece_tree_view(tree), 0);
    assert(piece_iter_next_span(&iter, PIECE_CHUNK, &spans[0], &lines[0]));
    for (size_t i = 1; i < repeats; ++i) {
        spans[i] = spans[0];
        lines[i] = lines[0];
    }
    assert(piece_replace_spans(tree, PIECE_CHUNK, 0, spans, lines, repeats) == PIECE_OK);
    free(lines);
    free(spans);
    assert(piece_snapshot_take(tree, &snapshot) == PIECE_OK);
    piece_close(tree);
    layout_input in = input_for(snapshot, 1, 0);
    in.intent.key.buffer = 10;
    in.geometry.height_px = 3 * TEST_ROW_PX;
    in.intent.action = VIEWPORT_DOC_END;
    viewport_answer answer;
    layout_view view;
    assert(layout_begin(l, &in) == LAYOUT_READY);
    finish(l, 1, &answer, &view);
    layout_row row;
    assert(answer.top.byte == n - 2 && answer.selection.caret == n);
    assert(layout_row_at(&view, 2, &row) && row.cert.byte == n && row.cert.end == n &&
           row.cert.next == UINT64_MAX && row.cert.has_exact_line && row.cert.exact_line == n);
    layout_meter m = layout_test_meter(l);
    assert(m.intervals == 3 && m.rows == 3 && m.staged_bytes == 0 && m.rank_queries == 1);
    layout_cancel(l);
    piece_snapshot_release(snapshot);
}

static void return_at_bottom(layout *l, piece_reserve *reserve, uint32_t wrap)
{
    static const uint8_t hard[] = "a\nb\nc\nd\ne\n";
    static const uint8_t soft[] = "abcdefghij\nk\n";
    bool soft_rows = wrap == 2;
    const uint8_t *bytes = soft_rows ? soft : hard;
    size_t n = soft_rows ? sizeof soft - 1 : sizeof hard - 1;
    uint64_t caret = soft_rows ? 6 : 5;
    piece_tree *tree;
    piece_snapshot *snapshot;
    assert(piece_open_copy(reserve, bytes, n, &tree) == PIECE_OK);
    assert(piece_snapshot_take(tree, &snapshot) == PIECE_OK);
    layout_input in = input_for(snapshot, wrap, 0);
    in.intent.key.buffer = 11 + wrap;
    in.geometry.height_px = 3 * TEST_ROW_PX;
    in.intent.selection.caret = in.intent.selection.mark = 5;
    viewport_answer answer;
    layout_view view;
    assert(layout_begin(l, &in) == LAYOUT_READY);
    finish(l, 1, &answer, &view);
    assert(answer.top.byte == 0 && layout_present(l, &view));
    piece_snapshot_release(snapshot);

    assert(piece_replace(tree, caret, 0, (const uint8_t *)"\n", 1) == PIECE_OK);
    assert(piece_snapshot_take(tree, &snapshot) == PIECE_OK);
    in.source.snapshot = snapshot;
    in.intent.action = VIEWPORT_FOLLOW;
    in.intent.selection.caret = in.intent.selection.mark = caret + 1;
    ++in.intent.serial;
    ++in.intent.key.text;
    in.update = LAYOUT_EDIT;
    in.change = (edit_change){caret, 0, 1, 1};
    assert(layout_begin(l, &in) == LAYOUT_READY);
    finish(l, 1, &answer, &view);
    layout_row row;
    assert(answer.top.byte == 2);
    assert(layout_row_at(&view, 2, &row) && row.cert.byte == caret + 1 &&
           (row.cells[0].attrs & RENDER_ATTR_CURSOR));
    assert(layout_present(l, &view));
    piece_snapshot_release(snapshot);
    piece_close(tree);
}

static void cold_page_and_partial_hit(layout *l, piece_reserve *reserve)
{
    static const uint8_t bytes[] = "abcdefghijklmnop";
    piece_tree *tree;
    piece_snapshot *snapshot;
    assert(piece_open_copy(reserve, bytes, sizeof bytes - 1, &tree) == PIECE_OK);
    assert(piece_snapshot_take(tree, &snapshot) == PIECE_OK);
    piece_close(tree);
    layout_input in = input_for(snapshot, 1, 8);
    in.intent.key.buffer = 13;
    in.geometry.height_px = 3 * TEST_ROW_PX;
    in.intent.action = VIEWPORT_PAGE_UP;
    in.intent.selection.caret = in.intent.selection.mark = 8;
    viewport_answer answer;
    layout_view view;
    assert(layout_begin(l, &in) == LAYOUT_READY);
    finish(l, 1, &answer, &view);
    layout_meter m = layout_test_meter(l);
    layout_row row;
    assert(answer.top.byte == 5 && answer.selection.caret == 5);
    assert(layout_row_at(&view, 0, &row) && row.cert.byte == 5 && row.cert.end == 6);
    /* One staged line, an initial successor table, and at most one row
     * per kept interval on each side of the caret (S4). */
    assert(m.line_stages == 1 && m.staged_bytes == sizeof bytes - 1);
    assert(m.probes <= m.staged_bytes + 1 && m.intervals - m.motion_intervals <= 2 * view.rows - 1);
    assert(layout_present(l, &view));

    in.intent.action = VIEWPORT_RESTORE;
    in.intent.origin.top = answer.top;
    in.intent.origin.top.subrow_q8 = TEST_ROW_Q8 / 2;
    in.geometry.height_px = 2 * TEST_ROW_PX;
    ++in.intent.key.geometry;
    ++in.intent.serial;
    assert(layout_begin(l, &in) == LAYOUT_READY);
    finish(l, 1, &answer, &view);
    assert(view.rows == 3 && layout_present(l, &view));
    uint64_t byte;
    bool trailing;
    assert(layout_hit_at(&view, view.key, 0, 0, &byte, &trailing) && byte == 5 && !trailing);
    assert(layout_hit_at(&view, view.key, RENDER_Q8_ONE / 2, TEST_ROW_Q8 / 2, &byte, &trailing) &&
           byte == 7 && trailing);
    assert(layout_hit_at(&view, view.key, 0, 2 * TEST_ROW_Q8 - 1, &byte, &trailing) && byte == 7 &&
           !trailing);
    piece_snapshot_release(snapshot);
}

static void motion_matrix(layout *l, piece_reserve *reserve)
{
    /* The landed viewport action fixture, driven through piece and layout
     * instead of viewport's flat evidence adapter. */
    const uint8_t bytes[] = "  foo.bar \r\n12345\nxy\nfinal\n";
    const struct {
        viewport_action action;
        uint64_t caret, mark, expected_caret, expected_mark;
    } cases[] = {
        {VIEWPORT_LEFT, 12, 12, 10, 10}, {VIEWPORT_RIGHT, 10, 10, 12, 12},
        {VIEWPORT_WORD_LEFT, 10, 10, 6, 6}, {VIEWPORT_WORD_RIGHT, 0, 0, 5, 5},
        {VIEWPORT_HOME, 4, 4, 2, 2}, {VIEWPORT_END, 4, 4, 10, 10},
        {VIEWPORT_DOC_HOME, 10, 10, 0, 0}, {VIEWPORT_DOC_END, 4, 4, 27, 27},
        {VIEWPORT_UP, 16, 16, 4, 4}, {VIEWPORT_DOWN, 4, 4, 16, 16},
        {VIEWPORT_PAGE_DOWN, 4, 4, 25, 25}, {VIEWPORT_PAGE_UP, 25, 25, 4, 4},
        {VIEWPORT_SELECT_WORD, 4, 4, 5, 2}, {VIEWPORT_SELECT_ALL, 4, 4, 27, 0},
        {VIEWPORT_SELECT_LINE, 12, 3, 12, 0}, {VIEWPORT_SELECT_LINE, 12, 0, 18, 0}
    };
    piece_tree *tree;
    piece_snapshot *snapshot;
    assert(piece_open_copy(reserve, bytes, sizeof bytes - 1, &tree) == PIECE_OK);
    assert(piece_snapshot_take(tree, &snapshot) == PIECE_OK);
    piece_close(tree);
    layout_input in = input_for(snapshot, 0, 0);
    in.intent.key.buffer = 14;
    in.geometry.height_px = 3 * TEST_ROW_PX;
    viewport_answer answer;
    layout_view view;
    for (size_t i = 0; i < sizeof cases / sizeof *cases; ++i) {
        in.intent.serial++;
        in.intent.action = cases[i].action;
        in.intent.origin.top.byte = cases[i].caret;
        in.intent.selection = (viewport_selection){cases[i].caret, cases[i].mark, UINT64_MAX};
        assert(layout_begin(l, &in) == LAYOUT_READY);
        finish(l, 1, &answer, &view);
        assert(answer.selection.caret == cases[i].expected_caret &&
               answer.selection.mark == cases[i].expected_mark && !answer.top.visual_end);
        layout_cancel(l);
    }

    in.geometry.height_px = 2 * TEST_ROW_PX;
    in.intent.target = 14;
    in.intent.origin.top = (viewport_anchor){0};
    in.intent.selection = (viewport_selection){4, 2, 7};
    in.intent.action = VIEWPORT_SEEK_BYTE;
    assert(layout_begin(l, &in) == LAYOUT_READY);
    finish(l, 1, &answer, &view);
    assert(answer.top.byte == 12 && answer.top.subrow_q8 == 0);
    assert(answer.selection.caret == 4 && answer.selection.mark == 2);
    in.intent.action = VIEWPORT_REFLOW;
    in.intent.origin.top.subrow_q8 = 3 * TEST_ROW_Q8 / 2;
    assert(layout_begin(l, &in) == LAYOUT_READY);
    finish(l, 1, &answer, &view);
    assert(answer.top.byte == 12 && answer.top.subrow_q8 == TEST_ROW_Q8 / 2 &&
           answer.selection.preferred_col == 7);
    in.intent.action = VIEWPORT_SCROLL_Q8;
    in.intent.origin.top.subrow_q8 = 0;
    in.intent.pixels_q8 = 3 * TEST_ROW_Q8 / 2;
    assert(layout_begin(l, &in) == LAYOUT_READY);
    finish(l, 1, &answer, &view);
    assert(answer.top.byte == 12 && answer.top.subrow_q8 == TEST_ROW_Q8 / 2);
    layout_cancel(l);
    piece_snapshot_release(snapshot);
}

static void clip_prefix_determinism(layout *l, piece_reserve *reserve)
{
    /* The tab ends at column eight and forces a break before the
     * standalone zero-width mark. Relative scroll projects the mark's
     * interior byte before clamping at BOF. */
    const uint8_t bytes[] = "abcd\t\xcc\x81\nb\nc\n";
    piece_tree *tree;
    piece_snapshot *snapshot;
    assert(piece_open_copy(reserve, bytes, sizeof bytes - 1, &tree) == PIECE_OK);
    assert(piece_snapshot_take(tree, &snapshot) == PIECE_OK);
    piece_close(tree);
    layout_input in = input_for(snapshot, 0, 0);
    in.intent.key.buffer = 15;
    in.geometry.height_px = TEST_ROW_PX;
    viewport_answer answer;
    layout_view view;
    assert(layout_begin(l, &in) == LAYOUT_READY);
    finish(l, 1, &answer, &view);
    layout_row cold;
    assert(layout_row_at(&view, 0, &cold) && cold.cert.end_column == UINT64_MAX);
    layout_cancel(l);
    in.intent.action = VIEWPORT_SCROLL_Q8;
    in.intent.origin.top.byte = 6;
    in.intent.pixels_q8 = -(int64_t)TEST_ROW_Q8;
    assert(layout_begin(l, &in) == LAYOUT_READY);
    finish(l, 1, &answer, &view);
    layout_row projected;
    assert(answer.top.byte == 0 && layout_row_at(&view, 0, &projected));
    assert(projected.cert.end_column == cold.cert.end_column);
    layout_cancel(l);
    piece_snapshot_release(snapshot);
}

static piece_snapshot *take(piece_tree *tree)
{
    piece_snapshot *s;
    assert(piece_snapshot_take(tree, &s) == PIECE_OK);
    return s;
}

static piece_tree *copy_text(piece_reserve *r, const uint8_t *bytes, size_t n)
{
    piece_tree *tree;
    assert(piece_open_copy(r, bytes, n, &tree) == PIECE_OK);
    return tree;
}

static layout_input review_input(piece_snapshot *s, uint32_t cols, uint32_t rows, bool wrap)
{
    layout_input in = input_for(s, wrap ? cols : 0, 0);
    in.geometry = (layout_geometry){.cols = cols, .wrap_cols = wrap ? cols : 0, .tab_cols = 4,
        .cell_px = 1, .row_px = 10, .width_px = cols, .height_px = rows * 10};
    return in;
}

static uint64_t review_step(layout *l, layout_input *in, viewport_answer *a, layout_view *v)
{
    assert(layout_begin(l, in) == LAYOUT_READY);
    uint64_t steps = 0;
    layout_result result;
    do {
        result = layout_step(l, UTF8_GRAPHEME_BUDGET, a, v);
        if (result == LAYOUT_WAIT)
            sched_yield();
        else
            ++steps;
    } while (result == LAYOUT_MORE || result == LAYOUT_WAIT);
    assert(result == LAYOUT_READY);
    return steps;
}

static void eof_visibility(layout *l, piece_reserve *r)
{
    const uint8_t text[] = "a\na\na\na\na\na\na\na\na\na\na\na\na\na\na\na\na\na\na\nz";
    piece_tree *tree = copy_text(r, text, sizeof text - 1);
    piece_snapshot *s = take(tree);
    for (unsigned wrap = 0; wrap < 2; ++wrap) {
        const viewport_action commands[] = {VIEWPORT_FOLLOW, VIEWPORT_DOC_END, VIEWPORT_SCROLL_Q8};
        for (size_t j = 0; j < sizeof commands / sizeof *commands; ++j) {
            layout_input in = review_input(s, 20, 10, wrap != 0);
            in.geometry.height_px = 105;
            in.intent.action = commands[j];
            in.intent.origin.top.byte = 20;
            in.intent.selection.caret = in.intent.selection.mark = sizeof text - 1;
            in.intent.pixels_q8 = (int64_t)sizeof text * in.geometry.row_px * RENDER_Q8_ONE;
            viewport_answer a;
            layout_view v;
            review_step(l, &in, &a, &v);
            layout_row last;
            assert(a.top.byte == 20 && a.top.subrow_q8 == 0);
            assert(layout_row_at(&v, 9, &last) && last.cert.end == sizeof text - 1);
            layout_cancel(l);
        }
    }
    piece_snapshot_release(s);
    piece_close(tree);
}

static void empty_first_line(layout *l, piece_reserve *r)
{
    /* The leading LF blocks the first grid. The second grid is synthetic. */
    size_t n = 70001;
    uint8_t *text = malloc(n);
    assert(text);
    memset(text, 'x', n);
    text[0] = '\n';
    piece_tree *tree = copy_text(r, text, n);
    free(text);
    piece_snapshot *s = take(tree);
    layout_input in = review_input(s, 20, 1, false);
    in.geometry.gutter_cols = 3;
    in.intent.action = VIEWPORT_SCROLL_Q8;
    in.intent.origin.top.byte = 1;
    in.intent.pixels_q8 = -(int64_t)in.geometry.row_px * RENDER_Q8_ONE;
    viewport_answer a;
    layout_view v;
    review_step(l, &in, &a, &v);
    layout_row row;
    assert(a.top.byte == 0 && layout_row_at(&v, 0, &row) && !row.cert.approximate);
    assert(layout_present(l, &v));
    uint64_t point;
    bool trailing;
    assert(layout_hit_at(&v, v.key, 2 * RENDER_Q8_ONE, 0, &point, &trailing) && point == 0);
    piece_snapshot_release(s);
    piece_close(tree);
}

static void backward_cost(layout *l, piece_reserve *r)
{
    /* Review's 30,000 byte CJK line. A backward endpoint can read once to
     * find its proof and once to decode forward, with a window halo each. */
    uint8_t text[30000];
    for (size_t i = 0; i < sizeof text; i += 3)
        memcpy(text + i, "\xe7\x95\x8c", 3);
    piece_tree *tree = copy_text(r, text, sizeof text);
    piece_snapshot *s = take(tree);
    const viewport_action commands[] = {VIEWPORT_LEFT, VIEWPORT_WORD_LEFT, VIEWPORT_SELECT_WORD};
    bool bounded = true;
    for (size_t i = 0; i < sizeof commands / sizeof *commands; ++i) {
        layout_input in = review_input(s, 80, 40, false);
        in.intent.action = commands[i];
        in.intent.origin.top.byte = sizeof text;
        in.intent.selection.caret = in.intent.selection.mark = sizeof text - (i == 2 ? 3 : 0);
        viewport_answer a;
        layout_view v;
        uint64_t steps = review_step(l, &in, &a, &v);
        layout_meter count = layout_test_meter(l);
        printf("M3 motion %zu: %llu steps, %llu window bytes\n", i, PH_U(steps), PH_U(count.window_bytes));
        bounded &= count.window_bytes <= 2 * (VIEWPORT_DISPLAY_MAX + UTF8_GRAPHEME_BUDGET);
        assert(a.selection.caret == (i == 1 ? 0 : i == 2 ? sizeof text : sizeof text - 3));
        layout_cancel(l);
    }
    assert(bounded);
    piece_snapshot_release(s);
    piece_close(tree);

    /* A shorter clipped CJK line and an unindexed inside-file LF walk
     * exercise the same backwards window through both source paths. */
    size_t short_line = 8100;
    tree = copy_text(r, text, short_line);
    s = take(tree);
    layout_input in = review_input(s, 80, 40, false);
    in.intent.action = VIEWPORT_LEFT;
    in.intent.origin.top.byte = short_line;
    in.intent.selection.caret = in.intent.selection.mark = short_line;
    viewport_answer a;
    layout_view v;
    uint64_t steps = review_step(l, &in, &a, &v);
    layout_meter count = layout_test_meter(l);
    printf("M3 short CJK LEFT: %llu steps, %llu window bytes\n", PH_U(steps), PH_U(count.window_bytes));
    assert(a.selection.caret == short_line - 3);
    assert(count.window_bytes <= 2 * (VIEWPORT_DISPLAY_MAX + UTF8_GRAPHEME_BUDGET));
    layout_cancel(l);
    piece_snapshot_release(s);
    piece_close(tree);

    size_t mapped_len = 80000;
    uint8_t *ascii = malloc(mapped_len);
    assert(ascii);
    memset(ascii, 'x', mapped_len);
    ph_mapping map;
    assert(ph_map_open(&map, ascii, mapped_len));
    free(ascii);
    assert(piece_open_mapped(r, &map.b, &tree) == PIECE_OK);
    s = take(tree);
    in = review_input(s, 80, 40, false);
    in.source = (layout_source){s, validate, &map, 1};
    in.intent.action = VIEWPORT_SELECT_LINE;
    in.intent.origin.top.byte = mapped_len;
    in.intent.selection.caret = in.intent.selection.mark = mapped_len;
    steps = review_step(l, &in, &a, &v);
    count = layout_test_meter(l);
    printf("M3 mapped SELECT_LINE: %llu steps, %llu window bytes\n", PH_U(steps), PH_U(count.window_bytes));
    assert(a.selection.caret == mapped_len && a.selection.mark == 0);
    assert(count.window_bytes <= 2 * (mapped_len + UTF8_GRAPHEME_BUDGET));
    layout_cancel(l);
    piece_snapshot_release(s);
    piece_close(tree);
    ph_map_unref(&map);
}

static void wrap_motion_cost(layout *l, piece_reserve *r)
{
    /* The review's 64,000-byte blob spans two canonical display lines.
     * Each endpoint walk and final placement can plan those lines once.
     * Include the first-width probe for each line in each pass. */
    uint8_t text[64000];
    memset(text, 'x', sizeof text);
    piece_tree *tree = copy_text(r, text, sizeof text);
    piece_snapshot *s = take(tree);
    const struct { viewport_action action; uint32_t cols; uint64_t caret; } cases[] = {
        {VIEWPORT_WORD_RIGHT, 80, 0}, {VIEWPORT_SELECT_WORD, 80, 32000},
        {VIEWPORT_WORD_LEFT, 80, sizeof text}, {VIEWPORT_WORD_RIGHT, 10, 0},
        {VIEWPORT_SCROLL_Q8, 80, sizeof text}, {VIEWPORT_SCROLL_Q8, 80, sizeof text}
    };
    bool bounded = true;
    for (size_t i = 0; i < sizeof cases / sizeof *cases; ++i) {
        layout_input in = review_input(s, cases[i].cols, 40, true);
        in.intent.action = cases[i].action;
        in.intent.origin.top.byte = cases[i].caret;
        in.intent.selection.caret = in.intent.selection.mark = cases[i].caret;
        in.intent.pixels_q8 = -(int64_t)(i == 4 ? 3 : 300) * in.geometry.row_px * RENDER_Q8_ONE;
        viewport_answer a;
        layout_view v;
        uint64_t steps = review_step(l, &in, &a, &v);
        layout_meter count = layout_test_meter(l);
        printf("M4 motion %zu: %llu steps, %llu probes, %llu start-table visits\n",
               i, PH_U(steps), PH_U(count.probes), PH_U(count.plan_visits));
        bounded &= count.probes <= 3 * (sizeof text + 2) && count.plan_visits <= 3 * (sizeof text + 2);
        if (cases[i].action == VIEWPORT_SCROLL_Q8) {
            uint64_t eof_row = (sizeof text - VIEWPORT_GRID_BYTES - 1) / 80;
            /* A three-row scroll near EOF still backfills a full page.
             * The 300-row request reaches past that clamp. */
            uint64_t back = i == 4 ? 39 : 300;
            assert(a.top.byte == VIEWPORT_GRID_BYTES + (eof_row - back) * 80);
        } else {
            assert(a.selection.caret == (i == 2 ? 0 : sizeof text));
        }
        layout_cancel(l);
    }
    assert(bounded);
    piece_snapshot_release(s);
    piece_close(tree);
}

static void paste_reveal(layout *l, piece_reserve *r)
{
    uint8_t text[120];
    for (size_t i = 0; i < sizeof text; i += 2)
        memcpy(text + i, "a\n", 2);
    for (unsigned present = 0; present < 2; ++present) {
        piece_tree *tree = copy_text(r, text, sizeof text);
        piece_snapshot *s = take(tree);
        layout_input in = review_input(s, 8, 10, true);
        in.intent.key.buffer = 78 + present;
        in.intent.selection.caret = in.intent.selection.mark = 10;
        viewport_answer a;
        layout_view v;
        review_step(l, &in, &a, &v);
        if (present)
            assert(layout_present(l, &v));
        piece_snapshot_release(s);
        /* 8 lines expose history dependence. 10 and 20 also cover the
         * review's paste jump and E12's beyond-two-page case. */
        const size_t lines[] = {8, 10, 20};
        uint64_t caret = 10;
        for (size_t i = 0; i < sizeof lines / sizeof *lines; ++i) {
            size_t n = 2 * lines[i];
            assert(piece_replace(tree, caret, 0, text, n) == PIECE_OK);
            s = take(tree);
            in.source.snapshot = s;
            ++in.intent.serial;
            ++in.intent.key.text;
            in.update = LAYOUT_EDIT;
            in.change = (edit_change){caret, 0, n, i + 1};
            in.intent.origin.top = a.top;
            in.intent.action = VIEWPORT_FOLLOW;
            caret += n;
            in.intent.selection.caret = in.intent.selection.mark = caret;
            review_step(l, &in, &a, &v);
            printf("M5 %zu lines, history %u: top %llu\n", lines[i], present, PH_U(a.top.byte));
            assert(a.top.byte == caret - 18);
            if (present)
                assert(layout_present(l, &v));
            piece_snapshot_release(s);
        }
        layout_cancel(l);
        piece_close(tree);
    }
}

static void long_clip_typing(layout *l, piece_reserve *r)
{
    /* Review's 4 MB at 80x40, sampled over 20 edits. Time is descriptive.
     * The gate is S4's (2R-1)D plus D on each side and a fixed seam halo. */
    size_t n = 4000000;
    uint8_t *text = malloc(n);
    assert(text);
    for (size_t i = 0; i < n; ++i)
        text[i] = (uint8_t)"var a=f(x);"[i % 11];
    piece_tree *tree = copy_text(r, text, n);
    free(text);
    piece_snapshot *s = take(tree);
    layout_input in = review_input(s, 80, 40, false);
    in.intent.key.buffer = 81;
    in.intent.action = VIEWPORT_FOLLOW;
    in.intent.origin.top.byte = 1900000;
    uint64_t caret = 2000000;
    in.intent.selection.caret = in.intent.selection.mark = caret;
    viewport_answer a;
    layout_view v;
    review_step(l, &in, &a, &v);
    assert(layout_present(l, &v));
    piece_snapshot_release(s);
    uint64_t total = 0, peak = 0, steps = 0;
    for (uint64_t i = 1; i <= 20; ++i) {
        assert(piece_replace(tree, caret, 0, (const uint8_t *)"q", 1) == PIECE_OK);
        s = take(tree);
        in.source.snapshot = s;
        ++in.intent.serial;
        ++in.intent.key.text;
        in.update = LAYOUT_EDIT;
        in.change = (edit_change){caret, 0, 1, i};
        in.intent.origin.top = a.top;
        ++caret;
        in.intent.selection.caret = in.intent.selection.mark = caret;
        uint64_t start = os_now_ns();
        steps = review_step(l, &in, &a, &v);
        total += os_now_ns() - start;
        layout_meter count = layout_test_meter(l);
        if (count.raw_bytes > peak)
            peak = count.raw_bytes;
        assert(layout_present(l, &v));
        piece_snapshot_release(s);
    }
    printf("M6 peak %llu raw bytes, last %llu steps, mean %.3f ms/key\n",
           PH_U(peak), PH_U(steps), (double)total / 20e6);
    assert(peak <= 81u * VIEWPORT_DISPLAY_MAX);
    piece_close(tree);
}

static void clip_grid_proof(layout *l, piece_reserve *r)
{
    size_t seam = 2 * VIEWPORT_GRID_BYTES, n = seam + 16;
    uint8_t *text = malloc(n);
    assert(text);
    memset(text, 'x', n);
    memcpy(text, "a\nb\n", 4);
    piece_tree *tree = copy_text(r, text, n);
    free(text);
    piece_snapshot *s = take(tree);
    layout_input in = review_input(s, 8, 3, false);
    in.intent.action = VIEWPORT_FOLLOW;
    in.intent.selection.caret = in.intent.selection.mark = seam + 1;
    viewport_answer a;
    layout_view v;
    layout_row row;
    review_step(l, &in, &a, &v);
    assert(a.top.byte == 2 && layout_row_at(&v, 0, &row) && row.cert.end == 3 && row.cert.next == 4);
    layout_cancel(l);
    piece_snapshot_release(s);
    piece_close(tree);
}

static void relabel_gutter(layout *l, piece_reserve *r)
{
    /* An unknown first chunk makes the rank at the second chunk inexact. */
    const uint8_t tail[] = "a\nb\nc\nd";
    size_t n = PIECE_CHUNK + sizeof tail - 1;
    uint8_t *text = malloc(n);
    assert(text);
    for (size_t i = 0; i < PIECE_CHUNK; i += 2)
        memcpy(text + i, "a\n", 2);
    memcpy(text + PIECE_CHUNK, tail, sizeof tail - 1);
    ph_mapping map;
    assert(ph_map_open(&map, text, n));
    free(text);
    piece_tree *tree;
    assert(piece_open_mapped(r, &map.b, &tree) == PIECE_OK);
    piece_snapshot *old = take(tree);
    render_cell ascii[0x7f - 0x20] = {0};
    for (uint32_t c = '0'; c <= '9'; ++c)
        ascii[c - 0x20] = (render_cell){.glyph_index = c, .atlas_slot = c};
    layout_input in = input_for(old, 4, PIECE_CHUNK);
    in.intent.key.buffer = 82;
    in.geometry.cols = in.geometry.width_px = 16;
    in.geometry.gutter_cols = 5;
    in.source = (layout_source){old, validate, &map, 1};
    in.paint = (layout_paint){.serial = 1, .ascii = ascii};
    viewport_answer answer;
    layout_view view, relabel;
    assert(layout_begin(l, &in) == LAYOUT_READY);
    finish(l, 4, &answer, &view);
    assert(layout_present(l, &view));
    uint32_t ranks[2];
    bool more;
    assert(piece_lines_count(&map.b, 0, ranks, 2));
    assert(piece_lines_adopt(tree, map.id, 0, ranks, 2));
    assert(piece_lines_resolve(tree, PIECE_MAX_HEIGHT + 1, &more) == PIECE_OK && !more);
    piece_snapshot *indexed = take(tree);
    in.update = LAYOUT_RELABEL;
    in.source.snapshot = indexed;
    ++in.source.rank_serial;
    ++in.intent.serial;
    in.intent.origin.top = answer.top;
    assert(layout_begin(l, &in) == LAYOUT_READY);
    finish(l, 4, &answer, &relabel);
    assert(layout_test_meter(l).rows == 0);
    for (uint32_t y = 0; y < 3; ++y) {
        layout_row before, after;
        assert(layout_row_at(&view, y, &before) && layout_row_at(&relabel, y, &after));
        uint32_t rank = PIECE_CHUNK / 2 + y;
        assert(!before.cert.has_exact_line && after.cert.has_exact_line && after.cert.exact_line == rank);
        char digits[6];
        assert(snprintf(digits, sizeof digits, "%u", rank + 1) == 5);
        for (size_t x = 0; x < 5; ++x) {
            assert(before.cells[x + 2].glyph_index == 0);
            assert(after.cells[x + 2].glyph_index == (uint32_t)digits[x]);
        }
        assert(memcmp(before.cells + 9, after.cells + 9, 7 * sizeof *before.cells) == 0);
    }
    assert(layout_present(l, &relabel));
    piece_tree *empty = copy_text(r, NULL, 0);
    piece_snapshot *blank = take(empty);
    in = input_for(blank, 0, 0);
    assert(layout_begin(l, &in) == LAYOUT_READY);
    finish(l, 4, &answer, &view);
    assert(layout_present(l, &view));
    piece_snapshot_release(blank);
    piece_close(empty);
    piece_snapshot_release(indexed);
    piece_snapshot_release(old);
    piece_close(tree);
    ph_map_unref(&map);
}

/* A larger rank for the same request, before its frame is presented, must not
 * cost the scroll that brings the caret into view. */
static void relabel_follow(layout *l, piece_reserve *r)
{
    uint8_t text[1200];
    for (size_t i = 0; i < 400; ++i)
        text[i] = i % 2 ? '\n' : 'a';
    memset(text + 400, 'x', sizeof text - 400);
    text[600] = '\n';
    piece_tree *tree = copy_text(r, text, sizeof text);
    piece_snapshot *s = take(tree);
    static const struct {
        viewport_action action;
        uint64_t top, caret;
    } cases[] = {
        {VIEWPORT_DOWN, 0, 18}, {VIEWPORT_UP, 100, 100}, {VIEWPORT_END, 400, 400},
        {VIEWPORT_DOC_END, 0, 18},
        {VIEWPORT_DOC_END, 0, sizeof text}, /* Caret does not move, but was scrolled away. */
        {VIEWPORT_FOLLOW, 0, 100},
    };
    enum { PLAIN, WHILE_FILLING, AFTER_READY, MODES };
    for (unsigned wrap = 0; wrap < 2; ++wrap) for (size_t c = 0; c < sizeof cases / sizeof *cases; ++c) {
        viewport_answer want = {0};
        for (int mode = PLAIN; mode < MODES; ++mode) {
            layout_input in = review_input(s, 10, 10, wrap != 0);
            viewport_answer a;
            layout_view v;
            in.intent.action = VIEWPORT_RESTORE;
            in.intent.origin.top.byte = cases[c].top;
            in.intent.selection.caret = in.intent.selection.mark = cases[c].caret;
            review_step(l, &in, &a, &v);
            assert(layout_present(l, &v));
            in.intent.action = cases[c].action;
            in.intent.serial = 2;
            in.update = LAYOUT_DECORATE;
            assert(layout_begin(l, &in) == LAYOUT_READY);
            layout_result result;
            do
                result = layout_step(l, mode == WHILE_FILLING ? 20 : UTF8_GRAPHEME_BUDGET, &a, &v);
            while (result == LAYOUT_MORE &&
                   !(mode == WHILE_FILLING && layout_test_meter(l).rank_queries));
            assert(result == (mode == WHILE_FILLING ? LAYOUT_MORE : LAYOUT_READY));
            if (mode != PLAIN) {
                in.update = LAYOUT_RELABEL;
                in.source.rank_serial = 2;
                review_step(l, &in, &a, &v);
            }
            bool caret = false;
            layout_row row;
            for (uint32_t y = 0; layout_row_at(&v, y, &row); ++y)
                for (uint32_t x = 0; x < 10; ++x)
                    caret |= (row.cells[x].attrs & RENDER_ATTR_CURSOR) != 0;
            if (mode == PLAIN)
                want = a;
            if (!caret || a.top.byte != want.top.byte || a.top.hscroll_cols != want.top.hscroll_cols ||
                a.selection.caret != want.selection.caret) {
                fprintf(stderr, "relabel: wrap %u case %zu mode %d: caret %s, top %llu, expected %llu\n",
                        wrap, c, mode, caret ? "seen" : "off screen", PH_U(a.top.byte), PH_U(want.top.byte));
                assert(false);
            }
            layout_cancel(l);
        }
    }
    piece_snapshot_release(s);
    piece_close(tree);
}

/* Home shows the line from its first column where its target fits there.
 * Elsewhere, and for every other motion, the least scroll that shows it. */
static void home_uncovers(layout *l, piece_reserve *r)
{
    enum { COLS = 10 };
    static const struct {
        const char *name, *first;       /* the first cluster after the spaces */
        uint32_t spaces;
        viewport_action action;
        bool from_target;               /* the caret stands there: Home goes to column 0 */
        uint64_t scrolled, want;
    } cases[] = {
        {"fits", "x", 4, VIEWPORT_HOME, false, 60, 0},
        {"fits, seen already", "x", 4, VIEWPORT_HOME, false, 3, 0},
        {"last column that fits", "x", COLS - 1, VIEWPORT_HOME, false, 60, 0},
        {"one column beyond", "x", COLS, VIEWPORT_HOME, false, 60, COLS},
        {"wide, last that fits", "\xe4\xb8\x80", COLS - 2, VIEWPORT_HOME, false, 60, 0},
        {"wide across the edge", "\xe4\xb8\x80", COLS - 1, VIEWPORT_HOME, false, 60, COLS - 1},
        {"wide across the edge, not scrolled", "\xe4\xb8\x80", COLS - 1, VIEWPORT_HOME, false, 0, 0},
        {"line start", "x", COLS, VIEWPORT_HOME, true, 5, 0},
        {"another motion", "x", 4, VIEWPORT_LEFT, false, 0, 4 + 80 - COLS},
    };
    for (size_t c = 0; c < sizeof cases / sizeof *cases; ++c) {
        uint8_t text[128];
        size_t first = strlen(cases[c].first), n = cases[c].spaces;
        memset(text, ' ', n);
        memcpy(text + n, cases[c].first, first);
        memset(text + n + first, 'y', 80 - first);
        size_t end = n + 80;
        piece_tree *tree = copy_text(r, text, end);
        piece_snapshot *s = take(tree);
        for (size_t credit = 1; credit <= UTF8_GRAPHEME_BUDGET; credit += UTF8_GRAPHEME_BUDGET - 1) {
            layout_input in = review_input(s, COLS, 3, false);
            in.intent.action = cases[c].action;
            in.intent.origin.top.hscroll_cols = cases[c].scrolled;
            in.intent.selection.caret = in.intent.selection.mark = cases[c].from_target ? n : end;
            viewport_answer a;
            layout_view v;
            assert(layout_begin(l, &in) == LAYOUT_READY);
            finish(l, credit, &a, &v);
            layout_row row;
            bool caret = false;
            assert(layout_row_at(&v, 0, &row));
            for (uint32_t x = 0; x < COLS; ++x)
                caret |= (row.cells[x].attrs & RENDER_ATTR_CURSOR) != 0;
            uint64_t target = cases[c].action == VIEWPORT_LEFT ? end - 1 : cases[c].from_target ? 0 : n;
            if (a.selection.caret != target || a.top.hscroll_cols != cases[c].want || !caret) {
                fprintf(stderr, "home: %s: caret %llu %s, offset %llu, wanted %llu\n", cases[c].name,
                        PH_U(a.selection.caret), caret ? "seen" : "off screen", PH_U(a.top.hscroll_cols),
                        PH_U(cases[c].want));
                assert(false);
            }
            layout_cancel(l);
        }
        piece_snapshot_release(s);
        piece_close(tree);
    }
}

enum { PAST_COLS = 24, PAST_ROWS = 9 };
typedef struct answers {
    uint64_t byte[PAST_ROWS * 2][PAST_COLS * 2];
    signed char trailing[PAST_ROWS * 2][PAST_COLS * 2]; /* -1: no target */
} answers;

/* What every quarter of every cell answers, also beyond the picture. */
static void ask_all(const layout_view *v, answers *a)
{
    memset(a, 0, sizeof *a);
    for (int64_t y = 0; y < PAST_ROWS * 2; ++y)
        for (int64_t x = 0; x < PAST_COLS * 2; ++x) {
            bool trailing = false, hit = layout_hit_at(v, v->key, x * RENDER_Q8_ONE / 2,
                                                       y * TEST_ROW_Q8 / 2, &a->byte[y][x], &trailing);
            a->trailing[y][x] = hit ? trailing : -1;
        }
}

/* The picture before the displayed one answers as it did when it was
 * displayed, through edits, scrolls and sizes, until it is replaced. */
static void past_pictures(layout *l, piece_reserve *r)
{
    static const char *const put[] = {"", "x", "\n", "\t", "two words", "\xe7\x95\x8c", "e\xcc\x81", "\r\n\n"};
    static const uint8_t text[] = "one two\tthree\n\n\xe7\x95\x8c wide and long enough to be broken\nfour\nfive\nsix\n";
    static answers shown[2], again;
    uint32_t seed = 5;
    piece_tree *tree = copy_text(r, text, sizeof text - 1);
    layout_input in = review_input(NULL, PAST_COLS, PAST_ROWS, false);
    in.intent.key.buffer = 90;
    layout_view v[3] = {0};
    for (unsigned i = 0; i < 400; ++i) {
        seed = seed * 1664525u + 1013904223u;
        uint32_t n = seed >> 8, length;
        piece_snapshot *s = take(tree);
        length = (uint32_t)piece_length(piece_snapshot_view(s));
        in.intent.action = VIEWPORT_RESTORE;
        in.update = LAYOUT_DECORATE;
        switch (i ? n % 4 : 3) {
        case 0: case 1: {
            const char *bytes = put[n / 4 % (sizeof put / sizeof *put)];
            uint64_t off = n / 32 % (length + 1), del = n / 1024 % 5;
            del = del < length - off ? del : length - off;
            piece_snapshot_release(s);
            assert(piece_replace(tree, off, del, (const uint8_t *)bytes, strlen(bytes)) == PIECE_OK);
            s = take(tree);
            in.intent.origin.top.byte = viewport_rebase(in.intent.origin.top.byte, off, del, strlen(bytes), false);
            in.intent.selection.caret = in.intent.selection.mark = off;
            ++in.intent.key.text;
            in.change = (edit_change){off, del, strlen(bytes), in.change.revision + 1};
            in.update = LAYOUT_EDIT;
            break;
        }
        case 2:
            in.intent.action = VIEWPORT_SCROLL_Q8;
            in.intent.pixels_q8 = (int64_t)(n / 4 % (6 * TEST_ROW_Q8)) - 3 * TEST_ROW_Q8;
            break;
        case 3: {
            uint32_t cols = 4 + n / 4 % (PAST_COLS - 3), rows = 1 + n / 128 % PAST_ROWS;
            bool wrap = n / 2048 % 2;
            in.geometry = review_input(s, cols, rows, wrap).geometry;
            in.intent.origin.wrap = wrap;
            ++in.intent.key.geometry;
            in.update = i ? LAYOUT_REFLOW : LAYOUT_BIND;
            break;
        }
        }
        in.source.snapshot = s;
        ++in.intent.serial;
        viewport_answer a;
        assert(layout_begin(l, &in) == LAYOUT_READY);
        for (unsigned part = 0; part < 6 && layout_step(l, 40, &a, &v[2]) == LAYOUT_MORE; ++part) {
            ask_all(&v[0], &again);
            assert(!i || memcmp(&again, &shown[0], sizeof again) == 0);
            ask_all(&v[1], &again);
            assert(i < 2 || memcmp(&again, &shown[1], sizeof again) == 0);
        }
        finish(l, UTF8_GRAPHEME_BUDGET, &a, &v[2]);
        assert(layout_present(l, &v[2]));
        piece_snapshot_release(s);
        in.intent.origin.top = a.top;
        uint64_t byte;
        bool trailing;
        layout_row row;
        assert(!layout_hit_at(&v[1], v[1].key, 0, 0, &byte, &trailing) && !layout_row_at(&v[1], 0, &row));
        v[1] = v[0];
        shown[1] = shown[0];
        v[0] = v[2];
        ask_all(&v[0], &shown[0]);
        ask_all(&v[1], &again);
        assert(!i || memcmp(&again, &shown[1], sizeof again) == 0);
    }
    piece_close(tree);
}

int main(int argc, char **argv)
{
    base_arena arena;
    work_pool reader;
    piece_reserve *reserve;
    layout *l;
    assert(base_arena_init(&arena, (size_t)VIEWPORT_DISPLAY_MAX * 192) == 0);
    assert(work_pool_init(&reader, 1, 0) == 0);
    assert(piece_reserve_create(&reserve) == PIECE_OK);
    assert(layout_open(&arena, (layout_limits){41, 80, UTF8_GRAPHEME_BUDGET}, &reader, &l)
           == LAYOUT_READY);
    if (argc > 1) {
        if (strcmp(argv[1], "M1") == 0) eof_visibility(l, reserve);
        else if (strcmp(argv[1], "M2") == 0) empty_first_line(l, reserve);
        else if (strcmp(argv[1], "M3") == 0) backward_cost(l, reserve);
        else if (strcmp(argv[1], "M4") == 0) wrap_motion_cost(l, reserve);
        else if (strcmp(argv[1], "M5") == 0) paste_reveal(l, reserve);
        else if (strcmp(argv[1], "M6") == 0) {
            long_clip_typing(l, reserve);
            clip_grid_proof(l, reserve);
        }
        else if (strcmp(argv[1], "M7") == 0) relabel_follow(l, reserve);
        else if (strcmp(argv[1], "PAST") == 0) past_pictures(l, reserve);
        else if (strcmp(argv[1], "HOME") == 0) home_uncovers(l, reserve);
        else if (strcmp(argv[1], "E11") == 0) {
            reader_wait_case(l, reserve, &reader, RESUME_READ);
            late_rank(l, reserve);
            reader_wait_case(l, reserve, &reader, SUPERSEDE_READ);
            reader_wait_case(l, reserve, &reader, CLOSE_READ);
        }
        else assert(false);
        goto done;
    }
    eof_visibility(l, reserve);
    empty_first_line(l, reserve);
    backward_cost(l, reserve);
    wrap_motion_cost(l, reserve);
    paste_reveal(l, reserve);
    long_clip_typing(l, reserve);
    clip_grid_proof(l, reserve);
    relabel_gutter(l, reserve);
    relabel_follow(l, reserve);
    home_uncovers(l, reserve);
    past_pictures(l, reserve);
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
    motion_matrix(l, reserve);
    repair_cases(l, reserve);
    paint_cases(l, reserve);
    return_at_bottom(l, reserve, 0);
    return_at_bottom(l, reserve, 2);
    return_at_bottom(l, reserve, 8);
    cold_page_and_partial_hit(l, reserve);
    clip_prefix_determinism(l, reserve);
    partial_eof(l, reserve);
    late_rank(l, reserve);
    reader_wait_case(l, reserve, &reader, RESUME_READ);
    reader_wait_case(l, reserve, &reader, SUPERSEDE_READ);
    dense_eof(l, reserve);
    bounded_follow(l, reserve);
    publication_cases(l, reserve, &reader);
done:
    assert(layout_close(l) == LAYOUT_READY);
    piece_reserve_destroy(reserve);
    base_arena_free(&arena);
    work_pool_shutdown(&reader);
    puts("layout_test: flat oracle ok");
    return 0;
}
