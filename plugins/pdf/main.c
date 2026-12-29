#define _GNU_SOURCE
#include "n2t_sandbox.h"
#include "n2t_keys.h"
#include "flag.h"
#include "n2t_client.h"
#include "n2t_prompt.h"
#include "pdf_core.h"
#include <errno.h>
#include <fcntl.h>
#include <float.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "n2t_stat_internal.h"
#include <unistd.h>

#define WATCH_POLL_MS 100
#define WATCH_SETTLE_MS 150

typedef struct {
    n2t_prompt prompt;
    const char *error;
    n2t_pdf_view view;
    n2t_client *client;
    const char *path;
    char *title;
    uint32_t session, surface, max_payload_len;
    uint16_t compression;
    uint64_t sequence;
    n2t_transport *updates;
    pid_t watcher;
    bool watch, dragging, quit;
    double x, y;
} viewer;

static void key(viewer *a, uint32_t usage)
{
    n2t_pdf_view *v = &a->view;
    n2t_command action = n2t_lookup(viewer_keys, usage & 0xffff);
    if (!action) action = n2t_lookup(pdf_keys, usage & 0xffff);
    switch (action) {
    case CMD_QUIT:
        a->quit = true;
        break;
    case CMD_LEFT:
        n2t_pdf_scroll(v, -40, 0);
        break;
    case CMD_DOWN:
        n2t_pdf_scroll(v, 0, 40);
        break;
    case CMD_UP:
        n2t_pdf_scroll(v, 0, -40);
        break;
    case CMD_RIGHT:
        n2t_pdf_scroll(v, 40, 0);
        break;
    case CMD_PAGE_UP:
        n2t_pdf_scroll(v, 0, -0.9 * v->height);
        break;
    case CMD_PAGE_DOWN:
        n2t_pdf_scroll(v, 0, 0.9 * v->height);
        break;
    case CMD_FIRST:
        n2t_pdf_scroll(v, 0, -DBL_MAX);
        break;
    case CMD_LAST:
        n2t_pdf_scroll(v, 0, DBL_MAX);
        break;
    case CMD_IN:
        n2t_pdf_zoom(v, 1.25);
        break;
    case CMD_OUT:
        n2t_pdf_zoom(v, 0.8);
        break;
    case CMD_RESET:
        n2t_pdf_reset(v);
        break;
    case CMD_FIT:
        n2t_pdf_fit(v);
        break;
    default: break;
    }
}

static void pointer(viewer *a, const n2t_pointer_event *m)
{
    if (m->action == N2T_POINTER_ACTION_LEAVE ||
        (m->action == N2T_POINTER_ACTION_RELEASE && m->button == 1))
        a->dragging = false;
    if (!isfinite(m->x) || !isfinite(m->y))
        return;
    if (m->action == N2T_POINTER_ACTION_PRESS && m->button == 1)
        a->dragging = true;
    if (a->dragging && m->action == N2T_POINTER_ACTION_MOVE)
        n2t_pdf_scroll(&a->view, a->x - m->x, a->y - m->y);
    a->x = m->x;
    a->y = m->y;
}

static int title(viewer *a)
{
    const char *name = a->title ? a->title : "Open PDF";
    /* A long filename must not prevent rendering at small payload limits. */
    if (strlen(name) > a->max_payload_len - 4)
        return 0;
    return n2t_client_surface_title(a->client, a->surface, name);
}

static bool same_file(const struct stat *a, const struct stat *b)
{
    return a->st_dev == b->st_dev && a->st_ino == b->st_ino && a->st_size == b->st_size &&
           a->st_mtim.tv_sec == b->st_mtim.tv_sec && a->st_mtim.tv_nsec == b->st_mtim.tv_nsec &&
           a->st_ctim.tv_sec == b->st_ctim.tv_sec && a->st_ctim.tv_nsec == b->st_ctim.tv_nsec;
}

