#include "app/app_stream.h"

#include <stdbool.h>
#include <string.h>

#include "edit/edit.h"
#include "file/file.h"
#include "journal/journal.h"
#include "os/os.h"
#include "plat/plat.h"
#include "savectl/savectl.h"

typedef enum tail_kind { TAIL_NONE, TAIL_TEXT, TAIL_PATH } tail_kind;

/* Every request is an ID, a verb, its numbers and at most one byte field. */
static const struct {
    const char *name;
    unsigned char numbers;
    tail_kind tail;
} verbs[APP_VERB_COUNT] = {
    [APP_NEW]           = { "NEW", 0, TAIL_NONE },
    [APP_OPEN]          = { "OPEN", 0, TAIL_PATH },
    [APP_SWITCH]        = { "SWITCH", 1, TAIL_NONE },
    [APP_CLOSE_DISCARD] = { "CLOSE_DISCARD", 0, TAIL_NONE },
    [APP_SELECT]        = { "SELECT", 2, TAIL_NONE },
    [APP_TYPE]          = { "TYPE", 0, TAIL_TEXT },
    [APP_DELETE]        = { "DELETE", 2, TAIL_NONE },
    [APP_REPLACE]       = { "REPLACE", 2, TAIL_TEXT },
    [APP_UNDO]          = { "UNDO", 0, TAIL_NONE },
    [APP_REDO]          = { "REDO", 0, TAIL_NONE },
    [APP_SAVE]          = { "SAVE", 0, TAIL_NONE },
    [APP_SAVE_AS]       = { "SAVE_AS", 0, TAIL_PATH },
    [APP_KEEP]          = { "KEEP", 0, TAIL_NONE },
    [APP_RELOAD]        = { "RELOAD", 0, TAIL_NONE },
    [APP_RESOLVE]       = { "RESOLVE", 0, TAIL_NONE },
    [APP_LIST]          = { "LIST", 0, TAIL_NONE },
    [APP_STATUS]        = { "STATUS", 1, TAIL_NONE },
    [APP_READ]          = { "READ", 3, TAIL_NONE },
    [APP_LINE_BEFORE]   = { "LINE_BEFORE", 2, TAIL_NONE },
    [APP_LINE_START]    = { "LINE_START", 2, TAIL_NONE },
    [APP_COMPACT]       = { "COMPACT", 0, TAIL_NONE },
    [APP_QUIT]          = { "QUIT", 0, TAIL_NONE },
};

typedef struct span { const unsigned char *p; size_t n; } span;
typedef enum netstring { NET_MORE, NET_OK, NET_BROKEN, NET_LARGE } netstring;

/* One netstring at in[0, n) with a payload of at most APP_FRAME_MAX. */
static netstring net_take(const unsigned char *in, size_t n, span *body, size_t *used)
{
    size_t len = 0, at = 0;
    while (at < n && in[at] >= '0' && in[at] <= '9') {
        if (at == 1 && in[0] == '0') return NET_BROKEN;
        len = len * 10u + (size_t)(in[at] - '0');
        if (len > APP_FRAME_MAX) return NET_LARGE;
        at++;
    }
    if (at == n) return NET_MORE;
    if (at == 0 || in[at] != ':') return NET_BROKEN;
    at++;
    if (n - at <= len) return NET_MORE;
    if (in[at + len] != ',') return NET_BROKEN;
    *body = (span){ in + at, len };
    *used = at + len + 1u;
    return NET_OK;
}

static bool number(span s, uint64_t *out)
{
    if (s.n == 0 || (s.n > 1 && s.p[0] == '0')) return false;
    uint64_t v = 0;
    for (size_t i = 0; i < s.n; i++) {
        if (s.p[i] < '0' || s.p[i] > '9') return false;
        uint64_t d = (uint64_t)(s.p[i] - '0');
        if (v > (UINT64_MAX - d) / 10u) return false;
        v = v * 10u + d;
    }
    *out = v;
    return true;
}

