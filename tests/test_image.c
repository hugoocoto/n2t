#undef NDEBUG
#define main image_main
#include "../plugins/image/main.c"
#undef main
#include "../plugins/image/image_core.h"
#include "n2t_compress.h"
#include <assert.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>
#ifdef N2T_HAVE_LIBPNG
#include <png.h>
#endif

static char path[] = "/tmp/p51_image_XXXXXX";

static void write_bytes(const void *p, size_t n)
{
    FILE *f = fopen(path, "wb");
    assert(f && fwrite(p, 1, n, f) == n);
    assert(!fclose(f));
}

static void reject(void)
{
    n2t_image_rgba im;
    assert(n2t_image_load(path, &im) < 0 && !im.pixels);
}

static void verify(const uint8_t expected[16])
{
    n2t_image_rgba im;
    assert(!n2t_image_load(path, &im));
    assert(im.width == 2 && im.height == 2 && !memcmp(im.pixels, expected, 16));
    n2t_image_free(&im);
    FILE *f = fopen(path, "rb");
    assert(f && !fseek(f, 0, SEEK_END));
    long length = ftell(f);
    assert(length > 0 && !fclose(f));
    assert(!truncate(path, length - 1));
    reject();
}

static void test_prompt_retry(n2t_client *client)
{
    /* The normal prompt fits in 344 bytes. The full error needs one more. */
    char bad[] = "/tmp/n2t-image-bad-image-formatXXXXXX";
    int fd = mkstemp(bad);
    assert(fd >= 0 && write(fd, "text", 4) == 4 && !close(fd));
    pid_t pid = fork();
    assert(pid >= 0);
    if (!pid) {
        viewer a = {.out = {.client = client, .surface = 7}};
        assert(!resize(&a, 960, 640) && !n2t_sandbox_prompt());
        uint8_t buf[16];
        n2t_header h = {.opcode = N2T_OP_KEY_EVENT};
        int n = n2t_encode_key_event(buf, sizeof buf, &(n2t_key_event){40, 0, N2T_KEY_ACTION_PRESS});
        strcpy(a.prompt.value, bad);
        assert(!draw_prompt(&a) && !n2t_client_flush(client, 1000));
        assert(n > 0 && !prompt_event(&a, h, buf, n) && a.error && !a.name);
        assert(!draw_prompt(&a) && n2t_client_want_write(client));
        assert(!n2t_client_flush(client, 1000));
        for (int i = 0; i < 55; i++)
            strcpy(a.prompt.value + 2 * i, "é");
        assert(!draw_prompt(&a) && n2t_client_want_write(client));
        assert(strlen(a.prompt.value) == 110);
        snprintf(a.prompt.value, sizeof a.prompt.value, "%s", path);
        assert(!prompt_event(&a, h, buf, n) && !a.error && a.name && a.image.width == 2);
        _exit(0);
    }
    int status;
    assert(waitpid(pid, &status, 0) == pid && status == 0);
    assert(!unlink(bad));
}

