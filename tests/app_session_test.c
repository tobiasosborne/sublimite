/* What a restart brings back: the program is killed and started again on the
 * same journal (docs/decisions/v2-0fv.34.md, Recovery), and what a second
 * start does. The oracle is the text that the stream was told of, and the
 * disk. Bytes written (P): fewer than 60 lives of at most five texts of
 * 200,000 bytes, under 60 MB. */
#include "journal/journal.h"
#include "support/app_session_rig.h"

static void typing(void)
{
    client c;
    client_paths(&c, "typing");
    const char *a = client_file(&c, "a.txt");
    file_put(a, "alpha\n", 6);
    client_start(&c);
    (void)open_path(&c, a);
    type(&c, "1");
    type(&c, "2");
    client_restart(&c);
    uint64_t o = only(&c, a);
    text_is(&c, o, "12alpha\n");
    CHECK(dirty(&c, o) && file_is(a, "alpha\n", 6));
    type(&c, "3");
    (void)hear(&c, ask(&c, "UNDO"), "APPLY");
    client_restart(&c);
    o = only(&c, a);
    text_is(&c, o, "12alpha\n");
    saves(&c);      /* the file is the one it was opened from: no question */
    CHECK(file_is(a, "12alpha\n", 8));
    client_restart(&c);
    o = only(&c, a);
    text_is(&c, o, "12alpha\n");
    CHECK(!dirty(&c, o));
    client_quit(&c);
    CHECK(!there(&c));
    client_start(&c);
    CHECK(entry_at(&c, 0).count == 0);
    client_quit(&c);
}

/* A file of which the journal's declaration does not know every byte. */
enum { MID = 5000, BIG = 200000 };
static char mid[MID + 1], big[BIG + 1];
static void fill(void)
{
    for (int i = 0; i < MID; i++) mid[i] = i % 80 == 79 ? '\n' : (char)('a' + i % 26);
    for (int i = 0; i < BIG; i++) big[i] = i % 80 == 79 ? '\n' : (char)('a' + i % 26);
}

/* Erratum 9: the first edit makes the text independent of its file. */
static void mode_changed(void)
{
    client c;
    client_paths(&c, "mode-changed");
    const char *a = client_file(&c, "a.txt");
    fill();
    file_put(a, mid, MID);
    client_start(&c);
    (void)open_path(&c, a);
    (void)hear(&c, ask(&c, "DELETE %u %u", (uint64_t)0, (uint64_t)1000), "APPLY");
    type(&c, "!");
    quiet();
    client_kill(&c);
    CHECK(chmod(a, 0644) == 0);
    char want[MID];
    want[0] = '!';
    memcpy(want + 1, mid + 1000, MID - 1000);
    for (int start = 0; start < 2; start++) {
        client_start(&c);
        uint64_t o = only(&c, a);
        read_is(&c, o, want, MID - 999);
        CHECK(dirty(&c, o));
        quiet();
        client_kill(&c);
    }
    CHECK(unlink(a) == 0);
    client_start(&c);
    uint64_t o = only(&c, a);
    read_is(&c, o, want, MID - 999);
    refused(&c, ask(&c, "SAVE"), "FILE", "ERR_CHANGED");    /* it is not there any more */
    saves(&c);
    CHECK(file_is(a, want, MID - 999));
    client_quit(&c);
    CHECK(!there(&c));
}

/* Several texts, their order and the one that was active. */
static void several(void)
{
    client c;
    client_paths(&c, "several");
    const char *a = client_file(&c, "a.txt"), *b = client_file(&c, "b.txt"), *d = client_file(&c, "d.txt");
    file_put(a, "a\n", 2);
    file_put(b, "b\n", 2);
    file_put(d, "d\n", 2);
    client_start(&c);
    uint64_t oa = open_path(&c, a);
    type(&c, "1");
    (void)open_path(&c, b);
    uint64_t on = open_new(&c);
    type(&c, "no name");
    uint64_t od = open_path(&c, d);
    type(&c, "4");
    (void)open_new(&c);         /* empty: nothing to bring back */
    (void)hear(&c, ask(&c, "SWITCH %u", oa), "SELECTED");
    client_kill(&c);
    file_put(b, "b, newer\n", 9);
    client_start(&c);
    static const char *const text[] = { "1a\n", "b, newer\n", "no name", "4d\n" };
    uint64_t owner[4];
    for (size_t i = 0; i < 4; i++) {
        entry e = entry_at(&c, i);
        CHECK(e.count == 4 && e.active == oa);
        owner[i] = e.owner;
        text_is(&c, e.owner, text[i]);
        CHECK(dirty(&c, e.owner) == (i != 1));
        CHECK(!strcmp(e.path, i == 0 ? a : i == 1 ? b : i == 2 ? "" : d));
    }
    CHECK(owner[0] == oa && owner[2] == on && owner[3] == od);
    /* An ordinary end keeps what is in no file, and that alone. */
    (void)hear(&c, ask(&c, "SWITCH %u", od), "SELECTED");
    saves(&c);
    client_quit(&c);
    CHECK(there(&c) && file_is(d, "4d\n", 3) && file_is(a, "a\n", 2));
    client_start(&c);
    CHECK(entry_at(&c, 0).count == 2 && entry_at(&c, 0).owner == oa && entry_at(&c, 1).owner == on);
    text_is(&c, oa, "1a\n");
    text_is(&c, on, "no name");
    /* Given up, they are gone. */
    for (int i = 0; i < 2; i++) (void)hear(&c, ask(&c, "CLOSE_DISCARD"), "CLOSED");
    client_quit(&c);
    CHECK(!there(&c));
}

