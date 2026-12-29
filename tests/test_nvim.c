#define _POSIX_C_SOURCE 200809L
#define main nvim_main
#include "../plugins/nvim/main.c"
#undef main
#include "../gui/n2t_theme.h"
#include <assert.h>
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;
static n2t_mp unpack(mp_buf b)
{
    n2t_mp v;
    assert(!b.error && b.len);
    assert(n2t_mp_decode(b.data, b.len, &v) == (ptrdiff_t)b.len);
    return v;
}

static n2t_mp next(n2t_mp *a)
{
    n2t_mp v;
    assert(mp_next(a, &v));
    return v;
}

static n2t_mp check(mp_buf b, unsigned tag, mp_type t)
{
    n2t_mp v;
    assert(b.data[0] == tag);
    for (size_t n = 0; n < b.len; n++) {
        assert(n2t_mp_decode(b.data, n, &v) == 0);
        if (b.len > 512 && n == 8)
            n = b.len - 2;
    }
    v = unpack(b);
    assert(v.type == t);
    return v;
}

static void codec(void)
{
    mp_buf b = {0};
    mp_nil(&b);
    check(b, 0xc0, MP_NIL);
    for (int i = 0; i < 2; i++) {
        b.len = 0;
        mp_bool(&b, i);
        assert(check(b, 0xc2 + i, MP_BOOL).boolean == !!i);
    }
    uint64_t us[] = {127, 128, 256, 65536, UINT64_MAX};
    int64_t is[] = {-32, -128, -32768, INT32_MIN, INT64_MIN};
    for (unsigned i = 0; i < 5; i++) {
        b.len = 0;
        mp_uint(&b, us[i]);
        assert(check(b, i ? 0xcb + i : 127, MP_UINT).u == us[i]);
        b.len = 0;
        mp_int(&b, is[i]);
        assert(check(b, i ? 0xcf + i : 0xe0, MP_INT).i == is[i]);
    }
    b.len = 0;
    mp_float(&b, -3.25f);
    assert(check(b, 0xca, MP_FLOAT).f == -3.25);
    b.len = 0;
    mp_double(&b, 1.125);
    assert(check(b, 0xcb, MP_FLOAT).f == 1.125);
    static uint8_t bytes[131072];
    bytes[0] = 255;
    for (unsigned i = 0; i < 5; i++) {
        b.len = 0;
        mp_ext(&b, -2, bytes, 1u << i);
        n2t_mp v = check(b, 0xd4 + i, MP_EXT);
        assert(v.ext == -2 && v.len == (1u << i));
    }
    b.len = 0;
    mp_str(&b, "abc");
    assert(mp_is(check(b, 0xa3, MP_STR), "abc"));
    uint32_t sizes[] = {32, 256, 65536};
    for (unsigned i = 0; i < 3; i++) {
        uint32_t n = sizes[i];
        b.len = 0;
        mp_string(&b, bytes, n);
        assert(check(b, 0xd9 + i, MP_STR).len == n);
        b.len = 0;
        mp_bin(&b, bytes, n);
        assert(!memcmp(check(b, 0xc4 + i, MP_BIN).data, bytes, n));
        b.len = 0;
        mp_ext(&b, 2, bytes, n);
        n2t_mp v = check(b, 0xc7 + i, MP_EXT);
        assert(v.len == n && v.ext == 2);
        if (!i)
            n = 1;
        b.len = 0;
        mp_array(&b, n);
        mp_append(&b, bytes, n);
        assert(check(b, i ? 0xdb + i : 0x91, MP_ARRAY).count == n);
        b.len = 0;
        mp_map(&b, n);
        mp_append(&b, bytes, n * 2);
        assert(check(b, i ? 0xdd + i : 0x81, MP_MAP).count == n);
    }
    n2t_mp v;
    assert(n2t_mp_decode("\x91\xc1", 2, &v) == -EINVAL);
    assert(n2t_mp_decode("\xdb\xff\xff\xff\xff", 5, &v) == 0);
    memset(bytes, 0x91, 70);
    assert(n2t_mp_decode(bytes, 70, &v) == -EINVAL);
    b.len = 0;
    n2t_mp_pack_request(&b, 42, "foo", 1);
    mp_str(&b, "bar");
    size_t len = b.len;
    n2t_mp_pack_notify(&b, "baz", 0);
    assert(n2t_mp_decode(b.data, b.len, &v) == (ptrdiff_t)len);
    assert(v.count == 4 && next(&v).u == 0 && next(&v).u == 42 && mp_is(next(&v), "foo"));
    n2t_mp a = next(&v);
    assert(a.count == 1 && mp_is(next(&a), "bar"));
    assert(n2t_mp_decode(b.data + len, b.len - len, &v) == (ptrdiff_t)(b.len - len));
    assert(v.count == 3 && next(&v).u == 2 && mp_is(next(&v), "baz") && next(&v).count == 0);
    mp_free(&b);
}

