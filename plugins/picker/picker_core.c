#include "picker_ui.h"
#include "n2t_keys.h"
#include "n2t_grid.h"
#include "n2t_utf8.h"
#include "../../gui/n2t_theme.h"
#define INCLUDE_FSTR_IMPLEMENTATION
#include "fstr.h"
#include <errno.h>
#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct n2t_picker {
    Fast_Str_Pool *pool;
    n2t_picker_match *items, *matches;
    size_t capacity, count, selection, offset;
    bool sorted, searching;
    char *prompt, query[1025];
    size_t cursor;
    uint32_t width, height;
    n2t_grid grid;
    n2t_picker_preview_cb preview_cb;
    void *ctx;
    n2t_theme theme;
    uint32_t selected_fg, selected_field, list_fg, list_accent, subtitle;
};

static size_t rows(const n2t_picker *p)
{
    size_t n = n2t_grid_rows(p->grid, p->height);
    return n > 1 ? n - 1 : 0;
}

static uint32_t list_width(const n2t_picker *p)
{
    int cols = n2t_grid_cols(p->grid, p->width);
    if (p->preview_cb && cols >= 40) return n2t_grid_x(p->grid, cols / 2);
    return p->width;
}

static void reveal(n2t_picker *p)
{
    size_t page = rows(p) ? rows(p) : 1;
    if (p->offset > p->selection) p->offset = p->selection;
    if (p->selection - p->offset >= page) p->offset = p->selection + 1 - page;
    size_t last = p->count > page ? p->count - page : 0;
    if (p->offset > last) p->offset = last;
}

void n2t_picker_resize(n2t_picker *p, uint32_t w, uint32_t h, uint16_t cw, uint16_t ch)
{
    p->width = w > INT32_MAX ? INT32_MAX : w;
    p->height = h > INT32_MAX ? INT32_MAX : h;
    p->grid = n2t_grid_make(cw ? cw : 1, ch ? ch : 1);
    reveal(p);
}

n2t_picker *n2t_picker_create(const char *prompt)
{
    n2t_picker *p = calloc(1, sizeof *p);
    if (!p) return NULL;
    p->prompt = strdup(prompt ? prompt : "Pick");
    if (!p->prompt) {
        free(p);
        return NULL;
    }
    p->pool = fstr_pool_create();
    p->theme = n2t_theme_env();
    const char *colors = getenv("N2T_PICKER_COLORS");
    n2t_color_override(colors, "bg", &p->theme.bg);
    n2t_color_override(colors, "fg", &p->theme.fg);
    n2t_color_override(colors, "muted", &p->theme.base[4]);
    n2t_color_override(colors, "accent", &p->theme.accent);
    n2t_color_override(colors, "cursor", &p->theme.cursor);
    n2t_color_override(colors, "pin", &p->theme.tab_pin);
    n2t_color_override(colors, "status_bg", &p->theme.status_bg);
    /* Lists, tree rows and overview cards have distinct legacy defaults. */
    p->selected_fg = p->theme.accent;
    p->selected_field = p->theme.status_bg;
    p->list_fg = p->list_accent = p->theme.base[10];
    p->subtitle = p->theme.border;
    n2t_color_override(colors, "selected_bg", &p->theme.selection);
    n2t_color_override(colors, "selected_bg", &p->selected_field);
    n2t_color_override(colors, "selected_fg", &p->selected_fg);
    n2t_color_override(colors, "selected_fg", &p->list_fg);
    n2t_color_override(colors, "accent", &p->list_accent);
    n2t_color_override(colors, "muted", &p->subtitle);
    n2t_grid grid = n2t_grid_env();
    n2t_picker_resize(p, 800, 480, grid.cw, grid.ch);
    return p;
}

void n2t_picker_destroy(n2t_picker *p)
{
    if (!p) return;
    for (size_t i = 0; i < fstr_pool_len(p->pool); ++i)
        free((void *)p->items[i].subtitle);
    free(p->items);
    free(p->matches);
    free(p->prompt);
    fstr_pool_free(p->pool);
    free(p);
}

void n2t_picker_set_preview(n2t_picker *p, n2t_picker_preview_cb cb, void *ctx)
{
    p->preview_cb = cb;
    p->ctx = ctx;
}

