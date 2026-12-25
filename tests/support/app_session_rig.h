/* What the restart suites share: turns counted, and short questions. */
#ifndef TESTS_APP_SESSION_RIG_H
#define TESTS_APP_SESSION_RIG_H

#include "app_client.h"

app_step_result __real_app_step(app *a);
app_step_result __wrap_app_step(app *a);
app_step_result __wrap_app_step(app *a)
{
    atomic_fetch_add(&app_script_shared->turns, 1);
    app_script_hold(&app_script_shared->hold_turn, &app_script_shared->turn_waiting);
    return __real_app_step(a);
}
#define script app_script_shared

static inline void type(client *c, const char *text) { (void)hear(c, ask(c, "TYPE %s", text), "APPLY"); }
static inline bool dirty(client *c, uint64_t owner) { return num(status(c, owner), ST_DIRTY); }

static inline void quiet(void)
{
    for (uint64_t last = 0, now; (now = atomic_load(&script->turns)) != last; last = now) (void)usleep(50000);
}

static inline void saves(client *c)
{
    uint64_t id = ask(c, "SAVE");
    (void)hear(c, id, "ADMITTED");
    (void)hear(c, id, "SAVED");
}

/* The entry at a place in LIST, from 0; fails when there is none. */
typedef struct entry { uint64_t owner, active; size_t count; char kind[16], path[512]; } entry;
static inline entry entry_at(client *c, size_t place)
{
    entry e = { 0 };
    uint64_t id = ask(c, "LIST");
    for (;;) {
        reply r;
        CHECK(hear_within(c, &r, CLIENT_PATIENCE_MS) && r.id == id);
        bool end = !strcmp(r.kind, "END");
        if (end) e.active = num(&r, 2);
        else if (e.count++ == place) {
            e.owner = num(&r, 2);
            (void)snprintf(e.kind, sizeof e.kind, "%s", r.field[3]);
            (void)snprintf(e.path, sizeof e.path, "%s", r.field[4]);
        }
        reply_free(&r);
        if (end) return e;
    }
}

static inline uint64_t only(client *c, const char *path)
{
    entry e = entry_at(c, 0);
    CHECK(e.count == 1 && !strcmp(e.path, path) && e.active == e.owner);
    return e.owner;
}

static inline bool there(const client *c) { return access(c->journal, F_OK) == 0; }

#endif