static n2t_mp params(mp_buf b, const char *method)
{
    n2t_mp m = unpack(b);
    assert(next(&m).u == 2 && mp_is(next(&m), method));
    return next(&m);
}

static void editor_status(void)
{
    assert(signal(SIGCHLD, SIG_IGN) != SIG_ERR);
    char *args[] = {"/bin/sh", "-c", "exit 37", NULL};
    pid_t editor;
    int rd, wr;
    assert(!start_editor(&editor, args, &rd, &wr));
    close(rd);
    close(wr);
    assert(reap(editor, true) == 1);
    assert(reap(editor, true) == 1); /* Missing status must also fail. */
    for (unsigned i = 0; i < 4; i++) {
        pid_t pid = fork();
        assert(pid >= 0);
        if (!pid) {
            if (i == 2) raise(SIGKILL);
            _exit(i ? 37 : 0);
        }
        assert(reap(pid, i != 3) == (i == 1 || i == 2));
    }
}

static void plugin_events(void)
{
    app a = {.session = 7, .cw = 8, .ch = 16};
    uint8_t bytes[64] = {0};
    n2t_header h = {.opcode = N2T_OP_SURFACE_CREATE, .target_id = 8};
    int n = n2t_encode_surface_create(bytes, sizeof bytes, &(n2t_surface_create){9, 640, 320, 1});
    assert(n > 0 && !frame(&a, h, bytes, n) && !a.surface && !a.out.len);
    h.target_id = a.session;
    assert(frame(&a, h, bytes, n + 1) == -EPROTO && !a.surface && !a.out.len);
    assert(!frame(&a, h, bytes, n) && a.surface == 9 && a.width == 640 && a.height == 320);
    n2t_mp msg = unpack(a.out);
    assert(next(&msg).u == 0 && next(&msg).u == 1 && mp_is(next(&msg), "nvim_ui_attach"));
    n2t_mp args = next(&msg);
    assert(next(&args).u == 80 && next(&args).u == 20);
    a.out.len = 0;
    h.opcode = N2T_OP_EVENT_PUBLISH;
    n = n2t_encode_event_publish(bytes, sizeof bytes, &(n2t_event_publish){
        .topic = {"cwd.changed", 11}, .payload = {(const uint8_t *)"/tmp", 4}});
    assert(n > 0 && !frame(&a, h, bytes, n) && !a.out.len);
    a.sync = true;
    assert(frame(&a, h, bytes, n + 1) == -EPROTO && !a.out.len);
    assert(!frame(&a, h, bytes, n) && a.out.len);
    a.out.len = 0;
    h.target_id = a.surface;
    h.opcode = N2T_OP_KEY_EVENT;
    n = n2t_encode_key_event(bytes, sizeof bytes, &(n2t_key_event){40, 0, N2T_KEY_ACTION_PRESS});
    assert(n > 0 && frame(&a, h, bytes, n + 1) == -EPROTO && !a.out.len);
    /* With an empty clipboard Ctrl+V is still a visual block command. */
    n = n2t_encode_key_event(bytes, sizeof bytes, &(n2t_key_event){25, N2T_MODIFIER_CTRL, N2T_KEY_ACTION_PRESS});
    assert(n > 0 && !frame(&a, h, bytes, n));
    args = params(a.out, "nvim_input");
    assert(mp_is(next(&args), "<C-v>"));
    a.out.len = 0;
    h.opcode = N2T_OP_SURFACE_CONFIGURE;
    n = n2t_encode_surface_configure(bytes, sizeof bytes, &(n2t_surface_configure){800, 640, 1});
    assert(n > 0 && frame(&a, h, bytes, n + 1) == -EPROTO && !a.out.len && a.width == 640);
    assert(!frame(&a, h, bytes, n));
    args = params(a.out, "nvim_ui_try_resize");
    assert(next(&args).u == 100 && next(&args).u == 40);

    pointer(&a, (n2t_pointer_event){.button = 1, .action = N2T_POINTER_ACTION_PRESS});
    pointer(&a, (n2t_pointer_event){.button = 3, .action = N2T_POINTER_ACTION_PRESS});
    pointer(&a, (n2t_pointer_event){.button = 3, .action = N2T_POINTER_ACTION_RELEASE});
    a.out.len = 0;
    pointer(&a, (n2t_pointer_event){.action = N2T_POINTER_ACTION_MOVE});
    args = params(a.out, "nvim_input_mouse");
    assert(mp_is(next(&args), "left") && mp_is(next(&args), "drag"));
    mp_free(&a.out);
}

