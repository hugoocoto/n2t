#define _GNU_SOURCE
#include "../plugins/tabs/tabs_core.h"
#include "n2t_client.h"
#include "n2t_commands.h"
#include "n2t_server.h"
#include "n2t_scene.h"
#include "n2t_utf8.h"
#include <assert.h>
#include "badge.h"
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "n2t_fd_internal.h"
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#define check_strip(state, width, ...) \
    verify_strip(state, width, 0x262522ff, n2t_theme_env().tab_fg, 0, n2t_grid_env(), \
                 (const char *[]){__VA_ARGS__, NULL})

static void verify_strip(tabs_state *s, int width, uint32_t active, uint32_t badge_fg,
                         int accent_y, n2t_grid grid, const char **labels)
{
    n2t_draw_builder draw;
    n2t_bytes payload;
    assert(!n2t_draw_builder_init(&draw) && !tabs_draw(s, width, 480, &draw));
    assert(!n2t_draw_builder_finish(&draw, &payload));
    n2t_draw_iter it;
    assert(!n2t_draw_iter_init(&it, payload.data, payload.len));
    n2t_draw_command c;
    int right = 0, accents = 0, markers = 0, badges = 0, borders = 0, separators = 0;
    int active_x = -1, active_w = 0, badge_end = 0;
    n2t_draw_clip_push clip = {0};
    n2t_theme theme = n2t_theme_env();
    while (n2t_draw_iter_next(&it, &c) > 0) {
        if (c.header.opcode == N2T_DRAW_CLIP_PUSH)
            clip = c.body.clip_push;
        if (c.header.opcode == N2T_DRAW_FILL_RECT) {
            n2t_draw_fill_rect r = c.body.fill_rect;
            assert(r.x >= 0 && r.x + r.w <= (unsigned)width);
            assert(r.y >= 0 && r.y + r.h <= tabs_strip_height());
            if (r.color == 0x2c2a26ff && !r.y) {
                assert(!r.x && !r.y && r.w == (unsigned)width && r.h == 1);
                borders++;
            } else if (r.color == active) {
                active_x = r.x;
                active_w = r.w;
            } else if (r.color == 0xdf91acff) {
                assert(r.x == active_x && r.w == (unsigned)active_w && r.y == accent_y && r.h == 2);
                accents++;
            } else if (r.color == 0x2c2a26ff) {
                assert(r.w == 1);
                separators++;
            } else if (r.color == s->origin.color) {
                assert(!r.x);
                badge_end = r.w;
                badges++;
            } else if (r.color != N2T_ORIGIN_RO_COLOR) {
                assert(r.color == 0x161615ff && r.w == (unsigned)width);
            }
            if (r.color == N2T_ORIGIN_RO_COLOR) {
                assert(r.x >= right && r.w == (unsigned)(4 * grid.cw));
                markers++;
            }
        }
        /* TEXT_RUN uses viewer metrics and can disappear inside a smaller producer clip. */
        assert(c.header.opcode != N2T_DRAW_TEXT_RUN);
        if (c.header.opcode != N2T_DRAW_CELL_GRID_DELTA) continue;
        char label[sizeof s->origin.label];
        n2t_draw_text_run t = badge_run(&it, c.body.cell_grid_delta, grid, label);
        assert(it.depth == 1 && clip.x == t.x && clip.y == t.y && (int)clip.h == grid.ch);
        assert(clip.y == (int)(tabs_strip_height() - clip.h) / 2);
        if (badge_end) {
            assert(clip.x == (width <= 136 ? 5 : 10));
            assert(2 * clip.x + (int)clip.w == badge_end && t.color == badge_fg);
            assert((int)clip.w == n2t_utf8_width(t.text.data, t.text.len) * grid.cw);
            badge_end = 0;
        }
        const char *expected = *labels++;
        assert(expected && t.text.len == strlen(expected));
        assert(!memcmp(t.text.data, expected, t.text.len));
        assert(t.x >= right);
        right = t.x + n2t_utf8_width(t.text.data, t.text.len) * grid.cw;
        assert(right <= width && right <= clip.x + (int)clip.w);
        if (!strcmp(expected, "◆")) assert(t.color == 0xa9b665ff);
        else if (!strcmp(expected, "*")) assert(t.color == 0x112233ff);
        else if (!strcmp(expected, "[RO]")) assert(--markers == 0 && t.color == badge_fg);
        else if (*expected >= '1' && *expected <= '9')
            assert(t.color == (t.x >= active_x && t.x < active_x + active_w ?
                               theme.tab_fg : 0x928374ff));
    }
    assert(!*labels && !markers && accents == 1 && borders == 1);
    assert(badges == (s->origin.kind != N2T_ORIGIN_LOCAL || s->origin.read_only));
    assert(separators == (width == 900));
    if (!badges) {
        const char *pin = getenv("N2T_TABS_PIN");
        if (pin && !*pin)
            assert(active_x == 400 && active_w == 110);
        else
            assert(active_x == 421 && active_w == 131);
    }
    n2t_draw_builder_free(&draw);
}

static void verify_colors(tabs_state *s)
{
    assert(!setenv("N2T_THEME", "tab_active=111111ff,tab_pin=222222ff,accent=333333ff", 1));
    assert(!setenv("N2T_TABS_COLORS", "active_bg=01020344,indicator=040506ff,readonly_badge=ffffffff", 1));
    n2t_draw_builder draw;
    n2t_bytes data;
    assert(!n2t_draw_builder_init(&draw) && !tabs_draw(s, 900, 480, &draw));
    assert(!n2t_draw_builder_finish(&draw, &data));
    n2t_draw_iter it;
    assert(!n2t_draw_iter_init(&it, data.data, data.len));
    n2t_draw_command c;
    bool active = false, indicator = false, pin = false, badge = false, contrast = false;
    while (n2t_draw_iter_next(&it, &c) > 0) {
        if (c.header.opcode == N2T_DRAW_FILL_RECT) {
            active |= c.body.fill_rect.color == 0x01020344;
            indicator |= c.body.fill_rect.color == 0x040506ff;
            badge |= c.body.fill_rect.color == 0xffffffff;
        } else if (c.header.opcode == N2T_DRAW_CELL_GRID_DELTA) {
            char label[sizeof s->origin.label];
            n2t_draw_text_run t = badge_run(&it, c.body.cell_grid_delta, n2t_grid_env(), label);
            label[t.text.len] = 0;
            if (!strcmp(label, "◆")) pin = t.color == 0x222222ff;
            if (!strcmp(label, "[RO]")) contrast = t.color == 0x000000ff;
        }
    }
    assert(active && indicator && pin && badge && contrast);
    n2t_draw_builder_free(&draw);
    assert(!unsetenv("N2T_TABS_COLORS") && !unsetenv("N2T_THEME"));
}

static void verify_layout(const tabs_state *s, bool hidden)
{
    uint8_t sources[80], stack[154];
    n2t_desktop_source src = {.session_id = s->active.session, .launch_id = {s->active.launch, 16},
                              .surface_id = 1, .generation = 1};
    int n = n2t_encode_desktop_source(sources, sizeof sources, &src);
    assert(n > 0);
    src.surface_id = 2;
    int m = n2t_encode_desktop_source(sources + n, sizeof sources - n, &src);
    assert(m > 0);
    n2t_desktop_event event = {.width = 800, .height = 800 + tabs_strip_height(),
                               .sources = {sources, n + m}};
    n2t_desktop_set_layout layout;
    assert(!tabs_layout(s, &event, 2, stack, &layout));
    assert(layout.surface_id == (s->readonly ? 0u : 1u));
    n2t_desktop_placement app, strip;
    n = n2t_decode_desktop_placement(&app, stack, layout.stack.len);
    assert(n > 0 && app.surface_id == 1 && app.fit == 1);
    if (hidden) {
        assert((uint32_t)n == layout.stack.len && !app.dst_y && app.dst_h == event.height);
        return;
    }
    m = n2t_decode_desktop_placement(&strip, stack + n, layout.stack.len - n);
    assert(m > 0 && strip.surface_id == 2 && strip.fit == 0);
    assert(strip.dst_h == tabs_strip_height() && app.dst_h == 800);

    n2t_surface canvas = {.width = 1200, .height = 800};
    n2t_desktop_layer layer;
    assert(n2t_scene_layer(&canvas, &app, false, event.width, event.height, &layer));
    assert(layer.content_x == 0 && layer.content_y == app.dst_y + 133);
    assert(layer.content_w == 800 && layer.content_h == 533);
}

static void tab_style_test(void)
{
    static tabs_state s;
    s.origin = n2t_origin_parse("unix://", false);
    s.count = 2;
    for (unsigned i = 0; i < s.count; ++i) {
        s.rows[i].member = (tabs_member){.id = {i + 1, {1}}, .mode = N2T_VIEW_MODE_WRITER};
        strcpy(s.rows[i].name, "work");
    }
    s.active = s.rows[0].member.id;
    s.rows[1].member.group = 1;
    verify_layout(&s, false);
    assert(!setenv("N2T_TABS_SHOW_SINGLE", "0", 1));
    verify_layout(&s, true);
    n2t_pointer_event press = {.x = 97, .button = 1, .action = N2T_POINTER_ACTION_PRESS};
    assert(!tabs_pointer(&s, 900, &press) && !s.pressing);
    s.rows[1].member.group = 0;
    verify_layout(&s, false);

    assert(!setenv("N2T_TABS_PADDING", "3", 1));
    assert(!tabs_pointer(&s, 900, &press) && s.drag_id.session == 2);
    assert(!setenv("N2T_TABS_POSITION", "top", 1));
    n2t_draw_builder draw;
    assert(!n2t_draw_builder_init(&draw));
    const char *heights[] = {"0", "5", "99"};
    const unsigned expected[] = {0, 5, tabs_strip_height()};
    for (int i = 0; i < 3; i++) {
        assert(!setenv("N2T_TABS_INDICATOR_HEIGHT", heights[i], 1));
        n2t_bytes data;
        assert(!tabs_draw(&s, 900, 480, &draw) && !n2t_draw_builder_finish(&draw, &data));
        n2t_draw_iter it;
        assert(!n2t_draw_iter_init(&it, data.data, data.len));
        n2t_draw_command c;
        int labels = 0, lines = 0;
        while (n2t_draw_iter_next(&it, &c) > 0) {
            if (c.header.opcode == N2T_DRAW_CELL_GRID_DELTA) {
                assert(c.body.cell_grid_delta.x == 3 + labels * 96);
                labels++;
            }
            if (c.header.opcode == N2T_DRAW_FILL_RECT && c.body.fill_rect.color == n2t_theme_env().accent) {
                n2t_draw_fill_rect r = c.body.fill_rect;
                assert(r.h == expected[i] && r.y + r.h == tabs_strip_height() && r.w == 96);
                lines++;
            }
        }
        assert(labels == 2 && lines == (expected[i] != 0));
    }
    n2t_draw_builder_free(&draw);
    s.rows[1].member.group = 1;
    verify_layout(&s, true);
    assert(!unsetenv("N2T_TABS_SHOW_SINGLE") && !unsetenv("N2T_TABS_POSITION"));
    assert(!unsetenv("N2T_TABS_INDICATOR_HEIGHT") && !unsetenv("N2T_TABS_PADDING"));
}

