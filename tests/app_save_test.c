/* Saving from the command stream, through savectl on the real journal and
 * real files (docs/decisions/v2-0fv.34.md, Saving). The disk is the oracle. */
#include <dirent.h>
#include "journal/journal.h"
#include "support/app_client.h"

app_step_result __real_app_step(app *a);
app_step_result __wrap_app_step(app *a);
app_step_result __wrap_app_step(app *a)
{
    atomic_fetch_add(&app_script_shared->turns, 1);
    return __real_app_step(a);
}
#define script app_script_shared

static void type(client *c, const char *text) { (void)hear(c, ask(c, "TYPE %s", text), "APPLY"); }

/* A save that succeeds: admitted under a token of its own, then saved. */
static void saves(client *c, uint64_t owner)
{
    uint64_t id = ask(c, "SAVE"), token;
    const reply *r = hear(c, id, "ADMITTED");
    token = num(r, 3);
    CHECK(num(r, 2) == owner && token);
    r = hear(c, id, "SAVED");
    CHECK(num(r, 2) == owner && num(r, 3) == token && num(r, 4));
}

static bool dirty(client *c, uint64_t owner) { return num(status(c, owner), ST_DIRTY); }

static uint64_t journal_size(const client *c)
{
    struct stat st;
    CHECK(stat(c->journal, &st) == 0);
    return (uint64_t)st.st_size;
}

/* The journal holds this many SAVE records: found by their type in the
 * frame's header, which journal.h section 3 fixes. */
static unsigned save_records(const client *c)
{
    uint64_t n = journal_size(c);
    uint8_t *p = malloc(n);
    int fd = open(c->journal, O_RDONLY | O_CLOEXEC);
    CHECK(p && fd >= 0 && read(fd, p, n) == (ssize_t)n);
    close(fd);
    unsigned found = 0;
    uint64_t sequence = 1;
    for (size_t at = JOURNAL_PREAMBLE_BYTES; at < n;) {
        journal_frame f;
        CHECK(journal_record_decode(p + at, n - at, at - JOURNAL_PREAMBLE_BYTES, sequence, &f) == JOURNAL_CODEC_OK);
        if (f.type != JOURNAL_REC_PAD) sequence++;
        found += f.type == JOURNAL_REC_SAVE;
        at += f.total_len;
    }
    free(p);
    return found;
}

static void saved(void)
{
    client c;
    client_paths(&c, "saved");
    const char *a = client_file(&c, "a.txt");
    file_put(a, "alpha\n", 6);
    client_start(&c);
    uint64_t o = open_path(&c, a);
    CHECK(!dirty(&c, o));
    type(&c, ">");
    CHECK(dirty(&c, o));
    saves(&c, o);
    CHECK(file_is(a, ">alpha\n", 7) && !dirty(&c, o));
    CHECK(save_records(&c) == 2);       /* PREPARED and FINISHED */
    /* Undo past the save is unsaved text, and redo is the saved one again. */
    (void)hear(&c, ask(&c, "UNDO"), "APPLY");
    text_is(&c, o, "alpha\n");
    CHECK(dirty(&c, o));
    (void)hear(&c, ask(&c, "REDO"), "APPLY");
    CHECK(!dirty(&c, o));
    /* and the next one goes over our own file without a question */
    type(&c, "<");
    saves(&c, o);
    CHECK(file_is(a, "><alpha\n", 8));
    CHECK(!strcmp(status(&c, o)->field[ST_OUTCOME], "SAVED"));
    /* Untitled text has no name to go to. */
    (void)open_new(&c);
    refused(&c, ask(&c, "SAVE"), "APP", "NOT_BOUND");
    client_quit(&c);
}

