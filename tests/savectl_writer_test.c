/* savectl on the landed journal writer: the scenarios of savectl_test with the
 * same expectations, and what only a real image can show. */
#define SAVECTL_REAL_WRITER
#include "support/savectl_scenarios.h"

#include <signal.h>
#include <sys/wait.h>

/* What the writer cannot do yet. savectl_test has the double do it, except the
 * cuts, which are the named bead's. */
static const char *const skipped[] = {
    "v2-0fv.30 (2b-3): exceptional recovery after a lost writeback, or of a full image with an open token",
    "v2-0fv.30 (2b-3): a barrier that ends in an older image epoch",
    "v2-0fv.30 (2b-3): a torn record that reconciles as absent; this writer completes it",
    "v2-0fv.31 (EDIT-INTEGRATION): kill and power cuts of the image beside a save",
};

/* An image that has room for all, some or none of a save: one that is saved, and
 * one cancelled after PREPARED. Refused, failed or finished, its token ends. */
static void t_full_image(void)
{
    static char what[64];
    unsigned refused = 0, failed = 0, saved = 0, cancelled = 0;
    /* (P) A capture claims three seals of at most a page and a header each, and
     * the save writes at most three pages of records and seals beside them.
     * (E) Sixteen steps a page find every refusal's place; the counts below
     * check that the range reaches from refusal to success. */
    for (uint64_t room = 2 * JOURNAL_PAGE_BYTES; room <= 8 * JOURNAL_PAGE_BYTES;
         room += JOURNAL_PAGE_BYTES / 16)
        for (int cancel = 0; cancel < 2; cancel++) {
            (void)snprintf(what, sizeof what, "room %llu cancel %d", (unsigned long long)room, cancel);
            rig_test = what;
            rig_t r;
            rig_start_room(&r, room);
            buf a;
            buf_open(&r, 0, &a, "full.txt", "disk", false);
            type(&a, "x ");
            if (cancel) {
                a.fence_after = 1;
                a.fence_answer = SAVECTL_LIMIT;
            }
            savectl_err e = save(&a);
            CHECK(e == SAVECTL_OK || e == SAVECTL_LIMIT);
            pump(&r);
            if (phase(&a) == SAVECTL_RECOVERY_PENDING_CLEAN) {
                CHECK(savectl_resolve(a.s) == SAVECTL_OK);
                pump(&r);
            }
            if (e == SAVECTL_LIMIT) refused++;
            else if (model(&a).outcome == SAVECTL_SAVED) saved++;
            else if (model(&a).outcome == SAVECTL_CANCELLED) cancelled++;
            else {
                expect(&a, SAVECTL_IDLE_CLEAN, SAVECTL_SAVE_FAILED, SAVECTL_LIMIT, true);
                failed++;
            }
            CHECK(phase(&a) == SAVECTL_IDLE_CLEAN && a.releases == a.admissions);
            CHECK(holds(a.path, model(&a).outcome == SAVECTL_SAVED ? "x disk" : "disk"));
            buf_close(&r, 0);
            rig_stop(&r);
        }
    printf("  room: %u refused, %u failed, %u saved, %u cancelled\n", refused, failed, saved, cancelled);
    CHECK(refused > 0 && failed > 0 && saved > 0 && cancelled > 0);
}

/* A lost writeback ends this writer until 2b-3, so each case has a process. */
static void t_lost_writeback(void)
{
    for (unsigned skip = 0; skip < 2; skip++) {
        fflush(NULL);
        pid_t child = fork();
        CHECK(child >= 0);
        if (child == 0) {
            TEST(skip ? "FINISHED's barrier lost" : "PREPARED's barrier lost");
            buf_open(&r, 0, &a, "lost.txt", "disk", false);
            type(&a, "x ");
            bk_lose_barrier(r.log, skip);
            CHECK(save(&a) == SAVECTL_OK);
            pump(&r);
            savectl_phase stays = skip ? SAVECTL_FINISHING : SAVECTL_RECOVERY_PENDING_CLEAN;
            expect(&a, stays, SAVECTL_SAVE_FAILED, SAVECTL_JOURNAL_IO, true);
            CHECK(journal_state(r.log) == JOURNAL_WRITEBACK_LOST);
            CHECK(holds(a.path, skip ? "x disk" : "disk") && model(&a).saved_id == 1);
            CHECK(savectl_resolve(a.s) == SAVECTL_OK);
            savectl_close_begin(a.s);
            pump(&r);
            CHECK(phase(&a) == stays && a.releases == 0 && savectl_destroy(a.s) == SAVECTL_BUSY);
            fflush(NULL);
            _exit(0);
        }
        int status = -1;
        CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    }
}