#define RI "\xf0\x9f\x87\xa6"
/* The caret of the last run is put where a caret can be (A34). */
static void caret(void)
{
    client c;
    client_paths(&c, "caret");
    const char *a = client_file(&c, "a.txt"), *b = client_file(&c, "b.txt");
    file_put(a, "x" RI RI RI RI RI, 21);
    file_put(b, "b", 1);
    client_start(&c);
    (void)open_path(&c, a);
    (void)hear(&c, ask(&c, "SELECT %u %u", (uint64_t)9, (uint64_t)9), "APPLY");
    (void)open_path(&c, b);     /* leaving a text records its caret */
    quiet();
    client_kill(&c);
    file_put(a, RI RI RI RI RI, 20);
    client_start(&c);
    uint64_t o = entry_at(&c, 0).owner;
    (void)hear(&c, ask(&c, "SWITCH %u", o), "SELECTED");
    type(&c, "|");
    text_is(&c, o, RI RI RI RI "|" RI);
    client_kill(&c);
    client_start(&c);
    o = entry_at(&c, 0).owner;
    text_is(&c, o, RI RI RI RI "|" RI);
    (void)hear(&c, ask(&c, "CLOSE_DISCARD"), "CLOSED");
    client_quit(&c);
}

/* A text that cannot be rebuilt stays in the journal, whatever is done with
 * its file, until it is given up. */
static void draft(void)
{
    client c;
    client_paths(&c, "draft");
    const char *a = client_file(&c, "a.txt"), *kept = client_file(&c, "kept.txt");
    fill();
    file_put(a, big, BIG);
    client_start(&c);
    uint64_t o = open_path(&c, a);
    type(&c, "saved ");
    saves(&c);          /* from here on the journal knows a checksum of all of it */
    type(&c, "typed");
    quiet();
    client_kill(&c);
    /* Missing; somebody else's; and back. */
    CHECK(rename(a, kept) == 0);
    client_start(&c);
    entry e = entry_at(&c, 0);
    CHECK(e.count == 1 && e.owner == o && !e.active && !strcmp(e.kind, "UNRESOLVED") && !strcmp(e.path, a));
    CHECK(!strcmp(status(&c, o)->field[ST_ERROR], "FILE_GONE"));
    refused(&c, ask(&c, "READ %u %u %u", o, (uint64_t)0, (uint64_t)1), "APP", "FILE_GONE");
    client_kill(&c);
    file_put(a, "theirs\n", 7);
    client_start(&c);
    CHECK(!strcmp(status(&c, o)->field[ST_ERROR], "FILE_CHANGED"));
    /* Opening, editing and saving that file touches the draft in nothing. */
    uint64_t other = open_path(&c, a);
    CHECK(other != o);
    type(&c, "x");
    saves(&c);
    CHECK(file_is(a, "xtheirs\n", 8));
    CHECK(entry_at(&c, 0).count == 2 && entry_at(&c, 0).owner == o);
    client_quit(&c);
    CHECK(there(&c));
    client_start(&c);
    CHECK(entry_at(&c, 0).count == 1 && entry_at(&c, 0).owner == o);
    client_quit(&c);
    CHECK(there(&c) && rename(kept, a) == 0);
    client_start(&c);
    e = entry_at(&c, 0);
    CHECK(e.count == 1 && !strcmp(e.kind, "BOUND") && e.active == o);
    const reply *r = hear(&c, ask(&c, "READ %u %u %u", o, (uint64_t)0, (uint64_t)14), "BYTES");
    CHECK(!memcmp(r->field[3], "saved typedabc", 14));
    client_kill(&c);
    /* Given up. */
    CHECK(unlink(a) == 0);
    client_start(&c);
    (void)hear(&c, ask(&c, "SWITCH %u", o), "SELECTED");
    refused(&c, ask(&c, "TYPE %s", "x"), "APP", "FILE_GONE");
    (void)hear(&c, ask(&c, "CLOSE_DISCARD"), "CLOSED");
    CHECK(entry_at(&c, 0).count == 0);
    client_quit(&c);
    CHECK(!there(&c));
}

/* A recovered text goes on reading the file that it was found over, also
 * after its save: another name of that file is not taken away from it. */
static void still_read(void)
{
    client c;
    client_paths(&c, "still-read");
    const char *a = client_file(&c, "a.txt"), *l = client_file(&c, "l.txt");
    fill();
    file_put(a, big, BIG);
    CHECK(link(a, l) == 0);
    atomic_store(&script->map_from, 65536);
    client_start(&c);
    uint64_t first = open_path(&c, a);
    type(&c, "x");
    quiet();
    client_kill(&c);
    client_start(&c);
    CHECK(entry_at(&c, 0).owner == first && dirty(&c, first));
    saves(&c);
    uint64_t second = open_path(&c, l);
    CHECK(second != first);
    type(&c, "y");
    const reply *r = hear(&c, ask(&c, "SAVE"), "REFUSED");
    CHECK(!strcmp(r->field[2], "APP") && !strcmp(r->field[3], "OTHER_DEPENDENT") && num(r, 5) == first);
    CHECK(file_is(l, big, BIG) && dirty(&c, second));
    /* The way out: save that text, and close it. */
    (void)hear(&c, ask(&c, "SWITCH %u", first), "SELECTED");
    type(&c, "z");
    saves(&c);
    (void)hear(&c, ask(&c, "CLOSE_DISCARD"), "CLOSED");
    (void)hear(&c, ask(&c, "SWITCH %u", second), "SELECTED");
    saves(&c);
    client_quit(&c);
    CHECK(!there(&c));
    atomic_store(&script->map_from, 0);
}

