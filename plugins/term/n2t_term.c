#include "term_output.h"
#include "pty.h"
#include "n2t_keys.h"
#include "n2t_grid.h"
#include "n2t_io_internal.h"
#include "n2t_paste.h"
#include "n2t_utf8.h"
#include "vt_selection.h"
#include "vt_render.h"
#include <ghostty/vt.h>
#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/syscall.h>
#endif

struct local_key {
    uint32_t viewer;
    uint8_t id, mods;
};

struct viewer_input {
    uint64_t epoch;
    uint32_t viewer;
    enum { TYPING, PASTE_PENDING, PASTE_BLOCKED, CANCELLED } state;
    bool composing, awaiting_text, skip_repeat_text;
};

struct key_repeat {
    int64_t deadline;
    n2t_input_source source;
    n2t_key_event key;
    bool waiting, deferred;
    /* shortcut: one layout grapheme up to 32 bytes, grow for longer key mappings. */
    char text[32];
    size_t len;
};

struct viewer_scroll {
    uint32_t viewer, mods;
    float acc;
    bool reporting;
};

struct n2t_term {
    n2t_pty pty;
    int exit_fd;
    n2t_vt *vt;
    n2t_theme theme;
    uint16_t cols, rows, cell_w, cell_h, col, row;
    uint32_t width, height;
    uint16_t padding, pad_x, pad_y;
    uint64_t frame_seq;
    n2t_buf pending, selection, last_frame;
    bool dragging, history_drag, local_left, highlight, selected, copy_on_select, focused;
    struct viewer_scroll scrolls[65];
    unsigned scroll_next;
    unsigned clicks, click_pos;
    int64_t click_ms;
    /* shortcut: 64 outstanding local presses, grow if writers need more. */
    struct local_key local_keys[64];
    struct key_repeat repeat;
    uint8_t app_buttons;
    n2t_input_source source, pointer_owner;
    struct viewer_input inputs[65]; /* Slot zero is the untagged attachment. */
    unsigned input_next;
    uint32_t displaced[64];
    unsigned displaced_count;
    bool paste_overflow;
    uint32_t selection_fg, selection_bg;
    bool custom_selection;
    /* Anchor is in the entry viewport. Endpoint is in the scrolled viewport. */
    uint32_t anchor, endpoint;
    int drag_scroll, drag_edge;
    int64_t drag_deadline;
    int reply_error;
    char *title, *cwd;
    char live_cwd[PATH_MAX];
    bool redraw, images, oversized;
};

int n2t_term_fd(const n2t_term *t) { return t->pty.master_fd; }
int n2t_term_exit_fd(const n2t_term *t) { return t->exit_fd; }
pid_t n2t_term_pid(const n2t_term *t) { return t->pty.pid; }
bool n2t_term_want_write(const n2t_term *t) { return t->pending.len != 0; }
bool n2t_term_input_paused(const n2t_term *t)
{
    /* Leave room for one maximum-size paste and for replies generated
     * while draining PTY output, even when the child stops reading. */
    return t->pending.len >= N2T_MAX_PAYLOAD_LEN / 2;
}

int n2t_term_capture(n2t_term *t, uint32_t lines, bool scrollback, n2t_buf *out)
{
    return t ? n2t_vt_capture(t->vt, lines, scrollback, out) : -EINVAL;
}

bool n2t_term_status(n2t_term *t, n2t_term_exit *status)
{
    return t && status && n2t_pty_status(&t->pty, &status->exit_code, &status->signal);
}

bool n2t_term_alive(n2t_term *t) { return n2t_pty_alive(&t->pty); }
bool n2t_term_sync_output(const n2t_term *t) { return n2t_vt_sync_output(t->vt); }
uint64_t n2t_term_frame_seq(const n2t_term *t) { return t->frame_seq; }
const char *n2t_term_title(const n2t_term *t) { return n2t_vt_title(t->vt); }
n2t_activity n2t_term_activity(const n2t_term *t) { return n2t_vt_activity(t->vt); }

bool n2t_term_acknowledge(n2t_term *t, n2t_event_publish event)
{
    if (event.topic.len != sizeof N2T_ACTIVITY_ACK - 1 ||
        memcmp(event.topic.data, N2T_ACTIVITY_ACK, event.topic.len) || event.payload.len != 17 ||
        !n2t_needs_attention(event.payload.data[16]) || event.payload.data[16] != n2t_term_activity(t))
        return false;
    n2t_vt_acknowledge(t->vt);
    return true;
}

#ifdef __linux__
static bool process_cwd(pid_t pid, char *cwd, size_t cap)
{
    char path[64];
    snprintf(path, sizeof path, "/proc/%ld/cwd", (long)pid);
    ssize_t n = readlink(path, cwd, cap - 1);
    if (n < 0) return false;
    cwd[n] = 0;
    return true;
}

bool n2t_term_tab_label(const n2t_term *t, char *out, size_t cap)
{
    pid_t pgid = tcgetpgrp(n2t_term_fd(t));
    if (pgid <= 0 || cap < 2) return false;
    char path[64];
    snprintf(path, sizeof path, "/proc/%ld/comm", (long)pgid);
    FILE *f = fopen(path, "re");
    if (!f) return false;
    size_t n = fread(out, 1, cap - 1, f);
    fclose(f);
    if (n && out[n - 1] == '\n') --n;
    out[n] = 0;
    for (size_t i = 0; i < n; ++i)
        if ((unsigned char)out[i] < 32 || out[i] == 127) out[i] = ' ';
    if (!n || !n2t_valid_text((n2t_string){out, n})) return false;

    if (pgid != t->pty.pid) return true;
    static const char *const shells[] = {"sh", "bash", "zsh", "fish", "dash", "ash", "ksh",
                                         "mksh", "tcsh", "csh", "nu", "xonsh", "yash"};
    for (size_t i = 0; i < sizeof shells / sizeof *shells; ++i) {
        if (strcmp(out, shells[i])) continue;
        char cwd[PATH_MAX];
        if (!process_cwd(pgid, cwd, sizeof cwd)) break;
        const char *base = strrchr(cwd, '/');
        if (!base) break;
        base = base[1] ? base + 1 : "root";
        size_t len = strnlen(base, cap - 1);
        while (len && !n2t_valid_text((n2t_string){base, len})) --len;
        if (!len || strspn(base, " 0123456789") >= len) break;
        for (size_t j = 0; j < len; ++j)
            if ((unsigned char)base[j] < 32 || base[j] == 127) return true;
        memcpy(out, base, len);
        out[len] = 0;
        break;
    }
    return true;
}
#endif

const char *n2t_term_cwd(n2t_term *t)
{
    const char *cwd = n2t_vt_cwd(t->vt);
    if (*cwd) return cwd;
#ifdef __linux__
    if (t->pty.pid > 0) process_cwd(t->pty.pid, t->live_cwd, sizeof t->live_cwd);
#endif
    return t->live_cwd;
}

