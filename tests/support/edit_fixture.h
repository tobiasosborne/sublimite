#ifndef TESTS_EDIT_FIXTURE_H
#define TESTS_EDIT_FIXTURE_H

#include <stdio.h>
#include <stdlib.h>

#include "edit/edit.h"
#include "edit_journal.h"

#define ECHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #expr); \
    exit(EXIT_FAILURE); \
} } while (0)

typedef struct edit_fixture {
    piece_reserve *reserve;
    piece_tree *tree;
    edit_buffer *edit;
    journal *j;
} edit_fixture;

/* One editor owner and a distinct peer ID for interleaving tests. */
enum { EDIT_TEST_OWNER = 1, EDIT_TEST_PEER = 2 };

static inline void ef_open_as(edit_fixture *f, uint64_t owner, const uint8_t *s, size_t n,
                              size_t cap, journal *j)
{
    f->j = j;
    ECHECK(piece_reserve_create(&f->reserve) == PIECE_OK);
    ECHECK(piece_open_copy(f->reserve, s, n, &f->tree) == PIECE_OK);
    edit_options options = {.tree = f->tree, .journal = j, .buffer_id = owner,
                           .history_cap_bytes = cap, .current_id = 1, .saved_id = 1};
    ECHECK(edit_create(&f->edit, &options) == EDIT_OK);
}

static inline void ef_open(edit_fixture *f, const uint8_t *s, size_t n, size_t cap, journal *j)
{
    ef_open_as(f, EDIT_TEST_OWNER, s, n, cap, j);
}

/* Everything but the journal. */
static inline void ef_release(edit_fixture *f)
{
    edit_destroy(f->edit);
    piece_reserve_destroy(f->reserve);
}

static inline void ef_close(edit_fixture *f)
{
    ef_release(f);
    ej_destroy(f->j);
}

/* A mapped ORIGINAL. The last two members serve a validator that stops
 * trusting the file after a number of accepted frames. */
typedef struct edit_map {
    os_file file;
    os_map map;
    os_fault_id fault;
    piece_backing backing;
    size_t owners;
    journal *j;
    size_t refuse_after_frames;
} edit_map;

static inline void em_acquire(void *ctx) { ((edit_map *)ctx)->owners++; }
static inline void em_release(void *ctx) { ((edit_map *)ctx)->owners--; }

static inline void em_map(edit_map *m, const uint8_t *bytes, size_t len)
{
    *m = (edit_map){.refuse_after_frames = SIZE_MAX};
    os_dir dir;
    ECHECK(os_dir_open(&dir, "build") == OS_OK);
    ECHECK(os_file_open_anon(&m->file, &dir) == OS_OK);
    os_dir_close(&dir);
    size_t done;
    ECHECK(os_file_write(&m->file, bytes, len, &done) == OS_OK && done == len);
    ECHECK(os_map_file(&m->map, &m->file, 0, len) == OS_OK);
    ECHECK(os_fault_register(&m->map, &m->fault) == OS_OK);
    m->backing = (piece_backing){m->map.addr, len, m->fault, m, em_acquire, em_release};
}

static inline void em_edit(edit_fixture *f, edit_map *m, uint64_t generation, journal *j,
                           piece_validate_fn validate)
{
    f->j = m->j = j;
    ECHECK(piece_reserve_create(&f->reserve) == PIECE_OK);
    ECHECK(piece_open_mapped(f->reserve, &m->backing, &f->tree) == PIECE_OK);
    edit_options o = {.tree = f->tree, .journal = j, .buffer_id = EDIT_TEST_OWNER,
                      .history_cap_bytes = undo_default_cap_bytes(), .validate = validate,
                      .ctx = m, .current_id = 1, .saved_id = 1, .original_generation = generation};
    ECHECK(edit_create(&f->edit, &o) == EDIT_OK);
}

static inline void em_open(edit_fixture *f, edit_map *m, const uint8_t *bytes, size_t len,
                           uint64_t generation, journal *j, piece_validate_fn validate)
{
    em_map(m, bytes, len);
    em_edit(f, m, generation, j, validate);
}

/* After the buffer has gone. */
static inline void em_close(edit_map *m)
{
    ECHECK(m->owners == 0);
    os_fault_retire(m->fault);
    os_unmap(&m->map);
    os_file_close(&m->file);
}

static inline edit_result ef_finish(edit_buffer *b, edit_result r)
{
    while (r == EDIT_MORE) r = edit_continue(b, OS_DEADLINE_NEVER);
    return r;
}

static inline edit_change ef_submit(edit_buffer *b)
{
    /* The headless fixture adopts the eligible snapshot before delivering
     * the reply and consuming the change. */
    edit_boundary published;
    ECHECK(edit_read(b, &published) == EDIT_READY);
    uint64_t length = piece_length(piece_snapshot_view(published.snapshot));
    ECHECK(published.selection.active.cursor <= length);
    edit_change change;
    ECHECK(edit_take_change(b, &change) && change.revision == published.revision);
    return change;
}

static inline void ef_text(const edit_buffer *b, const uint8_t *s, size_t n)
{
    edit_boundary published;
    edit_read(b, &published);
    const piece_view *view = piece_snapshot_view(published.snapshot);
    ECHECK(piece_length(view) == n);
    piece_iter it;
    piece_iter_init(&it, view, 0);
    size_t seen = 0;
    const uint8_t *p;
    size_t k;
    while ((k = piece_iter_next(&it, &p)) != 0) {
        ECHECK(k <= n - seen);
        for (size_t i = 0; i < k; i++) ECHECK(p[i] == s[seen + i]);
        seen += k;
    }
    ECHECK(seen == n);
}

#endif
