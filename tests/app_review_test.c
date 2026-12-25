/* The reviewer's cases for v2-0fv.34 (docs/reviews/step2-app-recovery-landing-opus.md): a save that went to
 * the disk without the journal, and what a kill leaves after it. The oracle is the text that the stream was
 * told of. */
#include "journal/journal.h"
#include "support/app_session_rig.h"

enum { BIG = 200000 };
static char big[BIG + 1];
static void fill(void)
{
    for (int i = 0; i < BIG; i++) big[i] = i % 80 == 79 ? '\n' : (char)('a' + i % 26);
}

/* The journal's disk refuses one record and all behind it, the save goes to the file directly, and then
 * there is room again. */
static void direct(client *c, uint64_t o)
{
    quiet();
    gate(&script->torn_appends, 1000000);
    uint64_t held = ask(c, "SWITCH %u", o);
    (void)hear(c, ask(c, "SAVE"), "SAVED");
    gate(&script->torn_appends, 0);
    uint64_t poke = ask(c, "STATUS %u", o);
    for (int left = 2; left; left--) {
        reply r;
        CHECK(hear_within(c, &r, CLIENT_PATIENCE_MS) && (r.id == held || r.id == poke));
        reply_free(&r);
    }
    quiet();
}

/* What the user has after an undo is unsaved text and has to come back. */
static void undo_after_direct(void)
{
    client c;
    client_paths(&c, "undo-direct");
    const char *a = client_file(&c, "a.txt");
    file_put(a, "alpha\n", 6);
    client_start(&c);
    uint64_t o = open_path(&c, a);
    (void)hear(&c, ask(&c, "DELETE %u %u", (uint64_t)0, (uint64_t)5), "APPLY");
    direct(&c, o);
    CHECK(file_is(a, "\n", 1) && !dirty(&c, o));
    (void)hear(&c, ask(&c, "UNDO"), "APPLY");
    text_is(&c, o, "alpha\n");
    CHECK(dirty(&c, o));
    quiet();
    client_restart(&c);
    o = entry_at(&c, 0).owner;
    text_is(&c, o, "alpha\n");
    CHECK(dirty(&c, o));
    client_kill(&c);
}

/* Text typed behind a direct save of a file over 64 KiB. */
static void typed_after_direct(uint64_t map_from)
{
    client c;
    client_paths(&c, "typed-direct");
    const char *a = client_file(&c, "a.txt");
    fill();
    file_put(a, big, BIG);
    atomic_store(&script->map_from, map_from);
    client_start(&c);
    uint64_t o = open_path(&c, a);
    type(&c, "1");
    direct(&c, o);
    CHECK(!dirty(&c, o));
    type(&c, "2");
    quiet();
    client_restart(&c);
    entry e = entry_at(&c, 0);
    (void)fprintf(stderr, "  %zu entries, the first %s\n", e.count, e.kind);
    CHECK(!strcmp(e.kind, "BOUND"));
    char *want = malloc(BIG + 3);
    CHECK(want);
    memcpy(want, "12", 2);
    memcpy(want + 2, big, BIG);
    read_is(&c, e.owner, want, BIG + 2);
    free(want);
    client_kill(&c);
    atomic_store(&script->map_from, 0);
}
static void typed_after_direct_read(void) { typed_after_direct(0); }
static void typed_after_direct_mapped(void) { typed_after_direct(65536); }

/* Two failures: the first behind the rename, the second before a direct save. An undo to the first save's
 * text is unsaved text. */
static void twice(void)
{
    client c;
    client_paths(&c, "twice");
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
    gate(&script->torn_appends, 1000000);
    gate(&script->hold_rename, 0);
    (void)hear(&c, id, "SAVED");
    gate(&script->torn_appends, 0);
    type(&c, "c");
    direct(&c, o);
    CHECK(file_is(a, "bca", 3) && !dirty(&c, o));
    (void)hear(&c, ask(&c, "UNDO"), "APPLY");
    text_is(&c, o, "ba");
    (void)fprintf(stderr, "  dirty %d\n", dirty(&c, o));
    CHECK(dirty(&c, o));
    id = ask(&c, "SAVE");
    reply r = { 0 };
    do {
        reply_free(&r);
        CHECK(hear_within(&c, &r, CLIENT_PATIENCE_MS) && r.id == id);
        (void)fprintf(stderr, "  %s %s\n", r.kind, r.count > 3 ? r.field[3] : "");
    } while (!strcmp(r.kind, "ADMITTED"));
    CHECK(!strcmp(r.kind, "SAVED") ? file_is(a, "ba", 2) : dirty(&c, o));
    CHECK(file_is(a, "ba", 2));
    reply_free(&r);
    client_kill(&c);
}

int main(int argc, char **argv)
{
    static const struct { const char *name; void (*run)(void); } tests[] = {
        { "undo_after_direct", undo_after_direct }, { "typed_after_direct_read", typed_after_direct_read },
        { "typed_after_direct_mapped", typed_after_direct_mapped }, { "twice", twice },
    };
    app_script_map();
    for (size_t i = 0; i < sizeof tests / sizeof *tests; i++) {
        if (argc > 1 && strcmp(argv[1], tests[i].name) != 0) continue;
        (void)fprintf(stderr, "%s\n", tests[i].name);
        tests[i].run();
    }
    return 0;
}
