#include "font/font_async.h"
#include "font/private.h"
#include <limits.h>
#include <string.h>

enum {
    FONT_ASYNC_WAYS = 4,
    FONT_ASYNC_RUNTIME = FONT_ASCII_COUNT + RENDER_TILE_MAX_SPAN,
    FONT_ASYNC_MSG = 0x46415359 /* FASY */
};
typedef enum { BANK_FREE, BANK_PREPARING, BANK_READY, BANK_ACTIVE, BANK_RETIRING } bank_state;
typedef enum { ENTRY_PENDING, ENTRY_INK, ENTRY_EMPTY, ENTRY_MISSING, ENTRY_LIMITED } entry_state;
typedef enum { SERVICE_OPEN, SERVICE_CLOSING } service_state;
typedef enum { LEASE_IDLE, LEASE_RUNNING, LEASE_DELIVERED, LEASE_RETIRING } lease_state;
typedef enum { JOB_PREPARE, JOB_RESOLVE, JOB_COMPOSE } job_kind;

typedef struct font_entry font_entry;
typedef struct font_way { uint64_t generation; font_entry *entry; } font_way;
struct font_entry {
    uint64_t hash, paint, touch, sweep, order;
    uint32_t version, span;
    uint8_t length;
    font_presentation presentation;
    entry_state state;
    bool resolved;
    font_way *way;
    font_entry *next;
    uint8_t bytes[FONT_KEY_MAX_BYTES];
};
typedef struct font_queue { font_entry *head, *tail; } font_queue;
typedef struct font_settings {
    font_request req;
    uint8_t strings[3][OS_PATH_MAX - 1u];
} font_settings;
typedef struct font_async_bank {
    bank_state state;
    uint64_t generation, request, paint;
    uint32_t incarnation;
    font_notice notice;
    font_rc bootstrap_failure;
    const font_sheet *sheet;
    const font_family *family;
    bool ascii_ink[FONT_ASCII_COUNT];
    font_queue compose, resolve;
    font_entry *entries;
    size_t fresh;
    font_way *ways;
    uint8_t *tiles, *initialized_buckets;
    base_arena store;
} font_async_bank;
typedef struct font_token {
    uint64_t owner, generation, request;
    uint32_t incarnation;
} font_token;
_Static_assert(sizeof(font_token) <= WORK_MSG_DATA, "font token fits work message");
typedef struct font_lease {
    lease_state state; /* UI only */
    work_handle handle;
    font_token token;
    job_kind kind;
    font_async *service;
    font_request settings;
    font_async_bank *bank;
    font_entry *entry;
    const font_family *input, *result;
    font_notice notice;
    font_rc rc;
    bool computed, ascii_ink[FONT_ASCII_COUNT];
} font_lease;
#ifdef FONT_TEST_HOOKS
#include "font/font_async_test_hooks.h"
#define FONT_ASYNC_COUNT(field, n) (a->counts.field += (n))
#else
#define FONT_ASYNC_COUNT(field, n) ((void)0)
#endif

struct font_async {
    base_arena *arena;
    base_arena_mark_t mark;
    work_pool *pool;
    font_async_sources sources;
    font_async_caps caps;
    uint64_t owner, generation, request, order, touch;
    size_t buckets, stride, tile_bytes;
    base_arena scratch;
    font_async_bank banks[2], *active;
    font_lease fg, bulk;
    font_settings desired, preparing;
    service_state state;
    bool pending, announce, next_bulk;
#ifdef FONT_TEST_HOOKS
    font_async_counts counts;
    bool collide;
#endif
};

#ifdef FONT_TEST_HOOKS
font_async_counts font_async_test_counts(font_async *a)
{
    font_async_counts counts = a->counts;
    a->counts = (font_async_counts){0};
    return counts;
}

void font_async_test_collide(font_async *a)
{
    a->collide = true;
}
#endif

enum { FONT_ASYNC_ALIGN = _Alignof(max_align_t) };
static bool reserve(size_t *total, size_t count, size_t bytes)
{
    size_t pad = (FONT_ASYNC_ALIGN - *total % FONT_ASYNC_ALIGN) % FONT_ASYNC_ALIGN;
    if (pad > SIZE_MAX - *total) return false;
    *total += pad;
    if (count && bytes > (SIZE_MAX - *total) / count) return false;
    *total += count * bytes;
    return true;
}

