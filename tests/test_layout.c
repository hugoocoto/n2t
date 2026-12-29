#define main layout_main
#include "../examples/layout/main.c"
#undef main
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>

typedef n2t_layout_node Node;

static Node *parse(const char *src)
{
    Node *root = NULL;
    assert(!n2t_layout_parse(src, &root) && root);
    return root;
}

static void parser(void)
{
    Node *n = parse(" (vsplit 0.5 (leaf 10) (hsplit 0.6 (leaf 11) (tabs (leaf 12) (leaf 13))))\n");
    assert(n->kind == N2T_NODE_VSPLIT && n->children[1]->kind == N2T_NODE_HSPLIT);
    assert(n->children[1]->children[1]->count == 2);
    n2t_layout_free(n);
    const char *bad[] = {NULL,
                         "",
                         "(",
                         ")",
                         "()",
                         "(leaf)",
                         "(leaf 0)",
                         "(leaf -2)",
                         "(leaf 4294967296)",
                         "(leaf 12x)",
                         "(leaf 1) extra",
                         "(leaf 2))",
                         "(leaf 3 \"open)",
                         "(leaf 1 2 3)",
                         "(tabs)",
                         "(tabs (leaf 1) (leaf 1))",
                         "(tabs (leaf 1)",
                         "(tab (leaf 1))",
                         "(hsplit nan (leaf 1) (leaf 2))",
                         "(vsplit .91 (leaf 1) (leaf 2))",
                         "(hsplit .09 (leaf 1) (leaf 2))",
                         "(hsplit .5 (leaf 1))",
                         "(vsplit .5 (leaf 1) (leaf 2) (leaf 3))",
                         "(float 0 1 (leaf 1))",
                         "(float 1.1 .5 (leaf 1))",
                         "(float 1 2 3 (leaf 1))",
                         "(float .3 .4)"};
    for (size_t i = 0; i < sizeof bad / sizeof *bad; i++) {
        assert(n2t_layout_parse(bad[i], &n) < 0 && !n);
    }
    char deep[2048] = "";
    for (unsigned i = 1; i < N2T_LAYOUT_DEPTH; i++)
        strcat(deep, "(tabs ");
    strcat(deep, "(leaf 1)");
    for (unsigned i = 1; i < N2T_LAYOUT_DEPTH; i++)
        strcat(deep, ")");
    n = parse(deep);
    assert(n2t_layout_split(n, 1, N2T_NODE_VSPLIT, .5f, 2) == -E2BIG);
    n2t_layout_free(n);
    char deeper[2100];
    snprintf(deeper, sizeof deeper, "(tabs %s)", deep);
    assert(n2t_layout_parse(deeper, &n) == -E2BIG && !n);
}

static void check(Placement p, uint32_t id, int x, int y, uint32_t w, uint32_t h, int z,
                  bool visible)
{
    assert(p.surface_id == id && p.x == x && p.y == y && p.w == w && p.h == h);
    assert(p.z_order == z && p.visible == visible);
}