/* Text typed while the save runs is not in the file, and stays unsaved. */
static void typed_past(void)
{
    client c;
    client_paths(&c, "typed-past");
    const char *a = client_file(&c, "a.txt");
    file_put(a, "", 0);
    client_start(&c);
    uint64_t o = open_path(&c, a);
    type(&c, "one");
    uint64_t waiting = atomic_load(&script->rename_waiting);
    gate(&script->hold_rename, 1);
    uint64_t id = ask(&c, "SAVE");
    (void)hear(&c, id, "ADMITTED");
    until(&script->rename_waiting, waiting + 1);
    type(&c, "two");
    text_is(&c, o, "onetwo");
    refused(&c, ask(&c, "SAVE"), "APP", "BUSY");
    gate(&script->hold_rename, 0);
    (void)hear(&c, id, "SAVED");
    CHECK(file_is(a, "one", 3) && dirty(&c, o));
    /* Undo back to the text that was saved. */
    (void)hear(&c, ask(&c, "UNDO"), "APPLY");
    text_is(&c, o, "one");
    CHECK(!dirty(&c, o));
    client_quit(&c);
}

/* Another program's version is not replaced before somebody agreed to that
 * very version, and nothing is lost by the refusal. */
static void foreign(void)
{
    client c;
    client_paths(&c, "foreign");
    const char *a = client_file(&c, "a.txt"), *b = client_file(&c, "b.txt");
    file_put(a, "mine\n", 5);
    client_start(&c);
    uint64_t o = open_path(&c, a);
    type(&c, "x");
    file_put(b, "theirs\n", 7);
    CHECK(rename(b, a) == 0);
    refused(&c, ask(&c, "SAVE"), "FILE", "ERR_CHANGED");
    CHECK(file_is(a, "theirs\n", 7));
    text_is(&c, o, "xmine\n");
    const reply *r = status(&c, o);
    CHECK(!strcmp(r->field[ST_SAVE], "IDLE_CHANGED") && !strcmp(r->field[ST_OUTCOME], "SAVE_FAILED"));
    /* A newer version than the one refused is refused again. */
    file_put(b, "theirs again\n", 13);
    CHECK(rename(b, a) == 0);
    refused(&c, ask(&c, "SAVE"), "FILE", "ERR_CHANGED");
    CHECK(file_is(a, "theirs again\n", 13));
    saves(&c, o);
    CHECK(file_is(a, "xmine\n", 6) && !dirty(&c, o));
    /* Deleted: the same question, and the answer creates it. */
    type(&c, "y");
    CHECK(unlink(a) == 0);
    refused(&c, ask(&c, "SAVE"), "FILE", "ERR_CHANGED");
    saves(&c, o);
    CHECK(file_is(a, "xymine\n", 7));
    /* A directory in its place is nothing an answer could replace. */
    CHECK(unlink(a) == 0 && mkdir(a, 0700) == 0);
    refused(&c, ask(&c, "SAVE"), "FILE", "ERR_NOTREG");
    CHECK(rmdir(a) == 0);
    client_quit(&c);
}

/* The file changes between our look and the rename. */
static void changed_behind(void)
{
    client c;
    client_paths(&c, "changed-behind");
    const char *a = client_file(&c, "a.txt"), *b = client_file(&c, "b.txt");
    file_put(a, "mine\n", 5);
    file_put(b, "theirs\n", 7);
    client_start(&c);
    uint64_t o = open_path(&c, a);
    type(&c, "x");
    /* The temp's sync comes before the last look at the name. */
    uint64_t waiting = atomic_load(&script->temp_waiting);
    gate(&script->hold_temp, 1);
    uint64_t id = ask(&c, "SAVE");
    uint64_t token = num(hear(&c, id, "ADMITTED"), 3);
    until(&script->temp_waiting, waiting + 1);
    CHECK(rename(b, a) == 0);
    gate(&script->hold_temp, 0);
    const reply *r = hear(&c, id, "SAVE_FAILED");
    CHECK(num(r, 2) == o && num(r, 3) == token && !strcmp(r->field[4], "FILE") &&
          !strcmp(r->field[5], "ERR_CHANGED"));
    CHECK(file_is(a, "theirs\n", 7));
    text_is(&c, o, "xmine\n");
    CHECK(save_records(&c) == 2);       /* PREPARED and CANCELLED */
    saves(&c, o);                       /* the version it found, agreed to */
    CHECK(file_is(a, "xmine\n", 6));
    client_quit(&c);
}

/* A file without write permission is replaced by the stream's parent, who
 * decides; it keeps its mode. */
