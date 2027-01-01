#include "picker_ui.h"
#include "n2t_ui.h"
#include "../tabs/n2t_badge.h"

#define MIN(a, b) ((a) < (b) ? (a) : (b))
#define MAX(a, b) ((a) > (b) ? (a) : (b))
#define CLAMP(x, a, b) MIN(MAX(x, a), b)
static bool inside(int x, int y, const box_rect *r)
{
    return x >= r->x && y >= r->y && x < r->x + r->w && y < r->y + r->h;
}
#define BG p->core->theme.bg
#define FIELD p->core->theme.status_bg
#define FIELD_TEXT p->core->theme.status_fg
#define SELECT p->core->theme.selection
#define TEXT p->core->theme.fg
#define MUTED p->core->theme.base[4]
#define ACCENT p->core->theme.accent

static row *new_row(picker_ui *p)
{
    if (p->count == p->capacity) {
        size_t cap = p->capacity ? 2 * p->capacity : 32;
        if (cap > SIZE_MAX / sizeof(row)) return NULL;
        row *rows = realloc(p->rows, cap * sizeof(row));
        if (!rows) return NULL;
        p->capacity = cap;
        p->rows = rows;
    }
    row *r = p->rows + p->count++;
    *r = (row){0};
    return r;
}

row *picker_append(picker_ui *p, const char *values[COLUMNS])
{
    row *r = new_row(p);
    if (!r) return NULL;
    for (int i = 0; i < COLUMNS; i++)
        if (!(r->value[i] = strdup(values[i] ? values[i] : ""))) return NULL;
    r->app = !strncmp(r->value[KEY], "app:", 4);
    return r;
}

static int read_rows(picker_ui *p, FILE *input)
{
    for (;;) {
        row *r = new_row(p);
        if (!r) return -ENOMEM;
        for (int i = 0; i < COLUMNS; ++i) {
            size_t cap = 0;
            ssize_t n = getdelim(&r->value[i], &cap, 0, input);
            if (n < 0 && !i && feof(input)) {
                free(r->value[0]);
                --p->count;
                return 0;
            }
            if (n < 1 || r->value[i][n - 1]) return -EINVAL;
        }
        r->app = !strncmp(r->value[KEY], "app:", 4);
        r->spectator = !r->app && !strcmp(r->value[CHOOSER], "read-only");
    }
}

static const char *label(row *r)
{
    return r->caption ? r->caption : r->value[LABEL];
}

int picker_index(picker_ui *p)
{
    n2t_picker_destroy(p->core);
    p->core = n2t_picker_create("search:");
    if (!p->core) return -ENOMEM;
    for (size_t i = 0; i < p->count; ++i) {
        row *r = p->rows + i;
        char *search;
        if (!(search = malloc(strlen(label(r)) + strlen(r->value[ALIASES]) + 2))) return -ENOMEM;
        sprintf(search, "%s %s", label(r), r->value[ALIASES]);
        char *key = n2t_utf8_search_key(search);
        free(search);
        if (!key) return -ENOMEM;
        int rc = n2t_picker_add(p->core, key, NULL);
        free(key);
        if (rc) return rc;
    }
    return 0;
}

void picker_select(picker_ui *p, row *r)
{
    if (r == p->current) return;
    p->confirm = CONFIRM_NONE;
    p->clicked_key = NULL;
    p->current = r;
    p->form = NULL;
    p->focus = SEARCH;
    p->inputs[NAME] = (entry){0};
}

static void move(picker_ui *p, int step)
{
    if (!p->hits) return;
    size_t i = p->current ? p->current->match : 0;
    if (step < 0)
        i -= MIN(i, (size_t)-step);
    else
        i = MIN(i + step, p->hits - 1);
    picker_select(p, p->matches[i]);
}

static void move_overview(picker_ui *p, int dx, int dy)
{
    row *r = p->current;
    if (!r) return;
    if (p->tree && dy) {
        move(p, dy);
        return;
    }
    size_t group = r->group;
    if (dx) {
        size_t next = r->match + dx;
        if (next >= p->groups[group] && next < p->groups[group + 1])
            picker_select(p, p->matches[next]);
    } else {
        size_t column = r->match - p->groups[group];
        group += dy;
        if (group >= p->group_count) return;
        size_t end = p->groups[group + 1];
        picker_select(p, p->matches[MIN(p->groups[group] + column, end - 1)]);
    }
}

static int match_rows(picker_ui *p)
{
    n2t_key_event clear = {
        .action = N2T_KEY_ACTION_PRESS, .hid_usage = 24, .modifiers = N2T_MODIFIER_CTRL};
    n2t_picker_handle_key(p->core, &clear);
    p->changed = true;
    p->hits = p->card_count = p->group_count = 0;
    if (p->overview) p->clicked_key = NULL;
    if (*p->inputs[SEARCH].text) {
        char *key = n2t_utf8_search_key(p->inputs[SEARCH].text);
        if (!key) return -ENOMEM;
        n2t_picker_action action = n2t_picker_insert_text(p->core, (n2t_string){key, strlen(key)});
        free(key);
        if (action == N2T_PICKER_NONE) return -EINVAL;
    }
    for (size_t i = 0; i < n2t_picker_count(p->core); ++i) {
        row *r = p->rows + n2t_picker_at(p->core, i)->index;
        if (p->groups)
            r->matched = !r->app && (!p->attention_only || n2t_needs_attention(r->activity));
        else if (!p->running || !r->app) {
            r->match = p->hits;
            p->matches[p->hits++] = r;
        }
    }
    if (p->groups) {
        for (size_t i = 0; i < p->count; ++i) {
            row *r = p->rows + i;
            if (!r->matched) continue;
            if (!p->hits || strcmp(r->value[GROUP], p->matches[p->hits - 1]->value[GROUP]))
                p->groups[p->group_count++] = p->hits;
            r->group = p->group_count - 1;
            r->match = p->hits;
            p->matches[p->hits++] = r;
            r->matched = false;
        }
        p->groups[p->group_count] = p->hits;
    }
    return 0;
}

void picker_match(picker_ui *p)
{
    int rc = match_rows(p);
    if (rc) p->message = rc == -ENOMEM ? "Could not prepare search" : "Search text too long";
}

