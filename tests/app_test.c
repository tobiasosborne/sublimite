/* The minimal application from a separate parent process, over the stream,
 * against an independent flat byte model. The kernel, the file module and
 * the pool are real. */
#include "support/app_client.h"

app_step_result __real_app_step(app *a);
app_step_result __wrap_app_step(app *a);
app_step_result __wrap_app_step(app *a)
{
    atomic_fetch_add(&app_script_shared->turns, 1);
    return __real_app_step(a);
}
#define script app_script_shared

static void edits(void)
{
    client c;
    client_paths(&c, "edits");
    client_start(&c);
    uint64_t o = open_new(&c);
    const reply *r = hear(&c, ask(&c, "TYPE %s", "hello"), "APPLY");
    CHECK(num(r, 2) == o && num(r, 4) == 1);
    text_is(&c, o, "hello");
    (void)hear(&c, ask(&c, "SELECT %u %u", (uint64_t)1, (uint64_t)4), "APPLY");
    (void)hear(&c, ask(&c, "TYPE %s", "ipp"), "APPLY");
    text_is(&c, o, "hippo");
    (void)hear(&c, ask(&c, "DELETE %u %u", (uint64_t)0, (uint64_t)3), "APPLY");
    text_is(&c, o, "po");
    (void)hear(&c, ask(&c, "REPLACE %u %u %s", (uint64_t)1, (uint64_t)1, "ny\n"), "APPLY");
    /* the caret is at the inserted end */
    (void)hear(&c, ask(&c, "TYPE %s", "!"), "APPLY");
    text_is(&c, o, "pny\n!");
    refused(&c, ask(&c, "DELETE %u %u", (uint64_t)4, (uint64_t)2), "EDIT", "RANGE");
    refused(&c, ask(&c, "SELECT %u %u", (uint64_t)6, (uint64_t)0), "APP", "RANGE");
    static const char *const back[] = { "pny\n", "po", "hippo", "hello", "", "" };
    for (int i = 0; i < 6; i++) {
        r = hear(&c, ask(&c, "UNDO"), "APPLY");
        if (i == 4) CHECK(num(r, 3) == 1);   /* the origin's identity again */
        text_is(&c, o, back[i]);
    }
    CHECK(!strcmp(status(&c, o)->field[ST_DIRTY], "0"));
    for (int i = 0; i < 6; i++) (void)hear(&c, ask(&c, "REDO"), "APPLY");
    text_is(&c, o, "pny\n!");
    r = status(&c, o);
    CHECK(num(r, ST_CURRENT) != 1 && num(r, ST_SAVED) == 1 && num(r, ST_DIRTY) == 1);
    CHECK(!strcmp(r->field[ST_ENTRY], "LIVE") && !strcmp(r->field[ST_SAVE], "IDLE_CLEAN") &&
          !strcmp(r->field[ST_OUTCOME], "NO_SAVE") && !r->len[ST_ORIGIN]);
    r = hear(&c, ask(&c, "LINE_BEFORE %u %u", o, (uint64_t)4), "RANK");
    CHECK(num(r, 2) == 1 && num(r, 3) == 1);
    r = hear(&c, ask(&c, "LINE_START %u %u", o, (uint64_t)1), "START");
    CHECK(num(r, 2) == 1 && num(r, 3) == 4 && num(r, 4) == 1);
    refused(&c, ask(&c, "READ %u %u %u", o + 1, (uint64_t)0, (uint64_t)0), "APP", "NO_OWNER");
    client_quit(&c);
}