static void geometry(void)
{
    Node *n = parse("(float .8 .7 (vsplit .5 4 (leaf 10) (hsplit .6 5 (leaf 11) "
                    "(tabs (leaf 12) (leaf 13)))) (leaf 20))");
    Placement p[5];
    size_t count;
    assert(n2t_layout_solve(n, 1000, 800, NULL, 0, &count) == -ENOSPC && count == 5);
    assert(!n2t_layout_solve(n, 1000, 800, p, 5, &count) && count == 5);
    check(p[0], 10, 1, 1, 998, 396, 0, true);
    check(p[1], 11, 1, 403, 595, 396, 0, true);
    check(p[2], 12, 603, 423, 396, 376, 0, true);
    check(p[3], 13, 603, 423, 396, 376, 0, false);
    check(p[4], 20, 101, 121, 798, 558, 1, true);
    assert(!n2t_layout_select_tab(n, 12, 1));
    assert(!n2t_layout_solve(n, 1000, 800, p, 5, &count) && !p[2].visible && p[3].visible);
    assert(!n2t_layout_close_leaf(&n, 20) && n->kind == N2T_NODE_VSPLIT);
    assert(!n2t_layout_solve(n, 1, 2, p, 5, &count) && count == 4);
    for (size_t i = 0; i < count; i++)
        assert(!p[i].visible);
    n2t_layout_free(n);
    n = parse("(float 90 12 30 40 (float .5 .5 (leaf 4 0)))");
    assert(!n2t_layout_solve(n, 100, 100, p, 5, &count) && count == 1);
    check(p[0], 4, 92, 22, 5, 20, 2, true);
    n2t_layout_free(n);
    n = parse("(float .9 .9 (float .5 .5 (leaf 1) (leaf 2)) (leaf 3))");
    assert(!n2t_layout_solve(n, 100, 100, p, 5, &count) && count == 3);
    assert(p[0].z_order < p[1].z_order && p[1].z_order < p[2].z_order);
    n2t_layout_free(n);
    n = parse("(hsplit .5 (leaf 1 0) (leaf 2 0))");
    for (uint32_t w = 1; w < 200; w++) {
        assert(!n2t_layout_solve(n, w, 30, p, 5, &count));
        assert((uint32_t)p[1].x == p[0].w && p[0].w + p[1].w == w);
    }
    n2t_layout_free(n);
}

static void mutations(void)
{
    Node *n = parse("(leaf 1 \"editor\")");
    assert(!n2t_layout_split(n, 1, N2T_NODE_HSPLIT, .5f, 2));
    assert(!strcmp(n->children[0]->label, "editor"));
    assert(n2t_layout_split(n, 2, N2T_NODE_VSPLIT, .5f, 1) == -EEXIST);
    assert(!n2t_layout_split(n, 1, N2T_NODE_VSPLIT, .5f, 3));
    assert(!n2t_layout_split(n, 2, N2T_NODE_VSPLIT, .5f, 4));
    Placement p[4];
    size_t count;
    assert(!n2t_layout_solve(n, 400, 300, p, 4, &count) && count == 4);
    assert(n2t_layout_focus_dir(p, count, 1, 'l') == 2);
    assert(n2t_layout_focus_dir(p, count, 2, 'j') == 4);
    assert(n2t_layout_focus_dir(p, count, 4, 'h') == 3);
    assert(n2t_layout_focus_dir(p, count, 3, 'k') == 1);
    assert(n2t_layout_focus_dir(p, count, 3, 'h') == 3);
    assert(n2t_layout_set_ratio(n, 3, 1) < 0);
    assert(!n2t_layout_set_ratio(n, 3, .25f));
    assert(!n2t_layout_solve(n, 400, 300, p, 4, &count));
    check(p[1], 3, 1, 76, 198, 223, 0, true);
    assert(!n2t_layout_close_leaf(&n, 3));
    assert(n->children[0]->surface_id == 1);
    assert(!n2t_layout_close_leaf(&n, 1) && n->kind == N2T_NODE_VSPLIT);
    assert(!n2t_layout_close_leaf(&n, 2) && n->surface_id == 4);
    assert(!n2t_layout_close_leaf(&n, 4) && !n);
    assert(!n2t_layout_solve(n, 400, 300, p, 4, &count) && !count);
    n = parse("(hsplit .5 (leaf 1) (tabs (leaf 2) (leaf 3) (leaf 4)))");
    assert(n2t_layout_select_tab(n, 2, 3) == -ERANGE);
    assert(!n2t_layout_select_tab(n, 2, 2));
    assert(!n2t_layout_close_leaf(&n, 2));
    assert(!n2t_layout_solve(n, 400, 300, p, 4, &count));
    assert(n2t_layout_focus_dir(p, count, 1, 'l') == 4);
    assert(!n2t_layout_close_leaf(&n, 4) && n->children[1]->surface_id == 3);
    n2t_layout_free(n);
}