static void activity_test(void)
{
    static tabs_state s;
    s.count = 2;
    s.active = s.rows[0].member.id = (tabs_id){1, {1}};
    s.rows[0].member.mode = N2T_VIEW_MODE_WRITER;
    s.rows[1].member.id = (tabs_id){2, {2}};
    s.rows[1].member.mode = N2T_VIEW_MODE_WRITER;
    uint8_t data[17] = {1};
    n2t_event_publish event = {{N2T_ACTIVITY_TOPIC, sizeof N2T_ACTIVITY_TOPIC - 1},
                               {data, sizeof data}};
    const char *marks[] = {"", "…", "!", "✓", "×"};
    const int colors[] = {0, 13, 10, 11, 8};
    n2t_draw_builder draw;
    assert(!n2t_draw_builder_init(&draw));
    n2t_grid g = n2t_grid_env();
    for (int i = N2T_ACTIVITY_WORKING; i <= N2T_ACTIVITY_ERROR; i++) {
        data[16] = i;
        assert(!tabs_activity(&s, 2, event)); /* Wrong launch. */
        assert(tabs_activity(&s, 1, event) && !tabs_activity(&s, 1, event));
        n2t_bytes payload;
        assert(!tabs_draw(&s, g.cw, 480, &draw) && !n2t_draw_builder_finish(&draw, &payload));
        n2t_draw_iter it;
        assert(!n2t_draw_iter_init(&it, payload.data, payload.len));
        n2t_draw_command c;
        int badges = 0;
        while (n2t_draw_iter_next(&it, &c) > 0) {
            if (c.header.opcode != N2T_DRAW_CELL_GRID_DELTA) continue;
            char label[32];
            n2t_draw_text_run t = badge_run(&it, c.body.cell_grid_delta, g, label);
            assert(t.x == 0 && t.color == n2t_theme_env().base[colors[i]]);
            assert(t.text.len == strlen(marks[i]) && !memcmp(label, marks[i], t.text.len));
            badges++;
        }
        assert(badges == 1);
        assert(tabs_switch(&s, "2") && tabs_switch(&s, "1"));
        assert(!tabs_activity(&s, 1, event));
        assert(s.rows[0].activity ==
               (i == N2T_ACTIVITY_WORKING ? N2T_ACTIVITY_WORKING : N2T_ACTIVITY_IDLE));
    }
    data[16] = 255;
    assert(!tabs_activity(&s, 1, event));
    data[16] = N2T_ACTIVITY_DONE;
    assert(tabs_activity(&s, 1, event));
    data[16] = N2T_ACTIVITY_IDLE;
    assert(tabs_activity(&s, 1, event) && !s.rows[0].activity);

    /* Spectators and read only viewers must not clear attention badges locally. */
    data[16] = N2T_ACTIVITY_DONE;
    assert(tabs_activity(&s, 1, event));
    s.rows[0].member.mode = N2T_VIEW_MODE_SPECTATOR;
    assert(tabs_focus(&s, 1) && tabs_focus(&s, 0));
    assert(s.rows[0].activity == N2T_ACTIVITY_DONE && !s.rows[0].ack_pending);
    s.rows[0].member.mode = N2T_VIEW_MODE_WRITER;
    s.readonly = true;
    assert(tabs_focus(&s, 1) && tabs_focus(&s, 0));
    assert(s.rows[0].activity == N2T_ACTIVITY_DONE && !s.rows[0].ack_pending);
    s.readonly = false;

    /* Switching away or transferring out before sending an ACK restores the badge. */
    assert(tabs_focus(&s, 1) && tabs_focus(&s, 0));
    assert(s.rows[0].activity == N2T_ACTIVITY_IDLE && s.rows[0].ack_pending);
    assert(tabs_focus(&s, 1));
    assert(s.rows[0].activity == N2T_ACTIVITY_DONE && !s.rows[0].ack_pending);
    assert(tabs_focus(&s, 0));
    assert(s.rows[0].activity == N2T_ACTIVITY_IDLE && s.rows[0].ack_pending);
    tabs_transfer(&s, 0, 1, 0);
    size_t moved = tabs_find(&s, (tabs_id){1, {1}});
    assert(moved < s.count && s.rows[moved].activity == N2T_ACTIVITY_DONE &&
           !s.rows[moved].ack_pending);
    s = (tabs_state){0};
    s.count = 2;
    s.active = s.rows[0].member.id = (tabs_id){1, {1}};
    s.rows[1].member.id = (tabs_id){2, {2}};
    n2t_draw_builder_free(&draw);

    s.count = 5;
    for (size_t i = 0; i < s.count; i++) s.rows[i].member.id.session = i + 1;
    s.rows[1].activity = N2T_ACTIVITY_DONE;
    s.rows[2].activity = N2T_ACTIVITY_WORKING;
    s.rows[3].activity = N2T_ACTIVITY_ATTENTION;
    s.rows[4].activity = N2T_ACTIVITY_ERROR;
    s.rows[4].member.group = TABS_LOOSE;
    s.attention_only = true;
    assert(tabs_overview_selection(&s) == 1);
    uint16_t group;
    size_t pos;
    assert(tabs_direction(&s, 1, "right", false, &group, &pos) && pos == 3);
    assert(tabs_direction(&s, 3, "down", false, &group, &pos) && pos == 4);
    s.rows[1].activity = s.rows[3].activity = s.rows[4].activity = N2T_ACTIVITY_IDLE;
    assert(tabs_overview_selection(&s) == s.count && !s.selected.session);
    s.attention_only = false;
    assert(tabs_direction(&s, 1, "right", false, &group, &pos) && pos == 2);
}

