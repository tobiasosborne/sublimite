/* The flat journal double against the writer it stands for (v2-4ht). Edit
 * runs on the writer. Every call it makes is made on the double as well,
 * with the same arguments and the same bytes in the window, and both must
 * give the same answer and then hold the same records. The writer is reached
 * through -Wl,--wrap, the double under its ej_ names (Makefile). */
#include "journal_fixture.h"
#include "support/edit_fixture.h"

#include <sys/mman.h>

static work_pool *pool;
static rig writer;
static journal *flat;

/* ---- the same faults for both ---- */
static bool tear_next, sync_fails;
os_err __real_os_file_pwrite_once(os_file *f, const void *buf, size_t n, uint64_t off, size_t *done);
os_err __wrap_os_file_pwrite_once(os_file *f, const void *buf, size_t n, uint64_t off, size_t *done)
{
    if (tear_next) n /= 2;
    tear_next = false;
    return __real_os_file_pwrite_once(f, buf, n, off, done);
}
os_err __real_os_file_sync_data(os_file *f);
os_err __wrap_os_file_sync_data(os_file *f) { return sync_fails ? OS_E_IO : __real_os_file_sync_data(f); }

static void tear_same(journal_record_type type)
{
    if (tear_next) ej_short(flat, type);
}

/* ---- the records ---- */
static size_t seen, image_at;
static uint64_t image_seq;

static bool control(journal_record_type type)
{
    return type == JOURNAL_REC_GENERATION || type == JOURNAL_REC_BASE || type == JOURNAL_REC_PAD;
}

/* Text records are equal one by one, in order, and neither side has more.
 * Controls and seals exist only in the image. */
static void same_records(void)
{
    size_t count = ej_info(flat).frames;
    while (image_seq < UINT64_MAX) {
        uint8_t rec[JOURNAL_PAGE_BYTES];
        ssize_t got = pread(writer.fd, rec, sizeof rec, (off_t)image_at);
        ECHECK(got >= 0);
        journal_frame f;
        if (journal_record_decode(rec, (size_t)got, image_at - JOURNAL_PREAMBLE_BYTES, image_seq + 1, &f) !=
            JOURNAL_CODEC_OK) break;
        image_at += f.total_len;
        if (f.type != JOURNAL_REC_PAD) image_seq = f.sequence;
        if (control(f.type)) continue;
        ECHECK(seen < count);
        edit_journal_record r = ej_record(flat, seen++);
        ECHECK(r.type == f.type && r.owner == f.buffer_id && r.len == f.payload_len);
        ECHECK(!r.len || memcmp(r.payload, f.payload, r.len) == 0);
    }
    ECHECK(seen == count);
}

/* ---- the same calls for both ---- */
typedef struct pair {
    journal_command *real, *flat;
    uint8_t *real_window, *flat_window;
    journal_record_type final;
} pair;
typedef struct request_pair { journal_request *real, *flat; } request_pair;
static pair pairs[2]; /* the edited buffer and its peer */
static request_pair requests[2];
static size_t answers[JOURNAL_IO + 1]; /* what the writer said, for coverage */
static size_t null_windows;

static pair *pair_of(const journal_command *c)
{
    for (size_t i = 0; i < 2; i++) if (pairs[i].real == c) return &pairs[i];
    abort(); /* not an open command */
}

static request_pair *requests_of(const journal_request *q)
{
    for (size_t i = 0; i < 2; i++) if (requests[i].real == q) return &requests[i];
    abort(); /* not an open request */
}

static void copy_window(const pair *p, size_t n)
{
    ECHECK(p->real_window && p->flat_window);
    memcpy(p->flat_window, p->real_window, n);
}

journal_condition __real_journal_state(const journal *j);
journal_condition __wrap_journal_state(const journal *j)
{
    journal_condition a = __real_journal_state(j);
    ECHECK(a == ej_state(flat));
    return a;
}

bool __real_journal_range_allowed(const journal *j, uint64_t key);
bool __wrap_journal_range_allowed(const journal *j, uint64_t key)
{
    bool a = __real_journal_range_allowed(j, key);
    ECHECK(a == ej_range_allowed(flat, key));
    return a;
}

journal_err __real_journal_command_begin(journal *j, uint64_t owner, journal_member_claim m,
                                         journal_record_type type, size_t n, journal_command **out);
