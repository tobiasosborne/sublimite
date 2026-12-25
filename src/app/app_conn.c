#include "app/app_conn.h"

#include <string.h>

os_err app_conn_init(app_conn *c, base_arena *storage, int fd)
{
    *c = (app_conn){ .stream = OS_STREAM_INIT };
    if (fd < 0) {
        c->state = APP_CONN_NONE;
        return OS_OK;
    }
    os_err err = os_stream_adopt(&c->stream, fd);
    if (err != OS_OK) return err;
    c->in = base_arena_alloc(storage, APP_CONN_BUFFER, 1);
    c->out = base_arena_alloc(storage, APP_CONN_BUFFER, 1);
    return c->in && c->out ? OS_OK : OS_E_NOMEM;
}

void app_conn_close(app_conn *c) { os_stream_close(&c->stream); }

static size_t reply_room(const app_conn *c)
{
    return APP_CONN_BUFFER - (c->out_end - c->out_start) - c->out_reserved;
}

static bool admission_space(const app_conn *c)
{
    return c->count < APP_FIFO_CAP && reply_room(c) >= APP_REPLY_CREDITS * APP_REPLY_SMALL;
}

bool app_conn_room(const app_conn *c, size_t n) { return reply_room(c) >= n; }

/* Every frame is decoded where it lies. The bytes move down only when the
 * end is reached and at least half the buffer is free below them: a partial
 * frame that reaches the end then starts in the upper half (P: it is shorter
 * than half), so once the FIFO has drained there is always room. */
static bool compact(app_conn *c)
{
    if (c->in_start == c->in_end) {
        c->in_start = c->in_parsed = c->in_end = 0;
        return true;
    }
    if (c->in_end < APP_CONN_BUFFER) return true;
    size_t down = c->in_start;
    if (down < APP_CONN_BUFFER / 2u) return false;
    memmove(c->in, c->in + down, c->in_end - down);
    c->in_start = 0;
    c->in_parsed -= down;
    c->in_end -= down;
    for (size_t i = 0; i < c->count; i++) {
        app_command *cmd = &c->fifo[(c->head + i) % APP_FIFO_CAP];
        cmd->at -= down;
        cmd->end -= down;
    }
    return true;
}

static void end_input(app_conn *c, app_err why)
{
    c->state = APP_CONN_ENDED;
    c->ended_by = why;
}

static bool decode_ready(app_conn *c, uint64_t now)
{
    bool moved = false;
    while (c->state == APP_CONN_OPEN && admission_space(c)) {
        app_request r;
        size_t used;
        app_err why = APP_ERR_NONE;
        app_decode d = app_stream_decode(c->in + c->in_parsed, c->in_end - c->in_parsed,
                                         c->last_id, &r, &used, &why);
        if (d == APP_DECODE_MORE) break;
        moved = true;
        if (d == APP_DECODE_BROKEN) {
            end_input(c, why);
            break;
        }
        app_command *cmd = &c->fifo[(c->head + c->count++) % APP_FIFO_CAP];
        *cmd = (app_command){ .call = { r.id, APP_REPLY_CREDITS }, .verb = r.verb, .refusal = why,
                              .num = { r.num[0], r.num[1], r.num[2] },
                              .at = (size_t)(r.bytes - c->in), .len = r.len,
                              .end = c->in_parsed + used, .receipt_ns = now };
        c->out_reserved += APP_REPLY_CREDITS * APP_REPLY_SMALL;
        c->in_parsed += used;
        if (r.id > c->last_id) c->last_id = r.id;
    }
    return moved;
}

bool app_conn_read(app_conn *c)
{
    uint64_t now = os_now_ns();
    /* Bytes that waited for admission space come first. */
    bool moved = decode_ready(c, now);
    while (c->state == APP_CONN_OPEN && admission_space(c) && compact(c)) {
        size_t got = 0, room = APP_CONN_BUFFER - c->in_end;
        os_err err = os_stream_read(&c->stream, c->in + c->in_end, room, &got);
        if (err == OS_E_AGAIN) break;
        if (err != OS_OK || got == 0) {
            end_input(c, c->in_parsed == c->in_end ? APP_ERR_NONE : APP_ERR_FRAMING);
            return true;
        }
        c->in_end += got;
        moved |= decode_ready(c, now);
        if (got < room) break;   /* the socket is empty; poll says when not */
    }
    return moved;
}

app_command *app_conn_head(app_conn *c) { return c->count ? &c->fifo[c->head] : NULL; }

const unsigned char *app_conn_bytes(const app_conn *c, const app_command *cmd)
{
    return c->in + cmd->at;
}

void app_conn_pop(app_conn *c)
{
    ASSERT(c->count);
    c->in_start = c->fifo[c->head].end;
    c->head = (c->head + 1u) % APP_FIFO_CAP;
    c->count--;
}

void app_conn_reply(app_conn *c, app_call *call, const app_reply *r)
{
    size_t n = app_reply_size(r);
    if (n <= APP_REPLY_SMALL && call->credits) {
        call->credits--;
        c->out_reserved -= APP_REPLY_SMALL;
    }
    if (c->state == APP_CONN_GONE) return;
    ASSERT(n <= reply_room(c));
    if (APP_CONN_BUFFER - c->out_end < n) {
        memmove(c->out, c->out + c->out_start, c->out_end - c->out_start);
        c->out_end -= c->out_start;
        c->out_start = 0;
    }
    app_reply_encode(r, c->out + c->out_end);
    c->out_end += n;
}

void app_conn_finish(app_conn *c, app_call *call)
{
    c->out_reserved -= call->credits * (size_t)APP_REPLY_SMALL;
    *call = (app_call){ 0 };
}

bool app_conn_flush(app_conn *c)
{
    bool moved = false;
    while (c->state != APP_CONN_GONE && c->out_start < c->out_end) {
        size_t done = 0;
        os_err err = os_stream_write(&c->stream, c->out + c->out_start,
                                     c->out_end - c->out_start, &done);
        if (err == OS_E_AGAIN) break;
        if (err != OS_OK) c->state = APP_CONN_GONE;
        c->out_start += done;
        moved = true;
    }
    if (c->state == APP_CONN_GONE || c->out_start == c->out_end) c->out_start = c->out_end = 0;
    return moved;
}

bool app_conn_drained(const app_conn *c) { return c->out_start == c->out_end; }

unsigned app_conn_interest(const app_conn *c)
{
    unsigned want = 0;
    if (c->state == APP_CONN_OPEN && admission_space(c) &&
        (c->in_end < APP_CONN_BUFFER || c->in_start >= APP_CONN_BUFFER / 2u ||
         c->in_start == c->in_end)) want |= OS_WAIT_IN;
    if (c->state != APP_CONN_GONE && !app_conn_drained(c)) want |= OS_WAIT_OUT;
    return want;
}
