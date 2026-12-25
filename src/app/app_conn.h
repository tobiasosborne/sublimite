/* One command connection: received bytes, the ordered command FIFO with
 * prepaid reply room, and the reply stream (docs/decisions/wave1-app-spec.md,
 * app_loop.h and Headless stream). It moves bytes and knows no command's
 * meaning. UI thread only; no allocation after init. */
#ifndef APP_APP_CONN_H
#define APP_APP_CONN_H

#include <stdbool.h>

#include "app/app_stream.h"
#include "base/base.h"
#include "os/os.h"

/* (G) Commands received but not yet dispatched. Reading stops when it is
 * full, so the socket holds the rest; the number bounds only how far the
 * parent's bytes are decoded ahead. */
#define APP_FIFO_CAP 64u
/* (P) The widest reply without a path or text is STATE: 15 fields, of which
 * six numbers (24 B each) and nine names of at most 23 B (27 B framed) and
 * the outer frame (5 B): 392 B. 512 is the power of two above it. */
#define APP_REPLY_SMALL 512u
/* (P) The most small replies one command sends: ADMITTED, SUSPENDED and its
 * completion. */
#define APP_REPLY_CREDITS 3u
/* (P) Room for one whole frame while another is consumed or drained. */
#define APP_CONN_BUFFER (2u * APP_WIRE_MAX)

/* The right to answer one command. credits of small replies are prepaid;
 * id 0 is no call. */
typedef struct app_call {
    uint64_t id;
    unsigned credits;
} app_call;

typedef struct app_command {
    app_call call;
    app_verb verb;
    app_err refusal;         /* refused by the codec, answered in its turn */
    uint64_t num[3];
    size_t at, len;          /* the byte field, app_conn_bytes */
    size_t end;              /* the frame's end in the input buffer */
    uint64_t receipt_ns;
} app_command;

typedef enum app_conn_state {
    APP_CONN_OPEN = 0,
    APP_CONN_NONE,           /* a program without a command stream */
    APP_CONN_ENDED,          /* no further input: end of stream or framing */
    APP_CONN_GONE            /* the peer cannot receive either */
} app_conn_state;

typedef struct app_conn {
    os_stream stream;
    app_conn_state state;
    app_err ended_by;        /* APP_ERR_NONE at a plain end of stream */
    unsigned char *in, *out;
    size_t in_start, in_parsed, in_end;
    size_t out_start, out_end, out_reserved;
    uint64_t last_id;
    app_command fifo[APP_FIFO_CAP];
    size_t head, count;
} app_conn;

/* Takes fd on every result; a negative fd is no stream. NOMEM or the
 * adoption's error. */
os_err app_conn_init(app_conn *c, base_arena *storage, int fd);
void app_conn_close(app_conn *c);

/* Reads what is there and has room; true when a command was queued or the
 * state changed. */
bool app_conn_read(app_conn *c);
/* The oldest undispatched command, or NULL. pop drops it; its call has been
 * finished or handed to an owner by then. */
app_command *app_conn_head(app_conn *c);
const unsigned char *app_conn_bytes(const app_conn *c, const app_command *cmd);
void app_conn_pop(app_conn *c);

/* Unreserved reply room of at least n bytes. */
bool app_conn_room(const app_conn *c, size_t n);
/* Sends a small reply on a prepaid credit, or a larger one from unreserved
 * room, which the caller has checked with app_conn_room. */
void app_conn_reply(app_conn *c, app_call *call, const app_reply *r);
/* Gives back the credits not used; call becomes no call. */
void app_conn_finish(app_conn *c, app_call *call);
/* Writes what the socket takes; true when a byte moved or the state changed. */
bool app_conn_flush(app_conn *c);
bool app_conn_drained(const app_conn *c);
/* OS_WAIT_IN with admission space, OS_WAIT_OUT with bytes left; 0 for none. */
unsigned app_conn_interest(const app_conn *c);

#endif