static font_async_rc measure(const font_async_caps *c, font_async_size *out, size_t *store)
{
    if (!c || !out || !c->font.faces || !c->font.scratch_bytes || !c->font.max_outlines ||
        !c->font.max_edges || !c->font.max_shape_visits ||
        !c->font.max_cell_width || !c->font.max_cell_height) return FONT_ASYNC_INVALID;
    /* (G) The largest tile doubles both dimensions of the 30 px bake, and a
     * tile gets at most 512 edges and 32 Ki visits. A stream-safe text key
     * needs at most one starter and thirty marks, so 31 faces and outlines. */
    if (c->font.max_cell_width > 32u || c->font.max_cell_height > 60u ||
        c->font.faces > 31u || c->font.max_outlines > 31u ||
        c->font.max_edges > 512u || c->font.max_shape_visits > 32768u)
        return FONT_ASYNC_LIMIT;
    if (c->slots > UINT32_MAX - FONT_ASYNC_RUNTIME ||
        c->live_cells > SIZE_MAX / sizeof(render_cell)) return FONT_ASYNC_CAPACITY;
    /* The geometry limit above makes both area and the full sheet fit. */
    size_t area = (size_t)c->font.max_cell_width * c->font.max_cell_height;
    /* At most one immutable snapshot per added face, and scratch for the
     * BULK ASCII build in addition to the service's FOREGROUND scratch. */
    size_t face_store = 0;
    if (!reserve(&face_store, 1, sizeof(font_bank)) ||
        !reserve(&face_store, c->font.faces, sizeof(font_face)) ||
        !reserve(&face_store, c->font.faces, sizeof(font_family) + FONT_ASYNC_ALIGN - 1u) ||
        !reserve(&face_store, 1, c->font.face_bytes) ||
        !reserve(&face_store, FONT_ASCII_COUNT, sizeof(font_metric)) ||
        !reserve(&face_store, FONT_ASCII_COUNT + 3u, area) ||
        !reserve(&face_store, 1, c->font.scratch_bytes)) return FONT_ASYNC_CAPACITY;
    size_t bank = 0, buckets = (c->slots + 1u) / 2u;
    if (!reserve(&bank, c->slots, sizeof(font_entry)) ||
        !reserve(&bank, buckets, FONT_ASYNC_WAYS * sizeof(font_way)) ||
        !reserve(&bank, c->slots, 2u * area) ||
        !reserve(&bank, (buckets + CHAR_BIT - 1u) / CHAR_BIT, 1) ||
        !reserve(&bank, 1, face_store)) return FONT_ASYNC_CAPACITY;
    size_t service = 0;
    if (!reserve(&service, 1, sizeof(font_async)) ||
        !reserve(&service, 1, c->font.scratch_bytes) ||
        !reserve(&service, 1, bank) || !reserve(&service, 1, bank) ||
        service > SIZE_MAX - (FONT_ASYNC_ALIGN - 1u)) return FONT_ASYNC_CAPACITY;
    *out = (font_async_size){bank, service + FONT_ASYNC_ALIGN - 1u,
                            c->live_cells * sizeof(render_cell)};
    *store = face_store;
    return FONT_ASYNC_OK;
}

font_async_rc font_async_measure(const font_async_caps *caps, font_async_size *out)
{
    size_t store;
    return measure(caps, out, &store);
}

static font_async_version version(const font_async *a, const font_async_bank *b)
{
    return (font_async_version){a->owner, b->generation};
}

static bool visible(const font_async_bank *b)
{
    return b->state == BANK_ACTIVE || b->state == BANK_READY;
}

static font_async_bank *spare(const font_async *a)
{
    return a->active == &a->banks[0] ? a->active + 1 : a->active - 1;
}

static font_async_bank *find_bank(const font_async *a, font_async_version v)
{
    if (!a || a->state == SERVICE_CLOSING || a->owner != v.owner) return NULL;
    font_async_bank *b = a->active->generation == v.generation ? a->active : spare(a);
    return visible(b) && b->generation == v.generation ? b : NULL;
}

static void ascii_ink(const font_sheet *sheet, bool *ink)
{
    font_cell c = sheet->cell;
    for (size_t i = 0; i < FONT_ASCII_COUNT; ++i) {
        ink[i] = false;
        for (size_t y = 0; y < c.height && !ink[i]; ++y) {
            const uint8_t *row = sheet->r8.data + y * sheet->stride + i * c.width;
            for (size_t x = 0; x < c.width; ++x) ink[i] |= row[x] != 0;
        }
    }
}

