#define main pdf_main
#include "../plugins/pdf/main.c"
#undef main
#include "../gui/n2t_theme.h"
#include "../plugins/pdf/pdf_core.h"
#include "n2t_frame.h"
#include <assert.h>
#include <cairo-pdf.h>
#include <errno.h>
#include <float.h>
#include <glib/gstdio.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>

enum { VIEW_SIZE = 130, FULL_FRAME = 0x1ff };

typedef struct {
    uint32_t width, height;
    unsigned seen;
    bool fail_second;
    uint8_t rgba[VIEW_SIZE * VIEW_SIZE * 4];
} frame;

static void write_pdf(const char *path, bool revised)
{
    cairo_surface_t *pdf = cairo_pdf_surface_create(path, 106, 106);
    cairo_t *cr = cairo_create(pdf);
    cairo_set_source_rgb(cr, !revised, revised, 0);
    cairo_rectangle(cr, 16, 16, 16, 16);
    cairo_fill(cr);
    cairo_show_page(cr);

    cairo_pdf_surface_set_size(pdf, 82, 110);
    cairo_set_source_rgb(cr, 0, 0, 1);
    cairo_rectangle(cr, 16, 16, 16, 16);
    cairo_fill(cr);
    cairo_show_page(cr);

    assert(cairo_status(cr) == CAIRO_STATUS_SUCCESS);
    cairo_destroy(cr);
    cairo_surface_finish(pdf);
    assert(cairo_surface_status(pdf) == CAIRO_STATUS_SUCCESS);
    cairo_surface_destroy(pdf);
}

static int capture(void *ctx, const n2t_raster_tile *tile)
{
    frame *f = ctx;
    assert(tile->x >= 0 && tile->y >= 0);
    uint32_t x = tile->x, y = tile->y;
    assert(x < f->width && y < f->height);
    assert(x % N2T_PDF_TILE == 0 && y % N2T_PDF_TILE == 0);
    assert(tile->w == MIN(f->width - x, N2T_PDF_TILE));
    assert(tile->h == MIN(f->height - y, N2T_PDF_TILE));
    assert(tile->format == N2T_PIXEL_FORMAT_RGBA8 && tile->stride == 4 * tile->w);
    assert(tile->pixels.data && tile->pixels.len == tile->stride * tile->h);

    unsigned columns = (f->width + N2T_PDF_TILE - 1) / N2T_PDF_TILE;
    unsigned bit = 1u << (y / N2T_PDF_TILE * columns + x / N2T_PDF_TILE);
    assert(!(f->seen & bit));
    if (f->fail_second && f->seen)
        return -EAGAIN;
    f->seen |= bit;

    uint8_t payload[4 * N2T_PDF_TILE * N2T_PDF_TILE + 26];
    n2t_raster_tile decoded;
    int len = n2t_encode_raster_tile(payload, sizeof payload, tile);
    assert(len > 0 && n2t_decode_raster_tile(&decoded, payload, len) == len);
    assert(decoded.x == tile->x && decoded.y == tile->y);
    assert(decoded.w == tile->w && decoded.h == tile->h);
    assert(decoded.format == tile->format && decoded.stride == tile->stride);
    assert(decoded.pixels.len == tile->pixels.len);
    for (uint32_t row = 0; row < decoded.h; row++) {
        const uint8_t *src = decoded.pixels.data + row * decoded.stride;
        for (uint32_t col = 0; col < decoded.w; col++)
            assert(src[4 * col + 3] == 255);
        memcpy(f->rgba + 4 * ((y + row) * f->width + x), src, decoded.stride);
    }
    return 0;
}

static void expect_frame(n2t_pdf_view *view, frame *f, int count, unsigned mask)
{
    f->seen = 0;
    assert(n2t_pdf_render(view, N2T_MAX_PAYLOAD_LEN, capture, f) == count);
    assert(f->seen == mask);
}

