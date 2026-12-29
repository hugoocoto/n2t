#ifdef NDEBUG
#undef NDEBUG
#endif

#include "../plugins/files/files_core.h"
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <locale.h>
#include <png.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

enum {
    KEY_R = 21, KEY_U = 24, ENTER = 40, ESC = 41, BACKSPACE = 42, RIGHT = 79, LEFT = 80, DOWN = 81, UP = 82
};

static const char raw_dir[] = "z\n\xff";
static const uint8_t rgba[] = {17, 81, 163, 255};

static n2t_picker_action key(n2t_files *files, uint32_t usage, uint32_t mods)
{
    return n2t_files_handle_key(files, &(n2t_key_event){usage, mods, N2T_KEY_ACTION_PRESS});
}

static void filter(n2t_files *files, const char *query)
{
    if (*n2t_files_query(files))
        assert(key(files, KEY_U, N2T_MODIFIER_CTRL) == N2T_PICKER_REDRAW);
    else
        assert(n2t_files_handle_text(files, (n2t_string){"/", 1}) == N2T_PICKER_REDRAW);
    assert(n2t_files_handle_text(files, (n2t_string){query, strlen(query)}) == N2T_PICKER_REDRAW);
}

static void expect_selected(n2t_files *files, const char *name)
{
    const n2t_picker_match *match = n2t_picker_selected(n2t_files_picker(files));
    assert(match && !strcmp(match->label, name));
}

static void expect_path(n2t_files *files, const char *path)
{
    char *canonical = realpath(path, NULL);
    assert(canonical && !strcmp(n2t_files_path(files), canonical));
    free(canonical);
}

typedef struct {
    int32_t x;
    uint32_t width;
    unsigned seen;
    bool center;
    int error;
} preview;

static int capture(void *ctx, const n2t_raster_tile *tile)
{
    preview *p = ctx;
    assert(tile->x >= p->x);
    uint32_t x = (uint32_t)(tile->x - p->x);
    assert(x < p->width);
    uint32_t remaining = p->width - x;
    assert(x % 64 == 0 && tile->y == 40 && tile->h == 64);
    assert(tile->w == (remaining < 64 ? remaining : 64));
    assert(tile->format == N2T_PIXEL_FORMAT_RGBA8 && tile->stride == 4 * tile->w);
    assert(tile->pixels.len == tile->stride * tile->h);
    unsigned bit = 1u << (x / 64);
    assert(!(p->seen & bit));
    p->seen |= bit;
    uint32_t center = p->width / 2;
    if (center >= x && center - x < tile->w) {
        const uint8_t *pixels = tile->pixels.data;
        assert(!memcmp(pixels + 32 * tile->stride + 4 * (center - x), rgba, sizeof rgba));
        p->center = true;
    }
    return p->error;
}

static void render_frame(n2t_files *files, uint32_t width, const char *status, const char *line,
                         bool expect_cover, uint32_t limit, n2t_image_emit emit, void *ctx)
{
    n2t_draw_builder draw;
    n2t_bytes bytes;
    n2t_draw_iter iter;
    n2t_draw_command cmd;
    assert(!n2t_draw_builder_init(&draw));
    assert(!n2t_files_render(files, &draw, limit, emit, ctx));
    assert(!n2t_draw_builder_finish(&draw, &bytes));
    assert(!n2t_draw_iter_init(&iter, bytes.data, bytes.len));
    uint32_t split = width / 20 * 10;
    bool found = false, found_line = false, covered = false;
    int rc;
    while ((rc = n2t_draw_iter_next(&iter, &cmd)) == 1) {
        if (cmd.header.opcode == N2T_DRAW_TEXT_RUN) {
            n2t_draw_text_run t = cmd.body.text_run;
            if (t.x == split + 10 && t.y == 20) {
                assert(!t.font_id && !t.size);
                assert(status && t.text.len == strlen(status));
                assert(!memcmp(t.text.data, status, t.text.len));
                found = true;
            } else if (line && t.x > split && t.y == 40) {
                assert(!found_line && t.text.len == strlen(line));
                assert(!memcmp(t.text.data, line, t.text.len));
                found_line = true;
            }
        } else if (cmd.header.opcode == N2T_DRAW_FILL_RECT) {
            n2t_draw_fill_rect r = cmd.body.fill_rect;
            covered |= r.x == (int32_t)(split + 1) && r.y == 40 &&
                       r.w == width - split - 1 && r.h == 64;
        }
    }
    assert(!rc && !iter.remaining);
    assert(!line || found_line);
    assert(found == (status != NULL) && covered == expect_cover);
    n2t_draw_builder_free(&draw);
}

