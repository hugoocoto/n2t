#include "files_core.h"
#include "n2t_keys.h"
#include "n2t_grid.h"
#include "n2t_utf8.h"
#include "../../gui/n2t_theme.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

enum { PREVIEW_W = 512, PREVIEW_H = 384 };
enum { RASTER_TILE_OVERHEAD = 26, RGBA_BYTES = 4 };

typedef enum { OTHER, DIRECTORY, REGULAR } entry_kind;

typedef struct {
    char *key;
    char *name, *label; /* Raw relative path and sanitized copy share one allocation. */
    entry_kind kind;
    unsigned depth;
    bool expanded;
} entry;

typedef struct {
    DIR *dir;
    char *path, *label;
    entry *entries, **rows;
    size_t count, capacity;
    n2t_picker *picker, *search;
} listing;

struct n2t_files {
    listing list;
    n2t_grid grid;
    n2t_theme theme;
    uint32_t width, height, list_width;
    int navigation_error, preview_error;
    size_t error_selection;
    const entry *preview_entry;
    bool raster;
    char *text;
    n2t_image_rgba image;
    n2t_image_view view;
};

/* Keep filesystem bytes for lookups and substitute invalid display bytes. */
static void sanitize(char *label, bool multiline)
{
    for (unsigned char *p = (unsigned char *)label; *p;) {
        unsigned c = *p;
        if (c < 0x80) {
            if (multiline && (c == '\t' || c == '\r'))
                *p = ' ';
            else if ((c < 32 && !(multiline && c == '\n')) || c == 127)
                *p = '?';
            ++p;
            continue;
        }
        utf8proc_int32_t cp;
        int n = utf8proc_iterate(p, -1, &cp);
        if (n < 0) *p++ = '?';
        else p += n;
    }
}

static char *display_name(const char *name)
{
    char *label = strdup(name);
    if (label)
        sanitize(label, false);
    return label;
}

static void listing_free(listing *list)
{
    n2t_picker_destroy(list->picker);
    n2t_picker_destroy(list->search);
    for (size_t i = 0; i < list->count; ++i) {
        free(list->entries[i].key);
        free(list->entries[i].name);
    }
    free(list->rows);
    free(list->entries);
    free(list->path);
    free(list->label);
    if (list->dir)
        closedir(list->dir);
}

static entry_kind kind_at(DIR *dir, const struct dirent *item)
{
    switch (item->d_type) {
    case DT_DIR:
        return DIRECTORY;
    case DT_REG:
        return REGULAR;
    case DT_LNK:
    case DT_UNKNOWN: {
        struct stat st;
        if (fstatat(dirfd(dir), item->d_name, &st, 0) == 0) {
            if (S_ISDIR(st.st_mode))
                return DIRECTORY;
            if (S_ISREG(st.st_mode))
                return REGULAR;
        }
        break;
    }
    }
    return OTHER;
}

static int read_entries(listing *list, const entry *parent, size_t limit)
{
    while (list->count < limit) {
        errno = 0;
        struct dirent *item = readdir(list->dir);
        if (!item)
            return -errno;
        if (!strcmp(item->d_name, ".") || !strcmp(item->d_name, ".."))
            continue;
        if (list->count == list->capacity) {
            size_t cap = list->capacity ? list->capacity * 2 : 64;
            if (cap <= list->capacity || cap > SIZE_MAX / sizeof(entry))
                return -ENOMEM;
            entry *entries = realloc(list->entries, cap * sizeof *entries);
            if (!entries)
                return -ENOMEM;
            list->entries = entries;
            list->capacity = cap;
        }
        size_t prefix = parent ? strlen(parent->name) + 1 : 0;
        size_t len = prefix + strlen(item->d_name) + 1;
        char *name = malloc(2 * len);
        if (!name)
            return -ENOMEM;
        snprintf(name, len, "%s%s%s", parent ? parent->name : "", parent ? "/" : "",
                 item->d_name);
        char *label = memcpy(name + len, name, len);
        sanitize(label, false);
        list->entries[list->count++] = (entry){
            NULL, name, label, kind_at(list->dir, item), parent ? parent->depth + 1 : 0, false};
    }
    return 0;
}

