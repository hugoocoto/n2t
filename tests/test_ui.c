#include "n2t_prompt.h"
#include "n2t_ui.h"
#include "n2t_utf8.h"

#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

static n2t_ui ui;
static n2t_draw_builder builder;
static n2t_draw_command cmds[128];
static size_t used, frames, total, peak;

static void begin(void) { n2t_ui_begin(&ui, &builder, 200, 160); }

/* Keep decoded slices only until the next begin. */
static void decode(void)
{
    n2t_bytes bytes;
    n2t_draw_iter it;
    n2t_draw_command cmd;
    assert(n2t_draw_builder_finish(&builder, &bytes) == 0);
    assert(n2t_draw_iter_init(&it, bytes.data, bytes.len) == 0);
    size_t depth = 0;
    used = peak = 0;
    int rc;
    while ((rc = n2t_draw_iter_next(&it, &cmd)) == 1) {
        assert(used < sizeof cmds / sizeof *cmds);
        if (!used) {
            assert(cmd.header.opcode == N2T_DRAW_CLEAR);
            assert(cmd.body.clear.color == ui.theme.bg);
        } else
            assert(cmd.header.opcode != N2T_DRAW_CLEAR);
        if (cmd.header.opcode == N2T_DRAW_CLIP_PUSH) {
            if (++depth > peak)
                peak = depth;
        }
        if (cmd.header.opcode == N2T_DRAW_CLIP_POP) {
            assert(depth);
            --depth;
        }
        assert(it.depth == depth);
        cmds[used++] = cmd;
    }
    assert(rc == 0 && !it.remaining && !depth && used);
    ++frames;
    total += used;
}

static void finish(void)
{
    assert(n2t_ui_end(&ui) == 0);
    decode();
}

static n2t_draw_command nth(int op, size_t index)
{
    for (size_t i = 0; i < used; ++i)
        if (cmds[i].header.opcode == op && index-- == 0)
            return cmds[i];
    assert(0);
    return (n2t_draw_command){0};
}

static n2t_draw_text_run run(size_t i, const char *s)
{
    n2t_draw_text_run t = nth(N2T_DRAW_TEXT_RUN, i).body.text_run;
    assert(t.text.len == strlen(s) && !memcmp(t.text.data, s, t.text.len));
    return t;
}

static void pointer(uint8_t action, float x, float y)
{
    n2t_ui_feed_pointer(&ui, &(n2t_pointer_event){.action = action, .x = x, .y = y, .button = 1});
}
static void click(float x, float y)
{
    pointer(N2T_POINTER_ACTION_PRESS, x, y);
    pointer(N2T_POINTER_ACTION_RELEASE, x, y);
}
static void key(uint32_t usage, uint16_t mods)
{
    n2t_ui_feed_key(&ui, &(n2t_key_event){usage, mods, N2T_KEY_ACTION_PRESS});
}
static void type(const char *s)
{
    n2t_ui_feed_text(&ui, &(n2t_text_input){{s, (uint32_t)strlen(s)}});
}

static bool checked;
static uint32_t controls(bool clicked, bool changed)
{
    begin();
    assert(n2t_ui_button(&ui, 1, "Go") == clicked);
    assert(n2t_ui_checkbox(&ui, 2, "Pin", &checked) == changed);
    finish();
    run(0, "Go");
    assert(run(1, "Pin").color == ui.theme.fg);
    return nth(N2T_DRAW_ROUNDED_RECT, 0).body.rounded_rect.color;
}

