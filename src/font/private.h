#ifndef FONT_PRIVATE_H
#define FONT_PRIVATE_H

#include "font/font.h"
#include "os/os.h"
#include "../../vendor/stb_truetype.h"

enum { FONT_ASCII_FIRST = 0x20, FONT_ASCII_COUNT = 0x7e - 0x20 + 1 };

typedef struct font_face {
    stbtt_fontinfo info;
    font_bytes bytes, cmap, gsub;
    uint32_t index;
    float scale;
} font_face;

typedef struct font_draw_budget {
    size_t outlines, edges, visits;
} font_draw_budget;

struct font_family {
    font_sheet sheet;
    font_limits limits;
    font_face *faces;
    size_t count, bytes;
    font_sizing sizing;
};

font_rc font_face_validate(font_face *, font_bytes, uint32_t index, work_ctx *);
uint32_t font_face_glyph(const font_face *, uint32_t cp);

font_rc font_face_size(font_face *, uint32_t px, font_sizing);
font_rc font_face_cell(const font_face *, font_cell *);
font_rc font_face_draw(const font_face *, uint32_t gid, const font_cell *,
                       uint8_t *tile, size_t width, size_t stride, base_arena *,
                       font_draw_budget *, font_metric *);
font_rc font_load_file(base_arena *, font_bytes path, size_t byte_limit,
                       work_ctx *, font_bytes *);

typedef struct font_match {
    char path[OS_PATH_MAX];
    uint32_t index;
} font_match;

font_rc font_match_family(font_bytes name, work_ctx *, font_match *);
font_rc font_match_pattern(const char *pattern, font_bytes exact, work_ctx *, font_match *);
bool font_index(font_bytes decimal, uint32_t *);

#endif
