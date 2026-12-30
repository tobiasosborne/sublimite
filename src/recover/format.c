#include "recover/private.h"

#include <string.h>

static void le32(uint8_t *p, uint32_t v)
{
    for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i));
}
static void le64(uint8_t *p, uint64_t v)
{
    for (int i = 0; i < 8; i++) p[i] = (uint8_t)(v >> (8 * i));
}
static uint32_t rd32(const uint8_t *p)
{
    uint32_t v = 0;
    for (int i = 0; i < 4; i++) v |= (uint32_t)p[i] << (8 * i);
    return v;
}
static uint64_t rd64(const uint8_t *p)
{
    return rd32(p) | (uint64_t)rd32(p + 4) << 32;
}

/* ---- writing --------------------------------------------------------------- */

static void crc_catch_up(rec_sink *s)
{
    s->crc = file_crc32c(s->crc, s->buf + s->crc_from, s->n - s->crc_from);
    s->crc_from = s->n;
}

void rec_flush(rec_sink *s)
{
    crc_catch_up(s);
    size_t at = 0;
    while (at < s->n && s->err == OS_OK) {
        size_t done = 0;
        s->err = os_file_pwrite(s->fd, s->buf + at, s->n - at, s->at, &done);
        if (s->err == OS_OK && done == 0) s->err = OS_E_IO;
        at += done;
        s->at += done;
    }
    s->n = s->crc_from = 0;
}

static void put(rec_sink *s, const void *bytes, size_t n)
{
    const uint8_t *p = bytes;
    while (n > 0 && !s->full && s->err == OS_OK) {
        size_t room = s->cap - s->n, take = n < room ? n : room;
        if (take < n && s->fd == NULL) { s->full = true; return; }
        memcpy(s->buf + s->n, p, take);
        s->n += take;
        p += take;
        n -= take;
        if (s->n == s->cap && s->fd != NULL) rec_flush(s);
    }
}
static void put32(rec_sink *s, uint32_t v) { uint8_t b[4]; le32(b, v); put(s, b, sizeof b); }
static void put64(rec_sink *s, uint64_t v) { uint8_t b[8]; le64(b, v); put(s, b, sizeof b); }

static void begin(rec_sink *s, uint32_t type, uint64_t payload)
{
    s->crc = 0;
    s->crc_from = s->n;
    put64(s, payload);
    put32(s, type);
}
static void end(rec_sink *s)
{
    crc_catch_up(s);
    put32(s, s->crc);
}

static void put_identity(rec_sink *s, const recover_identity *id)
{
    put32(s, (uint32_t)id->kind);
    put64(s, id->size);
    put64(s, id->index[0]);
    put64(s, id->index[1]);
    put64(s, (uint64_t)id->mtime_ns);
}

void rec_put_header(rec_sink *s, const recover_base *base, int64_t time_ns)
{
    size_t len = strlen(base->path);
    begin(s, REC_HEADER, REC_HEADER_FIXED + len);
    put32(s, REC_VERSION);
    put_identity(s, &base->id);
    put64(s, (uint64_t)time_ns);
    put(s, base->path, len);
    end(s);
}

void rec_put_saved(rec_sink *s, uint64_t k, const recover_identity *id, const char *path)
{
    size_t len = strlen(path);
    begin(s, REC_SAVED, REC_SAVED_FIXED + len);
    put64(s, k);
    put_identity(s, id);
    put(s, path, len);
    end(s);
}

/* The next run of v[*at, stop): a range of BASE, or literal bytes. Without
 * ranges everything is one literal run. */
static piece_span next_run(piece_iter *it, uint64_t at, uint64_t stop, bool ranges)
{
    piece_span run = {PIECE_SPAN_ADD, stop - at};
    bool more = !ranges || piece_iter_next_span(it, stop, &run, NULL);
    ASSERT(more);
    return run;
}

/* The payload of the runs of v[off, off + n), and the literal bytes in them.
 * Stops counting once it is above `most`. */
static uint64_t runs_size(const piece_view *v, uint64_t off, uint64_t n, bool ranges,
                          uint64_t most, uint64_t *literal)
{
    uint64_t size = 0, at = off, stop = off + n;
    piece_iter it;
    piece_iter_init(&it, v, off);
    *literal = 0;
    while (at < stop && size <= most) {
        piece_span run = next_run(&it, at, stop, ranges);
        bool add = (run.src & PIECE_SPAN_ADD) != 0;
        size += 8 + (add ? run.len : 8);
        *literal += add ? run.len : 0;
        at += run.len;
    }
    return size;
}

