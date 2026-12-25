/* Shared fixture of the recovery suites (v2-0fv.29): a named journal in its
 * own directory under build/journal-tests, real source files beside it, and a
 * restart that drains every recovery item. A crash is a writer that is simply
 * left alone: nothing it holds is settled, no byte is written after it. */
#ifndef TESTS_JOURNAL_RECOVER_FIXTURE_H
#define TESTS_JOURNAL_RECOVER_FIXTURE_H

#include "journal_fixture.h"
#include "file/file.h"

#include <dirent.h>

#define ITEMS 64u

typedef struct place { char dir[128], path[192]; } place;

typedef struct found_buffer {
    uint64_t owner, current_id, saved_id;
    piece_tree *tree;
    journal_cutoff *pending;
    bool explained; /* an EVIDENCE of its own follows */
} found_buffer;

typedef struct session {
    rig r;
    piece_reserve *reserve;
    journal_request *recovery; /* held: items borrow from it */
    journal_result result;
    size_t buffers, controls, damages;
    found_buffer buffer[ITEMS];
    journal_frame control[4 * ITEMS];
    const uint8_t *image; /* of the last EVIDENCE */
    size_t image_size;
    char name[4096];      /* of the damage evidence */
} session;

static inline place place_new(void)
{
    static unsigned serial;
    place p;
    (void)mkdir("build", 0777);
    (void)mkdir("build/journal-tests", 0777);
    char here[96];
    REQUIRE(getcwd(here, sizeof here) != NULL);
    REQUIRE(snprintf(p.dir, sizeof p.dir, "%s/build/journal-tests/%ld-%u", here, (long)getpid(), serial++) <
            (int)sizeof p.dir);
    REQUIRE(mkdir(p.dir, 0700) == 0);
    REQUIRE(snprintf(p.path, sizeof p.path, "%s/journal", p.dir) < (int)sizeof p.path);
    return p;
}

/* Removes the files of one place, then the place: flat, its own, no recursion. */
static inline void place_remove(const place *p)
{
    DIR *d = opendir(p->dir);
    REQUIRE(d != NULL);
    for (struct dirent *e; (e = readdir(d));) {
        if (!strcmp(e->d_name, ".") || !strcmp(e->d_name, "..")) continue;
        REQUIRE(unlinkat(dirfd(d), e->d_name, 0) == 0);
    }
    closedir(d);
    REQUIRE(rmdir(p->dir) == 0);
}

static inline void put_file(const char *path, const void *bytes, size_t n)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
    REQUIRE(fd >= 0 && write(fd, bytes, n) == (ssize_t)n && close(fd) == 0);
}

static inline uint8_t *get_file(const char *path, size_t *n)
{
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    struct stat st;
    REQUIRE(fd >= 0 && fstat(fd, &st) == 0);
    uint8_t *p = malloc((size_t)st.st_size + 1);
    REQUIRE(p != NULL && read(fd, p, (size_t)st.st_size) == st.st_size && close(fd) == 0);
    *n = (size_t)st.st_size;
    return p;
}

static inline void session_route(const work_msg *m, void *ud)
{
    (void)journal_receive(ud, m); /* the rest belongs to a crashed writer */
}

static inline void session_turn(session *s)
{
    (void)work_mailbox_drain(s->r.pool, session_route, s->r.j);
    journal_service(s->r.j);
}

static inline journal_result session_wait(session *s, const journal_request *q)
{
    for (;;) {
        journal_result got = journal_request_result(q);
        if (got.status != JOURNAL_WAIT) return got;
        session_turn(s);
        if (!journal_runnable(s->r.j)) os_sleep_ns(20000);
    }
}

static inline journal_result session_finish(session *s, journal_request *q)
{
    journal_result got = session_wait(s, q);
    journal_request_release(q);
    return got;
}