static void protected_file(void)
{
    client c;
    client_paths(&c, "protected");
    const char *a = client_file(&c, "a.txt");
    file_put(a, "a", 1);
    CHECK(chmod(a, 0444) == 0);
    client_start(&c);
    uint64_t o = open_path(&c, a);
    type(&c, "b");
    saves(&c, o);
    struct stat st;
    CHECK(file_is(a, "ba", 2) && stat(a, &st) == 0 && (st.st_mode & 0777) == 0444);
    client_quit(&c);
}

/* The editor has nothing left to do: its turns have stopped. */
static void quiet(void)
{
    for (uint64_t last = 0, now; (now = atomic_load(&script->turns)) != last; last = now) os_sleep_ns(50000000);
}

/* Two replies in either order. */
static void hear_both(client *c, uint64_t id1, const char *kind1, uint64_t id2, const char *kind2)
{
    for (bool one = false, two = false; !one || !two;) {
        reply r;
        CHECK(hear_within(c, &r, CLIENT_PATIENCE_MS));
        bool first = r.id == id1 && !strcmp(r.kind, kind1), second = r.id == id2 && !strcmp(r.kind, kind2);
        CHECK(first || second);
        one |= first;
        two |= second;
        reply_free(&r);
    }
}

/* A journal that takes no record does not hold the text back: the save goes
 * to the disk without it, and later ones go through it again. */
static void without_journal(void)
{
    client c;
    client_paths(&c, "without-journal");
    const char *a = client_file(&c, "a.txt");
    file_put(a, "a", 1);
    client_start(&c);
    uint64_t o = open_path(&c, a);
    type(&c, "b");
    quiet();
    journal_gone(1);
    uint64_t held = ask(&c, "TYPE %s", "c");
    (void)hear(&c, held, "SUSPENDED");
    uint64_t id = ask(&c, "SAVE");
    const reply *r = hear(&c, id, "SAVED");
    CHECK(num(r, 2) == o && num(r, 3) == 0);
    CHECK(file_is(a, "ba", 2));
    journal_gone(0);
    /* The repair is one attempt for each event. */
    uint64_t poke = ask(&c, "STATUS %u", o);
    hear_both(&c, held, "APPLY", poke, "STATE");
    text_is(&c, o, "bca");
    saves(&c, o);
    CHECK(file_is(a, "bca", 3) && !dirty(&c, o));
    client_quit(&c);
}

/* Text that the journal could not even begin to record is refused, and the
 * stream goes on: here another record is torn. */
static void typed_without_journal(void)
{
    client c;
    client_paths(&c, "typed-without");
    const char *a = client_file(&c, "a.txt");
    file_put(a, "a", 1);
    client_start(&c);
    uint64_t o = open_path(&c, a);
    quiet();
    journal_gone(1);
    uint64_t selected = ask(&c, "SWITCH %u", o);
    refused(&c, ask(&c, "TYPE %s", "x"), "JOURNAL", "WAIT");
    text_is(&c, o, "a");
    journal_gone(0);
    hear_both(&c, selected, "SELECTED", ask(&c, "STATUS %u", o), "STATE");
    client_quit(&c);
}

/* The disk loses what it had taken and has no room for another image, and
 * memory takes none: the journal takes no text, a save works without it, and the repair
 * is tried by the clock and not in a loop. */