/* The disk of the journal takes no more at one point of a save, and the image
 * moves into memory (v2-a9c). A save that had not renamed ends unsaved, with
 * the old file whole, and the same request once more saves; one that had is
 * SAVED. Either way it is this controller's ordinary course, also if the image
 * is back on the disk before the save goes on. */
static void t_moved_journal(void)
{
    static const struct { const char *name; torn tears; int loses; bool renamed; } cases[] = {
        {"PREPARED torn", TORN_PREPARED, -1, false},     {"PREPARED's barrier lost", TORN_NONE, 0, false},
        {"declaration torn", TORN_DECLARED, -1, true},   {"FINISHED torn", TORN_FINISHED, -1, true},
        {"FINISHED's barrier lost", TORN_NONE, 1, true},
    };
    enum { CASES = sizeof cases / sizeof *cases };
    for (size_t n = 0; n < 2 * (size_t)CASES; n++) {
        size_t i = n % CASES;
        bool back = n >= CASES;
        TEST(cases[i].name);
        os_dir home;
        CHECK(os_dir_open(&home, r.dir) == OS_OK);
        journal_writer_name(r.log, &home, "journal", NULL);
        r.fds++;
        buf_open(&r, 0, &a, "moved.txt", "disk", false);
        type(&a, "x ");
        bk_tear(r.log, cases[i].tears);
        if (cases[i].loses >= 0) bk_lose_barrier(r.log, (unsigned)cases[i].loses);
        CHECK(save(&a) == SAVECTL_OK);
        pump(&r);
        CHECK(model(&a).outcome == SAVECTL_SAVE_FAILED && journal_state(r.log) != JOURNAL_HEALTHY);
        CHECK(holds(a.path, cases[i].renamed ? "x disk" : "disk") && a.releases == 0);
        bk_stuck = false; /* the memory takes what the disk did not */
        for (journal_err e; (e = journal_to_memory(r.log)) != JOURNAL_OK;) {
            CHECK(e == JOURNAL_WAIT);
            one_turn(&r);
        }
        for (journal_err e = JOURNAL_WAIT; back && e != JOURNAL_OK;) {
            e = journal_to_disk(r.log, 0);
            CHECK(e == JOURNAL_OK || e == JOURNAL_WAIT);
            one_turn(&r);
        }
        r.fds += !back; /* in memory the named image stays open, back on the disk nothing old does */
        pump(&r);
        if (a.releases == 0) { /* what the session asks for once the journal is healthy */
            CHECK(savectl_resolve(a.s) == SAVECTL_OK);
            pump(&r);
        }
        CHECK(a.releases == 1 && phase(&a) == SAVECTL_IDLE_CLEAN);
        if (!cases[i].renamed) {
            CHECK(model(&a).outcome == SAVECTL_CANCELLED && model(&a).dirty && holds(a.path, "disk"));
            CHECK(save(&a) == SAVECTL_OK);
            pump(&r);
        }
        expect(&a, SAVECTL_IDLE_CLEAN, SAVECTL_SAVED, SAVECTL_OK, false);
        CHECK(holds(a.path, "x disk") && a.releases == a.admissions && count_names(r.dir, "") == 3 + back);
        /* And on: another key, another save, all where the image is now. */
        type(&a, "y ");
        CHECK(save(&a) == SAVECTL_OK);
        pump(&r);
        expect(&a, SAVECTL_IDLE_CLEAN, SAVECTL_SAVED, SAVECTL_OK, false);
        CHECK(holds(a.path, "y x disk") && journal_in_memory(r.log) == !back);
        buf_close(&r, 0);
        rig_stop(&r);
    }
}

/* ---- a kill, and a restart through journal_recover ---------------------------------- */
/* What one start hands over about the one buffer; PREPARED and TARGET borrow
 * from the request. */
