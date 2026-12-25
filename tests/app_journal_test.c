/* The care of the crash journal: a full disk while typing, a journal that
 * cannot be used at the start, the way back, the end of a session without a
 * disk, and rotation (docs/decisions/v2-a9c.md, section 4). The clock is moved,
 * not waited for. */
#include "support/app_session_rig.h"
#include "journal/journal.h"

#define SECONDS(n) (UINT64_C(1000000000) * (n))
#define INTERVAL SECONDS(5)
enum { BIG = 1200000 };     /* above JOURNAL_SELF_CONTAINED_LIMIT */

static const char *journal_is(client *c, uint64_t owner) { return status(c, owner)->field[ST_JOURNAL]; }
#define CHECK_JOURNAL(c, owner, name) CHECK(!strcmp(journal_is(c, owner), name))

/* The program wakes by itself and does what is due. */
static void later(uint64_t ns)
{
    quiet();
    atomic_fetch_add(&script->later_ns, ns);
    (void)usleep(20000);
    quiet();
}

static void becomes(client *c, uint64_t owner, const char *name)
{
    for (int i = 0; strcmp(journal_is(c, owner), name) != 0; i++) {
        CHECK(i < CLIENT_PATIENCE_MS);
        (void)usleep(1000);
    }
}

typedef struct image { char *p; size_t n; } image;
static image image_of(const char *path)
{
    struct stat st;
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    CHECK(fd >= 0 && fstat(fd, &st) == 0);
    image i = { malloc((size_t)st.st_size + 1), (size_t)st.st_size };
    CHECK(i.p && read(fd, i.p, i.n) == (ssize_t)i.n);
    close(fd);
    return i;
}

static void no_faults(void)
{
    gate(&script->no_room, 0);
    gate(&script->no_memory, 0);
    gate(&script->fail_rename, 0);
}

/* A file open, "one" typed into it and on the disk; then the disk is full and
 * "two" goes into memory. */
static uint64_t fill_up(client *c, const char *a)
{
    file_put(a, "|", 1);
    client_start(c);
    uint64_t o = open_path(c, a);
    type(c, "one ");
    quiet();
    gate(&script->no_room, 1);
    type(c, "two ");
    text_is(c, o, "one two |");
    CHECK_JOURNAL(c, o, "MEMORY");
    return o;
}

/* Typing and saving go on, the file under the journal's name is not touched,
 * and with room again the journal is on the disk. */
static void disk_full(void)
{
    client c;
    client_paths(&c, "disk-full");
    const char *a = client_file(&c, "a.txt");
    uint64_t o = fill_up(&c, a);
    image before = image_of(c.journal);
    saves(&c);
    CHECK(file_is(a, "one two |", 9) && !dirty(&c, o));
    type(&c, "three ");
    (void)hear(&c, ask(&c, "UNDO"), "APPLY");
    (void)hear(&c, ask(&c, "REDO"), "APPLY");
    for (int i = 0; i < 3; i++) {
        later(INTERVAL);
        CHECK_JOURNAL(&c, o, "MEMORY");
    }
    CHECK(file_is(c.journal, before.p, before.n));
    gate(&script->no_room, 0);
    (void)status(&c, o);
    quiet();
    CHECK_JOURNAL(&c, o, "MEMORY");     /* not before the interval is over */
    later(INTERVAL);
    becomes(&c, o, "HEALTHY");
    type(&c, "four ");
    quiet();
    client_restart(&c);
    CHECK(only(&c, a) == o && dirty(&c, o));
    text_is(&c, o, "one two three four |");
    saves(&c);
    client_quit(&c);
    CHECK(!there(&c));
    free(before.p);
}

/* What a kill leaves is an earlier true state. */
static void killed(void)
{
    client c;
    client_paths(&c, "killed");
    const char *a = client_file(&c, "a.txt");
    uint64_t o = fill_up(&c, a);
    client_kill(&c);
    no_faults();
    client_start(&c);
    CHECK(only(&c, a) == o && dirty(&c, o));
    text_is(&c, o, "one |");
    CHECK_JOURNAL(&c, o, "HEALTHY");
    client_quit(&c);
}