static void reselect(picker_ui *p)
{
    row *r = p->current;
    if (r && r->match < p->hits && p->matches[r->match] == r) return;
    picker_select(p, p->hits ? p->matches[0] : NULL);
    p->renaming = false;
    if (p->frame && p->current != r) p->guard_frame = p->frame + 1;
}

void picker_rematch(picker_ui *p)
{
    picker_match(p);
    reselect(p);
}

static void filter_rows(picker_ui *p)
{
    p->clicked_key = NULL;
    picker_match(p);
    p->first = 0;
    picker_select(p, p->hits ? p->matches[0] : NULL);
}

static int picker_title_bytes(const char *title, size_t limit)
{
    size_t bytes = strlen(title), used = 0;
    while (used < bytes) {
        size_t next = used + n2t_utf8_next(title + used, bytes - used, NULL);
        if (next > limit) break;
        used = next;
    }
    return (int)used;
}

static void finish(picker_ui *p, const char *action)
{
    if (p->guard_frame && strcmp(action, "refresh")) return;
    if (p->read_only && strcmp(action, "refresh") &&
        (strcmp(action, "accept") || !p->current || p->current->app || p->folders))
        return;
    if (p->form && !strcmp(action, "accept")) {
        for (int i = PATH; i < p->extra; ++i) {
            entry *field = &p->inputs[i];
            if (!*field->text && field->required && !*p->inputs[p->extra].text) {
                p->focus = i;
                p->message = "A value is required";
                return;
            }
            if (*field->text && !strcmp(field->type, "integer")) {
                char *end;
                errno = 0;
                strtoll(field->text, &end, 10);
                if (errno || *end || !strchr("+-0123456789", field->text[0])) {
                    p->focus = i;
                    p->message = "Enter a signed 64-bit integer";
                    return;
                }
            }
        }
    }
    p->action = action;
    p->done = true;
}

static void accept_row(picker_ui *p)
{
    if (!p->current) return;
    if (!p->form && p->current->app) {
        const char *schema = p->current->value[PROMPT];
        int count = *schema != 0;
        for (const char *c = schema; *c; ++c) count += *c == '\n';
        size_t total = (size_t)(PATH + count + 1);
        if (total > SIZE_MAX / sizeof(entry)) {
            p->error = -ENOMEM;
            return;
        }
        entry *inputs = realloc(p->inputs, total * sizeof(entry));
        if (!inputs) {
            p->error = -ENOMEM;
            return;
        }
        p->inputs = inputs;
        p->extra = PATH + count;
        memset(inputs + NAME, 0, (p->extra - NAME + 1) * sizeof(entry));
        free(p->schema);
        char *rest = p->schema = strdup(schema);
        if (!rest) {
            p->error = -ENOMEM;
            return;
        }
        for (int i = PATH; i < p->extra; ++i) {
            char *line = strsep(&rest, "\n");
            inputs[i].type = strsep(&line, "\t");
            inputs[i].required = *inputs[i].type == '!';
            if (inputs[i].required) ++inputs[i].type;
            inputs[i].prompt = line ? line : inputs[i].type;
            if (!line) inputs[i].type = p->current->value[CHOOSER];
        }
        p->form = p->current;
        p->focus = NAME;
        return;
    }
    finish(p, "accept");
}

box_rect picker_pixels(picker_ui *p, box_rect box)
{
    n2t_grid g = p->grid;
    return (box_rect){n2t_grid_x(g, box.x), n2t_grid_y(g, box.y), n2t_grid_x(g, box.w),
                      n2t_grid_y(g, box.h)};
}

static void fill_box(picker_ui *p, box_rect box, uint32_t color)
{
    if (p->error || box.w <= 0 || box.h <= 0) return;
    box_rect b = picker_pixels(p, box);
    p->error = n2t_grid_fill(&p->draw, b.x, b.y, b.w, b.h, color);
}

static void text(picker_ui *p, int x, int y, int width, uint32_t color, const char *s)
{
    if (p->error || !*s || width <= 0 || y < 0 || y >= p->height) return;
    box_rect b = picker_pixels(p, (box_rect){x, y, width, 1});
    p->error = n2t_label_draw(&p->draw, p->grid, b.x, b.y, width, s, color, false);
}

static void input(picker_ui *p, int id, box_rect box)
{
    entry *e = &p->inputs[id];
    e->box = box;
    if (box.w <= 0) return;
    if (id != SEARCH) fill_box(p, box, FIELD);
    int col = n2t_utf8_width(e->text, e->cursor);
    e->scroll = 0;
    while (e->scroll < e->cursor && col >= box.w) {
        int cells;
        e->scroll += n2t_utf8_next(e->text + e->scroll, e->cursor - e->scroll, &cells);
        col -= cells;
    }
    text(p, box.x, box.y, box.w, id == SEARCH ? TEXT : FIELD_TEXT, e->text + e->scroll);
    if (p->focus == id && (id != SEARCH || p->searching)) {
        box_rect caret = picker_pixels(p, (box_rect){box.x + col, box.y, 1, 1});
        caret.w = MIN(2, caret.w);
        if (!p->error) p->error = n2t_grid_fill(&p->draw, caret.x, caret.y, caret.w, caret.h, p->core->theme.cursor);
    }
}

static void list_rows(picker_ui *p)
{
    box_rect box = p->list;
    if (p->current && box.h > 0) {
        int selected = p->current->match;
        p->first = CLAMP(p->first, selected - box.h + 1, selected);
        p->first = MIN(p->first, MAX(0, (int)p->hits - box.h));
    }
    for (int j = 0; j < box.h && (size_t)(p->first + j) < p->hits; ++j) {
        row *r = p->matches[p->first + j];
        bool active = r == p->current;
        int y = box.y + j;
        if (active) fill_box(p, (box_rect){box.x, y, box.w, 1}, SELECT);
        int pad = box.w < 4 ? 0 : 1;
        text(p, box.x + pad, y, box.w - pad, active ? p->core->selected_fg : TEXT, label(r));
    }
}