static int flush_input(n2t_term *t)
{
    while (t->pending.len) {
        ssize_t n = n2t_pty_write(&t->pty, n2t_buf_peek(&t->pending), t->pending.len);
        if (n == -EAGAIN || n == -EWOULDBLOCK) return 0;
        if (n <= 0) return n ? (int)n : -EIO;
        n2t_buf_consume(&t->pending, n);
    }
    return 0;
}

static int reserve_input(n2t_term *t, size_t len, uint8_t **out)
{
    /* Give a reader that resumed during this batch a chance to make room. */
    if (len > t->pending.limit - t->pending.len) {
        int rc = flush_input(t);
        if (rc) return rc;
    }
    int rc = n2t_buf_reserve(&t->pending, len);
    if (!rc) *out = t->pending.data + t->pending.off + t->pending.len;
    return rc;
}

static int commit_input(n2t_term *t, size_t len)
{
    /* A nonempty queue already hit EAGAIN. Let the PTY poll retry it
     * instead of issuing another write for each event in this batch. */
    bool queued = t->pending.len != 0;
    t->pending.len += len;
    return queued ? 0 : flush_input(t);
}

static int send_input(n2t_term *t, const void *data, size_t len)
{
    if (!len) return 0;
    if (!data) return -EINVAL;
    uint8_t *out;
    int rc = reserve_input(t, len, &out);
    if (rc) return rc;
    memcpy(out, data, len);
    return commit_input(t, len);
}

static void reply(void *ctx, const uint8_t *bytes, size_t len)
{
    n2t_term *t = ctx;
    if (!t->reply_error) t->reply_error = send_input(t, bytes, len);
}

static bool valid_grid(uint32_t cols, uint32_t rows)
{
    enum {
        /* Ghostty's terminal/page.zig caps each grapheme at 64 suffix codepoints. */
        CELL_BYTES = 18 + (1 + 64) * 4,
        RECT_BYTES = 26,
        FRAME_BYTES = 4 + 10 + 22 + RECT_BYTES, /* List, clear, grid, cursor. */
    };
    /* A drag selection can add one rectangle per row. */
    return cols && rows && cols <= UINT16_MAX && rows <= UINT16_MAX &&
           FRAME_BYTES + (uint64_t)rows * (RECT_BYTES + (uint64_t)cols * CELL_BYTES)
               <= N2T_MAX_PAYLOAD_LEN;
}

static void term_colors(n2t_term *t, const char *colors, uint32_t palette[16])
{
    n2t_color_override(colors, "bg", &t->theme.bg);
    n2t_color_override(colors, "fg", &t->theme.fg);
    n2t_color_override(colors, "cursor", &t->theme.cursor);
    t->custom_selection = t->selection_fg && t->selection_bg;
    if (!t->custom_selection) {
        t->selection_fg = t->theme.fg;
        t->selection_bg = t->theme.selection;
    }
    t->custom_selection |= n2t_color_override(colors, "selection_fg", &t->selection_fg);
    t->custom_selection |= n2t_color_override(colors, "selection_bg", &t->selection_bg);
    for (unsigned i = 0; i < 16; ++i) {
        char key[12];
        snprintf(key, sizeof key, "palette%u", i);
        palette[i] = n2t_vt_ansi(&t->theme, i);
        n2t_color_override(colors, key, &palette[i]);
    }
}

/* Reduce the margin on tiny surfaces to keep the last cell accessible. */
static uint32_t grid_cells(uint32_t pixels, uint16_t cell, uint16_t padding, uint16_t *offset)
{
    uint32_t limit = pixels > cell ? (pixels - cell) / 2 : 0;
    if (padding > limit) padding = limit;
    *offset = padding;
    return pixels < cell ? 1 : (pixels - 2 * padding) / cell;
}

n2t_term *n2t_term_create(const n2t_term_opts *o)
{
    if (!o || !o->cell_w || !o->cell_h || (!o->width && !o->cols) || (!o->height && !o->rows)) {
        errno = EINVAL;
        return NULL;
    }
    uint16_t padding = n2t_grid_dimension(getenv("N2T_TERM_PADDING"));
    uint16_t x, y;
    uint32_t w = o->width ? o->width : (uint32_t)o->cols * o->cell_w + 2 * padding;
    uint32_t h = o->height ? o->height : (uint32_t)o->rows * o->cell_h + 2 * padding;
    uint32_t cols = grid_cells(w, o->cell_w, padding, &x);
    uint32_t rows = grid_cells(h, o->cell_h, padding, &y);
    if (!valid_grid(cols, rows)) {
        errno = EINVAL;
        return NULL;
    }
    n2t_term *t = calloc(1, sizeof *t);
    if (!t) return NULL;
    t->pty.master_fd = -1;
    t->exit_fd = -1;
    t->padding = padding;
    t->pad_x = x;
    t->pad_y = y;
    t->cols = cols;
    t->rows = rows;
    t->cell_w = o->cell_w;
    t->cell_h = o->cell_h;
    t->width = w;
    t->height = h;
    t->theme = n2t_theme_env();
    t->copy_on_select = !o->no_copy_on_select;
    t->selection_fg = o->selection_fg;
    t->selection_bg = o->selection_bg;
    uint32_t palette[16];
    term_colors(t, getenv("N2T_TERM_COLORS"), palette);
    t->redraw = true;
    if (o->cwd) snprintf(t->live_cwd, sizeof t->live_cwd, "%s", o->cwd);
    n2t_buf_init(&t->selection, N2T_MAX_PAYLOAD_LEN);
    /* Fits a 384 x 108 ASCII grid without reserving a maximum-size payload. */
    n2t_buf_init(&t->last_frame, 1024 * 1024);
    n2t_buf_init(&t->pending, 2 * N2T_MAX_PAYLOAD_LEN);
    t->vt = n2t_vt_create(t->cols, t->rows, o->scrollback, palette, &t->theme);
    int rc = t->vt ? n2t_vt_resize_pixels(t->vt, t->cols, t->rows, t->cell_w, t->cell_h) : -ENOMEM;
    if (!rc) rc = n2t_pty_spawn_surface(o->cwd, o->shell, o->argv, t->cols, t->rows,
                                         t->cell_w, t->cell_h, o->surface_id, &t->pty);
    if (rc) {
        n2t_term_destroy(t);
        errno = -rc;
        return NULL;
    }
#ifdef SYS_pidfd_open
    t->exit_fd = syscall(SYS_pidfd_open, t->pty.pid, 0);
#endif
    n2t_vt_set_origin(t->vt, x, y);
    n2t_vt_set_reply_cb(t->vt, reply, t);
    return t;
}

bool n2t_term_parse_selection(const char *s, uint32_t *fg, uint32_t *bg)
{
    const char *hex = "0123456789abcdefABCDEF";
    *fg = *bg = 0;
    if (!s) return true;
    if (strlen(s) != 13 || s[6] != '/' || strspn(s, hex) != 6 || strspn(s + 7, hex) != 6)
        return false;
    *fg = (strtoul(s, NULL, 16) << 8) | 0xff;
    *bg = (strtoul(s + 7, NULL, 16) << 8) | 0xff;
    return true;
}

