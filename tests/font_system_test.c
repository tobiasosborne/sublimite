#include "font/private.h"
#include <assert.h>
#include <errno.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#define BYTES(s) { (const uint8_t *)(s), sizeof(s) - 1 }
#define NOTO "tests/fixtures/fonts/NotoEmoji-wght.ttf"

static bool missing_helper;
static unsigned spawns;
static pid_t last_pid;
static work_slot *cancel_when_spawned;

int __real_posix_spawn(pid_t *, const char *, const posix_spawn_file_actions_t *,
                       const posix_spawnattr_t *, char *const [], char *const []);

int __wrap_posix_spawn(pid_t *pid, const char *path, const posix_spawn_file_actions_t *actions,
                       const posix_spawnattr_t *attrs, char *const argv[], char *const env[])
{
    ++spawns;
    if (missing_helper) return ENOENT;
    int rc = __real_posix_spawn(pid, path, actions, attrs, argv, env);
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
    if (!fixture || access("/usr/bin/fc-match", X_OK)) {
        fprintf(stderr, "font_system_test: required fixture %s or /usr/bin/fc-match missing\n", NOTO);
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
    unsigned before = spawns;
    assert(font_resolve(bank, initial, key, NULL, &with_face) == FONT_MISSING);
    assert(!with_face && base_arena_mark(bank) == mark && spawns == before + 1);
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

int main(void)
{
    char root[] = "build/font-system-XXXXXX", config[OS_PATH_MAX];
    setup_config(root, config, sizeof config);
    base_arena bank, scratch;
    assert(base_arena_init(&bank, 4u << 20) == 0); /* One Noto face plus metadata and scratch. */
    assert(base_arena_init(&scratch, 1u << 16) == 0);
    status_test(&bank, &scratch);
    ordered_indices(&bank, root);
    base_arena_free(&scratch);
    base_arena_free(&bank);
}
