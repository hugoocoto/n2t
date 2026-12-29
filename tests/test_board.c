#define main board_main
#include "../plugins/board/main.c"
#undef main

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>

#define CHECK(expr) do { \
    if (!(expr)) { \
        fprintf(stderr, "%s:%d: %s failed\n", __FILE__, __LINE__, #expr); \
        exit(EXIT_FAILURE); \
    } \
} while (0)
#define COUNT(array) (sizeof(array) / sizeof((array)[0]))

enum { TIMEOUT = 3000 };

static const n2t_draw_line strokes[] = {
    {.x1 = 10, .y1 = 20, .x2 = 10, .y2 = 20},
    {.x1 = 10, .y1 = 20, .x2 = 15, .y2 = 25},
    {.x1 = 70, .y1 = 80, .x2 = 70, .y2 = 80},
    {.x1 = 70, .y1 = 80, .x2 = 75, .y2 = 85},
    {.x1 = 15, .y1 = 25, .x2 = 16, .y2 = 26},
};

static size_t check_canvas(n2t_bytes payload, size_t max_lines)
{
    n2t_draw_iter it;
    n2t_draw_command cmd;
    CHECK(max_lines <= COUNT(strokes));
    CHECK(n2t_draw_iter_init(&it, payload.data, payload.len) == 0);
    CHECK(n2t_draw_iter_next(&it, &cmd) == 1);
    CHECK(cmd.header.opcode == N2T_DRAW_CLEAR && cmd.body.clear.color == 0xf8fafcff);

    size_t i = 0;
    int rc;
    while ((rc = n2t_draw_iter_next(&it, &cmd)) == 1) {
        CHECK(i < max_lines && cmd.header.opcode == N2T_DRAW_LINE);
        const n2t_draw_line *line = &cmd.body.line;
        const n2t_draw_line *want = &strokes[i++];
        CHECK(line->x1 == want->x1 && line->y1 == want->y1);
        CHECK(line->x2 == want->x2 && line->y2 == want->y2);
        CHECK(line->width == 4 && line->color == 0x20344aff);
    }
    CHECK(rc == 0 && !it.remaining);
    return i;
}

static const n2t_pointer_event press_a = {10, 20, 1, N2T_POINTER_ACTION_PRESS, 0};
static const n2t_pointer_event move_a = {15, 25, 0, N2T_POINTER_ACTION_MOVE, 0};
static const n2t_pointer_event press_b = {70, 80, 1, N2T_POINTER_ACTION_PRESS, 0};
static const n2t_pointer_event release_b = {75, 85, 1, N2T_POINTER_ACTION_RELEASE, 0};
static const n2t_pointer_event release_a = {16, 26, 1, N2T_POINTER_ACTION_RELEASE, 0};

static void check_board(n2t_board *board, size_t lines)
{
    n2t_bytes payload;
    CHECK(n2t_draw_builder_finish(&board->canvas, &payload) == 0);
    CHECK(check_canvas(payload, lines) == lines);
}

static void test_core(void)
{
    n2t_board board;
    CHECK(n2t_board_init(&board, N2T_MAX_PAYLOAD_LEN) == 0);
    n2t_board_resize(&board, 100, 100, 1);
    check_board(&board, 0);
    CHECK(n2t_board_pointer(&board, &move_a) == 0);
    check_board(&board, 0);
    CHECK(n2t_board_pointer(&board, &press_a) == 0);
    CHECK(n2t_board_pointer(&board, &move_a) == 0);
    CHECK(n2t_board_pointer(&board, &move_a) == 0);
    check_board(&board, 2);

    /* A second press restarts the shared pen while the first button is held. */
    CHECK(n2t_board_pointer(&board, &press_b) == 0);
    CHECK(n2t_board_pointer(&board, &release_b) == 0);
    CHECK(n2t_board_pointer(&board, &release_a) == 0);
    check_board(&board, 4);
    n2t_board_resize(&board, 120, 120, 2);
    check_board(&board, 4);
    CHECK(n2t_board_clear(&board) == 0);
    check_board(&board, 0);
    n2t_board_free(&board);
}

static void test_destroy(void)
{
    app a = {.surface = 7, .board.dirty = true};
    n2t_header h = {.opcode = N2T_OP_SURFACE_DESTROY, .target_id = 8};
    CHECK(!handle_frame(&a, h, NULL, 0) && a.surface == 7 && !a.quit);
    h.target_id = 7;
    CHECK(handle_frame(&a, h, (uint8_t[]){0}, 1) == -EPROTO && a.surface == 7 && !a.quit);
    CHECK(!handle_frame(&a, h, NULL, 0) && !a.surface && a.quit);
}

static n2t_client *viewer(const char *socket, uint32_t session, const char *name)
{
    const uint64_t caps = N2T_CAP_DRAW_LIST | N2T_CAP_SHARING;
    n2t_client *client = n2t_client_connect_unix(socket);
    CHECK(client);
    CHECK(n2t_client_handshake(client, N2T_CLIENT_ROLE_VIEWER, caps, name) == 0);
    CHECK((n2t_client_get_info(client)->caps & caps) == caps);
    CHECK(n2t_client_session_attach(client, session, false) == 0);
    return client;
}