/* Memory refuses it too: the text waits, and goes in once memory has room. */
static void refused_by_both(void)
{
    client c;
    client_paths(&c, "refused-by-both");
    const char *a = client_file(&c, "a.txt");
    file_put(a, "|", 1);
    client_start(&c);
    uint64_t o = open_path(&c, a);
    type(&c, "one ");
    quiet();
    gate(&script->no_room, 1);
    gate(&script->no_memory, 1);
    uint64_t held = ask(&c, "TYPE %s", "two ");
    const reply *r = hear(&c, held, "SUSPENDED");
    CHECK(!strcmp(r->field[2], "JOURNAL") && !strcmp(r->field[4], "E_NOSPC"));
    CHECK_JOURNAL(&c, o, "GAP");
    gate(&script->no_memory, 0);
    later(INTERVAL);
    (void)hear(&c, held, "APPLY");
    CHECK_JOURNAL(&c, o, "MEMORY");
    text_is(&c, o, "one two |");
    gate(&script->no_room, 0);
    later(INTERVAL);
    becomes(&c, o, "HEALTHY");
    client_kill(&c);
    client_start(&c);
    text_is(&c, only(&c, a), "one two |");
    client_quit(&c);
}

/* The end does not count on memory: unsaved text holds the program until
 * there is room for it; with nothing unsaved nothing is left. */
static void quits(void)
{
    client c;
    client_paths(&c, "quits");
    const char *a = client_file(&c, "a.txt");
    (void)fill_up(&c, a);
    uint64_t end = ask(&c, "QUIT");
    const reply *r = hear(&c, end, "SUSPENDED");
    CHECK(!strcmp(r->field[2], "JOURNAL") && !strcmp(r->field[4], "E_NOSPC"));
    gate(&script->no_room, 0);
    later(INTERVAL);
    (void)hear(&c, end, "CLOSED_SESSION");
    CHECK(client_wait(&c) == 0);
    client_start(&c);
    text_is(&c, only(&c, a), "one two |");
    saves(&c);
    client_quit(&c);
    CHECK(!there(&c));

    client_paths(&c, "quits-saved");
    a = client_file(&c, "a.txt");
    (void)fill_up(&c, a);
    saves(&c);
    client_quit(&c);
    no_faults();
    CHECK(!there(&c));          /* it would bring back a text that is saved */
    client_start(&c);
    CHECK(entry_at(&c, 0).count == 0);
    client_quit(&c);
}

/* CLOSED says that the text does not come back, which nothing in memory can
 * promise. */
static void closed_in_memory(void)
{
    client c;
    client_paths(&c, "closed");
    const char *a = client_file(&c, "a.txt");
    (void)fill_up(&c, a);
    uint64_t id = ask(&c, "CLOSE_DISCARD");
    const reply *r = hear(&c, id, "REFUSED");
    CHECK(!strcmp(r->field[2], "JOURNAL") && !strcmp(r->field[4], "E_NOSPC"));
    CHECK(entry_at(&c, 0).count == 0);
    client_quit(&c);
    no_faults();
    CHECK(!there(&c));
}

static void evidence_is(client *c, const char *path)
{
    reply r;
    CHECK(hear_within(c, &r, CLIENT_PATIENCE_MS) && r.id == 0 && !strcmp(r.kind, "EVIDENCE"));
    CHECK(!strcmp(r.field[r.count - 1], path));
    reply_free(&r);
}

/* A journal that cannot be read is no reason not to start. It stays as it is,
 * is said, and is kept beside the new one. */
