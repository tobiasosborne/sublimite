#include "../tests/support/app_paint_fixture.h"

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    if (!size) return 0;
    enum { MODEL = 24, COLS = MODEL + 5 + 2, ROWS = 5 };
    /* Up to MODEL edit commands and 24 model bytes fit inside the clip with
     * the digit gutter and room for both EOL and a past-EOL point. */
    ap_fixture f;
    ap_open(&f, COLS, ROWS, 4, "a");
    ap_submit(&f);
    char text[MODEL + 1] = "a";
    size_t n = 1;
    for (size_t i = 0; i < size && i < MODEL; ++i) {
        uint8_t op = data[i];
        size_t at = (op >> 2) % (n + 1);
        uint64_t caret = at;
        if ((op & 3) == 0 && n < MODEL) {
            char insert[2] = {(char)('a' + (op >> 2) % 26), 0};
            memmove(text + at + 1, text + at, n - at + 1);
            text[at] = insert[0];
            ++n;
            caret = at + 1;
            ap_replace(&f, at, 0, insert, caret);
        } else if ((op & 3) == 1 && at < n) {
            memmove(text + at, text + at + 1, n - at);
            --n;
            ap_replace(&f, at, 1, "", caret);
        } else {
            ++f.frame.intent.serial;
            f.frame.intent.selection.caret = f.frame.intent.selection.mark = caret;
        }
        f.frame.input_first = f.frame.input_last = i + 1;
        app_paint_result r = ap_submit(&f);
        assert(r.answer.selection.caret == caret);
        render_counters counts;
        render_stats(f.render, &counts);
        assert(counts.stamp.input_last == i + 1 && counts.stamp.text == f.frame.intent.key.text);
        for (size_t col = 0; col <= n + 1; ++col) {
            int64_t x = (int64_t)(col + 5) * f.binding.cell_width * RENDER_Q8_ONE;
            int64_t y = (int64_t)f.binding.cell_height * RENDER_Q8_ONE;
            app_paint_hit h = app_paint_hit_at(f.paint, x, y);
            assert(h.kind == APP_PAINT_TEXT && h.byte == (col < n ? col : n));
            assert(h.lo == h.byte && h.hi == (col < n ? col + 1 : n));
            if (col < n) {
                assert(piece_byte_at(piece_snapshot_view(f.snapshot), col) == (uint8_t)text[col]);
            }
        }
    }
    ap_close(&f);
    return 0;
}
