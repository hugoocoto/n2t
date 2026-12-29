#include "n2t_sandbox.h"
#include "n2t_keys.h"
#include "flag.h"
#include "image_core.h"
#include "n2t_prompt.h"
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

typedef struct {
    n2t_prompt prompt;
    const char *error;
    n2t_image_rgba image;
    n2t_image_view view;
    n2t_image_output out;
    const char *name;
    uint32_t session;
    bool hud, pending, dragging, quit;
    double x, y;
} viewer;

static void key(viewer *a, uint32_t usage)
{
    n2t_image_view *v = &a->view;
    n2t_command action = n2t_lookup(viewer_keys, usage & 0xffff);
    switch (action) {
    case CMD_QUIT:
        a->quit = true;
        return;
    case CMD_LEFT:
        n2t_image_pan(v, -32, 0);
        break;
    case CMD_DOWN:
        n2t_image_pan(v, 0, 32);
        break;
    case CMD_UP:
        n2t_image_pan(v, 0, -32);
        break;
    case CMD_RIGHT:
        n2t_image_pan(v, 32, 0);
        break;
    case CMD_IN:
        n2t_image_zoom(v, 1.25);
        break;
    case CMD_OUT:
        n2t_image_zoom(v, 0.8);
        break;
    case CMD_RESET:
        n2t_image_reset(v);
        break;
    case CMD_FIT:
        n2t_image_fit(v);
        break;
    default:
        return;
    }
    a->pending = true;
}

static int create(viewer *a)
{
    return n2t_client_surface_create(a->out.client, a->session, a->view.frame.width,
                                     a->view.frame.height, 1);
}

static int resize(viewer *a, uint32_t w, uint32_t h)
{
    if (w == a->view.frame.width && h == a->view.frame.height)
        return 0;
    a->pending = true;
    if (!a->name) {
        if (!w || !h || (uint64_t)w * h > 4096u * 4096)
            return -EINVAL;
        a->view.frame.width = w;
        a->view.frame.height = h;
        return 0;
    }
    return n2t_image_resize(&a->view, &a->image, w, h);
}

/* Probe in a child because the final sandbox cannot reopen the prompt. */
static int probe_image(viewer *a, FILE *f)
{
    pid_t pid = fork();
    if (pid < 0)
        return -errno;
    if (!pid) {
        int input = n2t_client_fd(a->out.client), output = n2t_client_write_fd(a->out.client);
        close(input);
        if (output != input)
            close(output);
        _exit(n2t_sandbox_no_fs() || n2t_image_decode(f, &a->image));
    }
    int status;
    while (waitpid(pid, &status, 0) < 0)
        if (errno != EINTR)
            return -errno;
    if (!WIFEXITED(status) || WEXITSTATUS(status))
        return -EINVAL;
    return fseek(f, 0, SEEK_SET) ? -errno : 0;
}

static int open_image(viewer *a, const char *path)
{
    int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0)
        return -errno;
    struct stat st;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode)) {
        close(fd);
        return -EINVAL;
    }
    FILE *f = fdopen(fd, "rb");
    if (!f) {
        int rc = -errno;
        close(fd);
        return rc;
    }
    if (path == a->prompt.value) {
        int rc = probe_image(a, f);
        if (rc) {
            fclose(f);
            return rc;
        }
    }
    const char *slash = strrchr(path, '/');
    a->name = slash ? slash + 1 : path;
    int rc = n2t_sandbox_no_fs();
    if (!rc)
        rc = n2t_image_decode(f, &a->image);
    fclose(f);
    return rc;
}

static int title(viewer *a)
{
    if (a->hud)
        a->out.hud_name = a->name;
    const char *name = a->name ? a->name : "Open image";
    const n2t_client_info *info = n2t_client_get_info(a->out.client);
    if (info && strlen(name) + 4 > info->max_payload_len)
        return 0;
    return n2t_client_surface_title(a->out.client, a->out.surface, name);
}