void n2t_term_set_theme(n2t_term *t, const n2t_theme *theme, const char *selection,
                        const char *colors)
{
    t->theme = *theme;
    n2t_term_parse_selection(selection, &t->selection_fg, &t->selection_bg);
    uint32_t palette[16];
    term_colors(t, colors, palette);
    n2t_vt_set_theme(t->vt, &t->theme, palette);
    n2t_buf_clear(&t->last_frame);
    t->redraw = true;
}

void n2t_term_destroy(n2t_term *t)
{
    if (!t) return;
    if (t->exit_fd >= 0) close(t->exit_fd);
    n2t_pty_close(&t->pty);
    if (t->vt) n2t_vt_destroy(t->vt);
    n2t_buf_free(&t->pending);
    n2t_buf_free(&t->selection);
    n2t_buf_free(&t->last_frame);
    free(t->title);
    free(t->cwd);
    free(t);
}

static int update(char **old, const char *value, bool *changed)
{
    *changed = strcmp(*old ? *old : "", value) != 0;
    if (!*changed) return 0;
    char *copy = strdup(value);
    if (!copy) return -ENOMEM;
    free(*old);
    *old = copy;
    return 0;
}

bool n2t_term_needs_redraw(const n2t_term *t) { return t->redraw; }

static void n2t_term_end_drag(n2t_term *t)
{
    if (t->dragging) t->redraw |= n2t_vt_copy_end(t->vt);
    t->redraw |= t->highlight;
    t->dragging = t->highlight = t->selected = false;
    t->drag_scroll = t->drag_edge = 0;
    t->drag_deadline = 0;
    t->clicks = 0;
    n2t_buf_clear(&t->selection);
}

static int scroll_edge(n2t_term *t, bool bottom)
{
    int rc = n2t_vt_scroll_edge(t->vt, bottom);
    if (rc < 0) return rc;
    t->redraw |= rc != 0;
    return 0;
}

static int before_input(n2t_term *t)
{
    n2t_vt_acknowledge(t->vt);
    if (t->dragging && !t->history_drag) return 0;
    n2t_term_end_drag(t);
    return scroll_edge(t, true);
}

int n2t_term_poll_pty(n2t_term *t, bool *dirty, bool *title, bool *cwd, n2t_bytes *clip)
{
    if (!t || !dirty || !title || !cwd || !clip) return -EINVAL;
    *dirty = *title = *cwd = false;
    *clip = (n2t_bytes){0};
    int rc = flush_input(t);
    if (rc) return rc;
    bool eof = false;
    /* Yield to other panes and the network even under continuous output. */
    for (int i = 0; i < 64; i++) {
        uint8_t data[8192];
        ssize_t n = n2t_pty_read(&t->pty, data, sizeof data);
        if (n == -EAGAIN || n == -EWOULDBLOCK) break;
        if (n < 0) return (int)n;
        if (!n) { eof = true; break; }
        *dirty = true;
        rc = n2t_vt_feed(t->vt, data, n);
        if (rc || t->reply_error) return rc ? rc : t->reply_error;
    }
    if (*dirty && t->dragging && t->clicks < 2) {
        if (!n2t_vt_copy_hold(t->vt, t->drag_scroll, 0)) n2t_term_end_drag(t);
    } else if (*dirty && (t->highlight || t->clicks)) {
        rc = n2t_vt_draw_changed(t->vt);
        if (rc < 0) return rc;
        if (rc) n2t_term_end_drag(t);
    }
    if ((rc = update(&t->title, n2t_vt_title(t->vt), title)) ||
        (rc = update(&t->cwd, n2t_vt_cwd(t->vt), cwd))) return rc;
    size_t len;
    uint8_t *bytes = n2t_vt_take_osc52_clipboard(t->vt, &len);
    *clip = (n2t_bytes){bytes, (uint32_t)len};
    return eof;
}

static int type_text(n2t_term *t, struct viewer_input *v, const char *text, size_t len)
{
    struct key_repeat *r = &t->repeat;
    bool single = text && len && len <= sizeof r->text && (unsigned char)*text >= 32 &&
                  *text != 127 && n2t_utf8_next(text, len, NULL) == len;
    if (v->skip_repeat_text) {
        v->skip_repeat_text = false;
        if (single) return 0;
    }
    if (r->waiting && r->source.viewer_id == v->viewer) {
        r->waiting = false;
        if (single) {
            memcpy(r->text, text, len);
            r->len = len;
        } else r->deadline = 0;
    }
    int rc = len && text ? before_input(t) : 0;
    return rc ? rc : send_input(t, text, len);
}

int n2t_term_handle_text(n2t_term *t, const char *text, size_t len)
{
    return type_text(t, &t->inputs[0], text, len);
}

static void block_displaced(n2t_term *t, uint32_t viewer)
{
    if (t->paste_overflow) return;
    for (unsigned i = 0; i < t->displaced_count; ++i)
        if (t->displaced[i] == viewer) return;
    if (t->displaced_count == sizeof t->displaced / sizeof *t->displaced)
        t->paste_overflow = true;
    else
        t->displaced[t->displaced_count++] = viewer;
}

static struct viewer_input *viewer_input(n2t_term *t, uint32_t viewer, uint16_t kind)
{
    if (!viewer) return &t->inputs[0];
    struct viewer_input *empty = NULL, *cancelled = NULL, *blocked = NULL;
    struct viewer_input *completed = NULL, *waiting = NULL, *idle = NULL;
    bool pending = t->inputs[0].state == PASTE_PENDING;
    bool composing = t->inputs[0].composing;
    for (unsigned i = 0; i < 64; i++) {
        struct viewer_input *v = &t->inputs[1 + (t->input_next + i) % 64];
        if (v->viewer == viewer) return v;
        if (!v->viewer) empty = v;
        else if (v->state == PASTE_PENDING) pending = true;
        else if (v->composing) composing = true;
        else if (v->state == CANCELLED) {
            if (!cancelled) cancelled = v;
        } else if (v->state == PASTE_BLOCKED) {
            /* Empty slots fill backwards, so the oldest is last for bare text. */
            if (!blocked || kind == N2T_OP_TEXT_INPUT) blocked = v;
        } else if (v->awaiting_text) {
            if (!waiting) waiting = v;
        } else {
            if (!completed) completed = v;
            if (!idle && !v->skip_repeat_text &&
                !(t->repeat.deadline && t->repeat.source.viewer_id == v->viewer))
                idle = v;
        }
    }
    if (!kind) return NULL;
    unsigned i = 0;
    while (i < t->displaced_count && t->displaced[i] != viewer) ++i;
    /* Once a barrier cannot be retained, unknown sources need a key or preedit. */
    if (kind == N2T_OP_TEXT_INPUT && (t->paste_overflow || i < t->displaced_count)) return NULL;
    struct viewer_input *slot = empty;
    if (!slot && (!pending || kind != N2T_OP_TEXT_INPUT)) slot = idle;
    if (!slot) slot = cancelled;
    if (!slot && kind != N2T_OP_TEXT_INPUT)
        slot = blocked ? blocked : completed ? completed : waiting;
    if (!slot && blocked && !pending && !composing && !completed && !waiting) {
        slot = blocked;
        t->input_next = slot - t->inputs - 1;
    } else {
        if (!slot) return NULL;
        if (!empty) t->input_next = slot - t->inputs;
    }
    if (i < t->displaced_count) t->displaced[i] = t->displaced[--t->displaced_count];
    if (slot->state == PASTE_BLOCKED) block_displaced(t, slot->viewer);
    if (kind == N2T_OP_TEXT_INPUT && t->paste_overflow) return NULL;
    *slot = (struct viewer_input){.viewer = viewer, .state = pending ? PASTE_BLOCKED : TYPING};
    return slot;
}