static app_err interpret(const span *field, size_t count, app_request *out)
{
    if (count < 2) return APP_ERR_ARITY;
    size_t v = 0;
    while (v < APP_VERB_COUNT && (strlen(verbs[v].name) != field[1].n ||
                                  memcmp(verbs[v].name, field[1].p, field[1].n) != 0)) v++;
    if (v == APP_VERB_COUNT) return APP_ERR_VERB;
    size_t numbers = verbs[v].numbers;
    if (count != 2u + numbers + (verbs[v].tail != TAIL_NONE)) return APP_ERR_ARITY;
    for (size_t i = 0; i < numbers; i++)
        if (!number(field[2u + i], &out->num[i])) return APP_ERR_RANGE;
    out->verb = (app_verb)v;
    if (verbs[v].tail != TAIL_NONE) {
        out->bytes = field[2u + numbers].p;
        out->len = field[2u + numbers].n;
    }
    if (verbs[v].tail == TAIL_PATH &&
        (out->len == 0 || out->len >= OS_PATH_MAX || memchr(out->bytes, 0, out->len)))
        return APP_ERR_PATH;
    if ((v == APP_DELETE || v == APP_REPLACE) && out->num[1] > UINT64_MAX - out->num[0])
        return APP_ERR_RANGE;
    if (v == APP_READ) {
        if (out->num[2] > UINT64_MAX - out->num[1]) return APP_ERR_RANGE;
        if (out->num[2] > APP_READ_MAX) return APP_ERR_CAPACITY;
    }
    return APP_ERR_NONE;
}

app_decode app_stream_decode(const unsigned char *in, size_t n, uint64_t last_id,
                             app_request *out, size_t *consumed, app_err *why)
{
    span frame, field[5];   /* (P) READ, the widest request, has 5 fields */
    size_t count = 0, used = 0, at = 0;
    *out = (app_request){ .bytes = in };
    *consumed = 0;
    switch (net_take(in, n, &frame, &used)) {
    case NET_MORE: return APP_DECODE_MORE;
    case NET_LARGE: *why = APP_ERR_CAPACITY; return APP_DECODE_BROKEN;
    case NET_BROKEN: *why = APP_ERR_FRAMING; return APP_DECODE_BROKEN;
    case NET_OK: break;
    }
    while (at < frame.n) {
        span f;
        size_t step = 0;
        if (net_take(frame.p + at, frame.n - at, &f, &step) != NET_OK) {
            *why = APP_ERR_FRAMING;
            return APP_DECODE_BROKEN;
        }
        if (count < sizeof field / sizeof *field) field[count] = f;
        count++;
        at += step;
    }
    if (count == 0 || !number(field[0], &out->id) || out->id == 0) {
        *why = APP_ERR_FRAMING;
        return APP_DECODE_BROKEN;
    }
    *consumed = used;
    *why = out->id <= last_id ? APP_ERR_DUPLICATE_ID
         : count > sizeof field / sizeof *field ? APP_ERR_ARITY
         : interpret(field, count, out);
    return *why == APP_ERR_NONE ? APP_DECODE_REQUEST : APP_DECODE_REFUSED;
}

/* ---- replies ------------------------------------------------------------ */

static size_t digits_of(uint64_t v, char out[20])
{
    char tmp[20];
    size_t n = 0;
    do {
        tmp[n++] = (char)('0' + (int)(v % 10u));
        v /= 10u;
    } while (v);
    for (size_t i = 0; i < n; i++) out[i] = tmp[n - 1u - i];
    return n;
}

void app_reply_bytes(app_reply *r, const void *bytes, size_t n)
{
    ASSERT(r->count < APP_REPLY_FIELDS);
    r->field[r->count].p = bytes;
    r->field[r->count].n = n;
    r->count++;
}

void app_reply_text(app_reply *r, const char *text) { app_reply_bytes(r, text, strlen(text)); }

void app_reply_u64(app_reply *r, uint64_t value)
{
    ASSERT(r->count < APP_REPLY_FIELDS);
    char *d = r->digits[r->count];
    app_reply_bytes(r, d, digits_of(value, d));
}