journal_err __wrap_journal_command_begin(journal *j, uint64_t owner, journal_member_claim m,
                                         journal_record_type type, size_t n, journal_command **out)
{
    pair p = {.final = type};
    if (type == JOURNAL_REC_COMMAND_COMMIT) tear_same(JOURNAL_REC_COMMAND_BEGIN);
    journal_err a = __real_journal_command_begin(j, owner, m, type, n, &p.real);
    journal_err b = ej_command_begin(flat, owner, m, type, n, &p.flat);
    ECHECK(a == b);
    answers[a]++;
    if (a == JOURNAL_OK) {
        *out = p.real;
        *(pairs[0].real ? &pairs[1] : &pairs[0]) = p;
    }
    same_records();
    return a;
}

uint8_t *__real_journal_command_payload(journal_command *c);
uint8_t *__wrap_journal_command_payload(journal_command *c)
{
    pair *p = pair_of(c);
    uint8_t *a = __real_journal_command_payload(c), *b = ej_command_payload(p->flat);
    ECHECK(!a == !b);
    if (a) {
        p->real_window = a;
        p->flat_window = b;
    } else null_windows++;
    return a;
}

journal_err __real_journal_command_member(journal_command *c, journal_record_type type, size_t n);
journal_err __wrap_journal_command_member(journal_command *c, journal_record_type type, size_t n)
{
    pair *p = pair_of(c);
    copy_window(p, n);
    tear_same(type);
    journal_err a = __real_journal_command_member(c, type, n);
    ECHECK(a == ej_command_member(p->flat, type, n));
    answers[a]++;
    same_records();
    return a;
}

void __real_journal_command_abort(journal_command *c);
void __wrap_journal_command_abort(journal_command *c)
{
    pair *p = pair_of(c);
    __real_journal_command_abort(c);
    ej_command_abort(p->flat);
    *p = (pair){0};
    same_records();
}

journal_request *__real_journal_command_final(journal_command *c);
journal_request *__wrap_journal_command_final(journal_command *c)
{
    pair *p = pair_of(c);
    size_t before = ej_info(flat).frames;
    if (p->real_window) copy_window(p, JOURNAL_PAGE_BYTES - JOURNAL_HEADER_BYTES);
    bool torn = tear_next;
    tear_same(p->final);
    request_pair q = {.real = __real_journal_command_final(c)};
    q.flat = ej_command_final(p->flat);
    ECHECK((ej_info(flat).frames == before) == torn);
    *(requests[0].real ? &requests[1] : &requests[0]) = q;
    *p = (pair){0};
    same_records();
    return q.real;
}

journal_result __real_journal_request_result(const journal_request *q);
journal_result __wrap_journal_request_result(const journal_request *q)
{
    journal_result a = __real_journal_request_result(q);
    if (requests[0].real != q && requests[1].real != q) return a; /* a control */
    journal_result b = ej_request_result(requests_of(q)->flat);
    ECHECK(a.status == b.status && a.publication == b.publication);
    return a;
}

void __real_journal_request_release(journal_request *q);
void __wrap_journal_request_release(journal_request *q)
{
    if (requests[0].real == q || requests[1].real == q) {
        request_pair *p = requests_of(q);
        ej_request_release(p->flat);
        *p = (request_pair){0};
    }
    __real_journal_request_release(q);
}

/* ---- one buffer on both ---- */
static uint8_t original[3 * JOURNAL_PAGE_BYTES];
static edit_fixture f;
static edit_map m;
static uint64_t source_key;
static journal_cutoff *cutoff;

static bool trusted(void *ctx, const piece_backing *b) { return b->ctx == ctx; }

static void open_control(const journal_record *r)
{
    journal_request *q;
    REQUIRE(journal_append(writer.j, r, &q) == JOURNAL_OK);
    journal_request_release(q);
}