static void membership(void)
{
    client c;
    client_paths(&c, "membership");
    const char *a = client_file(&c, "a.txt"), *b = client_file(&c, "b.txt"), *hard = client_file(&c, "hard.txt");
    file_put(a, "alpha\n", 6);
    file_put(b, "beta\n", 5);
    CHECK(link(a, hard) == 0);
    client_start(&c);
    refused(&c, ask(&c, "TYPE %s", "x"), "APP", "NO_ACTIVE");
    CHECK(!strcmp(list(&c), "0"));
    uint64_t oa = open_path(&c, a), ob = open_path(&c, b), n = open_new(&c);
    CHECK(oa && ob && n && oa != ob && ob != n);
    text_is(&c, oa, "alpha\n");
    /* The same file by name, by hard link and through a relative step. */
    CHECK(open_path(&c, a) == oa && open_path(&c, hard) == oa);
    char dotted[400];
    (void)snprintf(dotted, sizeof dotted, "%s/../%s/b.txt", c.dir, strrchr(c.dir, '/') + 1);
    CHECK(open_path(&c, dotted) == ob);
    char want[128];
    (void)snprintf(want, sizeof want, "%llu:BOUND %llu:BOUND %llu:UNTITLED %llu", (unsigned long long)oa,
                   (unsigned long long)ob, (unsigned long long)n, (unsigned long long)ob);
    CHECK(!strcmp(list(&c), want));
    CHECK(num(hear(&c, ask(&c, "SWITCH %u", oa), "SELECTED"), 2) == oa);
    (void)hear(&c, ask(&c, "TYPE %s", ">"), "APPLY");
    text_is(&c, oa, ">alpha\n");
    refused(&c, ask(&c, "SWITCH %u", (uint64_t)999), "APP", "NO_OWNER");
    /* Closing moves the selection to the next, at admission. */
    uint64_t closing = ask(&c, "CLOSE_DISCARD");
    uint64_t typed = ask(&c, "TYPE %s", "B");
    bool closed = false, applied = false;
    while (!closed || !applied) {
        reply r;
        CHECK(hear_within(&c, &r, CLIENT_PATIENCE_MS));
        if (r.id == closing) {
            CHECK(!strcmp(r.kind, "CLOSED") && num(&r, 2) == oa);
            closed = true;
        } else {
            CHECK(r.id == typed && !strcmp(r.kind, "APPLY") && num(&r, 2) == ob);
            applied = true;
        }
        reply_free(&r);
    }
    text_is(&c, ob, "Bbeta\n");
    CHECK(file_is(a, "alpha\n", 6));
    (void)hear(&c, ask(&c, "SWITCH %u", n), "SELECTED");
    (void)hear(&c, ask(&c, "CLOSE_DISCARD"), "CLOSED");   /* no next: the previous */
    (void)snprintf(want, sizeof want, "%llu:BOUND %llu", (unsigned long long)ob, (unsigned long long)ob);
    CHECK(!strcmp(list(&c), want));
    /* The file can be opened again, as a new owner. */
    CHECK(open_path(&c, a) > n);
    client_quit(&c);
}

/* A9: a slow open, its dependent input, and input for a ready owner. */
static void slow_open(void)
{
    client c;
    client_paths(&c, "slow");
    const char *a = client_file(&c, "a.txt");
    file_put(a, "slow\n", 5);
    client_start(&c);
    uint64_t n = open_new(&c);
    reply r;
    gate(&script->hold_canonical, 1);
    uint64_t opening = ask(&c, "OPEN %s", a);
    (void)hear(&c, ask(&c, "SWITCH %u", n), "SELECTED");
    (void)hear(&c, ask(&c, "TYPE %s", "ready"), "APPLY");
    gate(&script->hold_canonical, 0);
    uint64_t oa = num(hear(&c, opening, "OPENED"), 2);
    /* The finished open does not take the selection back. */
    (void)hear(&c, ask(&c, "TYPE %s", "!"), "APPLY");
    text_is(&c, n, "ready!");
    text_is(&c, oa, "slow\n");
    (void)hear(&c, ask(&c, "SWITCH %u", oa), "SELECTED");
    (void)hear(&c, ask(&c, "CLOSE_DISCARD"), "CLOSED");

    /* Input for the opening owner waits at the head; nothing overtakes it. */
    gate(&script->hold_canonical, 1);
    opening = ask(&c, "OPEN %s", a);
    uint64_t typed = ask(&c, "TYPE %s", "x"), listing = ask(&c, "LIST");
    CHECK(!hear_within(&c, &r, 100));
    gate(&script->hold_canonical, 0);
    oa = num(hear(&c, opening, "OPENED"), 2);
    CHECK(num(hear(&c, typed, "APPLY"), 2) == oa);
    (void)hear(&c, listing, "ENTRY");
    (void)hear(&c, listing, "ENTRY");
    (void)hear(&c, listing, "END");
    text_is(&c, oa, "xslow\n");

    /* A failed open refuses what was meant for it, and says why. */
    opening = ask(&c, "OPEN %s", client_file(&c, "missing"));
    typed = ask(&c, "TYPE %s", "lost");
    uint64_t undone = ask(&c, "UNDO");
    const reply *f = hear(&c, opening, "REFUSED");
    CHECK(!strcmp(f->field[2], "FILE") && !strcmp(f->field[4], "E_NOENT"));
    refused(&c, typed, "APP", "OPEN_FAILED");
    refused(&c, undone, "APP", "OPEN_FAILED");
    refused(&c, ask(&c, "OPEN %s", c.dir), "FILE", "ERR_NOTREG");
    text_is(&c, oa, "xslow\n");
    (void)hear(&c, ask(&c, "SWITCH %u", n), "SELECTED");
    (void)hear(&c, ask(&c, "TYPE %s", "?"), "APPLY");
    text_is(&c, n, "ready!?");
    client_quit(&c);
}

