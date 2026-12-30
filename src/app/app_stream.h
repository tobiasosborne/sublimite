/* The headless stream's codec: netstrings of field netstrings, both ways
 * on the connection of --headless-fd. A length counts raw bytes in canonical
 * decimal. The fields of a request are its ID, positive and larger than the
 * last one, the verb and the arguments; those of a reply are the ID it answers
 * (0: a diagnosis at the start), its kind and its values, empty where there is
 * none. Pure: it knows the request table and no editing. No allocation. */
#ifndef APP_APP_STREAM_H
#define APP_APP_STREAM_H

#include "app/app.h"

/* (G) Largest frame payload either way, which sizes the buffers of a
 * connection: longer text goes in several requests, longer reads in several
 * READs. */
#define APP_FRAME_MAX ((size_t)1 << 20)
/* (P) Largest wire form: 7 digits of 1048576, ':' and ','. */
#define APP_WIRE_MAX (APP_FRAME_MAX + 9u)
/* (P) A BYTES reply holds an ID, a content ID (two u64: 20 digits plus "20:"
 * and "," = 24 B each), "5:BYTES," (8 B) and the bytes' own frame (9 B):
 * 65 B. 128 leaves the power of two above it. */
#define APP_READ_MAX (APP_FRAME_MAX - 128u)

typedef enum app_verb {
    APP_NEW = 0, APP_OPEN, APP_SWITCH, APP_CLOSE_DISCARD, APP_SELECT, APP_TYPE,
    APP_DELETE, APP_REPLACE, APP_UNDO, APP_REDO, APP_SAVE, APP_LIST, APP_STATUS,
    APP_READ, APP_LINE_BEFORE, APP_LINE_START, APP_QUIT, APP_VERB_COUNT
} app_verb;

/* One decoded request. bytes borrows the input. */
typedef struct app_request {
    uint64_t id;
    app_verb verb;
    uint64_t num[3];              /* the numeric fields in order */
    const unsigned char *bytes;   /* text, or a path without its NUL */
    size_t len;
} app_request;

typedef enum app_decode {
    APP_DECODE_MORE = 0,   /* a prefix of a frame: nothing consumed */
    APP_DECODE_REQUEST,
    APP_DECODE_REFUSED,    /* well framed; only out->id and *why are set */
    APP_DECODE_BROKEN      /* framing or ID unusable: end the connection */
} app_decode;

/* Decodes the first frame of in[0, n). last_id is the highest ID seen. */
app_decode app_stream_decode(const unsigned char *in, size_t n, uint64_t last_id,
                             app_request *out, size_t *consumed, app_err *why);

/* A reply under construction. Text and bytes are borrowed until encode. */
#define APP_REPLY_FIELDS 11u   /* (P) STATE, the widest reply */
typedef struct app_reply {
    struct { const void *p; size_t n; } field[APP_REPLY_FIELDS];
    char digits[APP_REPLY_FIELDS][20];   /* (P) 2^64 - 1 has 20 digits */
    size_t count;
} app_reply;

void app_reply_begin(app_reply *r, uint64_t id, const char *kind);
void app_reply_u64(app_reply *r, uint64_t value);
void app_reply_text(app_reply *r, const char *text);
void app_reply_bytes(app_reply *r, const void *bytes, size_t n);
/* Origin name, code name and native error; empty fields for what is missing. */
void app_reply_diagnosis(app_reply *r, const app_diagnosis *why);
/* The wire size, always known before any effect. */
size_t app_reply_size(const app_reply *r);
/* Writes app_reply_size bytes. */
void app_reply_encode(const app_reply *r, unsigned char *out);

const char *app_verb_name(app_verb verb);
const char *app_origin_name(app_origin origin);
const char *app_code_name(app_origin origin, int code);

#endif
