/* src/recover under SIGKILL: each script of the small editor in
 * recover_fixture.h is killed before and after every call that changes a file,
 * and inside every write; the image a power loss leaves is built as well. Start
 * then runs on it and is itself killed at each of its calls. The same with a
 * call that fails once and with one that fails always. */
#include "recover_fixture.h"

#include <stdatomic.h>

typedef struct kill_case {
    const char *name, *script;
    int edits, syncs, foreigns;
    bool untitled;
    bool faults; /* run it under every fault too */
} kill_case;

/* (P) The families of protocol_model.py's scenarios(), but in place. */
static const kill_case cases[] = {
    {"birth and append", "Tggg", 2, 1, 0, false, true},
    {"one save", "Tspgd", 1, 1, 0, false, true},
    {"clean save as", "qgT", 2, 0, 0, false, true},
    {"clean save", "pgT", 2, 0, 0, false, true},
    {"save as", "Xsqg", 1, 0, 0, false, true},
    {"rebuild", "Tsrgtgcd", 1, 0, 0, false, true},
    {"rebuild then save", "Xsrpgt", 1, 0, 0, false, true},
    {"two saves", "TpXpg", 1, 0, 0, false, true},
    {"foreign", "Tsgpgt", 1, 0, 1, false, false},
    {"untitled", "Tsqgq", 1, 0, 0, true, true},
    {"discard", "Td", 0, 0, 0, false, true},
};
enum { CASE_COUNT = (int)(sizeof cases / sizeof *cases) };

typedef struct unit { const kill_case *c; text_class cls; site fault; bool always; } unit;

typedef struct totals {
    _Atomic int next;
    _Atomic uint64_t lives, kills, holds, images, starts, start_kills, bad, bytes;
} totals;
static totals *sum;

static char base_dir[P_MAX];
static const unit *now_unit;

/* ---- the disk a kill or a power loss leaves ------------------------------------------- */

/* What stands in root is durable. */
static void root_settle(void)
{
    dir_commit(IN_RECOVER);
    dir_commit(IN_USER);
    for (int i = 0; i < bd->node_count; i++) node_sync(i);
}

typedef struct image_file { char name[80]; size_t n; uint8_t b[FILE_MAX]; bool link; char from[P_MAX]; } image_file;
typedef struct image { int n[IN_DIRS]; image_file f[IN_DIRS][NAMES_MAX]; } image;

/* bits: 1 names of recover/ as synced, 2 names of user/ as synced, 4 bytes as
 * synced. 0 is what a kill leaves. */
enum { LOST_RECOVER_NAMES = 1, LOST_USER_NAMES = 2, LOST_BYTES = 4, IMAGES = 8 };

static int by_name(const void *a, const void *b)
{
    return strcmp(((const image_file *)a)->name, ((const image_file *)b)->name);
}

/* What stands in root now, read once for all the images of one moment. */
typedef struct moment {
    entry names[IN_DIRS][NAMES_MAX];
    struct { size_t n; uint8_t b[FILE_MAX]; } full[NODES_MAX];
} moment;

static void moment_take(moment *m)
{
    for (int d = 0; d < IN_DIRS; d++) dir_scan(d, m->names[d]);
    for (int i = 0; i < bd->node_count; i++) node_read(i, m->full[i].b, &m->full[i].n);
}

static void image_take(image *im, const moment *m, int lost)
{
    for (int d = 0; d < IN_DIRS; d++) {
        bool back = (lost & (d == IN_RECOVER ? LOST_RECOVER_NAMES : LOST_USER_NAMES)) != 0;
        const entry *names = back ? bd->durable[d] : m->names[d];
        im->n[d] = 0;
        for (int i = 0; i < NAMES_MAX; i++) {
            if (!names[i].used) continue;
            const node *o = &bd->nodes[names[i].node];
            image_file *f = &im->f[d][im->n[d]++];
            bool old = (lost & LOST_BYTES) != 0;
            char slot[16];
            memset(f->name, 0, sizeof f->name);
            memcpy(f->name, names[i].name, strlen(names[i].name));
            f->n = old ? o->n : m->full[names[i].node].n;
            memcpy(f->b, old ? o->b : m->full[names[i].node].b, f->n);
            /* A user file whole on the disk keeps its inode: a name is made. */
            f->link = d == IN_USER && (!old || o->synced);
            (void)snprintf(slot, sizeof slot, "%d", names[i].node);
            (void)in_root(f->from, "all", slot);
        }
        qsort(im->f[d], (size_t)im->n[d], sizeof im->f[d][0], by_name);
    }
}