static void test_files(n2t_client *client)
{
    int fd = mkstemp(path);
    assert(fd >= 0 && !close(fd));
    uint8_t expected[] = {10, 35, 0, 255, 255, 0, 0, 255, 0, 255, 0, 255, 0, 0, 255, 255};
    const char p6[] = "P6\n# test\n2 2\n255\n\n#\0\xff\0\0\0\xff\0\0\0\xff";
    write_bytes(p6, sizeof p6 - 1);
    verify(expected);
    const char cr[] = "P6\n2 2\n255\r\n#\0\xff\0\0\0\xff\0\0\0\xff";
    write_bytes(cr, sizeof cr - 1);
    verify(expected);
    const char p3[] = "P3 2 2 510\n20 70 0 # rgb\n510 0 0 0 510 0 0 0 510";
    write_bytes(p3, sizeof p3 - 1);
    test_prompt_retry(client);
    /* A shortened final ASCII number may still be a valid sample. */
    n2t_image_rgba im;
    assert(!n2t_image_load(path, &im) && im.width == 2 && im.height == 2);
    assert(!memcmp(im.pixels, expected, sizeof expected));
    n2t_image_free(&im);
    const char crlf[] = "P6\r\n1 1\r\n255\r\n\n#\0";
    write_bytes(crlf, sizeof crlf - 1);
    assert(!n2t_image_load(path, &im) && !memcmp(im.pixels, expected, 4));
    n2t_image_free(&im);
    const char wide[] = "P6\n1 1\n65535\n\xff\xff\x80\0\0\0";
    write_bytes(wide, sizeof wide - 1);
    assert(!n2t_image_load(path, &im) && !memcmp(im.pixels, "\xff\x80\0\xff", 4));
    n2t_image_free(&im);

    uint8_t bmp[70] = {'B',      'M',       70,       [10] = 54, [14] = 40, [18] = 2, [22] = 2,
                       [26] = 1, [28] = 24, [54] = 0, 255,       0,         255,      0,
                       0,        0,         0,        0,         35,        10,       0,
                       0,        255,       0,        0};
    write_bytes(bmp, sizeof bmp);
    verify(expected);
    uint8_t tga[30] = {[2] = 2, [12] = 2, [14] = 2, [16] = 24, [17] = 48, 0, 0,   255, 0,
                       35,      10,       255,      0,         0,         0, 255, 0};
    write_bytes(tga, sizeof tga);
    verify(expected);
    bmp[22] = 254;
    bmp[23] = bmp[24] = bmp[25] = 255;
    bmp[28] = 32;
    const uint8_t bgra[] = {0, 35, 10, 42, 0, 0, 255, 255, 0, 255, 0, 255, 255, 0, 0, 255};
    memcpy(bmp + 54, bgra, 16);
    bmp[61] = 0;
    write_bytes(bmp, sizeof bmp);
    verify(expected);
    uint8_t tga32[34] = {[2] = 2, [12] = 2, [14] = 2, [16] = 32, [17] = 40};
    memcpy(tga32 + 18, bgra, 16);
    expected[3] = 42;
    write_bytes(tga32, sizeof tga32);
    verify(expected);
    bmp[30] = 1;
    write_bytes(bmp, sizeof bmp);
    reject();
    bmp[30] = 0;
    bmp[10] = 8;
    write_bytes(bmp, sizeof bmp);
    reject();
    const char *bad[] = {"",
                         "garbage",
                         "P6 0 2 255\n",
                         "P3 1 1 255 3 2",
                         "P3 1 1 4 0 0 5",
                         "P3 1 1 0 1 2 3",
                         "P6 99999999999 1 255\n",
                         "P3 2x 1 1 1 1 1",
                         "BM"};
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        write_bytes(bad[i], strlen(bad[i]));
        reject();
    }
#ifdef N2T_HAVE_LIBPNG
    png_image png = {
        .version = PNG_IMAGE_VERSION, .width = 2, .height = 2, .format = PNG_FORMAT_RGBA};
    assert(png_image_write_to_file(&png, path, 0, expected, 0, NULL));
    png_image_free(&png);
    verify(expected);
#endif
    assert(!unlink(path));
}

static int capture(void *ctx, const n2t_raster_tile *t)
{
    unsigned *mask = ctx;
    assert(t->x % 64 == 0 && t->y % 64 == 0 && t->stride == 4 * t->w &&
           t->pixels.len == t->stride * t->h);
    assert(t->w == (t->x == 128 ? 2u : 64u) && t->h == (t->y ? 1u : 64u));
    unsigned bit = 1u << (t->y / 64 * 3 + t->x / 64);
    assert(!(*mask & bit));
    *mask |= bit;
    return 0;
}

