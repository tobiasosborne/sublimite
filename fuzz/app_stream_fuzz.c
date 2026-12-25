/* Arbitrary stream bytes through the codec. Oracle: a second, deliberately
 * naive parser of the whole frame; plus prefix monotony (a frame's verdict
 * never depends on how many bytes had arrived) and a reply round trip. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "app/app_stream.h"
#include "os/os.h"

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

/* Naive: read a canonical length, else fail. -1 more, 0 bad, 1 ok. */
static int naive_net(const uint8_t *p, size_t n, size_t *at, size_t *body, size_t *len)
{
    size_t i = *at, v = 0, digits = 0;
    for (; i < n && p[i] >= '0' && p[i] <= '9'; i++, digits++) {
        if (digits && p[*at] == '0') return 0;
        v = v * 10 + p[i] - '0';
        if (v > APP_FRAME_MAX) return 0;
    }
    if (i >= n) return -1;
    if (!digits || p[i] != ':') return 0;
    if (i + 1 + v >= n) return -1;
    if (p[i + 1 + v] != ',') return 0;
    *body = i + 1;
    *len = v;
    *at = i + 1 + v + 1;
    return 1;
}

static void round_trip(const uint8_t *data, size_t size)
{
    app_reply r;
    app_reply_begin(&r, size, "BYTES");
    app_reply_bytes(&r, data, size);
    size_t n = app_reply_size(&r);
    uint8_t *wire = malloc(n);
    ASSERT(wire);
    app_reply_encode(&r, wire);
    size_t at = 0, body = 0, len = 0;
    ASSERT(naive_net(wire, n, &at, &body, &len) == 1 && at == n);
    size_t inner = body;
    for (int i = 0; i < 3; i++) ASSERT(naive_net(wire, body + len, &inner, &at, &n) == 1);
    ASSERT(n == size && (size == 0 || memcmp(wire + at, data, size) == 0));
    free(wire);
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    uint64_t last = 0;
    size_t pos = 0;
    while (pos <= size) {
        const uint8_t *in = data + pos;
        size_t n = size - pos, used = 0;
        app_request r;
        app_err why = APP_ERR_NONE;
        app_decode d = app_stream_decode(in, n, last, &r, &used, &why);
        size_t end = 0, body = 0, len = 0;
        int net = naive_net(in, n, &end, &body, &len);
        ASSERT((d == APP_DECODE_MORE) == (net == -1));
        if (net == 0) ASSERT(d == APP_DECODE_BROKEN);
        if (d == APP_DECODE_MORE || d == APP_DECODE_BROKEN) {
            ASSERT(used == 0);
            break;
        }
        ASSERT(net == 1 && used == end && r.id != 0);
        ASSERT((d == APP_DECODE_REQUEST) == (why == APP_ERR_NONE));
        ASSERT((why == APP_ERR_DUPLICATE_ID) == (r.id <= last));
        if (d == APP_DECODE_REQUEST) {
            /* Rebuild the request canonically: the grammar has one spelling. */
            static const unsigned char numbers[APP_VERB_COUNT] = {
                [APP_SWITCH] = 1, [APP_SELECT] = 2, [APP_DELETE] = 2, [APP_REPLACE] = 2,
                [APP_STATUS] = 1, [APP_READ] = 3, [APP_LINE_BEFORE] = 2, [APP_LINE_START] = 2 };
            app_reply q;
            app_reply_begin(&q, r.id, app_verb_name(r.verb));
            for (int i = 0; i < numbers[r.verb]; i++) app_reply_u64(&q, r.num[i]);
            if (r.verb == APP_OPEN || r.verb == APP_SAVE_AS || r.verb == APP_TYPE ||
                r.verb == APP_REPLACE)
                app_reply_bytes(&q, r.bytes, r.len);
            ASSERT(app_reply_size(&q) == used);
            uint8_t *wire = malloc(used);
            ASSERT(wire);
            app_reply_encode(&q, wire);
            ASSERT(memcmp(wire, in, used) == 0);
            free(wire);
        }
        if (r.id > last) last = r.id;
        pos += used;
    }
    round_trip(data, size);
    return 0;
}
