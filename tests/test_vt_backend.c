#include "vt_selection.h"
#include "vt_render.h"
#include "term_input.h"

#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static n2t_vt *create(void)
{
    n2t_theme theme = n2t_theme_gogh();
    n2t_vt *vt = n2t_vt_create(12, 3, 1000, NULL, &theme);
    assert(vt);
    return vt;
}

static void feed(n2t_vt *vt, const char *s)
{
    assert(n2t_vt_feed(vt, (const uint8_t *)s, strlen(s)) == 0);
}

typedef struct {
    n2t_cell cells[4][16];
    char text[4][16][64];
    unsigned count, mask;
} grid;

static int collect(void *ctx, const n2t_cell *cell)
{
    grid *g = ctx;
    unsigned x = cell->col, y = cell->row;
    assert(x < 16 && y < 4 && cell->grapheme.len < sizeof g->text[y][x]);
    g->cells[y][x] = *cell;
    if (cell->grapheme.len) memcpy(g->text[y][x], cell->grapheme.data, cell->grapheme.len);
    g->text[y][x][cell->grapheme.len] = 0;
    g->cells[y][x].grapheme.data = g->text[y][x];
    g->count++;
    g->mask |= 1u << y;
    return 0;
}

static int cancel(void *ctx, const n2t_cell *cell)
{
    (void)ctx;
    (void)cell;
    return -ECANCELED;
}

static void snapshot(n2t_vt *vt, grid *g, bool full)
{
    g->count = g->mask = 0;
    assert(!n2t_vt_snapshot_cells(vt, full, collect, g));
}

static void line(n2t_vt *vt, unsigned row, const char *want)
{
    char buf[128];
    size_t len;
    assert(n2t_vt_read_line(vt, row, NULL, 0, &len) == -ENOBUFS);
    assert(len == strlen(want));
    assert(!n2t_vt_read_line(vt, row, buf, len + 1, &len));
    assert(!strcmp(buf, want));
}

static void test_theme_boundaries(void)
{
    n2t_vt *vt = create();
    n2t_theme theme = n2t_theme_gogh();
    uint32_t palette[16] = {[1] = 0x123456ff};
    feed(vt, "\033]10;#334455\a\033[3");
    n2t_vt_set_theme(vt, &theme, palette);
    palette[1] = 0xabcdefff;
    n2t_vt_set_theme(vt, &theme, palette);
    feed(vt, "1mA\033[0mB\033]0;ti");
    grid g = {0};
    snapshot(vt, &g, true);
    assert(g.cells[0][0].fg == palette[1] && g.cells[0][1].fg == theme.fg);
    n2t_vt_set_theme(vt, &theme, palette);
    feed(vt, "tle\a\033P$q");
    assert(!strcmp(n2t_vt_title(vt), "title"));
    n2t_vt_set_theme(vt, &theme, palette);
    feed(vt, "m\033\\\xc3");
    n2t_vt_set_theme(vt, &theme, palette);
    feed(vt, "\xa9\033]7501;wor");
    n2t_vt_set_theme(vt, &theme, palette);
    feed(vt, "king\a\033]10;#112233\aC");
    assert(n2t_vt_activity(vt) == N2T_ACTIVITY_WORKING);
    line(vt, 0, "ABéC");
    snapshot(vt, &g, true);
    assert(g.cells[0][3].fg == 0x112233ff);
    n2t_vt_destroy(vt);
}

static void test_capture_suffix(void)
{
    n2t_theme theme = n2t_theme_gogh();
    n2t_vt *vt = n2t_vt_create(10, 1, 0, NULL, &theme);
    assert(vt);
    feed(vt, "abcdefghij");
    n2t_buf buf;
    n2t_buf_init(&buf, 8);
    assert(!n2t_vt_capture(vt, 0, false, &buf) && buf.len == 8 && !memcmp(buf.data, "cdefghij", 8));
    feed(vt, "\rabcdefghie\xcc\x81");
    assert(!n2t_vt_capture(vt, 0, false, &buf) && buf.len == 8 &&
           !memcmp(buf.data, "efghie\xcc\x81", 8));
    n2t_buf_free(&buf);
    n2t_buf_init(&buf, 2);
    assert(!n2t_vt_capture(vt, 0, false, &buf) && !buf.len);
    n2t_buf_free(&buf);
    n2t_vt_destroy(vt);
}

