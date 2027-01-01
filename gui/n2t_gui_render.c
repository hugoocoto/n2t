#include "n2t_gui_render.h"
#include "n2t_gui_input.h"
#include "n2t_compress.h"
#include "n2t_draw.h"
#ifndef __EMSCRIPTEN__
#include "n2t_log.h"
#endif
#include "../plugins/imgui/n2t_grid.h"

#include "n2t_platform.h"
#include "n2t_stat_internal.h"
/* Avoid the protocol's n2t_shm_attach typedef. */
#define n2t_shm_attach unused_shm_attach
#include "n2t_shm.h"
#undef n2t_shm_attach

#include <SDL3_ttf/SDL_ttf.h>
#include "n2t_utf8.h"
#ifdef N2T_HAVE_FONTCONFIG
#include <fontconfig/fontconfig.h>
#endif
#include <errno.h>
#include <float.h>
#include <limits.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef N2T_GUI_GPU_LINK
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <drm_fourcc.h>
#include <poll.h>
#include <unistd.h>
#endif

enum {
    GLYPHS = 1024,
    MAX_ATLAS = 1024,
    MAX_DEPTH = 64,
    MAX_CLIPS = 256,
    MAX_SIDE = 16384,
    MAX_PIXELS = 64 * 1024 * 1024,
    MAX_FONT = 256
};

typedef struct buffer {
    n2t_shm_attach info;
    n2t_shm map;
} buffer;

typedef struct child {
    n2t_compose_embed embed;
    struct child *next;
} child;

typedef struct cursor {
    uint32_t id, color;
    float x, y;
    struct cursor *next;
} cursor;

enum { FROM_TILE = 1, FROM_SHM = 2, FROM_GPU = 4 };

typedef struct {
    n2t_bytes cells; /* Borrowed from the committed or painted list. */
    bool dirty;
} terminal_row;

typedef struct {
    SDL_Texture *target, *spare;
    uint32_t clear;
    n2t_draw_cell_grid_delta grid;
    n2t_draw_fill_rect cursor;
    bool dirty;
    int capacity, count, shift; /* Source row = destination row + shift until painted. */
    terminal_row rows[];
} terminal;

typedef struct n2t_gui_surface {
    uint32_t id, tree;
    uint64_t generation;
    uint32_t width, height;
    n2t_buf list, pending_list, retry_list, painted_list;
    terminal *term, *scratch;
    bool decode_list, committed;
    SDL_Texture *texture, *scaled;
    SDL_Colorspace texture_colorspace;
    SDL_Surface *pixels; /* Retained raster with staged writes. The texture holds the visible frame. */
    SDL_Surface *retry_pixels; /* Committed and immutable until uploaded or superseded. */
    SDL_Rect raster_dirty;
    unsigned staged_path, committed_path, texture_path;
    buffer snapshot;
#ifdef N2T_GUI_GPU_LINK
    SDL_Texture *gpu_back;
    int gpu_socket, gpu_fd;
    n2t_gpu_frame gpu_frame;
    uint64_t cpu_sequence;
    bool gpu_visible, gpu_trace;
#endif
    child *children;
    cursor *cursors;
    char backend[16];
    bool video_visible, drawing, has_list, has_pending_list, has_retry_list;
    struct n2t_gui_surface *next;
} surface;

typedef struct glyph {
    struct glyph *next;
    SDL_Rect rect;
    float size;
    uint16_t style;
    char *key;
    size_t len;
} glyph;

struct n2t_gui_renderer {
    SDL_Renderer *sdl;
#ifdef N2T_GUI_GPU_LINK
    bool trace_present;
#endif
    SDL_Texture *canvas;
    bool has_content, collect_stats, retry_scaled;
    surface *source;
    uint32_t ack_stream;
    n2t_theme theme;
    bool ttf;
    TTF_Font *font, *bold, *italic, *bold_italic;
    char *font_path;
    struct stat font_stat;
#ifdef N2T_HAVE_FONTCONFIG
    FcFontSet *matches;
    TTF_Font *fallback[16];
    size_t nfallback;
#endif
    float size;
    n2t_grid grid;
    SDL_Texture *atlas;
    int atlas_x, atlas_y, shelf_h, glyph_count;
    glyph cache[GLYPHS], *buckets[GLYPHS];
    SDL_Vertex vertices[6 * 128];
    int vertex_count;
    surface *surfaces;
    n2t_desktop_layer layers[256];
    unsigned layer_count;
};

static surface *lookup(n2t_gui_renderer *r, uint32_t id, bool create)
{
    for (surface *s = r->surfaces; s; s = s->next)
        if (s->id == id) return s;
    if (!create) return NULL;
    surface *s = calloc(1, sizeof *s);
    if (s) {
        s->id = id;
#ifdef N2T_GUI_GPU_LINK
        s->gpu_socket = s->gpu_fd = -1;
#endif
        n2t_buf_init(&s->pending_list, N2T_MAX_PAYLOAD_LEN - sizeof(uint32_t));
        n2t_buf_init(&s->retry_list, s->pending_list.limit);
        n2t_buf_init(&s->painted_list, s->pending_list.limit);
        n2t_buf_init(&s->list, s->pending_list.limit);
        s->next = r->surfaces;
        r->surfaces = s;
    }
    return s;
}

bool n2t_gui_valid_font_size(double size)
{
    return size >= 1 && size <= MAX_FONT;
}

#ifndef __EMSCRIPTEN__
bool n2t_gui_resolve_font(const n2t_gui_config *cfg, const n2t_live_config *live,
                          const char **path, float *size)
{
    const char *font = live ? live->font_path : getenv("N2T_TERM_FONT_PATH");
    const char *value = live ? live->font_size : getenv("N2T_TERM_FONT_SIZE");
    if (cfg) {
        *path = cfg->font_path;
        *size = cfg->font_size;
        if (cfg->cli_font_path) font = NULL;
        if (cfg->cli_font_size) value = NULL;
    }
    if (value && *value) {
        char *end;
        double n = strtod(value, &end);
        if (*end || !n2t_gui_valid_font_size(n))
            return SDL_SetError("Invalid N2T_TERM_FONT_SIZE");
        *size = (float)n;
    }
    if (font && *font) *path = font;
    return true;
}

bool n2t_gui_terminal_font(const char **path, float *size)
{
    return n2t_gui_resolve_font(NULL, NULL, path, size);
}
#endif

static n2t_grid resolved_grid(int w, int h)
{
    int ew = n2t_grid_dimension(getenv("N2T_TERM_CELL_W"));
    int eh = n2t_grid_dimension(getenv("N2T_TERM_CELL_H"));
    return (ew > 0 && eh > 0) ? n2t_grid_make(ew, eh) : n2t_grid_make(w, h);
}

static n2t_gui_renderer *create_renderer(SDL_Renderer *sdl, const char *path, float size,
                                         const n2t_theme *theme)
{
    if (!n2t_gui_valid_font_size(size)) {
        SDL_SetError("Invalid font size");
        return NULL;
    }
    n2t_gui_renderer *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    r->sdl = sdl;
    r->theme = theme ? *theme : n2t_gui_theme(n2t_theme_env(), getenv("N2T_GUI_COLORS"));
    r->size = size;
    r->ttf = TTF_Init();
    if (r->ttf && n2t_gui_renderer_reload_look(r, path, r->size, &r->theme) && path && *path)
        n2t_gui_renderer_reload_look(r, NULL, r->size, &r->theme);
    if (!r->font) r->grid = n2t_grid_env();
    return r;
}

n2t_gui_renderer *n2t_gui_renderer_create(SDL_Renderer *sdl, const char *path, float size,
                                          const n2t_theme *theme)
{
    return sdl ? create_renderer(sdl, path, size, theme) : NULL;
}

#ifndef __EMSCRIPTEN__
bool n2t_gui_measure_font(const char *path, float size, int *w, int *h)
{
    n2t_gui_renderer *r = create_renderer(NULL, path, size, NULL);
    bool ok = r && r->font;
    if (ok) n2t_gui_renderer_cell_size(r, w, h);
    n2t_gui_renderer_destroy(r);
    return ok;
}
#endif

void n2t_gui_renderer_cell_size(const n2t_gui_renderer *r, int *w, int *h)
{
    if (w) *w = r ? r->grid.cw : 0;
    if (h) *h = r ? r->grid.ch : 0;
}

static void drop_child(surface *s, uint32_t id)
{
    child **p = &s->children;
    while (*p && (*p)->embed.child_id != id) p = &(*p)->next;
    if (*p) {
        child *old = *p;
        *p = old->next;
        free(old);
    }
}

#ifdef N2T_GUI_GPU_LINK
static void close_gpu(surface *s)
{
    if (s->gpu_back) SDL_DestroyTexture(s->gpu_back);
    s->gpu_back = NULL;
    if (s->gpu_fd >= 0) close(s->gpu_fd);
    if (s->gpu_socket >= 0) {
        shutdown(s->gpu_socket, SHUT_RDWR);
        close(s->gpu_socket);
    }
    s->gpu_socket = s->gpu_fd = -1;
}
#endif

static void clear_raster(surface *s)
{
#ifdef N2T_GUI_GPU_LINK
    close_gpu(s);
    s->cpu_sequence = 0;
    s->gpu_visible = false;
#endif
    SDL_DestroySurface(s->pixels);
    s->pixels = NULL;
    SDL_DestroySurface(s->retry_pixels);
    s->retry_pixels = NULL;
    n2t_buf_clear(&s->retry_list);
    s->has_retry_list = false;
    s->staged_path = s->committed_path = 0;
    s->raster_dirty = (SDL_Rect){0};
}

static void clear_terminal_targets(surface *s)
{
    terminal *t = s->term;
    if (!t) return;
    if (t->target) SDL_DestroyTexture(t->target);
    if (t->spare) SDL_DestroyTexture(t->spare);
    t->target = t->spare = NULL;
    t->shift = 0;
}

static void drop_terminal(surface *s)
{
    clear_terminal_targets(s);
    free(s->term);
    free(s->scratch);
    s->term = s->scratch = NULL;
    s->decode_list = false;
    n2t_buf_clear(&s->painted_list);
}

static void clear_staging(surface *s)
{
    drop_terminal(s);
    clear_raster(s);
    s->video_visible = false;
    SDL_DestroyTexture(s->scaled);
    s->scaled = NULL;
}

int n2t_gui_renderer_configure(n2t_gui_renderer *r, uint32_t id, uint32_t width, uint32_t height)
{
    if (!r || !id || !width || !height) return -EINVAL;
    surface *s = lookup(r, id, true);
    if (!s) return -ENOMEM;
    if (s->width && (s->width != width || s->height != height)) {
        clear_staging(s);
        n2t_buf_clear(&s->pending_list);
        s->has_pending_list = false;
    }
    s->width = width;
    s->height = height;
    return 0;
}

static void destroy_surface(surface *s)
{
    n2t_shm_destroy(&s->snapshot.map);
    while (s->children) drop_child(s, s->children->embed.child_id);
    while (s->cursors) {
        cursor *c = s->cursors;
        s->cursors = c->next;
        free(c);
    }
    clear_staging(s);
    SDL_DestroyTexture(s->texture);
    n2t_buf_free(&s->painted_list);
    n2t_buf_free(&s->retry_list);
    n2t_buf_free(&s->list);
    n2t_buf_free(&s->pending_list);
    free(s);
}

int n2t_gui_renderer_remove_surface(n2t_gui_renderer *r, uint32_t id)
{
    if (!r || !id) return -EINVAL;
    surface **p = &r->surfaces;
    while (*p) {
        surface *s = *p;
        if (s->id == id) {
            *p = s->next;
            destroy_surface(s);
        } else {
            drop_child(s, id);
            p = &s->next;
        }
    }
    return 0;
}

void n2t_gui_renderer_reset(n2t_gui_renderer *r)
{
    if (!r) return;
    if (r->canvas) SDL_DestroyTexture(r->canvas);
    r->canvas = NULL;
    r->layer_count = 0;
    while (r->surfaces) {
        surface *s = r->surfaces;
        r->surfaces = s->next;
        destroy_surface(s);
    }
}

static void clear_glyphs(n2t_gui_renderer *r)
{
    for (int i = 0; i < r->glyph_count; i++) free(r->cache[i].key);
    memset(r->buckets, 0, sizeof r->buckets);
    r->atlas_x = r->atlas_y = r->shelf_h = r->glyph_count = r->vertex_count = 0;
    SDL_DestroyTexture(r->atlas);
    r->atlas = NULL;
}

static void close_fonts(n2t_gui_renderer *r)
{
    clear_glyphs(r);
#ifdef N2T_HAVE_FONTCONFIG
    for (size_t i = 0; i < r->nfallback; i++) TTF_CloseFont(r->fallback[i]);
    r->nfallback = 0;
#endif
    if (r->bold_italic) TTF_CloseFont(r->bold_italic);
    if (r->italic) TTF_CloseFont(r->italic);
    if (r->bold) TTF_CloseFont(r->bold);
    if (r->font) TTF_CloseFont(r->font);
    SDL_free(r->font_path);
}

static TTF_Font *open_index(const char *file, int index, float size)
{
    SDL_PropertiesID props = SDL_CreateProperties();
    if (!props) return NULL;
    TTF_Font *font = NULL;
    if (SDL_SetStringProperty(props, TTF_PROP_FONT_CREATE_FILENAME_STRING, file) &&
        SDL_SetNumberProperty(props, TTF_PROP_FONT_CREATE_FACE_NUMBER, index) &&
        SDL_SetFloatProperty(props, TTF_PROP_FONT_CREATE_SIZE_FLOAT, size))
        font = TTF_OpenFontWithProperties(props);
    SDL_DestroyProperties(props);
    return font;
}

#ifdef N2T_HAVE_FONTCONFIG
static TTF_Font *open_face(FcPattern *match, const FcChar8 *file, float size)
{
    int index;
    if (FcPatternGetInteger(match, FC_INDEX, 0, &index) != FcResultMatch) return NULL;
    return open_index((const char *)file, index, size);
}