static void test_controls(void)
{
    n2t_ui_init(&ui, NULL, 8, 16);
    assert(ui.theme.bg == N2T_GOGH_BASE00);
    assert(controls(false, false) == N2T_GOGH_BASE02);
    pointer(N2T_POINTER_ACTION_MOVE, 10, 10);
    assert(controls(false, false) == n2t_theme_gogh().accent);
    pointer(N2T_POINTER_ACTION_PRESS, 10, 10);
    assert(controls(false, false) == N2T_GOGH_BASE06);
    controls(false, false);
    pointer(N2T_POINTER_ACTION_RELEASE, 10, 10);
    controls(true, false);
    controls(false, false);
    key(0x28, 0);
    controls(true, false);
    key(0x2c, 0);
    controls(true, false);
    n2t_ui_feed_key(&ui, &(n2t_key_event){0x2c, 0, N2T_KEY_ACTION_RELEASE});
    controls(false, false);
    pointer(N2T_POINTER_ACTION_PRESS, 10, 10);
    controls(false, false);
    pointer(N2T_POINTER_ACTION_RELEASE, 10, 30);
    pointer(N2T_POINTER_ACTION_LEAVE, 0, 0);
    controls(false, false);
    assert(!checked);
    pointer(N2T_POINTER_ACTION_PRESS, 10, 30);
    pointer(N2T_POINTER_ACTION_LEAVE, 0, 0);
    pointer(N2T_POINTER_ACTION_RELEASE, 10, 30);
    controls(false, false);
    click(10, 30);
    pointer(N2T_POINTER_ACTION_LEAVE, 0, 0);
    controls(false, true);
    assert(checked);
    controls(false, false);
    key(0x2c, 0);
    controls(false, true);
    assert(!checked);
    key(0x2c, 0);
    pointer(N2T_POINTER_ACTION_PRESS, 10, 10);
    pointer(N2T_POINTER_ACTION_RELEASE, 10, 90);
    controls(false, true);
    key(0x28, 0);
    pointer(N2T_POINTER_ACTION_PRESS, 10, 30);
    pointer(N2T_POINTER_ACTION_RELEASE, 10, 90);
    key(0x2c, 0);
    controls(true, true);
    assert(!checked);
}

static char buf[8];
static void field(int result, const char *expected)
{
    begin();
    assert(n2t_ui_text_input(&ui, 3, buf, sizeof buf, "Name") == result);
    finish();
    assert(!strcmp(buf, expected));
    run(0, *expected ? expected : "Name");
}

static void test_edit(void)
{
    n2t_ui_init(&ui, NULL, 8, 16);
    type("ignored");
    field(0, "");
    click(5, 5);
    field(0, "");
    type("é");
    field(1, "é");
    key(0x2a, 0);
    field(1, "");
    type("Aé");
    type("🐈");
    field(1, "Aé🐈");
    n2t_draw_fill_rect cursor = nth(N2T_DRAW_FILL_RECT, 0).body.fill_rect;
    assert(cursor.x == 36 && cursor.w == 1 && cursor.color == N2T_GOGH_BASE06);
    type("x");
    field(0, "Aé🐈");
    key(0x2a, 0);
    field(1, "Aé");
    key(0x2a, 0);
    type("猫");
    field(1, "A猫");
    type("🐈");
    field(0, "A猫");
    key(0x18, N2T_MODIFIER_CTRL);
    field(1, "");
    key(0x2a, 0);
    field(0, "");
    type("\xed\xa0\x80\xc0\x80\nhi\xf0");
    key(0x28, 0);
    field(2, "hi");
    field(0, "hi");
    click(5, 90);
    type("no");
    field(0, "hi");
}

static void fields(char values[2][16], int first, int second, const char *a, const char *b)
{
    begin();
    assert(n2t_ui_text_input(&ui, 1, values[0], sizeof values[0], NULL) == first);
    assert(n2t_ui_text_input(&ui, 2, values[1], sizeof values[1], NULL) == second);
    finish();
    assert(!strcmp(values[0], a) && !strcmp(values[1], b));
}

static void test_input_order(void)
{
    n2t_ui_init(&ui, NULL, 8, 16);
    char values[2][16] = {"A", "B"};
    type("ignored");
    click(5, 5);
    type("é");
    fields(values, 1, 0, "Aé", "B");

    key(0x2a, 0);
    type("猫");
    key(0x28, 0);
    click(5, 30);
    key(0x18, N2T_MODIFIER_CTRL);
    type("b");
    fields(values, 2, 1, "A猫", "b");

    type("1");
    click(5, 5);
    type("2");
    click(5, 30);
    type("3");
    fields(values, 1, 1, "A猫2", "b13");

    key(0x28, 0);
    click(5, 5);
    type("4");
    key(0x28, 0);
    fields(values, 2, 2, "A猫24", "b13");

    type("5");
    pointer(N2T_POINTER_ACTION_PRESS, 5, 30);
    pointer(N2T_POINTER_ACTION_LEAVE, 0, 0);
    type("ignored");
    fields(values, 1, 0, "A猫245", "b13");

    click(5, 5);
    type("6");
    click(5, 30);
    type("7");
    click(5, 5);
    type("8");
    click(5, 90);
    type("ignored");
    fields(values, 1, 1, "A猫24568", "b137");

    for (size_t i = 0; i < 4095; ++i) {
        click(5, 5);
        key(0x18, N2T_MODIFIER_CTRL);
    }
    click(5, 30);
    type("zé");
    fields(values, 1, 1, "", "b137z");
}

