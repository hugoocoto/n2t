#include "n2t_keys.h"
#include "n2t_client.h"
#include "n2t_grid.h"
#include "flag.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int paint(n2t_client *c, uint32_t id, unsigned count, n2t_grid grid)
{
    char label[64];
    snprintf(label, sizeof label, "Gogh   /   %u", count);
    n2t_draw_clear sky = {0x162849ff};
    const char hint[] = "Click or press a key   /   q quits";
    n2t_draw_rounded_rect box = {2 * grid.cw, grid.ch, 36 * grid.cw, 5 * grid.ch, grid.cw,
                                 count % 2 ? 0xf6c453ff : 0xffdc77ff};
    n2t_draw_builder b;
    int rc = n2t_draw_builder_init(&b);
    if (rc) return rc;
    rc = n2t_draw_builder_clear(&b, &sky);
    if (!rc) rc = n2t_draw_builder_rounded_rect(&b, &box);
    if (!rc) rc = n2t_grid_text(&b, 3 * grid.cw, 2 * grid.ch, label, sky.color);
    if (!rc) rc = n2t_grid_text(&b, 3 * grid.cw, 4 * grid.ch, hint, sky.color);
    if (!rc) rc = n2t_client_send_draw_list(c, id, &b);
    if (!rc) rc = n2t_client_frame_commit(c, id, (uint64_t)count + 1);
    n2t_draw_builder_free(&b);
    return rc;
}

static int run(n2t_client *c, uint32_t session)
{
    n2t_grid grid = n2t_grid_env();
    int rc = n2t_client_handshake(c, N2T_CLIENT_ROLE_PLUGIN, N2T_CAP_DRAW_LIST, "Gogh");
    if (rc) return rc;
    rc = session ? n2t_client_session_attach(c, session, false)
                 : n2t_client_session_create(c, "Gogh");
    if (!rc && session) rc = n2t_client_surface_create(c, session, 40 * grid.cw, 7 * grid.ch, 1);
    uint32_t id = 0;
    unsigned count = 0;
    while (!rc) {
        n2t_header h;
        const uint8_t *p;
        size_t n;
        int fd;
        rc = n2t_client_step(c, -1);
        if (rc <= 0) return rc == -ECONNRESET ? 0 : rc;
        if (n2t_client_poll_frame(c, &h, &p, &n, &fd) != 1) return -EPROTO;
        if (fd >= 0) { close(fd); return -EPROTO; }
        rc = 0;
        if (h.opcode == N2T_OP_ERROR) return -EPROTO;
        if (h.opcode == N2T_OP_SESSION_CREATE) {
            n2t_session_create s;
            if (n2t_decode_session_create(&s, p, n) != (int)n) return -EPROTO;
            rc = n2t_client_surface_create(c, s.session_id, 40 * grid.cw, 7 * grid.ch, 1);
        } else if (h.opcode == N2T_OP_SURFACE_CREATE) {
            n2t_surface_create s;
            if (n2t_decode_surface_create(&s, p, n) != (int)n) return -EPROTO;
            id = s.surface_id;
            rc = n2t_client_surface_title(c, id, "Gogh counter");
            if (!rc) rc = paint(c, id, count, grid);
        } else if (h.opcode == N2T_OP_KEY_EVENT) {
            n2t_key_event k;
            if (n2t_decode_key_event(&k, p, n) != (int)n) return -EPROTO;
            if (k.action != N2T_KEY_ACTION_PRESS) continue;
            if (n2t_lookup(demo_keys, k.hid_usage) == CMD_QUIT) return 0; /* USB HID Q */
            rc = paint(c, id, ++count, grid);
        } else if (h.opcode == N2T_OP_TEXT_INPUT) {
            n2t_text_input t;
            if (n2t_decode_text_input(&t, p, n) != (int)n) return -EPROTO;
            if (t.text.len == 1 && *t.text.data == 'q') return 0;
        } else if (h.opcode == N2T_OP_POINTER_EVENT) {
            n2t_pointer_event m;
            if (n2t_decode_pointer_event(&m, p, n) != (int)n) return -EPROTO;
            if (m.action == N2T_POINTER_ACTION_PRESS) rc = paint(c, id, ++count, grid);
        }
    }
    return rc;
}

int main(int argc, char **argv)
{
    const char *uri, *session;
    flag_program(.help = "Gogh counter. Click or press a key to count, q to quit.");
    flag_add(&uri, "--connect", .nargs = 1, .defaults = "unix://", .help = "Server URI");
    flag_add(&session, "--session", .nargs = 1, .help = "Existing session ID (default creates one)");
    if (flag_parse(&argc, &argv)) return 1;
    char *end;
    errno = 0;
    long long id = session ? strtoll(session, &end, 10) : 0;
    if (session && (errno || *end || id <= 0 || id > UINT32_MAX)) {
        flag_free();
        fprintf(stderr, "Invalid session ID\n");
        return 1;
    }
    n2t_client *c = n2t_client_connect_uri(uri, NULL);
    int rc = c ? run(c, (uint32_t)id) : -errno;
    if (rc) fprintf(stderr, "Gogh: %s\n", strerror(-rc));
    n2t_client_destroy(c);
    flag_free();
    return rc != 0;
}