static TTF_Font *open_fontconfig(const char *spec, float size, char **resolved)
{
    if (!FcInit()) return NULL;
    FcPattern *pat = FcNameParse((const FcChar8 *)spec);
    if (!pat) return NULL;
    FcConfigSubstitute(NULL, pat, FcMatchPattern);
    FcDefaultSubstitute(pat);
    FcResult result = FcResultNoMatch;
    FcPattern *match = FcFontMatch(NULL, pat, &result);
    FcPatternDestroy(pat);
    if (!match) return NULL;
    FcChar8 *file = NULL;
    TTF_Font *font = NULL;
    if (FcPatternGetString(match, FC_FILE, 0, &file) == FcResultMatch && file && *file) {
        font = open_face(match, file, size);
        if (font && resolved) *resolved = SDL_strdup((const char *)file);
    }
    FcPatternDestroy(match);
    return font;
}
#endif

static bool same_family(TTF_Font *font, const char *family)
{
    const char *name = TTF_GetFontFamilyName(font);
    return name && !strcmp(name, family);
}

static TTF_Font *open_variant(TTF_Font *primary, const char *path, float size, bool bold, bool italic)
{
    const char *family = TTF_GetFontFamilyName(primary);
    if (!family || !*family) return NULL;

    /* Prefer siblings of explicitly supplied fonts, including unregistered files. */
    const char *suffix = strrchr(path, '-');
    if (suffix && (!strcmp(suffix, "-Regular.ttf") || !strcmp(suffix, "-Regular.otf"))) {
        char *name;
        if (SDL_asprintf(&name, "%.*s-%s%s%s", (int)(suffix - path), path,
                         bold ? "Bold" : "", italic ? "Italic" : "", strrchr(suffix, '.')) >= 0) {
            TTF_Font *font = open_index(name, 0, size);
            SDL_free(name);
            if (font && same_family(font, family)) return font;
            if (font) TTF_CloseFont(font);
        }
    }
#ifdef N2T_HAVE_FONTCONFIG
    int weight = bold ? FC_WEIGHT_BOLD : FC_WEIGHT_REGULAR;
    int requested = italic ? FC_SLANT_ITALIC : FC_SLANT_ROMAN;
    FcPattern *pat = FcPatternBuild(NULL, FC_FAMILY, FcTypeString, family,
                                    FC_WEIGHT, FcTypeInteger, weight,
                                    FC_SLANT, FcTypeInteger, requested, NULL);
    if (!pat) return NULL;
    FcConfigSubstitute(NULL, pat, FcMatchPattern);
    FcDefaultSubstitute(pat);
    FcResult result;
    /* Inspect actual faces before Fontconfig can synthesize slant or weight. */
    FcFontSet *faces = FcFontSort(NULL, pat, FcFalse, NULL, &result);
    FcPatternDestroy(pat);
    if (!faces) return NULL;
    TTF_Font *font = NULL;
    for (int i = 0; i < faces->nfont; ++i) {
        FcPattern *face = faces->fonts[i];
        FcChar8 *other, *file;
        int w, slant;
        if (FcPatternGetInteger(face, FC_WEIGHT, 0, &w) != FcResultMatch || w != weight ||
            FcPatternGetInteger(face, FC_SLANT, 0, &slant) != FcResultMatch ||
            (slant != requested && !(italic && slant == FC_SLANT_OBLIQUE)) ||
            FcPatternGetString(face, FC_FILE, 0, &file) != FcResultMatch) continue;
        for (int j = 0; FcPatternGetString(face, FC_FAMILY, j, &other) == FcResultMatch; ++j) {
            if (strcmp((const char *)other, family)) continue;
            font = open_face(face, file, size);
            break;
        }
        if (font && same_family(font, family)) break;
        if (font) TTF_CloseFont(font);
        font = NULL;
    }
    FcFontSetDestroy(faces);
    return font;
#else
    return NULL;
#endif
}

int n2t_gui_renderer_reload_look(n2t_gui_renderer *r, const char *path, float size,
                                 const n2t_theme *theme)
{
    static const char *const paths[] = {
        "/usr/share/fonts/TTF/DejaVuSansMono.ttf",
        "/usr/share/fonts/truetype/dejavu/DejaVuSansMono.ttf",
        "/usr/share/fonts/Adwaita/AdwaitaMono-Regular.ttf",
        "/usr/share/fonts/IBM-Plex/IBMPlexMono-Regular.ttf",
        "/usr/share/fonts/TTF/IBMPlexMono-Regular.ttf",
        "/usr/share/fonts/truetype/liberation2/LiberationMono-Regular.ttf"};
    if (!r || !theme) return -EINVAL;
    for (surface *s = r->surfaces; s; s = s->next)
        clear_terminal_targets(s);
    r->theme = *theme;
    if (!r->ttf || !n2t_gui_valid_font_size(size)) return -EINVAL;
    if (!path) path = "";
    struct stat st = {0};
    if (*path && (stat(path, &st) || !S_ISREG(st.st_mode))) st = (struct stat){0};
    if (r->font_path && size == r->size && !strcmp(path, r->font_path) &&
        n2t_stat_unchanged(&st, &r->font_stat))
        return 0;
    TTF_Font *font = NULL;
    char *resolved = NULL;
    const char *opened = path;
    if (*path) {
        font = TTF_OpenFont(path, size);
#ifdef N2T_HAVE_FONTCONFIG
        if (!font && !strchr(path, '/')) {
            font = open_fontconfig(path, size, &resolved);
            if (resolved) opened = resolved;
        }
#endif
    } else {
        const char *primary = "/usr/share/fonts/TTF/IosevkaNerdFontMono-Regular.ttf";
        font = TTF_OpenFont(primary, size);
        if (font) opened = primary;
#ifdef N2T_HAVE_FONTCONFIG
        if (!font) {
            font = open_fontconfig("monospace", size, &resolved);
            if (resolved) opened = resolved;
        }
#endif
        for (size_t i = 0; !font && i < SDL_arraysize(paths); i++) {
            font = TTF_OpenFont(paths[i], size);
            if (font) opened = paths[i];
        }
    }
    if (!font) {
        SDL_free(resolved);
        return -ENOENT;
    }
    int w, h;
    if (!TTF_GetStringSize(font, "M", 1, &w, &h)) {
        TTF_CloseFont(font);
        SDL_free(resolved);
        return -EINVAL;
    }
    char *name = SDL_strdup(path);
    if (!name) {
        TTF_CloseFont(font);
        SDL_free(resolved);
        return -ENOMEM;
    }
    close_fonts(r);
    r->font_path = name;
    r->font_stat = st;
    r->font = font;
    if (r->sdl) {
        r->bold = open_variant(font, opened, size, true, false);
        r->italic = open_variant(font, opened, size, false, true);
        r->bold_italic = open_variant(font, opened, size, true, true);
    }
    SDL_free(resolved);
    r->size = size;
    r->grid = r->sdl ? resolved_grid(w, h) : n2t_grid_make(w, h);
    return 0;
}

void n2t_gui_renderer_destroy(n2t_gui_renderer *r)
{
    if (!r) return;
    n2t_gui_renderer_reset(r);
    close_fonts(r);
#ifdef N2T_HAVE_FONTCONFIG
    if (r->matches) FcFontSetDestroy(r->matches);
#endif
    if (r->ttf) TTF_Quit();
    free(r);
}

int n2t_gui_renderer_apply_compose_embed(n2t_gui_renderer *r, uint32_t id,
                                         const n2t_compose_embed *e)
{
    if (!r || !id || !e || !e->child_id || e->child_id == id || !e->w || !e->h) return -EINVAL;
    surface *s = lookup(r, id, true);
    if (!s) return -ENOMEM;
    child *c = malloc(sizeof *c);
    if (!c) return -ENOMEM;
    drop_child(s, e->child_id);
    child **p = &s->children;
    while (*p &&
           ((*p)->embed.z < e->z || ((*p)->embed.z == e->z && (*p)->embed.child_id < e->child_id)))
        p = &(*p)->next;
    *c = (child){*e, *p};
    *p = c;
    return 0;
}

uint64_t n2t_gui_renderer_stream_generation(n2t_gui_renderer *r, uint32_t id)
{
    surface *s = lookup(r, id, false);
    return s && s->tree ? s->generation : 0;
}

static bool extent(uint32_t w, uint32_t h)
{
    return w && h && (uint64_t)w * h <= 4096 * 4096;
}

int n2t_gui_renderer_scene(n2t_gui_renderer *r, n2t_desktop_scene m)
{
    if (!r || (m.nodes.len && !m.nodes.data) || (m.layers.len && !m.layers.data)) return -EINVAL;
    if (!m.revision || !m.input_epoch || !extent(m.width, m.height) ||
        !isfinite(m.scale) || m.scale <= 0 || m.nodes.len % 44 || m.nodes.len / 44 > 512 ||
        m.layers.len % 40 || m.layers.len / 40 > SDL_arraysize(r->layers)) return -EPROTO;

    /* Parent-first records rebuild paint order while retaining compatible frames. */
    for (surface *s = r->surfaces; s; s = s->next) {
        s->tree = 0;
        while (s->children) drop_child(s, s->children->embed.child_id);
    }
    for (unsigned i = 0; i < m.nodes.len; i += 44) {
        n2t_desktop_node n;
        if (n2t_decode_desktop_node(&n, m.nodes.data + i, 44) != 44 ||
            !n.stream_id || !n.generation || !extent(n.width, n.height) ||
            !n.w || !n.h || !isfinite(n.scale) || n.scale <= 0) return -EPROTO;
        surface *parent = lookup(r, n.parent_stream_id, false);
        if (n.parent_stream_id) {
            if (!parent || !parent->tree) return -EPROTO;
        } else if (n.x || n.y || n.w != n.width || n.h != n.height) return -EPROTO;
        surface *s = lookup(r, n.stream_id, false);
        if (s && s->tree) return -EPROTO;
        if (s && (s->generation != n.generation || s->width != n.width || s->height != n.height))
            n2t_gui_renderer_remove_surface(r, n.stream_id);
        int rc = n2t_gui_renderer_configure(r, n.stream_id, n.width, n.height);
        if (rc) return rc;
        s = lookup(r, n.stream_id, false);
        s->generation = n.generation;
        s->tree = parent ? parent->tree : n.stream_id;
        if (parent) {
            n2t_compose_embed e = {n.stream_id, n.x, n.y, n.w, n.h, i / 44};
            rc = n2t_gui_renderer_apply_compose_embed(r, parent->id, &e);
            if (rc) return rc;
        }
    }
    surface **link = &r->surfaces;
    while (*link) {
        surface *s = *link;
        if (s->tree) link = &s->next;
        else {
            *link = s->next;
            destroy_surface(s);
        }
    }
    r->layer_count = m.layers.len / 40;
    for (unsigned i = 0; i < r->layer_count; ++i) {
        n2t_desktop_layer *l = &r->layers[i];
        if (n2t_decode_desktop_layer(l, m.layers.data + i * 40, 40) != 40 ||
            !l->placement_id || !extent(l->content_w, l->content_h) ||
            !l->visible_w || !l->visible_h || l->visible_x < 0 || l->visible_y < 0 ||
            l->visible_x < l->content_x || l->visible_y < l->content_y ||
            (int64_t)l->visible_x + l->visible_w > m.width ||
            (int64_t)l->visible_y + l->visible_h > m.height ||
            (int64_t)l->visible_x + l->visible_w > (int64_t)l->content_x + l->content_w ||
            (int64_t)l->visible_y + l->visible_h > (int64_t)l->content_y + l->content_h)
            return -EPROTO;
        for (unsigned j = 0; j < i; ++j)
            if (r->layers[j].placement_id == l->placement_id) return -EPROTO;
        surface *s = lookup(r, l->root_stream_id, false);
        if (!s || s->tree != s->id) return -EPROTO;
    }
    return 0;
}

int n2t_gui_renderer_apply_compose_remove(n2t_gui_renderer *r, uint32_t id,
                                          const n2t_compose_remove *m)
{
    if (!r || !id || !m) return -EINVAL;
    surface *s = lookup(r, id, false);
    if (s) drop_child(s, m->child_id);
    return 0;
}

int n2t_gui_renderer_apply_cursor_presence(n2t_gui_renderer *r, uint32_t id,
                                           const n2t_cursor_presence *m)
{
    if (!r || !id || !m || !isfinite(m->x) || !isfinite(m->y)) return -EINVAL;
    surface *s = lookup(r, id, m->visible != 0);
    if (!s) return m->visible ? -ENOMEM : 0;
    cursor **p = &s->cursors;
    while (*p && (*p)->id < m->client_id) p = &(*p)->next;
    if (*p && (*p)->id == m->client_id) {
        if (!m->visible) {
            cursor *old = *p;
            *p = old->next;
            free(old);
            return 0;
        }
    } else {
        if (!m->visible) return 0;
        cursor *c = malloc(sizeof *c);
        if (!c) return -ENOMEM;
        c->next = *p;
        *p = c;
    }
    **p = (cursor){m->client_id, m->color, m->x, m->y, (*p)->next};
    return 0;
}

int n2t_gui_renderer_stage_draw_list(n2t_gui_renderer *r, uint32_t id, const void *payload,
                                     size_t len)
{
    if (!r || !id || !payload) return -EINVAL;
    n2t_draw_iter it;
    int rc = n2t_draw_iter_init(&it, payload, len);
    if (rc < 0) return rc;
    n2t_bytes commands = {it.next, it.remaining};
    n2t_draw_command cmd;
    while ((rc = n2t_draw_iter_next(&it, &cmd)) > 0) {
        if (it.depth > MAX_CLIPS) return -E2BIG;
        if (cmd.header.opcode == N2T_DRAW_LINE) {
            n2t_draw_line l = cmd.body.line;
            if (!isfinite(l.x1) || !isfinite(l.x2) || !isfinite(l.y1) || !isfinite(l.y2) ||
                !isfinite(l.width) || l.width < 0)
                return -EINVAL;
        } else if (cmd.header.opcode == N2T_DRAW_TEXT_RUN) {
            n2t_draw_text_run t = cmd.body.text_run;
            if (!isfinite(t.x) || !isfinite(t.y) || !isfinite(t.size) || t.size > (float)MAX_FONT)
                return -EINVAL;
        } else if (cmd.header.opcode == N2T_DRAW_ROUNDED_RECT &&
                   !isfinite(cmd.body.rounded_rect.radius))
            return -EINVAL;
    }
    if (rc < 0) return rc;
    surface *s = lookup(r, id, true);
    if (!s) return -ENOMEM;
    rc = n2t_buf_write(&s->pending_list, commands.data, commands.len);
    if (!rc) s->has_pending_list = true;
    return rc;
}

