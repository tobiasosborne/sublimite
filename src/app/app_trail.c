#include "app/app_trail.h"

#include <string.h>

/* (G) An insertion is searched for a line end this far (P: 4 pages). */
#define SCAN_BYTES 16384u

/* The second edits what the first left. */
static app_trail_edit both(app_trail_edit a, app_trail_edit b)
{
    uint64_t off = a.off < b.off ? a.off : b.off;
    uint64_t a_end = a.off + a.new_len, b_end = b.off + b.old_len;
    uint64_t end = a_end > b_end ? a_end : b_end;       /* between the two */
    return (app_trail_edit){ .off = off, .old_len = end - a.new_len + a.old_len - off,
                             .new_len = end - b.old_len + b.new_len - off, .text = b.text,
                             .breaks = a.breaks || b.breaks };
}

static bool has_line_end(const piece_view *v, uint64_t off, uint64_t len)
{
    if (len > SCAN_BYTES) return true;
    piece_iter it;
    piece_iter_init(&it, v, off);
    while (len > 0) {
        const uint8_t *p;
        size_t n = piece_iter_next(&it, &p);
        if (n > len) n = (size_t)len;
        if (memchr(p, '\n', n)) return true;
        len -= n;
    }
    return false;
}

void app_trail_clear(app_trail *t) { t->first = t->count = 0; }

void app_trail_add(app_trail *t, const edit_change *c, const piece_view *after, uint64_t text)
{
    if (t->count == APP_TRAIL_CAP) {
        unsigned second = (t->first + 1u) % APP_TRAIL_CAP;
        t->edits[second] = both(t->edits[t->first], t->edits[second]);
        t->first = second;
        t->count--;
    }
    t->length = piece_length(after);
    t->edits[(t->first + t->count++) % APP_TRAIL_CAP] = (app_trail_edit){ .off = c->off,
        .old_len = c->old_len, .new_len = c->new_len, .text = text,
        .breaks = has_line_end(after, c->off, c->new_len) };
}

static bool goes_behind(const app_trail_edit *e, app_trail_hold hold)
{
    switch (hold) {
    case APP_TRAIL_NEXT: return true;
    case APP_TRAIL_PREVIOUS: return false;
    case APP_TRAIL_LINE_END: return !e->breaks;
    case APP_TRAIL_LINE_START: return e->breaks;
    }
    return false;
}

uint64_t app_trail_follow(const app_trail *t, uint64_t text, uint64_t byte, app_trail_hold hold)
{
    for (unsigned i = 0; i < t->count; i++) {
        const app_trail_edit *e = &t->edits[(t->first + i) % APP_TRAIL_CAP];
        if (e->text > text) byte = viewport_rebase(byte, e->off, e->old_len, e->new_len, goes_behind(e, hold));
    }
    return t->count && byte > t->length ? t->length : byte;
}
