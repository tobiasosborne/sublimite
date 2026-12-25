#include "app/app_alone.h"

#include <string.h>

#include "app/private.h"

/* An empty file that stays: removing it would let two starts lock two files
 * of one name. Its name must not end in .journal, which names images. */
static os_err lock_open(os_file *out, const os_dir *dir, const char *image)
{
    static const char tail[] = ".lock";
    char name[OS_NAME_MAX];
    const char *dot = strrchr(image, '.');
    size_t n = dot && dot != image ? (size_t)(dot - image) : strlen(image);
    if (n + sizeof tail > sizeof name) return OS_E_NAMETOOLONG;
    memcpy(name, image, n);
    memcpy(name + n, tail, sizeof tail);
    return os_file_open_at(out, dir, name, OS_OPEN_RDWR | OS_OPEN_CREATE | OS_OPEN_NOFOLLOW);
}

/* ipc's endpoints are one for each user and display name. The lock's inode in
 * that place makes it one for each journal, so that an editor with a data
 * directory of its own never answers for another one. (P) ipc's leaf of 64
 * bytes holds 16 of them: 96 bits, six each, are the inode and a Linux
 * device number. */
#define ENDPOINT_CHARS 16u
static os_err endpoint_of(const os_file *lock, char out[ENDPOINT_CHARS + 1u])
{
    os_stat st;
    os_err err = os_file_stat(lock, &st);
    if (err != OS_OK) return err;
    uint64_t high = st.id.index[0] >> 16, low = (st.id.index[0] & 0xffffu) << 32 | (st.id.volume & 0xffffffffu);
    for (unsigned i = 0; i < 8; i++) {
        out[i] = (char)('0' + (high >> (42u - 6u * i) & 63u));
        out[8u + i] = (char)('0' + (low >> (42u - 6u * i) & 63u));
    }
    out[ENDPOINT_CHARS] = 0;
    return OS_OK;
}

app_result app_alone_claim(app *a)
{
    os_err err = lock_open(&a->lock, &a->journal_dir, a->journal_name);
    if (err == OS_OK) err = os_file_try_lock(&a->lock, OS_LOCK_EXCLUSIVE);
    if (err == OS_E_BUSY) return app_refuse_app(APP_ERR_LOCKED);
    return err == OS_OK ? app_ok() : app_refuse(APP_ORIGIN_OS, (int)err);
}

void app_alone_listen(app *a)
{
    char endpoint[ENDPOINT_CHARS + 1u];
    /* Without an endpoint a second start says that nobody answers. */
    if (endpoint_of(&a->lock, endpoint) != OS_OK ||
        ipc_server_init_display(&a->ipc, NULL, endpoint) != IPC_OK) return;
    if (os_waitset_add(&a->wait, ipc_server_fd(&a->ipc), OS_WAIT_IN, TAG_IPC) == OS_OK) a->listening = true;
    else ipc_server_fini(&a->ipc);
}

static ipc_result asked(const ipc_request *r, ipc_token token, void *ctx)
{
    app *a = ctx;
    (void)token;
    a->moved = true;
    if (a->window) app_window_raise(a->window);
    for (size_t i = 0; i < r->count; i++) {
        const char *path = r->paths[i].path;
        if (!os_path_is_absolute(path) || strlen(path) >= OS_PATH_MAX) return IPC_INVALID;
        if (app_buffers_hand(a, path).status != APP_OK) return IPC_LIMIT;
    }
    return IPC_OK;
}

void app_alone_answer(app *a)
{
    if (a->listening) (void)ipc_server_drain(&a->ipc, asked, a);
}

void app_alone_deaf(app *a)
{
    if (!a->listening) return;
    a->listening = false;
    os_waitset_remove(&a->wait, ipc_server_fd(&a->ipc));
    ipc_server_fini(&a->ipc);
}

/* ---- the second start ----------------------------------------------------- */

static ipc_result send_to(const char *endpoint, const char *path, int timeout_ms)
{
    char cwd[OS_PATH_MAX], full[OS_PATH_MAX];
    ipc_request r = { .cwd = cwd };
    if (os_cwd(cwd, sizeof cwd) != OS_OK) return IPC_LIMIT;
    if (path) {
        size_t n = os_path_is_absolute(path) ? 0 : strlen(cwd), k = strlen(path);
        if (n + 1u + k + 1u > sizeof full) return IPC_LIMIT;
        memcpy(full, cwd, n);
        if (n) full[n++] = '/';
        memcpy(full + n, path, k + 1u);
        r.paths[0] = (ipc_path){ full, 1, 1 };
        r.count = 1;
    }
    return ipc_client_send_display(NULL, endpoint, &r, timeout_ms);
}

app_result app_hand_over(const char *journal_path, const char *path, int timeout_ms)
{
    char dir[OS_PATH_MAX], endpoint[ENDPOINT_CHARS + 1u];
    const char *slash = strrchr(journal_path, '/');
    os_dir d = OS_DIR_INIT;
    os_file lock = OS_FILE_INIT;
    ASSERT(slash != NULL && (size_t)(slash - journal_path) < sizeof dir);   /* app_create took it */
    memcpy(dir, journal_path, (size_t)(slash - journal_path));
    dir[slash - journal_path] = 0;
    os_err err = os_dir_open(&d, dir);
    if (err == OS_OK) err = lock_open(&lock, &d, slash + 1);
    if (err == OS_OK) err = endpoint_of(&lock, endpoint);
    os_file_close(&lock);
    os_dir_close(&d);
    if (err != OS_OK) return app_refuse(APP_ORIGIN_OS, (int)err);
    switch (send_to(endpoint, path, timeout_ms)) {
    case IPC_OK: return app_ok();
    case IPC_LIMIT: return app_refuse(APP_ORIGIN_OS, OS_E_NAMETOOLONG);
    case IPC_INVALID:       /* no safe runtime directory: nobody listens there */
    case IPC_EXISTS:
    case IPC_IO:
    case IPC_PROTOCOL:
    case IPC_TIMEOUT:
    case IPC_BUSY:
    case IPC_REJECTED: break;
    }
    return app_wait();
}