/* bytes and records: what either image can still take, 0 for plenty. */
static void open_both(size_t bytes, size_t records)
{
    enum { plenty = 1 << 23, controls_seq = 2 };
    /* (P) GENERATION with a two-byte location, then BASE (section 6). */
    const uint64_t controls = (JOURNAL_HEADER_BYTES + 72u + 2u) + (JOURNAL_HEADER_BYTES + 16u);
    int fd = memfd_create("edit-double", MFD_CLOEXEC);
    REQUIRE(fd >= 0);
    writer = (rig){.pool = pool, .fd = fd};
    uint8_t preamble[JOURNAL_PREAMBLE_BYTES];
    journal_preamble_encode(preamble, 0, 0);
    REQUIRE(pwrite(fd, preamble, sizeof preamble, 0) == (ssize_t)sizeof preamble);
    os_file named = os_file_from_fd(fcntl(fd, F_DUPFD_CLOEXEC, 0));
    journal_writer_start start = {.file_end = JOURNAL_PREAMBLE_BYTES,
        .sequence = records ? UINT64_MAX - controls_seq - records : 0,
        .byte_limit = bytes ? JOURNAL_PREAMBLE_BYTES + controls + bytes : (uint64_t)INT64_MAX};
    REQUIRE(journal_writer_open(&writer.j, &named, &start, pool) == JOURNAL_OK);
    REQUIRE(rig_owner(&writer) == EDIT_TEST_OWNER && rig_owner(&writer) == EDIT_TEST_PEER);
    journal_generation g = {.key = 1, .identity = {.volume = 1, .index_low = 1, .size = sizeof original},
                            .prefix_len = JOURNAL_PREFIX_BYTES,
                            .location = (const uint8_t *)"/f", .location_len = 2};
    journal_request *q;
    REQUIRE(journal_source_key(writer.j, &g, &source_key, &q) == JOURNAL_OK);
    journal_request_release(q);
    uint8_t payload[16];
    size_t len;
    REQUIRE(journal_base_encode(payload, sizeof payload, &len, &(journal_base){source_key, 1}) == JOURNAL_CODEC_OK);
    open_control(&(journal_record){JOURNAL_REC_BASE, EDIT_TEST_OWNER, payload, len});
    seen = 0;
    image_at = JOURNAL_PREAMBLE_BYTES;
    image_seq = start.sequence;
    cutoff = NULL;
    flat = ej_create(bytes ? bytes : plenty, records ? records : plenty / JOURNAL_HEADER_BYTES);
    ej_original(flat, source_key, original, sizeof original);
    em_open(&f, &m, original, sizeof original, source_key, writer.j, trusted);
    same_records();
}

static void close_both(void)
{
    ef_release(&f);
    em_close(&m);
    if (cutoff) journal_cutoff_release(cutoff);
    ej_destroy(flat);
    rig_close(&writer);
}

static void reconcile_both(void)
{
    ECHECK(journal_reconcile(writer.j) == ej_reconcile(flat));
    same_records();
}

/* A save of another buffer over the same file takes it by value. */
static journal_err embargo_both(void)
{
    if (cutoff) return JOURNAL_OK;
    journal_capture_info info;
    journal_err a = journal_capture(writer.j, EDIT_TEST_PEER, source_key, 2, &info, &cutoff);
    ECHECK(a == ej_embargo(flat));
    same_records();
    return a;
}

static journal_err peer_key(void)
{
    journal_command *c;
    journal_err e = journal_command_begin(writer.j, EDIT_TEST_PEER, (journal_member_claim){0},
                                          JOURNAL_REC_INSERT, 9, &c);
    if (e != JOURNAL_OK) return e;
    memset(journal_command_payload(c), 0, 9);
    journal_request_release(journal_command_final(c));
    return e;
}

static void lose_both(void)
{
    journal_request *q;
    sync_fails = true;
    /* Everything in the image so far. */
    REQUIRE(journal_sync(writer.j, NULL, (journal_position){1, image_seq, image_at}, &q) == JOURNAL_OK);
    REQUIRE(rig_finish(&writer, q).status == JOURNAL_IO);
    sync_fails = false;
    ej_health(flat, JOURNAL_WRITEBACK_LOST);
    same_records();
}

/* ---- directed runs ---- */
static const uint8_t ink[JOURNAL_LITERAL_LIMIT + 1] = {'i', 'n', 'k'};

static edit_result compound(void)
{
    const edit_splice plan[] = {{0, 1, ink, sizeof ink}, {5, 0, ink, 1}};
    return edit_apply_plan(f.edit, plan, 2, (edit_selection){0});
}
/* DELETE, two slices, one short INSERT, and the markers. */
enum { COMPOUND_RECORDS = 6,
       COMPOUND_BYTES = 6 * JOURNAL_HEADER_BYTES + 16 + 3 * 8 + sizeof ink + 1 };