int n2t_picker_add(n2t_picker *p, const char *label, const char *subtitle)
{
    if (!label || strlen(label) > UINT32_MAX) return -EINVAL;
    if (*p->query) return -EBUSY;
    size_t i = p->count;
    if (i == p->capacity) {
        size_t cap = i ? i * 2 : 32;
        if (cap <= i || cap > SIZE_MAX / sizeof *p->items) return -ENOMEM;
        n2t_picker_match *a = realloc(p->items, cap * sizeof *a);
        if (!a) return -ENOMEM;
        p->items = a;
        a = realloc(p->matches, cap * sizeof *a);
        if (!a) return -ENOMEM;
        p->matches = a;
        p->capacity = cap;
    }
    char *sub = subtitle ? strdup(subtitle) : NULL;
    if (subtitle && !sub) return -ENOMEM;
    p->items[i] = p->matches[i] = (n2t_picker_match){
        .index = i, .label = fstr_pool_add_cstr(p->pool, label), .subtitle = sub};
    p->count++;
    p->sorted = false;
    return 0;
}

const char *n2t_picker_query(const n2t_picker *p)
{
    return p->query;
}
size_t n2t_picker_count(const n2t_picker *p)
{
    return p->count;
}
size_t n2t_picker_selection(const n2t_picker *p)
{
    return p->selection;
}
size_t n2t_picker_offset(const n2t_picker *p)
{
    return p->offset;
}
const n2t_picker_match *n2t_picker_at(const n2t_picker *p, size_t rank)
{
    return rank < p->count ? &p->matches[rank] : NULL;
}
const n2t_picker_match *n2t_picker_selected(const n2t_picker *p)
{
    return n2t_picker_at(p, p->selection);
}

static int compare_items(const void *a, const void *b)
{
    const n2t_picker_match *x = a, *y = b;
    int cmp = fstr_cmp(x->label, y->label);
    return cmp ? cmp : (x->index > y->index) - (x->index < y->index);
}

/* Filtering copies strings. Index originals once by full label and insertion
 * order, then consume equal labels consecutively in the ranked pool. */
static n2t_picker_action filter(n2t_picker *p)
{
    size_t n = fstr_pool_len(p->pool);
    p->selection = p->offset = 0;
    if (!*p->query || !n) {
        p->count = n;
        for (size_t i = 0; i < n; ++i)
            p->matches[p->items[i].index] = p->items[i];
        return N2T_PICKER_REDRAW;
    }
    if (!p->sorted) {
        qsort(p->items, n, sizeof *p->items, compare_items);
        p->sorted = true;
    }
    Fast_Str_Pattern *pat = fstr_pattern_from_cstr(p->query);
    Fast_Str_Pool *hits = fstr_pool_filter_fuzzy(pat, p->pool, 0);
    fstr_pool_sort_fuzzy(pat, hits);
    p->count = fstr_pool_len(hits);
    size_t pos = 0;
    for (size_t i = 0; i < p->count; ++i) {
        Fast_Str s = fstr_pool_get(hits, i);
        if (!i || fstr_cmp(s, p->matches[i - 1].label)) {
            size_t hi = n;
            pos = 0;
            while (pos < hi) {
                size_t mid = pos + (hi - pos) / 2;
                if (fstr_cmp(p->items[mid].label, s) < 0)
                    pos = mid + 1;
                else
                    hi = mid;
            }
        }
        Fast_Str_Match m = fstr_match(pat, s);
        p->matches[i] = p->items[pos++];
        p->matches[i].start = m.start;
        p->matches[i].end = m.end;
        p->matches[i].score = m.score;
    }
    /* fstr ranks bytes. Reject hits assembled from separate UTF-8 characters. */
    for (const unsigned char *q = (const unsigned char *)p->query; *q; ++q) {
        if (*q < 128) continue;
        size_t kept = 0;
        for (size_t i = 0; i < p->count; ++i)
            if (n2t_utf8_subsequence(p->matches[i].label, p->query))
                p->matches[kept++] = p->matches[i];
        p->count = kept;
        break;
    }
    fstr_pool_free(hits);
    fstr_pattern_free(pat);
    return N2T_PICKER_REDRAW;
}

static n2t_picker_action edited(n2t_picker *p, size_t target)
{
    /* An edit can join graphemes across the insertion point. */
    size_t len = strlen(p->query);
    p->cursor = 0;
    while (p->cursor < target)
        p->cursor += n2t_utf8_next(p->query + p->cursor, len - p->cursor, NULL);
    return filter(p);
}

