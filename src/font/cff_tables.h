/* CFF INDEX, DICT and FDSelect validation, before stb reads the tables
 * unchecked. */
typedef struct cff_view {
    const unsigned char *d;
    uint64_t n, remaining;
    work_ctx *worker;
} cff_view;
#define CFF_MAX_LEN UINT64_C(0x1fffffff)

static bool cff_pay(cff_view *c, uint64_t bytes)
{
    if (bytes > c->remaining || (c->worker && work_should_stop(c->worker))) return false;
    c->remaining -= bytes;
    return true;
}

static uint64_t cff_rdn(const cff_view *c, uint64_t o, uint32_t n)
{
    uint64_t v = 0;
    for (uint32_t i = 0; i < n; i++) v = v << 8 | c->d[o + i];
    return v;
}

/* Validate an INDEX at pos: header, monotone offsets from 1, data inside the table. */
static int cff_index(cff_view *c, uint64_t pos, uint64_t *end, uint32_t *count)
{
    if (!in_buf(c->n, pos, 2)) return 0;
    uint32_t cnt = rd16(c->d, pos);
    *count = cnt;
    if (cnt == 0) { *end = pos + 2; return 1; }
    if (!in_buf(c->n, pos + 2, 1)) return 0;
    uint32_t os = c->d[pos + 2];
    if (os < 1u || os > 4u) return 0;
    uint64_t offs = pos + 3, tab = (uint64_t)(cnt + 1u) * os;
    if (!in_buf(c->n, offs, tab) || !cff_pay(c, tab)) return 0;
    uint64_t prev = 1;
    for (uint32_t i = 0; i <= cnt; i++) {
        uint64_t v = cff_rdn(c, offs + (uint64_t)i * os, os);
        if (v < prev || (i == 0 && v != 1)) return 0;
        prev = v;
    }
    if (!in_buf(c->n, offs + tab, prev - 1u)) return 0;
    *end = offs + tab + (prev - 1u);
    return 1;
}

/* Extent of item i of an INDEX already accepted by cff_index (count >= 1). */
static void cff_item(const cff_view *c, uint64_t pos, uint32_t i, uint64_t *a, uint64_t *b)
{
    uint32_t cnt = rd16(c->d, pos), os = c->d[pos + 2];
    uint64_t base = pos + 3 + (uint64_t)(cnt + 1u) * os - 1u;
    *a = base + cff_rdn(c, pos + 3 + (uint64_t)i * os, os);
    *b = base + cff_rdn(c, pos + 3 + (uint64_t)(i + 1u) * os, os);
}

/* Walk DICT [a,b) strictly (no reserved operand bytes, no truncation). If `key`
 * is present, the first nout operands (integers only, as stb reads them) are
 * stored in out[]; *got is how many operands the first match had. */
static int cff_dict(cff_view *c, uint64_t a, uint64_t b, uint32_t key, uint32_t nout,
                    uint32_t *out, uint32_t *got)
{
    const unsigned char *d = c->d;
    int found = 0;
    uint64_t p = a;
    *got = 0;
    if (!cff_pay(c, b - a)) return 0;
    while (p < b) {
        uint32_t vals[2] = { 0, 0 }, k = 0;
        int isi[2] = { 1, 1 };
        while (p < b && d[p] >= 28) {
            uint32_t b0 = d[p], v = 0;
            int isint = 1;
            if (b0 == 30) {
                isint = 0;
                p++;
                for (;;) {
                    if (p >= b) return 0;
                    uint32_t x = d[p++];
                    if ((x & 0xFu) == 0xFu || (x >> 4) == 0xFu) break;
                }
            } else if (b0 == 28) {
                if (!in_buf(b, p, 3)) return 0;
                v = rd16(d, p + 1); p += 3;
            } else if (b0 == 29) {
                if (!in_buf(b, p, 5)) return 0;
                v = rd32(d, p + 1); p += 5;
            } else if (b0 == 31 || b0 == 255) {
                return 0;
            } else if (b0 <= 246) {
                v = b0 - 139u; p++;
            } else {
                if (!in_buf(b, p, 2)) return 0;
                uint32_t b1 = d[p + 1];
                v = b0 <= 250 ? (b0 - 247u) * 256u + b1 + 108u : 0u - (b0 - 251u) * 256u - b1 - 108u;
                p += 2;
            }
            if (k < 2) { vals[k] = v; isi[k] = isint; }
            k++;
        }
        if (p >= b) return 0;
        uint32_t op = d[p++];
        if (op == 12) {
            if (p >= b) return 0;
            op = d[p++] | 0x100u;
        }
        if (op == key && !found) {
            found = 1;
            *got = k < nout ? k : nout;
            for (uint32_t i = 0; i < *got; i++) {
                if (!isi[i]) return 0;               /* stb would feed a real number to cff_int */
                out[i] = vals[i];
            }
        }
    }
    return 1;
}

/* Private DICT named by the Private operand of the font/top DICT [a,b), and its Subrs INDEX. */
static stbtt__buf cff_buffer(const cff_view *c, uint64_t begin, uint64_t end)
{
    return stbtt__new_buf(c->d + begin, (size_t)(end - begin));
}