static void test_copy_range(void)
{
    n2t_vt *vt = create();
    n2t_buf buf;
    n2t_buf_init(&buf, 128);
    feed(vt, "abcdefghijk界z\r\n");
    assert(!n2t_vt_copy_range(vt, 9, 0, 4, 1, &buf));
    const char expected[] = "jk界z  ";
    assert(buf.len == sizeof expected - 1 && !memcmp(buf.data, expected, buf.len));
    assert(!n2t_vt_copy_range(vt, 1, 1, 0, 2, &buf));
    const char blank[] = "界z\n ";
    assert(buf.len == sizeof blank - 1 && !memcmp(buf.data, blank, buf.len));
    assert(n2t_vt_draw_changed(vt) == 1);
    n2t_buf_free(&buf);
    n2t_buf_init(&buf, 4);
    assert(n2t_vt_copy_range(vt, 0, 0, 4, 1, &buf) == -EMSGSIZE && !buf.len);
    assert(!n2t_vt_copy_range(vt, 0, 0, 1, 0, &buf));
    assert(buf.len == 2 && !memcmp(buf.data, "ab", 2));
    n2t_buf_free(&buf);
    n2t_vt_destroy(vt);
}

static void test_grid(void)
{
    n2t_vt *vt = create();
    grid g = {0};
    feed(vt, "hello\033[2;3H!");
    uint16_t x, y;
    bool visible;
    uint8_t shape;
    assert(!n2t_vt_cursor(vt, &x, &y, &visible, &shape));
    assert(x == 3 && y == 1 && visible && shape == N2T_VT_BLOCK);
    snapshot(vt, &g, true);
    assert(g.count == 36 && !strcmp(g.text[0][0], "h") && !strcmp(g.text[1][2], "!"));
    assert(g.cells[0][0].fg == 0xd4be98ff && g.cells[0][0].bg == 0x141617ff);
    snapshot(vt, &g, false);
    assert(!g.count);
    feed(vt, "\b?");
    line(vt, 1, "  ?");
    assert(n2t_vt_snapshot_cells(vt, false, cancel, NULL) == -ECANCELED);
    snapshot(vt, &g, false);
    assert(g.count == 12 && g.mask == 2 && !strcmp(g.text[1][2], "?"));
    snapshot(vt, &g, false);
    assert(!g.count);
    feed(vt, "\033]11;#173452\007");
    assert(n2t_vt_snapshot_cells(vt, false, cancel, NULL) == -ECANCELED);
    snapshot(vt, &g, false);
    assert(g.count == 36 && g.cells[2][11].bg == 0x173452ff);
    snapshot(vt, &g, false);
    assert(!g.count);
    feed(vt, "\033[?1049h\033[Halt");
    line(vt, 0, "alt");
    feed(vt, "\033[?1049l");
    line(vt, 0, "hello");
    feed(vt, "\033[2J\033[?25l\033[6 q");
    line(vt, 0, "");
    line(vt, 1, "");
    assert(!n2t_vt_cursor(vt, NULL, NULL, &visible, &shape));
    assert(!visible && shape == N2T_VT_BAR);
    assert(n2t_vt_resize(vt, 0, 1) == -EINVAL);
    assert(!n2t_vt_resize(vt, 16, 4));
    feed(vt, "\033[4;16HZ");
    snapshot(vt, &g, false);
    assert(g.count == 64 && !strcmp(g.text[3][15], "Z"));
    n2t_vt_destroy(vt);
}

static void test_styles(void)
{
    n2t_vt *vt = create();
    grid g = {0};
    feed(vt, "\033[31;44mA\033[92;103mB\033[38;5;196;48;5;21mC"
             "\033[38;2;234;105;98;48;2;1;2;3;1;3;4;9mD\033[0;7mE\033[0mF");
    snapshot(vt, &g, true);
    n2t_cell *c = g.cells[0];
    assert(c[0].fg == 0xea6962ff && c[0].bg == 0x7daea3ff);
    assert(c[1].fg == 0xa9b665ff && c[1].bg == 0xd8a657ff);
    assert(c[2].fg == 0xff0000ff && c[2].bg == 0x0000ffff);
    assert(c[3].fg == 0xea6962ff && c[3].bg == 0x010203ff);
    assert(c[3].style == (N2T_CELL_STYLE_BOLD | N2T_CELL_STYLE_ITALIC |
                          N2T_CELL_STYLE_UNDERLINE | N2T_CELL_STYLE_STRIKETHROUGH));
    assert(c[4].fg == 0x141617ff && c[4].bg == 0xd4be98ff && !c[5].style);
    n2t_vt_destroy(vt);

    uint32_t palette[16] = {[1] = 0x123456ff};
    n2t_theme theme = n2t_theme_gogh();
    theme.fg = 0xabcdefff;
    theme.bg = 0x102030ff;
    vt = n2t_vt_create(4, 2, 0, palette, &theme);
    assert(vt);
    feed(vt, "X\033[31mY");
    snapshot(vt, &g, true);
    assert(c[0].fg == 0xabcdefff && c[0].bg == 0x102030ff && c[1].fg == palette[1]);
    n2t_vt_destroy(vt);
}

