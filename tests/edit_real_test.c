/* The kernel's unit suite on the real journal (v2-0fv.31). This file answers
 * the double's test interface (support/edit_journal.h) from the writer itself
 * and links with edit_test.o, whose cases run unchanged. A case that passes
 * on the double and fails here is a fault of the double. The image is a
 * memfd. Two things the writer cannot be told are said for it: a refused
 * claim, and a name whose fate is unknown. */
#include "journal_fixture.h"
#include "support/edit_fixture.h"

#include <sys/mman.h>

/* (P) What the image holds beside text: a declaration and its embargo, each a
 * GENERATION with a two-byte location (journal.h section 6). */
enum { CONTROLS = 2, CONTROL_BYTES = CONTROLS * (JOURNAL_HEADER_BYTES + 72u + 2u) };
/* The key the suite calls its mapped original. */
enum { SUITE_KEY = 7 };

typedef struct held { journal_command *command; size_t credit; } held;
typedef struct real {
    rig r;
    size_t frame_cap;
    edit_journal_record *records;
    uint8_t *image;         /* what records point into */
    size_t bytes, at;       /* of text, of the image */
    uint64_t sequence, key;
    edit_journal_info said; /* what the calls say; the rest is read from the image */
    held open[2];
    size_t last_frame;      /* the one a gap holds */
    const uint8_t *original;
    size_t original_len;
} real;
static real one; /* the suite has one journal at a time */
static work_pool *pool;

/* ---- the faults ---- */
static journal_record_type tear;
static bool sync_fails;
static journal_request *doomed; /* the barrier that will */
static journal_err refuse_begin, refuse_member;
static journal_condition said_state = JOURNAL_HEALTHY;

os_err __real_os_file_pwrite_once(os_file *f, const void *buf, size_t n, uint64_t off, size_t *done);
os_err __wrap_os_file_pwrite_once(os_file *f, const void *buf, size_t n, uint64_t off, size_t *done)
{
    const uint8_t *p = buf;
    if (tear && n >= JOURNAL_HEADER_BYTES && p[8] == (uint8_t)tear) {
        tear = (journal_record_type)0;
        n /= 2;
    }
    return __real_os_file_pwrite_once(f, buf, n, off, done);
}
os_err __real_os_file_sync_data(os_file *f);
os_err __wrap_os_file_sync_data(os_file *f) { return sync_fails ? OS_E_IO : __real_os_file_sync_data(f); }

journal_condition __real_journal_state(const journal *j);
journal_condition __wrap_journal_state(const journal *j)
{
    journal_condition c = __real_journal_state(j);
    return c == JOURNAL_HEALTHY ? said_state : c;
}

static journal_err once(journal_err *e)
{
    journal_err was = *e;
    *e = JOURNAL_OK;
    return was;
}

/* ---- the calls, counted ---- */
static held *held_by(const journal_command *c)
{
    for (size_t i = 0; i < 2; i++) if (one.open[i].command == c) return &one.open[i];
    abort(); /* not an open command */
}

static void issued(held *h, size_t frame)
{
    REQUIRE(h->credit >= frame);
    h->credit -= frame;
    one.last_frame = frame;
}

journal_err __real_journal_command_begin(journal *j, uint64_t owner, journal_member_claim m,
                                         journal_record_type type, size_t n, journal_command **out);
journal_err __wrap_journal_command_begin(journal *j, uint64_t owner, journal_member_claim m,
                                         journal_record_type type, size_t n, journal_command **out)
{
    if (refuse_begin) return once(&refuse_begin);
    journal_err e = __real_journal_command_begin(j, owner, m, type, n, out);
    if (e != JOURNAL_OK) return e;
    bool grouped = type == JOURNAL_REC_COMMAND_COMMIT;
    held *h = &one.open[one.open[0].command != NULL];
    REQUIRE(!h->command);
    *h = (held){*out, (grouped ? 2u : 1u) * JOURNAL_HEADER_BYTES + n + (size_t)m.framed_bytes};
    size_t largest = JOURNAL_HEADER_BYTES + n > m.largest_frame ? JOURNAL_HEADER_BYTES + n : m.largest_frame;
    if (largest > one.said.largest) one.said.largest = largest;
    one.said.open++;
    if (grouped) issued(h, JOURNAL_HEADER_BYTES);
    return e;
}