static void unit(void)
{
    static tabs_state s;
    uint8_t rows[1024], uuid[16] = {0};
    size_t len = 0;
    for (unsigned i = 1; i <= 4; i++) {
        uuid[0] = i;
        n2t_managed_info info = {.session_id = i,
                                 .launch_id = {uuid, 16},
                                 .name = {"work", 4},
                                 .persistent = 1,
                                 .managed = 1};
        int n = n2t_encode_managed_info(rows + len, sizeof rows - len, &info);
        assert(n > 0);
        len += n;
        s.rows[i - 1].member = (tabs_member){
            .id = {i, {i}}, .group = i < 4 ? 0 : 1, .mode = i < 4 ? N2T_VIEW_MODE_WRITER : 0};
    }
    s.count = 4;
    s.active = s.rows[0].member.id;
    n2t_bytes snapshot = {rows, len};
    assert(tabs_snapshot(&s, snapshot) && tabs_window(&s) == 3);
    verify_layout(&s, false);
    assert(tabs_switch(&s, "prev") && s.active.session == 3);
    assert(tabs_switch(&s, "next") && s.active.session == 1);
    assert(!tabs_switch(&s, "4") && tabs_switch(&s, "2"));
    uint16_t g;
    size_t col;
    s.rows[3].member.group = TABS_LOOSE;
    assert(tabs_direction(&s, 1, "down", true, &g, &col) && g == 1);
    assert(tabs_direction(&s, 1, "down", false, &g, &col) && g == TABS_LOOSE);
    s.rows[3].member.group = 1;
    assert(tabs_direction(&s, 1, "first", false, &g, &col) && col == 0);
    assert(tabs_direction(&s, 1, "last", false, &g, &col) && col == 2);
    assert(tabs_direction(&s, 1, "left", true, &g, &col));
    tabs_transfer(&s, 1, g, col);
    assert(tabs_find(&s, s.active) == 0 && s.active.session == 2);
    assert(tabs_direction(&s, 0, "right", true, &g, &col));
    tabs_transfer(&s, 0, g, col);
    assert(tabs_direction(&s, 1, "down", true, &g, &col) && g == 1 && col == 1);
    tabs_transfer(&s, 1, g, col);
    assert(tabs_window(&s) == 2 && s.rows[3].member.id.session == 2);
    assert(tabs_direction(&s, 3, "down", true, &g, &col) && g == 2);
    s.rows[2].member.group = s.rows[3].member.group = 3;
    assert(tabs_direction(&s, 3, "down", true, &g, &col) && g == 4);
    s.rows[2].member.group = s.rows[3].member.group = TABS_LOOSE - 1;
    assert(!tabs_direction(&s, 3, "down", true, &g, &col));
    s.rows[2].member.group = s.rows[3].member.group = 1;
    assert(tabs_direction(&s, 3, "up", true, &g, &col) && !g && col == 1);
    s.rows[3].member.mode = N2T_VIEW_MODE_WRITER;
    tabs_transfer(&s, 3, g, col);
    assert(s.rows[1].member.id.session == 2 && s.active.session == 3);
    s.rows[0].pinned = false;
    strcpy(s.rows[1].name, "abcdefghij界long");
    s.origin = n2t_origin_parse("unix://", false);
    assert(s.origin.color == 0x237A57FF);
    assert(!setenv("N2T_TABS_POSITION", "bottom", 1));
    check_strip(&s, 900, "1 work", "2 abcdefghij界long", "◆", "3 work", "◆");
    assert(!setenv("N2T_TABS_PIN", "*", 1) && !setenv("N2T_TABS_COLORS", "pin=112233ff", 1));
    check_strip(&s, 900, "1 work", "2 abcdefghij界long", "*", "3 work", "*");
    assert(!unsetenv("N2T_TABS_COLORS"));
    assert(!setenv("N2T_TABS_PIN", "", 1));
    check_strip(&s, 900, "1 work", "2 abcdefghij界long", "3 work");
    assert(!unsetenv("N2T_TABS_PIN"));
    assert(!setenv("N2T_TABS_POSITION", "top", 1));
    assert(!setenv("N2T_THEME", "tab_active=4b5f9bff", 1));
    verify_strip(&s, 900, 0x4b5f9bff, n2t_theme_env().tab_fg, tabs_strip_height() - 2, n2t_grid_env(),
                 (const char *[]){"1 work", "2 abcdefghij界long", "◆", "3 work", "◆", NULL});
    assert(!unsetenv("N2T_TABS_POSITION"));
    assert(!unsetenv("N2T_THEME"));
    s.origin.read_only = true;
    verify_colors(&s);
    assert(!setenv("N2T_TABS_PIN", "•界+P!", 1));
    check_strip(&s, 900, "LOCAL", "1 work", "[RO]", "2 abcdefghi", "[RO]", "•界+P",
                "3 work", "[RO]", "•界+P");
    assert(!setenv("N2T_TABS_PIN", "", 1));
    check_strip(&s, 900, "LOCAL", "1 work", "[RO]", "2 abcdefghij界lo", "[RO]", "3 work", "[RO]");
    assert(!unsetenv("N2T_TABS_PIN"));
    assert(!setenv("N2T_TABS_HEIGHT", "24", 1) && tabs_strip_height() == 24);
    verify_layout(&s, false);
    verify_strip(&s, 900, 0x262522ff, n2t_theme_env().tab_fg, 0, n2t_grid_make(8, 20),
                 (const char *[]){"LOCAL", "1 work", "[RO]", "2 abcdefghij界l", "[RO]", "◆",
                                  "3 work", "[RO]", "◆", NULL});
    assert(!setenv("N2T_TABS_HEIGHT", "1", 1) && tabs_strip_height() == 12);
    assert(!setenv("N2T_TABS_HEIGHT", "48", 1) && tabs_strip_height() == 48);
    assert(!setenv("N2T_TABS_HEIGHT", "0", 1) && tabs_strip_height() == 37);
    assert(!unsetenv("N2T_TABS_HEIGHT") && tabs_strip_height() == 37);
    check_strip(&s, 900, "LOCAL", "1 work", "[RO]", "2 abcdefghij界l", "[RO]", "◆",
                "3 work", "[RO]", "◆");
    s.origin = n2t_origin_parse("ssh://dev/command", false);
    assert(s.origin.color == 0xA13568FF);
    s.rows[1].member.mode = N2T_VIEW_MODE_SPECTATOR;
    s.readonly = true; /* No management grant, but the desktop still accepts input. */
    check_strip(&s, 900, "SSH dev", "1 work", "2 abcdefghij界l", "[RO]", "◆", "3 work", "◆");
    s.origin.read_only = true;
    check_strip(&s, 900, "SSH dev", "1 work", "[RO]", "2 abcdefghij界l", "[RO]", "◆",
                "3 work", "[RO]", "◆");
    s.origin.read_only = false;
    s.rows[1].member.mode = N2T_VIEW_MODE_WRITER;
    check_strip(&s, 900, "SSH dev", "1 work", "2 abcdefghij界long", "◆", "3 work", "◆");
    s.origin = n2t_origin_parse(NULL, false);
    check_strip(&s, 900, "? UNKNOWN", "1 work", "2 abcdefghij界long", "◆", "3 work", "◆");
    assert(!strcmp(n2t_origin_parse("ssh://bad host", false).label, "? UNKNOWN"));
    s.origin = n2t_origin_parse("tcp://dev:7420", true);
    assert(s.origin.color == 0xA04B16FF);
    strcpy(s.rows[2].name, "界界界界界界界界界界");
    check_strip(&s, 250, "TCP", "3 界", "[RO]", "◆");
    check_strip(&s, 136, "TCP", "[RO]", "◆");
    assert(!setenv("N2T_TABS_PIN", "界", 1));
    check_strip(&s, 136, "T…", "[RO]", "界");
    assert(!unsetenv("N2T_TABS_PIN"));
    s.origin = n2t_origin_parse("ssh://user@long.example.org", true);
    assert(!setenv("N2T_THEME", "base07=000000ff,tab_active=ffffffff", 1));
    verify_strip(&s, 250, 0xffffffff, n2t_theme_gogh().tab_fg, 0, n2t_grid_env(),
                 (const char *[]){"SSH", "3 界", "[RO]", "◆", NULL});
    assert(!setenv("N2T_THEME", "tab_fg=fedcbaff", 1));
    check_strip(&s, 250, "SSH", "3 界", "[RO]", "◆");
    check_strip(&s, 115, "S…", "[RO]", "◆");
    s.origin = n2t_origin_parse("wss://dev", true);
    check_strip(&s, 115, "W…", "[RO]", "◆");
    strcpy(s.origin.label, "界éé");
    check_strip(&s, 136, "界…", "[RO]", "◆");
    assert(!unsetenv("N2T_THEME"));
    s.origin.read_only = false;
    assert(!tabs_direction(&s, 0, "right", true, &g, &col) && !tabs_writable(&s, 0));
    assert(!tabs_modal(&s, 0, "stop") && !s.prompt.session);
    s.readonly = false;
    s.rows[1].member.mode = N2T_VIEW_MODE_SPECTATOR;
    assert(!tabs_writable(&s, 1) && !tabs_direction(&s, 0, "right", true, &g, &col));
    assert(tabs_switch(&s, "2") && !tabs_writable(&s, 0));
    assert(tabs_switch(&s, "1"));
    assert(!tabs_modal(&s, 0, "stop") && !tabs_modal(&s, 0, "yes"));
    assert(!tabs_modal(&s, 0, "presented") && !tabs_modal(&s, 0, "accept") && !s.prompt.session);
    assert(!tabs_modal(&s, 0, "stop") && !tabs_modal(&s, 0, "presented"));
    assert(!tabs_modal(&s, 0, "right") && tabs_modal(&s, 0, "accept") && !tabs_modal(&s, 0, "yes"));
    assert(!tabs_modal(&s, 0, "stop"));
    /* Change the UUID bytes in the live snapshot while reusing both numeric IDs. */
    rows[8]++;
    rows[3 * (len / 4) + 8]++;
    assert(tabs_snapshot(&s, snapshot) && !s.prompt.session && tabs_window(&s) == 2);
    assert(s.rows[2].member.group == TABS_LOOSE && s.rows[3].member.group == TABS_LOOSE);
}

static n2t_client *peer(int fd, enum n2t_client_role role, uint64_t caps)
{
    n2t_client *c = n2t_client_from_transport(n2t_transport_unix_from_fd(fd));
    assert(c && !n2t_client_handshake(c, role, caps, "test-tabs"));
    return c;
}

static n2t_bytes next(n2t_client *c, uint16_t op)
{
    for (;;) {
        n2t_header h;
        const uint8_t *p;
        size_t len;
        int fd;
        assert(n2t_client_step(c, 5000) == 1);
        assert(n2t_client_poll_frame(c, &h, &p, &len, &fd) == 1 && fd < 0);
        if (h.opcode == N2T_OP_FRAME_COMMIT) {
            n2t_frame_commit m;
            assert(n2t_decode_frame_commit(&m, p, len) > 0);
            assert(!n2t_client_frame_ack(c, h.target_id, m.sequence, 4));
        }
        if (h.opcode == op)
            return (n2t_bytes){p, len};
        if (h.opcode == N2T_OP_MGMT_ERROR || h.opcode == N2T_OP_ERROR) {
            fprintf(stderr, "unexpected error %x waiting for %x\n", h.opcode, op);
            abort();
        }
    }
}

static void app(uint32_t id)
{
    n2t_client *c = peer(3, N2T_CLIENT_ROLE_PLUGIN,
                         N2T_CAP_DRAW_LIST | N2T_CAP_VISIBILITY | N2T_CAP_PUBSUB);
    assert(!n2t_client_session_attach(c, id, false));
    assert(!n2t_client_surface_create(c, id, 640, 448, 1));
    n2t_bytes b = next(c, N2T_OP_SURFACE_CREATE);
    n2t_surface_create surface;
    assert(n2t_decode_surface_create(&surface, b.data, b.len) > 0);
    /* The managed root must be allowed to publish before suspension. */
    assert(!n2t_client_step(c, 10));
    n2t_draw_builder d;
    assert(!n2t_draw_builder_init(&d));
    assert(!n2t_draw_builder_fill_rect(&d, &(n2t_draw_fill_rect){0, 0, 20, 20, id}));
    assert(!n2t_client_send_draw_list(c, surface.surface_id, &d));
    assert(!n2t_client_frame_commit(c, surface.surface_id, 1));
    assert(!n2t_client_flush(c, 5000));
    n2t_draw_builder_free(&d);
    b = next(c, N2T_OP_VISIBILITY_EVENT);
    assert(b.len == 1 && !b.data[0]);
    if (n2t_client_get_info(c)->caps & N2T_CAP_PUBSUB) {
        uint8_t state = N2T_ACTIVITY_WORKING;
        assert(!n2t_client_event_publish(c, id, N2T_ACTIVITY_TOPIC, (n2t_bytes){&state, 1}));
        assert(!n2t_client_flush(c, 5000));
    }
    bool acknowledged = false;
    while (n2t_client_step(c, -1) == 1) {
        n2t_header h;
        const uint8_t *p;
        size_t len;
        int fd;
        assert(n2t_client_poll_frame(c, &h, &p, &len, &fd) == 1 && fd < 0);
        if (!(n2t_client_get_info(c)->caps & N2T_CAP_PUBSUB)) continue;
        uint8_t state;
        if (h.opcode == N2T_OP_KEY_EVENT) {
            n2t_key_event k;
            assert(n2t_decode_key_event(&k, p, len) == (int)len);
            if (k.action != N2T_KEY_ACTION_PRESS) continue;
            state = N2T_ACTIVITY_DONE;
        } else if (h.opcode == N2T_OP_EVENT_PUBLISH) {
            n2t_event_publish ack;
            assert(h.target_id == id && n2t_decode_event_publish(&ack, p, len) == (int)len);
            assert(ack.topic.len == sizeof N2T_ACTIVITY_ACK - 1 &&
                   !memcmp(ack.topic.data, N2T_ACTIVITY_ACK, ack.topic.len));
            assert(ack.payload.len == 17 && ack.payload.data[16] == N2T_ACTIVITY_DONE);
            /* An identical new report must be visible after the server clears the first. */
            state = acknowledged ? N2T_ACTIVITY_WORKING : N2T_ACTIVITY_DONE;
            acknowledged = !acknowledged;
        } else continue;
        assert(!n2t_client_event_publish(c, id, N2T_ACTIVITY_TOPIC, (n2t_bytes){&state, 1}));
        assert(!n2t_client_flush(c, 5000));
    }
    n2t_client_destroy(c);
}

static int catalog(void *ctx, bool refresh, n2t_string priority, uint64_t *gen,
                   const n2t_catalog_item **items, uint32_t *count)
{
    (void)ctx;
    (void)refresh;
    (void)priority;
    static const n2t_catalog_item items_list[] = {
        {.plugin_id = {"term", 4}, .state = N2T_CATALOG_STATE_SELECTED},
        {.plugin_id = {"test", 4}, .state = N2T_CATALOG_STATE_SELECTED}};
    *items = items_list;
    *count = 2;
    *gen = 1;
    return 0;
}

extern char **environ;
static char *self;