static n2t_bytes receive(n2t_client *client, uint32_t surface, n2t_header *header)
{
    const uint8_t *data;
    size_t len;
    int fd;
    CHECK(n2t_client_step(client, TIMEOUT) == 1);
    CHECK(n2t_client_poll_frame(client, header, &data, &len, &fd) == 1);
    if (header->opcode == N2T_OP_ERROR) {
        n2t_error error;
        CHECK(n2t_decode_error(&error, data, len) == (int)len);
        fprintf(stderr, "%s returned %d\n", n2t_opcode_name(error.failed_opcode), error.code);
        exit(EXIT_FAILURE);
    }
    CHECK(fd == -1 && header->target_id == surface);
    return (n2t_bytes){data, len};
}

static uint64_t expect_canvas(n2t_client *client, uint32_t surface, size_t expected)
{
    size_t lines = 0;
    bool have_draw = false;
    for (unsigned i = 0; i < 64; ++i) {
        n2t_header header;
        n2t_bytes payload = receive(client, surface, &header);
        if (header.opcode == N2T_OP_DRAW_LIST) {
            CHECK(!have_draw);
            lines = check_canvas(payload, expected);
            have_draw = true;
        } else if (header.opcode == N2T_OP_FRAME_COMMIT) {
            n2t_frame_commit commit;
            CHECK(have_draw);
            CHECK(n2t_decode_frame_commit(&commit, payload.data, payload.len) == (int)payload.len);
            CHECK(n2t_client_frame_ack(client, surface, commit.sequence, 1) == 0);
            CHECK(n2t_client_flush(client, TIMEOUT) == 0);
            if (lines == expected)
                return commit.sequence;
            have_draw = false;
        }
    }
    CHECK(false);
    return 0;
}

static void expect_cursors(n2t_client *observer, uint32_t surface, n2t_client *a, n2t_client *b)
{
    const uint32_t ids[] = {n2t_client_get_info(a)->client_id, n2t_client_get_info(b)->client_id};
    const n2t_pointer_event hovers[] = {
        {8, 18, 0, N2T_POINTER_ACTION_MOVE, 0},
        {68, 78, 0, N2T_POINTER_ACTION_MOVE, 0},
    };
    CHECK(ids[0] != ids[1]);
    CHECK(n2t_client_send_pointer(a, surface, &hovers[0]) == 0);
    CHECK(n2t_client_send_pointer(b, surface, &hovers[1]) == 0);
    CHECK(n2t_client_flush(a, TIMEOUT) == 0);
    CHECK(n2t_client_flush(b, TIMEOUT) == 0);

    unsigned seen = 0;
    for (size_t i = 0; i < COUNT(hovers); ++i) {
        n2t_header header;
        n2t_bytes payload = receive(observer, surface, &header);
        n2t_cursor_presence cursor;
        CHECK(header.opcode == N2T_OP_CURSOR_PRESENCE);
        CHECK(n2t_decode_cursor_presence(&cursor, payload.data, payload.len) == (int)payload.len);
        size_t source = cursor.client_id == ids[0] ? 0 : 1;
        CHECK(cursor.client_id == ids[source] && !(seen & (1u << source)));
        CHECK(cursor.visible && cursor.x == hovers[source].x && cursor.y == hovers[source].y);
        seen |= 1u << source;
    }
}

static void test_sharing(const char *socket, uint32_t session, uint32_t surface)
{
    n2t_client *a = viewer(socket, session, "board-a");
    n2t_client *b = viewer(socket, session, "board-b");
    n2t_client *observer = viewer(socket, session, "board-observer");
    expect_canvas(a, surface, 0);
    expect_canvas(b, surface, 0);
    expect_canvas(observer, surface, 0);
    expect_cursors(observer, surface, a, b);

    /* Observe A's commit before B presses, keeping A's button held. */
    CHECK(n2t_client_send_pointer(a, surface, &press_a) == 0);
    CHECK(n2t_client_send_pointer(a, surface, &move_a) == 0);
    CHECK(n2t_client_flush(a, TIMEOUT) == 0);
    expect_canvas(observer, surface, 2);
    CHECK(n2t_client_send_pointer(b, surface, &press_b) == 0);
    CHECK(n2t_client_send_pointer(b, surface, &release_b) == 0);
    CHECK(n2t_client_flush(b, TIMEOUT) == 0);
    expect_canvas(observer, surface, 4);

    CHECK(n2t_client_send_pointer(a, surface, &release_a) == 0);
    CHECK(n2t_client_flush(a, TIMEOUT) == 0);
    uint64_t sequence = expect_canvas(observer, surface, COUNT(strokes));
    CHECK(expect_canvas(a, surface, COUNT(strokes)) == sequence);
    CHECK(expect_canvas(b, surface, COUNT(strokes)) == sequence);

    n2t_client *late = viewer(socket, session, "board-late");
    CHECK(expect_canvas(late, surface, COUNT(strokes)) == sequence);
    n2t_client_destroy(late);
    n2t_client_destroy(observer);
    n2t_client_destroy(b);
    n2t_client_destroy(a);
}

static uint32_t id(const char *arg)
{
    char *end;
    errno = 0;
    unsigned long value = strtoul(arg, &end, 10);
    CHECK(arg[0] >= '0' && arg[0] <= '9' && !*end && !errno && value && value <= UINT32_MAX);
    return (uint32_t)value;
}

int main(int argc, char **argv)
{
    /* Optional integration run against a fresh n2t-board on an isolated server. */
    if (argc != 1 && argc != 4) {
        fprintf(stderr, "Usage: %s [socket session-id surface-id]\n", argv[0]);
        return EXIT_FAILURE;
    }
    test_core();
    test_destroy();
    puts("board core passed");
    if (argc == 4) {
        test_sharing(argv[1], id(argv[2]), id(argv[3]));
        puts("board sharing passed");
    }
    return EXIT_SUCCESS;
}