static void test_view(void)
{
    n2t_image_rgba im = {132, 65, calloc(132 * 65, 4)};
    assert(im.pixels);
    n2t_image_view v = {0};
    assert(n2t_image_resize(&v, &im, 0, 65) < 0);
    assert(!n2t_image_resize(&v, &im, 130, 65));
    assert(v.zoom == 130.0 / 132);
    n2t_image_reset(&v);
    assert(v.zoom == 1 && !v.pan_x && !v.pan_y);
    unsigned mask = 0;
    assert(n2t_image_render(&v, capture, &mask) == 6 && mask == 63);
    assert(!n2t_image_render(&v, capture, &mask));
    mask = 0;
    im.pixels[(64 * 132 + 65) * 4] = 79;
    assert(n2t_image_render(&v, capture, &mask) == 1 && mask == 16);
    assert(v.frame.pixels[(64 * 130 + 64) * 4] == 79);
    mask = 0;
    n2t_image_pan(&v, 500, -500);
    assert(v.pan_x == 1 && v.pan_y == 0);
    assert(n2t_image_render(&v, capture, &mask) == 2 && mask == 24);
    assert(v.frame.pixels[(64 * 130 + 63) * 4] == 79);
    n2t_image_zoom(&v, 2);
    assert(v.zoom == 2 && v.pan_x == 2);
    n2t_image_pan(&v, -500, 500);
    assert(v.pan_x == -67 && v.pan_y == 32.5);
    n2t_image_zoom(&v, 0.5);
    assert(v.zoom == 1 && v.pan_x == -1 && !v.pan_y);
    n2t_image_fit(&v);
    assert(!v.pan_x && !v.pan_y && v.zoom == 130.0 / 132);
    n2t_image_zoom(&v, 1e10);
    assert(v.zoom == 256);
    n2t_image_zoom(&v, 1e-20);
    assert(v.zoom == 1.0 / 64);
    n2t_image_free(&v.frame);
    n2t_image_free(&im);
}

typedef struct {
    n2t_header h;
    const uint8_t *p;
    size_t len;
    int fd;
} packet;

static packet receive(n2t_client *c, uint16_t opcode)
{
    packet m;
    assert(n2t_client_step(c, 1000) == 1);
    assert(n2t_client_poll_frame(c, &m.h, &m.p, &m.len, &m.fd) == 1);
    assert(m.h.opcode == opcode && m.h.target_id == 7);
    assert((m.fd >= 0) == (opcode == N2T_OP_SHM_ATTACH));
    return m;
}

static void commit(n2t_client *peer, uint64_t seq)
{
    packet m = receive(peer, N2T_OP_FRAME_COMMIT);
    n2t_frame_commit c;
    assert(n2t_decode_frame_commit(&c, m.p, m.len) == (int)m.len && c.sequence == seq);
}