static int spawn_app(void *ctx, const n2t_session_launch *q, uint32_t id, int fd, pid_t *pid, int *stderr_fd)
{
    (void)stderr_fd;
    (void)ctx;
    (void)q;
    char number[16];
    snprintf(number, sizeof number, "%u", id);
    char *args[] = {self, "--app", number, NULL};
    posix_spawn_file_actions_t actions;
    assert(!posix_spawn_file_actions_init(&actions));
    assert(!posix_spawn_file_actions_adddup2(&actions, fd, 3));
    assert(!posix_spawn(pid, args[0], &actions, NULL, args, environ));
    posix_spawn_file_actions_destroy(&actions);
    return 0;
}

static void *run(void *server)
{
    assert(!n2t_server_run(server));
    return NULL;
}

static int admit(n2t_server *s, n2t_grant grant)
{
    int pair[2];
    assert(!n2t_socketpair(SOCK_STREAM, pair, 0));
    assert(!n2t_server_admit(s, n2t_transport_unix_from_fd(pair[0]), &grant));
    return pair[1];
}

static n2t_client *admin;
static unsigned request;
static tabs_id launch(const char *name, unsigned grace)
{
    n2t_session_launch q = {.request_id = ++request,
                            .generation = 1,
                            .plugin_id = {!strcmp(name, "term-2") ? "term" : "test", 4},
                            .name = {name, strlen(name)},
                            .cwd = {"/", 1},
                            .persistent = 1,
                            .grace_seconds = grace};
    assert(!n2t_client_session_launch(admin, &q));
    n2t_bytes b = next(admin, N2T_OP_SESSION_VIEW_REPLY);
    n2t_session_view_reply v;
    n2t_managed_info info;
    assert(n2t_decode_session_view_reply(&v, b.data, b.len) > 0);
    assert(n2t_decode_managed_info(&info, v.row.data, v.row.len) > 0);
    tabs_id id = {.session = info.session_id};
    memcpy(id.launch, info.launch_id.data, 16);
    return id;
}

static void verify(tabs_id id, const char *name, bool pinned, unsigned views, unsigned writers)
{
    assert(!n2t_client_session_list_managed(admin, &(n2t_session_list_managed){++request}));
    n2t_bytes b = next(admin, N2T_OP_SESSION_SNAPSHOT);
    n2t_session_snapshot snap;
    assert(n2t_decode_session_snapshot(&snap, b.data, b.len) > 0);
    b = snap.sessions;
    while (b.len) {
        n2t_managed_info info;
        int n = n2t_decode_managed_info(&info, b.data, b.len);
        assert(n > 0);
        if (info.session_id == id.session) {
            assert(name && info.managed && !memcmp(info.launch_id.data, id.launch, 16));
            assert(info.name.len == strlen(name) && !memcmp(info.name.data, name, info.name.len));
            assert(info.persistent == pinned && info.viewers == views && info.writers == writers);
            return;
        }
        b.data += n;
        b.len -= n;
    }
    assert(!name);
}

static void visible(n2t_client *output, tabs_id id, bool require_strip)
{
    bool app_seen = false, strip_seen = false;
    while (!app_seen || (require_strip && !strip_seen)) {
        n2t_bytes b = next(output, N2T_OP_DRAW_LIST);
        n2t_draw_iter it;
        n2t_draw_command c;
        assert(!n2t_draw_iter_init(&it, b.data, b.len));
        while (n2t_draw_iter_next(&it, &c) > 0) {
            if (c.header.opcode == N2T_DRAW_FILL_RECT && c.body.fill_rect.color == id.session)
                app_seen = true;
            if (c.header.opcode == N2T_DRAW_CELL_GRID_DELTA) {
                char label[sizeof(((n2t_origin *)0)->label)];
                n2t_draw_text_run t = badge_run(&it, c.body.cell_grid_delta, n2t_grid_env(), label);
            label[t.text.len] = 0;
                if (t.color == 0xa9b665ff && t.text.len == 3 && !memcmp(label, "◆", 3))
                    strip_seen = true;
            }
        }
    }
}

static n2t_desktop_scene wait_layer(n2t_client *output, bool modal)
{
    for (;;) {
        n2t_bytes data = next(output, N2T_OP_DESKTOP_SCENE);
        n2t_desktop_scene scene;
        assert(n2t_decode_desktop_scene(&scene, data.data, data.len) > 0);
        n2t_bytes layers = scene.layers;
        bool app = false;
        while (layers.len) {
            n2t_desktop_layer l;
            int n = n2t_decode_desktop_layer(&l, layers.data, layers.len);
            assert(n > 0);
            layers.data += n;
            layers.len -= n;
            uint32_t h = tabs_strip_height();
            if (l.placement_id == 1 && !l.visible_y && l.visible_h == scene.height - h)
                app = true;
            if (app && l.placement_id == 2 && l.visible_h == (modal ? scene.height : h)) {
                assert(!l.visible_x && l.visible_w == scene.width);
                assert(l.visible_y == (modal ? 0 : (int)(scene.height - h)));
                return scene;
            }
        }
    }
}

static n2t_draw_rounded_rect acknowledge_modal(n2t_client *output, bool confirm,
                                               const char **labels, int total)
{
    n2t_grid g = n2t_grid_env();
    for (;;) {
        n2t_bytes b = next(output, N2T_OP_DRAW_LIST);
        n2t_draw_iter it;
        n2t_draw_command c;
        assert(!n2t_draw_iter_init(&it, b.data, b.len));
        n2t_draw_rounded_rect cards[5];
        int count = 0, seen = 0, clips = 0;
        while (n2t_draw_iter_next(&it, &c) > 0) {
            if (c.header.opcode == N2T_DRAW_CLIP_PUSH)
                clips++;
            if (c.header.opcode == N2T_DRAW_ROUNDED_RECT && count < total)
                cards[count++] = c.body.rounded_rect;
            if (c.header.opcode != N2T_DRAW_TEXT_RUN || !count)
                continue;
            n2t_draw_text_run t = c.body.text_run;
            if (seen >= 5 || t.text.len != strlen(labels[seen]) ||
                memcmp(t.text.data, labels[seen], t.text.len))
                break;
            n2t_draw_rounded_rect r = cards[seen == 2 ? 0 : count - 1];
            assert(t.x >= r.x && t.x + n2t_utf8_width(t.text.data, t.text.len) * g.cw <= r.x + r.w);
            assert(t.y >= r.y && t.y + g.ch <= r.y + r.h);
            seen++;
        }
        if (seen == 5) {
            assert(count == total && clips == 1);
            assert(2 * cards[0].x + cards[0].w == 640 && 2 * cards[0].y + cards[0].h == 480);
            assert(cards[total - 1].y + cards[total - 1].h <= cards[0].y + cards[0].h);
            next(output, N2T_OP_FRAME_COMMIT);
            assert(!n2t_client_flush(output, 5000));
            return cards[total - (confirm ? 1 : 2)];
        }
    }
}

static n2t_draw_rounded_rect acknowledge_prompt(n2t_client *output, bool confirm, tabs_id id)
{
    char question[96];
    snprintf(question, sizeof question, "Stop test.foo (#%u) for all viewers?", id.session);
    const char *labels[] = {"Stop session", question, "Enter: confirm  y: Yes  n/Esc: No",
                            confirm ? "No" : "[No]", confirm ? "[Yes]" : "Yes"};
    return acknowledge_modal(output, confirm, labels, 3);
}

static n2t_draw_rounded_rect acknowledge_rename(n2t_client *output, bool confirm, const char *name)
{
    const char *labels[] = {"Rename session", name, "Enter: Rename  Esc: Cancel", "[Cancel]", "Rename"};
    return acknowledge_modal(output, confirm, labels, 5);
}

static void type_text(n2t_client *output, n2t_desktop_scene scene, const char *text)
{
    uint8_t body[32];
    int n = n2t_encode_text_input(body, sizeof body, &(n2t_text_input){{text, strlen(text)}});
    assert(n > 0 && !n2t_client_desktop_input(output, &(n2t_desktop_input){
        scene.revision, scene.input_epoch, N2T_OP_TEXT_INPUT, {body, n}}));
    assert(!n2t_client_flush(output, 5000));
}

static void key(n2t_client *output, n2t_desktop_scene scene, uint32_t usage)
{
    uint8_t body[32];
    for (int i = 0; i < 2; i++) {
        n2t_key_event k = {usage, 0, i ? N2T_KEY_ACTION_RELEASE : N2T_KEY_ACTION_PRESS};
        int n = n2t_encode_key_event(body, sizeof body, &k);
        assert(n > 0 && !n2t_client_desktop_input(output, &(n2t_desktop_input){
            scene.revision, scene.input_epoch, N2T_OP_KEY_EVENT, {body, n}}));
    }
    assert(!n2t_client_flush(output, 5000));
}

static void click(n2t_client *output, n2t_desktop_scene scene, n2t_draw_rounded_rect button)
{
    n2t_pointer_event pointer = {
        .x = button.x + button.w / 2, .y = button.y + button.h / 2, .button = 1};
    for (int i = 0; i < 2; i++) {
        pointer.action = i ? N2T_POINTER_ACTION_RELEASE : N2T_POINTER_ACTION_PRESS;
        uint8_t body[32];
        int n = n2t_encode_pointer_event(body, sizeof body, &pointer);
        assert(n > 0 && !n2t_client_desktop_input(output, &(n2t_desktop_input){
            scene.revision, scene.input_epoch, N2T_OP_POINTER_EVENT, {body, n}}));
    }
    assert(!n2t_client_flush(output, 5000));
}

static pid_t child;
static int control;
static void expect(const char *status)
{
    char line[64];
    for (size_t i = 0; i < sizeof line; i++) {
        struct pollfd p = {control, POLLIN, 0};
        assert(poll(&p, 1, 5000) == 1 && read(control, line + i, 1) == 1);
        if (line[i] == '\n') {
            line[i] = 0;
            if (strcmp(status, line))
                fprintf(stderr, "expected %s received %s\n", status, line);
            assert(!strcmp(status, line));
            return;
        }
    }
    abort();
}

static void start_plugin(char *path, int manager, int ui, int state, char *mode)
{
    int pair[2];
    assert(!n2t_socketpair(SOCK_STREAM, pair, 0));
    control = pair[0];
    posix_spawn_file_actions_t a;
    assert(!posix_spawn_file_actions_init(&a));
    assert(!posix_spawn_file_actions_adddup2(&a, pair[1], 0));
    assert(!posix_spawn_file_actions_adddup2(&a, pair[1], 1));
    assert(!posix_spawn_file_actions_adddup2(&a, manager, 3));
    assert(!posix_spawn_file_actions_adddup2(&a, ui, 4));
    assert(!posix_spawn_file_actions_adddup2(&a, state, 5));
    char *args[] = {path, mode, "fd:3,4,5", NULL};
    assert(!posix_spawn(&child, path, &a, NULL, args, environ));
    posix_spawn_file_actions_destroy(&a);
    close(pair[1]);
    close(manager);
    close(ui);
}

