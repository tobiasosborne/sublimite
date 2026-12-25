#include "font/private.h"
#include <assert.h>
#include <errno.h>
#include <spawn.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#define BYTES(s) { (const uint8_t *)(s), sizeof(s) - 1 }
#define NOTO "tests/fixtures/fonts/NotoEmoji-wght.ttf"

static bool missing_helper;
static unsigned spawns, lists, matches;
static const char *list_script; /* the shell's answer in place of fc-list's */
static pid_t last_pid;
static work_slot *cancel_when_spawned;

int __real_posix_spawn(pid_t *, const char *, const posix_spawn_file_actions_t *,
                       const posix_spawnattr_t *, char *const [], char *const []);

int __wrap_posix_spawn(pid_t *pid, const char *path, const posix_spawn_file_actions_t *actions,
                       const posix_spawnattr_t *attrs, char *const argv[], char *const env[])
{
    ++spawns;
    bool list = !strcmp(path, "/usr/bin/fc-list");
    lists += list;
    matches += !strcmp(path, "/usr/bin/fc-match");
    if (missing_helper) return ENOENT;
    char script[128];
    char sh[] = "sh", option[] = "-c", *const answer[] = {sh, option, script, NULL};
    bool scripted = list && list_script;
    if (scripted) assert((size_t)snprintf(script, sizeof script, "%s", list_script) < sizeof script);
    int rc = __real_posix_spawn(pid, scripted ? "/bin/sh" : path, actions, attrs,
                                scripted ? answer : argv, env);
    if (!rc) {
        last_pid = *pid;
        if (cancel_when_spawned)
            atomic_fetch_add_explicit(&cancel_when_spawned->epoch, 1, memory_order_release);
    }
    return rc;
}

static void setup_config(char root[static 1], char *config, size_t cap)
{
    FILE *fixture = fopen(NOTO, "rb");
    if (!fixture || access("/usr/bin/fc-match", X_OK) || access("/usr/bin/fc-list", X_OK)) {
        fprintf(stderr, "font_system_test: required fixture %s, /usr/bin/fc-match or /usr/bin/fc-list missing\n", NOTO);
        exit(1);
    }
    assert(fclose(fixture) == 0);
    if (!mkdtemp(root)) {
        perror("font_system_test: build/font-system");
        exit(1);
    }
    char cwd[OS_PATH_MAX];
    assert(getcwd(cwd, sizeof cwd));
    int n = snprintf(config, cap, "%s/%s/fonts.conf", cwd, root);
    assert(n > 0 && (size_t)n < cap);
    FILE *fp = fopen(config, "w");
    assert(fp);
    assert(fprintf(fp, "<fontconfig><dir>%s/tests/fixtures/fonts</dir>"
                       "<cachedir>%s/%s</cachedir></fontconfig>\n", cwd, cwd, root) > 0);
    assert(fclose(fp) == 0);
    assert(setenv("FONTCONFIG_FILE", config, 1) == 0);
}

typedef struct snapshot_reader {
    const font_family *initial;
    const font_key key;
    pthread_barrier_t ready;
    _Atomic bool done;
} snapshot_reader;

static void barrier(pthread_barrier_t *ready)
{
    int rc = pthread_barrier_wait(ready);
    assert(rc == 0 || rc == PTHREAD_BARRIER_SERIAL_THREAD);
}

static void *read_snapshot(void *arg)
{
    snapshot_reader *reader = arg;
    base_arena scratch;
    assert(base_arena_init(&scratch, 1u << 16) == 0);
    uint8_t tile[2 * 16 * 30];
    size_t stride = 2 * font_ascii(reader->initial)->cell.width;
    barrier(&reader->ready);
    do {
        assert(font_compose(&scratch, reader->initial, reader->key, tile, stride, sizeof tile) ==
               FONT_NEED_FACE);
    } while (!atomic_load_explicit(&reader->done, memory_order_acquire));
    base_arena_free(&scratch);
    return NULL;
}

