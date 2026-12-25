/* The lane check-run: the shipped binary on a private Xvfb, driven by another
 * X client with real key events, judged by the file's bytes and by pixels.
 *
 *   preview_run BINARY FAULT.so DISPLAYS [CASE | PART/PARTS | alone]
 *
 * A picture is judged without a font of its own: the file shows the same
 * characters on another line, and typing must reproduce those cells. */
#include <dirent.h>
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sched.h>
#include <sys/mount.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <xcb/xcb.h>

#include "os/os.h"
#include "trace/trace.h"

/* (G) No single answer takes this long on a loaded box: a hang, not a
 * verdict on speed. */
#define PATIENCE_MS 20000
#define SCREEN_W 1920
#define SCREEN_H 1200
#define BUILT_IN_CELL_H 15     /* (P) src/font/atlas_ascii_15.h */

static pid_t xvfb, editor;
static char root[512], display[16];
static const char *binary, *fault, *displays, *running = "start";
static xcb_connection_t *x;
static xcb_window_t top, window;

static void stop(pid_t *pid)
{
    if (*pid <= 0) return;
    (void)kill(*pid, SIGKILL);
    (void)waitpid(*pid, NULL, 0);
    *pid = 0;
}

static void picture_save(const char *name);

static _Noreturn void fail(int line, const char *what)
{
    (void)fprintf(stderr, "preview_run: FAIL %s, line %d: %s\n", running, line, what);
    if (xvfb > 0) (void)kill(xvfb, SIGCONT);
    static bool twice;      /* the picture may be what failed */
    if (x && window && !twice) {
        twice = true;
        picture_save("failed.ppm");
    }
    stop(&editor);
    stop(&xvfb);
    exit(1);
}
#define CHECK(c) do { if (!(c)) fail(__LINE__, #c); } while (0)

static uint64_t now_ms(void)
{
    struct timespec t;
    (void)clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000u + (uint64_t)t.tv_nsec / 1000000u;
}
static void nap(void) { (void)usleep(5000); }

/* ---- the server ---------------------------------------------------------- */

static bool server_start(unsigned number)
{
    char lock[64], fd[16], geometry[32];
    (void)snprintf(lock, sizeof lock, "/tmp/.X%u-lock", number);
    if (access(lock, F_OK) == 0) return false;
    (void)snprintf(display, sizeof display, ":%u", number);
    (void)snprintf(geometry, sizeof geometry, "%dx%dx24", SCREEN_W, SCREEN_H);
    int ready[2];
    CHECK(pipe(ready) == 0);
    (void)snprintf(fd, sizeof fd, "%d", ready[1]);
    xvfb = fork();
    CHECK(xvfb >= 0);
    if (xvfb == 0) {
        (void)prctl(PR_SET_PDEATHSIG, SIGTERM);
        (void)close(ready[0]);
        int null = open("/dev/null", O_WRONLY);
        (void)dup2(null, 2);
        execlp("Xvfb", "Xvfb", display, "-displayfd", fd, "-screen", "0", geometry, "-dpi", "120",
               "-nolisten", "tcp", "-noreset", (char *)NULL);
        _exit(127);
    }
    (void)close(ready[1]);
    char digit = 0;
    while (read(ready[0], &digit, 1) == 1 && digit != '\n') { }
    (void)close(ready[0]);
    if (digit == '\n') return true;
    stop(&xvfb);
    return false;
}

typedef xcb_void_cookie_t (*fake_input)(xcb_connection_t *, uint8_t, uint8_t, uint32_t, xcb_window_t,
                                        int16_t, int16_t, uint8_t);
static fake_input fake;
static xcb_get_keyboard_mapping_reply_t *map;
static uint8_t first_code;

/* A button at a cell of the text; 0 only moves there. */
static void pointer(int row, int col, uint8_t button, bool down);
static void click(int row, int col, uint8_t button);
static uint32_t symbol(uint32_t cp) { return cp < 0x100u ? cp : UINT32_C(0x1000000) | cp; }

static uint8_t code_of(uint32_t sym)
{
    const xcb_keysym_t *s = xcb_get_keyboard_mapping_keysyms(map);
    unsigned per = map->keysyms_per_keycode;
    for (unsigned i = 0; i * per < map->length; i++)
        if (s[i * per] == sym) return (uint8_t)(first_code + i);
    return 0;
}

static void keys_read(void)
{
    const xcb_setup_t *s = xcb_get_setup(x);
    free(map);
    first_code = s->min_keycode;
    map = xcb_get_keyboard_mapping_reply(x, xcb_get_keyboard_mapping(x, first_code,
        (uint8_t)(s->max_keycode - first_code + 1)), NULL);
    CHECK(map);
}

/* The characters no key of the layout has get the free keycodes, before the
 * editor starts. */
static void keys_extend(const uint32_t *cp, size_t n)
{
    keys_read();
    const xcb_keysym_t *s = xcb_get_keyboard_mapping_keysyms(map);
    unsigned per = map->keysyms_per_keycode, count = map->length / per;
    for (unsigned i = count; i-- > 0 && n > 0;) {
        bool empty = true;
        for (unsigned k = 0; k < per; k++) empty &= s[i * per + k] == 0;
        if (!empty) continue;
        xcb_keysym_t pair[2] = { symbol(cp[n - 1u]), symbol(cp[n - 1u]) };
        (void)xcb_change_keyboard_mapping(x, 1, (uint8_t)(first_code + i), 2, pair);
        n--;
    }
    CHECK(n == 0);
    keys_read();
}

static void server_open(void)
{
    x = xcb_connect(display, NULL);
    CHECK(!xcb_connection_has_error(x));
    top = xcb_setup_roots_iterator(xcb_get_setup(x)).data->root;
    void *lib = dlopen("libxcb-xtest.so.0", RTLD_NOW);
    CHECK(lib);
    void *f = dlsym(lib, "xcb_test_fake_input");
    CHECK(f);
    memcpy(&fake, &f, sizeof fake);
}

static void press(uint8_t code, bool down)
{
    CHECK(code);
    (void)fake(x, down ? XCB_KEY_PRESS : XCB_KEY_RELEASE, code, 0, XCB_NONE, 0, 0, 0);
}

enum { CTRL = 0xffe3, SHIFT = 0xffe1, ENTER = 0xff0d, BACK = 0xff08, HOME = 0xff50, END = 0xff57, LEFT = 0xff51,
       UP = 0xff52, RIGHT = 0xff53, DOWN = 0xff54, PAGE_UP = 0xff55, PAGE_DOWN = 0xff56, ESC = 0xff1b, KP_ENTER = 0xff8d,
       ALT = 0xffe9 };    /* X11/keysymdef.h */

static void chord(uint32_t mod, uint32_t mod2, uint32_t sym)
{
    if (mod) press(code_of(mod), true);
    if (mod2) press(code_of(mod2), true);
    press(code_of(sym), true);
    press(code_of(sym), false);
    if (mod2) press(code_of(mod2), false);
    if (mod) press(code_of(mod), false);
    (void)xcb_flush(x);
}
static void key(uint32_t sym) { chord(0, 0, sym); }
static void type(const uint32_t *cp, size_t n)
{
    for (size_t i = 0; i < n; i++) key(symbol(cp[i]));
}

/* ---- the picture --------------------------------------------------------- */

typedef struct picture { uint32_t *px; int w, h; } picture;

/* Cells as the caret shows them: it stands on the first one at the start. */
static struct { int x, y, w, h; uint32_t caret; } cell;

static picture look(void)
{
    static uint32_t *copy;
    xcb_get_geometry_reply_t *g = xcb_get_geometry_reply(x, xcb_get_geometry(x, window), NULL);
    CHECK(g);
    picture p = { .w = g->width, .h = g->height };
    free(g);
    xcb_get_image_reply_t *i = xcb_get_image_reply(x, xcb_get_image(x, XCB_IMAGE_FORMAT_Z_PIXMAP, window,
        0, 0, (uint16_t)p.w, (uint16_t)p.h, UINT32_MAX), NULL);
    CHECK(i);
    size_t size = (size_t)p.w * (size_t)p.h * 4u;
    CHECK((size_t)xcb_get_image_data_length(i) >= size);
    copy = realloc(copy, size);
    CHECK(copy);
    memcpy(copy, xcb_get_image_data(i), size);
    free(i);
    for (size_t k = 0; k < size / 4u; k++) copy[k] &= 0xffffffu;
    p.px = copy;
    return p;
}

static void picture_save(const char *name)
{
    char path[600];
    (void)snprintf(path, sizeof path, "%s/%s", root, name);
    FILE *f = fopen(path, "wb");
    if (!f) return;
    picture p = look();
    (void)fprintf(f, "P6\n%d %d\n255\n", p.w, p.h);
    for (int i = 0; i < p.w * p.h; i++) {
        uint8_t rgb[3] = { (uint8_t)(p.px[i] >> 16), (uint8_t)(p.px[i] >> 8), (uint8_t)p.px[i] };
        (void)fwrite(rgb, 1, 3, f);
    }
    (void)fclose(f);
    (void)fprintf(stderr, "preview_run: picture %s\n", path);
}

static uint32_t at(const picture *p, int px, int py) { return p->px[py * p->w + px]; }

/* The caret's cell: a block of a colour nothing else has at the start. */
static bool caret_find(const picture *p, int *cx, int *cy)
{
    for (int py = 0; py < p->h; py++)
        for (int px = 0; px < p->w; px++)
            if (at(p, px, py) == cell.caret) {
                *cx = px;
                *cy = py;
                return true;
            }
    return false;
}

/* A saturated block between unsaturated text: blue far above red. The caret
 * stands in the text's first row, below the tabs, and both rows are a cell
 * high, so a block that is cut or drawn over is not on the grid it gives. Nor
 * is the first frame's built-in font the one that stays (P: 11 pt at 120 dpi
 * are 18 px). */
static bool calibrate(const picture *p)
{
    int x0 = p->w, y0 = p->h, x1 = -1, y1 = -1;
    for (int py = 0; py < p->h; py++)
        for (int px = 0; px < p->w; px++) {
            uint32_t c = at(p, px, py);
            if ((c & 0xffu) < ((c >> 16) & 0xffu) + 100u) continue;
            if (x1 < 0) cell.caret = c;
            if (c != cell.caret) continue;
            if (px < x0) x0 = px;
            if (px > x1) x1 = px;
            if (py < y0) y0 = py;
            if (py > y1) y1 = py;
        }
    if (x1 < 0) return false;
    cell.x = x0; cell.y = y0; cell.w = x1 - x0 + 1; cell.h = y1 - y0 + 1;
    return cell.w >= 4 && cell.h > BUILT_IN_CELL_H && cell.w < cell.h && cell.y == cell.h && cell.x % cell.w == 0;
}

static bool caret_at(const picture *p, int row, int col)
{
    int cx, cy;
    return caret_find(p, &cx, &cy) && cx >= cell.x + col * cell.w && cx < cell.x + (col + 1) * cell.w &&
           cy >= cell.y + row * cell.h && cy < cell.y + (row + 1) * cell.h;
}

static bool cells_same(const picture *p, int row, int other, int cols)
{
    for (int py = 0; py < cell.h; py++)
        for (int px = 0; px < cols * cell.w; px++)
            if (at(p, cell.x + px, cell.y + row * cell.h + py) !=
                at(p, cell.x + px, cell.y + other * cell.h + py)) return false;
    return true;
}

static bool inked(const picture *p, int row, int col)
{
    int px0 = cell.x + col * cell.w, py0 = cell.y + row * cell.h;
    uint32_t c = at(p, px0, py0);
    for (int py = 0; py < cell.h; py++)
        for (int px = 0; px < cell.w; px++)
            if (at(p, px0 + px, py0 + py) != c) return true;
    return false;
}

/* The messages the cases look for. The window shows them in the file's rows
 * too, which spares the harness a font: file() puts them there. */
#define ASK_REPLACE "Changed on disk. Ctrl+Enter replaces it"
#define ASK_PROTECTED "Write-protected. Ctrl+Enter replaces it"
#define ASK_BOTH "Changed on disk and write-protected. Ctrl+Enter replaces it"
#define ASK_DISCARD "Unsaved changes. Ctrl+Enter discards them and closes, Ctrl+S saves"
#define WIDEN "Widen the window to answer"
#define NEWS_AGAIN "Changed on disk again, nothing replaced. Ctrl+S asks again"
#define NEWS_CHANGED "Changed on disk, nothing replaced. Ctrl+S asks again"
#define NEWS_PROTECTED "Now write-protected, nothing replaced. Ctrl+S asks again"
#define NEWS_DELETED "Deleted on disk, nothing written. Ctrl+S asks again"
#define BACK_AGAIN "Unsaved text is back"
#define HAS_BESIDE "Unsaved text of this file is kept. Ctrl+PageDown shows it"
#define IS_BESIDE "Unsaved text. The file has changed since. Ctrl+S saves it as .recovered"
#define ASK_BOTH_TEXTS "Unsaved changes in 2 texts. Ctrl+Enter discards them and closes"
#define ASK_CLOSE "Unsaved changes. Ctrl+Enter discards them and closes this text"
#define HAS_DRAFT "Unsaved text that cannot be shown is kept. Ctrl+PageDown leads to it"
#define LINKED "Saved; other hard links keep the old text"
#define BLOCKED "The text in one.txt still reads from this file. Close one.txt first"
#define BLOCKED_UNSAVED "The text in one.txt still reads from this file. Save and close one.txt first"
#define DAMAGED "The crash journal was damaged. A copy is kept: session.journal"
#define NO_OPEN "secret.txt was not opened: "
#define NEWS_NO_FILE "No longer a regular file, nothing replaced"
static const char *const says_what[] = { "Saved", "Not saved: ", ASK_REPLACE, ASK_DISCARD, ASK_PROTECTED, ASK_BOTH,
                                         WIDEN, NEWS_AGAIN, NEWS_CHANGED, NEWS_PROTECTED, NEWS_DELETED, NEWS_NO_FILE,
                                         "Font size 12 pt", "Font size 11 pt", "font size 11 pt", BACK_AGAIN, HAS_BESIDE,
                                         IS_BESIDE, ASK_BOTH_TEXTS, ASK_CLOSE, HAS_DRAFT, LINKED, BLOCKED, BLOCKED_UNSAVED, DAMAGED,
                                         NO_OPEN, "one.txt: Saved" };
#define FIRST_SAID 1    /* the row of the first */
static const char *const ask_replace = ASK_REPLACE, *const ask_protected = ASK_PROTECTED,
                  *const ask_both = ASK_BOTH, *const ask_discard = ASK_DISCARD;

/* Which pixels of n cells are ink, whatever the two colours are. */
static void mask(const picture *p, int px0, int py0, int n, uint8_t *out)
{
    int far = 1;
    uint32_t c = at(p, px0, py0);
    for (int pass = 0; pass < 2; pass++)
        for (int py = 0; py < cell.h; py++)
            for (int px = 0; px < n * cell.w; px++) {
                uint32_t d = at(p, px0 + px, py0 + py);
                int off = abs((int)(d >> 8 & 0xffu) - (int)(c >> 8 & 0xffu));
                if (pass == 0) far = off > far ? off : far;
                else out[py * n * cell.w + px] = off * 2 > far;
            }
}

/* The first n cells of that row of the text, as the status row shows them. */
static uint8_t wanted[1 << 16];
static void learn(const picture *p, int row, int n)
{
    CHECK(n <= 256 && (size_t)(n * cell.w * cell.h) <= sizeof wanted && cell.y % cell.h == 0);
    mask(p, cell.x, cell.y + row * cell.h, n, wanted);
}
static bool says_learnt(const picture *of, int n)
{
    static uint8_t got[sizeof wanted];
    const uint8_t *want = wanted;
    picture p = *of;
    int y = (p.h / cell.h - 1) * cell.h;
    size_t size = (size_t)(n * cell.w * cell.h);
    for (int px = 0; px + n * cell.w <= p.w; px += cell.w) {
        int wrong[256] = { 0 }, worst = 0;
        mask(&p, px, y, n, got);
        for (size_t i = 0; i < size; i++)
            if (want[i] != got[i]) wrong[i % (size_t)(n * cell.w) / (size_t)cell.w]++;
        for (int i = 0; i < n; i++) worst = wrong[i] > worst ? wrong[i] : worst;
        if (worst * 25 < cell.w * cell.h) return true;  /* (G) blending rounds, no two letters are this near */
    }
    return false;
}
static bool says_row(int row, int n)
{
    picture p = look();
    learn(&p, row, n);
    return says_learnt(&p, n);
}

static int said_in(const char *message)
{
    int row = 0;
    while (row < (int)(sizeof says_what / sizeof *says_what) && strcmp(says_what[row], message) != 0) row++;
    CHECK(row < (int)(sizeof says_what / sizeof *says_what));
    return FIRST_SAID + row;
}

static bool says(const char *message) { return says_row(said_in(message), (int)strlen(message)); }

/* first, a newline and the messages. */
static const char *file_of(const char *first)
{
    static char text[4][2000];
    static int turn;
    char *t = text[turn++ % 4];
    int n = snprintf(t, sizeof text[0], "%s\n", first);
    for (size_t i = 0; i < sizeof says_what / sizeof *says_what; i++)
        n += snprintf(t + n, sizeof text[0] - (size_t)n, "%s\n", says_what[i]);
    return t;
}

/* The status row ends the window. */
static uint64_t status_hash(void)
{
    picture p = look();
    uint64_t h = 1469598103934665603u;
    for (int py = p.h - cell.h; py < p.h; py++)
        for (int px = p.w / 2; px < p.w; px++) h = (h ^ at(&p, px, py)) * 1099511628211u;
    return h;
}

