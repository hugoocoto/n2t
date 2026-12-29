#include "n2t_client.h"
#include "n2t_log.h"
#include "n2t_sandbox.h"
#include "n2t_grid.h"
#include "picker_core.h"
#include "desktop.h"
#include "flag.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

enum { WIDTH = 800, HEIGHT = 480 };

static int read_items(n2t_picker *p, const char *path)
{
    FILE *f = path ? fopen(path, "r") : stdin;
    if (!f) return -errno;
    char *line = NULL;
    size_t cap = 0;
    int rc = 0;
    for (;;) {
        ssize_t n = getline(&line, &cap, f);
        if (n < 0) {
            if (!feof(f)) rc = errno ? -errno : -EIO;
            break;
        }
        if (n && line[n - 1] == '\n') --n;
        if (n && line[n - 1] == '\r') --n;
        if (memchr(line, 0, n)) {
            rc = -EINVAL;
            break;
        }
        line[n] = 0;
        rc = n2t_picker_add(p, line, NULL);
        if (rc) break;
    }
    free(line);
    if (path) fclose(f);
    return rc;
}

static int publish(n2t_client *c, uint32_t session, uint32_t surface, const char *topic, bool echo,
                   n2t_picker_action action, const n2t_picker *p)
{
    const char *name = action == N2T_PICKER_CANCEL       ? "cancel"
                       : action == N2T_PICKER_ACCEPT_ALT ? "accept_alt"
                                                         : "accept";
    const char *value = action == N2T_PICKER_CANCEL ? "" : n2t_picker_selected(p)->label;
    size_t len = strlen(name) + 1 + strlen(value);
    if (len > N2T_MAX_PAYLOAD_LEN) return -EMSGSIZE;
    char *record = malloc(len + 1);
    if (!record) return -ENOMEM;
    snprintf(record, len + 1, "%s\t%s", name, value);
    int rc = n2t_client_event_publish(c, session, topic,
                                      (n2t_bytes){(const uint8_t *)record, (uint32_t)len});
    if (!rc && surface) rc = n2t_client_surface_destroy(c, surface);
    if (!rc) rc = n2t_client_flush(c, 5000);
    if (!rc && echo && (puts(record) == EOF || fflush(stdout))) rc = -EIO;
    free(record);
    return rc;
}

static int run(n2t_client *c, n2t_picker *p, uint32_t session, const char *prompt,
               const char *topic, bool echo, n2t_draw_builder *b)
{
    int rc = n2t_client_handshake(c, N2T_CLIENT_ROLE_PLUGIN, N2T_CAP_DRAW_LIST | N2T_CAP_PUBSUB,
                                  "n2t-picker");
    if (rc) return rc;
    rc = session ? n2t_client_session_attach(c, session, false)
                 : n2t_client_session_create(c, "n2t-picker");
    if (!rc && session) rc = n2t_client_surface_create(c, session, WIDTH, HEIGHT, 1);
    n2t_grid grid = n2t_grid_env();
    uint32_t surface = 0;
    uint64_t seq = 0;
    while (!rc) {
        n2t_header h;
        const uint8_t *data;
        size_t len;
        int fd;
        rc = n2t_client_step(c, -1);
        if (rc < 0) return rc;
        if (n2t_client_poll_frame(c, &h, &data, &len, &fd) != 1) return -EPROTO;
        if (fd >= 0) {
            close(fd);
            return -EPROTO;
        }
        rc = 0;
        n2t_picker_action action = N2T_PICKER_NONE;
        if (h.opcode == N2T_OP_ERROR) {
            n2t_error e;
            if (n2t_decode_error(&e, data, len) == (int)len)
                fprintf(stderr, "Server rejected %s (%d)\n", n2t_opcode_name(e.failed_opcode), e.code);
            return -EPROTO;
        }
        if (!session && h.opcode == N2T_OP_SESSION_CREATE) {
            n2t_session_create s;
            if (n2t_decode_session_create(&s, data, len) != (int)len || !s.session_id)
                return -EPROTO;
            session = s.session_id;
            rc = n2t_client_surface_create(c, session, WIDTH, HEIGHT, 1);
            continue;
        }
        if (!surface && h.opcode == N2T_OP_SURFACE_CREATE && h.target_id == session) {
            n2t_surface_create s;
            if (n2t_decode_surface_create(&s, data, len) != (int)len || !s.surface_id)
                return -EPROTO;
            surface = s.surface_id;
            rc = n2t_client_surface_title(c, surface, prompt);
            if (rc) return rc;
            n2t_picker_resize(p, s.width, s.height, grid.cw, grid.ch);
            action = N2T_PICKER_REDRAW;
        } else if (!surface || h.target_id != surface) {
            continue;
        } else if (h.opcode == N2T_OP_SURFACE_CONFIGURE) {
            n2t_surface_configure s;
            if (n2t_decode_surface_configure(&s, data, len) != (int)len) return -EPROTO;
            n2t_picker_resize(p, s.width, s.height, grid.cw, grid.ch);
            action = N2T_PICKER_REDRAW;
        } else if (h.opcode == N2T_OP_RESIZE_EVENT) {
            n2t_resize_event s;
            if (n2t_decode_resize_event(&s, data, len) != (int)len) return -EPROTO;
            n2t_picker_resize(p, s.width, s.height, grid.cw, grid.ch);
            action = N2T_PICKER_REDRAW;
        } else if (h.opcode == N2T_OP_KEY_EVENT) {
            n2t_key_event k;
            if (n2t_decode_key_event(&k, data, len) != (int)len) return -EPROTO;
            action = n2t_picker_handle_key(p, &k);
        } else if (h.opcode == N2T_OP_TEXT_INPUT) {
            n2t_text_input t;
            if (n2t_decode_text_input(&t, data, len) != (int)len) return -EPROTO;
            action = n2t_picker_handle_text(p, t.text);
        } else if (h.opcode == N2T_OP_POINTER_EVENT) {
            n2t_pointer_event m;
            if (n2t_decode_pointer_event(&m, data, len) != (int)len) return -EPROTO;
            action = n2t_picker_handle_pointer(p, &m);
        } else if (h.opcode == N2T_OP_SCROLL_EVENT) {
            n2t_scroll_event s;
            if (n2t_decode_scroll_event(&s, data, len) != (int)len) return -EPROTO;
            action = n2t_picker_handle_scroll(p, &s);
        } else if (h.opcode == N2T_OP_SURFACE_DESTROY) {
            surface = 0;
            action = N2T_PICKER_CANCEL;
        }
        if (action == N2T_PICKER_REDRAW) {
            n2t_draw_builder_reset(b);
            rc = n2t_picker_render(p, b);
            if (!rc) rc = n2t_client_send_draw_list(c, surface, b);
            if (!rc) rc = n2t_client_frame_commit(c, surface, ++seq);
        } else if (action != N2T_PICKER_NONE) {
            return publish(c, session, surface, topic, echo, action, p);
        }
    }
    return rc;
}