static void status_test(base_arena *bank, base_arena *scratch)
{
    /* The fixture's 1,982,596 bytes fill the grant exactly. Room for a third
     * face makes count capacity independent of the raw-byte witness. */
    const font_limits limits = {3, 1982596u, 1u << 16, 8, 512, 32768, 16, 30};
    font_request req = {.px = 15};
    font_notice notice;
    font_family *initial;
    assert(font_prepare(bank, &req, &limits, NULL, &initial, &notice) == FONT_OK);
    const font_key key = {BYTES("😀"), 2, FONT_EMOJI};
    uint8_t tile[2 * 16 * 30]; /* Both spans of the larger signed bake. */
    size_t stride = 2 * font_ascii(initial)->cell.width;
    assert(font_compose(scratch, initial, key, tile, stride, sizeof tile) == FONT_NEED_FACE);
    const font_family *with_face = NULL;
    size_t mark = base_arena_mark(bank);
    missing_helper = true;
    unsigned before = spawns; /* the list, then fc-match, as nothing is known */
    assert(font_resolve(bank, initial, key, NULL, &with_face) == FONT_MISSING);
    assert(!with_face && base_arena_mark(bank) == mark && spawns == before + 2);
    missing_helper = false;
    work_slot cancel_slot = {0};
    work_ctx cancel = {.slot = &cancel_slot};
    cancel_when_spawned = &cancel_slot;
    assert(font_resolve(bank, initial, key, &cancel, &with_face) == FONT_CANCELLED);
    cancel_when_spawned = NULL;
    assert(!with_face && base_arena_mark(bank) == mark);
    int status;
    assert(last_pid > 0 && waitpid(last_pid, &status, WNOHANG) == -1 && errno == ECHILD);

    snapshot_reader reader = {.initial = initial, .key = key};
    pthread_t thread;
    assert(pthread_barrier_init(&reader.ready, NULL, 2) == 0);
    assert(pthread_create(&thread, NULL, read_snapshot, &reader) == 0);
    barrier(&reader.ready);
    assert(font_resolve(bank, initial, key, NULL, &with_face) == FONT_OK);
    atomic_store_explicit(&reader.done, true, memory_order_release);
    assert(pthread_join(thread, NULL) == 0);
    assert(pthread_barrier_destroy(&reader.ready) == 0);
    assert(with_face && with_face != initial && initial->count == 1 && with_face->count == 2);
    assert(with_face->faces == initial->faces && with_face->bytes == limits.face_bytes);
    assert(font_ascii(initial)->r8.data == font_ascii(with_face)->r8.data);
    assert(font_compose(scratch, initial, key, tile, stride, sizeof tile) == FONT_NEED_FACE);
    assert(font_compose(scratch, with_face, key, tile, stride, sizeof tile) == FONT_OK);
    assert(last_pid > 0 && waitpid(last_pid, &status, WNOHANG) == -1 && errno == ECHILD);

    /* A serialized retry with an earlier snapshot must reuse the latest
     * published face record and never overwrite it. */
    const font_family *latest;
    before = spawns;
    mark = base_arena_mark(bank);
    assert(font_resolve(bank, initial, key, NULL, &latest) == FONT_OK && latest == with_face);
    assert(base_arena_mark(bank) == mark && spawns == before);

    const font_key absent = {BYTES("\xf4\x8f\xbf\xbf"), 1, FONT_TEXT};
    assert(font_resolve(bank, with_face, absent, NULL, &latest) == FONT_MISSING);
    assert(base_arena_mark(bank) == mark && !latest && spawns == before + 1);
    puts("font_system: helper unavailable, child reaped on success and cancellation, immutable snapshots and exhausted coverage");

    base_arena_reset_to_mark(bank, 0);
    font_limits tight = limits;
    --tight.face_bytes;
    assert(font_prepare(bank, &req, &tight, NULL, &initial, &notice) == FONT_OK);
    mark = base_arena_mark(bank);
    assert(font_resolve(bank, initial, key, NULL, &latest) == FONT_CAPACITY);
    assert(!latest && base_arena_mark(bank) == mark);
    assert(font_resolve(bank, initial, absent, NULL, &latest) == FONT_MISSING);
    assert(!latest && base_arena_mark(bank) == mark);
    puts("font_system: one-byte-short aggregate capacity rolls back");

    req.fallback_chain = (font_bytes)BYTES("file:" NOTO "\nfile:" NOTO "\nsublimite missing family");
    base_arena_reset_to_mark(bank, 0);
    assert(font_prepare(bank, &req, &limits, NULL, &initial, &notice) == FONT_OK);
    assert(initial->count == 2 && initial->bytes == limits.face_bytes && notice.skipped_fallbacks == 1);
    const font_key copyright = {BYTES("©"), 1, FONT_TEXT};
    font_plan plan;
    size_t visits = limits.max_shape_visits;
    assert(font_plan_key(initial, copyright, &visits, &plan) == FONT_OK);
    assert(plan.glyphs[0].face == initial->faces);
    const font_key smiling_text = {key.cluster, 2, FONT_TEXT};
    assert(font_plan_key(initial, smiling_text, &visits, &plan) == FONT_OK);
    assert(plan.glyphs[0].face == initial->faces + 1);
    puts("font_system: primary then configured coverage, identity dedup at aggregate capacity");
}

