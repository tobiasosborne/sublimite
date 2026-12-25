/* One retained pixmap per measured client. The fixture uses a 640x480
 * Xvfb screen. The windows, SHM uploads and backing pixmaps use the full
 * requested dimensions. Only the visible part can reach scanout. */
#include "../tests/raster_fixture.h"

/* The panel sizes are specified by the bead. At least 100 samples give a
 * whole-percent empirical p99. Cell size represents an 8x16 ASCII cell.
 * No disk writes except the small stdout table if the caller redirects it. */
enum { N = 100, CELL_W = 8, CELL_H = 16, COLS_MAX = 3840 / CELL_W };
typedef struct bench_scene {
    render *r;
    render_offer offer;
    render_strip run;
    render_cell cells[COLS_MAX];
} bench_scene;

static render_stamp current(void *ctx) { return ((bench_scene *)ctx)->offer.stamp; }

static render_rc run(void *ctx, size_t i, render_strip *out)
{
    ASSERT(i == 0);
    *out = ((bench_scene *)ctx)->run;
    return RENDER_OK;
}

static render_rc row(void *ctx, uint32_t y, render_cell_span *out)
{
    (void)y;
    bench_scene *s = ctx;
    *out = (render_cell_span){s->cells, s->offer.cols};
    return RENDER_OK;
}

static render_rc region(void *ctx, render_region_view *out)
{
    *out = (render_region_view){.mode = ((bench_scene *)ctx)->offer.region};
    return RENDER_OK;
}

static render_image_state identity(void *ctx, uint32_t slot, render_image_id *out)
{
    (void)ctx;
    *out = (render_image_id){slot, 1};
    return RENDER_IMAGE_INK;
}

static render_rc tile(void *ctx, render_image_id id, render_tile_view *out)
{
    (void)ctx;
    (void)id;
    (void)out;
    return RENDER_INVALID;
}

static int order(const void *p, const void *q)
{
    uint64_t a = *(const uint64_t *)p, b = *(const uint64_t *)q;
    return (a > b) - (a < b);
}

static void stamp_host(void)
{
    char status[64] = "unknown", load[64] = "unknown";
    unsigned ac = 0;
    FILE *f = fopen("/sys/class/power_supply/BAT0/status", "r");
    if (f) { if (fscanf(f, "%63[^\n]", status) != 1) status[0] = 0; fclose(f); }
    f = fopen("/sys/class/power_supply/AC/online", "r");
    if (f) { if (fscanf(f, "%u", &ac) != 1) ac = 0; fclose(f); }
    f = fopen("/proc/loadavg", "r");
    if (f) { if (fscanf(f, "%63s", load) != 1) load[0] = 0; fclose(f); }
    printf("raster bench [AC online=%u; BAT0 %s] load1=%s\n", ac, status, load);
}

static void bench_open(raster_fixture *x, uint32_t w, uint32_t h,
                       render_binding *b, const render_sheet *sheet)
{
    plat_config config = {PLAT_X11, "v2 raster bench", w, h};
    ASSERT(plat_open(&x->window, &config).code == PLAT_OK);
    ASSERT(plat_window(x->window, &(plat_window_cmd){.op = PLAT_MAP}).code == PLAT_OK);
    plat_surface s = raster_surface(x->window, true);
    ASSERT(plat_native_bind(x->window, PLAT_NATIVE_XSHM, s.id, &x->lease).code == PLAT_OK);
    x->probe = xcb_connect(xvfb_display, NULL);
    ASSERT(x->probe && !xcb_connection_has_error(x->probe));
    *b = (render_binding){.surface = s.id.incarnation, .geometry = s.id.serial, .font = {1, 1},
        .client_width = w, .client_height = h, .cols = w / CELL_W, .rows = h / CELL_H,
        .cell_width = CELL_W, .cell_height = CELL_H, .target_stride = w * sizeof(uint32_t),
        .sheet = {0, RF_SHEET}};
    size_t cells = (size_t)b->cols * b->rows;
    size_t atlas = RF_SHEET * 2u * CELL_W * CELL_H;
    render_fixture *f = &x->f;
    f->setup = (render_setup){.driver = render_driver_xshm(), .native = x->lease, .wake = &f->wake,
        .limits = {.client_width = w, .client_height = h, .cols = b->cols, .rows = b->rows,
            .cell_width = CELL_W, .cell_height = CELL_H, .cells = cells, .sheet_slots = RF_SHEET,
            .target_bytes = b->target_stride * h, .atlas_bytes = atlas}};
    /* Packet and retained cells, sheet and backend atlas, then small native
     * bookkeeping, run/row descriptors, tile metadata and one scratch row. */
    size_t reserve = 2 * cells * sizeof(render_cell) + 2 * atlas + 16 * os_page_size();
    ASSERT(base_arena_init(&f->arena, reserve) == 0);
    ASSERT(os_wake_init(&f->wake) == OS_OK);
    ASSERT(raster_fixture_open(x) == RENDER_OK);
    ASSERT(render_bind(f->r, b, sheet, NULL) == RENDER_OK);
}