/* Two opens of one file at once, by two names. */
static void twin_opens(void)
{
    client c;
    client_paths(&c, "twins");
    const char *a = client_file(&c, "a.txt"), *hard = client_file(&c, "h.txt");
    file_put(a, "twin", 4);
    CHECK(link(a, hard) == 0);
    client_start(&c);
    uint64_t first = ask(&c, "OPEN %s", a), second = ask(&c, "OPEN %s", hard);
    uint64_t typed = ask(&c, "TYPE %s", "1");
    uint64_t o = num(hear(&c, first, "OPENED"), 2);
    CHECK(num(hear(&c, second, "OPENED"), 2) == o && num(hear(&c, typed, "APPLY"), 2) == o);
    text_is(&c, o, "1twin");
    client_quit(&c);
}

/* A34, through an edit: deleting a letter joins the flags after it. */
static void caret(void)
{
#define RI "\xF0\x9F\x87\xA6"
    client c;
    client_paths(&c, "caret");
    client_start(&c);
    uint64_t o = open_new(&c);
    /* four indicators, a letter, one more: the letter's caret is at 4 */
    (void)hear(&c, ask(&c, "TYPE %s", RI "a" RI RI RI RI), "APPLY");
    (void)hear(&c, ask(&c, "DELETE %u %u", (uint64_t)4, (uint64_t)1), "APPLY");
    text_is(&c, o, RI RI RI RI RI);
    (void)hear(&c, ask(&c, "TYPE %s", "x"), "APPLY");
    text_is(&c, o, RI RI "x" RI RI RI);
    (void)hear(&c, ask(&c, "UNDO"), "APPLY");
    (void)hear(&c, ask(&c, "SELECT %u %u", (uint64_t)4, (uint64_t)4), "APPLY");
    (void)hear(&c, ask(&c, "TYPE %s", "y"), "APPLY");
    text_is(&c, o, RI RI "y" RI RI RI);
    client_quit(&c);
}

static size_t flat_lines(const char *p, size_t n)
{
    size_t lines = 0;
    for (size_t i = 0; i < n; i++) lines += p[i] == '\n';
    return lines;
}

/* A mapped original: counted off the input path, exact before and after
 * edits, against flat bytes. */
static void mapped(void)
{
    client c;
    client_paths(&c, "mapped");
    const char *a = client_file(&c, "big.txt");
    /* five chunks and a bit, lines of every length up to 100 */
    size_t n = 5u * 65536u + 4321u;
    char *flat_text = malloc(n + 3);
    CHECK(flat_text);
    for (size_t i = 0, left = 0, line = 0; i < n; i++, left = left ? left - 1 : (++line * 37) % 100)
        flat_text[i] = left ? (char)('a' + i % 26) : '\n';
    file_put(a, flat_text, n);
    atomic_store(&script->map_from, 65536);
    client_start(&c);
    uint64_t o = open_path(&c, a);
    read_is(&c, o, flat_text, n);
    size_t mid = 2u * 65536u + 100u;
    (void)hear(&c, ask(&c, "REPLACE %u %u %s", (uint64_t)mid, (uint64_t)0, "\n\n\n"), "APPLY");
    memmove(flat_text + mid + 3, flat_text + mid, n - mid);
    memcpy(flat_text + mid, "\n\n\n", 3);
    n += 3;
    read_is(&c, o, flat_text, n);
    /* Unknown says so; exact comes without another edit. */
    for (int tries = 0;; tries++) {
        const reply *r = hear(&c, ask(&c, "LINE_BEFORE %u %u", o, (uint64_t)n), "RANK");
        if (num(r, 2)) break;
        CHECK(tries < CLIENT_PATIENCE_MS);
        (void)usleep(1000);
    }
    size_t lines = flat_lines(flat_text, n);
    for (size_t off = 0; off <= n; off += 9973) {
        const reply *r = hear(&c, ask(&c, "LINE_BEFORE %u %u", o, (uint64_t)off), "RANK");
        CHECK(num(r, 2) && num(r, 3) == flat_lines(flat_text, off));
    }
    for (size_t want = 0, at = 0, seen = 0; want <= lines; want += 97) {
        while (seen < want) seen += flat_text[at++] == '\n';
        const reply *r = hear(&c, ask(&c, "LINE_START %u %u", o, (uint64_t)want), "START");
        CHECK(num(r, 2) && num(r, 3) == at && num(r, 4) == want);
    }
    /* Closing during a count, and quiet afterwards. */
    (void)hear(&c, ask(&c, "CLOSE_DISCARD"), "CLOSED");
    (void)open_path(&c, a);
    (void)hear(&c, ask(&c, "CLOSE_DISCARD"), "CLOSED");
    client_quit(&c);
    atomic_store(&script->map_from, 0);
    free(flat_text);
}

