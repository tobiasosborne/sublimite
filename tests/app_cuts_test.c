/* The program dies at every step it takes towards the disk, in turn, and the
 * next start in one of its own: the text and the file are whole and none is
 * older than what the stream was told (docs/decisions/v2-0fv.34.md, Recovery).
 * Bytes written (P): three lives for each of at most 100 steps in three
 * passes, a life of the mapped pass saves 100,000 bytes at most four times:
 * 3 x 100 x 0.4 MB, and the other two are small. Under 200 MB. */
#include "support/app_session_rig.h"

/* One life of a fixed script, which dies at a disk step of its choice. The
 * recovered text is the acknowledged one or the one of the command under
 * way; the disk holds a whole version. Both are given by what stands before
 * the text of the file. */
static const struct { const char *ask, *text, *disk; } play[] = {
    { "OPEN", "", "" }, { "TYPE", "1", "" }, { "TYPE", "12", "" }, { "UNDO", "", "" }, { "REDO", "12", "" },
    { "SAVE", "12", "12" }, { "TYPE", "123", "12" }, { "SAVE", "123", "123" }, { "UNDO", "12", "123" },
    { "SAVE", "12", "12" },
};
enum { PLAYS = sizeof play / sizeof *play, BODY = 100000 };
static char body[BODY + 1];

/* One whole text, front and body. */
static const char *whole(const char *front)
{
    static char out[BODY + 8];
    (void)snprintf(out, sizeof out, "%s%s", front, body);
    return out;
}
static bool disk_is(const char *path, const char *front)
{
    const char *t = whole(front);
    return file_is(path, t, strlen(t));
}

/* Owner's whole text is this one. */
static bool reads(client *c, uint64_t owner, const char *front)
{
    const char *t = whole(front);
    uint64_t n = strlen(t);
    reply r;
    uint64_t id = ask(c, "READ %u %u %u", owner, (uint64_t)0, n);
    CHECK(hear_within(c, &r, CLIENT_PATIENCE_MS) && r.id == id);
    bool same = !strcmp(r.kind, "BYTES") && !memcmp(r.field[3], t, n);
    reply_free(&r);
    if (!same) return false;
    id = ask(c, "READ %u %u %u", owner, n, (uint64_t)1);
    CHECK(hear_within(c, &r, CLIENT_PATIENCE_MS) && r.id == id);
    same = !strcmp(r.kind, "REFUSED");
    reply_free(&r);
    return same;
}

/* The number of commands that were answered. */
static size_t live_once(client *c, const char *path)
{
    size_t done = 0;
    char digit[2] = "0";
    for (; done < PLAYS; done++) {
        const char *what = play[done].ask;
        uint64_t id;
        if (!strcmp(what, "OPEN")) id = ask(c, "OPEN %s", path);
        else if (!strcmp(what, "TYPE")) {
            digit[0]++;
            id = ask(c, "TYPE %s", digit);
        } else id = ask(c, what);
        reply r = { 0 };
        do {
            reply_free(&r);
            if (!hear_within(c, &r, CLIENT_PATIENCE_MS)) return done;
            CHECK(r.id == id);
        } while (!strcmp(r.kind, "ADMITTED"));
        CHECK(!strcmp(r.kind, "OPENED") || !strcmp(r.kind, "APPLY") || !strcmp(r.kind, "SAVED"));
        reply_free(&r);
    }
    return done;
}

/* mapped: a text too long to be recorded by value, over its mapped file. */
static void cuts(unsigned part, bool torn, bool mapped)
{
    client c;
    signal(SIGPIPE, SIG_IGN);
    (void)strcpy(body, "alpha\n");
    if (mapped) for (int i = 0; i < BODY; i++) body[i] = i % 80 == 79 ? '\n' : (char)('a' + i % 26);
    atomic_store(&script->map_from, mapped ? 65536 : 0);
    for (unsigned at = 1 + part;; at += 4) {
        client_paths(&c, torn ? "torn" : "cut");
        const char *a = client_file(&c, "a.txt");
        file_put(a, body, strlen(body));
        atomic_store(&script->steps, 0);
        gate(&script->die_torn, torn);
        atomic_store(&script->die_at, at);
        client_start(&c);
        size_t done = live_once(&c, a);
        if (done == PLAYS) {
            atomic_store(&script->die_at, 0);
            client_quit(&c);
            (void)fprintf(stderr, "%u steps\n", at);
            CHECK(at > 40);     /* (P) ten commands of a record each, three saves of ten steps */
            return;
        }
        CHECK(client_wait(&c) == 1000 + SIGKILL);
        /* The next start dies as well, somewhere in its own first steps. */
        atomic_store(&script->steps, 0);
        atomic_store(&script->die_at, at % 5);
        client_start(&c);
        uint64_t id = ask(&c, "LIST");
        reply r;
        for (bool more = true; more && hear_within(&c, &r, CLIENT_PATIENCE_MS); reply_free(&r))
            more = r.id != id || strcmp(r.kind, "END");
        quiet();
        atomic_store(&script->die_at, 0);
        client_kill(&c);
        client_start(&c);
        entry e = entry_at(&c, 0);
        if (e.count == 0) {
            CHECK(done == 0);
            client_quit(&c);
            continue;
        }
        CHECK(e.count == 1 && !strcmp(e.path, a) && !strcmp(e.kind, "BOUND"));
        size_t was = done ? done - 1 : 0;       /* done names the command under way */
        const char *found = reads(&c, e.owner, play[was].text) ? play[was].text
                          : reads(&c, e.owner, play[done].text) ? play[done].text : NULL;
        if (!found) (void)fprintf(stderr, "cut at %u after %zu commands\n", at, done);
        CHECK(found);
        CHECK(disk_is(a, play[was].disk) || disk_is(a, play[done].disk));
        CHECK(dirty(&c, e.owner) || disk_is(a, found));
        saves(&c);
        CHECK(disk_is(a, found) && !dirty(&c, e.owner));
        client_quit(&c);
        CHECK(!there(&c));
    }
}
/* A text beside a file that another program wrote is typed on and saved. The
 * file keeps its bytes at every step, and the text is in the session or whole
 * under its own name. */
