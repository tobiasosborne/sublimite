/* The recovery file's format written a second time, from the comment in
 * recover.h alone and over plain arrays: what recover_test.c and
 * fuzz/recover_fuzz.c compare src/recover with. */
#ifndef RECOVER_MODEL_H
#define RECOVER_MODEL_H

#include "recover/recover.h"

#include <stdlib.h>
#include <string.h>

/* ---- records, byte by byte ------------------------------------------------- */

typedef struct blob { uint8_t *b; size_t n, cap; } blob;

static void blob_put(blob *o, const void *p, size_t n)
{
    if (o->b == NULL || o->n + n > o->cap) {
        o->cap = (o->n + n) * 2 + 16;
        o->b = realloc(o->b, o->cap);
        if (o->b == NULL) abort();
    }
    if (n > 0) memcpy(o->b + o->n, p, n);
    o->n += n;
}
static void blob_int(blob *o, uint64_t v, int width)
{
    for (int i = 0; i < width; i++, v /= 256) blob_put(o, &(uint8_t){(uint8_t)(v % 256)}, 1);
}
static uint64_t model_int(const uint8_t *p, int width)
{
    uint64_t v = 0;
    while (width > 0) v = v * 256 + p[--width];
    return v;
}
/* (P) CRC32C bit by bit: the reflected Castagnoli polynomial, RFC 3720 B.4. */
static uint32_t model_crc(const uint8_t *p, size_t n)
{
    uint32_t c = UINT32_MAX;
    for (size_t i = 0; i < n; i++) {
        c ^= p[i];
        for (int bit = 0; bit < 8; bit++) c = (c & 1) != 0 ? c >> 1 ^ 0x82f63b78u : c >> 1;
    }
    return ~c;
}

enum { M_HEADER = 1, M_TEXT, M_EDIT, M_SAVED };

static size_t rec_open(blob *o, uint32_t type)
{
    size_t at = o->n;
    blob_int(o, 0, 8);
    blob_int(o, type, 4);
    return at;
}
static void rec_close(blob *o, size_t at)
{
    uint64_t n = o->n - at - 12;
    for (int i = 0; i < 8; i++) o->b[at + (size_t)i] = (uint8_t)(n >> (8 * i));
    blob_int(o, model_crc(o->b + at, o->n - at), 4);
}
static void blob_id(blob *o, const recover_identity *id)
{
    blob_int(o, (uint64_t)id->kind, 4);
    blob_int(o, id->size, 8);
    blob_int(o, id->index[0], 8);
    blob_int(o, id->index[1], 8);
    blob_int(o, (uint64_t)id->mtime_ns, 8);
}
static void blob_header(blob *o, const recover_identity *id, int64_t time_ns, const char *path)
{
    size_t at = rec_open(o, M_HEADER);
    blob_int(o, 1, 4);
    blob_id(o, id);
    blob_int(o, (uint64_t)time_ns, 8);
    blob_put(o, path, strlen(path));
    rec_close(o, at);
}
static void blob_saved(blob *o, uint64_t k, const recover_identity *id, const char *path)
{
    size_t at = rec_open(o, M_SAVED);
    blob_int(o, k, 8);
    blob_id(o, id);
    blob_put(o, path, strlen(path));
    rec_close(o, at);
}
static void run_bytes(blob *o, const void *p, size_t n) { blob_int(o, n, 8); blob_put(o, p, n); }
static void run_base(blob *o, uint64_t off, uint64_t n)
{
    blob_int(o, n | UINT64_C(1) << 63, 8);
    blob_int(o, off, 8);
}
static size_t edit_open(blob *o, uint64_t off, uint64_t old, uint64_t caret)
{
    size_t at = rec_open(o, M_EDIT);
    blob_int(o, off, 8);
    blob_int(o, old, 8);
    blob_int(o, caret, 8);
    return at;
}

/* ---- the reader --------------------------------------------------------------- */

typedef struct model_run { const uint8_t *literal; uint64_t off, len; } model_run; /* literal NULL: BASE */
typedef struct model_text { model_run *run; size_t n, cap; uint64_t length; } model_text;

static void text_insert(model_text *t, size_t at, model_run r)
{
    if (t->n == t->cap) {
        t->cap = t->cap * 2 + 8;
        t->run = realloc(t->run, t->cap * sizeof *t->run);
        if (t->run == NULL) abort();
    }
    memmove(t->run + at + 1, t->run + at, (t->n - at) * sizeof *t->run);
    t->run[at] = r;
    t->n++;
    t->length += r.len;
}
/* The index of the run that starts at off, after cutting the one around it. */
static size_t text_cut(model_text *t, uint64_t off)
{
    size_t i = 0;
    for (; i < t->n && off >= t->run[i].len; i++) off -= t->run[i].len;
    if (off == 0) return i;
    model_run rest = t->run[i];
    rest.len -= off;
    rest.off += off;
    if (rest.literal != NULL) rest.literal += off;
    t->run[i].len = off;
    t->length -= rest.len;
    text_insert(t, i + 1, rest);
    return i + 1;
}
static void text_drop(model_text *t, uint64_t off, uint64_t len)
{
    size_t from = text_cut(t, off), to = text_cut(t, off + len);
    if (t->n > to) memmove(t->run + from, t->run + to, (t->n - to) * sizeof *t->run);
    t->n -= to - from;
    t->length -= len;
}

typedef struct model {
    bool readable, damaged, needs_base;
    uint64_t records, end, caret;
    recover_identity base;
    int64_t time_ns;
    const uint8_t *path;
    size_t path_n;
    model_text text;
} model;