static int compare_entries(const void *a, const void *b)
{
    const entry *x = a, *y = b;
    if ((x->kind == DIRECTORY) != (y->kind == DIRECTORY))
        return x->kind == DIRECTORY ? -1 : 1;
    return strcmp(x->name, y->name);
}

static const char *basename_of(const entry *item)
{
    const char *slash = strrchr(item->label, '/');
    return slash ? slash + 1 : item->label;
}

static int build_rows(listing *list, const char *query)
{
    n2t_picker *picker = n2t_picker_create("Files");
    entry **rows = calloc(list->count, sizeof *rows);
    if (!picker || (list->count && !rows)) {
        n2t_picker_destroy(picker);
        free(rows);
        return -ENOMEM;
    }
    for (size_t i = 0; i < list->count; ++i) {
        entry *item = &list->entries[i];
        const char *label = basename_of(item);
        if (*query) {
            if (!item->key) item->key = n2t_utf8_search_key(label);
            if (!item->key) {
                n2t_picker_destroy(picker);
                free(rows);
                return -ENOMEM;
            }
            if (!n2t_utf8_subsequence(item->key, query)) continue;
        }
        rows[n2t_picker_count(picker)] = item;
        int rc = n2t_picker_add(picker, label, item->kind == DIRECTORY ? "/" : NULL);
        if (rc) {
            n2t_picker_destroy(picker);
            free(rows);
            return rc;
        }
    }
    n2t_picker_destroy(list->picker);
    free(list->rows);
    list->rows = rows;
    list->picker = picker;
    return 0;
}

static int update_rows(listing *list)
{
    const char *query = n2t_picker_query(list->search);
    if (!*query)
        return build_rows(list, query);

    char *key = n2t_utf8_search_key(query);
    if (!key) return -ENOMEM;
    int rc = build_rows(list, key);
    free(key);
    return rc;
}

static int listing_load(listing *list, const char *path)
{
    list->path = realpath(path, NULL);
    if (!list->path)
        return -errno;
    list->dir = opendir(list->path);
    if (!list->dir)
        return -errno;
    list->label = display_name(list->path);
    list->search = n2t_picker_create("Find");
    if (!list->label || !list->search)
        return -ENOMEM;
    int rc = read_entries(list, NULL, SIZE_MAX);
    if (rc)
        return rc;
    if (list->count > 1)
        qsort(list->entries, list->count, sizeof *list->entries, compare_entries);
    return update_rows(list);
}

static void clear_preview(n2t_files *files)
{
    n2t_image_free(&files->view.frame);
    n2t_image_free(&files->image);
    files->view = (n2t_image_view){0};
    free(files->text);
    files->text = NULL;
    files->preview_entry = NULL;
    files->preview_error = 0;
}

void n2t_files_resize(n2t_files *files, uint32_t width, uint32_t height)
{
    if (width != files->width || height != files->height)
        files->view.valid = false;
    files->width = width;
    files->height = height;
    n2t_grid grid = files->grid;
    int cols = n2t_grid_cols(grid, width);
    files->list_width = cols >= 24 && height > 2u * grid.ch
                      ? (uint32_t)n2t_grid_x(grid, cols / 2) : width;
    n2t_picker_resize(files->list.search, files->list_width, grid.ch, grid.cw, grid.ch);
    n2t_picker_resize(files->list.picker, files->list_width, height, grid.cw, grid.ch);
}

n2t_files *n2t_files_create(const char *path)
{
    n2t_files *files = calloc(1, sizeof *files);
    if (!files)
        return NULL;
    int rc = listing_load(&files->list, path ? path : ".");
    if (rc) {
        n2t_files_destroy(files);
        errno = -rc;
        return NULL;
    }
    files->grid = n2t_grid_env();
    files->theme = n2t_theme_env();
    n2t_files_resize(files, 1000, 560);
    return files;
}

void n2t_files_destroy(n2t_files *files)
{
    if (files) {
        clear_preview(files);
        listing_free(&files->list);
        free(files);
    }
}

const char *n2t_files_path(const n2t_files *files)
{
    return files->list.path;
}

n2t_picker *n2t_files_picker(n2t_files *files)
{
    /* Pointer and scroll input can move the picker directly between frames. */
    n2t_picker *picker = files->list.picker;
    if (files->navigation_error && files->error_selection != n2t_picker_selection(picker))
        files->navigation_error = 0;
    return picker;
}

