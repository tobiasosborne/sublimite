/* Edit buffers on a named journal, over real files opened by the file module
 * (v2-0fv.31). A restart is journal_recover_fixture.h's. */
#ifndef TESTS_EDIT_NAMED_H
#define TESTS_EDIT_NAMED_H

#include "../journal_recover_fixture.h"
#include "edit_fixture.h"

typedef struct named {
    edit_buffer *edit;
    piece_tree *tree;
    uint64_t owner, source;
    file *f; /* NULL: untitled */
} named;

static inline void named_route(const work_msg *m, void *ud)
{
    file_msg ignored;
    if (!journal_receive(ud, m)) (void)file_msg_decode(m, &ignored);
}

static inline void named_turn(session *s)
{
    (void)work_mailbox_drain(s->r.pool, named_route, s->r.j);
    journal_service(s->r.j);
}

static inline void named_create(session *s, named *b)
{
    edit_options o = {.tree = b->tree, .journal = s->r.j, .buffer_id = b->owner,
                      .history_cap_bytes = undo_default_cap_bytes(), .validate = file_backing_validate,
                      .current_id = 1, .saved_id = 1, .original_generation = b->source};
    REQUIRE(edit_create(&b->edit, &o) == EDIT_OK);
}

static inline void named_untitled(session *s, named *b)
{
    *b = (named){.owner = rig_owner(&s->r)};
    REQUIRE(piece_open_copy(s->reserve, NULL, 0, &b->tree) == PIECE_OK);
    named_create(s, b);
}

/* Mapped whatever its size, declared and named as the buffer's BASE. */
static inline void named_file(session *s, named *b, const char *path)
{
    *b = (named){.owner = rig_owner(&s->r), .f = calloc(1, sizeof *b->f)};
    REQUIRE(b->f && file_open_begin(b->f, s->r.pool, path, &(file_open_opts){.copy_threshold = 1}) == FILE_OK);
    while (!file_open_ready(b->f)) {
        named_turn(s);
        os_sleep_ns(20000);
    }
    REQUIRE(file_open_mode(b->f) == FILE_MODE_MMAP && file_open_tree(b->f, s->reserve, &b->tree) == FILE_OK);
    b->source = submit_open(&s->r, b->owner, path, 1);
    named_create(s, b);
}

static inline void named_close(session *s, named *b)
{
    edit_destroy(b->edit);
    if (b->f) {
        file_close_begin(b->f);
        while (!file_close_ready(b->f)) {
            named_turn(s);
            os_sleep_ns(20000);
        }
        file_close_finish(b->f);
        free(b->f);
    }
    *b = (named){0};
}

/* The host's loop: repairs a gap, gives one opportunity at a time. */
static inline edit_result named_finish(session *s, named *b, edit_result r)
{
    while (r == EDIT_MORE || r == EDIT_SUSPENDED) {
        if (r == EDIT_SUSPENDED) REQUIRE(journal_reconcile(s->r.j) == JOURNAL_OK);
        r = edit_continue(b->edit, 0);
    }
    return r;
}

static inline void named_do(session *s, named *b, edit_result r)
{
    REQUIRE(named_finish(s, b, r) == EDIT_OK);
    ef_submit(b->edit);
}

/* A save of another buffer over the same file, given up; the embargo stays. */
static inline journal_err named_embargo(session *s, uint64_t other, uint64_t source)
{
    journal_capture_info info;
    journal_cutoff *c;
    journal_err e = journal_capture(s->r.j, other, source, 2, &info, &c);
    if (e == JOURNAL_OK) journal_cutoff_release(c);
    return e;
}

#endif