static void marker_text(picker_ui *p, int x, int y, int width, uint32_t color, const char *label)
{
    if (p->error || width <= 0 || y < 0 || y >= p->height) return;
    box_rect b = picker_pixels(p, (box_rect){x, y, width, 1});
    p->error = n2t_label_draw(&p->draw, p->grid, b.x, b.y, width, label, color, true);
}

static int right_label(picker_ui *p, int x, int y, int width, uint32_t color, const char *label)
{
    int len = n2t_utf8_width(label, strlen(label));
    marker_text(p, x + MAX(0, width - len), y, MIN(width, len), color, label);
    return MAX(0, width - len - 1);
}

static void draw_badge(picker_ui *p, box_rect box, uint32_t bg, const char *label)
{
    if (p->error || box.w <= 0 || box.y < 0 || box.y >= p->height) return;
    fill_box(p, box, bg);
    marker_text(p, box.x, box.y, box.w, n2t_badge_fg(p->core->theme.tab_fg, bg), label);
}

static void group_header(picker_ui *p, int y, int width, uint32_t color, const char *title)
{
    int x = p->list.x;
    int badge = strlen(p->origin.label);
    /* Collapse to the transport so a partial hostname cannot look like another host. */
    if (badge + 2 > width) badge = MIN(width, (int)strcspn(p->origin.label, " "));
    draw_badge(p, (box_rect){x, y, badge, 1}, p->origin.color, p->origin.label);
    text(p, x + badge + 1, y, width - badge - 1, color, title);
}

static int access_marker(picker_ui *p, row *r, int x, int y, int width)
{
    if (!p->read_only && !r->spectator) return width;
    int size = MIN(4, width);
    draw_badge(p, (box_rect){x + width - size, y, size, 1}, N2T_ORIGIN_RO_COLOR,
               size == 4 ? "[RO]" : size == 1 ? "R" : "RO");
    return MAX(0, width - size - 1);
}

static void tree_rows(picker_ui *p)
{
    box_rect box = p->list;
    if (!p->current || box.h <= 0) return;
    int selected = p->current->match + p->current->group + 1;
    bool first = p->current->match == p->groups[p->current->group];
    p->first = CLAMP(p->first, selected - box.h + 1, selected - (first && box.h > 1));
    p->first = MIN(p->first, MAX(0, (int)(p->hits + p->group_count) - box.h));
    int bottom = box.y + box.h;
    for (size_t g = 0; g < p->group_count; g++) {
        size_t start = p->groups[g], count = p->groups[g + 1] - start;
        int y = box.y + (int)(start + g) - p->first;
        if (y >= bottom) break;
        if (y >= box.y) {
            char header[128], suffix[32];
            const char *name = p->matches[start]->value[GROUP];
            snprintf(suffix, sizeof suffix, " (%zu tab%s)", count, count == 1 ? "" : "s");
            int len = picker_title_bytes(name, sizeof header - sizeof "▾ " - strlen(suffix));
            snprintf(header, sizeof header, "▾ %.*s%s", len, name, suffix);
            group_header(p, y, box.w, g == p->current->group ? ACCENT : MUTED, header);
        }
        for (int line = MAX(box.y, y + 1); line < bottom && line <= y + (int)count; line++) {
            size_t i = line - y - 1;
            row *r = p->matches[start + i];
            bool active = r == p->current;
            if (active) fill_box(p, (box_rect){box.x, line, box.w, 1}, p->core->selected_field);
            char prefix[32];
            snprintf(prefix, sizeof prefix, "    %s %zu: ",
                     !strcmp(r->value[PROMPT], "focused") ? "●" : " ", i + 1);
            int pad = n2t_utf8_width(prefix, strlen(prefix));
            uint32_t color = active ? p->core->selected_fg : TEXT;
            bool pin = r->pinned && box.w >= 6;
            int space = access_marker(p, r, box.x, line, box.w - (pin ? 2 : 0));
            marker_text(p, box.x, line, MIN(space, pad), color, prefix);
            text(p, box.x + pad, line, space - pad, color, label(r));
            if (pin) marker_text(p, box.x + box.w - 1, line, 1, p->core->theme.tab_pin, "◆");
        }
    }
}

static void overview_rows(picker_ui *p)
{
    p->card_count = 0;
    box_rect box = p->list;
    if (!p->current || box.w <= 0 || box.h < 2) return;

    size_t selected = p->current->group;
    size_t column = p->current->match - p->groups[selected];
    int peek = box.w >= 28 ? 3 : 0;
    int width = box.w >= 40 ? CLAMP(box.w / 2, 16, box.w - 2 * peek)
                            : box.w - (peek ? 2 * (peek + 1) : 0);
    int left = (box.w - width) / 2;
    int center_h = box.h >= 12 ? box.h / 2 : box.h >= 8 ? box.h / 3 - 1 : box.h - 1;
    int top = MAX(1, (box.h - center_h) / 2);
    for (int dy = -1; dy <= 1; ++dy) {
        if (dy < 0 && !selected) continue;
        size_t group = selected + dy;
        if (group >= p->group_count) break;
        int offset = dy < 0 ? 1 : dy > 0 ? top + center_h + 1 : top;
        int height = dy < 0 ? top - 2 : dy > 0 ? box.h - offset : center_h;
        if (height <= 0) continue;
        int y = box.y + offset;
        size_t start = p->groups[group], count = p->groups[group + 1] - start;
        uint32_t color = group == selected ? ACCENT : MUTED;
        char index[64];
        if (group == selected)
            snprintf(index, sizeof index, "%zu/%zu", column + 1, count);
        else
            snprintf(index, sizeof index, "(%zu)", count);
        int space = right_label(p, box.x, y - 1, box.w, color, index);
        group_header(p, y - 1, space, color, p->matches[start]->value[GROUP]);

        size_t focus = MIN(column, count - 1);
        for (int dx = -1; dx <= 1; ++dx) {
            if ((dx && !peek) || (dx < 0 && !focus)) continue;
            size_t j = focus + dx;
            if (j >= count) break;
            row *r = p->matches[start + j];
            int x = box.x + (dx < 0 ? 0 : dx > 0 ? left + width + 1 : left);
            int w = dx < 0 ? left - 1 : dx > 0 ? box.x + box.w - x : width;
            box_rect area = {x, y, w, height};
            box_rect border = picker_pixels(p, area);
            bool active = r == p->current;
            fill_box(p, area, active ? ACCENT : FIELD);
            if (active && !p->error && border.w > 4 && border.h > 4)
                p->error = n2t_grid_fill(&p->draw, border.x + 2, border.y + 2, border.w - 4,
                                         border.h - 4, p->core->selected_field);
            bool show_title = height > 1 || active;
            if (show_title) {
                int pad = w >= 6 || (w >= 4 && !p->read_only && !r->spectator);
                bool pinned = r->pinned || !strncmp(r->value[ALIASES], "Pinned ", 7);
                int marker = pinned && w >= 8 ? 2 : 0;
                if (pad && !strcmp(r->value[PROMPT], "focused")) marker_text(p, x, y, 1, ACCENT, "●");
                int space = access_marker(p, r, x + pad, y, w - 2 * pad - marker);
                if (r->activity && space > 0) {
                    static const char *const marks[] = {"", "…", "!", "✓", "×"};
                    static const int colors[] = {0, 13, 10, 11, 8};
                    marker_text(p, x + pad + space - 1, y, 1,
                                p->core->theme.base[colors[r->activity]], marks[r->activity]);
                    space -= 2;
                }
                text(p, x + pad, y, space, active ? p->core->selected_fg : FIELD_TEXT, label(r));
                if (marker) marker_text(p, x + w - pad - 1, y, 1, p->core->theme.tab_pin, "◆");
            }

            box_rect frame = border;
            int inset = MIN(3, (frame.w - 1) / 2);
            frame.x += inset;
            frame.w -= 2 * inset;
            int title = show_title ? MIN(p->grid.ch, frame.h - 1) : 0;
            frame.y += title;
            frame.h = MAX(1, frame.h - title - 3);
            if (p->card_count < OVERVIEW_CARDS)
                p->cards[p->card_count++] = (card){r, area, frame};
        }
    }
}