static void navigation_result(n2t_files *files, int rc)
{
    files->navigation_error = rc;
    if (rc)
        files->error_selection = n2t_picker_selection(files->list.picker);
}

static n2t_picker_action navigate(n2t_files *files, const char *name)
{
    listing next = {0};
    int rc;
    if (name) {
        const char *base = files->list.path;
        size_t len = strlen(base) + strlen(name) + 2;
        char *path = malloc(len);
        if (!path) {
            navigation_result(files, -ENOMEM);
            return N2T_PICKER_REDRAW;
        }
        snprintf(path, len, "%s%s%s", base, strcmp(base, "/") ? "/" : "", name);
        rc = listing_load(&next, path);
        free(path);
    } else {
        rc = listing_load(&next, files->list.path);
    }
    navigation_result(files, rc);
    if (rc) {
        listing_free(&next);
        return N2T_PICKER_REDRAW;
    }
    clear_preview(files);
    listing_free(&files->list);
    files->list = next;
    n2t_files_resize(files, files->width, files->height);
    return N2T_PICKER_REDRAW;
}

const char *n2t_files_query(const n2t_files *files)
{
    return n2t_picker_query(files->list.search);
}

static const entry *selected(const n2t_files *files)
{
    const n2t_picker_match *row = n2t_picker_selected(files->list.picker);
    return row ? files->list.rows[row->index] : NULL;
}

static n2t_picker_action refilter(n2t_files *files)
{
    navigation_result(files, update_rows(&files->list));
    n2t_files_resize(files, files->width, files->height);
    return N2T_PICKER_REDRAW;
}