/* The recovery has begun: takes every item. */
static inline void session_take(session *s, const char *path)
{
    REQUIRE(journal_request_result(s->recovery).status == JOURNAL_WAIT);
    REQUIRE(journal_state(s->r.j) == JOURNAL_RECOVERING);
    s->result = session_wait(s, s->recovery);
    journal_recovery_item item;
    while (journal_recovery_next(s->recovery, &item)) {
        switch (item.kind) {
        case JOURNAL_BUFFER:
            REQUIRE(s->controls == 0 && s->buffers < ITEMS);
            s->buffer[s->buffers++] =
                (found_buffer){.owner = item.value.buffer.owner, .current_id = item.value.buffer.current_id,
                               .saved_id = item.value.buffer.saved_id, .tree = item.value.buffer.tree,
                               .pending = item.value.buffer.pending};
            break;
        case JOURNAL_CONTROL:
            REQUIRE(s->controls < 4 * ITEMS);
            s->control[s->controls++] = item.value.control;
            break;
        case JOURNAL_EVIDENCE:
            s->image = item.value.evidence.image;
            s->image_size = item.value.evidence.size;
            if (item.value.evidence.reason == JOURNAL_DAMAGED) {
                s->damages++;
                REQUIRE(strlen(item.value.evidence.name) < sizeof s->name);
                memcpy(s->name, item.value.evidence.name, strlen(item.value.evidence.name) + 1);
            } else {
                REQUIRE(s->buffers > 0 && !s->buffer[s->buffers - 1].tree);
                REQUIRE(!strcmp(item.value.evidence.name, path));
                s->buffer[s->buffers - 1].explained = true;
            }
            break;
        }
    }
    for (size_t i = 0; i < s->buffers; i++) REQUIRE((s->buffer[i].tree == NULL) == s->buffer[i].explained);
    s->r.fd = open(path, O_RDWR | O_CLOEXEC);
}

/* Starts recovery and takes every item. limit 0: none. */
static inline void session_start(session *s, work_pool *pool, piece_reserve *reserve, const char *path,
                                 uint64_t limit)
{
    *s = (session){.r = {.pool = pool, .fd = -1}, .reserve = reserve};
    REQUIRE((limit ? journal_recover_within(&s->r.j, path, pool, reserve, limit, &s->recovery)
                   : journal_recover(&s->r.j, path, pool, reserve, &s->recovery)) == JOURNAL_OK);
    session_take(s, path);
}

static inline found_buffer *session_buffer(session *s, uint64_t owner)
{
    for (size_t i = 0; i < s->buffers; i++)
        if (s->buffer[i].owner == owner) return &s->buffer[i];
    return NULL;
}

static inline bool tree_is(piece_tree *t, const void *want, size_t n)
{
    const piece_view *v = piece_tree_view(t);
    if (piece_length(v) != n) return false;
    piece_iter it;
    piece_iter_init(&it, v, 0);
    const uint8_t *run;
    size_t at = 0;
    for (size_t k; (k = piece_iter_next(&it, &run)); at += k)
        if (memcmp(run, (const uint8_t *)want + at, k)) return false;
    return at == n;
}

static inline bool text_is(session *s, uint64_t owner, const void *want, size_t n)
{
    found_buffer *b = session_buffer(s, owner);
    return b && b->tree && tree_is(b->tree, want, n);
}

/* What the image alone says about owner: its last record of that type. */
static inline const journal_frame *session_control(session *s, uint64_t owner, journal_record_type type)
{
    const journal_frame *f = NULL;
    for (size_t i = 0; i < s->controls; i++)
        if (s->control[i].buffer_id == owner && s->control[i].type == type) f = &s->control[i];
    return f;
}

static inline void session_drop(session *s)
{
    for (size_t i = 0; i < s->buffers; i++) {
        if (s->buffer[i].pending) journal_cutoff_release(s->buffer[i].pending);
        if (s->buffer[i].tree) piece_close(s->buffer[i].tree);
    }
    s->buffers = 0;
    if (s->recovery) journal_request_release(s->recovery);
    s->recovery = NULL;
}

static inline void session_close(session *s)
{
    session_drop(s);
    while (journal_close(s->r.j) != JOURNAL_OK) {
        session_turn(s);
        os_sleep_ns(20000);
    }
    if (s->r.fd >= 0) close(s->r.fd);
}