static void input(void)
{
    struct {
        unsigned key, mods;
        const char *name;
    } cases[] = {{40, 0, "<CR>"},   {41, 0, "<Esc>"},   {42, 0, "<BS>"},         {43, 0, "<Tab>"},
                 {25, 2, "<C-v>"}, {27, 2, "<C-x>"},  {27, 4, "<M-x>"},   {82, 0, "<Up>"},         {81, 0, "<Down>"},
                 {80, 0, "<Left>"}, {79, 0, "<Right>"}, {0x7002b, 1, "<S-Tab>"}, {4, 0, ""}};
    for (size_t i = 0; i < sizeof cases / sizeof *cases; i++) {
        n2t_key_event k = {cases[i].key, (uint16_t)cases[i].mods, N2T_KEY_ACTION_PRESS};
        char s[32];
        assert(n2t_nvim_key_to_vim_notation(&k, s, sizeof s) == (int)strlen(cases[i].name) &&
               !strcmp(s, cases[i].name));
        k.action = N2T_KEY_ACTION_RELEASE;
        assert(!n2t_nvim_key_to_vim_notation(&k, s, sizeof s));
    }
    mp_buf b = {0};
    n2t_nvim_text(&b, (n2t_text_input){{"é<Esc>", 7}});
    n2t_mp a = params(b, "nvim_input");
    assert(mp_is(next(&a), "é<LT>Esc>"));
    b.len = 0;
    const char path[] = "/tmp/a | quit! ' \n";
    assert(!n2t_nvim_chdir(&b, (n2t_bytes){(const uint8_t *)path, sizeof path - 1}));
    a = params(b, "nvim_call_function");
    assert(a.count == 2 && mp_is(next(&a), "chdir"));
    n2t_mp dirs = next(&a);
    assert(dirs.count == 1 && mp_is(next(&dirs), path));
    assert(n2t_nvim_chdir(&b, (n2t_bytes){(const uint8_t *)"a\0b", 3}) == -EINVAL);
    b.len = 0;
    n2t_nvim_mouse(&b, "left", "drag", 2, 3, 7);
    a = params(b, "nvim_input_mouse");
    assert(a.count == 6 && mp_is(next(&a), "left") && mp_is(next(&a), "drag") &&
           mp_is(next(&a), "C-") && next(&a).u == 0 && next(&a).u == 3 && next(&a).u == 7);
    b.len = 0;
    n2t_nvim_resize(&b, 80, 40);
    a = params(b, "nvim_ui_try_resize");
    assert(next(&a).u == 80 && next(&a).u == 40);
    mp_free(&b);
}

typedef struct {
    char text[12][41];
    n2t_cell sample;
    char glyph[32];
    n2t_draw_fill_rect cursor;
    int cells, rects;
} screen;
static void inspect(n2t_draw_builder *b, screen *s)
{
    n2t_bytes payload;
    assert(!n2t_draw_builder_finish(b, &payload));
    n2t_draw_iter it;
    assert(!n2t_draw_iter_init(&it, payload.data, payload.len));
    n2t_draw_command cmd;
    int rc;
    s->cells = s->rects = 0;
    while ((rc = n2t_draw_iter_next(&it, &cmd)) > 0) {
        if (cmd.header.opcode == N2T_DRAW_FILL_RECT) {
            s->rects++;
            s->cursor = cmd.body.fill_rect;
            continue;
        }
        assert(cmd.header.opcode == N2T_DRAW_CELL_GRID_DELTA);
        n2t_draw_cell_grid_delta d = cmd.body.cell_grid_delta;
        assert(d.cell_w == 8 && d.cell_h == 16);
        n2t_bytes bytes = d.cells;
        while (bytes.len) {
            n2t_cell c;
            int n = n2t_decode_cell(&c, bytes.data, bytes.len);
            assert(n > 0 && (unsigned)n <= bytes.len && c.col < 40 && c.row < 12);
            s->cells++;
            if (c.row == 1 && c.col == 3) {
                s->sample = c;
                assert(c.grapheme.len < sizeof s->glyph);
                memcpy(s->glyph, c.grapheme.data, c.grapheme.len);
                s->glyph[c.grapheme.len] = 0;
            }
            s->text[c.row][c.col] = c.grapheme.len ? c.grapheme.data[0] : ' ';
            bytes.data += n;
            bytes.len -= (uint32_t)n;
        }
    }
    assert(!rc);
}