static uint32_t read32(const uint8_t *p)
{
    return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 | (uint32_t)p[2] << 8 | p[3];
}

static void write32(uint8_t *p, uint32_t n)
{
    for (size_t i = 0; i < 4; ++i) p[i] = (uint8_t)(n >> (24u - 8u * i));
}

static void color_fallback(base_arena *bank, base_arena *scratch, const char *root)
{
    enum { NOTO_BYTES = 1982596 };
    FILE *fixture = fopen(NOTO, "rb");
    uint8_t *data = malloc(NOTO_BYTES);
    assert(data && fixture && fread(data, 1, NOTO_BYTES, fixture) == NOTO_BYTES);
    assert(fclose(fixture) == 0);
    font_face face;
    assert(font_face_validate(&face, (font_bytes){data, NOTO_BYTES}, 0, NULL) == FONT_OK);
    uint32_t glyph = font_face_glyph(&face, 0x1f600);
    assert(glyph);
    const uint8_t *loca = data + face.info.loca;
    size_t at = (size_t)face.info.glyf + (face.info.indexToLocFormat ?
        read32(loca + 4 * glyph) :
        2u * ((uint32_t)loca[2 * glyph] * 256u + loca[2 * glyph + 1]));
    data[at] = data[at + 1] = 0; /* Keep the cmap hit but remove its outline. */
    uint32_t layer = font_face_glyph(&face, 0x1f601);
    assert(layer);
    /* Reuse space from name and post to give the now-inkless glyph a
     * monochrome layer with one CPAL color. OpenType COLR v0: one base
     * record at byte 14, one layer at byte 20. CPAL v0: one BGRA entry. */
    const uint8_t colr[] = {
        0, 0, 0, 1, 0, 0, 0, 14, 0, 0, 0, 20, 0, 1,
        (uint8_t)(glyph >> 8), (uint8_t)glyph, 0, 0, 0, 1,
        (uint8_t)(layer >> 8), (uint8_t)layer, 0, 0,
    };
    const uint8_t cpal[] = {
        0, 0, 0, 1, 0, 1, 0, 1, 0, 0, 0, 14, 0, 0, 0x00, 0x9f, 0xff, 0xff,
    };
    unsigned tables = (unsigned)data[4] * 256u + data[5];
    bool palette = false, layers = false;
    for (size_t i = 0; i < tables; ++i) {
        uint8_t *entry = data + 12 + 16 * i;
        if (!memcmp(entry, "name", 4)) {
            assert(read32(entry + 12) >= sizeof colr);
            memcpy(data + read32(entry + 8), colr, sizeof colr);
            memcpy(entry, "COLR", 4);
            write32(entry + 12, sizeof colr);
            layers = true;
        } else if (!memcmp(entry, "post", 4)) {
            assert(read32(entry + 12) >= sizeof cpal);
            memcpy(data + read32(entry + 8), cpal, sizeof cpal);
            memcpy(entry, "CPAL", 4);
            write32(entry + 12, sizeof cpal);
            palette = true;
        }
    }
    assert(layers && palette);
    char path[OS_NAME_MAX], chain[OS_PATH_MAX];
    int n = snprintf(path, sizeof path, "%s/color.ttf", root);
    assert(n > 0 && (size_t)n < sizeof path);
    FILE *color = fopen(path, "wb");
    assert(color && fwrite(data, 1, NOTO_BYTES, color) == NOTO_BYTES && fclose(color) == 0);
    free(data);
    n = snprintf(chain, sizeof chain, "file:%s\nfile:" NOTO, path);
    assert(n > 0 && (size_t)n < sizeof chain);
    font_request req = {.px = 15, .fallback_chain = {(const uint8_t *)chain, (size_t)n}};
    font_limits limits = {3, 2 * NOTO_BYTES, 1u << 16, 8, 512, 32768, 16, 30};
    font_notice notice;
    font_family *family;
    base_arena_reset_to_mark(bank, 0);
    font_rc rc = font_prepare(bank, &req, &limits, NULL, &family, &notice);
    assert(unlink(path) == 0);
    assert(rc == FONT_OK && !notice.skipped_fallbacks && family->count == 3 && family->faces[1].color);
    const font_key text = {BYTES("😀︎"), 2, FONT_TEXT};
    uint8_t tile[2 * 16 * 30]; /* Both spans of the larger signed bake. */
    size_t stride = 2 * font_ascii(family)->cell.width;
    assert(font_compose(scratch, family, text, tile, stride, sizeof tile) == FONT_OK);
    font_plan plan;
    size_t visits = limits.max_shape_visits;
    const font_key with_outline = {BYTES("😁︎"), 2, FONT_TEXT};
    assert(font_plan_key(family, with_outline, &visits, &plan) == FONT_OK);
    assert(plan.glyphs[0].face == family->faces + 1);
    puts("font_system: color-only glyph yields to the next text outline");
}