/* A file that does not exist, asked for while another one is still opening:
 * the words on both reach the same turn. */
static void missing_behind(void)
{
    client c;
    client_paths(&c, "missing-behind");
    const char *a = client_file(&c, "a.txt"), *none = client_file(&c, "none.txt");
    file_put(a, "alpha\n", 6);
    client_start(&c);
    uint64_t waiting = atomic_load(&script->acquire_waiting), turn = atomic_load(&script->turn_waiting);
    gate(&script->hold_canonical, 1);
    uint64_t first = ask(&c, "OPEN %s", a), second = ask(&c, "OPEN %s", none);
    until(&script->acquire_waiting, waiting + 1);
    quiet();
    gate(&script->hold_turn, 1);
    gate(&script->hold_canonical, 0);       /* the worker's word wakes the turn that waits */
    until(&script->turn_waiting, turn + 1);
    (void)usleep(200000);                   /* the worker ends the other one too */
    gate(&script->hold_turn, 0);
    refused(&c, second, "FILE", "ERR_IO");
    (void)hear(&c, first, "OPENED");
    client_quit(&c);
}

/* The destination is a new file: the old one is gone, or was never this
 * text's. An undo after that save brings back bytes that only the text had. */
static void undo_after_new(void)
{
    for (int beside = 0; beside < 2; beside++) {
        client c;
        client_paths(&c, "undo-after-new");
        const char *a = client_file(&c, "a.txt"), *to = beside ? client_file(&c, "a.txt.recovered") : a;
        size_t n = beside ? MID : BIG, cut = n / 2, at = n / 10;
        const char *flat = beside ? mid : big;
        fill();
        file_put(a, flat, n);
        atomic_store(&script->map_from, 65536);
        client_start(&c);
        uint64_t o = open_path(&c, a);
        type(&c, "x");
        if (beside) {
            quiet();
            client_kill(&c);
            file_put(a, "theirs\n", 7);
            client_start(&c);
            (void)hear(&c, ask(&c, "SWITCH %u", o), "SELECTED");
        } else {
            saves(&c);          /* still reads the file that was there before */
        }
        (void)hear(&c, ask(&c, "DELETE %u %u", (uint64_t)at, (uint64_t)cut), "APPLY");
        if (!beside) {
            CHECK(unlink(a) == 0);
            refused(&c, ask(&c, "SAVE"), "FILE", "ERR_CHANGED");
        }
        saves(&c);
        struct stat st;
        CHECK(stat(to, &st) == 0 && (size_t)st.st_size == n + 1 - cut);
        (void)hear(&c, ask(&c, "UNDO"), "APPLY");
        quiet();
        client_kill(&c);
        if (beside) file_put(a, "others\n", 7);
        client_start(&c);
        CHECK(!strcmp(status(&c, o)->field[ST_ERROR], "") && dirty(&c, o));
        const reply *r = hear(&c, ask(&c, "READ %u %u %u", o, (uint64_t)at, (uint64_t)200), "BYTES");
        CHECK(!memcmp(r->field[3], flat + at - 1, 200));
        client_kill(&c);
        atomic_store(&script->map_from, 0);
    }
}

/* A draft whose file is sound still needs it. That is said, and the user may
 * save over it; the draft stays. */
static void draft_needs_file(void)
{
    client c;
    client_paths(&c, "draft-needs");
    const char *a = client_file(&c, "a.txt");
    static char want[BIG + 2];
    fill();
    file_put(a, big, BIG);
    client_start(&c);
    uint64_t o = open_path(&c, a);
    type(&c, "s");
    saves(&c);                  /* from here on a start reads all of it */
    type(&c, "typed");
    quiet();
    client_kill(&c);
    atomic_store(&script->unreadable, BIG);
    client_start(&c);
    CHECK(!strcmp(status(&c, o)->field[ST_ERROR], "UNRESOLVED"));
    atomic_store(&script->unreadable, 0);
    uint64_t other = open_path(&c, a);
    CHECK(other != o);
    type(&c, "x");
    const reply *r = hear(&c, ask(&c, "SAVE"), "REFUSED");
    CHECK(!strcmp(r->field[2], "APP") && !strcmp(r->field[3], "OTHER_DEPENDENT") && num(r, 5) == o);
    memcpy(want, "xs", 2);
    memcpy(want + 2, big, BIG);
    CHECK(file_is(a, want + 1, BIG + 1) && dirty(&c, other));
    saves(&c);                  /* asked once, and answered */
    CHECK(file_is(a, want, BIG + 2));
    quiet();
    client_kill(&c);
    client_start(&c);
    size_t drafts = 0;
    for (size_t i = 0; i < entry_at(&c, 0).count; i++) drafts += entry_at(&c, i).owner == o;
    CHECK(drafts == 1 && file_is(a, want, BIG + 2));
    CHECK(!strcmp(status(&c, o)->field[ST_ERROR], "FILE_CHANGED"));
    client_quit(&c);
    CHECK(there(&c));
}

/* The same for a text whose save was under way, and what is said of a file
 * that was opened and only changed its mode. */
