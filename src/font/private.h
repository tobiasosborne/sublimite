#ifndef FONT_PRIVATE_H
#define FONT_PRIVATE_H

#include "font/font.h"
#include "../../vendor/stb_truetype.h"

enum { FONT_ASCII_FIRST = 0x20, FONT_ASCII_COUNT = 0x7e - 0x20 + 1 };

typedef struct font_face {
    stbtt_fontinfo info;
    font_bytes bytes, cmap, gsub;
    uint32_t index;
    float scale;
} font_face;

font_rc font_face_validate(font_face *, font_bytes, uint32_t index, work_ctx *);
uint32_t font_face_glyph(const font_face *, uint32_t cp);

#endif