static void form(picker_ui *p, int x, int y, int w, int bottom)
{
    row *r = p->form;
    char title[256];
    const char *name = r->value[LABEL];
    snprintf(title, sizeof title, "New %.*s",
             picker_title_bytes(name, sizeof title - sizeof "New "), name);
    int fields = p->extra;
    int room = bottom - y;
    int stride = room >= fields * 3 + 2 ? 3 : 2;
    if (room > fields * stride) text(p, x, y++, w, ACCENT, title);
    if (room >= fields * stride + 2) text(p, x, y++, w, MUTED, "Named sessions persist.");
    int visible = MAX(1, (bottom - y) / stride);
    int first = MAX(NAME, p->focus - visible + 1);
    for (int i = first; i <= p->extra && i < first + visible; ++i) {
        entry *e = &p->inputs[i];
        const char *prompt = i == NAME       ? "Session name (optional)"
                             : i == p->extra ? "Additional arguments"
                                             : e->prompt;
        if (bottom - y >= 2) text(p, x, y++, w, MUTED, prompt);
        box_rect box = {x, y, w, 1};
        if (e->type && !strcmp(e->type, "boolean")) {
            e->box = box;
            text(p, x, y, w, i == p->focus ? ACCENT : TEXT, *e->text ? "[x]" : "[ ]");
        } else
            input(p, i, box);
        y += stride - 1;
    }
}

static void toggle_pin(picker_ui *p)
{
    if (p->current->pinned) {
        p->focus = 0;
        p->confirm = CONFIRM_UNPIN;
    } else
        finish(p, "toggle");
}

static void confirm_result(picker_ui *p, n2t_confirm_result result)
{
    if (result == N2T_CONFIRM_NO) {
        p->confirm = CONFIRM_NONE;
        p->focus = SEARCH;
    } else if (result == N2T_CONFIRM_YES && !p->confirm_clipped)
        finish(p, p->confirm == CONFIRM_UNPIN ? "unpin" : "stop");
}

static int confirm_modal(picker_ui *p, n2t_ui *ui)
{
    char title[512], question[640];
    bool unpin = p->confirm == CONFIRM_UNPIN;
    const char *name = p->current->value[LABEL];
    int w = p->width * ui->cw, h = p->height * ui->ch;
    n2t_ui_begin(ui, &p->draw, w, h);
    if (!unpin) {
        const char *host = p->origin.kind == N2T_ORIGIN_UNKNOWN ? "" : p->origin.label;
        const char *key = p->current->value[KEY];
        size_t room = sizeof title - sizeof "Stop # on ?";
        int n = picker_title_bytes(key, room);
        snprintf(title, sizeof title, "Stop #%.*s%s%.*s?", n, key, *host ? " on " : "",
                 picker_title_bytes(host, room - n), host);
        int cols = MAX(0, (int)((w - 16) / ui->cw));
        bool shorten = n2t_utf8_width(name, strlen(name)) > cols;
        int len = n2t_utf8_fit(name, picker_title_bytes(name, 512), MAX(0, cols - shorten));
        snprintf(question, sizeof question, "%.*s%s\nAll viewers will disconnect.\nUnsaved work may be lost.",
                 len, name, shorten ? "…" : "");
    } else {
        char suffix[24];
        snprintf(suffix, sizeof suffix, " (#%u)?", p->current->session);
        int cols = (w - 16) / ui->cw - 6 - (int)strlen(suffix);
        bool shorten = n2t_utf8_width(name, strlen(name)) > cols;
        int len = n2t_utf8_fit(name, picker_title_bytes(name, 512), MAX(0, cols - shorten));
        snprintf(question, sizeof question, "Unpin %.*s%s%s\nWithout viewers, it can expire.",
                 len, name, shorten ? "…" : "", suffix);
    }
    n2t_confirm_result result = n2t_ui_confirm_modal(ui, unpin ? "Unpin session" : title,
                                                      question, p->focus);
    int rc = n2t_ui_end(ui);
    p->confirm_clipped = !ui->modal;
    if (!rc) confirm_result(p, result);
    return rc;
}

