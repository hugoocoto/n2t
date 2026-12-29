#include "image_core.h"
#include "../../gui/n2t_theme.h"
#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef N2T_HAVE_LIBPNG
#include <png.h>
#endif

void n2t_image_free(n2t_image_rgba *im)
{
    free(im->pixels);
    *im = (n2t_image_rgba){0};
}

static int allocate(n2t_image_rgba *im, uint32_t w, uint32_t h)
{
    if (!w || !h || (uint64_t)w * h > 128u * 1024 * 1024)
        return -EINVAL;
    uint8_t *pixels = malloc((size_t)w * h * 4);
    if (!pixels)
        return -ENOMEM;
    *im = (n2t_image_rgba){w, h, pixels};
    return 0;
}

static int number(FILE *f)
{
    int c;
    do {
        c = getc(f);
        if (c == '#')
            while (c != EOF && c != '\n')
                c = getc(f);
    } while (isspace(c));
    if (!isdigit(c))
        return -1;
    int n = 0;
    do {
        if (n > 100000000)
            return -1;
        n = n * 10 + c - '0';
        c = getc(f);
    } while (isdigit(c));
    if (c != EOF && !isspace(c) && c != '#')
        return -1;
    if (c != EOF)
        ungetc(c, f);
    return n;
}

static int ppm(FILE *f, n2t_image_rgba *im, bool binary)
{
    if (!isspace(getc(f)))
        return -EINVAL;
    int w = number(f), h = number(f), max = number(f);
    int sep = getc(f);
    if (w <= 0 || h <= 0 || max <= 0 || max > 65535 || !isspace(sep))
        return -EINVAL;
    int rc = allocate(im, w, h);
    if (rc)
        return rc;
    if (binary && sep == '\r') {
        /* Accept CRLF only when the extra byte leaves exactly one complete raster. */
        long start = ftell(f), bytes = (long)w * h * (max > 255 ? 6 : 3);
        if (start >= 0 && !fseek(f, 0, SEEK_END)) {
            long end = ftell(f);
            if (fseek(f, start, SEEK_SET))
                return -EIO;
            if (end > start && end - start == bytes + 1) {
                int c = getc(f);
                if (c != '\n' && c != EOF)
                    ungetc(c, f);
            }
        }
    }
    uint8_t *p = im->pixels;
    for (size_t i = 0; i < (size_t)w * h; ++i) {
        for (int j = 0; j < 3; j++) {
            int n = binary ? getc(f) : number(f);
            if (binary && max > 255) {
                int lo = getc(f);
                if (lo == EOF)
                    return -EINVAL;
                n = n * 256 + lo;
            }
            if (n < 0 || n > max)
                return -EINVAL;
            *p++ = (uint8_t)((n * 255 + max / 2) / max);
        }
        *p++ = 255;
    }
    return 0;
}

static uint32_t le16(const uint8_t *p) { return p[0] + 256u * p[1]; }
static uint32_t le32(const uint8_t *p) { return le16(p) | (le16(p + 2) << 16); }

/* BMP and true-color TGA share BGR(A) samples and row orientation. */
static int bgr(FILE *f, n2t_image_rgba *im, bool bmp)
{
    uint8_t b[54];
    size_t len = bmp ? 54 : 18;
    if (fread(b, 1, len, f) != len)
        return -EINVAL;
    uint32_t w, h, bits, offset;
    bool top, right = false;
    if (bmp) {
        uint32_t dib = le32(b + 14);
        offset = le32(b + 10);
        if (dib < 40 || offset < 14 || dib > offset - 14 || le16(b + 26) != 1 || le32(b + 30))
            return -EINVAL;
        w = le32(b + 18);
        h = le32(b + 22);
        top = h > INT32_MAX;
        if (top)
            h = 0u - h;
        bits = le16(b + 28);
    } else {
        if (b[1] || b[2] != 2 || (b[17] & 0xc0))
            return -EINVAL;
        offset = 18 + b[0];
        w = le16(b + 12);
        h = le16(b + 14);
        bits = b[16];
        top = b[17] & 32;
        right = b[17] & 16;
    }
    if ((bits != 24 && bits != 32) || fseek(f, offset, SEEK_SET))
        return -EINVAL;
    int rc = allocate(im, w, h);
    if (rc)
        return rc;
    unsigned step = bits / 8, pad = bmp ? (4 - w * step % 4) % 4 : 0;
    for (uint32_t y = 0; y < h; y++) {
        uint8_t *row = im->pixels + 4 * w * (top ? y : h - y - 1);
        for (uint32_t x = 0; x < w; x++) {
            if (fread(b, 1, step, f) != step)
                return -EINVAL;
            uint8_t *p = row + 4 * (right ? w - x - 1 : x);
            p[0] = b[2];
            p[1] = b[1];
            p[2] = b[0];
            p[3] = !bmp && step == 4 ? b[3] : 255;
        }
        if (fread(b, 1, pad, f) != pad)
            return -EINVAL;
    }
    return 0;
}