static void render(n2t_files *files, uint32_t width, const char *status, preview *p,
                   bool expect_cover)
{
    render_frame(files, width, status, NULL, expect_cover, N2T_MAX_PAYLOAD_LEN,
                 p ? capture : NULL, p);
}

static void test_tree(void)
{
    assert(!mkdir("folder/sub", 0700));
    FILE *file = fopen("folder/sub/ReadMe.TXT", "wb");
    assert(file && fputs("welcome\n", file) >= 0 && !fclose(file));
    file = fopen("folder/sub/notes.txt", "wb");
    assert(file && fputs("nested\n", file) >= 0 && !fclose(file));

    n2t_files *files = n2t_files_create(".");
    assert(files);
    n2t_files_resize(files, 260, 104);
    expect_selected(files, "folder");
    render_frame(files, 260, "Directory", "sub", true, 0, NULL, NULL);
    assert(key(files, RIGHT, 0) == N2T_PICKER_REDRAW);
    expect_selected(files, "folder");
    assert(n2t_picker_count(n2t_files_picker(files)) == 6);
    assert(key(files, RIGHT, 0) == N2T_PICKER_REDRAW);
    expect_selected(files, "sub");
    assert(key(files, RIGHT, 0) == N2T_PICKER_REDRAW);
    assert(n2t_picker_count(n2t_files_picker(files)) == 8);
    assert(key(files, RIGHT, 0) == N2T_PICKER_REDRAW);
    expect_selected(files, "ReadMe.TXT");
    assert(n2t_files_handle_text(files, (n2t_string){"j", 1}) == N2T_PICKER_REDRAW);
    expect_selected(files, "notes.txt");
    assert(n2t_files_handle_text(files, (n2t_string){"k", 1}) == N2T_PICKER_REDRAW);
    expect_selected(files, "ReadMe.TXT");
    render_frame(files, 260, "Text", "welcome", true, 0, NULL, NULL);
    assert(key(files, DOWN, 0) == N2T_PICKER_REDRAW);
    expect_selected(files, "notes.txt");
    render_frame(files, 260, "Text", "nested", true, 0, NULL, NULL);
    expect_path(files, ".");

    assert(key(files, LEFT, 0) == N2T_PICKER_REDRAW);
    expect_selected(files, "sub");
    assert(key(files, LEFT, 0) == N2T_PICKER_REDRAW);
    expect_selected(files, "sub");
    assert(n2t_picker_count(n2t_files_picker(files)) == 6);
    assert(key(files, LEFT, 0) == N2T_PICKER_REDRAW);
    expect_selected(files, "folder");
    assert(key(files, LEFT, 0) == N2T_PICKER_REDRAW);
    assert(n2t_picker_count(n2t_files_picker(files)) == 5);
    expect_path(files, ".");

    assert(n2t_files_handle_text(files, (n2t_string){"x", 1}) == N2T_PICKER_NONE);
    filter(files, "j");
    assert(n2t_files_handle_text(files, (n2t_string){"k", 1}) == N2T_PICKER_REDRAW);
    assert(!strcmp(n2t_files_query(files), "jk"));
    assert(key(files, ESC, 0) == N2T_PICKER_REDRAW);
    filter(files, "rDmt");
    assert(!n2t_picker_count(n2t_files_picker(files)));
    assert(key(files, KEY_U, N2T_MODIFIER_CTRL) == N2T_PICKER_REDRAW);
    assert(n2t_files_handle_text(files, (n2t_string){"l", 1}) == N2T_PICKER_REDRAW);
    assert(!strcmp(n2t_files_query(files), "l"));
    assert(key(files, ESC, 0) == N2T_PICKER_REDRAW);
    assert(key(files, RIGHT, 0) == N2T_PICKER_REDRAW);
    assert(key(files, RIGHT, 0) == N2T_PICKER_REDRAW);
    assert(key(files, RIGHT, 0) == N2T_PICKER_REDRAW);
    filter(files, "rDmt");
    assert(n2t_picker_count(n2t_files_picker(files)) == 1);
    expect_selected(files, "ReadMe.TXT");
    render_frame(files, 260, "Text", "welcome", true, 0, NULL, NULL);
    filter(files, "subn");
    assert(!n2t_picker_count(n2t_files_picker(files)));
    filter(files, "NtS");
    assert(n2t_picker_count(n2t_files_picker(files)) == 2);
    expect_selected(files, "notes.txt");
    render_frame(files, 260, "Text", "nested", true, 0, NULL, NULL);
    assert(key(files, DOWN, 0) == N2T_PICKER_REDRAW);
    expect_selected(files, "notes.txt");
    render_frame(files, 260, "Text", "plain text", true, 0, NULL, NULL);
    n2t_files_destroy(files);
    assert(!unlink("folder/sub/ReadMe.TXT") && !unlink("folder/sub/notes.txt"));
    assert(!rmdir("folder/sub"));
}