static void bad_requests(void)
{
    client c;
    client_paths(&c, "bad");
    client_start(&c);
    static const char wire[] = "13:1:2,6:SWITCH,,11:1:3,4:NOPE,,10:1:3,3:NEW,,";
    uint64_t o = open_new(&c);
    client_write(&c, wire, sizeof wire - 1);
    refused(&c, 2, "APP", "ARITY");
    refused(&c, 3, "APP", "VERB");
    refused(&c, 3, "APP", "DUPLICATE_ID");
    c.id = 3;
    (void)hear(&c, ask(&c, "TYPE %s", "ok"), "APPLY");
    text_is(&c, o, "ok");
    /* A stream that breaks ends with its diagnosis; what came before counts. */
    uint64_t last = ask(&c, "TYPE %s", "!");
    client_write(&c, "nonsense", 8);
    (void)hear(&c, last, "APPLY");
    refused(&c, 0, "APP", "FRAMING");
    CHECK(client_wait(&c) == 0);
}

/* More requests than the FIFO holds, written before any reply is read. */
static void full_fifo(void)
{
    client c;
    client_paths(&c, "fifo");
    client_start(&c);
    uint64_t o = open_new(&c);
    enum { KEYS = 1000 };
    char want[KEYS + 1];
    for (int i = 0; i < KEYS; i++) {
        want[i] = (char)('a' + i % 26);
        (void)ask(&c, "TYPE %b", want + i, (size_t)1);
    }
    want[KEYS] = 0;
    for (uint64_t i = 0; i < KEYS; i++) (void)hear(&c, c.id - KEYS + 1 + i, "APPLY");
    text_is(&c, o, want);
    client_quit(&c);
}

/* A blocked save, a blocked open and an idle session cost no turns, and the
 * loop still serves. */
static void sleeping(void)
{
    client c;
    client_paths(&c, "sleeping");
    const char *a = client_file(&c, "a.txt"), *b = client_file(&c, "b.txt");
    file_put(a, "z", 1);
    file_put(b, "z", 1);
    client_start(&c);
    (void)open_path(&c, b);
    (void)hear(&c, ask(&c, "TYPE %s", "x"), "APPLY");
    for (int round = 0; round < 3; round++) {
        uint64_t waiting = 0;
        if (round == 1) {
            uint64_t base = atomic_load(&script->save_waiting);
            gate(&script->hold_save, 1);
            waiting = ask(&c, "SAVE");
            until(&script->save_waiting, base + 1);
        } else if (round == 2) {
            uint64_t base = atomic_load(&script->acquire_waiting);
            gate(&script->hold_canonical, 1);
            waiting = ask(&c, "OPEN %s", a);
            until(&script->acquire_waiting, base + 1);
        }
        (void)usleep(100000);   /* the turns that lead into the wait */
        uint64_t before = atomic_load(&script->turns);
        (void)usleep(300000);
        CHECK(atomic_load(&script->turns) == before);
        if (round == 1) {
            uint64_t n = open_new(&c);
            (void)hear(&c, ask(&c, "TYPE %s", "y"), "APPLY");
            text_is(&c, n, "y");
        }
        gate(&script->hold_save, 0);
        gate(&script->hold_canonical, 0);
        if (waiting) (void)hear(&c, waiting, round == 1 ? "SAVED" : "OPENED");
    }
    client_quit(&c);
}