static void test_copy_viewport(void)
{
    n2t_vt *vt = create();
    feed(vt, "zero\r\none\r\ntwo\r\nthree\r\nfour");
    assert(!n2t_vt_scroll_viewport(vt, -1));
    assert(!n2t_vt_copy_begin(vt));
    assert(!n2t_vt_scroll_viewport(vt, -1));
    feed(vt, "\r\nfive\r\nsix");
    assert(n2t_vt_copy_hold(vt, 1, 0));
    line(vt, 0, "zero");
    n2t_vt_copy_end(vt);
    line(vt, 0, "one");
    assert(!n2t_vt_scroll_viewport(vt, 100));
    assert(!n2t_vt_copy_begin(vt));
    assert(!n2t_vt_scroll_viewport(vt, -2));
    feed(vt, "\033[?1049h");
    assert(!n2t_vt_copy_hold(vt, 0, 0));
    n2t_vt_copy_end(vt);
    /* A second selection on the alternate screen must leave the
     * pending primary viewport restoration intact. */
    assert(!n2t_vt_copy_begin(vt));
    feed(vt, "alt");
    assert(n2t_vt_copy_hold(vt, 0, 0));
    n2t_vt_copy_end(vt);
    feed(vt, "\033[?1049l");
    line(vt, 2, "six");
    n2t_vt_destroy(vt);
}

static void test_select_at(void)
{
    n2t_vt *vt = create();
    n2t_buf text;
    n2t_buf_init(&text, 1024);
    uint32_t a, b;
    feed(vt, "x café\r\n0123456789abcdef\r\nlast");
    assert(n2t_vt_scroll_edge(vt, false) == 1);
    assert(!n2t_vt_scroll_edge(vt, false));
    assert(!n2t_vt_select_at(vt, 0, 0, false, &a, &b, &text));
    assert(!a && !b && text.len == 1 && *text.data == 'x');
    assert(!n2t_vt_select_at(vt, 5, 0, false, &a, &b, &text));
    assert(a == 2 && b == 5 && text.len == 5 && !memcmp(text.data, "café", 5));
    assert(!n2t_vt_select_at(vt, 2, 2, true, &a, &b, &text));
    assert(a == 12 && b == 27 && text.len == 16 && !memcmp(text.data, "0123456789abcdef", 16));
    assert(n2t_vt_scroll_edge(vt, true) == 1);
    assert(!n2t_vt_scroll_edge(vt, true));
    feed(vt, "\r\nmore");
    assert(!n2t_vt_select_at(vt, 0, 0, true, &a, &b, &text));
    assert(!a && b == 3 && text.len == 16);
    feed(vt, "\033[?1049h");
    assert(!n2t_vt_scroll_edge(vt, false) && !n2t_vt_scroll_edge(vt, true));
    feed(vt, "\033[Hx 界字");
    assert(!n2t_vt_select_at(vt, 3, 0, false, &a, &b, &text));
    assert(a == 2 && b == 5 && text.len == 6 && !memcmp(text.data, "界字", 6));
    n2t_buf_free(&text);
    n2t_vt_destroy(vt);
}

static void test_unicode_scroll(void)
{
    n2t_vt *vt = create();
    grid g = {0};
    const char *s = "ñ€界🙂e\xcc\x81";
    for (size_t i = 0; s[i]; ++i) assert(!n2t_vt_feed(vt, (const uint8_t *)s + i, 1));
    line(vt, 0, s);
    snapshot(vt, &g, true);
    assert(!strcmp(g.text[0][0], "ñ") && !strcmp(g.text[0][1], "€"));
    assert(!strcmp(g.text[0][2], "界") && !strcmp(g.text[0][4], "🙂"));
    assert(!strcmp(g.text[0][6], "e\xcc\x81"));
    feed(vt, "\r\none\r\ntwo\r\nthree\r\nfour");
    line(vt, 0, "two");
    assert(!n2t_vt_scroll_viewport(vt, -1));
    line(vt, 0, "one");
    assert(!n2t_vt_scroll_viewport(vt, -100));
    line(vt, 0, s);
    bool visible;
    assert(!n2t_vt_cursor(vt, NULL, NULL, &visible, NULL) && !visible);
    assert(!n2t_vt_scroll_viewport(vt, 100));
    line(vt, 2, "four");
    n2t_vt_destroy(vt);

    n2t_theme theme = n2t_theme_gogh();
    vt = n2t_vt_create(12, 3, 0, NULL, &theme);
    assert(vt);
    feed(vt, "zero\r\none\r\ntwo\r\nthree\r\nfour");
    assert(!n2t_vt_scroll_viewport(vt, -100));
    line(vt, 0, "two");
    assert(!n2t_vt_scroll_edge(vt, false) && !n2t_vt_scroll_edge(vt, true));
    n2t_vt_destroy(vt);
}