static float scroll;
static int selected = -1;
static void list(size_t count, bool change, int index, float offset)
{
    const char *items[] = {"a", "b", "c", "d", "e", "f"};
    begin();
    assert(n2t_ui_scroll_list(&ui, 4, items, count, &selected, &scroll, 40) == change);
    finish();
    assert(selected == index && scroll == offset && peak == 1);
    n2t_draw_clip_push clip = nth(N2T_DRAW_CLIP_PUSH, 0).body.clip_push;
    assert(clip.w == 200 && clip.h == 40);
    if (count)
        run(0, items[(size_t)(offset / 20)]);
}

static void wheel(float dy) { n2t_ui_feed_scroll(&ui, &(n2t_scroll_event){.dy = dy}); }

static void test_list(void)
{
    n2t_ui_init(&ui, NULL, 8, 16);
    pointer(N2T_POINTER_ACTION_MOVE, 10, 70);
    wheel(-1);
    list(6, false, -1, 0);
    pointer(N2T_POINTER_ACTION_MOVE, 10, 15);
    wheel(-1.5f);
    list(6, false, -1, 30);
    assert(run(0, "b").y == -8);
    list(6, false, -1, 30);
    click(10, 15);
    list(6, true, 2, 30);
    click(10, 15);
    list(6, false, 2, 30);
    key(0x51, 0);
    list(6, true, 3, 40);
    key(0x52, 0);
    key(0x52, 0);
    list(6, true, 1, 20);
    wheel(-99);
    list(6, false, 1, 80);
    click(10, 35);
    list(6, true, 5, 80);
    key(0x51, 0);
    list(6, false, 5, 80);
    wheel(99);
    list(6, false, 5, 0);
    scroll = 999;
    list(2, true, 1, 0);
    list(0, true, -1, 0);
    key(0x51, 0);
    click(10, 5);
    key(0x51, 0);
    list(6, true, 1, 0);
}

static void test_layout(void)
{
    n2t_theme theme = n2t_theme_gogh();
    theme.bg = 0x123456ff;
    theme.status_fg = 0xffffffff;
    n2t_ui_init(&ui, &theme, 8, 16);
    begin();
    n2t_ui_begin_panel(&ui, "Panel", 10, 8, 180, 144);
    n2t_ui_begin_row(&ui, 80, 2, 6);
    n2t_ui_begin_column(&ui, 60, 3, 5);
    n2t_ui_label(&ui, "A", theme.fg);
    n2t_ui_label(&ui, "B", theme.fg);
    n2t_ui_end_column(&ui);
    n2t_ui_begin_column(&ui, 0, 0, 0);
    n2t_ui_scroll_list(&ui, 5, NULL, 0, &selected, &scroll, 36);
    n2t_ui_checkbox(&ui, 8, "Pin", &checked);
    n2t_ui_end_column(&ui);
    n2t_ui_end_row(&ui);
    n2t_ui_label(&ui, "C", theme.fg);
    n2t_ui_end_panel(&ui);
    finish();
    assert(cmds[0].body.clear.color == theme.bg && peak == 2);
    n2t_draw_clip_push p = nth(N2T_DRAW_CLIP_PUSH, 0).body.clip_push;
    assert(p.x == 10 && p.y == 8 && p.w == 180 && p.h == 144);
    assert(run(0, "Panel").x == 18);
    assert(run(1, "A").x == 23 && run(1, "A").y == 41);
    assert(run(2, "B").y == 62 && run(4, "C").y == 120);
    assert(run(3, "Pin").color == theme.status_fg);
    p = nth(N2T_DRAW_CLIP_PUSH, 1).body.clip_push;
    assert(p.x == 86 && p.y == 38 && p.w == 94 && p.h == 36);

    for (int i = 0; i < 4; ++i) {
        if (i == 3)
            key(0x28, 0);
        if (i == 1 || i == 3)
            click(10, 10);
        if (i == 2)
            click(100, 80);
        begin();
        assert(!n2t_ui_button(&ui, 6, "Behind"));
        n2t_ui_begin_modal(&ui, "Title", 120, 80);
        assert(n2t_ui_button(&ui, 7, "OK") == (i >= 2));
        n2t_ui_end_modal(&ui);
        finish();
        n2t_draw_fill_rect dim = nth(N2T_DRAW_FILL_RECT, 0).body.fill_rect;
        assert(dim.w == 200 && dim.h == 160 && n2t_rgba_a(dim.color) == 153);
        n2t_draw_rounded_rect card = nth(N2T_DRAW_ROUNDED_RECT, 1).body.rounded_rect;
        assert(card.x == 40 && card.y == 40 && card.w == 120 && card.h == 80 && card.radius > 0);
        assert(peak == 1 && run(1, "Title").y == 48);
    }
}

