#undef NDEBUG
#ifndef N2T_PICKER_INTEGRATION
#include "../plugins/picker/catalog.c"
#include "../plugins/picker/remote.c"
#include "../plugins/picker/desktop.c"
#include "../plugins/tabs/tabs_core.c"
#include "n2t_sandbox.h"
#include "platform_internal.h"
#include <sys/wait.h>
#include <unistd.h>
#endif
#include "../plugins/picker/picker_ui.h"
#include "../plugins/picker/picker_core.h"
#include "../gui/n2t_theme.h"
#include "n2t_ui.h"
#include <assert.h>
#include "badge.h"
#include <stdbool.h>
#include <stdio.h>
#include <string.h>

static const char *paths[] = {"/home/hugo/code/app", "/home/hugo/uni/app", "/home/hugo/code/n2t",
                              "/home/hugo/Documents/notes"};

static n2t_picker *fixture(void)
{
    n2t_picker *p = n2t_picker_create("Choose");
    assert(p);
    for (size_t i = 0; i < 4; ++i)
        assert(!n2t_picker_add(p, paths[i], i == 1 ? "university" : NULL));
    return p;
}

static n2t_picker_action key(n2t_picker *p, unsigned code, unsigned mods)
{
    return n2t_picker_handle_key(p, &(n2t_key_event){code, mods, N2T_KEY_ACTION_PRESS});
}

static void type(n2t_picker *p, const char *s)
{
    if (!n2t_picker_searching(p))
        assert(n2t_picker_handle_text(p, (n2t_string){"/", 1}) == N2T_PICKER_REDRAW);
    assert(n2t_picker_handle_text(p, (n2t_string){s, strlen(s)}) == N2T_PICKER_REDRAW);
}

#define CTRL N2T_MODIFIER_CTRL

static void ranking(void)
{
    n2t_picker *p = fixture();
    assert(!n2t_picker_add(p, "/a/p/p", NULL));
    type(p, "app");
    assert(n2t_picker_count(p) == 3);
    const n2t_picker_match *m = n2t_picker_selected(p);
    assert(m->index == 1 && !strcmp(m->label, paths[1]));
    assert(!strcmp(m->subtitle, "university"));
    assert(m->end == strlen(paths[1]) && m->start == m->end - 3);
    assert(n2t_picker_at(p, 1)->index == 0);
    assert(n2t_picker_at(p, 1)->score > n2t_picker_at(p, 2)->score);
    assert(!n2t_picker_at(p, 3));
    key(p, 24, CTRL);
    type(p, "cd/app");
    assert(n2t_picker_count(p) == 1 && !strcmp(n2t_picker_selected(p)->label, paths[0]));
    key(p, 24, CTRL);
    type(p, "uni/app");
    assert(n2t_picker_count(p) == 1 && n2t_picker_selected(p)->index == 1);
    key(p, 24, CTRL);
    assert(!n2t_picker_add(p, paths[1], "duplicate"));
    type(p, "uniapp");
    assert(n2t_picker_count(p) == 2 && n2t_picker_at(p, 0)->index == 1);
    assert(n2t_picker_at(p, 1)->index == 5 && !strcmp(n2t_picker_at(p, 1)->subtitle, "duplicate"));
    key(p, 24, CTRL);
    for (size_t i = 0; i < 6; ++i)
        assert(n2t_picker_at(p, i)->index == i);
    n2t_picker_destroy(p);
}

static void editing(void)
{
    n2t_picker *p = fixture();
    assert(!n2t_picker_searching(p));
    assert(n2t_picker_handle_text(p, (n2t_string){"x", 1}) == N2T_PICKER_NONE);
    assert(n2t_picker_handle_text(p, (n2t_string){"j", 1}) == N2T_PICKER_REDRAW);
    assert(n2t_picker_selection(p) == 1 && !*n2t_picker_query(p));
    type(p, "j");
    type(p, "k");
    type(p, "/");
    assert(!strcmp(n2t_picker_query(p), "jk/"));
    assert(key(p, 41, 0) == N2T_PICKER_REDRAW);
    assert(!n2t_picker_searching(p) && !*n2t_picker_query(p));
    assert(n2t_picker_handle_key(p, &(n2t_key_event){41, 0, N2T_KEY_ACTION_REPEAT}) ==
           N2T_PICKER_NONE);
    assert(key(p, 41, 0) == N2T_PICKER_CANCEL);
    assert(!n2t_picker_add(p, "à©", NULL));
    type(p, "é");
    assert(!n2t_picker_count(p));
    n2t_picker_destroy(p);
    p = fixture();
    type(p, "α🍊");
    assert(!n2t_picker_selected(p) && key(p, 40, CTRL) == N2T_PICKER_NONE);
    key(p, 80, 0);
    type(p, "é");
    assert(!strcmp(n2t_picker_query(p), "αé🍊"));
    key(p, 42, 0);
    assert(!strcmp(n2t_picker_query(p), "α🍊"));
    key(p, 79, 0);
    key(p, 42, 0);
    assert(!strcmp(n2t_picker_query(p), "α"));
    key(p, 74, 0);
    assert(key(p, 42, 0) == N2T_PICKER_NONE);
    key(p, 76, 0);
    assert(!*n2t_picker_query(p));
    type(p, "e\u0301👩‍💻x");
    key(p, 80, 0);
    key(p, 42, 0);
    assert(!strcmp(n2t_picker_query(p), "e\u0301x"));
    key(p, 74, 0);
    key(p, 79, 0);
    key(p, 76, 0);
    assert(!strcmp(n2t_picker_query(p), "e\u0301"));
    key(p, 42, 0);
    assert(!*n2t_picker_query(p));
    type(p, "👩💻");
    key(p, 80, 0);
    type(p, "\u200d");
    key(p, 42, 0);
    assert(!*n2t_picker_query(p));
    type(p, "hello 世界  ");
    key(p, 26, CTRL);
    assert(!strcmp(n2t_picker_query(p), "hello "));
    key(p, 24, CTRL);
    assert(!*n2t_picker_query(p) && n2t_picker_count(p) == 4);
    assert(n2t_picker_handle_text(p, (n2t_string){"\xf0\x80", 2}) == N2T_PICKER_NONE);
    assert(n2t_picker_insert_text(p, (n2t_string){"a\0b", 3}) == N2T_PICKER_NONE);
    assert(n2t_picker_insert_text(p, (n2t_string){"a界", 3}) == N2T_PICKER_NONE);
    assert(!*n2t_picker_query(p));
    char full[1025];
    memset(full, 'x', sizeof full - 1);
    full[1024] = 0;
    type(p, full);
    assert(n2t_picker_handle_text(p, (n2t_string){"a", 1}) == N2T_PICKER_NONE);
    assert(!strcmp(n2t_picker_query(p), full));
    n2t_picker_destroy(p);
}

static void navigation(void)
{
    n2t_picker *p = fixture();
    n2t_picker_resize(p, 400, 60, 10, 20);
    assert(key(p, 82, 0) == N2T_PICKER_REDRAW && n2t_picker_selection(p) == 3);
    assert(n2t_picker_offset(p) == 2);
    key(p, 81, 0);
    assert(!n2t_picker_selection(p) && !n2t_picker_offset(p));
    key(p, 17, CTRL);
    assert(n2t_picker_selection(p) == 1);
    key(p, 13, CTRL);
    assert(n2t_picker_selection(p) == 2 && n2t_picker_offset(p) == 1);
    key(p, 19, CTRL);
    assert(n2t_picker_selection(p) == 1);
    key(p, 14, CTRL);
    assert(!n2t_picker_selection(p));
    key(p, 78, 0);
    assert(n2t_picker_selection(p) == 2);
    key(p, 78, 0);
    assert(n2t_picker_selection(p) == 3);
    key(p, 75, 0);
    assert(n2t_picker_selection(p) == 1);
    n2t_picker_handle_scroll(p, &(n2t_scroll_event){.dy = -20});
    assert(n2t_picker_selection(p) == 3);
    n2t_picker_handle_scroll(p, &(n2t_scroll_event){.dy = 0.25f});
    assert(n2t_picker_selection(p) == 2);
    n2t_picker_handle_scroll(p, &(n2t_scroll_event){.dy = 99});
    assert(!n2t_picker_selection(p));
    n2t_pointer_event click = {.x = 10, .y = 45, .button = 1, .action = N2T_POINTER_ACTION_PRESS};
    assert(n2t_picker_handle_pointer(p, &click) == N2T_PICKER_REDRAW);
    assert(n2t_picker_selection(p) == 1);
    assert(n2t_picker_handle_pointer(p, &click) == N2T_PICKER_ACCEPT);
    click.y = 19;
    assert(n2t_picker_handle_pointer(p, &click) == N2T_PICKER_NONE);
    assert(key(p, 40, 0) == N2T_PICKER_ACCEPT);
    assert(key(p, 40, CTRL) == N2T_PICKER_ACCEPT_ALT);
    assert(key(p, 40, N2T_MODIFIER_ALT) == N2T_PICKER_ACCEPT_ALT);
    assert(key(p, 18, CTRL) == N2T_PICKER_ACCEPT_ALT);
    assert(key(p, 41, 0) == N2T_PICKER_CANCEL && key(p, 6, CTRL) == N2T_PICKER_CANCEL);
    assert(n2t_picker_handle_key(p, &(n2t_key_event){40, 0, N2T_KEY_ACTION_RELEASE}) ==
           N2T_PICKER_NONE);
    type(p, "zzz");
    assert(!n2t_picker_offset(p) && !n2t_picker_selection(p));
    assert(key(p, 82, 0) == N2T_PICKER_NONE && key(p, 40, 0) == N2T_PICKER_NONE);
    n2t_picker_destroy(p);
}

static const char *preview(void *ctx, const n2t_picker_match *m)
{
    assert(m->index == 1);
    ++*(int *)ctx;
    return "Preview\nSecond line";
}

static bool equals(n2t_string s, const char *value)
{
    return s.len == strlen(value) && !memcmp(s.data, value, s.len);
}

static void picker_colors(void)
{
    assert(!setenv("N2T_THEME", "bg=111111ff,fg=222222ff,selection=333333ff", 1));
    assert(!setenv("N2T_PICKER_COLORS", "bg=01020344,selected_bg=040506ff,selected_fg=070809ff", 1));
    n2t_picker *p = fixture();
    n2t_draw_builder b;
    n2t_bytes data;
    n2t_draw_iter it;
    assert(!n2t_draw_builder_init(&b) && !n2t_picker_render(p, &b));
    assert(!n2t_draw_builder_finish(&b, &data) && !n2t_draw_iter_init(&it, data.data, data.len));
    n2t_draw_command cmd;
    bool bg = false, selection = false, selected = false, normal = false;
    int rc;
    while ((rc = n2t_draw_iter_next(&it, &cmd)) > 0) {
        if (cmd.header.opcode == N2T_DRAW_CLEAR) bg = cmd.body.clear.color == 0x01020344;
        if (cmd.header.opcode == N2T_DRAW_FILL_RECT) selection |= cmd.body.fill_rect.color == 0x040506ff;
        if (cmd.header.opcode != N2T_DRAW_TEXT_RUN) continue;
        n2t_draw_text_run t = cmd.body.text_run;
        if (equals(t.text, paths[0])) selected = t.color == 0x070809ff;
        if (equals(t.text, paths[1])) normal = t.color == 0x222222ff;
    }
    assert(rc == 0 && !it.remaining && bg && selection && selected && normal);
    n2t_draw_builder_free(&b);
    n2t_picker_destroy(p);
    assert(!unsetenv("N2T_PICKER_COLORS") && !unsetenv("N2T_THEME"));
}