font_async_rc font_async_open(base_arena *arena, work_pool *pool, uint64_t owner,
    const font_async_caps *caps, font_async_sources sources,
    const font_sheet *bootstrap, font_async **out)
{
    if (!arena || !arena->base || !pool || !pool->active || !pool->foreground_enabled ||
        !owner || !out || !bootstrap || bootstrap != font_bootstrap(bootstrap->px) ||
        (!sources.live_rows != !sources.live_row)) return FONT_ASYNC_INVALID;
    font_async_size size;
    size_t store;
    font_async_rc rc = measure(caps, &size, &store);
    if (rc != FONT_ASYNC_OK) return rc;
    if (bootstrap->cell.width > caps->font.max_cell_width ||
        bootstrap->cell.height > caps->font.max_cell_height) return FONT_ASYNC_CAPACITY;
    base_arena_mark_t mark = base_arena_mark(arena);
    uint8_t *storage = base_arena_alloc(arena, size.service_bytes, 1);
    if (!storage) return FONT_ASYNC_CAPACITY;
    base_arena prepaid = {storage, size.service_bytes, 0};
    font_async *a = base_arena_alloc(&prepaid, sizeof *a, FONT_ASYNC_ALIGN);
    if (!a) goto fail;
    *a = (font_async){.arena = arena, .mark = mark, .pool = pool, .sources = sources,
        .caps = *caps, .owner = owner, .generation = 1, .announce = true,
        .buckets = (caps->slots + 1u) / 2u,
        .stride = 2u * (size_t)caps->font.max_cell_width};
    a->tile_bytes = a->stride * caps->font.max_cell_height;
    a->scratch = (base_arena){base_arena_alloc(&prepaid, caps->font.scratch_bytes, FONT_ASYNC_ALIGN),
                             caps->font.scratch_bytes, 0};
    if (!a->scratch.base) goto fail;
    for (size_t i = 0; i < 2; ++i) {
        uint8_t *memory = base_arena_alloc(&prepaid, size.bank_bytes, FONT_ASYNC_ALIGN);
        if (!memory) goto fail;
        base_arena region = {memory, size.bank_bytes, 0};
        font_async_bank *b = &a->banks[i];
        if (caps->slots) {
            b->entries = base_arena_alloc(&region, caps->slots * sizeof *b->entries, FONT_ASYNC_ALIGN);
            size_t ways = a->buckets * FONT_ASYNC_WAYS * sizeof *b->ways;
            b->ways = base_arena_alloc(&region, ways, FONT_ASYNC_ALIGN);
            b->tiles = base_arena_alloc(&region, caps->slots * a->tile_bytes, FONT_ASYNC_ALIGN);
            size_t map_bytes = (a->buckets + CHAR_BIT - 1u) / CHAR_BIT;
            b->initialized_buckets = base_arena_alloc(&region, map_bytes, FONT_ASYNC_ALIGN);
            if (!b->entries || !b->ways || !b->tiles || !b->initialized_buckets) goto fail;
            memset(b->initialized_buckets, 0, map_bytes);
        }
        b->store = (base_arena){base_arena_alloc(&region, store, FONT_ASYNC_ALIGN), store, 0};
        if (!b->store.base) goto fail;
    }
    a->active = &a->banks[0];
    a->active->state = BANK_ACTIVE;
    a->active->generation = a->active->paint = 1;
    a->active->sheet = bootstrap;
    ascii_ink(bootstrap, a->active->ascii_ink);
    *out = a;
    return FONT_ASYNC_OK;
fail:
    base_arena_reset_to_mark(arena, mark);
    return FONT_ASYNC_CAPACITY;
}

static bool holds(const font_lease *l, const font_async_bank *b)
{
    return l->state != LEASE_IDLE && l->bank == b;
}

static void free_retired(font_async *a, font_async_bank *b)
{
    if (b->state == BANK_RETIRING && !holds(&a->fg, b) && !holds(&a->bulk, b))
        b->state = BANK_FREE;
}

static void cancel(font_async *a, font_lease *l, font_async_bank *b)
{
    if (holds(l, b) && l->state != LEASE_RETIRING) {
        l->state = LEASE_RETIRING;
        work_cancel(a->pool, l->handle);
    }
}

static void retire(font_async *a, font_async_bank *b)
{
    if (b->state == BANK_FREE || b->state == BANK_RETIRING) return;
    b->state = BANK_RETIRING;
    cancel(a, &a->fg, b);
    cancel(a, &a->bulk, b);
    free_retired(a, b);
}

static void copy_settings(font_settings *dst, const font_request *req)
{
    dst->req = *req;
    const font_bytes from[] = {req->family, req->file, req->fallback_chain};
    font_bytes *to[] = {&dst->req.family, &dst->req.file, &dst->req.fallback_chain};
    for (size_t i = 0; i < sizeof from / sizeof *from; ++i) {
        if (from[i].len) memcpy(dst->strings[i], from[i].data, from[i].len);
        to[i]->data = dst->strings[i];
    }
}