static void start(char *path, int manager, int ui, int state)
{
    start_plugin(path, manager, ui, state, NULL);
    expect("ready");
}

static void finish(bool crash)
{
    if (crash)
        assert(!kill(child, SIGKILL));
    close(control);
    int status;
    assert(waitpid(child, &status, 0) == child);
    assert(crash ? WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL : status == 0);
}

static void cmd(const char *text, bool allowed)
{
    assert(dprintf(control, "%s\n", text) > 0);
    expect(allowed ? "ok" : "denied");
}

static void format_command(char line[80], const char *op, tabs_id id)
{
    int n = snprintf(line, 80, "%s %u ", op, id.session);
    for (int i = 0; i < 16; i++)
        n += snprintf(line + n, 80 - n, "%02x", id.launch[i]);
}

static void tab_command(const char *op, tabs_id id, bool ok)
{
    char line[80];
    format_command(line, op, id);
    cmd(line, ok);
}

static void shortcut_reply(bool leader, const char *key, bool readonly, const char *reply)
{
    n2t_commands *registry = n2t_commands_new("local", stderr);
    n2t_command_focus focus = {.app = leader ? "term" : NULL,
                               .component = leader ? NULL : "overview",
                               .read_only = readonly,
                               .private_ui = true,
                               .manageable = true,
                               .epoch = 1,
                               .session_id = 1,
                               .launch_id = 1};
    assert(registry && !n2t_commands_resolve(registry, &focus));
    n2t_command_event e = {.epoch = 1, .serial = 1, .type = N2T_CMD_DOWN};
    if (leader) {
        assert(n2t_chord_parse("Ctrl+Space", &e.chord));
        assert(n2t_commands_event(registry, e).route == N2T_CMD_CONSUME);
        e.type = N2T_CMD_UP;
        assert(n2t_commands_event(registry, e).route == N2T_CMD_CONSUME);
        e.serial++;
    }
    e.type = N2T_CMD_DOWN;
    assert(n2t_chord_parse(key, &e.chord));
    n2t_command_result r = n2t_commands_event(registry, e);
    assert(r.route == N2T_CMD_INVOKE);
    if (reply) {
        assert(dprintf(control, "%s\n", r.id) > 0);
        expect(reply);
    } else
        assert(!strcmp(r.id, "desktop.tab.popout"));
    n2t_commands_free(registry);
}

static void shortcut(bool leader, const char *key)
{
    shortcut_reply(leader, key, false, "ok");
}

static void popout(tabs_id id, bool readonly)
{
    char line[80];
    format_command(line, "popout", id);
    strcat(line, readonly ? " ro" : " rw");
    shortcut_reply(true, "Shift+o", readonly, line);
}

static tabs_state *popout_state;
static unsigned layout_session;

static bool popout_layout(void)
{
    assert(tabs_window(popout_state) == 3);
    layout_session = popout_state->active.session;
    assert(layout_session != 2);
    verify_layout(popout_state, false);
    return true;
}

static bool reject_layout(void)
{
    assert(popout_state->active.session == 3);
    return false;
}

static bool release_popout(tabs_row *row, uint16_t reason, tabs_id active)
{
    assert(row->member.id.session == 2 && reason == N2T_RELEASE_REASON_LOST);
    assert(layout_session && layout_session == active.session);
    return true;
}

static void test_popout(void)
{
    for (int scenario = 0; scenario < 3; ++scenario) {
        bool ro = scenario == 1, switched = scenario == 2;
        shortcut_reply(true, "Shift+o", ro, NULL);
        tabs_state s = {.count = 3, .readonly = ro};
        popout_state = &s;
        layout_session = 0;
        for (unsigned i = 0; i < 3; i++)
            s.rows[i].member = (tabs_member){
                .id = {i + 1, {i + 1}}, .lease = {i + 1},
                .mode = ro ? N2T_VIEW_MODE_SPECTATOR : N2T_VIEW_MODE_WRITER};
        s.active = s.selected = s.rows[1].member.id;
        assert(tabs_begin_popout(&s) && !tabs_begin_popout(&s));
        assert(tabs_same(s.popout.id, s.active) && s.popout.mode == s.rows[1].member.mode);
        assert(tabs_finish_popout(&s, false, NULL, NULL));
        assert(tabs_window(&s) == 3 && tabs_same(s.active, s.rows[1].member.id));
        assert(!tabs_finish_popout(&s, true, NULL, NULL));
        assert(tabs_begin_popout(&s));
        s.rows[1].member.lease[0]++;
        assert(!tabs_finish_popout(&s, true, NULL, NULL) && tabs_window(&s) == 3);
        assert(tabs_begin_popout(&s));
        assert(!tabs_finish_popout(&s, true, reject_layout, NULL));
        assert(tabs_window(&s) == 3 && tabs_same(s.active, s.rows[1].member.id));
        assert(tabs_begin_popout(&s));
        if (switched)
            assert(tabs_switch(&s, "1"));
        assert(tabs_finish_popout(&s, true, popout_layout, release_popout));
        assert(tabs_window(&s) == 2 && s.rows[0].member.id.session == 1 &&
               s.rows[1].member.id.session == 3 && s.rows[2].member.group == TABS_LOOSE);
        assert(s.active.session == (switched ? 1u : 3u) && tabs_same(s.active, s.selected));
    }
}

/* A substitute manager uses the surviving lease without knowing the tab checkpoint. */
static void substitute(int fd, tabs_id id)
{
    n2t_client *c = peer(fd, N2T_CLIENT_ROLE_PLUGIN, N2T_CAP_DESKTOP_LAYOUT);
    n2t_bytes b = next(c, N2T_OP_DESKTOP_EVENT);
    n2t_desktop_event e;
    assert(n2t_decode_desktop_event(&e, b.data, b.len) > 0);
    n2t_desktop_source r;
    b = e.sources;
    do {
        int n = n2t_decode_desktop_source(&r, b.data, b.len);
        assert(n > 0);
        b.data += n;
        b.len -= n;
    } while (r.session_id != id.session || r.parent_id);
    assert(!memcmp(r.launch_id.data, id.launch, 16));
    uint8_t stack[77];
    n2t_desktop_placement p = {.id = 7,
                               .session_id = id.session,
                               .launch_id = r.launch_id,
                               .surface_id = r.surface_id,
                               .generation = r.generation,
                               .dst_w = e.width,
                               .dst_h = e.height,
                               .clip_w = e.width,
                               .clip_h = e.height,
                               .mode = N2T_VIEW_MODE_WRITER};
    int n = n2t_encode_desktop_placement(stack, sizeof stack, &p);
    assert(n > 0);
    n2t_desktop_set_layout layout = {
        .request_id = 1, .expected_revision = e.revision, .stack = {stack, n}};
    assert(!n2t_client_desktop_set_layout(c, &layout));
    next(c, N2T_OP_DESKTOP_RESULT);
    n2t_client_destroy(c);
}

static n2t_desktop_scene overview_input(n2t_client *output, const char *actions)
{
    n2t_desktop_scene scene;
    do {
        n2t_bytes data = next(output, N2T_OP_DESKTOP_SCENE);
        assert(n2t_decode_desktop_scene(&scene, data.data, data.len) > 0);
    } while (scene.layers.len != 3 * 40);
    for (const char *s = actions; *s; s++) {
        if (*s == '5') {
            key(output, scene, 62);
            continue;
        }
        uint8_t body[16];
        int n = n2t_encode_text_input(body, sizeof body, &(n2t_text_input){{s, 1}});
        assert(n > 0 && !n2t_client_desktop_input(output, &(n2t_desktop_input){
            scene.revision, scene.input_epoch, N2T_OP_TEXT_INPUT, {body, n}}));
    }
    assert(!n2t_client_flush(output, 5000));
    return scene;
}

static void close_overview(n2t_client *output, n2t_desktop_scene scene)
{
    key(output, scene, 41);
    expect("cancel");
    do {
        n2t_bytes data = next(output, N2T_OP_DESKTOP_SCENE);
        assert(n2t_decode_desktop_scene(&scene, data.data, data.len) > 0);
    } while (scene.layers.len);
    finish(false);
}

static int wait_label(n2t_client *output, const char *label)
{
    for (;;) {
        n2t_bytes data = next(output, N2T_OP_DRAW_LIST);
        n2t_draw_iter it;
        n2t_draw_command c;
        assert(!n2t_draw_iter_init(&it, data.data, data.len));
        while (n2t_draw_iter_next(&it, &c) > 0) {
            char badge[sizeof(((n2t_origin *)0)->label)];
            n2t_draw_text_run run;
            if (c.header.opcode == N2T_DRAW_CELL_GRID_DELTA)
                run = badge_run(&it, c.body.cell_grid_delta, n2t_grid_env(), badge);
            else if (c.header.opcode == N2T_DRAW_TEXT_RUN)
                run = c.body.text_run;
            else continue;
            if (run.text.len == strlen(label) && !memcmp(run.text.data, label, run.text.len)) {
                next(output, N2T_OP_FRAME_COMMIT);
                assert(!n2t_client_flush(output, 5000));
                return run.x;
            }
        }
    }
}