static void test_clipping(void)
{
    n2t_ui_init(&ui, NULL, 8, 16);
    for (int i = 0; i < 2; ++i) {
        /* The inner panel extends past the outer panel's right edge. */
        click(i ? 70 : 110, 30);
        if (!i)
            key(0x28, 0);
        begin();
        n2t_ui_begin_panel(&ui, NULL, 0, 0, 80, 80);
        n2t_ui_begin_panel(&ui, NULL, 40, 10, 100, 60);
        assert(n2t_ui_button(&ui, 1, "Apply") == (i == 1));
        n2t_ui_end_panel(&ui);
        n2t_ui_end_panel(&ui);
        finish();
        assert(peak == 2);
    }

    char value[16] = "abc猫é";
    click(5, 5);
    begin();
    n2t_ui_begin_column(&ui, 25, 0, 0);
    assert(!n2t_ui_text_input(&ui, 2, value, sizeof value, NULL));
    n2t_ui_end_column(&ui);
    finish();
    assert(run(0, "é").x == 4);
    assert(nth(N2T_DRAW_FILL_RECT, 0).body.fill_rect.x == 12);
    assert(!strcmp(value, "abc猫é"));
}

static void test_charts(void)
{
    n2t_ui_init(&ui, NULL, 8, 16);
    float v[] = {-5, 5, 15};
    uint32_t color = N2T_GOGH_BASE0B;
    begin();
    n2t_ui_sparkline(&ui, v, 3, 0, 10, 21, color);
    n2t_ui_progress_bar(&ui, 0.25f, "25%", color);
    n2t_ui_progress_bar(&ui, 2, NULL, color);
    n2t_ui_progress_bar(&ui, -1, NULL, color);
    n2t_ui_sparkline(&ui, NULL, 0, 0, 1, 10, color);
    n2t_ui_sparkline(&ui, v, 3, 1, 1, 10, color);
    finish();
    assert(used == 9);
    n2t_draw_line a = nth(N2T_DRAW_LINE, 0).body.line, b = nth(N2T_DRAW_LINE, 1).body.line;
    assert(a.x1 == 0.5f && a.y1 == 20.5f && a.x2 == 100 && a.y2 == 10.5f);
    assert(a.width == 1 && a.color == color && a.x2 == b.x1 && a.y2 == b.y1);
    assert(b.x2 == 199.5f && b.y2 == 0.5f);
    n2t_draw_rounded_rect bar = nth(N2T_DRAW_ROUNDED_RECT, 1).body.rounded_rect;
    assert(bar.w == 50 && bar.y == 21 && bar.color == color);
    assert(run(0, "25%").x == 88);
    assert(nth(N2T_DRAW_ROUNDED_RECT, 3).body.rounded_rect.w == 200);
}

