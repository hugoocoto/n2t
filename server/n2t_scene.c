#define _FILE_OFFSET_BITS 64
#include "n2t_scene.h"
#include "n2t_pixels.h"
#include "n2t_platform.h"

#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

enum { MAX_SIDE = 16384 };

static bool valid_size(uint32_t w, uint32_t h, float scale)
{
    return w && h && w <= MAX_SIDE && h <= MAX_SIDE && isfinite(scale) && scale > 0;
}

int n2t_scene_init(n2t_surface *s, uint32_t id, uint32_t session_id,
                   uint32_t owner, const n2t_surface_create *m)
{
    if (!s || !id || !session_id || !m || !valid_size(m->width, m->height, m->scale))
        return -EINVAL;
    *s = (n2t_surface){
        .surface_id = id, .session_id = session_id, .owner_client_id = owner,
        .width = m->width, .height = m->height, .scale = m->scale
    };
    return 0;
}

int n2t_scene_set_title(n2t_surface *s, n2t_string title)
{
    if (!s || title.len > N2T_MAX_PAYLOAD_LEN - 4 ||
        (title.len && (!title.data || memchr(title.data, 0, title.len))))
        return -EINVAL;
    char *copy = strndup(title.data ? title.data : "", title.len);
    if (!copy)
        return -ENOMEM;
    free(s->title);
    s->title = copy;
    return 0;
}

static void finish_damage(n2t_surface *s)
{
    s->has_pending_damage = false;
    s->pending_damage_seq = 0;
    for (n2t_scene_buffer *b = s->buffers; b; b = b->next) {
        if (b->in_use) {
            b->release_pending = true;
            b->in_use = false;
        }
    }
}

static void discard_updates(n2t_surface *s)
{
    free(s->pending.draw_payload);
    n2t_pixels_release(s->pending.rgba);
    s->pending = (n2t_scene_frame){0};
    finish_damage(s);
}

static void clear_resize_history(n2t_surface *s)
{
    s->resize_count = 0;
    s->retired_count = 0;
}

void n2t_scene_discard(n2t_surface *s)
{
    discard_updates(s);
    clear_resize_history(s);
}

int n2t_scene_configure(n2t_surface *s, const n2t_surface_configure *m)
{
    if (!s || !m || !valid_size(m->width, m->height, m->scale))
        return -EINVAL;
    if (m->width != s->width || m->height != s->height) {
        s->old_sizes[s->resize_count++ % N2T_SCENE_RESIZE_HISTORY] =
            (n2t_scene_extent){s->width, s->height};
        for (n2t_scene_buffer *b = s->buffers; b; b = b->next) {
            if (b->in_use) {
                s->retired[s->retired_count++ % N2T_SCENE_RESIZE_HISTORY] =
                    (n2t_scene_retired_buffer){b->info.buffer_id, b->info.width,
                                              b->info.height, s->pending_damage_seq,
                                              s->resize_count};
            }
        }
        discard_updates(s);
        n2t_pixels_release(s->committed.rgba);
        s->committed.rgba = NULL;
        s->committed.raster_damage = (n2t_scene_rect){0};
        s->committed.regions.count = 0;
        s->raster_base_seq = 0;
        s->width = m->width;
        s->height = m->height;
    }
    s->scale = m->scale;
    return 0;
}

int n2t_scene_draw_list(n2t_surface *s, const n2t_draw_list *m)
{
    if (!s || !m || (m->commands.len && !m->commands.data))
        return -EINVAL;
    n2t_scene_frame *p = &s->pending;
    uint32_t start = p->draw_len ? p->draw_len : 4;
    if (m->commands.len > N2T_MAX_PAYLOAD_LEN - start)
        return -EMSGSIZE;
    uint32_t len = start + m->commands.len;
    uint8_t *data = realloc(p->draw_payload, len);
    if (!data)
        return -ENOMEM;
    if (m->commands.len)
        memcpy(data + start, m->commands.data, m->commands.len);
    for (unsigned i = 0; i < 4; ++i)
        data[i] = (uint8_t)((len - 4) >> (8 * i));
    p->draw_payload = data;
    p->draw_len = len;
    return 0;
}

static unsigned pixel_size(uint16_t format)
{
    switch (format) {
    case N2T_PIXEL_FORMAT_RGBA8:
    case N2T_PIXEL_FORMAT_BGRA8: return 4;
    case N2T_PIXEL_FORMAT_RGB8: return 3;
    default: return 0;
    }
}