static void test_utf8_filter(void)
{
    assert(setlocale(LC_CTYPE, "C.UTF-8"));
    assert(!mkdir("à©", 0700) && !mkdir("É", 0700));
    n2t_files *files = n2t_files_create(".");
    assert(files);
    // The bytes of é occur across two different characters in à©.
    filter(files, "é");
    assert(n2t_picker_count(n2t_files_picker(files)) == 1);
    expect_selected(files, "É");
    filter(files, "e\xcc\x81");
    expect_selected(files, "É");
    n2t_files_destroy(files);
    assert(!rmdir("à©") && !rmdir("É"));
}

static void test_navigation(void)
{
    assert(!n2t_files_create("missing") && errno == ENOENT);
    assert(!n2t_files_create("notes.txt") && errno == ENOTDIR);
    n2t_files *files = n2t_files_create(NULL);
    assert(files);
    expect_path(files, ".");
    n2t_files_resize(files, 249, 104);
    const char *labels[] = {"folder", "z??", ".hidden", "cover.png", "notes.txt"};
    n2t_picker *picker = n2t_files_picker(files);
    assert(n2t_picker_count(picker) == sizeof labels / sizeof labels[0]);
    for (size_t i = 0; i < sizeof labels / sizeof labels[0]; ++i) {
        const n2t_picker_match *match = n2t_picker_at(picker, i);
        assert(match && !strcmp(match->label, labels[i]));
        assert(i < 2 ? match->subtitle && !strcmp(match->subtitle, "/") : !match->subtitle);
    }

    expect_selected(files, "folder");
    render(files, 249, "Directory", NULL, true);
    assert(key(files, DOWN, 0) == N2T_PICKER_REDRAW);
    expect_selected(files, "z??");
    assert(n2t_files_handle_key(files, &(n2t_key_event){ENTER, 0, N2T_KEY_ACTION_REPEAT}) ==
           N2T_PICKER_NONE);
    assert(key(files, ENTER, 0) == N2T_PICKER_ACCEPT);
    assert(n2t_files_activate(files) == N2T_PICKER_REDRAW);
    expect_path(files, raw_dir);
    render(files, 249, "Empty directory", NULL, true);
    filter(files, "x");
    assert(key(files, BACKSPACE, 0) == N2T_PICKER_REDRAW);
    assert(!*n2t_files_query(files));
    expect_path(files, raw_dir);
    assert(key(files, BACKSPACE, 0) == N2T_PICKER_NONE);
    assert(key(files, ESC, 0) == N2T_PICKER_REDRAW);
    assert(key(files, BACKSPACE, 0) == N2T_PICKER_REDRAW);
    expect_path(files, ".");

    filter(files, "fldr");
    assert(n2t_picker_count(n2t_files_picker(files)) == 1);
    expect_selected(files, "folder");
    assert(n2t_files_activate(files) == N2T_PICKER_REDRAW);
    expect_path(files, "folder");
    assert(!*n2t_files_query(files));
    assert(key(files, UP, N2T_MODIFIER_ALT) == N2T_PICKER_REDRAW);
    expect_path(files, ".");
    assert(n2t_files_handle_key(files, &(n2t_key_event){UP, N2T_MODIFIER_ALT, N2T_KEY_ACTION_REPEAT}) ==
           N2T_PICKER_NONE);
    expect_selected(files, "folder");

    filter(files, "r");
    assert(!rmdir("folder"));
    assert(n2t_files_activate(files) == N2T_PICKER_REDRAW);
    expect_path(files, ".");
    expect_selected(files, "folder");
    render(files, 249, strerror(ENOENT), NULL, true);
    assert(key(files, DOWN, 0) == N2T_PICKER_REDRAW);
    expect_selected(files, "cover.png");
    preview p = {.x = 121, .width = 128};
    render(files, 249, "1 × 1", &p, false);
    assert(key(files, KEY_R, N2T_MODIFIER_CTRL) == N2T_PICKER_REDRAW);
    picker = n2t_files_picker(files);
    assert(!*n2t_files_query(files) && n2t_picker_count(picker) == 4);
    expect_selected(files, "z??");
    render(files, 249, "Directory", NULL, true);
    n2t_files_destroy(files);
}