static int cff_private(cff_view *c, uint64_t a, uint64_t b, stbtt__buf *subrs)
{
    uint32_t loc[2] = { 0, 0 }, got = 0, so = 0;
    if (!cff_dict(c, a, b, 18, 2, loc, &got)) return 0;
    if (!loc[0] || !loc[1]) return 1;
    if (!in_buf(c->n, loc[1], loc[0])) return 0;
    if (!cff_dict(c, loc[1], (uint64_t)loc[1] + loc[0], 19, 1, &so, &got)) return 0;
    if (!so) return 1;
    uint64_t at = (uint64_t)loc[1] + so, e;
    uint32_t cnt;
    if (!cff_index(c, at, &e, &cnt)) return 0;
    if (subrs) *subrs = cff_buffer(c, at, e);
    return 1;
}

static int cff_fdselect(cff_view *c, uint64_t at, uint32_t nfd, uint32_t ng)
{
    if (at >= c->n || nfd == 0) return 0;
    uint32_t fmt = c->d[at];
    if (fmt == 0) {
        if (!in_buf(c->n, at + 1, ng) || !cff_pay(c, ng)) return 0;
        for (uint32_t i = 0; i < ng; i++) if (c->d[at + 1 + i] >= nfd) return 0;
        return 1;
    }
    if (fmt != 3 || !in_buf(c->n, at + 1, 2)) return 0;
    uint32_t nr = rd16(c->d, at + 1);
    uint64_t bytes = 3u * (uint64_t)nr + 2;
    if (nr == 0 || !in_buf(c->n, at + 3, bytes) || !cff_pay(c, bytes)) return 0;
    uint32_t start = rd16(c->d, at + 3);
    if (start != 0) return 0;
    for (uint32_t r = 0; r < nr; r++) {
        uint64_t q = at + 3 + UINT64_C(3) * r;
        uint32_t fd = c->d[q + 2], end = rd16(c->d, q + 3);
        if (fd >= nfd || end <= start) return 0;
        start = end;
    }
    return start == ng;
}

static int cff_validate(stbtt_fontinfo *info, const unsigned char *cff, uint64_t n, uint32_t ng, work_ctx *worker)
{
    if (n < 4 || n > CFF_MAX_LEN || cff[0] != 1) return 0;
    /* The top DICT can be walked five times; ordinary non-overlapping
     * INDEX, FD, Private and FDSelect ranges fit the remaining allowance. */
    cff_view c = { .d = cff, .n = n, .remaining = 8 * n, .worker = worker };
    uint64_t p = cff[2], e;
    uint32_t cnt, got;
    if (p < 4 || p > n) return 0;
    if (!cff_index(&c, p, &e, &cnt)) return 0;                     /* Name INDEX */
    p = e;
    if (!cff_index(&c, p, &e, &cnt) || cnt < 1) return 0;          /* Top DICT INDEX */
    uint64_t ta, tb;
    cff_item(&c, p, 0, &ta, &tb);
    p = e;
    if (!cff_index(&c, p, &e, &cnt)) return 0;                     /* String INDEX */
    p = e;
    if (!cff_index(&c, p, &e, &cnt)) return 0;                     /* Global Subrs */
    info->cff = cff_buffer(&c, 0, n);
    info->gsubrs = cff_buffer(&c, p, e);

    uint32_t cs = 0, cstype = 2, fda = 0, fdsel = 0;
    if (!cff_dict(&c, ta, tb, 17, 1, &cs, &got)) return 0;
    if (!cff_dict(&c, ta, tb, 0x100u | 6u, 1, &cstype, &got)) return 0;
    if (!cff_dict(&c, ta, tb, 0x100u | 36u, 1, &fda, &got)) return 0;
    if (!cff_dict(&c, ta, tb, 0x100u | 37u, 1, &fdsel, &got)) return 0;
    if (cstype != 2 || cs == 0 || cs >= n) return 0;
    if (!cff_private(&c, ta, tb, &info->subrs)) return 0;
    if ((fda == 0) != (fdsel == 0)) return 0;
    if (fda) {
        if (!fdsel || fda >= n) return 0;
        uint32_t nfd;
        if (!cff_index(&c, fda, &e, &nfd) || nfd == 0) return 0;
        for (uint32_t i = 0; i < nfd; i++) {
            uint64_t fa, fb;
            cff_item(&c, fda, i, &fa, &fb);
            if (!cff_private(&c, fa, fb, NULL)) return 0;
        }
        if (!cff_fdselect(&c, fdsel, nfd, ng)) return 0;
        info->fontdicts = cff_buffer(&c, fda, e);
        info->fdselect = cff_buffer(&c, fdsel, n);
    }
    uint32_t ncs;
    if (!cff_index(&c, cs, &e, &ncs) || ncs != ng) return 0;        /* CharStrings: one per glyph */
    info->charstrings = cff_buffer(&c, cs, e);
    return 1;
}

