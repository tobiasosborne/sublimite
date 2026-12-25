#include "font/private.h"
#include <limits.h>
#include <string.h>
#include "font/identity.h"

bool font_index(font_bytes digits, uint32_t *out)
{
    uint32_t n = 0;
    if (!digits.len) return false;
    for (size_t i = 0; i < digits.len; ++i) {
        uint32_t digit = (uint32_t)digits.data[i] - '0';
        if (digit > 9 || n > (UINT16_MAX - digit) / 10u) return false;
        n = n * 10u + digit;
    }
    *out = n;
    return true;
}

static font_rc explicit_file(font_bytes file, font_match *out)
{
    if (file.len >= sizeof out->path) return FONT_LIMIT;
    if (!file.data || !file.len || memchr(file.data, 0, file.len)) return FONT_INVALID;
    size_t len = file.len;
    for (size_t i = len; i > 0; --i) {
        if (file.data[i - 1] != '#') continue;
        if (i == 1 || !font_index((font_bytes){file.data + i, len - i}, &out->index))
            return FONT_INVALID;
        len = i - 1;
        break;
    }
    memcpy(out->path, file.data, len);
    out->path[len] = 0;
    return FONT_OK;
}

static bool same_contents(os_file *fd, font_bytes resident, work_ctx *worker)
{
    /* The donor helper streams bounded 512-byte I/O chunks. Check duplicate
     * file contents without charging them against the persistent face grant. */
    uint8_t copy[512];
    for (size_t at = 0; at < resident.len;) {
        if (worker && work_should_stop(worker)) return false;
        size_t remain = resident.len - at, got;
        size_t count = remain < sizeof copy ? remain : sizeof copy;
        if (os_file_pread(fd, copy, count, at, &got) != OS_OK ||
            !got || memcmp(copy, resident.data + at, got))
            return false;
        at += got;
    }
    return true;
}

static font_rc font_load_file(base_arena *bank, const font_family *family,
                              const font_match *match, work_ctx *worker,
                              font_bytes *out, bool *resident)
{
    if (worker && work_should_stop(worker)) return FONT_CANCELLED;
    char copy[OS_PATH_MAX];
    size_t path_len = strlen(match->path);
    if (!path_len || path_len >= sizeof copy) return FONT_INVALID;
    memcpy(copy, match->path, path_len + 1);
    char *sep = strrchr(copy, '/');
    const char *leaf = sep ? sep + 1 : copy;
    if (sep) *sep = 0;
    os_dir dir = OS_DIR_INIT;
    os_err err = os_dir_open(&dir, !sep ? "." : sep == copy ? "/" : copy);
    if (err != OS_OK) return err == OS_E_NOENT ? FONT_MISSING : FONT_INVALID;
    os_file fd = OS_FILE_INIT;
    err = os_file_open_at(&fd, &dir, leaf, OS_OPEN_READ | OS_OPEN_NONBLOCK);
    os_dir_close(&dir);
    if (err != OS_OK) return err == OS_E_NOENT ? FONT_MISSING : FONT_INVALID;
    base_arena_mark_t mark = base_arena_mark(bank);
    font_rc rc = FONT_INVALID;
    os_stat st;
    if (os_file_stat(&fd, &st) != OS_OK || st.kind != OS_KIND_FILE || !st.size) goto done;
    for (size_t i = 0; i < family->count; ++i) {
        const font_face *face = family->faces + i;
        if (face->bytes.len == st.size && same_contents(&fd, face->bytes, worker)) {
            *out = face->bytes;
            *resident = true;
            rc = FONT_OK;
            goto done;
        }
    }
    if (worker && work_should_stop(worker)) {
        rc = FONT_CANCELLED;
        goto done;
    }
    if (st.size > INT_MAX) {
        rc = FONT_LIMIT;
        goto done;
    }
    rc = FONT_CAPACITY;
    if (family->count == family->limits.faces ||
        st.size > family->limits.face_bytes - family->bytes) goto done;
    size_t size = (size_t)st.size;
    uint8_t *data = base_arena_alloc(bank, size, 1);
    if (!data) goto done;
    rc = FONT_INVALID;
    for (size_t at = 0; at < size;) {
        if (worker && work_should_stop(worker)) {
            rc = FONT_CANCELLED;
            goto done;
        }
        size_t transferred;
        if (os_file_read(&fd, data + at, size - at, &transferred) != OS_OK || !transferred) goto done;
        at += transferred;
    }
    *out = (font_bytes){data, size};
    rc = FONT_OK;
done:
    os_file_close(&fd);
    if (rc != FONT_OK) base_arena_reset_to_mark(bank, mark);
    return rc;
}