static void replace_list(n2t_buf *dst, n2t_buf *src)
{
    n2t_buf previous = *dst;
    *dst = *src;
    *src = previous;
    n2t_buf_clear(src);
}

static bool fits(int32_t x, int32_t y, uint32_t w, uint32_t h, uint32_t width, uint32_t height);
static bool oversized(uint32_t w, uint32_t h);

static bool shifted_row_equal(n2t_bytes a, n2t_bytes b)
{
    if (a.len != b.len) return false;
    while (a.len) {
        n2t_cell cell;
        int n = n2t_decode_cell(&cell, a.data, a.len);
        /* Wire cells start with u16 column, u16 row. Comparing the encoded
         * grapheme length too guarantees the same cell boundary in b. */
        if (n <= 0 || memcmp(a.data, b.data, 2) || memcmp(a.data + 4, b.data + 4, n - 4))
            return false;
        a.data += n;
        b.data += n;
        a.len -= n;
    }
    return true;
}

/* Require a unique improvement over staying put. Empty rows carry no evidence. */
static int terminal_shift(const terminal *old, const terminal *t, int aligned)
{
    /* shortcut: search up to eight rows, index row matches if larger shifts need reuse. */
    int limit = SDL_min(8, t->count - 1);
    int best = SDL_max(1, aligned), shift = 0;
    for (int delta = -limit; delta <= limit; delta++) {
        if (!delta) continue;
        int end = SDL_min(t->count, t->count - delta), matches = 0;
        for (int i = SDL_max(0, -delta); i < end && matches + end - i >= best; i++) {
            n2t_bytes row = t->rows[i].cells;
            if (row.len && shifted_row_equal(row, old->rows[i + delta].cells)) matches++;
        }
        if (matches > best) {
            best = matches;
            shift = delta;
        } else if (matches == best) {
            shift = 0;
        }
    }
    return shift;
}

/* Staging already validated the commands. Only retain an opaque clear, a
 * row-ordered grid and an optional opaque cursor confined to one row. */
static terminal *terminal_frame(surface *s)
{
    if (s->texture || !s->width || oversized(s->width, s->height)) return NULL;
    n2t_buf *list = &s->list;
    n2t_draw_clear clear;
    int n = n2t_decode_draw_clear(&clear, list->data, list->len);
    if (n <= 0 || n2t_rgba_a(clear.color) != 255) return NULL;
    n2t_draw_cell_grid_delta d;
    int m = n2t_decode_draw_cell_grid_delta(&d, list->data + n, list->len - n);
    if (m <= 0 || !fits(d.x, d.y, d.cell_w, d.cell_h, s->width, s->height)) return NULL;
    n += m;
    int rows = (s->height - d.y) / d.cell_h;
    n2t_draw_fill_rect cursor = {0};
    if ((size_t)n < list->len) {
        m = n2t_decode_draw_fill_rect(&cursor, list->data + n, list->len - n);
        if (m <= 0 || n + (size_t)m != list->len || n2t_rgba_a(cursor.color) != 255 ||
            !fits(cursor.x, cursor.y, cursor.w, cursor.h, s->width, s->height) ||
            cursor.y < d.y || (cursor.y - d.y) / d.cell_h >= rows ||
            (cursor.y - d.y) % d.cell_h + cursor.h > d.cell_h)
            return NULL;
    }
    terminal *t = s->scratch;
    if (!t || t->capacity < rows) {
        t = realloc(t, sizeof *t + rows * sizeof *t->rows);
        if (!t) return NULL;
        t->capacity = rows;
        s->scratch = t;
    }
    *t = (terminal){.capacity = t->capacity, .count = rows, .grid = d,
                    .clear = clear.color, .cursor = cursor};
    memset(t->rows, 0, rows * sizeof *t->rows);
    int cols = (s->width - d.x) / d.cell_w;
    int last = -1;
    while (d.cells.len) {
        n2t_cell c;
        int len = n2t_decode_cell(&c, d.cells.data, d.cells.len);
        if (len <= 0 || c.row >= rows || c.col >= cols || n2t_rgba_a(c.bg) != 255 ||
            c.row * cols + c.col <= last) return NULL;
        last = c.row * cols + c.col;
        n2t_bytes *row = &t->rows[c.row].cells;
        if (!row->len) row->data = d.cells.data;
        row->len += len;
        d.cells.data += len;
        d.cells.len -= len;
    }

    terminal *old = s->term;
    if (!old || !old->target || old->dirty || old->clear != t->clear || old->grid.x != d.x ||
        old->grid.y != d.y || old->grid.cell_w != d.cell_w || old->grid.cell_h != d.cell_h)
        return t;

    t->target = old->target;
    t->spare = old->spare;
    old->target = old->spare = NULL;
    return t;
}

/* Compare only once, when we know which of the coalesced commits will be painted. */
static void terminal_damage(terminal *t, const terminal *old)
{
    int rows = t->count;
    n2t_draw_cell_grid_delta d = t->grid;
    n2t_draw_fill_rect cursor = t->cursor;
    int aligned = 0, changed = 0;
    for (int i = 0; i < rows; ++i) {
        n2t_bytes a = old->rows[i].cells, b = t->rows[i].cells;
        if (a.len != b.len || (a.len && memcmp(a.data, b.data, a.len))) {
            t->rows[i].dirty = true;
            changed++;
        } else if (b.len) aligned++;
    }
    if (changed >= 2) t->shift = terminal_shift(old, t, aligned);
    if (t->shift) {
        for (int i = 0; i < rows; ++i) {
            int src = i + t->shift;
            t->rows[i].dirty = src < 0 || src >= rows ||
                !shifted_row_equal(t->rows[i].cells, old->rows[src].cells);
        }
    }
    t->dirty = changed != 0;
    if (t->shift || memcmp(&old->cursor, &cursor, sizeof cursor)) {
        if (old->cursor.w) {
            int row = (old->cursor.y - d.y) / d.cell_h - t->shift;
            if (row >= 0 && row < rows) t->rows[row].dirty = true;
        }
        if (cursor.w) t->rows[(cursor.y - d.y) / d.cell_h].dirty = true;
        t->dirty = true;
    }
}

static terminal *prepare_terminal(surface *s)
{
    if (!s->decode_list) return s->term;
    s->decode_list = false;
    /* An identical commit can keep all the borrowed pointers into the old list. */
    if (s->term && s->list.len == s->painted_list.len &&
        !memcmp(s->list.data, s->painted_list.data, s->list.len)) {
        replace_list(&s->list, &s->painted_list);
        return s->term;
    }
    terminal *next = terminal_frame(s);
    if (!next) {
        drop_terminal(s);
        return NULL;
    }
    if (next->target) terminal_damage(next, s->term);
    else clear_terminal_targets(s);
    s->scratch = s->term;
    s->term = next;
    n2t_buf_clear(&s->painted_list);
    return next;
}

static void commit_draw_lists(surface *s)
{
    if (!s->has_pending_list) return;
    /* Retain the painted bytes once, even across a burst of commits. */
    if (s->term && !s->decode_list) replace_list(&s->painted_list, &s->list);
    s->decode_list = true;
    replace_list(&s->list, &s->pending_list);
    s->has_list = true;
    s->has_pending_list = false;
}

int n2t_gui_renderer_apply_draw_list(n2t_gui_renderer *r, uint32_t id, const void *payload,
                                     size_t len)
{
    int rc = n2t_gui_renderer_stage_draw_list(r, id, payload, len);
    if (!rc) commit_draw_lists(lookup(r, id, false));
    return rc;
}

static SDL_PixelFormat pixel_format(uint16_t format)
{
    switch (format) {
    case N2T_PIXEL_FORMAT_RGBA8:
        return SDL_PIXELFORMAT_RGBA32;
    case N2T_PIXEL_FORMAT_BGRA8:
        return SDL_PIXELFORMAT_BGRA32;
    case N2T_PIXEL_FORMAT_RGB8:
        return SDL_PIXELFORMAT_RGB24;
    default:
        return SDL_PIXELFORMAT_UNKNOWN;
    }
}

static bool fits(int32_t x, int32_t y, uint32_t w, uint32_t h, uint32_t width, uint32_t height)
{
    return x >= 0 && y >= 0 && w && h && w <= width && h <= height && (uint32_t)x <= width - w &&
           (uint32_t)y <= height - h;
}

#ifdef N2T_GUI_GPU_LINK
bool n2t_gui_gpu_supported(SDL_Renderer *sdl)
{
    const char *driver = SDL_GetRendererName(sdl);
    if (!driver || strcmp(driver, "opengles2") || !SDL_FlushRenderer(sdl) ||
        !eglGetCurrentContext()) return false;
    const char *extensions = eglQueryString(eglGetCurrentDisplay(), EGL_EXTENSIONS);
    return extensions && strstr(extensions, "EGL_EXT_image_dma_buf_import_modifiers") &&
           SDL_GL_ExtensionSupported("GL_OES_EGL_image") &&
           eglGetProcAddress("eglCreateImageKHR") && eglGetProcAddress("eglDestroyImageKHR") &&
           eglGetProcAddress("glEGLImageTargetTexture2DOES");
}

bool n2t_gui_renderer_gpu_link(n2t_gui_renderer *r, uint32_t id, int fd)
{
    surface *s = lookup(r, id, false);
    int type = 0;
    struct sockaddr addr;
    socklen_t addrlen = sizeof addr;
    socklen_t len = sizeof type;
    if (!s || !s->cpu_sequence || s->retry_pixels || !s->pixels || !s->texture || fd < 0 ||
        getpeername(fd, &addr, &addrlen) || addr.sa_family != AF_UNIX ||
        getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &len) || type != SOCK_SEQPACKET) {
        n2t_log_msg(N2T_LOG_WARN, "GPU link unavailable for stream %u, using raster replay", id);
        return false;
    }
    close_gpu(s);
    const char *trace = getenv("N2T_GPU_TRACE");
    s->gpu_trace = trace && !strcmp(trace, "1");
    s->gpu_frame = (n2t_gpu_frame){0};
    s->gpu_socket = fd;
    return true;
}

void n2t_gui_renderer_gpu_base(n2t_gui_renderer *r, uint32_t id, uint64_t sequence)
{
    surface *s = lookup(r, id, false);
    if (!s) return;
    s->cpu_sequence = s->raster_dirty.w ? 0 : sequence;
    if (!s->cpu_sequence || s->retry_pixels) close_gpu(s);
}

static bool gpu_import(SDL_Renderer *sdl, SDL_Texture *dst, const n2t_gpu_frame *f,
                        int fd, unsigned long long *finish_ns)
{
    if (!SDL_FlushRenderer(sdl)) return false;
    SDL_PropertiesID props = SDL_GetTextureProperties(dst);
    GLuint target = SDL_GetNumberProperty(props, SDL_PROP_TEXTURE_OPENGLES2_TEXTURE_NUMBER, 0);
    if (!target || !eglGetCurrentContext() ||
        SDL_GetNumberProperty(props, SDL_PROP_TEXTURE_OPENGLES2_TEXTURE_TARGET_NUMBER, 0) != GL_TEXTURE_2D)
        return false;
    EGLDisplay display = eglGetCurrentDisplay();
    const EGLint attrs[] = {
        EGL_WIDTH, f->width, EGL_HEIGHT, f->height, EGL_LINUX_DRM_FOURCC_EXT, f->format,
        EGL_DMA_BUF_PLANE0_FD_EXT, fd, EGL_DMA_BUF_PLANE0_OFFSET_EXT, f->offset,
        EGL_DMA_BUF_PLANE0_PITCH_EXT, f->stride,
        EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT, (EGLint)f->modifier,
        EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT, (EGLint)(f->modifier >> 32), EGL_NONE
    };
    PFNEGLCREATEIMAGEKHRPROC create = (PFNEGLCREATEIMAGEKHRPROC)eglGetProcAddress("eglCreateImageKHR");
    PFNEGLDESTROYIMAGEKHRPROC destroy = (PFNEGLDESTROYIMAGEKHRPROC)eglGetProcAddress("eglDestroyImageKHR");
    PFNGLEGLIMAGETARGETTEXTURE2DOESPROC bind =
        (PFNGLEGLIMAGETARGETTEXTURE2DOESPROC)eglGetProcAddress("glEGLImageTargetTexture2DOES");
    EGLImageKHR image = create(display, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, NULL, attrs);
    if (!image) return false;

    GLint old_texture, old_fbo;
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &old_texture);
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &old_fbo);
    GLuint source = 0, fbo = 0;
    glGenTextures(1, &source);
    glGenFramebuffers(1, &fbo);
    if (source && fbo) {
        glBindTexture(GL_TEXTURE_2D, source);
        bind(GL_TEXTURE_2D, image);
        glBindFramebuffer(GL_FRAMEBUFFER, fbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, source, 0);
        glBindTexture(GL_TEXTURE_2D, target);
    }
    bool ok = glGetError() == GL_NO_ERROR && source && fbo &&
              glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE;
    if (ok) {
        glCopyTexSubImage2D(GL_TEXTURE_2D, 0, f->x, f->y, 0, 0, f->width, f->height);
        unsigned long long start = finish_ns ? n2t_gpu_now_ns() : 0;
        glFinish(); /* The bridge can reuse the slot immediately after release. */
        if (finish_ns) *finish_ns = n2t_gpu_now_ns() - start;
        ok = glGetError() == GL_NO_ERROR;
    }
    glBindFramebuffer(GL_FRAMEBUFFER, old_fbo);
    glBindTexture(GL_TEXTURE_2D, old_texture);
    glDeleteFramebuffers(1, &fbo);
    glDeleteTextures(1, &source);
    destroy(display, image);
    return ok;
}