/* A color face keeps its characters that are blank by definition. The next
 * face with ink is only for a glyph that should have some. */
static void color_blanks(base_arena *bank, base_arena *scratch, const char *root)
{
    static const char dejavu[] = "fuzz/corpus/font/DejaVuSansMono.ttf";
    enum { DEJAVU_BYTES = 343140 };
    uint8_t *data = malloc(DEJAVU_BYTES);
    FILE *fixture = fopen(dejavu, "rb");
    assert(data && fixture && fread(data, 1, DEJAVU_BYTES, fixture) == DEJAVU_BYTES);
    assert(fclose(fixture) == 0);
    unsigned tables = (unsigned)data[4] * 256u + data[5], renamed = 0;
    for (size_t i = 0; i < tables; ++i)
        if (!memcmp(data + 12 + 16 * i, "post", 4)) {
            memcpy(data + 12 + 16 * i, "COLR", 4);
            ++renamed;
        }
    assert(renamed == 1);
    char path[OS_NAME_MAX];
    int n = snprintf(path, sizeof path, "%s/blank.ttf", root);
    assert(n > 0 && (size_t)n < sizeof path);
    FILE *out = fopen(path, "wb");
    assert(out && fwrite(data, 1, DEJAVU_BYTES, out) == DEJAVU_BYTES && fclose(out) == 0);
    free(data);
    font_request req = {.px = 15, .file = {(const uint8_t *)path, (size_t)n}};
    font_limits limits = {1, DEJAVU_BYTES, 1u << 16, 8, 512, 32768, 16, 30};
    font_notice notice;
    font_family *family;
    base_arena_reset_to_mark(bank, 0);
    font_rc rc = font_prepare(bank, &req, &limits, NULL, &family, &notice);
    assert(unlink(path) == 0);
    assert(rc == FONT_OK && notice.primary == FONT_OK && family->faces[0].color);
    uint8_t tile[2 * 16 * 30];
    size_t stride = 2 * font_ascii(family)->cell.width;
    const font_key blanks[] = {
        {BYTES("\xc2\xa0"), 1, FONT_TEXT},     /* U+00A0 */
        {BYTES("\xe2\x80\x83"), 1, FONT_TEXT}, /* U+2003 */
        {BYTES("\xe2\x80\xaf"), 1, FONT_TEXT}, /* U+202F */
    };
    for (size_t i = 0; i < sizeof blanks / sizeof *blanks; ++i)
        assert(font_compose(scratch, family, blanks[i], tile, stride, sizeof tile) == FONT_EMPTY);
    puts("font_system: a color face keeps its blank characters");
}

