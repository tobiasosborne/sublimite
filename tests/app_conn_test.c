/* The command connection over a socket pair: byte-at-a-time input, a full
 * FIFO, a peer that does not read, buffer wrap, ends of input. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "app/app_conn.h"

typedef struct rig {
    base_arena arena;
    app_conn c;
    os_stream peer;
} rig;

static void rig_open(rig *r)
{
    os_stream mine;
    ASSERT(base_arena_init(&r->arena, 2u * APP_CONN_BUFFER + 64u) == 0);
    ASSERT(os_stream_pair(&mine, &r->peer) == OS_OK);
    ASSERT(app_conn_init(&r->c, &r->arena, os_stream_fd(&mine)) == OS_OK);
}

static void rig_close(rig *r)
{
    app_conn_close(&r->c);
    os_stream_close(&r->peer);
    base_arena_free(&r->arena);
}

static void send(rig *r, const void *p, size_t n)
{
    size_t done = 0;
    ASSERT(os_stream_write(&r->peer, p, n, &done) == OS_OK && done == n);
}

static void answer(rig *r, const char *kind)
{
    app_command *h = app_conn_head(&r->c);
    ASSERT(h);
    app_reply reply;
    app_reply_begin(&reply, h->call.id, kind);
    app_conn_reply(&r->c, &h->call, &reply);
    app_conn_finish(&r->c, &h->call);
    app_conn_pop(&r->c);
}

static void bytewise(void)
{
    rig r;
    rig_open(&r);
    static const char wire[] = "10:1:1,3:NEW,,18:1:2,4:TYPE,4:ab,c,,10:1:2,3:NEW,,";
    unsigned seen = 0;
    for (size_t i = 0; i < sizeof wire - 1u; i++) {
        send(&r, wire + i, 1);
        if (app_conn_read(&r.c)) seen++;
    }
    ASSERT(seen == 3 && r.c.count == 3 && !app_conn_read(&r.c));
    ASSERT(app_conn_head(&r.c)->verb == APP_NEW);
    answer(&r, "OPENED");
    app_command *t = app_conn_head(&r.c);
    ASSERT(t->verb == APP_TYPE && t->len == 4 && !memcmp(app_conn_bytes(&r.c, t), "ab,c", 4));
    ASSERT(t->receipt_ns != 0 && t->refusal == APP_ERR_NONE);
    answer(&r, "APPLY");
    ASSERT(app_conn_head(&r.c)->refusal == APP_ERR_DUPLICATE_ID);
    answer(&r, "REFUSED");
    ASSERT(r.c.out_reserved == 0 && app_conn_interest(&r.c) == (OS_WAIT_IN | OS_WAIT_OUT));
    ASSERT(app_conn_flush(&r.c) && app_conn_interest(&r.c) == OS_WAIT_IN);
    char got[128];
    size_t n = 0;
    ASSERT(os_stream_read(&r.peer, got, sizeof got, &n) == OS_OK);
    ASSERT(n == 51 && !memcmp(got, "13:1:1,6:OPENED,,12:1:2,5:APPLY,,14:1:2,7:REFUSED,,", 51));
    rig_close(&r);
}

static void full_fifo(void)
{
    rig r;
    rig_open(&r);
    char wire[32];
    for (unsigned id = 1; id <= APP_FIFO_CAP + 3u; id++) {
        int n = snprintf(wire, sizeof wire, "%u:%u,4:UNDO,", id < 10 ? 4u : 5u, id);
        char framed[48];
        n = snprintf(framed, sizeof framed, "%d:%u:%u,4:UNDO,,",
                     (id < 10 ? 4 : 5) + 7, id < 10 ? 1u : 2u, id);
        send(&r, framed, (size_t)n);
    }
    ASSERT(app_conn_read(&r.c) && r.c.count == APP_FIFO_CAP);
    ASSERT(!(app_conn_interest(&r.c) & OS_WAIT_IN) && !app_conn_read(&r.c));
    answer(&r, "APPLY");
    ASSERT(app_conn_read(&r.c) && r.c.count == APP_FIFO_CAP);
    for (unsigned id = 2; r.c.count; id++) {
        ASSERT(app_conn_head(&r.c)->call.id == id);
        answer(&r, "APPLY");
        (void)app_conn_read(&r.c);
        ASSERT(id <= APP_FIFO_CAP + 3u);
    }
    ASSERT(r.c.last_id == APP_FIFO_CAP + 3u && r.c.out_reserved == 0);
    rig_close(&r);
}

/* A peer that never reads: replies queue, partial writes resume, and room
 * runs out before any reply is lost. */