static bool copy_gpu_frame(SDL_Renderer *sdl, surface *s, n2t_gui_gpu_copy *copy,
                           unsigned long long *finish_ns)
{
    const n2t_gpu_frame *f = &s->gpu_frame;
    SDL_Texture *dst = s->texture;
    if (!dst || dst->format != SDL_PIXELFORMAT_RGBA32 || dst->w != (int)s->width ||
        dst->h != (int)s->height || !fits(f->x, f->y, f->width, f->height, s->width, s->height) ||
        f->format != DRM_FORMAT_ABGR8888 || f->modifier == DRM_FORMAT_MOD_INVALID)
        return false;
    if (!s->gpu_back) {
        SDL_Surface *p = s->pixels;
        s->gpu_back = SDL_CreateTexture(sdl, p->format, SDL_TEXTUREACCESS_STREAMING, p->w, p->h);
        if (!s->gpu_back || !SDL_SetTextureBlendMode(s->gpu_back, SDL_BLENDMODE_BLEND))
            return false;
        if ((f->width != s->width || f->height != s->height) &&
            !SDL_UpdateTexture(s->gpu_back, NULL, p->pixels, p->pitch)) return false;
    }
    if (!copy(sdl, s->gpu_back, f, s->gpu_fd, finish_ns)) return false;
    s->texture = s->gpu_back;
    s->texture_path = FROM_GPU;
    /* Only a single link guarantees a fixed rectangle over the same base. */
    if (f->sequence == 1 && s->gpu_visible) {
        SDL_DestroyTexture(dst);
        dst = NULL;
    }
    s->gpu_back = dst;
    return true;
}

bool n2t_gui_renderer_gpu_poll(n2t_gui_renderer *r)
{
    return n2t_gui_renderer_gpu_poll_with_copy(r, gpu_import);
}

bool n2t_gui_renderer_gpu_poll_with_copy(n2t_gui_renderer *r, n2t_gui_gpu_copy *copy)
{
    bool changed = false;
    for (surface *s = r->surfaces; s; s = s->next) {
        if (s->gpu_socket < 0) continue;
        struct pollfd p = {s->gpu_socket, POLLIN, 0};
        int ready = poll(&p, 1, 0);
        if (ready > 0 && (p.revents & (POLLERR | POLLHUP | POLLNVAL))) {
            /* Keep the last complete image until the bridge commits its repair. */
            close_gpu(s);
            continue;
        }
        n2t_gpu_frame *f = &s->gpu_frame;
        if (s->gpu_fd < 0) {
            if (ready <= 0) continue;
            int rc = n2t_gpu_receive(s->gpu_socket, f, &s->gpu_fd);
            if (!rc) continue;
            if (rc < 0) {
                n2t_log_msg(N2T_LOG_WARN, "GPU frame receive failed for stream %u (%d)", s->id, rc);
                close_gpu(s);
                continue;
            }
        }
        /* The base commit and the GPU slot arrive on independent sockets. */
        if (s->retry_pixels || f->base_sequence > s->cpu_sequence ||
            (f->base_sequence == s->cpu_sequence && s->raster_dirty.w)) continue;
        unsigned long long start = s->gpu_trace ? n2t_gpu_now_ns() : 0, finish_ns = 0;
        if (f->base_sequence != s->cpu_sequence ||
            !copy_gpu_frame(r->sdl, s, copy, s->gpu_trace ? &finish_ns : NULL)) {
            n2t_log_msg(N2T_LOG_WARN, "GPU frame rejected for stream %u, using raster replay", s->id);
            close_gpu(s);
            continue;
        }
        unsigned long long copied = s->gpu_trace ? n2t_gpu_now_ns() : 0;
        if (f->sequence == 1)
            n2t_log_msg(N2T_LOG_INFO, "GPU link active for stream %u (%ux%u)", s->id, f->width, f->height);
        s->backend[0] = 0;
        s->gpu_visible = changed = true;
        close(s->gpu_fd);
        s->gpu_fd = -1;
        unsigned long long release = s->gpu_trace ? n2t_gpu_now_ns() : 0;
        if (n2t_gpu_release(s->gpu_socket, f->sequence)) {
            n2t_log_msg(N2T_LOG_WARN, "GPU frame release failed for stream %u", s->id);
            close_gpu(s);
        } else if (s->gpu_trace) {
            r->trace_present = true;
            fprintf(stderr, "N2T_GPU_TRACE side=gui stream=%u seq=%u base=%llu start_ns=%llu "
                    "copy_ns=%llu finish_ns=%llu release_ns=%llu release_call_ns=%llu\n",
                    s->id, f->sequence, (unsigned long long)f->base_sequence, start,
                    copied - start, finish_ns, release, n2t_gpu_now_ns() - release);
        }
    }
    return changed;
}
#endif

static bool valid_layout(uint32_t w, uint32_t h, uint32_t stride, SDL_PixelFormat fmt)
{
    return fmt && fits(0, 0, w, h, MAX_SIDE, MAX_SIDE) && w * h <= MAX_PIXELS &&
           stride >= w * SDL_BYTESPERPIXEL(fmt) && stride <= INT_MAX;
}

/* SDL 3.4.22 copies whole pitches even for partial-width rectangles. */
static void copy_rgba_rect(uint8_t *dst, int dst_pitch, const uint8_t *src, int src_pitch,
                           int w, int h)
{
    if (w * 4 == src_pitch && src_pitch == dst_pitch) {
        memcpy(dst, src, (size_t)h * (size_t)src_pitch);
        return;
    }
    for (int y = 0; y < h; ++y)
        memcpy(dst + (size_t)y * (size_t)dst_pitch, src + (size_t)y * (size_t)src_pitch,
               (size_t)w * 4);
}

static int grow(surface *s, int w, int h)
{
    /* Keep a failed commit immutable if another frame starts before retry. */
    SDL_Surface *old = s->pixels ? s->pixels : s->retry_pixels;
    if (old) {
        w = SDL_max(w, old->w);
        h = SDL_max(h, old->h);
        if (s->pixels && w == old->w && h == old->h) return 0;
    }
    if (w * h > MAX_PIXELS) return -E2BIG;
    SDL_PixelFormat fmt = SDL_PIXELFORMAT_RGBA32;
    SDL_Surface *pixels = SDL_CreateSurface(w, h, fmt);
    if (!pixels) return -ENOMEM;
    if (old)
        copy_rgba_rect(pixels->pixels, pixels->pitch, old->pixels, old->pitch, old->w, old->h);
    SDL_DestroySurface(s->pixels);
    s->pixels = pixels;
    /* After resize the previous texture may match the new staging size. */
    s->raster_dirty = (SDL_Rect){0, 0, w, h};
    return 0;
}

static int stage_pixels(surface *s, SDL_Rect rect, SDL_PixelFormat fmt, const void *src, int pitch)
{
    SDL_Surface *p = s->pixels;
    uint8_t *dst = (uint8_t *)p->pixels + (size_t)rect.y * p->pitch + (size_t)rect.x * 4;
    if (fmt == p->format)
        copy_rgba_rect(dst, p->pitch, src, pitch, rect.w, rect.h);
    else if (!SDL_ConvertPixels(rect.w, rect.h, fmt, src, pitch, p->format, dst, p->pitch))
        return -EIO;
    SDL_GetRectUnion(&s->raster_dirty, &rect, &s->raster_dirty);
    return 0;
}

static bool exceeds_texture_limit(SDL_Renderer *sdl, uint32_t w, uint32_t h)
{
    Sint64 limit = SDL_GetNumberProperty(SDL_GetRendererProperties(sdl),
                                         SDL_PROP_RENDERER_MAX_TEXTURE_SIZE_NUMBER, MAX_SIDE);
    return SDL_max(w, h) > SDL_clamp(limit, 1, MAX_SIDE);
}

static bool upload_texture(SDL_Renderer *sdl, surface *s, int w, int h, const void *pixels,
                           SDL_PixelFormat format, SDL_Colorspace colorspace, SDL_BlendMode blend,
                           int pitch, SDL_Rect rect, bool report)
{
    if (!rect.w) rect = (SDL_Rect){0, 0, w, h};
    if (exceeds_texture_limit(sdl, w, h)) return false;

    SDL_Texture *texture = s->texture;
#ifdef N2T_GUI_GPU_LINK
    if (s->gpu_visible) texture = NULL; /* Keep the last GPU frame intact through repair. */
#endif
    if (!texture || texture->format != format || s->texture_colorspace != colorspace ||
        texture->w != w || texture->h != h) {
#ifdef __linux__
        texture = format != SDL_PIXELFORMAT_RGBA32
            ? n2t_gui_video_texture(sdl, format, colorspace, w, h)
            : SDL_CreateTexture(sdl, format, SDL_TEXTUREACCESS_STREAMING, w, h);
#else
        texture = SDL_CreateTexture(sdl, format, SDL_TEXTUREACCESS_STREAMING, w, h);
#endif
        if (!texture || !SDL_SetTextureBlendMode(texture, blend) ||
            !SDL_UpdateTexture(texture, NULL, pixels, pitch)) {
            if (texture) SDL_DestroyTexture(texture);
            goto failed;
        }
        SDL_DestroyTexture(s->texture);
        s->texture = texture;
        s->texture_colorspace = colorspace;
#ifdef N2T_GUI_GPU_LINK
        s->gpu_visible = false;
#endif
    } else if (format != SDL_PIXELFORMAT_RGBA32) {
        if (!SDL_SetTextureBlendMode(texture, blend) ||
            !SDL_UpdateTexture(texture, NULL, pixels, pitch)) goto failed;
    } else {
        const uint8_t *src = (const uint8_t *)pixels + rect.y * pitch + rect.x * 4;
        if (!SDL_SetTextureBlendMode(texture, blend) ||
            !SDL_UpdateTexture(texture, &rect, src, pitch)) goto failed;
    }
    drop_terminal(s);
    return true;

failed:
    if (report) {
#ifndef __EMSCRIPTEN__
        n2t_log_msg(N2T_LOG_WARN, "raster texture %dx%d: %s", w, h, SDL_GetError());
#endif
        fprintf(stderr, "n2t-gui: raster texture %dx%d: %s\n", w, h, SDL_GetError());
    }
    return false;
}

static bool upload_raster(SDL_Renderer *sdl, surface *s, SDL_Rect rect, bool report)
{
    SDL_Surface *p = s->retry_pixels;
    if (!upload_texture(sdl, s, p->w, p->h, p->pixels, SDL_PIXELFORMAT_RGBA32,
                        SDL_COLORSPACE_SRGB, SDL_BLENDMODE_BLEND, p->pitch, rect, report)) return false;
    s->texture_path = s->committed_path;
    s->backend[0] = 0;
    s->video_visible = false;
    if (s->pixels) SDL_DestroySurface(p);
    else s->pixels = p;
    s->retry_pixels = NULL;
    if (s->has_retry_list) {
        replace_list(&s->list, &s->retry_list);
        s->has_list = true;
        s->has_retry_list = false;
    }
    return true;
}

bool n2t_gui_renderer_upload_pending(n2t_gui_renderer *r, uint32_t id)
{
    surface *s = lookup(r, id, false);
    return s && s->retry_pixels;
}

bool n2t_gui_renderer_retry_scaled(n2t_gui_renderer *r)
{
    return r->retry_scaled;
}

bool n2t_gui_renderer_retry_uploads(n2t_gui_renderer *r)
{
    bool changed = false;
    for (surface *s = r->surfaces; s; s = s->next)
        if (s->retry_pixels && upload_raster(r->sdl, s, (SDL_Rect){0}, false)) changed = true;
    return changed;
}

void n2t_gui_renderer_invalidate_targets(n2t_gui_renderer *r, bool device_reset)
{
    if (!r) return;
    SDL_DestroyTexture(r->canvas);
    r->canvas = NULL;
    if (device_reset) clear_glyphs(r);
#ifdef N2T_GUI_GPU_LINK
    if (device_reset) r->trace_present = false;
#endif
    for (surface *s = r->surfaces; s; s = s->next) {
        clear_terminal_targets(s);
        SDL_DestroyTexture(s->scaled);
        s->scaled = NULL;
        if (!device_reset) continue;
#ifdef N2T_GUI_GPU_LINK
        /* Closing the link requests raster repair from the bridge. */
        close_gpu(s);
        s->cpu_sequence = 0;
        s->gpu_visible = false;
#endif
        SDL_DestroyTexture(s->texture);
        s->texture = NULL;
        s->texture_path = 0;
        s->backend[0] = 0;
        /* Video resumes with the next decoded frame or the server's exact repair. */
        s->video_visible = false;
        /* Staging writes in place. Only a clean CPU base is safe to replay. */
        if (!s->retry_pixels && !s->raster_dirty.w) {
            s->retry_pixels = s->pixels;
            s->pixels = NULL;
        }
    }
    if (device_reset) n2t_gui_renderer_retry_uploads(r);
}

