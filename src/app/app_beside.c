/* A recovered text whose file is another version now: is the file what the
 * text says, and where can the text go that no file has to give way
 * (docs/decisions/v2-0fv.34.md, Recovery). Both on a worker. */
#include "app/private.h"

#include <string.h>

/* (G) One read of a file that is compared. */
#define COMPARE_CHUNK 65536u

/* The version by what a rewriting changes. ctime alone tells of a mode or a
 * link too, and then the file is the recorded one, as for recovery itself. */
static bool recorded(const file_expectation *was, const file_expectation *now)
{
    return was->presence == now->presence &&
           (was->presence == FILE_ABSENT ||
            (os_identity_equal(&was->stat.id, &now->stat.id) && was->stat.size == now->stat.size &&
             was->stat.mtime_ns == now->stat.mtime_ns));
}

/* OS_OK and true: every byte of f is the text's. */
static os_err same_bytes(os_file *f, const piece_view *text, bool *same)
{
    uint8_t chunk[COMPARE_CHUNK];
    piece_iter it;
    piece_iter_init(&it, text, 0);
    const uint8_t *p = NULL;
    size_t run = 0;
    uint64_t at = 0;
    *same = false;
    for (;;) {
        size_t got = 0;
        os_err err = os_file_pread(f, chunk, sizeof chunk, at, &got);
        if (err != OS_OK) return err;
        if (!got) break;
        at += got;
        for (size_t done = 0; done < got;) {
            if (!run && !(run = piece_iter_next(&it, &p))) return OS_OK;    /* the file is longer */
            size_t k = run < got - done ? run : got - done;
            if (memcmp(chunk + done, p, k) != 0) return OS_OK;
            done += k;
            p += k;
            run -= k;
        }
    }
    *same = !run && !piece_iter_next(&it, &p);
    return OS_OK;
}

static compare_result compare(const app_compare *c)
{
    const piece_view *text = piece_snapshot_view(c->text);
    file_expectation now, then;
    os_dir dir = OS_DIR_INIT;
    os_file f = OS_FILE_INIT;
    os_err err;
    char parent[OS_PATH_MAX];
    if (file_expectation_observe_path(c->path, &now, &err) != FILE_OK) return COMPARE_NONE;
    if (now.presence == FILE_ABSENT || recorded(&c->was, &now) || now.stat.kind != OS_KIND_FILE) return COMPARE_NONE;
    if (now.stat.size != piece_length(text)) return COMPARE_OTHER;
    const char *leaf = strrchr(c->path, '/') + 1;       /* a target is canonical */
    memcpy(parent, c->path, (size_t)(leaf - c->path));
    parent[leaf - c->path] = 0;
    bool same = false;
    err = os_dir_open(&dir, parent);
    if (err == OS_OK) err = os_file_open_at(&f, &dir, leaf, OS_OPEN_READ | OS_OPEN_NONBLOCK | OS_OPEN_NOFOLLOW);
    if (err == OS_OK) err = same_bytes(&f, text, &same);
    /* What was read is the version at the name, and it stood still. */
    if (same) same = file_expectation_observe_fd(&f, &then, &err) == FILE_OK &&
                     file_expectation_diff(&now, &then) == FILE_CHG_NONE;
    const piece_backing *mapped = piece_view_backing(text);
    if (same && mapped) same = file_backing_validate(NULL, mapped);
    os_file_close(&f);
    os_dir_close(&dir);
    if (err != OS_OK) return COMPARE_NONE;
    return same ? COMPARE_EQUAL : COMPARE_OTHER;
}

static void compare_run(work_ctx *w)
{
    app_compare *c = w->arg;
    c->got = compare(c);
}

bool app_compare_step(app_buffer *b, compare_result *out)
{
    app *a = b->a;
    app_compare *c = &a->comparing;
    if (c->b && c->b != b) return false;
    if (!c->b) {
        if (piece_snapshot_take(b->tree, &c->text) != PIECE_OK) {
            *out = COMPARE_NONE;
            return true;
        }
        c->b = b;
        c->was = b->binding.expectation;
        memcpy(c->path, b->binding.path, sizeof c->path);
    }
    if (!c->handle.epoch) {
        c->handle = work_submit(a->pool, (work_job){ .fn = compare_run, .arg = c, .cls = WORK_BULK });
        return false;
    }
    if (!app_compare_retire(b)) return false;
    *out = c->got;
    return true;
}

bool app_compare_retire(app_buffer *b)
{
    app_compare *c = &b->a->comparing;
    if (c->b != b) return true;
    if (c->handle.epoch && !work_handle_finished(b->a->pool, c->handle)) return false;
    piece_snapshot_release(c->text);
    c->text = NULL;
    c->handle = (work_handle){ 0 };
    c->b = NULL;
    b->a->moved = true;
    return true;
}

/* ---- a name of its own ---------------------------------------------------- */

/* path's leaf, cut between characters until the tail fits behind it. */
static bool name_with(char out[OS_PATH_MAX], const char *path, const char *tail)
{
    size_t dir = (size_t)(strrchr(path, '/') + 1 - path), leaf = strlen(path) - dir, k = strlen(tail);
    size_t room = OS_PATH_MAX - dir < OS_NAME_MAX ? OS_PATH_MAX - dir : OS_NAME_MAX;
    if (room < k + 2u) return false;
    if (leaf > room - k - 1u) {
        leaf = room - k - 1u;
        while (leaf && ((unsigned char)path[dir + leaf] & 0xc0u) == 0x80u) leaf--;
        if (!leaf) return false;
    }
    memcpy(out, path, dir + leaf);
    memcpy(out + dir + leaf, tail, k + 1u);
    return true;
}

int app_beside_name(const char *path, char out[OS_PATH_MAX], file_expectation *is, os_err *err)
{
    static const char word[] = ".recovered";
    char tail[sizeof word + 21];        /* (P) '-' and ceil(log10(2^64)) digits */
    memcpy(tail, word, sizeof word);
    for (uint64_t n = 2;; n++) {
        if (!name_with(out, path, tail)) {
            *err = OS_E_NAMETOOLONG;
            return FILE_ERR_IO;
        }
        int rc = file_expectation_observe_path(out, is, err);
        if (rc != FILE_OK || is->presence == FILE_ABSENT) return rc;
        char digit[20];
        size_t k = sizeof digit, at = sizeof word - 1u;
        for (uint64_t v = n; v; v /= 10u) digit[--k] = (char)('0' + v % 10u);
        tail[at++] = '-';
        memcpy(tail + at, digit + k, sizeof digit - k);
        tail[at + sizeof digit - k] = 0;
    }
}