int n2t_pdf_open_fd(n2t_pdf_view *v, int fd, gsize length, GError **error);

static int open_pdf(viewer *a, int fd)
{
    struct stat st;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || (uint64_t)st.st_size > G_MAXSIZE)
        return -EINVAL;
    GError *error = NULL;
    int rc = n2t_pdf_open_fd(&a->view, fd, st.st_size, &error);
    if (rc)
        fprintf(stderr, "Cannot load PDF (%d)\n", rc);
    g_clear_error(&error);
    return rc;
}

/* The renderer can only acknowledge a reload. It never supplies a pathname. */
static void watch_file(n2t_transport *channel, const char *path, struct stat stamp)
{
    struct pollfd peer = {n2t_transport_get_fd(channel), POLLIN, 0};
    while (poll(&peer, 1, WATCH_POLL_MS) == 0) {
        struct stat candidate, opened;
        if (stat(path, &candidate) || !S_ISREG(candidate.st_mode) || same_file(&stamp, &candidate))
            continue;
        if (poll(&peer, 1, WATCH_SETTLE_MS))
            break;
        int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW);
        if (fd < 0)
            continue;
        if (fstat(fd, &opened) || !same_file(&candidate, &opened)) {
            close(fd);
            continue;
        }
        int rc = n2t_transport_send_fd(channel, fd);
        close(fd);
        char done;
        if (rc != 1 || poll(&peer, 1, -1) != 1 ||
            n2t_transport_read(channel, &done, 1) != 1)
            break;
        stamp = opened;
    }
}

static void close_client_fds(viewer *a)
{
    if (!a->client)
        return;
    int input = n2t_client_fd(a->client), output = n2t_client_write_fd(a->client);
    close(input);
    if (output != input)
        close(output);
}

static int start_watcher(viewer *a, const char *path, int fd, struct stat stamp)
{
    n2t_transport *child;
    int rc = n2t_transport_socketpair(&a->updates, &child);
    if (rc)
        return rc;
    a->watcher = fork();
    if (!a->watcher) {
        n2t_transport_destroy(a->updates);
        close(fd);
        close_client_fds(a);
        if (n2t_sandbox_prompt())
            _exit(1);
        watch_file(child, path, stamp);
        _exit(0);
    }
    rc = a->watcher < 0 ? -errno : 0;
    n2t_transport_destroy(child);
    return rc;
}

static void stop_watcher(viewer *a)
{
    n2t_transport_destroy(a->updates);
    if (a->watcher > 0)
        while (waitpid(a->watcher, NULL, 0) < 0 && errno == EINTR) {}
}

/* Probe in a child because the final sandbox cannot reopen the prompt. */
static int probe_pdf(viewer *a, int fd, gsize length)
{
    pid_t pid = fork();
    if (pid < 0)
        return -errno;
    if (!pid) {
        close_client_fds(a);
        _exit(n2t_sandbox_no_fs() || n2t_pdf_open_fd(&a->view, fd, length, NULL));
    }
    int status;
    while (waitpid(pid, &status, 0) < 0)
        if (errno != EINTR)
            return -errno;
    if (!WIFEXITED(status) || WEXITSTATUS(status))
        return -EINVAL;
    return lseek(fd, 0, SEEK_SET) < 0 ? -errno : 0;
}

static int load_file(viewer *a, const char *path)
{
    struct stat stamp;
    g_autofree char *resolved = a->watch ? realpath(path, NULL) : NULL;
    if (a->watch && !resolved)
        return -errno;
    int fd = open(resolved ? resolved : path, O_RDONLY | O_NONBLOCK | O_CLOEXEC |
                                             (resolved ? O_NOFOLLOW : 0));
    if (fd < 0)
        return -errno;
    if (fstat(fd, &stamp) || !S_ISREG(stamp.st_mode) || (uint64_t)stamp.st_size > G_MAXSIZE) {
        close(fd);
        return -EINVAL;
    }
    if (path == a->prompt.value) {
        int rc = probe_pdf(a, fd, stamp.st_size);
        if (rc) {
            close(fd);
            return rc;
        }
    }
    a->path = path;
    int rc = a->watch ? start_watcher(a, resolved, fd, stamp) : 0;
    if (!rc)
        rc = n2t_sandbox_no_fs();
    if (!rc)
        rc = open_pdf(a, fd);
    close(fd);
    if (!rc)
        a->title = g_filename_display_basename(path);
    return rc;
}

