#include "plat/plat_owner.h"
#include "base/base.h"
#include <math.h>
#include <stdatomic.h>
#include <string.h>

enum { PLAT_COMMAND_CAP = PLAT_MARK + 1 };
typedef enum { PLAT_STARTING, PLAT_RUNNING, PLAT_STOPPING, PLAT_RETIRED } plat_phase;
typedef enum { PLAT_SOCKET_ABSENT, PLAT_SOCKET_OPEN, PLAT_SOCKET_ABORTED, PLAT_SOCKET_DISCONNECTING } plat_socket_state;
#define PLAT_CLOSE_NS UINT64_C(1000000000) /* G: signed PE2 exit handoff. */
typedef struct { bool latched; plat_event ready; } plat_terminal;
struct plat_native_binding { plat *instance; };

struct plat {
    base_arena arena;
    os_mutex lock;
    os_wake owner, ordered, reply;
    os_thread thread;
    plat_startup cfg;
    plat_dispatch dispatch;
    plat_result setup;
    plat_phase phase;
    plat_socket_state socket_state;
    int socket_fd;
    uint64_t close_deadline;
    plat_native_target target;
    plat_native_binding binding;
    bool leased;
    uint64_t incarnation, seq;
    plat_geometry geometry;
    plat_event queue[PLAT_ORDINARY_CAP], paused;
    uint32_t head, count;
    plat_terminal close, lost;
    plat_command commands[PLAT_COMMAND_CAP];
    plat_window_op order[PLAT_COMMAND_CAP];
    unsigned command_count, command_mask;
};

_Static_assert(sizeof(plat_event) <= 128, "signed envelope size");
static _Atomic uint64_t plat_incarnations;

static uint64_t next_incarnation(void)
{
    uint64_t n = atomic_load_explicit(&plat_incarnations, memory_order_relaxed);
    while (n < UINT64_MAX)
        if (atomic_compare_exchange_weak_explicit(&plat_incarnations, &n, n + 1,
                memory_order_relaxed, memory_order_relaxed)) return n + 1;
    return 0;
}

static void dispatch_main(void *arg)
{
    plat *p = arg;
    p->dispatch(p, &p->cfg);
    os_mutex_lock(&p->lock);
    p->phase = PLAT_RETIRED;
    os_mutex_unlock(&p->lock);
    os_wake_signal(&p->reply);
}

plat_result plat_start(plat **out, const plat_startup *cfg, plat_dispatch dispatch)
{
    size_t display_len = strlen(cfg->display) + 1, title_len = strlen(cfg->title) + 1;
    if (display_len > SIZE_MAX - sizeof(plat) || title_len > SIZE_MAX - sizeof(plat) - display_len)
        return plat_x11_result(PLAT_CAPACITY, 0);
    uint64_t incarnation = next_incarnation();
    if (!incarnation) return plat_x11_result(PLAT_CAPACITY, 0);
    base_arena arena;
    if (base_arena_init(&arena, sizeof(plat) + display_len + title_len) != 0)
        return plat_x11_result(PLAT_CAPACITY, 0);
    plat *p = base_arena_alloc(&arena, sizeof *p, _Alignof(plat));
    char *display = base_arena_alloc(&arena, display_len, 1);
    char *title = base_arena_alloc(&arena, title_len, 1);
    ASSERT(p && display && title);
    memcpy(display, cfg->display, display_len);
    memcpy(title, cfg->title, title_len);
    *p = (plat){.arena = arena, .owner.fd = -1, .ordered.fd = -1, .reply.fd = -1,
        .cfg = {display, title, cfg->width, cfg->height}, .dispatch = dispatch, .incarnation = incarnation};
    plat_result r = plat_x11_result(PLAT_IO, 0);
    os_waitset wait = OS_WAITSET_INIT;
    if (os_mutex_init(&p->lock) != OS_OK) goto arena;
    if (os_wake_init(&p->owner) != OS_OK || os_wake_init(&p->ordered) != OS_OK ||
        os_wake_init(&p->reply) != OS_OK || os_waitset_init(&wait) != OS_OK ||
        os_waitset_add(&wait, os_wake_fd(&p->reply), OS_WAIT_IN, 1) != OS_OK ||
        os_thread_start(&p->thread, dispatch_main, p) != OS_OK) goto cleanup;

    for (;;) {
        os_wake_drain(&p->reply);
        os_mutex_lock(&p->lock);
        plat_phase phase = p->phase;
        r = p->setup;
        os_mutex_unlock(&p->lock);
        if (phase != PLAT_STARTING) break;
        os_wait_event ev;
        size_t n;
        if (os_waitset_wait(&wait, OS_DEADLINE_NEVER, &ev, 1, &n) != OS_OK) {
            os_mutex_lock(&p->lock);
            if (p->phase != PLAT_RETIRED) p->phase = PLAT_STOPPING;
            os_mutex_unlock(&p->lock);
            os_wake_signal(&p->owner);
            r = plat_x11_result(PLAT_IO, 0);
            break;
        }
    }
    if (r.code == PLAT_OK) {
        os_waitset_close(&wait);
        *out = p;
        return r;
    }
    (void)os_thread_join(&p->thread);
cleanup:
    os_waitset_close(&wait);
    os_wake_close(&p->reply);
    os_wake_close(&p->ordered);
    os_wake_close(&p->owner);
    os_mutex_destroy(&p->lock);
arena:
    base_arena_free(&arena);
    return r;
}