/* ---- records by hand ---- */
static inline journal_wire_identity identity_of(const char *path)
{
    os_stat st;
    REQUIRE(os_stat_path(path, 0, &st) == OS_OK);
    return (journal_wire_identity){st.id.volume, st.id.index[0], st.id.index[1], st.size, st.mtime_ns, st.ctime_ns};
}

static inline journal_generation generation_of(const char *path, uint64_t key)
{
    uint8_t prefix[JOURNAL_PREFIX_BYTES];
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    ssize_t n = fd < 0 ? -1 : pread(fd, prefix, sizeof prefix, 0);
    REQUIRE(n >= 0 && close(fd) == 0);
    return (journal_generation){.key = key, .identity = identity_of(path), .prefix_len = (uint32_t)n,
                                .prefix_crc32c = journal_crc32c(prefix, (size_t)n),
                                .location = (const uint8_t *)path, .location_len = strlen(path)};
}

/* What a suite does when a record of submit is held; NULL: that is a failure. */
static void (*submit_held)(rig *r);

static inline journal_result submit(rig *r, journal_record_type type, uint64_t owner, const uint8_t *p, size_t n)
{
    journal_request *q = NULL;
    journal_record rec = {.type = type, .owner = owner, .payload = p, .payload_len = n};
    REQUIRE(journal_append(r->j, &rec, &q) == JOURNAL_OK);
    if (submit_held && journal_request_result(q).status == JOURNAL_WAIT) submit_held(r);
    journal_result got = journal_request_result(q);
    REQUIRE(got.status == JOURNAL_OK);
    journal_request_release(q);
    return got;
}

static inline void submit_base(rig *r, uint64_t owner, uint64_t key, uint64_t id)
{
    uint8_t p[16];
    size_t n = 0;
    journal_base b = {.generation_key = key, .content_id = id};
    REQUIRE(journal_base_encode(p, sizeof p, &n, &b) == JOURNAL_CODEC_OK);
    (void)submit(r, JOURNAL_REC_BASE, owner, p, n);
}

/* Opens path in owner: GENERATION (or its live key) and BASE. */
static inline uint64_t submit_open(rig *r, uint64_t owner, const char *path, uint64_t id)
{
    journal_generation g = generation_of(path, 999);
    journal_request *q = NULL;
    uint64_t key = 0;
    REQUIRE(journal_source_key(r->j, &g, &key, &q) == JOURNAL_OK && key);
    if (q) journal_request_release(q);
    submit_base(r, owner, key, id);
    return key;
}

static inline void submit_target(rig *r, uint64_t owner, const char *path)
{
    uint8_t p[60 + 4096];
    size_t n = 0;
    journal_target t = {.binding = JOURNAL_TARGET_BOUND, .presence = JOURNAL_PRESENT, .expected = identity_of(path),
                        .path = (const uint8_t *)path, .path_len = strlen(path)};
    REQUIRE(journal_target_encode(p, sizeof p, &n, &t) == JOURNAL_CODEC_OK);
    (void)submit(r, JOURNAL_REC_TARGET, owner, p, n);
}

static inline void submit_view(rig *r, uint64_t owner, uint8_t tag)
{
    uint8_t p[5] = {1, 0, 0, 0, tag};
    (void)submit(r, JOURNAL_REC_VIEW, owner, p, sizeof p);
}

static inline void submit_tabs(rig *r, const uint64_t *ids, uint32_t count)
{
    uint8_t p[8 + 12 * ITEMS];
    journal_tabs_entry e[ITEMS];
    size_t n = 0;
    for (uint32_t i = 0; i < count; i++) e[i] = (journal_tabs_entry){ids[i], JOURNAL_TABS_OPEN};
    REQUIRE(journal_tabs_encode(p, sizeof p, &n, e, count, count ? 0 : JOURNAL_TABS_NO_ACTIVE) == JOURNAL_CODEC_OK);
    (void)submit(r, JOURNAL_REC_TABS, 0, p, n);
}