static void inherited_sigchld(void)
{
    /* The isolated Fontconfig config in the test owns this one known family. */
    struct sigaction action = {.sa_handler = SIG_IGN};
    assert(sigemptyset(&action.sa_mask) == 0);
    assert(sigaction(SIGCHLD, &action, NULL) == 0);
    font_match match;
    assert(font_match_family((font_bytes)BYTES("Noto Emoji"), NULL, &match) == FONT_OK);
    assert(strstr(match.path, NOTO));
}

static void ordered_indices(base_arena *bank, const char *root)
{
    /* A TTC 1.0 header with two indices into the same validated Noto bytes.
     * The chain reverses the order of the two indices in the TTC directory. */
    enum { HEADER = 20, NOTO_BYTES = 1982596 };
    uint8_t *data = malloc(NOTO_BYTES + HEADER);
    FILE *fixture = fopen(NOTO, "rb");
    if (!data || !fixture) {
        fprintf(stderr, "font_system_test: cannot read " NOTO "\n");
        exit(1);
    }
    assert(fread(data + HEADER, 1, NOTO_BYTES, fixture) == NOTO_BYTES);
    assert(fgetc(fixture) == EOF && !ferror(fixture) && fclose(fixture) == 0);
    memcpy(data, "ttcf", 4);
    write32(data + 4, 0x10000);
    write32(data + 8, 2);
    write32(data + 12, HEADER);
    write32(data + 16, HEADER);
    unsigned tables = (unsigned)data[HEADER + 4] * 256u + data[HEADER + 5];
    for (size_t i = 0; i < tables; ++i) {
        uint8_t *table_offset = data + HEADER + 12 + i * 16 + 8;
        write32(table_offset, read32(table_offset) + HEADER);
    }
    char path[OS_NAME_MAX], chain[OS_PATH_MAX];
    int n = snprintf(path, sizeof path, "%s/ordered.ttc", root);
    assert(n > 0 && (size_t)n < sizeof path);
    FILE *out = fopen(path, "wb");
    assert(out && fwrite(data, 1, NOTO_BYTES + HEADER, out) == NOTO_BYTES + HEADER);
    assert(fclose(out) == 0);
    free(data);
    n = snprintf(chain, sizeof chain, "file:%s#1\nfile:%s#0", path, path);
    assert(n > 0 && (size_t)n < sizeof chain);
    font_request req = {.px = 15, .fallback_chain = {(const uint8_t *)chain, (size_t)n}};
    font_limits limits = {3, NOTO_BYTES + HEADER, 1u << 16, 8, 512, 32768, 16, 30};
    font_notice notice;
    font_family *family;
    base_arena_reset_to_mark(bank, 0);
    font_rc rc = font_prepare(bank, &req, &limits, NULL, &family, &notice);
    assert(unlink(path) == 0);
    assert(rc == FONT_OK && !notice.skipped_fallbacks && family->count == 3);
    assert(family->faces[1].bytes.data == family->faces[2].bytes.data);
    assert(family->bytes == NOTO_BYTES + HEADER && family->faces[2].index == 0);
    font_plan plan;
    size_t visits = limits.max_shape_visits;
    assert(font_plan_key(family, (font_key){BYTES("😀"), 2, FONT_EMOJI}, &visits, &plan) == FONT_OK);
    assert(plan.glyphs[0].face->index == 1);
    puts("font_system: TTC indices share bytes and retain declaration order");
}

/* U+100000 and up: private use, which the fixture's fonts leave out. */
static font_rc absent(base_arena *bank, const font_family *family, unsigned i)
{
    const uint8_t utf8[] = {0xf4, 0x80, (uint8_t)(0x80 + i / 64u), (uint8_t)(0x80 + i % 64u)};
    const font_family *extended;
    return font_resolve(bank, family, (font_key){{utf8, sizeof utf8}, 1, FONT_TEXT}, NULL, &extended);
}