#ifdef N2T_HAVE_LIBPNG
static int read_png(FILE *f, n2t_image_rgba *im)
{
    /* The simplified reader can succeed before reading the end chunk. */
    uint8_t end[12];
    if (fseek(f, -12, SEEK_END) || fread(end, 1, 12, f) != 12 ||
        memcmp(end, "\0\0\0\0IEND\xae\x42\x60\x82", 12))
        return -EINVAL;
    rewind(f);
    png_image png = {.version = PNG_IMAGE_VERSION};
    int rc = -EINVAL;
    if (png_image_begin_read_from_stdio(&png, f)) {
        png.format = PNG_FORMAT_RGBA;
        rc = allocate(im, png.width, png.height);
        if (!rc && !png_image_finish_read(&png, NULL, im->pixels, 0, NULL))
            rc = -EINVAL;
    }
    png_image_free(&png);
    return rc;
}
#endif

int n2t_image_decode(FILE *f, n2t_image_rgba *out)
{
    *out = (n2t_image_rgba){0};
    int a = getc(f), b = getc(f), rc;
    if (a == 'P' && (b == '3' || b == '6'))
        rc = ppm(f, out, b == '6');
    else {
        rewind(f);
#ifdef N2T_HAVE_LIBPNG
        if (a == 137 && b == 'P')
            rc = read_png(f, out);
        else
#endif
            rc = bgr(f, out, a == 'B' && b == 'M');
    }
    if (ferror(f))
        rc = -EIO;
    if (rc)
        n2t_image_free(out);
    return rc;
}

int n2t_image_load(const char *path, n2t_image_rgba *out)
{
    *out = (n2t_image_rgba){0};
    FILE *f = fopen(path, "rb");
    if (!f)
        return -errno;
    int rc = n2t_image_decode(f, out);
    fclose(f);
    return rc;
}

static double clamp(double x, double limit)
{
    if (limit <= 0)
        return 0;
    return x < -limit ? -limit : x > limit ? limit : x;
}

void n2t_image_pan(n2t_image_view *v, double dx, double dy)
{
    if (!isfinite(dx) || !isfinite(dy))
        return;
    v->pan_x = clamp(v->pan_x + dx, (v->source->width * v->zoom - v->frame.width) / 2);
    v->pan_y = clamp(v->pan_y + dy, (v->source->height * v->zoom - v->frame.height) / 2);
}

static double fit_scale(const n2t_image_view *v)
{
    double x = (double)v->frame.width / v->source->width;
    double y = (double)v->frame.height / v->source->height;
    return x < y ? x : y;
}

void n2t_image_zoom(n2t_image_view *v, double factor)
{
    if (!isfinite(factor) || factor <= 0)
        return;
    double z = v->zoom * factor;
    double fit = fit_scale(v);
    double min = fit < 1.0 / 64 ? fit : 1.0 / 64;
    double max = fit > 256 ? fit : 256;
    if (z > max)
        z = max;
    if (z < min)
        z = min;
    v->pan_x *= z / v->zoom;
    v->pan_y *= z / v->zoom;
    v->zoom = z;
    n2t_image_pan(v, 0, 0);
}

void n2t_image_reset(n2t_image_view *v)
{
    v->pan_x = v->pan_y = 0;
    v->zoom = 1;
}

void n2t_image_fit(n2t_image_view *v)
{
    n2t_image_reset(v);
    v->zoom = fit_scale(v);
}

int n2t_image_resize(n2t_image_view *v, const n2t_image_rgba *source, uint32_t w, uint32_t h)
{
    if ((uint64_t)w * h > 4096u * 4096 || !source || !source->pixels || !source->width ||
        !source->height)
        return -EINVAL;
    n2t_image_rgba frame;
    int rc = allocate(&frame, w, h);
    if (rc)
        return rc;
    n2t_image_free(&v->frame);
    *v = (n2t_image_view){.source = source, .frame = frame};
    n2t_image_fit(v);
    return 0;
}