static void test_tiles(n2t_client *client, n2t_client *peer, uint16_t flags)
{
    uint8_t pixels[32 * 32 * 4] = {0}, decoded[sizeof pixels];
    n2t_image_rgba im = {32, 32, pixels};
    n2t_image_view v = {0};
    assert(!n2t_image_resize(&v, &im, 32, 32));
    n2t_image_output o = {
        .client = client, .surface = 7, .compression = flags, .hud_name = "tile.bmp",
        .grid = {9, 18}};
    char name[257];
    if (flags) {
        memset(name, 0x80, 256);
        name[256] = 0;
        if (flags == N2T_FLAG_COMPRESSED_LZ4) {
            memset(name, 'a', 254);
            memcpy(name + 254, "é", 2);
        }
        o.hud_name = name;
    }
    assert(n2t_image_present(&o, &v) == 1 && !n2t_client_flush(client, 1000));
    assert(!o.shm);
    packet m = receive(peer, N2T_OP_RASTER_TILE);
    n2t_raster_tile t;
    assert(m.h.flags == flags && n2t_decode_raster_tile(&t, m.p, m.len) == (int)m.len);
    assert(t.w == 32 && t.h == 32 && t.stride == 128 && t.format == N2T_PIXEL_FORMAT_RGBA8);
    if (flags) {
        assert(t.pixels.len < sizeof pixels);
        assert(n2t_raster_decompress(flags, decoded, sizeof decoded, t.pixels.data, t.pixels.len) ==
               sizeof pixels);
        assert(!memcmp(decoded, pixels, sizeof pixels));
    } else
        assert(t.pixels.len == sizeof pixels && !memcmp(t.pixels.data, pixels, sizeof pixels));
    m = receive(peer, N2T_OP_DRAW_LIST);
    n2t_draw_iter it;
    n2t_draw_command cmd;
    assert(!n2t_draw_iter_init(&it, m.p, m.len));
    assert(n2t_draw_iter_next(&it, &cmd) == 1 && cmd.header.opcode == N2T_DRAW_FILL_RECT);
    assert(cmd.body.fill_rect.h == 18);
    assert(n2t_draw_iter_next(&it, &cmd) == 1 && cmd.header.opcode == N2T_DRAW_TEXT_RUN);
    assert(cmd.body.text_run.x == 9 && cmd.body.text_run.y == 0);
    assert(!cmd.body.text_run.font_id && !cmd.body.text_run.size);
    n2t_string text = cmd.body.text_run.text;
    if (flags) {
        size_t prefix = flags == N2T_FLAG_COMPRESSED_LZ4 ? 254 : 0;
        assert(text.len > prefix && !memcmp(text.data, name, prefix) && text.data[prefix] == ' ');
    }
    const char *mode = flags == 1 ? "LZ4" : flags == 2 ? "Zstd" : "raw";
    assert(text.len > strlen(mode) &&
           !memcmp(text.data + text.len - strlen(mode), mode, strlen(mode)));
    assert(!n2t_draw_iter_next(&it, &cmd));
    commit(peer, 1);
    assert(!n2t_image_present(&o, &v) && !n2t_client_want_write(client));
    n2t_image_free(&v.frame);
}

static void release(n2t_image_output *o, n2t_client *peer, uint32_t id)
{
    assert(!n2t_client_send_shm_release(peer, 7, id) && !n2t_client_flush(peer, 1000));
    packet m = receive(o->client, N2T_OP_SHM_RELEASE);
    n2t_shm_release r;
    assert(n2t_decode_shm_release(&r, m.p, m.len) == (int)m.len);
    n2t_image_release(o, r.buffer_id);
}

static void test_ring(n2t_client *client, n2t_client *peer)
{
    n2t_image_output o = {.client = client, .surface = 7, .shm = true};
    n2t_shm mapped[2];
    for (int i = 0; i < 2; i++) {
        assert(n2t_image_acquire(&o, 4096) == i + 1);
        assert(!n2t_image_map(dup(o.buffers[i].fd), 4096, 0, &mapped[i]));
        memset(o.buffers[i].data, 11 + i, 4096);
        assert(((uint8_t *)mapped[i].data)[4095] == 11 + i);
    }
    assert(n2t_image_acquire(&o, 4096) == -EAGAIN);
    release(&o, peer, 2);
    assert(n2t_image_acquire(&o, 4096) == 2);
    memset(o.buffers[1].data, 33, 4096);
    assert(((uint8_t *)mapped[1].data)[4095] == 33);
    assert(((uint8_t *)mapped[0].data)[4095] == 11);
    release(&o, peer, 1);
    assert(n2t_image_acquire(&o, 8192) == 1 && o.buffers[0].size == 8192);
    for (int i = 0; i < 2; i++) {
        release(&o, peer, i + 1);
        n2t_shm_destroy(&mapped[i]);
    }
    n2t_image_output_free(&o);
}