void plat_owner_started(plat *p, plat_result result, const plat_native_target *target)
{
    os_mutex_lock(&p->lock);
    p->setup = result;
    if (result.code == PLAT_OK && p->phase == PLAT_STARTING) {
        p->target = *target;
        p->target.u.x11.display_name = p->cfg.display;
        p->phase = PLAT_RUNNING;
    }
    os_mutex_unlock(&p->lock);
    if (result.code == PLAT_OK) os_wake_signal(&p->reply);
}

const os_wake *plat_owner_wake(const plat *p) { return &p->owner; }

void plat_owner_set_socket(plat *p, int fd)
{
    os_mutex_lock(&p->lock);
    ASSERT(p->socket_state == PLAT_SOCKET_ABSENT);
    p->socket_fd = fd;
    p->socket_state = PLAT_SOCKET_OPEN;
    os_mutex_unlock(&p->lock);
}

void plat_owner_disconnect(plat *p)
{
    os_mutex_lock(&p->lock);
    p->socket_state = PLAT_SOCKET_DISCONNECTING;
    p->socket_fd = -1;
    os_mutex_unlock(&p->lock);
}

bool plat_owner_stopping(plat *p)
{
    os_mutex_lock(&p->lock);
    bool stopping = p->phase == PLAT_STOPPING;
    os_mutex_unlock(&p->lock);
    return stopping;
}

bool plat_owner_leased(plat *p)
{
    os_mutex_lock(&p->lock);
    bool held = p->leased;
    os_mutex_unlock(&p->lock);
    return held;
}

bool plat_owner_space(plat *p)
{
    os_mutex_lock(&p->lock);
    bool space = p->count < PLAT_ORDINARY_CAP;
    os_mutex_unlock(&p->lock);
    return space;
}

static unsigned queue_tail(const plat *p)
{
    return (p->head + p->count) % PLAT_ORDINARY_CAP;
}

void plat_owner_event(plat *p, plat_event event)
{
    os_mutex_lock(&p->lock);
    plat_terminal *terminal = event.kind == PLAT_EV_CLOSE ? &p->close :
                              event.kind == PLAT_EV_LOST ? &p->lost : NULL;
    if ((terminal && terminal->latched) || p->seq == UINT64_MAX ||
        (event.kind == PLAT_EV_SURFACE && p->geometry.serial == UINT64_MAX)) {
        if (p->seq == UINT64_MAX || (event.kind == PLAT_EV_SURFACE && p->geometry.serial == UINT64_MAX))
            p->phase = PLAT_STOPPING;
        os_mutex_unlock(&p->lock);
        return;
    }
    if (event.kind == PLAT_EV_SURFACE) {
        p->geometry.incarnation = p->incarnation;
        p->geometry.serial++;
        event.u.surface.id = p->geometry;
    }
    bool notify = !p->count && !p->close.ready.seq && !p->lost.ready.seq;
    event.geometry = p->geometry;
    event.seq = ++p->seq;
    if (terminal) {
        terminal->ready = event;
        terminal->latched = true;
    } else if (p->count < PLAT_ORDINARY_CAP) {
        p->queue[queue_tail(p)] = event;
        p->count++;
    } else {
        ASSERT(!p->paused.seq);
        p->paused = event;
    }
    os_mutex_unlock(&p->lock);
    if (notify) os_wake_signal(&p->ordered);
}

int plat_ready_fd(plat *p, plat_interest interest)
{
    if (!p) return -1;
    switch (interest) {
    case PLAT_ORDERED_READY: return os_wake_fd(&p->ordered);
    case PLAT_REPLY_READY: return os_wake_fd(&p->reply);
    }
    return -1;
}