static void group(mp_buf *b, const char *name, int argc)
{
    mp_array(b, 2);
    mp_str(b, name);
    mp_array(b, (uint32_t)argc);
}

static void apply(n2t_nvim_ui *ui, mp_buf *b, int flush)
{
    assert(n2t_nvim_redraw(ui, unpack(*b)) == flush);
    b->len = 0;
}

static void draw(n2t_nvim_ui *ui, mp_buf *b, n2t_draw_builder *d, screen *s)
{
    n2t_mp_pack_notify(b, "redraw", 1);
    group(b, "flush", 0);
    apply(ui, b, 1);
    n2t_draw_builder_reset(d);
    assert(n2t_nvim_build_draw_list(ui, d, false, 8, 16) == 1);
    inspect(d, s);
    assert(!n2t_nvim_build_draw_list(ui, d, false, 8, 16));
}

static void grid(void)
{
    n2t_nvim_ui *ui = n2t_nvim_new();
    assert(ui);
    mp_buf b = {0};
    screen s = {0};
    n2t_draw_builder d;
    assert(!n2t_draw_builder_init(&d));
    n2t_mp_pack_notify(&b, "redraw", 1);
    group(&b, "grid_resize", 3);
    mp_uint(&b, 1);
    mp_uint(&b, 6);
    mp_uint(&b, 4);
    apply(ui, &b, 0);
    assert(!n2t_nvim_build_draw_list(ui, &d, false, 8, 16));
    draw(ui, &b, &d, &s);
    assert(s.cells == 24 && s.sample.fg == N2T_GOGH_BASE05 && s.sample.bg == N2T_GOGH_BASE00);
    n2t_mp_pack_notify(&b, "redraw", 7);
    group(&b, "default_colors_set", 2);
    mp_uint(&b, 0x123456);
    mp_uint(&b, 0x987654);
    group(&b, "hl_attr_define", 2);
    mp_uint(&b, 9);
    mp_map(&b, 7);
    mp_str(&b, "foreground");
    mp_uint(&b, 0x112233);
    mp_str(&b, "background");
    mp_uint(&b, 0x445566);
    const char *names[] = {"bold", "italic", "underline", "strikethrough", "reverse"};
    for (int i = 0; i < 5; i++) {
        mp_str(&b, names[i]);
        mp_bool(&b, true);
    }
    group(&b, "grid_line", 4);
    mp_uint(&b, 1);
    mp_uint(&b, 1);
    mp_uint(&b, 1);
    mp_array(&b, 4);
    mp_array(&b, 3);
    mp_str(&b, "A");
    mp_uint(&b, 9);
    mp_uint(&b, 2);
    mp_array(&b, 1);
    mp_str(&b, "界");
    mp_array(&b, 1);
    mp_str(&b, "Z");
    // Neovim can end a line with a zero-length run.
    mp_array(&b, 3);
    mp_str(&b, " ");
    mp_uint(&b, 0);
    mp_uint(&b, 0);
    group(&b, "grid_cursor_goto", 3);
    mp_uint(&b, 1);
    mp_uint(&b, 2);
    mp_uint(&b, 3);
    group(&b, "mode_info_set", 2);
    mp_bool(&b, true);
    mp_array(&b, 1);
    mp_map(&b, 2);
    mp_str(&b, "cursor_shape");
    mp_str(&b, "vertical");
    mp_str(&b, "cell_percentage");
    mp_uint(&b, 25);
    group(&b, "mode_change", 2);
    mp_str(&b, "insert");
    mp_uint(&b, 0);
    group(&b, "set_title", 1);
    mp_str(&b, "test");
    apply(ui, &b, 0);
    draw(ui, &b, &d, &s);
    assert(!strcmp(n2t_nvim_title(ui), "test") && !strcmp(s.glyph, "界"));
    assert(s.sample.style == 15 && s.sample.fg == 0x445566ff && s.sample.bg == 0x112233ff);
    assert(s.text[1][1] == 'A' && s.text[1][2] == 'A' && s.rects == 1 && s.cursor.x == 24 &&
           s.cursor.y == 32 && s.cursor.w == 2);
    for (int dy = -1; dy <= 1; dy += 2) {
        n2t_mp_pack_notify(&b, "redraw", 1);
        group(&b, "grid_scroll", 7);
        int args[] = {1, 1, 3, 2, 4, dy, 0};
        for (int i = 0; i < 7; i++)
            mp_int(&b, args[i]);
        apply(ui, &b, 0);
        draw(ui, &b, &d, &s);
        assert(s.cells == 4 && s.text[1][1] == 'A' && s.text[1][4] == 'Z');
        assert(s.text[dy < 0 ? 2 : 1][2] == 'A' && s.text[dy < 0 ? 1 : 2][2] == ' ');
        if (dy < 0)
            assert(s.sample.fg == 0x123456ff && s.sample.bg == 0x987654ff);
        else
            assert(!strcmp(s.glyph, "界"));
    }
    n2t_mp_pack_notify(&b, "redraw", 1);
    group(&b, "grid_cursor_goto", 3);
    mp_uint(&b, 1);
    mp_uint(&b, 1);
    mp_uint(&b, 0);
    apply(ui, &b, 0);
    draw(ui, &b, &d, &s);
    assert(s.cells == 2);
    // A requested full repaint also waits for the next flush.
    assert(!n2t_nvim_build_draw_list(ui, &d, true, 8, 16));
    draw(ui, &b, &d, &s);
    assert(s.cells == 24);
    n2t_mp_pack_notify(&b, "redraw", 1);
    group(&b, "grid_line", 4);
    mp_uint(&b, 1);
    mp_uint(&b, 1);
    mp_uint(&b, 5);
    mp_array(&b, 1);
    mp_array(&b, 3);
    mp_str(&b, "x");
    mp_uint(&b, 0);
    mp_uint(&b, 2);
    apply(ui, &b, -EINVAL);
    n2t_mp_pack_notify(&b, "redraw", 1);
    group(&b, "grid_line", 4);
    mp_uint(&b, 1);
    mp_uint(&b, 1);
    mp_uint(&b, 2);
    mp_array(&b, 1);
    mp_array(&b, 1);
    mp_str(&b, "👩‍💻");
    apply(ui, &b, 0);
    n2t_mp_pack_notify(&b, "redraw", 1);
    group(&b, "grid_scroll", 7);
    int horizontal[] = {1, 1, 2, 2, 4, 0, -1};
    for (int i = 0; i < 7; i++)
        mp_int(&b, horizontal[i]);
    apply(ui, &b, 0);
    draw(ui, &b, &d, &s);
    assert(!strcmp(s.glyph, "👩‍💻") && s.text[1][2] == ' ' && s.text[1][4] == 'Z');
    n2t_mp_pack_notify(&b, "redraw", 1);
    group(&b, "grid_clear", 1);
    mp_uint(&b, 1);
    apply(ui, &b, 0);
    draw(ui, &b, &d, &s);
    assert(s.cells == 24 && !strcmp(s.glyph, " "));
    n2t_mp_pack_notify(&b, "redraw", 1);
    group(&b, "grid_destroy", 1);
    mp_uint(&b, 1);
    apply(ui, &b, 0);
    draw(ui, &b, &d, &s);
    assert(!s.cells && !s.rects);
    n2t_draw_builder_free(&d);
    mp_free(&b);
    n2t_nvim_free(ui);
}