static void rendering(void)
{
    n2t_picker *p = fixture();
    int calls = 0;
    n2t_picker_set_preview(p, preview, &calls);
    n2t_picker_resize(p, 800, 60, 10, 20);
    assert(!n2t_picker_add(p, "/a/p/p", NULL));
    type(p, "app");
    n2t_draw_builder b;
    assert(!n2t_draw_builder_init(&b));
    assert(!n2t_picker_render(p, &b) && calls == 1);
    n2t_bytes data;
    assert(!n2t_draw_builder_finish(&b, &data) && data.len > 4);
    n2t_draw_iter it;
    assert(!n2t_draw_iter_init(&it, data.data, data.len));
    n2t_draw_command cmd;
    int rc, commands = 0;
    bool bg = false, selection = false, counter = false, sub = false, first = false, second = false;
    bool selected_hit = false, other_hit = false, scrollbar = false;
    while ((rc = n2t_draw_iter_next(&it, &cmd)) == 1) {
        ++commands;
        if (cmd.header.opcode == N2T_DRAW_CLEAR) bg = cmd.body.clear.color == N2T_GOGH_BASE00;
        if (cmd.header.opcode == N2T_DRAW_FILL_RECT)
            selection |= cmd.body.fill_rect.color == N2T_GOGH_BASE02;
        if (cmd.header.opcode == N2T_DRAW_FILL_RECT)
            scrollbar |= cmd.body.fill_rect.x == 397 && cmd.body.fill_rect.color == n2t_theme_gogh().border;
        if (cmd.header.opcode != N2T_DRAW_TEXT_RUN) continue;
        n2t_draw_text_run t = cmd.body.text_run;
        assert(t.size == 0 && t.font_id == 0);
        first |= t.x > 400 && equals(t.text, "Preview");
        second |= t.x > 400 && t.y == 40 && equals(t.text, "Second line");
        sub |= equals(t.text, "university");
        counter |= equals(t.text, "3/5");
        selected_hit |= equals(t.text, "app") && t.color == N2T_GOGH_BASE0B;
        other_hit |= equals(t.text, "app") && t.color == N2T_GOGH_BASE09;
    }
    assert(rc == 0 && !it.remaining && commands > 0);
    assert(scrollbar && bg && selection && counter && sub && first && second && selected_hit &&
           other_hit);
    type(p, "zzz");
    n2t_draw_builder_reset(&b);
    assert(!n2t_picker_render(p, &b) && calls == 1);
    assert(!n2t_draw_builder_finish(&b, &data));
    assert(!n2t_draw_iter_init(&it, data.data, data.len));
    while ((rc = n2t_draw_iter_next(&it, &cmd)) == 1) {
    }
    assert(!rc && !it.remaining);
    key(p, 24, CTRL);
    type(p, "cd/app");
    n2t_picker_set_preview(p, NULL, NULL);
    n2t_draw_builder_reset(&b);
    assert(!n2t_picker_render(p, &b));
    assert(!n2t_draw_builder_finish(&b, &data));
    assert(!n2t_draw_iter_init(&it, data.data, data.len));
    char highlights[32] = {0};
    size_t used = 0;
    while ((rc = n2t_draw_iter_next(&it, &cmd)) == 1) {
        if (cmd.header.opcode != N2T_DRAW_TEXT_RUN) continue;
        n2t_draw_text_run t = cmd.body.text_run;
        if (t.color != N2T_GOGH_BASE0B) continue;
        assert(used + t.text.len < sizeof highlights);
        memcpy(highlights + used, t.text.data, t.text.len);
        used += t.text.len;
    }
    assert(!rc && !it.remaining && !strcmp(highlights, "cd/app"));
    key(p, 24, CTRL);
    /* Split at a complete column. Partial bottom rows and the preview are inert. */
    n2t_picker_set_preview(p, preview, &calls);
    n2t_picker_resize(p, 41 * 13 + 5, 3 * 27 + 8, 13, 27);
    n2t_pointer_event click = {.x = 260, .y = 27, .button = 1, .action = N2T_POINTER_ACTION_PRESS};
    assert(n2t_picker_handle_pointer(p, &click) == N2T_PICKER_NONE);
    click.x = 259;
    assert(n2t_picker_handle_pointer(p, &click) == N2T_PICKER_ACCEPT);
    click.y = 81;
    assert(n2t_picker_handle_pointer(p, &click) == N2T_PICKER_NONE);
    n2t_picker_set_preview(p, NULL, NULL);
    n2t_draw_builder_reset(&b);
    assert(!n2t_picker_render(p, &b));
    assert(!n2t_draw_builder_finish(&b, &data));
    assert(!n2t_draw_iter_init(&it, data.data, data.len));
    while ((rc = n2t_draw_iter_next(&it, &cmd)) == 1) {
        if (cmd.header.opcode != N2T_DRAW_TEXT_RUN) continue;
        n2t_draw_text_run t = cmd.body.text_run;
        assert(t.size == 0 && (int)t.x % 13 == 0 && (int)t.y % 27 == 0 && t.y < 81);
    }
    assert(!rc && !it.remaining);
    n2t_draw_builder_free(&b);
    n2t_picker_destroy(p);
}

static void grapheme_rendering(void)
{
    n2t_picker *p = n2t_picker_create("界");
    assert(p && !n2t_picker_add(p, "界e\u0301x", "界z"));
    assert(!n2t_picker_add(p, "界e\u0301xxxx界z", NULL));
    type(p, "界e");
    n2t_picker_resize(p, 100, 60, 10, 20);
    n2t_draw_builder b;
    n2t_bytes data;
    n2t_draw_iter it;
    n2t_draw_command cmd;
    assert(!n2t_draw_builder_init(&b));
    assert(!n2t_picker_render(p, &b));
    assert(!n2t_draw_builder_finish(&b, &data));
    assert(!n2t_draw_iter_init(&it, data.data, data.len));
    bool hit = false, tail = false, sub = false, clipped = false, caret = false;
    int rc;
    while ((rc = n2t_draw_iter_next(&it, &cmd)) == 1) {
        if (cmd.header.opcode == N2T_DRAW_FILL_RECT)
            caret |= cmd.body.fill_rect.color == N2T_GOGH_BASE06 && cmd.body.fill_rect.x == 40;
        if (cmd.header.opcode != N2T_DRAW_TEXT_RUN) continue;
        n2t_draw_text_run t = cmd.body.text_run;
        if (!t.y) continue;
        if (t.x == 10) {
            assert(equals(t.text, "界e\u0301"));
            hit |= t.color == N2T_GOGH_BASE0B;
        } else if (t.x == 70) {
            assert(equals(t.text, "界"));
            sub = true;
        } else {
            assert(t.x == 40);
            tail |= equals(t.text, "x");
            clipped |= equals(t.text, "xxxx");
        }
    }
    assert(!rc && hit && tail && sub && clipped && caret);
    n2t_draw_builder_free(&b);
    n2t_picker_destroy(p);
}

static void press(picker_ui *p, unsigned code, unsigned mods)
{
    picker_key(p, (n2t_key_event){code, mods, N2T_KEY_ACTION_PRESS});
}

static void commit_text(picker_ui *p, const char *s)
{
    picker_text(p, (n2t_string){s, strlen(s)});
}

static void hosted_lists(void)
{
    const char *modes[] = {"all", "running", "folders"};
    for (size_t i = 0; i < 3; i++) {
        n2t_picker_mode mode = n2t_picker_parse_mode(modes[i]);
        assert(mode == PICKER_ALL + i);
        picker_ui p = {
            .running = mode == PICKER_RUNNING, .folders = mode == PICKER_FOLDERS, .grid = {10, 20}};
        if (!p.folders)
            assert(picker_append(
                &p, (const char *[]){"app:edit", "Editor", "edit", "Apps", "edit",
                                     "!file\tDocument\ninteger\tSize\nboolean\tWrap", ""}));
        assert(picker_append(&p, (const char *[]){p.folders ? "/work" : "1", "Wörk", "project",
                                                  "Group", "term", "", ""}));
        assert(!picker_init(&p, NULL) && p.searching);
        assert(p.hits == (i ? 1 : 2));
        commit_text(&p, "WO\u0308RK");
        assert(p.hits == 1 && !strcmp(p.current->value[LABEL], "Wörk"));
        press(&p, 41, 0);
        assert(!p.done && !*p.inputs[SEARCH].text);
        if (!i) {
            press(&p, 42, 0);
            assert(p.form && p.focus == NAME);
            press(&p, 43, N2T_MODIFIER_SHIFT);
            assert(p.focus == p.extra);
            press(&p, 43, 0);
            press(&p, 40, 0);
            assert(!p.done && p.focus == PATH);
            commit_text(&p, "世界👩‍💻");
            press(&p, 62, 0);
            assert(!p.done && p.form && !strcmp(p.inputs[PATH].text, "世界👩‍💻"));
            press(&p, 42, 0);
            assert(!strcmp(p.inputs[PATH].text, "世界"));
            commit_text(&p, "e\u0301");
            press(&p, 43, 0);
            commit_text(&p, "xx");
            press(&p, 40, 0);
            assert(!p.done && p.focus == PATH + 1);
            press(&p, 24, CTRL);
            commit_text(&p, "12");
            press(&p, 43, 0);
            press(&p, 44, 0);
            assert(*p.inputs[p.focus].text);
            assert(!picker_layout(&p, 80, 24));
            n2t_bytes data;
            n2t_draw_iter it;
            n2t_draw_command cmd;
            assert(!n2t_draw_builder_finish(&p.draw, &data));
            assert(!n2t_draw_iter_init(&it, data.data, data.len));
            bool field = false;
            while (n2t_draw_iter_next(&it, &cmd) > 0) {
                if (cmd.header.opcode != N2T_DRAW_CELL_GRID_DELTA) continue;
                char label[sizeof p.origin.label];
                n2t_draw_text_run t = badge_run(&it, cmd.body.cell_grid_delta, p.grid, label);
                if (equals(t.text, "世界e\u0301")) field = t.color == n2t_theme_env().status_fg;
            }
            assert(field);
            press(&p, 41, 0);
            assert(!p.form && !p.done);
            press(&p, 40, 0);
            assert(p.form);
            press(&p, 41, 0);
            press(&p, 41, 0);
            assert(p.done && !p.action);
        } else {
            press(&p, 40, 0);
            assert(p.done && !strcmp(p.action, "accept"));
        }
        picker_free(&p);
    }
}