static void init_log(void)
{
    n2t_log_init("n2t-picker");
    n2t_log_crash_init();
    n2t_log_msg(N2T_LOG_INFO, "starting");
}

int main(int argc, char **argv)
{
    n2t_picker_mode mode = argc == 3 ? n2t_picker_parse_mode(argv[1]) : PICKER_LINES;
    if (mode != PICKER_LINES) {
        init_log();
        int rc = picker_desktop(mode, argv[2]);
        if (rc) n2t_log_msg(N2T_LOG_ERROR, "desktop picker failed");
        return rc;
    }

    const char *uri, *session, *prompt, *topic, *path, *echo;
    flag_program(.help = "Filter lines from stdin or a file. Publish ACTION<TAB>ITEM (accept, "
                         "accept_alt or cancel). Desktop hosts can run "
                         "n2t-picker {all|running|folders|tree|overview} fd:MANAGER,UI[,LEASES].");
    flag_add(&uri, "--connect", .nargs = 1, .defaults = "unix://", .help = "Server URI");
    flag_add(&session, "--session", .nargs = 1,
             .help = "Existing session ID (default creates one)");
    flag_add(&prompt, "--prompt", .nargs = 1, .defaults = "Pick",
             .help = "Prompt and surface title");
    flag_add(&topic, "--topic", .nargs = 1, .defaults = "picker.selected", .help = "Result topic");
    flag_add(&path, "--file", .nargs = 1, .help = "Read candidates from this file");
    flag_add(&echo, "--stdout", .help = "Also print the result record");
    if (flag_parse(&argc, &argv)) return 1;
    init_log();
    errno = 0;
    char *end;
    unsigned long id = session ? strtoul(session, &end, 10) : 0;
    if (argc != 1 || !*topic ||
        (session &&
         (errno || *end || !id || id > UINT32_MAX || *session < '0' || *session > '9'))) {
        n2t_log_msg(N2T_LOG_ERROR, "invalid arguments");
        flag_show_help(STDERR_FILENO);
        flag_free();
        return 1;
    }
    n2t_picker *p = n2t_picker_create(prompt);
    int rc = p ? read_items(p, path) : -ENOMEM;
    if (!rc) {
        n2t_client *c = n2t_client_connect_uri(uri, NULL);
        if (!c)
            rc = -errno;
        else {
            n2t_draw_builder b;
            rc = n2t_sandbox_no_fs();
            if (!rc) rc = n2t_draw_builder_init(&b);
            if (!rc) {
                rc = run(c, p, (uint32_t)id, prompt, topic, echo != NULL, &b);
                n2t_draw_builder_free(&b);
            }
            n2t_client_destroy(c);
        }
    }
    if (rc) {
        n2t_log_msg(N2T_LOG_ERROR, "%s (%d)", strerror(-rc), rc);
        fprintf(stderr, "n2t-picker: %s\n", strerror(-rc));
    }
    n2t_picker_destroy(p);
    flag_free();
    return rc != 0;
}
