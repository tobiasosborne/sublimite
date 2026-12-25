#include "font/font.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>

int main(void)
{
    FILE *source = fopen("vendor/DejaVuSansMono.ttf", "rb");
    if (!source) {
        perror("font_bootstrap_test: vendor/DejaVuSansMono.ttf");
        return 1;
    }
    font_bytes bytes = font_embedded_data();
    for (size_t i = 0; i < bytes.len; ++i)
        assert(fgetc(source) == bytes.data[i]);
    assert(fgetc(source) == EOF && !ferror(source));
    assert(fclose(source) == 0);

    const uint32_t sizes[] = {15, 30}; /* The two signed bakes. */
    for (size_t i = 0; i < sizeof sizes / sizeof *sizes; ++i) {
        const font_sheet *sheet = font_bootstrap(sizes[i]);
        assert(sheet && sheet->px == sizes[i]);
        assert(sheet->cell.ascent + sheet->cell.descent == sheet->cell.height);
        assert(sheet->stride == (0x7eu - 0x20u + 1u) * sheet->cell.width);
        assert(sheet->r8.len == sheet->stride * sheet->cell.height);
        for (size_t span = 1; span <= 2; ++span) {
            font_bytes mark = sheet->marker_r8[span - 1];
            size_t row = span * sheet->cell.width;
            assert(mark.len == row * sheet->cell.height);
            bool ink = false;
            for (size_t y = 0; y < sheet->cell.height; ++y) {
                for (size_t x = 0; x < row; ++x) {
                    uint8_t expect = x < sheet->cell.width ?
                        sheet->r8.data[y * sheet->stride + ('?' - ' ') * sheet->cell.width + x] : 0;
                    assert(mark.data[y * row + x] == expect);
                    ink |= expect != 0;
                }
            }
            assert(ink);
        }
    }
    assert(!font_bootstrap(16)); /* One pixel away from the smaller bake. */
    puts("font_bootstrap: pinned extent and both visible marker spans");
}
