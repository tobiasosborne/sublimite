/* config_load over real files in a private XDG_CONFIG_HOME under build/. */
#include "config/config.h"

#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static int failures;
#define T(c) do { if (!(c)) { fprintf(stderr, "config_settings_test:%d: FAIL %s\n", __LINE__, #c); failures++; } } while (0)

static char root[256], file[512];

static config_settings with(const char *text, size_t n)
{
    FILE *f = fopen(file, "wb");
    if (!f || fwrite(text, 1, n, f) != n || fclose(f)) abort();
    return config_load();
}
static bool accepts(const char *text, double points)
{
    config_settings s = with(text, strlen(text));
    return s.font_points == points && !s.note;
}
static const char *refused(const char *text, size_t n)
{
    config_settings s = with(text, n);
    return s.font_points == CONFIG_FONT_POINTS ? s.note : NULL;
}
#define REFUSES(s) (refused(s, sizeof(s) - 1) != NULL)

int main(void)
{
    char cwd[128], dir[384], v1[512];
    if (!getcwd(cwd, sizeof cwd)) return 1;
    (void)mkdir("build", 0700);
    snprintf(root, sizeof root, "%s/build/config_settings_test.%ld", cwd, (long)getpid());
    snprintf(dir, sizeof dir, "%s/%s", root, EDIT_APP_ID);
    snprintf(file, sizeof file, "%s/config.toml", dir);
    snprintf(v1, sizeof v1, "%s/%.9s", root, EDIT_APP_ID); /* v1's directory: the name without -v2 */
    if (mkdir(root, 0700) || setenv("XDG_CONFIG_HOME", root, 1)) return 1;

    config_settings none = config_load(); /* not even a directory */
    T(none.font_points == CONFIG_FONT_POINTS && !none.note); /* no file is no problem */
    char other[600];
    snprintf(other, sizeof other, "%s/config.toml", v1);
    T(!mkdir(v1, 0700));
    FILE *f = fopen(other, "wb");
    T(f && fputs("font.size = 33\n", f) >= 0 && !fclose(f));
    T(config_load().font_points == CONFIG_FONT_POINTS); /* v1's file is not ours */
    T(!mkdir(dir, 0700));
    none = config_load();
    T(none.font_points == CONFIG_FONT_POINTS && !none.note); /* no file is no problem */

    T(accepts("", CONFIG_FONT_POINTS));
    T(accepts("# nothing yet\n", CONFIG_FONT_POINTS));
    T(accepts("font.size = 12\n", 12));
    T(accepts("[font]\nsize = 11.5 # points\n", 11.5));
    T(accepts("\"font\".\"size\" = 9", 9));

    T(REFUSES("font.size = 0"));
    T(REFUSES("font.size = -3"));
    T(REFUSES("font.size = 1e999"));
    T(REFUSES("font.size = \"12\""));
    T(REFUSES("font.size = true"));
    T(REFUSES("font.size = [\"12\"]"));
    T(REFUSES("font.size ="));
    T(REFUSES("font.size = 12\nfont.size = 13"));
    T(REFUSES("theme = 1"));
    T(REFUSES("font.size = 12\ntheme = \"dark\""));
    T(REFUSES("theme = 3\nfont.size = 12"));
    T(REFUSES("a_key_far_longer_than_any_setting = 1"));
    T(REFUSES("font.size = 12\0"));
    static char large[1 << 16];
    memset(large, '\n', sizeof large);
    memcpy(large, "font.size = 12", 14);
    T(refused(large, sizeof large) != NULL);

    T(!unlink(file) && !mkdir(file, 0700)); /* a directory in its place */
    config_settings s = config_load();
    T(s.font_points == CONFIG_FONT_POINTS && s.note);
    T(!rmdir(file) && !mkfifo(file, 0600)); /* a pipe must not hang the start */
    s = config_load();
    T(s.font_points == CONFIG_FONT_POINTS && s.note);
    T(!unlink(file));
    if (getuid()) {
        (void)with("font.size = 12", 14);
        T(!chmod(file, 0));
        s = config_load();
        T(s.font_points == CONFIG_FONT_POINTS && s.note);
        T(!unlink(file));
    }
    T(!unlink(other) && !rmdir(v1) && !rmdir(dir) && !rmdir(root));
    if (failures) return 1;
    puts("config_settings_test: passed");
    return 0;
}