static void test_grid(void)
{
    assert(unsetenv("N2T_TERM_CELL_W") == 0);
    assert(unsetenv("N2T_TERM_CELL_H") == 0);
    assert(setenv("N2T_TERM_FONT_SIZE", "29", 1) == 0);
    n2t_grid g = n2t_grid_env();
    assert(g.cw == 15 && g.ch == 37);
    assert(setenv("N2T_TERM_FONT_SIZE", "16", 1) == 0);
    g = n2t_grid_env();
    assert(g.cw == 8 && g.ch == 20);
    assert(unsetenv("N2T_TERM_FONT_SIZE") == 0);
    g = n2t_grid_env();
    assert(g.cw == 10 && g.ch == 20);
    assert(setenv("N2T_TERM_CELL_W", "13", 1) == 0);
    const char *invalid[] = {"", "-1", "0", "24px", " 24", "65536", "999999999999"};
    for (size_t i = 0; i < sizeof invalid / sizeof *invalid; ++i) {
        assert(setenv("N2T_TERM_CELL_H", invalid[i], 1) == 0);
        g = n2t_grid_env();
        assert(g.cw == 10 && g.ch == 20);
    }
    assert(setenv("N2T_TERM_CELL_H", "25", 1) == 0);
    g = n2t_grid_env();
    assert(g.cw == 13 && g.ch == 25);
    assert(n2t_grid_cols(g, 51) == 3 && n2t_grid_rows(g, 50) == 2);
    assert(!n2t_grid_cols(g, -13) && !n2t_grid_rows(g, 24));

    n2t_ui_init(&ui, NULL, 0, 0);
    begin();
    n2t_ui_label(&ui, "first", ui.theme.fg);
    n2t_ui_label(&ui, "second", ui.theme.fg);
    int x = n2t_grid_x(g, 3), y = n2t_grid_y(g, 2);
    assert(n2t_grid_fill(&builder, x, y, g.cw, g.ch, ui.theme.bg) == 0);
    assert(n2t_grid_span(&builder, x, y, "éx", 2, ui.theme.fg) == 0);
    finish();
    assert(run(1, "second").y == 25);
    n2t_draw_text_run t = run(2, "é");
    assert(t.x == 39 && t.y == 50 && !t.font_id && !t.size && t.color == ui.theme.fg);
    n2t_draw_fill_rect box = nth(N2T_DRAW_FILL_RECT, 0).body.fill_rect;
    assert(box.x == t.x && box.y == t.y && box.w == 13 && box.h == 25);
}

static int prompt_key(n2t_prompt *p, uint32_t usage, uint8_t action)
{
    uint8_t data[7];
    n2t_key_event event = {usage, 0, action};
    assert(n2t_encode_key_event(data, sizeof data, &event) == (int)sizeof data);
    n2t_header h = {.opcode = N2T_OP_KEY_EVENT};
    return n2t_prompt_event(p, h, data, sizeof data);
}

static void test_prompt(void)
{
    n2t_prompt p = {0};
    uint8_t data[32] = {0};
    n2t_header h = {.opcode = N2T_OP_KEY_EVENT};
    assert(n2t_prompt_event(&p, h, data, 6) == -EPROTO);
    assert(prompt_key(&p, 0x28, N2T_KEY_ACTION_PRESS) == 0);

    h.opcode = N2T_OP_TEXT_INPUT;
    n2t_text_input text = {{"Aé🐈", 7}};
    int len = n2t_encode_text_input(data, sizeof data, &text);
    assert(len > 0);
    assert(n2t_prompt_event(&p, h, data, len - 1) == -EPROTO);
    assert(n2t_prompt_event(&p, h, data, len + 1) == -EPROTO);
    assert(!*p.value);
    assert(n2t_prompt_event(&p, h, data, len) == N2T_PROMPT_REDRAW);
    data[len - 1] = 0xff;
    assert(n2t_prompt_event(&p, h, data, len) == 0);
    assert(!strcmp(p.value, "Aé🐈"));
    assert(prompt_key(&p, 0x2a, N2T_KEY_ACTION_PRESS) == N2T_PROMPT_REDRAW);
    assert(!strcmp(p.value, "Aé"));

    n2t_ui_init(&ui, NULL, 0, 0);
    assert(n2t_prompt_draw(&p, &builder, 1024, 480, "Open", NULL) == 0);
    decode();
    assert(peak == 1);
    run(0, "Open");
    assert(run(1, "Aé").color == ui.theme.fg);
    assert(run(2, "Enter to open    Ctrl+U to clear    Esc to cancel").color == ui.theme.status_fg);
    assert(n2t_prompt_draw(&p, &builder, 1024, 480, "Open", "Missing") == 0);
    decode();
    assert(run(2, "Missing").color == N2T_GOGH_BASE08);
    assert(prompt_key(&p, 0x28, N2T_KEY_ACTION_PRESS) == N2T_PROMPT_SUBMIT);
    assert(prompt_key(&p, 0x29, N2T_KEY_ACTION_RELEASE) == 0);
    assert(prompt_key(&p, 0x29, N2T_KEY_ACTION_PRESS) == N2T_PROMPT_CANCEL);
    assert(!strcmp(p.value, "Aé"));
}