static bool fits(uint32_t width, uint32_t height, int32_t x, int32_t y,
                 uint32_t w, uint32_t h)
{
    return x >= 0 && y >= 0 && w && h && w <= width && h <= height
        && (uint32_t)x <= width - w && (uint32_t)y <= height - h;
}

static bool fits_before_resize(const n2t_surface *s, uint64_t resize, int32_t x,
                               int32_t y, uint32_t w, uint32_t h)
{
    for (uint64_t i = resize; i && s->resize_count - i < N2T_SCENE_RESIZE_HISTORY; --i) {
        n2t_scene_extent size = s->old_sizes[(i - 1) % N2T_SCENE_RESIZE_HISTORY];
        if (fits(size.width, size.height, x, y, w, h))
            return true;
    }
    return false;
}

/* A valid surface fits four bytes per pixel, so signed differences of
 * two rectangle areas fit even when the rectangles overlap. */
static int64_t area(n2t_scene_rect r)
{
    return (int64_t)r.w * r.h;
}

static void record_damage(n2t_scene_frame *frame, uint32_t x, uint32_t y,
                          uint32_t w, uint32_t h)
{
    n2t_scene_rect write = {x, y, w, h};
    frame->raster_damage = frame->raster_damage.w
        ? n2t_scene_bounds(frame->raster_damage, write) : write;
    n2t_scene_regions *regions = &frame->regions;
    n2t_scene_rect *r = regions->rects;
    int64_t growth = INT64_MAX;
    unsigned best = 0;
    for (unsigned i = 0; i < regions->count; ++i) {
        n2t_scene_rect box = n2t_scene_bounds(r[i], write);
        int64_t extra = area(box) - area(r[i]) - area(write);
        if (extra <= 0) {
            r[i] = box;
            return;
        }
        if (extra < growth) {
            growth = extra;
            best = i;
        }
    }
    if (regions->count < N2T_SCENE_MAX_REGIONS) {
        r[regions->count++] = write;
        return;
    }

    /* A distant write may be cheaper to keep separate. Only at capacity,
     * also consider freeing a slot by merging two earlier regions. */
    unsigned other = regions->count;
    for (unsigned i = 0; i < regions->count; ++i) {
        for (unsigned j = i + 1; j < regions->count; ++j) {
            int64_t extra = area(n2t_scene_bounds(r[i], r[j])) - area(r[i]) - area(r[j]);
            if (extra < growth) {
                growth = extra;
                best = i;
                other = j;
            }
        }
    }
    if (other == regions->count) {
        r[best] = n2t_scene_bounds(r[best], write);
    } else {
        r[best] = n2t_scene_bounds(r[best], r[other]);
        memmove(r + other, r + other + 1, (regions->count - other - 1) * sizeof *r);
        r[regions->count - 1] = write;
    }
}

/* Seed only the rows outside a full-width write. Fresh allocations
 * already have transparent pixels when there is no previous image. */
static void preserve_rows(n2t_surface *s, uint8_t *pixels, uint32_t y, uint32_t h)
{
    if (!s->committed.rgba)
        return;
    size_t stride = (size_t)s->width * 4;
    if (y)
        memcpy(pixels, s->committed.rgba, stride * y);
    if (y + h < s->height) {
        size_t end = stride * (y + h);
        memcpy(pixels + end, s->committed.rgba + end, stride * s->height - end);
    }
}

void n2t_pixels_stage_rows(n2t_surface *s, uint8_t *pixels, uint16_t format,
                           uint32_t y, uint32_t h)
{
    if (format == N2T_PIXEL_FORMAT_BGRA8) {
        size_t stride = (size_t)s->width * 4;
        for (size_t i = stride * y; i < stride * (y + h); i += 4) {
            uint8_t blue = pixels[i];
            pixels[i] = pixels[i + 2];
            pixels[i + 2] = blue;
        }
    }
    preserve_rows(s, pixels, y, h);
    s->pending.rgba = pixels;
    record_damage(&s->pending, 0, y, s->width, h);
}