plat_result plat_poll(plat *p, plat_event *out)
{
    if (!p || !out) return plat_x11_result(PLAT_INVALID, 0);
    os_wake_drain(&p->ordered);
    os_mutex_lock(&p->lock);
    plat_event *head = p->count ? &p->queue[p->head] : NULL;
    plat_event *next = head;
    if (p->close.ready.seq && (!next || p->close.ready.seq < next->seq)) next = &p->close.ready;
    if (p->lost.ready.seq && (!next || p->lost.ready.seq < next->seq)) next = &p->lost.ready;
    bool space = false;
    if (next) {
        *out = *next;
        if (next == head) {
            space = p->count == PLAT_ORDINARY_CAP;
            p->head = (p->head + 1) % PLAT_ORDINARY_CAP;
            p->count--;
            if (p->paused.seq) {
                p->queue[queue_tail(p)] = p->paused;
                p->paused.seq = 0;
                p->count++;
                space = false;
            }
        } else {
            /* A close can be refused: a press after this read asks again. */
            if (next == &p->close.ready) p->close.latched = false;
            next->seq = 0;
        }
    }
    bool more = p->count || p->close.ready.seq || p->lost.ready.seq;
    os_mutex_unlock(&p->lock);
    if (more) os_wake_signal(&p->ordered);
    if (space) os_wake_signal(&p->owner);
    return plat_x11_result(next ? PLAT_OK : PLAT_EMPTY, 0);
}

plat_result plat_poll_reply(plat *p, plat_transfer *out)
{
    if (!p || !out) return plat_x11_result(PLAT_INVALID, 0);
    os_wake_drain(&p->reply);
    return plat_x11_result(PLAT_EMPTY, 0);
}

plat_result plat_window(plat *p, const plat_window_cmd *cmd)
{
    if (!p || !cmd || (unsigned)cmd->op >= PLAT_COMMAND_CAP) return plat_x11_result(PLAT_INVALID, 0);
    if (cmd->op == PLAT_CURSOR && (unsigned)cmd->u.cursor > PLAT_CURSOR_TEXT)
        return plat_x11_result(PLAT_INVALID, 0);
    plat_command value = {.cmd = *cmd};
    if (cmd->op == PLAT_ACTIVATE) {
        const char *token = cmd->u.activation.token, *startup = cmd->u.activation.startup_id;
        size_t nt = token ? strnlen(token, sizeof value.token) : 0;
        size_t ns = startup ? strnlen(startup, sizeof value.startup_id) : 0;
        if (nt == sizeof value.token || ns == sizeof value.startup_id) return plat_x11_result(PLAT_CAPACITY, 0);
        if (nt) memcpy(value.token, token, nt);
        if (ns) memcpy(value.startup_id, startup, ns);
        value.cmd.u.activation.token = NULL;
        value.cmd.u.activation.startup_id = NULL;
    }
    if (cmd->op == PLAT_TITLE) {
        size_t n = cmd->u.title ? strnlen(cmd->u.title, sizeof value.token) : 0;
        if (!n) return plat_x11_result(PLAT_INVALID, 0);
        if (n == sizeof value.token) return plat_x11_result(PLAT_CAPACITY, 0);
        memcpy(value.token, cmd->u.title, n);
        value.cmd.u.title = NULL;
    }
    if (cmd->op == PLAT_MARK && !cmd->u.mark) return plat_x11_result(PLAT_INVALID, 0);
    unsigned bit = 1u << (unsigned)cmd->op;
    os_mutex_lock(&p->lock);
    plat_code code = PLAT_OK;
    if (p->phase != PLAT_RUNNING || p->lost.latched) code = PLAT_STOPPED;
    else if (p->command_mask & bit) code = PLAT_BUSY;
    else {
        p->command_mask |= bit;
        p->commands[cmd->op] = value;
        p->order[p->command_count++] = cmd->op;
    }
    os_mutex_unlock(&p->lock);
    if (code == PLAT_OK) os_wake_signal(&p->owner);
    return plat_x11_result(code, 0);
}

bool plat_owner_command(plat *p, plat_command *out)
{
    os_mutex_lock(&p->lock);
    bool have = p->phase == PLAT_RUNNING && p->command_count > 0;
    if (have) {
        plat_window_op op = p->order[0];
        *out = p->commands[op];
        p->command_count--;
        memmove(p->order, p->order + 1, p->command_count * sizeof p->order[0]);
    }
    os_mutex_unlock(&p->lock);
    return have;
}

void plat_owner_command_done(plat *p, plat_window_op op)
{
    os_mutex_lock(&p->lock);
    p->command_mask &= ~(1u << (unsigned)op);
    os_mutex_unlock(&p->lock);
}

