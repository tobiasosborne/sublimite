#include "x11/xcursor.h"
#include "xcursor_fixture.h"
#include "os/os.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* v1 fixture, local paths and an arena for file bytes. A36: files contain
 * only the short inheritance line and one cursor fixture (under 256 B). */
int main(void)
{
    uint8_t bytes[256];
    size_t n = test_xcursor_fixture(bytes);
    xcursor_image im = {0};
    ASSERT(x11_xcursor_decode(bytes, n, 24, &im) && im.nominal == 16);
    ASSERT(x11_xcursor_decode(bytes, n, 31, &im) && im.nominal == 32 &&
           im.width == 2 && im.height == 2 && im.xhot == 1 && im.yhot == 1 && im.pixels[0] == 1);
    /* P: file and TOC, then both candidate image headers and pixels. */
    for (size_t i = 0; i < 16u + 3u * 12u + 2u * (36u + 2u * 2u * 4u); i++)
        ASSERT(!x11_xcursor_decode(bytes, i, 32, &im));
    test_xcursor_word(bytes + 12, UINT32_MAX);
    ASSERT(!x11_xcursor_decode(bytes, n, 32, &im));
    (void)test_xcursor_fixture(bytes);

    char root[] = "build/xcursor-test-XXXXXX";
    ASSERT(mkdtemp(root));
    const char *dirs[] = {".icons", ".icons/child", ".icons/parent", ".icons/parent/cursors"};
    char path[OS_PATH_MAX];
    for (size_t i = 0; i < sizeof dirs / sizeof dirs[0]; i++) {
        (void)snprintf(path, sizeof path, "%s/%s", root, dirs[i]);
        ASSERT(mkdir(path, 0700) == 0);
    }
    const char *entries[] = {".icons/child/index.theme", ".icons/parent/cursors/xterm"};
    (void)snprintf(path, sizeof path, "%s/%s", root, entries[0]);
    FILE *f = fopen(path, "w");
    ASSERT(f && fputs("[Icon Theme]\nInherits=child, parent\n", f) >= 0);
    ASSERT(fclose(f) == 0);
    (void)snprintf(path, sizeof path, "%s/%s", root, entries[1]);
    f = fopen(path, "wb");
    ASSERT(f && fwrite(bytes, 1, n, f) == n);
    ASSERT(fclose(f) == 0);

    base_arena storage;
    ASSERT(x11_xcursor_load(root, "child", "xterm", 32, &im, &storage));
    ASSERT(im.nominal == 32);
    base_arena_free(&storage);
    ASSERT(!x11_xcursor_load(root, "child", "missing", 32, &im, &storage));
    for (size_t i = 0; i < sizeof entries / sizeof entries[0]; i++) {
        (void)snprintf(path, sizeof path, "%s/%s", root, entries[i]);
        ASSERT(unlink(path) == 0);
    }
    for (size_t i = sizeof dirs / sizeof dirs[0]; i > 0; i--) {
        (void)snprintf(path, sizeof path, "%s/%s", root, dirs[i - 1]);
        ASSERT(rmdir(path) == 0);
    }
    ASSERT(rmdir(root) == 0);

    char theme[OS_NAME_MAX];
    uint32_t size;
    const char resources[] = "Xcursor.theme: resource-theme\nXcursor.size: 36\nXft.dpi: 192\n";
    x11_xcursor_settings(resources, sizeof resources - 1, "env-theme", "48", theme, sizeof theme, &size);
    ASSERT(!strcmp(theme, "env-theme") && size == 48);
    x11_xcursor_settings(resources, sizeof resources - 1, NULL, NULL, theme, sizeof theme, &size);
    ASSERT(!strcmp(theme, "resource-theme") && size == 36);
    x11_xcursor_settings("Xft.dpi: 192", sizeof "Xft.dpi: 192" - 1, NULL, NULL, theme, sizeof theme, &size);
    ASSERT(!strcmp(theme, "default") && size == 48);
    puts("xcursor: nominal size, truncation, cycle-safe inheritance and resource precedence passed");
}
