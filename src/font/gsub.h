#ifndef FONT_GSUB_H
#define FONT_GSUB_H
#include "font/font.h"

/* Unicode 15.1's longest RGI emoji ZWJ sequence has ten scalars. The
 * enabled-lookup limit is the donor's four times Noto's four lookups. */
enum { FONT_GSUB_MAX_GLYPHS = 10, FONT_GSUB_MAX_LOOKUPS = 16 };

typedef struct font_gsub {
    const uint8_t *table;
    uint32_t len, lookup_list;
    uint16_t lookup_count, lookups[FONT_GSUB_MAX_LOOKUPS];
    uint8_t count;
} font_gsub;

bool font_gsub_parse(font_gsub *, font_bytes, work_ctx *);
int font_gsub_apply(const font_gsub *, uint16_t *glyphs, size_t *n,
                    const uint16_t *skip, size_t nskip, size_t *visits);
#endif