static void reply(void *ctx, const uint8_t *bytes, size_t len)
{
    assert(!n2t_buf_write(ctx, bytes, len));
}

static void test_effects(void)
{
    n2t_vt *vt = create();
    feed(vt, "\033[?202");
    assert(!n2t_vt_sync_output(vt));
    feed(vt, "6htext\033[?2026");
    assert(n2t_vt_sync_output(vt) && !n2t_vt_take_sync_release(vt));
    feed(vt, "l");
    assert(!n2t_vt_sync_output(vt) && n2t_vt_take_sync_release(vt));
    assert(!n2t_vt_take_sync_release(vt));
    feed(vt, "\033[?2026hmore\033[?2026l");
    assert(!n2t_vt_sync_output(vt) && n2t_vt_take_sync_release(vt));
    assert(!*n2t_vt_title(vt) && !*n2t_vt_cwd(vt));
    feed(vt, "\033]0;first\a");
    assert(!strcmp(n2t_vt_title(vt), "first"));
    feed(vt, "\033]2;next\033\\\033]7;file://host/a%");
    feed(vt, "20b/ñ\033\\");
    assert(!strcmp(n2t_vt_title(vt), "next"));
    assert(!strcmp(n2t_vt_cwd(vt), "/a b/ñ"));
    feed(vt, "\033]52;c;aGVs");
    feed(vt, "bG8=\a");
    size_t len;
    uint8_t *data = n2t_vt_take_osc52_clipboard(vt, &len);
    assert(data && len == 5 && !memcmp(data, "hello", len));
    free(data);
    assert(!n2t_vt_take_osc52_clipboard(vt, &len) && !len);
    n2t_buf b;
    assert(!n2t_buf_init(&b, 128));
    n2t_vt_set_reply_cb(vt, reply, &b);
    feed(vt, "\033_Ga=q,i=31,s=1,v=1,f=24,t=d;AAAA\033\\");
    const char kitty[] = "\033_Gi=31;OK\033\\";
    assert(b.len == sizeof kitty - 1 && !memcmp(b.data, kitty, b.len));
    b.len = 0;
    feed(vt, "\033[2;4H\033[6n\033[c");
    assert(b.len > 9 && !memcmp(b.data, "\033[2;4R\033[?", 9) && b.data[b.len-1] == 'c');
    feed(vt, "\033[H\033[KL\U0010EEEE\u0305\u0305R");
    grid g = {0};
    snapshot(vt, &g, true);
    assert(!g.cells[0][1].grapheme.len && !strcmp(g.text[0][2], "R"));
    line(vt, 0, "L R");
    n2t_buf_free(&b);
    n2t_vt_destroy(vt);
}

static void key(n2t_vt *vt, unsigned id, unsigned mod, const char *text, const char *want)
{
    uint8_t buf[64];
    size_t len;
    assert(!n2t_vt_encode_key(vt, id, mod, N2T_KEY_ACTION_PRESS, text, strlen(text),
                              buf, sizeof buf, &len));
    assert(len == strlen(want) && !memcmp(buf, want, len));
}

static void mouse(n2t_vt *vt, unsigned action, const char *want)
{
    uint8_t buf[64];
    size_t len;
    assert(!n2t_vt_encode_mouse(vt, 2, 1, 1, action, 0, buf, sizeof buf, &len));
    assert(len == strlen(want) && !memcmp(buf, want, len));
}

static void test_input(void)
{
    n2t_vt *vt = create();
    key(vt, 6, N2T_MODIFIER_CTRL, "", "\003");
    key(vt, 6, N2T_MODIFIER_CTRL, "c", "\003");
    key(vt, 0x52, 0, "", "\033[A");
    key(vt, 0x50, 0, "", "\033[D");
    key(vt, 0x28, 0, "", "\r");
    key(vt, 0x2a, 0, "", "\177");
    /* A full keyboard usage has page 7 in the upper half. Other pages
     * must not alias keyboard shortcuts or navigation keys. */
    key(vt, 0x70006, N2T_MODIFIER_CTRL, "", "\003");
    key(vt, 0x70028, 0, "", "\r");
    key(vt, 0x90006, N2T_MODIFIER_CTRL, "", "");
    key(vt, 0x90028, 0, "", "");
    key(vt, 0, 0, "ñ€", "ñ€");
    feed(vt, "\033[?1h");
    key(vt, 0x52, 0, "", "\033OA");
    key(vt, 0x70052, 0, "", "\033OA");
    size_t len;
    uint8_t buf[1];
    assert(n2t_vt_encode_key(vt, 0x52, 0, 1, NULL, 0, buf, 1, &len) == -ENOBUFS);
    assert(len == 3);
    feed(vt, "\033[>1u");
    key(vt, 0x14, 0, "", "");
    key(vt, 0x1e, N2T_MODIFIER_SHIFT, "", "");
    key(vt, 0x2c, 0, "", "");
    key(vt, 0x14, 0, "a", "a");
    key(vt, 0x14, N2T_MODIFIER_ALT, "", "\033[113;3u");
    key(vt, 6, N2T_MODIFIER_CTRL, "c", "\033[99;5u");
    feed(vt, "\033[<u");
    mouse(vt, N2T_POINTER_ACTION_PRESS, "");
    feed(vt, "\033[?1000h");
    mouse(vt, N2T_POINTER_ACTION_PRESS, "\033[M #\"");
    feed(vt, "\033[?1006h");
    mouse(vt, N2T_POINTER_ACTION_PRESS, "\033[<0;3;2M");
    mouse(vt, N2T_POINTER_ACTION_RELEASE, "\033[<0;3;2m");
    n2t_vt_destroy(vt);
}

