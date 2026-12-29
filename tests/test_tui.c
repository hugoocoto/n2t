#define main tui_main
#include "../plugins/tui/main.c"
#undef main
#include "n2t_server.h"
#include <assert.h>
#include <pthread.h>

static void test_input(void)
{
    static const struct {
        const char *seq;
        unsigned hid, mods;
    } cases[] = {
        {"\033[A", 82, 0}, {"\033OB", 81, 0}, {"\033[C", 79, 0}, {"\033[D", 80, 0},
        {"\033[H", 74, 0}, {"\033[F", 77, 0}, {"\033[5~", 75, 0}, {"\033[6~", 78, 0},
        {"\033[2~", 73, 0}, {"\033[3~", 76, 0}, {"\177", 42, 0}, {"\t", 43, 0},
        {"\r", 40, 0}, {"\033", 41, 0}, {"\003", 6, N2T_MODIFIER_CTRL},
        {"\034", 49, N2T_MODIFIER_CTRL},
        {"\036", 35, N2T_MODIFIER_CTRL}, {"\037", 36, N2T_MODIFIER_CTRL},
        {"\033x", 27, N2T_MODIFIER_ALT}, {"\033/", 56, N2T_MODIFIER_ALT},
        {"\033[1;5D", 80, N2T_MODIFIER_CTRL}, {"\033[Z", 43, N2T_MODIFIER_SHIFT},
        {"\033OP", 58, 0}, {"\033OQ", 59, 0}, {"\033OR", 60, 0}, {"\033OS", 61, 0},
        {"\033[15~", 62, 0}, {"\033[17~", 63, 0}, {"\033[18~", 64, 0},
        {"\033[19~", 65, 0}, {"\033[20~", 66, 0}, {"\033[21~", 67, 0},
        {"\033[23~", 68, 0}, {"\033[24~", 69, 0},
    };
    input e;
    for (size_t i = 0; i < sizeof cases / sizeof *cases; ++i) {
        size_t n = strlen(cases[i].seq);
        for (size_t k = 1; k < n; ++k)
            assert(!parse_input(cases[i].seq, k, false, &e));
        assert(parse_input(cases[i].seq, n, true, &e) == n);
        assert(e.key.hid_usage == cases[i].hid && e.key.modifiers == cases[i].mods);
        assert(e.key.action == N2T_KEY_ACTION_PRESS && !e.text[0]);
    }
    assert(!parse_input("界", 2, false, &e));
    assert(!parse_input("界", 2, true, &e));
    assert(parse_input("界x", 4, false, &e) == 3 && !strcmp(e.text, "界"));
    assert(parse_input("ab", 2, false, &e) == 1 && !strcmp(e.text, "a"));
    assert(parse_input("\xff", 1, true, &e) == 1 && !e.text[0]);
}

static n2t_client *peer(n2t_server *server)
{
    int up[2], down[2];
    assert(!pipe(up) && !pipe(down));
    n2t_transport *a = n2t_transport_stdio_open(up[0], down[1]);
    n2t_transport *b = n2t_transport_stdio_open(down[0], up[1]);
    assert(a && b && !n2t_server_add_client(server, a, N2T_CONN_RAW));
    return n2t_client_from_transport(b);
}

static void *serve(void *server)
{
    assert(!n2t_server_run(server));
    return NULL;
}

static n2t_bytes receive(n2t_client *c, uint16_t op)
{
    n2t_header h;
    const uint8_t *p;
    size_t len;
    int fd;
    assert(n2t_client_step(c, 3000) == 1);
    assert(n2t_client_poll_frame(c, &h, &p, &len, &fd) == 1 && fd == -1);
    if (h.opcode != op) fprintf(stderr, "expected %s, got %s\n", n2t_opcode_name(op), n2t_opcode_name(h.opcode));
    assert(h.opcode == op);
    return (n2t_bytes){p, len};
}

static void stage(viewer *v, n2t_draw_builder *b)
{
    n2t_bytes data;
    assert(!n2t_draw_builder_finish(b, &data));
    n2t_header h = {.opcode = N2T_OP_DRAW_LIST, .target_id = v->surface};
    assert(!dispatch(v, h, data.data, data.len, NULL));
    n2t_draw_builder_reset(b);
}

