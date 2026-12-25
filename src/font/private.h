#ifndef FONT_PRIVATE_H
#define FONT_PRIVATE_H

#include "font/font.h"
#include "font/gsub.h"
#include "os/os.h"
#include "font/stb_truetype.h"

enum { FONT_ASCII_FIRST = 0x20, FONT_ASCII_COUNT = 0x7e - 0x20 + 1 };

typedef struct font_face {
    stbtt_fontinfo info;
    font_bytes bytes, cmap;
    font_gsub gsub;
    bool color, emoji;
    uint32_t index;
    float scale;
} font_face;

typedef struct font_draw_budget {
    size_t outlines, edges, visits;
} font_draw_budget;

/* Every character some font of the system has, from one question to
 * fontconfig (v2-cac). It only spares questions about characters no font has;
 * fc-match alone chooses a font. UNREADABLE says nothing about any character. */
typedef enum { FONT_COVERAGE_UNASKED, FONT_COVERAGE_KNOWN, FONT_COVERAGE_UNREADABLE } font_coverage_state;
typedef struct font_coverage {
    font_coverage_state state;
    uint8_t any[0x110000 / 8]; /* one bit for each code point; read only when KNOWN */
} font_coverage;

typedef struct font_bank {
    base_arena *arena;
    const font_family *latest; /* only the serialized BULK writer reads this */
    font_coverage coverage;    /* the same writer's */
} font_bank;

struct font_family {
    font_bank *bank;
    font_sheet sheet;
    font_limits limits;
    font_face *faces;
    size_t count, bytes;
    font_sizing sizing;
};

font_rc font_face_validate(font_face *, font_bytes, uint32_t index, work_ctx *);
uint32_t font_face_glyph(const font_face *, uint32_t cp);
font_rc font_face_text_glyph(const font_face *, uint32_t cp, size_t *visits, uint32_t *gid);

font_rc font_face_size(font_face *, uint32_t px, font_sizing);
font_rc font_face_cell(const font_face *, font_cell *);
font_rc font_face_draw(const font_face *, uint32_t gid, const font_cell *,
                       uint8_t *tile, size_t width, size_t stride, base_arena *,
                       font_draw_budget *, font_metric *);

typedef struct font_match {
    char path[OS_PATH_MAX];
    uint32_t index;
} font_match;

font_rc font_match_family(font_bytes name, work_ctx *, font_match *);
/* OK with the state set, or CANCELLED with it left UNASKED. */
font_rc font_ask_coverage(font_coverage *, work_ctx *);
font_rc font_match_scalar(uint32_t cp, font_presentation, work_ctx *, font_match *);
bool font_index(font_bytes decimal, uint32_t *);

typedef struct font_art {
    const font_face *face;
    uint32_t gid, cp;
} font_art;

typedef struct font_plan {
    font_art glyphs[FONT_KEY_MAX_BYTES];
    size_t count;
    uint32_t query;
} font_plan;

font_rc font_plan_key(const font_family *, font_key, size_t *visits, font_plan *);

#endif