static int draw_prompt(viewer *a)
{
    const n2t_client_info *info = n2t_client_get_info(a->out.client);
    n2t_draw_builder draw;
    int rc = n2t_draw_builder_init(&draw);
    /* An empty list clears the retained prompt on the first raster frame. */
    if (!rc && !a->name) {
        rc = n2t_prompt_draw(&a->prompt, &draw, a->view.frame.width, a->view.frame.height,
                             "Image path", a->error);
        if (!rc && info && draw.buf.len > info->max_payload_len)
            rc = n2t_prompt_draw(&a->prompt, &draw, a->view.frame.width, a->view.frame.height,
                                 NULL, a->error ? "Open failed" : "Enter to open");
        if (!rc && info && draw.buf.len > info->max_payload_len)
            n2t_draw_builder_reset(&draw);
    }
    if (!rc && (!info || draw.buf.len <= info->max_payload_len))
        rc = n2t_client_send_draw_list(a->out.client, a->out.surface, &draw);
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
    a->pending = true;
    a->error = NULL;
    if (rc != N2T_PROMPT_SUBMIT)
        return 0;
    rc = open_image(a, a->prompt.value);
    if (rc && !a->name) {
        a->error = "Cannot open image. Check the path and file format.";
        return 0;
    }
    if (!rc)
        rc = n2t_image_resize(&a->view, &a->image, a->view.frame.width, a->view.frame.height);
    if (!rc)
        rc = draw_prompt(a);
    return rc ? rc : title(a);
}

#define DECODE(type)                                                                               \
    n2t_##type m;                                                                                  \
    if (n2t_decode_##type(&m, p, len) != (int)len)                                                 \
    return -EPROTO

static int event(viewer *a, n2t_header h, const uint8_t *p, size_t len)
{
    n2t_image_output *o = &a->out;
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
    if (!o->surface && h.opcode == N2T_OP_SURFACE_CREATE && h.target_id == a->session) {
        DECODE(surface_create);
        if (!m.surface_id)
            return -EPROTO;
        o->surface = m.surface_id;
        a->pending = true;
        int rc = resize(a, m.width, m.height);
        return rc ? rc : title(a);
    }
    if (!o->surface || h.target_id != o->surface)
        return 0;
    if (!a->name && h.opcode != N2T_OP_RESIZE_EVENT && h.opcode != N2T_OP_SURFACE_CONFIGURE &&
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
        if (!isfinite(m.x) || !isfinite(m.y))
            break;
        if (m.action == N2T_POINTER_ACTION_PRESS)
            a->dragging = true;
        if (m.action == N2T_POINTER_ACTION_RELEASE || m.action == N2T_POINTER_ACTION_LEAVE)
            a->dragging = false;
        if (a->dragging && m.action == N2T_POINTER_ACTION_MOVE) {
            n2t_image_pan(&a->view, a->x - m.x, a->y - m.y);
            a->pending = true;
        }
        a->x = m.x;
        a->y = m.y;
        break;
    }
    case N2T_OP_SCROLL_EVENT: {
        DECODE(scroll_event);
        if (isfinite(m.dy) && m.dy != 0.0f) {
            double dy = m.dy < -40.0f ? -40.0 : m.dy > 40.0f ? 40.0 : m.dy;
            n2t_image_zoom(&a->view, pow(1.15, dy));
            a->pending = true;
        }
        break;
    }
    case N2T_OP_SHM_RELEASE: {
        DECODE(shm_release);
        n2t_image_release(o, m.buffer_id);
        break;
    }
    case N2T_OP_RESIZE_EVENT: {
        DECODE(resize_event);
        return resize(a, m.width, m.height);
    }
    case N2T_OP_SURFACE_CONFIGURE: {
        DECODE(surface_configure);
        return resize(a, m.width, m.height);
    }
    case N2T_OP_SURFACE_DESTROY:
        o->surface = 0;
        a->quit = true;
        break;
    }
    return 0;
}