static int mouse(n2t_term *t, unsigned button, unsigned action, unsigned mods, bool *sent)
{
    uint8_t data[128];
    size_t len;
    int rc = n2t_vt_encode_mouse(t->vt, t->col, t->row, button, action, mods,
                                 data, sizeof data, &len);
    if (rc) return rc;
    *sent = len != 0;
    return send_input(t, data, len);
}

static int cancel_pointer(n2t_term *t)
{
    while (t->app_buttons) {
        unsigned button = __builtin_ffs(t->app_buttons);
        bool sent;
        int rc = mouse(t, button, N2T_POINTER_ACTION_RELEASE, 0, &sent);
        if (rc) return rc;
        t->app_buttons &= ~(1u << (button - 1));
    }
    t->pointer_owner = (n2t_input_source){0};
    t->local_left = false;
    n2t_term_end_drag(t);
    return 0;
}

void n2t_term_cancel_input(n2t_term *t)
{
    t->repeat = (struct key_repeat){0};
    t->source = (n2t_input_source){0};
    for (size_t i = 0; i < sizeof t->inputs / sizeof t->inputs[0]; i++) {
        t->inputs[i].composing = false;
        t->inputs[i].awaiting_text = false;
        t->inputs[i].skip_repeat_text = false;
        if (t->inputs[i].state == PASTE_PENDING) t->inputs[i].state = PASTE_BLOCKED;
    }
    memset(t->scrolls, 0, sizeof t->scrolls);
    int rc = cancel_pointer(t);
    if (rc && !t->reply_error) t->reply_error = rc;
}

static int input_key(n2t_term *t, n2t_key_event key, n2t_input_source source);

int n2t_term_dispatch_keyboard(n2t_term *t, uint16_t op, const uint8_t *p, size_t n)
{
    /* Desktop source tags apply to one event. Direct attachments have no tag. */
    n2t_input_source source = t->source;
    t->source = (n2t_input_source){0};
    if (op == N2T_OP_INPUT_SOURCE) {
        n2t_input_source next;
        if (n2t_decode_input_source(&next, p, n) != (int)n || !next.viewer_id || !next.epoch)
            return -EPROTO;
        if (next.kind == N2T_OP_SCROLL_EVENT || next.kind == N2T_OP_POINTER_EVENT) {
            t->source = next;
            return 0;
        }
        if (next.kind && next.kind != N2T_OP_KEY_EVENT && next.kind != N2T_OP_TEXT_INPUT &&
            next.kind != N2T_OP_TEXT_EDITING) return 0;
        struct viewer_input *v = viewer_input(t, next.viewer_id, 0);
        if (next.viewer_id == t->repeat.source.viewer_id &&
            (!next.kind || next.epoch != t->repeat.source.epoch))
            t->repeat = (struct key_repeat){0};
        if (!next.kind) {
            if (v) {
                v->composing = false;
                v->awaiting_text = false;
                v->skip_repeat_text = false;
                v->state = (v->state == PASTE_PENDING || v->state == PASTE_BLOCKED)
                         ? PASTE_BLOCKED : CANCELLED;
                v->epoch = next.epoch;
            }
            for (size_t i = 0; i < sizeof t->local_keys / sizeof t->local_keys[0]; i++)
                if (t->local_keys[i].viewer == next.viewer_id) t->local_keys[i].id = 0;
            for (size_t i = 1; i < sizeof t->scrolls / sizeof t->scrolls[0]; i++)
                if (t->scrolls[i].viewer == next.viewer_id) t->scrolls[i].acc = 0;
            if (next.viewer_id == t->pointer_owner.viewer_id && next.epoch == t->pointer_owner.epoch)
                return cancel_pointer(t);
            return 0;
        }
        if (v && v->state == PASTE_PENDING && next.epoch != v->epoch)
            v->state = PASTE_BLOCKED;
        if (v && v->state == CANCELLED && next.epoch > v->epoch)
            v->state = TYPING;
        t->source = next;
        return 0;
    }
    if (source.kind && source.kind != op) return -EPROTO;
    if (op == N2T_OP_KEY_EVENT) {
        n2t_key_event key;
        if (n2t_decode_key_event(&key, p, n) != (int)n) return -EPROTO;
        return input_key(t, key, source);
    }
    if (op == N2T_OP_TEXT_EDITING) {
        n2t_text_editing edit;
        if (n2t_decode_text_editing(&edit, p, n) != (int)n) return -EPROTO;
        /* A new composition starts independent typing. Empty preedit only clears it. */
        bool composing = n2t_valid_text(edit.text) && edit.text.len;
        if (composing && t->repeat.source.viewer_id == source.viewer_id)
            t->repeat = (struct key_repeat){0};
        struct viewer_input *v = viewer_input(t, source.viewer_id, composing ? op : 0);
        if (!v) return 0;
        v->skip_repeat_text = false;
        v->composing = composing;
        if (composing) v->state = TYPING;
        else if (v->state == PASTE_PENDING) v->state = PASTE_BLOCKED;
        return 0;
    }
    n2t_text_input e;
    if (op != N2T_OP_TEXT_INPUT || n2t_decode_text_input(&e, p, n) != (int)n) return -EPROTO;
    bool valid = n2t_valid_text(e.text) && e.text.len;
    struct viewer_input *v = viewer_input(t, source.viewer_id, valid ? op : 0);
    if (!v) return 0;
    v->composing = false;
    v->awaiting_text = false;
    if (v->state == PASTE_BLOCKED || v->state == CANCELLED) return 0;
    if (v->state == TYPING)
        return valid ? type_text(t, v, e.text.data, e.text.len) : 0;
    /* A cancelled or duplicate commit must not fall through as ordinary typing. */
    v->state = PASTE_BLOCKED;
    int rc = n2t_term_paste(t, e.text.data, e.text.len);
    return rc == -EINVAL ? 0 : rc;
}

int n2t_term_handle_focus(n2t_term *t, bool focused)
{
    if (focused) n2t_vt_acknowledge(t->vt);
    n2t_term_cancel_input(t);
    if (t->reply_error) return t->reply_error;
    t->focused = focused;
    return n2t_vt_focus_reporting(t->vt) ? send_input(t, focused ? "\033[I" : "\033[O", 3) : 0;
}

int n2t_term_dispatch_focus(n2t_term *t, bool focused, bool *dirty)
{
    int rc = n2t_term_handle_focus(t, focused);
    *dirty |= t->redraw;
    return rc;
}