static void draft_in_save(void)
{
    client c;
    client_paths(&c, "draft-in-save");
    const char *a = client_file(&c, "a.txt"), *kept = client_file(&c, "kept.txt");
    fill();
    file_put(a, big, BIG);
    client_start(&c);
    uint64_t o = open_path(&c, a);
    type(&c, "typed");
    uint64_t waiting = atomic_load(&script->rename_waiting);
    gate(&script->hold_rename, 1);
    (void)hear(&c, ask(&c, "SAVE"), "ADMITTED");
    until(&script->rename_waiting, waiting + 1);
    client_kill(&c);
    gate(&script->hold_rename, 0);
    CHECK(rename(a, kept) == 0);
    for (int start = 0; start < 2; start++) {
        client_start(&c);
        entry e = entry_at(&c, 0);
        CHECK(e.count == 1 && e.owner == o && !strcmp(e.kind, "UNRESOLVED"));
        client_quit(&c);
        CHECK(there(&c));
    }
    CHECK(rename(kept, a) == 0);
    client_start(&c);
    CHECK(!strcmp(status(&c, o)->field[ST_ERROR], "FILE_TOUCHED"));
    (void)hear(&c, ask(&c, "SWITCH %u", o), "SELECTED");
    (void)hear(&c, ask(&c, "CLOSE_DISCARD"), "CLOSED");
    client_quit(&c);
    CHECK(!there(&c) && file_is(a, big, BIG));
}

/* An image that is damaged is set aside, and its name is told. */
static void damaged(void)
{
    client c;
    client_paths(&c, "damaged");
    const char *a = client_file(&c, "a.txt");
    file_put(a, "alpha\n", 6);
    client_start(&c);
    (void)open_path(&c, a);
    type(&c, "1");
    quiet();
    for (int i = 0; i < 20; i++) type(&c, "2");
    client_kill(&c);
    struct stat st;
    int fd = open(c.journal, O_RDWR | O_CLOEXEC);
    CHECK(fd >= 0 && fstat(fd, &st) == 0);
    CHECK(pwrite(fd, "\xff\xff\xff\xff", 4, st.st_size - 300) == 4);
    close(fd);
    client_start(&c);
    reply r;
    CHECK(hear_within(&c, &r, CLIENT_PATIENCE_MS));
    CHECK(r.id == 0 && !strcmp(r.kind, "EVIDENCE") && !strcmp(r.field[2], "DAMAGED"));
    char name[512];
    (void)snprintf(name, sizeof name, "%s", r.field[3]);
    reply_free(&r);
    uint64_t o = only(&c, a);
    const reply *b = hear(&c, ask(&c, "READ %u %u %u", o, (uint64_t)0, (uint64_t)2), "BYTES");
    CHECK(!memcmp(b->field[3], "12", 2));   /* what stood before the damage */
    quiet();
    CHECK(stat(name, &st) == 0 && st.st_size > 0);
    client_quit(&c);
    client_start(&c);
    (void)only(&c, a);                      /* told once */
    (void)hear(&c, ask(&c, "CLOSE_DISCARD"), "CLOSED");
    client_quit(&c);
    CHECK(stat(name, &st) == 0);
}

/* A full image refuses text and says so; nothing that was accepted is lost,
 * and a save still reaches the disk. */
static void full(void)
{
    client c;
    client_paths(&c, "full");
    const char *a = client_file(&c, "a.txt");
    file_put(a, "", 0);
    atomic_store(&script->image_limit, 16384);
    client_start(&c);
    uint64_t o = open_path(&c, a);
    char text[600] = "", more[101];
    size_t n = 0;
    memset(more, 'm', 100);
    more[100] = 0;
    char *want = calloc(1, 65536);
    CHECK(want);
    for (;;) {
        (void)snprintf(text, sizeof text, "%zu-%s", n, more);
        reply r;
        uint64_t id = ask(&c, "TYPE %s", text);
        CHECK(hear_within(&c, &r, CLIENT_PATIENCE_MS) && r.id == id);
        bool ok = !strcmp(r.kind, "APPLY");
        if (!ok) CHECK(!strcmp(r.kind, "REFUSED") && !strcmp(r.field[3], "LIMIT"));
        reply_free(&r);
        if (!ok) break;
        strcat(want, text);
        CHECK(++n < 400);
    }
    CHECK(n > 10);
    text_is(&c, o, want);
    uint64_t id = ask(&c, "SAVE");
    (void)hear(&c, id, "SAVED");
    CHECK(file_is(a, want, strlen(want)));
    client_kill(&c);
    atomic_store(&script->image_limit, 0);
    client_start(&c);
    entry e = entry_at(&c, 0);
    CHECK(e.count == 1 && !strcmp(e.path, a));
    if (!strcmp(e.kind, "BOUND")) text_is(&c, e.owner, want);
    client_kill(&c);
    free(want);
}

/* A journal that cannot be recovered now stays as it is, and the program
 * says what is wrong. */
static void refused_start(void)
{
    client c;
    client_paths(&c, "refused-start");
    const char *a = client_file(&c, "a.txt"), *copy = client_file(&c, "copy");
    file_put(a, "alpha\n", 6);
    client_start(&c);
    (void)open_path(&c, a);
    type(&c, "1");
    client_kill(&c);
    char *image = malloc(1 << 20);
    int fd = open(c.journal, O_RDONLY | O_CLOEXEC);
    CHECK(image && fd >= 0);
    ssize_t n = read(fd, image, 1 << 20);
    CHECK(n > 0 && n < 1 << 20);
    close(fd);
    file_put(copy, image, (size_t)n);
    atomic_store(&script->image_limit, 200);
    client_start(&c);
    CHECK(client_wait(&c) == 1);
    atomic_store(&script->image_limit, 0);
    CHECK(file_is(c.journal, image, (size_t)n));
    client_start(&c);
    text_is(&c, only(&c, a), "1alpha\n");
    client_kill(&c);
    free(image);
}