static bool model_id(const uint8_t *p, recover_identity *id)
{
    uint64_t kind = model_int(p, 4);
    if (kind > 2 || model_int(p + 4, 8) > UINT64_C(1) << 60) return false;
    *id = (recover_identity){(recover_identity_kind)kind, model_int(p + 4, 8),
                             {model_int(p + 12, 8), model_int(p + 20, 8)},
                             (int64_t)model_int(p + 28, 8)};
    return true;
}
static bool model_path(const uint8_t *p, uint64_t n)
{
    for (uint64_t i = 0; i < n; i++) if (p[i] == 0) return false;
    return n < OS_PATH_MAX && (n == 0 || p[0] == '/');
}

/* The runs in p[0, n) put into t at off. */
static bool model_runs(model_text *t, uint64_t off, const uint8_t *p, uint64_t n, uint64_t base,
                       bool *ranged)
{
    while (n > 0) {
        if (n < 8) return false;
        uint64_t word = model_int(p, 8), len = word % (UINT64_C(1) << 63);
        model_run r = {NULL, 0, len};
        if (len == 0 || len > (UINT64_C(1) << 60) || t->length + len > (UINT64_C(1) << 60)) return false;
        p += 8;
        n -= 8;
        if (word >> 63 == 1) {
            if (n < 8) return false;
            r.off = model_int(p, 8);
            if (r.off > base || len > base - r.off) return false;
            *ranged = true;
            p += 8;
            n -= 8;
        } else {
            if (len > n) return false;
            r.literal = p;
            p += len;
            n -= len;
        }
        text_insert(t, text_cut(t, off), r);
        off += len;
    }
    return true;
}

static bool model_edit(model *m, const uint8_t *p, uint64_t n, bool *ranged)
{
    if (n < 24) return false;
    uint64_t off = model_int(p, 8), old = model_int(p + 8, 8), caret = model_int(p + 16, 8);
    if (off > m->text.length || old > m->text.length - off) return false;
    text_drop(&m->text, off, old);
    if (!model_runs(&m->text, off, p + 24, n - 24, m->base.size, ranged) || caret > m->text.length)
        return false;
    m->caret = caret;
    return true;
}

/* An unfinished last write, as against damage: see recover.h, `damaged`. */
static bool model_torn(const uint8_t *b, size_t n)
{
    while (n > 0 && b[n - 1] == 0) n--;
    if (n < 12) return true;
    uint64_t len = model_int(b, 8), type = model_int(b + 8, 4);
    if (type < M_HEADER || type > M_SAVED) return false;
    if (len <= n - 12) return n - 12 - len <= 4; /* cut inside the CRC */
    return n <= RECOVER_APPEND_MAX;
}

static void model_free(model *m) { free(m->text.run); memset(m, 0, sizeof *m); }

static void model_read(const uint8_t *b, size_t n, model *m)
{
    uint64_t ranged_at = 0, saved_k = UINT64_MAX;
    bool nonsense = false;
    memset(m, 0, sizeof *m);
    while (!nonsense) {
        const uint8_t *r = b + m->end;
        size_t left = n - (size_t)m->end;
        if (left < 16 || model_int(r, 8) > left - 16) break;
        uint64_t len = model_int(r, 8), type = model_int(r + 8, 4);
        if (model_crc(r, 12 + (size_t)len) != model_int(r + 12 + len, 4)) break;
        const uint8_t *p = r + 12;
        bool ranged = false, ok = false;
        model_run *before = malloc((m->text.n + 1) * sizeof *before);
        const model_text old = m->text;
        const uint64_t caret = m->caret;
        if (before == NULL) abort();
        if (old.n > 0) memcpy(before, old.run, old.n * sizeof *before);
        if (m->records == 0) {
            ok = type == M_HEADER && len >= 48 && model_int(p, 4) == 1 && model_id(p + 4, &m->base) &&
                 model_path(p + 48, len - 48);
            if (ok) {
                m->time_ns = (int64_t)model_int(p + 40, 8);
                m->path = p + 48;
                m->path_n = (size_t)len - 48;
            }
        } else if (m->records == 1) {
            ok = type == M_TEXT && model_runs(&m->text, 0, p, len, m->base.size, &ranged);
        } else if (type == M_EDIT) {
            ok = model_edit(m, p, len, &ranged) && !(ranged && saved_k < m->records);
        } else if (type == M_SAVED) {
            recover_identity id;
            uint64_t k = len > 44 ? model_int(p, 8) : 0;
            ok = k >= 1 && k < m->records && k >= ranged_at && model_id(p + 8, &id) &&
                 id.kind == RECOVER_ID_CONTENT && model_path(p + 44, len - 44);
            if (ok && k < saved_k) saved_k = k;
        }
        if (ok) {
            if (ranged) { ranged_at = m->records; m->needs_base = true; }
            m->records++;
            m->end += 16 + len;
        } else {
            nonsense = true;
            m->caret = caret;
            m->text.n = old.n;
            m->text.length = old.length;
            if (old.n > 0) memcpy(m->text.run, before, old.n * sizeof *before);
        }
        free(before);
    }
    m->damaged = nonsense || !model_torn(b + m->end, n - (size_t)m->end);
    m->readable = m->records >= 2;
}

/* The text as bytes, given BASE's. out has room for m->text.length. */
static void model_bytes(const model_text *t, const uint8_t *base, uint8_t *out)
{
    for (size_t i = 0; i < t->n; i++) {
        memcpy(out, t->run[i].literal != NULL ? t->run[i].literal : base + t->run[i].off, (size_t)t->run[i].len);
        out += t->run[i].len;
    }
}

#endif