int n2t_term_paste(n2t_term *t, const char *text, size_t len)
{
    if (!len) return 0;
    if (!n2t_paste_valid(text, len)) return -EINVAL;
    bool bracketed = n2t_vt_bracketed_paste(t->vt);
    size_t capacity = len + (bracketed ? 12 : 0);
    uint8_t *out;
    int rc = reserve_input(t, capacity, &out);
    if (rc) return rc;
    /* Ghostty mutates its source. Encode the private copy directly into
     * the queue and publish the bytes only after a successful encode. */
    char *copy = malloc(len);
    if (!copy) return -ENOMEM;
    memcpy(copy, text, len);
    size_t written;
    rc = ghostty_paste_encode(copy, len, bracketed, out, capacity, &written);
    free(copy);
    if (rc) return -EINVAL;
    rc = before_input(t);
    return rc ? rc : commit_input(t, written);
}

static uint16_t coordinate(float px, uint16_t cell, uint16_t count)
{
    if (!(px > 0)) return 0;
    return px / cell >= count ? count - 1 : (uint16_t)(px / cell);
}

static int64_t viewport_anchor(const n2t_term *t)
{
    return t->anchor + (int64_t)t->drag_scroll * t->cols;
}

static int n2t_term_copy_scroll(n2t_term *t, int lines, int *moved)
{
    uint64_t before, after;
    int rc = n2t_vt_viewport_offset(t->vt, &before);
    if (!rc) rc = n2t_vt_scroll_viewport(t->vt, -lines);
    if (!rc) rc = n2t_vt_viewport_offset(t->vt, &after);
    if (!rc) *moved = (int)((int64_t)before - (int64_t)after);
    return rc;
}

n2t_bytes n2t_term_take_selection(n2t_term *t)
{
    if (!t->selected) return (n2t_bytes){0};
    t->selected = false;
    return (n2t_bytes){t->selection.data, (uint32_t)t->selection.len};
}

static int copy_selection(n2t_term *t, bool publish)
{
    if (t->dragging && !t->highlight) {
        n2t_buf_clear(&t->selection);
        return 0;
    }
    if (t->dragging && t->clicks < 2) {
        int ax = t->anchor % t->cols, ay = (int)(t->anchor / t->cols) + t->drag_scroll;
        int x = t->endpoint % t->cols, y = t->endpoint / t->cols;
        int rc = viewport_anchor(t) < t->endpoint
               ? n2t_vt_copy_range(t->vt, ax, ay, x, y, &t->selection)
               : n2t_vt_copy_range(t->vt, x, y, ax, ay, &t->selection);
        if (rc == -EMSGSIZE) n2t_buf_clear(&t->selection);
        else if (rc) return rc;
    }
    t->selected = publish && t->selection.len;
    return 0;
}

static int scroll_lines(n2t_term *t, int lines)
{
    int moved;
    int rc = n2t_term_copy_scroll(t, lines, &moved);
    if (!rc) t->redraw |= moved != 0;
    return rc;
}

int n2t_term_handle_key(n2t_term *t, const n2t_key_event *key)
{
    return input_key(t, *key, (n2t_input_source){0});
}

static bool text_key(uint32_t id)
{
    /* Silent locks, function keys and system controls have no SDL text commit. */
    return id >= 4 && !(id >= 0x28 && id <= 0x2b) && !(id >= 0x39 && id <= 0x53) &&
           id != 0x58 && id != 0x65 && id != 0x66 && !(id >= 0x68 && id <= 0x84) &&
           ((id <= 0x89 && id != 0x88) || id == 0xb6 || id == 0xb7);
}

static int handle_key(n2t_term *t, const n2t_key_event *key, n2t_input_source source,
                      struct viewer_input *v)
{
    uint32_t id = key->hid_usage, mods = key->modifiers;
    bool release = key->action == N2T_KEY_ACTION_RELEASE;
    /* Only the press decides whether the shortcut belongs to us. */
    struct local_key *slot = NULL;
    if (key->action != N2T_KEY_ACTION_PRESS) mods = 0;
    for (size_t i = 0; i < sizeof t->local_keys / sizeof t->local_keys[0]; i++) {
        struct local_key *k = &t->local_keys[i];
        if (!k->id) slot = k;
        else if (k->viewer == source.viewer_id && k->id == id) {
            if (key->action != N2T_KEY_ACTION_PRESS) mods = k->mods;
            if (key->action != N2T_KEY_ACTION_REPEAT) k->id = 0;
            slot = k;
            break;
        }
    }
    bool paste_key = id == 0x7d && !mods; /* USB Keyboard Paste */
    bool paste = paste_key ||
                 (n2t_lookup(term_keys, id) == CMD_PASTE &&
                  mods == (N2T_MODIFIER_CTRL | N2T_MODIFIER_SHIFT));
    /* Uploads commit before release. A failed send must not arm later text. */
    if (v && (!paste || (paste_key && release))) {
        if (!release && id < 0xe0) v->state = TYPING;
        else if (v->state == PASTE_PENDING) v->state = PASTE_BLOCKED;
    }
    bool copy = id == 6 && (mods == (N2T_MODIFIER_CTRL | N2T_MODIFIER_SHIFT) ||
                            mods == N2T_MODIFIER_SUPER);
    int lines = 0;
    if (mods == N2T_MODIFIER_SHIFT) {
        switch (id) {
        case 0x4b: lines = t->rows; break;
        case 0x4e: lines = -t->rows; break;
        case 0x52: lines = 1; break;
        case 0x51: lines = -1; break;
        }
    }
    bool edge = mods == N2T_MODIFIER_SHIFT && (id == 0x4a || id == 0x4d);
    if (paste || copy || lines || edge) {
        if (slot && key->action == N2T_KEY_ACTION_PRESS)
            *slot = (struct local_key){source.viewer_id, id, mods};
        if (release) return 0;
        if (paste || copy || !slot) t->repeat.deadline = 0;
        if (paste) {
            if (!v && key->action == N2T_KEY_ACTION_PRESS)
                v = viewer_input(t, source.viewer_id, N2T_OP_KEY_EVENT);
            if (!v) {
                block_displaced(t, source.viewer_id);
                return 0;
            }
            v->awaiting_text = false;
            v->epoch = source.epoch;
            v->state = t->focused && key->action == N2T_KEY_ACTION_PRESS
                     ? PASTE_PENDING : PASTE_BLOCKED;
            return 0;
        }
        if (copy) {
            if (source.viewer_id != t->pointer_owner.viewer_id ||
                source.epoch != t->pointer_owner.epoch) return 0;
            return key->action == N2T_KEY_ACTION_PRESS ? copy_selection(t, true) : 0;
        }
        n2t_term_end_drag(t);
        return lines ? scroll_lines(t, lines) : scroll_edge(t, id == 0x4d);
    }
    uint8_t data[128];
    size_t len;
    struct key_repeat *r = &t->repeat;
    int rc = n2t_vt_encode_key(t->vt, id, key->modifiers, key->action,
                               r->text, key->action == N2T_KEY_ACTION_REPEAT ? r->len : 0,
                               data, sizeof data, &len);
    if (!rc && !release && id < 0xe0) {
        if (len) rc = before_input(t);
        else if (text_key(id) && key->action == N2T_KEY_ACTION_PRESS) {
            if (!v) v = viewer_input(t, source.viewer_id, N2T_OP_KEY_EVENT);
            if (v) {
                v->state = TYPING;
                v->awaiting_text = true;
                r->waiting = r->deadline != 0;
            } else r->deadline = 0;
        } else r->deadline = 0;
    }
    return rc ? rc : send_input(t, data, len);
}