static void test_shm(n2t_client *client, n2t_client *peer)
{
    uint8_t pixels[65 * 2 * 4] = {0};
    n2t_image_rgba im = {65, 2, pixels};
    n2t_image_view v = {0};
    assert(!n2t_image_resize(&v, &im, 65, 2));
    n2t_image_output o = {.client = client, .surface = 7, .shm = true};
    n2t_shm mapped[2] = {0};
    for (unsigned seq = 1; seq <= 3; seq++) {
        unsigned id = seq == 1 ? 1 : 2;
        pixels[516] = seq;
        if (seq == 3) {
            n2t_image_release(&o, 99);
            assert(n2t_image_present(&o, &v) == -EAGAIN && !n2t_client_want_write(client));
            assert(((uint8_t *)mapped[0].data)[516] == 1 && ((uint8_t *)mapped[1].data)[516] == 2);
            release(&o, peer, 2);
            n2t_shm_destroy(&mapped[1]);
        }
        int count = seq == 1 ? 2 : 1;
        assert(n2t_image_present(&o, &v) == count && !n2t_client_flush(client, 1000));
        packet m = receive(peer, N2T_OP_SHM_ATTACH);
        n2t_shm_attach a;
        assert(n2t_decode_shm_attach(&a, m.p, m.len) == (int)m.len);
        assert(a.buffer_id == id && a.size == sizeof pixels && a.stride == 260);
        assert(!n2t_image_map(m.fd, a.size, 0, &mapped[id - 1]));
        assert(((uint8_t *)mapped[id - 1].data)[516] == seq);
        for (int i = 0; i < count; i++) {
            m = receive(peer, N2T_OP_SHM_DAMAGE);
            n2t_shm_damage d;
            assert(n2t_decode_shm_damage(&d, m.p, m.len) == (int)m.len);
            assert(d.sequence == seq && d.buffer_id == id && d.y == 0 && d.h == 2);
            assert(i == count - 1 ? d.x == 64 && d.w == 1 : d.x == 0 && d.w == 64);
        }
        commit(peer, seq);
    }
    for (unsigned i = 0; i < 2; i++) {
        release(&o, peer, i + 1);
        n2t_shm_destroy(&mapped[i]);
    }
    assert(!n2t_image_present(&o, &v) && !n2t_client_want_write(client));
    n2t_image_output_free(&o);
    n2t_image_free(&v.frame);
}

/* Optional test double for pipe-only hosts. Link with --wrap for these
 * three transport calls to exercise the client framing and SHM damage
 * path while handing the duplicate descriptor directly to the peer. */
#ifdef N2T_IMAGE_TEST_FD_STUB
static int pending_fd = -1;

unsigned __wrap_n2t_transport_capabilities(const n2t_transport *t)
{
    (void)t;
    return N2T_TRANSPORT_CAP_STREAM | N2T_TRANSPORT_CAP_LOCAL | N2T_TRANSPORT_CAP_FD_PASSING;
}

int __wrap_n2t_transport_send_fd(n2t_transport *t, int fd)
{
    (void)t;
    assert(pending_fd == -1);
    pending_fd = dup(fd);
    assert(pending_fd >= 0);
    return 1;
}

int __wrap_n2t_transport_recv_fd(n2t_transport *t, int *fd)
{
    (void)t;
    assert(pending_fd >= 0);
    *fd = pending_fd;
    pending_fd = -1;
    return 1;
}
#endif

static uint64_t handshake_reply(n2t_client *peer, uint32_t limit, bool shm)
{
    uint64_t caps = N2T_CAP_RASTER_TILE | N2T_CAP_DRAW_LIST;
    if (shm)
        caps |= N2T_CAP_SHM;
    n2t_hello_ack ack = {N2T_MAGIC_U32, N2T_VERSION_MAJOR, N2T_VERSION_MINOR, caps,
                         N2T_CLIENT_ROLE_PLUGIN, 1};
    n2t_capabilities limits = {caps, limit};
    uint16_t ops[] = {N2T_OP_HELLO_ACK, N2T_OP_CAPABILITIES};
    for (int i = 0; i < 2; i++) {
        uint8_t buf[64], *p = buf + N2T_HEADER_SIZE;
        int n = i ? n2t_encode_capabilities(p, sizeof buf - N2T_HEADER_SIZE, &limits)
                  : n2t_encode_hello_ack(p, sizeof buf - N2T_HEADER_SIZE, &ack);
        assert(n > 0 && n2t_encode_header(buf, sizeof buf, &(n2t_header){n, ops[i], 0, 0}) > 0);
        assert(write(n2t_client_write_fd(peer), buf, N2T_HEADER_SIZE + n) == N2T_HEADER_SIZE + n);
    }
    return caps;
}

