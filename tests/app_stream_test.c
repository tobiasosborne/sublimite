/* The stream codec against hand-written wire bytes: partial input at every
 * byte, bad framing, arity, range and duplicate IDs, all without effects. */
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "app/app_stream.h"
#include "os/os.h"
#include "plat/plat.h"

#define STR(s) (s), sizeof(s) - 1u

static app_decode decode(const char *wire, size_t n, uint64_t last, app_request *r,
                         size_t *used, app_err *why)
{
    /* An exact-size heap copy, so that a read past n is a sanitizer error. */
    unsigned char *copy = malloc(n ? n : 1u);
    ASSERT(copy);
    if (n) memcpy(copy, wire, n);
    static unsigned char keep[256];
    *used = 777;
    *why = APP_ERR_NONE;
    app_decode d = app_stream_decode(copy, n, last, r, used, why);
    if (d == APP_DECODE_REQUEST && r->len) {
        ASSERT(r->len <= sizeof keep);
        memcpy(keep, r->bytes, r->len);
        r->bytes = keep;
    }
    free(copy);
    return d;
}

static void accepts(const char *wire, size_t n, app_verb verb, uint64_t a, uint64_t b,
                    const char *bytes, size_t len)
{
    app_request r;
    size_t used;
    app_err why;
    for (size_t cut = 0; cut < n; cut++) {
        ASSERT(decode(wire, cut, 0, &r, &used, &why) == APP_DECODE_MORE);
        ASSERT(used == 0);
    }
    ASSERT(decode(wire, n, 0, &r, &used, &why) == APP_DECODE_REQUEST);
    ASSERT(used == n && r.id == 7 && r.verb == verb);
    ASSERT(r.num[0] == a && r.num[1] == b);
    ASSERT(r.len == len && (len == 0 || memcmp(r.bytes, bytes, len) == 0));
}

static void refuses(const char *wire, size_t n, uint64_t last, app_err expect)
{
    app_request r;
    size_t used;
    app_err why;
    ASSERT(decode(wire, n, last, &r, &used, &why) == APP_DECODE_REFUSED);
    ASSERT(why == expect && used == n && r.id == 7);
}

static void breaks(const char *wire, size_t n, app_err expect)
{
    app_request r;
    size_t used;
    app_err why;
    ASSERT(decode(wire, n, 0, &r, &used, &why) == APP_DECODE_BROKEN);
    ASSERT(why == expect && used == 0);
}

static void requests(void)
{
    accepts(STR("10:1:7,3:NEW,,"), APP_NEW, 0, 0, "", 0);
    accepts(STR("18:1:7,4:OPEN,4:/a/b,,"), APP_OPEN, 0, 0, "/a/b", 4);
    accepts(STR("18:1:7,6:SWITCH,2:12,,"), APP_SWITCH, 12, 0, "", 0);
    accepts(STR("21:1:7,13:CLOSE_DISCARD,,"), APP_CLOSE_DISCARD, 0, 0, "", 0);
}

static void requests_more(void)
{
    accepts(STR("21:1:7,6:SELECT,1:3,1:0,,"), APP_SELECT, 3, 0, "", 0);
    accepts(STR("18:1:7,4:TYPE,4:a\0,\n,,"), APP_TYPE, 0, 0, "a\0,\n", 4);
    accepts(STR("14:1:7,4:TYPE,0:,,"), APP_TYPE, 0, 0, "", 0);
    accepts(STR("41:1:7,6:DELETE,20:18446744073709551615,1:0,,"), APP_DELETE, UINT64_MAX, 0, "", 0);
    accepts(STR("27:1:7,7:REPLACE,1:1,1:2,2:xy,,"), APP_REPLACE, 1, 2, "xy", 2);
    accepts(STR("23:1:7,4:READ,1:1,1:2,1:3,,"), APP_READ, 1, 2, "", 0);
}

static void bad(void)
{
    refuses(STR("11:1:7,4:NOPE,,"), 0, APP_ERR_VERB);
    refuses(STR("14:1:7,3:NEW,1:x,,"), 0, APP_ERR_ARITY);
    refuses(STR("11:1:7,4:TYPE,,"), 0, APP_ERR_ARITY);
    refuses(STR("4:1:7,,"), 0, APP_ERR_ARITY);
    refuses(STR("10:1:7,3:NEW,,"), 7, APP_ERR_DUPLICATE_ID);
    refuses(STR("10:1:7,3:NEW,,"), 9, APP_ERR_DUPLICATE_ID);
    refuses(STR("14:1:7,4:OPEN,0:,,"), 0, APP_ERR_PATH);
    refuses(STR("17:1:7,4:OPEN,3:a\0b,,"), 0, APP_ERR_PATH);
    refuses(STR("18:1:7,6:SWITCH,2:01,,"), 0, APP_ERR_RANGE);
    refuses(STR("16:1:7,6:SWITCH,0:,,"), 0, APP_ERR_RANGE);
    refuses(STR("18:1:7,6:SWITCH,2:-1,,"), 0, APP_ERR_RANGE);
    refuses(STR("37:1:7,6:SWITCH,20:18446744073709551616,,"), 0, APP_ERR_RANGE);
    /* off + length wraps: no text can hold it. */
    refuses(STR("41:1:7,6:DELETE,20:18446744073709551615,1:1,,"), 0, APP_ERR_RANGE);

    breaks(STR("x"), APP_ERR_FRAMING);
    breaks(STR(":"), APP_ERR_FRAMING);
    breaks(STR("01"), APP_ERR_FRAMING);
    breaks(STR("0:,"), APP_ERR_FRAMING);
    breaks(STR("4:1:7,;"), APP_ERR_FRAMING);
    breaks(STR("4:1:7;,"), APP_ERR_FRAMING);
    breaks(STR("4:9:7,,"), APP_ERR_FRAMING);
    breaks(STR("4:1:0,,"), APP_ERR_FRAMING);
    breaks(STR("4:1:x,,"), APP_ERR_FRAMING);
    breaks(STR("3:0:,,"), APP_ERR_FRAMING);
    breaks(STR("1048577"), APP_ERR_CAPACITY);
    breaks(STR("99999999"), APP_ERR_CAPACITY);
}

