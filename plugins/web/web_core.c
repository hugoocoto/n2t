#include "web_core.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

enum { TILES = WEB_MAX_SIDE / WEB_TILE };

static int min(int a, int b) { return a < b ? a : b; }

static web_rect intersect(web_rect a, web_rect b)
{
    int x = a.x > b.x ? a.x : b.x;
    int y = a.y > b.y ? a.y : b.y;
    int64_t right = (int64_t)a.x + a.w, bottom = (int64_t)a.y + a.h;
    int64_t br = (int64_t)b.x + b.w, bb = (int64_t)b.y + b.h;
    right = right < br ? right : br;
    bottom = bottom < bb ? bottom : bb;
    if (right <= x || bottom <= y)
        return (web_rect){0};
    return (web_rect){x, y, (int)(right - x), (int)(bottom - y)};
}

static web_rect bounds(const web_frame *f)
{
    return (web_rect){0, 0, f->width, f->height};
}

static void mark(web_frame *f, web_rect r)
{
    r = intersect(r, bounds(f));
    if (!r.w)
        return;
    unsigned first = r.x / WEB_TILE, last = (r.x + r.w - 1) / WEB_TILE;
    uint64_t bits = (UINT64_MAX << first) & (UINT64_MAX >> (TILES - 1 - last));
    for (int y = r.y / WEB_TILE; y <= (r.y + r.h - 1) / WEB_TILE; y++)
        f->dirty[y] |= bits;
}

static bool web_valid_size(uint32_t w, uint32_t h)
{
    return w && h && w <= WEB_MAX_SIDE && h <= WEB_MAX_SIDE;
}

int web_frame_resize(web_frame *f, uint32_t w, uint32_t h)
{
    if (!web_valid_size(w, h))
        return -EINVAL;
    if ((int)w == f->width && (int)h == f->height)
        return 0;
    uint8_t *pixels = malloc((size_t)w * h * 4);
    if (!pixels)
        return -ENOMEM;
    web_frame_free(f);
    f->view = pixels;
    f->width = (int)w;
    f->height = (int)h;
    return 0;
}

void web_frame_free(web_frame *f)
{
    free(f->view);
    free(f->popup);
    *f = (web_frame){0};
}

void web_paint_view(web_frame *f, const void *bgra, int w, int h, web_rect damage)
{
    if (!bgra || !f->view || w != f->width || h != f->height)
        return;
    web_rect r = f->painted ? intersect(damage, bounds(f)) : bounds(f);
    size_t stride = (size_t)w * 4;
    if (!f->painted) {
        memcpy(f->view, bgra, stride * h);
        f->painted = true;
        mark(f, r);
        return;
    }

    /* CEF can invalidate the whole viewport on scroll, including fixed
     * content. Compare only the supplied pixels and retain pending damage
     * across paints while the previous frame is in flight. */
    for (int y = r.y; y < r.y + r.h; y++) {
        for (int x = r.x; x < r.x + r.w;) {
            int col = x / WEB_TILE;
            int end = min((col + 1) * WEB_TILE, r.x + r.w);
            size_t offset = (size_t)y * stride + (size_t)x * 4;
            size_t bytes = (size_t)(end - x) * 4;
            const uint8_t *src = (const uint8_t *)bgra + offset;
            uint64_t bit = UINT64_C(1) << col;
            uint64_t *dirty = &f->dirty[y / WEB_TILE];
            if ((*dirty & bit) || memcmp(f->view + offset, src, bytes)) {
                memcpy(f->view + offset, src, bytes);
                *dirty |= bit;
            }
            x = end;
        }
    }
}

void web_set_popup(web_frame *f, web_rect r)
{
    mark(f, f->popup_rect);
    free(f->popup);
    f->popup = NULL;
    f->popup_rect = web_valid_size(r.w, r.h) ? r : (web_rect){0};
}

int web_paint_popup(web_frame *f, const void *bgra, int w, int h)
{
    web_rect r = f->popup_rect;
    if (!bgra || !r.w || w != r.w || h != r.h)
        return 0;
    size_t size = (size_t)w * h * 4;
    if (!f->popup)
        f->popup = malloc(size);
    if (!f->popup)
        return -ENOMEM;
    memcpy(f->popup, bgra, size);
    mark(f, r);
    return 0;
}

bool web_next_region(const web_frame *f, unsigned *cursor, web_rect *tile)
{
    if (!f->painted)
        return false;
    for (unsigned i = *cursor; i / TILES < TILES; ) {
        unsigned row = i / TILES;
        uint64_t bits = f->dirty[row] & (UINT64_MAX << (i % TILES));
        if (bits) {
            unsigned col = (unsigned)__builtin_ctzll(bits);
            unsigned end = col;
            while (end < TILES && (bits & (UINT64_C(1) << end)))
                end++;
            unsigned bottom = row + 1;
            *cursor = row * TILES + end;
            /* Combine single-span rows, especially full-width SHM damage
             * which the server can read in one contiguous operation. */
            if (bits == f->dirty[row] && (end == TILES || !(bits >> end))) {
                while (bottom < TILES && f->dirty[bottom] == bits)
                    bottom++;
                *cursor = bottom * TILES;
            }
            int x = (int)col * WEB_TILE, y = (int)row * WEB_TILE;
            *tile = (web_rect){x, y, min(end * WEB_TILE, f->width) - x,
                              min(bottom * WEB_TILE, f->height) - y};
            return true;
        }
        i = (row + 1) * TILES;
    }
    return false;
}

void web_copy_tile(const web_frame *f, web_rect tile, uint8_t *dst, size_t stride)
{
    for (int y = 0; y < tile.h; y++) {
        size_t offset = ((size_t)(tile.y + y) * f->width + tile.x) * 4;
        memcpy(dst + (size_t)y * stride, f->view + offset, (size_t)tile.w * 4);
    }
    if (!f->popup)
        return;
    web_rect r = intersect(tile, f->popup_rect);
    for (int y = r.y; y < r.y + r.h; y++) {
        uint8_t *d = dst + (size_t)(y - tile.y) * stride + 4 * (r.x - tile.x);
        size_t src = ((size_t)(y - f->popup_rect.y) * f->popup_rect.w + r.x - f->popup_rect.x) * 4;
        const uint8_t *p = f->popup + src;
        for (int x = 0; x < r.w; x++, d += 4, p += 4) {
            for (int c = 0; c < 3; c++)
                d[c] = (uint8_t)min(255, p[c] + (d[c] * (255 - p[3]) + 127) / 255);
            d[3] = 255;
        }
    }
}

void web_clear_damage(web_frame *f)
{
    memset(f->dirty, 0, sizeof f->dirty);
}

bool web_http_url(const char *url)
{
    if (!url)
        return false;
    size_t prefix;
    if (!strncasecmp(url, "https://", 8))
        prefix = 8;
    else if (!strncasecmp(url, "http://", 7))
        prefix = 7;
    else
        return false;
    if (strpbrk(url, " \t\r\n\v\f"))
        return false;
    const char *host = url + prefix;
    const char *end = host + strcspn(host, "/?#\\");
    for (const char *p = host; p < end; p++)
        if (*p == '@')
            host = p + 1;
    if (host == end || *host == ':')
        return false;
    if (*host != '[')
        return true;
    const char *close = memchr(host, ']', end - host);
    return close && close > host + 1 && (close + 1 == end || close[1] == ':');
}