static void negotiate(n2t_client *client, n2t_client *peer, uint32_t limit, bool shm)
{
    uint64_t caps = handshake_reply(peer, limit, shm);
    assert(!n2t_client_handshake(client, N2T_CLIENT_ROLE_PLUGIN, caps, "image-test"));
    for (int i = 0; i < 2; i++) {
        packet m;
        assert(n2t_client_step(peer, 1000) == 1);
        assert(n2t_client_poll_frame(peer, &m.h, &m.p, &m.len, &m.fd) == 1);
    }
}

static void test_small_raster(n2t_client *client, n2t_client *peer, uint32_t limit)
{
    uint8_t pixels[16 * 16 * 4] = {0};
    n2t_image_rgba im = {16, 16, pixels};
    viewer a = {.out = {.client = client, .surface = 7}, .hud = true,
                .name = "a-long-image-name-for-the-title.bmp"};
    assert(!n2t_image_resize(&a.view, &im, 16, 16));
    assert(!title(&a) && a.out.hud_name);
    int count = n2t_image_present(&a.out, &a.view);
    assert(count > 0 && !n2t_client_flush(client, 1000));
    if (limit == 88)
        receive(peer, N2T_OP_SURFACE_TITLE);
    unsigned total = 0;
    for (int i = 0; i < count; i++) {
        packet m = receive(peer, N2T_OP_RASTER_TILE);
        n2t_raster_tile t;
        assert(m.len <= limit && n2t_decode_raster_tile(&t, m.p, m.len) == (int)m.len);
        total += t.pixels.len;
    }
    assert(total == sizeof pixels);
    packet clear = receive(peer, N2T_OP_DRAW_LIST);
    assert(clear.len == 4 && !memcmp(clear.p, "\0\0\0\0", 4));
    commit(peer, 1);
    n2t_image_free(&a.view.frame);
}

static void test_hud_zoom(n2t_client *client, n2t_client *peer)
{
    negotiate(client, peer, 90, false);
    n2t_image_rgba im = {1, 1, (uint8_t[4]){0}};
    n2t_image_view v = {0};
    n2t_image_output o = {.client = client, .surface = 7, .hud_name = "image.bmp"};
    assert(!n2t_image_resize(&v, &im, 1, 1));
    assert(n2t_image_present(&o, &v) == 1 && !n2t_client_flush(client, 1000));
    receive(peer, N2T_OP_RASTER_TILE);
    assert(receive(peer, N2T_OP_DRAW_LIST).len == 90);
    commit(peer, 1);

    n2t_image_zoom(&v, 10); /* 100.0% becomes 1000.0%, requiring 91 bytes. */
    assert(!n2t_image_present(&o, &v) && !n2t_client_flush(client, 1000));
    packet clear = receive(peer, N2T_OP_DRAW_LIST);
    assert(clear.len == 4 && !memcmp(clear.p, "\0\0\0\0", 4));
    commit(peer, 2);
    n2t_image_free(&v.frame);
}

#if defined(N2T_HAVE_LANDLOCK) && defined(SYS_memfd_create)
static bool deny_memfd;

int memfd_create(const char *name, unsigned flags)
{
    if (!deny_memfd)
        return syscall(SYS_memfd_create, name, flags);
    errno = EPERM;
    return -1;
}