void picker_confirm_pointer(picker_ui *p, n2t_ui *ui, const n2t_pointer_event *event,
                            uint64_t prompt_frame, uint64_t presented)
{
    if (!prompt_frame || presented < prompt_frame) return;
    p->clicked_key = NULL;
    n2t_ui_feed_pointer(ui, event);
    p->error = confirm_modal(p, ui);
}

static int touch_row(picker_ui *p, int y, const char *keys, const char **labels)
{
    size_t count = strlen(keys);
    uint32_t fg = n2t_badge_fg(FIELD_TEXT, FIELD);
    for (size_t i = 0; i < count; i++) {
        int x = i * p->width / count, end = (i + 1) * p->width / count;
        const char *s = labels[i];
        int pad = MAX(0, (end - x - n2t_utf8_width(s, strlen(s))) / 2);
        box_rect b = picker_pixels(p, (box_rect){x, y - 1, end - x, 1});
        p->buttons[p->button_count].box = b;
        p->buttons[p->button_count++].key = keys[i];
        if (!p->error) p->error = n2t_grid_fill(&p->draw, b.x, b.y, b.w - 1, b.h - 1, FIELD);
        marker_text(p, x + pad, y - 1, end - x - pad, fg, s);
    }
    return y - 1;
}

int picker_layout(picker_ui *p, int cols, int rows)
{
    if (cols != p->width || rows != p->height) p->pair_pressed = false;
    p->pair_button = (box_rect){0};
    p->width = cols;
    p->height = rows;
    int pad = cols >= 16;
    int top = rows >= 10;
    int width = cols - 2 * pad;
    int bottom = rows - (rows >= 4);
    p->list = (box_rect){0};
    p->button_count = 0;
    p->card_count = 0;
    for (int i = 0; i <= p->extra; ++i) p->inputs[i].box = (box_rect){0};
    n2t_draw_builder_reset(&p->draw);
    p->error = n2t_draw_builder_clear(&p->draw, &(n2t_draw_clear){BG});
    const char *hint;
    int hint_offset = 0;
    p->confirm_clipped = !cols || !rows;
    if (p->confirm_clipped) return p->error;
    if (p->touch && p->groups && !p->confirm && cols >= 24 && rows >= 7) {
        int y = rows;
        if (p->renaming || p->searching) {
            y = touch_row(p, y, "\r\033", (const char *[]){p->renaming ? "Save" : "Open", "Cancel"});
        } else {
            y = touch_row(p, y, "hkjl\r\033", (const char *[]){"←", "↑", "↓", "→", "Open", "Back"});
            row *r = p->current;
            if (r && !p->read_only && !r->spectator && !*r->value[CHOOSER]) {
                y = touch_row(p, y, "rpdx",
                              (const char *[]){"Rename", r->pinned ? "Unpin" : "Pin", "Detach", "Stop"});
                if (!p->attention_only && rows >= 10)
                    y = touch_row(p, y, "HKJL",
                                  (const char *[]){"Move ←", "Move ↑", "Move ↓", "Move →"});
            }
        }
        bottom = y - 1;
    }
    if (p->renaming) {
        int y = MAX(0, (bottom - 3) / 2);
        text(p, pad, y, width, ACCENT, "Rename session");
        text(p, pad, y + 1, width, TEXT, label(p->current));
        input(p, NAME, (box_rect){pad, y + 2, width, 1});
        hint = "Enter Save   Esc Cancel";
    } else if (p->confirm) {
        n2t_ui ui;
        n2t_ui_init(&ui, &p->core->theme, p->grid.cw, p->grid.ch);
        return confirm_modal(p, &ui);
    } else if (p->form) {
        form(p, pad, top, width, bottom);
        hint = "Enter Start  Tab Next  Esc Back";
    } else {
        const char *prompt = p->searching ? "search:" : "/ Search";
        int label_cols = n2t_utf8_width(prompt, strlen(prompt)) + 1;
        p->list = (box_rect){pad, top + 1, width, bottom - top - 1};
        int search_width = width;
        if (p->groups) {
            if (p->tree)
                tree_rows(p);
            else
                overview_rows(p);
            char status[128];
            size_t group = p->current ? p->current->group + 1 : 0;
            char total[48];
            if (p->hits == p->count)
                snprintf(total, sizeof total, "%zu", p->count);
            else
                snprintf(total, sizeof total, "%zu/%zu", p->hits, p->count);
            snprintf(status, sizeof status, "%sSession %zu/%zu%s   %s %s", group > 1 ? "↑ " : "",
                     group, p->group_count, group < p->group_count ? " ↓" : "", total,
                     p->count == 1 ? "tab" : "tabs");
            if (width > n2t_utf8_width(status, strlen(status)) + 4)
                search_width = right_label(p, pad, top, width, TEXT, status);
            else
                search_width = right_label(p, pad, top, width, TEXT, total);
            if (p->overview && !p->message && (!p->searching || p->attention_only)) {
                const char *toggle = p->searching       ? "Attention only"
                                     : p->attention_only ? "a Attention [on]"
                                                         : "a Attention";
                int len = MIN(width, (int)strlen(toggle));
                text(p, pad, bottom, len, p->attention_only ? ACCENT : MUTED, toggle);
                hint_offset = len + 2;
            }
            if (p->read_only)
                hint = "Arrows / hjkl Move   Enter Open   Esc Close";
            else if (p->attention_only)
                hint = "hjkl Focus   r Rename   p ◆ Pin   d Detach   x Stop";
            else
                hint = "hjkl Focus  Shift+hjkl Move  r Rename  p ◆ Pin  d Detach  x Stop";
            if (n2t_utf8_width(hint, strlen(hint)) > width - hint_offset)
                hint = "Enter Open   Esc Close";
        } else {
            list_rows(p);
            const char pair[] = " F6 Pair phone ";
            int len = sizeof pair - 1;
            if (p->can_pair && !p->read_only && width >= len + 4) {
                p->pair_button = (box_rect){pad + width - len, top, len, 1};
                draw_badge(p, p->pair_button, p->pair_pressed ? SELECT : ACCENT, pair);
                search_width -= len + 1;
            }
            if (p->current && p->current->app)
                hint = "Enter Launch   Backspace Configure   ↑/↓ or Ctrl+P/N Move   Esc Close";
            else if (p->folders || p->read_only || (p->current && *p->current->value[CHOOSER]))
                hint = "Enter Open   ↑/↓ or Ctrl+P/N Move   Esc Close";
            else
                hint = "Enter Open   ↑/↓ or Ctrl+P/N Move   Ctrl+Shift+P Pin   ^Del Stop";
        }
        if (search_width <= label_cols + 2) label_cols = 0;
        text(p, pad, top, label_cols, TEXT, prompt);
        input(p, SEARCH, (box_rect){pad + label_cols, top, search_width - label_cols, 1});
        if (p->searching && (p->groups || *p->inputs[SEARCH].text))
            hint = "Esc Clear search   ↑/↓ Move   Enter Select";
        if (!p->hits)
            hint = p->searching ? "No matches   Esc Clear search"
                   : p->attention_only ? "No tabs need attention" : "No matches";
        if (p->offline && *p->offline) hint = p->offline;
    }
    if (!p->button_count || p->message || !p->hits)
        text(p, pad + hint_offset, bottom, width - hint_offset, MUTED, p->message ? p->message : hint);
    return p->error;
}