static void live(char *path, char *picker)
{
    n2t_server_config cfg;
    assert(!n2t_server_config_defaults(&cfg));
    n2t_server *s = n2t_server_create(&cfg);
    assert(s);
    n2t_server_config_free(&cfg);
    char dir[] = "/tmp/n2t-tabs-XXXXXX";
    assert(mkdtemp(dir));
    n2t_server_set_supervisor(
        s, &(n2t_supervisor){.catalog = catalog, .spawn = spawn_app, .history_dir = dir});
    uint64_t render =
        N2T_CAP_DESKTOP_OUTPUT | N2T_CAP_DRAW_LIST | N2T_CAP_RASTER_TILE | N2T_CAP_COMPOSE;
    n2t_grant g = {.view_id = 1,
                   .history_id = 1,
                   .caps = N2T_MANAGEMENT_CAPS,
                   .role = N2T_CLIENT_ROLE_ADMIN,
                   .writer = true,
                   .pin_on_launch = true,
                   .persist = true,
                   .stop = true,
                   .rename = true,
                   .detach = true};
    int adminfd = admit(s, g);
    int outfd = admit(s, (n2t_grant){.view_id = 2,
                                     .timed = true,
                                     .caps = render,
                                     .role = N2T_CLIENT_ROLE_VIEWER,
                                     .writer = true});
    int rofd =
        admit(s, (n2t_grant){.view_id = 3, .caps = render, .role = N2T_CLIENT_ROLE_SPECTATOR});
    uint64_t writer_caps = N2T_CAP_SESSION_VIEW | N2T_CAP_DRAW_LIST;
    int writerfd = -1;
    if (picker)
        writerfd = admit(s, (n2t_grant){.view_id = 50, .caps = writer_caps,
                                       .role = N2T_CLIENT_ROLE_VIEWER, .writer = true});
    int alt = admit(s, (n2t_grant){.view_id = 14,
                                   .desktop_view_id = 2,
                                   .role = N2T_CLIENT_ROLE_PLUGIN,
                                   .writer = true,
                                   .caps = N2T_CAP_DESKTOP_LAYOUT});
    int manager[20], ui[20];
    for (int i = 0; i < (picker ? 20 : 5); i++) {
        g.history_id = i == 4 ? 1 : 0;
        g.role = N2T_CLIENT_ROLE_PLUGIN;
        g.view_id = 4 + i * 2 + (i >= 5);
        g.desktop_view_id = i == 2 ? 3 : 2;
        g.writer = i != 2;
        g.persist = i != 0;
        g.detach = i != 15;
        g.caps |= N2T_CAP_DESKTOP_LAYOUT;
        g.desktop_ui = false;
        manager[i] = admit(s, g);
        g.view_id++;
        g.desktop_ui = true;
        ui[i] = admit(s, g);
    }
    pthread_t thread;
    assert(!pthread_create(&thread, NULL, run, s));
    admin = peer(adminfd, N2T_CLIENT_ROLE_ADMIN, N2T_MANAGEMENT_CAPS);
    n2t_client *output = peer(outfd, N2T_CLIENT_ROLE_VIEWER, render);
    n2t_client *ro = peer(rofd, N2T_CLIENT_ROLE_SPECTATOR, render);
    n2t_desktop_output_size size = {640, 480, 1};
    assert(!n2t_client_desktop_output_size(output, &size) && !n2t_client_flush(output, 5000));
    assert(!n2t_client_desktop_output_size(ro, &size) && !n2t_client_flush(ro, 5000));
    uint8_t focus = 1;
    assert(!n2t_client_desktop_input(output, &(n2t_desktop_input){1, 1, N2T_OP_FOCUS_EVENT,
                                                                  {&focus, 1}}));
    assert(!n2t_client_flush(output, 5000));
    tabs_id a = launch("work", 30);
    int state = n2t_tmpfd("tabs");
    assert(state > 5);
    if (picker) {
        start_plugin(picker, manager[16], ui[16], state, "running");
        n2t_desktop_scene list;
        do {
            n2t_bytes data = next(output, N2T_OP_DESKTOP_SCENE);
            assert(n2t_decode_desktop_scene(&list, data.data, data.len) > 0);
        } while (!list.layers.len);
        type_text(output, list, "WOR");
        wait_label(output, "WOR");
        key(output, list, 62);
        type_text(output, list, "k");
        wait_label(output, "WORk");
        key(output, list, 41);
        key(output, list, 41);
        expect("cancel");
        finish(false);

        tabs_id b = launch("term-2", 1);
        assert(!setenv("N2T_TABS_EXIT_ON_EMPTY", "1", 1));
        assert(!unsetenv("N2T_TABS_RESTORING"));
        start(path, manager[7], ui[7], state);
        assert(!unsetenv("N2T_TABS_EXIT_ON_EMPTY"));
        tab_command("open", a, true);
        visible(output, a, true);
        tab_command("open", b, true);
        wait_label(output, "…");
        assert(!n2t_client_desktop_output_size(output, &size));
        n2t_desktop_scene active = wait_layer(output, false);
        key(output, active, 4);
        for (int i = 0; i < 2; i++) {
            int x = wait_label(output, "✓");
            click(output, active, (n2t_draw_rounded_rect){.x = x, .y = active.height - 10});
        }
        wait_label(output, "…"); /* The producer resumes only after the active-tab acknowledgement. */

        /* Another writer holds focus, so switching back cannot trigger a terminal focus event. */
        cmd("desktop.tab.1", true);
        visible(output, a, false);
        n2t_client *writer = peer(writerfd, N2T_CLIENT_ROLE_VIEWER, writer_caps);
        assert(!n2t_client_session_attach_managed(writer, &(n2t_session_attach_managed){
            ++request, b.session, {b.launch, 16}, N2T_VIEW_MODE_WRITER}));
        next(writer, N2T_OP_SESSION_VIEW_REPLY);
        n2t_header h;
        const uint8_t *p;
        size_t len;
        int fd;
        assert(n2t_client_step(writer, 5000) == 1);
        assert(n2t_client_poll_frame(writer, &h, &p, &len, &fd) == 1 && fd < 0);
        assert(h.opcode == N2T_OP_SURFACE_CONFIGURE);
        assert(!n2t_client_send_focus(writer, h.target_id, true));
        assert(!n2t_client_send_key(writer, h.target_id,
                                    &(n2t_key_event){4, 0, N2T_KEY_ACTION_PRESS}));
        assert(!n2t_client_flush(writer, 5000));
        wait_label(output, "✓");
        verify(b, "term-2", true, 2, 2);
        cmd("desktop.tab.2", true);
        wait_layer(output, false);
        wait_label(output, "✓"); /* The server must clear DONE to deliver the identical report. */
        cmd("desktop.tab.2", true);
        wait_label(output, "…");
        n2t_client_destroy(writer);
        finish(false);
        start_plugin(picker, manager[8], ui[8], state, "overview");
        n2t_desktop_scene scene = overview_input(output, "J");
        wait_label(output, "Session 1");
        key(output, scene, 40);
        char line[80];
        format_command(line, "switch", b);
        expect(line);
        finish(false);
        start(path, manager[9], ui[9], state);
        cmd(line, true);
        tabs_checkpoint saved;
        assert(pread(state, &saved, sizeof saved, 0) == sizeof saved);
        assert(saved.count == 2 && tabs_same(saved.active, b));
        assert(!saved.members[0].group && tabs_same(saved.members[0].id, b));
        assert(saved.members[1].group == 1 && tabs_same(saved.members[1].id, a));
        verify(a, "work", true, 0, 0);
        verify(b, "term-2", true, 1, 1);
        tab_command("switch", a, true);
        wait_layer(output, false);
        finish(false);
        start_plugin(picker, manager[10], ui[10], state, "overview");
        scene = overview_input(output, "a");
        wait_label(output, "No tabs need attention");
        type_text(output, scene, "a");
        wait_label(output, "…");
        type_text(output, scene, "j");
        type_text(output, scene, "p");
        type_text(output, scene, "y");
        wait_label(output, "Unpin session");
        verify(b, "term-2", true, 0, 0);
        key(output, scene, 28);
        wait_label(output, "Other tabs");
        verify(b, "term-2", false, 0, 0);
        wait_label(output, "Session 1/1   1 tab");
        verify(b, NULL, false, 0, 0);
        key(output, scene, 41);
        expect("cancel");
        finish(false);
    }
    tabs_id b = launch("second", 30), stale = b;
    stale.launch[0]++;
    start(path, manager[0], ui[0], state);
    tab_command("open", stale, false);
    tab_command("open", a, true);
    if (!picker) visible(output, a, true);
    tab_command("open", b, true);
    visible(output, b, false);
    tab_command("guard desktop.tab.detach", a, false);
    tab_command("guard desktop.stop", a, false);
    tab_command("guard desktop.rename", a, false);
    tab_command("guard desktop.persist", stale, false);
    char guarded[80];
    format_command(guarded, "guard desktop.tab.popout", a);
    assert(dprintf(control, "%s\n", guarded) > 0);
    expect("popout.denied");
    cmd("desktop.detach", false);
    assert(!n2t_client_session_set_persist(
        admin, &(n2t_session_set_persist){
                   ++request, b.session, {b.launch, 16}, N2T_PERSIST_ACTION_UNPIN}));
    next(admin, N2T_OP_SESSION_RESULT);
    cmd("desktop.rename dev", true);
    verify(b, "dev", false, 1, 1);
    popout(b, false);
    cmd("popout.failed", true);
    cmd("popout.ok", false);
    verify(b, "dev", false, 1, 1);
    popout(b, false);
    cmd("desktop.tab.1", true);
    cmd("popout.ok", true);
    cmd("desktop.tab.2", false);
    verify(a, "work", true, 1, 1);
    verify(b, "dev", false, 0, 0);
    tab_command("open", b, true);
    shortcut(true, "r");
    n2t_desktop_scene rename_scene = wait_layer(output, true);
    cmd("modal.accept", true);
    acknowledge_rename(output, true, "dev");
    key(output, rename_scene, 28);
    type_text(output, rename_scene, "yé界");
    key(output, rename_scene, 42);
    key(output, rename_scene, 40);
    wait_layer(output, false);
    verify(b, "devyé", false, 1, 1);
    shortcut(true, "r");
    rename_scene = wait_layer(output, true);
    acknowledge_rename(output, false, "devyé");
    type_text(output, rename_scene, "x");
    acknowledge_rename(output, false, "devyéx");
    key(output, rename_scene, 41);
    wait_layer(output, false);
    verify(b, "devyé", false, 1, 1);
    for (int confirm = 0; confirm < 2; confirm++) {
        shortcut(true, "r");
        rename_scene = wait_layer(output, true);
        acknowledge_rename(output, confirm, "devyé");
        type_text(output, rename_scene, "z");
        click(output, rename_scene, acknowledge_rename(output, confirm, "devyéz"));
        wait_layer(output, false);
        verify(b, confirm ? "devyéz" : "devyé", false, 1, 1);
    }
    cmd("overview.rename test.foo", true);
    shortcut(false, "g");
    shortcut(false, "Shift+g");
    shortcut(false, "Shift+h");
    shortcut(false, "Shift+l");
    shortcut(false, "Shift+h");
    shortcut(true, "Tab");
    visible(output, a, false);
    verify(a, "work", true, 1, 1);
    verify(b, "test.foo", false, 1, 1);
    finish(true);
    verify(a, "work", true, 1, 1);
    verify(b, "test.foo", false, 1, 1);
    substitute(alt, b);
    visible(output, b, false);
    if (picker) {
        start_plugin(picker, manager[5], ui[5], state, "overview");
        /* No prompt frame is acknowledged before y. The writer must survive. */
        close_overview(output, overview_input(output, "xyNhL5Hd"));
        tabs_checkpoint saved;
        assert(pread(state, &saved, sizeof saved, 0) == sizeof saved);
        assert(saved.count == 2 && tabs_same(saved.active, a));
        assert(tabs_same(saved.members[0].id, a) && tabs_same(saved.members[1].id, b));
        assert(saved.members[1].group == TABS_LOOSE && !saved.members[1].mode);
        verify(b, "test.foo", true, 0, 0);
    }
    tabs_id c = launch("guest", 30);
    if (picker) {
        tabs_checkpoint saved;
        assert(pread(state, &saved, sizeof saved, 0) == sizeof saved);
        saved.members[2] = saved.members[1];
        saved.members[1] = (tabs_member){.id = c, .group = 7};
        saved.count = 3;
        assert(pwrite(state, &saved, sizeof saved, 0) == sizeof saved);
        start_plugin(picker, manager[6], ui[6], state, "overview");
        /* Move b through group 7 into this window, then reorder across F5. */
        n2t_desktop_scene scene = overview_input(output, "jjKKJKL5py");
        /* Even with a writer, unpin must ignore Yes until the prompt frame is acknowledged. */
        wait_label(output, "Unpin session");
        verify(b, "test.foo", true, 1, 1);
        /* A snapshot for another session must preserve the attached writer's prompt. */
        assert(!n2t_client_session_rename(admin, &(n2t_session_rename){
            ++request, c.session, {c.launch, 16}, {"other", 5}}));
        next(admin, N2T_OP_SESSION_RESULT);
        wait_label(output, "Unpin session");
        key(output, scene, 28);
        wait_label(output, "This window");
        close_overview(output, scene);
        assert(pread(state, &saved, sizeof saved, 0) == sizeof saved);
        assert(saved.count == 3 && tabs_same(saved.active, a));
        assert(tabs_same(saved.members[0].id, a) && tabs_same(saved.members[1].id, b));
        assert(!saved.members[1].group && saved.members[1].mode == N2T_VIEW_MODE_WRITER);
        assert(tabs_same(saved.members[2].id, c) && saved.members[2].group == 7);
        verify(b, "test.foo", false, 1, 1);
        /* Restore the loose guest used by the tab movement tests below. */
        assert(!n2t_client_session_rename(admin, &(n2t_session_rename){
            ++request, c.session, {c.launch, 16}, {"guest", 5}}));
        next(admin, N2T_OP_SESSION_RESULT);
        saved.members[2].group = TABS_LOOSE;
        assert(pwrite(state, &saved, sizeof saved, 0) == sizeof saved);
    }
    start(path, manager[1], ui[1], state);
    visible(output, a, false);
    if (picker) shortcut(false, "Shift+l");
    cmd("desktop.tab.1", true);
    visible(output, b, false);
    verify(b, "test.foo", false, 1, 1);
    cmd("desktop.stop", true);
    cmd("modal.presented", false);
    cmd("modal.yes", true);
    verify(b, "test.foo", false, 1, 1);
    acknowledge_prompt(output, false, b);
    cmd("modal.left", true);
    acknowledge_prompt(output, false, b);
    verify(b, "test.foo", false, 1, 1);
    cmd("modal.right", true);
    n2t_draw_rounded_rect stop = acknowledge_prompt(output, true, b);
    size.scale = 2;
    assert(!n2t_client_desktop_output_size(output, &size) && !n2t_client_flush(output, 5000));
    n2t_desktop_scene scene;
    do {
        n2t_bytes data = next(output, N2T_OP_DESKTOP_SCENE);
        assert(n2t_decode_desktop_scene(&scene, data.data, data.len) > 0);
    } while (scene.scale != size.scale);
    cmd("modal.accept", false);
    verify(b, "test.foo", false, 1, 1);
    cmd("desktop.stop", true);
    scene = wait_layer(output, true);
    /* The Stop button overlaps its previous position, but this frame has no ACK yet. */
    click(output, scene, stop);
    acknowledge_prompt(output, false, b);
    key(output, scene, 43);
    acknowledge_prompt(output, true, b);
    key(output, scene, 43);
    acknowledge_prompt(output, false, b);
    cmd("modal.accept", true);
    cmd("modal.cancel", false);
    wait_layer(output, false);
    verify(b, "test.foo", false, 1, 1);
    cmd("desktop.stop", true);
    wait_layer(output, true);
    acknowledge_prompt(output, false, b);
    cmd("modal.right", true);
    cmd("modal.cancel", true);
    verify(b, "test.foo", false, 1, 1);
    wait_layer(output, false);
    cmd("desktop.stop", true);
    scene = wait_layer(output, true);
    click(output, scene, acknowledge_prompt(output, false, b));
    wait_layer(output, false);
    verify(b, "test.foo", false, 1, 1);
    shortcut(true, "Shift+d");
    verify(b, "test.foo", true, 0, 0);
    verify(a, "work", true, 1, 1);
    shortcut(false, "Shift+k");
    verify(b, "test.foo", true, 1, 1);
    shortcut(false, "Shift+j");
    verify(b, "test.foo", true, 0, 0);
    shortcut(false, "Shift+k");
    tab_command("spectate", c, true);
    verify(c, "guest", true, 1, 0);
    popout(c, true);
    cmd("popout.ok", true);
    cmd("desktop.tab.3", false);
    verify(c, "guest", true, 0, 0);
    verify(a, "work", true, 1, 1);
    verify(b, "test.foo", true, 1, 1);
    tab_command("spectate", c, true);
    shortcut(true, "d");
    verify(c, "guest", true, 0, 0);
    verify(a, "work", true, 0, 0);
    verify(b, "test.foo", true, 0, 0);
    finish(false);
    start(path, manager[3], ui[3], state);
    tab_command("open", a, true);
    verify(b, "test.foo", true, 1, 1);
    verify(c, "guest", true, 0, 0);
    cmd("desktop.tab.1", true);
    cmd("desktop.stop", true);
    scene = wait_layer(output, true);
    acknowledge_prompt(output, false, b);
    key(output, scene, 79);
    click(output, scene, acknowledge_prompt(output, true, b));
    wait_layer(output, false);
    verify(b, NULL, false, 0, 0);
    verify(a, "work", true, 1, 1);
    shortcut(true, "c");
    wait_label(output, "…");
    shortcut(false, "a");
    cmd("overview.accept", false); /* Working alone needs no attention. */
    shortcut(false, "a");
    cmd("overview.accept", true);
    shortcut(true, "p");
    shortcut(true, "Shift+Tab");
    verify(a, "work", true, 1, 1);
    tab_command("open", c, true);
    tab_command("guard desktop.persist", c, true);
    finish(false);
    verify(a, "work", true, 1, 1);
    verify(c, "guest", false, 1, 1);
    start(path, manager[4], ui[4], state);
    cmd("close", true);
    verify(a, "work", true, 0, 0);
    verify(c, NULL, false, 0, 0);
    struct pollfd closed = {control, POLLIN, 0};
    char byte;
    assert(poll(&closed, 1, 5000) == 1 && read(control, &byte, 1) == 0);
    assert(!n2t_client_session_history_get(admin, &(n2t_session_history_get){++request}));
    n2t_bytes data = next(admin, N2T_OP_SESSION_HISTORY_REPLY);
    n2t_session_history_reply history;
    assert(n2t_decode_session_history_reply(&history, data.data, data.len) > 0);
    assert(history.kind == N2T_HISTORY_KIND_RELAUNCH && history.session_id == c.session &&
           history.launch_id.len == 16 && !memcmp(history.launch_id.data, c.launch, 16));
    finish(false);
    if (picker) {
        assert(!setenv("N2T_TABS_EXIT_ON_EMPTY", "1", 1));
        assert(!setenv("N2T_TABS_RESTORING", "1", 1));
        start(path, manager[11], ui[11], state);
        expect("empty");
        closed.fd = control;
        assert(poll(&closed, 1, 5000) == 1 && read(control, &byte, 1) == 0);
        finish(false);
        assert(!unsetenv("N2T_TABS_RESTORING"));
        start(path, manager[12], ui[12], state);
        tab_command("open", stale, false);
        tab_command("spectate", stale, false);
        tab_command("switch", stale, false);
        tab_command("open", a, true);
        cmd("desktop.tab.detach", true);
        expect("empty");
        finish(false);
        assert(!unsetenv("N2T_TABS_EXIT_ON_EMPTY"));

        tabs_id guest = launch("observer", 30), target = launch("target", 30);
        start(path, manager[13], ui[13], state);
        tab_command("open", a, true);
        tab_command("spectate", guest, true);
        finish(false);
        tabs_checkpoint original;
        assert(pread(state, &original, sizeof original, 0) == sizeof original);
        /* The output still holds a writer for the first saved sibling. */
        tabs_checkpoint conflict = {.desktop = original.desktop, .count = 2,
                                    .members = {{.id = a, .group = 3}, {.id = target, .group = 3}}};
        assert(pwrite(state, &conflict, sizeof conflict, 0) == sizeof conflict);
        start(path, manager[14], ui[14], state);
        tab_command("switch", target, false);
        verify(target, "target", true, 0, 0);
        assert(pread(state, &conflict, sizeof conflict, 0) == sizeof conflict);
        assert(tabs_same(conflict.members[0].id, a) && tabs_same(conflict.members[1].id, target));
        finish(false);

        /* The spectator releases first, then the writer's detach is denied. */
        tabs_member writer = original.members[0];
        original.members[0] = original.members[1];
        original.members[1] = writer;
        original.members[2] = (tabs_member){.id = target, .group = 3};
        assert(pwrite(state, &original, sizeof original, 0) == sizeof original);
        start(path, manager[15], ui[15], state);
        tab_command("switch", target, false);
        verify(guest, "observer", true, 1, 0);
        verify(a, "work", true, 1, 1);
        verify(target, "target", true, 0, 0);
        assert(pread(state, &original, sizeof original, 0) == sizeof original);
        assert(tabs_same(original.active, guest) && tabs_same(original.members[0].id, guest) &&
               tabs_same(original.members[1].id, a) && original.members[2].group == 3);
        /* Closing the last spectator now ends its session, so rollback cannot reacquire it. */
        assert(!n2t_client_session_set_persist(admin, &(n2t_session_set_persist){
            ++request, guest.session, {guest.launch, 16}, N2T_PERSIST_ACTION_UNPIN}));
        next(admin, N2T_OP_SESSION_RESULT);
        tab_command("switch", target, false);
        verify(guest, NULL, false, 0, 0);
        assert(pread(state, &original, sizeof original, 0) == sizeof original);
        assert(tabs_same(original.active, a) && tabs_same(original.members[0].id, a) &&
               !original.members[0].group);
        cmd("close", true);
        finish(false);

        /* A revoked token on the same desktop must not turn into a fresh attach. */
        assert(!setenv("N2T_TABS_RESTORING", "1", 1));
        assert(pwrite(state, &original, sizeof original, 0) == sizeof original);
        start(path, manager[17], ui[17], state);
        cmd("desktop.tab.1", false);
        verify(a, "work", true, 0, 0);
        finish(false);
        assert(!unsetenv("N2T_TABS_RESTORING"));

        /* A new window cannot inherit the other desktop's tabs. */
        original.desktop++;
        assert(pwrite(state, &original, sizeof original, 0) == sizeof original);
        start(path, manager[18], ui[18], state);
        cmd("desktop.tab.1", false);
        verify(a, "work", true, 0, 0);
        finish(false);

        /* Reuse of the active session number leaves the surviving writer unfocused. */
        tabs_id reader = launch("reader", 30);
        stale = target;
        stale.launch[0]++;
        original.active = stale;
        original.count = 3;
        original.members[1] = (tabs_member){.id = stale, .mode = N2T_VIEW_MODE_WRITER};
        original.members[2] = (tabs_member){.id = reader, .mode = N2T_VIEW_MODE_SPECTATOR};
        assert(pwrite(state, &original, sizeof original, 0) == sizeof original);
        assert(!setenv("N2T_TABS_RESTORING", "1", 1));
        start(path, manager[19], ui[19], state);
        cmd("desktop.persist", false);
        verify(a, "work", true, 1, 1);
        verify(target, "target", true, 0, 0);
        verify(reader, "reader", true, 1, 0);
        tabs_checkpoint saved;
        assert(pread(state, &saved, sizeof saved, 0) == sizeof saved);
        assert(!saved.active.session && !saved.members[0].group &&
               tabs_same(saved.members[0].id, a) && tabs_same(saved.members[1].id, reader) &&
               !saved.members[1].group && saved.members[2].group == TABS_LOOSE);
        assert(memcmp(saved.members[0].lease, original.members[0].lease, 24));
        cmd("desktop.tab.1", true);
        assert(pread(state, &saved, sizeof saved, 0) == sizeof saved && tabs_same(saved.active, a));
        cmd("close", true);
        finish(false);
        verify(a, "work", true, 0, 0);
        verify(reader, "reader", true, 0, 0);
        assert(!unsetenv("N2T_TABS_RESTORING"));
    }
    close(state);
    state = n2t_tmpfd("spectator");
    assert(!setenv("N2T_DESKTOP_ORIGIN", "ssh://dev/command", 1));
    start(path, manager[2], ui[2], state);
    tab_command("open", a, true);
    visible(ro, a, true);
    tab_command("open", a, true);
    wait_label(ro, "SSH dev");
    tab_command("open", a, true);
    wait_label(ro, "[RO]");
    cmd("desktop.persist", false);
    cmd("desktop.tab.new", false);
    cmd("desktop.stop", false);
    cmd("desktop.rename", false);
    cmd("overview.rename forbidden", false);
    cmd("desktop.tab.detach", false);
    cmd("desktop.detach", false);
    verify(a, "work", true, 1, 0);
    popout(a, true);
    cmd("popout.failed", true);
    verify(a, "work", true, 1, 0);
    popout(a, true);
    cmd("popout.ok", true);
    verify(a, "work", true, 0, 0);
    tab_command("open", a, true);
    cmd("close", true);
    verify(a, "work", true, 0, 0);
    finish(false);
    close(state);
    n2t_client_destroy(output);
    n2t_client_destroy(ro);
    n2t_client_destroy(admin);
    n2t_server_stop(s);
    assert(!pthread_join(thread, NULL));
    n2t_server_destroy(s);
    char file[128];
    snprintf(file, sizeof file, "%s/writer-0000000000000001", dir);
    assert(!unlink(file) && !rmdir(dir));
}