int n2t_gui_renderer_commit_frame(n2t_gui_renderer *r, uint32_t id)
{
    if (!r || !id) return -EINVAL;
    surface *s = lookup(r, id, false);
    if (!s) return 0;
    s->committed = true;
#ifdef N2T_GUI_GPU_LINK
    if (s->gpu_visible) {
        if (s->pixels) s->raster_dirty = (SDL_Rect){0, 0, s->pixels->w, s->pixels->h};
        close_gpu(s);
    }
#endif
    if (s->raster_dirty.w || s->retry_pixels) {
        bool first = !s->retry_pixels;
        if (s->pixels) {
            SDL_DestroySurface(s->retry_pixels);
            s->retry_pixels = s->pixels;
            /* Restoring the CPU base after a GPU link can have no new damage. */
            if (s->staged_path) s->committed_path = s->staged_path;
            s->staged_path = 0;
            s->pixels = NULL;
        }
        SDL_Rect rect = s->raster_dirty;
        s->raster_dirty = (SDL_Rect){0};
        if (!upload_raster(r->sdl, s, rect, first)) {
            if (s->has_pending_list) {
                replace_list(&s->retry_list, &s->pending_list);
                s->has_retry_list = true;
                s->has_pending_list = false;
            }
            return 0;
        }
    } else if (!s->pixels && s->texture && !s->video_visible) {
        SDL_DestroyTexture(s->texture);
        s->texture = NULL;
    }
    commit_draw_lists(s);
    return 0;
}

bool n2t_gui_renderer_frames_unchanged(n2t_gui_renderer *r)
{
    bool found = false;
    for (surface *s = r->surfaces; s; s = s->next) {
        if (!s->committed) continue;
        terminal *t = prepare_terminal(s);
        if (!t || !t->target || t->dirty || s->retry_pixels) return false;
        s->committed = false;
        found = true;
    }
    return found;
}

bool n2t_gui_renderer_video_target(n2t_gui_renderer *r, uint32_t id, uint32_t w, uint32_t h)
{
    surface *s = lookup(r, id, false);
    return s && s->width == w && s->height == h && !s->raster_dirty.w && !s->has_pending_list;
}

static bool oversized(uint32_t w, uint32_t h)
{
    return w > MAX_SIDE || h > MAX_SIDE || w * h > MAX_PIXELS;
}

#ifdef __linux__
void n2t_gui_renderer_discard_video(n2t_gui_renderer *r, uint32_t id)
{
    surface *s = lookup(r, id, false);
    if (!s || !s->video_visible) return;
    SDL_DestroyTexture(s->texture);
    s->texture = NULL;
    s->video_visible = false;
}

int n2t_gui_renderer_commit_yuv(n2t_gui_renderer *r, uint32_t id, unsigned format,
                                unsigned colorspace, const void *pixels, size_t bytes,
                                const char *backend)
{
    surface *s = lookup(r, id, false);
    if (!s || !pixels || (format != N2T_VIDEO_NV12 && format != N2T_VIDEO_IYUV) ||
        colorspace > N2T_VIDEO_BT709_FULL || !(n2t_gui_video_formats(r->sdl) & format)) return -EINVAL;
    unsigned w = s->width, h = s->height;
    if (!w || !h || w > 4096 || h > 4096 || ((w | h) & 1) || w * h > 4096 * 2160 ||
        bytes != w * h * 3 / 2) return -EINVAL;
    SDL_PixelFormat fmt = n2t_gui_video_format(format);
    SDL_Colorspace cs = n2t_gui_video_colorspace(colorspace);
    if (!upload_texture(r->sdl, s, w, h, pixels, fmt, cs, SDL_BLENDMODE_NONE, w, (SDL_Rect){0}, true)) return -EIO;
    clear_raster(s);
    snprintf(s->backend, sizeof s->backend, "%s", backend);
    s->video_visible = true;
    return 0;
}
#endif

int n2t_gui_renderer_commit_video(n2t_gui_renderer *r, uint32_t id, const void *rgba, const char *backend)
{
    surface *s = lookup(r, id, false);
    if (!s || !rgba) return -EINVAL;
    if (oversized(s->width, s->height)) return -E2BIG;
    int w = s->width, h = s->height;
    if (!upload_texture(r->sdl, s, w, h, rgba, SDL_PIXELFORMAT_RGBA32,
                        SDL_COLORSPACE_SRGB, SDL_BLENDMODE_NONE, w * 4, (SDL_Rect){0}, true)) return -EIO;

    /* Only the texture owns this frame. Exact repair rebuilds the CPU raster. */
    clear_raster(s);
    snprintf(s->backend, sizeof s->backend, "%s", backend);
    s->video_visible = true;
    return 0;
}

int n2t_gui_renderer_apply_raster_tile(n2t_gui_renderer *r, uint32_t id, uint16_t flags,
                                       const n2t_raster_tile *t)
{
    if (!r || !id || !t || !t->pixels.data) return -EINVAL;
    surface *s = lookup(r, id, false);
    bool configured = s && s->width;
    SDL_PixelFormat fmt = pixel_format(t->format);
    if (!valid_layout(t->w, t->h, t->stride, fmt) ||
        !fits(t->x, t->y, t->w, t->h, configured ? s->width : MAX_SIDE,
              configured ? s->height : MAX_SIDE))
        return -EINVAL;
    if (t->stride > N2T_MAX_PAYLOAD_LEN / t->h || t->pixels.len > N2T_MAX_PAYLOAD_LEN)
        return -EMSGSIZE;
    uint32_t size = t->stride * t->h;
    uint8_t *decoded = NULL;
    const void *src = t->pixels.data;
    if (flags & (N2T_FLAG_COMPRESSED_LZ4 | N2T_FLAG_COMPRESSED_ZSTD)) {
        decoded = malloc(size);
        if (!decoded) return -ENOMEM;
        int n = n2t_raster_decompress(flags, decoded, size, src, t->pixels.len);
        if (n != (int)size) {
            free(decoded);
            return n < 0 ? n : -EINVAL;
        }
        src = decoded;
    } else if (t->pixels.len != size)
        return -EINVAL;
    if (s && oversized(s->width, s->height)) {
        free(decoded);
        return 0;
    }
    if (!s) s = lookup(r, id, true);
    SDL_Rect rect = {t->x, t->y, (int)t->w, (int)t->h};
    int rc = s ? grow(s, rect.x + rect.w, rect.y + rect.h) : -ENOMEM;
    if (!rc) rc = stage_pixels(s, rect, fmt, src, (int)t->stride);
    if (!rc) s->staged_path |= FROM_TILE;
    free(decoded);
    return rc;
}

int n2t_gui_renderer_apply_shm_attach(n2t_gui_renderer *r, uint32_t id, const n2t_shm_attach *a,
                                      int fd)
{
    if (!r || !id || !a || !a->buffer_id || fd < 0) return -EINVAL;
    surface *s = lookup(r, id, false);
    if (!s || s->width != a->width || s->height != a->height) return -EINVAL;
    if (oversized(s->width, s->height)) return -E2BIG;
    if (!valid_layout(a->width, a->height, a->stride, pixel_format(a->format)) ||
        a->format != N2T_PIXEL_FORMAT_RGBA8 || a->offset || a->stride != a->width * 4 ||
        a->size > 64 * 1024 * 1024 || (uint64_t)a->stride * a->height != a->size)
        return -EINVAL;
    if (s->snapshot.map.size) return -EEXIST;
    int rc = n2t_shm_check_snapshot(fd, (size_t)a->size);
    if (rc < 0) return rc;
    rc = n2t_plat_map_shared_buffer(fd, (size_t)a->size, false, &s->snapshot.map);
    if (rc < 0) return rc;
    s->snapshot.info = *a;
    return 0;
}

int n2t_gui_renderer_release_shm(n2t_gui_renderer *r, uint32_t id, uint32_t bid)
{
    if (!r || !id) return -EINVAL;
    surface *s = lookup(r, id, false);
    if (!s || !s->snapshot.map.size || s->snapshot.info.buffer_id != bid) return -ENOENT;
    n2t_shm_destroy(&s->snapshot.map);
    return 0;
}

int n2t_gui_renderer_apply_shm_damage(n2t_gui_renderer *r, uint32_t id, const n2t_shm_damage *d)
{
    if (!r || !id || !d) return -EINVAL;
    surface *s = lookup(r, id, false);
    if (!s || !s->snapshot.map.size || s->snapshot.info.buffer_id != d->buffer_id) return -ENOENT;
    const n2t_shm_attach *a = &s->snapshot.info;
    if (s->width != a->width || s->height != a->height) return -EINVAL;
    if (!d->sequence || !fits(d->x, d->y, d->w, d->h, a->width, a->height)) return -EINVAL;
    SDL_PixelFormat fmt = pixel_format(a->format);
    int rc = grow(s, (int)a->width, (int)a->height);
    if (rc < 0) return rc;
    const uint8_t *src = (const uint8_t *)s->snapshot.map.data +
                         (size_t)d->y * a->stride + (size_t)d->x * 4;
    rc = stage_pixels(s, (SDL_Rect){d->x, d->y, (int)d->w, (int)d->h}, fmt, src, (int)a->stride);
    if (!rc) s->staged_path |= FROM_SHM;
    return rc;
}

static bool color(SDL_Renderer *s, uint32_t c)
{
    return SDL_SetRenderDrawColor(s, n2t_rgba_r(c), n2t_rgba_g(c), n2t_rgba_b(c), n2t_rgba_a(c));
}

static bool fill(SDL_Renderer *s, SDL_Rect rect, uint32_t c)
{
    if (!rect.w || !rect.h) return true;
    SDL_FRect f;
    SDL_RectToFRect(&rect, &f);
    if (!color(s, c)) return false;
    /* SDL software blends even opaque spans unless blending is explicitly disabled. */
    const char *driver = n2t_rgba_a(c) == 255 ? SDL_GetRendererName(s) : NULL;
    if (!driver || strcmp(driver, SDL_SOFTWARE_RENDERER))
        return SDL_RenderFillRect(s, &f);
    SDL_BlendMode mode;
    if (!SDL_GetRenderDrawBlendMode(s, &mode)) return false;
    if (mode != SDL_BLENDMODE_BLEND) return SDL_RenderFillRect(s, &f);
    if (!SDL_SetRenderDrawBlendMode(s, SDL_BLENDMODE_NONE)) return false;
    bool ok = SDL_RenderFillRect(s, &f);
    return SDL_SetRenderDrawBlendMode(s, mode) && ok;
}

/* Intersect before narrowing translated wire coordinates to SDL ints. */
static SDL_Rect intersect(SDL_Rect clip, int64_t x, int64_t y, int64_t w, int64_t h)
{
    int64_t left = SDL_max(x, clip.x), top = SDL_max(y, clip.y);
    int64_t right = SDL_min(x + w, clip.x + clip.w), bottom = SDL_min(y + h, clip.y + clip.h);
    if (right <= left || bottom <= top) return (SDL_Rect){0};
    return (SDL_Rect){(int)left, (int)top, (int)(right - left), (int)(bottom - top)};
}

static bool covers(n2t_string str, TTF_Font *font, const void *charset)
{
#ifndef N2T_HAVE_FONTCONFIG
    (void)charset;
#endif
    size_t left = str.len;
    while (left) {
        Uint32 c = SDL_StepUTF8(&str.data, &left);
        if (!c) break;
        /* Joiners and variation selectors need no standalone glyph. */
        if (c == 0x200c || c == 0x200d || (c >= 0xfe00 && c <= 0xfe0f) ||
            (c >= 0xe0100 && c <= 0xe01ef)) continue;
#ifdef N2T_HAVE_FONTCONFIG
        if (charset) {
            if (!FcCharSetHasChar(charset, c)) return false;
            continue;
        }
#endif
        if (!TTF_FontHasGlyph(font, c)) return false;
    }
    return true;
}

#ifdef N2T_HAVE_FONTCONFIG
static TTF_Font *fallback_font(n2t_gui_renderer *r, n2t_string str, float size)
{
    for (size_t i = 0; i < r->nfallback; i++)
        if (covers(str, r->fallback[i], NULL)) return r->fallback[i];
    if (!r->matches) {
        FcPattern *pattern = FcPatternCreate();
        if (!pattern) return NULL;
        FcConfigSubstitute(NULL, pattern, FcMatchPattern);
        FcDefaultSubstitute(pattern);
        FcResult result;
        r->matches = FcFontSort(NULL, pattern, FcTrue, NULL, &result);
        FcPatternDestroy(pattern);
        if (!r->matches) return NULL;
    }
    for (int i = 0; i < r->matches->nfont; i++) {
        FcPattern *match = r->matches->fonts[i];
        FcCharSet *charset;
        FcChar8 *file;
        if (FcPatternGetCharSet(match, FC_CHARSET, 0, &charset) != FcResultMatch ||
            !covers(str, NULL, charset) ||
            FcPatternGetString(match, FC_FILE, 0, &file) != FcResultMatch) continue;
        TTF_Font *font = open_face(match, file, size);
        if (!font) continue;
        if (!covers(str, font, NULL)) {
            TTF_CloseFont(font);
            continue;
        }
        if (r->nfallback == SDL_arraysize(r->fallback))
            TTF_CloseFont(r->fallback[--r->nfallback]);
        r->fallback[r->nfallback++] = font;
        return font;
    }
    return NULL;
}
#endif

static bool flush_glyphs(n2t_gui_renderer *r)
{
    int n = r->vertex_count;
    r->vertex_count = 0;
    return !n || SDL_RenderGeometry(r->sdl, r->atlas, r->vertices, n, NULL, 0);
}

/* Pack shelves in a bounded atlas. The caller submits outstanding quads before
 * a miss, so growth and eviction can safely recycle all texture coordinates. */
static bool pack_glyph(n2t_gui_renderer *r, SDL_Surface *bitmap, SDL_Rect *rect)
{
    int w = bitmap->w, h = bitmap->h;
    if (w > MAX_ATLAS || h > MAX_ATLAS || bitmap->format != SDL_PIXELFORMAT_ARGB8888)
        return false;
    int side = r->atlas ? r->atlas->w : 0;
    if (r->atlas_x + w > side) {
        r->atlas_y += r->shelf_h;
        r->atlas_x = r->shelf_h = 0;
    }
    if (w > side || r->atlas_y + h > side || r->glyph_count == GLYPHS) {
        int next = side ? SDL_min(side * 2, MAX_ATLAS) : 256;
        while (next < w || next < h) next *= 2;
        if (exceeds_texture_limit(r->sdl, next, next)) return false;
        clear_glyphs(r);
        r->atlas = SDL_CreateTexture(r->sdl, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STATIC,
                                     next, next);
        if (!r->atlas || !SDL_SetTextureBlendMode(r->atlas, SDL_BLENDMODE_BLEND)) {
            clear_glyphs(r);
            return false;
        }
    }
    *rect = (SDL_Rect){r->atlas_x, r->atlas_y, w, h};
    if (!SDL_UpdateTexture(r->atlas, rect, bitmap->pixels, bitmap->pitch)) return false;
    r->atlas_x += w;
    r->shelf_h = SDL_max(r->shelf_h, h);
    return true;
}