static void edit(picker_ui *p, unsigned key, bool ctrl, const char *insert)
{
    entry *e = &p->inputs[p->focus];
    if (e->type && !strcmp(e->type, "boolean")) {
        if (key == 44) e->text[0] = *e->text ? 0 : '1';
        return;
    }
    char *s = e->text;
    size_t len = strlen(s), start = e->cursor, end = start;
    if (key == 80 || key == 42)
        start = n2t_utf8_prev(s, start);
    else if (key == 79 || key == 76)
        end += n2t_utf8_next(s + end, len - end, NULL);
    if (key == 74 || (ctrl && key == 4))
        e->cursor = 0;
    else if (key == 77 || (ctrl && key == 8))
        e->cursor = len;
    else if (key == 80)
        e->cursor = start;
    else if (key == 79)
        e->cursor = end;
    else {
        if (ctrl && key == 24) {
            start = 0;
            end = len;
        }
        if (ctrl && key == 26) {
            start = 0;
            bool space = true;
            for (size_t i = 0; i < end; i += n2t_utf8_next(s + i, end - i, NULL)) {
                if (space && s[i] != ' ') start = i;
                space = s[i] == ' ';
            }
        }
        size_t n = strcspn(insert, "\r\n\t");
        if (!n && start == end) return;
        if (len - (end - start) + n > (p->focus == SEARCH ? 1024 : sizeof e->text - 1)) {
            p->message = "Input too long";
            return;
        }
        if (!n2t_utf8_valid(insert, n)) {
            p->message = "Invalid UTF-8";
            return;
        }
        for (size_t i = 0; i < n; ++i)
            if ((unsigned char)insert[i] < 32 || insert[i] == 127) return;
        memmove(s + start + n, s + end, len - end + 1);
        memcpy(s + start, insert, n);
        len = len - (end - start) + n;
        e->scroll = e->cursor = 0;
        while (e->cursor < start + n)
            e->cursor += n2t_utf8_next(s + e->cursor, len - e->cursor, NULL);
        if (p->focus == SEARCH) {
            filter_rows(p);
        }
    }
}

void picker_key(picker_ui *p, n2t_key_event k)
{
    if (k.action == N2T_KEY_ACTION_RELEASE || p->done) return;
    p->pair_pressed = false;
    unsigned key = k.hid_usage;
    bool repeat = k.action == N2T_KEY_ACTION_REPEAT;
    bool escape = key == 41, enter = key == 40 || key == 88;
    bool shift = k.modifiers & N2T_MODIFIER_SHIFT;
    bool ctrl = k.modifiers & N2T_MODIFIER_CTRL;
    if ((escape || enter) && repeat) return;
    if (key == 62 && p->form) return;
    bool down = key == 81 || (ctrl && (key == 13 || key == 17));
    bool up = key == 82 || (ctrl && (key == 14 || key == 19));
    if (p->renaming) {
        if (escape) {
            p->renaming = false;
            p->focus = SEARCH;
        } else if (enter) {
            if (*p->inputs[NAME].text) finish(p, "rename");
        } else
            edit(p, key, ctrl, "");
        return;
    }
    if (p->confirm) {
        if (repeat) return;
        bool yes = p->focus;
        n2t_confirm_result result = n2t_ui_confirm_key(key, k.modifiers, &yes);
        if (result == N2T_CONFIRM_CHANGED) p->focus = yes;
        else confirm_result(p, result);
        return;
    }
    p->message = NULL;
    if (escape || (ctrl && key == 9)) {
        if (p->form) {
            p->form = NULL;
            p->focus = SEARCH;
            p->inputs[NAME] = (entry){0};
        } else if (escape && p->searching && (p->groups || *p->inputs[SEARCH].text)) {
            p->searching = !p->groups;
            if (*p->inputs[SEARCH].text) {
                p->inputs[SEARCH] = (entry){0};
                filter_rows(p);
            }
        } else if (escape) {
            p->done = true;
        }
        if (key == 9) p->searching = true;
    } else if (key == 62 && !repeat) {
        if (!p->folders) finish(p, "refresh");
    } else if (key == 63 && !k.modifiers && k.action == N2T_KEY_ACTION_PRESS && !p->form &&
               p->can_pair) {
        finish(p, "pair");
    } else if (ctrl && (key == 76 || (key == 19 && shift))) {
        if (!p->guard_frame && !p->folders && !p->form && p->current && !p->current->app &&
            !repeat && !p->read_only && !*p->current->value[CHOOSER]) {
            if (key == 19)
                toggle_pin(p);
            else {
                p->focus = 0;
                p->confirm = CONFIRM_STOP;
            }
        }
    } else if (enter) {
        if (!repeat && p->current) {
            const char *schema = p->current->value[PROMPT];
            if (!p->form && p->current->app && (*schema == '!' || strstr(schema, "\n!")))
                accept_row(p);
            else
                finish(p, "accept");
        }
    } else if (key == 42 && !*p->inputs[SEARCH].text && !p->form && !repeat && p->current &&
               p->current->app) {
        accept_row(p);
    } else if (p->form && (key == 43 || up || down)) {
        p->focus += up || (key == 43 && shift) ? -1 : 1;
        if (p->focus < NAME) p->focus = p->extra;
        if (p->focus > p->extra) p->focus = NAME;
    } else if (p->overview && !p->searching && (key == 80 || key == 79)) {
        move_overview(p, key == 80 ? -1 : 1, 0);
    } else if (p->focus == SEARCH && (down || up)) {
        int step = down ? 1 : -1;
        if (p->overview)
            move_overview(p, 0, step);
        else
            move(p, step);
    } else if (p->focus == SEARCH && (key == 75 || key == 78)) {
        int step = key == 75 ? -1 : 1;
        if (p->overview)
            move_overview(p, 0, step);
        else
            move(p, step * MAX(1, p->list.h));
    } else if (!p->form && !p->searching) {
        return;
    } else {
        edit(p, key, ctrl, "");
    }
}

