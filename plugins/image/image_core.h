#ifndef N2T_IMAGE_CORE_H
#define N2T_IMAGE_CORE_H

#include "n2t_client.h"
#include "n2t_grid.h"
#include <stdio.h>
/* The SHM function collides with a protocol typedef. Give the function
 * a local C name while retaining its library symbol and header signature. */
#define n2t_shm_attach(...) n2t_image_map(__VA_ARGS__) __asm__("n2t_shm_attach")
#include "n2t_shm.h"
#undef n2t_shm_attach

#define N2T_IMAGE_TILE 64

typedef struct {
    uint32_t width, height;
    uint8_t *pixels;
} n2t_image_rgba;

int n2t_image_decode(FILE *f, n2t_image_rgba *out);
int n2t_image_load(const char *path, n2t_image_rgba *out);
void n2t_image_free(n2t_image_rgba *image);

/* Zero-initialize before resize. The source is borrowed. Pan is measured
 * in viewport pixels from the centered position. */
typedef struct {
    const n2t_image_rgba *source;
    n2t_image_rgba frame;
    double pan_x, pan_y, zoom;
    bool valid;
} n2t_image_view;

int n2t_image_resize(n2t_image_view *v, const n2t_image_rgba *source, uint32_t w, uint32_t h);
void n2t_image_fit(n2t_image_view *v);
void n2t_image_reset(n2t_image_view *v);
void n2t_image_zoom(n2t_image_view *v, double factor);
void n2t_image_pan(n2t_image_view *v, double dx, double dy);

/* Tiles are packed and borrowed during the callback. Returns dirty count
 * or a negative error. Free view.frame with n2t_image_free. */
typedef int (*n2t_image_emit)(void *, const n2t_raster_tile *);
int n2t_image_render(n2t_image_view *v, n2t_image_emit emit, void *ctx);

typedef struct {
    n2t_client *client;
    uint32_t surface;
    uint16_t compression;
    bool shm;
    const char *hud_name;
    n2t_grid grid;
    n2t_shm buffers[2];
    bool busy[2];
    unsigned next;
    uint64_t sequence;
    double hud_zoom;
} n2t_image_output;

/* Zero-initialize, then set client, surface and negotiated options.
 * Retry -EAGAIN after a release. Other errors terminate the connection. */
int n2t_image_present(n2t_image_output *out, n2t_image_view *v);
/* Reserve a mapping until release. Returns a 1-based buffer ID or negative errno. */
int n2t_image_acquire(n2t_image_output *out, size_t size);
void n2t_image_release(n2t_image_output *out, uint32_t id);
void n2t_image_output_free(n2t_image_output *out);

#endif