static SDL_Texture *load_glyph(n2t_gui_renderer *r, n2t_string str, float size, uint16_t style,
                               glyph **bucket, SDL_Rect *rect)
{
    TTF_Font *font = r->font;
    TTF_FontStyleFlags primary = TTF_GetFontStyle(font);
    TTF_FontStyleFlags requested = primary | style;
    if (requested != primary && requested == (TTF_STYLE_BOLD | TTF_STYLE_ITALIC) && r->bold_italic)
        font = r->bold_italic;
    else if (primary == TTF_STYLE_NORMAL && (style & TTF_STYLE_ITALIC) && r->italic)
        font = r->italic;
    else if (primary == TTF_STYLE_NORMAL && (style & TTF_STYLE_BOLD) && r->bold)
        font = r->bold;
    if (font != r->font && !covers(str, font, NULL)) font = r->font;
#ifdef N2T_HAVE_FONTCONFIG
    if (font == r->font && !covers(str, font, NULL)) {
        TTF_Font *fallback = fallback_font(r, str, size);
        if (fallback) font = fallback;
    }
#endif
    if (TTF_GetFontSize(font) != size && !TTF_SetFontSize(font, size)) return NULL;
    TTF_FontStyleFlags saved = TTF_GetFontStyle(font);
    TTF_FontStyleFlags flags = saved | requested;
    if (flags != saved) TTF_SetFontStyle(font, flags);
    int w, h;
    SDL_Surface *bitmap = NULL;
    if (TTF_GetStringSize(font, str.data, str.len, &w, &h) && w > 0 && h > 0 &&
        w <= MAX_SIDE && h <= MAX_SIDE && w * h <= 1024 * 1024)
        bitmap = TTF_RenderText_Blended(font, str.data, str.len, (SDL_Color){255, 255, 255, 255});
    if (flags != saved) TTF_SetFontStyle(font, saved);
    if (!bitmap) return NULL;
    SDL_Texture *texture;
    char *key = malloc(str.len);
    if (key && pack_glyph(r, bitmap, rect)) {
        memcpy(key, str.data, str.len);
        glyph *g = &r->cache[r->glyph_count++];
        *g = (glyph){*bucket, *rect, size, style, key, str.len};
        *bucket = g;
        texture = r->atlas;
    } else {
        free(key);
        *rect = (SDL_Rect){0, 0, bitmap->w, bitmap->h};
        texture = SDL_CreateTextureFromSurface(r->sdl, bitmap);
    }
    SDL_DestroySurface(bitmap);
    return texture;
}

static bool queue_glyph(n2t_gui_renderer *r, SDL_Rect src, SDL_FRect dst, uint32_t fg)
{
    if (r->vertex_count == SDL_arraysize(r->vertices) && !flush_glyphs(r)) return false;
    SDL_FColor color = {n2t_rgba_r(fg) / 255.f, n2t_rgba_g(fg) / 255.f,
                        n2t_rgba_b(fg) / 255.f, n2t_rgba_a(fg) / 255.f};
    float scale = 1.f / r->atlas->w;
    float u = src.x * scale, v = src.y * scale;
    float right = (src.x + src.w) * scale, bottom = (src.y + src.h) * scale;
    SDL_Vertex *q = r->vertices + r->vertex_count;
    q[0] = (SDL_Vertex){{dst.x, dst.y}, color, {u, v}};
    q[1] = (SDL_Vertex){{dst.x + dst.w, dst.y}, color, {right, v}};
    q[2] = (SDL_Vertex){{dst.x + dst.w, dst.y + dst.h}, color, {right, bottom}};
    q[3] = q[0];
    q[4] = q[2];
    q[5] = (SDL_Vertex){{dst.x, dst.y + dst.h}, color, {u, bottom}};
    r->vertex_count += 6;
    return true;
}

/* Block elements tile the cell exactly, even when the font has fractional bearings. */
static bool draw_block(SDL_Renderer *out, SDL_Rect cell, Uint32 cp, uint32_t fg)
{
    int w = cell.w, h = cell.h;
    if (cp >= 0x2596) {
        /* Quadrant bits in reading order, starting at the upper left. */
        static const uint8_t masks[] = {4, 8, 1, 13, 9, 7, 11, 2, 6, 14};
        for (int i = 0; i < 4; ++i) {
            if (!(masks[cp - 0x2596] & (1 << i))) continue;
            int x = i & 1 ? w / 2 : 0, y = i & 2 ? h / 2 : 0;
            SDL_Rect q = {cell.x + x, cell.y + y, i & 1 ? w - x : w / 2, i & 2 ? h - y : h / 2};
            if (!fill(out, q, fg)) return false;
        }
        return true;
    }
    if (cp == 0x2580 || cp == 0x2594)
        cell.h = cp == 0x2580 ? h / 2 : SDL_max(1, h / 8);
    else if (cp <= 0x2588) {
        int top = h * (0x2588 - cp) / 8;
        cell.y += top;
        cell.h -= top;
    } else if (cp <= 0x258f)
        cell.w = SDL_max(1, w * (0x2590 - cp) / 8);
    else {
        int left = cp == 0x2590 ? w / 2 : w * 7 / 8;
        cell.x += left;
        cell.w -= left;
    }
    return fill(out, cell, fg);
}

static bool blank(n2t_string str)
{
    return !str.len || (str.len == 1 && str.data[0] == ' ');
}

static bool draw_glyph(n2t_gui_renderer *r, n2t_string str, float x, float y, float size,
                       uint16_t style, uint32_t fg, int cw, int ch, bool clip_cell)
{
    if (blank(str)) return true;
    Uint32 cp = 0;
    if (cw && str.len == 3 && (uint8_t)str.data[0] == 0xe2) {
        const char *p = str.data;
        size_t left = str.len;
        cp = SDL_StepUTF8(&p, &left);
        if ((cp >= 0x2580 && cp <= 0x2590) || (cp >= 0x2594 && cp <= 0x259f))
            return flush_glyphs(r) && draw_block(r->sdl, (SDL_Rect){(int)x, (int)y, cw, ch}, cp, fg);
    }
    SDL_Rect rect;
    SDL_Texture *t = NULL;
    if (r->font) {
        uint32_t hash = (uint32_t)(size * 64) + style;
        for (uint32_t i = 0; i < str.len; i++) hash = hash * 16777619u ^ (uint8_t)str.data[i];
        glyph **bucket = &r->buckets[hash % GLYPHS];
        for (glyph *g = *bucket; g; g = g->next) {
            if (g->len == str.len && g->size == size && g->style == style &&
                !memcmp(g->key, str.data, str.len)) {
                rect = g->rect;
                t = r->atlas;
                break;
            }
        }
        if (!t) {
            if (!flush_glyphs(r)) return false;
            t = load_glyph(r, str, size, style, bucket, &rect);
        }
    }
    if (!t) {
        char fallback[2] = {str.len == 1 ? str.data[0] : '?', 0};
        const int side = SDL_DEBUG_TEXT_FONT_CHARACTER_SIZE;
        if (!color(r->sdl, fg)) return false;
        if (!cw) return SDL_RenderDebugText(r->sdl, x, y, fallback);
        SDL_Rect saved;
        clip_cell |= cw < side || ch < side;
        if (clip_cell) {
            if (!SDL_GetRenderClipRect(r->sdl, &saved)) return false;
            SDL_Rect cell = intersect(saved, (int64_t)x, (int64_t)y, cw, ch);
            if (!SDL_SetRenderClipRect(r->sdl, &cell)) return false;
        }
        bool ok = SDL_RenderDebugText(r->sdl, x + (float)(cw - side) / 2,
                                      y + (float)(ch - side) / 2, fallback);
        if (clip_cell && !SDL_SetRenderClipRect(r->sdl, &saved)) return false;
        return ok;
    }
    SDL_FRect dst = {x, y, (float)rect.w, (float)rect.h};
    SDL_FRect src;
    SDL_RectToFRect(&rect, &src);
    bool box = (cp >= 0x2500 && cp <= 0x2503) || (cp >= 0x250c && cp <= 0x254b) ||
               (cp >= 0x2550 && cp <= 0x2570) || (cp >= 0x2574 && cp <= 0x257f);
    if (box) {
        /* Sample inside the antialiased ends of continuous box strokes. */
        int dx = rect.w / 8, dy = rect.h / 8;
        src = (SDL_FRect){rect.x + dx, rect.y + dy, rect.w - 2 * dx, rect.h - 2 * dy};
        dst.w = cw;
        dst.h = ch;
    } else if (cw && ch) {
        if (rect.w > cw || rect.h > ch) {
            float scale = SDL_min((float)cw / rect.w, (float)ch / rect.h);
            dst.w = SDL_max(1, SDL_roundf(rect.w * scale));
            dst.h = SDL_max(1, SDL_roundf(rect.h * scale));
        }
        dst.x += (float)((cw - (int)dst.w) / 2);
        dst.y += (float)((ch - (int)dst.h) / 2);
    }
    if (!box && t == r->atlas) return queue_glyph(r, rect, dst, fg);
    bool ok = flush_glyphs(r) && (!box || SDL_SetTextureScaleMode(t, SDL_SCALEMODE_NEAREST)) &&
              SDL_SetTextureColorMod(t, n2t_rgba_r(fg), n2t_rgba_g(fg), n2t_rgba_b(fg)) &&
              SDL_SetTextureAlphaMod(t, n2t_rgba_a(fg)) && SDL_RenderTexture(r->sdl, t, &src, &dst);
    if (t != r->atlas) SDL_DestroyTexture(t);
    else if (!SDL_SetTextureScaleMode(t, SDL_SCALEMODE_LINEAR)) ok = false;
    return ok;
}

static bool grid(n2t_gui_renderer *r, n2t_draw_cell_grid_delta d, int64_t ox, int64_t oy,
                 SDL_Rect clip, const uint32_t *cleared)
{
    int cw = d.cell_w ? d.cell_w : r->grid.cw, ch = d.cell_h ? d.cell_h : r->grid.ch;
    /* Rasterize at the producer's cell size before fitting the entire surface. */
    float scale = SDL_min((float)cw / r->grid.cw, (float)ch / r->grid.ch);
    float size = SDL_clamp(r->size * scale, 1, MAX_FONT);
    r->vertex_count = 0;
    SDL_Rect run = {0};
    uint32_t bg = 0;
    while (d.cells.len) {
        n2t_cell c;
        int n = n2t_decode_cell(&c, d.cells.data, d.cells.len);
        if (n <= 0) return false;
        d.cells.data += n;
        d.cells.len -= (uint32_t)n;
        int64_t x = ox + d.x + (int64_t)c.col * cw, y = oy + d.y + (int64_t)c.row * ch;
        SDL_Rect rect = intersect(clip, x, y, cw, ch);
        /* Only the retained terminal guarantees cleared, disjoint cells. */
        bool skip_bg = cleared && c.bg == *cleared;
        bool merge = rect.w && n2t_rgba_a(c.bg) == 255 && blank(c.grapheme) &&
                     !(c.style & (N2T_CELL_STYLE_UNDERLINE | N2T_CELL_STYLE_STRIKETHROUGH));
        if (merge && skip_bg) continue;
        if (run.w) {
            if (merge && c.bg == bg && rect.y == run.y && rect.x == run.x + run.w) {
                run.w += rect.w;
                continue;
            }
            if (!flush_glyphs(r) || !fill(r->sdl, run, bg)) return false;
            run.w = 0;
        }
        if (!rect.w) continue;
        if (merge) {
            run = rect;
            bg = c.bg;
            continue;
        }
        uint16_t style = 0;
        if (c.style & N2T_CELL_STYLE_BOLD) style |= TTF_STYLE_BOLD;
        if (c.style & N2T_CELL_STYLE_ITALIC) style |= TTF_STYLE_ITALIC;
        if ((!skip_bg && (!flush_glyphs(r) || !fill(r->sdl, rect, c.bg))) ||
            !draw_glyph(r, c.grapheme, (float)x, (float)y, size, style, c.fg, cw, ch, cleared != NULL))
            return false;
        if ((c.style & (N2T_CELL_STYLE_UNDERLINE | N2T_CELL_STYLE_STRIKETHROUGH)) &&
            !flush_glyphs(r)) return false;
        if ((c.style & N2T_CELL_STYLE_UNDERLINE) &&
            !fill(r->sdl, intersect(clip, x, y + SDL_max(ch - 2, 0), cw, 1), c.fg))
            return false;
        if ((c.style & N2T_CELL_STYLE_STRIKETHROUGH) &&
            !fill(r->sdl, intersect(clip, x, y + ch / 2, cw, 1), c.fg))
            return false;
    }
    return flush_glyphs(r) && fill(r->sdl, run, bg);
}

static bool text_run(n2t_gui_renderer *r, n2t_draw_text_run t, int64_t ox, int64_t oy,
                     SDL_Rect clip)
{
    r->vertex_count = 0;
    bool fixed = t.size < 1;
    float size = fixed ? r->size : t.size;
    float x = (float)ox + t.x, y = (float)oy + t.y;
    int advance = r->grid.cw, height = r->grid.ch;
    if (r->font && !fixed) {
        if (TTF_GetFontSize(r->font) != size && !TTF_SetFontSize(r->font, size)) return false;
        if (!TTF_GetStringSize(r->font, "M", 1, &advance, &height)) return false;
    }
    if (y + (float)height <= (float)clip.y || y >= (float)(clip.y + clip.h)) return true;
    const char *p = t.text.data;
    size_t left = t.text.len;
    while (left && x < (float)(clip.x + clip.w)) {
        int cells = 1;
        size_t n = n2t_utf8_next(p, left, &cells);
        n2t_string str = {p, (uint32_t)n};
        p += n;
        left -= n;
        int width = advance * cells;
        if (x + (float)width > (float)clip.x &&
            !draw_glyph(r, str, x, y, size, 0, t.color,
                        fixed ? width : 0, fixed ? height : 0, false))
            return false;
        x += (float)width;
    }
    return flush_glyphs(r);
}