static font_family *embedded(base_arena *bank, const font_limits *limits)
{
    font_request req = {.px = 15};
    font_notice notice;
    font_family *family;
    base_arena_reset_to_mark(bank, 0);
    assert(font_prepare(bank, &req, limits, NULL, &family, &notice) == FONT_OK);
    spawns = lists = matches = 0;
    return family;
}

/* A character no font has costs no process of its own (v2-cac). */
static void one_query(base_arena *bank)
{
    const font_limits limits = {3, 1982596u, 1u << 16, 8, 512, 32768, 16, 30};
    font_family *family = embedded(bank, &limits);
    enum { ABSENT = 256 }; /* the bead's count */
    for (unsigned i = 0; i < ABSENT; ++i) assert(absent(bank, family, i) == FONT_MISSING);
    printf("font_system: %d absent characters: %u fc-list, %u fc-match\n", ABSENT, lists, matches);
    assert(fflush(stdout) == 0);
    assert(lists == 1 && matches == 0 && spawns == 1);

    const font_key smile = {BYTES("😀"), 2, FONT_EMOJI};
    const font_family *extended;
    assert(font_resolve(bank, family, smile, NULL, &extended) == FONT_OK && extended->count == 2);
    assert(lists == 1 && matches == 1);
}

/* An answer that cannot be read says nothing: fc-match is asked, as before. */
static void unreadable_query(base_arena *bank)
{
    static const char *const answers[] = {
        "exit 0", "echo 20-7e; exit 1", "printf '20-7e'", "echo 20-7e; printf 'a0-'", "echo 20-7e; echo file",
        "echo '30-39 20-29'", "echo 20-110000", "echo 7e-20", "echo '20  30'", "kill -9 $$",
    };
    const font_limits limits = {3, 1982596u, 1u << 16, 8, 512, 32768, 16, 30};
    const font_key smile = {BYTES("😀"), 2, FONT_EMOJI};
    for (size_t i = 0; i < sizeof answers / sizeof *answers; ++i) {
        font_family *family = embedded(bank, &limits);
        const font_family *extended;
        list_script = answers[i];
        assert(absent(bank, family, 0) == FONT_MISSING && lists == 1 && matches == 1);
        assert(font_resolve(bank, family, smile, NULL, &extended) == FONT_OK);
        assert(lists == 1 && matches == 2);
    }
    /* Readable, with a font that has no character at all. */
    font_family *family = embedded(bank, &limits);
    list_script = "echo; echo 20-7e; echo";
    assert(absent(bank, family, 0) == FONT_MISSING && lists == 1 && matches == 0);

    /* The ends of a range belong to it, on every line and at a line's end. */
    static const struct { const char *answer; bool has; } ends[] = {
        {"echo 20-7e 1f600", true}, {"echo 1f600; echo 20-7e", true}, {"echo 1f5f0-1f600", true},
        {"echo 1f600-1f610", true}, {"echo 20-1f5ff 1f601-10ffff; echo 7e", false},
    };
    for (size_t i = 0; i < sizeof ends / sizeof *ends; ++i) {
        family = embedded(bank, &limits);
        const font_family *extended;
        list_script = ends[i].answer;
        assert(font_resolve(bank, family, smile, NULL, &extended) == (ends[i].has ? FONT_OK : FONT_MISSING));
        assert(lists == 1 && matches == ends[i].has);
    }
    list_script = NULL;

    /* A cancelled query is asked again. */
    family = embedded(bank, &limits);
    work_slot slot = {0};
    work_ctx cancel = {.slot = &slot};
    cancel_when_spawned = &slot;
    const font_family *extended;
    assert(font_resolve(bank, family, smile, &cancel, &extended) == FONT_CANCELLED);
    cancel_when_spawned = NULL;
    assert(lists == 1 && matches == 0);
    assert(absent(bank, family, 0) == FONT_MISSING && lists == 2 && matches == 0);
    puts("font_system: an unreadable list falls back to fc-match, a cancelled one is asked again");
}

/* On this machine's fonts: the face that joins is the one fc-match names for
 * the character alone. Both directions, so that kana and Han each come first. */