/* Puts the image into root, which is not the root it was taken from, durable,
 * and gives bd a fresh account of it. */
static void image_put(const image *im)
{
    char p[P_MAX];
    root_reset();
    memset(bd, 0, sizeof *bd);
    for (int d = 0; d < IN_DIRS; d++)
        for (int i = 0; i < im->n[d]; i++) {
            const image_file *f = &im->f[d][i];
            (void)in_root(p, dir_name[d], f->name);
            if (f->link) MUST(link(f->from, p) == 0);
            else spill(p, f->b, f->n);
            entry *e = &bd->durable[d][i];
            e->used = true;
            memcpy(e->name, f->name, sizeof e->name);
            e->node = node_add(p);
            node *o = &bd->nodes[e->node];
            o->synced = true;
            o->n = f->n;
            memcpy(o->b, f->b, f->n);
        }
}

static uint64_t mix(uint64_t h, const void *b, size_t n)
{
    const uint8_t *p = b;
    for (size_t i = 0; i < n; i++) h = (h ^ p[i]) * UINT64_C(0x100000001b3);
    return (h ^ n) * UINT64_C(0x9e3779b97f4a7c15);
}
static uint64_t image_hash(const image *im)
{
    uint64_t h = 1469598103934665603u;
    for (int d = 0; d < IN_DIRS; d++) {
        h = mix(h, &im->n[d], sizeof im->n[d]);
        for (int i = 0; i < im->n[d]; i++) {
            h = mix(h, im->f[d][i].name, strlen(im->f[d][i].name));
            h = mix(h, im->f[d][i].b, im->f[d][i].n);
        }
    }
    return h;
}

/* ---- a table of hashes, each with a value ------------------------------------------ */

typedef struct table { uint64_t *key; int *value; size_t cap, n; } table;
/* The slot of h, made with value -1 when there is none. Valid until the next. */
static int *look_up(table *t, uint64_t h)
{
    if (h == 0) h = 1;
    if (t->n * 2 >= t->cap) {
        table old = *t;
        t->cap = old.cap != 0 ? old.cap * 2 : 4096;
        t->key = calloc(t->cap, sizeof *t->key);
        t->value = calloc(t->cap, sizeof *t->value);
        MUST(t->key != NULL && t->value != NULL);
        for (size_t i = 0; i < old.cap; i++) if (old.key[i] != 0) {
            size_t at = old.key[i] % t->cap;
            while (t->key[at] != 0) at = (at + 1) % t->cap;
            t->key[at] = old.key[i];
            t->value[at] = old.value[i];
        }
        free(old.key);
        free(old.value);
    }
    size_t at = h % t->cap;
    while (t->key[at] != 0 && t->key[at] != h) at = (at + 1) % t->cap;
    if (t->key[at] == 0) { t->key[at] = h; t->value[at] = -1; t->n++; }
    return &t->value[at];
}
static void table_clear(table *t)
{
    free(t->key);
    free(t->value);
    memset(t, 0, sizeof *t);
}

/* ---- judging --------------------------------------------------------------------------- */

static void print_bytes(const char *what, const bytes *b)
{
    (void)fprintf(stderr, "  %s \"%.*s\"\n", what, (int)b->n, (const char *)b->b);
}

static void report(const claim *q, const char *wrong, const char *how, const image *im,
                   const outcome *o, const char *start_how)
{
    if (atomic_fetch_add(&sum->bad, 1) >= 12) return;
    (void)fprintf(stderr, "\nFAIL %s, %s, fault %s%s: %s\n  %s\n  Start:%s\n"
                  "  power %d off %d foreign %d; typed %d, owed from %d (power %d)\n",
                  now_unit->c->name, class_name[now_unit->cls], site_name[now_unit->fault],
                  now_unit->always ? " always" : "", wrong, how, start_how, q->power || o->power,
                  q->off, q->foreign, q->last, q->lok, q->lop);
    for (int i = 0; i <= q->last; i++) print_bytes("typed", &q->hist[i]);
    for (int i = 0; i < o->opens; i++) {
        (void)fprintf(stderr, "  opened as '%s':\n", o->open[i].path);
        print_bytes("    ", &o->open[i].text);
    }
    (void)fprintf(stderr, "  lost %d; the disk was:", o->lost);
    for (int d = 0; d < IN_DIRS; d++)
        for (int i = 0; i < im->n[d]; i++)
            (void)fprintf(stderr, " %s/%s(%zu)", dir_name[d], im->f[d][i].name, im->f[d][i].n);
    (void)fputc('\n', stderr);
}