static void test_denied_shm(n2t_client *client, n2t_client *peer)
{
    if (syscall(__NR_landlock_create_ruleset, NULL, 0, LANDLOCK_CREATE_RULESET_VERSION) < 0)
        return;
    negotiate(client, peer, 4096, true);
    assert(!n2t_sandbox_no_fs());
    deny_memfd = true;
    uint8_t pixels[64 * 64 * 4] = {0};
    n2t_image_rgba im = {64, 64, pixels};
    n2t_image_view v = {0};
    n2t_image_output o = {.client = client, .surface = 7, .shm = true};
    assert(!n2t_image_resize(&v, &im, 64, 64));
    int count = n2t_image_present(&o, &v);
    assert(count > 1 && !o.shm && !n2t_client_flush(client, 1000));
    unsigned rows = 0;
    for (int i = 0; i < count; i++) {
        packet m = receive(peer, N2T_OP_RASTER_TILE);
        n2t_raster_tile t;
        assert(m.len <= 4096 && n2t_decode_raster_tile(&t, m.p, m.len) == (int)m.len);
        assert(!t.x && t.y == (int)rows && t.w == 64 && t.h && t.pixels.len == 256 * t.h);
        rows += t.h;
    }
    assert(rows == 64);
    commit(peer, 1);
    n2t_image_free(&v.frame);
}
#endif

static bool clients(n2t_client **client, n2t_client **peer)
{
    n2t_transport *a, *b;
    int rc = n2t_transport_socketpair(&a, &b);
    if (rc == -EPERM || rc == -EACCES) {
        /* Restricted environments may allow pipes but deny Unix sockets. */
        fprintf(stderr, "Unix transport unavailable, using pipes (%s)\n",
                strerror(-rc));
        int ab[2], ba[2];
        assert(!pipe(ab) && !pipe(ba));
        a = n2t_transport_stdio_open(ba[0], ab[1]);
        b = n2t_transport_stdio_open(ab[0], ba[1]);
    } else
        assert(!rc);
    *client = n2t_client_from_transport(a);
    *peer = n2t_client_from_transport(b);
    assert(*client && *peer);
    return !rc;
}

int main(void)
{
    test_view();
    n2t_client *client, *peer;
    if (clients(&client, &peer)) {
        viewer a = {.name = "test.bmp", .out = {.client = client}};
        handshake_reply(peer, 4096, false);
        assert(!shutdown(n2t_client_write_fd(peer), SHUT_WR));
        assert(run(&a, false, true) == -ECONNRESET && n2t_client_get_info(client));
    }
    n2t_client_destroy(client);
    n2t_client_destroy(peer);
    clients(&client, &peer);
    test_tiles(client, peer, 0);
    test_tiles(client, peer, N2T_FLAG_COMPRESSED_LZ4);
    test_tiles(client, peer, N2T_FLAG_COMPRESSED_ZSTD);
    test_ring(client, peer);
    negotiate(client, peer, 344, false);
    test_files(client);
    n2t_client_destroy(client);
    n2t_client_destroy(peer);

    clients(&client, &peer);
    test_hud_zoom(client, peer);
    n2t_client_destroy(client);
    n2t_client_destroy(peer);

    const uint32_t limits[] = {32, 88};
    for (size_t i = 0; i < sizeof limits / sizeof limits[0]; i++) {
        uint32_t limit = limits[i];
        bool local = clients(&client, &peer);
#ifdef N2T_IMAGE_TEST_FD_STUB
        local = true;
#endif
        negotiate(client, peer, limit, local);
        test_small_raster(client, peer, limit);
        if (local && limit == 88)
            test_shm(client, peer);
        n2t_client_destroy(client);
        n2t_client_destroy(peer);
    }
#if defined(N2T_HAVE_LANDLOCK) && defined(SYS_memfd_create)
    if (clients(&client, &peer))
        test_denied_shm(client, peer);
    n2t_client_destroy(client);
    n2t_client_destroy(peer);
#endif
    puts("image tests passed");
    return 0;
}