static int check_file(viewer *a)
{
    int fd;
    int rc = n2t_transport_recv_fd(a->updates, &fd);
    if (rc != 1)
        return rc == -EAGAIN ? 0 : -EIO;
    open_pdf(a, fd);
    close(fd);
    return n2t_transport_write(a->updates, "x", 1) == 1 ? 0 : -EIO;
}

static int create(viewer *a)
{
    return n2t_client_surface_create(a->client, a->session, a->view.width, a->view.height, 1);
}

static int draw_prompt(viewer *a)
{
    n2t_draw_builder draw;
    int rc = n2t_draw_builder_init(&draw);
    /* An empty list clears the retained prompt on the first raster frame. */
    if (!rc && !a->path) {
        rc = n2t_prompt_draw(&a->prompt, &draw, a->view.width, a->view.height,
                             "PDF path", a->error);
        if (!rc && draw.buf.len > a->max_payload_len)
            rc = n2t_prompt_draw(&a->prompt, &draw, a->view.width, a->view.height,
                                 NULL, a->error ? "Open failed" : "Enter to open");
        if (!rc && draw.buf.len > a->max_payload_len)
            n2t_draw_builder_reset(&draw);
    }
    if (!rc)
        rc = n2t_client_send_draw_list(a->client, a->surface, &draw);
    n2t_draw_builder_free(&draw);
    return rc;
}

static int prompt_event(viewer *a, n2t_header h, const uint8_t *p, size_t len)
{
    int rc = n2t_prompt_event(&a->prompt, h, p, len);
    if (rc <= 0)
        return rc;
    if (rc == N2T_PROMPT_CANCEL) {
        a->quit = true;
        return 0;
    }
    a->view.dirty = true;
    a->error = NULL;
    if (rc != N2T_PROMPT_SUBMIT)
        return 0;
    rc = load_file(a, a->prompt.value);
    if (rc && !a->path) {
        a->error = "Cannot open PDF. Check the path and file format.";
        return 0;
    }
    if (!rc)
        rc = draw_prompt(a);
    return rc ? rc : title(a);
}