uint64_t rec_literal(const piece_view *v, bool ranges)
{
    uint64_t literal;
    (void)runs_size(v, 0, piece_length(v), ranges, UINT64_MAX, &literal);
    return literal;
}

static void put_runs(rec_sink *s, const piece_view *v, uint64_t off, uint64_t n, bool ranges)
{
    uint64_t at = off, stop = off + n;
    piece_iter spans, text;
    piece_iter_init(&spans, v, off);
    while (at < stop && !s->full && s->err == OS_OK) {
        piece_span run = next_run(&spans, at, stop, ranges);
        at += run.len;
        if ((run.src & PIECE_SPAN_ADD) == 0) {
            put64(s, RUN_BASE | run.len);
            put64(s, run.src);
            continue;
        }
        put64(s, run.len);
        piece_iter_init(&text, v, at - run.len);
        for (uint64_t left = run.len; left > 0 && !s->full && s->err == OS_OK;) {
            const uint8_t *p;
            size_t got = piece_iter_next(&text, &p);
            if (got > left) got = (size_t)left;
            put(s, p, got);
            left -= got;
        }
    }
}

/* With no fd the most a record can take is known before a byte is copied. */
static bool fits(rec_sink *s, uint64_t payload)
{
    if (s->fd == NULL && payload > s->cap) s->full = true;
    return !s->full;
}

void rec_put_text(rec_sink *s, const piece_view *v, bool ranges, uint64_t base_size)
{
    if (v == NULL) {
        begin(s, REC_TEXT, base_size > 0 ? 16 : 0);
        if (base_size > 0) { put64(s, RUN_BASE | base_size); put64(s, 0); }
    } else {
        uint64_t n = piece_length(v), literal;
        uint64_t size = runs_size(v, 0, n, ranges, s->fd == NULL ? s->cap : UINT64_MAX, &literal);
        if (!fits(s, size)) return;
        begin(s, REC_TEXT, size);
        put_runs(s, v, 0, n, ranges);
    }
    end(s);
}

void rec_put_edit(rec_sink *s, recover_span e, uint64_t caret, const piece_view *now, bool ranges)
{
    uint64_t literal;
    uint64_t size = runs_size(now, e.off, e.new_len, ranges, s->fd == NULL ? s->cap : UINT64_MAX,
                              &literal);
    if (!fits(s, size)) return;
    begin(s, REC_EDIT, REC_EDIT_FIXED + size);
    put64(s, e.off);
    put64(s, e.old_len);
    put64(s, caret);
    put_runs(s, now, e.off, e.new_len, ranges);
    end(s);
}

/* ---- reading --------------------------------------------------------------- */

bool rec_next(const uint8_t *b, uint64_t end, uint64_t *at, rec *out)
{
    uint64_t left = end - *at;
    if (left < REC_FRAME) return false;
    const uint8_t *p = b + *at;
    uint64_t n = rd64(p);
    if (n > left - REC_FRAME) return false;
    if (file_crc32c(0, p, (size_t)(REC_HEAD + n)) != rd32(p + REC_HEAD + n)) return false;
    *out = (rec){rd32(p + 8), p + REC_HEAD, n};
    *at += REC_FRAME + n;
    return true;
}

static bool read_identity(const uint8_t *p, recover_identity *id)
{
    uint32_t kind = rd32(p);
    if (kind > RECOVER_ID_INODE) return false;
    *id = (recover_identity){(recover_identity_kind)kind, rd64(p + 4),
                             {rd64(p + 12), rd64(p + 20)}, (int64_t)rd64(p + 28)};
    return id->size <= PIECE_MAX_LENGTH;
}

static bool read_path(const uint8_t *p, uint64_t n, char out[OS_PATH_MAX])
{
    if (n >= OS_PATH_MAX || (n > 0 && memchr(p, 0, (size_t)n) != NULL)) return false;
    if (n > 0) memcpy(out, p, (size_t)n);
    out[n] = '\0';
    return n == 0 || out[0] == '/';
}

bool rec_saved(const rec *r, uint64_t *k, recover_identity *id, char path[OS_PATH_MAX])
{
    if (r->type != REC_SAVED || r->n <= REC_SAVED_FIXED) return false;
    *k = rd64(r->p);
    return read_identity(r->p + 8, id) && id->kind == RECOVER_ID_CONTENT &&
           read_path(r->p + REC_SAVED_FIXED, r->n - REC_SAVED_FIXED, path);
}

