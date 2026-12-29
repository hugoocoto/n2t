#define _POSIX_C_SOURCE 200809L
#include <flag.h>
#include "n2t_client.h"
#include "nvim_ui.h"
#include "n2t_grid.h"
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <spawn.h>
#include <sys/wait.h>

extern char **environ;
typedef struct {
    n2t_client *client;
    n2t_nvim_ui *ui;
    n2t_draw_builder draw;
    uint32_t session, surface, width, height, row, col;
    uint16_t cw, ch;
    uint8_t pressed[3], held;
    uint64_t seq;
    bool sync, editor_eof;
    mp_buf in, out;
    char *title;
} app;
static volatile sig_atomic_t stopped;
static void stop(int sig)
{
    (void)sig;
    stopped = 1;
}

static int start_editor(pid_t *pid, char **args, int *rd, int *wr)
{
    if (signal(SIGCHLD, SIG_DFL) == SIG_ERR) return -errno;
    int in[2], out[2];
    if (pipe(in) < 0)
        return -errno;
    if (pipe(out) < 0) {
        int rc = -errno;
        close(in[0]);
        close(in[1]);
        return rc;
    }
    posix_spawn_file_actions_t actions;
    int err = posix_spawn_file_actions_init(&actions);
    if (!err) {
        err = posix_spawn_file_actions_adddup2(&actions, in[0], STDIN_FILENO);
        if (!err)
            err = posix_spawn_file_actions_adddup2(&actions, out[1], STDOUT_FILENO);
        int fds[] = {in[0], in[1], out[0], out[1]};
        for (int i = 0; i < 4 && !err; i++)
            if (fds[i] > 1)
                err = posix_spawn_file_actions_addclose(&actions, fds[i]);
        if (!err) {
            pid_t child;
            err = posix_spawnp(&child, args[0], &actions, NULL, args, environ);
            if (!err)
                *pid = child;
        }
        posix_spawn_file_actions_destroy(&actions);
    }
    close(in[0]);
    close(out[1]);
    if (err) {
        close(in[1]);
        close(out[0]);
        return -err;
    }
    *rd = out[0];
    *wr = in[1];
    if (fcntl(*wr, F_SETFL, O_NONBLOCK) < 0)
        return -errno;
    return 0;
}

static int reap(pid_t pid, bool editor_eof)
{
    int status;
    for (int i = 0;; i++) {
        pid_t p;
        do {
            p = waitpid(pid, &status, i > 40 ? 0 : WNOHANG);
        } while (p < 0 && errno == EINTR);
        if (p == pid)
            break;
        if (p < 0) {
            if (!editor_eof || stopped) return 0;
            perror("waitpid Neovim");
            return 1;
        }
        if (i == 19) kill(pid, SIGTERM);
        if (i == 40) kill(pid, SIGKILL);
        else poll(NULL, 0, 25);
    }
    if (!editor_eof || stopped)
        return 0;
    if (WIFSIGNALED(status))
        fprintf(stderr, "Neovim terminated by signal %d\n", WTERMSIG(status));
    else if (WIFEXITED(status) && WEXITSTATUS(status))
        fprintf(stderr, "Neovim exited with status %d\n", WEXITSTATUS(status));
    else
        return 0;
    return 1;
}

static uint32_t units(uint32_t pixels, uint16_t size) { return pixels < size ? 1 : pixels / size; }
static uint32_t coord(float p, uint16_t size, uint32_t extent)
{
    if (!(p > 0))
        return 0;
    uint32_t count = units(extent, size);
    return p / size >= count ? count - 1 : (uint32_t)(p / size);
}

static void pointer(app *a, n2t_pointer_event e)
{
    const char *names[] = {"move", "left", "middle", "right"};
    a->row = coord(e.y, a->ch, a->height);
    a->col = coord(e.x, a->cw, a->width);
    if (e.action == N2T_POINTER_ACTION_MOVE) {
        unsigned button = a->held ? a->pressed[a->held - 1] : 0;
        n2t_nvim_mouse(&a->out, names[button], button ? "drag" : "", e.modifiers, a->row, a->col);
    } else if (e.button >= 1 && e.button <= 3 &&
               (e.action == N2T_POINTER_ACTION_PRESS || e.action == N2T_POINTER_ACTION_RELEASE)) {
        bool press = e.action == N2T_POINTER_ACTION_PRESS;
        for (unsigned i = 0; i < a->held; i++) {
            if (a->pressed[i] != e.button)
                continue;
            a->held--;
            memmove(a->pressed + i, a->pressed + i + 1, a->held - i);
            break;
        }
        if (press)
            a->pressed[a->held++] = e.button;
        n2t_nvim_mouse(&a->out, names[e.button], press ? "press" : "release", e.modifiers, a->row,
                       a->col);
    }
}