/* ---- a second start ---- */

/* The shipped program's own main in a process of its own; its exit code. */
static int second(const char *dir, const char *arg)
{
    (void)fflush(NULL);
    pid_t child = fork();
    CHECK(child >= 0);
    if (child == 0) {
        char name[] = "sublimite-v2", path[600];
        (void)snprintf(path, sizeof path, "%s", arg ? arg : "");
        char *argv[] = { name, arg ? path : NULL, NULL };
        if (chdir(dir) != 0) _exit(98);
        exit(app_main(arg ? 2 : 1, argv));
    }
    int status;
    CHECK(waitpid(child, &status, 0) == child);
    return WIFEXITED(status) ? WEXITSTATUS(status) : 1000 + WTERMSIG(status);
}

static void second_start(void)
{
    client c;
    client_paths(&c, "second");
    const char *a = client_file(&c, "a.txt"), *b = client_file(&c, "b.txt"), *n = client_file(&c, "new.txt");
    file_put(a, "a\n", 2);
    file_put(b, "b\n", 2);
    const char *run = client_file(&c, "run");
    CHECK(mkdir(run, 0700) == 0 && setenv("XDG_RUNTIME_DIR", run, 1) == 0);
    CHECK(setenv("XDG_DATA_HOME", c.dir, 1) == 0 && unsetenv("DISPLAY") == 0 && unsetenv("WAYLAND_DISPLAY") == 0);
    (void)snprintf(c.journal, sizeof c.journal, "%s/sublimite-v2/session.journal", c.dir);
    client_start(&c);
    uint64_t o = open_path(&c, a);
    type(&c, "1");
    /* Its file, by a relative name, is opened here and is the one shown. */
    CHECK(second(c.dir, "b.txt") == 0);
    quiet();
    entry e = entry_at(&c, 1);
    CHECK(e.count == 2 && !strcmp(e.path, b) && e.active == e.owner);
    text_is(&c, e.owner, "b\n");
    CHECK(second(c.dir, a) == 0);
    quiet();
    e = entry_at(&c, 0);
    CHECK(e.count == 2 && e.active == o);
    CHECK(second(c.dir, NULL) == 0);
    /* One that does not exist yet is created by the first save. */
    CHECK(second(c.dir, "new.txt") == 0);
    quiet();
    e = entry_at(&c, 2);
    CHECK(e.count == 3 && !strcmp(e.path, n) && e.active == e.owner && access(n, F_OK) != 0);
    type(&c, "n");
    saves(&c);
    CHECK(file_is(n, "n", 1));
    /* What cannot be opened leaves the text that was shown. */
    CHECK(second(c.dir, "sublimite-v2") == 0);
    quiet();
    CHECK(entry_at(&c, 0).count == 3 && entry_at(&c, 0).active == e.owner);
    /* A headless second start says so and ends. */
    client d = { .fd = -1 };
    memcpy(d.journal, c.journal, sizeof d.journal);
    client_start(&d);
    CHECK(client_wait(&d) == 1);
    /* The first one is there and does not answer. */
    struct stat before, after;
    CHECK(stat(c.journal, &before) == 0 && kill(c.child, SIGSTOP) == 0);
    CHECK(second(c.dir, b) == 1);
    CHECK(stat(c.journal, &after) == 0 && before.st_size == after.st_size && before.st_ino == after.st_ino &&
          before.st_mtim.tv_nsec == after.st_mtim.tv_nsec);
    CHECK(kill(c.child, SIGCONT) == 0);
    text_is(&c, o, "1a\n");
    /* Killed, it leaves the lock to the next. */
    client_restart(&c);
    text_is(&c, o, "1a\n");
    client_kill(&c);
}

/* ---- a file that another program has written since ----------------------- */

/* Unsaved "1alpha\n" over a.txt, killed; the owner. */
static uint64_t left_unsaved(client *c, const char *a)
{
    file_put(a, "alpha\n", 6);
    client_start(c);
    uint64_t o = open_path(c, a);
    type(c, "1");
    quiet();                /* the journal has the text by value */
    client_kill(c);
    return o;
}

/* The file first and shown, then the text, which is nobody's in a file. */
static void both(client *c, const char *a, const char *in_file, uint64_t o, const char *text)
{
    entry f = entry_at(c, 0), t = entry_at(c, 1);
    CHECK(f.count == 2 && !strcmp(f.kind, "BOUND") && !strcmp(f.path, a) && f.active == f.owner);
    CHECK(t.owner == o && !strcmp(t.kind, "RECOVERED") && !strcmp(t.path, a));
    text_is(c, f.owner, in_file);
    text_is(c, o, text);
    CHECK(!dirty(c, f.owner) && dirty(c, o));
    CHECK(file_is(a, in_file, strlen(in_file)));
}

static void equal_bytes(void)
{
    client c;
    client_paths(&c, "equal-bytes");
    const char *a = client_file(&c, "a.txt"), *b = client_file(&c, "b.txt");
    (void)left_unsaved(&c, a);
    file_put(b, "1alpha\n", 7);
    CHECK(rename(b, a) == 0);
    client_start(&c);
    uint64_t o = only(&c, a);
    text_is(&c, o, "1alpha\n");
    CHECK(!dirty(&c, o));
    type(&c, "2");
    saves(&c);              /* without a question */
    CHECK(file_is(a, "21alpha\n", 8));
    client_quit(&c);
    CHECK(!there(&c));
}