n2t_picker_action n2t_picker_insert_text(n2t_picker *p, n2t_string t)
{
    size_t len = strlen(p->query);
    if (!t.data || !t.len || t.len >= sizeof p->query - len || !n2t_utf8_valid(t.data, t.len))
        return N2T_PICKER_NONE;
    for (size_t i = 0; i < t.len; ++i)
        if ((unsigned char)t.data[i] < 32 || t.data[i] == 127) return N2T_PICKER_NONE;
    char *at = p->query + p->cursor;
    memmove(at + t.len, at, len - p->cursor + 1);
    memcpy(at, t.data, t.len);
    return edited(p, p->cursor + t.len);
}

static n2t_picker_action select_rank(n2t_picker *p, size_t rank)
{
    if (rank == p->selection || rank >= p->count) return N2T_PICKER_NONE;
    p->selection = rank;
    reveal(p);
    return N2T_PICKER_REDRAW;
}

static n2t_picker_action move_selection(n2t_picker *p, bool down, size_t step, bool wrap)
{
    if (!p->count) return N2T_PICKER_NONE;
    size_t i = p->selection, last = p->count - 1;
    if (down) return select_rank(p, step > last - i ? (wrap ? 0 : last) : i + step);
    return select_rank(p, step > i ? (wrap ? last : 0) : i - step);
}

bool n2t_picker_searching(const n2t_picker *p)
{
    return p->searching;
}

n2t_picker_action n2t_picker_handle_text(n2t_picker *p, n2t_string t)
{
    if (p->searching) return n2t_picker_insert_text(p, t);
    if (!t.data || t.len != 1) return N2T_PICKER_NONE;
    n2t_command action = n2t_lookup(navigation_keys, *t.data);
    if (action == CMD_DOWN || action == CMD_UP) return move_selection(p, action == CMD_DOWN, 1, true);
    if (action != CMD_SEARCH) return N2T_PICKER_NONE;
    p->searching = true;
    return N2T_PICKER_REDRAW;
}

static n2t_picker_action accept_item(const n2t_picker *p, uint16_t mods)
{
    if (!p->count) return N2T_PICKER_NONE;
    return mods & (N2T_MODIFIER_CTRL | N2T_MODIFIER_ALT) ? N2T_PICKER_ACCEPT_ALT
                                                         : N2T_PICKER_ACCEPT;
}

/* USB HID keyboard page. Printable input arrives separately as TEXT_INPUT. */
enum {
    KEY_C = 6,
    KEY_J = 13,
    KEY_K,
    KEY_N = 17,
    KEY_O,
    KEY_P,
    KEY_U = 24,
    KEY_W = 26,
    ENTER = 40,
    ESCAPE,
    BACKSPACE,
    HOME = 74,
    PAGE_UP,
    DELETE_KEY,
    END,
    PAGE_DOWN,
    RIGHT,
    LEFT,
    DOWN,
    UP,
    KP_ENTER = 88
};

n2t_picker_action n2t_picker_handle_key(n2t_picker *p, const n2t_key_event *k)
{
    if (k->action != N2T_KEY_ACTION_PRESS && k->action != N2T_KEY_ACTION_REPEAT)
        return N2T_PICKER_NONE;
    bool ctrl = k->modifiers & N2T_MODIFIER_CTRL;
    uint32_t key = k->hid_usage;
    if (key == ESCAPE && k->action == N2T_KEY_ACTION_REPEAT) return N2T_PICKER_NONE;
    if (key == ESCAPE && p->searching) {
        p->searching = false;
        if (!p->cursor && !*p->query) return N2T_PICKER_REDRAW;
        p->cursor = 0;
        *p->query = 0;
        return filter(p);
    }
    if (key == ESCAPE || (ctrl && key == KEY_C)) return N2T_PICKER_CANCEL;
    if (key == ENTER || key == KP_ENTER || (ctrl && key == KEY_O)) return accept_item(p, k->modifiers);
    if (key == DOWN || (ctrl && (key == KEY_N || key == KEY_J)))
        return move_selection(p, true, 1, true);
    if (key == UP || (ctrl && (key == KEY_P || key == KEY_K)))
        return move_selection(p, false, 1, true);
    if (key == PAGE_DOWN || key == PAGE_UP)
        return move_selection(p, key == PAGE_DOWN, rows(p), false);

    char *q = p->query;
    size_t start = p->cursor, end = start;
    if (key == LEFT)
        p->cursor = n2t_utf8_prev(q, start);
    else if (key == RIGHT)
        p->cursor = start + n2t_utf8_next(q + start, strlen(q + start), NULL);
    else if (key == HOME)
        p->cursor = 0;
    else if (key == END)
        p->cursor = strlen(q);
    else if (key == BACKSPACE)
        start = n2t_utf8_prev(q, start);
    else if (key == DELETE_KEY)
        end += n2t_utf8_next(q + end, strlen(q + end), NULL);
    else if (ctrl && key == KEY_U) {
        start = 0;
        end = strlen(q);
    } else if (ctrl && key == KEY_W) {
        start = 0;
        bool space = true;
        for (size_t i = 0; i < end; i += n2t_utf8_next(q + i, end - i, NULL)) {
            if (space && q[i] != ' ') start = i;
            space = q[i] == ' ';
        }
    }
    if (start == end) return start == p->cursor ? N2T_PICKER_NONE : N2T_PICKER_REDRAW;
    memmove(q + start, q + end, strlen(q + end) + 1);
    return edited(p, start);
}