static n2t_bytes first_grid(n2t_draw_builder *b, n2t_draw_iter *it)
{
    n2t_bytes payload;
    n2t_draw_command cmd;
    assert(!n2t_draw_builder_finish(b, &payload));
    assert(!n2t_draw_iter_init(it, payload.data, payload.len));
    assert(n2t_draw_iter_next(it, &cmd) == 1 && cmd.header.opcode == N2T_DRAW_CELL_GRID_DELTA);
    return cmd.body.cell_grid_delta.cells;
}

static n2t_cell next_cell(n2t_bytes *cells)
{
    n2t_cell cell;
    int n = n2t_decode_cell(&cell, cells->data, cells->len);
    assert(n > 0);
    cells->data += n;
    cells->len -= n;
    return cell;
}

static void test_retained_blanks(void)
{
    n2t_vt *vt = create();
    /* Erase on red, write a red space, leave a plain space, then decorate
     * two spaces and attach a combining mark to a third. */
    feed(vt, "\033[?25l\033[41m\033[3X\033[3G \033[0m \033[4m \033[0;9m \033[0m \xcc\x81");
    n2t_draw_builder b;
    assert(!n2t_draw_builder_init(&b));
    for (unsigned pass = 0; pass < 2; pass++) {
        if (pass) feed(vt, "\033]11;#ff0044\007");
        n2t_draw_builder_reset(&b);
        assert(!n2t_vt_build_frame(vt, &b, 0x141617ff, 8, 16, 96, 48));
        n2t_draw_iter it;
        n2t_draw_command cmd;
        n2t_bytes cells = first_grid(&b, &it);
        /* Once OSC 11 changes the default, even the gap must be painted. */
        for (unsigned i = 0; i < (pass ? 36u : 6u); i++) {
            n2t_cell c = next_cell(&cells);
            unsigned pos = !pass && i >= 3 ? i + 1 : i;
            assert(c.col == pos % 12 && c.row == pos / 12);
            if (pos < 3) assert(c.bg == 0xea6962ff);
            else if (pos == 4) assert(c.style & N2T_CELL_STYLE_UNDERLINE);
            else if (pos == 5) assert(c.style & N2T_CELL_STYLE_STRIKETHROUGH);
            else if (pos == 6)
                assert(c.grapheme.len == 3 && !memcmp(c.grapheme.data, " \xcc\x81", 3));
            else assert(c.bg == 0xff0044ff);
        }
        assert(!cells.len && !n2t_draw_iter_next(&it, &cmd));
    }
    n2t_draw_builder_free(&b);
    n2t_vt_destroy(vt);
}