static char *capture(viewer *v, unsigned seq)
{
    char *text = NULL;
    size_t size;
    FILE *out = open_memstream(&text, &size);
    assert(out);
    if (seq) {
        uint8_t bytes[8];
        n2t_header h = {.opcode = N2T_OP_FRAME_COMMIT, .target_id = v->surface};
        assert(n2t_encode_frame_commit(bytes, sizeof bytes, &(n2t_frame_commit){seq}) == 8);
        assert(!dispatch(v, h, bytes, sizeof bytes, out));
    } else assert(!paint(v, out));
    assert(!fclose(out));
    return text;
}

static void check_session_attach(viewer *v, n2t_bytes rows, uint32_t expected)
{
    assert(!select_session(v, rows) && v->session == expected);
    assert(!n2t_client_flush(v->client, 0) && n2t_client_step(v->client, 1000) == 1);
    n2t_header h;
    const uint8_t *p;
    size_t len;
    int fd;
    assert(n2t_client_poll_frame(v->client, &h, &p, &len, &fd) == 1 && fd == -1);
    assert(h.opcode == N2T_OP_SESSION_ATTACH && h.target_id == expected);
}

static void test_session_id(void)
{
    assert(!unsetenv("N2T_VIEW_SESSION_ID"));
    int loop[2];
    assert(!pipe(loop));
    viewer v = {.client = n2t_client_from_transport(n2t_transport_stdio_open(loop[0], loop[1])),
                .name = "7"};
    n2t_session_info sessions[] = {{9, {"7", 1}, 0}, {7, {"work", 4}, 0}};
    uint8_t bytes[64];
    for (int i = 0; i < 2; i++) {
        int n = n2t_encode_session_info(bytes, sizeof bytes, &sessions[i]);
        assert(n > 0);
        if (!i) check_session_attach(&v, (n2t_bytes){bytes, n}, 9);
        int m = n2t_encode_session_info(bytes + n, sizeof bytes - n, &sessions[1 - i]);
        assert(m > 0);
        check_session_attach(&v, (n2t_bytes){bytes, n + m}, 7);
    }
    v.name = "missing";
    assert(select_session(&v, (n2t_bytes){0}) == -ENOENT);
    v.name = "work";
    sessions[0].name = sessions[1].name;
    for (int i = 0; i < 2; ++i) {
        int n = n2t_encode_session_info(bytes, sizeof bytes, &sessions[i]);
        assert(n > 0);
        int m = n2t_encode_session_info(bytes + n, sizeof bytes - n, &sessions[1 - i]);
        assert(m > 0);
        check_session_attach(&v, (n2t_bytes){bytes, n}, sessions[i].session_id);
        assert(select_session(&v, (n2t_bytes){bytes, n + m}) == -EINVAL);
        assert(!setenv("N2T_VIEW_SESSION_ID", "7", 1));
        check_session_attach(&v, (n2t_bytes){bytes, n + m}, 7);
        assert(!setenv("N2T_VIEW_SESSION_ID", "8", 1));
        assert(select_session(&v, (n2t_bytes){bytes, n}) == -ENOENT);
        assert(!n2t_client_flush(v.client, 0) && !n2t_client_step(v.client, 0));
        assert(!unsetenv("N2T_VIEW_SESSION_ID"));
    }
    n2t_client_destroy(v.client);
}