static void same_font(void)
{
    static const struct { const char *utf8; uint32_t cp, span; } sample[] = {
        {"ド", 0x30c9, 2}, {"撮", 0x64ae, 2}, {"가", 0xac00, 2}, {"Ж", 0x416, 1}, {"א", 0x5d0, 1},
        {"ع", 0x639, 1}, {"अ", 0x905, 1}, {"ก", 0xe01, 1}, {"ა", 0x10d0, 1}, {"አ", 0x12a0, 1},
        {"∮", 0x222e, 1}, {"𝔄", 0x1d504, 1}, {"𠀀", 0x20000, 2}, {"の", 0x306e, 2},
    };
    enum { SAMPLE = sizeof sample / sizeof *sample };
    /* The application's grants: 128 MiB of faces (src/app/app_window.c). */
    const font_limits limits = {31, (size_t)128 << 20, (size_t)2 << 20, 31, 512, 32768, 32, 60};
    base_arena bank;
    assert(unsetenv("FONTCONFIG_FILE") == 0);
    assert(base_arena_init(&bank, (size_t)136 << 20) == 0); /* the faces, metadata and scratch */
    for (unsigned way = 0; way < 2; ++way) {
        const font_family *now = embedded(&bank, &limits);
        unsigned joined = 0, asked = 0;
        for (size_t k = 0; k < SAMPLE; ++k) {
            size_t i = way ? SAMPLE - 1 - k : k;
            const font_key key = {{(const uint8_t *)sample[i].utf8, strlen(sample[i].utf8)},
                                  sample[i].span, FONT_TEXT};
            font_plan plan;
            size_t visits = limits.max_shape_visits;
            if (font_plan_key(now, key, &visits, &plan) != FONT_NEED_FACE) continue;
            font_match match;
            font_rc want = font_match_scalar(sample[i].cp, FONT_TEXT, NULL, &match);
            unsigned before = matches;
            const font_family *next;
            font_rc got = font_resolve(&bank, now, key, NULL, &next);
            asked += matches - before;
            if (want == FONT_MISSING) {
                if (sample[i].cp == 0x30c9 || sample[i].cp == 0x64ae || sample[i].cp == 0x306e) {
                    fprintf(stderr, "font_system_test: this machine needs a font with kana and Han\n");
                    exit(1);
                }
                assert(got == FONT_MISSING && matches == before);
                continue;
            }
            assert(want == FONT_OK);
            if (got != FONT_OK) { /* a font the editor refuses is refused after fc-match named it */
                assert(matches > before);
                continue;
            }
            const font_face *face = next->faces + next->count - 1;
            assert(next->count == now->count + 1 && face->index == match.index);
            FILE *file = fopen(match.path, "rb");
            uint8_t *data = malloc(face->bytes.len);
            assert(file && data && fread(data, 1, face->bytes.len, file) == face->bytes.len);
            assert(fgetc(file) == EOF && fclose(file) == 0);
            assert(!memcmp(data, face->bytes.data, face->bytes.len));
            free(data);
            now = next;
            ++joined;
        }
        assert(lists == 1 && joined);
        printf("font_system: %u faces joined as fc-match chooses, %u questions\n", joined, asked);
    }
    base_arena_free(&bank);
}

int main(int argc, char **argv)
{
    char root[] = "build/font-system-XXXXXX", config[OS_PATH_MAX];
    setup_config(root, config, sizeof config);
    if (argc == 2 && !strcmp(argv[1], "sigchld")) {
        inherited_sigchld();
        return 0;
    }
    base_arena bank, scratch;
    assert(base_arena_init(&bank, 4u << 20) == 0); /* One Noto face plus metadata and scratch. */
    assert(base_arena_init(&scratch, 1u << 16) == 0);
    if (argc == 2 && !strcmp(argv[1], "query")) {
        one_query(&bank);
        return 0;
    }
    assert(argc == 1);
    status_test(&bank, &scratch);
    one_query(&bank);
    unreadable_query(&bank);
    ordered_indices(&bank, root);
    color_fallback(&bank, &scratch, root);
    color_blanks(&bank, &scratch, root);
    same_font();
    assert(setenv("FONTCONFIG_FILE", config, 1) == 0);
    inherited_sigchld();
    base_arena_free(&scratch);
    base_arena_free(&bank);
}