static void unreadable(void)
{
    client c;
    client_paths(&c, "unreadable");
    const char *a = client_file(&c, "a.txt");
    static const char junk[] = "nothing that this program wrote";
    file_put(a, "|", 1);
    file_put(c.journal, junk, sizeof junk);
    CHECK(chmod(c.journal, 0) == 0);
    client_start(&c);
    evidence_is(&c, c.journal);
    uint64_t o = open_path(&c, a);
    CHECK_JOURNAL(&c, o, "MEMORY");
    type(&c, "x");
    saves(&c);
    CHECK(file_is(a, "x|", 2));
    type(&c, "y");
    client_kill(&c);
    CHECK(chmod(c.journal, 0600) == 0 && file_is(c.journal, junk, sizeof junk) && chmod(c.journal, 0) == 0);

    client_start(&c);
    evidence_is(&c, c.journal);
    o = open_path(&c, a);
    type(&c, "z");
    later(INTERVAL);
    reply r;
    uint64_t poke = ask(&c, "STATUS %u", o);
    char aside[512] = "";
    for (bool told = false; !told || !aside[0];) {
        CHECK(hear_within(&c, &r, CLIENT_PATIENCE_MS));
        told |= r.id == poke;
        if (!strcmp(r.kind, "EVIDENCE")) (void)snprintf(aside, sizeof aside, "%s", r.field[r.count - 1]);
        reply_free(&r);
    }
    becomes(&c, o, "HEALTHY");
    const char *kept = strchr(aside, '/') ? aside : client_file(&c, aside);
    CHECK(strcmp(kept, c.journal) != 0 && chmod(kept, 0600) == 0 && file_is(kept, junk, sizeof junk));
    client_restart(&c);
    text_is(&c, only(&c, a), "zx|");
    client_quit(&c);
    CHECK(there(&c) && file_is(kept, junk, sizeof junk));
}

/* The disk is full when the program starts: with the last session's text in
 * the journal, with no journal, and with no place for the lock. */
static void full_at_start(void)
{
    client c;
    client_paths(&c, "full-at-start");
    const char *a = client_file(&c, "a.txt");
    uint64_t o = fill_up(&c, a);
    client_restart(&c);
    CHECK(only(&c, a) == o && dirty(&c, o));
    text_is(&c, o, "one |");
    CHECK_JOURNAL(&c, o, "MEMORY");
    (void)hear(&c, ask(&c, "SELECT %u %u", (uint64_t)4, (uint64_t)4), "APPLY");
    type(&c, "2 ");
    saves(&c);
    CHECK(file_is(a, "one 2 |", 7));
    client_quit(&c);
    CHECK(!there(&c));
    client_start(&c);
    o = open_new(&c);
    CHECK_JOURNAL(&c, o, "MEMORY");
    type(&c, "n");
    text_is(&c, o, "n");
    gate(&script->no_room, 0);
    later(INTERVAL);
    becomes(&c, o, "HEALTHY");
    client_restart(&c);
    CHECK(entry_at(&c, 0).count == 1);
    text_is(&c, entry_at(&c, 0).owner, "n");
    client_quit(&c);
}

/* Without the lock another editor may own the journal, so nothing is ever
 * written or removed there. */
static void no_lock(void)
{
    client c;
    client_paths(&c, "no-lock");
    const char *a = client_file(&c, "a.txt"), *dir = client_file(&c, "state");
    CHECK(mkdir(dir, 0700) == 0);
    (void)snprintf(c.journal, sizeof c.journal, "%s/session.journal", dir);
    uint64_t o = fill_up(&c, a);
    client_kill(&c);
    no_faults();
    image before = image_of(c.journal);
    char lock[sizeof c.journal];
    (void)snprintf(lock, sizeof lock, "%s/session.lock", dir);
    CHECK(unlink(lock) == 0 && chmod(dir, 0500) == 0);
    client_start(&c);
    CHECK(only(&c, a) == o);
    text_is(&c, o, "one |");
    CHECK_JOURNAL(&c, o, "MEMORY");
    type(&c, "x ");
    /* From here on it could be written. */
    CHECK(chmod(dir, 0700) == 0);
    later(4u * INTERVAL);
    CHECK_JOURNAL(&c, o, "MEMORY");
    (void)hear(&c, ask(&c, "QUIT"), "SUSPENDED");
    CHECK(file_is(c.journal, before.p, before.n));
    client_kill(&c);
    CHECK(chmod(dir, 0500) == 0 && access(lock, F_OK) != 0);
    client_start(&c);
    (void)only(&c, a);
    saves(&c);
    client_quit(&c);
    CHECK(chmod(dir, 0700) == 0 && file_is(c.journal, before.p, before.n));
    free(before.p);
}