static int input_key(n2t_term *t, n2t_key_event key, n2t_input_source source)
{
    if (key.action > N2T_KEY_ACTION_REPEAT) return -EINVAL;
    if (key.hid_usage >> 16 == 7) key.hid_usage &= 0xffff;
    uint32_t id = key.hid_usage;
    struct viewer_input *v = viewer_input(t, source.viewer_id, 0);
    /* SDL sends a separate text commit with each printable auto-repeat. */
    if (v) v->skip_repeat_text = key.action == N2T_KEY_ACTION_REPEAT && text_key(id) && !v->composing;
    if (key.action == N2T_KEY_ACTION_REPEAT) return 0;

    struct key_repeat *r = &t->repeat;
    if (key.action == N2T_KEY_ACTION_PRESS && (id < 0xe0 || id > 0xe7)) {
        *r = (struct key_repeat){0};
        if (id >= 4 && id < 0xe0 && id != 0x39 && id != 0x47 && id != 0x53 &&
            !(v && v->composing)) {
            r->key = (n2t_key_event){id, key.modifiers, N2T_KEY_ACTION_REPEAT};
            r->source = source;
            r->deadline = now_ms() + 400;
        }
    } else if (id == r->key.hid_usage && source.viewer_id == r->source.viewer_id) {
        *r = (struct key_repeat){0};
    }
    return handle_key(t, &key, source, v);
}

int64_t n2t_term_repeat_deadline(const n2t_term *t)
{
    return t->repeat.waiting || t->source.kind == N2T_OP_KEY_EVENT ? 0 : t->repeat.deadline;
}

int n2t_term_repeat(n2t_term *t, int64_t now, bool full_batch)
{
    int64_t due = n2t_term_repeat_deadline(t);
    if (!due || now < due) return 0;
    /* Give a queued release one more batch, even under continuous traffic. */
    if (full_batch && !t->repeat.deferred) {
        t->repeat.deferred = true;
        return 0;
    }
    t->repeat.deferred = false;
    t->repeat.deadline = now + 40;
    return handle_key(t, &t->repeat.key, t->repeat.source, NULL);
}

static int begin_selection(n2t_term *t, uint32_t pos, n2t_input_source source)
{
    int64_t now = now_ms();
    unsigned count = source.viewer_id == t->pointer_owner.viewer_id &&
                     pos == t->click_pos && now - t->click_ms <= 400 && t->clicks < 3
                   ? t->clicks + 1 : 1;
    n2t_term_end_drag(t);
    int rc = n2t_vt_copy_begin(t->vt);
    if (rc) return rc;
    /* Probe the saved viewport before streaming output can move the live edge. */
    int moved = n2t_vt_scroll_edge(t->vt, true);
    if (moved < 0 || (moved && !n2t_vt_copy_hold(t->vt, 0, 0))) {
        n2t_vt_copy_end(t->vt);
        return moved < 0 ? moved : -EIO;
    }
    t->history_drag = moved != 0;
    t->pointer_owner = source;
    t->dragging = t->local_left = true;
    t->click_ms = now;
    t->click_pos = t->anchor = t->endpoint = pos;
    t->clicks = count;
    if (count > 1) {
        rc = n2t_vt_select_at(t->vt, t->col, t->row, count == 3,
                              &t->anchor, &t->endpoint, &t->selection);
        /* A soft-wrapped line can exceed the entire clipboard budget. */
        if (rc == -EMSGSIZE) return 0;
        t->highlight = t->selection.len != 0;
        t->redraw |= t->highlight;
    }
    return rc;
}

enum { DRAG_SCROLL_MS = 40 };

static void extend_selection(n2t_term *t, uint32_t pos)
{
    t->clicks = 0;
    t->endpoint = pos;
    t->highlight = pos != viewport_anchor(t);
    t->redraw = true;
}

int64_t n2t_term_drag_deadline(const n2t_term *t) { return t->drag_deadline; }

int n2t_term_autoscroll(n2t_term *t, int64_t now, bool *dirty)
{
    if (!t->drag_deadline || now < t->drag_deadline) return 0;
    int moved;
    int rc = n2t_term_copy_scroll(t, t->drag_edge, &moved);
    if (rc) return rc;
    if (!moved) {
        /* Stay idle until the pointer leaves this edge. */
        t->drag_deadline = 0;
        return 0;
    }
    *dirty = true;
    t->drag_scroll += moved;
    if (!n2t_vt_copy_hold(t->vt, t->drag_scroll, 0)) {
        n2t_term_end_drag(t);
        return 0;
    }
    extend_selection(t, (uint32_t)t->row * t->cols + t->col);
    t->drag_deadline = now + DRAG_SCROLL_MS;
    return 0;
}

