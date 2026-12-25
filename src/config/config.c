#include "config/config.h"

#include <math.h>
#include <string.h>

#include "config/toml.h"
#include "os/os.h"

#define FONT_SIZE "font.size"
#define DEFAULT "font size 10 pt"
#define NOTE_ABSENT "No config.toml: " DEFAULT
#define NOTE_UNREADABLE "config.toml cannot be read: " DEFAULT
#define NOTE_INVALID "config.toml may hold only font.size, in points above 0: " DEFAULT
_Static_assert((int)CONFIG_FONT_POINTS == 10, "the notes name the default");

/* The parser's room follows from the one setting: one name, and one entry
 * (duplicates and other keys are refused anyway). A page of file (P, 4096)
 * leaves the rest to comments. */
enum { NAME = sizeof FONT_SIZE, ENTRIES = 1, SOURCE = 4096, PATH = 4096 };

static config_settings fallback(const char *note)
{
    return (config_settings){CONFIG_FONT_POINTS, note};
}

/* Reads the whole file, or SOURCE + 1 bytes of a longer one. */
static os_err read_file(uint8_t *out, size_t *length)
{
    char path[PATH];
    os_dir dir = OS_DIR_INIT;
    os_file file = OS_FILE_INIT;
    os_stat st;
    os_err e = os_app_dir(OS_APP_CONFIG, path, sizeof path);
    if (e == OS_OK) e = os_dir_open(&dir, path);
    /* A pipe would block the open, and has no end to read to. */
    if (e == OS_OK) e = os_file_open_at(&file, &dir, "config.toml", OS_OPEN_READ | OS_OPEN_NONBLOCK);
    if (e == OS_OK) e = os_file_stat(&file, &st);
    if (e == OS_OK && st.kind != OS_KIND_FILE) e = OS_E_NOTSUP;
    *length = 0;
    for (size_t got = 1; e == OS_OK && got && *length <= SOURCE; *length += got)
        e = os_file_read(&file, out + *length, SOURCE + 1 - *length, &got);
    os_file_close(&file);
    os_dir_close(&dir);
    return e;
}

static int visit(void *ctx, const char *path, const config_toml_value *value)
{
    double *points = ctx;
    if (strcmp(path, FONT_SIZE)) return CONFIG_TOML_ERR_VALUE;
    if (value->type == CONFIG_TOML_INTEGER) *points = (double)value->integer;
    else if (value->type == CONFIG_TOML_FLOAT) *points = value->number;
    else return CONFIG_TOML_ERR_VALUE;
    return isfinite(*points) && *points > 0 ? CONFIG_TOML_OK : CONFIG_TOML_ERR_VALUE;
}

config_settings config_load(void)
{
    uint8_t source[SOURCE + 1];
    size_t length;
    os_err e = read_file(source, &length);
    if (e != OS_OK) return fallback(e == OS_E_NOENT ? NOTE_ABSENT : NOTE_UNREADABLE);
    char table[NAME], path[NAME], text[NAME], seen[ENTRIES * NAME], declared[ENTRIES * NAME];
    size_t scopes[ENTRIES];
    const char *strings[1];
    config_toml_scratch scratch = {table, path, text, seen, declared, scopes, strings,
                                   {NAME, ENTRIES, sizeof text, 1, SOURCE}};
    double points = CONFIG_FONT_POINTS;
    if (config_toml_parse(source, length, &scratch, visit, &points, NULL) != CONFIG_TOML_OK) return fallback(NOTE_INVALID);
    return (config_settings){points, NULL};
}