static void test_confirm(void)
{
    bool yes = false;
    assert(n2t_ui_confirm_key(28, 0, &yes) == N2T_CONFIRM_YES);
    assert(n2t_ui_confirm_key(28, N2T_MODIFIER_SHIFT, &yes) == N2T_CONFIRM_YES);
    assert(n2t_ui_confirm_key(28, N2T_MODIFIER_CTRL, &yes) == N2T_CONFIRM_NONE);
    assert(n2t_ui_confirm_key(17, 0, &yes) == N2T_CONFIRM_NO);
    assert(n2t_ui_confirm_key(17, N2T_MODIFIER_SHIFT, &yes) == N2T_CONFIRM_NO);
    assert(n2t_ui_confirm_key(41, 0, &yes) == N2T_CONFIRM_NO);
    assert(n2t_ui_confirm_key(40, 0, &yes) == N2T_CONFIRM_NO);
    assert(n2t_ui_confirm_key(79, 0, &yes) == N2T_CONFIRM_CHANGED && yes);
    assert(n2t_ui_confirm_key(40, 0, &yes) == N2T_CONFIRM_YES);
    assert(n2t_ui_confirm_key(88, 0, &yes) == N2T_CONFIRM_YES);
    assert(n2t_ui_confirm_key(80, 0, &yes) == N2T_CONFIRM_CHANGED && !yes);
    assert(n2t_ui_confirm_key(43, 0, &yes) == N2T_CONFIRM_CHANGED && yes);

    n2t_ui_init(&ui, NULL, 10, 20);
    n2t_ui_begin(&ui, &builder, 640, 40);
    assert(n2t_ui_confirm_modal(&ui, "Title", "Question?\nWarning", true) == N2T_CONFIRM_NONE);
    assert(!ui.modal);
    finish();
    run(0, "Resize to confirm or Esc to cancel");
    for (int i = 0; i <= 2; ++i) {
        if (i) {
            n2t_draw_rounded_rect button = nth(N2T_DRAW_ROUNDED_RECT, i).body.rounded_rect;
            click(button.x + 4, button.y + 4);
        }
        n2t_ui_begin(&ui, &builder, 640, 480);
        assert(n2t_ui_confirm_modal(&ui, "Title", "Question?\nWarning", i == 2) ==
               (i == 0 ? N2T_CONFIRM_NONE : i == 1 ? N2T_CONFIRM_NO : N2T_CONFIRM_YES));
        finish();
        run(0, "Title");
        assert(run(1, "Question?").color == ui.theme.status_fg);
        assert(run(2, "Warning").color == ui.theme.status_fg);
        run(3, "Enter: confirm  y: Yes  n/Esc: No");
        run(4, i == 2 ? "No" : "[No]");
        run(5, i == 2 ? "[Yes]" : "Yes");
    }
}

int main(void)
{
    assert(n2t_draw_builder_init(&builder) == 0);
    const char *mixed = "é猫👩‍💻🇪🇸";
    assert(n2t_utf8_width(mixed, strlen(mixed)) == 7);
    assert(n2t_utf8_fit(mixed, strlen(mixed), 4) == strlen("é猫"));
    assert(n2t_utf8_prev(mixed, strlen(mixed)) == strlen("é猫👩‍💻"));
    assert(!n2t_utf8_valid("\xf0\x9f", 2));
    assert(!setenv("N2T_THEME", "fg=01020304,tab_pin=11223344,base05=12345678,base0B=ffeeddff,"
                                "base01=abcdef99,base0f=998877ff,bg=bad,unknown=01234567", 1));
    n2t_ui_init(&ui, NULL, 10, 20);
    assert(ui.theme.bg == N2T_GOGH_BASE00 && ui.theme.fg == 0x01020304);
    assert(ui.theme.status_fg == 0x12345678 && ui.theme.tab_bg == 0xabcdef99);
    assert(ui.theme.base[11] == 0xffeeddff && ui.theme.tab_pin == 0x11223344);
    assert(ui.theme.tab_active == 0x998877ff);
    assert(!unsetenv("N2T_THEME"));
    test_controls();
    test_edit();
    test_input_order();
    test_list();
    test_layout();
    test_clipping();
    test_charts();
    test_grid();
    assert(!setenv("N2T_THEME", "bg=ffffffff,fg=000000ff,status_bg=000000ff,status_fg=ffffffff", 1));
    test_prompt();
    test_confirm();
    assert(!unsetenv("N2T_THEME"));
    n2t_draw_builder_free(&builder);
    printf("UI passed: %zu frames, %zu decoded commands, all clips balanced\n", frames, total);
    return 0;
}