font_async_rc font_async_request(font_async *a, uint64_t serial, const font_request *req)
{
    if (!a || a->state == SERVICE_CLOSING || !serial || !req || !req->px ||
        (req->sizing != FONT_PIXEL_HEIGHT && req->sizing != FONT_EM_PIXELS) ||
        (req->family.len && !req->family.data) || (req->file.len && !req->file.data) ||
        (req->fallback_chain.len && !req->fallback_chain.data)) return FONT_ASYNC_INVALID;
    if (serial <= a->request) return FONT_ASYNC_STALE;
    if (req->family.len >= OS_PATH_MAX || req->file.len >= OS_PATH_MAX ||
        req->fallback_chain.len >= OS_PATH_MAX || a->generation == UINT64_MAX) return FONT_ASYNC_LIMIT;
    copy_settings(&a->desired, req);
    a->request = serial;
    a->pending = true;
    retire(a, spare(a));
    return FONT_ASYNC_OK;
}

static void enqueue(font_async *a, font_queue *q, font_entry *e)
{
    e->order = ++a->order;
    e->next = NULL;
    if (q->tail) q->tail->next = e;
    else q->head = e;
    q->tail = e;
}

static void pop(font_queue *q)
{
    q->head = q->head->next;
    if (!q->head) q->tail = NULL;
}

static uint32_t slot(const font_async_bank *b, const font_entry *e)
{
    return FONT_ASYNC_RUNTIME + (uint32_t)(e - b->entries);
}

static uint8_t *pixels(const font_async *a, const font_async_bank *b, const font_entry *e)
{
    return b->tiles + (size_t)(e - b->entries) * a->tile_bytes;
}

static void worker(work_ctx *ctx)
{
    font_lease *l = ctx->arg;
    font_async *a = l->service;
    font_async_bank *b = l->bank;
    if (work_should_stop(ctx)) return;
    if (!l->computed) {
        font_entry *e = l->entry;
        font_key key = {0};
        if (e) key = (font_key){{e->bytes, e->length}, e->span, e->presentation};
        switch (l->kind) {
        case JOB_PREPARE: {
            font_family *family = NULL;
            l->rc = font_prepare(&b->store, &l->settings, &a->caps.font, ctx, &family, &l->notice);
            l->result = family;
            if (family && l->token.request && !work_should_stop(ctx))
                ascii_ink(font_ascii(family), l->ascii_ink);
            break;
        }
        case JOB_RESOLVE:
            l->rc = font_resolve(&b->store, l->input, key, ctx, &l->result);
            break;
        case JOB_COMPOSE:
            l->rc = font_compose(&a->scratch, l->input, key, pixels(a, b, e), a->stride, a->tile_bytes);
            break;
        }
        l->computed = true;
    }
    if (work_should_stop(ctx)) return;
    work_msg m = {.kind = FONT_ASYNC_MSG, .generation = (uint32_t)l->token.generation};
    memcpy(m.data, &l->token, sizeof l->token);
    if (!work_publish(ctx, &m)) (void)work_continue(ctx);
}

static bool dispatch(font_async *a, font_lease *l, font_async_bank *b,
                     font_entry *e, job_kind kind, font_request settings)
{
    *l = (font_lease){.state = LEASE_RUNNING, .service = a, .bank = b, .entry = e,
        .kind = kind, .input = b->family, .settings = settings,
        .token = {a->owner, b->generation, b->request, e ? e->version : 0}};
    work_class cls = kind == JOB_COMPOSE ? WORK_FOREGROUND : WORK_BULK;
    l->handle = work_submit(a->pool, (work_job){worker, l, (uint32_t)b->generation, cls});
    if (l->handle.epoch) {
        FONT_ASYNC_COUNT(jobs, 1);
        return true;
    }
    l->state = LEASE_IDLE;
    return false;
}

bool font_async_event(font_async *a, const work_msg *m)
{
    if (!a || a->state == SERVICE_CLOSING || !m || m->kind != FONT_ASYNC_MSG) return false;
    font_token token;
    memcpy(&token, m->data, sizeof token);
    if (token.owner != a->owner || m->generation != (uint32_t)token.generation) return false;
    font_lease *leases[] = {&a->fg, &a->bulk};
    for (size_t i = 0; i < sizeof leases / sizeof *leases; ++i) {
        font_lease *l = leases[i];
        if (l->state == LEASE_RUNNING && l->handle.slot == m->slot_ && l->handle.epoch == m->epoch_ &&
            token.generation == l->token.generation && token.request == l->token.request &&
            token.incarnation == l->token.incarnation) {
            l->state = LEASE_DELIVERED;
            return true;
        }
    }
    return false;
}

