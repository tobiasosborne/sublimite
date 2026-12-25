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

int __real_posix_spawn(pid_t *, const char *, const posix_spawn_file_actions_t *,
                       const posix_spawnattr_t *, char *const [], char *const []);

int __wrap_posix_spawn(pid_t *pid, const char *path, const posix_spawn_file_actions_t *actions,
                       const posix_spawnattr_t *attrs, char *const argv[], char *const env[])
{
    ++spawns;
    if (missing_helper) return ENOENT;
    int rc = __real_posix_spawn(pid, path, actions, attrs, argv, env);
    if (!rc) last_pid = *pid;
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
    assert(font_resolve(bank, initial, key, NULL, &with_face) == FONT_OK);
    assert(with_face && with_face != initial && initial->count == 1 && with_face->count == 2);
    assert(with_face->faces == initial->faces && with_face->bytes == limits.face_bytes);
    assert(font_ascii(initial)->r8.data == font_ascii(with_face)->r8.data);
    assert(font_compose(scratch, initial, key, tile, stride, sizeof tile) == FONT_NEED_FACE);
    assert(font_compose(scratch, with_face, key, tile, stride, sizeof tile) == FONT_OK);
    int status;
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
    puts("font_system: helper unavailable, reaped child, immutable snapshots and exhausted coverage");

    base_arena_reset_to_mark(bank, 0);
    font_limits tight = limits;
    --tight.face_bytes;
    assert(font_prepare(bank, &req, &tight, NULL, &initial, &notice) == FONT_OK);
    mark = base_arena_mark(bank);
    assert(font_resolve(bank, initial, key, NULL, &latest) == FONT_CAPACITY);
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

int main(void)
{
    char root[] = "build/font-system-XXXXXX", config[OS_PATH_MAX];
    setup_config(root, config, sizeof config);
    base_arena bank, scratch;
    assert(base_arena_init(&bank, 4u << 20) == 0); /* One Noto face plus metadata and scratch. */
    assert(base_arena_init(&scratch, 1u << 16) == 0);
    status_test(&bank, &scratch);
    base_arena_free(&scratch);
    base_arena_free(&bank);
}