#define DECODE(type)                                                                               \
    n2t_##type m;                                                                                  \
    if (n2t_decode_##type(&m, p, len) != (int)len)                                                  \
        return -EPROTO

static int event(viewer *a, n2t_header h, const uint8_t *p, size_t len)
{
    if (h.opcode == N2T_OP_ERROR) {
        DECODE(error);
        fprintf(stderr, "server rejected %s (%d)\n", n2t_opcode_name(m.failed_opcode), m.code);
        return -EPROTO;
    }
    if (!a->session && h.opcode == N2T_OP_SESSION_CREATE) {
        DECODE(session_create);
        if (!m.session_id)
            return -EPROTO;
        a->session = m.session_id;
        return create(a);
    }
    if (!a->surface && h.opcode == N2T_OP_SURFACE_CREATE && h.target_id == a->session) {
        DECODE(surface_create);
        if (!m.surface_id)
            return -EPROTO;
        a->surface = m.surface_id;
        int rc = n2t_pdf_resize(&a->view, m.width, m.height);
        return rc ? rc : title(a);
    }
    if (!a->surface || h.target_id != a->surface)
        return 0;
    if (!a->path && h.opcode != N2T_OP_RESIZE_EVENT && h.opcode != N2T_OP_SURFACE_CONFIGURE &&
        h.opcode != N2T_OP_SURFACE_DESTROY)
        return prompt_event(a, h, p, len);
    switch (h.opcode) {
    case N2T_OP_KEY_EVENT: {
        DECODE(key_event);
        if (m.action != N2T_KEY_ACTION_RELEASE)
            key(a, m.hid_usage);
        break;
    }
    case N2T_OP_POINTER_EVENT: {
        DECODE(pointer_event);
        pointer(a, &m);
        break;
    }
    case N2T_OP_SCROLL_EVENT: {
        DECODE(scroll_event);
        if (!isfinite(m.dx) || !isfinite(m.dy))
            break;
        if (m.modifiers & N2T_MODIFIER_CTRL)
            n2t_pdf_zoom(&a->view, pow(1.15, fmax(-40, fmin(40, m.dy))));
        else
            n2t_pdf_scroll(&a->view, -40.0 * m.dx, -40.0 * m.dy);
        break;
    }
    case N2T_OP_RESIZE_EVENT: {
        DECODE(resize_event);
        return n2t_pdf_resize(&a->view, m.width, m.height);
    }
    case N2T_OP_SURFACE_CONFIGURE: {
        DECODE(surface_configure);
        return n2t_pdf_resize(&a->view, m.width, m.height);
    }
    case N2T_OP_SURFACE_DESTROY:
        a->surface = 0;
        a->quit = true;
        break;
    }
    return 0;
}

typedef struct {
    viewer *app;
    size_t queued;
} submission;

static int send_tile(void *ctx, const n2t_raster_tile *tile)
{
    submission *s = ctx;
    viewer *a = s->app;
    /* Bound the SDK transmit queue even with incompressible pixels. */
    if (s->queued >= 8u * 1024 * 1024) {
        int rc = n2t_client_flush(a->client, 10000);
        if (rc)
            return rc;
        s->queued = 0;
    }
    s->queued += tile->pixels.len + 64;
    return n2t_client_send_raster_tile(a->client, a->surface, tile, a->compression);
}

static int present(viewer *a)
{
    if (!a->path) {
        if (!a->view.dirty)
            return 0;
        int rc = draw_prompt(a);
        if (rc)
            return rc;
        a->view.dirty = false;
    } else {
        submission s = {a, 0};
        int count = n2t_pdf_render(&a->view, a->max_payload_len, send_tile, &s);
        if (count <= 0)
            return count;
    }
    int rc = n2t_client_frame_commit(a->client, a->surface, ++a->sequence);
    return rc ? rc : n2t_client_flush(a->client, 10000);
}

static int run(viewer *a)
{
    n2t_client *c = a->client;
    uint64_t codec = a->compression == N2T_FLAG_COMPRESSED_LZ4    ? N2T_CAP_LZ4
                     : a->compression == N2T_FLAG_COMPRESSED_ZSTD ? N2T_CAP_ZSTD
                                                                  : 0;
    uint64_t required = N2T_CAP_RASTER_TILE | (a->path ? 0 : N2T_CAP_DRAW_LIST);
    int rc = a->path ? 0 : n2t_sandbox_prompt();
    if (!rc)
        rc = n2t_client_handshake(c, N2T_CLIENT_ROLE_PLUGIN, required | codec, "n2t-pdf");
    if (rc)
        return rc;
    const n2t_client_info *info = n2t_client_get_info(c);
    uint64_t caps = info->caps;
    if ((caps & required) != required)
        return -ENOTSUP;
    a->max_payload_len = info->max_payload_len;
    if (a->max_payload_len < N2T_PDF_TILE_OVERHEAD + 4)
        return -EMSGSIZE;
    if (!(caps & codec))
        a->compression = 0;
    if (a->session) {
        rc = n2t_client_session_attach(c, a->session, false);
        if (!rc)
            rc = create(a);
    } else
        rc = n2t_client_session_create(c, "n2t-pdf");
    if (rc)
        return rc;
    while (!a->quit) {
        rc = n2t_client_step(c, a->updates ? WATCH_POLL_MS : -1);
        if (rc == -ECONNRESET && a->surface)
            return 0;
        if (rc < 0)
            return rc;
        n2t_header h;
        const uint8_t *p;
        size_t len;
        int fd;
        while (!a->quit && (rc = n2t_client_poll_frame(c, &h, &p, &len, &fd)) > 0) {
            if (fd >= 0)
                close(fd);
            rc = event(a, h, p, len);
            if (rc)
                return rc;
        }
        if (rc < 0)
            return rc;
        if (a->updates && !a->quit && (rc = check_file(a)))
            return rc;
        if (a->surface && !a->quit) {
            rc = present(a);
            if (rc)
                return rc;
        }
    }
    if (!a->surface)
        return 0;
    rc = n2t_client_surface_destroy(c, a->surface);
    return rc ? rc : n2t_client_flush(c, 1000);
}

static uint32_t positive(const char *s)
{
    if (!s || *s < '0' || *s > '9')
        return 0;
    char *end;
    errno = 0;
    unsigned long n = strtoul(s, &end, 10);
    return errno || *end || n > UINT32_MAX ? 0 : (uint32_t)n;
}

int main(int argc, char **argv)
{
    const char *uri, *session, *file, *codec, *no_watch, *width, *height;
    flag_program(.help = "View PDF (or --file PDF), or enter a path. Wheel, drag, hjkl/arrows "
                         "or PgUp/PgDn scroll, +/- or Ctrl+wheel zoom, f fits, 0 resets zoom, q/Esc quits.");
    flag_add(&uri, "--connect", .nargs = 1, .help = "Server URI (defaults to local socket)");
    flag_add(&session, "--session", .nargs = 1, .help = "Session ID (default creates one)");
    flag_add(&file, "--file", .nargs = 1, .help = "PDF path");
    flag_add(&codec, "--compress", .nargs = 1, .defaults = "lz4", .help = "raw, lz4 or zstd");
    flag_add(&no_watch, "--no-watch", .help = "Disable live reload");
    flag_add(&width, "--width", .nargs = 1, .defaults = "960", .help = "Viewport width");
    flag_add(&height, "--height", .nargs = 1, .defaults = "640", .help = "Viewport height");
    viewer a = {0};
    int rc = -EINVAL;
    if (flag_parse(&argc, &argv))
        goto usage;
    uint32_t w = positive(width), h = positive(height);
    a.session = positive(session);
    if (!w || !h || (session && !a.session) || argc > (file ? 1 : 2))
        goto usage;
    if (argc == 2)
        file = argv[1];
    if (!strcmp(codec, "lz4"))
        a.compression = N2T_FLAG_COMPRESSED_LZ4;
    else if (!strcmp(codec, "zstd"))
        a.compression = N2T_FLAG_COMPRESSED_ZSTD;
    else if (strcmp(codec, "raw"))
        goto usage;
    a.watch = !no_watch;
    rc = n2t_pdf_resize(&a.view, w, h);
    if (rc) {
        fprintf(stderr, "Cannot allocate %ux%u viewport (%s)\n", w, h, strerror(-rc));
        goto done;
    }
    signal(SIGPIPE, SIG_IGN);
    a.client = uri ? n2t_client_connect_uri(uri, NULL) : n2t_client_connect_unix(NULL);
    rc = a.client ? 0 : -errno;
    if (!rc && file)
        rc = load_file(&a, file);
    if (!rc)
        rc = run(&a);
    stop_watcher(&a);
    if (rc)
        fprintf(stderr, "n2t-pdf failed (%s)\n", strerror(-rc));
    if (a.client)
        n2t_client_destroy(a.client);
    g_free(a.title);
    goto done;
usage:
    flag_show_help(STDERR_FILENO);
done:
    n2t_pdf_free(&a.view);
    flag_free();
    return rc != 0;
}