bool picker_pair_pointer(picker_ui *p, const n2t_pointer_event *event)
{
    box_rect b = picker_pixels(p, p->pair_button);
    bool hit = p->can_pair && !p->read_only && !event->modifiers &&
               event->x >= b.x && event->x < b.x + b.w && event->y >= b.y && event->y < b.y + b.h;
    if (hit && event->action == N2T_POINTER_ACTION_PRESS && event->button == 1) {
        p->clicked_key = NULL;
        p->pair_pressed = true;
        return true;
    }
    if (!p->pair_pressed || (hit && event->action == N2T_POINTER_ACTION_MOVE)) return false;
    p->pair_pressed = false;
    if (hit && event->action == N2T_POINTER_ACTION_RELEASE && event->button == 1)
        finish(p, "pair");
    return true;
}

static void click_row(picker_ui *p, row *r)
{
    picker_select(p, r);
    /* Remote keys include host, session and launch UUID. Local UUIDs are separate. */
    p->clicked_key = r->value[KEY];
    memcpy(p->clicked_uuid, r->uuid, sizeof r->uuid);
}

void picker_click(picker_ui *p, float x, float y, bool twice)
{
    bool repeat = twice && p->clicked_key && p->current &&
                  !strcmp(p->clicked_key, p->current->value[KEY]) &&
                  !memcmp(p->clicked_uuid, p->current->uuid, sizeof p->clicked_uuid);
    p->clicked_key = NULL;
    if (p->renaming || !isfinite(x) || !isfinite(y) || x < 0 || y < 0 ||
        x >= (float)p->width * p->grid.cw || y >= (float)p->height * p->grid.ch)
        return;
    if (p->confirm) return;
    int col_index = x / p->grid.cw, line_index = y / p->grid.ch;
    /* The first click can move another card under the pointer. */
    if (p->overview && repeat) {
        accept_row(p);
        return;
    }
    if (!p->form && inside(col_index, line_index, &p->list)) {
        if (p->overview) {
            for (size_t i = 0; i < p->card_count; ++i) {
                if (!inside(col_index, line_index, &p->cards[i].box)) continue;
                click_row(p, p->cards[i].member);
                break;
            }
        } else {
            size_t line = p->first + line_index - p->list.y;
            if (p->tree) {
                for (size_t g = 0; g < p->group_count && line >= p->groups[g]; g++) {
                    if (line == p->groups[g]) return;
                    line--;
                }
            }
            if (line < p->hits) {
                if (repeat && p->matches[line] == p->current)
                    accept_row(p);
                else
                    click_row(p, p->matches[line]);
            }
        }
        return;
    }
    for (int i = p->form ? NAME : SEARCH; i <= (p->form ? p->extra : SEARCH); ++i) {
        entry *e = &p->inputs[i];
        if (!inside(col_index, line_index, &e->box)) continue;
        p->focus = i;
        if (e->type && !strcmp(e->type, "boolean")) e->text[0] = *e->text ? 0 : '1';
        if (i == SEARCH) p->searching = true;
        float col = x / p->grid.cw - e->box.x;
        size_t len = strlen(e->text);
        e->cursor = e->scroll;
        while (e->cursor < len) {
            int cells;
            size_t n = n2t_utf8_next(e->text + e->cursor, len - e->cursor, &cells);
            if (col < cells * 0.5f) break;
            col -= cells;
            e->cursor += n;
        }
    }
}

static void overview_key(picker_ui *p, unsigned key)
{
    row *r = p->current;
    n2t_command action = n2t_lookup(overview_keys, key);
    if (action == CMD_SEARCH) {
        p->searching = true;
        return;
    }
    if (action == CMD_ATTENTION && p->overview) {
        p->message = NULL;
        p->attention_only = !p->attention_only;
        picker_rematch(p);
        return;
    }
    if (!r) return;
    switch (action) {
    case CMD_LEFT:
        move_overview(p, -1, 0);
        return;
    case CMD_RIGHT:
        move_overview(p, 1, 0);
        return;
    case CMD_UP:
        move_overview(p, 0, -1);
        return;
    case CMD_DOWN:
        move_overview(p, 0, 1);
        return;
    case CMD_FIRST:
        picker_select(p, p->matches[p->groups[r->group]]);
        return;
    case CMD_LAST:
        picker_select(p, p->matches[p->groups[r->group + 1] - 1]);
        return;
    default:
        break;
    }
    bool moving = action >= CMD_MOVE_LEFT && action <= CMD_MOVE_RIGHT;
    if (p->guard_frame || p->read_only || (p->attention_only && moving) ||
        (*r->value[CHOOSER] && !moving))
        return;
    switch (action) {
    case CMD_RENAME:
        p->renaming = true;
        p->focus = NAME;
        p->inputs[NAME] = (entry){0};
        break;
    case CMD_STOP:
        p->focus = 0;
        p->confirm = CONFIRM_STOP;
        break;
    case CMD_PIN:
        toggle_pin(p);
        break;
    case CMD_DETACH_TAB:
        finish(p, "detach");
        break;
    case CMD_MOVE_LEFT:
        finish(p, "left");
        break;
    case CMD_MOVE_RIGHT:
        finish(p, "right");
        break;
    case CMD_MOVE_UP:
        finish(p, "up");
        break;
    case CMD_MOVE_DOWN:
        finish(p, "down");
        break;
    default:
        break;
    }
}