static void test_preview(void)
{
    n2t_files *files = n2t_files_create(".");
    assert(files);
    n2t_files_resize(files, 249, 104);
    filter(files, "CvRpNG");
    assert(n2t_picker_count(n2t_files_picker(files)) == 1);
    expect_selected(files, "cover.png");
    assert(n2t_files_activate(files) == N2T_PICKER_NONE);
    expect_path(files, ".");

    preview p = {.x = 121, .width = 128, .error = -EIO};
    n2t_draw_builder draw;
    assert(!n2t_draw_builder_init(&draw));
    assert(n2t_files_render(files, &draw, N2T_MAX_PAYLOAD_LEN, capture, &p) == -EIO && p.seen);
    n2t_draw_builder_free(&draw);

    p = (preview){.x = 121, .width = 128};
    render(files, 249, "1 × 1", &p, false);
    assert(p.seen == 0x3 && p.center);
    p.seen = 0;
    render(files, 249, "1 × 1", &p, false);
    assert(!p.seen);

    n2t_files_resize(files, 260, 104);
    p = (preview){.x = 131, .width = 129};
    render(files, 260, "1 × 1", &p, false);
    assert(p.seen == 0x7 && p.center);
    p.seen = 0;
    n2t_files_resize(files, 180, 104);
    render(files, 180, NULL, &p, false);
    assert(!p.seen);
    n2t_files_resize(files, 260, 104);
    render(files, 260, "1 × 1", &p, false);
    assert(p.seen == 0x7);

    p.seen = 0;
    filter(files, "notes");
    expect_selected(files, "notes.txt");
    /* Leave one descriptor for the verified file, with no room to reopen it. */
    struct rlimit saved;
    int slot = open(".", O_RDONLY | O_DIRECTORY);
    assert(slot >= 0 && !close(slot) && !getrlimit(RLIMIT_NOFILE, &saved));
    assert(!setrlimit(RLIMIT_NOFILE, &(struct rlimit){slot + 1, saved.rlim_max}));
    render_frame(files, 260, "Text", "plain text", true, N2T_MAX_PAYLOAD_LEN, capture, &p);
    assert(!p.seen);
    assert(!setrlimit(RLIMIT_NOFILE, &saved));
    filter(files, "xyzzy");
    assert(!n2t_picker_selected(n2t_files_picker(files)));
    assert(key(files, ENTER, 0) == N2T_PICKER_NONE);
    render(files, 260, "No matches", &p, true);
    assert(!p.seen);

    filter(files, "cover");
    render(files, 260, "No image preview", NULL, true);
    render(files, 260, "1 × 1", &p, false);
    assert(p.seen == 0x7);
    assert(!rename("notes.txt", "saved") && !mkdir("notes.txt", 0700));
    filter(files, "notes");
    render(files, 260, "No image preview", &p, true);
    assert(!rmdir("notes.txt") && !rename("saved", "notes.txt"));
    n2t_files_destroy(files);
}

enum { PREVIEW_X = 131, PREVIEW_Y = 40, PREVIEW_WIDTH = 129, PREVIEW_HEIGHT = 64 };

typedef struct {
    uint32_t limit, painted;
    uint8_t pixels[PREVIEW_HEIGHT][PREVIEW_WIDTH][4];
} limited_preview;