static void changed(font_async *a, font_async_bank *b, uint32_t at)
{
    if (a->sources.changed) a->sources.changed(a->sources.ctx, version(a, b), at);
}

static void settle(font_async *a, font_async_bank *b, font_entry *e, font_rc rc, bool *batch)
{
    switch (rc) {
    case FONT_OK: e->state = ENTRY_INK; break;
    case FONT_EMPTY: e->state = ENTRY_EMPTY; break;
    case FONT_NEED_FACE:
    case FONT_MISSING: e->state = ENTRY_MISSING; break;
    case FONT_INVALID:
    case FONT_LIMIT:
    case FONT_CAPACITY:
    case FONT_CANCELLED: e->state = ENTRY_LIMITED; break;
    }
    if (!*batch) {
        *batch = true;
        ++b->paint;
        a->announce = true;
    }
    changed(a, b, slot(b, e));
}

static font_async_update update(const font_async *a, const font_async_bank *b)
{
    return (font_async_update){version(a, b), b->sheet->cell, b->notice, b->request, b->paint};
}

static font_async_rc finish(font_async *a, font_lease *l, bool batch[2], font_async_update *out)
{
    if (!work_handle_finished(a->pool, l->handle)) return FONT_ASYNC_WAIT;
    font_async_bank *b = l->bank;
    lease_state state = l->state;
    l->state = LEASE_IDLE;
    if (state == LEASE_RETIRING) {
        free_retired(a, b);
        return FONT_ASYNC_OK;
    }

    bool *painted = &batch[b == &a->banks[1]];
    font_entry *e = l->entry;
    switch (l->kind) {
    case JOB_COMPOSE:
        if (l->rc == FONT_NEED_FACE && !e->resolved) enqueue(a, &b->resolve, e);
        else settle(a, b, e, l->rc, painted);
        return FONT_ASYNC_OK;
    case JOB_RESOLVE:
        if (l->rc == FONT_OK) {
            e->resolved = true;
            b->family = l->result;
            enqueue(a, &b->compose, e);
        } else settle(a, b, e, l->rc, painted);
        return FONT_ASYNC_OK;
    case JOB_PREPARE:
        break;
    }
    if (l->rc != FONT_OK) {
        if (b->state == BANK_ACTIVE) {
            b->bootstrap_failure = l->rc;
            return FONT_ASYNC_OK;
        }
        *out = update(a, a->active);
        out->request_serial = b->request;
        out->notice = (font_notice){l->rc, 0};
        retire(a, b);
        if (l->rc == FONT_CAPACITY) return FONT_ASYNC_CAPACITY;
        if (l->rc == FONT_LIMIT) return FONT_ASYNC_LIMIT;
        return FONT_ASYNC_INVALID;
    }
    b->family = l->result;
    if (b->state == BANK_PREPARING) {
        b->sheet = font_ascii(b->family);
        b->notice = l->notice;
        memcpy(b->ascii_ink, l->ascii_ink, sizeof b->ascii_ink);
        b->state = BANK_READY;
        a->announce = true;
    }
    return FONT_ASYNC_OK;
}

static font_queue *head_queue(font_async_bank *b, bool bulk)
{
    if (!visible(b) || (!b->family && b->bootstrap_failure == FONT_OK)) return NULL;
    font_queue *q = bulk ? &b->resolve : &b->compose;
    return q->head ? q : NULL;
}

static font_async_bank *first_bank(font_async *a, bool bulk)
{
    font_async_bank *other = spare(a);
    font_queue *q = head_queue(a->active, bulk), *r = head_queue(other, bulk);
    if (!q) return r ? other : NULL;
    return r && r->head->order < q->head->order ? other : a->active;
}

static bool needs_bootstrap(const font_async *a)
{
    const font_async_bank *b = a->active;
    return !b->family && b->bootstrap_failure == FONT_OK && b->compose.head;
}

static bool can_step(font_async *a, bool bulk)
{
    const font_lease *l = bulk ? &a->bulk : &a->fg;
    switch (l->state) {
    case LEASE_RUNNING: return false;
    case LEASE_DELIVERED:
    case LEASE_RETIRING: return true;
    case LEASE_IDLE:
        return (bulk && ((a->pending && spare(a)->state == BANK_FREE) || needs_bootstrap(a))) ||
            head_queue(a->active, bulk) || head_queue(spare(a), bulk);
    }
    return false;
}