static void test_image_cells(void)
{
    n2t_vt *vt = create();
    assert(!n2t_vt_resize_pixels(vt, 12, 3, 8, 16));
    n2t_draw_builder b;
    assert(!n2t_draw_builder_init(&b));
    feed(vt, "\033[48;2;0;0;255mXYZW\r"
             "\033_Ga=T,i=1,c=1,r=1,z=-1,q=2,f=32,s=1,v=1;/wAAgA==\033\\"
             "\033[2G\033_Ga=T,i=2,c=1,r=1,z=1,q=2,f=32,s=2,v=1;/wAA//8AAAA=\033\\"
             "\033[3G\033_Ga=T,i=3,c=1,r=1,z=1,q=2,f=32,s=1,v=1;/wAA/w==\033\\"
             "\033[4G\033_Ga=T,i=4,c=1,r=1,z=1,q=2,f=32,s=1,v=1;/wAAgA==\033\\\r");
    for (unsigned pass = 0; pass < 3; pass++) {
        if (pass == 1) feed(vt, "\033[?25l");
        if (pass == 2) feed(vt, "\033[0;7;38;2;0;255;0mX\033[0;8;4;9;48;2;0;0;255mY");
        uint8_t *pixels;
        assert(n2t_vt_update_images(vt, 96, 48, 8, 16, &pixels) == (pass != 1));
        if (pass == 1) assert(!pixels);
        else {
            assert(pixels);
            assert(!memcmp(pixels, pass == 2 ? "\x80\x7f\0\xff" : "\x80\0\x7f\xff", 4));
            assert(!memcmp(pixels + 8 * 4, "\xff\0\0\xff", 4));
            assert(!memcmp(pixels + 15 * 4, "\0\0\xff\xff", 4));
            assert(!memcmp(pixels + 24 * 4, "\x80\0\x7f\xff", 4));
            free(pixels);
        }
        n2t_draw_builder_reset(&b);
        assert(!n2t_vt_build_frame(vt, &b, 0x141617ff, 8, 16, 96, 48));
        n2t_draw_iter it;
        n2t_draw_command cmd;
        n2t_bytes cells = first_grid(&b, &it);
        for (unsigned x = 0; x < 4; x++) {
            if (x == 2) continue; /* Only Z is completely obscured. */
            n2t_cell c = next_cell(&cells);
            assert(c.col == x && !c.row);
            if (pass == 2 && x == 1) assert(!c.grapheme.len && !c.style);
            else assert(c.grapheme.len == 1 && *c.grapheme.data == "XYZW"[x]);
            assert(c.bg == (!pass && !x ? N2T_GOGH_BASE06 : 0));
        }
        assert(!cells.len && !n2t_draw_iter_next(&it, &cmd));
    }
    /* Only an unset background lets the below-background image through. */
    feed(vt, "\033[5G\033[0mX\033[5G\033_Ga=T,i=5,c=1,r=1,z=-1073741825,q=2,f=24,s=1,v=1;/wAA\033\\");
    for (unsigned pass = 0; pass < 3; pass++) {
        if (pass == 1) feed(vt, "\033[5G\033[48;2;20;22;23mX");
        if (pass == 2) feed(vt, "\033[5G\033[49mX");
        uint8_t *pixels;
        assert(n2t_vt_update_images(vt, 96, 48, 8, 16, &pixels) == 1);
        assert(pixels && !memcmp(pixels + 32 * 4, pass == 1 ? "\x14\x16\x17\xff" : "\xff\0\0\xff", 4));
        free(pixels);
        n2t_draw_builder_reset(&b);
        assert(!n2t_vt_build_frame(vt, &b, 0x141617ff, 8, 16, 96, 48));
    }
    n2t_draw_builder_free(&b);
    n2t_vt_destroy(vt);
}

static void test_image_budget(void)
{
    n2t_vt *vt = create();
    assert(!n2t_vt_resize_pixels(vt, 320, 90, 8, 16));
    /* Only four of these full-screen placements fit the pixel budget. */
    const char *colors[] = {"/wAA", "AP8A", "//8A", "AP//", "AAD/"};
    for (int i = 0; i < 5; i++) {
        char command[128];
        snprintf(command, sizeof command,
                 "\033[H\033_Ga=T,i=%d,c=320,r=90,C=1,z=%d,q=2,f=24,s=1,v=1;%s\033\\",
                 5 - i, i + 1, colors[i]);
        feed(vt, command);
    }
    uint8_t *pixels;
    assert(n2t_vt_update_images(vt, 2560, 1440, 8, 16, &pixels) == 1);
    assert(pixels && !memcmp(pixels, "\0\0\xff\xff", 4));
    free(pixels);
    n2t_vt_destroy(vt);
}

