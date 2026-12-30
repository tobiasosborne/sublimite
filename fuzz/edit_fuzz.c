/* Edit against a flat model: the whole text and selection at every step of the
 * history, copied. The model never sees a splice of an undo or a snapshot. One
 * input byte is one step: its high nibble is the operation, its low nibble the
 * argument. */
#include "../tests/support/edit_fixture.h"

/* (G) 32 steps: enough for repeated branches and replays. The original is
 * long enough for deletions that undo by reference, 16 B a span and up. */
enum { STEPS = 32, SEED = 64, TEXT = SEED + 2 * STEPS };
#define WINDOW UINT64_C(300000000) /* edit.h */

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
    edit_splice plan[2];
    size_t count;
    edit_selection after;
} command;

/* The claim of memory that the next command is refused, 0: none. */
static size_t refuse;
os_err __real_os_vm_reserve(void **out, size_t len);
os_err __wrap_os_vm_reserve(void **out, size_t len);
os_err __wrap_os_vm_reserve(void **out, size_t len)
{
    if (refuse && --refuse == 0) return OS_E_NOMEM;
    return __real_os_vm_reserve(out, len);
}

static void flat_splice(flat_state *s, edit_splice splice)
{
    size_t off = (size_t)splice.off, remove = (size_t)splice.remove;
    memmove(s->text + off + splice.length, s->text + off + remove, s->len - off - remove);
    for (size_t i = 0; i < splice.length; i++) s->text[off + i] = splice.bytes[i];
    s->len = s->len - remove + splice.length;
}

static edit_result run(edit_buffer *b, const command *c, uint64_t time, edit_change *change)
{
    *change = (edit_change){0};
    switch (c->call) {
    case NOTHING: return EDIT_OK;
    case REPLACE: return edit_replace(b, c->kind, c->plan[0], time, change);
    case PLAN: return edit_apply_plan(b, c->plan, c->count, c->after, change);
    case REPLAY: return edit_replay(b, c->direction, change);
    case SELECT: return edit_select(b, (edit_selection_state){.active = c->after, .mark = c->after,
                                                              .mark_kind = EDIT_MARK_SET});
    }
    abort();
}

static bool trusted(void *ctx, const piece_backing *b) { return !ctx && b->ctx; }

int LLVMFuzzerTestOneInput(const uint8_t *input, size_t size)
{
    static uint8_t original[SEED];
    static edit_map map;
    refuse = 0;
    if (!map.map.addr) {
        for (size_t i = 0; i < SEED; i++) original[i] = (uint8_t)('0' + i);
        em_map(&map, original, SEED);
    }
    flat_state flat = {.len = SEED, .identity = 1};
    memcpy(flat.text, original, SEED);
    flat_group history[STEPS];
    size_t applied = 0, groups = 0, refusal = 0;
    uint64_t revision = 0, identity = 1, saved = 1, saving = 0;
    uint64_t saved_id = 1, saving_id = 0;
    uint64_t time = 0, last_time = 0, last_off = 0;
    int last_kind = -1; /* of an open burst */
    edit_fixture f;
    em_edit(&f, &map, trusted);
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
            /* Odd arguments step past the window. */
            time += WINDOW + (arg & 1);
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
            last_kind = -1;
            if (op <= 8 && applied) next = history[--applied].before, changed = true;
            if (op > 8 && applied < groups) next = history[applied++].after, changed = true;
            break;
        case 11:
            if (saving) break;
            last_kind = -1;
            edit_save_boundary(f.edit, EDIT_SAVE_CAPTURED);
            saving = flat.identity;
            saving_id = edit_read(f.edit).content_id;
            break;
        case 12:
        case 13:
            if (!saving) break;
            edit_save_boundary(f.edit, op == 12 ? EDIT_SAVE_INSTALLED : EDIT_SAVE_RELEASED);
            if (op == 12) saved = saving, saved_id = saving_id;
            saving = saving_id = 0;
            break;
        case 14:
            c.call = SELECT;
            c.after = (edit_selection){pos, arg & 1 ? pos : flat.len / 2};
            /* The first selection of a run also sets the mark. Drop it here, so
             * that this one always differs and ends the burst. */
            last_kind = -1;
            ECHECK(edit_select(f.edit, (edit_selection_state){.active = flat.select}) == EDIT_OK);
            next.select = c.after;
            break;
        default:
            refusal = 1u + arg;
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
                bool plain = caret == flat.select.anchor;
                join = plain && last_kind == (int)c.kind && applied == groups && adjacent && time - last_time <= WINDOW;
                last_kind = plain ? (int)c.kind : -1;
                last_off = off;
                last_time = time;
                off += c.plan[0].length;
                c.after = (edit_selection){off, off};
            } else last_kind = -1;
            next.select = c.after;
            if (changed) {
                next.identity = ++identity;
                if (join) history[applied - 1].after = next;
                else history[applied++] = (flat_group){flat, next};
                groups = applied;
            }
        }

        edit_boundary old = edit_read(f.edit);
        uint64_t add = piece_add_length(f.tree);
        edit_change e;
        refuse = refusal;
        edit_result r = run(f.edit, &c, time, &e);
        if (r != EDIT_OK) {
            /* Refused whole. The same command then succeeds, joined or not
             * as if it had not been refused. */
            ECHECK(r == EDIT_NOMEM && refusal && refuse == 0 && !e.revision);
            edit_boundary now = edit_read(f.edit);
            ECHECK(now.snapshot == old.snapshot && now.revision == old.revision && now.content_id == old.content_id);
            ECHECK(memcmp(&now.selection, &old.selection, sizeof now.selection) == 0);
            ECHECK(piece_add_length(f.tree) == add);
            ef_text(f.edit, flat.text, flat.len);
            r = run(f.edit, &c, time, &e);
        }
        refuse = refusal = 0;
        ECHECK(r == EDIT_OK && (e.revision != 0) == changed);
        if (changed) {
            revision++;
            /* Outside the range the two texts agree. */
            ECHECK(e.revision == revision && e.off + e.old_len <= flat.len && e.off + e.new_len <= next.len);
            size_t tail = flat.len - (size_t)(e.off + e.old_len);
            ECHECK(tail == next.len - (size_t)(e.off + e.new_len));
            ECHECK(memcmp(flat.text, next.text, (size_t)e.off) == 0);
            ECHECK(memcmp(flat.text + flat.len - tail, next.text + next.len - tail, tail) == 0);
        }
        flat = next;
        edit_boundary now = edit_read(f.edit);
        ECHECK(now.revision == revision && now.content_id != 0);
        ECHECK(now.selection.active.cursor == flat.select.cursor && now.selection.active.anchor == flat.select.anchor);
        ECHECK(now.selection.mark_kind == EDIT_MARK_ABSENT ||
               (now.selection.mark.cursor <= flat.len && now.selection.mark.anchor <= flat.len));
        /* A text has the number of a bookmark if and only if it is the text
         * of that bookmark. */
        if (changed) {
            ECHECK((now.content_id == saved_id) == (flat.identity == saved));
            ECHECK((now.content_id == saving_id) == (flat.identity == saving));
        }
        ef_text(f.edit, flat.text, flat.len);
    }
    if (saving) edit_save_boundary(f.edit, EDIT_SAVE_RELEASED);
    ef_close(&f);
    ECHECK(map.owners == 0);
    return 0;
}
