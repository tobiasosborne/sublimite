/* Worker-only fontconfig helper, adapted from the v1 isolated query. */
#include "font/private.h"
#include <string.h>
#include <strings.h>

typedef struct charset_reply {
    char token[sizeof "10ffff-10ffff" - 1]; /* Maximum Unicode range spelling. */
    size_t len;
    uint32_t after; /* Ranges are emitted in ascending order. */
    bool covered, ended;
    uint8_t *any; /* or NULL: a bit to set for each character of the ranges */
} charset_reply;

static bool charset_hex(const char *s, size_t n, uint32_t *out)
{
    if (!n || n > sizeof "10ffff" - 1) return false;
    uint32_t value = 0;
    for (size_t i = 0; i < n; ++i) {
        uint32_t c = (uint8_t)s[i];
        if (c >= '0' && c <= '9') value = 16u * value + c - '0';
        else if (c >= 'a' && c <= 'f') value = 16u * value + 10u + c - 'a';
        else return false;
    }
    *out = value;
    return value <= 0x10ffffu;
}

static bool charset_feed(charset_reply *state, uint32_t scalar, char ch)
{
    if (state->ended) return false;
    if (ch != ' ' && ch != '\n') {
        if (state->len == sizeof state->token) return false;
        state->token[state->len++] = ch;
        return true;
    }
    if (state->len) {
        const char *end = state->token + state->len;
        const char *dash = memchr(state->token, '-', state->len);
        uint32_t first, last;
        size_t digits = (size_t)((dash ? dash : end) - state->token);
        if (!charset_hex(state->token, digits, &first)) return false;
        last = first;
        if (dash && !charset_hex(dash + 1, (size_t)(end - dash - 1), &last)) return false;
        if (first < state->after || last < first) return false;
        state->after = last + 1;
        state->covered |= scalar >= first && scalar <= last;
        for (uint32_t cp = first; state->any && cp <= last; ++cp)
            state->any[cp / 8u] |= (uint8_t)(1u << cp % 8u);
        state->len = 0;
    } else if (ch != '\n' || state->after) {
        return false;
    }
    state->ended = ch == '\n';
    return true;
}

typedef struct match_reply {
    char *data;
    size_t cap, used, lines;
    uint32_t scalar;
    charset_reply charset;
    work_ctx *worker;
    font_rc refusal;
} match_reply;

static bool capture_step(void *opaque, const char *bytes, size_t n)
{
    match_reply *reply = opaque;
    if (reply->worker && work_should_stop(reply->worker)) {
        reply->refusal = FONT_CANCELLED;
        return false;
    }
    for (size_t i = 0; i < n; ++i) {
        char ch = bytes[i];
        if (reply->scalar && reply->lines == 4) {
            if (charset_feed(&reply->charset, reply->scalar, ch)) continue;
            reply->refusal = FONT_INVALID;
            return false;
        }
        if (!ch || reply->used == reply->cap - 1) {
            reply->refusal = ch ? FONT_LIMIT : FONT_INVALID;
            return false;
        }
        reply->data[reply->used++] = ch;
        reply->lines += ch == '\n';
    }
    return true;
}

/* Preserve the v1 helper's 30-second elapsed deadline. */
static uint64_t helper_deadline(void)
{
    return os_now_ns() + UINT64_C(30000000000);
}

static font_rc capture(const char *pattern, uint32_t scalar, work_ctx *worker, char *out, size_t cap)
{
    const char *format = scalar ? "%{file}\n%{index}\n%{family}\n%{color}\n%{charset}\n" :
                                  "%{file}\n%{index}\n%{family}\n%{color}\n";
    const char *const argv[] = {"/usr/bin/fc-match", "-f", format, "--", pattern, NULL};
    match_reply reply = {.data = out, .cap = cap, .scalar = scalar,
                         .worker = worker, .refusal = FONT_INVALID};
    int status = 0;
    os_err rc = os_run_capture(argv, helper_deadline(), capture_step, &reply, &status);
    if (rc == OS_E_INTR) return reply.refusal;
    if (rc == OS_E_TIMEDOUT) return FONT_LIMIT;
    if (rc == OS_E_NOENT || rc == OS_E_NOTDIR || status) return FONT_MISSING;
    if (rc == OS_E_IO) return FONT_INVALID;
    if (rc != OS_OK) return FONT_CAPACITY;
    out[reply.used] = '\0';
    if (scalar && !reply.charset.ended) return FONT_INVALID;
    return scalar && !reply.charset.covered ? FONT_MISSING : FONT_OK;
}

typedef struct list_reply {
    charset_reply line;
    work_ctx *worker;
    bool cancelled, some;
} list_reply;