typedef struct found {
    journal_request *recovery;
    unsigned buffers, evidences;
    uint64_t owner, current_id, saved_id;
    piece_tree *tree;
    journal_cutoff *pending;
    bool has_target, has_prepared, declared;
    journal_target target;
    journal_save prepared;
    journal_generation newest;
} found;
/* The rig goes on with the journal of that name instead of its own. */
static void rig_recover(rig_t *r, const char *path, found *f)
{
    CHECK(journal_close(r->log) == JOURNAL_OK && close(r->real.fd) == 0);
    *f = (found){0};
    CHECK(journal_recover(&r->log, path, r->pool, r->reserve, &f->recovery) == JOURNAL_OK);
    r->fds++; /* this writer has a name, and holds its directory */
    file_target t = {0};
    buf none = {.r = r, .owner = 1, .id = 1};
    savectl *early = NULL;
    savectl_options o = buf_options(&none, NULL, &t);
    memcpy(t.path, path, strlen(path));
    CHECK(journal_state(r->log) == JOURNAL_RECOVERING && savectl_create(&early, &o) == SAVECTL_BUSY);
    uint64_t until = os_now_ns() + UINT64_C(20000000000);
    while (journal_request_result(f->recovery).status == JOURNAL_WAIT) {
        CHECK(os_now_ns() < until);
        (void)work_mailbox_drain(r->pool, rig_route, r);
        journal_service(r->log);
    }
    journal_recovery_item item;
    while (journal_recovery_next(f->recovery, &item)) switch (item.kind) {
        case JOURNAL_BUFFER:
            f->buffers++;
            f->owner = item.value.buffer.owner;
            f->current_id = item.value.buffer.current_id;
            f->saved_id = item.value.buffer.saved_id;
            f->tree = item.value.buffer.tree;
            f->pending = item.value.buffer.pending;
            break;
        case JOURNAL_CONTROL:
            if (item.value.control.type == JOURNAL_REC_TARGET ||
                item.value.control.type == JOURNAL_REC_CHECKPOINT_TARGET) {
                CHECK(journal_target_decode(&item.value.control, &f->target) == JOURNAL_CODEC_OK);
                f->has_target = true;
            }
            if (item.value.control.type == JOURNAL_REC_GENERATION) {
                CHECK(journal_generation_decode(&item.value.control, &f->newest) == JOURNAL_CODEC_OK);
                f->declared = true;
            }
            if (item.value.control.type == JOURNAL_REC_SAVE) {
                CHECK(journal_save_decode(&item.value.control, &f->prepared) == JOURNAL_CODEC_OK);
                f->has_prepared = f->prepared.phase == JOURNAL_SAVE_PREPARED;
                if (f->prepared.phase == JOURNAL_SAVE_FINISHED) { /* it moves the target too */
                    CHECK(f->declared && f->newest.key == f->prepared.finished.installed_key);
                    f->has_target = true;
                    f->target = (journal_target){.binding = JOURNAL_TARGET_BOUND, .presence = JOURNAL_PRESENT,
                                                 .expected = f->newest.identity,
                                                 .path = f->prepared.finished.path,
                                                 .path_len = f->prepared.finished.path_len};
                }
            }
            break;
        case JOURNAL_EVIDENCE: f->evidences++; break;
    }
    int fd = open(path, O_RDWR | O_CLOEXEC);
    CHECK(fd >= 0);
    r->real = (rig){.pool = r->pool, .j = r->log, .fd = fd};
}
static void put(journal *j, journal_record_type type, uint64_t owner, const uint8_t *p, size_t n)
{
    journal_request *q;
    CHECK(journal_append(j, &(journal_record){type, owner, p, n}, &q) == JOURNAL_OK);
    CHECK(journal_request_result(q).status == JOURNAL_OK);
    journal_request_release(q);
}
/* The records of an opened file: the host's and edit's half. */
static void journal_open(buf *b)
{
    static uint8_t p[256 + OS_PATH_MAX];
    size_t n = 0, had = 0;
    uint8_t head[JOURNAL_PREFIX_BYTES];
    int fd = open(b->path, O_RDONLY);
    ssize_t got = pread(fd, head, sizeof head, 0);
    CHECK(got >= 0 && close(fd) == 0);
    had = (size_t)got;
    file_target t;
    observe(b->path, &t);
    journal_generation g = {.key = 1, .identity = wire(&t.expectation), .prefix_len = (uint32_t)had,
                            .prefix_crc32c = journal_crc32c(head, had),
                            .location = (const uint8_t *)b->path, .location_len = strlen(b->path)};
    journal_request *q = NULL;
    CHECK(journal_source_key(b->r->log, &g, &b->key, &q) == JOURNAL_OK && b->key != 0);
    if (q != NULL) journal_request_release(q);
    journal_base base = {.generation_key = b->key, .content_id = b->id};
    CHECK(journal_base_encode(p, sizeof p, &n, &base) == JOURNAL_CODEC_OK);
    put(b->r->log, JOURNAL_REC_BASE, b->owner, p, n);
    journal_target at = {.binding = JOURNAL_TARGET_BOUND, .presence = JOURNAL_PRESENT, .expected = g.identity,
                         .path = g.location, .path_len = g.location_len};
    CHECK(journal_target_encode(p, sizeof p, &n, &at) == JOURNAL_CODEC_OK);
    put(b->r->log, JOURNAL_REC_TARGET, b->owner, p, n);
}
enum kill_at { KILL_BEFORE_RENAME, KILL_AFTER_RENAME, KILLS };
/* A process that types "x " into "disk", saves, and is killed there. */
static void killed_save(const char *dir, const char *log, enum kill_at at)
{
    fflush(NULL);
    pid_t child = fork();
    CHECK(child >= 0);
    if (child == 0) {
        TEST("the save that is killed");
        found none;
        rig_recover(&r, log, &none);
        CHECK(none.buffers == 0);
        journal_request_release(none.recovery);
        CHECK(rmdir(r.dir) == 0 && snprintf(r.dir, sizeof r.dir, "%s", dir) > 0);
        buf_open(&r, 0, &a, "file.txt", "disk", false);
        journal_open(&a);
        journal_command *c = key_begin(&r.real, a.owner, 2);
        fill_insert(c, 0, "x ", 2);
        journal_request_release(journal_command_final(c));
        type(&a, "x ");
        to_writing(&r, &a);
        if (at == KILL_AFTER_RENAME) {
            gate_at(FILE_STEP_RENAMED);
            a.fence_answer = SAVECTL_OK;
            pump(&r);
            CHECK(atomic_load(&gate_entered));
        }
        CHECK(holds(a.path, at == KILL_AFTER_RENAME ? "x disk" : "disk"));
        written w = wrote(&r);
        CHECK(w.prepared == 1 && w.finished == 0 && w.cancelled == 0);
        CHECK(kill(getpid(), SIGKILL) == 0);
    }
    int status = -1;
    CHECK(waitpid(child, &status, 0) == child && WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
}
/* The host's half of the next start: the buffer takes what was found. */
static void take_found(rig_t *r, buf *b, const found *f, const char *path)
{
    CHECK(f->buffers == 1 && f->owner != 0 && f->current_id != 0 && f->has_target);
    memset(b, 0, sizeof *b);
    b->r = r;
    b->owner = f->owner;
    b->id = b->next_id = f->current_id;
    CHECK(snprintf(b->path, sizeof b->path, "%s", path) > 0);
    b->tree = f->tree;
    if (b->tree == NULL) { /* nothing may be shown, and nothing vouches for it */
        CHECK(piece_open_copy(r->reserve, NULL, 0, &b->tree) == PIECE_OK);
        b->checkpoint_answer = SAVECTL_SOURCE;
    }
    file_target now;
    observe(path, &now);
    savectl_options o = buf_options(b, NULL, &now);
    o.saved_id = f->saved_id;
    CHECK((f->pending != NULL) == f->has_prepared);
    savectl_recovery rec = {&f->target, f->pending != NULL ? &f->prepared : NULL, f->pending};
    o.recovery = &rec;
    CHECK(savectl_create(&b->s, &o) == SAVECTL_OK);
    b->admissions = f->pending != NULL;
    r->bufs[0] = b;
    journal_request_release(f->recovery); /* create has copied what it needs */
}
static bool text_is(const buf *b, const char *want)
{
    piece_iter it;
    const uint8_t *run;
    size_t at = 0, n = strlen(want);
    if (piece_length(piece_tree_view(b->tree)) != n) return false;
    piece_iter_init(&it, piece_tree_view(b->tree), 0);
    for (size_t k; (k = piece_iter_next(&it, &run)) != 0; at += k)
        if (memcmp(run, want + at, k) != 0) return false;
    return at == n;
}
/* Restart, end the open save, and restart again: the second start must find
 * what the first one left, with no open save. */
static void t_killed(void)
{
    static const char *const names[] = {"killed before the rename", "killed after the rename",
                                        "killed after it, then a foreign file"};
    char dir[2048], log[OS_PATH_MAX], path[OS_PATH_MAX];
    CHECK(getcwd(dir, sizeof dir) != NULL);
    size_t cwd = strlen(dir);
    (void)mkdir("build/savectl", 0700);
    for (int i = 0; i < 3; i++) {
        CHECK(snprintf(dir + cwd, sizeof dir - cwd, "/build/savectl/%ld-killed-%d", (long)getpid(), i) > 0);
        CHECK(mkdir(dir, 0700) == 0);
        CHECK(snprintf(log, sizeof log, "%s/journal", dir) > 0 && snprintf(path, sizeof path, "%s/file.txt", dir) > 0);
        killed_save(dir, log, i == 0 ? KILL_BEFORE_RENAME : KILL_AFTER_RENAME);
        if (i == 2) replace_file(path, "foreign");

        TEST(names[i]);
        found f;
        rig_recover(&r, log, &f);
        CHECK(f.pending != NULL && (f.tree == NULL) == (i == 2) && f.evidences == (i == 2) && f.current_id == 2);
        unsigned renamed = atomic_load(&renames);
        take_found(&r, &a, &f, path);
        CHECK(i == 2 || text_is(&a, "x disk"));
        pump(&r);
        if (i == 0) {
            CHECK(phase(&a) == SAVECTL_RECOVERY_PENDING_CLEAN && savectl_resolve(a.s) == SAVECTL_OK);
            pump(&r);
            CHECK(phase(&a) == SAVECTL_IDLE_CLEAN && model(&a).outcome == SAVECTL_CANCELLED && model(&a).dirty);
            CHECK(a.last.result == SAVECTL_PRIOR && holds(path, "disk"));
        } else if (i == 1) {
            expect(&a, SAVECTL_IDLE_CLEAN, SAVECTL_SAVED, SAVECTL_OK, false);
            CHECK(a.last.result == SAVECTL_INSTALLED && holds(path, "x disk"));
        } else { /* v2-0fv.29 section 1: no CANCELLED until a checkpoint secures a text */
            CHECK(phase(&a) == SAVECTL_RECOVERY_PENDING_CHANGED);
            CHECK(!buf_settle(&r, &a) && a.releases == 0 && wrote(&r).cancelled == 0);
            salvage(&r, &a);
            a.checkpoint_answer = SAVECTL_OK;
        }
        CHECK(atomic_load(&renames) == renamed);
        buf_close(&r, 0);
        CHECK(wrote(&r).prepared == 1 && wrote(&r).finished == (i == 1) && wrote(&r).cancelled == (i != 1));
        rig_stop(&r);

        AGAIN(names[i]);
        rig_recover(&r, log, &f);
        CHECK(f.pending == NULL && f.tree != NULL && f.evidences == 0);
        take_found(&r, &a, &f, path);
        CHECK(text_is(&a, i == 2 ? "salvaged" : "x disk") && holds(path, i == 0 ? "disk" : i == 1 ? "x disk" : "foreign"));
        CHECK(model(&a).dirty == (i != 1) && (i != 1 || phase(&a) == SAVECTL_IDLE_CLEAN));
        buf_close(&r, 0);
        rig_stop(&r);
        remove_dir(dir);
    }
}

int main(void)
{
    t_killed();
    t_lost_writeback();
    t_moved_journal();
    run_scenarios();
    t_full_image();
    for (size_t i = 0; i < sizeof skipped / sizeof *skipped; i++) printf("  SKIPPED %s\n", skipped[i]);
    printf("savectl_writer_test: ok, %zu skipped\n", sizeof skipped / sizeof *skipped);
    return 0;
}