/* The journal moves while a save is under way: its first record is torn, or
 * its last. */
static void save_and_move(void)
{
    for (int last = 0; last < 2; last++) {
        client c;
        client_paths(&c, "save-and-move");
        const char *a = client_file(&c, "a.txt");
        file_put(a, "|", 1);
        client_start(&c);
        uint64_t o = open_path(&c, a);
        type(&c, "one ");
        quiet();
        uint64_t waiting = atomic_load(&script->rename_waiting);
        gate(&script->hold_rename, last);
        gate(&script->no_room, !last);
        uint64_t id = ask(&c, "SAVE");
        (void)hear(&c, id, "ADMITTED");
        if (last) {
            until(&script->rename_waiting, waiting + 1);
            gate(&script->no_room, 1);
            gate(&script->hold_rename, 0);
        }
        (void)hear(&c, id, "SAVED");
        CHECK(file_is(a, "one |", 5) && !dirty(&c, o));
        CHECK_JOURNAL(&c, o, "MEMORY");
        type(&c, "two ");
        saves(&c);
        CHECK(file_is(a, "one two |", 9));
        client_kill(&c);
        no_faults();
        client_start(&c);
        /* The older text is brought back beside the file, not over it. */
        entry e = entry_at(&c, 0), older = entry_at(&c, 1);
        CHECK(e.count == 2 && !strcmp(e.kind, "BOUND") && !strcmp(older.kind, "RECOVERED") && older.owner == o);
        text_is(&c, e.owner, "one two |");
        text_is(&c, o, "one |");
        CHECK(file_is(a, "one two |", 9));
        client_kill(&c);
    }
}

/* No way back while a save is under way: its PREPARED would count as on the
 * disk before the directory is synced. */
static void no_return_in_save(void)
{
    client c;
    client_paths(&c, "no-return-in-save");
    const char *a = client_file(&c, "a.txt");
    uint64_t o = fill_up(&c, a);
    uint64_t waiting = atomic_load(&script->temp_waiting);
    gate(&script->hold_temp, 1);
    uint64_t id = ask(&c, "SAVE");
    (void)hear(&c, id, "ADMITTED");
    until(&script->temp_waiting, waiting + 1);
    gate(&script->no_room, 0);
    for (int i = 0; i < 3; i++) {
        later(INTERVAL);
        CHECK_JOURNAL(&c, o, "MEMORY");
    }
    gate(&script->hold_temp, 0);
    (void)hear(&c, id, "SAVED");
    later(INTERVAL);
    becomes(&c, o, "HEALTHY");
    client_quit(&c);
}

/* Every attempt that fails after the image was written makes the next one
 * wait twice as long. */
static void waits_longer(void)
{
    client c;
    client_paths(&c, "waits-longer");
    uint64_t o = fill_up(&c, client_file(&c, "a.txt"));
    gate(&script->fail_rename, 1000000);
    gate(&script->no_room, 0);
    uint64_t made = atomic_load(&script->renames);
    for (unsigned wait = 1; wait <= 4; wait *= 2) {
        for (unsigned i = 1; i <= wait; i++) {
            CHECK(atomic_load(&script->renames) == made);
            later(INTERVAL);
        }
        made++;
        CHECK(atomic_load(&script->renames) == made);
        CHECK_JOURNAL(&c, o, "MEMORY");
        type(&c, "x");
    }
    gate(&script->fail_rename, 0);
    later(8u * INTERVAL);
    becomes(&c, o, "HEALTHY");
    client_kill(&c);
    client_start(&c);
    text_is(&c, entry_at(&c, 0).owner, "one two xxx|");
    client_quit(&c);
}