static bool list_step(void *opaque, const char *bytes, size_t n)
{
    list_reply *reply = opaque;
    if (reply->worker && work_should_stop(reply->worker)) {
        reply->cancelled = true;
        return false;
    }
    for (size_t i = 0; i < n; ++i) {
        charset_reply *line = &reply->line;
        if (bytes[i] == '\n' && !line->len && !line->after) continue; /* a font without characters */
        if (!charset_feed(line, 0, bytes[i])) return false;
        if (!line->ended) continue;
        *line = (charset_reply){.any = line->any};
        reply->some = true;
    }
    return true;
}

font_rc font_ask_coverage(font_coverage *coverage, work_ctx *worker)
{
    /* Only the charset element: fontconfig then lists equal sets once. */
    static const char *const argv[] = {"/usr/bin/fc-list", "-f", "%{charset}\n", ":", "charset", NULL};
    list_reply reply = {.line = {.any = coverage->any}, .worker = worker};
    int status = 0;
    memset(coverage->any, 0, sizeof coverage->any);
    os_err rc = os_run_capture(argv, helper_deadline(), list_step, &reply, &status);
    if (reply.cancelled) return FONT_CANCELLED;
    bool whole = rc == OS_OK && !status && reply.some && !reply.line.len && !reply.line.after;
    coverage->state = whole ? FONT_COVERAGE_KNOWN : FONT_COVERAGE_UNREADABLE;
    return FONT_OK;
}

static bool exact_family(const char *list, font_bytes exact)
{
    while (*list) {
        const char *comma = strchr(list, ',');
        size_t len = comma ? (size_t)(comma - list) : strlen(list);
        if (len == exact.len && !strncasecmp(list, (const char *)exact.data, len)) return true;
        if (!comma) break;
        list = comma + 1;
    }
    return false;
}

static font_rc font_match_pattern(const char *pattern, font_bytes exact, uint32_t scalar,
                                  work_ctx *worker, font_match *match)
{
    /* File and comma-separated families each get at most one path extent.
     * Decimal TTC index and boolean colour field fit the remaining fields. */
    char reply[2u * OS_PATH_MAX + sizeof "65535\nFalse\n"];
    font_rc rc = capture(pattern, scalar, worker, reply, sizeof reply);
    if (rc != FONT_OK) return rc;
    char *fields[4], *field = reply;
    for (size_t i = 0; i < sizeof fields / sizeof *fields; ++i) {
        char *end = strchr(field, '\n');
        if (!end) return FONT_INVALID;
        *end = 0;
        fields[i] = field;
        field = end + 1;
    }
    size_t path_len = strlen(fields[0]);
    if (*field || !path_len || path_len >= sizeof match->path || fields[0][0] != '/' ||
        !font_index((font_bytes){(const uint8_t *)fields[1], strlen(fields[1])}, &match->index))
        return FONT_INVALID;
    if (strcmp(fields[3], "False") || (exact.len && !exact_family(fields[2], exact))) return FONT_MISSING;
    memcpy(match->path, fields[0], path_len + 1);
    return FONT_OK;
}

font_rc font_match_family(font_bytes name, work_ctx *worker, font_match *match)
{
    if (name.len >= OS_PATH_MAX) return FONT_LIMIT;
    if (!name.data || !name.len || memchr(name.data, 0, name.len)) return FONT_INVALID;
    /* Escape FcNameParse delimiters. Family requests are literal names. */
    static const char suffix[] = ":color=false";
    char pattern[OS_PATH_MAX + sizeof suffix];
    size_t n = 0;
    for (size_t i = 0; i < name.len; ++i) {
        char c = (char)name.data[i];
        if (n >= OS_PATH_MAX - 2u) return FONT_LIMIT;
        if (strchr("\\,:-=", c)) pattern[n++] = '\\';
        pattern[n++] = c;
    }
    memcpy(pattern + n, suffix, sizeof suffix);
    return font_match_pattern(pattern, name, 0, worker, match);
}

font_rc font_match_scalar(uint32_t cp, font_presentation presentation,
                                 work_ctx *worker, font_match *match)
{
    static const char prefix[] = ":charset=";
    static const char suffix[] = ":color=false:lang=und-zsye";
    static const char hex[] = "0123456789abcdef";
    /* Unicode scalars use at most six hexadecimal digits. */
    char pattern[sizeof prefix - 1 + 6 + sizeof suffix];
    size_t n = sizeof prefix - 1;
    memcpy(pattern, prefix, n);
    for (unsigned shift = 20; ; shift -= 4) {
        pattern[n++] = hex[(cp >> shift) & 15u];
        if (!shift) break;
    }
    size_t suffix_size = presentation == FONT_EMOJI ? sizeof suffix : sizeof ":color=false";
    memcpy(pattern + n, suffix, suffix_size - 1);
    pattern[n + suffix_size - 1] = 0;
    return font_match_pattern(pattern, (font_bytes){0}, cp, worker, match);
}