static void test_draw(void)
{
    int loop[2];
    assert(!pipe(loop));
    n2t_grid metrics = n2t_grid_env();
    viewer v = {.client = n2t_client_from_transport(n2t_transport_stdio_open(loop[0], loop[1])),
                .surface = 7, .width = 800, .height = 480, .cols = 80, .rows = 24,
                .pending.limit = N2T_MAX_PAYLOAD_LEN - 4, .screen = {.cw = metrics.cw, .ch = metrics.ch}};
    assert(v.client);
    n2t_draw_builder b;
    assert(!n2t_draw_builder_init(&b));
    assert(!n2t_draw_builder_clear(&b, &(n2t_draw_clear){0x010203ff}));
    assert(!n2t_draw_builder_fill_rect(&b, &(n2t_draw_fill_rect){0, 0, 10, 20, 0xffffffff}));
    stage(&v, &b);
    assert(!writable(&v) && !n2t_client_want_write(v.client));
    char *text = capture(&v, 1);
    assert(writable(&v) && strstr(text, "\033[1;1H\033[?25h"));
    free(text);
    char keys[] = "a\033[\035b";
    size_t used = sizeof keys - 1;
    assert(forward_input(&v, keys, &used, false) == 1 && !n2t_client_want_write(v.client));
    receive(v.client, N2T_OP_FOCUS_EVENT);
    n2t_bytes data = receive(v.client, N2T_OP_RESIZE_EVENT);
    n2t_resize_event r;
    assert(n2t_decode_resize_event(&r, data.data, data.len) == (int)data.len);
    assert(r.width == 80u * metrics.cw && r.height == 24u * metrics.ch);
    receive(v.client, N2T_OP_FRAME_ACK);
    data = receive(v.client, N2T_OP_TEXT_INPUT);
    n2t_text_input t;
    assert(n2t_decode_text_input(&t, data.data, data.len) == (int)data.len);
    assert(t.text.len == 1 && t.text.data[0] == 'a' && !n2t_client_step(v.client, 0));
    uint8_t bytes[128];
    n2t_cell c = {2, 1, 0x112233ff, 0x445566ff,
                  N2T_CELL_STYLE_BOLD | N2T_CELL_STYLE_ITALIC | N2T_CELL_STYLE_UNDERLINE,
                  {"é", 2}};
    int n = n2t_encode_cell(bytes, sizeof bytes, &c);
    assert(n > 0);
    c.col++;
    c.grapheme = (n2t_string){"\033[2J", 4};
    int m = n2t_encode_cell(bytes + n, sizeof bytes - n, &c);
    assert(m > 0);
    assert(!n2t_draw_builder_clear(&b, &(n2t_draw_clear){0x010203ff}));
    stage(&v, &b);
    n2t_draw_cell_grid_delta delta = {10, 20, 10, 20, {bytes, n + m}};
    assert(!n2t_draw_builder_cell_grid_delta(&b, &delta));
    assert(!n2t_draw_builder_fill_rect(&b, &(n2t_draw_fill_rect){50, 40, 2, 20, 0xffffffff}));
    stage(&v, &b);
    v.cols = 3;
    v.rows = 2;
    text = capture(&v, 2);
    assert(!strstr(text, "é"));
    free(text);
    v.cols = 80;
    v.rows = 24;
    text = capture(&v, 0);
    assert(v.screen.supported && v.screen.cw == 10 && v.screen.ch == 20);
    assert(strstr(text, "\033[48;2;1;2;3m\033[2J"));
    assert(strstr(text, "\033[3;4H\033[0;1;3;4m\033[38;2;17;34;51m\033[48;2;68;85;102mé?"));
    assert(strstr(text, "\033[3;6H\033[?25h"));
    free(text);
    v.cols = v.rows = 1;
    text = capture(&v, 0);
    assert(!strstr(text, "é"));
    free(text);
    v.cols = 80;
    v.rows = 24;
    delta.cells = (n2t_bytes){bytes + n, m};
    assert(!n2t_draw_builder_cell_grid_delta(&b, &delta));
    stage(&v, &b);
    text = capture(&v, 0);
    assert(strstr(text, "é"));
    free(text);
    text = capture(&v, 3);
    assert(!strstr(text, "é") && strstr(text, "m?") && !v.screen.cursor);
    free(text);

    /* A blank frame can show the padded cursor before any padded cells arrive. */
    assert(!n2t_draw_builder_clear(&b, &(n2t_draw_clear){0}));
    assert(!n2t_draw_builder_fill_rect(&b, &(n2t_draw_fill_rect){39, 47, 10, 2, 0xffffffff}));
    stage(&v, &b);
    text = capture(&v, 4);
    assert(writable(&v) && strstr(text, "\033[2;4H\033[?25h"));
    free(text);

    /* Nine pixels of terminal padding exceed one column on an 8x16 grid. */
    delta = (n2t_draw_cell_grid_delta){9, 9, 8, 16, {bytes, n}};
    assert(!n2t_draw_builder_clear(&b, &(n2t_draw_clear){0}));
    assert(!n2t_draw_builder_cell_grid_delta(&b, &delta));
    assert(!n2t_draw_builder_fill_rect(&b, &(n2t_draw_fill_rect){33, 25, 2, 16, 0xffffffff}));
    stage(&v, &b);
    text = capture(&v, 5);
    assert(writable(&v) && strstr(text, "\033[2;3H") && strstr(text, "é"));
    assert(strstr(text, "\033[2;4H\033[?25h"));
    free(text);

    assert(!n2t_draw_builder_clear(&b, &(n2t_draw_clear){0}));
    assert(!n2t_draw_builder_fill_rect(&b, &(n2t_draw_fill_rect){41, 55, 8, 2, 0xffffffff}));
    stage(&v, &b);
    text = capture(&v, 6);
    assert(writable(&v) && !strstr(text, "é") && strstr(text, "\033[3;5H\033[?25h"));
    free(text);

    assert(!n2t_draw_builder_cell_grid_delta(&b, &delta));
    stage(&v, &b);
    assert(!n2t_draw_builder_clear(&b, &(n2t_draw_clear){0}));
    assert(!n2t_draw_builder_line(&b, &(n2t_draw_line){.width = 2}));
    stage(&v, &b);
    text = capture(&v, 7);
    assert(!writable(&v) && strstr(text, "Graphical surface"));
    free(text);
    const struct {
        uint32_t color;
        bool raster, supported;
    } clears[] = {{0, false, false}, {0x01020380, false, false},
                  {0x010203ff, false, true}, {0x010203ff, true, false}};
    for (size_t i = 0; i < sizeof clears / sizeof *clears; i++) {
        if (clears[i].raster)
            assert(!dispatch(&v, (n2t_header){.opcode = N2T_OP_RASTER_TILE, .target_id = v.surface},
                             NULL, 0, NULL));
        assert(!n2t_draw_builder_line(&b, &(n2t_draw_line){10, 10, 100, 10, 2, 0xffffffff}));
        assert(!n2t_draw_builder_clear(&b, &(n2t_draw_clear){clears[i].color}));
        assert(!n2t_draw_builder_cell_grid_delta(&b, &delta));
        stage(&v, &b);
        text = capture(&v, 8 + i);
        assert(writable(&v) == clears[i].supported && !!strstr(text, "é") == clears[i].supported);
        free(text);
    }
    /* Single byte invalid UTF-8 and raw 8 bit C1 controls must sanitize to '?'. */
    const n2t_string unsafe[] = {
        {"\x9b", 1}, {"\x9d", 1}, {"\x80", 1}, {"\xff", 1}, {"\xc2\x9b", 2},
    };
    for (size_t i = 0; i < sizeof unsafe / sizeof *unsafe; ++i) {
        cell dst = {0};
        put_cell(&dst, (n2t_cell){.grapheme = unsafe[i]});
        assert(dst.width == 1 && !strcmp(dst.text, "?"));
    }
    cell safe = {0};
    put_cell(&safe, (n2t_cell){.grapheme = {"\xc2\xa0", 2}});
    assert(safe.width == 1 && !strcmp(safe.text, "\xc2\xa0"));
    put_cell(&safe, (n2t_cell){.grapheme = {"a\xcc\x81", 3}});
    assert(safe.width == 1 && !strcmp(safe.text, "a\xcc\x81"));
    n2t_header h = {.opcode = N2T_OP_DRAW_LIST, .target_id = v.surface};
    assert(dispatch(&v, h, bytes, 3, NULL) == -EPROTO);
    n2t_draw_builder_free(&b);
    n2t_buf_free(&v.pending);
    n2t_client_destroy(v.client);
    free(v.screen.cells);
}