static bool font_cell_fits(const font_cell *c, const font_limits *limits)
{
    return c->width <= limits->max_cell_width && c->height <= limits->max_cell_height &&
        c->width <= (uint32_t)INT_MAX / 2 && c->height <= (uint32_t)INT_MAX / 2 &&
        c->height <= SIZE_MAX / FONT_ASCII_COUNT / c->width;
}

static void markers(font_cell c, uint8_t *r8, size_t stride,
                    font_metric *metrics, uint8_t *mark, font_bytes out[2])
{
    size_t width = c.width, len = width * c.height;
    bool ink = false;
    for (size_t y = 0; y < c.height; ++y) {
        const uint8_t *row = r8 + y * stride + ('?' - FONT_ASCII_FIRST) * width;
        memcpy(mark + y * width, row, width);
        for (size_t x = 0; x < width; ++x) ink |= row[x] != 0;
    }
    if (!ink) {
        const font_sheet *baked = font_bootstrap(15);
        for (size_t y = 0; y < c.height; ++y)
            for (size_t x = 0; x < width; ++x) {
                uint8_t v = baked->marker_r8[0].data[
                    (y * baked->cell.height / c.height) * baked->cell.width +
                    x * baked->cell.width / width];
                mark[y * width + x] = v;
                ink |= v != 0;
            }
        if (!ink) mark[(c.height / 2) * width + width / 2] = UINT8_MAX;
        uint32_t left = c.width, right = 0, top = c.height, bottom = 0;
        for (uint32_t y = 0; y < c.height; ++y) {
            uint8_t *row = r8 + (size_t)y * stride + ('?' - FONT_ASCII_FIRST) * width;
            memcpy(row, mark + y * width, width);
            for (uint32_t x = 0; x < c.width; ++x) {
                if (!row[x]) continue;
                if (x < left) left = x;
                if (x + 1 > right) right = x + 1;
                if (y < top) top = y;
                if (y + 1 > bottom) bottom = y + 1;
            }
        }
        metrics['?' - FONT_ASCII_FIRST] = (font_metric){
            (int32_t)c.width, (int32_t)left, (int32_t)top - (int32_t)c.ascent,
            right - left, bottom - top
        };
    }
    memset(mark + len, 0, 2 * len);
    for (size_t y = 0; y < c.height; ++y)
        memcpy(mark + len + y * 2 * width, mark + y * width, width);
    out[0] = (font_bytes){mark, len};
    out[1] = (font_bytes){mark + len, 2 * len};
}

static font_rc font_sheet_make(base_arena *bank, font_family *family,
                               const font_face *primary, font_cell c,
                               uint32_t px, work_ctx *worker)
{
    const font_limits *lim = &family->limits;
    const font_sheet *bake = font_bootstrap(px);
    if (bake && family->sizing == FONT_PIXEL_HEIGHT && bake->cell.width == c.width &&
        bake->cell.height == c.height && bake->cell.ascent == c.ascent &&
        bake->cell.descent == c.descent &&
        (primary->bytes.data == font_embedded_data().data ||
         font_identity_matches(primary->bytes.data, primary->bytes.len, primary->index))) {
        family->sheet = *bake;
        return FONT_OK;
    }

    size_t stride = FONT_ASCII_COUNT * (size_t)c.width, len = stride * c.height;
    font_metric *metrics = base_arena_alloc(bank, FONT_ASCII_COUNT * sizeof *metrics, _Alignof(font_metric));
    uint8_t *r8 = base_arena_alloc(bank, len, 1);
    uint8_t *mark = base_arena_alloc(bank, 3 * (size_t)c.width * c.height, 1);
    if (!metrics || !r8 || !mark) return FONT_CAPACITY;
    memset(r8, 0, len);
    base_arena scratch = *bank;
    if (lim->scratch_bytes < bank->size - bank->used) scratch.size = bank->used + lim->scratch_bytes;
    for (uint32_t i = 0; i < FONT_ASCII_COUNT; ++i) {
        if (worker && work_should_stop(worker)) return FONT_CANCELLED;
        font_draw_budget budget = {lim->max_outlines, lim->max_edges, lim->max_shape_visits};
        font_rc rc = font_face_draw(primary, font_face_glyph(primary, FONT_ASCII_FIRST + i),
            &c, r8 + (size_t)i * c.width, c.width, stride, &scratch, &budget, metrics + i);
        if (rc != FONT_OK && rc != FONT_EMPTY) return rc;
    }
    family->sheet = (font_sheet){.r8 = {r8, len}, .stride = stride,
                                 .px = px, .cell = c, .ascii_metrics = metrics};
    markers(c, r8, stride, metrics, mark, family->sheet.marker_r8);
    return FONT_OK;
}