static void test_block_cursor(void)
{
    n2t_vt *vt = create();
    n2t_draw_builder b;
    assert(!n2t_draw_builder_init(&b));
    /* Move across styled text without writing, recolor, reset, then switch
     * shape. Each retained frame must stand alone after a clear. */
    const struct {
        const char *input;
        int block_col;
        uint32_t fill, ink;
        bool bar;
    } steps[] = {
        {"\033[1;31mXY\r", 0, N2T_GOGH_BASE06, 0x141617ff, false},
        {"\033[C", 1, N2T_GOGH_BASE06, 0x141617ff, false},
        {"\033]12;#151617\a", 1, 0x151617ff, 0xffffffff, false},
        {"\033]10;#abcdef\a", 1, 0x151617ff, 0xffffffff, false},
        {"\033]112\a", 1, N2T_GOGH_BASE06, 0x141617ff, false},
        {"\033[6 q", -1, N2T_GOGH_BASE06, 0, true},
        {"\033[2 q\033[?25l", -1, 0, 0, false},
    };
    for (unsigned i = 0; i < sizeof steps / sizeof *steps; ++i) {
        feed(vt, steps[i].input);
        assert(n2t_vt_draw_changed(vt) == 1);
        for (unsigned retained = 0; retained < 2; ++retained) {
            n2t_draw_builder_reset(&b);
            if (retained) assert(!n2t_vt_build_frame(vt, &b, 0x141617ff, 8, 16, 96, 48));
            else assert(!n2t_vt_build_draw_list(vt, &b, !i, 8, 16, 96, 48));
            assert(!n2t_vt_draw_changed(vt));
            n2t_bytes payload;
            n2t_draw_iter it;
            n2t_draw_command cmd;
            assert(!n2t_draw_builder_finish(&b, &payload));
            assert(!n2t_draw_iter_init(&it, payload.data, payload.len));
            assert(n2t_draw_iter_next(&it, &cmd) == 1 && cmd.header.opcode == N2T_DRAW_CELL_GRID_DELTA);
            n2t_bytes cells = cmd.body.cell_grid_delta.cells;
            unsigned seen = 0;
            while (cells.len) {
                n2t_cell c;
                int n = n2t_decode_cell(&c, cells.data, cells.len);
                assert(n > 0);
                cells.data += n;
                cells.len -= n;
                if (c.row || c.col > 1) continue;
                seen |= 1u << c.col;
                assert(c.grapheme.len == 1 && *c.grapheme.data == "XY"[c.col]);
                assert(c.style & N2T_CELL_STYLE_BOLD);
                if (c.col == steps[i].block_col) {
                    assert(c.bg == steps[i].fill && c.fg == steps[i].ink);
                } else assert(c.fg == 0xea6962ff && c.bg == 0x141617ff);
            }
            assert((seen & 2) && (seen == 3 || (!retained && i > 1)));
            if (steps[i].bar) {
                assert(n2t_draw_iter_next(&it, &cmd) == 1 && cmd.header.opcode == N2T_DRAW_FILL_RECT);
                n2t_draw_fill_rect r = cmd.body.fill_rect;
                assert(r.x == 8 && !r.y && r.w == 2 && r.h == 16 && r.color == steps[i].fill);
            }
            assert(!n2t_draw_iter_next(&it, &cmd));
        }
    }
    n2t_draw_builder_free(&b);
    n2t_vt_destroy(vt);
}

static void test_color_only_draw(void)
{
    n2t_vt *vt = create();
    n2t_draw_builder b;
    assert(!n2t_draw_builder_init(&b));
    feed(vt, "X");
    assert(!n2t_vt_build_draw_list(vt, &b, true, 8, 16, 96, 48));
    const char *changes[] = {"\033]12;#226644\007", "\033]10;#112233\007", "\033]11;#173452\007"};
    for (unsigned i = 0; i < 3; i++) {
        feed(vt, changes[i]);
        assert(n2t_vt_draw_changed(vt) == 1);
        n2t_draw_builder_reset(&b);
        assert(!n2t_vt_build_draw_list(vt, &b, false, 8, 16, 96, 48));
        assert(!n2t_vt_draw_changed(vt));
        n2t_bytes payload;
        n2t_draw_iter it;
        n2t_draw_command cmd;
        assert(!n2t_draw_builder_finish(&b, &payload));
        assert(!n2t_draw_iter_init(&it, payload.data, payload.len));
        assert(n2t_draw_iter_next(&it, &cmd) == 1 && cmd.header.opcode == N2T_DRAW_CELL_GRID_DELTA);
        n2t_bytes cells = cmd.body.cell_grid_delta.cells;
        /* Restore the cell under the blank cursor before recoloring it.
         * Changes to a default text color affect even untouched rows. */
        for (unsigned j = 0; j < (i ? 36u : 1u); j++) {
            n2t_cell c;
            int n = n2t_decode_cell(&c, cells.data, cells.len);
            assert(n > 0 && c.col == (i ? j % 12 : 1) && c.row == j / 12);
            if (i) assert(c.fg == 0x112233ff);
            if (i == 2) assert(c.bg == 0x173452ff);
            cells.data += n;
            cells.len -= n;
        }
        assert(!cells.len);
        assert(n2t_draw_iter_next(&it, &cmd) == 1 && cmd.header.opcode == N2T_DRAW_FILL_RECT);
        assert(cmd.body.fill_rect.color == 0x226644ff);
        assert(!n2t_draw_iter_next(&it, &cmd));
    }
    n2t_draw_builder_free(&b);
    n2t_vt_destroy(vt);
}