/* A tab closed and a session ended while the disk still writes: the save is
 * finished first, with the text it began with. */
static void leaving(void)
{
    client c;
    reply r;
    client_paths(&c, "leaving");
    const char *a = client_file(&c, "a.txt"), *b = client_file(&c, "b.txt");
    file_put(a, "a", 1);
    file_put(b, "b", 1);
    client_start(&c);
    uint64_t n = open_new(&c), oa = open_path(&c, a);
    (void)hear(&c, ask(&c, "TYPE %s", "saved "), "APPLY");
    gate(&script->hold_save, 1);
    uint64_t saving = ask(&c, "SAVE");
    (void)hear(&c, ask(&c, "TYPE %s", "given up "), "APPLY");
    uint64_t closing = ask(&c, "CLOSE_DISCARD");
    CHECK(num(hear(&c, ask(&c, "TYPE %s", "next"), "APPLY"), 2) == n);
    CHECK(!strcmp(status(&c, oa)->field[ST_ENTRY], "CLOSING"));
    refused(&c, ask(&c, "SWITCH %u", oa), "APP", "NO_OWNER");
    char want[64];
    (void)snprintf(want, sizeof want, "%llu:UNTITLED %llu", (unsigned long long)n, (unsigned long long)n);
    CHECK(!strcmp(list(&c), want));
    CHECK(!hear_within(&c, &r, 100) && file_is(a, "a", 1));
    gate(&script->hold_save, 0);
    (void)hear(&c, saving, "SAVED");
    CHECK(num(hear(&c, closing, "CLOSED"), 2) == oa);
    CHECK(file_is(a, "saved a", 7));
    refused(&c, ask(&c, "STATUS %u", oa), "APP", "NO_OWNER");

    uint64_t ob = open_path(&c, b);
    (void)hear(&c, ask(&c, "TYPE %s", "last "), "APPLY");
    uint64_t waiting = atomic_load(&script->save_waiting);
    gate(&script->hold_save, 1);
    saving = ask(&c, "SAVE");
    until(&script->save_waiting, waiting + 1);
    closing = ask(&c, "CLOSE_DISCARD");
    uint64_t quitting = ask(&c, "QUIT");
    refused(&c, ask(&c, "NEW"), "APP", "CLOSING");
    CHECK(!hear_within(&c, &r, 100));
    gate(&script->hold_save, 0);
    (void)hear(&c, saving, "SAVED");
    CHECK(num(hear(&c, closing, "CLOSED"), 2) == ob);
    (void)hear(&c, quitting, "CLOSED_SESSION");
    CHECK(client_wait(&c) == 0 && file_is(b, "last b", 6));
}

/* A save that fails: the text from before it counts as saved only while the file still holds it. */
static void failed_saves(void)
{
    static const struct { app_script_fault fault; const char *file; uint64_t dirty; } cases[] = {
        { RENAME_REFUSED, "precious", 0 }, { RENAME_OVERTAKEN, "theirs", 1 }, { DIR_SYNC_FAILS, "", 1 },
    };
    client c;
    client_paths(&c, "failed-saves");
    const char *a = client_file(&c, "a.txt");
    client_start(&c);
    for (size_t i = 0; i < sizeof cases / sizeof cases[0]; i++) {
        file_put(a, "precious", 8);
        uint64_t o = open_path(&c, a);
        (void)hear(&c, ask(&c, "DELETE %u %u", (uint64_t)0, (uint64_t)8), "APPLY");
        atomic_store(&script->fault, cases[i].fault);
        (void)hear(&c, ask(&c, "SAVE"), "REFUSED");
        atomic_store(&script->fault, SAVE_WORKS);
        CHECK(file_is(a, cases[i].file, strlen(cases[i].file)));
        CHECK(num(status(&c, o), ST_DIRTY) == 1);
        (void)hear(&c, ask(&c, "UNDO"), "APPLY");
        text_is(&c, o, "precious");
        CHECK(num(status(&c, o), ST_DIRTY) == cases[i].dirty);
        if (cases[i].fault == DIR_SYNC_FAILS) {     /* the file is ours: the next save asks nothing */
            (void)hear(&c, ask(&c, "SAVE"), "SAVED");
            CHECK(num(status(&c, o), ST_DIRTY) == 0 && file_is(a, "precious", 8));
        }
        CHECK(num(hear(&c, ask(&c, "CLOSE_DISCARD"), "CLOSED"), 2) == o);
    }
    client_quit(&c);
}

