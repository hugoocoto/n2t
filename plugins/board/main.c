#include "n2t_keys.h"
#include "board_core.h"
#include "n2t_client.h"
#include "flag.h"

#include <errno.h>
#include <inttypes.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

enum { WIDTH = 960, HEIGHT = 640, INPUT_BATCH = 64 };

typedef struct {
    n2t_client *client;
    n2t_board board;
    uint32_t session, surface, pointer_source;
    uint64_t sequence;
    bool identified_pointers, quit;
} app;

static int create_surface(app *a)
{
    return n2t_client_surface_create(a->client, a->session, WIDTH, HEIGHT, 1);
}

static int handle_frame(app *a, n2t_header h, const uint8_t *p, size_t len)
{
    uint32_t source = a->pointer_source;
    a->pointer_source = 0;
    if (h.opcode == N2T_OP_ERROR) {
        n2t_error m;
        if (n2t_decode_error(&m, p, len) != (int)len || m.code >= 0 || m.code == INT32_MIN)
            return -EPROTO;
        return m.code;
    }
    if (h.opcode == N2T_OP_SESSION_CREATE && !a->session && !h.target_id) {
        n2t_session_create m;
        if (n2t_decode_session_create(&m, p, len) != (int)len || !m.session_id)
            return -EPROTO;
        a->session = m.session_id;
        return create_surface(a);
    }
    if (h.opcode == N2T_OP_SURFACE_CREATE && !a->surface && h.target_id == a->session) {
        n2t_surface_create m;
        if (n2t_decode_surface_create(&m, p, len) != (int)len || !m.surface_id)
            return -EPROTO;
        a->surface = m.surface_id;
        n2t_board_resize(&a->board, m.width, m.height, m.scale);
        int rc = n2t_client_surface_title(a->client, a->surface, "Board");
        if (!rc) {
            printf("Board session %" PRIu32 ", surface %" PRIu32 ". Drag to draw, C to clear.\n",
                   a->session, a->surface);
            fflush(stdout);
        }
        return rc;
    }
    if (!a->surface || h.target_id != a->surface) return 0;

    switch (h.opcode) {
    case N2T_OP_SURFACE_DESTROY:
        if (len) return -EPROTO;
        a->surface = 0;
        a->quit = true;
        break;
    case N2T_OP_CURSOR_PRESENCE: {
        if (!a->identified_pointers) break;
        n2t_cursor_presence m;
        if (n2t_decode_cursor_presence(&m, p, len) != (int)len || !m.client_id || m.visible > 1)
            return -EPROTO;
        if (!m.visible) n2t_board_cancel_pointer(&a->board, m.client_id);
        a->pointer_source = m.client_id;
        break;
    }
    case N2T_OP_POINTER_EVENT: {
        n2t_pointer_event m;
        if (n2t_decode_pointer_event(&m, p, len) != (int)len) return -EPROTO;
        if (a->identified_pointers) {
            if (!source) return -EPROTO;
            return n2t_board_pointer_from(&a->board, source, &m);
        }
        return n2t_board_pointer(&a->board, &m);
    }
    case N2T_OP_KEY_EVENT: {
        n2t_key_event m;
        if (n2t_decode_key_event(&m, p, len) != (int)len) return -EPROTO;
        if (m.action == N2T_KEY_ACTION_PRESS && n2t_lookup(board_keys, m.hid_usage) == CMD_CLEAR && !m.modifiers)
            return n2t_board_clear(&a->board);
        break;
    }
    case N2T_OP_FOCUS_EVENT: {
        n2t_focus_event m;
        if (n2t_decode_focus_event(&m, p, len) != (int)len) return -EPROTO;
        if (!m.focused && !a->identified_pointers) n2t_board_end_stroke(&a->board);
        break;
    }
    case N2T_OP_RESIZE_EVENT: {
        /* The server sends the effective size after configuring the surface. */
        n2t_resize_event m;
        if (n2t_decode_resize_event(&m, p, len) != (int)len) return -EPROTO;
        n2t_board_resize(&a->board, m.width, m.height, m.scale);
        break;
    }
    default:
        break;
    }
    return 0;
}

static int publish(app *a)
{
    int rc = n2t_client_send_draw_list(a->client, a->surface, &a->board.canvas);
    if (!rc) rc = n2t_client_frame_commit(a->client, a->surface, ++a->sequence);
    if (!rc) rc = n2t_client_flush(a->client, 10000);
    if (!rc) a->board.dirty = false;
    return rc;
}

static int run(app *a)
{
    int rc;
    while ((rc = n2t_client_step(a->client, -1)) > 0) {
        for (unsigned i = 0; i < INPUT_BATCH && rc > 0; ++i) {
            n2t_header h;
            const uint8_t *p;
            size_t len;
            int fd;
            rc = n2t_client_poll_frame(a->client, &h, &p, &len, &fd);
            if (rc != 1) return rc < 0 ? rc : -EPROTO;
            if (fd >= 0) {
                close(fd);
                return -EPROTO;
            }
            rc = handle_frame(a, h, p, len);
            if (rc || a->quit) return rc;
            if (i + 1 < INPUT_BATCH) rc = n2t_client_step(a->client, 0);
        }
        if (rc < 0) return rc;
        if (a->surface && a->board.dirty) {
            rc = publish(a);
            if (rc) return rc;
        }
    }
    return rc;
}

static int start(app *a)
{
    int rc = n2t_client_handshake(a->client, N2T_CLIENT_ROLE_PLUGIN,
                                  N2T_CAP_DRAW_LIST | N2T_CAP_SHARING | N2T_CAP_POINTER_SOURCE,
                                  "n2t-board");
    if (rc) return rc;
    const n2t_client_info *info = n2t_client_get_info(a->client);
    if (!(info->caps & N2T_CAP_DRAW_LIST)) return -ENOTSUP;
    a->identified_pointers = (info->caps & N2T_CAP_POINTER_SOURCE) != 0;
    rc = n2t_board_init(&a->board, info->max_payload_len);
    if (rc) return rc;
    if (a->session) {
        rc = n2t_client_session_attach(a->client, a->session, false);
        if (!rc) rc = create_surface(a);
    } else {
        rc = n2t_client_session_create(a->client, "Board");
    }
    if (!rc) rc = run(a);
    n2t_board_free(&a->board);
    return rc;
}

static uint32_t session_id(const char *s)
{
    if (*s < '0' || *s > '9') return 0;
    char *end;
    errno = 0;
    unsigned long id = strtoul(s, &end, 10);
    return errno || *end || id > UINT32_MAX ? 0 : (uint32_t)id;
}

int main(int argc, char **argv)
{
    const char *uri, *session;
    flag_program(.help = "Shared whiteboard. Drag with the primary button to draw, C to clear.");
    flag_add(&uri, "--connect", .nargs = 1, .defaults = "unix://", .help = "Server URI");
    flag_add(&session, "--session", .nargs = 1, .help = "Existing session ID");
    if (flag_parse(&argc, &argv)) return 1;
    app a = {.session = session ? session_id(session) : 0};
    if (argc != 1 || (session && !a.session)) {
        fprintf(stderr, "Expected --connect URI and/or --session with a positive session ID\n");
        flag_free();
        return 1;
    }
    signal(SIGPIPE, SIG_IGN);
    a.client = n2t_client_connect_uri(uri, NULL);
    int rc = a.client ? start(&a) : -errno;
    if (rc) fprintf(stderr, "n2t-board: %s\n", strerror(-rc));
    n2t_client_destroy(a.client);
    flag_free();
    return rc != 0;
}