static inline void submit_delete(rig *r, uint64_t owner, uint64_t at, uint64_t len)
{
    journal_command *c = NULL;
    size_t n = 0;
    REQUIRE(journal_command_begin(r->j, owner, (journal_member_claim){0}, JOURNAL_REC_DELETE, 16, &c) == JOURNAL_OK);
    journal_delete d = {at, len};
    REQUIRE(journal_delete_encode(journal_command_payload(c), 16, &n, &d) == JOURNAL_CODEC_OK);
    journal_request_release(journal_command_final(c));
}

static inline void submit_insert(rig *r, uint64_t owner, uint64_t at, const char *text)
{
    journal_command *c = key_begin(r, owner, strlen(text));
    fill_insert(c, at, text, strlen(text));
    journal_request_release(journal_command_final(c));
}

static inline void submit_restore(rig *r, uint64_t owner, uint64_t at, uint64_t key, uint64_t from, uint64_t len)
{
    journal_command *c = NULL;
    size_t n = 0;
    REQUIRE(journal_command_begin(r->j, owner, (journal_member_claim){0}, JOURNAL_REC_RESTORE_BASE_RANGE, 32, &c) ==
            JOURNAL_OK);
    journal_restore v = {at, key, from, len};
    REQUIRE(journal_restore_encode(journal_command_payload(c), 32, &n, &v) == JOURNAL_CODEC_OK);
    journal_request_release(journal_command_final(c));
}

/* A whole checkpoint of owner with this text. */
static inline journal_result submit_checkpoint(session *s, uint64_t owner, const void *text, size_t n,
                                               uint64_t id, uint64_t saved, const journal_target *target)
{
    piece_tree *t = NULL;
    piece_snapshot *snap = NULL;
    journal_request *q = NULL;
    REQUIRE(piece_open_copy(s->reserve, text, n, &t) == PIECE_OK && piece_snapshot_take(t, &snap) == PIECE_OK);
    REQUIRE(journal_checkpoint_request(s->r.j, owner, snap, (journal_checkpoint_goal){.current_id = id, .saved_id = saved},
                                       target, NULL, NULL, &q) == JOURNAL_OK);
    journal_result got = session_finish(s, q);
    REQUIRE(got.status == JOURNAL_OK);
    piece_snapshot_release(snap);
    piece_close(t);
    return got;
}

/* ---- a save by hand: file bytes, then its records ---- */
typedef struct saving {
    uint64_t owner, id;
    char path[256], temp[256];
    size_t size;
    journal_capture_info info;
    journal_cutoff *cutoff;
    journal_save_witness witness;
} saving;

/* Captures owner and writes its text to a temp beside path. */
static inline void saving_begin(rig *r, saving *v, uint64_t owner, uint64_t displaced, const char *path,
                                const void *text, size_t n, uint64_t id)
{
    *v = (saving){.owner = owner, .id = id, .size = n};
    REQUIRE(snprintf(v->path, sizeof v->path, "%s", path) < (int)sizeof v->path);
    REQUIRE(snprintf(v->temp, sizeof v->temp, "%s.tmp", path) < (int)sizeof v->temp);
    REQUIRE(journal_capture(r->j, owner, displaced, strlen(path), &v->info, &v->cutoff) == JOURNAL_OK);
    put_file(v->temp, text, n);
    journal_wire_identity w = identity_of(v->temp);
    v->witness = (journal_save_witness){w.volume, w.index_low, w.index_high, w.size, journal_crc32c(text, n)};
}

static inline journal_result submit_save(rig *r, uint64_t owner, const journal_save *s)
{
    uint8_t p[136 + 4096];
    size_t n = 0;
    REQUIRE(journal_save_encode(p, sizeof p, &n, s) == JOURNAL_CODEC_OK);
    return submit(r, JOURNAL_REC_SAVE, owner, p, n);
}

static inline journal_result saving_prepared(rig *r, const saving *v)
{
    journal_save s = {.phase = JOURNAL_SAVE_PREPARED, .token = v->info.token};
    s.prepared = (struct journal_save_prepared){
        .previous_key = v->info.prior_key, .new_key = v->info.new_key, .snapshot_sequence = v->info.position.sequence,
        .saved_content_id = v->id, .expected_presence = JOURNAL_ABSENT, .witness = v->witness,
        .path = (const uint8_t *)v->path, .path_len = strlen(v->path)};
    if (access(v->path, F_OK) == 0) {
        s.prepared.expected_presence = JOURNAL_PRESENT;
        s.prepared.expected = identity_of(v->path);
    }
    return submit_save(r, v->owner, &s);
}