/* Only a partial first write needs pixels from the previous frame. */
static int paint(n2t_surface *s, uint32_t x, uint32_t y, uint32_t w, uint32_t h,
                 uint16_t format, uint32_t stride, const uint8_t *src)
{
    if (!s->pending.rgba) {
        size_t size = (size_t)s->width * s->height * 4;
        s->pending.rgba = n2t_pixels_alloc(size);
        if (!s->pending.rgba)
            return -ENOMEM;
        if (w == s->width)
            preserve_rows(s, s->pending.rgba, y, h);
        else if (s->committed.rgba)
            memcpy(s->pending.rgba, s->committed.rgba, size);
    }
    unsigned step = pixel_size(format);
    unsigned red = format == N2T_PIXEL_FORMAT_BGRA8 ? 2 : 0;
    for (uint32_t row = 0; row < h; ++row) {
        uint8_t *dst = s->pending.rgba + ((size_t)(y + row) * s->width + x) * 4;
        const uint8_t *p = src + (size_t)row * stride;
        if (format == N2T_PIXEL_FORMAT_RGBA8) {
            memcpy(dst, p, w * 4);
            continue;
        }
        for (uint32_t col = 0; col < w; ++col, dst += 4, p += step) {
            dst[0] = p[red];
            dst[1] = p[1];
            dst[2] = p[2 - red];
            dst[3] = step == 4 ? p[3] : 255;
        }
    }
    record_damage(&s->pending, x, y, w, h);
    return 0;
}

int n2t_scene_raster_tile(n2t_surface *s, const n2t_raster_tile *m)
{
    if (!s || !m)
        return -EINVAL;
    unsigned step = pixel_size(m->format);
    if (!step || m->stride < (uint64_t)m->w * step || !m->pixels.data ||
        m->pixels.len > N2T_MAX_PAYLOAD_LEN ||
        m->pixels.len != (uint64_t)m->stride * m->h)
        return -EINVAL;
    if (!fits(s->width, s->height, m->x, m->y, m->w, m->h))
        return fits_before_resize(s, s->resize_count, m->x, m->y, m->w, m->h) ? 0 : -EINVAL;
    return paint(s, m->x, m->y, m->w, m->h, m->format, m->stride, m->pixels.data);
}

static n2t_scene_buffer *find_buffer(n2t_surface *s, uint32_t id)
{
    for (n2t_scene_buffer *b = s->buffers; b; b = b->next)
        if (b->info.buffer_id == id)
            return b;
    return NULL;
}

static n2t_scene_retired_buffer *find_retired(n2t_surface *s, uint32_t id)
{
    if (!id)
        return NULL;
    for (uint64_t i = s->retired_count;
         i && s->retired_count - i < N2T_SCENE_RESIZE_HISTORY; --i) {
        n2t_scene_retired_buffer *b = &s->retired[(i - 1) % N2T_SCENE_RESIZE_HISTORY];
        if (b->id == id)
            return b;
    }
    return NULL;
}

int n2t_scene_shm_attach(n2t_surface *s, const n2t_shm_attach *m, int fd)
{
    if (!s || !m || fd < 0 || !m->buffer_id || !m->width || !m->height)
        return -EINVAL;
    unsigned step = pixel_size(m->format);
    if (!step || (uint64_t)m->width * step > m->stride ||
        (uint64_t)m->stride * m->height > m->size)
        return -EINVAL;
    if (find_buffer(s, m->buffer_id))
        return -EEXIST;
    struct stat st;
    if (fstat(fd, &st) < 0)
        return -errno;
    if (!S_ISREG(st.st_mode) || st.st_size < 0 || m->offset > (uint64_t)st.st_size ||
        m->size > (uint64_t)st.st_size - m->offset)
        return -EINVAL;
    n2t_scene_buffer *b = calloc(1, sizeof *b);
    if (!b)
        return -ENOMEM;
    b->info = *m;
    b->fd = fd;
    b->next = s->buffers;
    s->buffers = b;
    n2t_scene_retired_buffer *retired = find_retired(s, m->buffer_id);
    if (retired)
        retired->id = 0;
    return 0;
}

static int read_damage(int fd, uint8_t *pixels, size_t size, uint64_t offset)
{
    const size_t max_read = SSIZE_MAX;
    while (size) {
        ssize_t n = pread(fd, pixels, size < max_read ? size : max_read, offset);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return n ? -errno : -EIO;
        size -= (size_t)n;
        pixels += n;
        offset += (size_t)n;
    }
    return 0;
}