static font_async_rc advance(font_async *a, bool bulk, bool batch[2], font_async_update *out)
{
    font_lease *l = bulk ? &a->bulk : &a->fg;
    if (l->state != LEASE_IDLE) return finish(a, l, batch, out);
    font_async_bank *b = spare(a);
    if (bulk && a->pending && b->state == BANK_FREE) {
        b->state = BANK_PREPARING;
        b->generation = a->generation + 1u;
        b->request = a->request;
        b->paint = 1;
        b->incarnation = 0;
        b->fresh = 0;
        b->family = NULL;
        b->bootstrap_failure = FONT_OK;
        b->compose = b->resolve = (font_queue){0};
        base_arena_reset_to_mark(&b->store, 0);
        copy_settings(&a->preparing, &a->desired.req);
        if (!dispatch(a, l, b, NULL, JOB_PREPARE, a->preparing.req)) {
            b->state = BANK_FREE;
            return FONT_ASYNC_WAIT;
        }
        a->generation = b->generation;
        a->pending = false;
        return FONT_ASYNC_OK;
    }
    if (bulk && needs_bootstrap(a)) {
        b = a->active;
        return dispatch(a, l, b, NULL, JOB_PREPARE, (font_request){.px = b->sheet->px})
            ? FONT_ASYNC_OK : FONT_ASYNC_WAIT;
    }
    b = first_bank(a, bulk);
    if (!b) return FONT_ASYNC_WAIT;
    font_queue *q = bulk ? &b->resolve : &b->compose;
    if (b->bootstrap_failure != FONT_OK && !b->family)
        settle(a, b, q->head, b->bootstrap_failure, &batch[b == &a->banks[1]]);
    else if (!dispatch(a, l, b, q->head, bulk ? JOB_RESOLVE : JOB_COMPOSE, (font_request){0}))
        return FONT_ASYNC_WAIT;
    pop(q);
    return FONT_ASYNC_OK;
}

font_async_rc font_async_step(font_async *a, size_t credits, font_async_update *out)
{
    if (!a || !out || a->state == SERVICE_CLOSING) return FONT_ASYNC_INVALID;
    bool blocked[2] = {0}, batch[2] = {0};
    for (;;) {
        bool bulk = a->next_bulk;
        if (blocked[bulk] || !can_step(a, bulk)) bulk = !bulk;
        if (blocked[bulk] || !can_step(a, bulk)) break;
        if (!credits) return FONT_ASYNC_MORE;
        --credits;
        FONT_ASYNC_COUNT(heads, 1);
        a->next_bulk = !bulk;
        font_async_rc rc = advance(a, bulk, batch, out);
        if (rc == FONT_ASYNC_WAIT) blocked[bulk] = true;
        else if (rc != FONT_ASYNC_OK) return rc;
    }
    if (!a->announce && (a->fg.state != LEASE_IDLE || a->bulk.state != LEASE_IDLE || a->pending ||
                        needs_bootstrap(a) || head_queue(a->active, false) || head_queue(a->active, true) ||
                        head_queue(spare(a), false) || head_queue(spare(a), true)))
        return FONT_ASYNC_WAIT;
    a->announce = false;
    font_async_bank *b = spare(a);
    *out = update(a, b->state == BANK_READY ? b : a->active);
    return FONT_ASYNC_OK;
}

void font_async_activate(font_async *a, font_async_version ready)
{
    font_async_bank *b = find_bank(a, ready);
    if (!b || b->state != BANK_READY || b->request != a->request) return;
    retire(a, a->active);
    b->state = BANK_ACTIVE;
    a->active = b;
}

static font_entry *runtime(const font_async_bank *b, uint32_t at)
{
    if (at < FONT_ASYNC_RUNTIME || at - FONT_ASYNC_RUNTIME >= b->fresh) return NULL;
    font_entry *e = &b->entries[at - FONT_ASYNC_RUNTIME];
    return e->way->generation == b->generation && e->way->entry == e && e->state == ENTRY_INK ? e : NULL;
}

static bool sweep(font_async *a, font_async_bank *b)
{
    if (!a->sources.live_rows) return true;
    font_async_version v = version(a, b);
    size_t rows = a->sources.live_rows(a->sources.ctx, v), left = a->caps.live_cells;
    if (rows > left) return false;
    for (size_t r = 0; r < rows; ++r) {
        size_t n = 0;
        FONT_ASYNC_COUNT(rows, 1);
        const render_cell *cells = a->sources.live_row(a->sources.ctx, v, r, &n);
        if (n > left || (n && !cells)) return false;
        left -= n;
        FONT_ASYNC_COUNT(cells, n);
        for (size_t i = 0; i < n; ++i) {
            font_entry *e = runtime(b, cells[i].atlas_slot);
            if (e && e->version == cells[i].glyph_index) {
                e->paint = b->paint;
                e->sweep = a->touch;
            }
        }
    }
    return true;
}