static inline journal_result submit_generation(rig *r, const journal_generation *g)
{
    uint8_t p[72 + 4096];
    size_t n = 0;
    REQUIRE(journal_generation_encode(p, sizeof p, &n, g) == JOURNAL_CODEC_OK);
    return submit(r, JOURNAL_REC_GENERATION, 0, p, n);
}

static inline journal_result saving_declared(rig *r, const saving *v)
{
    journal_generation g = generation_of(v->path, v->info.new_key);
    return submit_generation(r, &g);
}

static inline journal_result saving_finished(rig *r, const saving *v)
{
    journal_save s = {.phase = JOURNAL_SAVE_FINISHED, .token = v->info.token};
    s.finished = (struct journal_save_finished){
        .installed_key = v->info.new_key, .snapshot_sequence = v->info.position.sequence, .saved_content_id = v->id,
        .path = (const uint8_t *)v->path, .path_len = strlen(v->path)};
    return submit_save(r, v->owner, &s);
}

static inline journal_result submit_cancelled(rig *r, uint64_t owner, uint64_t token, uint64_t checkpoint,
                                              uint64_t saved)
{
    journal_save s = {.phase = JOURNAL_SAVE_CANCELLED, .token = token};
    s.cancelled = (struct journal_save_cancelled){
        .checkpoint_commit_sequence = checkpoint, .saved_content_id = saved,
        .outcome = checkpoint ? JOURNAL_SAVE_CANCEL_CONFLICT : JOURNAL_SAVE_CANCEL_PRIOR_TARGET,
        .flags = saved ? JOURNAL_SAVE_CANCEL_HAS_SAVED : 0};
    return submit_save(r, owner, &s);
}

/* A whole save that nothing disturbs. */
static inline uint64_t save_all(rig *r, uint64_t owner, uint64_t displaced, const char *path, const void *text,
                                size_t n, uint64_t id)
{
    saving v;
    saving_begin(r, &v, owner, displaced, path, text, n, id);
    (void)saving_prepared(r, &v);
    REQUIRE(rename(v.temp, v.path) == 0);
    (void)saving_declared(r, &v);
    (void)saving_finished(r, &v);
    journal_cutoff_release(v.cutoff);
    return v.info.new_key;
}

/* Replaces what a name stands for, as another program's save does. */
static inline void put_foreign(const char *path, const void *bytes, size_t n)
{
    char temp[256];
    REQUIRE(snprintf(temp, sizeof temp, "%s.other", path) < (int)sizeof temp);
    put_file(temp, bytes, n);
    REQUIRE(rename(temp, path) == 0);
}

/* Writes over a file in place and gives it its old mtime back: inode, size and
 * mtime stay, and only ctime tells. */
static inline void put_inside(const char *path, uint64_t at, const void *bytes, size_t n)
{
    struct stat old, now;
    REQUIRE(stat(path, &old) == 0);
    int fd = open(path, O_WRONLY | O_CLOEXEC);
    REQUIRE(fd >= 0 && pwrite(fd, bytes, n, (off_t)at) == (ssize_t)n);
    do { /* until the clock of the file system has moved */
        REQUIRE(futimens(fd, (struct timespec[2]){old.st_atim, old.st_mtim}) == 0 && fstat(fd, &now) == 0);
    } while (now.st_ctim.tv_sec == old.st_ctim.tv_sec && now.st_ctim.tv_nsec == old.st_ctim.tv_nsec);
    REQUIRE(close(fd) == 0);
}

/* Moves ctime alone. */
static inline void change_mode(const char *path)
{
    struct stat old, now;
    REQUIRE(stat(path, &old) == 0);
    do {
        REQUIRE(chmod(path, old.st_mode ^ 0040) == 0 && stat(path, &now) == 0);
    } while (now.st_ctim.tv_sec == old.st_ctim.tv_sec && now.st_ctim.tv_nsec == old.st_ctim.tv_nsec);
}

#endif