static void t_limits(void)
{
    for (size_t less = 0; less <= 2; less++)
    for (size_t by_records = 0; by_records <= 1; by_records++) {
        open_both(by_records ? 0 : COMPOUND_BYTES + 41 - less, by_records ? COMPOUND_RECORDS + 1 - less : 0);
        /* The peer's key, admitted first, is a promise like any other. */
        journal_command *c;
        ECHECK(journal_command_begin(writer.j, EDIT_TEST_PEER, (journal_member_claim){0},
                                     JOURNAL_REC_INSERT, 9, &c) == JOURNAL_OK);
        edit_result r = ef_finish(f.edit, compound());
        ECHECK(r == (less ? EDIT_LIMIT : EDIT_OK));
        if (!less) ef_submit(f.edit);
        memset(journal_command_payload(c), 0, 9);
        journal_request_release(journal_command_final(c));
        close_both();
    }
}

static void t_each_torn(void)
{
    /* Every record of a group and every singleton, torn once. */
    for (size_t at = 0; at <= COMPOUND_RECORDS; at++) {
        open_both(0, 0);
        tear_next = at == 0;
        edit_result r = compound();
        for (size_t i = 1; r != EDIT_OK; i++) {
            if (r == EDIT_SUSPENDED) {
                ECHECK(peer_key() == JOURNAL_WAIT);
                ECHECK(edit_continue(f.edit, OS_DEADLINE_NEVER) == EDIT_SUSPENDED);
                reconcile_both();
            } else ECHECK(r == EDIT_MORE);
            tear_next = i == at;
            r = edit_continue(f.edit, OS_DEADLINE_NEVER);
        }
        tear_next = false;
        ef_submit(f.edit);
        close_both();
    }
    open_both(0, 0);
    for (size_t i = 0; i < 3; i++) { /* INSERT, DELETE, RESTORE_BASE_RANGE */
        tear_next = true;
        edit_result r = i == 0 ? edit_replace(f.edit, EDIT_TYPE, (edit_splice){0, 0, ink, 1}, 0) :
                        i == 1 ? edit_replace(f.edit, EDIT_BACKSPACE, (edit_splice){9, 40, NULL, 0}, 0) :
                                 edit_replay(f.edit, UNDO_REPLAY_UNDO, OS_DEADLINE_NEVER);
        ECHECK(r == EDIT_SUSPENDED);
        reconcile_both();
        ECHECK(edit_continue(f.edit, 0) == EDIT_OK);
        ef_submit(f.edit);
    }
    ECHECK(ej_info(flat).ranges == 1);
    close_both();
}

/* A37 and A38 through the writer: the capture waits for a reference, a
 * reference after the capture is refused, and the group begins again, also
 * when its literals would have filled the claim exactly (24 bytes). */
static void t_embargo(void)
{
    for (size_t len = 24; len <= 25; len++)
    for (size_t before = 0; before <= 3; before++) { /* calls before the capture */
        open_both(0, 0);
        const edit_splice cut[] = {{100, 24, NULL, 0}, {10, len, NULL, 0}};
        ECHECK(ef_finish(f.edit, edit_apply_plan(f.edit, cut, 2, (edit_selection){0})) == EDIT_OK);
        ef_submit(f.edit);
        size_t refused = answers[JOURNAL_SOURCE];
        edit_result r = edit_replay(f.edit, UNDO_REPLAY_UNDO, 0);
        if (before) while (!pairs[0].real) r = edit_continue(f.edit, 0); /* BEGIN */
        for (size_t i = 1; i < before; i++) r = edit_continue(f.edit, 0);
        ECHECK(r == EDIT_MORE);
        size_t aborts = ej_info(flat).aborts;
        ECHECK(embargo_both() == (before > 1 ? JOURNAL_WAIT : JOURNAL_OK));
        ECHECK(ef_finish(f.edit, r) == EDIT_OK);
        ef_submit(f.edit);
        ef_text(f.edit, original, sizeof original);
        bool late = before == 1;
        ECHECK(answers[JOURNAL_SOURCE] - refused == (late ? 1u : 0u));
        ECHECK(ej_info(flat).aborts - aborts == late);
        ECHECK(ej_info(flat).ranges == (before > 1 ? 2 : 0));
        close_both();
    }
}

static void t_lost(void)
{
    for (size_t before = 0; before < COMPOUND_RECORDS; before++) {
        open_both(0, 0);
        edit_result r = EDIT_MORE;
        for (size_t i = 0; i < before; i++) r = i ? edit_continue(f.edit, 0) : compound();
        ECHECK(r == EDIT_MORE);
        lose_both();
        ECHECK((before ? edit_continue(f.edit, 0) : compound()) == EDIT_SUSPENDED);
        ECHECK(peer_key() == JOURNAL_IO);
        ef_text(f.edit, original, sizeof original);
        close_both();
    }
}

