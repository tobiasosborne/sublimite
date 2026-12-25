/* savectl fuzzer (v2-0fv.32): random user actions, foreign programs, disk
 * faults, journal answers and partial turns on two controllers, against a flat
 * oracle: the bytes of every published version, the bytes each name must hold,
 * and the signed answer table. The oracle never asks the controller why.
 *
 * After every operation:
 *   - a name holds what the oracle says, or the save in flight's version;
 *   - SAVED means the name holds the version of that request, and no foreign
 *     file that nobody accepted was replaced for it;
 *   - clean means the saved version is the live one;
 *   - an action out of turn gives the signed answer and changes nothing;
 *   - a reload is taken only when no edit and no hint came after it;
 *   - a token is released once, and all are at rest;
 *   - after a hint that could look, a deleted file leaves no saved version.
 * At the end every hold is given back; the journal double stops the process on
 * a second terminal, a lost credit or a leaked request. */
#include "../tests/support/savectl_scenarios.h"

enum { VERSIONS = 256, TEXT_MAX = 48, NAMES = 2, OPS_MAX = 96 };
typedef struct text { uint8_t len; char bytes[TEXT_MAX]; } text;
typedef struct name {
    char path[OS_PATH_MAX];
    text disk;
    bool there, foreign, accepted;
} name;
typedef struct side {
    buf b;
    text version[VERSIONS];
    name names[NAMES];
    int bound;            /* the name Ctrl+S goes to */
    int target;           /* of the save in flight */
    uint64_t flying, seen; /* its content id; the request last judged */
    uint64_t news, reloaded; /* edits and hints so far; at the reload */
    bool accepting;       /* a Keep or reload may accept what comes next */
} side;
static side sides[2];
static rig_t R;
static int armed = -1; /* side whose bound name the RENAMED hook will take */
static int armed_name;

#define NEED(x) do { if (!(x)) { fprintf(stderr, "savectl_fuzz:%d: %s\n", __LINE__, #x); abort(); } } while (0)

static text text_of(const char *s)
{
    text t = {.len = (uint8_t)strlen(s)};
    memcpy(t.bytes, s, t.len);
    return t;
}
static text live(const piece_tree *tree)
{
    piece_snapshot *s;
    NEED(piece_snapshot_take((piece_tree *)(uintptr_t)tree, &s) == PIECE_OK);
    text t = {0};
    piece_iter it;
    const uint8_t *p;
    size_t n;
    piece_iter_init(&it, piece_snapshot_view(s), 0);
    while ((n = piece_iter_next(&it, &p)) != 0) {
        NEED(t.len + n <= TEXT_MAX);
        memcpy(t.bytes + t.len, p, n);
        t.len = (uint8_t)(t.len + n);
    }
    piece_snapshot_release(s);
    return t;
}
static bool same_text(const text *x, const text *y)
{
    return x->len == y->len && memcmp(x->bytes, y->bytes, x->len) == 0;
}
static bool on_disk(const name *n, const text *want, bool there)
{
    int fd = open(n->path, O_RDONLY);
    if (fd < 0) return !there;
    text got = {0};
    char more;
    ssize_t k = read(fd, got.bytes, TEXT_MAX);
    bool end = read(fd, &more, 1) == 0;
    NEED(k >= 0 && close(fd) == 0);
    got.len = (uint8_t)k;
    return there && end && same_text(&got, want);
}

static void take_name(name *n, const char *bytes, bool accepting)
{
    n->disk = bytes != NULL ? text_of(bytes) : (text){0};
    n->there = bytes != NULL;
    n->foreign = true;
    n->accepted = accepting;
}

