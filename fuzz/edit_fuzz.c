/* Edit against a flat model: the whole text and caret of every history
 * boundary, copied, and the double's records replayed over the original. The
 * model never sees a plan, a span or a phase. One input byte is one step:
 * its high nibble is the operation, its low nibble the argument. */
#include "../tests/support/edit_fixture.h"

#include <string.h>

/* (G) 32 steps: enough for repeated branches and replays. The original is
 * long enough for deletions that undo by reference, 16 B a span and up. */
enum { STEPS = 32, SEED = 64, TEXT = SEED + 2 * STEPS };

typedef struct flat_state {
    uint8_t text[TEXT];
    size_t len;
    edit_selection select;
    uint64_t identity;
} flat_state;

typedef struct flat_group { flat_state before, after; } flat_group;

typedef struct command {
    enum { NOTHING, REPLACE, PLAN, REPLAY, SELECT } call;
    edit_kind kind;
    undo_replay_direction direction;
    uint64_t deadline;
    edit_splice plan[2];
    size_t count;
    uint64_t caret;
} command;

/* What befalls the next command, after a number of its calls. */
typedef enum event { NO_EVENT, EMBARGO, REFUSE_MEMBER, REFUSE_BEGIN, TEAR_COMMIT } event;

static void flat_splice(flat_state *s, edit_splice splice)
{
    size_t off = (size_t)splice.off, remove = (size_t)splice.remove;
    memmove(s->text + off + splice.length, s->text + off + remove, s->len - off - remove);
    for (size_t i = 0; i < splice.length; i++) s->text[off + i] = splice.bytes[i];
    s->len = s->len - remove + splice.length;
}

static edit_result start(edit_buffer *b, const command *c, uint64_t time)
{
    switch (c->call) {
    case NOTHING: return EDIT_OK;
    case REPLACE: return edit_replace(b, c->kind, c->plan[0], time);
    case PLAN: return edit_apply_plan(b, c->plan, c->count, (edit_selection){c->caret, c->caret});
    case REPLAY: return edit_replay(b, c->direction, c->deadline);
    case SELECT: return edit_select(b, (edit_selection_state){.active = {c->caret, c->caret}});
    }
    abort();
}

static edit_result run(edit_fixture *f, const command *c, uint64_t time, event what, size_t calls)
{
    if (what == REFUSE_BEGIN) ej_refuse_begin(f->j, EJ_BYTES, JOURNAL_NOMEM);
    if (what == TEAR_COMMIT) ej_short(f->j, JOURNAL_REC_COMMAND_COMMIT);
    size_t frames = ej_info(f->j).frames;
    edit_result r = start(f->edit, c, time);
    for (;;) {
        size_t now = ej_info(f->j).frames;
        ECHECK(now - frames <= 1); /* one record a call */
        frames = now;
        if (r == EDIT_SUSPENDED) {
            ECHECK(what == TEAR_COMMIT && journal_reconcile(f->j) == JOURNAL_OK);
            frames++;
        } else if (r != EDIT_MORE) return r;
        if (calls-- == 0) {
            if (what == EMBARGO) (void)ej_embargo(f->j);
            if (what == REFUSE_MEMBER) ej_refuse_member(f->j, JOURNAL_NOMEM);
        }
        r = edit_continue(f->edit, 0);
    }
}

static bool trusted(void *ctx, const piece_backing *b) { return b->ctx == ctx; }

