#include "vt_selection.h"
#include "vt_render.h"
#include "vt_images.h"
#include "n2t_utf8.h"

#include <errno.h>
#include <png.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ghostty/vt.h>

typedef struct {
    GhosttyTrackedGridRef origin;
    GhosttyTerminalScreen screen;
    bool live;
} copy_view;

typedef struct {
    GhosttyProgramStatusState state;
    uint8_t id_len, id[128];
} status_report;

struct n2t_vt {
    GhosttyTerminal term;
    copy_view copy, pending_restore;
    GhosttyRenderState state;
    GhosttyRenderStateRowIterator rows;
    GhosttyRenderStateRowCells cells;
    GhosttyKeyEncoder keyboard;
    GhosttyKeyEvent key;
    GhosttyMouseEncoder mouse;
    GhosttyMouseEvent pointer;
    uint16_t width, height, pad_x, pad_y;
    bool stale, sync_released, blink_hidden;
    char *title, *cwd;
    status_report reports[64]; /* Least recently updated first. */
    size_t report_count;
    char osc[257];
    size_t osc_len;
    bool osc_esc;
    char theme[512];
    size_t theme_len;
    uint8_t *clipboard;
    size_t clipboard_len;
    n2t_vt_reply_cb reply;
    void *reply_ctx;
    n2t_buf text, delta;
    GhosttyRenderStateCursor last_cursor;
    uint32_t last_fg, last_bg, last_cursor_color;
    uint64_t image_storage, image_placements;
    uint32_t image_width, image_height;
    n2t_vt_image_cell *layers;
};

static int status(GhosttyResult r)
{
    switch (r) {
    case GHOSTTY_SUCCESS: return 0;
    case GHOSTTY_OUT_OF_MEMORY: return -ENOMEM;
    case GHOSTTY_OUT_OF_SPACE: return -ENOBUFS;
    case GHOSTTY_INVALID_VALUE: return -EINVAL;
    default: return -EIO;
    }
}

#define CHECK(call) do { int err_ = status(call); if (err_) return err_; } while (0)

static GhosttyColorRgb rgb(uint32_t c)
{
    return (GhosttyColorRgb){c >> 24, (c >> 16) & 255, (c >> 8) & 255};
}

static uint32_t rgba(GhosttyColorRgb c)
{
    return (uint32_t)c.r << 24 | (uint32_t)c.g << 16 | (uint32_t)c.b << 8 | 255;
}

static void write_pty(GhosttyTerminal term, void *ctx, const uint8_t *bytes, size_t len)
{
    (void)term;
    n2t_vt *vt = ctx;
    if (vt->reply) vt->reply(vt->reply_ctx, bytes, len);
}

static bool attributes(GhosttyTerminal term, void *ctx, GhosttyDeviceAttributes *attrs)
{
    (void)term;
    (void)ctx;
    *attrs = (GhosttyDeviceAttributes){
        .primary = {.conformance_level = 62, .features = {22}, .num_features = 1},
        .secondary = {.device_type = 1},
    };
    return true;
}

static char *copy_string(GhosttyString s)
{
    char *p = malloc(s.len + 1);
    if (p) {
        if (s.len) memcpy(p, s.ptr, s.len);
        p[s.len] = 0;
    }
    return p;
}

static void clipboard_write(GhosttyTerminal term, void *ctx, const GhosttyClipboardWrite *write)
{
    (void)term;
    n2t_vt *vt = ctx;
    GhosttyClipboardWriteReply reply = GHOSTTY_INIT_SIZED(GhosttyClipboardWriteReply);
    reply.result = GHOSTTY_CLIPBOARD_WRITE_RESULT_UNSUPPORTED;
    if (write->contents_len <= 1) {
        GhosttyClipboardContent c = {0};
        if (write->contents_len) c = write->contents[0];
        if (!c.mime.len || (c.mime.len >= 5 && !memcmp(c.mime.ptr, "text/", 5))) {
            uint8_t *copy = (uint8_t *)copy_string(c.data);
            if (copy) {
                free(vt->clipboard);
                vt->clipboard = copy;
                vt->clipboard_len = c.data.len;
                reply.result = GHOSTTY_CLIPBOARD_WRITE_RESULT_SUCCESS;
            } else reply.result = GHOSTTY_CLIPBOARD_WRITE_RESULT_IO_ERROR;
        }
    }
    write->reply(write, &reply);
}