static void largest(void)
{
    /* A payload of exactly APP_FRAME_MAX is a request; READ stops one reply
     * short of it. */
    unsigned char *w = malloc(APP_WIRE_MAX);
    ASSERT(w);
    memset(w, 'q', APP_WIRE_MAX);
    size_t text = APP_FRAME_MAX - 4u - 7u - 9u;
    int n = snprintf((char *)w, 64, "%zu:1:7,4:TYPE,%zu:", APP_FRAME_MAX, text);
    ASSERT(n > 0);
    w[n] = 'q';
    memcpy(w + APP_WIRE_MAX - 2, ",,", 2);
    app_request r;
    size_t used;
    app_err why;
    ASSERT(app_stream_decode(w, APP_WIRE_MAX, 0, &r, &used, &why) == APP_DECODE_REQUEST);
    ASSERT(used == APP_WIRE_MAX && r.len == text);
    ASSERT(app_stream_decode(w, APP_WIRE_MAX - 1u, 0, &r, &used, &why) == APP_DECODE_MORE);
    free(w);

    char field[32], wire[128];
    for (size_t over = 0; over < 2; over++) {
        int f = snprintf(field, sizeof field, "%zu", APP_READ_MAX + over);
        int p = snprintf(wire, sizeof wire, "1:7,4:READ,1:1,1:0,%d:%s,", f, field);
        char framed[160];
        int m = snprintf(framed, sizeof framed, "%d:%s,", p, wire);
        app_decode d = decode(framed, (size_t)m, 0, &r, &used, &why);
        ASSERT(d == (over ? APP_DECODE_REFUSED : APP_DECODE_REQUEST));
        ASSERT(!over || why == APP_ERR_CAPACITY);
    }
}

static void paths(void)
{
    char wire[OS_PATH_MAX + 64];
    for (size_t len = OS_PATH_MAX - 1u; len <= OS_PATH_MAX; len++) {
        char body[OS_PATH_MAX + 32];
        int head = snprintf(body, sizeof body, "1:7,4:OPEN,%zu:", len);
        memset(body + head, 'p', len);
        body[(size_t)head + len] = ',';
        size_t total = (size_t)head + len + 1u;
        int n = snprintf(wire, sizeof wire, "%zu:", total);
        memcpy(wire + n, body, total);
        wire[(size_t)n + total] = ',';
        app_request r;
        size_t used;
        app_err why = APP_ERR_NONE;
        app_decode d = app_stream_decode((const unsigned char *)wire, (size_t)n + total + 1u, 0,
                                         &r, &used, &why);
        ASSERT(len < OS_PATH_MAX ? d == APP_DECODE_REQUEST
                                 : d == APP_DECODE_REFUSED && why == APP_ERR_PATH);
    }
}

static void replies(void)
{
    app_reply r;
    unsigned char out[256];
    app_reply_begin(&r, 7, "BYTES");
    app_reply_u64(&r, 3);
    app_reply_bytes(&r, "a\0b", 3);
    static const char want[] = "22:1:7,5:BYTES,1:3,3:a\0b,,";
    ASSERT(app_reply_size(&r) == sizeof want - 1u);
    memset(out, 0xEE, sizeof out);
    app_reply_encode(&r, out);
    ASSERT(memcmp(out, want, sizeof want - 1u) == 0 && out[sizeof want - 1u] == 0xEE);

    app_reply_begin(&r, 0, "REFUSED");
    app_diagnosis why = { APP_ORIGIN_APP, APP_ERR_OTHER_DEPENDENT, 0, 42 };
    app_reply_diagnosis(&r, &why);
    static const char refused[] = "47:1:0,7:REFUSED,3:APP,15:OTHER_DEPENDENT,0:,2:42,,";
    ASSERT(app_reply_size(&r) == sizeof refused - 1u);
    app_reply_encode(&r, out);
    ASSERT(memcmp(out, refused, sizeof refused - 1u) == 0);

    app_reply_begin(&r, UINT64_MAX, "X");
    app_reply_encode(&r, out);
    ASSERT(memcmp(out, "28:20:18446744073709551615,1:X,,", 32) == 0);
}

static void names(void)
{
    for (int v = 0; v < APP_VERB_COUNT; v++) ASSERT(app_verb_name((app_verb)v)[0]);
    for (int e = 0; e < APP_ERR_COUNT; e++) ASSERT(app_code_name(APP_ORIGIN_APP, e)[0]);
    ASSERT(!strcmp(app_code_name(APP_ORIGIN_JOURNAL, 7), "IO"));
    ASSERT(!strcmp(app_code_name(APP_ORIGIN_PLAT, (int)PLAT_BUSY), "BUSY"));
    ASSERT(!strcmp(app_code_name(APP_ORIGIN_FILE, 3), "ERR_NOTREG"));
    ASSERT(!strcmp(app_code_name(APP_ORIGIN_OS, OS_E_NOENT), "E_NOENT"));
    ASSERT(!strcmp(app_code_name(APP_ORIGIN_EDIT, 7), "SUSPENDED"));
}

int main(void)
{
    requests();
    requests_more();
    bad();
    largest();
    paths();
    replies();
    names();
    return 0;
}