static n2t_bytes receive(n2t_client *c, uint16_t op, uint32_t target)
{
    n2t_header h;
    const uint8_t *data;
    size_t len;
    int fd;
    assert(n2t_client_step(c, 1000) == 1);
    assert(n2t_client_poll_frame(c, &h, &data, &len, &fd) == 1 && fd == -1);
    assert(h.opcode == op && h.target_id == target);
    return (n2t_bytes){data, len};
}

static void deliver(App *a, int fd, uint16_t op, uint32_t target, uint8_t *data, int len)
{
    n2t_header h = {len, op, 0, target};
    uint8_t header[N2T_HEADER_SIZE];
    assert(len > 0 && n2t_encode_header(header, sizeof header, &h) == N2T_HEADER_SIZE);
    assert(write(fd, header, sizeof header) == N2T_HEADER_SIZE && write(fd, data, len) == len);
    n2t_bytes body = receive(a->client, op, target);
    assert(!handle(a, h, body.data, body.len) && !n2t_client_flush(a->client, 1000));
}

static void expect_embed(n2t_client *peer, uint32_t child, int x, unsigned width)
{
    n2t_bytes b = receive(peer, N2T_OP_COMPOSE_EMBED, 10);
    n2t_compose_embed e;
    assert(n2t_decode_compose_embed(&e, b.data, b.len) == (int)b.len);
    assert(e.child_id == child && e.x == x && !e.y && e.w == width && e.h == 300);
}

static void pong(App *a, n2t_client *peer, uint32_t nonce)
{
    n2t_bytes b = receive(peer, N2T_OP_PING, 0);
    n2t_ping ping;
    assert(n2t_decode_ping(&ping, b.data, b.len) == (int)b.len && ping.nonce == nonce);
    uint8_t buf[8];
    deliver(a, n2t_client_write_fd(peer), N2T_OP_PONG, 0, buf,
            n2t_encode_pong(buf, sizeof buf, &(n2t_pong){nonce}));
}

static void split_rollback(void)
{
    int up[2], down[2];
    assert(!pipe(up) && !pipe(down));
    App a = {.client = n2t_client_from_transport(n2t_transport_stdio_open(down[0], up[1])),
             .session = 1, .surface = 10, .w = 400, .h = 300, .root = parse("(leaf 1 0)")};
    n2t_client *peer = n2t_client_from_transport(n2t_transport_stdio_open(up[0], down[1]));
    assert(peer && a.client && !n2t_draw_builder_init(&a.draw));
    assert(!refresh(&a) && !n2t_client_flush(a.client, 1000));
    expect_embed(peer, 1, 0, 400);
    receive(peer, N2T_OP_DRAW_LIST, 10);
    receive(peer, N2T_OP_FRAME_COMMIT, 10);

    uint8_t buf[64];
    for (unsigned child = 2; child <= 3; child++) {
        bool missing = child == 2;
        n2t_bytes payload = {(const uint8_t *)(missing ? "h 2" : "h 3"), 3};
        n2t_event_publish split = {{"layout.split", 12}, payload};
        deliver(&a, down[1], N2T_OP_EVENT_PUBLISH, 1, buf,
                n2t_encode_event_publish(buf, sizeof buf, &split));
        pong(&a, peer, 0);
        expect_embed(peer, child, 200, 200);
        if (missing) {
            n2t_error denied = {-EACCES, N2T_OP_COMPOSE_EMBED, {"", 0}};
            deliver(&a, down[1], N2T_OP_ERROR, 0, buf, n2t_encode_error(buf, sizeof buf, &denied));
        }
        pong(&a, peer, child);
        if (missing) {
            assert(a.count == 1 && a.focus == 1);
            check(a.previous[0], 1, 0, 0, 400, 300, 0, true);
        } else {
            expect_embed(peer, 1, 0, 200);
            assert(a.count == 2);
            check(a.previous[1], 3, 200, 0, 200, 300, 0, true);
        }
        receive(peer, N2T_OP_DRAW_LIST, 10);
        receive(peer, N2T_OP_FRAME_COMMIT, 10);
    }
    n2t_client_destroy(peer);
    n2t_client_destroy(a.client);
    n2t_draw_builder_free(&a.draw);
    n2t_layout_free(a.root);
}