static void ungrouped_pin(void)
{
    unsigned mods = CTRL | N2T_MODIFIER_SHIFT;
    for (int running = 0; running < 2; ++running) {
        picker_ui p = {.running = running, .grid = {10, 20}};
        assert(picker_append(&p, (const char *[]){"1", "Term", "", "Running", "term", "", ""}));
        assert(!picker_init(&p, NULL) && !p.groups);
        press(&p, 19, mods);
        assert(p.done && !p.confirm && !strcmp(p.action, "toggle"));
        p.done = false;
        p.current->pinned = true;
        press(&p, 19, mods);
        assert(!p.done && p.confirm == CONFIRM_UNPIN);
        press(&p, 41, 0);
        assert(!p.done && !p.confirm);
        p.action = NULL;
        p.read_only = true;
        press(&p, 19, mods);
        assert(!p.done && !p.confirm);
        p.read_only = false;
        press(&p, 19, mods);
        assert(!p.done && p.confirm == CONFIRM_UNPIN && !picker_layout(&p, 80, 24));
        press(&p, 40, 0);
        assert(!p.done && !p.confirm && !p.action);
        press(&p, 19, mods);
        press(&p, 43, 0);
        press(&p, 40, 0);
        assert(p.done && !strcmp(p.action, "unpin"));
        picker_free(&p);
    }
}

static void check_cards(picker_ui *p)
{
    assert(p->card_count <= OVERVIEW_CARDS);
    for (size_t i = 0; i < p->card_count; ++i) {
        box_rect b = p->cards[i].box, f = p->cards[i].frame;
        assert(b.w > 0 && b.x >= p->list.x && b.x + b.w <= p->list.x + p->list.w);
        assert(b.h > 0 && b.y >= p->list.y && b.y + b.h <= p->list.y + p->list.h);
        b = picker_pixels(p, b);
        assert(f.w > 0 && f.x >= b.x && f.x + f.w <= b.x + b.w);
        assert(f.h > 0 && f.y >= b.y && f.y + f.h <= b.y + b.h);
    }
}

static void overview_grid(void)
{
    picker_ui p = {.overview = true, .grid = {10, 20}};
    for (int i = 0; i < 30; ++i) {
        char group[] = {'A' + i / 6, 0};
        assert(picker_append(&p, (const char *[]){"1", "Term", "", group, "", "", ""}));
    }
    assert(!picker_init(&p, NULL));
    picker_select(&p, p.rows);
    assert(!picker_layout(&p, 100, 30) && p.card_count == 4);
    box_rect center = p.cards[0].box;
    assert(center.w == p.list.w / 2 && center.h == p.list.h / 2);
    assert(center.x == p.list.x + (p.list.w - center.w) / 2);
    assert(center.y == p.list.y + (p.list.h - center.h) / 2);
    const char *moves = "lllllhhhhhjjjjkkkk";
    int expected[] = {1, 2, 3, 4, 5, 4, 3, 2, 1, 0, 6, 12, 18, 24, 18, 12, 6, 0};
    for (int i = 0; moves[i]; ++i) {
        picker_text(&p, (n2t_string){moves + i, 1});
        assert(p.current == p.rows + expected[i]);
        assert(!picker_layout(&p, 100, 30));
        check_cards(&p);
        card active = p.cards[p.current->group ? 2 : expected[i] != 0];
        assert(active.member == p.current);
        assert(active.box.x == center.x && active.box.w == center.w);
        assert(active.box.y == center.y && active.box.h == center.h);
    }

    picker_select(&p, p.rows + 14);
    for (int w = 39; w <= 43; ++w)
        for (int h = 13; h <= 17; ++h) {
            assert(!picker_layout(&p, w, h) && p.card_count == 9);
            check_cards(&p);
        }
    assert(!picker_layout(&p, 100, 30) && p.card_count == 9);
    check_cards(&p);
    for (int i = 0; i < 9; ++i) {
        box_rect b = p.cards[i].box;
        assert(p.cards[i].member == p.rows + 7 + i + 3 * (i / 3));
        if (i % 3 == 0) assert(b.x == p.list.x && b.x + b.w == center.x - 1);
        if (i % 3 == 1) assert(b.x == center.x && b.w == center.w);
        if (i % 3 == 2) assert(b.x == center.x + center.w + 1 && b.x + b.w == p.list.x + p.list.w);
        if (i < 3) assert(b.y == p.list.y + 1 && b.y + b.h == center.y - 1);
        else if (i < 6) assert(b.y == center.y && b.h == center.h);
        else assert(b.y == center.y + center.h + 1 && b.y + b.h == p.list.y + p.list.h);
    }
    box_rect other = picker_pixels(&p, p.cards[8].box);
    picker_click(&p, other.x, other.y, false);
    assert(p.current == p.rows + 21 && !p.done);
    assert(!picker_layout(&p, 100, 30));
    picker_click(&p, other.x, other.y, true);
    assert(p.current == p.rows + 21 && p.done && !strcmp(p.action, "accept"));
    assert(!picker_layout(&p, 1, 3) && p.card_count == 1);
    check_cards(&p);
    assert(p.cards[0].member == p.current);
    picker_free(&p);
}

static void check_badges(picker_ui *p, const char *origin, int groups, int markers)
{
    n2t_bytes data;
    n2t_draw_iter it;
    n2t_draw_command cmd;
    assert(!n2t_draw_builder_finish(&p->draw, &data));
    assert(!n2t_draw_iter_init(&it, data.data, data.len));
    uint32_t badge_fg = n2t_theme_env().tab_fg;
    n2t_draw_clip_push clip = {0};
    int prefix_end = 0, pins = 0, focused = 0;
    bool row = false;
    int badges = 0, fills = 0, ro = 0, counters = 0;
    bool local_name = false;
    int right = (p->list.x + p->list.w) * p->grid.cw;
    while (n2t_draw_iter_next(&it, &cmd) > 0) {
        if (cmd.header.opcode == N2T_DRAW_FILL_RECT && cmd.body.fill_rect.color == p->origin.color) {
            n2t_draw_fill_rect b = cmd.body.fill_rect;
            assert(b.x == p->list.x * p->grid.cw && b.w == strlen(origin) * p->grid.cw);
            for (size_t i = 0; i < p->card_count; i++) {
                box_rect f = p->cards[i].frame;
                assert(b.y + (int)b.h <= f.y || b.y >= f.y + f.h);
            }
            fills++;
        }
        if (cmd.header.opcode == N2T_DRAW_CLIP_PUSH) clip = cmd.body.clip_push;
        /* TEXT_RUN uses viewer metrics and can disappear inside a smaller producer clip. */
        assert(cmd.header.opcode != N2T_DRAW_TEXT_RUN);
        if (cmd.header.opcode != N2T_DRAW_CELL_GRID_DELTA) continue;
        char label[sizeof p->origin.label];
        n2t_draw_text_run t = badge_run(&it, cmd.body.cell_grid_delta, p->grid, label);
        assert(it.depth == 1 && clip.x == t.x && clip.y == t.y && (int)clip.h == p->grid.ch);
        assert(clip.x + (int)clip.w <= right);
        if (equals(t.text, origin)) {
            assert(clip.w == strlen(origin) * p->grid.cw);
            assert(t.x == p->list.x * p->grid.cw && t.color == badge_fg);
            badges++;
        }
        if (equals(t.text, "[RO]")) {
            assert((int)clip.w == 4 * p->grid.cw);
            assert(t.x + 4 * p->grid.cw <= right && t.color == badge_fg);
            ro++;
        }
        if (equals(t.text, "◆")) {
            assert((int)clip.w == p->grid.cw && t.color == n2t_theme_env().tab_pin);
            pins++;
        }
        if (equals(t.text, p->tree ? "    ● 1: " : "●")) {
            focused++;
        }
        if (equals(t.text, "      2: ")) prefix_end = clip.x + clip.w;
        if (p->tree && equals(t.text, "nvim")) {
            int marker = right - 4 * p->grid.cw;
            assert(prefix_end == t.x);
            assert(t.x + 4 * 18 > marker); /* Wider viewer cells would cover [RO]. */
            assert(clip.x + (int)clip.w < marker);
            row = true;
        }
        if (equals(t.text, "Writer")) assert(t.color == n2t_theme_env().status_fg);
        if (t.y >= p->list.y * p->grid.ch && equals(t.text, "LOCAL")) {
            assert(p->card_count && t.y == p->cards[0].box.y * p->grid.ch);
            assert(t.color == 0x123456ff);
            local_name = true;
        }
        if (t.y >= p->list.y * p->grid.ch &&
            (equals(t.text, "1/1") || equals(t.text, "1/2") || equals(t.text, "2/3"))) {
            counters++;
            assert(t.x == right - 3 * p->grid.cw);
            assert(t.x >= (p->list.x + (int)strlen(origin)) * p->grid.cw);
        }
    }
    assert(badges == groups && fills == groups && ro == markers);
    assert(pins == p->current->pinned && focused == 1);
    assert(!p->tree || row);
    assert(p->tree || counters == 1);
    if (!strcmp(origin, "SSH dev")) assert(local_name);
}

static void hosted_origin(void)
{
    char rows[] = "1\0LOCAL\0\0Group\0term\0focused\0read-only\0"
                  "2\0Writer\0\0Group\0term\0\0";
    FILE *input = fmemopen(rows, sizeof rows, "r");
    assert(input && !setenv("N2T_DESKTOP_ORIGIN", "ssh://dev/n2t _view secret", 1));
    picker_ui p = {.overview = true, .grid = {10, 20}};
    assert(!picker_init(&p, input));
    unsetenv("N2T_DESKTOP_ORIGIN");
    fclose(input);
    assert(p.rows[0].spectator && !p.rows[1].spectator);
    assert(!picker_layout(&p, 80, 24) && p.card_count == 2);
    check_badges(&p, "SSH dev", 1, 1);
    p.read_only = true;
    assert(!picker_layout(&p, 80, 24));
    check_badges(&p, "SSH dev", 1, 2);
    assert(!picker_index(&p));
    picker_match(&p);
    commit_text(&p, "/");
    commit_text(&p, "LOCAL");
    assert(!picker_layout(&p, 11, 12) && p.card_count == 1);
    check_cards(&p);
    check_badges(&p, "SSH", 1, 1);
    picker_free(&p);
}

static void grouped_merge(void)
{
    picker_ui p = {.tree = true};
    assert(!picker_init(&p, NULL) && !p.hits && !p.groups[0]);
    char first[] = "app:term\0Terminal\0\0Apps\0term\0\0\0"
                   "1\0A\0\0One\0term\0\0\0"
                   "2\0B\0\0One\0term\0\0";
    FILE *input = fmemopen(first, sizeof first, "r");
    assert(input && !picker_merge(&p, input) && !fclose(input));
    assert(p.hits == 2 && p.group_count == 1 && p.groups[1] == 2);
    picker_select(&p, p.matches[1]);
    char more[] = "3\0C\0\0Two\0term\0\0\0"
                  "4\0D\0\0Three\0term\0\0\0"
                  "5\0E\0\0Four\0term\0\0";
    input = fmemopen(more, sizeof more, "r");
    assert(input && !picker_merge(&p, input) && !fclose(input));
    assert(p.count == 6 && p.hits == 5 && p.group_count == 4 && p.groups[4] == 5);
    assert(p.current == p.matches[1] && !strcmp(p.current->value[KEY], "2"));
    assert(!picker_move_tab(&p, "left") && p.current == p.rows + 1);
    assert(p.rows[0].app && !strcmp(p.rows[1].value[KEY], "2") && !strcmp(p.rows[2].value[KEY], "1"));
    assert(!picker_move_tab(&p, "right") && p.current == p.rows + 2);
    assert(!picker_move_tab(&p, "down") && p.current == p.rows + 3 && p.current->group == 1);
    assert(!picker_move_tab(&p, "up") && p.current == p.rows + 1 && !p.current->group);
    assert(p.rows[0].app && !strcmp(p.current->value[KEY], "2") && p.hits == 5);
    picker_free(&p);
}

