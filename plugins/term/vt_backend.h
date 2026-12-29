#ifndef N2T_VT_BACKEND_H
#define N2T_VT_BACKEND_H

#include <stdbool.h>
#include "n2t_activity.h"
#include "n2t_draw.h"
#include "../../gui/n2t_theme.h"

typedef struct n2t_vt n2t_vt;
typedef int (*n2t_vt_cell_cb)(void *ctx, const n2t_cell *cell);
typedef void (*n2t_vt_reply_cb)(void *ctx, const uint8_t *bytes, size_t len);

enum n2t_vt_shape {
    N2T_VT_BAR, N2T_VT_BLOCK, N2T_VT_UNDERLINE, N2T_VT_HOLLOW
};

static inline uint32_t n2t_vt_ansi(const n2t_theme *theme, unsigned index)
{
    static const uint8_t ansi[] = {3, 8, 11, 10, 13, 14, 12, 6};
    return theme->base[ansi[index % 8]];
}

/* Zero-based coordinates. Operations return zero or negative errno.
 * Scrollback is in physical lines (page granularity), zero disables it.
 * An optional ANSI palette overrides the theme's colors.
 * Use one thread per instance, without callback reentry. */
n2t_vt *n2t_vt_create(uint16_t cols, uint16_t rows, uint32_t max_scrollback,
                      const uint32_t palette16[16], const n2t_theme *theme);
void n2t_vt_destroy(n2t_vt *vt);
void n2t_vt_set_theme(n2t_vt *vt, const n2t_theme *theme, const uint32_t palette[16]);
/* Forward these borrowed bytes to the PTY. Called synchronously during feed/resize. */
void n2t_vt_set_reply_cb(n2t_vt *vt, n2t_vt_reply_cb cb, void *ctx);
int n2t_vt_feed(n2t_vt *vt, const uint8_t *bytes, size_t len);
int n2t_vt_resize_pixels(n2t_vt *vt, uint16_t cols, uint16_t rows, uint16_t cw, uint16_t ch);
int n2t_vt_resize(n2t_vt *vt, uint16_t cols, uint16_t rows);
bool n2t_vt_focus_reporting(const n2t_vt *vt);
bool n2t_vt_take_sync_release(n2t_vt *vt);
bool n2t_vt_sync_output(const n2t_vt *vt);
bool n2t_vt_bracketed_paste(const n2t_vt *vt);

/* Protocol actions and modifiers, USB keyboard page usage IDs. Mouse buttons
 * 1/2/3 are left/middle/right, 4/5 wheel up/down, 0 for unbuttoned motion.
 * A suppressed event succeeds with length zero. */
int n2t_vt_encode_key(n2t_vt *vt, uint32_t hid_usage, uint32_t modifiers, uint8_t action,
                      const char *utf8, size_t utf8_len, uint8_t *out, size_t cap, size_t *out_len);
int n2t_vt_encode_mouse(n2t_vt *vt, uint16_t col, uint16_t row, uint32_t button, uint8_t action,
                        uint32_t modifiers, uint8_t *out, size_t cap, size_t *out_len);

/* The cell and its grapheme are borrowed during cb. Return zero to continue.
 * Snapshot and draw consume the same dirty rows only on success. */
int n2t_vt_snapshot_cells(n2t_vt *vt, bool full_redraw, n2t_vt_cell_cb cb, void *ctx);
int n2t_vt_cursor(const n2t_vt *vt, uint16_t *col, uint16_t *row, bool *visible, uint8_t *shape);
/* Borrowed until next mutation. Empty string when unset. */
const char *n2t_vt_title(const n2t_vt *vt);
const char *n2t_vt_cwd(const n2t_vt *vt);
n2t_activity n2t_vt_activity(const n2t_vt *vt);
void n2t_vt_acknowledge(n2t_vt *vt);
/* Take the latest decoded text write (Ghostty normalizes clipboard protocols).
 * Caller frees the returned bytes. NULL if none pending. */
uint8_t *n2t_vt_take_osc52_clipboard(n2t_vt *vt, size_t *len);
int n2t_vt_scroll_viewport(n2t_vt *vt, int delta_lines); /* negative scrolls up */
/* Return 1 if moved, 0 at the requested edge or negative errno. */
int n2t_vt_scroll_edge(n2t_vt *vt, bool bottom);
/* Copy the full word or logical line and clip inclusive highlight bounds to the viewport. */
int n2t_vt_select_at(n2t_vt *vt, uint16_t col, uint16_t row, bool line,
                     uint32_t *start, uint32_t *end, n2t_buf *out);
/* Last lines of the viewport, or the active screen including history (none on
 * alternate). Zero selects all. Older text is dropped to fit out->limit. */
int n2t_vt_capture(n2t_vt *vt, uint32_t lines, bool scrollback, n2t_buf *out);
/* Read one visible physical row, trimming trailing spaces. Length excludes
 * the trailing NUL. Returns -ENOBUFS and required length for a short buffer. */
int n2t_vt_read_line(n2t_vt *vt, uint16_t row, char *out, size_t cap, size_t *out_len);
/* Return 1 for a visible change, 0 if clean or negative errno.
 * The check leaves dirty rows available for drawing. */
int n2t_vt_draw_changed(n2t_vt *vt);
int n2t_vt_build_draw_list(n2t_vt *vt, n2t_draw_builder *builder, bool full_redraw,
                           uint32_t cell_w, uint32_t cell_h, uint32_t surface_w, uint32_t surface_h);
#endif