/* A session that ends while a file is being read answers for it. */
static void quit_during_open(void)
{
    client c;
    client_paths(&c, "quit-open");
    const char *a = client_file(&c, "a.txt");
    file_put(a, "a", 1);
    client_start(&c);
    uint64_t waiting = atomic_load(&script->acquire_waiting);
    gate(&script->hold_canonical, 1);
    uint64_t opening = ask(&c, "OPEN %s", a);
    until(&script->acquire_waiting, waiting + 1);
    CHECK(!strcmp(list(&c), "0"));
    uint64_t quitting = ask(&c, "QUIT");
    refused(&c, opening, "APP", "CLOSING");
    gate(&script->hold_canonical, 0);
    (void)hear(&c, quitting, "CLOSED_SESSION");
    CHECK(client_wait(&c) == 0);
}

/* ---- a random conversation against the flat model ------------------------ */

typedef struct flat { char text[8192]; size_t n; } flat;

static void flat_replace(flat *m, size_t off, size_t del, const char *p, size_t n)
{
    memmove(m->text + off + n, m->text + off + del, m->n - off - del);
    memcpy(m->text + off, p, n);
    m->n += n - del;
}

static void random_edits(unsigned seed)
{
    client c;
    client_paths(&c, "random");
    client_start(&c);
    enum { STEPS = 400 };
    static flat history[STEPS + 1];
    size_t at = 0, top = 0;
    uint64_t o = open_new(&c);
    history[0].n = 0;
    srand(seed);
    for (int i = 0; i < STEPS; i++) {
        flat now = history[at];
        int what = rand() % 10;
        if (what < 3 && at > 0) {
            (void)hear(&c, ask(&c, "UNDO"), "APPLY");
            at--;
        } else if (what < 5 && at < top) {
            (void)hear(&c, ask(&c, "REDO"), "APPLY");
            at++;
        } else {
            size_t off = (size_t)rand() % (now.n + 1);
            size_t del = (size_t)rand() % (now.n - off + 1) % 40;
            char p[64];
            size_t n = (size_t)rand() % 20 + 1;
            for (size_t k = 0; k < n; k++) p[k] = (char)("ab\n \r\t"[rand() % 6]);
            if (now.n + n > sizeof now.text) n = 0, off = 0, del = now.n;
            (void)hear(&c, ask(&c, "REPLACE %u %u %b", (uint64_t)off, (uint64_t)del, p, n), "APPLY");
            flat_replace(&now, off, del, p, n);
            history[++at] = now;
            top = at;
        }
        if (i % 7 == 0) {
            const flat *m = &history[at];
            read_is(&c, o, m->text, m->n);
            uint64_t off = (uint64_t)rand() % (m->n + 1);
            const reply *r = hear(&c, ask(&c, "LINE_BEFORE %u %u", o, off), "RANK");
            CHECK(num(r, 2) == 1 && num(r, 3) == flat_lines(m->text, (size_t)off));
        }
    }
    read_is(&c, o, history[at].text, history[at].n);
    client_quit(&c);
}

int main(int argc, char **argv)
{
    static const struct { const char *name; void (*run)(void); } tests[] = {
        { "edits", edits }, { "membership", membership }, { "slow_open", slow_open },
        { "twin_opens", twin_opens }, { "caret", caret }, { "bad_requests", bad_requests },
        { "mapped", mapped }, { "full_fifo", full_fifo }, { "sleeping", sleeping }, { "leaving", leaving },
        { "quit_during_open", quit_during_open }, { "failed_saves", failed_saves },
    };
    app_script_map();
    for (size_t i = 0; i < sizeof tests / sizeof *tests; i++) {
        if (argc > 1 && strcmp(argv[1], tests[i].name) != 0) continue;
        (void)fprintf(stderr, "%s\n", tests[i].name);
        tests[i].run();
    }
    if (argc > 1) return 0;
    for (unsigned seed = 1; seed <= 4; seed++) random_edits(seed);
    return 0;
}