static void merge_rollback(void)
{
    picker_ui p = {.tree = true};
    assert(picker_append(&p, (const char *[]){"app:term", "Terminal", "", "Apps", "term", "", ""}));
    for (unsigned i = 1; i < 32; ++i) {
        char key[16];
        snprintf(key, sizeof key, "%u", i);
        assert(picker_append(&p, (const char *[]){key, "Item", "", i < 16 ? "One" : "Two",
                                                 "term", "", ""}));
    }
    assert(p.count == p.capacity && !picker_init(&p, NULL));
    commit_text(&p, "/");
    commit_text(&p, "item");
    picker_select(&p, p.rows + 17);
    p.form = p.rows;
    p.focus = NAME;
    commit_text(&p, "draft");
    n2t_picker *core = p.core;
    /* Both replies grow the rows. The second fails during indexing after parsing succeeds. */
    char truncated[] = "32\0Item\0\0Three\0term\0\0\0" "33\0truncated";
    char invalid[] = "32\0Item\0\0Three\0term\0\0\0" "33\0\xff\0\0Three\0term\0\0";
    for (int i = 0; i < 2; ++i) {
        FILE *input = i ? fmemopen(invalid, sizeof invalid, "r")
                        : fmemopen(truncated, sizeof truncated - 1, "r");
        assert(input && picker_merge(&p, input) == (i ? -ENOMEM : -EINVAL) && !fclose(input));
        assert(p.count == 32 && p.core == core && !strcmp(n2t_picker_query(p.core), "item"));
        assert(p.current == p.rows + 17 && !strcmp(p.current->value[KEY], "17"));
        assert(p.form == p.rows && p.focus == NAME && !strcmp(p.inputs[NAME].text, "draft"));
        assert(p.hits == 31 && p.group_count == 2 && !p.groups[0] && p.groups[1] == 15 &&
               p.groups[2] == 31);
        for (size_t j = 0; j < p.hits; ++j)
            assert(p.matches[j] == p.rows + j + 1 && p.matches[j]->match == j);
        picker_rematch(&p);
    }
    char valid[] = "32\0Item\0\0Three\0term\0\0";
    FILE *input = fmemopen(valid, sizeof valid, "r");
    assert(input && !picker_merge(&p, input) && !fclose(input));
    assert(p.count == 33 && p.hits == 32 && p.group_count == 3 && p.groups[3] == 32);
    assert(p.current == p.rows + 17 && p.form == p.rows && !strcmp(p.inputs[NAME].text, "draft"));
    picker_free(&p);
}

static void hosted_tree(void)
{
    assert(n2t_picker_parse_mode("tree") == PICKER_TREE);
    assert(n2t_picker_parse_mode("--tree") == PICKER_TREE);
    picker_ui p = {.tree = true, .grid = {10, 20},
                   .origin = n2t_origin_parse("tcp://work:7420", false)};
    assert(picker_append(&p, (const char *[]){"1", "bash", "", "This window", "", "focused", ""}));
    assert(picker_append(&p, (const char *[]){"2", "nvim", "", "This window", "", "", ""}));
    char group[128];
    memset(group, 'A', 114);
    strcpy(group + 114, "ééééé");
    assert(picker_append(&p, (const char *[]){"3", "top", "", group, "", "", ""}));
    p.rows[1].spectator = true;
    assert(!picker_init(&p, NULL) && !p.searching && p.group_count == 2);
    p.current->pinned = true;
    assert(!picker_layout(&p, 20, 15));
    check_badges(&p, "TCP work:7420", 2, 1);
    assert(!picker_layout(&p, 160, 10) && !p.card_count && !p.first);
    n2t_bytes data;
    n2t_draw_iter it;
    n2t_draw_command cmd;
    assert(!n2t_draw_builder_finish(&p.draw, &data));
    assert(!n2t_draw_iter_init(&it, data.data, data.len));
    char expected[128];
    snprintf(expected, sizeof expected, "▾ %.114s (1 tab)", group);
    bool header = false, long_header = false;
    while (n2t_draw_iter_next(&it, &cmd) > 0) {
        if (cmd.header.opcode != N2T_DRAW_CELL_GRID_DELTA) continue;
        char label[sizeof p.origin.label];
        n2t_draw_text_run t = badge_run(&it, cmd.body.cell_grid_delta, p.grid, label);
        header |= equals(t.text, "▾ This window (2 tabs)");
        long_header |= equals(t.text, expected);
    }
    assert(header && long_header);
    assert(!picker_layout(&p, 80, 5) && !p.card_count && !p.first);
    commit_text(&p, "j");
    assert(p.current == p.rows + 1);
    press(&p, 81, 0);
    assert(p.current == p.rows + 2);
    assert(!picker_layout(&p, 80, 5) && !p.card_count && p.first == 2);
    commit_text(&p, "k");
    press(&p, 82, 0);
    assert(p.current == p.rows);
    commit_text(&p, "/");
    commit_text(&p, "top");
    assert(p.hits == 1 && p.current == p.rows + 2);
    press(&p, 41, 0);
    assert(!p.searching && p.hits == 3);
    commit_text(&p, "x");
    assert(p.confirm == CONFIRM_STOP && !picker_layout(&p, 80, 20) && !p.card_count);
    commit_text(&p, "n");
    assert(!p.confirm && !p.done);
    commit_text(&p, "p");
    assert(p.confirm == CONFIRM_UNPIN);
    press(&p, 41, 0);
    assert(!p.confirm && !picker_layout(&p, 80, 20));
    box_rect list = picker_pixels(&p, p.list);
    picker_click(&p, list.x, list.y + 3 * p.grid.ch, false);
    assert(p.current == p.rows);
    picker_click(&p, list.x, list.y + 4 * p.grid.ch, false);
    assert(p.current == p.rows + 2 && !p.done);
    picker_click(&p, list.x, list.y + 4 * p.grid.ch, true);
    assert(p.done && !strcmp(p.action, "accept"));
    picker_free(&p);
}

static void hosted_overview(void)
{
    assert(n2t_picker_parse_mode("--overview") == PICKER_OVERVIEW);
    assert(n2t_picker_parse_mode("overview") == PICKER_OVERVIEW);
    picker_ui p = {.overview = true, .grid = {10, 20},
                   .origin = n2t_origin_parse("tcp://host:42", false)};
    for (int i = 0; i < 9; i++) {
        char id[2] = {'1' + i, 0}, group[2] = {'A' + i / 3, 0};
        assert(picker_append(&p, (const char *[]){id, id, "", group, "term",
                                                 i == 4 ? "focused" : "",
                                                 i == 3 ? "read-only" : ""}));
    }
    assert(!picker_init(&p, NULL) && !p.searching && p.current == p.rows + 4);
    p.current->pinned = true;
    assert(!picker_layout(&p, 100, 30) && p.card_count == 9);
    check_badges(&p, "TCP host:42", 3, 0);
    assert(p.cards[4].member == p.current);
    picker_select(&p, p.rows + 3);
    assert(!picker_layout(&p, 30, 30) && p.card_count == 6);
    check_cards(&p);
    assert(p.cards[3].member == p.rows + 4);
    box_rect neighbor = picker_pixels(&p, p.cards[3].box);
    neighbor.x += neighbor.w / 2;
    picker_click(&p, neighbor.x, neighbor.y, false);
    assert(p.current == p.rows + 4 && !p.done);
    assert(!picker_layout(&p, 30, 30));
    assert(p.cards[5].member == p.rows + 5 && picker_pixels(&p, p.cards[5].box).x <= neighbor.x);
    picker_click(&p, neighbor.x, neighbor.y, true);
    assert(p.done && !strcmp(p.action, "accept") && p.current == p.rows + 4);
    p.done = false;
    p.action = NULL;
    commit_text(&p, "h");
    press(&p, 81, 0);
    assert(p.current == p.rows + 6);
    commit_text(&p, "G");
    assert(p.current == p.rows + 8);
    commit_text(&p, "g");
    picker_scroll(&p, 1);
    assert(p.current == p.rows + 3);
    commit_text(&p, "/");
    commit_text(&p, "8");
    assert(p.searching && p.current == p.rows + 7);
    assert(!picker_layout(&p, 62, 24) && p.card_count == 1);
    check_cards(&p);
    assert(p.group_count == 1 && p.cards[0].box.y == p.list.y + (p.list.h - p.cards[0].box.h) / 2);
    assert(p.cards[0].box.w == p.list.w / 2 && p.cards[0].box.h == p.list.h / 2);
    press(&p, 41, 0);
    assert(!p.searching && !p.done && p.hits == 9);
    p.read_only = true;
    for (const char *s = "rpxdHJKL"; *s; s++) picker_text(&p, (n2t_string){s, 1});
    press(&p, 76, CTRL);
    press(&p, 19, CTRL | N2T_MODIFIER_SHIFT);
    assert(!p.renaming && !p.confirm && !p.action && !p.done);
    p.read_only = false;
    commit_text(&p, "L");
    assert(p.done && !strcmp(p.action, "right"));
    assert(!picker_move_tab(&p, p.action) && !strcmp(p.current->value[KEY], "1"));
    assert(p.current->match == 1);
    assert(!picker_move_tab(&p, "down") && p.current->group == 1);
    assert(!strcmp(p.current->value[KEY], "1"));
    assert(!picker_move_tab(&p, "up") && p.current->group == 0);
    p.done = false;
    p.action = NULL;
    commit_text(&p, "r");
    assert(p.renaming);
    press(&p, 41, 0);
    commit_text(&p, "x");
    assert(p.confirm && !p.done);
    picker_select(&p, p.matches[0] == p.current ? p.matches[1] : p.matches[0]);
    assert(!p.confirm);
    commit_text(&p, "x");
    assert(p.confirm);
    assert(!picker_layout(&p, 4, 2) && p.confirm_clipped);
    press(&p, 28, 0);
    commit_text(&p, "y");
    assert(p.confirm && !p.done);
    assert(!picker_layout(&p, 100, 30) && !p.card_count && !p.confirm_clipped);
    n2t_bytes payload;
    n2t_draw_iter it;
    n2t_draw_command c;
    assert(!n2t_draw_builder_finish(&p.draw, &payload));
    assert(!n2t_draw_iter_init(&it, payload.data, payload.len));
    n2t_draw_rounded_rect buttons[3];
    int count = 0;
    char title[128];
    snprintf(title, sizeof title, "Stop #%s on TCP host:42?", p.current->value[KEY]);
    bool remote = false;
    while (n2t_draw_iter_next(&it, &c) > 0) {
        if (c.header.opcode == N2T_DRAW_TEXT_RUN && equals(c.body.text_run.text, title)) remote = true;
        if (c.header.opcode != N2T_DRAW_ROUNDED_RECT) continue;
        assert(count < 3);
        buttons[count++] = c.body.rounded_rect;
    }
    assert(count == 3 && remote);
    n2t_ui ui;
    n2t_ui_init(&ui, NULL, p.grid.cw, p.grid.ch);
    n2t_pointer_event down = {.x = buttons[1].x + 5, .y = buttons[1].y + 5,
                              .button = 1, .action = N2T_POINTER_ACTION_PRESS};
    n2t_pointer_event up = down;
    up.action = N2T_POINTER_ACTION_RELEASE;
    picker_confirm_pointer(&p, &ui, &down, 1, 1);
    assert(p.confirm && !p.done);
    picker_confirm_pointer(&p, &ui, &up, 1, 1);
    assert(!p.confirm && !p.done);

    commit_text(&p, "x");
    n2t_ui_init(&ui, NULL, p.grid.cw, p.grid.ch);
    down.x = up.x = buttons[2].x + 5;
    down.y = up.y = buttons[2].y + 5;
    picker_click(&p, down.x, down.y, false);
    assert(p.confirm && !p.done);

    /* A press before FRAME_ACK cannot arm Stop. */
    picker_confirm_pointer(&p, &ui, &down, 2, 1);
    picker_confirm_pointer(&p, &ui, &up, 2, 2);
    assert(p.confirm && !p.done);

    n2t_pointer_event outside = {.action = N2T_POINTER_ACTION_MOVE};
    picker_confirm_pointer(&p, &ui, &down, 2, 2);
    assert(p.confirm && !p.done);
    picker_confirm_pointer(&p, &ui, &outside, 2, 2);
    outside.action = N2T_POINTER_ACTION_RELEASE;
    outside.button = 1;
    picker_confirm_pointer(&p, &ui, &outside, 2, 2);
    assert(p.confirm && !p.done);

    picker_confirm_pointer(&p, &ui, &down, 2, 2);
    assert(p.confirm && !p.done);
    assert(!picker_layout(&p, 100, 30));
    picker_confirm_pointer(&p, &ui, &up, 2, 2);
    assert(p.done && !strcmp(p.action, "stop"));
    p.done = false;
    p.action = NULL;
    press(&p, 79, 0);
    press(&p, 80, 0);
    press(&p, 40, 0);
    assert(!p.confirm && !p.done);
    commit_text(&p, "x");
    press(&p, 43, 0);
    press(&p, 40, 0);
    assert(p.done && !strcmp(p.action, "stop"));
    p.done = false;
    p.action = NULL;
    commit_text(&p, "N");
    assert(!p.confirm && !p.done);
    commit_text(&p, "x");
    picker_key(&p, (n2t_key_event){28, 0, N2T_KEY_ACTION_REPEAT});
    assert(!p.done);
    press(&p, 41, 0);
    assert(!p.confirm && !p.done);
    commit_text(&p, "p");
    assert(p.done && !strcmp(p.action, "toggle"));
    p.done = false;
    p.current->pinned = true;
    commit_text(&p, "p");
    assert(!p.done && p.confirm == CONFIRM_UNPIN);
    press(&p, 41, 0);
    assert(!p.done && !p.confirm);
    p.action = NULL;
    commit_text(&p, "p");
    assert(p.confirm == CONFIRM_UNPIN && !p.done && !picker_layout(&p, 100, 30));
    press(&p, 40, 0);
    assert(!p.confirm && !p.done && !p.action);
    commit_text(&p, "p");
    press(&p, 43, 0);
    press(&p, 40, 0);
    assert(p.done && !strcmp(p.action, "unpin"));
    p.done = false;
    commit_text(&p, "n");
    p.action = NULL;
    p.guard_frame = 3;
    press(&p, 40, 0);
    assert(!p.done && !p.action);
    p.guard_frame = 0;
    press(&p, 40, 0);
    assert(p.done && !strcmp(p.action, "accept"));
    p.done = false;
    commit_text(&p, "d");
    assert(p.done && !strcmp(p.action, "detach"));
    p.done = false;
    commit_text(&p, "x");
    press(&p, 28, 0);
    assert(p.done && !strcmp(p.action, "stop"));
    p.done = false;
    p.confirm = CONFIRM_NONE;
    p.action = NULL;
    press(&p, 41, 0);
    assert(p.done && !p.action);
    picker_free(&p);
}