static int run(viewer *a, bool shm, bool hud)
{
    n2t_image_output *o = &a->out;
    n2t_client *c = o->client;
    uint64_t codec = o->compression == N2T_FLAG_COMPRESSED_LZ4    ? N2T_CAP_LZ4
                     : o->compression == N2T_FLAG_COMPRESSED_ZSTD ? N2T_CAP_ZSTD
                                                                  : 0;
    uint64_t caps = N2T_CAP_RASTER_TILE | codec | (shm ? N2T_CAP_SHM : 0);
    if (hud || !a->name)
        caps |= N2T_CAP_DRAW_LIST;
    int rc = a->name ? 0 : n2t_sandbox_prompt();
    if (!rc)
        rc = n2t_client_handshake(c, N2T_CLIENT_ROLE_PLUGIN, caps, "n2t-image");
    if (rc)
        return rc;
    enum { SHM_ATTACH_BYTES = 34 };
    const n2t_client_info *info = n2t_client_get_info(c);
    caps = info->caps;
    o->shm = (caps & N2T_CAP_SHM) && info->max_payload_len >= SHM_ATTACH_BYTES;
    if (!(caps & codec))
        o->compression = 0;
    if (!a->name && !(caps & N2T_CAP_DRAW_LIST))
        return -ENOTSUP;
    a->hud = hud && (caps & N2T_CAP_DRAW_LIST);
    if (!o->shm && !(caps & N2T_CAP_RASTER_TILE))
        return -ENOTSUP;
    if (a->session) {
        rc = n2t_client_session_attach(c, a->session, false);
        if (!rc)
            rc = create(a);
    } else
        rc = n2t_client_session_create(c, "n2t-image");
    if (rc)
        return rc;
    while (!a->quit) {
        rc = n2t_client_step(c, -1);
        if (rc == -ECONNRESET && o->surface)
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
        if (o->surface && !a->quit && a->pending) {
            if (a->name)
                rc = n2t_image_present(o, &a->view);
            else {
                rc = draw_prompt(a);
                if (!rc)
                    rc = n2t_client_frame_commit(c, o->surface, ++o->sequence);
            }
            if (rc == -EAGAIN)
                continue;
            if (rc < 0)
                return rc;
            a->pending = false;
            rc = n2t_client_flush(c, 10000);
            if (rc)
                return rc;
        }
    }
    if (!o->surface)
        return 0;
    rc = n2t_client_surface_destroy(c, o->surface);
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
    const char *uri, *session, *file, *codec, *no_shm, *width, *height, *no_hud;
    flag_program(.help = "View IMAGE (or --file IMAGE), or enter a path. +/- or wheel zoom, f fits, "
                         "0 resets, hjkl/arrows or drag pan, q/Esc quits.");
    flag_add(&uri, "--connect", .nargs = 1, .help = "Server URI (defaults to local socket)");
    flag_add(&session, "--session", .nargs = 1, .help = "Session ID (default creates one)");
    flag_add(&file, "--file", .nargs = 1, .help = "Image path");
    flag_add(&codec, "--compress", .nargs = 1, .defaults = "lz4", .help = "raw, lz4 or zstd");
    flag_add(&no_shm, "--no-shm", .help = "Use raster tiles even locally");
    flag_add(&no_hud, "--no-hud", .help = "Hide status overlay");
    flag_add(&width, "--width", .nargs = 1, .defaults = "960", .help = "Viewport width");
    flag_add(&height, "--height", .nargs = 1, .defaults = "640", .help = "Viewport height");
    viewer a = {0};
    int status = 1;
    if (flag_parse(&argc, &argv))
        goto usage;
    uint32_t w = positive(width), h = positive(height);
    a.session = positive(session);
    if (!w || !h || (uint64_t)w * h > 4096u * 4096 || (session && !a.session) ||
        argc > (file ? 1 : 2))
        goto usage;
    if (argc == 2)
        file = argv[1];
    if (!strcmp(codec, "lz4"))
        a.out.compression = N2T_FLAG_COMPRESSED_LZ4;
    else if (!strcmp(codec, "zstd"))
        a.out.compression = N2T_FLAG_COMPRESSED_ZSTD;
    else if (strcmp(codec, "raw"))
        goto usage;
    signal(SIGPIPE, SIG_IGN);
    a.out.client = uri ? n2t_client_connect_uri(uri, NULL) : n2t_client_connect_unix(NULL);
    int rc = a.out.client ? 0 : -errno;
    if (!rc && file)
        rc = open_image(&a, file);
    if (!rc)
        rc = resize(&a, w, h);
    if (!rc)
        rc = run(&a, !no_shm, !no_hud);
    if (rc)
        fprintf(stderr, "n2t-image failed (%s)\n", strerror(-rc));
    if (a.out.client)
        n2t_client_destroy(a.out.client);
    n2t_image_output_free(&a.out);
    n2t_image_free(&a.view.frame);
    n2t_image_free(&a.image);
    status = rc != 0;
    goto done;
usage:
    flag_show_help(STDERR_FILENO);
done:
    flag_free();
    return status;
}