/* A draft is only in the image that the disk refused, and needs its file. On
 * the disk the user is asked about it; in memory no answer can help. */
static void draft_needs_file(void)
{
    client c;
    client_paths(&c, "draft-needs-file");
    const char *a = client_file(&c, "a.txt");
    static char flat[BIG + 3];
    memset(flat, 'z', BIG + 2);
    memcpy(flat, "xs", 2);
    file_put(a, flat + 2, BIG);
    client_start(&c);
    uint64_t o = open_path(&c, a);
    type(&c, "s");
    saves(&c);
    type(&c, "typed");
    quiet();
    client_kill(&c);
    atomic_store(&script->unreadable, BIG);
    client_start(&c);
    CHECK(!strcmp(status(&c, o)->field[ST_ERROR], "UNRESOLVED"));
    atomic_store(&script->unreadable, 0);
    gate(&script->no_room, 1);
    uint64_t other = open_path(&c, a);
    type(&c, "x");
    CHECK_JOURNAL(&c, other, "MEMORY");
    for (int i = 0; i < 2; i++) {
        const reply *r = hear(&c, ask(&c, "SAVE"), "REFUSED");
        CHECK(!strcmp(r->field[2], "APP") && !strcmp(r->field[3], "OTHER_DEPENDENT") && num(r, 5) == o);
        CHECK(file_is(a, flat + 1, BIG + 1) && dirty(&c, other));
    }
    gate(&script->no_room, 0);
    later(INTERVAL);
    becomes(&c, other, "HEALTHY");
    refused(&c, ask(&c, "SAVE"), "APP", "OTHER_DEPENDENT");
    saves(&c);
    CHECK(file_is(a, flat, BIG + 2));
    client_kill(&c);
}

/* ---- rotation ------------------------------------------------------------ */

static off_t size_of(const char *path)
{
    struct stat st;
    CHECK(stat(path, &st) == 0);
    return st.st_size;
}

static void compacts(client *c) { (void)hear(c, ask(c, "COMPACT"), "COMPACTED"); }

/* The image loses what no text needs; unsaved text, saved text, their marks
 * and the order survive it and a kill, and typing goes on. */
static void compact(void)
{
    client c;
    client_paths(&c, "compact");
    const char *a = client_file(&c, "a.txt"), *b = client_file(&c, "b.txt");
    static char much[30001];
    memset(much, 'm', sizeof much - 1);
    file_put(a, "|", 1);
    file_put(b, "|", 1);
    client_start(&c);
    uint64_t first = open_path(&c, a);
    type(&c, "saved ");
    saves(&c);
    uint64_t second = open_path(&c, b);
    for (int i = 0; i < 10; i++) {
        type(&c, much);
        (void)hear(&c, ask(&c, "UNDO"), "APPLY");
    }
    type(&c, "typed ");
    quiet();
    off_t before = size_of(c.journal);
    CHECK(before > 300000);
    compacts(&c);
    CHECK_JOURNAL(&c, second, "HEALTHY");
    type(&c, "more ");
    text_is(&c, second, "typed more |");
    CHECK(!dirty(&c, first));
    saves(&c);
    type(&c, "and ");
    quiet();
    compacts(&c);
    CHECK(size_of(c.journal) < before / 4);     /* what was typed before the save is gone */
    quiet();
    client_restart(&c);
    CHECK(entry_at(&c, 0).count == 2 && !strcmp(entry_at(&c, 0).path, a) && !strcmp(entry_at(&c, 1).path, b));
    text_is(&c, entry_at(&c, 0).owner, "saved |");
    /* The mark of a text that is carried by value is lost: one question. */
    CHECK(entry_at(&c, 1).owner == second && dirty(&c, second));
    text_is(&c, second, "typed more and |");
    saves(&c);
    CHECK(file_is(b, "typed more and |", 16));
    (void)hear(&c, ask(&c, "SWITCH %u", first), "SELECTED");
    saves(&c);
    client_quit(&c);
    CHECK(!there(&c));
}