#ifndef N2T_PICKER_INTEGRATION
static void hosted_clicks(n2t_picker_mode mode)
{
    desktop d = {0};
    picker_ui *p = &d.ui;
    p->grid = (n2t_grid){10, 20};
    p->running = mode == PICKER_RUNNING;
    p->tree = mode == PICKER_TREE;
    assert(picker_append(p, (const char *[]){"1", "Notes", "", "Running", "term", "", ""}));
    assert(picker_append(p, (const char *[]){"2", "Shell", "", "Running", "term", "", ""}));
    assert(!setenv("N2T_DESKTOP_ORIGIN", "unix://", 1));
    assert(!unsetenv("N2T_PICKER_PAIR") && !setenv("N2T_PICKER_TOUCH", "1", 1));
    managed_picker(&d, mode);
    assert(d.tap_to_open && !p->can_pair);
    assert(!picker_init(p, NULL) && !picker_layout(p, 80, 24));
    box_rect list = picker_pixels(p, p->list);
    int x = list.x, first = list.y + (p->tree ? p->grid.ch : 0), y = first + p->grid.ch;
    assert(p->current == p->matches[0]);
    desktop_click(&d, x, y, 1000);
    assert(!p->done && p->current == p->matches[1]);
    desktop_click(&d, x + 120, y + 12, 6000);
    assert(p->done && !strcmp(p->action, "accept") && p->current == p->matches[1]);

    p->done = false;
    p->action = NULL;
    desktop_click(&d, x, y, 7000);
    p->current->uuid[0]++;
    desktop_click(&d, x, y, 8000);
    assert(!p->done && !p->action);
    p->clicked_key = "stale";
    desktop_click(&d, x, y, 8500);
    assert(!p->done && !p->action);
    desktop_click(&d, x, first, 9000);
    assert(!p->done && p->current == p->matches[0]);
    p->guard_frame = 1;
    desktop_click(&d, x, first, 9500);
    assert(!p->done && !p->action);
    p->guard_frame = 0;
    p->read_only = true;
    desktop_click(&d, x, y, 10000);
    desktop_click(&d, x + 120, y + 12, 15000);
    assert(!p->done && p->current == p->matches[1]);
    p->read_only = false;

    /* Same local origin and no pairing flag, but ordinary mouse input. */
    assert(!unsetenv("N2T_PICKER_TOUCH"));
    managed_picker(&d, mode);
    assert(!d.tap_to_open && !p->can_pair);
    desktop_click(&d, x, y, 16000);
    desktop_click(&d, x + 120, y + 12, 21000);
    assert(!p->done && p->current == p->matches[1]);
    desktop_click(&d, x, y, 22000);
    desktop_click(&d, x, y, 22401);
    assert(!p->done);
    desktop_click(&d, x + 9, y, 22500);
    assert(!p->done);
    desktop_click(&d, x + 17, y + 8, 22900);
    assert(p->done && !strcmp(p->action, "accept"));

    assert(!setenv("N2T_PICKER_TOUCH", "0", 1) && !setenv("N2T_PICKER_PAIR", "1", 1));
    managed_picker(&d, mode);
    assert(!d.tap_to_open && p->can_pair == p->running);
    assert(!setenv("N2T_DESKTOP_ORIGIN", "ssh://dev", 1));
    managed_picker(&d, mode);
    assert(!p->can_pair);
    assert(!unsetenv("N2T_DESKTOP_ORIGIN") && !unsetenv("N2T_PICKER_PAIR"));
    assert(!unsetenv("N2T_PICKER_TOUCH"));
    picker_free(p);
}

static void hosted_card_clicks(bool touch)
{
    desktop d = {0};
    picker_ui *p = &d.ui;
    p->grid = (n2t_grid){10, 20};
    p->overview = true;
    assert(!setenv("N2T_PICKER_TOUCH", touch ? "1" : "0", 1));
    managed_picker(&d, PICKER_OVERVIEW);
    assert(!unsetenv("N2T_PICKER_TOUCH"));
    assert(picker_append(p, (const char *[]){"1", "Notes", "", "Running", "term", "", ""}));
    assert(picker_append(p, (const char *[]){"2", "Shell", "", "Running", "term", "", ""}));
    assert(picker_append(p, (const char *[]){"3", "Files", "", "Running", "term", "", ""}));
    assert(!picker_init(p, NULL) && !picker_layout(p, 80, 24) && p->card_count == 2);
    box_rect right = picker_pixels(p, p->cards[1].box);
    desktop_click(&d, right.x, right.y, 1000);
    assert(!p->done && p->current == p->rows + 1);
    assert(!picker_layout(p, 80, 24) && p->card_count == 3);
    desktop_click(&d, right.x, right.y, 1100);
    if (touch) {
        assert(!p->done && p->current == p->rows + 2);
        assert(!picker_layout(p, 80, 24) && p->card_count == 2);
        box_rect selected = picker_pixels(p, p->cards[1].box);
        desktop_click(&d, selected.x, selected.y, 6100);
    }
    assert(p->done && !strcmp(p->action, "accept") && p->current == p->rows + (touch ? 2 : 1));
    picker_free(p);
}

static int fake_list(const char *host)
{
    if (access(getenv("PICKER_OFFLINE"), F_OK)) {
        if (strcmp(host, "down")) return 0;
        const char recovered[] = "down 2 0123456789abcdef0123456789abcdef\0[down] Back\0"
                                 "Pinned term\0Running\0term\0\0remote\0";
        return fwrite(recovered, 1, sizeof recovered - 1, stdout) != sizeof recovered - 1;
    }
    if (!strcmp(host, "slow")) pause();
    if (strcmp(host, "dev")) return 1;
    const char data[] = "dev 1 0123456789abcdef0123456789abcdef\0[dev] Compiler\0"
                        "Pinned term\0Running\0term\0\0remote\0";
    return fwrite(data, 1, sizeof data - 1, stdout) != sizeof data - 1;
}

static bool displayed(picker_ui *p, const char *label)
{
    assert(!picker_layout(p, 80, 24));
    n2t_bytes data;
    n2t_draw_iter it;
    n2t_draw_command cmd;
    assert(!n2t_draw_builder_finish(&p->draw, &data));
    assert(!n2t_draw_iter_init(&it, data.data, data.len));
    while (n2t_draw_iter_next(&it, &cmd) > 0) {
        if (cmd.header.opcode != N2T_DRAW_CELL_GRID_DELTA) continue;
        char text[sizeof p->origin.label];
        if (equals(badge_run(&it, cmd.body.cell_grid_delta, p->grid, text).text, label)) return true;
    }
    return false;
}

static void attach_refresh(void)
{
    /* Folder mode exercises load without a manager connection. */
    desktop d = {.ui.folders = true};
    assert(!refresh(&d));
    d.attaching = true;
    const char *banner = "Connecting to remote session…   Esc Cancel";
    d.ui.message = banner;
    assert(!refresh(&d) && displayed(&d.ui, banner));
    d.attaching = false;
    assert(!refresh(&d) && !displayed(&d.ui, banner));
    picker_free(&d.ui);
}