static uint64_t elapsed(uint64_t a, uint64_t b) { return b > a ? b - a : 0; }

static void bench_size(uint32_t w, uint32_t h)
{
    uint8_t page[2 * CELL_W * CELL_H];
    for (size_t i = 0; i < sizeof page; ++i) page[i] = (uint8_t)(i * 13u);
    render_tile_view tiles[RF_SHEET];
    for (uint32_t i = 0; i < RF_SHEET; ++i) {
        uint32_t span = i == RF_SHEET - 1 ? 2 : 1;
        tiles[i] = (render_tile_view){.image = {i, 1}, .page = page, .length = sizeof page,
            .stride = 2 * CELL_W, .page_width = 2 * CELL_W, .page_height = CELL_H, .span = span,
            .rect = {0, 0, span * CELL_W, CELL_H}};
    }
    render_sheet sheet = {tiles, RF_SHEET, RENDER_ASCII_COUNT, {{RF_SHEET - 2, 1}, {RF_SHEET - 1, 1}}};
    raster_fixture x = {0};
    render_binding b;
    bench_open(&x, w, h, &b, &sheet);
    bench_scene s = {.r = x.f.r};
    for (uint32_t col = 0; col < b.cols; ++col)
        s.cells[col] = (render_cell){1, col % RENDER_ASCII_COUNT, 0xdad7cc, 0x242120, 0, 0};
    render_source source = {&s, current, run, row, region, identity, tile};
    render_frame_id id = {0};
    uint64_t data[2][3][N];
    for (unsigned i = 0; i < 2 * N + 1; ++i) {
        bool full = i == 0 || i > N;
        s.run = (render_strip){full ? 0 : b.rows / 2, full ? b.rows : 1};
        s.offer = (render_offer){
            .stamp = {.surface = b.surface, .geometry = b.geometry, .font = b.font, .buffer = 1,
                .layout_owner = 1, .layout_serial = 1, .paint = 1, .composition = i + 1u, .base = id},
            .mode = full ? RENDER_FULL : RENDER_PATCH, .cols = b.cols, .rows = b.rows,
            .background = 0x27232a, .run_count = 1, .region = full ? RENDER_REMOVE : RENDER_KEEP,
            .scroll = {.overscan_row = RENDER_NO_ROW}};
        s.cells[i % b.cols].fg ^= RENDER_RGB_MASK;
        uint64_t start = os_now_ns();
        ASSERT(render_submit(s.r, &s.offer, &source, &id, NULL) == RENDER_OK);
        uint64_t accepted = os_now_ns();
        render_counters done = raster_finish(&x.f, RENDER_NOTICE_PRESENTED);
        if (!i) continue; /* Initial frame stages the sheet and allocates the pixmap. */
        size_t j = (i - 1u) % N;
        data[full][0][j] = elapsed(start, accepted);
        data[full][1][j] = elapsed(accepted, done.t4);
        data[full][2][j] = elapsed(accepted, done.t5);
    }
    for (int kind = 0; kind < 2; ++kind) {
        printf("%ux%u %-8s", w, h, kind ? "full" : "one row");
        for (size_t j = 0; j < 3; ++j) {
            qsort(data[kind][j], N, sizeof(uint64_t), order);
            printf(" %8.3f/%-8.3f", (double)data[kind][j][N / 2 - 1] / 1000.,
                   (double)data[kind][j][99u * N / 100u - 1u] / 1000.);
        }
        putchar('\n');
    }
    raster_fixture_release(&x);
}

int main(void)
{
    stamp_host();
    raster_fixture_server();
    puts("client    damage          submit UI us        accepted->T4 us     accepted->T5 us (p50/p99)");
    bench_size(1920, 1200);
    bench_size(3840, 2160);
    stamp_host();
    return 0;
}
