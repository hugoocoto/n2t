#include "term_input.h"
#include "n2t_log.h"
#include "n2t_grid.h"
#include "n2t_paste.h"
#include "n2t_platform.h"
#include "n2t_io_internal.h"
#include "term_output.h"
#include "flag.h"
#include <errno.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

typedef struct {
    n2t_client *client;
    uint32_t session, surface;
    n2t_term *term;
    n2t_term_frame frame;
    bool done, title_pending, process_titles, command, publish_cwd;
} app;

static int receive(app *a, int timeout, n2t_header *h, const uint8_t **p, size_t *n)
{
    n2t_client *c = a->client;
    int rc = n2t_client_step(c, timeout);
    if (rc <= 0) return rc;
    int fd;
    rc = n2t_client_poll_frame(c, h, p, n, &fd);
    if (fd >= 0) close(fd);
    if (rc != 1 || fd >= 0) return -EPROTO;
    if (h->opcode == N2T_OP_ERROR) {
        n2t_error e;
        if (n2t_decode_error(&e, *p, *n) != (int)*n) return -EPROTO;
        /* A later copy may have a different focused viewer. */
        if (a->term && !h->target_id && e.failed_opcode == N2T_OP_CLIPBOARD_SET &&
            e.code == -EACCES)
            return 1;
        fprintf(stderr, "n2t-term: %s (%d)\n", n2t_opcode_name(e.failed_opcode), e.code);
        return -EPROTO;
    }
    return 1;
}

static int expect(app *a, uint16_t op, const uint8_t **p, size_t *n)
{
    n2t_header h;
    do {
        int rc = receive(a, 10000, &h, p, n);
        if (rc <= 0) return rc ? rc : -ETIMEDOUT;
    } while (h.opcode != op);
    return 0;
}

static bool parse_number(const char *s, uint32_t *out)
{
    if (!s || !*s || strspn(s, "0123456789") != strlen(s)) return false;
    char *end;
    errno = 0;
    unsigned long v = strtoul(s, &end, 10);
    if (errno || *end || v > UINT32_MAX) return false;
    *out = (uint32_t)v;
    return true;
}

static uint32_t number(const char *s)
{
    uint32_t value;
    return parse_number(s, &value) ? value : 0;
}

static int setup(app *a, const char *name, uint32_t w, uint32_t h)
{
    n2t_client *c = a->client;
    int rc = n2t_client_handshake(c, N2T_CLIENT_ROLE_PLUGIN,
                                  N2T_CAP_DRAW_LIST | N2T_CAP_RASTER_TILE | N2T_CAP_LZ4 |
                                      N2T_CAP_PUBSUB | N2T_CAP_INPUT_CONTEXT |
                                      N2T_CAP_SHARING | N2T_CAP_TERM_AUTOMATION,
                                  "n2t-term");
    if (rc) return rc;
    const uint8_t *p;
    size_t n;
    a->session = number(name);
    if (name && !a->session) {
        rc = n2t_client_session_list(c);
        if (!rc) rc = expect(a, N2T_OP_SESSION_LIST_REPLY, &p, &n);
        if (rc) return rc;
        n2t_session_list_reply list;
        if (n2t_decode_session_list_reply(&list, p, n) != (int)n) return -EPROTO;
        n2t_bytes data = list.sessions;
        while (data.len) {
            n2t_session_info info;
            int k = n2t_decode_session_info(&info, data.data, data.len);
            if (k <= 0) return -EPROTO;
            if (info.name.len == strlen(name) && !memcmp(info.name.data, name, info.name.len)) {
                a->session = info.session_id;
                break;
            }
            data.data += k;
            data.len -= k;
        }
    }
    if (a->session) {
        rc = n2t_client_session_attach(c, a->session, false);
    } else {
        rc = n2t_client_session_create(c, name ? name : "n2t-term");
        if (!rc) rc = expect(a, N2T_OP_SESSION_CREATE, &p, &n);
        if (rc) return rc;
        n2t_session_create s;
        if (n2t_decode_session_create(&s, p, n) != (int)n || !s.session_id) return -EPROTO;
        a->session = s.session_id;
    }
    if (!rc) rc = n2t_client_surface_create(c, a->session, w, h, 1);
    if (!rc) rc = expect(a, N2T_OP_SURFACE_CREATE, &p, &n);
    if (rc) return rc;
    n2t_surface_create surface;
    if (n2t_decode_surface_create(&surface, p, n) != (int)n || !surface.surface_id)
        return -EPROTO;
    a->surface = surface.surface_id;
    /* A transient lookup failure must not switch process labels to OSC titles. */
    char name_buf[33];
    a->process_titles = n2t_plat_process_name(getpid(), name_buf, sizeof name_buf) != -ENOTSUP;
    return a->process_titles ? 0 : n2t_client_surface_title(c, a->surface, "n2t-term");
}

