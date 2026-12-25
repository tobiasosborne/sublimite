/* Random command sequences through the whole application, in this process,
 * against flat bytes: three buffers, their histories, a caret, and now and
 * then a torn journal append, a disk that is full for a while, so that the
 * journal moves into memory and back, and a rotation. Doubles as in tests/app_test.c. */
#include "../tests/support/app_client.h"
#include "os/os.h"

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

app_step_result __real_app_step(app *a);
app_step_result __wrap_app_step(app *a);
app_step_result __wrap_app_step(app *a) { return __real_app_step(a); }

/* (G) Small enough that a run is mostly commands, not copying. */
enum { BUFFERS = 3, STATES = 65, TEXT = 512, OPS = 64 };
typedef enum how { BY_TYPE, BY_DELETE, BY_PLAN } how;
typedef struct state { char text[TEXT]; size_t n; how by; } state;
typedef struct model {
    uint64_t owner;
    state s[STATES];
    size_t at, top;
} model;

static model buffers[BUFFERS];

/* The final reply of id, past one interim SUSPENDED. */
static void applied(client *c, uint64_t id)
{
    reply r;
    CHECK(hear_within(c, &r, CLIENT_PATIENCE_MS) && r.id == id);
    if (!strcmp(r.kind, "SUSPENDED")) {
        reply_free(&r);
        CHECK(hear_within(c, &r, CLIENT_PATIENCE_MS) && r.id == id);
    }
    CHECK(!strcmp(r.kind, "APPLY"));
    reply_free(&r);
}

static bool same(client *c, const model *m, const state *s)
{
    const reply *r = hear(c, ask(c, "READ %u %u %u", m->owner, (uint64_t)0, (uint64_t)s->n), "BYTES");
    bool equal = r->len[3] == s->n && memcmp(r->field[3], s->text, s->n) == 0;
    /* and no byte more */
    r = hear(c, ask(c, "LINE_START %u %u", m->owner, UINT64_MAX), "START");
    size_t lines = 0;
    for (size_t i = 0; i < s->n; i++) lines += s->text[i] == '\n';
    return equal && num(r, 4) == lines;
}

static uint64_t length_of(client *c, const model *m)
{
    uint64_t lo = 0, hi = TEXT + 1;
    while (hi - lo > 1) {
        uint64_t mid = lo + (hi - lo) / 2u;
        reply r;
        uint64_t id = ask(c, "READ %u %u %u", m->owner, mid, (uint64_t)0);
        CHECK(hear_within(c, &r, CLIENT_PATIENCE_MS) && r.id == id);
        if (!strcmp(r.kind, "BYTES")) lo = mid;
        else hi = mid;
        reply_free(&r);
    }
    return lo;
}

/* One undo step is one plan, or one or more keys of a kind in a row. Texts
 * along such a run all differ in length, so the length finds the state. */
static void replayed(client *c, model *m, bool undo)
{
    uint64_t n = length_of(c, m);
    size_t j = m->at;
    if (undo && m->at > 0) {
        how by = m->s[j].by;
        do j--; while (m->s[j].n != n && by != BY_PLAN && j > 0 && m->s[j].by == by);
    } else if (!undo && m->at < m->top) {
        how by = m->s[++j].by;
        while (m->s[j].n != n && by != BY_PLAN && j < m->top && m->s[j + 1].by == by) j++;
    }
    CHECK(m->s[j].n == n && same(c, m, &m->s[j]));
    m->at = j;
}

static void change(model *m, size_t off, size_t del, const char *p, size_t n, how by)
{
    state *to = &m->s[m->at + 1];
    *to = m->s[m->at];
    memmove(to->text + off + n, to->text + off + del, to->n - off - del);
    memcpy(to->text + off, p, n);
    to->n += n - del;
    to->by = by;
    m->top = ++m->at;
}

/* The one reply of id is either kind. */
static bool heard(client *c, uint64_t id, const char *kind, const char *other)
{
    reply r;
    CHECK(hear_within(c, &r, CLIENT_PATIENCE_MS) && r.id == id);
    bool first = !strcmp(r.kind, kind);
    CHECK(first || !strcmp(r.kind, other));
    reply_free(&r);
    return first;
}

/* The disk of the journal fills up or has room again, and the time of the next
 * attempt has come. */