n2t_picker_action n2t_picker_handle_scroll(n2t_picker *p, const n2t_scroll_event *s)
{
    if (!isfinite(s->dy) || !s->dy) return N2T_PICKER_NONE;
    float amount = fabsf(s->dy);
    size_t step = amount >= (float)p->count ? p->count : (size_t)amount;
    return move_selection(p, s->dy < 0, step ? step : 1, false);
}

n2t_picker_action n2t_picker_handle_pointer(n2t_picker *p, const n2t_pointer_event *m)
{
    if (p->width < (unsigned)p->grid.cw || m->action != N2T_POINTER_ACTION_PRESS || m->button != 1 ||
        !(m->x >= 0 && m->x < list_width(p) && m->y >= p->grid.ch && m->y < p->height))
        return N2T_PICKER_NONE;
    size_t row = (uint32_t)m->y / p->grid.ch - 1;
    if (row >= rows(p)) return N2T_PICKER_NONE;
    size_t rank = p->offset + row;
    return rank == p->selection ? accept_item(p, m->modifiers) : select_rank(p, rank);
}

#define TRY(call)                                                                                  \
    do {                                                                                           \
        int rc_ = (call);                                                                          \
        if (rc_) return rc_;                                                                       \
    } while (0)

typedef struct {
    n2t_draw_builder *b;
    unsigned x, y, left, cw;
} line;

static int write_run(line *l, const char *s, size_t bytes, uint32_t color)
{
    size_t n = n2t_utf8_fit(s, bytes, l->left);
    if (!n) return 0;
    unsigned cells = n2t_utf8_width(s, n);
    TRY(n2t_grid_span(l->b, l->x, l->y, s, n, color));
    l->left -= cells;
    l->x += cells * l->cw;
    return 0;
}

static int draw_prompt(const n2t_picker *p, n2t_draw_builder *b)
{
    const uint32_t *c = p->theme.base;
    unsigned cw = p->grid.cw, ch = p->grid.ch, cols = p->width / cw;
    TRY(n2t_grid_fill(b, 0, 0, p->width, ch, p->theme.status_bg));
    if (cols < 2) return 0;
    char count[64];
    unsigned n = snprintf(count, sizeof count, "%zu/%zu", p->count, fstr_pool_len(p->pool));
    if (cols > n + 5) {
        line counter = {b, (cols - n - 1) * cw, 0, n, cw};
        TRY(write_run(&counter, count, n, c[4]));
        cols -= n + 2;
    }
    line bar = {b, cw, 0, cols / 3, cw};
    TRY(write_run(&bar, p->prompt, strcspn(p->prompt, "\n"), p->list_accent));
    if (bar.x > cw && bar.x + cw < cols * cw) bar.x += cw;
    bar.left = cols - bar.x / cw;
    if (!p->searching) return write_run(&bar, "/ Search", sizeof "/ Search" - 1, c[4]);
    size_t start = 0;
    int before = n2t_utf8_width(p->query, p->cursor);
    while (start < p->cursor && before >= (int)bar.left) {
        int cells;
        start += n2t_utf8_next(p->query + start, p->cursor - start, &cells);
        before -= cells;
    }
    unsigned cursor_x = bar.x + before * cw;
    TRY(write_run(&bar, p->query + start, strlen(p->query + start), p->theme.status_fg));
    return n2t_grid_fill(b, cursor_x, 0, cw > 1 ? 2 : 1, ch, p->theme.cursor);
}