static void newer_file(void)
{
    client c;
    client_paths(&c, "newer-file");
    const char *a = client_file(&c, "a.txt"), *r1 = client_file(&c, "a.txt.recovered"),
               *r2 = client_file(&c, "a.txt.recovered-2");
    uint64_t o = left_unsaved(&c, a);
    file_put(a, "theirs\n", 7);
    file_put(r1, "taken\n", 6);
    client_start(&c);
    both(&c, a, "theirs\n", o, "1alpha\n");
    /* Any number of starts, after a kill and after an ordinary end. */
    client_restart(&c);
    both(&c, a, "theirs\n", o, "1alpha\n");
    client_quit(&c);
    CHECK(there(&c));
    client_start(&c);
    both(&c, a, "theirs\n", o, "1alpha\n");
    (void)hear(&c, ask(&c, "SWITCH %u", o), "SELECTED");
    type(&c, "2");          /* it is a text like any other */
    client_restart(&c);
    text_is(&c, o, "21alpha\n");
    (void)hear(&c, ask(&c, "SWITCH %u", o), "SELECTED");
    saves(&c);
    CHECK(file_is(a, "theirs\n", 7) && file_is(r1, "taken\n", 6) && file_is(r2, "21alpha\n", 8));
    entry e = entry_at(&c, 1);
    CHECK(e.count == 2 && e.owner == o && !strcmp(e.kind, "BOUND") && !strcmp(e.path, r2) && !dirty(&c, o));
    type(&c, "3");
    saves(&c);              /* from now on in its own file */
    CHECK(file_is(r2, "321alpha\n", 9));
    client_quit(&c);
    CHECK(!there(&c));
}

/* Another program takes the name between the look and the rename. */
static void name_taken(void)
{
    client c;
    client_paths(&c, "name-taken");
    const char *a = client_file(&c, "a.txt"), *r1 = client_file(&c, "a.txt.recovered"),
               *r2 = client_file(&c, "a.txt.recovered-2");
    uint64_t o = left_unsaved(&c, a);
    file_put(a, "theirs\n", 7);
    client_start(&c);
    (void)hear(&c, ask(&c, "SWITCH %u", o), "SELECTED");
    uint64_t waiting = atomic_load(&script->rename_waiting);
    gate(&script->hold_rename, 1);
    uint64_t id = ask(&c, "SAVE");
    (void)hear(&c, id, "ADMITTED");
    until(&script->rename_waiting, waiting + 1);
    file_put(r1, "just now\n", 9);
    gate(&script->hold_rename, 0);
    (void)hear(&c, id, "ADMITTED");     /* under another name */
    (void)hear(&c, id, "SAVED");
    CHECK(file_is(r1, "just now\n", 9) && file_is(r2, "1alpha\n", 7) && file_is(a, "theirs\n", 7));
    client_quit(&c);
    CHECK(!there(&c));
}

/* No place for it: the reason, and the text stays, also over a restart. */
static void no_room_beside(void)
{
    client c;
    client_paths(&c, "no-room-beside");
    char dir[600], a[620], r1[640];
    (void)snprintf(dir, sizeof dir, "%s/sub", c.dir);
    (void)snprintf(a, sizeof a, "%s/a.txt", dir);
    (void)snprintf(r1, sizeof r1, "%s.recovered", a);
    CHECK(mkdir(dir, 0700) == 0);
    uint64_t o = left_unsaved(&c, a);
    file_put(a, "theirs\n", 7);
    CHECK(chmod(dir, 0500) == 0);
    for (int start = 0; start < 2; start++) {
        client_start(&c);
        (void)hear(&c, ask(&c, "SWITCH %u", o), "SELECTED");
        uint64_t id = ask(&c, "SAVE");
        (void)hear(&c, id, "ADMITTED");
        CHECK(!strcmp(hear(&c, id, "SAVE_FAILED")->field[6], "E_ACCESS"));
        text_is(&c, o, "1alpha\n");
        CHECK(dirty(&c, o));
        client_kill(&c);
    }
    CHECK(chmod(dir, 0700) == 0);
    client_start(&c);
    both(&c, a, "theirs\n", o, "1alpha\n");
    (void)hear(&c, ask(&c, "SWITCH %u", o), "SELECTED");
    saves(&c);
    CHECK(file_is(r1, "1alpha\n", 7) && file_is(a, "theirs\n", 7));
    client_quit(&c);
    CHECK(!there(&c));
}

static void beside_given_up(void)
{
    client c;
    client_paths(&c, "beside-given-up");
    const char *a = client_file(&c, "a.txt");
    uint64_t o = left_unsaved(&c, a);
    file_put(a, "theirs\n", 7);
    client_start(&c);
    (void)hear(&c, ask(&c, "SWITCH %u", o), "SELECTED");
    (void)hear(&c, ask(&c, "CLOSE_DISCARD"), "CLOSED");
    client_restart(&c);
    text_is(&c, only(&c, a), "theirs\n");
    client_quit(&c);
    CHECK(!there(&c) && file_is(a, "theirs\n", 7));
}

/* The file is gone: unsaved text under its name, as if it had never been. */
static void file_gone(void)
{
    client c;
    client_paths(&c, "file-gone");
    const char *a = client_file(&c, "a.txt");
    uint64_t o = left_unsaved(&c, a);
    CHECK(unlink(a) == 0);
    client_start(&c);
    CHECK(only(&c, a) == o && dirty(&c, o) && !strcmp(entry_at(&c, 0).kind, "BOUND"));
    text_is(&c, o, "1alpha\n");
    client_quit(&c);
    CHECK(there(&c));
}

