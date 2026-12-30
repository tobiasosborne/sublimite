#ifndef TESTS_EDIT_FIXTURE_H
#define TESTS_EDIT_FIXTURE_H

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "edit/edit.h"

#define ECHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #expr); \
    exit(EXIT_FAILURE); \
} } while (0)

typedef struct edit_fixture {
    piece_reserve *reserve;
    piece_tree *tree;
    edit_buffer *edit;
} edit_fixture;

static inline void ef_open(edit_fixture *f, const void *s, size_t n, size_t cap)
{
    ECHECK(piece_reserve_create(&f->reserve) == PIECE_OK);
    ECHECK(piece_open_copy(f->reserve, s, n, &f->tree) == PIECE_OK);
    ECHECK(edit_create(&f->edit, f->tree, cap, NULL) == EDIT_OK);
}

static inline void ef_close(edit_fixture *f)
{
    edit_destroy(f->edit);
    piece_reserve_destroy(f->reserve);
}

/* A mapped ORIGINAL. */
typedef struct edit_map {
    os_file file;
    os_map map;
    os_fault_id fault;
    piece_backing backing;
    size_t owners;
} edit_map;

static inline void em_acquire(void *ctx) { ((edit_map *)ctx)->owners++; }
static inline void em_release(void *ctx) { ((edit_map *)ctx)->owners--; }

static inline void em_map_sparse(edit_map *m, const void *bytes, size_t len, size_t total)
{
    *m = (edit_map){0};
    os_dir dir;
    ECHECK(os_dir_open(&dir, "build") == OS_OK);
    ECHECK(os_file_open_anon(&m->file, &dir) == OS_OK);
    os_dir_close(&dir);
    size_t done;
    ECHECK(os_file_write(&m->file, bytes, len, &done) == OS_OK && done == len);
    if (total != len) ECHECK(os_file_set_size(&m->file, total) == OS_OK);
    ECHECK(os_map_file(&m->map, &m->file, 0, total) == OS_OK);
    ECHECK(os_fault_register(&m->map, &m->fault) == OS_OK);
    m->backing = (piece_backing){m->map.addr, total, m->fault, m, em_acquire, em_release};
}

static inline void em_map(edit_map *m, const void *bytes, size_t len)
{
    em_map_sparse(m, bytes, len, len);
}

static inline void em_edit(edit_fixture *f, edit_map *m, piece_validate_fn validate)
{
    ECHECK(piece_reserve_create(&f->reserve) == PIECE_OK);
    ECHECK(piece_open_mapped(f->reserve, &m->backing, &f->tree) == PIECE_OK);
    ECHECK(edit_create(&f->edit, f->tree, undo_default_cap_bytes(), validate) == EDIT_OK);
}

/* After the buffer has gone. */
static inline void em_unmap(edit_map *m)
{
    ECHECK(m->owners == 0);
    os_fault_retire(m->fault);
    os_unmap(&m->map);
    os_file_close(&m->file);
}

/* The commands, where they must succeed and change the text. The change
 * describes the text that can then be read. */
static inline edit_change ef_done(const edit_buffer *b, edit_result r, edit_change c)
{
    edit_boundary at = edit_read(b);
    uint64_t length = piece_length(piece_snapshot_view(at.snapshot));
    ECHECK(r == EDIT_OK && c.revision && c.revision == at.revision);
    ECHECK(c.off <= length && c.new_len <= length - c.off);
    ECHECK(at.selection.active.cursor <= length && at.selection.active.anchor <= length);
    return c;
}

static inline edit_change ef_key(edit_buffer *b, edit_kind kind, edit_splice s, uint64_t when)
{
    edit_change c;
    edit_result r = edit_replace(b, kind, s, when, &c);
    return ef_done(b, r, c);
}

static inline edit_change ef_plan(edit_buffer *b, const edit_splice *s, size_t n, edit_selection after)
{
    edit_change c;
    edit_result r = edit_apply_plan(b, s, n, after, &c);
    return ef_done(b, r, c);
}

static inline edit_change ef_replay(edit_buffer *b, undo_replay_direction direction)
{
    edit_change c;
    edit_result r = edit_replay(b, direction, &c);
    return ef_done(b, r, c);
}
static inline edit_change ef_undo(edit_buffer *b) { return ef_replay(b, UNDO_REPLAY_UNDO); }
static inline edit_change ef_redo(edit_buffer *b) { return ef_replay(b, UNDO_REPLAY_REDO); }

static inline void ef_text(const edit_buffer *b, const void *want, size_t n)
{
    const uint8_t *s = want;
    const piece_view *view = piece_snapshot_view(edit_read(b).snapshot);
    ECHECK(piece_length(view) == n);
    piece_iter it;
    piece_iter_init(&it, view, 0);
    size_t seen = 0;
    const uint8_t *p;
    size_t k;
    while ((k = piece_iter_next(&it, &p)) != 0) {
        ECHECK(k <= n - seen && memcmp(p, s + seen, k) == 0);
        seen += k;
    }
    ECHECK(seen == n);
}

#endif