static int draw_item(const n2t_picker *p, line l, size_t rank)
{
    const n2t_picker_match *m = &p->matches[rank];
    const uint32_t *c = p->theme.base;
    bool selected = rank == p->selection;
    uint32_t fg = selected ? p->list_fg : p->theme.fg, highlight = selected ? c[11] : c[9];
    const char *s = m->label, *q = p->query;
    /* Match inside fstr's byte span, but color whole visible graphemes. */
    size_t visible = n2t_utf8_fit(s, strcspn(s, "\n"), l.left);
    size_t begin = 0, i = 0;
    bool active = false;
    while (i < visible && *q && i < m->end) {
        size_t next = i + n2t_utf8_next(s + i, visible - i, NULL);
        const char *before = q;
        for (size_t j = i; j < next && j < m->end && *q; ++j) {
            if (j < m->start || s[j] != *q) continue;
            size_t n = 1;
            while ((q[n] & 0xc0) == 0x80) ++n;
            if (n <= next - j && n <= m->end - j && !memcmp(s + j, q, n)) q += n;
        }
        bool hit = q != before;
        if (hit != active) {
            TRY(write_run(&l, s + begin, i - begin, active ? highlight : fg));
            begin = i;
            active = hit;
        }
        i = next;
    }
    TRY(write_run(&l, s + begin, i - begin, active ? highlight : fg));
    TRY(write_run(&l, s + i, visible - i, fg));
    if (m->subtitle && l.left > 2) {
        l.x += 2 * l.cw;
        l.left -= 2;
        TRY(write_run(&l, m->subtitle, strcspn(m->subtitle, "\n"), p->subtitle));
    }
    return 0;
}

int n2t_picker_render(const n2t_picker *p, n2t_draw_builder *b)
{
    const uint32_t *c = p->theme.base;
    unsigned w = list_width(p), cw = p->grid.cw, ch = p->grid.ch;
    size_t page = rows(p);
    TRY(n2t_draw_builder_clear(b, &(n2t_draw_clear){p->theme.bg}));
    if (p->width < cw || p->height < ch) return 0;
    TRY(draw_prompt(p, b));
    if (!page) return 0;
    for (size_t r = 0; r < page && p->offset + r < p->count; ++r) {
        unsigned y = (r + 1) * ch;
        if (p->offset + r == p->selection) {
            TRY(n2t_grid_fill(b, 0, y, w, ch, p->theme.selection));
            TRY(n2t_grid_fill(b, 0, y, cw > 2 ? 3 : 1, ch, p->list_accent));
        }
        if (w / cw > 2) TRY(draw_item(p, (line){b, cw, y, w / cw - 2, cw}, p->offset + r));
    }
    if (p->count > page && w >= 3) {
        unsigned track = page * ch;
        unsigned thumb = (double)track * page / p->count;
        if (thumb < ch) thumb = ch;
        unsigned y = ch + (double)(track - thumb) * p->offset / (p->count - page);
        TRY(n2t_grid_fill(b, w - 3, y, 3, thumb, p->theme.border));
    }
    if (w < p->width) {
        TRY(n2t_grid_fill(b, w, ch, 1, p->height - ch, p->theme.border));
        const char *s = p->count ? p->preview_cb(p->ctx, n2t_picker_selected(p)) : NULL;
        for (size_t r = 0; s && *s && r < page; ++r) {
            line l = {b, w + cw, (r + 1) * ch, (p->width - w) / cw - 2, cw};
            size_t len = strcspn(s, "\n");
            TRY(write_run(&l, s, len, c[6]));
            s += len;
            if (*s) ++s;
        }
    }
    return 0;
}

n2t_picker_mode n2t_picker_parse_mode(const char *name)
{
    if (!strcmp(name, "all")) return PICKER_ALL;
    if (!strcmp(name, "running")) return PICKER_RUNNING;
    if (!strcmp(name, "folders")) return PICKER_FOLDERS;
    if (!strcmp(name, "overview") || !strcmp(name, "--overview")) return PICKER_OVERVIEW;
    if (!strcmp(name, "tree") || !strcmp(name, "--tree")) return PICKER_TREE;
    return PICKER_LINES;
}

#include "picker_ui.inc"