/* pread avoids SIGBUS on a truncated backing file. Read the whole dirty
 * rectangle before touching staging so an I/O failure leaves it intact. */
static int copy_damage(n2t_surface *s, n2t_scene_buffer *b, const n2t_shm_damage *m,
                       size_t *pressure_bytes)
{
    const n2t_shm_attach *a = &b->info;
    unsigned step = pixel_size(a->format);
    uint32_t row_bytes = m->w * step;
    /* Full-width four-channel rows can go straight into staging. Keep it
     * private until every row has arrived, including for padded buffers. */
    bool direct = !s->pending.rgba && step == 4 && m->w == s->width;
    size_t bytes = (size_t)row_bytes * m->h;
    size_t staging = s->pending.rgba ? 0 : (size_t)s->width * s->height * 4;
    size_t needed = staging + (direct ? 0 : bytes);
    uint8_t *base = direct ? n2t_pixels_alloc(staging) : malloc(bytes);
    if (!base) {
        if (pressure_bytes)
            *pressure_bytes = needed;
        return -ENOMEM;
    }
    uint8_t *pixels = direct ? base + (size_t)m->y * row_bytes : base;
    uint64_t offset = a->offset + (uint64_t)m->y * a->stride + (uint64_t)m->x * step;
    uint64_t span = (uint64_t)(m->h - 1) * a->stride + row_bytes;
    /* A peer can space rows gigabytes apart. Batch up to the widest RGBA stride. */
    bool per_row = a->stride > MAX_SIDE * 4;
    size_t chunk = row_bytes == a->stride ? bytes : row_bytes;
    int rc = 0;
    for (size_t pos = 0; pos < bytes && !rc; pos += chunk) {
        if (!pos || per_row)
            rc = n2t_plat_prepare_shared_read(b->fd, offset, per_row ? row_bytes : span);
        if (!rc)
            rc = read_damage(b->fd, pixels + pos, chunk, offset);
        offset += a->stride;
    }
    if (direct) {
        if (rc) {
            n2t_pixels_release(base);
            return rc;
        }
        n2t_pixels_stage_rows(s, base, a->format, m->y, m->h);
        return 0;
    }
    if (!rc) {
        rc = paint(s, m->x, m->y, m->w, m->h, a->format, row_bytes, pixels);
        if (rc == -ENOMEM && pressure_bytes)
            *pressure_bytes = needed;
    }
    free(pixels);
    return rc;
}

static int check_damage_storage(const n2t_scene_buffer *b, const n2t_shm_damage *m)
{
    const n2t_shm_attach *a = &b->info;
    uint64_t end = a->offset + ((uint64_t)m->y + m->h - 1) * a->stride
        + ((uint64_t)m->x + m->w) * pixel_size(a->format);
    struct stat st;
    if (fstat(b->fd, &st) < 0)
        return -errno;
    return st.st_size >= 0 && end <= (uint64_t)st.st_size ? 0 : -EIO;
}

int n2t_scene_stage_damage(n2t_surface *s, const n2t_shm_damage *m, bool stale,
                           size_t *pressure_bytes)
{
    if (!s || !m || m->sequence <= s->committed_seq ||
        (s->has_pending_damage && s->pending_damage_seq != m->sequence))
        return -EINVAL;
    bool current = !stale && fits(s->width, s->height, m->x, m->y, m->w, m->h);
    if (!stale && !current && !fits_before_resize(s, s->resize_count, m->x, m->y, m->w, m->h))
        return -EINVAL;
    n2t_scene_buffer *b = find_buffer(s, m->buffer_id);
    if (!b || b->release_pending) {
        /* A deferred, validated submission can outlive the resize history. */
        if (!stale) {
            const n2t_scene_retired_buffer *retired = find_retired(s, m->buffer_id);
            if (!retired || retired->sequence != m->sequence)
                return -ENOENT;
            if (!fits(retired->width, retired->height, m->x, m->y, m->w, m->h) ||
                !fits_before_resize(s, retired->resize, m->x, m->y, m->w, m->h))
                return -EINVAL;
        }
        /* Resize already retired this attachment. Only its metadata survives. */
    } else {
        if (!fits(b->info.width, b->info.height, m->x, m->y, m->w, m->h))
            return -EINVAL;
        int rc = current ? copy_damage(s, b, m, pressure_bytes) : check_damage_storage(b, m);
        if (rc)
            return rc;
        b->in_use = true;
    }
    s->pending_damage_seq = m->sequence;
    s->has_pending_damage = true;
    return 0;
}