static void judge(void)
{
    if (armed >= 0 && atomic_load(&foreign_step) == 0) {
        side *s = &sides[armed];
        take_name(&s->names[armed_name], "hook", s->accepting);
        armed = -1;
    }
    for (int i = 0; i < 2; i++) {
        side *s = &sides[i];
        savectl_model m = model(&s->b);
        bool idle = m.phase == SAVECTL_IDLE_CLEAN || m.phase == SAVECTL_IDLE_CHANGED;
        NEED(m.current_id == s->b.id);
        NEED(m.dirty == (m.saved_id == 0 || m.saved_id != m.current_id));
        if (m.outcome == SAVECTL_SAVED && m.request_id != s->seen) {
            name *n = &s->names[s->target];
            NEED(m.phase == SAVECTL_IDLE_CLEAN && m.saved_id == s->flying);
            NEED(!n->foreign || n->accepted); /* nobody's file was replaced */
            NEED(s->b.last.result == SAVECTL_INSTALLED);
            n->disk = s->version[s->flying];
            n->there = true;
            n->foreign = false;
            s->bound = s->target;
            memcpy(s->b.path, n->path, sizeof s->b.path);
        }
        /* An install that no look could verify is cancelled as a conflict. Our
         * bytes stay under the name, and the user is asked about them. */
        name *left = &s->names[s->target];
        if (m.outcome == SAVECTL_CANCELLED && m.request_id != s->seen &&
            m.phase == SAVECTL_IDLE_CHANGED && !on_disk(left, &left->disk, left->there) &&
            on_disk(left, &s->version[s->flying], true)) {
            left->disk = s->version[s->flying];
            left->there = left->foreign = true;
            left->accepted = false;
        }
        if (idle && m.request_id != 0) s->seen = m.request_id;
        for (int k = 0; k < NAMES; k++) {
            const name *n = &s->names[k];
            bool flying = !idle && k == s->target && on_disk(n, &s->version[s->flying], true);
            NEED(flying || on_disk(n, &n->disk, n->there));
        }
        NEED(s->b.admissions - s->b.releases <= 1);
        if (m.phase == SAVECTL_IDLE_CLEAN) {
            NEED(s->b.releases == s->b.admissions);
            if (!savectl_runnable(s->b.s)) s->accepting = false;
        }
        text now = live(s->b.tree);
        NEED(same_text(&now, &s->version[s->b.id]));
    }
}

static void open_side(int i)
{
    side *s = &sides[i];
    memset(s, 0, sizeof *s);
    static const char *const files[2][NAMES] = {{"a0", "a1"}, {"b0", "b1"}};
    buf_open(&R, i, &s->b, files[i][0], "disk", false);
    for (int k = 0; k < NAMES; k++) {
        NEED(snprintf(s->names[k].path, OS_PATH_MAX, "%s/%s", R.dir, files[i][k]) > 0);
        if (k != 0) (void)unlink(s->names[k].path);
    }
    s->names[0].disk = s->version[1] = text_of("disk");
    s->names[0].there = true;
}
/* Every fault ends, as it does for a user who waits. */
static void heal(void)
{
    atomic_store(&fault_dir_sync, 0);
    atomic_store(&fault_file_sync, 0);
    atomic_store(&fault_stat_path, 0);
    atomic_store(&fault_submit, 0);
    atomic_store(&fault_rename, RENAME_OK);
    atomic_store(&foreign_step, 0);
    armed = -1;
    for (int c = 0; c < SJ_CALLS; c++) {
        sj_refuse(R.log, (sj_call)c, JOURNAL_OK, 0);
        sj_hold(R.log, (sj_call)c, false);
    }
    sj_tear(R.log, SJ_NONE, false);
    sj_next_barrier(R.log, 1000000, SJ_DURABLE);
    sj_next_checkpoint(R.log, JOURNAL_OK);
    sj_set_units(R.log, 1000);
    sj_recover(R.log);
    for (int i = 0; i < 2; i++)
        if (R.bufs[i] != NULL) {
            R.bufs[i]->fence_answer = SAVECTL_OK;
            R.bufs[i]->checkpoint_answer = SAVECTL_OK;
        }
}

static void foreign(side *s, int k, uint8_t how)
{
    static const char *const words[] = {"foreign", "other", "f", "longer foreign text"};
    const char *word = words[how >> 2 & 3];
    name *n = &s->names[k];
    pump(&R); /* a race with the last check before a rename is no finding */
    judge();
    if ((how & 3) == 3 && !n->there) return; /* nothing to delete: no act, and an acceptance stands */
    switch (how & 3) {
    case 0:
    case 1: replace_file(n->path, word); break;
    case 2: write_file(n->path, word, strlen(word), O_TRUNC); break;
    case 3: (void)unlink(n->path); word = NULL; break;
    }
    take_name(n, word, s->accepting);
}