void app_reply_begin(app_reply *r, uint64_t id, const char *kind)
{
    r->count = 0;
    app_reply_u64(r, id);
    app_reply_text(r, kind);
}

void app_reply_diagnosis(app_reply *r, const app_diagnosis *why)
{
    app_reply_text(r, app_origin_name(why->origin));
    app_reply_text(r, app_code_name(why->origin, why->code));
    app_reply_text(r, why->native ? app_code_name(APP_ORIGIN_OS, why->native) : "");
    if (why->blocker) app_reply_u64(r, why->blocker);
    else app_reply_text(r, "");
}

static size_t net_size(size_t n)
{
    char d[20];
    return digits_of(n, d) + n + 2u;
}

static size_t payload_size(const app_reply *r)
{
    size_t n = 0;
    for (size_t i = 0; i < r->count; i++) n += net_size(r->field[i].n);
    return n;
}

size_t app_reply_size(const app_reply *r) { return net_size(payload_size(r)); }

void app_reply_encode(const app_reply *r, unsigned char *out)
{
    char d[20];
    size_t n = digits_of(payload_size(r), d);
    memcpy(out, d, n);
    out += n;
    *out++ = ':';
    for (size_t i = 0; i < r->count; i++) {
        n = digits_of(r->field[i].n, d);
        memcpy(out, d, n);
        out += n;
        *out++ = ':';
        if (r->field[i].n) memcpy(out, r->field[i].p, r->field[i].n);
        out += r->field[i].n;
        *out++ = ',';
    }
    *out = ',';
}

/* ---- names: the enumerators without their module prefix ----------------- */

const char *app_verb_name(app_verb verb) { return verbs[verb].name; }

const char *app_origin_name(app_origin origin)
{
    switch (origin) {
    case APP_ORIGIN_NONE: return "";
    case APP_ORIGIN_APP: return "APP";
    case APP_ORIGIN_OS: return "OS";
    case APP_ORIGIN_FILE: return "FILE";
    case APP_ORIGIN_EDIT: return "EDIT";
    case APP_ORIGIN_JOURNAL: return "JOURNAL";
    case APP_ORIGIN_PLAT: return "PLAT";
    case APP_ORIGIN_SAVECTL: return "SAVECTL";
    }
    return "";
}

#define NAME(prefix, code) case prefix##code: return #code

static const char *app_name(app_err e)
{
    switch (e) {
    NAME(APP_ERR_, NONE); NAME(APP_ERR_, FRAMING); NAME(APP_ERR_, VERB);
    NAME(APP_ERR_, ARITY); NAME(APP_ERR_, RANGE); NAME(APP_ERR_, PATH);
    NAME(APP_ERR_, DUPLICATE_ID); NAME(APP_ERR_, CAPACITY);
    NAME(APP_ERR_, NO_ACTIVE); NAME(APP_ERR_, NO_OWNER); NAME(APP_ERR_, OPENING);
    NAME(APP_ERR_, OPEN_FAILED); NAME(APP_ERR_, CLOSING); NAME(APP_ERR_, BUSY);
    NAME(APP_ERR_, OTHER_DEPENDENT); NAME(APP_ERR_, UNCLASSIFIED);
    NAME(APP_ERR_, UNRESOLVED); NAME(APP_ERR_, NOT_BOUND);
    NAME(APP_ERR_, UNSUPPORTED); NAME(APP_ERR_, LOCKED); NAME(APP_ERR_, FILE_GONE);
    NAME(APP_ERR_, FILE_CHANGED); NAME(APP_ERR_, FILE_TOUCHED);
    case APP_ERR_COUNT: break;
    }
    return "";
}

static const char *os_name(os_err e)
{
    switch (e) {
    NAME(OS_, OK); NAME(OS_, E_NOENT); NAME(OS_, E_EXIST); NAME(OS_, E_ACCESS);
    NAME(OS_, E_BUSY); NAME(OS_, E_LOOP); NAME(OS_, E_NOTDIR); NAME(OS_, E_ISDIR);
    NAME(OS_, E_XDEV); NAME(OS_, E_NOSPC); NAME(OS_, E_NAMETOOLONG); NAME(OS_, E_INVAL);
    NAME(OS_, E_NOTSUP); NAME(OS_, E_AGAIN); NAME(OS_, E_TIMEDOUT); NAME(OS_, E_NOMEM);
    NAME(OS_, E_RANGE); NAME(OS_, E_IO); NAME(OS_, E_INTR); NAME(OS_, E_REFUSED);
    NAME(OS_, E_OVERFLOW);
    }
    return "";
}