int n2t_scene_shm_damage(n2t_surface *s, const n2t_shm_damage *m)
{
    return n2t_scene_stage_damage(s, m, false, NULL);
}

bool n2t_scene_take_release(n2t_surface *s, n2t_shm_release *out)
{
    if (!s || !out)
        return false;
    for (n2t_scene_buffer **it = &s->buffers; *it; it = &(*it)->next) {
        n2t_scene_buffer *b = *it;
        if (b->release_pending) {
            out->buffer_id = b->info.buffer_id;
            *it = b->next;
            close(b->fd);
            free(b);
            return true;
        }
    }
    return false;
}

int n2t_scene_commit(n2t_surface *s, uint64_t sequence)
{
    uint8_t *retired;
    int rc = n2t_scene_commit_retire_draw(s, sequence, &retired);
    free(retired);
    return rc;
}

int n2t_scene_commit_retire_draw(n2t_surface *s, uint64_t sequence, uint8_t **retired)
{
    *retired = NULL;
    if (!s || sequence <= s->committed_seq ||
        (s->has_pending_damage && s->pending_damage_seq != sequence))
        return -EINVAL;
    if (s->pending.draw_payload) {
        *retired = s->committed.draw_payload;
        s->committed.draw_payload = s->pending.draw_payload;
        s->committed.draw_len = s->pending.draw_len;
    }
    s->raster_base_seq = s->pending.rgba && s->committed.rgba ? s->committed_seq : 0;
    s->committed.raster_damage = s->pending.raster_damage;
    s->committed.regions = s->pending.regions;
    if (s->pending.rgba) {
        n2t_pixels_release(s->committed.rgba);
        s->committed.rgba = s->pending.rgba;
        s->resize_count = 0;
    }
    s->pending = (n2t_scene_frame){0};
    s->committed_seq = sequence;
    finish_damage(s);
    s->retired_count = 0;
    return 0;
}

static void detach(n2t_surface *child)
{
    n2t_surface *parent = child->parent;
    if (child->prev)
        child->prev->next = child->next;
    else
        parent->first_child = child->next;
    if (child->next)
        child->next->prev = child->prev;
    else
        parent->last_child = child->prev;
    child->parent = child->prev = child->next = NULL;
    child->placement = (n2t_compose_embed){0};
}

void n2t_scene_destroy(n2t_surface *s)
{
    if (!s)
        return;
    if (s->parent)
        detach(s);
    while (s->first_child)
        detach(s->first_child);
    n2t_scene_discard(s);
    while (s->buffers) {
        n2t_scene_buffer *b = s->buffers;
        s->buffers = b->next;
        close(b->fd);
        free(b);
    }
    free(s->committed.draw_payload);
    n2t_pixels_release(s->committed.rgba);
    free(s->title);
    *s = (n2t_surface){0};
}

enum { MAX_DEPTH = 64 };

static bool fits_depth(const n2t_surface *s, unsigned depth)
{
    if (depth > MAX_DEPTH)
        return false;
    for (const n2t_surface *c = s->first_child; c; c = c->next)
        if (!fits_depth(c, depth + 1))
            return false;
    return true;
}

int n2t_scene_embed(n2t_surface *parent, n2t_surface *child, const n2t_compose_embed *m)
{
    if (!parent || !child || !m || !m->w || !m->h || !m->child_id ||
        m->child_id != child->surface_id || parent->session_id != child->session_id)
        return -EINVAL;
    if (parent->session_root_id != child->session_root_id)
        return -EINVAL;
    n2t_surface *root = parent;
    unsigned depth = 1;
    for (;;) {
        if (root == child)
            return -ELOOP;
        if (!root->parent)
            break;
        root = root->parent;
        ++depth;
    }
    if (child->parent && child->parent != parent)
        return -EBUSY;
    if (!fits_depth(child, depth + 1))
        return -E2BIG;
    n2t_compose_embed pos = *m;
    if (child->parent)
        detach(child);
    if (child->session_root_id && *child->session_root_id == child->surface_id)
        *child->session_root_id = root->surface_id;
    n2t_surface *next = parent->first_child;
    while (next && (next->placement.z < pos.z ||
           (next->placement.z == pos.z && next->surface_id < pos.child_id)))
        next = next->next;
    child->parent = parent;
    child->placement = pos;
    child->next = next;
    child->prev = next ? next->prev : parent->last_child;
    if (child->prev)
        child->prev->next = child;
    else
        parent->first_child = child;
    if (next)
        next->prev = child;
    else
        parent->last_child = child;
    return 0;
}