/* A controller at rest that can look finds out at once that its file is gone. */
static void hint(side *s)
{
    savectl_model m = model(&s->b);
    const file_expectation *e = savectl_target_identity(s->b.s);
    bool looks = m.phase == SAVECTL_IDLE_CLEAN && m.closing == SAVECTL_OPEN &&
                 !savectl_runnable(s->b.s) && !rig_jobs(&R) && atomic_load(&fault_stat_path) == 0 &&
                 atomic_load(&fault_submit) == 0 && e != NULL && e->presence == FILE_PRESENT &&
                 access(s->b.path, F_OK) != 0;
    savectl_file_event(s->b.s);
    s->news++;
    if (!looks) return;
    pump(&R);
    m = model(&s->b);
    NEED(m.phase == SAVECTL_IDLE_CHANGED && m.saved_id == 0 && m.dirty);
}

/* An action whose signed answer is a refusal changes nothing. */
static void user(side *s, action what, uint8_t arg)
{
    savectl_model before = model(&s->b);
    savectl_err want = answers[before.phase][before.closing][what];
    if (what == A_SAVE && want == SAVECTL_OK) {
        s->flying = s->b.id;
        int k = arg & 1 ? (int)(arg >> 1 & 1) : s->bound;
        bool looks = k != s->bound || savectl_target_identity(s->b.s) == NULL;
        s->target = k;
        savectl_err e = looks ? save_as(&s->b, s->names[k].path) : save(&s->b);
        if (e == SAVECTL_OK && looks) s->names[k].accepted = true; /* observed just now */
        NEED(e != SAVECTL_CLOSED);
        return;
    }
    if (what == A_TAKE && want == SAVECTL_OK) {
        if (s->b.next_id + 2 >= VERSIONS || !adopt_reload(&s->b)) return;
        NEED(s->news == s->reloaded); /* anything newer revokes it */
        release_reloaded(&R, s->b.spent[0]);
        s->b.spent[0] = NULL;
        s->version[s->b.id] = live(s->b.tree);
        s->names[s->bound].accepted = true;
        return;
    }
    if (what == A_REBASE && want == SAVECTL_OK) {
        if (arg & 1) {
            (void)savectl_rebase_target(s->b.s, NULL);
        } else if (act(&s->b, A_REBASE) == SAVECTL_OK) {
            s->names[s->bound].accepted = true;
        }
        return;
    }
    savectl_err got = act(&s->b, what);
    if (want == SAVECTL_OK) {
        if (got == SAVECTL_OK && (what == A_KEEP || what == A_RELOAD))
            s->accepting = s->names[s->bound].accepted = true;
        if (got == SAVECTL_OK && what == A_RELOAD) s->reloaded = s->news;
        NEED(got == SAVECTL_OK || got == SAVECTL_BUSY || got == SAVECTL_FILE_IO);
        return;
    }
    savectl_model after = model(&s->b);
    NEED(got == want && same_model(&before, &after));
}

static void edit(side *s, uint8_t arg)
{
    if (s->b.next_id + 2 >= VERSIONS) return;
    if (arg & 1) { /* undo or redo to a version that this history still has */
        uint64_t to = 1 + (uint64_t)(arg >> 1) % s->b.next_id;
        const text *t = &s->version[to];
        text now = live(s->b.tree);
        NEED(piece_replace(s->b.tree, 0, now.len, (const uint8_t *)t->bytes, t->len) == PIECE_OK);
        s->b.id = to;
        savectl_content_identity(s->b.s, to);
        s->news++;
        return;
    }
    if (s->version[s->b.id].len + 1 > TEXT_MAX) return;
    char c[2] = {(char)('a' + (arg >> 1) % 26), 0};
    type(&s->b, c);
    s->news++;
    s->version[s->b.id] = live(s->b.tree);
}