void picker_text(picker_ui *p, n2t_string text)
{
    if (!text.len || text.len > 4096 || memchr(text.data, 0, text.len) || p->done) return;
    char s[4097];
    memcpy(s, text.data, text.len);
    s[text.len] = 0;
    if (p->confirm) {
        if (!strcasecmp(s, "n")) confirm_result(p, N2T_CONFIRM_NO);
        if (!strcasecmp(s, "y")) confirm_result(p, N2T_CONFIRM_YES);
    } else if (p->renaming || p->form || p->searching) {
        edit(p, 0, false, s);
    } else if (s[0] && !s[1]) {
        if (p->groups)
            overview_key(p, *s);
        else if (*s == '/')
            p->searching = true;
        else if (*s == 'j' || *s == 'k')
            move(p, *s == 'j' ? 1 : -1);
    }
}
void picker_scroll(picker_ui *p, float dy)
{
    if (!p->renaming && !p->confirm && !p->form && dy) {
        int step = dy > 0 ? -1 : 1;
        if (p->overview)
            move_overview(p, 0, step);
        else
            move(p, step);
    }
}

static int init_index(picker_ui *p)
{
    if (p->count && !(p->matches = calloc(p->count, sizeof(row *)))) return -ENOMEM;
    if ((p->overview || p->tree) && !(p->groups = calloc(p->count + 1, sizeof(size_t))))
        return -ENOMEM;
    return picker_index(p);
}

int picker_init(picker_ui *p, FILE *input)
{
    if ((p->overview || p->tree) && !p->origin.label[0])
        p->origin = n2t_origin_parse(getenv("N2T_DESKTOP_ORIGIN"), p->read_only);
    p->extra = PATH;
    p->inputs = calloc(PATH + 1, sizeof(entry));
    if (!p->inputs) return -ENOMEM;
    int rc = input ? read_rows(p, input) : 0;
    if (!rc && p->offline) {
        for (size_t i = 0; i < p->count; ++i) {
            row *r = p->rows + i;
            if (r->app) continue;
            r->caption = malloc(sizeof "[local] " + strlen(r->value[LABEL]));
            if (!r->caption) return -ENOMEM;
            sprintf(r->caption, "[local] %s", r->value[LABEL]);
        }
    }
    if (!rc) rc = init_index(p);
    if (!rc) rc = n2t_draw_builder_init(&p->draw);
    if (rc) return rc;
    p->searching = !p->groups;
    filter_rows(p);
    if (p->groups) {
        for (size_t i = 0; i < p->hits; ++i) {
            if (!*p->matches[i]->value[PROMPT]) continue;
            picker_select(p, p->matches[i]);
            if (strcmp(p->current->value[PROMPT], "focused"))
                p->message = p->current->value[PROMPT];
            break;
        }
    }
    return 0;
}

static void free_rows(picker_ui *p, size_t first)
{
    n2t_picker_destroy(p->core);
    for (size_t i = first; i < p->count; ++i) {
        row *r = p->rows + i;
        for (int j = 0; j < COLUMNS; ++j) free(r->value[j]);
        for (size_t j = 0; j < r->fields; j++) free(r->options[j]);
        free(r->options);
        free(r->caption);
    }
    free(p->groups);
    free(p->matches);
    free(p->rows);
}

int picker_merge(picker_ui *p, FILE *input)
{
    size_t selected = p->current ? (size_t)(p->current - p->rows) : SIZE_MAX;
    size_t form = p->form ? (size_t)(p->form - p->rows) : SIZE_MAX;
    /* Borrow existing row contents until the replacement index and matches are ready. */
    picker_ui next = *p;
    next.core = NULL;
    next.matches = NULL;
    next.groups = NULL;
    next.rows = p->capacity ? malloc(p->capacity * sizeof(row)) : NULL;
    if (p->capacity && !next.rows) return -ENOMEM;
    if (p->count) memcpy(next.rows, p->rows, p->count * sizeof(row));
    int rc = read_rows(&next, input);
    if (!rc) rc = init_index(&next);
    if (!rc) rc = match_rows(&next);
    if (rc) {
        free_rows(&next, p->count);
        return rc;
    }
    next.current = selected == SIZE_MAX ? NULL : next.rows + selected;
    next.form = form == SIZE_MAX ? NULL : next.rows + form;
    free_rows(p, p->count);
    *p = next;
    reselect(p);
    return 0;
}

void picker_free(picker_ui *p)
{
    n2t_draw_builder_free(&p->draw);
    free_rows(p, 0);
    free(p->inputs);
    free(p->schema);
}

int picker_move_tab(picker_ui *p, const char *action)
{
    if (p->read_only || !p->groups || !p->current || p->searching) return -EACCES;
    row *r = p->current;
    size_t i = r->match, g = r->group;
    bool horizontal = !strcmp(action, "left") || !strcmp(action, "right");
    size_t target;
    if (horizontal) {
        target = i + (!strcmp(action, "left") ? -1 : 1);
        if (target < p->groups[g] || target >= p->groups[g + 1]) return 0;
    } else {
        size_t next = g + (!strcmp(action, "up") ? -1 : 1);
        if (next >= p->group_count) return 0;
        target = MIN(p->groups[next] + i - p->groups[g], p->groups[next + 1] - 1);
        char *group = strdup(p->matches[target]->value[GROUP]);
        if (!group) return -ENOMEM;
        free(r->value[GROUP]);
        r->value[GROUP] = group;
    }
    /* Grouped matches omit application rows. */
    i = r - p->rows;
    target = p->matches[target] - p->rows;
    row moving = *r;
    if (target < i)
        memmove(p->rows + target + 1, p->rows + target, (i - target) * sizeof(row));
    else
        memmove(r, r + 1, (target - i) * sizeof(row));
    p->rows[target] = moving;
    int rc = picker_index(p);
    if (rc) return rc;
    picker_match(p);
    picker_select(p, p->rows + target);
    return 0;
}