int n2t_scene_remove(n2t_surface *parent, uint32_t child_id)
{
    if (!parent || !child_id)
        return -EINVAL;
    for (n2t_surface *c = parent->first_child; c; c = c->next) {
        if (c->surface_id == child_id) {
            detach(c);
            return 0;
        }
    }
    return -ENOENT;
}

size_t n2t_scene_collect_visible(n2t_surface *root, n2t_surface **out, size_t capacity)
{
    size_t count = 0;
    for (n2t_surface *s = root; s;) {
        if (out && count < capacity)
            out[count] = s;
        ++count;
        if (s->first_child) {
            s = s->first_child;
            continue;
        }
        while (s != root && !s->next)
            s = s->parent;
        s = s == root ? NULL : s->next;
    }
    return count;
}

/* Scaling can round an interior point up to the exclusive edge. */
static float local_coordinate(double value, uint32_t dimension)
{
    float coord = (float)fmin(fmax(value, 0), dimension);
    if (coord >= (float)dimension)
        return nextafterf((float)dimension, 0.0f);
    return coord;
}

int n2t_scene_hit_test(n2t_surface *s, float x, float y, n2t_surface **out_surface,
                       float *local_x, float *local_y)
{
    if (!s || !out_surface || !local_x || !local_y || !isfinite(x) || !isfinite(y))
        return -EINVAL;
    double px = x, py = y;
    if (px < 0 || py < 0 || px >= s->width || py >= s->height)
        return -ENOENT;
    for (;;) {
        n2t_surface *c = s->last_child;
        for (; c; c = c->prev) {
            const n2t_compose_embed *p = &c->placement;
            double dx = px - p->x, dy = py - p->y;
            if (dx >= 0 && dy >= 0 && dx < p->w && dy < p->h) {
                px = dx * c->width / p->w;
                py = dy * c->height / p->h;
                break;
            }
        }
        if (!c)
            break;
        s = c;
    }
    *out_surface = s;
    *local_x = local_coordinate(px, s->width);
    *local_y = local_coordinate(py, s->height);
    return 0;
}

bool n2t_scene_layer(const n2t_surface *s, const n2t_desktop_placement *p, bool fixed,
                     uint32_t width, uint32_t height, n2t_desktop_layer *out)
{
    uint32_t w = p->dst_w, h = p->dst_h;
    if (fixed || p->fit) {
        if ((uint64_t)w * s->height > (uint64_t)h * s->width)
            w = (uint64_t)h * s->width / s->height;
        else
            h = (uint64_t)w * s->height / s->width;
        if (!w)
            w = 1;
        if (!h)
            h = 1;
    }
    int64_t x = (int64_t)p->dst_x + (p->dst_w - w) / 2;
    int64_t y = (int64_t)p->dst_y + (p->dst_h - h) / 2;
    int64_t left = x > p->clip_x ? x : p->clip_x, top = y > p->clip_y ? y : p->clip_y;
    int64_t right = (int64_t)p->clip_x + p->clip_w, bottom = (int64_t)p->clip_y + p->clip_h;
    if (left < 0)
        left = 0;
    if (top < 0)
        top = 0;
    if (right > x + w)
        right = x + w;
    if (bottom > y + h)
        bottom = y + h;
    if (right > width)
        right = width;
    if (bottom > height)
        bottom = height;
    if (left >= right || top >= bottom)
        return false;
    *out = (n2t_desktop_layer){p->id, 0, x, y, w, h, left, top, right - left, bottom - top};
    return true;
}