static font_rc font_add(base_arena *bank, font_family *family, const font_match *match,
                        bool primary, uint32_t px, work_ctx *worker)
{
    size_t entry = base_arena_mark(bank);
    font_bytes bytes = font_embedded_data();
    bool resident = false;
    uint32_t index = match ? match->index : 0;
    if (match) {
        font_rc rc = font_load_file(bank, family, match, worker, &bytes, &resident);
        if (rc != FONT_OK) return rc;
        if (resident) {
            for (size_t i = 0; i < family->count; ++i)
                if (family->faces[i].bytes.data == bytes.data && family->faces[i].index == index)
                    return FONT_OK;
            if (family->count == family->limits.faces) return FONT_CAPACITY;
        }
    }
    font_face face;
    font_rc rc = font_face_validate(&face, bytes, index, worker);
    if (rc == FONT_OK) rc = font_face_size(&face, px, family->sizing);
    if (rc == FONT_OK && primary) {
        font_cell cell;
        rc = font_face_cell(&face, &cell);
        if (rc == FONT_OK && !font_cell_fits(&cell, &family->limits)) rc = FONT_CAPACITY;
        if (rc == FONT_OK) rc = font_sheet_make(bank, family, &face, cell, px, worker);
    }
    if (rc == FONT_OK) {
        family->faces[family->count++] = face;
        if (match && !resident) family->bytes += bytes.len;
    } else {
        base_arena_reset_to_mark(bank, entry);
    }
    return rc;
}

font_rc font_prepare(base_arena *bank, const font_request *req, const font_limits *limits,
                     work_ctx *worker, font_family **out, font_notice *notice)
{
    if (!out) return FONT_INVALID;
    *out = NULL;
    if (!bank || !bank->base || !req || !limits || !limits->faces ||
        limits->faces > SIZE_MAX / sizeof(font_face) ||
        (req->fallback_chain.len && !req->fallback_chain.data) ||
        (req->sizing != FONT_PIXEL_HEIGHT && req->sizing != FONT_EM_PIXELS))
        return FONT_INVALID;
    /* The v1 settings record stored each selection string and the joined
     * fallback chain in a 4096-byte buffer including its terminator. */
    if (req->fallback_chain.len >= OS_PATH_MAX) return FONT_LIMIT;
    if (worker && work_should_stop(worker)) return FONT_CANCELLED;
    size_t entry = base_arena_mark(bank);
    font_bank *owner = base_arena_alloc(bank, sizeof *owner, _Alignof(font_bank));
    font_family *family = base_arena_alloc(bank, sizeof *family, _Alignof(font_family));
    font_face *faces = base_arena_alloc(bank, limits->faces * sizeof *faces, _Alignof(font_face));
    font_rc rc = FONT_CAPACITY;
    if (!owner || !family || !faces) goto fail;
    owner->arena = bank;
    owner->latest = family;
    owner->coverage.state = FONT_COVERAGE_UNASKED;
    *family = (font_family){.bank = owner, .limits = *limits, .faces = faces, .sizing = req->sizing};
    font_notice chosen = {FONT_OK, 0};
    font_match match = {0};
    if (req->file.len || req->family.len) {
        chosen.primary = req->file.len ? explicit_file(req->file, &match) :
            font_match_family(req->family, worker, &match);
        if (chosen.primary == FONT_OK)
            chosen.primary = font_add(bank, family, &match, true, req->px, worker);
        if (chosen.primary == FONT_CANCELLED) {
            rc = FONT_CANCELLED;
            goto fail;
        }
    }
    if (!family->count) {
        rc = font_add(bank, family, NULL, true, req->px, worker);
        if (rc != FONT_OK) goto fail;
    }

    /* v1 settings serialize declaration order as newline-separated entries;
     * file: selects PATH[#INDEX], all other entries are literal families. */
    static const char file_prefix[] = "file:";
    const uint8_t *chain = req->fallback_chain.data;
    const size_t prefix = sizeof file_prefix - 1;
    for (size_t at = 0; at < req->fallback_chain.len;) {
        size_t remaining = req->fallback_chain.len - at;
        const uint8_t *end = memchr(chain + at, '\n', remaining);
        size_t len = end ? (size_t)(end - (chain + at)) : remaining;
        font_bytes item = {chain + at, len};
        match = (font_match){0};
        if (len >= prefix && !memcmp(item.data, file_prefix, prefix))
            rc = explicit_file((font_bytes){item.data + prefix, len - prefix}, &match);
        else
            rc = font_match_family(item, worker, &match);
        if (rc == FONT_OK) rc = font_add(bank, family, &match, false, req->px, worker);
        if (rc == FONT_CANCELLED) goto fail;
        if (rc != FONT_OK) ++chosen.skipped_fallbacks;
        at += len + (end != NULL);
    }
    if (worker && work_should_stop(worker)) {
        rc = FONT_CANCELLED;
        goto fail;
    }
    if (notice) *notice = chosen;
    *out = family;
    return FONT_OK;
fail:
    base_arena_reset_to_mark(bank, entry);
    return rc;
}