static void slow_peer(void)
{
    rig r;
    rig_open(&r);
    size_t text = 200000, sent = 0;
    unsigned char *big = malloc(text), *back = malloc(text + 64u);
    ASSERT(big && back);
    for (size_t i = 0; i < text; i++) big[i] = (unsigned char)(i * 7u);
    app_call none = { 9, false };
    app_reply reply;
    app_reply_begin(&reply, 9, "BYTES");
    app_reply_bytes(&reply, big, text);
    size_t wire = app_reply_size(&reply);
    while (app_conn_room(&r.c, wire)) {
        app_conn_reply(&r.c, &none, &reply);
        (void)app_conn_flush(&r.c);
        sent++;
    }
    ASSERT(sent > APP_CONN_BUFFER / wire && !app_conn_flush(&r.c));
    ASSERT(app_conn_interest(&r.c) & OS_WAIT_OUT);
    size_t total = 0;
    unsigned char *expect = malloc(wire);
    ASSERT(expect);
    app_reply_encode(&reply, expect);
    while (total < sent * wire) {
        size_t n = 0;
        os_err err = os_stream_read(&r.peer, back, text, &n);
        ASSERT(err == OS_OK || err == OS_E_AGAIN);
        for (size_t i = 0; i < n; i++) ASSERT(back[i] == expect[(total + i) % wire]);
        total += n;
        (void)app_conn_flush(&r.c);
    }
    ASSERT(app_conn_drained(&r.c));
    free(big);
    free(back);
    free(expect);
    rig_close(&r);
}

/* Frames of every residue keep their bytes while the buffer wraps, with a
 * command always waiting in the FIFO. */
static void wrap(void)
{
    rig r;
    rig_open(&r);
    size_t text = 300001, total = 0;
    unsigned char *body = malloc(text + 64u);
    ASSERT(body);
    for (uint64_t id = 1; total < 4u * APP_CONN_BUFFER; id++) {
        app_reply q;
        unsigned char *p = malloc(text);
        ASSERT(p);
        memset(p, (int)(id & 0xFFu), text);
        app_reply_begin(&q, id, "TYPE");
        app_reply_bytes(&q, p, text);
        size_t n = app_reply_size(&q), at = 0;
        app_reply_encode(&q, body);
        while (at < n) {
            size_t done = 0;
            os_err err = os_stream_write(&r.peer, body + at, n - at, &done);
            ASSERT(err == OS_OK || err == OS_E_AGAIN);
            at += done;
            (void)app_conn_read(&r.c);
        }
        total += n;
        while (r.c.count > 1) {
            app_command *h = app_conn_head(&r.c);
            const unsigned char *b = app_conn_bytes(&r.c, h);
            ASSERT(h->len == text);
            for (size_t i = 0; i < text; i++) ASSERT(b[i] == (unsigned char)(h->call.id & 0xFFu));
            app_conn_finish(&r.c, &h->call);
            app_conn_pop(&r.c);
        }
        free(p);
    }
    free(body);
    rig_close(&r);
}

static void ends(void)
{
    static const struct { const char *wire; app_err why; unsigned queued; } t[] = {
        { "", APP_ERR_NONE, 0 },
        { "10:1:1,3:NEW,,", APP_ERR_NONE, 1 },
        { "10:1:1,3:NEW,,10:1", APP_ERR_FRAMING, 1 },
        { "10:1:1,3:NEW,,x", APP_ERR_FRAMING, 1 },
        { "9999999", APP_ERR_CAPACITY, 0 },
    };
    for (size_t i = 0; i < sizeof t / sizeof *t; i++) {
        rig r;
        rig_open(&r);
        if (t[i].wire[0]) send(&r, t[i].wire, strlen(t[i].wire));
        os_stream_close(&r.peer);
        while (r.c.state == APP_CONN_OPEN) ASSERT(app_conn_read(&r.c));
        ASSERT(r.c.state == APP_CONN_ENDED && r.c.ended_by == t[i].why);
        ASSERT(r.c.count == t[i].queued && !(app_conn_interest(&r.c) & OS_WAIT_IN));
        if (r.c.count) {
            /* Nobody can read the answer: it is dropped, not queued for ever. */
            answer(&r, "OPENED");
            ASSERT(app_conn_flush(&r.c) && r.c.state == APP_CONN_GONE);
            ASSERT(app_conn_drained(&r.c) && app_conn_interest(&r.c) == 0);
        }
        rig_close(&r);
    }
}

int main(void)
{
    bytewise();
    full_fifo();
    slow_peer();
    wrap();
    ends();
    return 0;
}