static bool rounded(SDL_Renderer *s, n2t_draw_rounded_rect d, int64_t ox, int64_t oy, SDL_Rect clip)
{
    int64_t x = ox + d.x, y = oy + d.y;
    SDL_Rect visible = intersect(clip, x, y, d.w, d.h);
    double radius = SDL_min(d.radius, SDL_min(d.w, d.h) * 0.5);
    if (radius <= 0) return fill(s, visible, d.color);
    for (int row = visible.y; row < visible.y + visible.h; row++) {
        double dy = SDL_max(0.0, radius - 0.5 - (double)SDL_min(row - y, y + d.h - 1 - row));
        uint32_t inset = (uint32_t)(radius - SDL_sqrt(radius * radius - dy * dy) + 0.5);
        if (inset <= d.w / 2 &&
            !fill(s, intersect(clip, x + inset, row, d.w - 2 * inset, 1), d.color))
            return false;
    }
    return true;
}

static bool line(SDL_Renderer *s, n2t_draw_line l, int64_t ox, int64_t oy)
{
    double x = (double)ox + l.x1, y = (double)oy + l.y1;
    double u = (double)ox + l.x2, v = (double)oy + l.y2;
    if (!color(s, l.color)) return false;
    if (l.width <= 1) return SDL_RenderLine(s, x, y, u, v);
    double dx = (double)l.x2 - l.x1, dy = (double)l.y2 - l.y1;
    double len = SDL_sqrt(dx * dx + dy * dy), half = l.width / 2.0;
    double a = len ? dy / len * half : half, b = len ? -dx / len * half : half;
    if (fmax(fabs(x), fabs(u)) + fabs(a) > FLT_MAX ||
        fmax(fabs(y), fabs(v)) + fabs(b) > FLT_MAX) return false;
    if (len == 0)
        return SDL_RenderFillRect(s, &(SDL_FRect){x - half, y - half, l.width, l.width});
    SDL_FColor c;
    if (!SDL_GetRenderDrawColorFloat(s, &c.r, &c.g, &c.b, &c.a)) return false;
    SDL_Vertex vertices[] = {{{x + a, y + b}, c, {0, 0}},
                             {{x - a, y - b}, c, {0, 0}},
                             {{u - a, v - b}, c, {0, 0}},
                             {{u + a, v + b}, c, {0, 0}}};
    const int indices[] = {0, 1, 2, 0, 2, 3};
    return SDL_RenderGeometry(s, NULL, vertices, 4, indices, 6);
}

typedef struct {
    n2t_gui_renderer *r;
    unsigned visits;
    bool overlay, cursors;
} frame;

static bool render_surface(frame *f, uint32_t id, int64_t ox, int64_t oy, SDL_Rect bounds,
                           unsigned depth);

static bool commands(frame *f, surface *s, int64_t ox, int64_t oy, SDL_Rect bounds, unsigned depth)
{
    n2t_gui_renderer *r = f->r;
    SDL_Renderer *out = r->sdl;
    SDL_Rect clips[MAX_CLIPS + 1] = {bounds};
    n2t_draw_iter it;
    if (n2t_draw_iter_init_commands(&it, (n2t_bytes){s->list.data, s->list.len}) < 0)
        return false;
    n2t_draw_command cmd;
    int rc;
    while ((rc = n2t_draw_iter_next(&it, &cmd)) > 0) {
        if (cmd.header.opcode == N2T_DRAW_CLIP_PUSH) {
            n2t_draw_clip_push d = cmd.body.clip_push;
            clips[it.depth] = intersect(clips[it.depth - 1], ox + d.x, oy + d.y, d.w, d.h);
        }
        SDL_Rect clip = clips[it.depth];
        if (!clip.w) continue;
        if (cmd.header.opcode != N2T_DRAW_CLIP_PUSH && cmd.header.opcode != N2T_DRAW_CLIP_POP &&
            cmd.header.opcode != N2T_DRAW_BLIT_SURFACE)
            r->has_content = true;
        bool ok;
        switch (cmd.header.opcode) {
        case N2T_DRAW_CLIP_PUSH:
        case N2T_DRAW_CLIP_POP:
            ok = SDL_SetRenderClipRect(out, &clip);
            break;
        case N2T_DRAW_CLEAR:
            ok = fill(out, clip, cmd.body.clear.color);
            break;
        case N2T_DRAW_FILL_RECT: {
            n2t_draw_fill_rect d = cmd.body.fill_rect;
            ok = fill(out, intersect(clip, ox + d.x, oy + d.y, d.w, d.h), d.color);
            break;
        }
        case N2T_DRAW_ROUNDED_RECT:
            ok = rounded(out, cmd.body.rounded_rect, ox, oy, clip);
            break;
        case N2T_DRAW_LINE:
            ok = line(out, cmd.body.line, ox, oy);
            break;
        case N2T_DRAW_CELL_GRID_DELTA:
            ok = grid(r, cmd.body.cell_grid_delta, ox, oy, clip, NULL);
            break;
        case N2T_DRAW_TEXT_RUN:
            ok = text_run(r, cmd.body.text_run, ox, oy, clip);
            break;
        case N2T_DRAW_BLIT_SURFACE: {
            n2t_draw_blit_surface d = cmd.body.blit_surface;
            if (s->tree) {
                surface *source = lookup(r, d.source_id, false);
                if (!source || s->tree != source->tree) continue;
            }
            int64_t x = ox + d.x, y = oy + d.y;
            SDL_Rect dest = intersect(clip, x, y, d.w, d.h);
            bool cursors = f->cursors;
            ok = render_surface(f, d.source_id, x - d.src_x, y - d.src_y, dest, depth + 1) &&
                 SDL_SetRenderClipRect(out, &clip);
            f->cursors = cursors;
            break;
        }
        default:
            return false;
        }
        if (!ok) return false;
    }
    return rc == 0;
}

static bool paint_terminal(n2t_gui_renderer *r, terminal *t, bool full)
{
    SDL_Renderer *out = r->sdl;
    SDL_Rect native = {0, 0, t->target->w, t->target->h};
    n2t_draw_cell_grid_delta d = t->grid;
    if (!SDL_SetRenderClipRect(out, &native)) return false;
    if ((full || t->shift) && (!color(out, t->clear) || !SDL_RenderClear(out))) return false;
    if (full) {
        if (!grid(r, d, 0, 0, native, &t->clear)) return false;
        for (int i = 0; i < t->count; ++i) t->rows[i].dirty = false;
    } else {
        if (t->shift) {
            int dy = t->shift * d.cell_h;
            SDL_FRect src = {0, d.y + SDL_max(0, dy), native.w, t->count * d.cell_h - abs(dy)};
            SDL_FRect dst = src;
            dst.y -= dy;
            if (!SDL_RenderTexture(out, t->spare, &src, &dst)) return false;
        }
        for (int i = 0; i < t->count; ++i) {
            if (!t->rows[i].dirty) continue;
            SDL_Rect row = {0, d.y + i * d.cell_h, native.w, d.cell_h};
            d.cells = t->rows[i].cells;
            if (!fill(out, row, t->clear) || !grid(r, d, 0, 0, row, &t->clear)) return false;
            t->rows[i].dirty = false;
        }
    }
    t->shift = 0;
    t->dirty = false;
    n2t_draw_fill_rect c = t->cursor;
    return !c.w || fill(out, (SDL_Rect){c.x, c.y, c.w, c.h}, c.color);
}

static bool render_list(frame *f, surface *s, int64_t ox, int64_t oy, SDL_Rect bounds, unsigned depth)
{
    terminal *t = prepare_terminal(s);
    SDL_Renderer *out = f->r->sdl;
    /* CLEAR covers the caller's entire clip, even for an out-of-range BLIT. */
    if (!t || s->texture || bounds.x < ox || bounds.y < oy ||
        bounds.x + bounds.w > ox + s->width || bounds.y + bounds.h > oy + s->height)
        return commands(f, s, ox, oy, bounds, depth);

    bool full = !t->target;
    if (t->shift) {
        SDL_Texture *previous = t->target;
        t->target = t->spare;
        t->spare = previous;
    }
    if (!t->target) {
        if (exceeds_texture_limit(out, s->width, s->height)) goto fallback;
        t->target = SDL_CreateTexture(out, SDL_PIXELFORMAT_RGBA32, SDL_TEXTUREACCESS_TARGET,
                                      s->width, s->height);
        if (!t->target || !SDL_SetTextureScaleMode(t->target, SDL_SCALEMODE_NEAREST) ||
            !SDL_SetTextureBlendMode(t->target, SDL_BLENDMODE_NONE)) goto fallback;
    }
    if (full || t->dirty) {
        SDL_Texture *saved = SDL_GetRenderTarget(out);
        bool ok = SDL_SetRenderTarget(out, t->target) && paint_terminal(f->r, t, full);
        if (!SDL_SetRenderTarget(out, saved) || !SDL_SetRenderClipRect(out, &bounds)) return false;
        if (!ok) goto fallback;
    }
    SDL_FRect dst = {ox, oy, s->width, s->height};
    if (SDL_RenderTexture(out, t->target, NULL, &dst)) {
        f->r->has_content = true;
        return true;
    }

fallback:
    drop_terminal(s);
    return commands(f, s, ox, oy, bounds, depth);
}

static bool pointers(SDL_Renderer *out, cursor *c, int64_t ox, int64_t oy, SDL_Rect clip)
{
    for (; c; c = c->next) {
        float x = (float)ox + c->x, y = (float)oy + c->y;
        if (x < (float)clip.x - 16 || y < (float)clip.y - 16 || x > (float)(clip.x + clip.w) + 8 ||
            y > (float)(clip.y + clip.h) + 8)
            continue;
        SDL_FPoint ring[25];
        for (int i = 0; i < 25; i++) {
            float a = (float)i * SDL_PI_F / 12;
            ring[i] = (SDL_FPoint){x + 7 * SDL_cosf(a), y + 7 * SDL_sinf(a)};
        }
        if (!color(out, (c->color & 0xffffff00u) | (n2t_rgba_a(c->color) / 3u)) ||
            !SDL_RenderLines(out, ring, 25) || !color(out, c->color))
            return false;
        for (int i = 0; i < 14; i++) {
            int width = i <= 9 ? i : 13 - i;
            if (!SDL_RenderLine(out, x, y + (float)i, x + (float)width, y + (float)i)) return false;
        }
    }
    return true;
}

/* Scale the native image as a unit so glyphs, raster and nested clips agree. */
static bool placement(frame *f, uint32_t id, int64_t x, int64_t y, uint32_t w, uint32_t h,
                      SDL_Rect clip, unsigned depth)
{
    if (!clip.w) return true;
    surface *s = lookup(f->r, id, false);
    if (s && s->drawing) return true;
    if (!s || !s->width || (w == s->width && h == s->height))
        return render_surface(f, id, x, y, clip, depth);
    if (oversized(s->width, s->height) || exceeds_texture_limit(f->r->sdl, s->width, s->height))
        return id != f->r->ack_stream;
    if (depth >= MAX_DEPTH) return false;
    SDL_Renderer *out = f->r->sdl;
    SDL_Texture *saved = SDL_GetRenderTarget(out);
    if (!s->scaled) {
        SDL_Texture *image = SDL_CreateTexture(out, SDL_PIXELFORMAT_RGBA8888,
                                               SDL_TEXTUREACCESS_TARGET, s->width, s->height);
        if (!image || !SDL_SetTextureScaleMode(image, SDL_SCALEMODE_NEAREST) ||
            !SDL_SetTextureBlendMode(image, SDL_BLENDMODE_BLEND_PREMULTIPLIED)) {
#ifndef __EMSCRIPTEN__
            n2t_log_msg(N2T_LOG_WARN, "scaled texture: %s", SDL_GetError());
#endif
            fprintf(stderr, "n2t-gui: scaled texture: %s\n", SDL_GetError());
            SDL_DestroyTexture(image);
            if (id == f->r->ack_stream) return false;
            f->r->retry_scaled = true;
            return true;
        }
        s->scaled = image;
    }
    SDL_Rect native = {0, 0, s->width, s->height};
    SDL_FRect dst = {x, y, w, h};
    bool ok = SDL_SetRenderTarget(out, s->scaled) && color(out, 0) && SDL_RenderClear(out) &&
              render_surface(f, id, 0, 0, native, depth);
    return SDL_SetRenderTarget(out, saved) && ok && SDL_SetRenderClipRect(out, &clip) &&
           SDL_RenderTexture(out, s->scaled, NULL, &dst);
}

static bool render_surface(frame *f, uint32_t id, int64_t ox, int64_t oy, SDL_Rect bounds,
                           unsigned depth)
{
    if (!bounds.w) return true;
    surface *s = lookup(f->r, id, false);
    if (!s || s->drawing) return true;
    if (depth >= MAX_DEPTH || ++f->visits > 65536)
        return SDL_SetError("Surface traversal limit exceeded");
    SDL_Renderer *out = f->r->sdl;
    s->drawing = true;
    bool ok = SDL_SetRenderClipRect(out, &bounds);
    if (ok && !f->overlay) {
        if (s->cursors) f->cursors = true;
        if (f->r->collect_stats && (s->texture || s->has_list)) {
            surface *prev = f->r->source;
            if (!prev || (s->texture && !prev->texture) ||
                (!!s->texture == !!prev->texture && (uint64_t)s->width * s->height > (uint64_t)prev->width * prev->height))
                f->r->source = s;
        }
        if (s->texture) {
            f->r->has_content = true;
            SDL_FRect dst = {(float)ox, (float)oy, s->texture->w, s->texture->h};
            ok = SDL_RenderTexture(out, s->texture, NULL, &dst);
        }
        /* An explicit empty DRAW_LIST publishes a cleared layer. */
        if (s->has_list && !s->list.len) {
            if (s->decode_list) drop_terminal(s);
            f->r->has_content = true;
        }
        if (ok && s->list.len) ok = render_list(f, s, ox, oy, bounds, depth);
    }
    for (child *c = s->children; ok && c; c = c->next) {
        n2t_compose_embed e = c->embed;
        int64_t x = ox + e.x, y = oy + e.y;
        ok = placement(f, e.child_id, x, y, e.w, e.h,
                       intersect(bounds, x, y, e.w, e.h), depth + 1);
    }
    if (ok && f->overlay && s->cursors)
        ok = SDL_SetRenderClipRect(out, &bounds) && pointers(out, s->cursors, ox, oy, bounds);
    s->drawing = false;
    return ok;
}