/* The kill came in a save, before or behind its rename, and then another
 * program wrote the file. */
static void newer_after_save(void)
{
    for (int behind = 0; behind < 2; behind++) {
        client c;
        client_paths(&c, "newer-after-save");
        const char *a = client_file(&c, "a.txt"), *own = client_file(&c, "a.txt.recovered");
        file_put(a, "alpha\n", 6);
        client_start(&c);
        uint64_t o = open_path(&c, a);
        type(&c, "1");
        quiet();
        uint64_t waiting = atomic_load(&script->rename_waiting);
        gate(&script->hold_rename, 1);
        (void)hear(&c, ask(&c, "SAVE"), "ADMITTED");
        until(&script->rename_waiting, waiting + 1);
        if (behind) {
            uint64_t syncing = atomic_load(&script->sync_waiting);
            gate(&script->hold_sync, 1);
            gate(&script->hold_rename, 0);
            until(&script->sync_waiting, syncing + 1);
            CHECK(file_is(a, "1alpha\n", 7));
        }
        client_kill(&c);
        gate(&script->hold_rename, 0);
        gate(&script->hold_sync, 0);
        file_put(a, "theirs\n", 7);
        for (int start = 0; start < 2; start++) {
            client_start(&c);
            if (behind && entry_at(&c, 0).count == 1) {
                /* FINISHED was in the image: the text had been saved. */
                text_is(&c, only(&c, a), "theirs\n");
            } else {
                both(&c, a, "theirs\n", o, "1alpha\n");
            }
            client_kill(&c);
        }
        client_start(&c);
        if (entry_at(&c, 0).count == 2) {
            (void)hear(&c, ask(&c, "SWITCH %u", o), "SELECTED");
            saves(&c);
            CHECK(file_is(own, "1alpha\n", 7));
        }
        CHECK(file_is(a, "theirs\n", 7));
        (void)fprintf(stderr, "behind %d: %zu entries\n", behind, entry_at(&c, 0).count);
        client_quit(&c);
        CHECK(!there(&c));
    }
}

/* ---- the journal's disk is full for a while ---- */

/* A start with text to bring back and no room for a record of its own: the
 * text is there, takes no change, and leaving does not cost it. */
static void full_start(void)
{
    client c;
    client_paths(&c, "full-start");
    const char *a = client_file(&c, "a.txt");
    file_put(a, "alpha\n", 6);
    client_start(&c);
    uint64_t o = open_path(&c, a);
    type(&c, "1");
    quiet();
    client_kill(&c);
    gate(&script->torn_appends, 1000000);
    client_start(&c);
    CHECK(dirty(&c, o));        /* LIST names what is written, and nothing is */
    text_is(&c, o, "1alpha\n");
    (void)hear(&c, ask(&c, "TYPE %s", "2"), "REFUSED");
    text_is(&c, o, "1alpha\n");
    (void)hear(&c, ask(&c, "QUIT"), "SUSPENDED");
    client_kill(&c);
    CHECK(there(&c));
    gate(&script->torn_appends, 0);
    client_start(&c);
    CHECK(only(&c, a) == o && dirty(&c, o));
    text_is(&c, o, "1alpha\n");
    saves(&c);
    CHECK(file_is(a, "1alpha\n", 7));
    client_quit(&c);
    CHECK(!there(&c));
}

/* The disk fills under a save, which goes to the file without the journal,
 * and has room again. The controller then protects the text it knew, and the
 * application covers the one it has: neither may revoke the other for good.
 * The order is forced: the controller is stopped in the barrier of its record
 * until the cover could ask, and the journal, which reads a text for each
 * request, reads none before the controller has asked as well, and then one
 * at a time, each when every answer to the last one is in. */
static void full_for_one_save(void)
{
    enum { TURNS = 40 };
    for (int typed = 0; typed < 2; typed++) {
        client c;
        client_paths(&c, typed ? "full-once-typed" : "full-once-clean");
        const char *a = client_file(&c, "a.txt"), *want = typed ? "1alpha\n" : "alpha\n";
        file_put(a, "alpha\n", 6);
        client_start(&c);
        uint64_t o = open_path(&c, a);
        saves(&c);
        if (typed) type(&c, "1");
        quiet();
        gate(&script->torn_appends, 1000000);
        uint64_t id = ask(&c, "SAVE");
        reply r;
        bool ended;
        do {
            CHECK(hear_within(&c, &r, CLIENT_PATIENCE_MS) && r.id == id);
            ended = strcmp(r.kind, "ADMITTED") != 0;
            CHECK(!ended || !strcmp(r.kind, "SAVED"));
            reply_free(&r);
        } while (!ended);
        CHECK(file_is(a, want, strlen(want)) && !dirty(&c, o));
        atomic_store(&script->reads, 0);
        atomic_store(&script->reads_free, 0);
        gate(&script->hold_reads, 1);
        uint64_t barriers = atomic_load(&script->sync_waiting), let = 0;
        gate(&script->hold_sync, 1);
        gate(&script->torn_appends, 0);
        CHECK(!dirty(&c, o));   /* its turn finds the room */
        until(&script->sync_waiting, barriers + 1);
        quiet();
        uint64_t asked = atomic_load(&script->checkpoints);
        gate(&script->hold_sync, 0);
        until(&script->checkpoints, asked + 1);
        type(&c, "2");
        for (quiet(); atomic_load(&script->reads) > let && let < TURNS; quiet()) atomic_store(&script->reads_free, ++let);
        asked = atomic_load(&script->checkpoints) - asked;
        (void)fprintf(stderr, "  %s: %llu reads, %llu more requests\n", typed ? "typed" : "clean", (unsigned long long)let,
                      (unsigned long long)asked);
        CHECK(let < TURNS);     /* (P) a request each, and what one retry adds, is far below */
        gate(&script->hold_reads, 0);
        /* The file has the text before the 2, whatever the controller says of the older one. Behind a letter the
         * undo finds no mark of the save: the controller had it, and its own save failed. */
        (void)hear(&c, ask(&c, "UNDO"), "APPLY");
        CHECK(typed || !dirty(&c, o));
        type(&c, "3");
        /* Nobody types any more: one barrier, then nothing is written. */
        (void)usleep(1500000);  /* (P) app_session's BARRIER_DELAY_NS is 1 s */
        quiet();
        uint64_t written = atomic_load(&script->appends);
        (void)usleep(1500000);
        CHECK(atomic_load(&script->appends) == written);
        client_restart(&c);
        char back[16];
        (void)snprintf(back, sizeof back, "%salpha\n", typed ? "13" : "3");
        o = only(&c, a);
        CHECK(dirty(&c, o));
        text_is(&c, o, back);
        saves(&c);
        client_quit(&c);
        CHECK(!there(&c) && file_is(a, back, strlen(back)));
    }
}

