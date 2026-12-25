/* L4 config: the settings of the trial, read once at start. */
#ifndef CONFIG_CONFIG_H
#define CONFIG_CONFIG_H

/* v1's EDITOR_FONT_DEFAULT_PT, the size in daily use. */
#define CONFIG_FONT_POINTS 10.0

typedef struct config_settings {
    double font_points; /* finite and above zero. plat_em_px caps the pixels */
    const char *note;   /* start of a line for the status row, constant, or NULL: the
                         * caller ends it with the size in use, which it may override */
} config_settings;

/* Reads font.size from config.toml in the app's own config directory
 * (OS_APP_CONFIG). Always answers: without a file the default comes back and
 * no note; when the file cannot be read or holds anything but a valid
 * font.size, the default comes back with a note. An empty file is valid. Cold: does file I/O. */
config_settings config_load(void);

#endif