int LLVMFuzzerTestOneInput(const uint8_t *input, size_t size)
{
    static uint8_t original[SEED];
    static edit_map map;
    if (!map.map.addr) {
        for (size_t i = 0; i < SEED; i++) original[i] = (uint8_t)('0' + i);
        em_map(&map, original, SEED);
    }
    flat_state flat = {.len = SEED, .identity = 1};
    memcpy(flat.text, original, SEED);
    flat_group history[STEPS];
    size_t applied = 0, groups = 0;
    uint64_t revision = 0, identity = 1, saved = 1, cutoff = 0;
    uint64_t saved_id = 1, cutoff_id = 0;
    uint64_t time = 0, last_time = 0, last_off = 0;
    int last_kind = -1; /* of an open burst */
    event what = NO_EVENT;
    size_t after_calls = 0;
    /* (P) A command restores at most TEXT one-byte runs, erases as many and
     * has two markers; a retry or a second plan doubles it. */
    const size_t records = STEPS * 2 * (2 * TEXT + 2);
    journal *j = ej_create(records * JOURNAL_RESTORE_BASE_RANGE_BYTES, records);
    ej_original(j, 7, original, SEED);
    edit_fixture f;
    em_edit(&f, &map, 7, j, trusted);
    for (size_t i = 0; i < size && i < STEPS; i++) {
        uint8_t arg = input[i] & 15, byte = (uint8_t)('a' + arg);
        unsigned op = input[i] >> 4;
        size_t pos = arg * (flat.len + 1) / 16;
        uint64_t caret = flat.select.cursor;
        flat_state next = flat;
        command c = {.plan = {{pos, 0, &byte, 1}, {0, 0, &byte, 1}}, .count = 1};
        bool changed = false, join = false;
        switch (op) {
        case 0:
        case 1:
        case 2:
        case 3:
            /* Odd arguments step past v1's 300 ms. */
            time += arg & 1 ? UINT64_C(300000001) : UINT64_C(300000000);
            c.call = REPLACE;
            c.kind = op < 2 ? EDIT_TYPE : op == 2 ? EDIT_DELETE_FORWARD : EDIT_BACKSPACE;
            if (op < 2) c.plan[0].off = caret;
            else if (op == 2 && caret < flat.len) c.plan[0] = (edit_splice){caret, 1, NULL, 0};
            else if (op == 3 && caret) c.plan[0] = (edit_splice){caret - 1, 1, NULL, 0};
            else c.call = NOTHING;
            break;
        case 4:
            c.call = PLAN;
            c.plan[0] = (edit_splice){pos, 16 + 2 * (uint64_t)arg, NULL, 0};
            if (c.plan[0].remove > flat.len - pos) c.plan[0].remove = flat.len - pos;
            break;
        case 5: /* the second splice erases what the first inserted */
            c.call = PLAN;
            c.plan[1] = (edit_splice){pos, 1, NULL, 0};
            c.count = 2;
            break;
        case 6:
            c.call = PLAN;
            if (pos < flat.len) c.plan[0].remove = 1;
            c.count = 2;
            break;
        case 7:
        case 8:
        case 9:
        case 10:
            c.call = REPLAY;
            c.direction = op <= 8 ? UNDO_REPLAY_UNDO : UNDO_REPLAY_REDO;
            c.deadline = arg & 1 ? 0 : OS_DEADLINE_NEVER;
            last_kind = -1;
            if (op <= 8 && applied) next = history[--applied].before, changed = true;
            if (op > 8 && applied < groups) next = history[applied++].after, changed = true;
            break;
        case 11:
            if (cutoff) break;
            last_kind = -1;
            edit_save_boundary(f.edit, EDIT_SAVE_CAPTURED);
            edit_boundary b;
            edit_read(f.edit, &b);
            cutoff = flat.identity;
            cutoff_id = b.content_id;
            break;
        case 12:
        case 13:
            if (!cutoff) {
                c.call = SELECT;
                c.caret = pos;
                if (caret != pos || flat.select.anchor != pos) last_kind = -1;
                next.select = (edit_selection){pos, pos};
                break;
            }
            edit_save_boundary(f.edit, op == 12 ? EDIT_SAVE_INSTALLED : EDIT_SAVE_RELEASED);
            if (op == 12) saved = cutoff, saved_id = cutoff_id;
            cutoff = cutoff_id = 0;
            break;
        case 14:
            edit_save_boundary(f.edit, EDIT_SAVE_FORGOTTEN);
            saved = saved_id = 0;
            break;
        default:
            what = (event)(1 + arg % 4);
            after_calls = arg / 4;
            continue;
        }
        if (c.call == REPLACE || c.call == PLAN) {
            for (size_t k = 0; k < c.count; k++) {
                changed |= c.plan[k].remove != 0 || c.plan[k].length != 0;
                flat_splice(&next, c.plan[k]);
            }
            uint64_t off = c.plan[0].off;
            if (c.call == REPLACE) {
                bool adjacent = c.kind == EDIT_TYPE ? off == last_off + 1 :
                                c.kind == EDIT_DELETE_FORWARD ? off == last_off : off + 1 == last_off;
                join = last_kind == (int)c.kind && applied == groups && adjacent &&
                       time - last_time <= UINT64_C(300000000);
                last_kind = (int)c.kind;
                last_off = off;
                last_time = time;
                c.caret = off + c.plan[0].length;
            } else last_kind = -1;
            next.select = (edit_selection){c.caret, c.caret};
            if (changed) {
                next.identity = ++identity;
                if (join) history[applied - 1].after = next;
                else history[applied++] = (flat_group){flat, next};
                groups = applied;
            }
        }

        edit_boundary old, actual;
        ECHECK(edit_read(f.edit, &old) == EDIT_IDLE);
        size_t committed = ej_info(j).committed;
        event now = c.call == NOTHING || c.call == SELECT ? NO_EVENT : what;
        edit_result r = run(&f, &c, time, now, after_calls);
        if (r == EDIT_NOMEM) {
            /* Refused whole. The same command then succeeds, joined or not
             * as if it had not been refused. */
            ECHECK(now == REFUSE_BEGIN || now == REFUSE_MEMBER);
            ECHECK(edit_read(f.edit, &actual) == EDIT_IDLE);
            ECHECK(actual.snapshot == old.snapshot && actual.revision == old.revision &&
                   actual.content_id == old.content_id && ej_info(j).committed == committed);
            r = run(&f, &c, time, NO_EVENT, 0);
        }
        ECHECK(r == EDIT_OK);
        /* An event that the command gave no occasion for is withdrawn. */
        if (now != NO_EVENT) {
            ej_refuse_begin(j, EJ_CLAIMS, JOURNAL_OK);
            ej_refuse_member(j, JOURNAL_OK);
            ej_short(j, (journal_record_type)0);
            what = NO_EVENT;
        }
        if (changed) {
            edit_change e = ef_submit(f.edit);
            revision++;
            /* Outside the envelope the two texts agree. */
            ECHECK(e.revision == revision && e.off + e.old_len <= flat.len && e.off + e.new_len <= next.len);
            size_t tail = flat.len - (size_t)(e.off + e.old_len);
            ECHECK(tail == next.len - (size_t)(e.off + e.new_len));
            ECHECK(memcmp(flat.text, next.text, (size_t)e.off) == 0);
            ECHECK(memcmp(flat.text + flat.len - tail, next.text + next.len - tail, tail) == 0);
        }
        flat = next;
        ECHECK(edit_read(f.edit, &actual) == EDIT_IDLE);
        ECHECK(actual.revision == revision);
        ECHECK(actual.selection.active.cursor == flat.select.cursor &&
               actual.selection.active.anchor == flat.select.anchor);
        ECHECK(actual.content_id != 0);
        /* A freshly captured cutoff owns the actual identity of this
         * boundary, even when this visit was to an unowned replay ID. */
        if (changed) {
            ECHECK((actual.content_id == saved_id) == (flat.identity == saved));
            ECHECK((actual.content_id == cutoff_id) == (flat.identity == cutoff));
        }
        ef_text(f.edit, flat.text, flat.len);
        uint8_t recovered[TEXT];
        ECHECK(ej_read(j, EDIT_TEST_OWNER, original, SEED, recovered, sizeof recovered) == flat.len);
        ECHECK(memcmp(flat.text, recovered, flat.len) == 0 && ej_info(j).committed == revision);
    }
    if (cutoff) edit_save_boundary(f.edit, EDIT_SAVE_RELEASED);
    ef_close(&f);
    ECHECK(map.owners == 0);
    return 0;
}