/* ---- recorded runs ---- */
static uint32_t dice;
static uint32_t roll(uint32_t n) /* xorshift32 (Marsaglia), (P) full period */
{
    dice ^= dice << 13;
    dice ^= dice >> 17;
    dice ^= dice << 5;
    return dice % n;
}

static size_t text_length(void)
{
    edit_boundary b;
    edit_read(f.edit, &b);
    return (size_t)piece_length(piece_snapshot_view(b.snapshot));
}

static edit_result any_command(uint64_t now)
{
    size_t len = text_length();
    uint64_t off = roll((uint32_t)len + 1);
    switch (roll(8)) {
    case 0: return edit_replace(f.edit, EDIT_TYPE, (edit_splice){off, 0, ink, 1}, now);
    case 1: {
        uint64_t n = roll(2) ? roll(200) : roll((uint32_t)len + 1);
        return edit_replace(f.edit, EDIT_DELETE_FORWARD,
                            (edit_splice){off, n < len - off ? n : len - off, NULL, 0}, now);
    }
    case 2:
    case 3: {
        edit_splice plan[3];
        size_t n = 1 + roll(3);
        for (size_t i = 0; i < n; i++) {
            size_t at = roll((uint32_t)len + 1), cut = roll(200), in = roll(2) ? roll(30) : roll(sizeof ink + 1);
            if (cut > len - at) cut = len - at;
            plan[i] = (edit_splice){at, cut, ink, in};
            len = len - cut + in;
        }
        return edit_apply_plan(f.edit, plan, n, (edit_selection){0});
    }
    case 4:
    case 5:
    case 6: return edit_replay(f.edit, UNDO_REPLAY_UNDO, 0);
    default: return edit_replay(f.edit, UNDO_REPLAY_REDO, 0);
    }
}

static void check_image(void)
{
    /* The landed reader finds as many whole commands as the double counts,
     * and the double's records rebuild the published text. */
    image im;
    image_read(&im, writer.fd);
    REQUIRE(im.err == JOURNAL_CODEC_OK);
    ECHECK(image_commands(&im, EDIT_TEST_OWNER) + image_commands(&im, EDIT_TEST_PEER) ==
           ej_info(flat).committed);
    image_free(&im);
    static uint8_t text[1 << 20];
    size_t n = ej_read(flat, EDIT_TEST_OWNER, original, sizeof original, text, sizeof text);
    ef_text(f.edit, text, n);
}

static void t_recorded(void)
{
    enum { runs = 150, commands = 40 }; /* (G) about a second under ASan */
    size_t ranges = 0, aborts = 0;
    for (uint32_t run = 1; run <= runs; run++) {
        dice = run * UINT32_C(2654435761); /* (P) odd, so every run differs */
        open_both(0, 0);
        for (size_t i = 0; i < commands; i++) {
            tear_next = !roll(12);
            edit_result r = any_command(i);
            while (r != EDIT_OK) {
                ECHECK(r == EDIT_MORE || r == EDIT_SUSPENDED);
                if (r == EDIT_SUSPENDED) {
                    if (roll(2)) (void)embargo_both();
                    if (roll(2)) ECHECK(peer_key() == JOURNAL_WAIT);
                    reconcile_both();
                }
                tear_next = false;
                if (!roll(6)) (void)peer_key();
                if (!roll(60)) (void)embargo_both();
                tear_next = !roll(12);
                r = edit_continue(f.edit, 0);
            }
            tear_next = false;
            edit_change change;
            (void)edit_take_change(f.edit, &change);
        }
        check_image();
        ranges += ej_info(flat).ranges;
        aborts += ej_info(flat).aborts;
        close_both();
    }
    printf("edit_double_test: %d runs, %zu references, %zu begun again, %zu refused references, "
           "%zu null windows\n", runs, ranges, aborts, answers[JOURNAL_SOURCE], null_windows);
    ECHECK(ranges && aborts && null_windows);
}

int main(void)
{
    for (size_t i = 0; i < sizeof original; i++) original[i] = (uint8_t)(i * 7 + i / 251);
    pool = fixture_pool();
    t_limits();
    t_each_torn();
    t_embargo();
    t_lost();
    t_recorded();
    work_pool_shutdown(pool);
    free(pool);
    puts("edit_double_test: the double answers as the writer does");
    return EXIT_SUCCESS;
}