static const char *file_name(file_err e)
{
    switch (e) {
    NAME(FILE_, OK); NAME(FILE_, ERR_IO); NAME(FILE_, ERR_NOMEM); NAME(FILE_, ERR_NOTREG);
    NAME(FILE_, ERR_BUSY); NAME(FILE_, ERR_CHANGED); NAME(FILE_, ERR_CANCELLED);
    NAME(FILE_, ERR_STATE); NAME(FILE_, ERR_POOL); NAME(FILE_, ERR_DIRSYNC);
    NAME(FILE_, ERR_NOSPC); NAME(FILE_, ERR_NOTSUP); NAME(FILE_, ERR_CONFLICT);
    NAME(FILE_, ERR_SOURCE);
    }
    return "";
}

static const char *edit_name(edit_result e)
{
    switch (e) {
    NAME(EDIT_, OK); NAME(EDIT_, WAIT); NAME(EDIT_, MORE); NAME(EDIT_, NOMEM);
    NAME(EDIT_, RANGE); NAME(EDIT_, LIMIT); NAME(EDIT_, CONFLICT); NAME(EDIT_, SUSPENDED);
    }
    return "";
}

static const char *journal_name(journal_err e)
{
    switch (e) {
    NAME(JOURNAL_, OK); NAME(JOURNAL_, WAIT); NAME(JOURNAL_, SUPERSEDED);
    NAME(JOURNAL_, LIMIT); NAME(JOURNAL_, NOMEM); NAME(JOURNAL_, SOURCE);
    NAME(JOURNAL_, DAMAGED); NAME(JOURNAL_, IO);
    }
    return "";
}

static const char *plat_name(plat_code c)
{
    switch (c) {
    NAME(PLAT_, OK); NAME(PLAT_, EMPTY); NAME(PLAT_, BUSY); NAME(PLAT_, UNSUPPORTED);
    NAME(PLAT_, NO_DISPLAY); NAME(PLAT_, NO_EGL); NAME(PLAT_, NO_FEEDBACK); NAME(PLAT_, CAPACITY);
    NAME(PLAT_, STALE); NAME(PLAT_, CANCELLED); NAME(PLAT_, TIMEOUT); NAME(PLAT_, INVALID);
    NAME(PLAT_, IO); NAME(PLAT_, STOPPED);
    }
    return "";
}

static const char *savectl_name(savectl_err e)
{
    switch (e) {
    NAME(SAVECTL_, OK); NAME(SAVECTL_, BUSY); NAME(SAVECTL_, CLOSED); NAME(SAVECTL_, CHANGED);
    NAME(SAVECTL_, SOURCE); NAME(SAVECTL_, NOMEM); NAME(SAVECTL_, LIMIT);
    NAME(SAVECTL_, UNSUPPORTED); NAME(SAVECTL_, FILE_IO); NAME(SAVECTL_, JOURNAL_IO);
    }
    return "";
}

const char *app_code_name(app_origin origin, int code)
{
    switch (origin) {
    case APP_ORIGIN_NONE: return "";
    case APP_ORIGIN_APP: return app_name((app_err)code);
    case APP_ORIGIN_OS: return os_name((os_err)code);
    case APP_ORIGIN_FILE: return file_name((file_err)code);
    case APP_ORIGIN_EDIT: return edit_name((edit_result)code);
    case APP_ORIGIN_JOURNAL: return journal_name((journal_err)code);
    case APP_ORIGIN_PLAT: return plat_name((plat_code)code);
    case APP_ORIGIN_SAVECTL: return savectl_name((savectl_err)code);
    }
    return "";
}