/* A text over a file that has gone cannot be carried by reference: it is
 * recorded by value, and the next rotation carries that. */
static void compact_without_file(void)
{
    client c;
    client_paths(&c, "compact-without");
    const char *a = client_file(&c, "a.txt"), *b = client_file(&c, "b.txt");
    enum { N = BIG };
    static char flat[N + 2];
    memset(flat + 1, 'z', N);
    flat[0] = 'x';
    file_put(a, flat + 1, N);
    client_start(&c);
    uint64_t o = open_path(&c, a);
    type(&c, "x");
    quiet();
    file_put(b, "theirs", 6);
    CHECK(rename(b, a) == 0);
    refused(&c, ask(&c, "COMPACT"), "JOURNAL", "SOURCE");
    quiet();
    compacts(&c);
    client_restart(&c);
    CHECK(entry_at(&c, 0).count == 2 && entry_at(&c, 1).owner == o);    /* beside theirs */
    read_is(&c, o, flat, N + 1u);
    client_kill(&c);
}

/* None in memory; and one that is asked for waits for a save. */
static void compact_when(void)
{
    client c;
    client_paths(&c, "compact-when");
    const char *a = client_file(&c, "a.txt");
    file_put(a, "|", 1);
    client_start(&c);
    uint64_t o = open_path(&c, a);
    type(&c, "one ");
    quiet();
    uint64_t waiting = atomic_load(&script->temp_waiting);
    gate(&script->hold_temp, 1);
    uint64_t id = ask(&c, "SAVE");
    (void)hear(&c, id, "ADMITTED");
    until(&script->temp_waiting, waiting + 1);
    uint64_t asked = ask(&c, "COMPACT");
    refused(&c, ask(&c, "COMPACT"), "APP", "BUSY");
    type(&c, "two ");
    gate(&script->hold_temp, 0);
    (void)hear(&c, id, "SAVED");
    (void)hear(&c, asked, "COMPACTED");
    CHECK(file_is(a, "one |", 5) && dirty(&c, o));
    gate(&script->no_room, 1);
    type(&c, "three ");
    CHECK_JOURNAL(&c, o, "MEMORY");
    refused(&c, ask(&c, "COMPACT"), "JOURNAL", "SUPERSEDED");
    no_faults();
    later(INTERVAL);
    becomes(&c, o, "HEALTHY");
    compacts(&c);
    client_restart(&c);
    text_is(&c, only(&c, a), "one two three |");
    client_quit(&c);
}

int main(int argc, char **argv)
{
    static const struct { const char *name; void (*run)(void); } tests[] = {
        { "disk_full", disk_full }, { "killed", killed }, { "refused_by_both", refused_by_both },
        { "quits", quits }, { "closed_in_memory", closed_in_memory }, { "unreadable", unreadable },
        { "full_at_start", full_at_start }, { "no_lock", no_lock }, { "save_and_move", save_and_move },
        { "no_return_in_save", no_return_in_save }, { "waits_longer", waits_longer },
        { "draft_needs_file", draft_needs_file }, { "compact", compact },
        { "compact_without_file", compact_without_file }, { "compact_when", compact_when },
    };
    app_script_map();
    for (size_t i = 0; i < sizeof tests / sizeof *tests; i++) {
        if (argc > 1 && strcmp(argv[1], tests[i].name) != 0) continue;
        (void)fprintf(stderr, "%s\n", tests[i].name);
        no_faults();
        tests[i].run();
    }
    return 0;
}