#define DECODE(type, var) \
    n2t_##type var; \
    if (n2t_decode_##type(&var, p, n) != (int)n) return -EPROTO

static int clipboard_set(app *a, n2t_bytes data)
{
    static const char mime[] = "text/plain;charset=utf-8";
    if (!(n2t_client_get_info(a->client)->caps & N2T_CAP_SHARING) ||
        (uint64_t)data.len + 8 + sizeof mime - 1 > n2t_client_get_info(a->client)->max_payload_len ||
        !n2t_paste_valid((const char *)data.data, data.len)) return 0;
    return n2t_client_clipboard_set(a->client, a->surface, mime, data);
}

static int dispatch(app *a, uint16_t op, const uint8_t *p, size_t n)
{
    n2t_term *t = a->term;
    int rc = 0;
    switch (op) {
    case N2T_OP_TERM_CAPTURE_REQUEST: {
        DECODE(term_capture_request, q);
        const n2t_client_info *info = n2t_client_get_info(a->client);
        if (!(info->caps & N2T_CAP_TERM_AUTOMATION) || !q.client_id || !q.request_id ||
            q.lines > N2T_CAPTURE_LINES || q.scrollback > 1 || info->max_payload_len <= 12)
            return -EPROTO;
        size_t limit = info->max_payload_len - 12;
        n2t_buf text;
        n2t_buf_init(&text, limit < N2T_CAPTURE_BYTES ? limit : N2T_CAPTURE_BYTES);
        rc = n2t_term_capture(t, q.lines, q.scrollback, &text);
        if (!rc) {
            n2t_term_capture_reply reply = {q.client_id, q.request_id,
                                             {(const char *)text.data, text.len}};
            rc = n2t_client_term_capture_reply(a->client, a->surface, &reply);
        }
        n2t_buf_free(&text);
        return rc;
    }
    case N2T_OP_INPUT_SOURCE:
    case N2T_OP_KEY_EVENT:
    case N2T_OP_TEXT_EDITING:
    case N2T_OP_TEXT_INPUT:
        rc = n2t_term_dispatch_keyboard(t, op, p, n);
        a->frame.dirty |= n2t_term_needs_redraw(t);
        break;
    case N2T_OP_POINTER_EVENT: {
        DECODE(pointer_event, e);
        rc = n2t_term_dispatch_pointer(t, &e, &a->frame.dirty);
        break;
    }
    case N2T_OP_SCROLL_EVENT: {
        DECODE(scroll_event, e);
        return n2t_term_dispatch_scroll(t, &e, &a->frame.dirty);
    }
    case N2T_OP_RESIZE_EVENT: {
        DECODE(resize_event, e);
        a->frame.dirty = true;
        return n2t_term_handle_resize(t, e.width, e.height);
    }
    case N2T_OP_SURFACE_CONFIGURE: {
        DECODE(surface_configure, e);
        a->frame.dirty = true;
        return n2t_term_handle_resize(t, e.width, e.height);
    }
    case N2T_OP_FOCUS_EVENT: {
        DECODE(focus_event, e);
        return n2t_term_dispatch_focus(t, e.focused, &a->frame.dirty);
    }
    case N2T_OP_CLIPBOARD_DATA:
        /* This producer never issues CLIPBOARD_GET. */
        return 0;
    case N2T_OP_SURFACE_DETACH:
    case N2T_OP_SURFACE_ATTACH:
        n2t_term_cancel_input(t);
        a->frame.force = true;
        break;
    case N2T_OP_SURFACE_DESTROY:
        a->done = true;
        break;
    }
    if (rc) return rc;
    n2t_bytes selection = n2t_term_take_selection(t);
    return selection.len ? clipboard_set(a, selection) : 0;
}

static int output(app *a)
{
    bool dirty, title, cwd;
    n2t_bytes clip;
    int rc = n2t_term_poll_pty(a->term, &dirty, &title, &cwd, &clip);
    if (rc < 0) return rc;
    a->done = rc == 1;
    a->frame.dirty |= dirty;
    if (!a->process_titles) a->title_pending |= title;
    rc = clip.data ? clipboard_set(a, clip) : 0;
    free((void *)clip.data);
    uint64_t caps = n2t_client_get_info(a->client)->caps;
    if (!rc && cwd && a->publish_cwd && (caps & N2T_CAP_PUBSUB) && !(caps & N2T_CAP_TERM_AUTOMATION)) {
        const char *path = n2t_term_cwd(a->term);
        n2t_bytes data = {(const uint8_t *)path, (uint32_t)strlen(path)};
        rc = n2t_client_event_publish(a->client, a->session, "cwd.changed", data);
    }
    return rc;
}

static int run(app *a)
{
    n2t_client *c = a->client;
    a->frame.force = true;
    const char *path = getenv("N2T_LIVE_CONFIG");
    struct stat last = {0};
    int64_t next_check = path || a->process_titles ? 0 : -1;
    bool closed = false;
    uint8_t published = N2T_ACTIVITY_IDLE;
    char label[33] = "";
    for (;;) {
        int rc;
        unsigned received = 0;
        while (!a->done && received < N2T_TERM_INPUT_BATCH &&
               !n2t_term_input_paused(a->term)) {
            n2t_header h;
            const uint8_t *p;
            size_t n;
            rc = receive(a, 0, &h, &p, &n);
            if (rc < 0) return rc;
            if (!rc) break;
            received++;
            if (h.opcode == N2T_OP_EVENT_PUBLISH && h.target_id == a->session) {
                DECODE(event_publish, event);
                if (n2t_term_acknowledge(a->term, event)) published = UINT8_MAX;
                continue;
            }
            if (h.target_id == a->surface && (rc = dispatch(a, h.opcode, p, n))) return rc;
        }
        int64_t now = now_ms();
        if (!a->done && !closed && !n2t_term_input_paused(a->term)) {
            rc = n2t_term_repeat(a->term, now, received == N2T_TERM_INPUT_BATCH);
            if (rc) return rc;
            a->frame.dirty |= n2t_term_needs_redraw(a->term);
        }
        /* When the PTY falls behind, leave incoming frames in the client
         * or transport. Keep sending output without stepping the reader. */
        bool paused = n2t_term_input_paused(a->term);
        if (paused && !a->done && n2t_client_want_write(c)) {
            rc = n2t_client_flush(c, 0);
            if (rc && rc != -EAGAIN) return rc;
        }
        bool retry = !paused && received == N2T_TERM_INPUT_BATCH;
        if (next_check >= 0 && now >= next_check) {
            n2t_live_config cfg;
            if (n2t_live_read(path, &last, &cfg)) {
                n2t_theme theme = n2t_theme_parse(cfg.theme);
                n2t_term_set_theme(a->term, &theme, cfg.selection, cfg.term_colors);
                a->frame.force = true;
            }
            char name[sizeof label];
            if (a->process_titles && n2t_term_tab_label(a->term, name, sizeof name) &&
                strcmp(name, label)) {
                strcpy(label, name);
                a->title_pending = true;
            }
            next_check = now + 250;
        }
        const char *title = a->process_titles ? label : n2t_term_title(a->term);
        uint8_t activity = n2t_term_activity(a->term);
        if (activity != published && (n2t_client_get_info(c)->caps & N2T_CAP_PUBSUB) &&
            (a->done || !n2t_client_want_write(c))) {
            rc = n2t_client_event_publish(c, a->session, N2T_ACTIVITY_TOPIC,
                                          (n2t_bytes){&activity, 1});
            if (rc) return rc;
            published = activity;
        }
        rc = n2t_term_queue_title(c, a->surface, title, &a->title_pending, a->done);
        if (rc) return rc;
        if (a->done && n2t_client_want_write(c) && (rc = n2t_client_flush(c, 10000)))
            return rc;
        if (!a->done && (rc = n2t_term_autoscroll(a->term, now, &a->frame.dirty))) return rc;
        rc = n2t_term_submit_frame(c, a->surface, a->term, &a->frame, now, retry, a->done);
        if (rc) return rc;
        if (a->done) {
            n2t_term_exit status;
            if (!(n2t_client_get_info(c)->caps & N2T_CAP_TERM_AUTOMATION) ||
                !n2t_term_status(a->term, &status))
                return n2t_client_flush(c, 10000);
            rc = n2t_client_term_exit(c, a->surface, &status);
            if (rc) return rc;
            const uint8_t *p;
            size_t n;
            return expect(a, N2T_OP_TERM_EXIT, &p, &n);
        }
        struct pollfd fds[] = {
            {n2t_client_fd(c), paused ? 0 : POLLIN, 0},
            {n2t_client_want_write(c) ? n2t_client_write_fd(c) : -1, POLLOUT, 0},
            {closed ? -1 : n2t_term_fd(a->term),
             POLLIN | (n2t_term_want_write(a->term) ? POLLOUT : 0), 0},
            {n2t_term_exit_fd(a->term), POLLIN, 0},
        };
        /* Service ready PTYs even during continuous input. A full batch
         * can leave more messages in the client without fd readiness. */
        int64_t wake = next_check;
        if (fds[3].fd < 0 && (wake < 0 || wake > now + 100)) wake = now + 100;
        int64_t drag = n2t_term_drag_deadline(a->term);
        if (drag && (wake < 0 || drag < wake)) wake = drag;
        int64_t repeat = n2t_term_repeat_deadline(a->term);
        if (!paused && !closed && repeat && (wake < 0 || repeat < wake)) wake = repeat;
        int64_t blink = a->frame.blink_deadline;
        if (!a->frame.dirty && blink && (wake < 0 || blink < wake)) wake = blink;
        int64_t sync_deadline = a->frame.sync_deadline;
        if (sync_deadline > now && (wake < 0 || sync_deadline < wake)) wake = sync_deadline;
        rc = poll(fds, sizeof fds / sizeof *fds, retry ? 0 : remaining(wake));
        if (rc < 0 && errno == EINTR) continue;
        if (rc < 0) return -errno;
        if (paused && (fds[0].revents & (POLLERR | POLLHUP | POLLNVAL)))
            return -ECONNRESET;
        /* A background job can keep the slave open after the shell exits.
         * Drain final output even if only the process descriptor woke us. */
        bool exited = fds[3].fd < 0 ? !n2t_term_alive(a->term)
                                    : (fds[3].revents & (POLLIN | POLLHUP));
        if ((fds[2].revents || exited) && (rc = output(a))) return rc;
        /* PTY EOF can precede waitpid readiness, or the child can close its terminal and keep running. */
        if (a->done && !exited) {
            if (a->command) {
                closed = true;
                a->done = false;
            } else poll(&fds[3], 1, 100);
        }
        if (exited) a->done = true;
    }
}

int main(int argc, char **argv)
{
    const char *uri, *session, *cwd, *shell, *width, *height, *cw, *ch, *lines;
    const char *publish_cwd = NULL, *selection = NULL, *copy = NULL, *no_copy = NULL;
    flag_program(.help = "Run a persistent n2t terminal.");
    flag_add(&uri, "--connect", .nargs = 1, .defaults = "unix://", .help = "Server URI");
    flag_add(&session, "--session", .nargs = 1, .help = "Session name or existing ID");
    flag_add(&cwd, "--cwd", .nargs = 1, .help = "Initial working directory");
    flag_add(&publish_cwd, "--publish-cwd",
             .help = "Share paths with every subscriber, including spectators, in a trusted session");
    flag_add(&shell, "--shell", .nargs = 1, .help = "Shell executable");
    flag_add(&width, "--width", .nargs = 1, .defaults = "800", .help = "Width in pixels");
    flag_add(&height, "--height", .nargs = 1, .defaults = "480", .help = "Height in pixels");
    flag_add(&cw, "--cell-w", .nargs = 1, .help = "Cell width in pixels");
    flag_add(&ch, "--cell-h", .nargs = 1, .help = "Cell height in pixels");
    flag_add(&lines, "--scrollback", .nargs = 1, .defaults = "10000", .help = "Scrollback lines");
    flag_add(&selection, "--selection", .nargs = 1, .help = "Selection foreground/background RRGGBB/RRGGBB");
    flag_add(&copy, "--copy-on-select", .help = "Copy selections on release (default)");
    flag_add(&no_copy, "--no-copy-on-select", .help = "Copy only on explicit request");
    char **command = NULL;
    for (int i = 1; i < argc; ++i)
        if (!strcmp(argv[i], "--")) {
            command = argv + i + 1;
            argc = i;
            break;
        }
    if (flag_parse(&argc, &argv)) return 1;
    n2t_log_init("n2t-term");
    n2t_log_crash_init();
    n2t_log_msg(N2T_LOG_INFO, "starting");
    if (copy && no_copy) {
        fprintf(stderr, "n2t-term: --copy-on-select and --no-copy-on-select conflict\n");
        flag_free();
        return 1;
    }
    const char *env = getenv("N2T_TERM_COPY_ON_SELECT");
    bool disabled = no_copy || (!copy && env && (!strcmp(env, "0") || !strcmp(env, "false")));
    if (!selection) selection = getenv("N2T_TERM_SELECTION");
    uint32_t selection_fg, selection_bg;
    if (!n2t_term_parse_selection(selection, &selection_fg, &selection_bg)) {
        n2t_log_msg(N2T_LOG_ERROR, "invalid --selection");
        fprintf(stderr, "n2t-term: --selection must be RRGGBB/RRGGBB\n");
        flag_free();
        return 1;
    }
    uint32_t scrollback;
    if (!parse_number(lines, &scrollback)) {
        n2t_log_msg(N2T_LOG_ERROR, "invalid --scrollback");
        fprintf(stderr, "n2t-term: --scrollback must be a decimal integer from 0 to 4294967295\n");
        flag_free();
        return 1;
    }
    n2t_grid grid = n2t_grid_env();
    uint32_t w = number(width), h = number(height);
    uint32_t x = cw ? number(cw) : (uint32_t)grid.cw;
    uint32_t y = ch ? number(ch) : (uint32_t)grid.ch;
    if ((command && (!*command || !**command || shell)) || argc != 1 || !x || !y || x > UINT16_MAX || y > UINT16_MAX || w < x || h < y ||
        w/x > UINT16_MAX || h/y > UINT16_MAX || (session && !*session)) {
        n2t_log_msg(N2T_LOG_ERROR, "invalid arguments");
        flag_show_help(STDERR_FILENO);
        flag_free();
        return 1;
    }
    if (signal(SIGCHLD, SIG_DFL) == SIG_ERR || signal(SIGPIPE, SIG_IGN) == SIG_ERR) {
        perror("n2t-term: signal");
        flag_free();
        return 1;
    }
    app a = {.client = n2t_client_connect_uri(uri, NULL), .command = command != NULL,
             .publish_cwd = publish_cwd != NULL};
    int rc = a.client ? setup(&a, session, w, h) : -errno;
    const char *report = getenv("N2T_TERM_SURFACE_FD");
    if (!rc && report) {
        uint32_t fd = number(report);
        if (fd <= STDERR_FILENO || fd > INT_MAX)
            rc = -EINVAL;
        else {
            if (send(fd, &a.surface, sizeof a.surface, 0) < 0) rc = -errno;
            close(fd);
        }
        unsetenv("N2T_TERM_SURFACE_FD");
    }
    if (!rc) {
        n2t_term_opts opts = {.cwd = cwd, .shell = command ? *command : shell, .argv = command,
                              .width = w, .height = h,
                              .cell_w = x, .cell_h = y, .scrollback = scrollback, .surface_id = a.surface};
        opts.no_copy_on_select = disabled;
        opts.selection_fg = selection_fg;
        opts.selection_bg = selection_bg;
        a.term = n2t_term_create(&opts);
        if (!a.term) rc = -errno;
    }
    if (!rc) rc = n2t_draw_builder_init(&a.frame.draw);
    if (!rc) rc = run(&a);
    if (rc) {
        n2t_log_msg(N2T_LOG_ERROR, "%s (%d)", strerror(-rc), rc);
        fprintf(stderr, "n2t-term: %s\n", strerror(-rc));
    }
    n2t_draw_builder_free(&a.frame.draw);
    n2t_term_destroy(a.term);
    n2t_client_destroy(a.client);
    flag_free();
    return rc != 0;
}