journal_err __real_journal_command_member(journal_command *c, journal_record_type type, size_t n);
journal_err __wrap_journal_command_member(journal_command *c, journal_record_type type, size_t n)
{
    if (refuse_member && __wrap_journal_state(one.r.j) == JOURNAL_HEALTHY) return once(&refuse_member);
    journal_err e = __real_journal_command_member(c, type, n);
    if (e == JOURNAL_OK) issued(held_by(c), JOURNAL_HEADER_BYTES + n);
    return e;
}

void ej_aborting(journal_command *c)
{
    *held_by(c) = (held){0};
    one.said.open--;
    one.said.aborts++;
}

journal_request *__real_journal_command_final(journal_command *c);
journal_request *__wrap_journal_command_final(journal_command *c)
{
    held *h = held_by(c);
    issued(h, h->credit);
    *h = (held){0};
    one.said.open--;
    one.said.finals++;
    one.said.requests++;
    return __real_journal_command_final(c);
}

void __real_journal_request_release(journal_request *q);
void __wrap_journal_request_release(journal_request *q)
{
    one.said.requests--;
    __real_journal_request_release(q);
}

/* ---- the image ---- */
static void read_on(void)
{
    while (one.sequence < UINT64_MAX) {
        uint8_t rec[JOURNAL_PAGE_BYTES];
        ssize_t got = pread(one.r.fd, rec, sizeof rec, (off_t)one.at);
        REQUIRE(got >= 0);
        journal_frame f;
        if (journal_record_decode(rec, (size_t)got, one.at - JOURNAL_PREAMBLE_BYTES, one.sequence + 1, &f) !=
            JOURNAL_CODEC_OK) return;
        one.at += f.total_len;
        if (f.type == JOURNAL_REC_PAD) continue;
        one.sequence = f.sequence;
        if (f.type == JOURNAL_REC_GENERATION) continue;
        REQUIRE(one.said.frames < one.frame_cap);
        uint8_t *payload = one.image + one.bytes;
        if (f.payload_len) memcpy(payload, f.payload, f.payload_len);
        one.records[one.said.frames++] = (edit_journal_record){f.type, f.buffer_id, payload, f.payload_len};
        one.bytes += f.total_len;
        one.said.inserts += f.type == JOURNAL_REC_INSERT || f.type == JOURNAL_REC_COMMAND_INSERT;
        one.said.deletes += f.type == JOURNAL_REC_DELETE || f.type == JOURNAL_REC_COMMAND_DELETE;
        one.said.ranges += f.type == JOURNAL_REC_RESTORE_BASE_RANGE ||
                           f.type == JOURNAL_REC_COMMAND_RESTORE_BASE_RANGE;
        one.said.committed += f.type == JOURNAL_REC_INSERT || f.type == JOURNAL_REC_DELETE ||
                              f.type == JOURNAL_REC_RESTORE_BASE_RANGE || f.type == JOURNAL_REC_COMMAND_COMMIT;
    }
}

edit_journal_info ej_info(const journal *j)
{
    REQUIRE(j == one.r.j);
    read_on();
    edit_journal_info info = one.said;
    info.bytes = one.bytes;
    info.reserved_bytes = one.open[0].credit + one.open[1].credit +
                          (__real_journal_state(j) == JOURNAL_GAP ? one.last_frame : 0);
    return info;
}

edit_journal_record ej_record(const journal *j, size_t index)
{
    REQUIRE(index < ej_info(j).frames);
    return one.records[index];
}

const uint8_t *ej_original_of(const journal *j, uint64_t key, size_t *len)
{
    REQUIRE(j == one.r.j && key == one.key);
    *len = one.original_len;
    return one.original;
}

/* ---- one journal ---- */
journal *ej_create(size_t bytes, size_t frames)
{
    REQUIRE(!one.r.j);
    if (!pool) pool = fixture_pool();
    int fd = memfd_create("edit-real", MFD_CLOEXEC);
    REQUIRE(fd >= 0);
    one = (real){.r = {.pool = pool, .fd = fd}, .frame_cap = frames, .at = JOURNAL_PREAMBLE_BYTES,
                 .records = malloc(frames * sizeof *one.records), .image = malloc(bytes)};
    REQUIRE(one.records && one.image);
    uint8_t preamble[JOURNAL_PREAMBLE_BYTES];
    journal_preamble_encode(preamble, 0, 0);
    REQUIRE(pwrite(fd, preamble, sizeof preamble, 0) == (ssize_t)sizeof preamble);
    os_file named = os_file_from_fd(fcntl(fd, F_DUPFD_CLOEXEC, 0));
    /* (P) No record is shorter than its header, so with this many frames the
     * bytes run out first, and the image may count from 1 as every real one. */
    bool counted = frames < bytes / JOURNAL_HEADER_BYTES;
    journal_writer_start start = {.generation_high_water = SUITE_KEY - 1, .file_end = JOURNAL_PREAMBLE_BYTES,
                                  .sequence = counted ? UINT64_MAX - CONTROLS - frames : 0,
                                  .byte_limit = JOURNAL_PREAMBLE_BYTES + CONTROL_BYTES + bytes};
    REQUIRE(journal_writer_open(&one.r.j, &named, &start, pool) == JOURNAL_OK);
    REQUIRE(rig_owner(&one.r) == EDIT_TEST_OWNER && rig_owner(&one.r) == EDIT_TEST_PEER);
    one.sequence = start.sequence;
    return one.r.j;
}