static void test_draw(void)
{
    n2t_vt *vt = create();
    feed(vt, "\033[31mñ\033[4 q");
    n2t_draw_builder b;
    n2t_draw_iter it;
    n2t_draw_command cmd;
    n2t_bytes payload;
    assert(!n2t_draw_builder_init(&b));
    assert(!n2t_vt_build_draw_list(vt, &b, true, 8, 16, 96, 48));
    assert(!n2t_draw_builder_finish(&b, &payload));
    assert(!n2t_draw_iter_init(&it, payload.data, payload.len));
    assert(n2t_draw_iter_next(&it, &cmd) == 1 && cmd.header.opcode == N2T_DRAW_CELL_GRID_DELTA);
    n2t_draw_cell_grid_delta d = cmd.body.cell_grid_delta;
    assert(d.cell_w == 8 && d.cell_h == 16);
    for (unsigned i = 0; i < 36; ++i) {
        n2t_cell c;
        int n = n2t_decode_cell(&c, d.cells.data, d.cells.len);
        assert(n > 0 && c.col == i % 12 && c.row == i / 12);
        if (!i) assert(c.fg == 0xea6962ff && c.grapheme.len == 2 &&
                       !memcmp(c.grapheme.data, "ñ", 2));
        d.cells.data += n;
        d.cells.len -= n;
    }
    assert(!d.cells.len);
    assert(n2t_draw_iter_next(&it, &cmd) == 1 && cmd.header.opcode == N2T_DRAW_FILL_RECT);
    n2t_draw_fill_rect r = cmd.body.fill_rect;
    assert(r.x == 8 && r.y == 14 && r.w == 8 && r.h == 2 && r.color == N2T_GOGH_BASE06);
    assert(!n2t_draw_iter_next(&it, &cmd));
    n2t_draw_builder_reset(&b);
    size_t empty = b.buf.len;
    assert(!n2t_vt_build_draw_list(vt, &b, false, 8, 16, 96, 48));
    assert(b.buf.len == empty);
    feed(vt, "\033[2;3HX");
    size_t limit = b.buf.limit;
    b.buf.limit = empty + 22 + 12 * 18 + 1;
    assert(n2t_vt_build_draw_list(vt, &b, false, 8, 16, 96, 48) == -EMSGSIZE);
    assert(b.buf.len == empty);
    b.buf.limit = limit;
    assert(!n2t_vt_build_draw_list(vt, &b, false, 8, 16, 96, 48));
    assert(!n2t_draw_builder_finish(&b, &payload));
    assert(!n2t_draw_iter_init(&it, payload.data, payload.len));
    assert(n2t_draw_iter_next(&it, &cmd) == 1 && cmd.header.opcode == N2T_DRAW_CELL_GRID_DELTA);
    d = cmd.body.cell_grid_delta;
    bool restored = false, updated = false;
    while (d.cells.len) {
        n2t_cell c;
        int n = n2t_decode_cell(&c, d.cells.data, d.cells.len);
        assert(n > 0);
        if (c.row == 0 && c.col == 1) restored = true;
        if (c.row == 1 && c.col == 2 && c.grapheme.len == 1 && *c.grapheme.data == 'X')
            updated = true;
        d.cells.data += n;
        d.cells.len -= n;
    }
    assert(restored && updated);
    assert(n2t_draw_iter_next(&it, &cmd) == 1 && cmd.header.opcode == N2T_DRAW_FILL_RECT);
    assert(cmd.body.fill_rect.x == 24 && cmd.body.fill_rect.y == 30);
    n2t_draw_builder_reset(&b);
    feed(vt, "\033[?25l");
    assert(!n2t_vt_build_draw_list(vt, &b, false, 8, 16, 96, 48));
    assert(!n2t_draw_builder_finish(&b, &payload));
    assert(!n2t_draw_iter_init(&it, payload.data, payload.len));
    assert(n2t_draw_iter_next(&it, &cmd) == 1 && cmd.header.opcode == N2T_DRAW_CELL_GRID_DELTA);
    assert(!n2t_draw_iter_next(&it, &cmd));

    /* A delta has no clear. The space must overwrite the old first glyph. */
    n2t_draw_builder_reset(&b);
    feed(vt, "\033[H ");
    assert(!n2t_vt_build_draw_list(vt, &b, false, 8, 16, 96, 48));
    assert(!n2t_draw_builder_finish(&b, &payload));
    assert(!n2t_draw_iter_init(&it, payload.data, payload.len));
    assert(n2t_draw_iter_next(&it, &cmd) == 1 && cmd.header.opcode == N2T_DRAW_CELL_GRID_DELTA);
    d = cmd.body.cell_grid_delta;
    n2t_cell first;
    assert(n2t_decode_cell(&first, d.cells.data, d.cells.len) > 0);
    assert(!first.col && !first.row && first.grapheme.len == 1 && *first.grapheme.data == ' ');
    n2t_draw_builder_free(&b);
    n2t_vt_destroy(vt);
}

int main(void)
{
    test_theme_boundaries();
    test_capture_suffix();
    test_copy_range();
    test_grid();
    test_styles();
    test_copy_viewport();
    test_select_at();
    test_unicode_scroll();
    test_effects();
    test_input();
    test_retained_blanks();
    test_image_cells();
    test_image_budget();
    test_block_cursor();
    test_color_only_draw();
    test_draw();
    puts("vt_backend: all tests passed");
    return 0;
}