static int render(n2t_image_view *v, n2t_image_emit emit, void *ctx, uint32_t limit)
{
    const n2t_image_rgba *im = v->source;
    uint32_t w = v->frame.width, h = v->frame.height;
    if (!w || !h)
        return -EINVAL;
    if (limit < 26 + 4)
        return -EMSGSIZE;
    uint32_t pixels = (limit - 26) / 4;
    uint32_t width = w < N2T_IMAGE_TILE ? w : N2T_IMAGE_TILE;
    if (width > pixels)
        width = pixels;
    uint32_t height = pixels / width;
    if (height > N2T_IMAGE_TILE)
        height = N2T_IMAGE_TILE;
    double left = (w - im->width * v->zoom) / 2 - v->pan_x;
    double top = (h - im->height * v->zoom) / 2 - v->pan_y;
    uint8_t tile[4 * N2T_IMAGE_TILE * N2T_IMAGE_TILE];
    uint32_t bg = n2t_theme_env().bg;
    uint8_t background[] = {n2t_rgba_r(bg), n2t_rgba_g(bg), n2t_rgba_b(bg), 255};
    int count = 0;
    for (uint32_t y = 0; y < h; y += height) {
        uint32_t th = h - y < height ? h - y : height;
        for (uint32_t x = 0; x < w; x += width) {
            uint32_t tw = w - x < width ? w - x : width;
            bool dirty = !v->valid;
            for (uint32_t j = 0; j < th; j++) {
                double sy = (y + j + 0.5 - top) / v->zoom;
                uint8_t *row = tile + 4 * j * tw;
                for (uint32_t i = 0; i < tw; i++) {
                    double sx = (x + i + 0.5 - left) / v->zoom;
                    const uint8_t *p = background;
                    if (sx >= 0 && sx < im->width && sy >= 0 && sy < im->height)
                        p = im->pixels + 4 * ((size_t)sy * im->width + (size_t)sx);
                    memcpy(row + 4 * i, p, 4);
                }
                uint8_t *old = v->frame.pixels + 4 * ((y + j) * w + x);
                if (!v->valid || memcmp(old, row, 4 * tw)) {
                    memcpy(old, row, 4 * tw);
                    dirty = true;
                }
            }
            if (!dirty)
                continue;
            n2t_raster_tile t = {x, y, tw, th, N2T_PIXEL_FORMAT_RGBA8, 4 * tw, {tile, 4 * tw * th}};
            int rc = emit(ctx, &t);
            if (rc) {
                v->valid = false;
                return rc;
            }
            count++;
        }
    }
    v->valid = true;
    return count;
}

int n2t_image_render(n2t_image_view *v, n2t_image_emit emit, void *ctx)
{
    return render(v, emit, ctx, N2T_MAX_PAYLOAD_LEN);
}

typedef struct {
    n2t_image_output *out;
    uint32_t w, h;
    unsigned id;
    size_t queued;
} submission;

static int send_tile(void *ctx, const n2t_raster_tile *t)
{
    submission *s = ctx;
    n2t_image_output *o = s->out;
    if (!o->shm) {
        /* Bound the client's transmit queue even with incompressible pixels. */
        if (s->queued >= 8u * 1024 * 1024) {
            int rc = n2t_client_flush(o->client, 10000);
            if (rc)
                return rc == -EAGAIN ? -ETIMEDOUT : rc;
            s->queued = 0;
        }
        s->queued += t->pixels.len + 64;
        return n2t_client_send_raster_tile(o->client, o->surface, t, o->compression);
    }

    uint32_t stride = 4 * s->w;
    size_t size = (size_t)stride * s->h;
    if (!s->id) {
        int id = n2t_image_acquire(o, size);
        if (id == -EACCES || id == -EPERM || id == -ENOSYS || id == -EROFS) {
            const n2t_client_info *info = n2t_client_get_info(o->client);
            if (info && (info->caps & N2T_CAP_RASTER_TILE))
                o->shm = false;
        }
        if (id < 0)
            return id;
        s->id = (unsigned)id;
        n2t_shm *buf = &o->buffers[id - 1];
        /* RELEASE removes the server's attachment. Attach once on the
         * first dirty tile of each frame, even when reusing the mapping. */
        n2t_shm_attach a = {id, 0, size, s->w, s->h, stride, N2T_PIXEL_FORMAT_RGBA8};
        int rc = n2t_client_send_shm_attach(o->client, o->surface, &a, buf->fd);
        if (rc)
            return rc;
    }
    n2t_shm *buf = &o->buffers[s->id - 1];
    uint8_t *dest = (uint8_t *)buf->data + t->y * stride + 4 * t->x;
    for (uint32_t j = 0; j < t->h; j++)
        memcpy(dest + j * stride, t->pixels.data + j * t->stride, t->stride);
    n2t_shm_damage d = {s->id, t->x, t->y, t->w, t->h, o->sequence + 1};
    return n2t_client_send_shm_damage(o->client, o->surface, &d);
}

