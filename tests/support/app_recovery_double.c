/* journal_recover, journal_recovery_next and journal_rotate until their
 * beads land (v2-0fv.29, v2-0fv.30), and the faults the application suites
 * inject beneath the real writer.
 *
 * Recovery reads the named image through the landed pure reader, rebuilds
 * each member's text by brute force into flat memory, verifies files by
 * identity or witness, and starts a FRESH image in which every member is a
 * by-value checkpoint; the module-private writer open cannot take over an
 * image with owners in it. The old image stays beside the new one as
 * `<path>.before`. Rotation answers a scripted number of WAITs and then
 * reports the unchanged image as switched. */
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#include "app_script.h"
#include "file/file.h"
#include "journal/journal.h"
#include "journal/writer.h"

#define NEED(x) do { if (!(x)) { \
    (void)fprintf(stderr, "%s:%d: recovery double: %s\n", __FILE__, __LINE__, #x); abort(); } } while (0)
#define ITEMS_MAX 4096u

app_script *app_script_shared;

/* ---- requests of our own ------------------------------------------------- */

typedef struct fake {
    journal_result result;
    journal_result next;        /* once polled after its job has finished */
    work_pool *pool;
    work_handle job;
    int left;                   /* states still to go through */
    uint64_t *count_on_durable;
} fake;
static fake recovery_fake, rotation_fake;

journal_result __real_journal_request_result(const journal_request *q);
journal_result __wrap_journal_request_result(const journal_request *q);
void __real_journal_request_release(journal_request *q);
void __wrap_journal_request_release(journal_request *q);

static fake *is_fake(const journal_request *q)
{
    if ((const void *)q == &recovery_fake) return &recovery_fake;
    if ((const void *)q == &rotation_fake) return &rotation_fake;
    return NULL;
}

static void nothing(work_ctx *w) { (void)w; }

/* A worker's completion, so that the loop is woken as by the real thing. */
static void fake_arm(fake *f)
{
    f->job = work_submit(f->pool, (work_job){ .fn = nothing, .arg = f, .cls = WORK_BULK });
    NEED(f->job.epoch);
}

journal_result __wrap_journal_request_result(const journal_request *q)
{
    fake *f = is_fake(q);
    if (!f) return __real_journal_request_result(q);
    if (f->left && work_handle_finished(f->pool, f->job)) {
        f->result = f->next;
        if (f == &rotation_fake && f->left == 2) f->next.publication = JOURNAL_DURABLE;
        if (--f->left) fake_arm(f);
    }
    return f->result;
}

/* ---- rebuilding ---------------------------------------------------------- */

typedef struct text { uint8_t *p; size_t n, cap; } text;
typedef struct image { uint8_t *bytes; size_t size; base_arena arena; journal_logical_plan plan; } image;

static image img;
static journal_recovery_item items[ITEMS_MAX];
static size_t item_count, item_next;
static piece_reserve *spare;

void __wrap_journal_request_release(journal_request *q)
{
    fake *f = is_fake(q);
    if (!f) {
        __real_journal_request_release(q);
        return;
    }
    if (f == &recovery_fake) {
        for (; item_next < item_count; item_next++)
            if (items[item_next].kind == JOURNAL_BUFFER && items[item_next].value.buffer.tree)
                piece_close(items[item_next].value.buffer.tree);
        if (img.bytes) {
            base_arena_free(&img.arena);
            free(img.bytes);
        }
        memset(&img, 0, sizeof img);
    }
}

static journal_frame frame_at(size_t at)
{
    journal_frame f;
    uint64_t seq = 0;
    for (int i = 0; i < 8; i++) seq |= (uint64_t)img.bytes[at + 16 + (size_t)i] << (8 * i);
    NEED(journal_record_decode(img.bytes + at, img.size - at, at - JOURNAL_PREAMBLE_BYTES, seq, &f) ==
         JOURNAL_CODEC_OK);
    return f;
}

static void put_text(text *t, uint64_t off, uint64_t del, const uint8_t *p, size_t n)
{
    NEED(off <= t->n && del <= t->n - off);
    size_t want = t->n - (size_t)del + n;
    if (want > t->cap) {
        t->cap = want * 2u;
        t->p = realloc(t->p, t->cap);
        NEED(t->p);
    }
    if (t->n - off - del) memmove(t->p + off + n, t->p + off + del, t->n - (size_t)(off + del));
    if (n) memcpy(t->p + off, p, n);
    t->n = want;
}

static bool path_read(const uint8_t *path, size_t len, struct stat *st, text *out)
{
    char name[OS_PATH_MAX];
    memcpy(name, path, len);
    name[len] = 0;
    int fd = open(name, O_RDONLY | O_CLOEXEC);
    if (fd < 0 || fstat(fd, st) != 0) {
        if (fd >= 0) close(fd);
        return false;
    }
    out->n = 0;
    uint8_t buffer[65536];
    for (ssize_t k; (k = read(fd, buffer, sizeof buffer)) > 0;) put_text(out, out->n, 0, buffer, (size_t)k);
    close(fd);
    return true;
}

static int64_t ns(struct timespec t) { return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec; }

static bool same_file(const journal_wire_identity *w, const struct stat *st)
{
    return w->volume == st->st_dev && w->index_low == st->st_ino && w->size == (uint64_t)st->st_size &&
           w->mtime_ns == ns(st->st_mtim) && w->ctime_ns == ns(st->st_ctim);
}

/* The bytes a declaration names, if the file still has them. */
static bool generation_bytes(size_t declaration, text *out)
{
    journal_generation g;
    if (!declaration) return false;
    journal_frame f = frame_at(declaration);
    struct stat st;
    return journal_generation_decode(&f, &g) == JOURNAL_CODEC_OK &&
           path_read(g.location, g.location_len, &st, out) && same_file(&g.identity, &st) &&
           journal_crc32c(out->p, g.prefix_len) == g.prefix_crc32c;
}

static bool apply(text *t, const journal_operation *op)
{
    for (const journal_frame_ref *r = op->frames; r; r = r->next) {
        journal_frame f = frame_at(r->offset);
        journal_insert in;
        journal_delete del;
        journal_restore re;
        if (journal_insert_decode(&f, &in) == JOURNAL_CODEC_OK) put_text(t, in.destination, 0, in.bytes, in.len);
        else if (journal_delete_decode(&f, &del) == JOURNAL_CODEC_OK) put_text(t, del.destination, del.len, NULL, 0);
        else if (journal_restore_decode(&f, &re) == JOURNAL_CODEC_OK) {
            text src = { 0 };
            bool ok = generation_bytes(r->declaration, &src) && re.source_offset + re.len <= src.n;
            if (ok) put_text(t, re.destination, 0, src.p + re.source_offset, (size_t)re.len);
            free(src.p);
            if (!ok) return false;
        }
    }
    return true;
}

typedef struct member {
    uint64_t owner, current, saved;
    text t;
    bool resolved, wanted;
    journal_target target;
    bool has_target;
    journal_frame target_frame, view_frame;
} member;

static bool origin_text(const journal_origin *o, member *m)
{
    const journal_operation *src = o->source;
    m->t.n = 0;
    switch (o->test) {
    case JOURNAL_VERIFIED_BASE: {
        journal_base b;
        journal_frame f = frame_at(src->final);
        NEED(journal_base_decode(&f, &b) == JOURNAL_CODEC_OK);
        m->current = m->saved = b.content_id;
        return b.generation_key == 0 || generation_bytes(src->declaration, &m->t);
    }
    case JOURNAL_INDEPENDENT_TEXT:
        for (const journal_frame_ref *r = src->frames; r; r = r->next) {
            journal_frame f = frame_at(r->offset);
            journal_checkpoint c;
            journal_insert in;
            if (journal_checkpoint_decode(&f, &c) == JOURNAL_CODEC_OK) {
                m->current = c.content_id;
                m->saved = c.flags & JOURNAL_CHECKPOINT_HAS_SAVED ? c.saved_content_id : 0;
            } else if (journal_insert_decode(&f, &in) == JOURNAL_CODEC_OK) {
                put_text(&m->t, in.destination, 0, in.bytes, in.len);
            }
        }
        return true;
    case JOURNAL_INSTALLED_WITNESS: {
        journal_save s;
        const journal_operation *p = src->prepared ? src->prepared : src;
        journal_frame f = frame_at(p->final);
        NEED(journal_save_decode(&f, &s) == JOURNAL_CODEC_OK && s.phase == JOURNAL_SAVE_PREPARED);
        struct stat st;
        bool ok = path_read(s.prepared.path, s.prepared.path_len, &st, &m->t) &&
                  s.prepared.witness.index_low == st.st_ino && s.prepared.witness.volume == st.st_dev &&
                  s.prepared.witness.size == (uint64_t)st.st_size &&
                  journal_crc32c(m->t.p, m->t.n) == s.prepared.witness.content_crc32c;
        if (!ok) return false;
        m->current = m->saved = s.prepared.saved_content_id;
        m->target = (journal_target){ .binding = JOURNAL_TARGET_BOUND, .presence = JOURNAL_PRESENT,
            .expected = { st.st_dev, st.st_ino, 0, (uint64_t)st.st_size, ns(st.st_mtim), ns(st.st_ctim) },
            .path = s.prepared.path, .path_len = s.prepared.path_len };
        m->has_target = true;
        return true;
    }
    case JOURNAL_EXPECTED_BINDING: break;   /* its bytes are an older origin's */
    }
    return false;
}

static void rebuild(member *m, const journal_owner_plan *plan)
{
    for (const journal_operation *op = img.plan.operations; op; op = op->next) {
        if (op->owner != m->owner || op->use != JOURNAL_ELIGIBLE || !op->final) continue;
        journal_frame f = frame_at(op->final);
        if (f.type == JOURNAL_REC_TARGET) {
            NEED(journal_target_decode(&f, &m->target) == JOURNAL_CODEC_OK);
            m->has_target = true;
        } else if (f.type == JOURNAL_REC_VIEW) {
            m->view_frame = f;
        }
    }
    for (const journal_origin *o = plan ? plan->origins : NULL; o && !m->resolved; o = o->older) {
        if (!origin_text(o, m)) continue;
        m->resolved = true;
        for (const journal_operation *op = plan->commands; op && m->resolved; op = op->next_owner_command) {
            if (op->final_sequence <= o->covered || op->use != JOURNAL_ELIGIBLE) continue;
            m->resolved = apply(&m->t, op);
            m->current++;
        }
    }
    if (!m->resolved) m->current = m->saved = 0;
}

static void item(journal_recovery_item it)
{
    NEED(item_count < ITEMS_MAX);
    items[item_count++] = it;
}

/* ---- the fresh image ----------------------------------------------------- */

static void route(const work_msg *m, void *ud) { NEED(journal_receive(ud, m)); }

static journal_position wait_for(journal *j, work_pool *pool, journal_request *q)
{
    journal_result r;
    while ((r = __real_journal_request_result(q)).status == JOURNAL_WAIT) {
        (void)work_mailbox_drain(pool, route, j);
        journal_service(j);
    }
    NEED(r.status == JOURNAL_OK);
    __real_journal_request_release(q);
    return r.position;
}

static journal_position put(journal *j, work_pool *pool, journal_record_type type, uint64_t owner,
                            const uint8_t *p, size_t n)
{
    journal_record r = { type, owner, p, n };
    journal_request *q;
    NEED(journal_append(j, &r, &q) == JOURNAL_OK);
    return wait_for(j, pool, q);
}

static journal *fresh(const char *path, work_pool *pool)
{
    uint8_t preamble[JOURNAL_PREAMBLE_BYTES];
    int fd = open(path, O_RDWR | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    if (fd < 0) return NULL;
    journal_preamble_encode(preamble, 0, 0);
    NEED(pwrite(fd, preamble, sizeof preamble, 0) == (ssize_t)sizeof preamble);
    os_file f = os_file_from_fd(fd);
    journal_writer_start start = { .file_end = JOURNAL_PREAMBLE_BYTES, .byte_limit = INT64_MAX };
    journal *j;
    NEED(journal_writer_open(&j, &f, &start, pool) == JOURNAL_OK);
    return j;
}

static void carry(journal *j, work_pool *pool, const member *m)
{
    uint8_t p[5000];
    size_t n = 0;
    NEED(journal_base_encode(p, sizeof p, &n, &(journal_base){ 0, m->current }) == JOURNAL_CODEC_OK);
    (void)put(j, pool, JOURNAL_REC_BASE, m->owner, p, n);
    if (m->has_target) {
        NEED(journal_target_encode(p, sizeof p, &n, &m->target) == JOURNAL_CODEC_OK);
        (void)put(j, pool, JOURNAL_REC_TARGET, m->owner, p, n);
    }
    if (m->view_frame.total_len)
        (void)put(j, pool, JOURNAL_REC_VIEW, m->owner, m->view_frame.payload, m->view_frame.payload_len);
    piece_tree *t;
    piece_snapshot *s;
    journal_request *q;
    NEED(piece_open_copy(spare, m->t.p, m->t.n, &t) == PIECE_OK && piece_snapshot_take(t, &s) == PIECE_OK);
    NEED(journal_checkpoint_request(j, m->owner, s, (journal_checkpoint_goal){ .current_id = m->current,
         .saved_id = m->saved }, NULL, NULL, NULL, &q) == JOURNAL_OK);
    (void)wait_for(j, pool, q);
    piece_snapshot_release(s);
    piece_close(t);
}

static journal *rewrite(const char *path, work_pool *pool, piece_reserve *reserve)
{
    static journal_tabs_entry tabs[2048];
    static member members[2048];
    uint32_t count = 0, active = JOURNAL_TABS_NO_ACTIVE;
    size_t bound = img.size / JOURNAL_HEADER_BYTES;
    size_t n = 0;
    uint8_t payload[2048 * 12 + 8];
    journal_frame tabs_frame = { 0 };
    char aside[OS_PATH_MAX + 16], work[OS_PATH_MAX + 16];
    NEED(base_arena_init(&img.arena, journal_plan_workspace_size(bound, bound, bound, bound)) == 0);
    journal_codec_err e = journal_plan_read(img.bytes, img.size, &img.arena, &img.plan);
    NEED(img.plan.prefix.valid_bytes >= JOURNAL_PREAMBLE_BYTES);
    recovery_fake.next.status = e == JOURNAL_CODEC_OK ? JOURNAL_OK : JOURNAL_DAMAGED;
    for (const journal_operation *op = img.plan.operations; op; op = op->next) {
        if (op->owner != 0 || op->use != JOURNAL_ELIGIBLE || !op->final) continue;
        journal_frame f = frame_at(op->final);
        if (f.type == JOURNAL_REC_TABS) tabs_frame = f;
    }
    if (tabs_frame.total_len)
        NEED(journal_tabs_decode(&tabs_frame, tabs, 2048, &count, &active) == JOURNAL_CODEC_OK);
    (void)snprintf(work, sizeof work, "%s.new", path);
    (void)snprintf(aside, sizeof aside, "%s.before", path);
    journal *j = fresh(work, pool);
    NEED(j);
    uint64_t high = img.plan.buffer_high_water;
    for (uint64_t owner = 0; owner < high;) NEED(journal_new_owner(j, &owner) == JOURNAL_OK);
    for (uint32_t i = 0; i < count; i++) {
        member *m = &members[i];
        *m = (member){ .owner = tabs[i].buffer_id };
        const journal_owner_plan *plan = img.plan.owners;
        while (plan && plan->owner != m->owner) plan = plan->next;
        rebuild(m, plan);
        journal_recovery_item it = { .kind = JOURNAL_BUFFER };
        it.value.buffer.owner = m->owner;
        it.value.buffer.current_id = m->current;
        it.value.buffer.saved_id = m->saved;
        if (m->resolved) {
            NEED(piece_open_copy(reserve, m->t.p, m->t.n, &it.value.buffer.tree) == PIECE_OK);
            carry(j, pool, m);
        } else if (recovery_fake.next.status == JOURNAL_OK) {
            recovery_fake.next.status = JOURNAL_SOURCE;
        }
        item(it);
    }
    static uint8_t frames[2048][5000];
    for (uint32_t i = 0; i < count; i++) {
        member *m = &members[i];
        if (m->has_target) {
            NEED(journal_target_encode(frames[i], sizeof frames[i], &n, &m->target) == JOURNAL_CODEC_OK);
            journal_frame f = { .type = JOURNAL_REC_TARGET, .buffer_id = m->owner, .payload = frames[i],
                                .payload_len = n, .total_len = n + JOURNAL_HEADER_BYTES };
            item((journal_recovery_item){ .kind = JOURNAL_CONTROL, .value.control = f });
        }
        if (m->view_frame.total_len)
            item((journal_recovery_item){ .kind = JOURNAL_CONTROL, .value.control = m->view_frame });
    }
    if (tabs_frame.total_len) {
        item((journal_recovery_item){ .kind = JOURNAL_CONTROL, .value.control = tabs_frame });
        NEED(journal_tabs_encode(payload, sizeof payload, &n, tabs, count, active) == JOURNAL_CODEC_OK);
        (void)put(j, pool, JOURNAL_REC_TABS, 0, payload, n);
    }
    if (recovery_fake.next.status != JOURNAL_OK) {
        static char name[OS_PATH_MAX + 16];
        memcpy(name, aside, sizeof name);
        journal_recovery_item it = { .kind = JOURNAL_EVIDENCE };
        it.value.evidence.reason = recovery_fake.next.status;
        it.value.evidence.name = name;
        it.value.evidence.image = img.bytes;
        it.value.evidence.size = img.size;
        item(it);
    }
    for (uint32_t i = 0; i < count; i++) free(members[i].t.p);
    NEED(rename(path, aside) == 0 && rename(work, path) == 0);
    return j;
}

/* ---- the signed calls ---------------------------------------------------- */

journal_err journal_recover(journal **out, const char *path, work_pool *pool, piece_reserve *reserve,
                            journal_request **recovery)
{
    app_script_map();
    item_count = item_next = 0;
    recovery_fake = (fake){ .result.status = JOURNAL_WAIT, .pool = pool, .left = 1 };
    recovery_fake.next.status = JOURNAL_OK;
    NEED(piece_reserve_create(&spare) == PIECE_OK);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    struct stat st = { 0 };
    if (fd >= 0) {
        NEED(fstat(fd, &st) == 0);
        img.size = (size_t)st.st_size;
        img.bytes = malloc(img.size + 1u);
        NEED(img.bytes && pread(fd, img.bytes, img.size, 0) == st.st_size);
        close(fd);
    }
    if (st.st_size >= (off_t)JOURNAL_PREAMBLE_BYTES) *out = rewrite(path, pool, reserve);
    else *out = fresh(path, pool);
    piece_reserve_destroy(spare);
    if (!*out) return JOURNAL_IO;
    int scripted = atomic_load(&app_script_shared->recover_status);
    if (scripted) recovery_fake.next.status = (journal_err)scripted;
    fake_arm(&recovery_fake);
    *recovery = (journal_request *)(void *)&recovery_fake;
    return JOURNAL_OK;
}

bool journal_recovery_next(journal_request *q, journal_recovery_item *out)
{
    NEED(is_fake(q) == &recovery_fake);
    if (item_next == item_count) return false;
    *out = items[item_next++];
    return true;
}

static work_pool *rotation_pool;

journal_err journal_rotate(journal *j, journal_request **out)
{
    (void)j;
    if (app_script_once(&app_script_shared->rotate_waits)) return JOURNAL_WAIT;
    atomic_fetch_add(&app_script_shared->rotations, 1);
    rotation_pool = recovery_fake.pool;
    rotation_fake = (fake){ .result.status = JOURNAL_WAIT, .pool = rotation_pool, .left = 2 };
    rotation_fake.next = (journal_result){ .status = JOURNAL_OK, .publication = JOURNAL_VISIBLE };
    fake_arm(&rotation_fake);
    *out = (journal_request *)(void *)&rotation_fake;
    return JOURNAL_OK;
}

/* ---- faults beneath the real writer and the file worker ------------------ */

os_err __real_os_file_sync_data(os_file *f);
os_err __wrap_os_file_sync_data(os_file *f);
os_err __wrap_os_file_sync_data(os_file *f)
{
    app_script_hold(&app_script_shared->hold_sync, &app_script_shared->sync_waiting);
    atomic_fetch_add(&app_script_shared->syncs, 1);
    if (app_script_once(&app_script_shared->fail_sync)) return OS_E_IO;
    return __real_os_file_sync_data(f);
}

os_err __real_os_file_pwrite_once(os_file *f, const void *buf, size_t n, uint64_t offset, size_t *done);
os_err __wrap_os_file_pwrite_once(os_file *f, const void *buf, size_t n, uint64_t offset, size_t *done);
os_err __wrap_os_file_pwrite_once(os_file *f, const void *buf, size_t n, uint64_t offset, size_t *done)
{
    atomic_fetch_add(&app_script_shared->appends, 1);
    if (app_script_once(&app_script_shared->torn_appends)) {
        (void)__real_os_file_pwrite_once(f, buf, n / 2u, offset, done);
        return OS_E_NOSPC;
    }
    return __real_os_file_pwrite_once(f, buf, n, offset, done);
}

os_err __real_os_path_canonical(const char *path, char *out, size_t cap);
os_err __wrap_os_path_canonical(const char *path, char *out, size_t cap);
os_err __wrap_os_path_canonical(const char *path, char *out, size_t cap)
{
    app_script_hold(&app_script_shared->hold_canonical, &app_script_shared->acquire_waiting);
    return __real_os_path_canonical(path, out, cap);
}

int __real_file_open_begin(file *f, work_pool *pool, const char *path, const file_open_opts *opts);
int __wrap_file_open_begin(file *f, work_pool *pool, const char *path, const file_open_opts *opts);
int __wrap_file_open_begin(file *f, work_pool *pool, const char *path, const file_open_opts *opts)
{
    file_open_opts o = *opts;
    o.copy_threshold = atomic_load(&app_script_shared->map_from);
    return __real_file_open_begin(f, pool, path, &o);
}