static int hex_digit(char c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static void decode_path(char *uri)
{
    if (strncmp(uri, "file://", 7)) return;
    char *src = strchr(uri + 7, '/'), *dst = uri;
    while (src && *src && *src != '?' && *src != '#') {
        if (*src == '%' && src[1] && src[2]) {
            int a = hex_digit(src[1]), b = hex_digit(src[2]);
            if (a >= 0 && b >= 0) {
                if (!a && !b) { *uri = 0; return; }
                *dst++ = (char)(16 * a + b);
                src += 3;
                continue;
            }
        }
        *dst++ = *src++;
    }
    *dst = 0;
}

static void metadata(GhosttyTerminal term, GhosttyTerminalData key, char **dest)
{
    GhosttyString s = {0};
    free(*dest);
    *dest = NULL;
    if (!ghostty_terminal_get(term, key, &s) && s.len) *dest = copy_string(s);
}

static void render_hold(GhosttyTerminal term, void *ctx, bool held)
{
    (void)term;
    n2t_vt *vt = ctx;
    /* A complete synchronized update can fit in one PTY read. */
    vt->sync_released = !held;
}

static void title_changed(GhosttyTerminal term, void *ctx)
{
    n2t_vt *vt = ctx;
    metadata(term, GHOSTTY_TERMINAL_DATA_TITLE, &vt->title);
}

static void pwd_changed(GhosttyTerminal term, void *ctx)
{
    n2t_vt *vt = ctx;
    metadata(term, GHOSTTY_TERMINAL_DATA_PWD, &vt->cwd);
    if (vt->cwd) decode_path(vt->cwd);
}

static void remove_report(n2t_vt *vt, size_t i)
{
    vt->report_count--;
    memmove(vt->reports + i, vt->reports + i + 1, (vt->report_count - i) * sizeof *vt->reports);
}

static void update_report(n2t_vt *vt, GhosttyString id, GhosttyProgramStatusState state)
{
    if (id.len > sizeof vt->reports[0].id) return;
    bool clear = state == GHOSTTY_PROGRAM_STATUS_STATE_CLEAR;
    if (clear && !id.len) {
        vt->report_count = 0;
        return;
    }
    for (size_t i = vt->report_count; i-- > 0;) {
        status_report *r = &vt->reports[i];
        if (r->id_len < id.len || (id.len && memcmp(r->id, id.ptr, id.len))) continue;
        if (r->id_len == id.len || (clear && r->id[id.len] == '/')) remove_report(vt, i);
    }
    if (clear || state == GHOSTTY_PROGRAM_STATUS_STATE_IDLE) return;
    if (vt->report_count == sizeof vt->reports / sizeof *vt->reports) remove_report(vt, 0);
    status_report *r = &vt->reports[vt->report_count++];
    r->state = state;
    r->id_len = id.len;
    if (id.len) memcpy(r->id, id.ptr, id.len);
}

static void program_status(GhosttyTerminal term, void *ctx, const GhosttyTerminalProgramStatus *r)
{
    (void)term;
    update_report(ctx, r->id, r->state);
}

static void semantic_prompt(GhosttyTerminal term, void *ctx, const GhosttyTerminalSemanticPrompt *event)
{
    (void)term;
    if (event->kind != GHOSTTY_SEMANTIC_PROMPT_PROMPT_START) return;
    n2t_vt *vt = ctx;
    for (size_t i = vt->report_count; i-- > 0;) {
        GhosttyProgramStatusState state = vt->reports[i].state;
        if (state == GHOSTTY_PROGRAM_STATUS_STATE_WORKING ||
            state == GHOSTTY_PROGRAM_STATUS_STATE_BLOCKED) remove_report(vt, i);
    }
}

/* Ghostty takes callback addresses through const void *. Copy the ABI
 * representation without a non-ISO function-to-object pointer cast. */
#define CALLBACK(option, type, fn) do {                                     \
    type callback_ = fn;                                                     \
    const void *value_;                                                      \
    _Static_assert(sizeof(callback_) == sizeof(value_), "callback ABI");     \
    memcpy(&value_, &callback_, sizeof(value_));                             \
    CHECK(ghostty_terminal_set(vt->term, GHOSTTY_TERMINAL_OPT_##option, value_)); \
} while (0)

static bool decode_png(void *ctx, const GhosttyAllocator *allocator, const uint8_t *data,
                       size_t len, GhosttySysImage *out)
{
    (void)ctx;
    if (!len || len > N2T_MAX_PAYLOAD_LEN) return false;
    png_image png = {.version = PNG_IMAGE_VERSION};
    bool ok = false;
    if (png_image_begin_read_from_memory(&png, data, len) &&
        png.width <= 8192 && png.height <= 8192 &&
        (uint64_t)png.width * png.height * 4 <= N2T_MAX_PAYLOAD_LEN) {
        png.format = PNG_FORMAT_RGBA;
        size_t bytes = PNG_IMAGE_SIZE(png);
        uint8_t *pixels = ghostty_alloc(allocator, bytes);
        if (pixels && png_image_finish_read(&png, NULL, pixels, 0, NULL)) {
            *out = (GhosttySysImage){png.width, png.height, pixels, bytes};
            ok = true;
        } else if (pixels) ghostty_free(allocator, pixels, bytes);
    }
    png_image_free(&png);
    return ok;
}

static pthread_once_t png_once = PTHREAD_ONCE_INIT;
static GhosttyResult png_status;

static void register_png(void)
{
    GhosttySysDecodePngFn callback = decode_png;
    const void *value;
    _Static_assert(sizeof(callback) == sizeof(value), "callback ABI");
    memcpy(&value, &callback, sizeof(value));
    png_status = ghostty_sys_set(GHOSTTY_SYS_OPT_DECODE_PNG, value);
}

void n2t_vt_set_origin(n2t_vt *vt, uint16_t x, uint16_t y)
{
    vt->pad_x = x;
    vt->pad_y = y;
}

void n2t_vt_invalidate_images(n2t_vt *vt)
{
    free(vt->layers);
    vt->layers = NULL;
    vt->image_width = 0;
}

int n2t_vt_resize_pixels(n2t_vt *vt, uint16_t cols, uint16_t rows, uint16_t cw, uint16_t ch)
{
    if (!vt || !cols || !rows || !cw || !ch) return -EINVAL;
    CHECK(ghostty_terminal_resize(vt->term, cols, rows, cw, ch));
    n2t_vt_invalidate_images(vt);
    vt->width = cols;
    vt->height = rows;
    vt->stale = true;
    return 0;
}

static int configure(n2t_vt *vt, size_t lines, const uint32_t *palette, const n2t_theme *theme)
{
    GhosttyColorRgb colors[256], front = rgb(theme->fg), back = rgb(theme->bg),
                    cursor = rgb(theme->cursor);
    const char *style = getenv("N2T_TERM_CURSOR_STYLE");
    const char *blink = getenv("N2T_TERM_CURSOR_BLINK");
    GhosttyCursorStyle shape = GHOSTTY_CURSOR_STYLE_BLOCK;
    if (style && (!strcmp(style, "beam") || !strcmp(style, "bar")))
        shape = GHOSTTY_CURSOR_STYLE_BAR;
    if (style && !strcmp(style, "underline")) shape = GHOSTTY_CURSOR_STYLE_UNDERLINE;
    bool blinking = blink && (!strcmp(blink, "1") || !strcmp(blink, "true"));
    CHECK(ghostty_terminal_set(vt->term, GHOSTTY_TERMINAL_OPT_DEFAULT_CURSOR_STYLE, &shape));
    CHECK(ghostty_terminal_set(vt->term, GHOSTTY_TERMINAL_OPT_DEFAULT_CURSOR_BLINK, &blinking));
    ghostty_color_palette_default(colors);
    for (int i = 0; i < 16; ++i)
        colors[i] = rgb(palette ? palette[i] : n2t_vt_ansi(theme, i));
    size_t bytes = lines ? SIZE_MAX : 0;
    uint64_t limit = N2T_MAX_PAYLOAD_LEN;
    CHECK(ghostty_terminal_set(vt->term, GHOSTTY_TERMINAL_OPT_KITTY_IMAGE_STORAGE_LIMIT, &limit));
    CHECK(ghostty_terminal_set(vt->term, GHOSTTY_TERMINAL_OPT_KITTY_IMAGE_MEDIUM_FILE, NULL));
    CHECK(ghostty_terminal_set(vt->term, GHOSTTY_TERMINAL_OPT_KITTY_IMAGE_MEDIUM_TEMP_FILE, NULL));
    CHECK(ghostty_terminal_set(vt->term, GHOSTTY_TERMINAL_OPT_KITTY_IMAGE_MEDIUM_SHARED_MEM, NULL));
    CHECK(ghostty_terminal_set(vt->term, GHOSTTY_TERMINAL_OPT_SCROLLBACK_MAX_BYTES, &bytes));
    CHECK(ghostty_terminal_set(vt->term, GHOSTTY_TERMINAL_OPT_SCROLLBACK_MAX_LINES, &lines));
    CHECK(ghostty_terminal_set(vt->term, GHOSTTY_TERMINAL_OPT_COLOR_FOREGROUND, &front));
    CHECK(ghostty_terminal_set(vt->term, GHOSTTY_TERMINAL_OPT_COLOR_BACKGROUND, &back));
    CHECK(ghostty_terminal_set(vt->term, GHOSTTY_TERMINAL_OPT_COLOR_CURSOR, &cursor));
    CHECK(ghostty_terminal_set(vt->term, GHOSTTY_TERMINAL_OPT_COLOR_PALETTE, colors));
    CHECK(ghostty_terminal_set(vt->term, GHOSTTY_TERMINAL_OPT_USERDATA, vt));
    CALLBACK(RENDER_HOLD, GhosttyTerminalRenderHoldFn, render_hold);
    CALLBACK(WRITE_PTY, GhosttyTerminalWritePtyFn, write_pty);
    CALLBACK(DEVICE_ATTRIBUTES, GhosttyTerminalDeviceAttributesFn, attributes);
    CALLBACK(CLIPBOARD_WRITE, GhosttyTerminalClipboardWriteFn, clipboard_write);
    CALLBACK(TITLE_CHANGED, GhosttyTerminalTitleChangedFn, title_changed);
    CALLBACK(PWD_CHANGED, GhosttyTerminalPwdChangedFn, pwd_changed);
    CALLBACK(PROGRAM_STATUS, GhosttyTerminalProgramStatusFn, program_status);
    CALLBACK(SEMANTIC_PROMPT, GhosttyTerminalSemanticPromptFn, semantic_prompt);
    return 0;
}

n2t_vt *n2t_vt_create(uint16_t cols, uint16_t rows, uint32_t max_scrollback,
                      const uint32_t palette16[16], const n2t_theme *theme)
{
    if (!cols || !rows || !theme) return NULL;
    if (pthread_once(&png_once, register_png) || png_status != GHOSTTY_SUCCESS) return NULL;
    n2t_vt *vt = calloc(1, sizeof *vt);
    if (!vt) return NULL;
    vt->width = cols;
    vt->height = rows;
    vt->stale = true;
    if (n2t_buf_init(&vt->text, N2T_MAX_PAYLOAD_LEN) ||
        n2t_buf_init(&vt->delta, N2T_MAX_PAYLOAD_LEN) ||
        ghostty_terminal_new(NULL, &vt->term, cols, rows) ||
        ghostty_render_state_new(NULL, &vt->state) ||
        ghostty_render_state_row_iterator_new(NULL, &vt->rows) ||
        ghostty_render_state_row_cells_new(NULL, &vt->cells) ||
        ghostty_key_encoder_new(NULL, &vt->keyboard) ||
        ghostty_key_event_new(NULL, &vt->key) ||
        ghostty_mouse_encoder_new(NULL, &vt->mouse) ||
        ghostty_mouse_event_new(NULL, &vt->pointer) ||
        configure(vt, max_scrollback, palette16, theme)) {
        n2t_vt_destroy(vt);
        return NULL;
    }
    return vt;
}

void n2t_vt_destroy(n2t_vt *vt)
{
    if (!vt) return;
    ghostty_mouse_event_free(vt->pointer);
    ghostty_mouse_encoder_free(vt->mouse);
    ghostty_key_event_free(vt->key);
    ghostty_key_encoder_free(vt->keyboard);
    ghostty_render_state_row_cells_free(vt->cells);
    ghostty_render_state_row_iterator_free(vt->rows);
    ghostty_render_state_free(vt->state);
    n2t_vt_copy_release(vt);
    ghostty_tracked_grid_ref_free(vt->pending_restore.origin);
    ghostty_terminal_free(vt->term);
    n2t_buf_free(&vt->text);
    n2t_buf_free(&vt->delta);
    free(vt->layers);
    free(vt->title);
    free(vt->cwd);
    free(vt->clipboard);
    free(vt);
}

void n2t_vt_set_reply_cb(n2t_vt *vt, n2t_vt_reply_cb cb, void *ctx)
{
    vt->reply = cb;
    vt->reply_ctx = ctx;
}

static bool mode_enabled(const n2t_vt *vt, GhosttyMode mode)
{
    GhosttyTerminalModeConfig config = {.mode = mode};
    return !ghostty_terminal_get(vt->term, GHOSTTY_TERMINAL_DATA_MODE, &config) && config.value;
}

bool n2t_vt_focus_reporting(const n2t_vt *vt)
{
    return mode_enabled(vt, GHOSTTY_MODE_FOCUS_EVENT);
}

bool n2t_vt_sync_output(const n2t_vt *vt)
{
    return mode_enabled(vt, GHOSTTY_MODE_SYNCHRONIZED_OUTPUT);
}

bool n2t_vt_take_sync_release(n2t_vt *vt)
{
    bool released = vt->sync_released;
    vt->sync_released = false;
    return released;
}

bool n2t_vt_bracketed_paste(const n2t_vt *vt)
{
    return mode_enabled(vt, GHOSTTY_MODE_BRACKETED_PASTE);
}

int n2t_vt_resize(n2t_vt *vt, uint16_t cols, uint16_t rows)
{
    return n2t_vt_resize_pixels(vt, cols, rows, 1, 1);
}

int n2t_vt_scroll_viewport(n2t_vt *vt, int delta_lines)
{
    if (!vt) return -EINVAL;
    GhosttyTerminalScrollViewport scroll = {
        .tag = GHOSTTY_TERMINAL_SCROLL_VIEWPORT_DELTA, .value.delta = delta_lines,
    };
    CHECK(ghostty_terminal_scroll_viewport(vt->term, scroll));
    vt->stale = true;
    return 0;
}

int n2t_vt_viewport_offset(n2t_vt *vt, uint64_t *offset)
{
    GhosttyTerminalScrollbar bar;
    CHECK(ghostty_terminal_get(vt->term, GHOSTTY_TERMINAL_DATA_SCROLLBAR, &bar));
    *offset = bar.offset;
    return 0;
}

int n2t_vt_scroll_edge(n2t_vt *vt, bool bottom)
{
    if (!vt) return -EINVAL;
    if (bottom) {
        bool live;
        CHECK(ghostty_terminal_get(vt->term, GHOSTTY_TERMINAL_DATA_VIEWPORT_ACTIVE, &live));
        if (live) return 0;
    } else {
        uint64_t offset;
        int rc = n2t_vt_viewport_offset(vt, &offset);
        if (rc || !offset) return rc;
    }
    GhosttyTerminalScrollViewport scroll = {.tag = bottom ? GHOSTTY_TERMINAL_SCROLL_VIEWPORT_BOTTOM
                                                         : GHOSTTY_TERMINAL_SCROLL_VIEWPORT_TOP};
    CHECK(ghostty_terminal_scroll_viewport(vt->term, scroll));
    vt->stale = true;
    return 1;
}

int n2t_vt_copy_begin(n2t_vt *vt)
{
    GhosttyPoint top = {.tag = GHOSTTY_POINT_TAG_VIEWPORT};
    CHECK(ghostty_terminal_get(vt->term, GHOSTTY_TERMINAL_DATA_ACTIVE_SCREEN, &vt->copy.screen));
    CHECK(ghostty_terminal_get(vt->term, GHOSTTY_TERMINAL_DATA_VIEWPORT_ACTIVE, &vt->copy.live));
    CHECK(ghostty_terminal_grid_ref_track(vt->term, top, &vt->copy.origin));
    return 0;
}

static bool copy_screen_active(n2t_vt *vt, copy_view view)
{
    GhosttyTerminalScreen screen;
    return !ghostty_terminal_get(vt->term, GHOSTTY_TERMINAL_DATA_ACTIVE_SCREEN, &screen) &&
           screen == view.screen;
}

static bool copy_origin_row(copy_view view, uint64_t *row)
{
    GhosttyPointCoordinate origin;
    if (ghostty_tracked_grid_ref_point(view.origin, GHOSTTY_POINT_TAG_SCREEN, &origin))
        return false;
    *row = origin.y;
    return true;
}

static bool scroll_to_row(n2t_vt *vt, uint64_t row)
{
    GhosttyTerminalScrollViewport scroll = {.tag = GHOSTTY_TERMINAL_SCROLL_VIEWPORT_ROW,
                                            .value.row = row};
    if (ghostty_terminal_scroll_viewport(vt->term, scroll)) return false;
    vt->stale = true;
    return true;
}

/* The mux moves up from its entry viewport. New PTY lines may move
 * the live viewport, and pruning can renumber every retained row. */
bool n2t_vt_copy_hold(n2t_vt *vt, int scroll, int first)
{
    uint64_t origin, offset;
    if (!copy_screen_active(vt, vt->copy) || !copy_origin_row(vt->copy, &origin) ||
        n2t_vt_viewport_offset(vt, &offset)) return false;
    int64_t top = (int64_t)origin - scroll;
    if (top < 0 || top + first < 0) return false;
    if ((uint64_t)top == offset) return true;
    return scroll_to_row(vt, top) && !n2t_vt_viewport_offset(vt, &offset) &&
           offset == (uint64_t)top;
}

static bool restore_view(n2t_vt *vt, copy_view view)
{
    bool moved = false;
    if (view.live) {
        moved = n2t_vt_scroll_edge(vt, true) > 0;
    } else {
        /* Fall back to the oldest retained row on eviction. */
        uint64_t offset, row = 0;
        copy_origin_row(view, &row);
        if (n2t_vt_viewport_offset(vt, &offset) || offset != row) moved = scroll_to_row(vt, row);
    }
    ghostty_tracked_grid_ref_free(view.origin);
    return moved;
}

void n2t_vt_copy_release(n2t_vt *vt)
{
    ghostty_tracked_grid_ref_free(vt->copy.origin);
    vt->copy = (copy_view){0};
}

bool n2t_vt_copy_end(n2t_vt *vt)
{
    copy_view view = vt->copy;
    vt->copy = (copy_view){0};
    /* Only the primary screen has history. A full-screen application
     * can hide it before we have a chance to undo local scrolling. */
    if (view.screen == GHOSTTY_TERMINAL_SCREEN_ALTERNATE) {
        ghostty_tracked_grid_ref_free(view.origin);
        return false;
    }
    if (copy_screen_active(vt, view)) return restore_view(vt, view);
    vt->pending_restore = view;
    return false;
}

static void short_status(n2t_vt *vt, char *state)
{
    char *label = strchr(state, ';');
    if (label) {
        *label++ = 0;
        if (!*label || strchr(label, ';') || !n2t_utf8_valid(label, strlen(label))) return;
    }
    GhosttyProgramStatusState report_state;
    if (!strcmp(state, "working") || !strcmp(state, "running"))
        report_state = GHOSTTY_PROGRAM_STATUS_STATE_WORKING;
    else if (!strcmp(state, "waiting") || !strcmp(state, "attention") ||
             !strcmp(state, "needs_input") || !strcmp(state, "blocked"))
        report_state = GHOSTTY_PROGRAM_STATUS_STATE_BLOCKED;
    else if (!strcmp(state, "done") || !strcmp(state, "success"))
        report_state = GHOSTTY_PROGRAM_STATUS_STATE_DONE;
    else if (!strcmp(state, "error") || !strcmp(state, "failed"))
        report_state = GHOSTTY_PROGRAM_STATUS_STATE_ERROR;
    else if (!strcmp(state, "clear"))
        report_state = GHOSTTY_PROGRAM_STATUS_STATE_CLEAR;
    else if (!strcmp(state, "idle"))
        report_state = GHOSTTY_PROGRAM_STATUS_STATE_IDLE;
    else return;
    update_report(vt, (GhosttyString){0}, report_state);
}

static void write_chunk(n2t_vt *vt, const uint8_t *bytes, size_t len)
{
    if (vt->theme_len) {
        GhosttyTerminalWriteStop stop = GHOSTTY_INIT_SIZED(GhosttyTerminalWriteStop);
        GhosttyResult rc = ghostty_terminal_vt_write_until(
            vt->term, bytes, len, GHOSTTY_TERMINAL_BOUNDARY_GROUND, &stop);
        if (rc == GHOSTTY_NO_VALUE) return;
        if (rc == GHOSTTY_SUCCESS) {
            ghostty_terminal_vt_write(vt->term, (const uint8_t *)vt->theme, vt->theme_len);
            vt->theme_len = 0;
            vt->stale = true;
            vt->last_bg = 0; /* Force a full repaint even for a palette-only change. */
            bytes += stop.consumed;
            len -= stop.consumed;
        }
    }
    if (len) ghostty_terminal_vt_write(vt->term, bytes, len);
}

void n2t_vt_set_theme(n2t_vt *vt, const n2t_theme *theme, const uint32_t palette[16])
{
    /* A newer theme replaces any still waiting for a complete PTY sequence. */
    int n = snprintf(vt->theme, sizeof vt->theme, "\033]10;#%06x\a\033]11;#%06x\a\033]12;#%06x\a",
                     theme->fg >> 8, theme->bg >> 8, theme->cursor >> 8);
    for (int i = 0; i < 16; ++i)
        n += snprintf(vt->theme + n, sizeof vt->theme - n, "\033]4;%d;#%06x\a", i, palette[i] >> 8);
    vt->theme_len = n;
    write_chunk(vt, (const uint8_t *)"", 0);
}

/* Ghostty handles state= reports. Observe the short form alongside it, flushing
 * through each terminator so mixed forms take effect in byte order. */
static void write_vt(n2t_vt *vt, const uint8_t *bytes, size_t len)
{
    static const char prefix[] = "\033]7501;";
    const uint8_t *end = bytes + len;
    for (const uint8_t *p = bytes; p < end; p++) {
        if (!vt->osc_len) {
            p = memchr(p, '\033', end - p);
            if (!p) break;
        }
        size_t n = vt->osc_len;
        if (n < sizeof prefix - 1) {
            vt->osc_len = *p == prefix[n] ? n + 1 : (*p == '\033');
            continue;
        }
        size_t body = n - (sizeof prefix - 1);
        if (vt->osc_esc ? *p == '\\' : *p == '\a') {
            write_chunk(vt, bytes, p + 1 - bytes);
            bytes = p + 1;
            vt->osc[body] = 0;
            short_status(vt, vt->osc);
            vt->osc_len = 0;
        } else if (!vt->osc_esc && *p == '\033') {
            vt->osc_esc = true;
            continue;
        } else if (vt->osc_esc || body == sizeof vt->osc - 1 || *p < 32 || *p == 127) {
            vt->osc_len = vt->osc_esc && *p == ']' ? 2 : (*p == '\033');
        } else {
            vt->osc[body] = *p;
            vt->osc_len++;
        }
        vt->osc_esc = false;
    }
    if (bytes < end) write_chunk(vt, bytes, end - bytes);
}

int n2t_vt_feed(n2t_vt *vt, const uint8_t *bytes, size_t len)
{
    if (!vt || (!bytes && len)) return -EINVAL;
    if (len) {
        write_vt(vt, bytes, len);
        vt->stale = true;
        if (vt->pending_restore.origin && copy_screen_active(vt, vt->pending_restore)) {
            restore_view(vt, vt->pending_restore);
            vt->pending_restore = (copy_view){0};
        }
    }
    return 0;
}

static int format_selection(GhosttyFormatter fmt, GhosttySelection *selection, n2t_buf *out)
{
    bool unwrap = true;
    CHECK(ghostty_formatter_set(fmt, GHOSTTY_FORMATTER_OPT_SELECTION, selection));
    CHECK(ghostty_formatter_set(fmt, GHOSTTY_FORMATTER_OPT_UNWRAP, &unwrap));
    size_t len;
    GhosttyResult r = ghostty_formatter_format_buf(fmt, out->data, out->cap, &len);
    if (r == GHOSTTY_OUT_OF_SPACE) {
        int rc = n2t_buf_reserve(out, len);
        if (rc) return rc;
        r = ghostty_formatter_format_buf(fmt, out->data, out->cap, &len);
    }
    CHECK(r);
    out->len = len;
    return 0;
}

static int copy_text(n2t_vt *vt, GhosttySelection *selection, n2t_buf *out)
{
    GhosttyFormatter fmt;
    CHECK(ghostty_formatter_terminal_new(NULL, &fmt, vt->term));
    int rc = format_selection(fmt, selection, out);
    ghostty_formatter_free(fmt);
    return rc;
}

int n2t_vt_capture(n2t_vt *vt, uint32_t lines, bool scrollback, n2t_buf *out)
{
    if (!vt || !out || !out->limit) return -EINVAL;
    n2t_buf_clear(out);
    GhosttyTerminalScrollbar bar;
    CHECK(ghostty_terminal_get(vt->term, GHOSTTY_TERMINAL_DATA_SCROLLBAR, &bar));
    uint64_t end = scrollback ? bar.total : bar.offset + vt->height;
    if (!end || end > UINT32_MAX) return -ERANGE;
    uint64_t count = scrollback ? end : vt->height;
    if (count > vt->height && count - vt->height > out->limit)
        count = out->limit + vt->height;
    GhosttyPoint a = {.tag = GHOSTTY_POINT_TAG_SCREEN};
    GhosttyPoint b = {.tag = GHOSTTY_POINT_TAG_SCREEN, .value.coordinate = {vt->width - 1, end - 1}};
    GhosttySelection selection = {0};
    CHECK(ghostty_terminal_grid_ref(vt->term, b, &selection.end));
    /* Find the longest suffix that fits, keeping whole rows when possible. */
    uint64_t low = 0, high = count;
    bool columns = false;
    for (;;) {
        if (columns) a.value.coordinate.x = vt->width - count;
        else a.value.coordinate.y = end - count;
        CHECK(ghostty_terminal_grid_ref(vt->term, a, &selection.start));
        n2t_buf_clear(out);
        int rc = copy_text(vt, &selection, out);
        if (!rc) {
            if (count == high) break;
            low = count;
        } else if (rc != -EMSGSIZE) return rc;
        else if (count == 1) {
            if (columns || vt->width == 1) return 0;
            columns = true;
            high = vt->width - 1;
        } else high = count - 1;
        count = (low + high + 1) / 2;
    }
    while (out->len && out->data[out->len - 1] == '\n') --out->len;
    if (lines)
        for (size_t i = out->len; i; --i)
            if (out->data[i - 1] == '\n' && !--lines) {
                out->len -= i;
                memmove(out->data, out->data + i, out->len);
                break;
            }
    return 0;
}

int n2t_vt_select_at(n2t_vt *vt, uint16_t col, uint16_t row, bool line,
                     uint32_t *start, uint32_t *end, n2t_buf *out)
{
    n2t_buf_clear(out);
    GhosttyPoint point = {.tag = GHOSTTY_POINT_TAG_VIEWPORT, .value.coordinate = {col, row}};
    GhosttyGridRef ref;
    CHECK(ghostty_terminal_grid_ref(vt->term, point, &ref));
    GhosttySelection selection;
    GhosttyResult r;
    if (line) {
        GhosttyTerminalSelectLineOptions opts = {.size = sizeof opts, .ref = ref};
        r = ghostty_terminal_select_line(vt->term, &opts, &selection);
    } else {
        GhosttyTerminalSelectWordOptions opts = {.size = sizeof opts, .ref = ref};
        r = ghostty_terminal_select_word(vt->term, &opts, &selection);
    }
    if (r == GHOSTTY_NO_VALUE) return 0;
    CHECK(r);
    GhosttyPointCoordinate a, b;
    CHECK(ghostty_terminal_point_from_grid_ref(vt->term, &selection.start, GHOSTTY_POINT_TAG_SCREEN, &a));
    CHECK(ghostty_terminal_point_from_grid_ref(vt->term, &selection.end, GHOSTTY_POINT_TAG_SCREEN, &b));
    uint64_t top;
    int rc = n2t_vt_viewport_offset(vt, &top);
    if (rc) return rc;
    if (b.y < top || a.y >= top + vt->height) return 0;
    *start = a.y < top ? 0 : (a.y - top) * vt->width + a.x;
    *end = b.y >= top + vt->height ? (uint32_t)vt->height * vt->width - 1
                                   : (b.y - top) * vt->width + b.x;
    return copy_text(vt, &selection, out);
}

/* Plain formatting drops trailing blank rows. If the selection ends
 * in one, recover any missing hard breaks before its selected padding. */
static int finish_selection(n2t_vt *vt, GhosttyPoint a, GhosttyPoint b, n2t_buf *out)
{
    GhosttyPointCoordinate start = a.value.coordinate, end = b.value.coordinate;
    int left = start.y == end.y ? start.x : 0;
    size_t spaces = 0, breaks = 0;
    GhosttyGridRef ref;
    for (int x = end.x; x >= left; --x) {
        b.value.coordinate.x = x;
        GhosttyCell cell;
        GhosttyCellWide wide;
        uint32_t cp;
        CHECK(ghostty_terminal_grid_ref(vt->term, b, &ref));
        CHECK(ghostty_grid_ref_cell(&ref, &cell));
        CHECK(ghostty_cell_get(cell, GHOSTTY_CELL_DATA_CODEPOINT, &cp));
        if (cp && cp != ' ') break;
        CHECK(ghostty_cell_get(cell, GHOSTTY_CELL_DATA_WIDE, &wide));
        if (wide == GHOSTTY_CELL_WIDE_SPACER_TAIL || wide == GHOSTTY_CELL_WIDE_SPACER_HEAD) break;
        ++spaces;
    }
    if (spaces == (size_t)end.x + 1 && start.y < end.y) {
        for (; a.value.coordinate.y < end.y; ++a.value.coordinate.y) {
            GhosttyRow row;
            bool wrap;
            CHECK(ghostty_terminal_grid_ref(vt->term, a, &ref));
            CHECK(ghostty_grid_ref_row(&ref, &row));
            CHECK(ghostty_row_get(row, GHOSTTY_ROW_DATA_WRAP, &wrap));
            if (!wrap) ++breaks;
        }
        for (size_t i = 0; breaks && i < out->len; ++i)
            if (out->data[i] == '\n') --breaks;
    }
    if (!spaces && !breaks) return 0;
    int rc = n2t_buf_reserve(out, breaks + spaces);
    if (rc) return rc;
    memset(out->data + out->len, '\n', breaks);
    memset(out->data + out->len + breaks, ' ', spaces);
    out->len += breaks + spaces;
    return 0;
}

int n2t_vt_copy_range(n2t_vt *vt, int x0, int y0, int x1, int y1, n2t_buf *out)
{
    n2t_buf_clear(out);
    GhosttyTerminalScrollbar bar;
    CHECK(ghostty_terminal_get(vt->term, GHOSTTY_TERMINAL_DATA_SCROLLBAR, &bar));
    int64_t first = (int64_t)bar.offset + y0, last = (int64_t)bar.offset + y1;
    /* History can disappear during a selection (e.g. a screen switch). */
    if (first < 0 || last < first || (uint64_t)last >= bar.total ||
        x0 < 0 || x0 >= vt->width || x1 < 0 || x1 >= vt->width) return 0;
    GhosttyPoint a = {.tag = GHOSTTY_POINT_TAG_SCREEN, .value.coordinate = {x0, first}};
    GhosttyPoint b = {.tag = GHOSTTY_POINT_TAG_SCREEN, .value.coordinate = {x1, last}};
    GhosttySelection selection = {0};
    CHECK(ghostty_terminal_grid_ref(vt->term, a, &selection.start));
    CHECK(ghostty_terminal_grid_ref(vt->term, b, &selection.end));
    int rc = copy_text(vt, &selection, out);
    return rc ? rc : finish_selection(vt, a, b, out);
}

const char *n2t_vt_title(const n2t_vt *vt) { return vt->title ? vt->title : ""; }
n2t_activity n2t_vt_activity(const n2t_vt *vt)
{
    /* Ghostty orders states by priority, with blocked above done. */
    GhosttyProgramStatusState state = GHOSTTY_PROGRAM_STATUS_STATE_IDLE;
    for (size_t i = 0; i < vt->report_count; i++)
        if (vt->reports[i].state > state) state = vt->reports[i].state;
    switch (state) {
    case GHOSTTY_PROGRAM_STATUS_STATE_WORKING: return N2T_ACTIVITY_WORKING;
    case GHOSTTY_PROGRAM_STATUS_STATE_BLOCKED: return N2T_ACTIVITY_ATTENTION;
    case GHOSTTY_PROGRAM_STATUS_STATE_DONE: return N2T_ACTIVITY_DONE;
    case GHOSTTY_PROGRAM_STATUS_STATE_ERROR: return N2T_ACTIVITY_ERROR;
    default: return N2T_ACTIVITY_IDLE;
    }
}

void n2t_vt_acknowledge(n2t_vt *vt)
{
    for (size_t i = vt->report_count; i-- > 0;)
        if (vt->reports[i].state != GHOSTTY_PROGRAM_STATUS_STATE_WORKING) remove_report(vt, i);
}
const char *n2t_vt_cwd(const n2t_vt *vt) { return vt->cwd ? vt->cwd : ""; }

uint8_t *n2t_vt_take_osc52_clipboard(n2t_vt *vt, size_t *len)
{
    uint8_t *data = vt->clipboard;
    if (len) *len = vt->clipboard_len;
    vt->clipboard = NULL;
    vt->clipboard_len = 0;
    return data;
}

/* USB HID keyboard page, with a US fallback for events without layout text. */
static GhosttyKey lookup_key(uint32_t id, uint32_t *base)
{
    /* Accept both SDL's bare usage and a full HID keyboard page usage.
     * Leave other pages outside the keyboard lookup range. */
    if ((id >> 16) == 7) id &= 0xffff;
    static const GhosttyKey keys[] = {
        [0x28] = GHOSTTY_KEY_ENTER, GHOSTTY_KEY_ESCAPE, GHOSTTY_KEY_BACKSPACE,
        GHOSTTY_KEY_TAB, GHOSTTY_KEY_SPACE, GHOSTTY_KEY_MINUS, GHOSTTY_KEY_EQUAL,
        GHOSTTY_KEY_BRACKET_LEFT, GHOSTTY_KEY_BRACKET_RIGHT, GHOSTTY_KEY_BACKSLASH,
        GHOSTTY_KEY_BACKSLASH, GHOSTTY_KEY_SEMICOLON, GHOSTTY_KEY_QUOTE,
        GHOSTTY_KEY_BACKQUOTE, GHOSTTY_KEY_COMMA, GHOSTTY_KEY_PERIOD,
        GHOSTTY_KEY_SLASH, GHOSTTY_KEY_CAPS_LOCK,
        [0x46] = GHOSTTY_KEY_PRINT_SCREEN, GHOSTTY_KEY_SCROLL_LOCK, GHOSTTY_KEY_PAUSE,
        GHOSTTY_KEY_INSERT, GHOSTTY_KEY_HOME, GHOSTTY_KEY_PAGE_UP, GHOSTTY_KEY_DELETE,
        GHOSTTY_KEY_END, GHOSTTY_KEY_PAGE_DOWN, GHOSTTY_KEY_ARROW_RIGHT,
        GHOSTTY_KEY_ARROW_LEFT, GHOSTTY_KEY_ARROW_DOWN, GHOSTTY_KEY_ARROW_UP,
        GHOSTTY_KEY_NUM_LOCK, GHOSTTY_KEY_NUMPAD_DIVIDE, GHOSTTY_KEY_NUMPAD_MULTIPLY,
        GHOSTTY_KEY_NUMPAD_SUBTRACT, GHOSTTY_KEY_NUMPAD_ADD, GHOSTTY_KEY_NUMPAD_ENTER,
        [0x62] = GHOSTTY_KEY_NUMPAD_0, GHOSTTY_KEY_NUMPAD_DECIMAL,
        GHOSTTY_KEY_INTL_BACKSLASH, GHOSTTY_KEY_CONTEXT_MENU,
        [0x67] = GHOSTTY_KEY_NUMPAD_EQUAL,
        [0xe0] = GHOSTTY_KEY_CONTROL_LEFT, GHOSTTY_KEY_SHIFT_LEFT,
        GHOSTTY_KEY_ALT_LEFT, GHOSTTY_KEY_META_LEFT, GHOSTTY_KEY_CONTROL_RIGHT,
        GHOSTTY_KEY_SHIFT_RIGHT, GHOSTTY_KEY_ALT_RIGHT, GHOSTTY_KEY_META_RIGHT,
    };
    if (id >= 4 && id <= 0x1d) {
        *base = 'a' + id - 4;
        return GHOSTTY_KEY_A + id - 4;
    }
    if (id >= 0x1e && id <= 0x27) {
        *base = "1234567890"[id - 0x1e];
        return GHOSTTY_KEY_DIGIT_0 + (*base - '0');
    }
    if (id >= 0x2c && id <= 0x38) *base = " -=[]\\#;'`,./"[id - 0x2c];
    if (id >= 0x3a && id <= 0x45) return GHOSTTY_KEY_F1 + id - 0x3a;
    if (id >= 0x59 && id <= 0x61) return GHOSTTY_KEY_NUMPAD_1 + id - 0x59;
    if (id >= 0x68 && id <= 0x73) return GHOSTTY_KEY_F13 + id - 0x68;
    return id < sizeof keys / sizeof keys[0] ? keys[id] : GHOSTTY_KEY_UNIDENTIFIED;
}

static GhosttyMods mods(uint32_t flags)
{
    return ((flags & N2T_MODIFIER_SHIFT) ? GHOSTTY_MODS_SHIFT : 0) |
           ((flags & N2T_MODIFIER_CTRL) ? GHOSTTY_MODS_CTRL : 0) |
           ((flags & N2T_MODIFIER_ALT) ? GHOSTTY_MODS_ALT : 0) |
           ((flags & N2T_MODIFIER_SUPER) ? GHOSTTY_MODS_SUPER : 0);
}

int n2t_vt_encode_key(n2t_vt *vt, uint32_t hid_usage, uint32_t modifiers, uint8_t action,
                      const char *utf8, size_t utf8_len, uint8_t *out, size_t cap, size_t *out_len)
{
    static const GhosttyKeyAction actions[] = {
        GHOSTTY_KEY_ACTION_RELEASE, GHOSTTY_KEY_ACTION_PRESS, GHOSTTY_KEY_ACTION_REPEAT
    };
    if (!vt || (!utf8 && utf8_len) || (!out && cap) || !out_len ||
        action > N2T_KEY_ACTION_REPEAT) return -EINVAL;
    *out_len = 0;
    uint32_t base = 0;
    GhosttyKey key = lookup_key(hid_usage, &base);
    /* SDL sends printable text separately, possibly after several dead keys.
     * Without text, Kitty would encode the US fallback as an extra press or
     * repeat. Keep shortcuts and negotiated release reports in the encoder. */
    if (base && !utf8_len && action != N2T_KEY_ACTION_RELEASE &&
        !(modifiers & (N2T_MODIFIER_CTRL | N2T_MODIFIER_ALT | N2T_MODIFIER_SUPER)))
        return 0;
    if (utf8_len == 1 && ((uint8_t)*utf8 < 32 || *utf8 == 127)) utf8_len = 0;
    GhosttyString text = {(const uint8_t *)utf8, utf8_len};
    CHECK(ghostty_key_encoder_set_from_terminal(vt->keyboard, vt->term));
    CHECK(ghostty_key_event_set_action(vt->key, actions[action]));
    CHECK(ghostty_key_event_set_key(vt->key, key));
    CHECK(ghostty_key_event_set_mods(vt->key, mods(modifiers)));
    CHECK(ghostty_key_event_set_unshifted_codepoint(vt->key, base));
    CHECK(ghostty_key_event_set_utf8(vt->key, text));
    int rc = status(ghostty_key_encoder_encode(vt->keyboard, vt->key, out, cap, out_len));
    /* A reused event must not keep borrowing the caller's text. */
    CHECK(ghostty_key_event_set_utf8(vt->key, (GhosttyString){0}));
    return rc;
}

int n2t_vt_encode_mouse(n2t_vt *vt, uint16_t col, uint16_t row, uint32_t button, uint8_t action,
                        uint32_t modifiers, uint8_t *out, size_t cap, size_t *out_len)
{
    static const GhosttyMouseAction actions[] = {
        GHOSTTY_MOUSE_ACTION_MOTION, GHOSTTY_MOUSE_ACTION_PRESS, GHOSTTY_MOUSE_ACTION_RELEASE
    };
    static const GhosttyMouseButton buttons[] = {
        GHOSTTY_MOUSE_BUTTON_UNKNOWN, GHOSTTY_MOUSE_BUTTON_LEFT, GHOSTTY_MOUSE_BUTTON_MIDDLE,
        GHOSTTY_MOUSE_BUTTON_RIGHT, GHOSTTY_MOUSE_BUTTON_FOUR, GHOSTTY_MOUSE_BUTTON_FIVE,
    };
    if (!vt || !out_len || (!out && cap) || action > N2T_POINTER_ACTION_RELEASE ||
        button >= sizeof buttons / sizeof buttons[0] || (!button && action != N2T_POINTER_ACTION_MOVE) ||
        col >= vt->width || row >= vt->height) return -EINVAL;
    *out_len = 0;
    GhosttyMouseEncoderSize size = GHOSTTY_INIT_SIZED(GhosttyMouseEncoderSize);
    size.screen_width = vt->width;
    size.screen_height = vt->height;
    size.cell_width = size.cell_height = 1;
    bool pressed = button && action != N2T_POINTER_ACTION_RELEASE;
    CHECK(ghostty_mouse_encoder_set_from_terminal(vt->mouse, vt->term));
    CHECK(ghostty_mouse_encoder_set(vt->mouse, GHOSTTY_MOUSE_ENCODER_OPT_SIZE, &size));
    CHECK(ghostty_mouse_encoder_set(vt->mouse, GHOSTTY_MOUSE_ENCODER_OPT_ANY_BUTTON_PRESSED, &pressed));
    CHECK(ghostty_mouse_event_set_action(vt->pointer, actions[action]));
    CHECK(ghostty_mouse_event_set_mods(vt->pointer, mods(modifiers)));
    CHECK(ghostty_mouse_event_set_position(vt->pointer, (GhosttyMousePosition){col, row}));
    CHECK(button ? ghostty_mouse_event_set_button(vt->pointer, buttons[button])
                 : ghostty_mouse_event_clear_button(vt->pointer));
    return status(ghostty_mouse_encoder_encode(vt->mouse, vt->pointer, out, cap, out_len));
}

static int refresh(n2t_vt *vt)
{
    if (vt->stale) {
        CHECK(ghostty_render_state_update(vt->state, vt->term));
        vt->stale = false;
    }
    return 0;
}

static int cursor_state(n2t_vt *vt, GhosttyRenderStateCursor *cursor)
{
    int rc = refresh(vt);
    if (rc) return rc;
    *cursor = GHOSTTY_INIT_SIZED(GhosttyRenderStateCursor);
    CHECK(ghostty_render_state_get(vt->state, GHOSTTY_RENDER_STATE_DATA_CURSOR, cursor));
    cursor->visible &= cursor->viewport_has_value;
    return 0;
}

int n2t_vt_cursor(const n2t_vt *vt, uint16_t *col, uint16_t *row, bool *visible, uint8_t *shape)
{
    if (!vt) return -EINVAL;
    GhosttyRenderStateCursor c;
    /* Only the render cache changes during a query. */
    int rc = cursor_state((n2t_vt *)vt, &c);
    if (rc) return rc;
    if (col) *col = c.viewport_x;
    if (row) *row = c.viewport_y;
    if (visible) *visible = c.visible;
    if (shape) *shape = (uint8_t)c.visual_style;
    return 0;
}

#define CELL(field, dest) ghostty_render_state_row_cells_get(vt->cells, \
                            GHOSTTY_RENDER_STATE_ROW_CELLS_DATA_##field, dest)

static int grapheme(n2t_vt *vt, n2t_string *s)
{
    GhosttyBuffer buf = {vt->text.data, vt->text.cap, 0};
    GhosttyResult r = CELL(GRAPHEMES_UTF8, &buf);
    if (r == GHOSTTY_OUT_OF_SPACE) {
        int rc = n2t_buf_reserve(&vt->text, buf.len);
        if (rc) return rc;
        buf.ptr = vt->text.data;
        buf.cap = vt->text.cap;
        r = CELL(GRAPHEMES_UTF8, &buf);
    }
    CHECK(r);
    /* Ghostty already resolves Kitty placeholder clusters into image placements. */
    if (buf.len >= 4 && !memcmp(buf.ptr, "\U0010EEEE", 4)) buf.len = 0;
    *s = (n2t_string){(const char *)buf.ptr, (uint32_t)buf.len};
    return 0;
}

typedef struct { uint32_t first, limit, fg, bg; } highlight;

static uint32_t cursor_color(const GhosttyRenderStateColors *colors)
{
    return rgba(colors->cursor_has_value ? colors->cursor : colors->foreground);
}

static int brightness(uint32_t color)
{
    return (299 * (color >> 24) + 587 * ((color >> 16) & 255) + 114 * ((color >> 8) & 255)) / 1000;
}

/* Prefer the terminal background for reverse video. Dark OSC 12 colors
 * can be close to that background, so fall back to black or white. */
static uint32_t block_text(uint32_t fill, uint32_t bg)
{
    int light = brightness(fill);
    if (abs(light - brightness(bg)) >= 100) return bg;
    return light >= 128 ? 0x000000ff : 0xffffffff;
}

static bool blank(n2t_string text)
{
    return !text.len || (text.len == 1 && text.data[0] == ' ');
}

static int read_cell(n2t_vt *vt, const GhosttyRenderStateColors *colors, n2t_cell *cell,
                     const highlight *selected, bool drawing, bool *block,
                     n2t_vt_image_cell *layer)
{
    GhosttyColorRgb fg, bg;
    GhosttyStyle style;
    CHECK(CELL(STYLE, &style));
    GhosttyResult r = CELL(FG_COLOR, &fg);
    if (r == GHOSTTY_NO_VALUE) fg = colors->foreground;
    else CHECK(r);
    r = CELL(BG_COLOR, &bg);
    if (r == GHOSTTY_NO_VALUE) bg = colors->background;
    else CHECK(r);
    bool inverse = style.flags & GHOSTTY_STYLE_FLAG_INVERSE;
    cell->fg = rgba(inverse ? bg : fg);
    cell->bg = rgba(inverse ? fg : bg);
    if (layer) {
        bool painted = inverse || r != GHOSTTY_NO_VALUE;
        if (layer->covered) return layer->bg != cell->bg || layer->painted != painted;
        layer->bg = cell->bg;
        layer->painted = painted;
        return 0;
    }
    if (selected) {
        cell->fg = selected->fg;
        cell->bg = selected->bg;
    }
    /* Matching foreground and background fails when an image replaces the fill. */
    if (drawing && (style.flags & GHOSTTY_STYLE_FLAG_INVISIBLE)) return 0;
    int rc = grapheme(vt, &cell->grapheme);
    if (rc) return rc;
    /* Plain blanks can use the clipped rectangle. Paint an occupied
     * block in the grid so the opaque fill cannot cover the glyph. */
    if (block && (!blank(cell->grapheme) || style.flags)) {
        cell->bg = cursor_color(colors);
        cell->fg = block_text(cell->bg, rgba(colors->background));
        *block = true;
    }
    if (style.flags & GHOSTTY_STYLE_FLAG_INVISIBLE) cell->fg = cell->bg;
    if (style.flags & GHOSTTY_STYLE_FLAG_BOLD) cell->style |= N2T_CELL_STYLE_BOLD;
    if (style.flags & GHOSTTY_STYLE_FLAG_ITALIC) cell->style |= N2T_CELL_STYLE_ITALIC;
    if (style.flags & GHOSTTY_STYLE_FLAG_STRIKETHROUGH) cell->style |= N2T_CELL_STYLE_STRIKETHROUGH;
    if (GHOSTTY_STYLE_UNDERLINE(style)) cell->style |= N2T_CELL_STYLE_UNDERLINE;
    return 0;
}

static int begin_rows(n2t_vt *vt)
{
    int rc = refresh(vt);
    if (rc) return rc;
    return status(ghostty_render_state_get(vt->state, GHOSTTY_RENDER_STATE_DATA_ROW_ITERATOR,
                                            &vt->rows));
}

int n2t_vt_read_line(n2t_vt *vt, uint16_t row, char *out, size_t cap, size_t *out_len)
{
    if (!vt || !out_len || (!out && cap) || row >= vt->height) return -EINVAL;
    int rc = begin_rows(vt);
    if (rc) return rc;
    for (unsigned y = 0; y <= row; ++y)
        if (!ghostty_render_state_row_iterator_next(vt->rows)) return -EIO;
    CHECK(ghostty_render_state_row_get(vt->rows, GHOSTTY_RENDER_STATE_ROW_DATA_CELLS, &vt->cells));
    size_t pos = 0, end = 0;
    while (ghostty_render_state_row_cells_next(vt->cells)) {
        n2t_string s;
        rc = grapheme(vt, &s);
        if (rc) return rc;
        if (!s.len) {
            GhosttyCell raw;
            GhosttyCellWide wide;
            CHECK(CELL(RAW, &raw));
            CHECK(ghostty_cell_get(raw, GHOSTTY_CELL_DATA_WIDE, &wide));
            if (wide == GHOSTTY_CELL_WIDE_SPACER_TAIL) continue;
            s = (n2t_string){" ", 1};
        }
        if (s.len > SIZE_MAX - pos) return -EOVERFLOW;
        if (pos + s.len < cap) memcpy(out + pos, s.data, s.len);
        pos += s.len;
        if (s.len != 1 || *s.data != ' ') end = pos;
    }
    *out_len = end;
    if (end >= cap) return -ENOBUFS;
    out[end] = 0;
    return 0;
}

static int render_colors(n2t_vt *vt, GhosttyRenderStateColors *colors)
{
    int rc = refresh(vt);
    if (rc) return rc;
    *colors = GHOSTTY_INIT_SIZED(GhosttyRenderStateColors);
    return status(ghostty_render_state_get(vt->state, GHOSTTY_RENDER_STATE_DATA_COLORS, colors));
}

int n2t_vt_background(n2t_vt *vt, uint32_t *background)
{
    GhosttyRenderStateColors colors;
    int rc = render_colors(vt, &colors);
    if (rc) return rc;
    *background = rgba(colors.background);
    return *background != vt->last_bg;
}

int n2t_vt_update_images(n2t_vt *vt, uint32_t w, uint32_t h, uint16_t cw, uint16_t ch,
                         uint8_t **pixels)
{
    *pixels = NULL;
    GhosttyKittyGraphics graphics = NULL;
    uint64_t storage = 0, placements = 0;
    CHECK(ghostty_terminal_get(vt->term, GHOSTTY_TERMINAL_DATA_KITTY_GRAPHICS, &graphics));
    if (graphics)
        CHECK(ghostty_kitty_graphics_get(graphics, GHOSTTY_KITTY_GRAPHICS_DATA_GENERATION, &storage));
    if (!storage && !vt->layers) return 0;
    uint32_t bg;
    int changed = n2t_vt_background(vt, &bg);
    if (changed < 0) return changed;
    CHECK(ghostty_render_state_get(vt->state, GHOSTTY_RENDER_STATE_DATA_IMAGE_PLACEMENTS_GENERATION,
                                   &placements));
    if (storage == vt->image_storage && placements == vt->image_placements &&
        w == vt->image_width && h == vt->image_height && !changed) {
        if (!vt->layers) return 0;
        int rc = n2t_vt_image_backgrounds(vt, vt->layers, true);
        if (rc <= 0) return rc;
    }

    n2t_vt_image_cell *layers = NULL;
    if (storage && (w - 2u * vt->pad_x) / cw == vt->width &&
        (h - 2u * vt->pad_y) / ch == vt->height) {
        int rc = n2t_vt_images(vt, vt->term, vt->state, w, h, cw, ch, vt->pad_x, vt->pad_y,
                               bg, pixels, &layers);
        if (rc) return rc;
    }
    bool redraw = vt->layers || layers;
    free(vt->layers);
    vt->layers = layers;
    vt->image_storage = storage;
    vt->image_placements = placements;
    vt->image_width = w;
    vt->image_height = h;
    return redraw;
}

static bool defaults_changed(const n2t_vt *vt, const GhosttyRenderStateColors *colors)
{
    return rgba(colors->foreground) != vt->last_fg || rgba(colors->background) != vt->last_bg;
}

static int clean_cells(n2t_vt *vt, const GhosttyRenderStateColors *colors)
{
    CHECK(ghostty_render_state_clean(vt->state));
    vt->last_fg = rgba(colors->foreground);
    vt->last_bg = rgba(colors->background);
    return 0;
}

typedef struct {
    const GhosttyRenderStateCursor *restore, *block;
    bool painted;
} cursor_update;

/* Cursor motion can leave both the old and new rows clean. Restore the
 * previous cell and visit the new block even on a cursor-only update. */
static int walk(n2t_vt *vt, bool full, n2t_vt_cell_cb cb, void *ctx,
                const GhosttyRenderStateColors *colors, const highlight *sel, cursor_update *cursor,
                n2t_vt_image_cell *layers)
{
    const GhosttyRenderStateCursor *restore = cursor ? cursor->restore : NULL;
    const GhosttyRenderStateCursor *block = cursor ? cursor->block : NULL;
    int rc = begin_rows(vt);
    if (rc) return rc;
    GhosttyRenderStateDirty dirty;
    CHECK(ghostty_render_state_get(vt->state, GHOSTTY_RENDER_STATE_DATA_DIRTY, &dirty));
    full |= dirty == GHOSTTY_RENDER_STATE_DIRTY_FULL || defaults_changed(vt, colors);
    if (!full && dirty == GHOSTTY_RENDER_STATE_DIRTY_FALSE && !restore && !block) return 0;
    for (uint16_t y = 0; y < vt->height; ++y) {
        if (!ghostty_render_state_row_iterator_next(vt->rows)) return -EIO;
        bool repaint = full;
        if (!full)
            CHECK(ghostty_render_state_row_get(vt->rows, GHOSTTY_RENDER_STATE_ROW_DATA_DIRTY,
                                                &repaint));
        bool old = restore && restore->viewport_y == y && restore->viewport_x < vt->width;
        bool current = block && block->viewport_y == y && block->viewport_x < vt->width;
        if (!repaint && !old && !current) continue;
        CHECK(ghostty_render_state_row_get(vt->rows, GHOSTTY_RENDER_STATE_ROW_DATA_CELLS,
                                            &vt->cells));
        uint16_t positions[2];
        unsigned count = 0;
        if (!repaint) {
            if (old) positions[count++] = restore->viewport_x;
            if (current && (!old || restore->viewport_x != block->viewport_x))
                positions[count++] = block->viewport_x;
        }
        for (unsigned i = 0; i < (repaint ? vt->width : count); ++i) {
            uint16_t x = repaint ? i : positions[i];
            CHECK(ghostty_render_state_row_cells_select(vt->cells, x));
            n2t_cell cell = {.col = x, .row = y};
            uint32_t pos = (uint32_t)y * vt->width + x;
            const highlight *selected = sel && pos >= sel->first && pos < sel->limit ? sel : NULL;
            rc = read_cell(vt, colors, &cell, selected, cursor != NULL,
                           current && x == block->viewport_x ? &cursor->painted : NULL,
                           layers ? &layers[pos] : NULL);
            if (!rc && cb) rc = cb(ctx, &cell);
            if (rc) return rc;
        }
    }
    return 0;
}

int n2t_vt_image_backgrounds(n2t_vt *vt, n2t_vt_image_cell *layers, bool check)
{
    GhosttyRenderStateColors colors;
    int rc = render_colors(vt, &colors);
    if (rc) return rc;
    return walk(vt, !check, NULL, NULL, &colors, NULL, NULL, layers);
}

int n2t_vt_snapshot_cells(n2t_vt *vt, bool full_redraw, n2t_vt_cell_cb cb, void *ctx)
{
    if (!vt || !cb) return -EINVAL;
    GhosttyRenderStateColors colors;
    int rc = render_colors(vt, &colors);
    if (!rc) rc = walk(vt, full_redraw, cb, ctx, &colors, NULL, NULL, NULL);
    if (rc) return rc;
    return clean_cells(vt, &colors);
}

typedef struct {
    n2t_buf *buf;
    uint32_t clear_color;
    const n2t_vt_image_cell *layers;
    uint16_t cols;
    const GhosttyRenderStateCursor *block;
} cell_writer;

static int append_cell(void *ctx, const n2t_cell *cell)
{
    cell_writer *writer = ctx;
    /* A clear also covers a plain ASCII space. Keep decorated spaces and
     * whole grapheme clusters. Zero never matches an opaque VT background,
     * so incremental updates still erase old glyphs explicitly. */
    if (cell->bg == writer->clear_color && !cell->style && blank(cell->grapheme)) return 0;
    n2t_cell overlay;
    if (writer->layers && !(writer->block && writer->block->viewport_x == cell->col &&
                            writer->block->viewport_y == cell->row)) {
        const n2t_vt_image_cell *layer = &writer->layers[cell->row * writer->cols + cell->col];
        if (layer->hidden) return 0;
        if (layer->covered && layer->bg == cell->bg) {
            overlay = *cell;
            overlay.bg = 0;
            cell = &overlay;
        }
    }
    n2t_buf *buf = writer->buf;
    int rc = n2t_buf_reserve(buf, 18u + cell->grapheme.len);
    if (rc) return rc;
    int n = n2t_encode_cell(buf->data + buf->len, buf->cap - buf->len, cell);
    if (n < 0) return n;
    buf->len += (size_t)n;
    return 0;
}

static bool cursor_moved(GhosttyRenderStateCursor cursor, const GhosttyRenderStateCursor *last)
{
    return cursor.visible != last->visible || cursor.viewport_x != last->viewport_x ||
           cursor.viewport_y != last->viewport_y || cursor.visual_style != last->visual_style;
}

int n2t_vt_update_blink(n2t_vt *vt, int64_t now, int64_t *deadline)
{
    GhosttyRenderStateCursor cursor;
    int rc = cursor_state(vt, &cursor);
    if (rc) return rc;
    if (!cursor.visible || !cursor.blinking) {
        vt->blink_hidden = false;
        *deadline = 0;
    } else if (!*deadline || now >= *deadline) {
        vt->blink_hidden = *deadline && !vt->blink_hidden;
        *deadline = now + 500;
    }
    return 0;
}

int n2t_vt_draw_changed(n2t_vt *vt)
{
    GhosttyRenderStateCursor cursor;
    int rc = cursor_state(vt, &cursor);
    if (rc) return rc;
    cursor.visible &= !vt->blink_hidden;
    if ((cursor.visible || vt->last_cursor.visible) && cursor_moved(cursor, &vt->last_cursor))
        return 1;
    GhosttyRenderStateDirty dirty;
    CHECK(ghostty_render_state_get(vt->state, GHOSTTY_RENDER_STATE_DATA_DIRTY, &dirty));
    if (dirty != GHOSTTY_RENDER_STATE_DIRTY_FALSE) return 1;
    /* Ghostty can update default and cursor colors without dirtying rows. */
    GhosttyRenderStateColors colors;
    rc = render_colors(vt, &colors);
    if (rc) return rc;
    return defaults_changed(vt, &colors) ||
           (cursor.visible && cursor_color(&colors) != vt->last_cursor_color);
}

static int draw_cursor(const n2t_vt *vt, n2t_draw_builder *b, GhosttyRenderStateCursor c,
                       const GhosttyRenderStateColors *colors,
                       uint32_t cw, uint32_t ch, uint32_t sw, uint32_t sh)
{
    uint32_t x = vt->pad_x + c.viewport_x * cw, y = vt->pad_y + c.viewport_y * ch;
    uint32_t color = cursor_color(colors);
    if (c.visual_style == GHOSTTY_CURSOR_STYLE_BAR) cw = cw > 1 ? 2 : 1;
    else if (c.visual_style == GHOSTTY_CURSOR_STYLE_UNDERLINE) {
        uint32_t h = ch > 1 ? 2 : 1;
        y += ch - h;
        ch = h;
    }
    if (x >= sw || y >= sh) return 0;
    if (x > INT32_MAX || y > INT32_MAX) return -EOVERFLOW;
    n2t_draw_fill_rect rect = {
        .x = (int32_t)x, .y = (int32_t)y, .color = color,
        .w = cw > sw - x ? sw - x : cw, .h = ch > sh - y ? sh - y : ch,
    };
    return n2t_draw_builder_fill_rect(b, &rect);
}

static int build_draw_list(n2t_vt *vt, n2t_draw_builder *builder, bool full_redraw,
                           uint32_t cell_w, uint32_t cell_h, uint32_t surface_w, uint32_t surface_h,
                           uint32_t clear_color, const highlight *sel)
{
    if (!vt || !builder || !cell_w || !cell_h || cell_w > UINT16_MAX || cell_h > UINT16_MAX)
        return -EINVAL;
    GhosttyRenderStateCursor cursor;
    GhosttyRenderStateColors colors;
    int rc = cursor_state(vt, &cursor);
    if (rc) return rc;
    cursor.visible &= !vt->blink_hidden;
    const GhosttyRenderStateCursor *last = &vt->last_cursor;
    rc = render_colors(vt, &colors);
    if (rc) return rc;
    /* A default color can affect any row. A cursor color change only
     * needs the usual restore and overlay, even with no dirty rows. */
    if (!full_redraw && !defaults_changed(vt, &colors) && !cursor_moved(cursor, last) &&
        (!cursor.visible || cursor_color(&colors) == vt->last_cursor_color)) {
        GhosttyRenderStateDirty dirty;
        CHECK(ghostty_render_state_get(vt->state, GHOSTTY_RENDER_STATE_DATA_DIRTY, &dirty));
        if (dirty == GHOSTTY_RENDER_STATE_DIRTY_FALSE) return 0;
    }
    n2t_buf_clear(&vt->delta);
    cursor_update update = {
        .restore = last->visible ? last : NULL,
        .block = cursor.visible && cursor.visual_style == GHOSTTY_CURSOR_STYLE_BLOCK ? &cursor : NULL,
    };
    cell_writer writer = {&vt->delta, clear_color, clear_color ? vt->layers : NULL, vt->width, update.block};
    rc = walk(vt, full_redraw, append_cell, &writer, &colors, sel, &update, NULL);
    if (rc) return rc;
    size_t before = builder->buf.len;
    if (vt->delta.len) {
        n2t_draw_cell_grid_delta grid = {
            .x = vt->pad_x, .y = vt->pad_y, .cell_w = cell_w, .cell_h = cell_h,
            .cells = {vt->delta.data, (uint32_t)vt->delta.len},
        };
        rc = n2t_draw_builder_cell_grid_delta(builder, &grid);
    }
    if (!rc && cursor.visible && !update.painted)
        rc = draw_cursor(vt, builder, cursor, &colors, cell_w, cell_h, surface_w, surface_h);
    if (!rc) rc = clean_cells(vt, &colors);
    if (rc) builder->buf.len = before;
    else {
        vt->last_cursor = cursor;
        vt->last_cursor_color = cursor_color(&colors);
    }
    return rc;
}

int n2t_vt_build_draw_list(n2t_vt *vt, n2t_draw_builder *builder, bool full_redraw,
                           uint32_t cell_w, uint32_t cell_h, uint32_t surface_w, uint32_t surface_h)
{
    return build_draw_list(vt, builder, full_redraw, cell_w, cell_h, surface_w, surface_h, 0, NULL);
}

int n2t_vt_build_frame(n2t_vt *vt, n2t_draw_builder *builder, uint32_t clear_color,
                       uint32_t cell_w, uint32_t cell_h, uint32_t surface_w, uint32_t surface_h)
{
    return build_draw_list(vt, builder, true, cell_w, cell_h, surface_w, surface_h, clear_color, NULL);
}

int n2t_vt_build_selected_frame(n2t_vt *vt, n2t_draw_builder *builder, uint32_t clear_color,
                                uint32_t cell_w, uint32_t cell_h, uint32_t surface_w,
                                uint32_t surface_h, uint32_t first, uint32_t last,
                                uint32_t fg, uint32_t bg)
{
    return build_draw_list(vt, builder, true, cell_w, cell_h, surface_w, surface_h,
                           clear_color, &(highlight){first, last + 1, fg, bg});
}
