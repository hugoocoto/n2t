#ifndef N2T_GUI_RENDER_H
#define N2T_GUI_RENDER_H

#include "n2t_proto.h"
#include "n2t_gui_config.h"
#include "n2t_origin.h"
#include <SDL3/SDL.h>

typedef struct n2t_gui_renderer n2t_gui_renderer;

/* Main thread only. The caller owns the SDL renderer and destroys it last.
 * NULL path/theme select system monospace and Gogh. Sizes are in pixels.
 * Operations return zero or negative errno. Surface IDs are nonzero. */
n2t_gui_renderer *n2t_gui_renderer_create(SDL_Renderer *sdl_renderer, const char *font_path,
                                          float font_size, const n2t_theme *theme);
int n2t_gui_renderer_reload_look(n2t_gui_renderer *r, const char *font_path, float font_size,
                                 const n2t_theme *theme);
/* Drop all session-owned surfaces, retaining the font and glyph cache. */
void n2t_gui_renderer_reset(n2t_gui_renderer *r);
/* Repaint targets after an SDL reset. Device resets also replay committed CPU rasters. */
void n2t_gui_renderer_invalidate_targets(n2t_gui_renderer *r, bool device_reset);
#ifndef __EMSCRIPTEN__
bool n2t_gui_measure_font(const char *path, float size, int *w, int *h);
/* Use the startup environment or a live snapshot for fields without CLI flags. */
bool n2t_gui_resolve_font(const n2t_gui_config *cfg, const n2t_live_config *live,
                          const char **path, float *size);
/* Apply terminal overrides to GUI defaults. The resulting path is borrowed. */
bool n2t_gui_terminal_font(const char **path, float *size);
#endif
void n2t_gui_renderer_destroy(n2t_gui_renderer *r);
void n2t_gui_renderer_cell_size(const n2t_gui_renderer *r, int *cell_w, int *cell_h);

/* Payloads are borrowed for the duration of the call. A valid DRAW_LIST
 * replaces the previous list. Raster bounds grow to include submitted tiles. */
int n2t_gui_renderer_apply_draw_list(n2t_gui_renderer *r, uint32_t surface_id, const void *payload,
                                     size_t len);
/* Stage wire updates and publish the surface's layers together at commit. */
int n2t_gui_renderer_stage_draw_list(n2t_gui_renderer *r, uint32_t surface_id, const void *payload,
                                     size_t len);
int n2t_gui_renderer_commit_frame(n2t_gui_renderer *r, uint32_t surface_id);
/* At paint time, check whether every commit still matches its retained target. */
bool n2t_gui_renderer_frames_unchanged(n2t_gui_renderer *r);
bool n2t_gui_renderer_upload_pending(n2t_gui_renderer *r, uint32_t surface_id);
/* Retry only committed frames. True requests a repaint. */
bool n2t_gui_renderer_retry_scaled(n2t_gui_renderer *r);
bool n2t_gui_renderer_retry_uploads(n2t_gui_renderer *r);
#ifdef N2T_GUI_GPU_LINK
#include "n2t_gpu_link.h"
typedef bool n2t_gui_gpu_copy(SDL_Renderer *sdl, SDL_Texture *dst, const n2t_gpu_frame *frame,
                              int fd, unsigned long long *finish_ns);
bool n2t_gui_gpu_supported(SDL_Renderer *sdl);
/* Takes the private link descriptor only on success. */
bool n2t_gui_renderer_gpu_link(n2t_gui_renderer *r, uint32_t id, int fd);
void n2t_gui_renderer_gpu_base(n2t_gui_renderer *r, uint32_t id, uint64_t sequence);
bool n2t_gui_renderer_gpu_poll(n2t_gui_renderer *r);
bool n2t_gui_renderer_gpu_poll_with_copy(n2t_gui_renderer *r, n2t_gui_gpu_copy *copy);
#endif
int n2t_gui_renderer_configure(n2t_gui_renderer *r, uint32_t surface_id, uint32_t width,
                               uint32_t height);
int n2t_gui_renderer_apply_raster_tile(n2t_gui_renderer *r, uint32_t surface_id, uint16_t flags,
                                       const n2t_raster_tile *tile);
/* Attach takes a sealed snapshot fd on success only. Damage reads
 * synchronously. Retire the mapping when sending SHM_RELEASE. */
int n2t_gui_renderer_apply_shm_attach(n2t_gui_renderer *r, uint32_t surface_id,
                                      const n2t_shm_attach *attach, int fd);
int n2t_gui_renderer_apply_shm_damage(n2t_gui_renderer *r, uint32_t surface_id,
                                      const n2t_shm_damage *damage);
int n2t_gui_renderer_release_shm(n2t_gui_renderer *r, uint32_t surface_id, uint32_t buffer_id);
int n2t_gui_renderer_apply_compose_embed(n2t_gui_renderer *r, uint32_t surface_id,
                                         const n2t_compose_embed *embed);
int n2t_gui_renderer_apply_compose_remove(n2t_gui_renderer *r, uint32_t surface_id,
                                          const n2t_compose_remove *remove);
int n2t_gui_renderer_apply_cursor_presence(n2t_gui_renderer *r, uint32_t surface_id,
                                           const n2t_cursor_presence *presence);
int n2t_gui_renderer_remove_surface(n2t_gui_renderer *r, uint32_t surface_id);

/* Install a complete output layout. Frame updates use its stream IDs. */
int n2t_gui_renderer_scene(n2t_gui_renderer *r, n2t_desktop_scene scene);
bool n2t_gui_renderer_video_target(n2t_gui_renderer *r, uint32_t id, uint32_t w, uint32_t h);
#ifdef __linux__
#include "n2t_gui_video.h"
void n2t_gui_renderer_discard_video(n2t_gui_renderer *r, uint32_t id);
int n2t_gui_renderer_commit_yuv(n2t_gui_renderer *r, uint32_t id, unsigned format,
                                unsigned colorspace, const void *pixels, size_t bytes,
                                const char *backend);
#endif
int n2t_gui_renderer_commit_video(n2t_gui_renderer *r, uint32_t id, const void *rgba, const char *backend);
uint64_t n2t_gui_renderer_stream_generation(n2t_gui_renderer *r, uint32_t id);
int n2t_gui_renderer_desktop(n2t_gui_renderer *r);

/* Both draw into the current SDL target. Only present swaps the frame. */
int n2t_gui_renderer_render_only(n2t_gui_renderer *r, uint32_t root_surface_id, int viewport_w,
                                 int viewport_h);
int n2t_gui_renderer_fixed(n2t_gui_renderer *r, uint32_t id, SDL_Rect rect, int canvas_w,
                           int canvas_h);
/* Present fits a configured root into the viewer, leaving render_only at native resolution. */
int n2t_gui_renderer_present(n2t_gui_renderer *r, uint32_t root_surface_id, int viewport_w,
                             int viewport_h);

typedef struct {
    char fps[32], frame[32], ping[32], input[32], rx[32];
    char path[32], source[32], decoder[32], renderer[32], device[64], peers[40];
} n2t_gui_stats;

typedef struct {
    char text[1024];
    bool shown;
} n2t_gui_notice;

/* Compose the viewer and its trusted strip. A zero root selects the desktop. */
int n2t_gui_renderer_viewer(n2t_gui_renderer *r, uint32_t root, uint32_t ack_stream, int w, int h,
                            const char *status, const n2t_origin *origin, n2t_gui_stats *stats,
                            n2t_gui_notice *notice);

#endif