/* A save on a full disk, and then the disk has room and the file's directory
 * does not answer for so many steps: the controller, which has five tries,
 * finds it well again after some of them, in the middle of the last, or not at
 * all. What is typed next comes back in each case, and the checkpoints end. */
static void direct_then_shut(client *c, uint64_t o, int steps)
{
    gate(&script->torn_appends, 1000000);
    uint64_t id = ask(c, "SAVE");
    reply r;
    bool ended;
    do {
        CHECK(hear_within(c, &r, CLIENT_PATIENCE_MS) && r.id == id);
        ended = strcmp(r.kind, "ADMITTED") != 0;
        CHECK(!ended || !strcmp(r.kind, "SAVED"));
        reply_free(&r);
    } while (!ended);
    gate(&script->shut_steps, steps);
    gate(&script->torn_appends, 0);
    CHECK(!dirty(c, o));        /* its turn finds the room */
}

/* No turn for a while, or false: checkpoint follows on checkpoint. */
static bool rests(void)
{
    uint64_t asked = atomic_load(&script->checkpoints);
    for (uint64_t last = 0, now; (now = atomic_load(&script->turns)) != last; last = now) {
        if (atomic_load(&script->checkpoints) - asked > 40) return false;  /* (P) far above a request and a retry each */
        (void)usleep(50000);
    }
    return true;
}

static void shut_directory(int part)
{
    for (int steps = part; steps < 28; steps += 4) {        /* (P) five tries of at most three steps, a write, a look */
        client c;
        client_paths(&c, "shut");
        const char *a = client_file(&c, "a.txt");
        file_put(a, "alpha\n", 6);
        client_start(&c);
        uint64_t o = open_path(&c, a);
        quiet();
        direct_then_shut(&c, o, steps);
        bool ends = rests();
        int left = atomic_load(&script->shut_steps);
        gate(&script->shut_steps, 0);
        if (!ends) (void)fprintf(stderr, "  %d steps: no end of the checkpoints\n", steps);
        CHECK(ends);
        type(&c, "2");
        CHECK(rests());
        client_restart(&c);
        size_t n = entry_at(&c, 0).count, i = 0;
        for (; i < n; i++) {
            entry e = entry_at(&c, i);
            if (strcmp(e.kind, "UNRESOLVED") != 0 && dirty(&c, e.owner)) {
                text_is(&c, e.owner, "2alpha\n");
                break;
            }
        }
        (void)fprintf(stderr, "  %d steps, %d left: %s\n", steps, left, i < n ? "back" : "lost");
        CHECK(i < n);
        client_kill(&c);
    }
}
static void shut_0(void) { shut_directory(0); }
static void shut_1(void) { shut_directory(1); }
static void shut_2(void) { shut_directory(2); }
static void shut_3(void) { shut_directory(3); }

int main(int argc, char **argv)
{
    static const struct { const char *name; void (*run)(void); } tests[] = {
        { "typing", typing }, { "mode_changed", mode_changed }, { "several", several }, { "caret", caret },
        { "draft", draft }, { "draft_in_save", draft_in_save },
        { "still_read", still_read }, { "missing_behind", missing_behind }, { "undo_after_new", undo_after_new }, { "draft_needs_file", draft_needs_file }, { "damaged", damaged }, { "full", full },
        { "refused_start", refused_start }, { "second_start", second_start },
        { "equal_bytes", equal_bytes }, { "newer_file", newer_file }, { "name_taken", name_taken },
        { "no_room_beside", no_room_beside }, { "beside_given_up", beside_given_up }, { "file_gone", file_gone },
        { "newer_after_save", newer_after_save }, { "full_start", full_start },
        { "full_for_one_save", full_for_one_save },
        { "shut_0", shut_0 }, { "shut_1", shut_1 }, { "shut_2", shut_2 }, { "shut_3", shut_3 },
    };
    app_script_map();
    for (size_t i = 0; i < sizeof tests / sizeof *tests; i++) {
        if (argc > 1 && strcmp(argv[1], tests[i].name) != 0) continue;
        (void)fprintf(stderr, "%s\n", tests[i].name);
        tests[i].run();
    }
    return 0;
}