static int hud(n2t_image_output *o, const n2t_image_view *v)
{
    n2t_theme theme = n2t_theme_env();
    const char *mode = o->shm                                       ? "SHM"
                       : o->compression == N2T_FLAG_COMPRESSED_LZ4  ? "LZ4"
                       : o->compression == N2T_FLAG_COMPRESSED_ZSTD ? "Zstd"
                                                                    : "raw";
    char line[384];
    size_t n = strlen(o->hud_name);
    if (n > 255) {
        n = 255;
        while (n && (o->hud_name[n] & 0xc0) == 0x80)
            n--;
    }
    snprintf(line, sizeof line, "%.*s   %ux%u   %.1f%%   %s", (int)n, o->hud_name, v->source->width,
             v->source->height, 100 * v->zoom, mode);
    n2t_draw_builder b;
    int rc = n2t_draw_builder_init(&b);
    if (!o->grid.cw)
        o->grid = n2t_grid_env();
    if (!rc)
        rc = n2t_grid_fill(&b, 0, 0, v->frame.width, o->grid.ch, theme.status_bg);
    if (!rc)
        rc = n2t_grid_text(&b, o->grid.cw, 0, line, theme.status_fg);
    const n2t_client_info *info = n2t_client_get_info(o->client);
    if (!rc && info && b.buf.len > info->max_payload_len)
        n2t_draw_builder_reset(&b);
    if (!rc && (!info || b.buf.len <= info->max_payload_len))
        rc = n2t_client_send_draw_list(o->client, o->surface, &b);
    n2t_draw_builder_free(&b);
    return rc;
}

int n2t_image_present(n2t_image_output *o, n2t_image_view *v)
{
    submission s = {o, v->frame.width, v->frame.height, 0, 0};
    if (o->shm && o->busy[0] && o->busy[1])
        return -EAGAIN;
    int count = o->shm ? n2t_image_render(v, send_tile, &s) : 0;
    /* SHM acquisition can fall back to raster, which needs smaller tiles. */
    if (!o->shm) {
        const n2t_client_info *info = n2t_client_get_info(o->client);
        count = render(v, send_tile, &s, info ? info->max_payload_len : N2T_MAX_PAYLOAD_LEN);
    }
    if (count < 0)
        return count;
    if (!count && (!o->hud_name || v->zoom == o->hud_zoom))
        return 0;
    int rc = o->hud_name ? hud(o, v) : 0;
    if (!rc)
        rc = n2t_client_frame_commit(o->client, o->surface, ++o->sequence);
    o->hud_zoom = v->zoom;
    return rc ? rc : count;
}

int n2t_image_acquire(n2t_image_output *o, size_t size)
{
    if (!size)
        return -EINVAL;
    unsigned slot = o->next;
    if (o->busy[slot])
        slot ^= 1;
    if (o->busy[slot])
        return -EAGAIN;
    n2t_shm *buf = &o->buffers[slot];
    if (buf->size != size) {
        n2t_shm_destroy(buf);
        int rc = n2t_shm_create(size, buf);
        if (rc)
            return rc;
    }
    o->busy[slot] = true;
    o->next = slot ^ 1;
    return (int)slot + 1;
}

void n2t_image_release(n2t_image_output *o, uint32_t id)
{
    if (id == 1 || id == 2)
        o->busy[id - 1] = false;
}

void n2t_image_output_free(n2t_image_output *o)
{
    for (unsigned i = 0; i < 2; i++)
        n2t_shm_destroy(&o->buffers[i]);
}