int n2t_gui_renderer_desktop(n2t_gui_renderer *r)
{
    if (!r) return -EINVAL;
    SDL_Renderer *out = r->sdl;
    frame f = {.r = r};
    if (!color(out, r->theme.bg) || !SDL_RenderClear(out) ||
        !SDL_SetRenderDrawBlendMode(out, SDL_BLENDMODE_BLEND)) return -EIO;
    for (unsigned i = 0; i < r->layer_count; ++i) {
        n2t_desktop_layer l = r->layers[i];
        SDL_Rect clip = {l.visible_x, l.visible_y, l.visible_w, l.visible_h};
        f.cursors = false;
        for (int pass = 0; pass <= (int)f.cursors; pass++) {
            f.overlay = pass;
            if (!placement(&f, l.root_stream_id, l.content_x, l.content_y,
                           l.content_w, l.content_h, clip, 0)) return -EIO;
        }
    }
    return SDL_SetRenderClipRect(out, NULL) ? 0 : -EIO;
}

int n2t_gui_renderer_render_only(n2t_gui_renderer *r, uint32_t id, int w, int h)
{
    if (!r || !id || w <= 0 || h <= 0) return -EINVAL;
    SDL_Renderer *out = r->sdl;
    SDL_Rect saved, bounds = {0, 0, w, h};
    bool clipped = SDL_RenderClipEnabled(out);
    SDL_BlendMode mode;
    SDL_FColor c;
    if (!SDL_GetRenderClipRect(out, &saved) || !SDL_GetRenderDrawBlendMode(out, &mode) ||
        !SDL_GetRenderDrawColorFloat(out, &c.r, &c.g, &c.b, &c.a))
        return -EIO;
    frame f = {.r = r};
    bool ok = color(out, r->theme.bg) && SDL_RenderClear(out) &&
              SDL_SetRenderDrawBlendMode(out, SDL_BLENDMODE_BLEND) &&
              render_surface(&f, id, 0, 0, bounds, 0);
    /* Cursor presence belongs to the live composition, not copied BLIT pixels. */
    f.overlay = true;
    if (ok && f.cursors) ok = render_surface(&f, id, 0, 0, bounds, 0);
    if (!SDL_SetRenderClipRect(out, clipped ? &saved : NULL) ||
        !SDL_SetRenderDrawBlendMode(out, mode) ||
        !SDL_SetRenderDrawColorFloat(out, c.r, c.g, c.b, c.a))
        ok = false;
    return ok ? 0 : -EIO;
}

int n2t_gui_renderer_fixed(n2t_gui_renderer *r, uint32_t id, SDL_Rect rect, int w, int h)
{
    if (!r || !id || w <= 0 || h <= 0 || rect.w <= 0 || rect.h <= 0) return -EINVAL;
    if (oversized(w, h)) return -E2BIG;
    SDL_Renderer *out = r->sdl;
    if (r->canvas && (r->canvas->w != w || r->canvas->h != h)) {
        SDL_DestroyTexture(r->canvas);
        r->canvas = NULL;
    }
    if (!r->canvas) {
        r->canvas = SDL_CreateTexture(out, SDL_PIXELFORMAT_RGBX8888, SDL_TEXTUREACCESS_TARGET, w, h);
        if (r->canvas && !SDL_SetTextureScaleMode(r->canvas, SDL_SCALEMODE_NEAREST)) {
            SDL_DestroyTexture(r->canvas);
            r->canvas = NULL;
        }
    }
    SDL_Texture *saved = SDL_GetRenderTarget(out);
    if (!r->canvas || !SDL_SetRenderTarget(out, r->canvas)) return -EIO;
    int rc = n2t_gui_renderer_render_only(r, id, w, h);
    if (!SDL_SetRenderTarget(out, saved)) return -EIO;
    if (rc) return rc;
    SDL_FRect dst = {rect.x, rect.y, rect.w, rect.h};
    SDL_FColor c;
    if (!SDL_GetRenderDrawColorFloat(out, &c.r, &c.g, &c.b, &c.a)) return -EIO;
    bool ok = color(out, r->theme.bg) && SDL_RenderClear(out) &&
              SDL_RenderTexture(out, r->canvas, NULL, &dst);
    return SDL_SetRenderDrawColorFloat(out, c.r, c.g, c.b, c.a) && ok ? 0 : -EIO;
}

static bool viewer_text(n2t_gui_renderer *r, SDL_Rect clip, int x, int y, const char *text,
                        uint32_t fg)
{
    n2t_draw_text_run run = {.color = fg, .text = {text, (uint32_t)strlen(text)}};
    return text_run(r, run, x, y, clip);
}

static int waiting(n2t_gui_renderer *r, int w, int h, const char *status)
{
    SDL_Rect bounds = {0, 0, w, h};
    int ch = r->grid.ch;
    int cols = n2t_utf8_width(status, strlen(status));
    int x = cols > w / r->grid.cw ? 0 : (w - cols * r->grid.cw) / 2;
    int step = ch + ch / 2;
    if (h < ch + step) step = 0;
    int y = SDL_max(0, (h - ch - step) / 2);
    bool ok = color(r->sdl, r->theme.bg) && SDL_RenderClear(r->sdl) &&
              SDL_SetRenderClipRect(r->sdl, &bounds) &&
              (!step || viewer_text(r, bounds, x, y, "n2t", r->theme.accent)) &&
              viewer_text(r, bounds, x, y + step, status, r->theme.fg);
    return SDL_SetRenderClipRect(r->sdl, NULL) && ok ? 0 : -EIO;
}

static int draw_stats(n2t_gui_renderer *r, int w, int h, n2t_gui_stats *stats)
{
    surface *s = r->source;
    stats->path[0] = stats->source[0] = stats->decoder[0] = 0;
    if (s) {
        SDL_Texture *t = s->texture;
        const char *path = "Draw list";
        if (t) {
            switch (s->texture_path) {
            case FROM_GPU: path = "GPU link"; break;
            case FROM_SHM: path = "Local SHM"; break;
            case FROM_TILE: path = "Raster tiles"; break;
            case FROM_TILE | FROM_SHM: path = "SHM + tiles"; break;
            }
        }
        if (t && *s->backend) {
            path = t->format == SDL_PIXELFORMAT_NV12 ? "H.264 NV12" :
                   t->format == SDL_PIXELFORMAT_IYUV ? "H.264 IYUV" : "H.264 RGBA";
            snprintf(stats->decoder, sizeof stats->decoder, "Decode %s", s->backend);
        }
        snprintf(stats->path, sizeof stats->path, "%s", path);
        snprintf(stats->source, sizeof stats->source, "Src   %ux%u",
                 t ? (unsigned)t->w : s->width, t ? (unsigned)t->h : s->height);
    }
    const char *rows[] = {stats->fps, stats->path, stats->source, stats->decoder, stats->frame,
                          stats->ping, stats->input, stats->rx, stats->renderer, stats->peers, stats->device};
    size_t count = 0;
    for (size_t i = 0; i < SDL_arraysize(rows); ++i)
        if (*rows[i]) rows[count++] = rows[i];
    int pad = r->grid.cw / 2;
    while (count > 1 && (int)count * r->grid.ch + 3 * pad > h) --count;
    int cols = 0;
    for (size_t i = 0; i < count; ++i) {
        int width = n2t_utf8_width(rows[i], strlen(rows[i]));
        cols = SDL_max(cols, width);
    }
    int width = cols * r->grid.cw + 2 * pad;
    int height = count * r->grid.ch + 2 * pad;
    SDL_Rect box = {SDL_max(0, w - width - pad), pad, width, height};
    SDL_Rect clip = intersect((SDL_Rect){0, 0, w, h}, box.x, box.y, box.w, box.h);
    bool ok = SDL_SetRenderClipRect(r->sdl, &clip) && fill(r->sdl, clip, r->theme.status_bg);
    for (size_t i = 0; ok && i < count; ++i)
        ok = viewer_text(r, clip, box.x + pad, box.y + pad + i * r->grid.ch,
                         rows[i], r->theme.status_fg);
    return SDL_SetRenderClipRect(r->sdl, NULL) && ok ? 0 : -EIO;
}

static int draw_notice(n2t_gui_renderer *r, int w, int h, n2t_gui_notice *notice)
{
    int cw = r->grid.cw, ch = r->grid.ch, cols = w / cw - 2;
    n2t_string rows[64];
    int count = 0, width = 0;
    const char *p = notice->text;
    while (*p && cols >= 2 && count < (int)SDL_arraysize(rows)) {
        size_t n = n2t_utf8_fit(p, strcspn(p, "\n"), cols);
        int used = n2t_utf8_width(p, n);
        rows[count++] = (n2t_string){p, n};
        width = SDL_max(width, used);
        p += n;
        if (*p == '\n') ++p;
    }
    notice->shown = !*p && count * ch + 2 * cw <= h;
    if (!notice->shown) {
        rows[0] = (n2t_string){"Resize to view upload", 21};
        count = 1;
        width = rows[0].len;
    }
    int bw = (width + 2) * cw, bh = count * ch + 2 * cw;
    SDL_Rect box = {SDL_max(0, (w - bw) / 2), SDL_max(0, (h - bh) / 2), bw, bh};
    bool ok = fill(r->sdl, box, r->theme.status_bg);
    for (int i = 0; ok && i < count; ++i) {
        n2t_draw_text_run run = {.color = r->theme.status_fg, .text = rows[i]};
        ok = text_run(r, run, box.x + cw, box.y + cw + i * ch, box);
    }
    return ok ? 0 : -EIO;
}

static int render_fitted(n2t_gui_renderer *r, uint32_t id, int w, int h)
{
    if (!r || !id || w <= 0 || h <= 0) return -EINVAL;
    surface *s = lookup(r, id, false);
    if (s && (oversized(s->width, s->height) ||
              exceeds_texture_limit(r->sdl, s->width, s->height))) {
        r->has_content = true;
        return waiting(r, w, h, "Surface too large");
    }
    int rc;
    if (s && s->width && (s->width != (uint32_t)w || s->height != (uint32_t)h)) {
        SDL_Rect rect = n2t_gui_fit_canvas(w, h, s->width, s->height);
        rc = n2t_gui_renderer_fixed(r, id, rect, s->width, s->height);
    } else {
        rc = n2t_gui_renderer_render_only(r, id, w, h);
    }
    return rc;
}

int n2t_gui_renderer_present(n2t_gui_renderer *r, uint32_t id, int w, int h)
{
    int rc = render_fitted(r, id, w, h);
    if (rc) return rc;
    return SDL_RenderPresent(r->sdl) ? 0 : -EIO;
}

int n2t_gui_renderer_viewer(n2t_gui_renderer *r, uint32_t root, uint32_t ack_stream, int w, int h,
                            const char *status, const n2t_origin *origin, n2t_gui_stats *stats,
                            n2t_gui_notice *notice)
{
    if (!r || !origin || w <= 0 || h <= 0) return -EINVAL;
    SDL_Renderer *out = r->sdl;
    r->retry_scaled = false;
    for (surface *s = r->surfaces; s; s = s->next) s->committed = false;
    if (notice) notice->shown = false;
    SDL_Rect content = n2t_gui_content(w, h, origin);
    if (content.h) {
        if (!SDL_SetRenderViewport(out, &content)) return -EIO;
        /* Count visible layers and embedded surfaces, but not cursor overlays. */
        r->has_content = false;
        r->source = NULL;
        r->ack_stream = ack_stream;
        r->collect_stats = stats && *stats->fps;
        int rc = status ? waiting(r, w, content.h, status) :
                 root ? render_fitted(r, root, w, content.h) : n2t_gui_renderer_desktop(r);
        r->collect_stats = false;
        r->ack_stream = 0;
        if (!rc && !status && !r->has_content)
            rc = waiting(r, w, content.h, "Waiting for a frame...");
        if (!rc && stats && *stats->fps) rc = draw_stats(r, w, content.h, stats);
        if (!rc && notice && *notice->text) rc = draw_notice(r, w, content.h, notice);
        if (!SDL_SetRenderViewport(out, NULL)) return -EIO;
        if (rc) return rc;
    }
    /* Paint trusted pixels last, outside the destination viewport. */
    if (content.y) {
        int ro = origin->read_only ? SDL_min(w, 30) : 0;
        if (!SDL_SetRenderClipRect(out, NULL) ||
            !fill(out, (SDL_Rect){0, 0, w, content.y}, origin->color) ||
            (ro && !fill(out, (SDL_Rect){w - ro, 0, ro, content.y}, r->theme.readonly_badge)))
            return -EIO;
    }
#ifdef N2T_GUI_GPU_LINK
    if (r->trace_present) {
        r->trace_present = false;
        unsigned long long start = n2t_gpu_now_ns();
        if (!SDL_RenderPresent(out)) return -EIO;
        fprintf(stderr, "N2T_GPU_TRACE side=present start_ns=%llu return_ns=%llu\n",
                start, n2t_gpu_now_ns());
        return 0;
    }
#endif
    return SDL_RenderPresent(out) ? 0 : -EIO;
}