static void lost_writes(void)
{
    client c;
    client_paths(&c, "lost-writes");
    const char *a = client_file(&c, "a.txt");
    file_put(a, "a", 1);
    client_start(&c);
    uint64_t o = open_path(&c, a);
    quiet();
    uint64_t tried = atomic_load(&script->repairs);
    uint64_t waiting = atomic_load(&script->sync_waiting);
    gate(&script->hold_sync, 1);
    type(&c, "b");
    until(&script->sync_waiting, waiting + 1);
    gate(&script->no_memory, 1);
    gate(&script->no_room, 1);
    gate(&script->fail_sync, 1);
    gate(&script->hold_sync, 0);
    until(&script->repairs, tried + 1);
    quiet();
    refused(&c, ask(&c, "TYPE %s", "x"), "JOURNAL", "IO");
    (void)hear(&c, ask(&c, "SAVE"), "SAVED");
    CHECK(file_is(a, "ba", 2) && !dirty(&c, o));
    tried = atomic_load(&script->repairs);
    for (int i = 0; i < 20; i++) (void)status(&c, o);
    CHECK(atomic_load(&script->repairs) == tried);
    atomic_store(&script->later_ns, UINT64_C(5000000000));
    (void)status(&c, o);
    until(&script->repairs, tried + 1);
    quiet();
    refused(&c, ask(&c, "TYPE %s", "x"), "JOURNAL", "IO");
    /* The end cannot vouch for the image either: it stays. */
    (void)hear(&c, ask(&c, "QUIT"), "SUSPENDED");
    CHECK(access(c.journal, F_OK) == 0);
    /* No record tells of the save, but the file does. */
    gate(&script->no_memory, 0);
    gate(&script->no_room, 0);
    atomic_store(&script->later_ns, 0);
    client_restart(&c);
    o = open_path(&c, a);
    text_is(&c, o, "ba");
    CHECK(file_is(a, "ba", 2) && !dirty(&c, o));
    client_quit(&c);
}

static size_t temps(const client *c)
{
    size_t n = 0;
    DIR *d = opendir(c->dir);
    CHECK(d);
    for (const struct dirent *e; (e = readdir(d));) n += strncmp(e->d_name, ".a.txt", 6) == 0;
    CHECK(closedir(d) == 0);
    return n;
}

/* The disk of the user's file is full, the journal's is not: the old file
 * stays whole, the text stays unsaved, and there is a save once there is room. */
static void full_disk(void)
{
    client c;
    client_paths(&c, "full-disk");
    const char *a = client_file(&c, "a.txt");
    file_put(a, "old text", 8);
    client_start(&c);
    uint64_t o = open_path(&c, a);
    type(&c, "new and ");
    gate(&script->full_files, 1);
    for (int i = 0; i < 2; i++) {
        uint64_t id = ask(&c, "SAVE");
        (void)hear(&c, id, "ADMITTED");
        const reply *r = hear(&c, id, "SAVE_FAILED");
        CHECK(!strcmp(r->field[4], "FILE") && !strcmp(r->field[5], "ERR_IO") && !strcmp(r->field[6], "E_NOSPC"));
        CHECK(file_is(a, "old text", 8) && dirty(&c, o));
        CHECK(temps(&c) == 0);
    }
    type(&c, "more ");
    text_is(&c, o, "new and more old text");
    gate(&script->full_files, 0);
    saves(&c, o);
    CHECK(file_is(a, "new and more old text", 21) && !dirty(&c, o));
    client_quit(&c);
}

/* The journal breaks after the save was admitted. */
static void journal_breaks(void)
{
    client c;
    client_paths(&c, "journal-breaks");
    const char *a = client_file(&c, "a.txt");
    file_put(a, "a", 1);
    client_start(&c);
    uint64_t o = open_path(&c, a);
    type(&c, "b");
    uint64_t waiting = atomic_load(&script->temp_waiting);
    gate(&script->hold_temp, 1);
    uint64_t id = ask(&c, "SAVE");
    (void)hear(&c, id, "ADMITTED");
    until(&script->temp_waiting, waiting + 1);
    journal_gone(1);
    gate(&script->hold_temp, 0);
    (void)hear(&c, id, "SAVED");
    CHECK(file_is(a, "ba", 2) && !dirty(&c, o));
    journal_gone(0);
    type(&c, "c");
    /* savectl's own transaction finds our file in its way and withdraws. */
    saves(&c, o);
    CHECK(file_is(a, "bca", 3) && !dirty(&c, o));
    client_quit(&c);
}