static int capture_chunks(void *ctx, const n2t_raster_tile *tile)
{
    limited_preview *p = ctx;
    uint8_t encoded[26 + 4 * N2T_IMAGE_TILE * N2T_IMAGE_TILE];
    int len = n2t_encode_raster_tile(encoded, sizeof encoded, tile);
    assert(len > 0 && (uint32_t)len <= p->limit);
    assert(tile->format == N2T_PIXEL_FORMAT_RGBA8 && tile->stride == 4 * tile->w);
    assert(tile->pixels.len == tile->stride * tile->h);
    assert(tile->x >= PREVIEW_X && tile->y >= PREVIEW_Y);
    uint32_t x = tile->x - PREVIEW_X, y = tile->y - PREVIEW_Y;
    assert(tile->w && tile->h && x + tile->w <= PREVIEW_WIDTH && y + tile->h <= PREVIEW_HEIGHT);
    const uint8_t *pixels = tile->pixels.data;
    for (uint32_t row = 0; row < tile->h; ++row) {
        for (uint32_t col = 0; col < tile->w; ++col)
            assert(!p->pixels[y + row][x + col][3]);
        memcpy(p->pixels[y + row][x], pixels + row * tile->stride, tile->stride);
    }
    p->painted += tile->w * tile->h;
    return 0;
}

static void test_preview_limits(void)
{
    n2t_files *files = n2t_files_create(".");
    assert(files);
    n2t_files_resize(files, 260, 104);
    filter(files, "cover");
    limited_preview reference = {.limit = N2T_MAX_PAYLOAD_LEN};
    render_frame(files, 260, "1 × 1", NULL, false, reference.limit, capture_chunks, &reference);
    assert(reference.painted == PREVIEW_WIDTH * PREVIEW_HEIGHT);

    uint32_t limits[] = {4096, 150, 30};
    for (size_t i = 0; i < sizeof limits / sizeof limits[0]; ++i) {
        limited_preview p = {.limit = 29};
        render_frame(files, 260, "No image preview", NULL, true, p.limit, capture_chunks, &p);
        assert(!p.painted);
        p.limit = limits[i];
        render_frame(files, 260, "1 × 1", NULL, false, p.limit, capture_chunks, &p);
        assert(p.painted == reference.painted);
        assert(!memcmp(p.pixels, reference.pixels, sizeof p.pixels));
        p.painted = 0;
        render_frame(files, 260, "1 × 1", NULL, false, p.limit, capture_chunks, &p);
        assert(!p.painted);
    }

    filter(files, "notes");
    expect_selected(files, "notes.txt");
    limited_preview p = {.limit = 4096};
    render_frame(files, 260, "Text", "plain text", true, p.limit, capture_chunks, &p);
    assert(!p.painted);
    n2t_files_destroy(files);
}

int main(void)
{
    char temp[] = "/tmp/n2t-test-files-XXXXXX";
    int cwd = open(".", O_RDONLY | O_DIRECTORY);
    assert(cwd >= 0 && mkdtemp(temp) && !chdir(temp));
    assert(!mkdir("folder", 0700) && !mkdir(raw_dir, 0700));
    FILE *file = fopen("notes.txt", "wb");
    assert(file && fputs("plain text\n", file) >= 0 && !fclose(file));
    file = fopen(".hidden", "wb");
    assert(file && !fclose(file));
    png_image png = {
        .version = PNG_IMAGE_VERSION, .width = 1, .height = 1, .format = PNG_FORMAT_RGBA};
    assert(png_image_write_to_file(&png, "cover.png", 0, rgba, 0, NULL));
    png_image_free(&png);

    assert(!unsetenv("N2T_TERM_CELL_W"));
    assert(!unsetenv("N2T_TERM_CELL_H"));
    assert(!unsetenv("N2T_TERM_FONT_SIZE"));
    test_tree();
    test_navigation();
    test_preview();
    test_preview_limits();
    test_utf8_filter();

    assert(!unlink("cover.png") && !unlink("notes.txt") && !unlink(".hidden"));
    assert(!rmdir(raw_dir) && !fchdir(cwd) && !close(cwd) && !rmdir(temp));
    puts("files: tree, fuzzy search, refresh, text and payload-limited PNG previews passed");
    return 0;
}