static void overview_attention(void)
{
    picker_ui p = {.overview = true, .grid = {10, 20}};
    const char *names[] = {"Idle", "Working", "Waiting", "Done", "Error"};
    for (int i = N2T_ACTIVITY_IDLE; i <= N2T_ACTIVITY_ERROR; i++) {
        row *r = picker_append(&p, (const char *[]){"1", names[i], "", i < 2 ? "A" : "B",
                                                  "term", "", ""});
        assert(r);
        r->activity = i;
    }
    assert(!picker_init(&p, NULL) && p.hits == 5);
    assert(displayed(&p, "a Attention") && displayed(&p, "…"));
    commit_text(&p, "a");
    assert(p.attention_only && p.hits == 3 && p.group_count == 1 && p.current == p.rows + 2);
    commit_text(&p, "l");
    assert(displayed(&p, "a Attention [on]") && p.card_count == 3);
    for (int i = 0; i < 3; i++) assert(p.cards[i].member == p.rows + i + 2);
    assert(displayed(&p, "!") && displayed(&p, "✓") && displayed(&p, "×"));
    commit_text(&p, "H");
    assert(!p.done && p.current == p.rows + 3);
    commit_text(&p, "a");
    assert(!p.attention_only && p.hits == 5 && p.current == p.rows + 3);
    p.frame = 7;
    commit_text(&p, "a");
    p.current->activity = N2T_ACTIVITY_IDLE;
    picker_rematch(&p);
    assert(p.current == p.rows + 2 && p.guard_frame == 8);
    for (const char *cmd = "dpxry"; *cmd; cmd++) {
        commit_text(&p, (char[]){*cmd, 0});
        assert(!p.done && !p.action && !p.confirm && !p.renaming);
    }
    press(&p, 76, CTRL);
    press(&p, 19, CTRL | N2T_MODIFIER_SHIFT);
    press(&p, 40, 0);
    assert(!p.done && !p.confirm);
    p.guard_frame = 0;
    commit_text(&p, "r");
    assert(p.renaming);
    p.current->activity = N2T_ACTIVITY_IDLE;
    picker_rematch(&p);
    assert(!p.renaming && p.current == p.rows + 4 && p.guard_frame == 8);
    p.frame = p.guard_frame = 0;
    p.rows[2].activity = N2T_ACTIVITY_ATTENTION;
    p.rows[3].activity = N2T_ACTIVITY_DONE;
    commit_text(&p, "a");
    p.read_only = true;
    commit_text(&p, "a");
    commit_text(&p, "/");
    commit_text(&p, "a");
    assert(p.attention_only && p.searching && p.hits == 1 && p.current == p.rows + 2);
    press(&p, 41, 0);
    assert(!p.searching && p.hits == 3);
    for (int i = 2; i < 5; i++) p.rows[i].activity = N2T_ACTIVITY_IDLE;
    picker_rematch(&p);
    assert(!p.hits && !p.current && !p.group_count);
    assert(displayed(&p, "No tabs need attention") && !p.card_count);
    assert(displayed(&p, "a Attention [on]"));
    press(&p, 40, 0);
    assert(!p.done);
    commit_text(&p, "a");
    assert(!p.attention_only && p.hits == 5 && p.current && displayed(&p, "a Attention"));
    picker_free(&p);
}

static void cross_host(const char *self)
{
    picker_search search = {0};
    assert(!setenv("N2T_CLI", self, 1) && !unsetenv("N2T_PICKER_HOSTS"));
    picker_search_start(&search);
    assert(!search.count);
    char marker[] = "/tmp/n2t-picker-offline-XXXXXX";
    int fd = mkstemp(marker);
    assert(fd >= 0 && !close(fd) && !setenv("PICKER_OFFLINE", marker, 1));
    assert(!setenv("N2T_PICKER_HOSTS", "slow,dev,down", 1));
    picker_search_start(&search);
    assert(search.pending == 3);
    picker_ui p = {.grid = {10, 20}, .offline = search.offline};
    assert(picker_append(&p, (const char *[]){"1", "Notes", "", "Running", "term", "", ""}));
    assert(!picker_init(&p, NULL) && p.hits == 1 && displayed(&p, "[local] Notes"));
    commit_text(&p, "dev");
    assert(!p.hits);
    for (int i = 0; i < 2000 && search.pending > 1; ++i) {
        assert(!picker_search_step(&search, &p, false));
        usleep(1000);
    }
    assert(search.pending == 1 && p.hits == 1 && displayed(&p, "[dev] Compiler"));
    assert(displayed(&p, "Offline [down]"));
    press(&p, 41, 0);
    assert(p.hits == 2 && !strcmp(p.current->value[KEY], "1"));
    commit_text(&p, "compiler");
    assert(p.hits == 1 && !strcmp(p.current->value[CHOOSER], "remote"));
    press(&p, 76, CTRL);
    press(&p, 19, CTRL | N2T_MODIFIER_SHIFT);
    assert(!p.confirm && !p.done);
    for (int i = 0; i < 6000 && search.pending; ++i) {
        assert(!picker_search_step(&search, &p, false));
        usleep(1000);
    }
    assert(!search.pending);
    assert(displayed(&p, "Offline [down] [slow]"));
    press(&p, 40, 0);
    assert(p.done && !strcmp(p.action, "accept") &&
           !strcmp(p.current->value[KEY], "dev 1 0123456789abcdef0123456789abcdef"));
    picker_free(&p);
    /* A better fuzzy match arrives between clicks at the same coordinates. */
    p = (picker_ui){.grid = {10, 20}, .offline = search.offline};
    assert(picker_append(&p, (const char *[]){"1", "C o m p", "", "Running", "term", "", ""}));
    assert(!picker_init(&p, NULL));
    commit_text(&p, "comp");
    assert(p.hits == 1 && !picker_layout(&p, 80, 24));
    box_rect list = picker_pixels(&p, p.list);
    picker_click(&p, list.x, list.y, false);
    assert(!picker_search_step(&search, &p, true) && !picker_layout(&p, 80, 24));
    assert(p.hits == 2 && p.current == p.matches[1] && !strcmp(p.matches[0]->value[CHOOSER], "remote"));
    picker_click(&p, list.x, list.y, true);
    assert(!p.done && !p.action);
    picker_click(&p, list.x, list.y, false);
    /* An unrelated host and an empty reply leave the clicked session in place. */
    char rows[] = "other 3 0123456789abcdef0123456789abcdef\0[other] Docs\0"
                  "Pinned term\0Running\0term\0\0remote";
    FILE *reply = fmemopen(rows, sizeof rows, "r");
    assert(reply && !picker_merge(&p, reply) && !picker_merge(&p, reply));
    assert(!fclose(reply) && !picker_layout(&p, 80, 24));
    picker_click(&p, list.x, list.y, true);
    assert(p.done && !strcmp(p.current->value[KEY], "dev 1 0123456789abcdef0123456789abcdef"));
    picker_free(&p);
    p = (picker_ui){.grid = {10, 20}, .offline = search.offline};
    for (int i = 0; i < 32; ++i)
        assert(picker_append(&p, (const char *[]){"app:term", "Terminal", "", "Apps", "term", "", ""}));
    assert(!picker_init(&p, NULL));
    press(&p, 42, 0);
    commit_text(&p, "draft");
    assert(p.form && !picker_search_step(&search, &p, true));
    assert(p.hits == 33 && p.form == p.rows && p.current == p.form &&
           !strcmp(p.inputs[NAME].text, "draft"));
    press(&p, 41, 0);
    press(&p, 62, 0);
    assert(p.done && !strcmp(p.action, "refresh"));
    picker_free(&p);
    assert(!unlink(marker) && !n2t_sandbox_no_fs());
    picker_search_refresh(&search);
    picker_search_refresh(&search);
    p = (picker_ui){.grid = {10, 20}, .offline = search.offline};
    assert(!picker_init(&p, NULL) && !*p.offline);
    for (int i = 0; i < 2000 && search.pending; ++i) {
        assert(!picker_search_step(&search, &p, false));
        usleep(1000);
    }
    assert(!search.pending && !*p.offline && p.hits == 1 && displayed(&p, "[down] Back"));
    picker_free(&p);
    picker_search_close(&search);
    unsetenv("N2T_CLI");
    unsetenv("N2T_PICKER_HOSTS");
}

static void check_arguments(picker_ui *p, const char *expected[])
{
    n2t_bytes args = {0};
    assert(!picker_arguments(p, &args));
    size_t off = 0;
    for (size_t i = 0; expected[i]; ++i) {
        n2t_text_item arg;
        assert(off < args.len);
        int n = n2t_decode_text_item(&arg, args.data + off, args.len - off);
        assert(n > 0 && equals(arg.value, expected[i]));
        off += n;
    }
    assert(off == args.len);
    free((void *)args.data);
}

static void bridge_arguments(void)
{
    const char *ids[] = {"wl", "x11", "sample"};
    for (size_t i = 0; i < sizeof ids / sizeof *ids; ++i) {
        char descriptor[512];
        int n = snprintf(descriptor, sizeof descriptor,
                         "{\"id\":\"%s\",\"name\":\"Bridge\",\"roles\":[\"app\"],\"arguments\":["
                         "{\"name\":\"command\",\"type\":\"string\",\"required\":true,"
                         "\"positional\":true,\"repeatable\":true},"
                         "{\"name\":\"width\",\"type\":\"integer\",\"option\":true}]}", ids[i]);
        assert(n > 0 && (size_t)n < sizeof descriptor);
        n2t_catalog_item item = {.plugin_id = {ids[i], strlen(ids[i])}, .descriptor = {descriptor, n}};
        picker_ui p = {0};
        assert(!picker_application(&p, item) && !picker_init(&p, NULL));
        press(&p, 40, 0);
        assert(p.form && p.extra == PATH + 2);
        strcpy(p.inputs[PATH].text, "/bin/echo");
        strcpy(p.inputs[PATH + 1].text, "800");
        if (!strcmp(ids[i], "sample")) {
            strcpy(p.inputs[p.extra].text, "--wrap");
            check_arguments(&p, (const char *[]){"--width=800", "--wrap", "/bin/echo", NULL});
            picker_free(&p);
            continue;
        }
        strcpy(p.inputs[p.extra].text, "'two words' \"\" --height=2");
        check_arguments(&p, (const char *[]){"--width=800", "/bin/echo", "two words", "",
                                             "--height=2", NULL});
        strcpy(p.inputs[PATH].text, "-cmd");
        strcpy(p.inputs[p.extra].text, "hello");
        check_arguments(&p, (const char *[]){"--width=800", "--", "-cmd", "hello", NULL});
        p.inputs[PATH].text[0] = 0;
        strcpy(p.inputs[p.extra].text, "/bin/echo hello");
        press(&p, 40, 0);
        assert(p.done);
        check_arguments(&p, (const char *[]){"--width=800", "/bin/echo", "hello", NULL});
        strcpy(p.inputs[p.extra].text, "'unfinished");
        n2t_bytes args = {0};
        assert(picker_arguments(&p, &args) == -EINVAL);
        free((void *)args.data);
        picker_free(&p);
    }
}

static void favorite_launch(void)
{
    const char descriptor[] =
        "{\"id\":\"helium\",\"name\":\"Helium\",\"roles\":[\"app\"],\"arguments\":[]}";
    n2t_catalog_item item = {.plugin_id = {"helium", 6}, .tier = {"apps", 4},
                             .descriptor = {descriptor, sizeof descriptor - 1}};
    picker_ui picker = {.grid = {10, 20}};
    assert(!picker_application(&picker, item) && !picker_init(&picker, NULL));
    press(&picker, 40, 0);
    assert(picker.done && !strcmp(picker.current->value[PROGRAM], "helium"));
    assert(!picker.form || !*picker.inputs[NAME].text);
    n2t_bytes args = {0};
    assert(!picker_arguments(&picker, &args) && !args.len);
    picker_free(&picker);
}