static void send_rpc(int fd, mp_buf *b)
{
    assert(!b->error);
    size_t pos = 0;
    while (pos < b->len) {
        ssize_t n = write(fd, b->data + pos, b->len - pos);
        assert(n > 0);
        pos += (size_t)n;
    }
    b->len = 0;
}

static void live(void)
{
    // AppImage installations can run in containers without FUSE.
    assert(!setenv("APPIMAGE_EXTRACT_AND_RUN", "1", 0));
    int in[2], out[2];
    assert(!pipe(in) && !pipe(out));
    posix_spawn_file_actions_t actions;
    assert(!posix_spawn_file_actions_init(&actions));
    assert(!posix_spawn_file_actions_adddup2(&actions, in[0], 0));
    assert(!posix_spawn_file_actions_adddup2(&actions, out[1], 1));
    int fds[] = {in[0], in[1], out[0], out[1]};
    for (int i = 0; i < 4; i++)
        if (fds[i] != STDIN_FILENO && fds[i] != STDOUT_FILENO)
            assert(!posix_spawn_file_actions_addclose(&actions, fds[i]));
    char *args[] = {"nvim", "--embed", "--clean", "--headless", "-n", "-i", "NONE", NULL};
    pid_t pid;
    int err = posix_spawnp(&pid, args[0], &actions, NULL, args, environ);
    posix_spawn_file_actions_destroy(&actions);
    close(in[0]);
    close(out[1]);
    if (err == ENOENT) {
        close(in[1]);
        close(out[0]);
        puts("SKIP nvim missing");
        return;
    }
    assert(!err);
    alarm(30);
    mp_buf tx = {0}, rx = {0};
    n2t_nvim_ui *ui = n2t_nvim_new();
    assert(ui);
    n2t_draw_builder d;
    assert(!n2t_draw_builder_init(&d));
    screen s = {0};
    n2t_nvim_attach(&tx, 40, 12);
    send_rpc(in[1], &tx);
    bool attached = false, found = false, changed = false;
    int frames = 0;
    for (;;) {
        struct pollfd fd = {out[0], POLLIN, 0};
        assert(poll(&fd, 1, 10000) > 0);
        uint8_t bytes[8192];
        ssize_t n = read(out[0], bytes, sizeof bytes);
        assert(n >= 0);
        if (!n)
            break;
        mp_append(&rx, bytes, (size_t)n);
        assert(!rx.error);
        size_t pos = 0;
        while (pos < rx.len) {
            n2t_mp msg;
            ptrdiff_t used = n2t_mp_decode(rx.data + pos, rx.len - pos, &msg);
            assert(used >= 0);
            if (!used)
                break;
            pos += (size_t)used;
            n2t_mp copy = msg;
            if (next(&copy).u == 1) {
                uint64_t id = next(&copy).u;
                assert(next(&copy).type == MP_NIL);
                if (id == 1) {
                    attached = true;
                    n2t_mp_pack_notify(&tx, "nvim_input", 1);
                    mp_str(&tx, "ihello-n2t<Esc>");
                    send_rpc(in[1], &tx);
                } else if (id == 2) {
                    assert(mp_is(next(&copy), "/tmp"));
                    changed = true;
                    n2t_mp_pack_notify(&tx, "nvim_input", 1);
                    mp_str(&tx, ":qa!<CR>");
                    send_rpc(in[1], &tx);
                }
            } else {
                int rc = n2t_nvim_redraw(ui, msg);
                assert(rc >= 0);
                if (!rc)
                    continue;
                n2t_draw_builder_reset(&d);
                assert(n2t_nvim_build_draw_list(ui, &d, true, 8, 16) == 1);
                memset(&s, 0, sizeof s);
                inspect(&d, &s);
                assert(s.cells == 40 * 12);
                frames++;
                if (!found && strstr(s.text[0], "hello-n2t")) {
                    found = true;
                    assert(!n2t_nvim_chdir(&tx, (n2t_bytes){(const uint8_t *)"/tmp", 4}));
                    n2t_mp_pack_request(&tx, 2, "nvim_call_function", 2);
                    mp_str(&tx, "getcwd");
                    mp_array(&tx, 0);
                    send_rpc(in[1], &tx);
                }
            }
        }
        rx.len -= pos;
        memmove(rx.data, rx.data + pos, rx.len);
    }
    close(in[1]);
    close(out[0]);
    int status;
    assert(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    alarm(0);
    assert(attached && found && changed && !rx.len);
    printf("Neovim OK (%d frames, hello-n2t, chdir, qa!)\n", frames);
    mp_free(&rx);
    mp_free(&tx);
    n2t_draw_builder_free(&d);
    n2t_nvim_free(ui);
}

int main(void)
{
    codec();
    editor_status();
    plugin_events();
    input();
    grid();
    puts("codec, input and grid OK");
    live();
    return 0;
}