static void turn_disk(void)
{
    atomic_store(&app_script_shared->no_room, !atomic_load(&app_script_shared->no_room));
    atomic_fetch_add(&app_script_shared->later_ns, UINT64_C(5000000000));
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    static client base;
    app_script_map();
    if (!base.dir[0]) client_paths(&base, "fuzz");
    client c = base;
    memset(buffers, 0, sizeof buffers);
    (void)unlink(c.journal);
    int pair[2];
    CHECK(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, pair) == 0);
    CHECK(app_create(&c.inside, pair[0], c.journal).status == APP_OK);
    c.fd = pair[1];
    model *m = NULL;
    uint64_t caret = 0;
#define NEXT (i < size ? data[i++] : 0u)
    size_t i = 0;
    for (int op = 0; op < OPS && i < size; op++) {
        unsigned what = NEXT;
        if (!m || what % 16 == 15) {
            /* choose a buffer, opening or closing it on the way */
            model *to = &buffers[(what >> 4) % BUFFERS];
            if (to->owner && m == to && (what & 0x80)) {
                /* In memory it cannot promise what CLOSED does, but closes. */
                (void)heard(&c, ask(&c, "CLOSE_DISCARD"), "CLOSED", "REFUSED");
                memset(to, 0, sizeof *to);
                refused(&c, ask(&c, "SWITCH %u", UINT64_C(77777)), "APP", "NO_OWNER");
                m = NULL;
                continue;
            }
            if (!to->owner) to->owner = open_new(&c);
            else (void)hear(&c, ask(&c, "SWITCH %u", to->owner), "SELECTED");
            m = to;
            (void)hear(&c, ask(&c, "SELECT %u %u", (uint64_t)0, (uint64_t)0), "APPLY");
            caret = 0;
            continue;
        }
        const state *now = &m->s[m->at];
        size_t off = NEXT * (size_t)257u % (now->n + 1u);
        char p[16];
        size_t n = 1u + (what >> 4);
        for (size_t k = 0; k < n; k++) p[k] = "ab\n\tcd"[(what + k * 5u + off) % 6u];
        if (now->n + n > TEXT || m->at + 1 == STATES) continue;
        if (what % 16 == 14) atomic_store(&app_script_shared->torn_appends, 1);
        if (what % 32 == 13) turn_disk();
        if (what % 32 == 29) {      /* after the barrier that is due */
            atomic_fetch_add(&app_script_shared->later_ns, UINT64_C(1000000000));
            (void)heard(&c, ask(&c, "COMPACT"), "COMPACTED", "REFUSED");
        }
        switch (what % 7) {
        case 0:
        case 1:
            applied(&c, ask(&c, "TYPE %b", p, n));
            change(m, (size_t)caret, 0, p, n, BY_TYPE);
            caret += n;
            break;
        case 2:
            if (off == now->n) break;
            n = n < now->n - off ? n : now->n - off;
            applied(&c, ask(&c, "DELETE %u %u", (uint64_t)off, (uint64_t)n));
            change(m, off, n, "", 0, BY_DELETE);
            caret = off;
            break;
        case 3: {
            size_t del = NEXT % (now->n - off + 1u);
            applied(&c, ask(&c, "REPLACE %u %u %b", (uint64_t)off, (uint64_t)del, p, n));
            change(m, off, del, p, n, BY_PLAN);
            caret = off + n;
            break;
        }
        case 4:
        case 5:
            applied(&c, ask(&c, what % 7 == 4 ? "UNDO" : "REDO"));
            replayed(&c, m, what % 7 == 4);
            caret = 0;
            (void)hear(&c, ask(&c, "SELECT %u %u", (uint64_t)0, (uint64_t)0), "APPLY");
            break;
        case 6:
            (void)hear(&c, ask(&c, "SELECT %u %u", (uint64_t)off, (uint64_t)off), "APPLY");
            caret = off;
            break;
        }
        CHECK(same(&c, m, &m->s[m->at]));
    }
    atomic_store(&app_script_shared->torn_appends, 0);
    if (atomic_load(&app_script_shared->no_room)) turn_disk();
    for (int k = 0; k < BUFFERS; k++)
        if (buffers[k].owner) CHECK(same(&c, &buffers[k], &buffers[k].s[buffers[k].at]));
    (void)hear(&c, ask(&c, "QUIT"), "CLOSED_SESSION");
    while (app_step(c.inside).step == APP_STEP_MORE) { }
    app_destroy(c.inside);
    close(c.fd);
    free(c.buffer);
    return 0;
}