static void chrome(void)
{
    Node *n = parse("(hsplit .5 (leaf 1) (tabs (leaf 2 \"two words\") (leaf 3)))");
    n2t_draw_builder b;
    n2t_theme theme = n2t_theme_gogh();
    assert(!n2t_draw_builder_init(&b));
    assert(!n2t_layout_render_chrome(n, 2, 400, 300, &theme, &b));
    n2t_bytes data;
    assert(!n2t_draw_builder_finish(&b, &data));
    n2t_draw_iter iter;
    assert(!n2t_draw_iter_init(&iter, data.data, data.len));
    n2t_draw_command cmd;
    int rc, active = 0, inactive = 0, labels = 0, bars = 0;
    assert(n2t_draw_iter_next(&iter, &cmd) == 1 && cmd.header.opcode == N2T_DRAW_CLEAR);
    while ((rc = n2t_draw_iter_next(&iter, &cmd)) == 1) {
        if (cmd.header.opcode == N2T_DRAW_FILL_RECT) {
            n2t_draw_fill_rect r = cmd.body.fill_rect;
            if (r.color == N2T_GOGH_BASE0A) {
                active++;
                assert(r.x >= 200 && r.y >= 17);
            } else if (r.color == N2T_GOGH_BASE03) {
                inactive++;
                assert(r.x < 200);
            } else {
                bars++;
                assert(r.y == 0 && r.h == 17);
                assert(r.x == (bars == 1 ? 200 : 296) && r.w == (bars == 1 ? 96u : 104u));
                assert(r.color == (bars == 1 ? theme.base[15] : theme.status_bg));
            }
        } else if (cmd.header.opcode == N2T_DRAW_TEXT_RUN) {
            n2t_draw_text_run t = cmd.body.text_run;
            assert(!t.font_id && !t.size && t.color == theme.status_fg);
            assert(t.x == (labels ? 304 : 208) && t.y == 0);
            n2t_string s = t.text;
            const char *expected = labels ? "#3" : "two words";
            assert(s.len == strlen(expected) && !memcmp(s.data, expected, s.len));
            labels++;
        }
    }
    assert(rc == 0 && active == 4 && inactive == 4 && bars == 2 && labels == 2);
    n2t_draw_builder_reset(&b);
    assert(!n2t_layout_select_tab(n, 2, 1));
    assert(!n2t_layout_render_chrome(n, 3, 16, 300, &theme, &b));
    assert(!n2t_draw_builder_finish(&b, &data));
    assert(!n2t_draw_iter_init(&iter, data.data, data.len));
    labels = 0;
    while ((rc = n2t_draw_iter_next(&iter, &cmd)) == 1) {
        if (cmd.header.opcode == N2T_DRAW_TEXT_RUN) {
            n2t_string s = cmd.body.text_run.text;
            assert(s.len == 2 && !memcmp(s.data, "#3", 2));
            labels++;
        }
    }
    assert(!rc && labels == 1);
    n2t_draw_builder_free(&b);
    n2t_layout_free(n);
}

int main(void)
{
    assert(!unsetenv("N2T_TERM_CELL_W"));
    assert(!unsetenv("N2T_TERM_CELL_H"));
    parser();
    geometry();
    mutations();
    split_rollback();
    assert(!setenv("N2T_TERM_CELL_W", "8", 1));
    assert(!setenv("N2T_TERM_CELL_H", "17", 1));
    chrome();
    Node *custom = parse("(tabs 25 (leaf 1))");
    assert(custom->bar_height == 25);
    n2t_layout_free(custom);
    puts("layout tests passed");
    return 0;
}