static int read_children(listing *children, const listing *list, const entry *parent,
                         size_t limit)
{
    int fd = openat(dirfd(list->dir), parent->name, O_DIRECTORY | O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return -errno;
    children->dir = fdopendir(fd);
    if (!children->dir) {
        int rc = -errno;
        close(fd);
        return rc;
    }
    int rc = read_entries(children, parent, limit);
    if (!rc && children->count > 1)
        qsort(children->entries, children->count, sizeof(entry), compare_entries);
    return rc;
}

static void select_row(listing *list, size_t rank)
{
    float delta = (float)n2t_picker_selection(list->picker) - (float)rank;
    n2t_picker_handle_scroll(list->picker, &(n2t_scroll_event){.dy = delta});
}

/* Entries are in preorder. Replace only the selected directory's descendants. */
static int toggle(n2t_files *files, const entry *item)
{
    listing *list = &files->list, children = {0};
    size_t pos = item - list->entries, end = pos + 1;
    while (end < list->count && list->entries[end].depth > item->depth)
        ++end;
    int rc = item->expanded ? 0 : read_children(&children, list, item, SIZE_MAX);
    if (rc)
        goto done;
    listing next = {.dir = list->dir, .path = list->path, .label = list->label,
                    .search = list->search, .count = pos + 1 + children.count + (list->count - end)};
    next.entries = calloc(next.count, sizeof(entry));
    if (!next.entries) {
        rc = -ENOMEM;
        goto done;
    }
    memcpy(next.entries, list->entries, (pos + 1) * sizeof(entry));
    next.entries[pos].expanded = !item->expanded;
    if (children.count)
        memcpy(next.entries + pos + 1, children.entries, children.count * sizeof(entry));
    memcpy(next.entries + pos + 1 + children.count, list->entries + end,
           (list->count - end) * sizeof(entry));
    rc = update_rows(&next);
    if (rc) {
        free(next.entries);
        goto done;
    }
    clear_preview(files);
    children.count = 0;
    for (size_t i = pos + 1; i < end; ++i) {
        free(list->entries[i].key);
        free(list->entries[i].name);
    }
    free(list->rows);
    free(list->entries);
    n2t_picker_destroy(list->picker);
    *list = next;
    n2t_files_resize(files, files->width, files->height);
    select_row(list, pos);
done:
    listing_free(&children);
    return rc;
}

static n2t_picker_action tree_key(n2t_files *files, bool right)
{
    listing *list = &files->list;
    const entry *item = selected(files);
    if (!item)
        return N2T_PICKER_NONE;
    if (item->kind == DIRECTORY && right != item->expanded)
        navigation_result(files, toggle(files, item));
    else if (right && item->expanded && item + 1 < list->entries + list->count &&
             item[1].depth > item->depth)
        select_row(list, item - list->entries + 1);
    else if (!right && item->depth) {
        const entry *parent = item - 1;
        while (parent->depth >= item->depth)
            --parent;
        select_row(list, parent - list->entries);
    } else
        return N2T_PICKER_NONE;
    return N2T_PICKER_REDRAW;
}

n2t_picker_action n2t_files_handle_text(n2t_files *files, n2t_string text)
{
    n2t_picker *search = files->list.search;
    if (!n2t_picker_searching(search)) {
        n2t_command action = text.data && text.len == 1 ? n2t_lookup(files_keys, *text.data) : KEY_NONE;
        if (action == CMD_LEFT || action == CMD_RIGHT)
            return tree_key(files, action == CMD_RIGHT);
        if (text.data && text.len == 1 && n2t_lookup(navigation_keys, *text.data) == CMD_SEARCH)
            return n2t_picker_handle_text(search, text);
        return n2t_picker_handle_text(files->list.picker, text);
    }
    return n2t_picker_handle_text(search, text) ? refilter(files) : N2T_PICKER_NONE;
}

n2t_picker_action n2t_files_activate(n2t_files *files)
{
    const entry *item = selected(files);
    return item && item->kind == DIRECTORY ? navigate(files, item->name) : N2T_PICKER_NONE;
}

n2t_picker_action n2t_files_handle_key(n2t_files *files, const n2t_key_event *key)
{
    enum { RIGHT = 79, LEFT = 80, UP = 82 };
    n2t_command command = n2t_lookup(files_keys, key->hid_usage);
    n2t_picker *picker = n2t_files_picker(files);
    bool searching = n2t_picker_searching(files->list.search);
    bool alt_up = key->hid_usage == UP && (key->modifiers & N2T_MODIFIER_ALT);
    if (alt_up && key->action == N2T_KEY_ACTION_REPEAT)
        return N2T_PICKER_NONE;
    if (key->action == N2T_KEY_ACTION_PRESS) {
        if (!searching && (key->hid_usage == RIGHT || key->hid_usage == LEFT))
            return tree_key(files, key->hid_usage == RIGHT);
        if (alt_up || (command == CMD_PARENT && key->hid_usage != UP && !searching))
            return strcmp(files->list.path, "/") ? navigate(files, "..") : N2T_PICKER_NONE;
        if (command == CMD_RELOAD && (key->modifiers & N2T_MODIFIER_CTRL))
            return navigate(files, NULL);
    }
    if (searching) {
        size_t len = strlen(n2t_files_query(files));
        n2t_picker_action edit = n2t_picker_handle_key(files->list.search, key);
        if (strlen(n2t_files_query(files)) != len)
            return refilter(files);
        if (edit)
            return edit;
    }
    n2t_picker_action action = n2t_picker_handle_key(picker, key);
    if (key->action == N2T_KEY_ACTION_REPEAT &&
        (action == N2T_PICKER_ACCEPT || action == N2T_PICKER_ACCEPT_ALT))
        return N2T_PICKER_NONE;
    return action;
}

enum { PREVIEW_BYTES = 8192 };

static int preview_directory(n2t_files *files, const entry *item)
{
    listing children = {0};
    int rc = read_children(&children, &files->list, item, 128);
    if (!rc) {
        char buf[PREVIEW_BYTES] = {0};
        size_t used = 0;
        for (size_t i = 0; i < children.count; ++i) {
            const entry *child = &children.entries[i];
            const char *name = basename_of(child);
            size_t len = strlen(name);
            if (used + len + 2 > sizeof buf)
                break;
            memcpy(buf + used, name, len);
            used += len;
            buf[used++] = '\n';
        }
        files->text = strdup(used ? buf : "Empty directory");
        if (!files->text)
            rc = -ENOMEM;
    }
    listing_free(&children);
    return rc;
}

static int load_preview(n2t_files *files, const entry *item)
{
    /* Verify an opened file so a directory entry replaced with a FIFO
     * cannot stall input or be passed to the image decoder. */
    int fd = openat(dirfd(files->list.dir), item->name, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (fd < 0)
        return -errno;
    FILE *stream = NULL;
    struct stat st;
    int rc;
    if (fstat(fd, &st) < 0) {
        rc = -errno;
    } else if (!S_ISREG(st.st_mode)) {
        rc = -EINVAL;
    } else if (files->raster && !(stream = fdopen(fd, "rb"))) {
        rc = -errno;
    } else {
        rc = stream ? n2t_image_decode(stream, &files->image) : -EINVAL;
        if (rc == -EINVAL) {
            char buf[PREVIEW_BYTES + 1];
            ssize_t len = pread(fd, buf, PREVIEW_BYTES, 0);
            if (len < 0)
                rc = -errno;
            else if (!memchr(buf, 0, len)) {
                buf[len] = 0;
                sanitize(buf, true);
                files->text = strdup(len ? buf : "Empty file");
                rc = files->text ? 0 : -ENOMEM;
            }
        }
    }
    if (stream)
        fclose(stream);
    else
        close(fd);
    return rc;
}

#define TRY(call)                         \
    do {                                 \
        int rc = (call);                 \
        if (rc < 0)                      \
            return rc;                   \
    } while (0)

typedef struct {
    n2t_image_emit emit;
    void *ctx;
    uint32_t x, y, max_pixels;
} preview_target;

static int preview_tile(void *ctx, const n2t_raster_tile *tile)
{
    preview_target *target = ctx;
    const uint8_t *pixels = tile->pixels.data;
    /* image_core emits tightly packed RGBA8. Keep whole rows when they fit
     * and split horizontally when even one row is too large. */
    for (uint32_t offset = 0; offset < tile->w * tile->h;) {
        uint32_t x = offset % tile->w, y = offset / tile->w;
        uint32_t w = tile->w - x;
        if (w > target->max_pixels)
            w = target->max_pixels;
        uint32_t h = w == tile->w ? target->max_pixels / w : 1;
        if (h > tile->h - y)
            h = tile->h - y;
        n2t_raster_tile chunk = {
            tile->x + target->x + x, tile->y + target->y + y,
            w, h, tile->format, RGBA_BYTES * w,
            {pixels + RGBA_BYTES * offset, RGBA_BYTES * w * h},
        };
        int rc = target->emit(target->ctx, &chunk);
        if (rc)
            return rc;
        offset += w * h;
    }
    return 0;
}

static int draw_tree(n2t_files *files, n2t_draw_builder *draw)
{
    listing *list = &files->list;
    n2t_picker *picker = n2t_files_picker(files);
    uint32_t cw = files->grid.cw, ch = files->grid.ch, w = files->list_width;
    TRY(n2t_picker_render(list->search, draw));
    if (w < cw || files->height < ch)
        return 0;
    /* The editor owns the prompt, the tree owns the match count. */
    if (w / cw > 8) {
        char count[32];
        snprintf(count, sizeof count, "%zu", n2t_picker_count(picker));
        TRY(n2t_grid_fill(draw, w - 5 * cw, 0, 5 * cw, ch, files->theme.status_bg));
        TRY(n2t_grid_text(draw, w - 4 * cw, 0, count, files->theme.base[4]));
    }
    bool searching = *n2t_files_query(files);
    size_t offset = n2t_picker_offset(picker);
    for (size_t r = 0; r + 1 < files->height / ch; ++r) {
        const n2t_picker_match *row = n2t_picker_at(picker, offset + r);
        if (!row)
            break;
        const entry *item = list->rows[row->index];
        uint32_t y = (r + 1) * ch;
        bool active = offset + r == n2t_picker_selection(picker);
        if (active) {
            TRY(n2t_grid_fill(draw, 0, y, w, ch, files->theme.status_bg));
            TRY(n2t_grid_fill(draw, 0, y, 3, ch, files->theme.base[10]));
        }
        unsigned indent = searching ? 0 : 2 * item->depth;
        if (indent > w / cw / 2)
            indent = w / cw / 2;
        uint32_t x = (1 + indent) * cw;
        if (item->kind == DIRECTORY)
            TRY(n2t_grid_text(draw, x, y, item->expanded ? "-" : "+", files->theme.accent));
        TRY(n2t_grid_text(draw, x + 2 * cw, y, searching ? item->label : row->label,
                          active ? files->theme.base[10] :
                          item->kind == DIRECTORY ? files->theme.accent : files->theme.fg));
    }
    return 0;
}

int n2t_files_render(n2t_files *files, n2t_draw_builder *draw, uint32_t raster_payload_limit,
                     n2t_image_emit emit, void *ctx)
{
    uint32_t x = files->list_width, w = files->width - x, h = files->height;
    if (!files->width || !h)
        return 0;

    TRY(n2t_draw_builder_clip_push(draw, &(n2t_draw_clip_push){0, 0, x, h}));
    TRY(draw_tree(files, draw));
    TRY(n2t_draw_builder_clip_pop(draw, &(n2t_draw_clip_pop){0}));

    if (!w)
        return 0;
    uint32_t max_pixels = raster_payload_limit > RASTER_TILE_OVERHEAD
                        ? (raster_payload_limit - RASTER_TILE_OVERHEAD) / RGBA_BYTES : 0;
    const entry *item = selected(files);
    bool raster = max_pixels && emit;
    if (item != files->preview_entry || files->raster != raster) {
        clear_preview(files);
        files->preview_entry = item;
        files->raster = raster;
        if (item && item->kind == DIRECTORY)
            files->preview_error = preview_directory(files, item);
        else if (item && item->kind == REGULAR)
            files->preview_error = load_preview(files, item);
    }

    uint32_t ch = files->grid.ch;
    uint32_t top = 2 * ch, pw = 0, ph = 0;
    const char *status = *n2t_files_query(files) ? "No matches" : "Empty directory";
    char detail[96];
    if (item) {
        if (files->text)
            status = item->kind == DIRECTORY ? "Directory" : "Text";
        else if (files->image.pixels) {
            pw = w - 1 < PREVIEW_W ? w - 1 : PREVIEW_W;
            ph = h - top < PREVIEW_H ? h - top : PREVIEW_H;
            snprintf(detail, sizeof detail, "%u × %u", files->image.width, files->image.height);
            status = detail;
        } else if (files->preview_error && files->preview_error != -EINVAL) {
            status = strerror(-files->preview_error);
        } else {
            status = "No image preview";
        }
    }
    if (files->navigation_error)
        status = strerror(-files->navigation_error);

    /* The raster layer is drawn first. Cover any retained tiles outside the
     * current preview, including when a file has no image. */
    TRY(n2t_grid_fill(draw, x, 0, w, ch, files->theme.status_bg));
    TRY(n2t_grid_fill(draw, x, ch, w, ch, files->theme.bg));
    if (w - 1 > pw)
        TRY(n2t_grid_fill(draw, x + 1 + pw, top, w - 1 - pw, h - top, files->theme.bg));
    if (pw && h - top > ph)
        TRY(n2t_grid_fill(draw, x + 1, top + ph, pw, h - top - ph, files->theme.bg));
    TRY(n2t_grid_fill(draw, x, ch, 1, h - ch, files->theme.border));
    TRY(n2t_draw_builder_clip_push(draw, &(n2t_draw_clip_push){x, 0, w, h}));
    const char *title = item && item->depth ? item->label : files->list.label;
    TRY(n2t_grid_text(draw, x + files->grid.cw, 0, title, files->theme.status_fg));
    TRY(n2t_grid_text(draw, x + files->grid.cw, ch, status, files->theme.fg));
    const char *line = files->text;
    for (uint32_t y = top; line && *line && y < h; y += ch) {
        size_t len = strcspn(line, "\n");
        size_t visible = n2t_utf8_fit(line, len, (int)(w / files->grid.cw) - 1);
        if (visible)
            TRY(n2t_grid_span(draw, x + files->grid.cw, y, line, visible, files->theme.base[6]));
        line += len + (line[len] != 0);
    }
    TRY(n2t_draw_builder_clip_pop(draw, &(n2t_draw_clip_pop){0}));
    if (pw && ph) {
        if (files->view.frame.width != pw || files->view.frame.height != ph)
            TRY(n2t_image_resize(&files->view, &files->image, pw, ph));
        if (!files->view.valid) {
            preview_target target = {emit, ctx, x + 1, top, max_pixels};
            TRY(n2t_image_render(&files->view, preview_tile, &target));
        }
    }
    return 0;
}