static font_entry *victim(font_async *a, font_async_bank *b)
{
    if (!sweep(a, b)) return NULL;
    font_entry *oldest = NULL;
    for (size_t i = 0; i < b->fresh; ++i) {
        FONT_ASYNC_COUNT(entries, 1);
        font_entry *e = b->entries + i;
        /* A zero sweep ordinal means no accepted publication has named this
         * incarnation. Give a recent lookup a full decoration to reach one. */
        if (e->state == ENTRY_PENDING || e->sweep == a->touch ||
            (!e->sweep && a->touch - e->touch <= a->caps.live_cells)) continue;
        if (!oldest || e->paint < oldest->paint ||
            (e->paint == oldest->paint && e->touch < oldest->touch)) oldest = e;
    }
    return oldest;
}

static void ink(render_cell *cell, uint32_t at, uint32_t incarnation)
{
    cell->atlas_slot = at;
    cell->glyph_index = incarnation;
}

static font_async_rc marker(render_cell *cell, uint32_t span, font_async_rc rc)
{
    ink(cell, FONT_ASCII_COUNT + span - 1u, 1);
    return rc;
}

static uint64_t key_hash(font_key key)
{
    /* FNV-1a, with both policy fields included before the original bytes. */
    uint64_t hash = UINT64_C(14695981039346656037) ^ (key.span * 2u + (uint32_t)key.presentation);
    for (size_t i = 0; i < key.cluster.len; ++i)
        hash = (hash ^ key.cluster.data[i]) * UINT64_C(1099511628211);
    return hash;
}

font_async_rc font_async_lookup(font_async *a, font_async_version v, font_key key, render_cell *cell)
{
    if (!a || !cell || key.span < 1u || key.span > RENDER_TILE_MAX_SPAN ||
        (key.presentation != FONT_TEXT && key.presentation != FONT_EMOJI) ||
        !key.cluster.len || (!key.cluster.data && key.cluster.len <= FONT_KEY_MAX_BYTES))
        return FONT_ASYNC_INVALID;
    font_async_bank *b = find_bank(a, v);
    if (!b) return FONT_ASYNC_STALE;
    /* Count ASCII and refusals in the decoration window. Each admission
     * enqueues at most three times, so neither clock wraps. */
    bool touch_available = a->touch < UINT64_MAX / 3u;
    if (touch_available) ++a->touch;
    if (key.cluster.len > FONT_KEY_MAX_BYTES) return marker(cell, key.span, FONT_ASYNC_LIMIT);
    if (key.span == 1 && key.presentation == FONT_TEXT && key.cluster.len == 1 &&
        key.cluster.data[0] >= FONT_ASCII_FIRST && key.cluster.data[0] < FONT_ASCII_FIRST + FONT_ASCII_COUNT) {
        uint32_t at = key.cluster.data[0] - FONT_ASCII_FIRST;
        if (b->ascii_ink[at]) ink(cell, at, 1);
        else ink(cell, RENDER_NO_SLOT, 0);
        return FONT_ASYNC_OK;
    }
    if (!a->buckets) return marker(cell, key.span, FONT_ASYNC_PRESSURE);
    if (!touch_available) return marker(cell, key.span, FONT_ASYNC_LIMIT);
    uint64_t hash = key_hash(key);
    FONT_ASYNC_COUNT(hashed, key.cluster.len);
#ifdef FONT_TEST_HOOKS
    if (a->collide) hash = 0;
#endif
    size_t index = hash % a->buckets;
    font_way *bucket = b->ways + index * FONT_ASYNC_WAYS;
    uint8_t *initialized = b->initialized_buckets + index / CHAR_BIT;
    uint8_t bit = (uint8_t)(1u << (index % CHAR_BIT));
    bool known = (*initialized & bit) != 0;
    font_way *hole = NULL;
    for (size_t i = 0; i < FONT_ASYNC_WAYS; ++i) {
        FONT_ASYNC_COUNT(ways, 1);
        font_way *w = bucket + i;
        if (!known || w->generation != b->generation || !w->entry) {
            if (!hole) hole = w;
            continue;
        }
        font_entry *e = w->entry;
        if (e->hash != hash || e->span != key.span || e->presentation != key.presentation ||
            e->length != key.cluster.len) continue;
        FONT_ASYNC_COUNT(compared, e->length);
        if (memcmp(e->bytes, key.cluster.data, e->length)) continue;
        e->paint = b->paint;
        e->touch = a->touch;
        switch (e->state) {
        case ENTRY_INK: ink(cell, slot(b, e), e->version); return FONT_ASYNC_OK;
        case ENTRY_EMPTY:
        case ENTRY_PENDING: ink(cell, RENDER_NO_SLOT, 0); return FONT_ASYNC_OK;
        case ENTRY_MISSING: return marker(cell, key.span, FONT_ASYNC_OK);
        case ENTRY_LIMITED: return marker(cell, key.span, FONT_ASYNC_LIMIT);
        }
    }
    if (!hole) return marker(cell, key.span, FONT_ASYNC_PRESSURE);
    if (b->incarnation == UINT32_MAX) return marker(cell, key.span, FONT_ASYNC_LIMIT);
    font_entry *e;
    if (b->fresh < a->caps.slots) e = &b->entries[b->fresh++];
    else {
        e = victim(a, b);
        if (!e) return marker(cell, key.span, FONT_ASYNC_PRESSURE);
        e->way->entry = NULL;
        ++b->paint;
        a->announce = true;
    }
    if (!known) {
        memset(bucket, 0, FONT_ASYNC_WAYS * sizeof *bucket);
        *initialized |= bit;
    }
    e->hash = hash;
    e->paint = b->paint;
    e->touch = a->touch;
    e->sweep = 0;
    e->version = ++b->incarnation;
    e->span = key.span;
    e->length = (uint8_t)key.cluster.len;
    e->presentation = key.presentation;
    e->state = ENTRY_PENDING;
    e->resolved = false;
    e->way = hole;
    FONT_ASYNC_COUNT(copied, e->length);
    memcpy(e->bytes, key.cluster.data, e->length);
    *hole = (font_way){b->generation, e};
    enqueue(a, &b->compose, e);
    changed(a, b, slot(b, e));
    ink(cell, RENDER_NO_SLOT, 0);
    return FONT_ASYNC_OK;
}

