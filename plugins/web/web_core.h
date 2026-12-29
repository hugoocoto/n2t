#ifndef N2T_WEB_CORE_H
#define N2T_WEB_CORE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

enum { WEB_TILE = 64, WEB_MAX_SIDE = 4096 };

typedef struct {
    int x, y, w, h;
} web_rect;

typedef struct {
    int width, height;
    uint8_t *view, *popup;
    web_rect popup_rect;
    uint64_t dirty[WEB_MAX_SIDE / WEB_TILE];
    bool painted;
} web_frame;

/* Initialize with zero. Resize drops stale paints and waits for a new view. */
int web_frame_resize(web_frame *frame, uint32_t width, uint32_t height);
void web_frame_free(web_frame *frame);

/* CEF buffers are top-down BGRA. The view is opaque; popups are premultiplied. */
void web_paint_view(web_frame *frame, const void *bgra, int width, int height,
                    web_rect damage);
void web_set_popup(web_frame *frame, web_rect rect);
int web_paint_popup(web_frame *frame, const void *bgra, int width, int height);

/* Start with cursor = 0. Iterate merged dirty regions without consuming them. */
bool web_next_region(const web_frame *frame, unsigned *cursor, web_rect *tile);
/* Write a tile starting at dst, with a byte stride of at least tile.w * 4. */
void web_copy_tile(const web_frame *frame, web_rect tile, uint8_t *dst, size_t stride);
void web_clear_damage(web_frame *frame);

bool web_http_url(const char *url);

#endif