static void fault(uint8_t arg)
{
    int n = 1 + (arg >> 4 & 3);
    switch (arg & 15) {
    case 0: atomic_store(&fault_dir_sync, n); break;
    case 1: atomic_store(&fault_stat_path, n); break;
    case 2: atomic_store(&fault_file_sync, 1); break;
    case 3: atomic_store(&fault_submit, n); break;
    case 4: atomic_store(&fault_rename, arg & 16 ? RENAME_REFUSED : RENAME_LOST); break;
    case 5: sj_tear(R.log, (sj_record)(1 + (arg >> 4 & 3)), arg >> 6 & 1); break;
    case 6: sj_next_barrier(R.log, arg >> 6, (sj_end)(arg >> 4 & 3)); break;
    case 7: sj_next_checkpoint(R.log, (journal_err[]){JOURNAL_SUPERSEDED, JOURNAL_IO, JOURNAL_NOMEM,
                                                      JOURNAL_SOURCE}[arg >> 4 & 3]); break;
    case 8: sj_refuse(R.log, (sj_call)(arg >> 4 & 3), (journal_err[]){JOURNAL_WAIT, JOURNAL_LIMIT,
                                                      JOURNAL_NOMEM, JOURNAL_IO}[arg >> 6], 1); break;
    case 9: sj_hold(R.log, arg & 16 ? SJ_SYNC : SJ_CHECKPOINT, arg >> 5 & 1); break;
    case 10: sj_set_units(R.log, arg >> 4); break;
    case 11: sj_set_units(R.log, 1000); break;
    case 12: (void)journal_reconcile(R.log); break;
    case 13: sj_recover(R.log); break;
    case 14: sides[arg >> 4 & 1].b.fence_answer =
                 (savectl_err[]){SAVECTL_OK, SAVECTL_BUSY, SAVECTL_LIMIT, SAVECTL_SOURCE}[arg >> 5 & 3];
             break;
    case 15: sides[arg >> 4 & 1].b.checkpoint_answer =
                 (savectl_err[]){SAVECTL_OK, SAVECTL_BUSY, SAVECTL_LIMIT, SAVECTL_SOURCE}[arg >> 5 & 3];
             break;
    }
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    rig_test = "fuzz";
    atomic_store(&skip_sync, true);
    rig_start(&R);
    open_side(0);
    open_side(1);
    for (size_t at = 0, ops = 0; at + 1 < size && ops < OPS_MAX; at += 2, ops++) {
        side *s = &sides[data[at] >> 7];
        uint8_t arg = data[at + 1];
        switch (data[at] & 15) {
        case 0: edit(s, arg); break;
        case 1:
        case 2: user(s, A_SAVE, arg); break;
        case 3: user(s, A_RESOLVE, arg); break;
        case 4: user(s, A_KEEP, arg); break;
        case 5: user(s, A_RELOAD, arg); break;
        case 6: user(s, A_TAKE, arg); break;
        case 7: if ((arg & 3) == 0) user(s, A_REBASE, (uint8_t)(arg >> 2)); break;
        case 8: foreign(s, arg >> 7 ? 1 - s->bound : s->bound, arg); break;
        case 9:
            hint(s);
            break;
        case 10: /* a foreign rename right behind ours */
            if (armed < 0) {
                pump(&R);
                judge();
                armed = (int)(s - sides);
                armed_name = s->target;
                foreign_at(FILE_STEP_RENAMED, s->names[s->target].path, "hook");
                /* The other side's rename would fire it too: only one may run. */
                if (phase(&sides[1 - armed].b) != SAVECTL_IDLE_CLEAN) {
                    atomic_store(&foreign_step, 0);
                    armed = -1;
                }
            }
            break;
        case 11:
        case 12: fault(arg); break;
        case 13: savectl_tick(s->b.s); break;
        case 14:
            if ((arg & 7) == 0) savectl_close_begin(s->b.s);
            if ((arg & 7) == 2) savectl_discard(s->b.s);
            if ((arg & 7) == 1 && model(&s->b).closing == SAVECTL_CLOSE_PENDING) {
                int i = (int)(s - sides);
                heal();
                buf_close(&R, i);
                open_side(i);
                judge(); /* a save of the other side can have ended in there */
            }
            break;
        case 15: break;
        }
        /* The hook belongs to one side's save, to the name it goes to. */
        if (armed >= 0 && (sides[armed].target != armed_name ||
                           phase(&sides[1 - armed].b) != SAVECTL_IDLE_CLEAN)) {
            int none = FILE_STEP_RENAMED;
            if (atomic_compare_exchange_strong(&foreign_step, &none, 0)) armed = -1;
        }
        if (!(data[at] & 16)) {
            pump(&R);
            judge();
        }
    }
    pump(&R);
    judge();
    heal();
    for (int i = 0; i < 2; i++) buf_close(&R, i);
    rig_stop(&R);
    return 0;
}