int n2t_term_handle_pointer(n2t_term *t, const n2t_pointer_event *e)
{
    n2t_input_source source = t->source;
    t->source = (n2t_input_source){0};
    if (source.kind && source.kind != N2T_OP_POINTER_EVENT) return -EPROTO;
    if (source.viewer_id == t->pointer_owner.viewer_id) {
        if (source.epoch < t->pointer_owner.epoch) return 0;
        if (source.epoch > t->pointer_owner.epoch) {
            int rc = cancel_pointer(t);
            if (rc) return rc;
            if (e->action == N2T_POINTER_ACTION_RELEASE) return 0;
        }
    } else if (t->local_left || t->app_buttons) return 0;
    if (e->action == N2T_POINTER_ACTION_PRESS) n2t_vt_acknowledge(t->vt);
    t->col = coordinate(e->x - t->pad_x, t->cell_w, t->cols);
    t->row = coordinate(e->y - t->pad_y, t->cell_h, t->rows);
    bool motion = e->action == N2T_POINTER_ACTION_MOVE ||
                  (t->local_left && t->dragging && e->action == N2T_POINTER_ACTION_LEAVE);
    if (e->button > 5 || (!motion && (!e->button || e->action > N2T_POINTER_ACTION_RELEASE)))
        return 0;
    uint32_t pos = (uint32_t)t->row * t->cols + t->col;
    /* Keep ownership through release even if resize or scroll cancels the drag. */
    if (t->local_left && (motion || (e->button == 1 && e->action == N2T_POINTER_ACTION_RELEASE))) {
        t->local_left = motion;
        if (!t->dragging) return 0;
        if (t->clicks < 2 && pos != t->endpoint) extend_selection(t, pos);
        if (t->local_left) {
            if (t->clicks >= 2) return 0;
            int edge = e->y < t->pad_y + 1 ? 1 : e->y >= t->height - t->pad_y - 1 ? -1 : 0;
            if (edge != t->drag_edge) {
                t->drag_edge = edge;
                t->drag_deadline = edge ? now_ms() + DRAG_SCROLL_MS : 0;
            }
            return 0;
        }
        t->drag_edge = 0;
        t->drag_deadline = 0;
        int rc = copy_selection(t, t->copy_on_select);
        t->dragging = false;
        if (t->drag_scroll) n2t_vt_copy_release(t->vt);
        else if (n2t_vt_copy_end(t->vt)) {
            t->highlight = false;
            t->clicks = 0;
            t->redraw = true;
        }
        return rc;
    }
    bool press = e->button == 1 && e->action == N2T_POINTER_ACTION_PRESS;
    unsigned button = e->button;
    /* A source cancellation may already have released this button to the PTY. */
    if (e->action == N2T_POINTER_ACTION_RELEASE && !(t->app_buttons & (1u << (button - 1))))
        return 0;
    if (e->action == N2T_POINTER_ACTION_MOVE) {
        if (!t->app_buttons && (e->modifiers & N2T_MODIFIER_SHIFT)) return 0;
        if (!button) button = __builtin_ffs(t->app_buttons);
    }
    if (press && (e->modifiers & N2T_MODIFIER_SHIFT)) return begin_selection(t, pos, source);
    bool sent;
    int rc = mouse(t, button, e->action, e->modifiers, &sent);
    if (!rc && sent && e->action == N2T_POINTER_ACTION_PRESS) {
        if (source.viewer_id != t->pointer_owner.viewer_id || source.epoch != t->pointer_owner.epoch)
            n2t_term_end_drag(t);
        t->pointer_owner = source;
        t->app_buttons |= 1u << (button - 1);
    }
    if (!rc && e->action == N2T_POINTER_ACTION_RELEASE)
        t->app_buttons &= ~(1u << (button - 1));
    if (!rc && press) {
        if (!sent) return begin_selection(t, pos, source);
        t->local_left = false;
        n2t_term_end_drag(t);
    }
    return rc;
}

int n2t_term_dispatch_pointer(n2t_term *t, const n2t_pointer_event *e, bool *dirty)
{
    /* Always update mouse coordinates and deliver application mouse reports.
     * Only local selection changes require painting before the PTY responds. */
    int rc = n2t_term_handle_pointer(t, e);
    *dirty |= t->redraw;
    return rc;
}

int n2t_term_handle_scroll(n2t_term *t, const n2t_scroll_event *e)
{
    bool dirty = false;
    return n2t_term_dispatch_scroll(t, e, &dirty);
}

static struct viewer_scroll *viewer_scroll(n2t_term *t, uint32_t viewer)
{
    if (!viewer) return &t->scrolls[0];
    struct viewer_scroll *slot = NULL;
    for (size_t i = 1; i < sizeof t->scrolls / sizeof t->scrolls[0]; i++) {
        struct viewer_scroll *s = &t->scrolls[i];
        if (s->viewer == viewer) return s;
        if (!s->acc) slot = s;
    }
    if (!slot) slot = &t->scrolls[1 + t->scroll_next++ % 64];
    *slot = (struct viewer_scroll){.viewer = viewer};
    return slot;
}

int n2t_term_dispatch_scroll(n2t_term *t, const n2t_scroll_event *e, bool *dirty)
{
    n2t_input_source source = t->source;
    t->source = (n2t_input_source){0};
    if (source.kind && source.kind != N2T_OP_SCROLL_EVENT) return -EPROTO;
    uint32_t viewer = source.viewer_id;
    if (!isfinite(e->dy) || !e->dy) return 0;
    if ((t->local_left || t->app_buttons) &&
        (viewer != t->pointer_owner.viewer_id || source.epoch != t->pointer_owner.epoch)) return 0;
    uint8_t data[128];
    size_t len = 0;
    if (!(e->modifiers & N2T_MODIFIER_SHIFT)) {
        int rc = n2t_vt_encode_mouse(t->vt, t->col, t->row, e->dy > 0 ? 4 : 5,
                                     N2T_POINTER_ACTION_PRESS, e->modifiers, data, sizeof data, &len);
        if (rc) return rc;
    }
    bool reporting = len != 0;
    struct viewer_scroll *s = viewer_scroll(t, viewer);
    uint32_t mods = reporting ? e->modifiers & (N2T_MODIFIER_CTRL | N2T_MODIFIER_ALT) : 0;
    if (reporting != s->reporting || mods != s->mods || signbit(s->acc) != signbit(e->dy))
        s->acc = 0;
    s->reporting = reporting;
    s->mods = mods;
    s->acc = fmaxf(-100, fminf(100, s->acc + e->dy));
    int steps = (int)truncf(s->acc);
    s->acc -= steps;
    if (!steps) return 0;
    n2t_term_end_drag(t);
    *dirty |= t->redraw;
    if (!reporting) {
        int rc = scroll_lines(t, steps);
        *dirty |= t->redraw;
        return rc;
    }
    for (int i = 0; i < abs(steps); i++) {
        int rc = send_input(t, data, len);
        if (rc) return rc;
    }
    return 0;
}

int n2t_term_handle_resize(n2t_term *t, uint32_t w, uint32_t h)
{
    if (!t->oversized && w == t->width && h == t->height) return t->reply_error;
    if (!w || !h) return -EINVAL;
    uint16_t x, y;
    uint32_t cols = grid_cells(w, t->cell_w, t->padding, &x);
    uint32_t rows = grid_cells(h, t->cell_h, t->padding, &y);
    bool grid_changed = cols != t->cols || rows != t->rows;
    t->oversized = !valid_grid(cols, rows);
    /* The server drops its raster even when the new grid is rejected. */
    if (t->oversized || !grid_changed) n2t_vt_invalidate_images(t->vt);
    if (t->oversized && t->images) t->redraw = true;
    t->images = false;
    n2t_term_end_drag(t);
    if (t->oversized) return t->reply_error;
    if (grid_changed) {
        int rc = n2t_pty_resize(&t->pty, cols, rows, t->cell_w, t->cell_h);
        if (rc) return rc;
        rc = n2t_vt_resize_pixels(t->vt, cols, rows, t->cell_w, t->cell_h);
        if (rc) {
            n2t_pty_resize(&t->pty, t->cols, t->rows, t->cell_w, t->cell_h);
            return rc;
        }
        t->cols = cols;
        t->rows = rows;
        t->col = t->row = 0;
    }
    t->width = w;
    t->height = h;
    t->pad_x = x;
    t->pad_y = y;
    n2t_vt_set_origin(t->vt, x, y);
    n2t_buf_clear(&t->last_frame);
    t->redraw = true;
    return t->reply_error;
}

enum render_mode { INCREMENTAL, FULL_GRID, RETAINED_FRAME };