uint64_t font_async_paint_serial(const font_async *a, font_async_version v)
{
    const font_async_bank *b = find_bank(a, v);
    return b ? b->paint : 0;
}

const font_sheet *font_async_sheet(const font_async *a, font_async_version v)
{
    const font_async_bank *b = find_bank(a, v);
    return b ? b->sheet : NULL;
}

bool font_async_identity(const font_async *a, font_async_version v, uint32_t at, render_image_id *out)
{
    const font_async_bank *b = find_bank(a, v);
    if (!b || !out) return false;
    if (at < FONT_ASYNC_RUNTIME) {
        if (at < FONT_ASCII_COUNT && !b->ascii_ink[at]) return false;
        *out = (render_image_id){at, 1};
        return true;
    }
    const font_entry *e = runtime(b, at);
    if (!e) return false;
    *out = (render_image_id){at, e->version};
    return true;
}

font_async_rc font_async_tile(const font_async *a, font_async_version v,
    render_image_id expected, render_tile_view *out)
{
    if (!a || !out) return FONT_ASYNC_INVALID;
    render_image_id current;
    if (!font_async_identity(a, v, expected.slot, &current) || expected.version != current.version)
        return FONT_ASYNC_STALE;
    const font_async_bank *b = find_bank(a, v);
    const font_sheet *s = b->sheet;
    uint32_t w = s->cell.width, h = s->cell.height, at = expected.slot;
    if (at < FONT_ASCII_COUNT) {
        *out = (render_tile_view){current, s->r8.data, s->r8.len, s->stride,
            FONT_ASCII_COUNT * w, h, 1, {at * w, 0, w, h}};
    } else if (at < FONT_ASYNC_RUNTIME) {
        uint32_t span = at - FONT_ASCII_COUNT + 1u;
        font_bytes mark = s->marker_r8[span - 1u];
        *out = (render_tile_view){current, mark.data, mark.len, span * w,
            span * w, h, span, {0, 0, span * w, h}};
    } else {
        const font_entry *e = &b->entries[at - FONT_ASYNC_RUNTIME];
        *out = (render_tile_view){current, pixels(a, b, e), a->tile_bytes, a->stride,
            e->span * w, h, e->span, {0, 0, e->span * w, h}};
    }
    return FONT_ASYNC_OK;
}

font_async_rc font_async_close(font_async *a)
{
    if (!a) return FONT_ASYNC_OK;
    switch (a->state) {
    case SERVICE_OPEN:
        a->state = SERVICE_CLOSING;
        retire(a, &a->banks[0]);
        retire(a, &a->banks[1]);
        break;
    case SERVICE_CLOSING:
        break;
    }
    if ((a->fg.state != LEASE_IDLE && !work_handle_finished(a->pool, a->fg.handle)) ||
        (a->bulk.state != LEASE_IDLE && !work_handle_finished(a->pool, a->bulk.handle))) return FONT_ASYNC_WAIT;
    base_arena_reset_to_mark(a->arena, a->mark);
    return FONT_ASYNC_OK;
}