/* The page's accepted limit: when SAVED cannot be written the save goes on
 * without it. Until the recovery file from before it is gone, a text that rests on
 * BASE may be reported lost, or come back under the old name; a small one comes
 * back whole, as .recovered beside the file that holds it. */
static bool accepted(const claim *q, const outcome *o, const char *wrong)
{
    bool window = q->bare == 1 || (q->bare == 2 && (q->power || o->power));
    if (!window || strncmp(wrong, "LOSS", 4) == 0) return false;
    return now_unit->cls != CLASS_SMALL || strcmp(wrong, "a notice for nothing") == 0;
}

static void start_child(void *ctx)
{
    (void)ctx;
    start(now_unit->cls, 0xb);
}

/* Every end that Start can come to on an image: run whole, and killed at each of
 * its steps and run again on each image that leaves. Kept per image, since one
 * image is reached with many claims. */
typedef struct end { outcome o; char how[TRACE_MAX]; int next; } end;
static end *ends;
static int end_n, end_cap;
static table starts, judged;

static int end_add(int list, const outcome *o, const char *how)
{
    for (int i = list; i >= 0; i = ends[i].next)
        if (memcmp(&ends[i].o, o, sizeof *o) == 0) return list;
    if (end_n == end_cap) {
        end_cap = end_cap != 0 ? end_cap * 2 : 256;
        ends = realloc(ends, (size_t)end_cap * sizeof *ends);
        MUST(ends != NULL);
    }
    ends[end_n].o = *o;
    memcpy(ends[end_n].how, how, strnlen(how, TRACE_MAX - 1) + 1);
    ends[end_n].how[TRACE_MAX - 1] = '\0';
    ends[end_n].next = list;
    return end_n++;
}

static int start_ends(const image *im, int depth)
{
    static image next[2];
    static moment now;
    static board copy;
    uint64_t h = image_hash(im);
    h = mix(h, &depth, sizeof depth);
    int known = *look_up(&starts, h);
    if (known >= 0) return known;
    atomic_fetch_add(&sum->images, 1);
    set_root(base_dir, depth > 0 ? "s0" : "s1");
    image_put(im);
    MUST(!child(start_child, NULL, NULL));
    atomic_fetch_add(&sum->starts, 1);
    outcome o = outcome_take();
    int list = end_add(-1, &o, bd->trace), steps = depth > 0 ? bd->steps : 0;
    for (int k = 1; k <= steps; k++)
        for (int half = 0; half < 2; half++) {
            set_root(base_dir, "s0");
            image_put(im);
            bd->kill_at = k;
            bd->half = half == 1;
            MUST(child(start_child, NULL, NULL));
            if (half == 1 && !(k > 1 && bd->write_step[k - 1])) break;
            atomic_fetch_add(&sum->start_kills, 1);
            moment_take(&now);
            copy = *bd;
            for (int lost = 0; lost < IMAGES; lost++) {
                char how[TRACE_MAX];
                *bd = copy;
                set_root(base_dir, "s0");
                image_take(&next[0], &now, lost);
                for (int e = start_ends(&next[0], depth - 1); e >= 0; e = ends[e].next) {
                    o = ends[e].o;
                    o.power = o.power || lost != 0;
                    (void)snprintf(how, sizeof how, "%.900s | again:%.900s", copy.trace, ends[e].how);
                    list = end_add(list, &o, how);
                }
            }
        }
    *look_up(&starts, h) = list;
    return list;
}

static void judge_image(const image *im, const claim *q, const char *how, int depth)
{
    uint64_t h = mix(image_hash(im), q, sizeof *q);
    int *done = look_up(&judged, mix(h, &depth, sizeof depth));
    if (*done >= 0) return;
    *done = 0;
    for (int e = start_ends(im, depth); e >= 0; e = ends[e].next) {
        const char *wrong = judge(q, &ends[e].o);
        if (wrong != NULL && !accepted(q, &ends[e].o, wrong)) report(q, wrong, how, im, &ends[e].o, ends[e].how);
    }
}

/* ---- one unit ------------------------------------------------------------------------------ */