static bool valid_size(const app *a, uint32_t width, uint32_t height)
{
    /* Match the renderer's MAX_CELLS in nvim_ui.c. */
    return width && height && width <= UINT16_MAX && height <= UINT16_MAX &&
           units(width, a->cw) <= 800000 / units(height, a->ch);
}

static int resize(app *a, uint32_t width, uint32_t height)
{
    if (!valid_size(a, width, height)) return -EPROTO;
    a->width = width;
    a->height = height;
    n2t_nvim_resize(&a->out, units(width, a->cw), units(height, a->ch));
    return a->out.error;
}

#define DECODE(type, var) \
    n2t_##type var; \
    if (n2t_decode_##type(&var, p, n) != (int)n) return -EPROTO

static int frame(app *a, n2t_header h, const uint8_t *p, size_t n)
{
    if (h.opcode == N2T_OP_ERROR) {
        DECODE(error, e);
        fprintf(stderr, "server rejected %s (%d)\n", n2t_opcode_name(e.failed_opcode), e.code);
        return -EPROTO;
    }
    if (h.opcode == N2T_OP_SURFACE_CREATE && !a->surface && h.target_id == a->session) {
        DECODE(surface_create, s);
        if (!s.surface_id || !valid_size(a, s.width, s.height))
            return -EPROTO;
        a->surface = s.surface_id;
        a->width = s.width;
        a->height = s.height;
        printf("session=%u surface=%u\n", a->session, a->surface);
        fflush(stdout);
        n2t_nvim_attach(&a->out, units(a->width, a->cw), units(a->height, a->ch));
        return a->out.error;
    }
    if (h.opcode == N2T_OP_EVENT_PUBLISH && a->sync && h.target_id == a->session) {
        DECODE(event_publish, e);
        if (e.topic.len == 11 && !memcmp(e.topic.data, "cwd.changed", 11))
            (void)n2t_nvim_chdir(&a->out, e.payload);
        return a->out.error;
    }
    if (!a->surface || h.target_id != a->surface)
        return 0;
    switch (h.opcode) {
    case N2T_OP_SURFACE_DESTROY:
        if (n)
            return -EPROTO;
        a->surface = 0;
        stopped = 1;
        break;
    case N2T_OP_KEY_EVENT: {
        DECODE(key_event, e);
        char key[32];
        if (n2t_nvim_key_to_vim_notation(&e, key, sizeof key) > 0) {
            n2t_mp_pack_notify(&a->out, "nvim_input", 1);
            mp_str(&a->out, key);
        }
        break;
    }
    case N2T_OP_TEXT_INPUT: {
        DECODE(text_input, t);
        n2t_nvim_text(&a->out, t);
        break;
    }
    case N2T_OP_POINTER_EVENT: {
        DECODE(pointer_event, e);
        pointer(a, e);
        break;
    }
    case N2T_OP_SCROLL_EVENT: {
        DECODE(scroll_event, e);
        if (e.dy)
            n2t_nvim_mouse(&a->out, "wheel", e.dy > 0 ? "up" : "down", e.modifiers, a->row, a->col);
        if (e.dx)
            n2t_nvim_mouse(&a->out, "wheel", e.dx > 0 ? "right" : "left", e.modifiers, a->row,
                           a->col);
        break;
    }
    case N2T_OP_RESIZE_EVENT: {
        DECODE(resize_event, e);
        return resize(a, e.width, e.height);
    }
    case N2T_OP_SURFACE_CONFIGURE: {
        DECODE(surface_configure, e);
        return resize(a, e.width, e.height);
    }
    }
    return a->out.error;
}
#undef DECODE

static int service(app *a)
{
    int rc = n2t_client_step(a->client, 0);
    if (rc < 0)
        return rc;
    n2t_header h;
    const uint8_t *p;
    size_t n;
    int fd;
    while ((rc = n2t_client_poll_frame(a->client, &h, &p, &n, &fd)) > 0) {
        if (fd >= 0)
            close(fd);
        rc = frame(a, h, p, n);
        if (rc < 0 || stopped)
            return rc;
    }
    return rc;
}

static int render(app *a, n2t_mp msg)
{
    n2t_mp copy = msg, type, id, error;
    if (mp_next(&copy, &type) && type.type == MP_UINT && type.u == 1 && mp_next(&copy, &id) &&
        mp_next(&copy, &error) && error.type != MP_NIL) {
        fprintf(stderr, "Neovim rejected UI attachment\n");
        return -EPROTO;
    }
    int rc = n2t_nvim_redraw(a->ui, msg);
    if (rc <= 0)
        return rc;
    const char *title = n2t_nvim_title(a->ui);
    if (!a->title || strcmp(a->title, title)) {
        free(a->title);
        a->title = strdup(title);
        if (!a->title)
            return -ENOMEM;
        rc = n2t_client_surface_title(a->client, a->surface, title);
        if (rc < 0)
            return rc;
    }
    n2t_draw_builder_reset(&a->draw);
    /* A commit replaces the retained list, including on a later attachment. */
    rc = n2t_nvim_build_draw_list(a->ui, &a->draw, true, a->cw, a->ch);
    if (rc <= 0)
        return rc;
    rc = n2t_client_send_draw_list(a->client, a->surface, &a->draw);
    return rc < 0 ? rc : n2t_client_frame_commit(a->client, a->surface, ++a->seq);
}

static void consume(mp_buf *b, size_t n)
{
    if (n) {
        b->len -= n;
        memmove(b->data, b->data + n, b->len);
    }
}

static int run(app *a, int rd, int wr)
{
    while (!stopped) {
        if (a->out.len > 64 * 1024 * 1024 || a->in.len > 64 * 1024 * 1024)
            return -E2BIG;
        struct pollfd fds[] = {
            {n2t_client_fd(a->client), POLLIN, 0},
            {n2t_client_want_write(a->client) ? n2t_client_write_fd(a->client) : -1, POLLOUT, 0},
            {rd, POLLIN, 0},
            {a->out.len ? wr : -1, POLLOUT, 0}};
        int rc = poll(fds, 4, 1000);
        if (rc < 0) {
            if (errno == EINTR)
                continue;
            return -errno;
        }
        if (fds[0].revents || fds[1].revents) {
            rc = service(a);
            if (rc < 0 || stopped)
                return rc;
        }
        if (fds[2].revents) {
            uint8_t buf[65536];
            ssize_t n = read(rd, buf, sizeof buf);
            if (n < 0) {
                if (errno == EINTR)
                    continue;
                return -errno;
            }
            if (!n) {
                a->editor_eof = true;
                return a->seq ? 0 : -EPIPE;
            }
            mp_append(&a->in, buf, (size_t)n);
            if (a->in.error)
                return a->in.error;
            size_t pos = 0;
            while (pos < a->in.len) {
                n2t_mp msg;
                ptrdiff_t used = n2t_mp_decode(a->in.data + pos, a->in.len - pos, &msg);
                if (used < 0)
                    return -EPROTO;
                if (!used)
                    break;
                rc = render(a, msg);
                if (rc < 0)
                    return rc;
                pos += (size_t)used;
            }
            consume(&a->in, pos);
        }
        if (fds[3].revents) {
            ssize_t n = write(wr, a->out.data, a->out.len);
            if (n > 0)
                consume(&a->out, (size_t)n);
            else if (n < 0 && errno != EAGAIN && errno != EINTR)
                return -errno;
        }
    }
    return 0;
}

static uint32_t positive(const char *s, uint32_t limit)
{
    char *end;
    errno = 0;
    unsigned long n = strtoul(s, &end, 10);
    return errno || *end || s[0] == '-' || n > limit ? 0 : (uint32_t)n;
}

int main(int argc, char **argv)
{
    const char *uri, *session, *bin, *cwd, *width, *height, *cw, *ch, *cwd_sync, *no_sync;
    flag_program(.help = "Run Neovim in an n2t surface. Optional trailing files open in Neovim.");
    flag_add(&uri, "--connect", .nargs = 1, .required = 1, .help = "Server URI");
    flag_add(&session, "--session", .nargs = 1, .required = 1, .help = "Session ID");
    flag_add(&bin, "--nvim", .nargs = 1, .defaults = "nvim", .help = "Neovim executable");
    flag_add(&cwd, "--cwd", .nargs = 1, .help = "Initial working directory");
    flag_add(&width, "--width", .nargs = 1, .defaults = "960", .help = "Width in pixels");
    flag_add(&height, "--height", .nargs = 1, .defaults = "640", .help = "Height in pixels");
    flag_add(&cw, "--cell-w", .nargs = 1, .help = "Cell width");
    flag_add(&ch, "--cell-h", .nargs = 1, .help = "Cell height");
    flag_add(&cwd_sync, "--cwd-sync",
             .help = "Follow cwd.changed from all members of a trusted direct session (requires PUBSUB)");
    flag_add(&no_sync, "--no-cwd-sync", .help = "Ignore cwd.changed events");
    if (flag_parse(&argc, &argv)) {
        flag_free();
        return 2;
    }
    n2t_grid grid = n2t_grid_env();
    app a = {.session = positive(session, UINT32_MAX),
             .width = positive(width, 65535),
             .height = positive(height, 65535),
             .cw = (uint16_t)(cw ? positive(cw, 65535) : (unsigned)grid.cw),
             .ch = (uint16_t)(ch ? positive(ch, 65535) : (unsigned)grid.ch)};
    bool sync_requested = cwd_sync && !no_sync;
    int rc = -EINVAL, rd = -1, wr = -1;
    pid_t pid = -1;
    if (!a.session || !a.cw || !a.ch || !valid_size(&a, a.width, a.height))
        goto done;
    if (cwd && chdir(cwd) < 0) {
        rc = -errno;
        goto done;
    }
    a.ui = n2t_nvim_new();
    if (!a.ui) {
        rc = -ENOMEM;
        goto done;
    }
    rc = n2t_draw_builder_init(&a.draw);
    if (rc < 0)
        goto done;
    char **args = calloc((size_t)argc + 3, sizeof *args);
    if (!args) {
        rc = -ENOMEM;
        goto done;
    }
    args[0] = (char *)bin;
    args[1] = "--embed";
    args[2] = "--";
    for (int i = 1; i < argc; i++)
        args[i + 2] = argv[i];
    rc = start_editor(&pid, args, &rd, &wr);
    free(args);
    if (rc < 0)
        goto done;
    signal(SIGPIPE, SIG_IGN);
    signal(SIGINT, stop);
    signal(SIGTERM, stop);
    a.client = n2t_client_connect_uri(uri, NULL);
    if (!a.client) {
        rc = -errno;
        goto done;
    }
    rc = n2t_client_handshake(a.client, N2T_CLIENT_ROLE_PLUGIN,
                              N2T_CAP_DRAW_LIST | (sync_requested ? N2T_CAP_PUBSUB : 0), "n2t-nvim");
    if (!rc)
        rc = n2t_client_session_attach(a.client, a.session, false);
    if (!rc && sync_requested) {
        if (!(n2t_client_get_info(a.client)->caps & N2T_CAP_PUBSUB)) {
            fprintf(stderr, "n2t-nvim: --cwd-sync requires PUBSUB in a direct session\n");
            rc = -ENOTSUP;
        } else {
            rc = n2t_client_event_subscribe(a.client, a.session, "cwd.changed");
            a.sync = !rc;
        }
    }
    if (!rc)
        rc = n2t_client_surface_create(a.client, a.session, a.width, a.height, 1);
    if (!rc)
        rc = run(&a, rd, wr);
done:
    if (wr >= 0)
        close(wr);
    if (rd >= 0)
        close(rd);
    if (pid > 0 && reap(pid, !rc && a.editor_eof))
        rc = 1;
    if (a.client) {
        if (a.surface) {
            n2t_client_surface_destroy(a.client, a.surface);
            n2t_client_flush(a.client, 500);
        }
        n2t_client_destroy(a.client);
    }
    mp_free(&a.in);
    mp_free(&a.out);
    free(a.title);
    n2t_draw_builder_free(&a.draw);
    n2t_nvim_free(a.ui);
    flag_free();
    if (rc < 0)
        fprintf(stderr, "n2t-nvim: %s\n", strerror(-rc));
    return rc != 0;
}
