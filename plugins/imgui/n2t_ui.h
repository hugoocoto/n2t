#ifndef N2T_UI_H
#define N2T_UI_H

#include <stdbool.h>
#include "n2t_grid.h"
#include "../../gui/n2t_theme.h"

typedef struct n2t_ui n2t_ui;
typedef struct {
    float x, y, w, h;
} n2t_ui_rect;
typedef struct {
    n2t_ui_rect space, bounds;
    float gap;
    bool row, clipped;
} n2t_ui_layout;

enum { N2T_UI_INPUT_CAP = 4096 };
typedef struct {
    float x, y;
    uint16_t begin, end;
} n2t_ui_input_span;

/* Caller-owned storage. Treat fields as private. No teardown required. */
struct n2t_ui {
    n2t_theme theme;
    float cw, ch;
    n2t_draw_builder *draw;
    n2t_ui_layout stack[32];
    size_t depth, overflow;
    int error;
    uint32_t focus, active;
    float x, y, press_x, press_y, release_x, release_y, wheel;
    bool inside, pressed, released, modal, in_modal, blocked;
    unsigned char input[N2T_UI_INPUT_CAP];
    size_t used, input_start, release_at;
    uint32_t input_focus;
    size_t span_count;
    n2t_ui_input_span spans[N2T_UI_INPUT_CAP]; /* At least one byte per span. */
    bool full;
};

/* Nonpositive dimensions select the terminal grid. NULL selects Gogh.
 * Feed events before begin. Primary clicks focus widgets.
 * IDs must be stable, unique and nonzero. Input retains one click and up to
 * 4096 bytes of ordered single-line text and editing keys per frame. */
void n2t_ui_init(n2t_ui *ui, const n2t_theme *theme, float cell_w, float cell_h);
void n2t_ui_feed_pointer(n2t_ui *ui, const n2t_pointer_event *ev);
void n2t_ui_feed_scroll(n2t_ui *ui, const n2t_scroll_event *ev);
void n2t_ui_feed_key(n2t_ui *ui, const n2t_key_event *ev);
void n2t_ui_feed_text(n2t_ui *ui, const n2t_text_input *ev);

/* Begin resets an initialized builder. End returns zero or negative errno.
 * Finish the builder only on success. */
void n2t_ui_begin(n2t_ui *ui, n2t_draw_builder *builder, uint32_t width, uint32_t height);
int n2t_ui_end(n2t_ui *ui);

/* Pixel units. Root and panels flow vertically. Rows size controls to their
 * labels. Zero extent takes remaining space. Panels use surface coordinates.
 * Emit a single modal last at root. It blocks background input starting
 * with the next frame, through the frame where it disappears. */
void n2t_ui_begin_row(n2t_ui *ui, float height, float padding, float gap);
void n2t_ui_end_row(n2t_ui *ui);
void n2t_ui_begin_column(n2t_ui *ui, float width, float padding, float gap);
void n2t_ui_end_column(n2t_ui *ui);
void n2t_ui_begin_panel(n2t_ui *ui, const char *title, float x, float y, float w, float h);
void n2t_ui_end_panel(n2t_ui *ui);
void n2t_ui_begin_modal(n2t_ui *ui, const char *title, float w, float h);
void n2t_ui_end_modal(n2t_ui *ui);

typedef enum {
    N2T_CONFIRM_NONE = 0,
    N2T_CONFIRM_NO = 1,
    N2T_CONFIRM_YES = 2,
    N2T_CONFIRM_CHANGED = 3,
} n2t_confirm_result;

n2t_confirm_result n2t_ui_confirm_key(uint32_t hid_usage, uint32_t modifiers, bool *yes);
/* Separate question lines with newlines. Only arm confirmation when ui->modal is true. */
n2t_confirm_result n2t_ui_confirm_modal(n2t_ui *ui, const char *title, const char *question,
                                        bool yes);

void n2t_ui_label(n2t_ui *ui, const char *text, uint32_t color);
bool n2t_ui_button(n2t_ui *ui, uint32_t id, const char *label);
bool n2t_ui_checkbox(n2t_ui *ui, uint32_t id, const char *label, bool *checked);
/* NUL-terminated UTF-8 buffer, edited at the end. 0 unchanged, 1 edited,
 * 2 submitted (including any edits in the same frame). */
int n2t_ui_text_input(n2t_ui *ui, uint32_t id, char *buf, size_t cap, const char *placeholder);
/* Selection is zero-based or -1. Scroll offset is in pixels. */
bool n2t_ui_scroll_list(n2t_ui *ui, uint32_t id, const char *const *items, size_t count,
                        int *selected, float *scroll_y, float height);
void n2t_ui_sparkline(n2t_ui *ui, const float *values, size_t count, float min_v, float max_v,
                      float height, uint32_t color);
void n2t_ui_progress_bar(n2t_ui *ui, float fraction, const char *label, uint32_t color);

#endif