plat_result plat_close(plat **inout)
{
    if (!inout) return plat_x11_result(PLAT_INVALID, 0);
    plat *p = *inout;
    if (!p) return plat_x11_result(PLAT_OK, 0);
    os_wake_drain(&p->reply);
    os_mutex_lock(&p->lock);
    plat_phase phase = p->phase;
    if (phase == PLAT_RUNNING) p->phase = PLAT_STOPPING;
    if (phase != PLAT_RETIRED) {
        uint64_t now = os_now_ns();
        if (!p->close_deadline) {
            p->close_deadline = now > UINT64_MAX - PLAT_CLOSE_NS ? UINT64_MAX : now + PLAT_CLOSE_NS;
        } else if (now >= p->close_deadline && p->socket_state == PLAT_SOCKET_OPEN) {
            p->socket_state = PLAT_SOCKET_ABORTED;
            /* Keep the descriptor pinned until shutdown returns. The
             * connection owner withdraws it under this same lock. */
            os_socket_abort(p->socket_fd);
        }
    }
    os_mutex_unlock(&p->lock);
    if (phase != PLAT_RETIRED) {
        if (phase == PLAT_RUNNING) os_wake_signal(&p->owner);
        return plat_x11_result(PLAT_BUSY, 0);
    }
    if (os_thread_join(&p->thread) != OS_OK) return plat_x11_result(PLAT_IO, 0);
    os_wake_close(&p->reply);
    os_wake_close(&p->ordered);
    os_wake_close(&p->owner);
    os_mutex_destroy(&p->lock);
    base_arena arena = p->arena;
    base_arena_free(&arena);
    *inout = NULL;
    return plat_x11_result(PLAT_OK, 0);
}

plat_result plat_native_bind(plat *p, plat_native_path path, plat_geometry g, plat_native_binding **out)
{
    if (!p || !out || *out) return plat_x11_result(PLAT_INVALID, 0);
    if (path != PLAT_NATIVE_XSHM && path != PLAT_NATIVE_GL33) return plat_x11_result(PLAT_UNSUPPORTED, 0);
    os_mutex_lock(&p->lock);
    plat_code code = PLAT_OK;
    if (p->phase != PLAT_RUNNING || p->lost.latched) code = PLAT_STOPPED;
    else if (g.incarnation != p->geometry.incarnation || g.serial != p->geometry.serial) code = PLAT_STALE;
    else if (p->leased) code = PLAT_BUSY;
    else {
        p->binding.instance = p;
        p->leased = true;
        *out = &p->binding;
    }
    os_mutex_unlock(&p->lock);
    return plat_x11_result(code, 0);
}

plat_result plat_native_target_get(plat_native_binding *b, plat_native_target *out)
{
    if (!b || !out) return plat_x11_result(PLAT_INVALID, 0);
    *out = b->instance->target;
    return plat_x11_result(PLAT_OK, 0);
}

plat_result plat_native_unbind(plat_native_binding **inout)
{
    if (!inout) return plat_x11_result(PLAT_INVALID, 0);
    if (*inout) {
        plat *p = (*inout)->instance;
        *inout = NULL;
        os_mutex_lock(&p->lock);
        p->leased = false;
        os_wake_signal(&p->owner);
        os_mutex_unlock(&p->lock);
    }
    return plat_x11_result(PLAT_OK, 0);
}

plat_result plat_native_arm(plat_native_binding *b, plat_frame_key k, plat_geometry g)
{
    (void)b; (void)k; (void)g;
    return plat_x11_result(PLAT_UNSUPPORTED, 0);
}

int plat_native_ready_fd(const plat_native_binding *b) { (void)b; return -1; }

plat_result plat_native_poll(plat_native_binding *b, plat_notice *out)
{
    (void)b; (void)out;
    return plat_x11_result(PLAT_UNSUPPORTED, 0);
}

void plat_native_cancel(plat_native_binding *b, plat_frame_key k) { (void)b; (void)k; }

uint32_t plat_em_px(double points, double dpi, uint32_t max_px)
{
    if (!max_px || !isfinite(points) || !isfinite(dpi) || points <= 0 || dpi <= 0) return 0;
    double em = points * (dpi / 72.0);
    if (em >= max_px) return max_px;
    if (em < 1.0) return 1;
    return (uint32_t)(em + 0.5);
}

plat_result plat_buf_new(plat *p, size_t len, plat_transfer_buf **out, uint8_t **writable)
{
    (void)p; (void)len; (void)out; (void)writable;
    return plat_x11_result(PLAT_UNSUPPORTED, 0);
}

const uint8_t *plat_buf_bytes(const plat_transfer_buf *buf, size_t *len)
{
    (void)buf; (void)len;
    return NULL;
}

void plat_buf_release(plat_transfer_buf **buf) { (void)buf; }

plat_result plat_clip_set(plat *p, plat_selection which, plat_transfer_buf **inout, uint64_t *id)
{
    (void)p; (void)which; (void)inout; (void)id;
    return plat_x11_result(PLAT_UNSUPPORTED, 0);
}

plat_result plat_clip_request(plat *p, plat_selection which, uint64_t *id)
{
    (void)p; (void)which; (void)id;
    return plat_x11_result(PLAT_UNSUPPORTED, 0);
}

plat_result plat_cancel(plat *p, uint64_t id)
{
    (void)p; (void)id;
    return plat_x11_result(PLAT_UNSUPPORTED, 0);
}
