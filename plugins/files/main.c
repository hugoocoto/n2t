#include "files_core.h"
#include "flag.h"
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef struct {
    n2t_client *client;
    n2t_files *files;
    uint32_t session, surface, width, height, raster_payload_limit;
    uint64_t sequence;
    bool redraw, quit;
} browser;

static int create_surface(browser *b)
{
    return n2t_client_surface_create(b->client, b->session, b->width, b->height, 1);
}

static void resize(browser *b, uint32_t w, uint32_t h)
{
    n2t_files_resize(b->files, w, h);
    b->redraw = true;
}

#define DECODE(type) \
    n2t_##type m; \
    if (n2t_decode_##type(&m, data, len) != (int)len) return -EPROTO

static int event(browser *b, n2t_header h, const uint8_t *data, size_t len)
{
    if (h.opcode == N2T_OP_ERROR) {
        DECODE(error);
        fprintf(stderr, "Server rejected %s (%d)\n", n2t_opcode_name(m.failed_opcode), m.code);
        return -EPROTO;
    }
    if (!b->session && h.opcode == N2T_OP_SESSION_CREATE) {
        DECODE(session_create);
        if (!m.session_id)
            return -EPROTO;
        b->session = m.session_id;
        return create_surface(b);
    }
    if (!b->surface && h.opcode == N2T_OP_SURFACE_CREATE && h.target_id == b->session) {
        DECODE(surface_create);
        if (!m.surface_id)
            return -EPROTO;
        b->surface = m.surface_id;
        resize(b, m.width, m.height);
        return n2t_client_surface_title(b->client, b->surface, "n2t-files");
    }
    if (!b->surface || h.target_id != b->surface)
        return 0;

    n2t_picker *picker = n2t_files_picker(b->files);
    n2t_picker_action action = N2T_PICKER_NONE;
    switch (h.opcode) {
    case N2T_OP_SURFACE_CONFIGURE: {
        DECODE(surface_configure);
        resize(b, m.width, m.height);
        break;
    }
    case N2T_OP_RESIZE_EVENT: {
        DECODE(resize_event);
        resize(b, m.width, m.height);
        break;
    }
    case N2T_OP_KEY_EVENT: {
        DECODE(key_event);
        action = n2t_files_handle_key(b->files, &m);
        break;
    }
    case N2T_OP_TEXT_INPUT: {
        DECODE(text_input);
        action = n2t_files_handle_text(b->files, m.text);
        break;
    }
    case N2T_OP_POINTER_EVENT: {
        DECODE(pointer_event);
        action = n2t_picker_handle_pointer(picker, &m);
        break;
    }
    case N2T_OP_SCROLL_EVENT: {
        DECODE(scroll_event);
        action = n2t_picker_handle_scroll(picker, &m);
        break;
    }
    case N2T_OP_SURFACE_DESTROY:
        b->surface = 0;
        action = N2T_PICKER_CANCEL;
        break;
    }
    if (action == N2T_PICKER_ACCEPT || action == N2T_PICKER_ACCEPT_ALT)
        action = n2t_files_activate(b->files);
    if (action == N2T_PICKER_REDRAW)
        b->redraw = true;
    if (action == N2T_PICKER_CANCEL)
        b->quit = true;
    return 0;
}

static int send_tile(void *ctx, const n2t_raster_tile *tile)
{
    browser *b = ctx;
    return n2t_client_send_raster_tile(b->client, b->surface, tile, N2T_FLAG_COMPRESSED_LZ4);
}

static int present(browser *b, n2t_draw_builder *draw)
{
    n2t_draw_builder_reset(draw);
    int rc = n2t_files_render(b->files, draw, b->raster_payload_limit, send_tile, b);
    if (!rc)
        rc = n2t_client_send_draw_list(b->client, b->surface, draw);
    if (!rc)
        rc = n2t_client_frame_commit(b->client, b->surface, ++b->sequence);
    if (!rc)
        rc = n2t_client_flush(b->client, 10000);
    b->redraw = false;
    return rc;
}

static int run(browser *b, n2t_draw_builder *draw)
{
    n2t_client *c = b->client;
    uint64_t caps = N2T_CAP_DRAW_LIST | N2T_CAP_RASTER_TILE | N2T_CAP_LZ4;
    int rc = n2t_client_handshake(c, N2T_CLIENT_ROLE_PLUGIN, caps, "n2t-files");
    if (rc)
        return rc;
    const n2t_client_info *info = n2t_client_get_info(c);
    caps = info->caps;
    if (!(caps & N2T_CAP_DRAW_LIST))
        return -ENOTSUP;
    if (caps & N2T_CAP_RASTER_TILE)
        b->raster_payload_limit = info->max_payload_len;
    if (b->session) {
        rc = n2t_client_session_attach(c, b->session, false);
        if (!rc)
            rc = create_surface(b);
    } else {
        rc = n2t_client_session_create(c, "n2t-files");
    }
    if (rc)
        return rc;

    while (!b->quit) {
        rc = n2t_client_step(c, b->surface ? -1 : 10000);
        if (rc == -ECONNRESET && b->surface)
            return 0;
        if (rc <= 0)
            return rc ? rc : -ETIMEDOUT;
        n2t_header h;
        const uint8_t *data;
        size_t len;
        int fd;
        while (!b->quit && (rc = n2t_client_poll_frame(c, &h, &data, &len, &fd)) > 0) {
            if (fd >= 0)
                close(fd);
            rc = event(b, h, data, len);
            if (rc)
                return rc;
        }
        if (rc < 0)
            return rc;
        if (!b->quit && b->surface && b->redraw) {
            rc = present(b, draw);
            if (rc)
                return rc;
        }
    }
    if (!b->surface)
        return 0;
    rc = n2t_client_surface_destroy(c, b->surface);
    return rc ? rc : n2t_client_flush(c, 1000);
}

static bool positive(const char *s, uint32_t *out)
{
    if (!s || *s < '0' || *s > '9')
        return false;
    char *end;
    errno = 0;
    unsigned long n = strtoul(s, &end, 10);
    if (errno || *end || !n || n > UINT32_MAX)
        return false;
    *out = (uint32_t)n;
    return true;
}

int main(int argc, char **argv)
{
    const char *uri, *session, *width, *height;
    flag_program(.help = "Browse [DIRECTORY] on this host. Press / to search visible filenames "
                         "with case-insensitive fuzzy matching. Ctrl-U clears the search. "
                         "With no search, Right expands or selects a child and Left collapses "
                         "or selects the parent. Up/Down or PgUp/PgDn move the selection. "
                         "Enter opens a directory. Alt-Up or Backspace outside search "
                         "goes up. Ctrl-R refreshes. Esc leaves search or quits.");
    flag_add(&uri, "--connect", .nargs = 1, .defaults = "unix://", .help = "Server URI");
    flag_add(&session, "--session", .nargs = 1, .help = "Session ID (default creates one)");
    flag_add(&width, "--width", .nargs = 1, .defaults = "1000", .help = "Surface width");
    flag_add(&height, "--height", .nargs = 1, .defaults = "560", .help = "Surface height");

    browser b = {0};
    int rc = -EINVAL;
    if (flag_parse(&argc, &argv) || argc > 2 || !*uri || !positive(width, &b.width) ||
        !positive(height, &b.height) || (uint64_t)b.width * b.height > 4096u * 4096 ||
        (session && !positive(session, &b.session))) {
        flag_show_help(STDERR_FILENO);
        goto done;
    }

    const char *path = argc == 2 ? argv[1] : ".";
    b.files = n2t_files_create(path);
    if (!b.files) {
        rc = -errno;
        fprintf(stderr, "n2t-files: cannot open directory (%d)\n", rc);
        goto done;
    }
    signal(SIGPIPE, SIG_IGN);
    b.client = n2t_client_connect_uri(uri, NULL);
    if (b.client) {
        n2t_draw_builder draw;
        rc = n2t_draw_builder_init(&draw);
        if (!rc) {
            rc = run(&b, &draw);
            n2t_draw_builder_free(&draw);
        }
        n2t_client_destroy(b.client);
    } else {
        rc = -errno;
    }
    if (rc)
        fprintf(stderr, "n2t-files: %s\n", strerror(-rc));
    n2t_files_destroy(b.files);
done:
    flag_free();
    return rc != 0;
}