static void folder_rows(void)
{
    char pattern[] = "/tmp/n2t-picker-XXXXXX", path[128], link[128];
    assert(mkdtemp(pattern));
    char *tmp = realpath(pattern, NULL);
    assert(tmp);
    snprintf(path, sizeof path, "%s/orchid.猫", tmp);
    snprintf(link, sizeof link, "%s/alias", tmp);
    assert(!mkdir(path, 0700) && !symlink(path, link));
    pid_t pid = fork();
    assert(pid >= 0);
    if (!pid) {
        picker_root *roots = NULL;
        assert(!unsetenv("HOME") && !setenv("N2T_FOLDER_ROOTS", "~/code", 1));
        assert(picker_open_roots(&roots) == -EINVAL && !roots);
        assert(!setenv("N2T_FOLDER_ROOTS", tmp, 1));
        assert(!picker_open_roots(&roots) && !picker_load_json());
        assert(!n2t_sandbox_no_fs());
#ifdef N2T_HAVE_LANDLOCK
        if (syscall(__NR_landlock_create_ruleset, NULL, 0, LANDLOCK_CREATE_RULESET_VERSION) > 0)
            assert(!opendir(tmp) && errno == EACCES);
#endif
        for (int i = 0; i < 2; i++) {
            picker_ui ui = {.folders = true};
            assert(!picker_folders(&ui, roots) && ui.count == 2);
            picker_free(&ui);
        }
        picker_close_roots(roots);
        _exit(0);
    }
    int status;
    assert(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && !WEXITSTATUS(status));
    const char *previous = getenv("N2T_FOLDER_ROOTS");
    char *saved = previous ? strdup(previous) : NULL;
    assert(!previous || saved);
    picker_root *roots = NULL;
    assert(!setenv("N2T_FOLDER_ROOTS", path, 1) && !picker_open_roots(&roots));
    assert(!unlink(link) && !rename(path, link));
    picker_root *missing = NULL;
    assert(!picker_open_roots(&missing) && !mkdir(path, 0700));
    picker_ui stale = {.folders = true};
    assert(!picker_folders(&stale, roots) && !stale.count && stale.message);
    stale.message = NULL;
    assert(!picker_folders(&stale, missing) && !stale.count && stale.message);
    picker_free(&stale);
    picker_close_roots(roots);
    picker_close_roots(missing);
    assert(!rmdir(path) && !rename(link, path) && !symlink(path, link));
    if (saved) assert(!setenv("N2T_FOLDER_ROOTS", saved, 1));
    else assert(!unsetenv("N2T_FOLDER_ROOTS"));
    free(saved);
    assert(!setenv("N2T_PERSISTENT_term", "0", 1));
    unsetenv("N2T_LAUNCH_TIMEOUT");
    assert(launch_timeout() == 30);
    assert(!setenv("N2T_LAUNCH_TIMEOUT", "0", 1) && launch_timeout() == 0);
    assert(!setenv("N2T_LAUNCH_TIMEOUT", "73", 1) && launch_timeout() == 73);
    unsetenv("N2T_LAUNCH_TIMEOUT");
    assert(!setenv("N2T_REMOTE_PERSISTENT", "1", 1) && launch_persistent("term", false));
    assert(!setenv("N2T_REMOTE_PERSISTENT", "0", 1) && !launch_persistent("board", true));
    unsetenv("N2T_REMOTE_PERSISTENT");
    const char *saved_home = getenv("HOME");
    char *old_home = saved_home ? strdup(saved_home) : NULL;
    assert(!saved_home || old_home);
    assert(!unsetenv("HOME"));
    picker_ui p = {.folders = true};
    assert(!folder(&p, link) && !folder(&p, path) && p.count == 1);
    assert(!p.rows[0].persistent);
    p.current = p.rows;
    char *dir = realpath(path, NULL);
    assert(dir && !strcmp(p.current->value[LABEL], dir) && !strcmp(p.current->value[ALIASES], dir));
    assert(!setenv("HOME", tmp, 1));
    assert(!setenv("N2T_PERSISTENT_term", "1", 1));
    picker_ui ph = {.folders = true};
    assert(!folder(&ph, path) && ph.count == 1 && !strcmp(ph.rows[0].value[LABEL], "~/orchid.猫"));
    assert(ph.rows[0].persistent);
    unsetenv("N2T_PERSISTENT_term");
    picker_free(&ph);
    if (old_home) {
        assert(!setenv("HOME", old_home, 1));
        free(old_home);
    } else
        unsetenv("HOME");
    n2t_bytes args = {0};
    assert(!picker_arguments(&p, &args));
    n2t_text_item arg;
    int n = n2t_decode_text_item(&arg, args.data, args.len);
    assert(n > 0 && equals(arg.value, "--cwd"));
    assert(n2t_decode_text_item(&arg, args.data + n, args.len - n) == (int)args.len - n);
    assert(equals(arg.value, dir));
    free(dir);
    free((void *)args.data);
    picker_free(&p);
    assert(!unlink(link) && !rmdir(path) && !rmdir(tmp));
    free(tmp);
}
#else
#include "../plugins/picker/desktop.h"
#include "n2t_client.h"
#include "n2t_fd_internal.h"
#include "n2t_server.h"
#include <pthread.h>
#include <sodium.h>
#include <spawn.h>
#include <stdlib.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

static void *serve(void *server)
{
    assert(!n2t_server_run(server));
    return NULL;
}

static int peer(n2t_server *s, n2t_grant grant)
{
    int fd[2];
    assert(!n2t_socketpair(SOCK_STREAM, fd, false));
    n2t_transport *t = n2t_transport_unix_from_fd(fd[0]);
    assert(t);
    if (grant.view_id)
        assert(!n2t_server_admit(s, t, &grant));
    else
        assert(!n2t_server_add_client(s, t, N2T_CONN_RAW));
    return fd[1];
}

static n2t_header next(n2t_client *c, const uint8_t **data, size_t *len)
{
    int fd;
    n2t_header h;
    assert(n2t_client_step(c, 3000) == 1);
    assert(n2t_client_poll_frame(c, &h, data, len, &fd) == 1 && fd == -1);
    assert(h.opcode != N2T_OP_ERROR);
    return h;
}

static void catalog_form(void)
{
    picker_ui picker = {.grid = {10, 20}};
    const char descriptor[] =
        "{\"id\":\"sample\",\"name\":\"Sample\",\"roles\":[\"app\"],"
        "\"arguments\":[{\"name\":\"path\",\"prompt\":\"Open file\",\"type\":\"file\","
        "\"required\":true,\"positional\":true},{\"name\":\"wrap\",\"type\":\"boolean\",\"option\":"
        "true}]}";
    n2t_catalog_item item = {.plugin_id = {"sample", 6},
                             .descriptor = {descriptor, sizeof descriptor - 1}};
    assert(!picker_application(&picker, item) && !picker_init(&picker, NULL));
    press(&picker, 40, 0);
    assert(picker.form && !strcmp(picker.inputs[PATH].prompt, "Open file *"));
    press(&picker, 43, 0);
    commit_text(&picker, "/tmp/文 a");
    press(&picker, 43, 0);
    press(&picker, 44, 0);
    press(&picker, 40, 0);
    n2t_bytes args = {0};
    assert(picker.done && !picker_arguments(&picker, &args));
    n2t_text_item arg;
    int n = n2t_decode_text_item(&arg, args.data, args.len);
    assert(n > 0 && equals(arg.value, "--wrap"));
    assert(n2t_decode_text_item(&arg, args.data + n, args.len - n) == (int)args.len - n);
    assert(equals(arg.value, "/tmp/文 a"));
    free((void *)args.data);
    picker_free(&picker);
}

/* Independent replacement policy. Select the first visible writer from the
 * public list, without loading the stock picker or its UI. */
static void pick_first(int fd, uint64_t expected, const char *selected)
{
    n2t_client *c = n2t_client_from_transport(n2t_transport_unix_from_fd(fd));
    assert(c && !n2t_client_handshake(c, N2T_CLIENT_ROLE_PLUGIN,
                                      N2T_CAP_DESKTOP_LAYOUT | N2T_CAP_SESSION_LIST, "pick-first"));
    const uint8_t *data;
    size_t len;
    assert(next(c, &data, &len).opcode == N2T_OP_DESKTOP_EVENT);
    n2t_desktop_event event;
    assert(n2t_decode_desktop_event(&event, data, len) == (int)len);
    n2t_desktop_placement a;
    assert(n2t_decode_desktop_placement(&a, event.stack.data, event.stack.len) > 0);
    assert(a.mode == N2T_VIEW_MODE_WRITER && a.generation == expected);
    uint8_t uuid[16];
    assert(a.launch_id.len == sizeof uuid);
    memcpy(uuid, a.launch_id.data, sizeof uuid);
    char hex[33], line[64];
    sodium_bin2hex(hex, sizeof hex, uuid, sizeof uuid);
    snprintf(line, sizeof line, "selected %u %s\n", a.session_id, hex);
    assert(!strcmp(selected, line));
    assert(!n2t_client_session_list_managed(c, &(n2t_session_list_managed){1}));
    assert(next(c, &data, &len).opcode == N2T_OP_SESSION_SNAPSHOT);
    n2t_session_snapshot list;
    assert(n2t_decode_session_snapshot(&list, data, len) == (int)len);
    n2t_managed_info first;
    assert(n2t_decode_managed_info(&first, list.sessions.data, list.sessions.len) > 0);
    assert(first.session_id == a.session_id && first.viewers == 1 && first.writers == 1);
    assert(first.launch_id.len == sizeof uuid && !memcmp(first.launch_id.data, uuid, sizeof uuid));
    assert(!n2t_client_desktop_set_focus(
        c, &(n2t_desktop_set_focus){2, event.revision, a.id, a.surface_id, a.generation}));
    assert(next(c, &data, &len).opcode == N2T_OP_DESKTOP_RESULT);
    n2t_client_destroy(c);
}

static int test_catalog(void *ctx, bool force, n2t_string priority, uint64_t *generation,
                        const n2t_catalog_item **items, uint32_t *count)
{
    (void)ctx;
    (void)force;
    (void)priority;
    static const char descriptor[] =
        "{\"id\":\"term\",\"name\":\"Terminal\",\"roles\":[\"app\"],\"arguments\":[]}";
    static const n2t_catalog_item term = {.plugin_id = {"term", 4},
                                          .descriptor = {descriptor, sizeof descriptor - 1}};
    *items = &term;
    *count = 1;
    *generation = 42;
    return 0;
}

/* Inspect launch boundaries and exercise recovery without starting a shell. */
static int test_spawn(void *ctx, const n2t_session_launch *q, uint32_t session, int fd,
                      pid_t *child, int *stderr_fd)
{
    (void)stderr_fd;
    (void)session;
    (void)fd;
    (void)child;
    assert(equals(q->plugin_id, "term") && q->generation == 42 && q->mode == N2T_VIEW_MODE_WRITER);
    assert(q->grace_seconds == (*(int *)ctx ? 0 : 73) && q->persistent);
    assert(!q->argv.len);
    if ((*(int *)ctx)++)
        assert(q->name.len && q->cwd.len && q->cwd.data[0] == '/');
    return N2T_MGMT_CODE_SPAWN_FAILED;
}