/* The directory's barrier fails after the rename: said, then made good. */
static void directory_sync(void)
{
    client c;
    client_paths(&c, "directory-sync");
    const char *a = client_file(&c, "a.txt");
    file_put(a, "a", 1);
    client_start(&c);
    uint64_t o = open_path(&c, a);
    type(&c, "b");
    gate(&script->fail_dir_sync, 1000000);
    uint64_t id = ask(&c, "SAVE");
    (void)hear(&c, id, "ADMITTED");
    const reply *r = hear(&c, id, "SAVE_FAILED");
    CHECK(!strcmp(r->field[5], "ERR_DIRSYNC"));
    CHECK(file_is(a, "ba", 2) && dirty(&c, o));
    gate(&script->fail_dir_sync, 0);
    type(&c, "c");
    saves(&c, o);
    CHECK(file_is(a, "bca", 3) && !dirty(&c, o));
    client_quit(&c);
}

/* The same through a mapped original, whose bytes the rename displaces. */
static void mapped(void)
{
    client c;
    client_paths(&c, "mapped");
    const char *a = client_file(&c, "big.txt");
    enum { N = 200000 };
    static char flat[N + 2];
    for (int i = 0; i < N; i++) flat[i] = i % 80 == 79 ? '\n' : (char)('a' + i % 26);
    file_put(a, flat, N);
    atomic_store(&script->map_from, 65536);
    client_start(&c);
    uint64_t o = open_path(&c, a);
    (void)hear(&c, ask(&c, "DELETE %u %u", (uint64_t)1000, (uint64_t)500), "APPLY");
    saves(&c, o);
    (void)hear(&c, ask(&c, "UNDO"), "APPLY");
    read_is(&c, o, flat, N);
    CHECK(dirty(&c, o));
    saves(&c, o);
    CHECK(file_is(a, flat, N));
    client_quit(&c);
    atomic_store(&script->map_from, 0);
}

/* A text over a mapped file still reads it after its save, here because the
 * file has a second name. Another text's save must not displace it. */
static void hard_link(void)
{
    client c;
    client_paths(&c, "hard-link");
    const char *a = client_file(&c, "a.txt"), *l = client_file(&c, "l.txt");
    enum { N = 100000 };
    static char flat[N + 2];
    memset(flat, 'z', N);
    file_put(a, flat, N);
    CHECK(link(a, l) == 0);
    atomic_store(&script->map_from, 65536);
    client_start(&c);
    uint64_t first = open_path(&c, a);
    type(&c, "x");
    saves(&c, first);
    uint64_t second = open_path(&c, l);
    CHECK(second != first);
    type(&c, "y");
    const reply *r = hear(&c, ask(&c, "SAVE"), "REFUSED");
    CHECK(!strcmp(r->field[2], "APP") && !strcmp(r->field[3], "OTHER_DEPENDENT") && num(r, 5) == first);
    CHECK(file_is(l, flat, N) && dirty(&c, second));
    /* And no less without the journal: the first text could not be saved then. */
    quiet();
    journal_gone(1);
    uint64_t selected = ask(&c, "SWITCH %u", second);   /* torn */
    refused(&c, ask(&c, "SAVE"), "APP", "OTHER_DEPENDENT");
    CHECK(file_is(l, flat, N) && dirty(&c, second));
    journal_gone(0);
    hear_both(&c, selected, "SELECTED", ask(&c, "STATUS %u", second), "STATE");
    (void)hear(&c, ask(&c, "SWITCH %u", first), "SELECTED");
    (void)hear(&c, ask(&c, "CLOSE_DISCARD"), "CLOSED");
    (void)hear(&c, ask(&c, "SWITCH %u", second), "SELECTED");
    saves(&c, second);
    client_quit(&c);
    atomic_store(&script->map_from, 0);
}

/* A close that follows a save waits for it. */
static void closes_after_save(void)
{
    client c;
    client_paths(&c, "closes");
    const char *a = client_file(&c, "a.txt");
    file_put(a, "a", 1);
    client_start(&c);
    uint64_t o = open_path(&c, a);
    type(&c, "b");
    uint64_t waiting = atomic_load(&script->rename_waiting);
    gate(&script->hold_rename, 1);
    uint64_t id = ask(&c, "SAVE");
    (void)hear(&c, id, "ADMITTED");
    until(&script->rename_waiting, waiting + 1);
    uint64_t closing = ask(&c, "CLOSE_DISCARD");
    gate(&script->hold_rename, 0);
    (void)hear(&c, id, "SAVED");
    CHECK(num(hear(&c, closing, "CLOSED"), 2) == o);
    CHECK(file_is(a, "ba", 2));
    CHECK(open_path(&c, a) != o);
    client_quit(&c);
    CHECK(access(c.journal, F_OK) != 0);
}

