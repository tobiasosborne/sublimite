/* Shared fixture of the journal writer suites, fuzzer and bench: an unlinked
 * image under build/, the shared pool, the turn a UI loop would run, and
 * readers that judge the image only through the landed pure reader. Every
 * helper stops the process on a broken fixture. */
#ifndef TESTS_JOURNAL_FIXTURE_H
#define TESTS_JOURNAL_FIXTURE_H

#include "journal/journal.h"
#include "journal/writer.h"

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define REQUIRE(x) do { if (!(x)) { \
    fprintf(stderr, "%s:%d: FAIL %s\n", __FILE__, __LINE__, #x); exit(1); } } while (0)

typedef struct rig {
    work_pool *pool;
    journal *j;
    int fd; /* a second descriptor of the image, for reading */
    uint64_t high; /* the preamble's two high-waters */
} rig;

static inline int fixture_file(void)
{
    static unsigned serial;
    char path[128];
    (void)mkdir("build", 0777);
    (void)mkdir("build/journal-tests", 0777);
    REQUIRE(snprintf(path, sizeof path, "build/journal-tests/%ld-%u", (long)getpid(), serial++) > 0);
    int fd = open(path, O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    REQUIRE(fd >= 0 && unlink(path) == 0);
    return fd;
}

static inline work_pool *fixture_pool(void)
{
    work_pool *p = aligned_alloc(_Alignof(work_pool), sizeof *p);
    REQUIRE(p != NULL);
    memset(p, 0, sizeof *p);
    REQUIRE(work_pool_init(p, 1, 0) == 0);
    return p;
}

/* Opens a fresh image on fd. limit 0 means the whole file offset space. */
static inline void rig_open_fd(rig *r, work_pool *pool, int fd, uint64_t limit)
{
    uint8_t preamble[JOURNAL_PREAMBLE_BYTES];
    *r = (rig){.pool = pool, .fd = fd, .high = 0};
    journal_preamble_encode(preamble, 0, 0);
    REQUIRE(pwrite(fd, preamble, sizeof preamble, 0) == (ssize_t)sizeof preamble);
    os_file image = os_file_from_fd(fcntl(fd, F_DUPFD_CLOEXEC, 0));
    journal_writer_start start = {.file_end = JOURNAL_PREAMBLE_BYTES,
                                  .byte_limit = limit ? limit : (uint64_t)INT64_MAX};
    REQUIRE(journal_writer_open(&r->j, &image, &start, pool) == JOURNAL_OK);
}

static inline void rig_open(rig *r, work_pool *pool, uint64_t limit)
{
    rig_open_fd(r, pool, fixture_file(), limit);
}

static inline void fixture_route(const work_msg *m, void *ud)
{
    REQUIRE(journal_receive(ud, m));
}

/* One loop turn without input: mail, then the journal's share. */
static inline void rig_turn(rig *r)
{
    (void)work_mailbox_drain(r->pool, fixture_route, r->j);
    journal_service(r->j);
}

static inline journal_result rig_wait(rig *r, const journal_request *q)
{
    for (;;) {
        journal_result got = journal_request_result(q);
        if (got.status != JOURNAL_WAIT) return got;
        rig_turn(r);
        if (!journal_runnable(r->j)) os_sleep_ns(20000);
    }
}

static inline journal_result rig_finish(rig *r, journal_request *q)
{
    journal_result got = rig_wait(r, q);
    journal_request_release(q);
    return got;
}

static inline void rig_close(rig *r)
{
    while (journal_close(r->j) != JOURNAL_OK) {
        rig_turn(r);
        os_sleep_ns(20000);
    }
    close(r->fd);
}

static inline uint64_t rig_owner(rig *r)
{
    uint64_t owner = 0;
    REQUIRE(journal_new_owner(r->j, &owner) == JOURNAL_OK && owner != 0);
    return owner;
}

/* ---- the command owner's half ---- */
static inline journal_command *key_begin(rig *r, uint64_t owner, size_t n)
{
    journal_command *c = NULL;
    REQUIRE(journal_command_begin(r->j, owner, (journal_member_claim){0}, JOURNAL_REC_INSERT,
                                  8 + n, &c) == JOURNAL_OK);
    return c;
}

static inline void fill_insert(journal_command *c, uint64_t at, const void *bytes, size_t n)
{
    size_t len = 0;
    uint8_t *w = journal_command_payload(c);
    REQUIRE(w != NULL);
    journal_insert in = {.destination = at, .bytes = bytes, .len = n};
    REQUIRE(journal_insert_encode(w, 8 + n, &len, &in) == JOURNAL_CODEC_OK && len == 8 + n);
}

static inline journal_request *key(rig *r, uint64_t owner, uint64_t at, char ch)
{
    journal_command *c = key_begin(r, owner, 1);
    fill_insert(c, at, &ch, 1);
    return journal_command_final(c);
}

static inline void type_key(rig *r, uint64_t owner, uint64_t at, char ch)
{
    journal_request *q = key(r, owner, at, ch);
    REQUIRE(journal_request_result(q).status == JOURNAL_OK);
    journal_request_release(q);
}

/* A group of n one-byte INSERT members. */
static inline journal_err group_begin(rig *r, uint64_t owner, uint64_t n, journal_command **c)
{
    journal_member_claim m = {.count = n, .framed_bytes = n * 41, .largest_frame = 41};
    return journal_command_begin(r->j, owner, m, JOURNAL_REC_COMMAND_COMMIT, 0, c);
}

static inline journal_err member_insert(journal_command *c, uint64_t at, char ch)
{
    fill_insert(c, at, &ch, 1);
    return journal_command_member(c, JOURNAL_REC_COMMAND_INSERT, 9);
}

/* ---- the image, through the landed reader ---- */
typedef struct image {
    uint8_t *bytes;
    size_t size;
    base_arena arena;
    journal_logical_plan plan;
    journal_codec_err err;
} image;

static inline void image_read(image *im, int fd)
{
    struct stat st;
    REQUIRE(fstat(fd, &st) == 0);
    im->size = (size_t)st.st_size;
    im->bytes = malloc(im->size);
    REQUIRE(im->bytes != NULL && pread(fd, im->bytes, im->size, 0) == st.st_size);
    /* (P) No record is shorter than its header, so size / 32 bounds each count. */
    size_t n = im->size / JOURNAL_HEADER_BYTES;
    REQUIRE(base_arena_init(&im->arena, journal_plan_workspace_size(n, n, n, n)) == 0);
    im->err = journal_plan_read(im->bytes, im->size, &im->arena, &im->plan);
}

static inline void image_free(image *im)
{
    base_arena_free(&im->arena);
    free(im->bytes);
}

/* Physical records in order; false at the end of the certified prefix. */
static inline bool image_next(const image *im, size_t *at, uint64_t *seq, journal_frame *f)
{
    if (*at == 0) *at = JOURNAL_PREAMBLE_BYTES;
    if (*at >= im->plan.prefix.valid_bytes) return false;
    REQUIRE(journal_record_decode(im->bytes + *at, im->size - *at, *at - JOURNAL_PREAMBLE_BYTES,
                                  *seq + 1, f) == JOURNAL_CODEC_OK);
    *at += f->total_len;
    if (f->type != JOURNAL_REC_PAD) *seq = f->sequence;
    return true;
}

static inline unsigned image_count(const image *im, journal_record_type type, uint64_t owner)
{
    size_t at = 0;
    uint64_t seq = 0;
    unsigned n = 0;
    journal_frame f;
    while (image_next(im, &at, &seq, &f)) n += f.type == type && f.buffer_id == owner;
    return n;
}

static inline const journal_owner_plan *image_owner(const image *im, uint64_t owner)
{
    const journal_owner_plan *p = im->plan.owners;
    while (p && p->owner != owner) p = p->next;
    return p;
}

static inline unsigned image_commands(const image *im, uint64_t owner)
{
    unsigned n = 0;
    const journal_owner_plan *p = image_owner(im, owner);
    for (const journal_operation *op = p ? p->commands : NULL; op; op = op->next_owner_command)
        n += op->use == JOURNAL_ELIGIBLE;
    return n;
}

/* The literal text of the newest complete checkpoint of owner, in out.
 * SIZE_MAX when it has none. */
static inline size_t image_checkpoint(const image *im, uint64_t owner, uint8_t *out, size_t cap,
                                      uint64_t *covered)
{
    const journal_owner_plan *p = image_owner(im, owner);
    const journal_origin *o = p ? p->origins : NULL;
    while (o && o->test != JOURNAL_INDEPENDENT_TEXT) o = o->older;
    if (!o) return SIZE_MAX;
    size_t n = 0;
    *covered = o->covered;
    for (const journal_frame_ref *ref = o->source->frames; ref; ref = ref->next) {
        const uint8_t *rec = im->bytes + ref->offset;
        if (rec[8] != JOURNAL_REC_CHECKPOINT_INSERT) continue;
        size_t len = ((size_t)rec[4] | (size_t)rec[5] << 8 | (size_t)rec[6] << 16) - 40;
        REQUIRE(len <= cap - n);
        memcpy(out + n, rec + 40, len);
        n += len;
    }
    return n;
}

#endif
