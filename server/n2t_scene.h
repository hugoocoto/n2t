#ifndef N2T_SCENE_H
#define N2T_SCENE_H

#include <stdbool.h>
#include "n2t_proto.h"

typedef struct n2t_scene_rect {
    uint32_t x, y, w, h;
} n2t_scene_rect;

/* Both nonempty rectangles lie within the same surface. */
static inline n2t_scene_rect n2t_scene_bounds(n2t_scene_rect a, n2t_scene_rect b)
{
    uint32_t x = a.x < b.x ? a.x : b.x, y = a.y < b.y ? a.y : b.y;
    uint32_t right = a.x + a.w > b.x + b.w ? a.x + a.w : b.x + b.w;
    uint32_t bottom = a.y + a.h > b.y + b.h ? a.y + a.h : b.y + b.h;
    return (n2t_scene_rect){x, y, right - x, bottom - y};
}

enum { N2T_SCENE_MAX_REGIONS = 8 };

typedef struct n2t_scene_regions {
    unsigned count;
    n2t_scene_rect rects[N2T_SCENE_MAX_REGIONS];
} n2t_scene_regions;

typedef struct n2t_scene_frame {
    uint8_t *draw_payload; /* Complete DRAW_LIST payload including byte count. */
    uint32_t draw_len;
    uint8_t *rgba; /* Tightly packed, width * height * 4 bytes if present. */
    n2t_scene_rect raster_damage; /* Bounds of writes in this frame, empty if none. */
    n2t_scene_regions regions; /* Alternative cover for sparse raster writes. */
} n2t_scene_frame;

typedef struct n2t_scene_buffer {
    n2t_shm_attach info;
    int fd;
    bool in_use, release_pending;
    struct n2t_scene_buffer *next;
} n2t_scene_buffer;

/* Retain a bounded history for updates racing with configuration changes. */
enum { N2T_SCENE_RESIZE_HISTORY = 64 };

typedef struct n2t_scene_extent {
    uint32_t width, height;
} n2t_scene_extent;

typedef struct n2t_scene_retired_buffer {
    uint32_t id, width, height;
    uint64_t sequence, resize;
} n2t_scene_retired_buffer;

typedef struct n2t_surface {
    uint32_t surface_id, session_id, owner_client_id;
    uint64_t generation;
    char *title;
    uint32_t width, height;
    float scale;
    uint64_t committed_seq;
    uint64_t raster_base_seq; /* Prior commit usable with committed.raster_damage, or zero. */
    n2t_scene_frame committed, pending;
    n2t_scene_buffer *buffers;
    uint64_t pending_damage_seq;
    bool has_pending_damage;
    uint64_t resize_count, retired_count;
    n2t_scene_extent old_sizes[N2T_SCENE_RESIZE_HISTORY];
    n2t_scene_retired_buffer retired[N2T_SCENE_RESIZE_HISTORY];

    /* Intrusive tree. Placement is relative to the parent. */
    uint32_t *session_root_id; /* Borrowed from the owning session, if any. */
    n2t_compose_embed placement;
    struct n2t_surface *parent, *first_child, *last_child, *prev, *next;
} n2t_surface;

/* Single-threaded. Keep initialized surfaces at stable addresses. */
int n2t_scene_init(n2t_surface *, uint32_t id, uint32_t session_id,
                   uint32_t owner, const n2t_surface_create *);
void n2t_scene_destroy(n2t_surface *);
int n2t_scene_set_title(n2t_surface *, n2t_string);
/* Resizing discards pending updates and invalidates the old raster. Valid
 * stale raster updates are dropped until a commit publishes current-size
 * raster pixels or an explicit discard clears the history. Retired SHM
 * buffer IDs expire at the next commit or discard. */
int n2t_scene_configure(n2t_surface *, const n2t_surface_configure *);

/* Inputs are decoded, decompressed and borrowed. Draw commands concatenate
 * within a frame. Unchanged layers survive commit. */
int n2t_scene_draw_list(n2t_surface *, const n2t_draw_list *);
int n2t_scene_raster_tile(n2t_surface *, const n2t_raster_tile *);
/* Takes ownership of fd on success only. Damage is copied at submission.
 * After commit/discard, drain take_release (true per retired buffer). */
int n2t_scene_shm_attach(n2t_surface *, const n2t_shm_attach *, int fd);
int n2t_scene_shm_damage(n2t_surface *, const n2t_shm_damage *);
/* A stale retry already passed validation and still needs buffer retirement. */
int n2t_scene_stage_damage(n2t_surface *, const n2t_shm_damage *, bool stale,
                           size_t *pressure_bytes);
bool n2t_scene_take_release(n2t_surface *, n2t_shm_release *);
/* Commits strictly increase from zero and must match any pending SHM damage. */
int n2t_scene_commit(n2t_surface *, uint64_t sequence);
/* Transfer ownership of the replaced draw payload for synchronous replay. */
int n2t_scene_commit_retire_draw(n2t_surface *, uint64_t sequence, uint8_t **retired);
void n2t_scene_discard(n2t_surface *);

int n2t_scene_embed(n2t_surface *parent, n2t_surface *child, const n2t_compose_embed *);
int n2t_scene_remove(n2t_surface *parent, uint32_t child_id);
/* Parent first, siblings by ascending (z, child_id). Returns total count
 * even if out is NULL or capacity is smaller. Includes offscreen members
 * for replay when the parent is resized. */
size_t n2t_scene_collect_visible(n2t_surface *, n2t_surface **out, size_t capacity);
/* Fit in device pixels before intersecting the output and placement clip. */
bool n2t_scene_layer(const n2t_surface *, const n2t_desktop_placement *, bool fixed,
                     uint32_t width, uint32_t height, n2t_desktop_layer *);
bool n2t_scene_project(const n2t_surface *, const n2t_desktop_layer *, n2t_scene_rect damage,
                       n2t_scene_rect *out);
int n2t_scene_map(n2t_surface *root, const n2t_desktop_layer *, float x, float y,
                  n2t_surface *capture, n2t_surface **leaf, float *local_x, float *local_y);
int n2t_scene_hit_test(n2t_surface *, float x, float y, n2t_surface **out_surface,
                       float *local_x, float *local_y);

#endif