static void aside(unsigned part)
{
    static const char *const text[] = { "1alpha\n", "21alpha\n" };
    client c;
    signal(SIGPIPE, SIG_IGN);
    for (unsigned at = 1 + part;; at += 4) {
        client_paths(&c, "aside");
        const char *a = client_file(&c, "a.txt"), *own = client_file(&c, "a.txt.recovered");
        file_put(a, "alpha\n", 6);
        atomic_store(&script->die_at, 0);
        client_start(&c);
        uint64_t o = open_path(&c, a);
        type(&c, "1");
        quiet();
        client_kill(&c);
        file_put(a, "theirs\n", 7);
        atomic_store(&script->steps, 0);
        atomic_store(&script->die_at, at);
        client_start(&c);
        size_t done = 0;
        for (; done < 3; done++) {
            uint64_t id = done == 0 ? ask(&c, "SWITCH %u", o) : done == 1 ? ask(&c, "TYPE %s", "2") : ask(&c, "SAVE");
            reply r = { 0 };
            bool heard;
            do {
                reply_free(&r);
                heard = hear_within(&c, &r, CLIENT_PATIENCE_MS);
            } while (heard && !strcmp(r.kind, "ADMITTED"));
            if (!heard) break;
            CHECK(r.id == id && strcmp(r.kind, "REFUSED"));
            reply_free(&r);
        }
        if (done == 3) {
            atomic_store(&script->die_at, 0);
            client_quit(&c);
            (void)fprintf(stderr, "%u steps\n", at);
            CHECK(at > 10);     /* (P) the records of an open, of a key and of a save */
            return;
        }
        CHECK(client_wait(&c) == 1000 + SIGKILL);
        atomic_store(&script->steps, 0);
        atomic_store(&script->die_at, at % 5);
        client_start(&c);
        reply r;
        (void)ask(&c, "LIST");
        for (bool more = true; more && hear_within(&c, &r, CLIENT_PATIENCE_MS); reply_free(&r))
            more = strcmp(r.kind, "END");
        quiet();
        atomic_store(&script->die_at, 0);
        client_kill(&c);
        client_start(&c);
        CHECK(file_is(a, "theirs\n", 7));
        bool saved = access(own, F_OK) == 0;
        CHECK(!saved || file_is(own, text[1], 8));
        size_t n = entry_at(&c, 0).count, i = 0;
        entry e = { 0 };
        while (i < n && (e = entry_at(&c, i)).owner != o) i++;
        if (i == n) CHECK(saved);
        else {
            CHECK(!strcmp(e.path, saved ? own : a) && !strcmp(e.kind, saved ? "BOUND" : "RECOVERED"));
            CHECK(dirty(&c, o) == !saved);
            const reply *got = hear(&c, ask(&c, "READ %u %u %u", o, (uint64_t)0, (uint64_t)7), "BYTES");
            bool typed = got->field[3][0] == '2';
            CHECK(typed || done < 2);
            text_is(&c, o, text[typed]);
            (void)hear(&c, ask(&c, "SWITCH %u", o), "SELECTED");
            if (!saved) saves(&c);
            CHECK(file_is(own, text[typed], strlen(text[typed])));
        }
        client_quit(&c);
        CHECK(!there(&c) && file_is(a, "theirs\n", 7));
    }
}

static void cuts_0(void) { cuts(0, false, false); }
static void cuts_1(void) { cuts(1, false, false); }
static void cuts_2(void) { cuts(2, false, false); }
static void cuts_3(void) { cuts(3, false, false); }
static void torn_0(void) { cuts(0, true, false); }
static void torn_1(void) { cuts(1, true, false); }
static void torn_2(void) { cuts(2, true, false); }
static void torn_3(void) { cuts(3, true, false); }
static void maps_0(void) { cuts(0, false, true); }
static void maps_1(void) { cuts(1, true, true); }
static void maps_2(void) { cuts(2, false, true); }
static void maps_3(void) { cuts(3, true, true); }

static void aside_0(void) { aside(0); }
static void aside_1(void) { aside(1); }
static void aside_2(void) { aside(2); }
static void aside_3(void) { aside(3); }

int main(int argc, char **argv)
{
    static const struct { const char *name; void (*run)(void); } tests[] = {
        { "cuts_0", cuts_0 }, { "cuts_1", cuts_1 }, { "cuts_2", cuts_2 }, { "cuts_3", cuts_3 },
        { "torn_0", torn_0 }, { "torn_1", torn_1 }, { "torn_2", torn_2 }, { "torn_3", torn_3 },
        { "maps_0", maps_0 }, { "maps_1", maps_1 }, { "maps_2", maps_2 }, { "maps_3", maps_3 },
        { "aside_0", aside_0 }, { "aside_1", aside_1 }, { "aside_2", aside_2 }, { "aside_3", aside_3 },
    };
    app_script_map();
    for (size_t i = 0; i < sizeof tests / sizeof *tests; i++) {
        if (argc > 1 && strcmp(argv[1], tests[i].name) != 0) continue;
        (void)fprintf(stderr, "%s\n", tests[i].name);
        tests[i].run();
    }
    return 0;
}