static void integration(const char *binary)
{
    catalog_form();
    n2t_server_config cfg;
    assert(!n2t_server_config_defaults(&cfg));
    n2t_server *s = n2t_server_create(&cfg);
    assert(s);
    uint64_t render =
        N2T_CAP_DRAW_LIST | N2T_CAP_RASTER_TILE | N2T_CAP_COMPOSE | N2T_CAP_DESKTOP_OUTPUT;
    n2t_grant g = {
        .role = N2T_CLIENT_ROLE_VIEWER, .view_id = 1, .writer = true, .raw = true, .caps = render};
    n2t_client *v = n2t_client_from_transport(n2t_transport_unix_from_fd(peer(s, g)));
    n2t_client *app =
        n2t_client_from_transport(n2t_transport_unix_from_fd(peer(s, (n2t_grant){0})));
    int launches = 0;
    n2t_server_set_supervisor(
        s, &(n2t_supervisor){.context = &launches, .catalog = test_catalog, .spawn = test_spawn});
    const char *modes[] = {"running", "overview", "all", "folders", "tree"};
    enum { MODES = sizeof modes / sizeof *modes };
    int mgr[MODES], ui[MODES];
    for (int i = 0; i < MODES; i++) {
        g = (n2t_grant){.role = N2T_CLIENT_ROLE_PLUGIN,
                        .view_id = 2 + i * 2,
                        .desktop_view_id = 1,
                        .caps = N2T_CAP_DESKTOP_LAYOUT | N2T_CAP_SESSION_VIEW |
                                N2T_CAP_SESSION_LIST | N2T_CAP_SESSION_LAUNCH | N2T_CAP_CATALOG,
                        .writer = true,
                        .raw = true};
        g.pin_on_launch = true;
        /* Emulate a host started before the picker upgrade. */
        g.folder_picker = !strcmp(modes[i], "folders");
        mgr[i] = peer(s, g);
        g.folder_picker = false;
        g.view_id++;
        g.desktop_ui = true;
        ui[i] = peer(s, g);
    }
    g.view_id = 2 + MODES * 2;
    g.desktop_ui = false;
    int replacement = peer(s, g);
    size_t count = 0, inherited = 0;
    while (environ[count]) count++;
    char **env = calloc(count + 3, sizeof *env);
    assert(env);
    for (size_t i = 0; i < count; ++i)
        if (strncmp(environ[i], "N2T_PICKER_HOSTS=", sizeof "N2T_PICKER_HOSTS=" - 1) &&
            strncmp(environ[i], "N2T_LAUNCH_TIMEOUT=", sizeof "N2T_LAUNCH_TIMEOUT=" - 1) &&
            strncmp(environ[i], "N2T_PERSISTENT_term=", sizeof "N2T_PERSISTENT_term=" - 1))
            env[inherited++] = environ[i];
    env[inherited + 1] = "N2T_PERSISTENT_term=1";
    pthread_t thread;
    assert(!pthread_create(&thread, NULL, serve, s));
    assert(!n2t_client_handshake(v, N2T_CLIENT_ROLE_VIEWER, render, "test-output"));
    assert(!n2t_client_desktop_output_size(v, &(n2t_desktop_output_size){800, 480, 1}));
    uint8_t body[32] = {1};
    assert(!n2t_client_desktop_input(v, &(n2t_desktop_input){1, 1, N2T_OP_FOCUS_EVENT, {body, 1}}));
    assert(!n2t_client_flush(v, 1000));
    assert(!n2t_client_handshake(app, N2T_CLIENT_ROLE_PLUGIN, N2T_CAP_DRAW_LIST, "test-app"));
    assert(!n2t_client_session_create(app, "Work"));
    const uint8_t *data;
    size_t len;
    n2t_session_create room;
    assert(next(app, &data, &len).opcode == N2T_OP_SESSION_CREATE);
    assert(n2t_decode_session_create(&room, data, len) == (int)len);
    assert(!n2t_client_surface_create(app, room.session_id, 800, 480, 1));
    n2t_surface_create surface;
    assert(next(app, &data, &len).opcode == N2T_OP_SURFACE_CREATE);
    assert(n2t_decode_surface_create(&surface, data, len) == (int)len);
    n2t_draw_builder b;
    assert(!n2t_draw_builder_init(&b));
    assert(!n2t_draw_builder_clear(&b, &(n2t_draw_clear){0x102030ff}));
    assert(!n2t_client_send_draw_list(app, surface.surface_id, &b));
    assert(!n2t_client_frame_commit(app, surface.surface_id, 1));
    assert(!n2t_client_flush(app, 1000));
    char results[MODES][64];
    uint64_t original = 0;
    for (int i = 0; i < MODES; i++) {
        FILE *out = tmpfile();
        assert(out);
        /* Keep CLOEXEC sources clear of all dup2 targets even when stdio was closed. */
        int output = fcntl(fileno(out), F_DUPFD_CLOEXEC, 5);
        int manager = fcntl(mgr[i], F_DUPFD_CLOEXEC, 5);
        int producer = fcntl(ui[i], F_DUPFD_CLOEXEC, 5);
        assert(output >= 0 && manager >= 0 && producer >= 0);
        env[inherited] = i == 3 ? "N2T_LAUNCH_TIMEOUT=0" : "N2T_LAUNCH_TIMEOUT=73";
        char *args[] = {(char *)binary, (char *)modes[i], "fd:3,4", NULL};
        posix_spawn_file_actions_t actions;
        assert(!posix_spawn_file_actions_init(&actions));
        assert(!posix_spawn_file_actions_addclose(&actions, fileno(out)));
        assert(!posix_spawn_file_actions_adddup2(&actions, output, STDOUT_FILENO));
        assert(!posix_spawn_file_actions_adddup2(&actions, manager, 3));
        assert(!posix_spawn_file_actions_adddup2(&actions, producer, 4));
        pid_t pid;
        assert(!posix_spawn(&pid, binary, &actions, NULL, args, env));
        assert(!posix_spawn_file_actions_destroy(&actions));
        close(output);
        close(manager);
        close(producer);
        close(mgr[i]);
        close(ui[i]);
        bool sent = false, resized = false, ready = false;
        uint32_t preview = 0;
        uint64_t revision = 0, epoch = 0, sent_epoch = 0;
        for (;;) {
            n2t_header h = next(v, &data, &len);
            if (h.opcode == N2T_OP_FRAME_COMMIT) {
                n2t_frame_commit f;
                assert(n2t_decode_frame_commit(&f, data, len) == (int)len);
                assert(!n2t_client_frame_ack(v, h.target_id, f.sequence, 1));
                if (preview && h.target_id == preview && f.sequence == 2)
                    assert(!n2t_client_desktop_output_size(v, &(n2t_desktop_output_size){400, 240, 1}));
            } else if (h.opcode == N2T_OP_DESKTOP_SCENE) {
                n2t_desktop_scene scene;
                assert(n2t_decode_desktop_scene(&scene, data, len) == (int)len);
                revision = scene.revision;
                epoch = scene.input_epoch;
                if (!scene.nodes.len) continue;
                n2t_desktop_node node;
                assert(n2t_decode_desktop_node(&node, scene.nodes.data, scene.nodes.len) > 0);
                if (node.generation != original) ready = true;
                if (sent && scene.layers.len == 40 && scene.input_epoch != sent_epoch) {
                    if (!i)
                        original = node.generation;
                    else
                        assert(node.generation == original);
                    break;
                }
                if (scene.layers.len == 80) {
                    assert(i == 1);
                    if (scene.width == 400 && scene.height == 240) resized = true;
                    n2t_desktop_layer layer;
                    assert(n2t_decode_desktop_layer(&layer, scene.layers.data + 40, 40) == 40);
                    if (!preview) {
                        preview = layer.root_stream_id;
                        assert(!n2t_client_send_draw_list(app, surface.surface_id, &b));
                        assert(!n2t_client_frame_commit(app, surface.surface_id, 2));
                        assert(!n2t_client_flush(app, 1000));
                    }
                }
            }
            if (!sent && ready && revision && (i != 1 || resized)) {
                if (i == 2 || i == 3) {
                    for (int code = i == 2 ? 81 : 40;; code = 40) {
                        int n = n2t_encode_key_event(
                            body, sizeof body, &(n2t_key_event){code, 0, N2T_KEY_ACTION_PRESS});
                        assert(n > 0 && !n2t_client_desktop_input(
                                            v, &(n2t_desktop_input){
                                                   revision, epoch, N2T_OP_KEY_EVENT, {body, n}}));
                        if (code == 40) break;
                    }
                }
                int n = n2t_encode_key_event(
                    body, sizeof body, &(n2t_key_event){i ? 41 : 40, 0, N2T_KEY_ACTION_PRESS});
                assert(n > 0 &&
                       !n2t_client_desktop_input(
                           v, &(n2t_desktop_input){revision, epoch, N2T_OP_KEY_EVENT, {body, n}}));
                sent = true;
                sent_epoch = epoch;
            }
        }
        int status;
        assert(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && !WEXITSTATUS(status));
        rewind(out);
        assert(fgets(results[i], sizeof results[i], out) && fgetc(out) == EOF && feof(out));
        if (i) assert(!strcmp(results[i], "cancel\n"));
        fclose(out);
    }
    free(env);
    pick_first(replacement, original, results[0]);
    n2t_draw_builder_free(&b);
    n2t_server_stop(s);
    assert(!pthread_join(thread, NULL));
    assert(launches == 2);
    n2t_client_destroy(app);
    n2t_client_destroy(v);
    n2t_server_destroy(s);
    n2t_server_config_free(&cfg);
}
#endif

int main(int argc, char **argv)
{
#ifdef N2T_PICKER_INTEGRATION
    assert(argc == 2);
    integration(argv[1]);
#else
    if (argc == 3 && !strcmp(argv[1], "_picker_list")) return fake_list(argv[2]);
    hosted_clicks(PICKER_RUNNING);
    hosted_clicks(PICKER_TREE);
    hosted_card_clicks(false);
    hosted_card_clicks(true);
    attach_refresh();
    overview_attention();
    pid_t pid = fork();
    assert(pid >= 0);
    if (!pid) {
        cross_host(argv[0]);
        _exit(0);
    }
    int status;
    assert(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && !WEXITSTATUS(status));
    folder_rows();
    bridge_arguments();
    favorite_launch();
#endif
    assert(!setenv("N2T_THEME", "fg=000000ff,status_bg=000000ff,status_fg=ffffffff", 1));
    hosted_lists();
    ungrouped_pin();
    assert(!unsetenv("N2T_THEME"));
    overview_grid();
    assert(!setenv("N2T_THEME", "tab_fg=fedcbaff,status_fg=ffffffff", 1));
    assert(!setenv("N2T_PICKER_COLORS", "selected_fg=123456ff", 1));
    hosted_origin();
    assert(!unsetenv("N2T_PICKER_COLORS") && !unsetenv("N2T_THEME"));
    grouped_merge();
    merge_rollback();
    hosted_tree();
    hosted_overview();
    ranking();
    editing();
    navigation();
    picker_colors();
    rendering();
    grapheme_rendering();
    puts("picker: ranking, editing, navigation, rendering and desktop modes passed");
    return 0;
}
