#ifndef PICKER_UI_H
#define PICKER_UI_H
#include "picker_core.h"
#include "../../gui/n2t_origin.h"
#include "n2t_activity.h"
#include "n2t_grid.h"
#include <stdio.h>

#define PICKER_TREE ((n2t_picker_mode)(PICKER_OVERVIEW + 1))

typedef struct {
    int x, y, w, h;
} box_rect;
enum { KEY, LABEL, ALIASES, GROUP, PROGRAM, PROMPT, CHOOSER, COLUMNS };
enum { SEARCH, NAME, PATH };
enum { OVERVIEW_CARDS = 36 };
typedef struct {
    char *value[COLUMNS];
    bool app, matched;
    size_t match, group;
    char *caption;
    uint32_t session;
    uint8_t uuid[16];
    n2t_activity activity;
    bool persistent, pinned, spectator;
    char **options;
    size_t fields;
} row;

typedef struct {
    row *member;
    box_rect box, frame;
} card;

typedef struct {
    const char *type, *prompt;
    bool required;
    char text[4097];
    size_t cursor;
    box_rect box;
    size_t scroll;
} entry;

typedef struct {
    bool read_only;
    n2t_origin origin;
    card cards[OVERVIEW_CARDS];
    size_t card_count, *groups, group_count;
    const char *clicked_key;
    uint8_t clicked_uuid[16];
    n2t_draw_builder draw;
    int error;
    n2t_picker *core;
    row *rows, *current, *form, **matches;
    size_t hits;
    size_t count, capacity;
    const char *action, *message;
    const char *offline;
    bool overview, attention_only, tree, renaming, searching, running, folders, done;
    enum { CONFIRM_NONE, CONFIRM_STOP, CONFIRM_UNPIN } confirm;
    entry *inputs;
    int extra;
    char *schema;
    n2t_grid grid;
    uint64_t frame, guard_frame;
    bool changed, confirm_clipped;
    int focus, first, width, height;
    box_rect list;
} picker_ui;

row *picker_append(picker_ui *p, const char *values[COLUMNS]);
int picker_move_tab(picker_ui *p, const char *action);
int picker_index(picker_ui *p);
void picker_match(picker_ui *p);
void picker_rematch(picker_ui *p);
void picker_select(picker_ui *p, row *r);
int picker_init(picker_ui *p, FILE *input);
int picker_merge(picker_ui *p, FILE *input);
void picker_free(picker_ui *p);
int picker_layout(picker_ui *p, int cols, int rows);
box_rect picker_pixels(picker_ui *p, box_rect box);
void picker_key(picker_ui *p, n2t_key_event k);
void picker_text(picker_ui *p, n2t_string s);
struct n2t_ui;
void picker_confirm_pointer(picker_ui *p, struct n2t_ui *ui, const n2t_pointer_event *event,
                            uint64_t prompt_frame, uint64_t presented);
void picker_click(picker_ui *p, float x, float y, bool twice);
void picker_scroll(picker_ui *p, float dy);
#endif