#define WAIT_FOR(c) do { uint64_t end_ = now_ms() + PATIENCE_MS; \
    while (!(c)) { if (now_ms() > end_) fail(__LINE__, "never: " #c); nap(); } } while (0)

static bool shows_caret(int row, int col) { picture p = look(); return caret_at(&p, row, col); }

/* ---- the editor ---------------------------------------------------------- */

static const char *in_root(const char *name)
{
    static char path[256][1300];   /* more than one case and its starts use */
    static int turn;
    char *p = path[turn++ % 256];
    (void)snprintf(p, sizeof path[0], "%s/%s", root, name);
    return p;
}

static void put(const char *path, const void *bytes, size_t n)
{
    FILE *f = fopen(path, "wb");
    CHECK(f && fwrite(bytes, 1, n, f) == n && fclose(f) == 0);
}

static void put_text(const char *path, const char *text) { put(path, text, strlen(text)); }

static bool holds(const char *path, const void *bytes, size_t n)
{
    char *got = malloc(n + 1u);
    FILE *f = fopen(path, "rb");
    CHECK(got);
    if (!f) {
        free(got);
        return false;
    }
    bool same = fread(got, 1, n + 1u, f) == n && !memcmp(got, bytes, n);
    (void)fclose(f);
    free(got);
    return same;
}

static bool holds_text(const char *path, const char *text) { return holds(path, text, strlen(text)); }

static xcb_window_t find(void)
{
    xcb_window_t found = 0;
    xcb_query_tree_reply_t *t = xcb_query_tree_reply(x, xcb_query_tree(x, top), NULL);
    CHECK(t);
    for (int i = 0; i < xcb_query_tree_children_length(t); i++) {
        xcb_window_t w = xcb_query_tree_children(t)[i];
        xcb_get_window_attributes_reply_t *a = xcb_get_window_attributes_reply(x, xcb_get_window_attributes(x, w), NULL);
        xcb_get_geometry_reply_t *g = xcb_get_geometry_reply(x, xcb_get_geometry(x, w), NULL);
        if (a && g && a->map_state == XCB_MAP_STATE_VIEWABLE && g->width > 100) found = w;
        free(a);
        free(g);
    }
    free(t);
    return found;
}

static bool alive(int *status)
{
    if (waitpid(editor, status, WNOHANG) != editor) return true;
    editor = 0;
    return false;
}

static bool opened(void)
{
    int status;
    CHECK(alive(&status));
    window = find();
    return window != 0;
}

static bool calibrated(void)
{
    int status;
    CHECK(alive(&status));
    picture p = look();
    return calibrate(&p);
}

/* argv after the binary; main has set its directories. */
static void launch(const char *const *args)
{
    window = 0;
    editor = fork();
    CHECK(editor >= 0);
    if (editor == 0) {
        const char *argv[8] = { binary };
        for (int i = 0; args[i]; i++) argv[i + 1] = args[i];
        (void)prctl(PR_SET_PDEATHSIG, SIGKILL);
        (void)setenv("DISPLAY", display, 1);    /* the private one, or main has ended */
        (void)setenv("LD_PRELOAD", fault, 1);
        (void)setenv("PREVIEW_RUN_FAIL_SYNC", in_root("fail-sync"), 1);
        (void)setenv("PREVIEW_RUN_HOLD_SYNC", in_root("hold-sync"), 1);
        (void)setenv("PREVIEW_RUN_HOLD_SAVE", in_root("hold-save"), 1);
        (void)setenv("PREVIEW_RUN_FAIL_SAVE", in_root("fail-save"), 1);
        (void)setenv("PREVIEW_RUN_SETTLED", in_root("settled"), 1);
        (void)setenv("PREVIEW_RUN_FULL_DISK", in_root("full-disk"), 1);
        (void)setenv("PREVIEW_RUN_NO_MEMORY", in_root("no-memory"), 1);
        (void)setenv("PREVIEW_RUN_HOLD_LOOP", in_root("hold-loop"), 1);
        (void)setenv("PREVIEW_RUN_FAIL_READ", in_root("fail-read"), 1);
        (void)setenv("PREVIEW_RUN_HOLD_READ", in_root("hold-read"), 1);
        (void)setenv("PREVIEW_RUN_HOLD_PRESENT", in_root("hold-present"), 1);
        int log = open(in_root("editor.log"), O_WRONLY | O_CREAT | O_TRUNC, 0600);
        (void)dup2(log, 2);
        execv(binary, (char *const *)(uintptr_t)argv);
        _exit(127);
    }
    WAIT_FOR(opened());
    (void)xcb_set_input_focus(x, XCB_INPUT_FOCUS_PARENT, window, XCB_CURRENT_TIME);
    (void)xcb_flush(x);
}

static void start(const char *const *args)
{
    launch(args);
    WAIT_FOR(calibrated());
}

static int ended(void)
{
    int status = 0;
    WAIT_FOR(!alive(&status));
    window = 0;
    CHECK(WIFEXITED(status));
    return WEXITSTATUS(status);
}

/* Where the editor keeps its journal, in the root. */
static const char *kept_in = "data/sublimite-v2";
static unsigned journals(void)
{
    unsigned n = 0;
    DIR *d = opendir(in_root(kept_in));
    CHECK(d);
    for (struct dirent *e; (e = readdir(d));) n += strstr(e->d_name, ".journal") != NULL;
    (void)closedir(d);
    return n;
}

static const char *title(void)
{
    static const char name[] = "_NET_WM_NAME";
    static char title[1025];
    xcb_intern_atom_reply_t *a = xcb_intern_atom_reply(x, xcb_intern_atom(x, 0, sizeof name - 1u, name), NULL);
    CHECK(a);
    xcb_get_property_reply_t *p = xcb_get_property_reply(x, xcb_get_property(x, 0, window, a->atom,
        XCB_GET_PROPERTY_TYPE_ANY, 0, 256), NULL);
    CHECK(p);
    size_t n = (size_t)xcb_get_property_value_length(p);
    CHECK(n < sizeof title);
    memcpy(title, xcb_get_property_value(p), n);
    title[n] = 0;
    free(a);
    free(p);
    return title;
}

static bool title_marked(void)
{
    static const char mark[] = "\xe2\x80\xa2 ";
    CHECK(strstr(title(), "PREVIEW"));
    return !strncmp(title(), mark, sizeof mark - 1u);
}

/* Long enough for a wrong answer to show; a right one shows nothing. */
static void linger(void) { (void)usleep(300000); }

static void close_button(void)
{
    static const char *const names[2] = { "WM_PROTOCOLS", "WM_DELETE_WINDOW" };
    xcb_atom_t atom[2];
    for (int i = 0; i < 2; i++) {
        xcb_intern_atom_reply_t *r = xcb_intern_atom_reply(x, xcb_intern_atom(x, 0, (uint16_t)strlen(names[i]), names[i]), NULL);
        CHECK(r);
        atom[i] = r->atom;
        free(r);
    }
    xcb_client_message_event_t m = { .response_type = XCB_CLIENT_MESSAGE, .format = 32, .window = window,
                                     .type = atom[0] };
    m.data.data32[0] = atom[1];
    (void)xcb_send_event(x, 0, window, 0, (const char *)&m);
    (void)xcb_flush(x);
}

static void quit(int want)
{
    chord(CTRL, 0, 'q');
    CHECK(ended() == want);
    CHECK(journals() == 0);
}

/* The same for a text whose caret comes back at that column of the first row. */
static void start_at(const char *const *args, int column)
{
    start(args);
    cell.x -= column * cell.w;
}

/* The image has something for the next start. */
static void quit_kept(void)
{
    chord(CTRL, 0, 'q');
    CHECK(ended() == 0 && journals() == 1);
}

static void answer(uint32_t enter) { chord(CTRL, 0, enter); }

/* Unsaved text is given up by the answer to the question alone. */
static void quit_discard(void)
{
    uint64_t row = status_hash();
    chord(CTRL, 0, 'q');
    WAIT_FOR(status_hash() != row);
    linger();               /* its frame is presented */
    answer(ENTER);
    CHECK(ended() == 0);
    CHECK(journals() == 0);
}

/* ---- the cases ----------------------------------------------------------- */

static const uint32_t typed[] = { 'a', 0xe9, 0x6f22, 0x1f600, 0x378, 'z' };
#define TYPED "a\xc3\xa9\xe6\xbc\xa2\xf0\x9f\x98\x80\xcd\xb8z"
#define TYPED_COLS 8    /* the third and fourth are two cells wide */
#define LEN(s) (sizeof(s) - 1u)

static bool row_typed(void)
{
    picture p = look();
    return caret_at(&p, 0, TYPED_COLS) && cells_same(&p, 0, 1, TYPED_COLS) && inked(&p, 0, 0) &&
           inked(&p, 0, 1) && inked(&p, 0, 2) && inked(&p, 0, 4) && inked(&p, 0, 6) && inked(&p, 0, 7);
}

static void edit_save_quit(void)
{
    static const char before[] = "\n" TYPED "\nend\n", after[] = TYPED "\n" TYPED "\nend\n";
    const char *path = in_root("text.txt"), *const args[] = { path, NULL };
    put(path, before, LEN(before));
    start(args);
    CHECK(!title_marked());
    type(typed, sizeof typed / sizeof *typed);
    WAIT_FOR(row_typed());
    WAIT_FOR(title_marked());
    CHECK(holds(path, before, LEN(before)));
    chord(CTRL, 0, 's');
    WAIT_FOR(holds(path, after, LEN(after)));
    WAIT_FOR(!title_marked());
    chord(CTRL, 0, 'z');
    WAIT_FOR(shows_caret(0, 0));
    chord(CTRL, 0, 's');
    WAIT_FOR(holds(path, before, LEN(before)));
    chord(CTRL, SHIFT, 'z');
    WAIT_FOR(row_typed());
    chord(CTRL, 0, 's');
    WAIT_FOR(holds(path, after, LEN(after)));

    /* Unsaved text: one refusal, withdrawn by any key that does something. */
    key('q');
    WAIT_FOR(shows_caret(0, TYPED_COLS + 1));
    linger();
    int status;
    uint64_t row = status_hash();
    chord(CTRL, 0, 'q');
    WAIT_FOR(status_hash() != row);
    linger();
    CHECK(alive(&status));
    key(LEFT);
    WAIT_FOR(shows_caret(0, TYPED_COLS));
    close_button();
    linger();
    CHECK(alive(&status));
    CHECK(holds(path, after, LEN(after)));
    CHECK(journals() == 1);
    answer(ENTER);
    CHECK(ended() == 0 && journals() == 0);
    CHECK(holds(path, after, LEN(after)));
}

/* No byte that is not text comes back changed. */
static void wrong_bytes(void)
{
    static const char before[] = "\xff\xfe ok \xc3\n\x01\x7f\x00\xed\xa0\x80 tail\r\nlast \xf0\x9f\x98";
    char after[sizeof before + 1];
    const char *path = in_root("bytes.bin"), *const args[] = { path, NULL };
    put(path, before, LEN(before));
    after[0] = 'x';
    memcpy(after + 1, before, sizeof before);
    start(args);
    key('x');
    WAIT_FOR(shows_caret(0, 1));
    chord(CTRL, 0, 's');
    WAIT_FOR(holds(path, after, LEN(before) + 1u));
    key(BACK);
    WAIT_FOR(shows_caret(0, 0));
    chord(CTRL, 0, 's');
    WAIT_FOR(holds(path, before, LEN(before)));
    linger();
    quit(0);
}

/* Neither the disk nor memory takes the journal. */
static void no_journal(bool on)
{
    static const char *const flags[] = { "no-memory", "full-disk", "fail-sync" };
    for (int i = 0; i < 3; i++) {
        if (on) put(in_root(flags[i]), "", 0);
        else (void)unlink(in_root(flags[i]));
    }
}

/* The disk loses the journal, and nothing takes another: said, input refused,
 * save still works. */
static void failed_sync(void)
{
    static const char before[] = "text\n", after[] = "atext\n";
    const char *path = in_root("sync.txt"), *const args[] = { path, NULL };
    put(path, before, LEN(before));
    start(args);
    key('a');
    WAIT_FOR(shows_caret(0, 1));
    linger();
    no_journal(true);
    uint64_t row = status_hash();
    WAIT_FOR(status_hash() != row);     /* the idle barrier fails, and it says so */
    key('b');
    key(BACK);
    key(ENTER);
    linger();
    CHECK(shows_caret(0, 1));
    key(RIGHT);
    WAIT_FOR(shows_caret(0, 2));
    chord(CTRL, 0, 's');
    WAIT_FOR(holds(path, after, LEN(after)));
    linger();
    quit(0);
    no_journal(false);
}

static void killed(void)
{
    linger();               /* the last key is in the journal */
    stop(&editor);
    window = 0;
    CHECK(journals() == 1);
}

/* Killed while text is unsaved, and started again: it is there, with its
 * caret, and is saved like any other. */
static void crash(void)
{
    const char *path = in_root("crash.txt"), *const args[] = { path, NULL }, *const none[] = { NULL };
    put_text(path, file_of(""));
    start(args);
    key('a');
    key('b');
    key(BACK);
    WAIT_FOR(shows_caret(0, 1));
    (void)usleep(1500000);  /* (P) app_session's BARRIER_DELAY_NS is 1 s; the caret goes with it */
    killed();
    CHECK(holds_text(path, file_of("")));
    start_at(none, 1);
    WAIT_FOR(says(BACK_AGAIN) && title_marked() && strstr(title(), "crash.txt"));
    key('c');               /* behind the a */
    WAIT_FOR(shows_caret(0, 2));
    killed();
    start_at(args, 2);            /* and named again: one text, not two */
    WAIT_FOR(says(BACK_AGAIN));
    chord(CTRL, 0, 's');
    WAIT_FOR(holds_text(path, file_of("ac")));
    WAIT_FOR(!title_marked());
    quit(0);
}

/* Another start while one runs: its exit code. */
static int second(const char *const *args)
{
    pid_t first = editor;
    xcb_window_t its = window;
    editor = fork();
    CHECK(editor >= 0);
    if (editor == 0) {
        const char *argv[8] = { binary };
        for (int i = 0; args[i]; i++) argv[i + 1] = args[i];
        (void)prctl(PR_SET_PDEATHSIG, SIGKILL);
        (void)setenv("DISPLAY", display, 1);
        int log = open(in_root("second.log"), O_WRONLY | O_CREAT | O_TRUNC, 0600);
        (void)dup2(log, 2);
        execv(binary, (char *const *)(uintptr_t)argv);
        _exit(127);
    }
    int code = ended();
    editor = first;
    window = its;
    return code;
}

/* A second start gives its file to the first. Both texts can be reached,
 * come back after a kill, and are asked about once. */
static void two_texts(void)
{
    const char *a = in_root("one.txt"), *b = in_root("two.txt"), *const args[] = { a, NULL },
               *const other[] = { b, NULL }, *const none[] = { NULL };
    put_text(a, file_of(""));
    put_text(b, file_of(""));
    start(args);
    key('a');
    WAIT_FOR(shows_caret(0, 1));
    CHECK(second(other) == 0);
    WAIT_FOR(strstr(title(), "two.txt"));
    WAIT_FOR(shows_caret(0, 0));
    key('b');
    key('b');
    WAIT_FOR(shows_caret(0, 2));
    chord(CTRL, 0, PAGE_UP);
    WAIT_FOR(strstr(title(), "one.txt") && shows_caret(0, 1));
    key('a');
    WAIT_FOR(shows_caret(0, 2));
    chord(CTRL, 0, PAGE_DOWN);
    WAIT_FOR(strstr(title(), "two.txt") && shows_caret(0, 2));
    chord(CTRL, 0, PAGE_DOWN);              /* round */
    WAIT_FOR(strstr(title(), "one.txt"));
    killed();
    start_at(none, 2);
    WAIT_FOR(strstr(title(), "one.txt"));
    chord(CTRL, 0, 's');
    WAIT_FOR(holds_text(a, file_of("aa")));
    WAIT_FOR(says("Saved"));
    key('a');
    WAIT_FOR(title_marked());
    chord(CTRL, 0, 'q');
    WAIT_FOR(says(ASK_BOTH_TEXTS));
    linger();
    chord(CTRL, 0, PAGE_DOWN);              /* withdraws it */
    WAIT_FOR(strstr(title(), "two.txt"));
    answer(ENTER);
    linger();
    int status;
    CHECK(alive(&status));
    chord(CTRL, 0, 'q');
    WAIT_FOR(says(ASK_BOTH_TEXTS));
    linger();
    answer(ENTER);
    CHECK(ended() == 0 && journals() == 0);
    CHECK(holds_text(a, file_of("aa")) && holds_text(b, file_of("")));
}

/* A text given up by itself, and one that is saved goes without a question. */
static void close_one(void)
{
    const char *a = in_root("one.txt"), *b = in_root("two.txt"), *const args[] = { a, NULL },
               *const other[] = { b, NULL };
    put_text(a, file_of(""));
    put_text(b, file_of(""));
    start(args);
    CHECK(second(other) == 0);
    WAIT_FOR(strstr(title(), "two.txt") && shows_caret(0, 0));
    key('b');
    WAIT_FOR(shows_caret(0, 1));
    chord(CTRL, 0, 'w');
    WAIT_FOR(says(ASK_CLOSE));
    linger();
    chord(CTRL, 0, 'w');                    /* the key that asks never answers */
    linger();
    CHECK(strstr(title(), "two.txt"));
    answer(ENTER);
    WAIT_FOR(strstr(title(), "one.txt"));
    chord(CTRL, 0, 'w');
    WAIT_FOR(strstr(title(), "untitled"));
    key('x');
    WAIT_FOR(shows_caret(0, 1));
    key(BACK);
    WAIT_FOR(shows_caret(0, 0));
    quit_discard();
    CHECK(holds_text(a, file_of("")) && holds_text(b, file_of("")));
}

/* The file was written by another program after the kill: it is shown, the
 * text stands behind it and is saved under a name of its own. */
static void newer_file(void)
{
    const char *path = in_root("newer.txt"), *own = in_root("newer.txt.recovered"), *const args[] = { path, NULL };
    put_text(path, file_of(""));
    start(args);
    key('a');
    WAIT_FOR(shows_caret(0, 1));
    killed();
    put_text(path, file_of("theirs"));
    start(args);
    WAIT_FOR(says(HAS_BESIDE) && !title_marked());
    chord(CTRL, 0, 'w');
    WAIT_FOR(says(IS_BESIDE) && title_marked());
    CHECK(second(args) == 0);               /* opened again it stands before its text again */
    WAIT_FOR(says(HAS_BESIDE) && !title_marked());
    chord(CTRL, 0, PAGE_DOWN);
    WAIT_FOR(says(IS_BESIDE) && title_marked());
    chord(CTRL, 0, 's');
    WAIT_FOR(holds_text(own, file_of("a")) && holds_text(path, file_of("theirs")));
    WAIT_FOR(says("Saved") && !title_marked() && strstr(title(), "newer.txt.recovered"));
    quit(0);
}

/* A text that leans on a file which is another one now cannot be shown. It
 * stays until the user gives it up. */
static void draft(void)
{
    enum { SIZE = 4 << 20 };
    static char text[SIZE];
    const char *path = in_root("lost.txt"), *note = in_root("note.txt"), *const args[] = { path, NULL },
               *const other[] = { note, NULL };
    for (size_t i = 0; i < SIZE; i++) text[i] = i % 32u == 31u ? '\n' : 'x';
    put(path, text, SIZE);
    put_text(note, file_of(""));
    (void)setenv("PREVIEW_RUN_SMALL_MEMORY", "1", 1);
    launch(args);
    WAIT_FOR(calibrated() && cell.x == 10 * cell.w);    /* 131073 lines are counted */
    key('a');
    WAIT_FOR(shows_caret(0, 1));
    killed();
    put(path, "short\n", 6);
    for (int round = 0; round < 2; round++) {
        start(other);
        WAIT_FOR(says(HAS_DRAFT));
        quit_kept();                        /* nothing to ask about */
    }
    start(other);
    chord(CTRL, 0, PAGE_DOWN);
    WAIT_FOR(strstr(title(), "lost.txt"));
    key('x');
    linger();
    uint64_t row = status_hash();
    chord(CTRL, 0, 'w');
    WAIT_FOR(status_hash() != row);
    linger();
    answer(ENTER);
    WAIT_FOR(strstr(title(), "note.txt"));
    quit(0);
    (void)unsetenv("PREVIEW_RUN_SMALL_MEMORY");
    CHECK(holds(path, "short\n", 6));
}

/* A kill with saved texts open, and a start that names a file to come: that
 * one is shown, and the others are there. */
static void new_after_kill(void)
{
    const char *a = in_root("first.txt"), *to_come = in_root("to-come.txt"), *const args[] = { a, NULL },
               *const next[] = { to_come, NULL };
    put_text(a, file_of(""));
    start(args);
    key('a');
    chord(CTRL, 0, 's');
    WAIT_FOR(holds_text(a, file_of("a")));
    WAIT_FOR(!title_marked());
    killed();
    start(next);
    WAIT_FOR(strstr(title(), "to-come.txt"));
    key('b');
    WAIT_FOR(shows_caret(0, 1));
    chord(CTRL, 0, 's');
    WAIT_FOR(holds(to_come, "b", 1));
    WAIT_FOR(!title_marked());
    chord(CTRL, 0, PAGE_DOWN);
    WAIT_FOR(strstr(title(), "first.txt"));
    quit(0);
}

/* Two names of one large file. The first text goes on reading the old file
 * after its save, so the second one's save would take that away. The row
 * says what to do, and that works. */
static void blocked(void)
{
    enum { SIZE = 5 << 20 };
    static char text[SIZE + 1];
    const char *a = in_root("one.txt"), *b = in_root("two.txt"), *const args[] = { a, NULL },
               *const other[] = { b, NULL };
    text[0] = 'x';
    char *at = text + 1;
    for (size_t i = 0; i < SIZE; i++) at[i] = i % 100u == 99u ? '\n' : 'x';
    memcpy(at + 100, BLOCKED, sizeof BLOCKED - 1);
    memcpy(at + 200, BLOCKED_UNSAVED, sizeof BLOCKED_UNSAVED - 1);
    put(a, at, SIZE);
    (void)unlink(b);                        /* another case's */
    CHECK(link(a, b) == 0);
    (void)setenv("PREVIEW_RUN_SMALL_MEMORY", "1", 1);
    launch(args);
    WAIT_FOR(calibrated() && cell.x == 9 * cell.w);
    key('x');
    WAIT_FOR(shows_caret(0, 1));
    chord(CTRL, 0, 's');
    WAIT_FOR(!title_marked());
    CHECK(second(other) == 0);
    WAIT_FOR(strstr(title(), "two.txt") && shows_caret(0, 0));
    key('x');
    WAIT_FOR(shows_caret(0, 1));
    chord(CTRL, 0, 's');
    WAIT_FOR(says_row(1, (int)sizeof BLOCKED - 1));
    CHECK(holds(b, at, SIZE));
    chord(CTRL, 0, PAGE_DOWN);
    WAIT_FOR(strstr(title(), "one.txt"));
    key('y');
    WAIT_FOR(shows_caret(0, 2));
    chord(CTRL, 0, PAGE_DOWN);
    WAIT_FOR(strstr(title(), "two.txt") && shows_caret(0, 1));
    chord(CTRL, 0, 's');
    WAIT_FOR(says_row(2, (int)sizeof BLOCKED_UNSAVED - 1));
    chord(CTRL, 0, PAGE_DOWN);
    WAIT_FOR(strstr(title(), "one.txt") && title_marked());
    chord(CTRL, 0, 's');
    WAIT_FOR(!title_marked());
    chord(CTRL, 0, 'w');
    WAIT_FOR(strstr(title(), "two.txt"));
    chord(CTRL, 0, 's');
    WAIT_FOR(holds(b, text, SIZE + 1));
    WAIT_FOR(!title_marked());
    quit(0);
    (void)unsetenv("PREVIEW_RUN_SMALL_MEMORY");
}

/* A save goes on while another text is shown, and one more waits for it. */
static void saves_apart(void)
{
    const char *a = in_root("one.txt"), *b = in_root("two.txt"), *no = in_root("secret.txt"),
               *const args[] = { a, NULL }, *const other[] = { b, NULL }, *const third[] = { no, NULL };
    put_text(a, file_of(""));
    put_text(b, file_of(""));
    start(args);
    key('a');
    WAIT_FOR(shows_caret(0, 1));
    CHECK(second(other) == 0);
    WAIT_FOR(strstr(title(), "two.txt") && shows_caret(0, 0));
    key('b');
    WAIT_FOR(shows_caret(0, 1));
    chord(CTRL, 0, PAGE_UP);
    WAIT_FOR(strstr(title(), "one.txt"));
    put(in_root("hold-save"), "", 0);
    chord(CTRL, 0, 's');
    chord(CTRL, 0, PAGE_DOWN);
    WAIT_FOR(strstr(title(), "two.txt"));
    linger();
    CHECK(unlink(in_root("hold-save")) == 0);
    WAIT_FOR(says("one.txt: Saved"));
    CHECK(holds_text(a, file_of("a")) && title_marked());
    put(in_root("hold-save"), "", 0);
    chord(CTRL, 0, PAGE_UP);
    WAIT_FOR(strstr(title(), "one.txt") && !title_marked());
    key('a');
    WAIT_FOR(shows_caret(0, 2));
    chord(CTRL, 0, 's');
    chord(CTRL, 0, PAGE_DOWN);
    chord(CTRL, 0, 's');                    /* waits */
    chord(CTRL, 0, 'q');                    /* for both */
    linger();
    CHECK(holds_text(b, file_of("")));
    CHECK(unlink(in_root("hold-save")) == 0);
    CHECK(ended() == 0 && journals() == 0);
    CHECK(holds_text(a, file_of("aa")) && holds_text(b, file_of("b")));
    /* A file that cannot be read leaves the text that is shown. */
    put(no, "", 0);
    CHECK(chmod(no, 0) == 0);
    start(args);
    if (access(no, R_OK) != 0) {
        CHECK(second(third) == 0);
        WAIT_FOR(says(NO_OPEN));
        CHECK(strstr(title(), "one.txt"));
    }
    quit(0);
}

/* A journal damaged behind the last text: what stood before is back, and the
 * copy is named, once. */
static void damaged(void)
{
    const char *path = in_root("dmg.txt"), *const args[] = { path, NULL };
    put_text(path, file_of(""));
    start(args);
    for (int i = 1; i <= 20; i++) {
        key('a');
        WAIT_FOR(shows_caret(0, i));
        if (i == 1) (void)usleep(1500000);  /* (P) as in crash */
    }
    killed();
    static char image[1 << 20];
    char name[1300];
    (void)snprintf(name, sizeof name, "%s/data/sublimite-v2/session.journal", root);
    int fd = open(name, O_RDWR | O_CLOEXEC);
    CHECK(fd >= 0);
    ssize_t n = pread(fd, image, sizeof image, 0);
    CHECK(n > 600 && n < (ssize_t)sizeof image && pwrite(fd, "\xff\xff\xff\xff", 4, n - 300) == 4);
    close(fd);
    for (int run = 0; run < 2; run++) {
        launch(args);
        WAIT_FOR(title_marked());
        linger();
        key(HOME);                          /* the first message goes, the next one comes */
        linger();
        CHECK(calibrated());
        CHECK(says(DAMAGED) == (run == 0));
        if (run == 0) stop(&editor);
    }
    CHECK(unlink(strcat(name, ".damaged-1")) == 0);
    quit_discard();
}

/* A draft that only its file as it is could bring back: a save over that file
 * asks, and the draft stays whatever the answer. */
static void draft_question(void)
{
    enum { SIZE = 5 << 20 };
    static const char question[] = "An unrecovered draft still needs this file's old content. Ctrl+Enter saves anyway";
    static char text[SIZE + 2];
    const char *path = in_root("needed.txt"), *const args[] = { path, NULL }, *const none[] = { NULL };
    for (size_t i = 0; i < SIZE; i++) text[i + 2] = i % 100u == 99u ? '\n' : 'x';
    memcpy(text + 2 + 100, question, sizeof question - 1);
    memcpy(text + 2 + 200, HAS_DRAFT, sizeof HAS_DRAFT - 1);
    put(path, text + 2, SIZE);
    (void)setenv("PREVIEW_RUN_SMALL_MEMORY", "1", 1);
    launch(args);
    WAIT_FOR(calibrated() && cell.x == 9 * cell.w);     /* 52429 lines are counted */
    key('a');
    WAIT_FOR(shows_caret(0, 1));
    chord(CTRL, 0, 's');                    /* from here on a start reads all of it */
    WAIT_FOR(!title_marked());
    key('b');
    WAIT_FOR(shows_caret(0, 2));
    killed();
    put(in_root("fail-read"), "", 0);
    launch(none);
    WAIT_FOR(strstr(title(), "untitled"));
    linger();
    CHECK(unlink(in_root("fail-read")) == 0);
    CHECK(second(args) == 0);
    WAIT_FOR(strstr(title(), "needed.txt") && calibrated() && cell.x == 9 * cell.w);
    key('c');
    WAIT_FOR(shows_caret(0, 1));
    chord(CTRL, 0, 's');
    WAIT_FOR(says_row(1, (int)sizeof question - 1));
    picture_save("draft-question.ppm");
    linger();
    text[1] = 'a';
    CHECK(holds(path, text + 1, SIZE + 1));
    answer(ENTER);
    WAIT_FOR(!title_marked());
    text[0] = 'c';
    CHECK(holds(path, text, SIZE + 2));
    killed();
    launch(args);
    WAIT_FOR(shows_caret(0, 0) || shows_caret(0, 1));   /* its place is noted within a second of the key */
    WAIT_FOR(says_row(2, (int)sizeof HAS_DRAFT - 1));
    CHECK(holds(path, text, SIZE + 2));
    quit_kept();
    CHECK(unlink(in_root("data/sublimite-v2/session.journal")) == 0);   /* not for the next case */
    (void)unsetenv("PREVIEW_RUN_SMALL_MEMORY");
}

/* The window is there while recovery reads a file, says so, and can be
 * closed; the text is there at the start after that. */
static void checking(void)
{
    enum { SIZE = 5 << 20 };
    static const char progress[] = "Checking check.txt for unsaved text: 0 of 5242 kB";
    static char text[SIZE + 2];
    const char *path = in_root("check.txt"), *const args[] = { path, NULL };
    for (size_t i = 0; i < SIZE; i++) text[i] = i % 64u == 63u ? '\n' : 'x';
    memcpy(text + 64, progress, sizeof progress - 1);
    put(path, text, SIZE);
    (void)setenv("PREVIEW_RUN_SMALL_MEMORY", "1", 1);
    launch(args);
    WAIT_FOR(calibrated() && cell.x == 9 * cell.w);     /* 81921 lines are counted */
    key('a');
    WAIT_FOR(shows_caret(0, 1));
    chord(CTRL, 0, 's');                    /* the image has the CRC of all of it */
    WAIT_FOR(!title_marked());
    key('b');
    WAIT_FOR(shows_caret(0, 2));
    picture p = look();
    learn(&p, 1, (int)sizeof progress - 1);
    killed();
    CHECK(chmod(path, 0640) == 0);
    put(in_root("hold-read"), "", 0);
    launch(args);
    WAIT_FOR(strstr(title(), "check.txt") && (p = look(), says_learnt(&p, (int)sizeof progress - 1)));
    linger();
    chord(CTRL, 0, 'q');
    CHECK(unlink(in_root("hold-read")) == 0);
    CHECK(ended() == 0 && journals() == 1);
    launch(args);
    WAIT_FOR(title_marked());
    chord(CTRL, 0, 's');                    /* asks: the mode has changed */
    linger();
    answer(ENTER);
    WAIT_FOR(!title_marked());
    memmove(text + 2, text, SIZE);
    memcpy(text, "ab", 2);
    CHECK(holds(path, text, SIZE + 2));
    quit(0);
    (void)unsetenv("PREVIEW_RUN_SMALL_MEMORY");
}

/* The first editor does not answer: nothing is written, and it is said. */
static void no_answer(void)
{
    const char *path = in_root("locked.txt"), *const args[] = { path, NULL };
    put(path, "text\n", 5);
    start(args);
    CHECK(kill(editor, SIGSTOP) == 0);
    CHECK(second(args) == 1);
    CHECK(kill(editor, SIGCONT) == 0);
    char line[1400] = "";
    FILE *f = fopen(in_root("second.log"), "r");
    CHECK(f && fgets(line, sizeof line, f) && fclose(f) == 0);
    CHECK(strstr(line, "does not answer") && journals() == 1);
    linger();
    quit(0);
}

static void hard_link(void)
{
    const char *path = in_root("hard.txt"), *name = in_root("hard-2.txt"), *const args[] = { path, NULL };
    put_text(path, file_of(""));
    CHECK(link(path, name) == 0);
    start(args);
    key('a');
    WAIT_FOR(shows_caret(0, 1));
    chord(CTRL, 0, 's');
    WAIT_FOR(says(LINKED));
    CHECK(holds_text(path, file_of("a")) && holds_text(name, file_of("")));
    key('b');
    chord(CTRL, 0, 's');
    WAIT_FOR(holds_text(path, file_of("ab")) && says("Saved") && !says(LINKED));
    quit(0);
}

/* Quit during a save ends after it, and a server that answers nothing any
 * more does not keep the process. */
static void server_hangs(void)
{
    const char *path = in_root("hang.txt"), *const args[] = { path, NULL };
    put(path, "text\n", 5);
    start(args);
    key('a');
    WAIT_FOR(shows_caret(0, 1));
    put(in_root("hold-save"), "", 0);
    chord(CTRL, 0, 's');
    chord(CTRL, 0, 'q');
    linger();
    int status;
    CHECK(alive(&status));
    CHECK(kill(xvfb, SIGSTOP) == 0);
    uint64_t t0 = now_ms();
    CHECK(unlink(in_root("hold-save")) == 0);
    status = ended();
    uint64_t took = now_ms() - t0;
    CHECK(kill(xvfb, SIGCONT) == 0);
    (void)printf("quit without an answer from the server: %llu ms\n", (unsigned long long)took);
    CHECK(status == 0 && journals() == 0 && holds(path, "atext\n", 6));
    CHECK(took < 5000);         /* (P) app_window's SHUT_NS is 2 s; the rest is the box's load */
}

static void resize(uint32_t w, uint32_t h)
{
    (void)xcb_configure_window(x, window, XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT, (uint32_t[]){ w, h });
    (void)xcb_flush(x);
}

/* Sizes that follow each other while the window starts, keys between them:
 * the UI thread reads the first size when the window has the last. */
static void early_resize(void)
{
    const char *path = in_root("early.txt"), *const args[] = { path, NULL };
    put(path, "\n", 1);
    put(in_root("hold-loop"), "", 0);
    launch(args);
    linger();               /* the first size is out */
    key('a');
    linger();
    resize(700, 500);
    linger();
    key('b');
    linger();
    resize(900, 600);
    linger();
    CHECK(unlink(in_root("hold-loop")) == 0);
    WAIT_FOR(calibrated());
    WAIT_FOR(cell.x > 2 * cell.w);
    key('c');
    chord(CTRL, 0, 's');
    WAIT_FOR(holds(path, "abc\n", 4));
    quit(0);

    /* Without the hold: whatever order the threads take. */
    for (int i = 0; i < 20; i++) {
        launch(args);
        for (uint32_t k = 0; k < 8; k++) resize(700 + 10 * k, 500 + 10 * k);
        WAIT_FOR(calibrated());
        quit(0);
    }
}

static uint64_t ticks(void)
{
    char path[64], line[1024];
    (void)snprintf(path, sizeof path, "/proc/%d/stat", (int)editor);
    FILE *f = fopen(path, "r");
    CHECK(f && fgets(line, sizeof line, f));
    (void)fclose(f);
    char *p = strrchr(line, ')');
    unsigned long long user, system;
    CHECK(p && sscanf(p + 2, "%*c %*d %*d %*d %*d %*d %*u %*u %*u %*u %*u %llu %llu", &user, &system) == 2);
    return user + system;
}

/* No command waits for a size: motion, text, save and close all work in a
 * window too small to show them, and the next size shows what they did. */
static void small_sizes(void)
{
    static const uint32_t sizes[][2] = { { 1, 1 }, { 200, 5 }, { 400, 50 }, { 400, 54 } };
    for (size_t i = 0; i < sizeof sizes / sizeof *sizes; i++) {
        const char *path = in_root("small.txt"), *const args[] = { path, NULL };
        put(path, "abc\n", 4);
        start(args);
        key('q');
        WAIT_FOR(shows_caret(0, 1));
        resize(sizes[i][0], sizes[i][1]);
        linger();
        key(END);
        key('r');
        chord(CTRL, 0, 's');
        WAIT_FOR(holds(path, "qabcr\n", 6));
        key(LEFT);
        key('s');
        linger();
        uint64_t before = ticks();
        (void)usleep(1000000);
        CHECK(ticks() - before <= 1);       /* (P) as in idle */
        resize(900, 600);
        WAIT_FOR(shows_caret(0, 5));
        chord(CTRL, 0, 's');
        WAIT_FOR(holds(path, "qabcsr\n", 7));

        resize(sizes[i][0], sizes[i][1]);
        linger();
        key(LEFT);
        key('t');
        close_button();                     /* refused: the letter came first */
        linger();
        int status;
        CHECK(alive(&status));
        chord(CTRL, 0, 's');
        WAIT_FOR(holds(path, "qabctsr\n", 8));
        linger();
        close_button();
        CHECK(ended() == 0 && journals() == 0);
    }
}

/* A motion there and back: the caret stands where it was, the message goes. */
static void message_gone(uint64_t message)
{
    key(RIGHT);
    key(LEFT);
    WAIT_FOR(shows_caret(0, 1));
    WAIT_FOR(status_hash() != message);
    linger();
    CHECK(shows_caret(0, 1) && status_hash() != message);   /* told once */
}

static uint64_t message_after_save(uint64_t before)
{
    chord(CTRL, 0, 's');
    WAIT_FOR(status_hash() != before);
    linger();
    return status_hash();
}

/* Every save tells its end, also one that starts and ends in one turn and
 * ends as the one before it did: the cases below. */
static uint64_t idle_row, first_answer;

static const char *answers_start(void)
{
    static char settled[600];
    const char *shipped = binary, *path = in_root("answers.txt"), *const args[] = { path, NULL };
    (void)snprintf(settled, sizeof settled, "%.*ssettled", (int)(strlen(fault) - LEN("fault.so")), fault);
    put(path, "text\n", 5);
    binary = settled;
    start(args);
    binary = shipped;
    put(in_root("settled"), "", 0);
    key('a');
    WAIT_FOR(shows_caret(0, 1));
    linger();
    idle_row = status_hash();
    return path;
}

static void answers_twice(void)
{
    first_answer = message_after_save(idle_row);
    message_gone(first_answer);
    idle_row = status_hash();       /* a save may have taken the mark away */
}

static void again_the_same(void)
{
    chord(CTRL, 0, 's');
    WAIT_FOR(status_hash() == first_answer);
}

static void answers_end(void)
{
    (void)unlink(in_root("fail-save"));
    chord(CTRL, 0, 's');
    linger();
    answer(ENTER);                  /* the save may have met a changed file */
    linger();
    quit(0);
    (void)unlink(in_root("settled"));
}

static void save_and_close(void)
{
    put(in_root("hold-loop"), "", 0);
    chord(CTRL, 0, 's');
    chord(CTRL, 0, 'q');
    linger();
    CHECK(unlink(in_root("hold-loop")) == 0);
}

static void saved_twice(void)
{
    const char *path = answers_start();
    answers_twice();
    CHECK(holds(path, "atext\n", 6));
    again_the_same();
    answers_end();
}

static void changed_twice(void)
{
    const char *path = answers_start();
    put(path, "other\n", 6);
    answers_twice();
    put(path, "third\n", 6);
    again_the_same();
    CHECK(holds(path, "third\n", 6));
    answers_end();
    CHECK(holds(path, "atext\n", 6));
}

static void failed_twice(void)
{
    const char *path = answers_start();
    put(in_root("fail-save"), "", 0);
    answers_twice();
    again_the_same();
    CHECK(holds(path, "text\n", 5));
    answers_end();
}

/* A failed save says so, and the text stays marked. */
static void failed_says(void)
{
    const char *path = in_root("failed.txt"), *const args[] = { path, NULL }, *before = file_of("mine");
    put_text(path, before);
    start(args);
    key('a');
    WAIT_FOR(shows_caret(0, 1));
    put(in_root("fail-save"), "", 0);
    chord(CTRL, 0, 's');
    WAIT_FOR(says("Not saved: "));
    linger();
    CHECK(says("Not saved: ") && !says("Saved") && title_marked() && holds_text(path, before));
    CHECK(unlink(in_root("fail-save")) == 0);
    chord(CTRL, 0, 's');
    WAIT_FOR(says("Saved"));
    CHECK(!says("Not saved: ") && holds_text(path, file_of("amine")));
    WAIT_FOR(!title_marked());
    quit(0);
}

static void saved_then_closed(void)
{
    const char *path = answers_start();
    answers_twice();
    save_and_close();
    CHECK(ended() == 0 && journals() == 0 && holds(path, "atext\n", 6));
    (void)unlink(in_root("settled"));
}

/* The close that waited for a save that fails again stays, and says so. */
static void failed_not_closed(void)
{
    const char *path = answers_start();
    put(in_root("fail-save"), "", 0);
    answers_twice();
    save_and_close();
    WAIT_FOR(status_hash() == first_answer);
    int status;
    CHECK(alive(&status) && holds(path, "text\n", 5));
    answers_end();
    CHECK(holds(path, "atext\n", 6));
}

static void hold_loop(void) { put(in_root("hold-loop"), "", 0); }
static void free_loop(void)
{
    linger();               /* what was sent has arrived */
    CHECK(unlink(in_root("hold-loop")) == 0);
}

/* What another program wrote is replaced by the second request alone: the one
 * that follows the warning on the screen, and nothing between them. */
static void replace_asks(void)
{
    const char *path = in_root("theirs.txt"), *const args[] = { path, NULL };
    const char *theirs = file_of("THEIRS"), *others = file_of("OTHERS");
    put_text(path, file_of("mine"));
    start(args);
    key('a');
    WAIT_FOR(shows_caret(0, 1));
    put_text(path, theirs);
    /* Held: its repeats are the same request. */
    press(code_of(CTRL), true);
    press(code_of('s'), true);
    (void)xcb_flush(x);
    (void)usleep(800000);   /* (P) app_window's REPEAT_DELAY_MS is 300 */
    press(code_of('s'), false);
    press(code_of(CTRL), false);
    (void)xcb_flush(x);
    linger();
    CHECK(holds_text(path, theirs));
    WAIT_FOR(says(ask_replace));
    /* The warning went with the next command: the next save warns again. */
    key('b');
    WAIT_FOR(shows_caret(0, 2));
    linger();
    CHECK(!says(ask_replace));
    chord(CTRL, 0, 's');
    linger();
    CHECK(holds_text(path, theirs) && says(ask_replace));
    key(RIGHT);
    key(LEFT);
    /* Both sent before the first could be answered. */
    hold_loop();
    chord(CTRL, 0, 's');
    chord(CTRL, 0, 's');
    free_loop();
    linger();
    CHECK(holds_text(path, theirs) && says(ask_replace));
    /* It is given for the version that was found, not for a newer one. */
    put_text(path, others);
    chord(CTRL, 0, 's');
    linger();
    CHECK(holds_text(path, others) && says(ask_replace) && title_marked());
    put_text(path, theirs);
    answer(ENTER);
    WAIT_FOR(says(NEWS_AGAIN));
    CHECK(holds_text(path, theirs) && title_marked());
    chord(CTRL, 0, 's');
    WAIT_FOR(says(ask_replace));
    linger();
    answer(ENTER);
    WAIT_FOR(holds_text(path, file_of("abmine")));
    WAIT_FOR(says("Saved"));
    quit(0);
}

static void locked(const char *path, const char *text, mode_t mode)
{
    (void)unlink(path);
    put_text(path, text);
    CHECK(chmod(path, mode) == 0);
}

static bool mode_is(const char *path, mode_t mode)
{
    struct stat st;
    return stat(path, &st) == 0 && (st.st_mode & 07777u) == mode;
}

/* A file without write permission has a question of its own, by the rules of
 * the other two, and one that is changed as well a third that names both: its
 * one answer covers both. */
static void write_protected(void)
{
    static const mode_t modes[] = { 0444, 0400 };
    const char *ask = ask_protected;
    const char *path = in_root("locked.txt"), *const args[] = { path, NULL };
    int status;
    for (size_t i = 0; i < sizeof modes / sizeof *modes; i++) {
        const char *before = file_of("mine");
        locked(path, before, modes[i]);
        start(args);
        key('a');
        WAIT_FOR(shows_caret(0, 1));
        press(code_of(CTRL), true);
        press(code_of('s'), true);
        (void)xcb_flush(x);
        (void)usleep(800000);   /* (P) as in replace_asks */
        press(code_of('s'), false);
        press(code_of(CTRL), false);
        (void)xcb_flush(x);
        WAIT_FOR(says(ask));
        CHECK(holds_text(path, before) && title_marked());
        key('b');               /* withdraws it */
        WAIT_FOR(shows_caret(0, 2));
        hold_loop();
        chord(CTRL, 0, 's');
        chord(CTRL, 0, 's');
        chord(CTRL, 0, 'q');
        free_loop();
        linger();
        CHECK(alive(&status) && holds_text(path, before));
        WAIT_FOR(says(ask));
        answer(ENTER);
        WAIT_FOR(holds_text(path, file_of("abmine")));
        WAIT_FOR(says("Saved"));
        CHECK(mode_is(path, modes[i]));

        const char *theirs = file_of("THEIRS");
        key('c');
        WAIT_FOR(shows_caret(0, 3));
        locked(path, theirs, modes[i]);
        chord(CTRL, 0, 's');
        WAIT_FOR(says(ask_both));
        linger();
        CHECK(holds_text(path, theirs) && mode_is(path, modes[i]));
        answer(ENTER);
        WAIT_FOR(holds_text(path, file_of("abcmine")));
        WAIT_FOR(says("Saved"));
        CHECK(mode_is(path, modes[i]));
        quit(0);
    }
}

/* The size the window has is the size it names, and Ctrl+0 returns to the
 * one it started with. */
static void font_sizes(void)
{
    const char *path = in_root("sizes.txt"), *const args[] = { "--font-size", "11", path, NULL };
    put_text(path, file_of("mine"));
    CHECK(mkdir(in_root("config/sublimite-v2"), 0700) == 0);
    put(in_root("config/sublimite-v2/config.toml"), "broken", 6);
    start(args);
    WAIT_FOR(says("font size 11 pt"));
    int h = cell.h;
    chord(CTRL, 0, '=');
    WAIT_FOR(calibrated() && cell.h > h);
    WAIT_FOR(says("Font size 12 pt"));
    chord(CTRL, 0, '0');
    WAIT_FOR(calibrated() && cell.h == h);
    WAIT_FOR(says("Font size 11 pt"));
    CHECK(unlink(in_root("config/sublimite-v2/config.toml")) == 0);
    quit(0);
}

/* Text is given up by the answer that follows the question on the screen. */
static void discard_asks(void)
{
    const char *path = in_root("discard.txt"), *const args[] = { path, NULL }, *before = file_of("mine");
    int status;
    put_text(path, before);
    start(args);
    key('a');
    WAIT_FOR(shows_caret(0, 1));
    hold_loop();
    for (int i = 0; i < 3; i++) key(RIGHT);
    chord(CTRL, 0, 'q');
    chord(CTRL, 0, 'q');
    close_button();
    free_loop();
    linger();
    CHECK(alive(&status));
    WAIT_FOR(says(ask_discard));
    key(LEFT);              /* withdraws it */
    linger();
    CHECK(!says(ask_discard));
    close_button();
    linger();
    CHECK(alive(&status) && says(ask_discard) && holds_text(path, before));
    answer(ENTER);
    CHECK(ended() == 0 && journals() == 0 && holds_text(path, before));
}

/* ---- the key that asks never answers ---- */

/* (G) The tester's: a bounce of the key, a double press and a person's. */
static const unsigned pauses_ms[] = { 0, 2, 10, 20, 40, 100 };
#define PAUSES (sizeof pauses_ms / sizeof *pauses_ms)

/* Unsaved text "a" before the messages; what saving it then meets. */
typedef enum hurdle { FREE, CHANGED, PROTECTED, BOTH } hurdle;
static const char *first_line(hurdle h) { return h == CHANGED || h == BOTH ? "THEIRS" : "mine"; }
static const char *question_of(hurdle h)
{
    return h == FREE ? ask_discard : h == CHANGED ? ask_replace : h == PROTECTED ? ask_protected : ask_both;
}
static void ask_for(hurdle h)
{
    chord(CTRL, 0, h == FREE ? 'q' : 's');
    WAIT_FOR(says(question_of(h)));
    linger();               /* its frame is presented */
}

static const char *unsaved_start(const char *name, hurdle meets)
{
    const char *path = in_root(name);
    locked(path, file_of("mine"), meets == PROTECTED ? 0444 : 0644);
    start((const char *const[]){ path, NULL });
    key('a');
    WAIT_FOR(shows_caret(0, 1));
    if (meets == CHANGED) put_text(path, file_of("THEIRS"));
    if (meets == BOTH) locked(path, file_of("THEIRS"), 0444);
    return path;
}

static void withdraw(const char *question)
{
    key(ESC);
    WAIT_FOR(!says(question));
    linger();
}

static void double_quit(void)
{
    int status;
    const char *path = unsaved_start("double.txt", FREE);
    for (int button = 0; button < 2; button++)
        for (size_t i = 0; i < PAUSES; i++) {
            for (int twice = 0; twice < 2; twice++) {
                if (button) close_button();
                else chord(CTRL, 0, 'q');
                if (!twice) (void)usleep(pauses_ms[i] * 1000u);
            }
            linger();
            CHECK(alive(&status) && title_marked());
            WAIT_FOR(says(ask_discard));
            withdraw(ask_discard);
        }
    CHECK(journals() == 1);
    chord(CTRL, 0, 'q');
    WAIT_FOR(says(ask_discard));
    chord(CTRL, 0, 's');        /* as before: it saves, and the next one closes */
    WAIT_FOR(holds_text(path, file_of("amine")));
    WAIT_FOR(says("Saved"));
    quit(0);
}

static void double_save(void)
{
    for (int protect = 0; protect < 2; protect++) {
        const char *path = unsaved_start("double-save.txt", protect ? PROTECTED : CHANGED);
        const char *question = protect ? ask_protected : ask_replace;
        for (size_t i = 0; i < PAUSES; i++) {
            chord(CTRL, 0, 's');
            (void)usleep(pauses_ms[i] * 1000u);
            chord(CTRL, 0, 's');
            linger();
            CHECK(holds_text(path, file_of(protect ? "mine" : "THEIRS")));
            WAIT_FOR(says(question));
            withdraw(question);
        }
        CHECK(title_marked());
        quit_discard();
        CHECK(holds_text(path, file_of(protect ? "mine" : "THEIRS")));
        (void)unlink(path);
    }
}

/* Held while the focus leaves for 50 ms: the server's next repeat comes as a
 * press of its own. */
static void held(uint32_t sym)
{
    press(code_of(CTRL), true);
    press(code_of(sym), true);
    (void)xcb_flush(x);
    (void)usleep(800000);       /* (P) app_window's REPEAT_DELAY_MS is 300 */
    (void)xcb_set_input_focus(x, XCB_INPUT_FOCUS_PARENT, top, XCB_CURRENT_TIME);
    (void)xcb_flush(x);
    (void)usleep(50000);
    (void)xcb_set_input_focus(x, XCB_INPUT_FOCUS_PARENT, window, XCB_CURRENT_TIME);
    (void)xcb_flush(x);
    (void)usleep(800000);
    press(code_of(sym), false);
    press(code_of(CTRL), false);
    (void)xcb_flush(x);
    linger();
}

static void held_quit(void)
{
    int status;
    const char *path = unsaved_start("held.txt", FREE);
    held('q');
    CHECK(alive(&status) && title_marked() && says(ask_discard));
    CHECK(holds_text(path, file_of("mine")));
    /* An answer that was down before the question is none either. */
    withdraw(ask_discard);
    press(code_of(CTRL), true);
    press(code_of(ENTER), true);
    (void)xcb_flush(x);
    (void)usleep(50000);
    press(code_of('q'), true);
    press(code_of('q'), false);
    (void)xcb_flush(x);
    WAIT_FOR(says(ask_discard));
    linger();
    press(code_of(CTRL), false);
    held(ENTER);
    CHECK(alive(&status) && says(ask_discard) && shows_caret(0, 1));
    answer(ENTER);
    CHECK(ended() == 0 && journals() == 0);
}

static void held_save(void)
{
    for (int protect = 0; protect < 2; protect++) {
        const char *path = unsaved_start("held-save.txt", protect ? PROTECTED : CHANGED);
        held('s');
        CHECK(holds_text(path, file_of(protect ? "mine" : "THEIRS")) && title_marked());
        CHECK(says(protect ? ask_protected : ask_replace));
        quit_discard();
        (void)unlink(path);
    }
}

/* Every question: withdrawn by Esc, a letter, a caret key and a click, after
 * which the answer does nothing; answered by either Enter key. */
static void questions(void)
{
    int status;
    const char *const all[] = { ask_discard, ask_replace, ask_protected };
    for (int q = 0; q < 3; q++) {
        for (int keypad = 0; keypad < 2; keypad++) {
            char name[32];
            (void)snprintf(name, sizeof name, "question-%d-%d.txt", q, keypad);
            const char *path = unsaved_start(name, q == 0 ? FREE : q == 1 ? CHANGED : PROTECTED);
            const char *first = q == 1 ? "THEIRS" : "mine";
            uint32_t asks = q ? 's' : 'q';
            answer(ENTER);              /* without a question it is nothing */
            linger();
            CHECK(alive(&status) && shows_caret(0, 1));
            for (int way = 0; way < 4 && !keypad; way++) {
                chord(CTRL, 0, asks);
                WAIT_FOR(says(all[q]));
                linger();
                if (way == 0) key(ESC);
                else if (way == 1) key('b');
                else if (way == 2) key(LEFT);
                else click(0, 1, 1);
                WAIT_FOR(!says(all[q]));
                answer(ENTER);
                answer(KP_ENTER);
                linger();
                CHECK(alive(&status) && title_marked() && holds_text(path, file_of(first)));
                CHECK(shows_caret(0, way == 0 ? 1 : way == 1 ? 2 : 1));
            }
            const char *text = keypad ? "amine" : "abmine";
            chord(CTRL, 0, asks);
            WAIT_FOR(says(all[q]));
            linger();
            chord(CTRL, SHIFT, keypad ? KP_ENTER : ENTER);  /* no other chord answers */
            chord(CTRL, ALT, keypad ? KP_ENTER : ENTER);
            linger();
            CHECK(alive(&status) && holds_text(path, file_of(first)) && says(all[q]));
            if (q == 1) {               /* another version since: the old answer is void */
                put_text(path, file_of("OTHERS"));
                answer(keypad ? KP_ENTER : ENTER);
                linger();
                CHECK(holds_text(path, file_of("OTHERS")));
                WAIT_FOR(says(NEWS_AGAIN));
                chord(CTRL, 0, asks);
                WAIT_FOR(says(all[q]));
                linger();
            }
            answer(keypad ? KP_ENTER : ENTER);
            if (q) {
                WAIT_FOR(holds_text(path, file_of(text)));
                WAIT_FOR(says("Saved"));
                quit(0);
            } else {
                CHECK(ended() == 0 && journals() == 0 && holds_text(path, file_of("mine")));
            }
            (void)unlink(path);
        }
    }
}

/* A question another one follows is not answered with it. */
static void question_replaced(void)
{
    int status;
    const char *path = unsaved_start("replaced.txt", CHANGED);
    chord(CTRL, 0, 's');
    WAIT_FOR(says(ask_replace));
    linger();
    chord(CTRL, 0, 'q');
    WAIT_FOR(says(ask_discard));
    linger();
    chord(CTRL, 0, 's');
    WAIT_FOR(says(ask_replace));
    CHECK(alive(&status) && holds_text(path, file_of("THEIRS")));
    linger();
    chord(CTRL, 0, 'q');
    WAIT_FOR(says(ask_discard));
    linger();
    answer(ENTER);
    CHECK(ended() == 0 && journals() == 0 && holds_text(path, file_of("THEIRS")));
}

/* An answer given before the question is presented does nothing: not one that
 * was sent with the request, and not one whose frame the server has shown
 * while the editor has no word of it yet. */
static void early_answer(void)
{
    int status;
    for (int save = 0; save < 2; save++) {
        const char *path = unsaved_start("early-answer.txt", save ? CHANGED : FREE), *question = save ? ask_replace : ask_discard;
        const char *first = save ? "THEIRS" : "mine";
        hold_loop();
        chord(CTRL, 0, save ? 's' : 'q');
        answer(ENTER);
        answer(KP_ENTER);
        free_loop();
        WAIT_FOR(says(question));
        linger();
        CHECK(alive(&status) && shows_caret(0, 1) && says(question) && holds_text(path, file_of(first)));
        withdraw(question);

        if (save) {
            chord(CTRL, 0, 's');
            WAIT_FOR(says(question));
            linger();
        } else {
            put(in_root("hold-present"), "", 0);
            chord(CTRL, 0, 'q');
            WAIT_FOR(says(question));
            answer(ENTER);
            linger();           /* (P) far below raster's watchdog of 3 s */
            CHECK(unlink(in_root("hold-present")) == 0);
            linger();
            CHECK(alive(&status) && shows_caret(0, 1) && says(question) && holds_text(path, file_of(first)));
            /* Nor one the editor reads together with that word. */
            withdraw(question);
            put(in_root("hold-present"), "", 0);
            chord(CTRL, 0, 'q');
            WAIT_FOR(says(question));
            hold_loop();
            answer(ENTER);
            linger();
            CHECK(unlink(in_root("hold-present")) == 0);
            free_loop();
            linger();
            CHECK(alive(&status) && says(question));
            /* Nor does a question that follows inherit the word of the last. */
            put(in_root("hold-present"), "", 0);
            chord(CTRL, 0, 'q');
            linger();
            answer(ENTER);
            linger();
            CHECK(alive(&status));
            CHECK(unlink(in_root("hold-present")) == 0);
            linger();
            CHECK(alive(&status) && says(question));
        }
        answer(ENTER);
        if (save) {
            WAIT_FOR(holds_text(path, file_of("amine")));
            WAIT_FOR(says("Saved"));
            quit(0);
        } else {
            CHECK(ended() == 0 && journals() == 0 && holds_text(path, file_of("mine")));
        }
    }
}

/* ---- a key that was down before the keyboard came ---- */

static xcb_window_t other_window(void)
{
    xcb_window_t w = xcb_generate_id(x);
    uint32_t events[2] = { 1, XCB_EVENT_MASK_KEY_PRESS };
    (void)xcb_create_window(x, XCB_COPY_FROM_PARENT, w, top, SCREEN_W - 100, SCREEN_H - 100, 90, 90, 0,
        XCB_WINDOW_CLASS_INPUT_OUTPUT, XCB_COPY_FROM_PARENT, XCB_CW_OVERRIDE_REDIRECT | XCB_CW_EVENT_MASK, events);
    (void)xcb_map_window(x, w);
    xcb_generic_error_t *e = xcb_request_check(x, xcb_set_input_focus_checked(x, XCB_INPUT_FOCUS_PARENT, w,
                                                                             XCB_CURRENT_TIME));
    CHECK(!e);
    return w;
}

static void focus_editor(void)
{
    (void)xcb_set_input_focus(x, XCB_INPUT_FOCUS_PARENT, window, XCB_CURRENT_TIME);
    (void)xcb_flush(x);
}

static void keyboard_grab(void)
{
    xcb_grab_keyboard_reply_t *r = xcb_grab_keyboard_reply(x,
        xcb_grab_keyboard(x, 0, top, XCB_CURRENT_TIME, XCB_GRAB_MODE_ASYNC, XCB_GRAB_MODE_ASYNC), NULL);
    CHECK(r && r->status == XCB_GRAB_STATUS_SUCCESS);
    free(r);
}

/* Ctrl+Enter goes down for another program, whose window closes or whose
 * grab ends, and is still down when the keyboard is the editor's. The server
 * then repeats it (P: Xvfb first after 660 ms) as a press nobody made here. */
static void held_elsewhere(bool grab)
{
    static const unsigned held_ms[] = { 100, 300, 700, 1200 };
    int status;
    for (hurdle h = FREE; h <= PROTECTED; h++) {
        const char *path = unsaved_start(grab ? "grab.txt" : "elsewhere.txt", h);
        ask_for(h);
        for (size_t i = 0; i < sizeof held_ms / sizeof *held_ms; i++) {
            xcb_window_t other = 0;
            if (grab) keyboard_grab();
            else other = other_window();
            press(code_of(CTRL), true);
            press(code_of(ENTER), true);
            (void)xcb_flush(x);
            (void)usleep(50000);
            if (grab) {
                (void)xcb_ungrab_keyboard(x, XCB_CURRENT_TIME);
                (void)xcb_flush(x);
            } else {
                (void)xcb_destroy_window(x, other);
                focus_editor();
            }
            (void)usleep(held_ms[i] * 1000u);
            press(code_of(ENTER), false);
            press(code_of(CTRL), false);
            (void)xcb_flush(x);
            linger();
            CHECK(alive(&status) && holds_text(path, file_of(first_line(h))) && says(question_of(h)));
        }
        /* One fresh Enter answers, here with a Ctrl that was down before. */
        xcb_window_t other = other_window();
        press(code_of(CTRL), true);
        (void)xcb_destroy_window(x, other);
        focus_editor();
        linger();
        key(ENTER);
        press(code_of(CTRL), false);
        (void)xcb_flush(x);
        if (h == FREE) {
            CHECK(ended() == 0 && journals() == 0 && holds_text(path, file_of("mine")));
        } else {
            WAIT_FOR(holds_text(path, file_of("amine")));
            WAIT_FOR(says("Saved"));
            quit(0);
        }
        (void)unlink(path);
    }
}
static void held_in_window(void) { held_elsewhere(false); }
static void held_in_grab(void) { held_elsewhere(true); }

/* A focus without the server's list of the keys that are down: Enter counts
 * as held until its release. */
static void no_key_list(void)
{
    int status;
    const char *path = unsaved_start("no-list.txt", FREE);
    ask_for(FREE);
    xcb_focus_in_event_t e = { .response_type = XCB_FOCUS_IN, .event = window,
                               .detail = XCB_NOTIFY_DETAIL_NONLINEAR, .mode = XCB_NOTIFY_MODE_NORMAL };
    char wire[32] = { 0 };
    memcpy(wire, &e, sizeof e);
    (void)xcb_send_event(x, 0, window, 0, wire);
    answer(ENTER);
    linger();
    CHECK(alive(&status) && says(ask_discard) && holds_text(path, file_of("mine")));
    answer(ENTER);
    CHECK(ended() == 0 && journals() == 0);
}

/* ---- an answer covers what its question named ---- */

typedef enum event { WRITTEN, LOCKED, DELETED, DIRECTORY } event;

/* What the answered save finds beyond that is news and no question: nothing
 * is replaced, and Ctrl+Enter then does nothing. Ctrl+S asks for all of it,
 * and that answer saves. */
static void new_facts(void)
{
    static const struct { hurdle asked; event then; const char *news; hurdle next; } rows[] = {
        { CHANGED, WRITTEN, NEWS_AGAIN, CHANGED },      { CHANGED, LOCKED, NEWS_PROTECTED, BOTH },
        { CHANGED, DELETED, NEWS_DELETED, CHANGED },    { CHANGED, DIRECTORY, NEWS_NO_FILE, CHANGED },
        { PROTECTED, WRITTEN, NEWS_CHANGED, BOTH },     { PROTECTED, DELETED, NEWS_DELETED, CHANGED },
        { PROTECTED, DIRECTORY, NEWS_NO_FILE, CHANGED }, { BOTH, WRITTEN, NEWS_AGAIN, BOTH },
        { BOTH, DELETED, NEWS_DELETED, CHANGED },
    };
    int status;
    for (size_t i = 0; i < sizeof rows / sizeof *rows; i++) {
        const char *path = unsaved_start("facts.txt", rows[i].asked), *now = file_of("OTHERS");
        bool file = rows[i].then == WRITTEN || rows[i].then == LOCKED;
        ask_for(rows[i].asked);
        CHECK(unlink(path) == 0);
        if (file) locked(path, now, rows[i].next == BOTH ? 0444 : 0644);
        if (rows[i].then == DIRECTORY) CHECK(mkdir(path, 0755) == 0);
        for (int twice = 0; twice < 2; twice++) {
            answer(ENTER);
            WAIT_FOR(says(rows[i].news));
            linger();
            struct stat st;
            CHECK(alive(&status) && title_marked() && says(rows[i].news));
            if (file) CHECK(holds_text(path, now));
            else if (rows[i].then == DELETED) CHECK(stat(path, &st) != 0);
            else CHECK(stat(path, &st) == 0 && S_ISDIR(st.st_mode));
        }
        if (rows[i].then == DIRECTORY) {
            chord(CTRL, 0, 's');            /* no question: no answer could make it a file */
            linger();
            CHECK(says(rows[i].news) && rmdir(path) == 0);
        }
        ask_for(rows[i].next);
        answer(ENTER);
        WAIT_FOR(holds_text(path, file_of("amine")));
        WAIT_FOR(says("Saved"));
        CHECK(!file || mode_is(path, rows[i].next == BOTH ? 0444 : 0644));
        quit(0);
        CHECK(unlink(path) == 0);
    }
}

/* The file changes again before the answer, which comes as a double press. */
static void answered_twice(void)
{
    static const unsigned apart_ms[] = { 0, 40, 70, 200 };
    const char *path = unsaved_start("twice.txt", CHANGED);
    for (size_t i = 0; i < sizeof apart_ms / sizeof *apart_ms; i++) {
        ask_for(CHANGED);
        put_text(path, file_of("OTHERS"));
        answer(ENTER);
        (void)usleep(apart_ms[i] * 1000u);
        answer(ENTER);
        linger();
        CHECK(holds_text(path, file_of("OTHERS")) && title_marked());
        WAIT_FOR(says(NEWS_AGAIN));
    }
    /* A save asked for while the answered one runs may ask. */
    ask_for(CHANGED);
    put_text(path, file_of("THEIRS"));
    hold_loop();
    answer(ENTER);
    chord(CTRL, 0, 's');
    free_loop();
    WAIT_FOR(says(ask_replace));
    CHECK(holds_text(path, file_of("THEIRS")));
    linger();
    answer(ENTER);
    WAIT_FOR(holds_text(path, file_of("amine")));
    WAIT_FOR(says("Saved"));
    quit(0);
}

/* A letter the journal held is published while the question stands: it was
 * asked about another text. */
static void text_moves_on(void)
{
    int status;
    (void)unsaved_start("moves.txt", FREE);
    put(in_root("full-disk"), "", 0);
    key('b');
    linger();
    ask_for(FREE);
    CHECK(shows_caret(0, 1) && unlink(in_root("full-disk")) == 0);
    pointer(0, 5, 0, false);        /* any turn repairs the record */
    WAIT_FOR(shows_caret(0, 2));
    linger();
    CHECK(!says(ask_discard));
    answer(ENTER);
    linger();
    CHECK(alive(&status) && title_marked());
    quit_discard();
}

/* Pictures the measure must not be taken from: a caret cut below or above
 * (a frame is drawn in rows), and the built-in font of a first frame. */
static void measure(void)
{
    enum { W = 200, H = 120 };
    static const struct { int x, y, w, h; bool whole; } carets[] = {
        { 70, 20, 10, 20, true }, { 70, 20, 10, 16, false }, { 70, 24, 10, 16, false }, { 56, 15, 8, 15, false } };
    static uint32_t px[W * H];
    for (size_t i = 0; i < sizeof carets / sizeof *carets; i++) {
        picture p = { .px = px, .w = W, .h = H };
        for (int k = 0; k < W * H; k++) {
            int cx = k % W - carets[i].x, cy = k / W - carets[i].y;
            px[k] = cx >= 0 && cx < carets[i].w && cy >= 0 && cy < carets[i].h ? 0x1f66c1u : 0xfbfbffu;
        }
        CHECK(calibrate(&p) == carets[i].whole);
    }
}

/* (P) What draw_status needs to show all of a message: a cell of the name,
 * the mark and three spaces beside it. */
static int whole_cells(const char *message) { return (int)strlen(message) + 5; }

/* The question keeps its place when the window is narrow: name and position
 * give way first. Where it does not fit, the row says what to do instead. */
static void narrow_question(void)
{
    enum { NARROW = 48 };       /* (G) cells: under half a line of 100 */
    int status;
    const char *path = in_root("a-rather-long-name-for-a-narrow-window.c");
    put_text(path, file_of("mine"));
    start((const char *const[]){ path, NULL });
    key('a');
    WAIT_FOR(shows_caret(0, 1));
    chord(CTRL, 0, 'q');
    WAIT_FOR(says(ask_discard));
    int whole = whole_cells(ask_discard);
    const int cells[] = { whole + 4, NARROW, whole - 1, whole };
    for (size_t i = 0; i < sizeof cells / sizeof *cells; i++) {
        int cols = cells[i];
        resize((uint32_t)(cols * cell.w), 600);
        linger();
        picture p = look();
        CHECK(p.w / cell.w == cols);
        if (cols >= whole) {
            int fits = cols - 7 < (int)strlen(ask_discard) ? cols - 7 : (int)strlen(ask_discard);
            WAIT_FOR(says_row(said_in(ask_discard), fits)); /* the rows lose 7 cells to the gutter (P) */
            continue;
        }
        WAIT_FOR(says(WIDEN));
        answer(ENTER);
        linger();
        CHECK(alive(&status));
    }
    answer(ENTER);
    CHECK(ended() == 0 && journals() == 0);
}

static void hold_present(void) { put(in_root("hold-present"), "", 0); }
static void free_present(void) { CHECK(unlink(in_root("hold-present")) == 0); }

/* The question stands, unanswered; the answer it gets now counts. */
static void still_asks(hurdle h, const char *path)
{
    int status;
    WAIT_FOR(says(question_of(h)));
    linger();
    CHECK(alive(&status) && holds_text(path, file_of(first_line(h))));
    answer(ENTER);
    if (h == FREE) {
        CHECK(ended() == 0 && journals() == 0 && holds_text(path, file_of("mine")));
    } else {
        WAIT_FOR(holds_text(path, file_of("amine")));
        WAIT_FOR(says("Saved"));
        quit(0);
    }
    (void)unlink(path);
}

static void window_away(void)
{
    (void)xcb_unmap_window(x, window);
    (void)xcb_flush(x);
}

static void window_back(void)
{
    (void)xcb_map_window(x, window);
    (void)xcb_set_input_focus(x, XCB_INPUT_FOCUS_PARENT, window, XCB_CURRENT_TIME);
    (void)xcb_flush(x);
}

/* A question asked in a window that is not on the screen, or that left it,
 * is on no screen: the server calls such frames presented all the same.
 * From the map on no frame is reported, so no answer may count. */
static void unmapped_question(void)
{
    static const struct { hurdle h; bool seen; useconds_t us; } rows[] = {
        { FREE, false, 0 }, { FREE, false, 2000 }, { FREE, false, 5000 },  /* (M) the tester's */
        { FREE, true, 0 }, { BOTH, false, 0 }, { BOTH, true, 5000 } };
    for (size_t i = 0; i < sizeof rows / sizeof *rows; i++) {
        hurdle h = rows[i].h;
        const char *path = unsaved_start("unmapped.txt", h);
        if (rows[i].seen) {
            ask_for(h);
            linger();
            window_away();
        } else if (h == FREE) {
            window_away();
            close_button();
        } else {
            hold_loop();
            chord(CTRL, 0, 's');
            window_away();
            free_loop();
        }
        linger();
        hold_present();
        window_back();
        (void)usleep(rows[i].us);
        answer(ENTER);
        linger();
        int status;
        CHECK(alive(&status) && holds_text(path, file_of(first_line(h))));
        free_present();
        still_asks(h, path);
    }
}

/* Nor is one that does not fit the window, in its length or its height. */
static void small_question(void)
{
    int status;
    static const struct { hurdle h; uint32_t w, h_px; } rows[] = {  /* the first three (M) the tester's */
        { FREE, 1, 1 }, { FREE, 30, 20 }, { FREE, 400, 18 }, { BOTH, 400, 18 },
        { FREE, 900, 0 }, { FREE, 0, 600 }, { CHANGED, 0, 600 }, { PROTECTED, 0, 600 }, { BOTH, 0, 600 } };
    for (size_t i = 0; i < sizeof rows / sizeof *rows; i++) {
        hurdle h = rows[i].h;
        const char *path = unsaved_start("small-question.txt", h);
        /* 0 is just too small: a cell too narrow, or a pixel too low for two
         * chrome rows and one of text (P). */
        resize(rows[i].w ? rows[i].w : (uint32_t)((whole_cells(question_of(h)) - 1) * cell.w),
               rows[i].h_px ? rows[i].h_px : (uint32_t)(3 * cell.h - 1));
        linger();
        chord(CTRL, 0, h == FREE ? 'q' : 's');
        linger();
        answer(ENTER);
        linger();
        CHECK(alive(&status) && holds_text(path, file_of(first_line(h))));
        if (i == 0) {                       /* what cannot be answered can be withdrawn */
            key(ESC);
            resize(900, 600);
            linger();
            answer(ENTER);
            linger();
            CHECK(alive(&status) && !says(ask_discard) && shows_caret(0, 1));
            chord(CTRL, 0, 'q');
        } else {                            /* the new size answers nothing before its frame */
            hold_present();
            resize(900, 600);
            answer(ENTER);
            linger();
            CHECK(alive(&status) && holds_text(path, file_of(first_line(h))));
            free_present();
        }
        still_asks(h, path);
    }

    /* Nor one that a larger font cuts after it was whole. */
    const char *path = unsaved_start("small-question.txt", FREE);
    resize((uint32_t)(whole_cells(ask_discard) * cell.w), 600);
    linger();
    hold_loop();
    for (int i = 0; i < 6; i++) chord(CTRL, 0, '=');
    chord(CTRL, 0, 'q');
    free_loop();
    linger();
    linger();
    answer(ENTER);
    linger();
    CHECK(alive(&status) && holds_text(path, file_of("mine")));
    resize((uint32_t)(2 * whole_cells(ask_discard) * cell.w), 600);
    linger();
    answer(ENTER);
    CHECK(ended() == 0 && journals() == 0);
}

/* A name without a file is a file to come. */
static void new_file(void)
{
    int status;
    const char *path = in_root("new.txt"), *const args[] = { path, NULL };
    (void)unlink(path);
    start(args);
    CHECK(strstr(title(), "new.txt") && !title_marked() && access(path, F_OK) != 0);
    key('a');
    WAIT_FOR(shows_caret(0, 1));
    chord(CTRL, 0, 's');
    WAIT_FOR(holds(path, "a", 1));
    WAIT_FOR(!title_marked());
    quit(0);

    CHECK(unlink(path) == 0);
    start(args);
    key('b');
    WAIT_FOR(shows_caret(0, 1));
    put(path, "theirs\n", 7);
    chord(CTRL, 0, 's');
    linger();
    CHECK(alive(&status) && holds(path, "theirs\n", 7));
    answer(ENTER);
    WAIT_FOR(holds(path, "b", 1));
    linger();
    quit(0);

    /* What cannot be opened gives its name to nothing. */
    const char *shut = in_root("shut.txt"), *link = in_root("link.txt");
    put(shut, "secret\n", 7);
    CHECK(chmod(shut, 0) == 0);
    CHECK(symlink("nowhere", link) == 0);
    const char *const refused[] = { in_root("home"), shut, link };
    for (size_t i = 0; i < sizeof refused / sizeof *refused; i++) {
        start((const char *const[]){ refused[i], NULL });
        WAIT_FOR(strstr(title(), "untitled"));
        key('c');
        WAIT_FOR(shows_caret(0, 1));
        chord(CTRL, 0, 's');
        linger();
        CHECK(alive(&status) && title_marked() && strstr(title(), "untitled"));
        quit_discard();
    }
    /* A name in no directory keeps its text until there is one. */
    static const char why[] = "directory does not exist";
    const char *lost = in_root("no-such/lost.txt");
    start((const char *const[]){ lost, NULL });
    CHECK(strstr(title(), "lost.txt"));
    for (size_t i = 0; i < LEN(why); i++) key((uint8_t)why[i]);
    WAIT_FOR(shows_caret(0, (int)LEN(why)));
    CHECK(!says_row(0, (int)LEN(why)));
    chord(CTRL, 0, 's');
    WAIT_FOR(says_row(0, (int)LEN(why)));
    CHECK(title_marked() && mkdir(in_root("no-such"), 0700) == 0);
    chord(CTRL, 0, 's');
    WAIT_FOR(holds(lost, why, LEN(why)));
    linger();
    quit(0);
    CHECK(chmod(shut, 0600) == 0 && holds(shut, "secret\n", 7) && access(in_root("nowhere"), F_OK) != 0);
}

/* A save asked for while one runs is done, not dropped. */
static void save_behind(void)
{
    const char *path = in_root("behind.txt"), *const args[] = { path, NULL };
    put_text(path, file_of("mine"));
    start(args);
    for (int closing = 0; closing < 2; closing++) {
        put(in_root("hold-save"), "", 0);
        key('a');
        chord(CTRL, 0, 's');
        linger();
        key('b');
        chord(CTRL, 0, 's');
        if (closing) chord(CTRL, 0, 'q');
        linger();
        CHECK(!says("Saved"));
        CHECK(unlink(in_root("hold-save")) == 0);
        if (closing) break;
        WAIT_FOR(holds_text(path, file_of("abmine")));
        WAIT_FOR(says("Saved"));
        WAIT_FOR(!title_marked());
    }
    CHECK(ended() == 0 && journals() == 0 && holds_text(path, file_of("ababmine")));
}

/* A quit that waits for a slow disk sleeps, though the text typed last is
 * due a barrier of its own meanwhile. */
static void slow_quit(void)
{
    const char *path = in_root("slow.txt"), *const args[] = { path, NULL };
    put(path, "text\n", 5);
    start(args);
    put(in_root("hold-sync"), "", 0);
    key('a');
    chord(CTRL, 0, 's');
    linger();
    CHECK(holds(path, "text\n", 5));        /* the journal has to know of the save first */
    chord(CTRL, 0, 'q');
    (void)usleep(1500000);  /* (P) app_session's BARRIER_DELAY_NS is 1 s */
    int status;
    CHECK(alive(&status));
    uint64_t before = ticks();
    (void)usleep(1000000);
    uint64_t spent = ticks() - before;
    (void)printf("quitting on a slow disk: %llu ticks of 100 in 1 s\n", (unsigned long long)spent);
    CHECK(unlink(in_root("hold-sync")) == 0);
    CHECK(spent <= 1);      /* (P) as in idle */
    CHECK(ended() == 0 && journals() == 0 && holds(path, "atext\n", 6));
}

static void pointer(int row, int col, uint8_t button, bool down)
{
    xcb_translate_coordinates_reply_t *t = xcb_translate_coordinates_reply(x,
        xcb_translate_coordinates(x, window, top, 0, 0), NULL);
    CHECK(t);
    int px = t->dst_x + cell.x + col * cell.w + 1, py = t->dst_y + cell.y + row * cell.h + cell.h / 2;
    free(t);
    (void)fake(x, XCB_MOTION_NOTIFY, 0, 0, top, (int16_t)px, (int16_t)py, 0);
    if (button) (void)fake(x, down ? XCB_BUTTON_PRESS : XCB_BUTTON_RELEASE, button, 0, XCB_NONE, 0, 0, 0);
    (void)xcb_flush(x);
}

static void click(int row, int col, uint8_t button)
{
    pointer(row, col, button, true);
    pointer(row, col, button, false);
}

/* Clicks, a drag, the wheel and Shift, each told by the bytes a letter
 * typed after it replaces. */
static void pointing(void)
{
    enum { ROWS = 200 };
    static char before[ROWS * 16], after[ROWS * 16 + 64];
    const char *path = in_root("pointing.txt"), *const args[] = { path, NULL };
    int n = 0;
    for (int i = 0; i < ROWS; i++) n += snprintf(before + n, sizeof before - (size_t)n, "line %03d end\n", i);
    put_text(path, before);
    start(args);
    click(2, 3, 1);
    WAIT_FOR(shows_caret(2, 3));
    key('1');
    WAIT_FOR(shows_caret(2, 4));
    pointer(3, 0, 1, true);
    pointer(3, 2, 0, false);
    pointer(3, 4, 0, false);
    pointer(3, 4, 1, false);
    WAIT_FOR(shows_caret(3, 4));
    key('2');
    WAIT_FOR(shows_caret(3, 1));
    click(4, 6, 1);
    click(4, 6, 1);         /* the word */
    WAIT_FOR(shows_caret(4, 8));
    key('3');
    WAIT_FOR(shows_caret(4, 6));
    click(5, 0, 1);
    WAIT_FOR(shows_caret(5, 0));
    chord(SHIFT, 0, RIGHT);
    chord(SHIFT, 0, RIGHT);
    WAIT_FOR(shows_caret(5, 2));
    key('4');
    WAIT_FOR(shows_caret(5, 1));
    /* The wheel moves the rows under the caret, by whole rows, and back. */
    click(5, 5, 5);
    WAIT_FOR(shows_caret(2, 1));
    click(5, 5, 4);
    WAIT_FOR(shows_caret(5, 1));
    click(5, 5, 5);
    WAIT_FOR(shows_caret(2, 1));
    click(5, 0, 1);         /* line 8 */
    WAIT_FOR(shows_caret(5, 0));
    key('5');
    chord(CTRL, 0, 's');
    n = 0;
    for (int i = 0; i < ROWS; i++) {
        char line[32];
        (void)snprintf(line, sizeof line, "line %03d end", i);
        n += snprintf(after + n, sizeof after - (size_t)n, i == 2 ? "%.3s1%s\n" : i == 3 ? "%.0s2%s\n" :
                      i == 4 ? "%.5s3%s\n" : i == 5 ? "%.0s4%s\n" : i == 8 ? "%.0s5%s\n" : "%.0s%s\n",
                      line, line + (i == 2 ? 3 : i == 3 ? 4 : i == 4 ? 8 : i == 5 ? 2 : 0));
    }
    WAIT_FOR(holds_text(path, after));
    linger();
    quit(0);
}

/* A click means what was on the screen when it came, whatever the keys before
 * it do to the text or the view meanwhile, and none is dropped. */
static void quick_click(void)
{
    enum { ROWS = 100 };
    static char text[ROWS * 16], want[ROWS * 16 + 64];
    const char *path = in_root("quick.txt"), *const args[] = { path, NULL };
    int n = 0;
    for (int i = 0; i < ROWS; i++) n += snprintf(text + n, sizeof text - (size_t)n, "line %03d end\n", i);
    put_text(path, text);
    start(args);
#define QUEUED(...) do { linger(); hold_loop(); __VA_ARGS__; free_loop(); } while (0)
    QUEUED(key('a'), click(5, 3, 1), key('b'));
    WAIT_FOR(shows_caret(5, 4));
    QUEUED(key(ENTER), click(9, 4, 1), key('c'));       /* its line went down by one */
    WAIT_FOR(shows_caret(10, 5));
    QUEUED(key(PAGE_DOWN), click(2, 1, 1), key('d'));   /* the view comes back to it */
    WAIT_FOR(shows_caret(2, 2));
    chord(CTRL, 0, HOME);
    WAIT_FOR(shows_caret(0, 0));
    key(END);
    WAIT_FOR(shows_caret(0, 13));
    QUEUED(key('e'), click(0, 20, 1), key('f'));        /* the end of the line, not of what it was */
    WAIT_FOR(shows_caret(0, 15));
    QUEUED(key(ENTER), click(0, 20, 1), key('g'));      /* and not the next line */
    WAIT_FOR(shows_caret(0, 16));
    QUEUED(key('h'), pointer(4, 0, 1, true), pointer(4, 2, 0, false), pointer(4, 5, 0, false),
           pointer(4, 5, 1, false), key('i'));
    WAIT_FOR(shows_caret(4, 1));
    QUEUED(key(BACK), click(7, 6, 1), click(7, 6, 1), key('j'));    /* the word */
#undef QUEUED
    WAIT_FOR(shows_caret(7, 7));
    chord(CTRL, 0, 's');
    n = snprintf(want, sizeof want, "aline 000 endefgh\n\nline 001 end\nldine 002 end\n003 end\nline 004 end\n"
                 "linb\ne 005 j\n");
    for (int i = 6; i < ROWS; i++)
        n += snprintf(want + n, sizeof want - (size_t)n, i == 9 ? "linec %03d end\n" : "line %03d end\n", i);
    WAIT_FOR(!holds_text(path, text));
    linger();
    if (!holds_text(path, want)) (void)fprintf(stderr, "wanted\n%.200s\n", want);
    CHECK(holds_text(path, want));
    quit(0);
}

/* Nor for being seen: the keys were sent before the window went away. */
static void unseen(void)
{
    const char *path = in_root("unseen.txt"), *const args[] = { path, NULL };
    put(path, "abc\n", 4);
    start(args);
    put(in_root("hold-loop"), "", 0);
    for (int i = 0; i < 3; i++) {
        key(RIGHT);
        key('-');
    }
    chord(CTRL, 0, 's');
    linger();
    (void)xcb_unmap_window(x, window);
    (void)xcb_flush(x);
    linger();
    CHECK(unlink(in_root("hold-loop")) == 0);
    WAIT_FOR(holds(path, "a-b-c-\n", 7));
    linger();
    close_button();
    CHECK(ended() == 0 && journals() == 0);
}

/* No key and no save waits for a frame: the server answers none. The size
 * that does wait for it costs nothing. */
static void waiting(void)
{
    const char *path = in_root("waiting.txt"), *const args[] = { path, NULL };
    put(path, "abc\n", 4);
    start(args);
    put(in_root("hold-loop"), "", 0);
    for (int i = 0; i < 3; i++) key(RIGHT);
    key('d');
    resize(700, 500);
    chord(CTRL, 0, 's');
    linger();
    CHECK(kill(xvfb, SIGSTOP) == 0);
    CHECK(unlink(in_root("hold-loop")) == 0);
    WAIT_FOR(holds(path, "abcd\n", 5));
    linger();
    uint64_t before = ticks();
    (void)usleep(1000000);
    uint64_t spent = ticks() - before;
    CHECK(kill(xvfb, SIGCONT) == 0);
    (void)printf("waiting for a frame: %llu ticks of 100 in 1 s\n", (unsigned long long)spent);
    CHECK(spent <= 1);                      /* (P) as in idle */
    quit(0);
}

/* A full disk tears the record of a letter, and memory takes no journal. The next letter is refused and
 * does not wait for a repair: the save and the close behind it work. */
static void full_disk(void)
{
    const char *path = in_root("full.txt"), *const args[] = { path, NULL };
    put(path, "text\n", 5);
    start(args);
    key('a');
    WAIT_FOR(shows_caret(0, 1));
    no_journal(true);
    key('b');
    key('c');
    key(RIGHT);
    key('d');
    chord(CTRL, 0, 's');
    WAIT_FOR(holds(path, "atext\n", 6));
    linger();
    uint64_t before = ticks();
    (void)usleep(1000000);
    CHECK(ticks() - before <= 1);           /* (P) as in idle */
    no_journal(false);
    key('e');                               /* its turn repairs the record of b */
    linger();
    chord(CTRL, 0, 's');
    WAIT_FOR(!holds(path, "atext\n", 6));
    linger();
    no_journal(true);
    key('f');
    key('g');
    close_button();
    linger();
    answer(ENTER);
    CHECK(ended() == 0);
    no_journal(false);
}

/* ---- the journal's disk --------------------------------------------------
 * A RAM disk of the case's own, in a mount namespace of this program. */
static void ram_disk(unsigned mib)
{
    static bool apart;
    if (!apart) {
        char ids[64];
        uid_t uid = getuid();
        gid_t gid = getgid();
        CHECK(unshare(CLONE_NEWUSER | CLONE_NEWNS) == 0);
        int n = snprintf(ids, sizeof ids, "%u %u 1\n", (unsigned)uid, (unsigned)uid);
        put("/proc/self/uid_map", ids, (size_t)n);
        put("/proc/self/setgroups", "deny", 4);
        n = snprintf(ids, sizeof ids, "%u %u 1\n", (unsigned)gid, (unsigned)gid);
        put("/proc/self/gid_map", ids, (size_t)n);
        CHECK(mount(NULL, "/", NULL, MS_REC | MS_PRIVATE, NULL) == 0);
        CHECK(mkdir(in_root("ram"), 0700) == 0);
        apart = true;
    }
    char size[32];
    (void)snprintf(size, sizeof size, "size=%um,mode=700", mib);
    CHECK(mount("tmpfs", in_root("ram"), "tmpfs", MS_NOSUID | MS_NODEV, size) == 0);
    CHECK(setenv("XDG_DATA_HOME", in_root("ram"), 1) == 0);
    kept_in = "ram/sublimite-v2";
}

static void ram_disk_gone(void)
{
    CHECK(umount(in_root("ram")) == 0 && setenv("XDG_DATA_HOME", in_root("data"), 1) == 0);
    kept_in = "data/sublimite-v2";
}

static void fill_disk(void)
{
    static const char page[4096];
    int fd = open(in_root("ram/ballast"), O_WRONLY | O_CREAT | O_APPEND | O_CLOEXEC, 0600);
    CHECK(fd >= 0);
    while (write(fd, page, sizeof page) > 0) { }
    CHECK(errno == ENOSPC && close(fd) == 0);
}
static void free_disk(void) { CHECK(unlink(in_root("ram/ballast")) == 0); }

static const char *journal_path(void) { return in_root("ram/sublimite-v2/session.journal"); }
static struct stat journal_stat(void)
{
    struct stat st;
    CHECK(stat(journal_path(), &st) == 0);
    return st;
}

/* What the window says of the journal; the file of these cases shows it too. */
#define OFF "Crash recovery is off: the disk is full"
#define SAVED_OFF "Saved. Crash recovery is off: the disk is full"
#define OFF_DENIED "Crash recovery is off: access to its file is denied"
#define TO_MEMORY "The crash journal moves into memory. Typing goes on in a moment"
#define TO_DISK "The crash journal is written to the disk. Typing goes on in a moment"
#define UNUSABLE "The recovery file cannot be used and was left as it is: "
#define ASIDE "The recovery file that could not be used was kept as "
static const char *const off_says[] = { OFF, SAVED_OFF, OFF_DENIED, TO_MEMORY, TO_DISK, UNUSABLE, ASIDE, ASK_DISCARD };
static const char *off_file(const char *first)
{
    static char text[4][1000];
    static int turn;
    char *t = text[turn++ % 4];
    int n = snprintf(t, sizeof text[0], "%s\n", first);
    for (size_t i = 0; i < sizeof off_says / sizeof *off_says; i++)
        n += snprintf(t + n, sizeof text[0] - (size_t)n, "%s\n", off_says[i]);
    return t;
}
static bool tells(const char *message)
{
    int row = 0;
    while (strcmp(off_says[row], message) != 0) CHECK(++row < (int)(sizeof off_says / sizeof *off_says));
    return says_row(1 + row, (int)strlen(message));
}

/* (P) As in crash: the barrier follows the last key by a second, and leaves
 * whole pages. */
static void on_disk(void) { (void)usleep(1500000); }

/* "a" typed and on the disk, which is then full; "bc" typed. */
static void fill_while_typing(const char *path)
{
    const char *const args[] = { path, NULL };
    ram_disk(4);
    put_text(path, off_file(""));
    start(args);
    key('a');
    WAIT_FOR(shows_caret(0, 1));
    on_disk();
    fill_disk();
    key('b');
    key('c');
    WAIT_FOR(shows_caret(0, 3));
    WAIT_FOR(tells(OFF));
}

/* The disk fills up while somebody types: typing and saving go on, the row
 * says what is off, and it is on again once there is room. */
static void disk_fills(void)
{
    const char *path = in_root("fills.txt"), *const args[] = { path, NULL };
    fill_while_typing(path);
    chord(CTRL, 0, 's');
    WAIT_FOR(holds_text(path, off_file("abc")));
    WAIT_FOR(tells(SAVED_OFF));
    key('d');
    WAIT_FOR(shows_caret(0, 4));
    WAIT_FOR(tells(OFF) && !tells(SAVED_OFF));
    chord(CTRL, 0, 's');
    WAIT_FOR(tells(SAVED_OFF));
    free_disk();
    WAIT_FOR(!tells(OFF));
    key('e');
    WAIT_FOR(shows_caret(0, 5));
    on_disk();
    killed();
    start_at(args, 5);
    CHECK(title_marked());
    chord(CTRL, 0, 's');
    WAIT_FOR(holds_text(path, off_file("abcde")));
    WAIT_FOR(!title_marked());
    quit(0);
    ram_disk_gone();
}

/* Killed while the journal is in memory: the text comes back as it was before
 * the disk was full, also when it still is; and the editor starts without any
 * journal on such a disk. */
static void killed_in_memory(void)
{
    const char *path = in_root("full-kill.txt"), *const args[] = { path, NULL };
    fill_while_typing(path);
    killed();
    start_at(args, 1);
    CHECK(title_marked());
    key(HOME);                      /* the first message goes */
    WAIT_FOR(tells(OFF));
    chord(CTRL, 0, 's');
    WAIT_FOR(holds_text(path, off_file("a")));
    WAIT_FOR(tells(SAVED_OFF));
    quit(0);
    fill_disk();                    /* what the journal had */
    start(args);
    WAIT_FOR(tells(OFF));
    key('b');
    WAIT_FOR(shows_caret(0, 1));
    chord(CTRL, 0, 's');
    WAIT_FOR(holds_text(path, off_file("ba")));
    WAIT_FOR(!title_marked());
    quit(0);
    ram_disk_gone();
}

/* The end does not leave unsaved text to a journal in memory: the disk is
 * offered it once more, and the user is asked. */
static void quit_in_memory(void)
{
    const char *path = in_root("full-quit.txt"), *const args[] = { path, NULL };
    fill_while_typing(path);
    chord(CTRL, 0, 'q');
    WAIT_FOR(tells(ASK_DISCARD));
    linger();
    key(ESC);
    WAIT_FOR(tells(OFF));
    free_disk();
    chord(CTRL, 0, 'q');            /* does not wait for the interval */
    WAIT_FOR(tells(ASK_DISCARD));
    key(ESC);
    WAIT_FOR(!tells(ASK_DISCARD));
    CHECK(!tells(OFF));
    on_disk();
    killed();
    start_at(args, 3);
    CHECK(title_marked());
    on_disk();
    fill_disk();
    key('d');
    WAIT_FOR(shows_caret(0, 4));
    WAIT_FOR(tells(OFF));
    chord(CTRL, 0, 'q');
    WAIT_FOR(tells(ASK_DISCARD));
    chord(CTRL, 0, 's');
    WAIT_FOR(holds_text(path, off_file("abcd")));
    WAIT_FOR(tells(SAVED_OFF));
    quit(0);
    ram_disk_gone();
}

/* A journal that cannot be read does not end the start. It is left alone, and
 * kept beside the new one. */
static void unusable_journal(void)
{
    static const char junk[] = "not a journal that this editor may read";
    const char *path = in_root("unusable.txt"), *const args[] = { path, NULL };
    ram_disk(4);
    CHECK(mkdir(in_root("ram/sublimite-v2"), 0700) == 0);
    put(journal_path(), junk, LEN(junk));
    CHECK(chmod(journal_path(), 0) == 0);
    put_text(path, off_file(""));
    start(args);
    WAIT_FOR(tells(UNUSABLE));
    key('a');
    WAIT_FOR(shows_caret(0, 1));
    WAIT_FOR(tells(OFF_DENIED));
    chord(CTRL, 0, 's');
    WAIT_FOR(holds_text(path, off_file("a")));
    WAIT_FOR(!title_marked());
    key('b');
    WAIT_FOR(tells(ASIDE));
    CHECK(shows_caret(0, 2) && journals() == 2);
    DIR *d = opendir(in_root(kept_in));
    CHECK(d);
    unsigned found = 0;
    for (struct dirent *e; (e = readdir(d));) {
        char at[1600];
        if (!strstr(e->d_name, ".journal") || !strcmp(e->d_name, "session.journal")) continue;
        (void)snprintf(at, sizeof at, "%s/%s", in_root(kept_in), e->d_name);
        found += chmod(at, 0600) == 0 && holds(at, junk, LEN(junk)) && unlink(at) == 0;
    }
    (void)closedir(d);
    CHECK(found == 1);
    on_disk();
    killed();
    start_at(args, 2);
    CHECK(title_marked());
    quit_discard();
    ram_disk_gone();
}

/* ---- a large journal, written by the same program without a window ------- */

static size_t netstring(char *out, const void *p, size_t n)
{
    size_t head = (size_t)sprintf(out, "%zu:", n);
    memcpy(out + head, p, n);
    out[head + n] = ',';
    return head + n + 1u;
}

/* One command of up to four fields, answered by as many replies as given. */
static void say_to(int fd, unsigned replies, int count, const char *const *f, const size_t *n)
{
    static unsigned long id;
    static char body[1 << 20], frame[sizeof body + 16];
    char digits[24];
    size_t at = netstring(body, digits, (size_t)sprintf(digits, "%lu", ++id));
    for (int i = 0; i < count; i++) at += netstring(body + at, f[i], n[i]);
    size_t all = netstring(frame, body, at);
    for (size_t sent = 0; sent < all;) {
        ssize_t k = write(fd, frame + sent, all - sent);
        CHECK(k > 0);
        sent += (size_t)k;
    }
    while (replies--) {
        size_t len = 0;
        char c;
        while (read(fd, &c, 1) == 1 && c != ':') len = len * 10u + (size_t)(c - '0');
        CHECK(len && len < sizeof body);
        for (size_t got = 0; got < len + 1u;) {
            ssize_t k = read(fd, body + got, len + 1u - got);
            CHECK(k > 0);
            got += (size_t)k;
        }
        body[len] = 0;
        CHECK(!strstr(body, "REFUSED") && !strstr(body, "FAILED"));
    }
}
#define TELL(fd, replies, ...) do { const char *f_[] = { __VA_ARGS__ }; size_t n_[4]; \
    for (size_t i_ = 0; i_ < sizeof f_ / sizeof *f_; i_++) n_[i_] = strlen(f_[i_]); \
    say_to(fd, replies, (int)(sizeof f_ / sizeof *f_), f_, n_); } while (0)

/* The file of the case, saved, with a journal of that many bytes in which
 * only the last few pages matter; then killed. */
static void large_journal(const char *path, off_t want)
{
    int pair[2];
    char fd[16];
    static char much[900001];
    put_text(path, off_file(""));
    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
    (void)snprintf(fd, sizeof fd, "%d", pair[1]);
    editor = fork();
    CHECK(editor >= 0);
    if (editor == 0) {
        (void)prctl(PR_SET_PDEATHSIG, SIGKILL);
        (void)close(pair[0]);
        execl(binary, binary, "--headless-fd", fd, (char *)NULL);
        _exit(127);
    }
    (void)close(pair[1]);
    TELL(pair[0], 1, "OPEN", path);
    for (;;) {
        off_t left = want - journal_stat().st_size;
        if (left < 40000) break;        /* a start adds a few pages */
        /* A text that has been saved is recorded twice, by its records and by
         * value, so a half never goes past the end. */
        size_t n = left > 2000000 ? sizeof much - 1u : (size_t)(left - 32768) / 2u;
        memset(much, 'm', n);
        much[n] = 0;
        TELL(pair[0], 1, "TYPE", much);
        TELL(pair[0], 1, "UNDO");
    }
    TELL(pair[0], 1, "TYPE", "x");
    TELL(pair[0], 2, "SAVE");
    on_disk();
    stop(&editor);
    (void)close(pair[0]);
}

static void type_letters(int from, int to)
{
    for (int c = from; c < to; c++) key((uint32_t)('a' + c % 26));
}

static const char *letters(int n)
{
    static char text[200];
    CHECK(n < (int)sizeof text);
    text[0] = 'x';
    for (int i = 0; i < n; i++) text[1 + i] = (char)('a' + i % 26);
    text[1 + n] = 0;
    return text;
}

/* The journal reaches the size for a rotation while somebody types. Typing
 * does not wait for it, a pause lets it end, the journal is small, and every
 * letter is in the text and survives a kill. */
static void rotates(void)
{
    enum { MIB = 1 << 20 };
    const char *path = in_root("rotates.txt"), *const args[] = { path, NULL }, *hold = in_root("hold-save");
    ram_disk(160);
    large_journal(path, (off_t)64 * MIB);
    struct stat before = journal_stat();
    CHECK(before.st_size > (off_t)63 * MIB && before.st_size < (off_t)64 * MIB);
    start_at(args, 1);
    put(hold, "", 0);               /* the worker does not end the new image */
    int n = 0;
    while (journal_stat().st_size < (off_t)64 * MIB) {
        CHECK(n < 100);
        type_letters(n, n + 5);
        n += 5;
        WAIT_FOR(shows_caret(0, 1 + n));
        on_disk();                  /* a page */
    }
    WAIT_FOR(access(in_root("ram/sublimite-v2/session.journal.new"), F_OK) == 0);
    type_letters(n, n + 10);
    n += 10;
    WAIT_FOR(shows_caret(0, 1 + n));
    CHECK(journal_stat().st_ino == before.st_ino);
    CHECK(unlink(hold) == 0);
    for (int i = 0; i < 10; i++) {
        type_letters(n, n + 1);
        n++;
        (void)usleep(50000);
    }
    WAIT_FOR(journal_stat().st_size < MIB && journal_stat().st_ino != before.st_ino);
    type_letters(n, n + 10);
    n += 10;
    WAIT_FOR(shows_caret(0, 1 + n));
    (void)printf("rotated while typing: %lld bytes before, %lld after, %d keys\n", (long long)before.st_size,
                 (long long)journal_stat().st_size, n);
    on_disk();
    killed();
    start_at(args, 1 + n);
    CHECK(title_marked());
    chord(CTRL, 0, 's');
    WAIT_FOR(holds_text(path, off_file(letters(n))));
    WAIT_FOR(!title_marked());
    quit(0);
    ram_disk_gone();
}

/* A journal large enough for its copy to be noticed. The row says so before
 * it begins; what is typed during either copy arrives complete and in order,
 * in the text and after a kill. */
static void typed_in_copies(void)
{
    const char *path = in_root("copies.txt"), *const args[] = { path, NULL }, *hold = in_root("hold-read");
    ram_disk(48);
    large_journal(path, (off_t)17 << 20);
    start_at(args, 1);
    type_letters(0, 1);
    on_disk();
    put(hold, "", 0);
    fill_disk();
    type_letters(1, 2);
    WAIT_FOR(tells(TO_MEMORY));
    type_letters(2, 20);
    linger();
    CHECK(tells(TO_MEMORY) && !shows_caret(0, 21));
    CHECK(unlink(hold) == 0);
    WAIT_FOR(shows_caret(0, 21));
    WAIT_FOR(tells(OFF));
    put(hold, "", 0);
    free_disk();
    WAIT_FOR(tells(TO_DISK));
    linger();                       /* the row was presented, and the copy runs */
    type_letters(20, 40);
    linger();
    CHECK(tells(TO_DISK) && !shows_caret(0, 41));
    CHECK(unlink(hold) == 0);
    WAIT_FOR(shows_caret(0, 41));
    WAIT_FOR(!tells(OFF) && !tells(TO_DISK));
    on_disk();
    killed();
    start_at(args, 41);
    CHECK(title_marked());
    chord(CTRL, 0, 's');
    WAIT_FOR(holds_text(path, off_file(letters(40))));
    WAIT_FOR(!title_marked());
    quit(0);
    ram_disk_gone();
}

/* Another program cuts a mapped file short: its text can neither be shown nor
 * saved. The title says so, nothing spins, and the window still closes. */
static void cut_short(void)
{
    enum { SIZE = 4 << 20 };
    static char text[SIZE];
    const char *path = in_root("cut.txt"), *const args[] = { path, NULL };
    for (size_t i = 0; i < SIZE; i++) text[i] = i % 32u == 31u ? '\n' : 'x';
    put(path, text, SIZE);
    (void)setenv("PREVIEW_RUN_SMALL_MEMORY", "1", 1);
    start(args);
    (void)unsetenv("PREVIEW_RUN_SMALL_MEMORY");
    CHECK(truncate(path, 100) == 0);
    chord(CTRL, 0, END);
    WAIT_FOR(strstr(title(), "another program") != NULL);
    key('a');
    chord(CTRL, 0, 's');
    linger();
    uint64_t before = ticks();
    (void)usleep(1000000);
    CHECK(ticks() - before <= 1);       /* (P) as in idle */
    struct stat st;
    CHECK(stat(path, &st) == 0 && st.st_size == 100);
    quit(0);

    /* With unsaved text the title is where the question stands. */
    int status;
    put(path, text, SIZE);
    (void)setenv("PREVIEW_RUN_SMALL_MEMORY", "1", 1);
    launch(args);
    WAIT_FOR(calibrated() && cell.x == 10 * cell.w);    /* 131073 lines are counted */
    (void)unsetenv("PREVIEW_RUN_SMALL_MEMORY");
    key('a');
    WAIT_FOR(shows_caret(0, 1));
    CHECK(truncate(path, 100) == 0);
    chord(CTRL, 0, END);
    WAIT_FOR(strstr(title(), "another program") != NULL);
    answer(ENTER);              /* nothing is asked yet */
    chord(CTRL, 0, 'q');
    WAIT_FOR(strstr(title(), "Ctrl+Enter") != NULL);
    for (int i = 0; i < 3; i++) {
        chord(CTRL, 0, 'q');
        linger();
    }
    CHECK(alive(&status) && strstr(title(), "Ctrl+Enter"));
    key(ESC);
    WAIT_FOR(!strstr(title(), "Ctrl+Enter"));
    answer(ENTER);
    linger();
    CHECK(alive(&status));
    window_away();                    /* a title without a window tells nobody */
    close_button();
    WAIT_FOR(strstr(title(), "Ctrl+Enter") != NULL);
    linger();
    for (int i = 0; i < 2; i++) {
        hold_loop();
        window_back();
        answer(ENTER);
        free_loop();
        linger();
        CHECK(alive(&status) && strstr(title(), "Ctrl+Enter"));
        if (i == 0) window_away();    /* nor when it was told before */
    }
    answer(ENTER);
    CHECK(ended() == 0 && journals() == 0);
}

static void idle(void)
{
    const char *path = in_root("idle.txt"), *const args[] = { path, NULL };
    put(path, "text\n", 5);
    start(args);
    key('a');
    WAIT_FOR(shows_caret(0, 1));
    (void)usleep(2000000);      /* past the barrier behind the key */
    uint64_t before = ticks();
    (void)usleep(10000000);     /* the brief's ten seconds */
    uint64_t spent = ticks() - before;
    (void)printf("idle: %llu ticks of %ld a second in 10 s\n", (unsigned long long)spent, sysconf(_SC_CLK_TCK));
    CHECK(spent <= 1);          /* (P) a tick can fall on any single wake */
    quit_discard();
}

/* On the first row; a wider gutter moved the text. */
static bool caret_column(int col)
{
    picture p = look();
    int cx, cy;
    return caret_find(&p, &cx, &cy) && cy == cell.y && (cx - cell.x) / cell.w >= col;
}

/* The caret's row has its line number, whose last digit stands two blank
 * cells before the text. */
static bool numbered(void)
{
    picture p = look();
    int cx, cy;
    if (!caret_find(&p, &cx, &cy) || cx < 3 * cell.w) return false;
    uint32_t c = at(&p, cx - 3 * cell.w, cy);
    for (int py = 0; py < cell.h; py++)
        for (int px = 0; px < cell.w; px++)
            if (at(&p, cx - 3 * cell.w + px, cy + py) != c) return true;
    return false;
}

/* 100 MB: kept beside the runs, since every run would write it again. */
static void large(void)
{
    enum { LINE = 64, LINES = 1562500 };
    char path[600];
    (void)snprintf(path, sizeof path, "%s/../large.txt", root);
    struct stat st;
    if (stat(path, &st) != 0 || st.st_size != (off_t)LINE * LINES) {
        FILE *f = fopen(path, "wb");
        CHECK(f);
        for (int i = 0; i < LINES; i++)
            CHECK(fprintf(f, "%-*d\n", LINE - 1, i) == LINE);
        CHECK(fclose(f) == 0);
    }
    const char *const args[] = { path, NULL };
    uint64_t t0 = now_ms();
    start(args);
    uint64_t shown = now_ms();
    chord(CTRL, 0, END);        /* before the lines are counted */
    WAIT_FOR(!shows_caret(0, 0));
    uint64_t ended_at = now_ms();
    WAIT_FOR(numbered());
    uint64_t counted = now_ms();
    key('a');
    chord(CTRL, 0, HOME);
    key('b');
    WAIT_FOR(caret_column(1));
    (void)printf("100 MB: text in the window after %llu ms, end of file on screen %llu ms later, "
                 "its line number %llu ms later\n", (unsigned long long)(shown - t0),
                 (unsigned long long)(ended_at - shown), (unsigned long long)(counted - ended_at));
    quit_discard();
}

static void trace_read(const char *name, trace_loaded *t)
{
    os_dir dir;
    os_file dump;
    CHECK(os_dir_open(&dir, root) == OS_OK && os_file_open_at(&dump, &dir, name, OS_OPEN_READ) == OS_OK);
    CHECK(trace_fmt_load_dump(&dump, t) == 0);
    os_file_close(&dump);
    os_dir_close(&dir);
}

/* The frames after the first key's up to the last key's. */
static unsigned frames(const char *name)
{
    trace_loaded t;
    uint64_t first = 0, last = 0;
    trace_read(name, &t);
    for (size_t i = 0; i < t.nrecs; i++) {
        if (t.recs[i].ev != TRACE_T3_RENDER_DONE) continue;
        if (!first) first = t.recs[i].frame_id;
        last = t.recs[i].frame_id;
    }
    trace_fmt_dump_free(&t);
    CHECK(first);
    return (unsigned)(last - first);
}

/* Moves that stand in a queue end where the same moves end one by one, with
 * the same rows in the window, and only their end is painted. */
static void queued_moves(void)
{
    enum { MOVES = 150, LINES = 300 };
    static const uint32_t moves[][2] = { { 0, RIGHT }, { 0, DOWN }, { 0, RIGHT }, { 0, UP }, { 0, DOWN }, { 0, END },
        { 0, LEFT }, { CTRL, RIGHT }, { 0, PAGE_DOWN }, { 0, DOWN }, { SHIFT, RIGHT }, { 0, HOME }, { CTRL, LEFT },
        { SHIFT, DOWN }, { 0, PAGE_UP }, { 0, RIGHT }, { 0, DOWN } };
    static char text[LINES * 80], one[LINES * 80 + 1];
    const char *path = in_root("moves.c"), *const args[] = { "--trace", in_root("moves.trace"), path, NULL };
    size_t n = 0;
    for (int i = 0; i < LINES; i++)
        n += (size_t)snprintf(text + n, sizeof text - n, "%.*s%s %d;\n", i % 5, "\t\t\t\t",
                              i % 7 == 3 ? "" : i % 3 ? "int m = other_name + 1" : "x = \xe6\xbc\xa2\xe6\xbc\xa2", i);
    uint32_t *seen = NULL;
    size_t size = 0;
    for (int queued = 0; queued < 2; queued++) {
        put(path, text, n);
        start(args);
        key(RIGHT);
        WAIT_FOR(shows_caret(0, 1));
        linger();
        if (queued) hold_loop();
        unsigned turn = 7;
        for (int i = 0; i < MOVES; i++) {
            turn = turn * 1103515245u + 12345u;
            const uint32_t *m = moves[(turn >> 16) % (sizeof moves / sizeof *moves)];
            chord(m[0], 0, m[1]);
            if (!queued) (void)usleep(20000);
        }
        if (queued) free_loop();
        if (!queued) {
            linger();
            linger();
            picture p = look();
            size = (size_t)p.w * (size_t)p.h * sizeof *p.px;
            seen = malloc(size);
            CHECK(seen);
            memcpy(seen, p.px, size);
        } else {
            WAIT_FOR(!memcmp(seen, look().px, size));   /* both have the first size */
        }
        key('q');
        chord(CTRL, 0, 's');
        WAIT_FOR(!holds(path, text, n));
        linger();
        FILE *f = fopen(path, "rb");
        CHECK(f);
        if (!queued) {
            one[fread(one, 1, sizeof one - 1u, f)] = 0;
        } else {
            CHECK(holds_text(path, one));
        }
        (void)fclose(f);
        quit(0);
    }
    free(seen);
    unsigned painted = frames("moves.trace");
    (void)printf("%d queued moves: %u frames\n", MOVES, painted);
    CHECK(painted <= MOVES / 10);
}

/* Home from the far end of a long indented line shows its indent again. */
static void hidden_indent(void)
{
    const char *path = in_root("wide.c"), *const args[] = { path, NULL };
    char text[2048];
    int n = snprintf(text, sizeof text, "    int wide = 0");
    while (n < 1900) n += snprintf(text + n, sizeof text - (size_t)n, " + value");
    (void)snprintf(text + n, sizeof text - (size_t)n, ";\n    line();\n");
    put_text(path, text);
    start(args);
    key(HOME);
    WAIT_FOR(shows_caret(0, 4));
    linger();
    picture p = look();
    size_t size = (size_t)p.w * (size_t)p.h * sizeof *p.px;
    uint32_t *seen = malloc(size);
    CHECK(seen);
    memcpy(seen, p.px, size);
    key(END);
    WAIT_FOR((p = look(), !cells_same(&p, 0, 1, 4)));   /* the two indents no longer line up */
    key(HOME);
    WAIT_FOR(!memcmp(seen, look().px, size));
    free(seen);
    quit(0);
}

static void percentile(const trace_loaded *t, enum trace_ev to, const char *name, size_t least)
{
    static uint64_t lat[TRACE_RING_CAP];
    size_t n = 0;
    CHECK(trace_fmt_latencies(t->recs, t->nrecs, TRACE_T0_INGRESS, to, lat, TRACE_RING_CAP, &n) == 0);
    CHECK(n >= least);
    double p50 = (double)trace_fmt_pct(lat, n, 50) / 1e6, p99 = (double)trace_fmt_pct(lat, n, 99) / 1e6;
    (void)printf("G1: key to %s, %zu keys: p50 %.3f ms, p99 %.3f ms\n", name, n, p50, p99);
}

/* Law 2 and G1 in the shipped binary: every key's own span. */
static void typing(void)
{
    enum { KEYS = 200 };
    const char *path = in_root("typing.txt"), *trace = in_root("typing.trace");
    const char *const args[] = { "--trace", trace, path, NULL };
    put(path, "int main(void)\n", 15);
    start(args);
    char want[KEYS + 32];
    for (int i = 0; i < KEYS; i++) {
        key(i % 40 == 39 ? (uint32_t)ENTER : (uint32_t)('a' + i % 26));
        want[i] = i % 40 == 39 ? '\n' : (char)('a' + i % 26);
        (void)usleep(35000);    /* (G) 28 keys a second, above any typist; two frames of 60 Hz apart (P) */
    }
    WAIT_FOR(shows_caret(KEYS / 40, 0));
    chord(CTRL, 0, 's');
    memcpy(want + KEYS, "int main(void)\n", 15);
    WAIT_FOR(holds(path, want, KEYS + 15u));
    linger();
    quit(0);
    unsigned long long keys = 0;
    int active = 0;
    size_t own = 1, other = 1;
    char line[256] = "";
    FILE *f = fopen(in_root("editor.log"), "r");
    CHECK(f && fgets(line, sizeof line, f));
    (void)fclose(f);
    char *at_guard = strstr(line, "guard ");
    CHECK(at_guard && sscanf(at_guard, "guard active=%d keys=%llu ui=%zu other=%zu", &active, &keys, &own, &other) == 4);
    (void)printf("Law 2: guard active=%d, %llu keys, %zu allocations on the UI thread, %zu on others\n",
                 active, keys, own, other);
    CHECK(active == 1 && keys >= KEYS / 2 && own == 0);
    trace_loaded t;
    trace_read("typing.trace", &t);
    percentile(&t, TRACE_T3_RENDER_DONE, "submit", KEYS / 2);
    percentile(&t, TRACE_T4_PRESENT_SUBMITTED, "present", 1);
    trace_fmt_dump_free(&t);
}

/* What a run without a private display must not do: this server stands for
 * the user's own. It is in the environment, first as the only one the run may
 * have, which is taken, and then beside the private ones. No window comes
 * here either time, and nothing goes to the directories of the environment. */
static void private_display(void)
{
    static const char *const vars[] = { "XDG_DATA_HOME", "XDG_CONFIG_HOME", "XDG_RUNTIME_DIR", "XDG_CACHE_HOME", "HOME" };
    const char *theirs = in_root("theirs");
    char self[600], own[32];
    ssize_t n = readlink("/proc/self/exe", self, sizeof self - 1u);
    CHECK(n > 0 && mkdir(theirs, 0700) == 0);
    self[n] = 0;
    (void)snprintf(own, sizeof own, "%s-%s", display, display);
    uint32_t events = XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY;
    CHECK(!xcb_request_check(x, xcb_change_window_attributes_checked(x, top, XCB_CW_EVENT_MASK, &events)));
    for (int spare = 0; spare < 2; spare++) {
        editor = fork();
        CHECK(editor >= 0);
        if (editor == 0) {
            (void)prctl(PR_SET_PDEATHSIG, SIGTERM);
            (void)setenv("DISPLAY", display, 1);
            (void)setenv("WAYLAND_DISPLAY", "wayland-0", 1);
            for (size_t i = 0; i < sizeof vars / sizeof *vars; i++) (void)setenv(vars[i], theirs, 1);
            if (!spare) {
                int null = open("/dev/null", O_WRONLY);
                (void)dup2(null, 1);
                (void)dup2(null, 2);
            }
            execl(self, self, binary, fault, spare ? displays : own, "edit_save_quit", (char *)NULL);
            _exit(127);
        }
        int status = 0;
        WAIT_FOR(!alive(&status));
        CHECK(WIFEXITED(status) && WEXITSTATUS(status) == (spare ? 0 : 1));
    }
    free(xcb_get_input_focus_reply(x, xcb_get_input_focus(x), NULL));
    for (xcb_generic_event_t *e; (e = xcb_poll_for_event(x)); free(e))
        CHECK((e->response_type & 0x7fu) == XCB_MAPPING_NOTIFY);    /* ours, and to every client */
    CHECK(rmdir(theirs) == 0);
}

int main(int argc, char **argv)
{
#define CASE(name) { #name, name, false }
#define ALONE(name) { #name, name, true }     /* it measures: nothing runs beside it */
    static const struct { const char *name; void (*run)(void); bool alone; } cases[] = {
        CASE(private_display), CASE(edit_save_quit), CASE(wrong_bytes), CASE(failed_sync), CASE(crash), CASE(server_hangs),
        CASE(two_texts), CASE(close_one), CASE(newer_file), CASE(new_after_kill), CASE(blocked), CASE(saves_apart), CASE(damaged), CASE(draft), CASE(draft_question), CASE(checking), CASE(no_answer), CASE(hard_link),
        CASE(early_resize), CASE(small_sizes), CASE(unseen), CASE(waiting), CASE(full_disk),
        CASE(replace_asks), CASE(write_protected), CASE(font_sizes), CASE(discard_asks), CASE(double_quit), CASE(double_save),
        CASE(held_quit), CASE(held_save), CASE(questions), CASE(question_replaced), CASE(early_answer), CASE(narrow_question),
        CASE(unmapped_question), CASE(small_question),
        CASE(held_in_window), CASE(held_in_grab), CASE(no_key_list), CASE(new_facts), CASE(answered_twice),
        CASE(text_moves_on), CASE(measure), CASE(new_file), CASE(save_behind), CASE(slow_quit),
        CASE(pointing), CASE(quick_click), CASE(queued_moves), CASE(hidden_indent), CASE(failed_says), CASE(saved_twice), CASE(changed_twice), CASE(failed_twice),
        CASE(saved_then_closed), CASE(failed_not_closed), CASE(cut_short),
        CASE(disk_fills), CASE(killed_in_memory), CASE(quit_in_memory), CASE(unusable_journal), CASE(rotates), CASE(typed_in_copies),
        ALONE(typing), ALONE(large), ALONE(idle) };
    unsigned from, to;
    if (argc < 4 || sscanf(argv[3], ":%u-:%u", &from, &to) != 2) {
        (void)fprintf(stderr, "usage: preview_run BINARY FAULT.so :FROM-:TO [CASE | PART/PARTS | alone]\n");
        return 2;
    }
    char cwd[256], base[300], a[600], b[600];
    CHECK(getcwd(cwd, sizeof cwd));
    (void)snprintf(a, sizeof a, argv[1][0] == '/' ? "%.0s%s" : "%s/%s", cwd, argv[1]);
    (void)snprintf(b, sizeof b, argv[2][0] == '/' ? "%.0s%s" : "%s/%s", cwd, argv[2]);
    binary = a;
    fault = b;
    displays = argv[3];
    (void)snprintf(base, sizeof base, "%s/build/preview-run", cwd);
    (void)mkdir(base, 0700);
    (void)snprintf(root, sizeof root, "%s/%d", base, (int)getpid());
    CHECK(mkdir(root, 0700) == 0);
    /* Nothing started here, the server neither, sees the caller's display or
     * directories. */
    static const char *const dirs[][2] = { { "HOME", "home" }, { "XDG_DATA_HOME", "data" },
        { "XDG_CONFIG_HOME", "config" }, { "XDG_RUNTIME_DIR", "run" }, { "XDG_CACHE_HOME", "cache" } };
    CHECK(unsetenv("DISPLAY") == 0 && unsetenv("WAYLAND_DISPLAY") == 0 && unsetenv("WAYLAND_SOCKET") == 0);
    for (size_t i = 0; i < sizeof dirs / sizeof *dirs; i++)
        CHECK(mkdir(in_root(dirs[i][1]), 0700) == 0 && setenv(dirs[i][0], in_root(dirs[i][1]), 1) == 0);

    while (from <= to && !server_start(from)) from++;
    CHECK(from <= to);
    server_open();
    keys_extend(typed + 1, 4);
    unsigned ran = 0, part = 0, parts = 0, seen = 0;
    if (argc > 4 && sscanf(argv[4], "%u/%u", &part, &parts) != 2) parts = 0;
    for (size_t i = 0; i < sizeof cases / sizeof *cases; i++) {
        bool named = argc <= 4 || !strcmp(argv[4], cases[i].name) || (cases[i].alone && !strcmp(argv[4], "alone"));
        if (parts ? cases[i].alone || seen++ % parts != part : !named) continue;
        running = cases[i].name;
        uint64_t t0 = now_ms();
        cases[i].run();
        (void)printf("preview_run: %s ok, %llu ms\n", running, (unsigned long long)(now_ms() - t0));
        (void)fflush(stdout);
        ran++;
    }
    running = "end";
    CHECK(ran > 0);
    xcb_disconnect(x);
    stop(&xvfb);
    return 0;
}