void ej_destroy(journal *j)
{
    edit_journal_info info = ej_info(j);
    REQUIRE(info.open == 0 && info.requests == 0 && info.reserved_bytes == 0);
    refuse_begin = refuse_member = JOURNAL_OK;
    said_state = JOURNAL_HEALTHY;
    tear = (journal_record_type)0;
    rig_close(&one.r);
    free(one.records);
    free(one.image);
    one = (real){0};
}

void ej_original(journal *j, uint64_t key, const uint8_t *bytes, size_t len)
{
    journal_generation g = {.key = key, .identity = {.volume = 1, .index_low = 1, .size = len},
                            .prefix_len = (uint32_t)(len < JOURNAL_PREFIX_BYTES ? len : JOURNAL_PREFIX_BYTES),
                            .location = (const uint8_t *)"/f", .location_len = 2};
    journal_request *q = NULL;
    REQUIRE(journal_source_key(j, &g, &one.key, &q) == JOURNAL_OK && one.key == key);
    __real_journal_request_release(q);
    one.original = bytes;
    one.original_len = len;
}

/* Another buffer's save over the same file, given up at once. The embargo
 * stays. */
journal_err ej_embargo(journal *j)
{
    journal_capture_info info;
    journal_cutoff *c;
    journal_err e = journal_capture(j, EDIT_TEST_PEER, one.key, 2, &info, &c);
    if (e == JOURNAL_OK) journal_cutoff_release(c);
    return e;
}

void ej_refuse_begin(journal *j, edit_journal_claim claim, journal_err err)
{
    (void)j;
    refuse_begin = claim == EJ_CLAIMS ? JOURNAL_OK : err;
}
void ej_refuse_member(journal *j, journal_err err) { (void)j; refuse_member = err; }
void ej_short(journal *j, journal_record_type type) { (void)j; tear = type; }

/* A lost writeback is a failed barrier; the other conditions are only said. */
void ej_health(journal *j, journal_condition state)
{
    said_state = JOURNAL_HEALTHY;
    if (state != JOURNAL_WRITEBACK_LOST) {
        said_state = state;
        return;
    }
    if (!doomed) ej_doomed(j);
    REQUIRE(rig_wait(&one.r, doomed).status == JOURNAL_IO);
    __real_journal_request_release(doomed);
    doomed = NULL;
    sync_fails = false;
    REQUIRE(journal_state(j) == JOURNAL_WRITEBACK_LOST);
}

void ej_doomed(journal *j)
{
    (void)ej_info(j);
    sync_fails = true;
    REQUIRE(journal_sync(j, NULL, (journal_position){1, one.sequence, one.at}, &doomed) == JOURNAL_OK);
    journal_service(j); /* sealed and sent before a record can be torn */
}

/* The writer's own (v2-0fv.30). It gets a folder for it only here: the suite's
 * images are memfds, and the first switch gives them a name. */
bool ej_fresh_image(journal *j)
{
    char folder[] = "build/edit-real-XXXXXX", leaf[64];
    REQUIRE(mkdtemp(folder) != NULL);
    os_dir dir = OS_DIR_INIT;
    REQUIRE(os_dir_open(&dir, folder) == OS_OK);
    journal_writer_name(j, &dir, "image", (os_identity){0});
    for (journal_err e; (e = journal_reconcile(j)) != JOURNAL_OK;) {
        REQUIRE(e == JOURNAL_WAIT);
        rig_turn(&one.r);
        os_sleep_ns(20000);
    }
    close(one.r.fd);
    REQUIRE(snprintf(leaf, sizeof leaf, "%s/image", folder) < (int)sizeof leaf);
    one.r.fd = open(leaf, O_RDONLY | O_CLOEXEC);
    REQUIRE(one.r.fd >= 0 && unlink(leaf) == 0 && rmdir(folder) == 0);
    return true;
}