static void editor_child(void *ctx)
{
    static editor a;
    (void)ctx;
    const kill_case *c = now_unit->c;
    a.cls = now_unit->cls;
    tracked = false;
    editor_open(&a, now_unit->cls, c->untitled);
    a.edits = now_unit->fault == SITE_NONE || c->edits < 1 ? c->edits : 1;
    a.syncs = c->syncs;
    a.foreigns = c->foreigns;
    tracked = true;
    run_script(&a, c->script);
    bd->done = true;
    step("end", "at the");
}

typedef struct plan { int n, c[CHOICES_MAX]; } plan;

static bool run_life(const plan *p, int kill_at, bool half, void (*held)(void))
{
    char from[P_MAX], to[P_MAX];
    set_root(base_dir, "run");
    root_reset();
    memset(bd, 0, sizeof *bd);
    MUST(snprintf(from, sizeof from, "%s/first", base_dir) < P_MAX);
    if (!now_unit->c->untitled) MUST(link(from, in_root(to, "user", "p")) == 0);
    root_settle();
    bd->fault = now_unit->fault;
    bd->always = now_unit->always;
    bd->kill_at = kill_at;
    bd->half = half;
    bd->planned = p->n;
    memcpy(bd->plan, p->c, sizeof bd->plan);
    bd->hold = held != NULL;
    return child(editor_child, NULL, held);
}

static void foreign_after(const image *im, claim q, const char *how, const char *name)
{
    /* Somebody replaces, or deletes, the file while no editor runs. */
    image *im2 = malloc(sizeof *im2);
    MUST(im2 != NULL);
    q.foreign = true;
    for (int gone = 0; gone < 2; gone++) {
        *im2 = *im;
        int at = -1, n = im2->n[IN_USER];
        for (int i = 0; i < n; i++) if (strcmp(im2->f[IN_USER][i].name, name) == 0) at = i;
        if (at < 0) continue;
        if (gone == 1) {
            im2->f[IN_USER][at] = im2->f[IN_USER][n - 1];
            im2->n[IN_USER]--;
        } else {
            image_file *f = &im2->f[IN_USER][at];
            f->link = false;
            f->n = FOREIGN.n;
            memcpy(f->b, FOREIGN.b, FOREIGN.n);
        }
        judge_image(im2, &q, how, 0);
    }
    free(im2);
}

/* The editor's disk as it stands: every image it can become, judged. */
static board *run_board, *start_board;
static void judge_moment(void)
{
    static image im;
    static moment now;
    static board copy;
    copy = *bd;
    moment_take(&now);
    claim q = claim_of(&copy);
    for (int lost = 0; lost < IMAGES; lost++) {
        bd = start_board;
        *bd = copy;
        set_root(base_dir, "run");
        image_take(&im, &now, lost);
        q.power = lost != 0;
        judge_image(&im, &q, copy.trace, now_unit->fault == SITE_NONE ? 1 : 0);
        if (now_unit->fault == SITE_NONE && (lost == 0 || lost == IMAGES - 1))
            foreign_after(&im, q, copy.trace, q.paths > 1 ? q.path[1] : q.path[0]);
    }
    bd = run_board;
    set_root(base_dir, "run");
}
static void held_moment(void)
{
    atomic_fetch_add(&sum->holds, 1);
    judge_moment();
}

/* Every life of the unit. Without faults each is run again for every step and
 * killed there. With faults, whose lives are many, one run is stopped at every
 * step, where the disk is what SIGKILL would leave; only a write cut in half is
 * killed. */
static void explore(void)
{
    bool kill_all = now_unit->fault == SITE_NONE;
    size_t cap = 64, n = 1;
    plan *todo = calloc(cap, sizeof *todo);
    MUST(todo != NULL);
    while (n > 0) {
        plan p = todo[--n];
        bool killed = run_life(&p, 0, false, kill_all ? NULL : held_moment);
        MUST(!killed && bd->done);
        if (bd->appends_to_unlinked) FAIL("CURRENT over an unlinked file:%s", bd->trace);
        atomic_fetch_add(&sum->lives, 1);
        for (int i = p.n; i < bd->choices; i++)
            for (int c = 1; c < bd->arity[i]; c++) {
                plan q = {.n = i + 1};
                for (int j = 0; j < i; j++) q.c[j] = bd->taken[j];
                q.c[i] = c;
                if (n == cap) {
                    cap *= 2;
                    todo = realloc(todo, cap * sizeof *todo);
                    MUST(todo != NULL);
                }
                todo[n++] = q;
            }
        int steps = bd->steps, from = bd->step_of_plan;
        bool write_step[512];
        memcpy(write_step, bd->write_step, sizeof write_step);
        for (int k = from + 1; k <= steps; k++)
            for (int half = 0; half < 2; half++) {
                if (half == 0 ? !kill_all : k == 1 || !write_step[k - 1]) continue;
                killed = run_life(&p, k, half == 1, NULL);
                MUST(killed);
                atomic_fetch_add(&sum->kills, 1);
                judge_moment();
            }
    }
    free(todo);
}