static bool read_header(const rec *r, recover_summary *out)
{
    if (r->type != REC_HEADER || r->n < REC_HEADER_FIXED || rd32(r->p) != REC_VERSION) return false;
    out->time_ns = (int64_t)rd64(r->p + 4 + REC_IDENTITY);
    return read_identity(r->p + 4, &out->base) &&
           read_path(r->p + REC_HEADER_FIXED, r->n - REC_HEADER_FIXED, out->path);
}

bool rec_apply(const rec *r, uint64_t base_size, uint64_t *len, uint64_t *caret, bool *ranged,
               piece_tree *t, piece_err *err)
{
    const uint8_t *p = r->p, *stop = p + r->n;
    uint64_t off = 0, old = *len, to = 0;
    if (r->type == REC_EDIT) {
        if (r->n < REC_EDIT_FIXED) return false;
        off = rd64(p);
        old = rd64(p + 8);
        to = rd64(p + 16);
        p += REC_EDIT_FIXED;
    } else if (r->type != REC_TEXT) {
        return false;
    }
    if (off > *len || old > *len - off) return false;
    uint64_t now = *len - old, at = off;
    if (t != NULL && (*err = piece_replace(t, off, old, NULL, 0)) != PIECE_OK) return false;
    while (p < stop) {
        if (stop - p < 8) return false;
        uint64_t n = rd64(p) & ~RUN_BASE;
        bool base = (rd64(p) & RUN_BASE) != 0;
        const uint8_t *bytes = p + 8;
        uint64_t body = base ? 8 : n;
        if (n == 0 || n > PIECE_MAX_LENGTH - now || body > (uint64_t)(stop - bytes)) return false;
        if (base) {
            piece_span run = {rd64(bytes), n};
            if (n > base_size || run.src > base_size - n) return false;
            *ranged = true;
            if (t != NULL) *err = piece_replace_spans(t, at, 0, &run, NULL, 1);
        } else if (t != NULL) {
            *err = piece_replace(t, at, 0, bytes, (size_t)n);
        }
        if (t != NULL && *err != PIECE_OK) return false;
        p = bytes + body;
        now += n;
        at += n;
    }
    if (to > now) return false;
    *len = now;
    *caret = to;
    return true;
}

/* What stands behind the last whole record is the beginning of one record that
 * a crash cut short, or it is damage. Zeros a file system put at the end say
 * nothing. */
static bool torn(const uint8_t *b, uint64_t at, uint64_t n)
{
    while (n > at && b[n - 1] == 0) n--;
    uint64_t left = n - at;
    if (left < REC_HEAD) return true;
    uint64_t len = rd64(b + at);
    uint32_t type = rd32(b + at + 8);
    if (type < REC_HEADER || type > REC_SAVED) return false;
    /* It ends at the last byte or behind it, and one write is no longer than
     * RECOVER_APPEND_MAX. */
    return len > left - REC_HEAD ? left <= RECOVER_APPEND_MAX
                                 : left - REC_HEAD - len <= 4;
}

bool recover_read(const uint8_t *bytes, uint64_t n, recover_summary *out)
{
    memset(out, 0, sizeof *out);
    uint64_t at = 0, last_ranged = 0, least_k = UINT64_MAX;
    rec r;
    bool sense = true; /* a whole record that says nonsense is no torn one */
    while (rec_next(bytes, n, &at, &r)) {
        uint64_t len = out->length, caret = out->caret, k;
        bool ranged = false;
        if (out->records == 0) {
            sense = read_header(&r, out);
        } else if (r.type == REC_SAVED) {
            recover_identity id;
            char path[OS_PATH_MAX];
            sense = out->records > 1 && rec_saved(&r, &k, &id, path) && k >= 1 &&
                    k < out->records && k >= last_ranged;
            if (sense && k < least_k) least_k = k;
        } else {
            sense = (r.type == REC_TEXT) == (out->records == 1) &&
                    rec_apply(&r, out->base.size, &len, &caret, &ranged, NULL, NULL) &&
                    !(ranged && out->records > least_k);
        }
        if (!sense) break;
        if (ranged) { last_ranged = out->records; out->needs_base = true; }
        out->length = len;
        out->caret = caret;
        out->records++;
        out->end = at;
    }
    out->damaged = !sense || !torn(bytes, out->end, n);
    return out->records >= 2;
}