static void test_pointer_tabs(void)
{
    tabs_state s = {0};
    tabs_id a = {1, {1}}, b = {2, {2}}, c = {3, {3}};
    s.count = 3;
    s.rows[0].member = (tabs_member){.id = a, .group = 0, .mode = N2T_VIEW_MODE_WRITER};
    s.rows[1].member = (tabs_member){.id = b, .group = 0, .mode = N2T_VIEW_MODE_WRITER};
    s.rows[2].member = (tabs_member){.id = c, .group = 0, .mode = N2T_VIEW_MODE_WRITER};
    s.active = s.selected = a;
    s.origin = n2t_origin_parse("ssh://dev", false);
    strcpy(s.rows[0].name, "work");
    strcpy(s.rows[1].name, "helium");
    strcpy(s.rows[2].name, "dev");
    assert(!setenv("N2T_TABS_HEIGHT", "24", 1));
    n2t_pointer_event compact = {.x = 144, .button = 1, .action = N2T_POINTER_ACTION_PRESS};
    assert(!tabs_pointer(&s, 900, &compact) && s.pressing && tabs_same(s.drag_id, b));
    assert(!unsetenv("N2T_TABS_HEIGHT"));
    n2t_pointer_event press_badge = {.x = 39, .button = 1, .action = N2T_POINTER_ACTION_PRESS};
    assert(!tabs_pointer(&s, 115, &press_badge) && !s.pressing);
    press_badge.x++;
    assert(!tabs_pointer(&s, 115, &press_badge) && s.pressing && tabs_same(s.drag_id, a));
    n2t_pointer_event drag = {.x = 180, .button = 1, .action = N2T_POINTER_ACTION_PRESS};
    assert(!tabs_pointer(&s, 900, &drag));
    drag.action = N2T_POINTER_ACTION_MOVE;
    for (drag.x = 236; drag.x <= 238; drag.x++) {
        assert(!tabs_pointer(&s, 900, &drag));
        assert(tabs_same(s.rows[0].member.id, a));
    }
    drag.x = 306;
    assert(tabs_pointer(&s, 900, &drag) == TABS_PTR_REDRAW && tabs_same(s.rows[1].member.id, a));
    drag.x = 194;
    assert(tabs_pointer(&s, 900, &drag) == TABS_PTR_REDRAW && tabs_same(s.rows[0].member.id, a));
    /* Badge [0,125), then tabs of 110, 140 and 95 pixels. */
    n2t_pointer_event edge = {.x = 124, .button = 1, .action = N2T_POINTER_ACTION_PRESS};
    assert(!tabs_pointer(&s, 900, &edge) && !s.pressing);
    edge.x = 470;
    assert(!tabs_pointer(&s, 900, &edge) && !s.pressing);
    /* At 440 px each tab loses half its width above the 95 px minimum. */
    edge.x = 226;
    assert(!tabs_pointer(&s, 440, &edge) && tabs_same(s.drag_id, a));
    edge.x = 227;
    assert(!tabs_pointer(&s, 440, &edge) && tabs_same(s.drag_id, b));
    edge.x = 234;
    assert(!tabs_pointer(&s, 900, &edge) && tabs_same(s.drag_id, a));
    n2t_pointer_event press = {.x = 235, .y = 10, .button = 1, .action = N2T_POINTER_ACTION_PRESS};
    n2t_pointer_event rel = {.x = 235, .y = 10, .button = 1, .action = N2T_POINTER_ACTION_RELEASE};
    assert(!tabs_pointer(&s, 900, &press));
    assert(tabs_pointer(&s, 900, &rel) == TABS_PTR_COMMIT);
    assert(tabs_same(s.active, b));
    /* Drag slot 2 (c) to slot 0 (before a). */
    n2t_pointer_event dp = {.x = 375, .y = 10, .button = 1, .action = N2T_POINTER_ACTION_PRESS};
    n2t_pointer_event dm = {.x = 20, .y = 10, .button = 1, .action = N2T_POINTER_ACTION_MOVE};
    n2t_pointer_event dr = {.x = 20, .y = 10, .button = 1, .action = N2T_POINTER_ACTION_RELEASE};
    assert(!tabs_pointer(&s, 900, &dp) && tabs_same(s.drag_id, c));
    dm.x = 179;
    assert(tabs_pointer(&s, 900, &dm) == TABS_PTR_REDRAW);
    assert(tabs_same(s.rows[0].member.id, c) && tabs_same(s.rows[1].member.id, a) &&
           tabs_same(s.rows[2].member.id, b));
    assert(tabs_pointer(&s, 900, &dr) == TABS_PTR_COMMIT);
    assert(tabs_same(s.active, c));
    /* Dragging past the two compressed tabs must not reach hidden tab 3. */
    n2t_pointer_event left = {.x = 65, .button = 1, .action = N2T_POINTER_ACTION_PRESS};
    n2t_pointer_event margin = {.x = 375, .action = N2T_POINTER_ACTION_MOVE};
    n2t_pointer_event leave = {.action = N2T_POINTER_ACTION_LEAVE};
    assert(!tabs_pointer(&s, 260, &left));
    assert(tabs_pointer(&s, 260, &margin) == TABS_PTR_REDRAW);
    assert(tabs_same(s.rows[1].member.id, c) && tabs_same(s.rows[2].member.id, b));
    assert(!tabs_pointer(&s, 260, &leave));
    assert(!s.pressing && !s.dragging);
    assert(!tabs_pointer(&s, 260, &dm));
    assert(!tabs_pointer(&s, 260, &dr));
    assert(tabs_same(s.rows[1].member.id, c));

    /* With b active the two visible slots are c and b. */
    s.active = b;
    assert(!tabs_pointer(&s, 260, &left) && tabs_same(s.drag_id, c));
    assert(tabs_pointer(&s, 260, &rel) == TABS_PTR_COMMIT && tabs_same(s.active, c));
    /* Only the transport and one partial slot fit. */
    edge.x = 64;
    assert(!tabs_pointer(&s, 240, &edge) && !s.pressing);
    edge.x = 65;
    assert(!tabs_pointer(&s, 240, &edge) && tabs_same(s.drag_id, c));
    assert(!tabs_pointer(&s, 240, &leave));

    /* Follow the pressed tab across a reorder, then reject a replacement launch. */
    assert(!tabs_pointer(&s, 900, &press));
    tabs_transfer(&s, 1, 0, 2);
    dm.x = 20;
    assert(tabs_pointer(&s, 900, &dm) == TABS_PTR_REDRAW);
    assert(tabs_same(s.rows[0].member.id, c));
    s.rows[0].member.id.launch[0]++;
    assert(!tabs_pointer(&s, 900, &dr));
    assert(!s.pressing && !s.dragging && tabs_same(s.active, c));
    s.rows[0].member.id = c;

    /* Read-only mode ignores pointer clicks and drags. */
    s.readonly = true;
    assert(!tabs_pointer(&s, 800, &press));
    assert(!tabs_pointer(&s, 800, &rel));
    assert(tabs_same(s.active, c));
}

int main(int argc, char **argv)
{
    if (argc == 3 && !strcmp(argv[1], "--app")) {
        app(strtoul(argv[2], NULL, 10));
        return 0;
    }
    self = argv[0];
    assert(!unsetenv("N2T_TABS_PIN"));
    assert(!unsetenv("N2T_TABS_HEIGHT"));
    assert(!setenv("N2T_TERM_CELL_W", "15", 1) && !setenv("N2T_TERM_CELL_H", "37", 1));
    tab_style_test();
    activity_test();
    unit();
    test_pointer_tabs();
    test_popout();
    if (argc != 2 || strcmp(argv[1], "--unit"))
        live(argc >= 2 ? argv[1] : "./n2t-tabs", argc == 3 ? argv[2] : NULL);
    puts("tabs plugin tests passed");
    return 0;
}