/* The file has the text and the journal cannot say so: the answer is the
 * file's. The next save does not take our own file for another's. */
static void journal_breaks_behind(void)
{
    for (int lost = 0; lost < 2; lost++) {
        client c;
        client_paths(&c, "journal-behind");
        const char *a = client_file(&c, "a.txt");
        file_put(a, "a", 1);
        client_start(&c);
        uint64_t o = open_path(&c, a);
        type(&c, "b");
        uint64_t waiting = atomic_load(&script->rename_waiting);
        gate(&script->hold_rename, 1);
        uint64_t id = ask(&c, "SAVE");
        (void)hear(&c, id, "ADMITTED");
        until(&script->rename_waiting, waiting + 1);
        if (lost) gate(&script->fail_sync, 1); else journal_gone(1);
        gate(&script->hold_rename, 0);
        (void)hear(&c, id, "SAVED");
        CHECK(file_is(a, "ba", 2) && !dirty(&c, o));
        if (lost) saves(&c, o);     /* with a new image */
        else (void)hear(&c, ask(&c, "SAVE"), "SAVED");
        CHECK(file_is(a, "ba", 2) && !dirty(&c, o));
        if (lost) {
            client_kill(&c);
            client_start(&c);
            CHECK(!dirty(&c, open_path(&c, a)));
        } else {
            journal_gone(0);
            type(&c, "c");
            saves(&c, o);
            CHECK(file_is(a, "bca", 3) && !dirty(&c, o));
        }
        client_quit(&c);
        CHECK(access(c.journal, F_OK) != 0);
    }
}

/* The same moment, but another program has written the file: not saved, and
 * its version stays until the user agrees. */
static void foreign_behind(void)
{
    client c;
    client_paths(&c, "foreign-behind");
    const char *a = client_file(&c, "a.txt");
    file_put(a, "a", 1);
    client_start(&c);
    uint64_t o = open_path(&c, a);
    type(&c, "b");
    uint64_t waiting = atomic_load(&script->rename_waiting);
    gate(&script->hold_rename, 1);
    uint64_t id = ask(&c, "SAVE");
    (void)hear(&c, id, "ADMITTED");
    until(&script->rename_waiting, waiting + 1);
    uint64_t syncing = atomic_load(&script->sync_waiting);
    gate(&script->hold_sync, 1);
    gate(&script->hold_rename, 0);
    until(&script->sync_waiting, syncing + 1);      /* FINISHED is on its way */
    CHECK(file_is(a, "ba", 2));
    file_put(a, "xx", 2);                           /* in place: the inode and size are ours */
    gate(&script->fail_sync, 1);
    gate(&script->hold_sync, 0);
    (void)hear(&c, id, "SAVE_FAILED");
    CHECK(file_is(a, "xx", 2) && dirty(&c, o));
    client_kill(&c);
}

int main(int argc, char **argv)
{
    static const struct { const char *name; void (*run)(void); } tests[] = {
        { "saved", saved }, { "typed_past", typed_past }, { "foreign", foreign },
        { "changed_behind", changed_behind }, { "protected_file", protected_file },
        { "without_journal", without_journal }, { "typed_without_journal", typed_without_journal }, { "journal_breaks", journal_breaks },
        { "journal_breaks_behind", journal_breaks_behind }, { "foreign_behind", foreign_behind },
        { "full_disk", full_disk }, { "lost_writes", lost_writes }, { "directory_sync", directory_sync }, { "mapped", mapped }, { "hard_link", hard_link },
        { "closes_after_save", closes_after_save },
    };
    app_script_map();
    for (size_t i = 0; i < sizeof tests / sizeof *tests; i++) {
        if (argc > 1 && strcmp(argv[1], tests[i].name) != 0) continue;
        (void)fprintf(stderr, "%s\n", tests[i].name);
        tests[i].run();
    }
    return 0;
}