static int render(n2t_term *t, n2t_draw_builder *b, enum render_mode mode)
{
    size_t before = b->buf.len;
    bool highlight = t->highlight;
    bool compact = mode == RETAINED_FRAME;
    if (mode == INCREMENTAL && highlight && !t->redraw) {
        /* A delta can leave selected cells untouched. Restore the base
         * before blending the entire translucent highlight again. */
        int pending = n2t_vt_draw_changed(t->vt);
        if (pending <= 0) return pending;
        compact = true;
    }
    uint32_t background;
    int changed = n2t_vt_background(t->vt, &background);
    if (changed < 0) return changed;
    /* The clear also covers partial cells at the right and bottom edges. */
    bool full = compact || mode == FULL_GRID || t->redraw || changed;
    /* The viewer draws the retained raster before the text grid. */
    uint32_t clear = compact && t->images ? 0 : background;
    int rc = full ? n2t_draw_builder_clear(b, &(n2t_draw_clear){clear}) : 0;
    bool custom_selection = highlight && t->custom_selection;
    int64_t anchor = viewport_anchor(t);
    uint32_t last = (uint32_t)t->cols * t->rows - 1;
    uint32_t visible_anchor = anchor < 0 ? 0 : anchor > last ? last : anchor;
    uint32_t start = visible_anchor < t->endpoint ? visible_anchor : t->endpoint;
    uint32_t end = visible_anchor > t->endpoint ? visible_anchor : t->endpoint;
    if (!rc && custom_selection)
        rc = n2t_vt_build_selected_frame(t->vt, b, compact ? background : 0,
                                         t->cell_w, t->cell_h, t->width, t->height,
                                         start, end,
                                         t->selection_fg, t->selection_bg);
    else if (!rc && compact)
        rc = n2t_vt_build_frame(t->vt, b, background, t->cell_w, t->cell_h, t->width, t->height);
    else if (!rc)
        rc = n2t_vt_build_draw_list(t->vt, b, full, t->cell_w, t->cell_h, t->width, t->height);
    if (!rc && highlight && !custom_selection && before != b->buf.len) {
        while (!rc && start <= end) {
            uint32_t col = start % t->cols, count = t->cols - col;
            if (count > end - start + 1) count = end - start + 1;
            n2t_draw_fill_rect rect = {
                .x = t->pad_x + col * t->cell_w,
                .y = t->pad_y + (start / t->cols) * t->cell_h,
                .w = count * t->cell_w, .h = t->cell_h,
                .color = (t->theme.accent & 0xffffff00u) | 0x55u,
            };
            rc = n2t_draw_builder_fill_rect(b, &rect);
            start += count;
        }
    }
    if (rc) { b->buf.len = before; t->redraw = true; }
    else {
        t->redraw = false;
        if (b->buf.len == before) return 0;
        /* PTY rewrites can dirty rows without changing any visible command.
         * Compare only our appended commands, including cursor and selection. */
        size_t len = b->buf.len - before;
        const uint8_t *commands = b->buf.data + before;
        if (mode == RETAINED_FRAME && len == t->last_frame.len &&
            !memcmp(commands, t->last_frame.data, len)) {
            b->buf.len = before;
            return 0;
        }
        n2t_buf_clear(&t->last_frame);
        /* Oversize frames and allocation failures leave the cache empty. */
        if (mode == RETAINED_FRAME) (void)n2t_buf_write(&t->last_frame, commands, len);
        t->frame_seq++;
    }
    return rc;
}

int n2t_term_render(n2t_term *t, n2t_draw_builder *b, bool full)
{
    return render(t, b, full ? FULL_GRID : INCREMENTAL);
}

int n2t_term_render_frame(n2t_term *t, n2t_draw_builder *b, bool force)
{
    if (force) n2t_buf_clear(&t->last_frame);
    if (!force && !t->redraw) {
        int changed = n2t_vt_draw_changed(t->vt);
        if (changed <= 0) return changed;
    }
    /* Each list replaces the previous list in the viewer and in server replay. */
    return render(t, b, RETAINED_FRAME);
}

int n2t_term_submit_frame(n2t_client *client, uint32_t surface, n2t_term *t,
                          n2t_term_frame *f, int64_t now, bool retry, bool final)
{
    if (f->blink_deadline && now >= f->blink_deadline) f->dirty = true;
    if (!f->dirty && !f->force) return 0;
    if (!final && n2t_term_sync_output(t)) {
        if (!f->sync_deadline) f->sync_deadline = now + 32;
        if (now < f->sync_deadline) return 0;
    }
    if (n2t_client_want_write(client)) return 0;
    /* Release and timeout bypass ordinary input batching. */
    bool released = n2t_vt_take_sync_release(t->vt);
    if (!final && !f->force && !released && !f->sync_deadline &&
        !n2t_term_frame_due(retry, &f->deadline))
        return 0;

    int rc = n2t_vt_update_blink(t->vt, now, &f->blink_deadline);
    if (rc) return rc;
    const n2t_client_info *info = n2t_client_get_info(client);
    uint8_t *pixels = NULL;
    bool images_changed = false;
    enum { TILE_HEADER = 26 };
    if (!t->oversized && info && (info->caps & N2T_CAP_RASTER_TILE) &&
        TILE_HEADER + 4ull * t->width <= info->max_payload_len) {
        rc = n2t_vt_update_images(t->vt, t->width, t->height, t->cell_w, t->cell_h, &pixels);
        if (rc < 0) return rc;
        images_changed = rc > 0;
        if (images_changed) {
            /* Erase deleted pixels from the server snapshot before another viewer attaches. */
            if (t->images && !pixels) {
                pixels = calloc((size_t)t->width * t->height, 4);
                if (!pixels) return -ENOMEM;
                t->images = false;
            } else t->images = pixels != NULL;
        }
    }
    n2t_draw_builder_reset(&f->draw);
    size_t before = f->draw.buf.len;
    rc = n2t_term_render_frame(t, &f->draw, f->force || images_changed);
    if (!rc && pixels) {
        uint32_t stride = t->width * 4;
        uint32_t rows = (info->max_payload_len - TILE_HEADER) / stride;
        for (uint32_t y = 0; !rc && y < t->height; y += rows) {
            uint32_t h = rows < t->height - y ? rows : t->height - y;
            n2t_raster_tile tile = {0, y, t->width, h, N2T_PIXEL_FORMAT_RGBA8, stride,
                                    {pixels + y * stride, h * stride}};
            rc = n2t_client_send_raster_tile(client, surface, &tile,
                                             info->caps & N2T_CAP_LZ4 ? N2T_FLAG_COMPRESSED_LZ4 : 0);
        }
    }
    free(pixels);
    if (!rc && before != f->draw.buf.len) {
        rc = n2t_client_send_draw_list(client, surface, &f->draw);
        if (!rc) rc = n2t_client_frame_commit(client, surface, n2t_term_frame_seq(t));
        if (!rc && !final) {
            rc = n2t_client_flush(client, 0);
            if (rc == -EAGAIN) rc = 0; /* POLLOUT resumes the remaining bytes. */
        }
    }
    if (!rc) {
        f->deadline = f->sync_deadline = 0;
        f->dirty = f->force = false;
    }
    return rc;
}