int n2t_scene_map(n2t_surface *root, const n2t_desktop_layer *l, float x, float y,
                  n2t_surface *capture, n2t_surface **leaf, float *local_x, float *local_y)
{
    if (!isfinite(x) || !isfinite(y))
        return -EINVAL;
    double u = ((double)x - l->content_x) * root->width / l->content_w;
    double v = ((double)y - l->content_y) * root->height / l->content_h;
    if (!capture) {
        if (x < l->visible_x || y < l->visible_y || x >= l->visible_x + l->visible_w ||
            y >= l->visible_y + l->visible_h)
            return -ENOENT;
        return n2t_scene_hit_test(root, local_coordinate(u, root->width),
                                  local_coordinate(v, root->height), leaf, local_x, local_y);
    }
    /* Match hit-test rounding inside the root, but extrapolate during drags outside it. */
    if (u >= 0 && u < root->width)
        u = local_coordinate(u, root->width);
    if (v >= 0 && v < root->height)
        v = local_coordinate(v, root->height);
    n2t_surface *path[MAX_DEPTH];
    unsigned depth = 0;
    for (n2t_surface *s = capture; s != root; s = s->parent) {
        if (!s->parent || depth == MAX_DEPTH)
            return -ENOENT;
        path[depth++] = s;
    }
    while (depth) {
        n2t_surface *s = path[--depth];
        u = (u - s->placement.x) * s->width / s->placement.w;
        v = (v - s->placement.y) * s->height / s->placement.h;
    }
    *leaf = capture;
    *local_x = local_coordinate(u, capture->width);
    *local_y = local_coordinate(v, capture->height);
    return 0;
}

/* Keep the exact fraction in mixed radix, one digit per scale. Rounding even
 * one edge before a later magnification can change visibility at a clip. */
typedef struct {
    int64_t whole;
    uint32_t digit[MAX_DEPTH], base[MAX_DEPTH];
    unsigned count;
} edge;

static void project_edge(edge *e, int32_t offset, uint32_t size, uint32_t extent)
{
    if (e->whole < 0 || e->whole >= extent) {
        e->whole = (int64_t)offset + (e->whole < 0 ? 0 : size);
        e->count = 0;
        return;
    }
    /* Multiply from the least significant digit, then divide by extent. */
    uint64_t carry = 0;
    for (unsigned i = 0; i < e->count; ++i) {
        carry += (uint64_t)e->digit[i] * size;
        e->digit[i] = carry % e->base[i];
        carry /= e->base[i];
    }
    carry += (uint64_t)e->whole * size;
    e->whole = (int64_t)offset + (int64_t)(carry / extent);
    if (e->count || carry % extent) {
        e->digit[e->count] = carry % extent;
        e->base[e->count++] = extent;
    }
}

static int64_t edge_ceil(const edge *e)
{
    for (unsigned i = 0; i < e->count; ++i)
        if (e->digit[i])
            return e->whole + 1;
    return e->whole;
}

bool n2t_scene_project(const n2t_surface *s, const n2t_desktop_layer *l, n2t_scene_rect damage,
                       n2t_scene_rect *out)
{
    if (!damage.w || !damage.h || !l->content_w || !l->content_h)
        return false;
    edge left = {.whole = damage.x}, top = {.whole = damage.y};
    edge end_x = {.whole = (int64_t)damage.x + damage.w};
    edge end_y = {.whole = (int64_t)damage.y + damage.h};
    for (unsigned depth = 0; s; s = s->parent, ++depth) {
        if (depth == MAX_DEPTH || left.whole >= s->width || top.whole >= s->height ||
            edge_ceil(&end_x) <= 0 || edge_ceil(&end_y) <= 0)
            return false;
        int32_t dx = s->parent ? s->placement.x : l->content_x;
        int32_t dy = s->parent ? s->placement.y : l->content_y;
        uint32_t w = s->parent ? s->placement.w : l->content_w;
        uint32_t h = s->parent ? s->placement.h : l->content_h;
        if (!w || !h)
            return false;
        project_edge(&left, dx, w, s->width);
        project_edge(&end_x, dx, w, s->width);
        project_edge(&top, dy, h, s->height);
        project_edge(&end_y, dy, h, s->height);
    }
    int64_t x = fmax(left.whole, l->visible_x);
    int64_t y = fmax(top.whole, l->visible_y);
    int64_t right = fmin(edge_ceil(&end_x), (int64_t)l->visible_x + l->visible_w);
    int64_t bottom = fmin(edge_ceil(&end_y), (int64_t)l->visible_y + l->visible_h);
    if (x >= right || y >= bottom)
        return false;
    *out = (n2t_scene_rect){x, y, right - x, bottom - y};
    return true;
}