static void expect_pixel(const frame *f, unsigned x, unsigned y, uint32_t rgba)
{
    assert(x < f->width && y < f->height);
    const uint8_t *p = f->rgba + 4 * (y * f->width + x);
    uint32_t actual = (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 |
                      (uint32_t)p[2] << 8 | p[3];
    assert(actual == rgba);
}

static void test_view(const char *path)
{
    n2t_pdf_view view = {0};
    frame f = {.width = VIEW_SIZE, .height = VIEW_SIZE};
    expect_frame(&view, &f, -EINVAL, 0);
    assert(n2t_pdf_resize(&view, VIEW_SIZE, VIEW_SIZE) == 0);
    expect_frame(&view, &f, -EINVAL, 0);
    assert(n2t_pdf_open(&view, path, NULL) == 0);
    assert(view.fit && view.zoom == 1 && view.center_x == 65 && view.center_y == 65);
    assert(n2t_pdf_render(&view, N2T_MAX_PAYLOAD_LEN, NULL, NULL) == -EINVAL);

    expect_frame(&view, &f, 9, FULL_FRAME);
    expect_pixel(&f, 0, 0, N2T_GOGH_BASE00);
    expect_pixel(&f, 16, 16, 0xffffffffu);
    expect_pixel(&f, 34, 34, 0xff0000ffu);
    expect_pixel(&f, 129, 129, N2T_GOGH_BASE00);
    expect_frame(&view, &f, 0, 0);

    assert(n2t_pdf_resize(&view, 0, 130) == -EINVAL);
    assert(n2t_pdf_resize(&view, 32768, 1) == -EINVAL);
    assert(n2t_pdf_resize(&view, 4097, 4096) == -EINVAL);
    assert(n2t_pdf_resize(&view, VIEW_SIZE, VIEW_SIZE) == 0);
    n2t_pdf_zoom(&view, NAN);
    n2t_pdf_zoom(&view, INFINITY);
    n2t_pdf_zoom(&view, 0);
    n2t_pdf_scroll(&view, 20, INFINITY);
    assert(view.width == VIEW_SIZE && view.height == VIEW_SIZE);
    assert(view.fit && view.zoom == 1 && view.center_x == 65 && view.center_y == 65);
    expect_frame(&view, &f, 0, 0);

    n2t_pdf_scroll(&view, DBL_MAX, DBL_MAX);
    assert(view.center_x == 65 && view.center_y == 187);
    /* A partial delivery of a dirty frame must force a full retry. */
    f.fail_second = true;
    assert(n2t_pdf_render(&view, N2T_MAX_PAYLOAD_LEN, capture, &f) == -EAGAIN);
    assert(f.seen && !(f.seen & (f.seen - 1)));
    f.fail_second = false;
    expect_frame(&view, &f, 9, FULL_FRAME);
    /* The bottom view shows the narrower, centered second page. */
    expect_pixel(&f, 16, 16, N2T_GOGH_BASE00);
    expect_pixel(&f, 30, 16, 0xffffffffu);
    expect_pixel(&f, 46, 30, 0x0000ffffu);

    n2t_pdf_zoom(&view, 2);
    assert(!view.fit && view.zoom == 2 && view.center_y == 187);
    n2t_pdf_scroll(&view, 16, -24);
    assert(view.center_x == 73 && view.center_y == 175);
    n2t_pdf_zoom(&view, DBL_MAX);
    assert(view.zoom == 64);
    n2t_pdf_zoom(&view, DBL_MIN);
    assert(view.zoom == 1.0 / 64);
    n2t_pdf_reset(&view);
    assert(!view.fit && view.zoom == 1);
    n2t_pdf_fit(&view);
    assert(view.fit && view.zoom == 1);

    f.width = f.height = 65;
    assert(n2t_pdf_resize(&view, f.width, f.height) == 0);
    assert(view.fit && view.zoom == 0.5);
    n2t_pdf_scroll(&view, -DBL_MAX, -DBL_MAX);
    assert(view.center_x == 65 && view.center_y == 65);
    expect_frame(&view, &f, 4, 0xf);
    expect_pixel(&f, 17, 17, 0xff0000ffu);
    expect_pixel(&f, 64, 64, N2T_GOGH_BASE00);
    n2t_pdf_free(&view);
    expect_frame(&view, &f, -EINVAL, 0);
}

static void test_reopen(const char *path)
{
    n2t_pdf_view view = {0};
    frame f = {.width = VIEW_SIZE, .height = VIEW_SIZE};
    assert(n2t_pdf_open(&view, path, NULL) == 0);
    expect_frame(&view, &f, -EINVAL, 0);
    assert(n2t_pdf_resize(&view, VIEW_SIZE, VIEW_SIZE) == 0);
    expect_frame(&view, &f, 9, FULL_FRAME);

    /* Truncate in place while the original second page is still unrendered. */
    FILE *file = fopen(path, "wb");
    assert(file && fputs("incomplete PDF", file) >= 0);
    assert(fclose(file) == 0);
    GError *error = NULL;
    assert(n2t_pdf_open(&view, path, &error) == -EINVAL && error);
    g_clear_error(&error);
    assert(g_unlink(path) == 0);
    assert(n2t_pdf_open(&view, path, &error) == -EIO);
    assert(g_error_matches(error, G_FILE_ERROR, G_FILE_ERROR_NOENT));
    g_clear_error(&error);
    write_pdf(path, false);
    expect_frame(&view, &f, 0, 0);
    n2t_pdf_scroll(&view, 0, DBL_MAX);
    expect_frame(&view, &f, 4, 0x1b);
    expect_pixel(&f, 46, 30, 0x0000ffffu);

    n2t_pdf_scroll(&view, 0, -DBL_MAX);
    n2t_pdf_zoom(&view, 2);
    n2t_pdf_scroll(&view, -34, -34);
    assert(view.center_x == 48 && view.center_y == 48);
    f.seen = 0;
    assert(n2t_pdf_render(&view, N2T_MAX_PAYLOAD_LEN, capture, &f) > 0);
    expect_pixel(&f, 40, 40, 0xff0000ffu);

    char *replacement = g_strconcat(path, ".replacement", NULL);
    write_pdf(replacement, true);
    assert(g_rename(replacement, path) == 0);
    g_free(replacement);
    assert(n2t_pdf_open(&view, path, &error) == 0 && !error);
    assert(!view.fit && view.zoom == 2 && view.center_x == 48 && view.center_y == 48);
    expect_frame(&view, &f, 1, 0x1);
    expect_pixel(&f, 40, 40, 0x00ff00ffu);
    expect_frame(&view, &f, 0, 0);
    assert(n2t_pdf_open(&view, path, NULL) == 0);
    expect_frame(&view, &f, 0, 0);
    n2t_pdf_free(&view);
}

typedef struct {
    uint32_t limit;
    uint8_t rgba[VIEW_SIZE * VIEW_SIZE * 4];
} limited_frame;

static int capture_limited(void *ctx, const n2t_raster_tile *tile)
{
    limited_frame *f = ctx;
    assert(tile->x >= 0 && tile->y >= 0 && tile->w && tile->h);
    assert(tile->x + tile->w <= VIEW_SIZE && tile->y + tile->h <= VIEW_SIZE);
    assert(tile->format == N2T_PIXEL_FORMAT_RGBA8 && tile->stride == 4 * tile->w);
    assert(tile->pixels.len == tile->stride * tile->h);

    uint8_t payload[546];
    assert(f->limit <= sizeof payload);
    assert(n2t_encode_raster_tile(payload, f->limit, tile) == 26 + (int)tile->pixels.len);
    for (uint32_t row = 0; row < tile->h; row++) {
        uint8_t *dst = f->rgba + 4 * ((tile->y + row) * VIEW_SIZE + tile->x);
        for (uint32_t col = 0; col < tile->w; col++)
            assert(dst[4 * col + 3] == 0);
        memcpy(dst, tile->pixels.data + row * tile->stride, tile->stride);
    }
    return 0;
}

static void test_payload_limit(const char *path)
{
    n2t_pdf_view view = {0};
    frame full = {.width = VIEW_SIZE, .height = VIEW_SIZE};
    assert(n2t_pdf_open(&view, path, NULL) == 0);
    assert(n2t_pdf_resize(&view, VIEW_SIZE, VIEW_SIZE) == 0);
    expect_frame(&view, &full, 9, FULL_FRAME);
    n2t_pdf_free(&view);

    const uint32_t limits[] = {30, 125, 546};
    for (size_t i = 0; i < G_N_ELEMENTS(limits); i++) {
        limited_frame split = {.limit = limits[i]};
        assert(n2t_pdf_open(&view, path, NULL) == 0);
        assert(n2t_pdf_resize(&view, VIEW_SIZE, VIEW_SIZE) == 0);
        assert(n2t_pdf_render(&view, 29, capture_limited, &split) == -EMSGSIZE);
        assert(n2t_pdf_render(&view, split.limit, capture_limited, &split) > 9);
        assert(memcmp(split.rgba, full.rgba, sizeof split.rgba) == 0);
        assert(n2t_pdf_render(&view, split.limit, capture_limited, &split) == 0);
        n2t_pdf_free(&view);
    }
}

static size_t prompt_size(viewer *a, n2t_client *peer)
{
    assert(!draw_prompt(a) && !n2t_client_flush(a->client, 1000));
    n2t_header h;
    const uint8_t *data;
    size_t len;
    int fd;
    assert(n2t_client_step(peer, 1000) == 1);
    assert(n2t_client_poll_frame(peer, &h, &data, &len, &fd) == 1 && fd == -1);
    assert(h.opcode == N2T_OP_DRAW_LIST && h.target_id == a->surface && len <= a->max_payload_len);
    return len;
}

static void test_prompt_limit(void)
{
    n2t_transport *client, *peer;
    assert(!n2t_transport_socketpair(&client, &peer));
    viewer a = {.client = n2t_client_from_transport(client), .surface = 7,
                .max_payload_len = N2T_MAX_PAYLOAD_LEN};
    n2t_client *receiver = n2t_client_from_transport(peer);
    assert(a.client && receiver && !n2t_pdf_resize(&a.view, 960, 640));
    strcpy(a.prompt.value, "résumé.pdf");
    for (int error = 0; error < 2; error++) {
        a.error = error ? "Cannot open PDF. Check the path and file format." : NULL;
        a.max_payload_len = N2T_MAX_PAYLOAD_LEN;
        size_t full = prompt_size(&a, receiver);
        a.max_payload_len = full;
        assert(prompt_size(&a, receiver) == full);
        a.max_payload_len--;
        assert(prompt_size(&a, receiver) > 4);
        a.max_payload_len = 30;
        assert(prompt_size(&a, receiver) == 4 && !strcmp(a.prompt.value, "résumé.pdf"));
    }
    n2t_pdf_free(&a.view);
    n2t_client_destroy(receiver);
    n2t_client_destroy(a.client);
}

static void test_disconnect(const char *path, bool with_surface)
{
    n2t_transport *client, *peer;
    assert(!n2t_transport_socketpair(&client, &peer));
    viewer a = {.client = n2t_client_from_transport(client), .path = path, .session = 1};
    assert(a.client && !n2t_pdf_resize(&a.view, 16, 16));
    assert(!n2t_pdf_open(&a.view, path, NULL));

    n2t_frame_writer reply;
    assert(!n2t_frame_writer_init(&reply, 128));
    uint8_t bytes[32];
    n2t_hello_ack ack = {N2T_MAGIC_U32, N2T_VERSION_MAJOR, N2T_VERSION_MINOR,
                         N2T_CAP_RASTER_TILE, N2T_CLIENT_ROLE_PLUGIN, 1};
    int n = n2t_encode_hello_ack(bytes, sizeof bytes, &ack);
    assert(n > 0 && !n2t_frame_writer_append(&reply, N2T_OP_HELLO_ACK, 0, 0, bytes, n));
    n = n2t_encode_capabilities(bytes, sizeof bytes, &(n2t_capabilities){ack.caps, 4096});
    assert(n > 0 && !n2t_frame_writer_append(&reply, N2T_OP_CAPABILITIES, 0, 0, bytes, n));
    if (with_surface) {
        n = n2t_encode_surface_create(bytes, sizeof bytes, &(n2t_surface_create){7, 16, 16, 1});
        assert(n > 0 && !n2t_frame_writer_append(&reply, N2T_OP_SURFACE_CREATE, 0, a.session,
                                                bytes, n));
    }
    assert(n2t_transport_write(peer, reply.buf.data, reply.buf.len) == (ssize_t)reply.buf.len);
    n2t_frame_writer_free(&reply);
    assert(!shutdown(n2t_transport_get_fd(peer), SHUT_WR));
    assert(run(&a) == (with_surface ? 0 : -ECONNRESET));
    assert(n2t_client_get_info(a.client) && a.surface == (with_surface ? 7u : 0u));
    n2t_pdf_free(&a.view);
    n2t_client_destroy(a.client);
    n2t_transport_destroy(peer);
}

static void test_watched_reload(const char *path)
{
    char *replacement = g_strconcat(path, ".replacement", NULL);
    write_pdf(replacement, true);
    g_autofree char *bad = g_strconcat(path, ".txt", NULL);
    assert(g_file_set_contents(bad, "text", -1, NULL));
    int ready[2];
    assert(!pipe(ready));
    pid_t pid = fork();
    assert(pid >= 0);
    if (!pid) {
        close(ready[0]);
        viewer a = {.watch = true};
        frame f = {.width = VIEW_SIZE, .height = VIEW_SIZE};
        assert(!n2t_pdf_resize(&a.view, VIEW_SIZE, VIEW_SIZE));
        n2t_transport *client, *peer;
        assert(!n2t_transport_socketpair(&client, &peer));
        a.client = n2t_client_from_transport(client);
        a.surface = 7;
        a.max_payload_len = N2T_MAX_PAYLOAD_LEN;
        assert(a.client && !n2t_sandbox_prompt());
        uint8_t buf[16];
        n2t_header h = {.opcode = N2T_OP_KEY_EVENT};
        int n = n2t_encode_key_event(buf, sizeof buf, &(n2t_key_event){40, 0, N2T_KEY_ACTION_PRESS});
        strcpy(a.prompt.value, bad);
        assert(n > 0 && !prompt_event(&a, h, buf, n) && a.error && !a.path && !a.watcher);
        strcpy(a.prompt.value, path);
        assert(!prompt_event(&a, h, buf, n) && !a.error && a.path && a.watcher > 0);
        expect_frame(&a.view, &f, 9, FULL_FRAME);
        expect_pixel(&f, 34, 34, 0xff0000ffu);
        assert(write(ready[1], "x", 1) == 1);
        struct pollfd update = {n2t_transport_get_fd(a.updates), POLLIN, 0};
        assert(poll(&update, 1, 5000) == 1);
#ifdef N2T_HAVE_LANDLOCK
        if (syscall(__NR_landlock_create_ruleset, NULL, 0, LANDLOCK_CREATE_RULESET_VERSION) > 0)
            assert(open(path, O_RDONLY) == -1 && errno == EACCES);
#endif
        assert(!check_file(&a));
        expect_frame(&a.view, &f, 0, 0);
        assert(!poll(&update, 1, 3 * (WATCH_POLL_MS + WATCH_SETTLE_MS)));
        assert(write(ready[1], "x", 1) == 1);
        assert(poll(&update, 1, 5000) == 1 && !check_file(&a));
        expect_frame(&a.view, &f, 1, 1);
        expect_pixel(&f, 34, 34, 0x00ff00ffu);
        stop_watcher(&a);
        n2t_pdf_free(&a.view);
        g_free(a.title);
        _exit(0);
    }
    close(ready[1]);
    char byte;
    assert(read(ready[0], &byte, 1) == 1);
    assert(!g_rename(bad, path));
    assert(read(ready[0], &byte, 1) == 1);
    close(ready[0]);
    assert(!g_rename(replacement, path));
    int status;
    assert(waitpid(pid, &status, 0) == pid && status == 0);
    g_free(replacement);
}

int main(void)
{
    char *dir = g_dir_make_tmp("n2t-test-pdf-XXXXXX", NULL);
    assert(dir);
    char *path = g_build_filename(dir, "fixture.pdf", NULL);
    write_pdf(path, false);
    test_view(path);
    test_payload_limit(path);
    test_prompt_limit();
    test_disconnect(path, false);
    test_disconnect(path, true);
    test_reopen(path);
    write_pdf(path, false);
    test_watched_reload(path);
    assert(g_unlink(path) == 0);
    assert(g_rmdir(dir) == 0);
    g_free(path);
    g_free(dir);
    puts("pdf core tests passed");
    return 0;
}