const font_sheet *font_ascii(const font_family *family)
{
    return family ? &family->sheet : NULL;
}


font_rc font_resolve(base_arena *bank, const font_family *loaded, font_key key,
                     work_ctx *bulk, const font_family **extended)
{
    if (!extended) return FONT_INVALID;
    *extended = NULL;
    if (key.cluster.len > FONT_KEY_MAX_BYTES) return FONT_LIMIT;
    if (!bank || !loaded || loaded->bank->arena != bank) return FONT_INVALID;
    if (bulk && work_should_stop(bulk)) return FONT_CANCELLED;
    size_t entry = base_arena_mark(bank);
    font_bank *owner = loaded->bank;
    const font_family *current = owner->latest;
    font_family next = *current;
    uint32_t tried[FONT_KEY_MAX_BYTES];
    size_t attempts = 0;
    font_rc rc;
    for (;;) {
        if (bulk && work_should_stop(bulk)) {
            rc = FONT_CANCELLED;
            break;
        }
        font_plan plan;
        size_t visits = next.limits.max_shape_visits;
        rc = font_plan_key(&next, key, &visits, &plan);
        if (rc == FONT_OK || rc == FONT_EMPTY) {
            if (next.count == current->count) {
                *extended = current;
                return FONT_OK;
            }
            font_family *snapshot = base_arena_alloc(bank, sizeof *snapshot, _Alignof(font_family));
            if (!snapshot) {
                rc = FONT_CAPACITY;
                break;
            }
            *snapshot = next;
            owner->latest = *extended = snapshot;
            return FONT_OK;
        }
        if (rc != FONT_NEED_FACE) break;
        /* One bounded helper answer per scalar for this exact key request.
         * These records are private until the successful snapshot commit. */
        size_t i = 0;
        while (i < attempts && tried[i] != plan.query) ++i;
        if (i < attempts) {
            rc = FONT_MISSING;
            break;
        }
        tried[attempts++] = plan.query;
        font_coverage *all = &owner->coverage;
        if (all->state == FONT_COVERAGE_UNASKED && font_ask_coverage(all, bulk) != FONT_OK) {
            rc = FONT_CANCELLED;
            break;
        }
        if (all->state == FONT_COVERAGE_KNOWN && !(all->any[plan.query / 8u] >> plan.query % 8u & 1u)) {
            rc = FONT_MISSING;
            break;
        }
        font_match match;
        rc = font_match_scalar(plan.query, key.presentation, bulk, &match);
        if (rc != FONT_OK) break;
        size_t before = next.count;
        rc = font_add(bank, &next, &match, false, current->sheet.px, bulk);
        if (rc != FONT_OK) break;
        if (next.count == before || !font_face_glyph(next.faces + before, plan.query)) {
            rc = FONT_MISSING;
            break;
        }
    }
    base_arena_reset_to_mark(bank, entry);
    return rc;
}