static void test_graphics(void)
{
    n2t_server_config cfg = {.max_clients = 2, .max_surfaces = 1, .max_payload_len = 4096};
    n2t_server *server = n2t_server_create(&cfg);
    assert(server);
    n2t_client *owner = peer(server);
    viewer v = {.client = peer(server), .name = "picture", .cols = 80, .rows = 24,
                .screen = {.cw = 10, .ch = 20}};
    pthread_t thread;
    assert(!pthread_create(&thread, NULL, serve, server));
    assert(!n2t_client_handshake(owner, N2T_CLIENT_ROLE_PLUGIN, N2T_CAP_RASTER_TILE, "owner"));
    assert(!n2t_client_handshake(v.client, N2T_CLIENT_ROLE_VIEWER, N2T_CAP_DRAW_LIST, "tui"));
    assert(!n2t_client_session_create(owner, "picture"));
    n2t_bytes data = receive(owner, N2T_OP_SESSION_CREATE);
    n2t_session_create s;
    assert(n2t_decode_session_create(&s, data.data, data.len) == (int)data.len);
    assert(!n2t_client_surface_create(owner, s.session_id, 1, 1, 1));
    data = receive(owner, N2T_OP_SURFACE_CREATE);
    n2t_surface_create f;
    assert(n2t_decode_surface_create(&f, data.data, data.len) == (int)data.len);
    n2t_raster_tile tile = {0, 0, 1, 1, N2T_PIXEL_FORMAT_RGBA8, 4, {(uint8_t *)"rgba", 4}};
    assert(!n2t_client_send_raster_tile(owner, f.surface_id, &tile, 0));
    assert(!n2t_client_frame_commit(owner, f.surface_id, 1));
    assert(!n2t_client_session_list(owner));
    receive(owner, N2T_OP_SESSION_LIST_REPLY);
    assert(!n2t_client_session_list(v.client));
    data = receive(v.client, N2T_OP_SESSION_LIST_REPLY);
    assert(!dispatch(&v, (n2t_header){.opcode = N2T_OP_SESSION_LIST_REPLY}, data.data, data.len, NULL));
    assert(v.session == s.session_id);
    data = receive(v.client, N2T_OP_SURFACE_CONFIGURE);
    n2t_header h = {.opcode = N2T_OP_SURFACE_CONFIGURE, .target_id = f.surface_id};
    assert(!dispatch(&v, h, data.data, data.len, NULL) && !writable(&v));
    assert(!n2t_client_want_write(v.client));
    receive(v.client, N2T_OP_SURFACE_TITLE);
    h.opcode = N2T_OP_FRAME_COMMIT;
    /* Both snapshot and live replay must omit pixels but keep credit flowing. */
    for (int seq = 1; seq <= 2; ++seq) {
        if (seq == 2) {
            assert(!n2t_client_send_raster_tile(owner, f.surface_id, &tile, 0));
            assert(!n2t_client_frame_commit(owner, f.surface_id, seq));
            assert(!n2t_client_flush(owner, 3000));
        }
        data = receive(v.client, h.opcode);
        n2t_frame_commit commit;
        assert(n2t_decode_frame_commit(&commit, data.data, data.len) == (int)data.len);
        assert(commit.sequence == (uint64_t)seq);
        char *text = NULL;
        size_t size;
        FILE *out = open_memstream(&text, &size);
        assert(out);
        assert(!dispatch(&v, h, data.data, data.len, out));
        assert(!fclose(out));
        if (seq == 1)
            assert(size && strstr(text, "\033[12;18H\033[1;7mGraphical surface"));
        else
            assert(!size);
        assert(!v.screen.supported);
        free(text);
        assert(!n2t_client_session_list(v.client));
        receive(v.client, N2T_OP_SESSION_LIST_REPLY);
        assert(!resize(&v) && !focus(&v) && !n2t_client_want_write(v.client));
    }
    assert(!n2t_client_session_list(owner));
    receive(owner, N2T_OP_SESSION_LIST_REPLY);
    free(v.screen.cells);
    n2t_server_stop(server);
    assert(!pthread_join(thread, NULL));
    n2t_client_destroy(v.client);
    n2t_client_destroy(owner);
    n2t_server_destroy(server);
}

int main(void)
{
    test_input();
    test_session_id();
    test_draw();
    test_graphics();
    puts("PASS TUI input, truecolor grid, cursor, graphical placeholder and draw-only replay");
}