int main(int argc, char **argv)
{
    /* (G) Six parts of the work side by side leave half of this 12-core machine
     * to others. */
    enum { WORKERS = 6, UNITS = CASE_COUNT * CLASSES * SITES * 2 };
    static unit units[UNITS];
    int count = 0;
    for (int f = 0; f < SITES; f++)
        for (int always = 0; always < 2; always++)
            for (int i = 0; i < CASE_COUNT; i++)
                for (int cls = 0; cls < CLASSES; cls++) {
                    if (f == SITE_NONE && always == 1) continue;
                    if (f != SITE_NONE && !cases[i].faults) continue;
                    if (cases[i].untitled && cls != CLASS_SMALL) continue;
                    if (argc > 1 && strcmp(argv[1], cases[i].name) != 0) continue;
                    if (argc > 2 && argv[2][0] != 0 && strcmp(argv[2], class_name[cls]) != 0) continue;
                    if (argc > 3 && strcmp(argv[3], site_name[f]) != 0) continue;
                    units[count++] = (unit){&cases[i], (text_class)cls, (site)f, always == 1};
                }
    MUST(count > 0);
    MUST(mkdir("build", 0700) == 0 || errno == EEXIST);
    MUST(mkdir("build/recover-kill", 0700) == 0 || errno == EEXIST);
    sum = mmap(NULL, sizeof *sum, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    MUST(sum != MAP_FAILED);
    pid_t pid[WORKERS];
    for (int w = 0; w < WORKERS; w++) {
        pid[w] = fork();
        MUST(pid[w] >= 0);
        if (pid[w] != 0) continue;
        char cwd[256], p[P_MAX];
        MUST(getcwd(cwd, sizeof cwd) != NULL);
        MUST(snprintf(base_dir, sizeof base_dir, "%s/build/recover-kill/%d.%d", cwd, (int)getppid(), w) < P_MAX);
        MUST(mkdir(base_dir, 0700) == 0);
        MUST(snprintf(p, sizeof p, "%s/first", base_dir) < P_MAX);
        spill(p, FIRST.b, FIRST.n);
        bd = run_board = board_make();
        start_board = board_make();
        for (int i; (i = atomic_fetch_add(&sum->next, 1)) < count;) {
            now_unit = &units[i];
            table_clear(&starts);
            table_clear(&judged);
            end_n = 0;
            explore();
        }
        _exit(0);
    }
    bool ok = true;
    for (int w = 0; w < WORKERS; w++) {
        int status;
        MUST(waitpid(pid[w], &status, 0) == pid[w]);
        ok = ok && WIFEXITED(status) && WEXITSTATUS(status) == 0;
        char p[P_MAX];
        static const char *const roots[] = {"run", "s0", "s1"};
        static const char *const sub[] = {"/recover", "/user", "/all", ""};
        for (size_t i = 0; i < 3; i++)
            for (size_t j = 0; j < 4; j++) {
                (void)snprintf(p, sizeof p, "build/recover-kill/%d.%d/%s%s", (int)getpid(), w, roots[i], sub[j]);
                if (j < 3) clear_dir(p);
                (void)rmdir(p);
            }
        (void)snprintf(p, sizeof p, "build/recover-kill/%d.%d/first", (int)getpid(), w);
        (void)unlink(p);
        (void)snprintf(p, sizeof p, "build/recover-kill/%d.%d/user", (int)getpid(), w);
        (void)unlink(p);
        (void)snprintf(p, sizeof p, "build/recover-kill/%d.%d", (int)getpid(), w);
        (void)rmdir(p);
    }
    (void)printf("recover_kill_test: %d units, %llu lives, %llu kills, %llu stops, %llu disk images, %llu Starts, "
                 "%llu kills of Start, %llu wrong\n", count,
                 (unsigned long long)sum->lives, (unsigned long long)sum->kills, (unsigned long long)sum->holds,
                 (unsigned long long)sum->images, (unsigned long long)sum->starts,
                 (unsigned long long)sum->start_kills, (unsigned long long)sum->bad);
    return ok && sum->bad == 0 ? 0 : 1;
}
