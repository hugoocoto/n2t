#include "../plugins/term/term_input.h"
#include "../plugins/term/term_output.h"
#include "../plugins/term/pty.h"
#include "n2t_frame.h"
#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#ifdef __linux__
#include <sys/prctl.h>
#endif
#include <sys/wait.h>
#include <unistd.h>

static int fd_count(void)
{
    DIR *d = opendir("/dev/fd");
    if (!d) d = opendir("/proc/self/fd");
    assert(d);
    int count = 0;
    while (readdir(d)) count++;
    assert(!closedir(d));
    return count;
}

static void reaped(pid_t pid)
{
    int status;
    assert(waitpid(pid, &status, WNOHANG) == -1 && errno == ECHILD);
}

static n2t_term *start_selection(char *script, bool foot, bool manual)
{
    char *args[] = {"/bin/sh", "-c", script, NULL};
    n2t_term_opts opts = {.shell = args[0], .argv = args, .cwd = "/", .surface_id = 42,
                          .cols = 80, .rows = 24, .cell_w = 8, .cell_h = 16, .scrollback = 500,
                          .no_copy_on_select = manual};
    if (foot) {
        opts.selection_fg = 0x123456ffu;
        opts.selection_bg = 0x000000ffu;
    }
    n2t_term *t = n2t_term_create(&opts);
    assert(t);
    int fd = n2t_term_fd(t);
    assert((fcntl(fd, F_GETFL) & O_NONBLOCK) && (fcntl(fd, F_GETFD) & FD_CLOEXEC));
    return t;
}

static n2t_term *start(char *script)
{
    return start_selection(script, false, false);
}

typedef struct {
    char rows[32][101];
    bool title, cwd, clip, cursor, eof, starts_with_clear;
    uint32_t clear_color, fg[2], bg[2], cursor_w, cursor_h;
    size_t cells, commands, foot_cells;
} screen;

static void decode_screen(n2t_bytes data, screen *s)
{
    n2t_draw_iter it;
    assert(!n2t_draw_iter_init(&it, data.data, data.len));
    n2t_draw_command cmd;
    int rc;
    s->cells = s->foot_cells = 0;
    s->commands = 0;
    s->starts_with_clear = false;
    while ((rc = n2t_draw_iter_next(&it, &cmd)) == 1) {
        if (!s->commands) s->starts_with_clear = cmd.header.opcode == N2T_DRAW_CLEAR;
        s->commands++;
        /* A clear supplies the blank cells in the 80-column fixture. */
        if (cmd.header.opcode == N2T_DRAW_CLEAR) {
            s->clear_color = cmd.body.clear.color;
            for (size_t y = 0; y < 24; y++) memset(s->rows[y], ' ', 80);
        }
        if (cmd.header.opcode == N2T_DRAW_FILL_RECT) {
            s->cursor = true;
            s->cursor_w = cmd.body.fill_rect.w;
            s->cursor_h = cmd.body.fill_rect.h;
        }
        if (cmd.header.opcode != N2T_DRAW_CELL_GRID_DELTA) continue;
        n2t_draw_cell_grid_delta grid = cmd.body.cell_grid_delta;
        assert(grid.cell_w == 8 && grid.cell_h == 16);
        n2t_bytes cells = grid.cells;
        while (cells.len) {
            n2t_cell cell;
            int n = n2t_decode_cell(&cell, cells.data, cells.len);
            assert(n > 0 && cell.row < 32 && cell.col < 100);
            s->rows[cell.row][cell.col] = cell.grapheme.len ? *cell.grapheme.data : ' ';
            if (!cell.row && cell.col < 2) {
                s->fg[cell.col] = cell.fg;
                s->bg[cell.col] = cell.bg;
            }
            if (cell.bg == 0x000000ffu && cell.fg == 0x123456ffu) s->foot_cells++;
            s->cells++;
            cells.data += n;
            cells.len -= n;
        }
    }
    assert(!rc);
}

static void decode_draw_list(n2t_draw_builder *b, screen *s)
{
    n2t_bytes data;
    assert(!n2t_draw_builder_finish(b, &data));
    decode_screen(data, s);
}

static void render(n2t_term *t, screen *s)
{
    n2t_draw_builder b;
    assert(!n2t_draw_builder_init(&b));
    assert(!n2t_term_render(t, &b, false));
    decode_draw_list(&b, s);
    n2t_draw_builder_free(&b);
}

static void render_frame(n2t_term *t, screen *s)
{
    n2t_draw_builder b;
    assert(!n2t_draw_builder_init(&b));
    assert(!n2t_term_render_frame(t, &b, false));
    memset(s->rows, 0, sizeof s->rows);
    s->cursor = false;
    decode_draw_list(&b, s);
    n2t_draw_builder_free(&b);
}

static bool contains(screen *s, const char *text)
{
    for (int i = 0; i < 32; i++)
        if (strstr(s->rows[i], text)) return true;
    return false;
}

static void until_draw(n2t_term *t, screen *s, const char *text,
                       void (*draw)(n2t_term *, screen *))
{
    for (int i = 0; i < 100 && !s->eof; i++) {
        struct pollfd fd = {n2t_term_fd(t), POLLIN | (n2t_term_want_write(t) ? POLLOUT : 0), 0};
        assert(poll(&fd, 1, 2000) > 0);
        bool dirty, title, cwd;
        n2t_bytes clip;
        int rc = n2t_term_poll_pty(t, &dirty, &title, &cwd, &clip);
        assert(rc >= 0);
        s->eof = rc == 1;
        s->title |= title;
        s->cwd |= cwd;
        if (clip.data) {
            assert(clip.len == 4 && !memcmp(clip.data, "clip", 4));
            free((void *)clip.data);
            s->clip = true;
        }
        if (dirty) draw(t, s);
        if (text && contains(s, text)) return;
    }
    assert(!text && s->eof);
}

static void until(n2t_term *t, screen *s, const char *text)
{
    until_draw(t, s, text, render);
}

static void check_size(n2t_term *t, int cols, int rows)
{
    struct winsize size;
    assert(!ioctl(n2t_term_fd(t), TIOCGWINSZ, &size));
    assert(size.ws_col == cols && size.ws_row == rows);
}

static void finish(n2t_term *t, pid_t pid)
{
    for (int i = 0; i < 200 && n2t_term_alive(t); i++) usleep(5000);
    assert(!n2t_term_alive(t));
    n2t_term_destroy(t);
    reaped(pid);
}

static void send_key(n2t_term *t, unsigned hid, unsigned mods, unsigned action)
{
    n2t_key_event key = {.hid_usage = hid, .modifiers = mods, .action = action};
    assert(!n2t_term_handle_key(t, &key));
}

static void streaming_selection(bool manual)
{
    n2t_term *t = start_selection("stty -echo; printf '\\033[24;1Hkeep'; read line; "
                                  "printf '\\nlast\\033[1;1Hdone'; read line", false, manual);
    screen s = {0};
    until(t, &s, "keep");
    n2t_pointer_event p = {.button = 1, .action = N2T_POINTER_ACTION_PRESS, .y = 23 * 16};
    assert(!n2t_term_handle_pointer(t, &p));
    assert(!n2t_term_handle_text(t, "\n", 1));
    until(t, &s, "done");
    assert(!s.eof);
    p.x = 3 * 8;
    p.action = N2T_POINTER_ACTION_RELEASE;
    assert(!n2t_term_handle_pointer(t, &p));
    if (manual) {
        assert(!n2t_term_take_selection(t).len);
        send_key(t, 6, N2T_MODIFIER_SUPER, N2T_KEY_ACTION_PRESS);
    }
    n2t_bytes data = n2t_term_take_selection(t);
    assert(data.len == 4 && !memcmp(data.data, "keep", 4));
    render_frame(t, &s);
    assert(!strncmp(s.rows[23], "last", 4));
    n2t_term_destroy(t);
}

static void interrupted_selection(void)
{
    n2t_term *t = start("printf 'keep'; read line");
    screen s = {0};
    until(t, &s, "keep");
    for (int i = 0; i < 3; i++) {
        n2t_pointer_event p = {.button = 1, .action = N2T_POINTER_ACTION_PRESS};
        assert(!n2t_term_handle_pointer(t, &p));
        p.action = N2T_POINTER_ACTION_MOVE;
        p.x = 24;
        assert(!n2t_term_handle_pointer(t, &p));
        render_frame(t, &s);
        if (i == 0) assert(!n2t_term_handle_focus(t, false));
        if (i == 1) {
            /* Even with no history, the first wheel event erases the highlight. */
            bool dirty = false;
            assert(!n2t_term_dispatch_scroll(t, &(n2t_scroll_event){.dy = 1}, &dirty) && dirty);
        }
        if (i == 2) assert(!n2t_term_handle_resize(t, 40 * 8, 24 * 16));
        render_frame(t, &s);
        assert(s.cells && !strncmp(s.rows[0], "keep", 4));
        p.action = N2T_POINTER_ACTION_RELEASE;
        assert(!n2t_term_handle_pointer(t, &p));
        assert(!n2t_term_take_selection(t).len);
    }
    n2t_term_destroy(t);
}

static void wrapped_selection(void)
{
    n2t_term *t = start("printf 'abcdefg 界z\\nend'; read line");
    screen s = {0};
    until(t, &s, "end");
    assert(!n2t_term_handle_resize(t, 8 * 8, 24 * 16));
    render_frame(t, &s);
    assert(!strncmp(s.rows[0], "abcdefg ", 8) && !strncmp(s.rows[2], "end", 3));
    n2t_pointer_event p = {.button = 1, .action = N2T_POINTER_ACTION_PRESS, .x = 16, .y = 32};
    assert(!n2t_term_handle_pointer(t, &p));
    p.x = p.y = 0;
    p.action = N2T_POINTER_ACTION_RELEASE;
    assert(!n2t_term_handle_pointer(t, &p));
    n2t_bytes data = n2t_term_take_selection(t);
    const char expected[] = "abcdefg 界z\nend";
    assert(data.len == sizeof expected - 1 && !memcmp(data.data, expected, data.len));
    n2t_term_destroy(t);
}

static void shell_test(void)
{
    n2t_term *t = start("printf '\\033]0;hi-title\\007\\033]7;file://localhost/tmp\\007hello-n2t\\n'; "
                        "read line; printf 'ECHO:%s\\n' \"$line\"");
    pid_t pid = n2t_term_pid(t);
    check_size(t, 80, 24);
    screen s = {0};
    until(t, &s, "hello-n2t");
    assert(s.title && !strcmp(n2t_term_title(t), "hi-title"));
    assert(s.cwd && !strcmp(n2t_term_cwd(t), "/tmp"));
    assert(s.cursor && n2t_term_frame_seq(t));
    render(t, &s);
    assert(!s.cells);
    n2t_pointer_event pointer = {.button = 1, .action = N2T_POINTER_ACTION_PRESS};
    assert(!n2t_term_handle_pointer(t, &pointer));
    pointer.x = 32;
    pointer.action = N2T_POINTER_ACTION_MOVE;
    assert(!n2t_term_handle_pointer(t, &pointer));
    render(t, &s);
    pointer.action = N2T_POINTER_ACTION_RELEASE;
    assert(!n2t_term_handle_pointer(t, &pointer));
    n2t_bytes selection = n2t_term_take_selection(t);
    assert(selection.len == 5 && !memcmp(selection.data, "hello", 5));
    assert(!n2t_term_take_selection(t).len);
    assert(!n2t_term_handle_resize(t, 807, 513));
    check_size(t, 100, 32);
    render(t, &s);
    assert(s.cells == 3200);
    assert(!n2t_term_handle_text(t, "world", 5));
    n2t_key_event enter = {.hid_usage = 0x28, .action = N2T_KEY_ACTION_PRESS};
    assert(!n2t_term_handle_key(t, &enter));
    until(t, &s, NULL);
    assert(contains(&s, "ECHO:world"));
    assert(s.cells && s.cells < 3200);
    finish(t, pid);
}

static void check_frame(const screen *s, const char *const *lines, size_t count)
{
    assert(s->starts_with_clear && s->cursor);
    size_t cells = 0;
    for (size_t row = 0; row < 24; row++) {
        const char *line = row < count ? lines[row] : "";
        size_t len = strlen(line);
        cells += len;
        assert(strlen(s->rows[row]) == 80);
        assert(!memcmp(s->rows[row], line, len));
        assert(strspn(s->rows[row] + len, " ") == 80 - len);
    }
    assert(s->cells == cells);
}

static void retained_frame_test(void)
{
    n2t_term *t = start("stty -echo; printf 'first\\nsecond'; "
                        "read line; printf '\\nthird\\nfourth'; read line; "
                        "printf '\\033[?25l\\033[2J'");
    pid_t pid = n2t_term_pid(t);
    const char *const lines[] = {"first", "second", "third", "fourth"};
    screen s = {0};
    until_draw(t, &s, "second", render_frame);
    check_frame(&s, lines, 2);
    uint64_t seq = n2t_term_frame_seq(t);
    assert(seq > 0);

    assert(!n2t_term_handle_text(t, "\n", 1));
    until_draw(t, &s, "fourth", render_frame);
    check_frame(&s, lines, 4);
    assert(n2t_term_frame_seq(t) > seq);

    seq = n2t_term_frame_seq(t);
    render_frame(t, &s);
    assert(!s.commands);
    assert(n2t_term_frame_seq(t) == seq);

    assert(!n2t_term_handle_text(t, "\n", 1));
    until_draw(t, &s, NULL, render_frame);
    assert(s.starts_with_clear && s.commands == 1 && !s.cursor && !s.cells);
    finish(t, pid);
}

static void wait_title(n2t_term *t, const char *expected)
{
    for (int i = 0; i < 100 && strcmp(n2t_term_title(t), expected); i++) {
        struct pollfd fd = {n2t_term_fd(t), POLLIN, 0};
        assert(poll(&fd, 1, 2000) > 0);
        bool dirty, title, cwd;
        n2t_bytes clip;
        assert(!n2t_term_poll_pty(t, &dirty, &title, &cwd, &clip));
        assert(!clip.data);
    }
    assert(!strcmp(n2t_term_title(t), expected));
}

static void defaults_test(void)
{
    n2t_pty p;
    assert(!setenv("SHELL", "/bin/sh", 1));
    assert(!setenv("N2T_TERM_SHELL", "/nonexistent/n2t-shell", 1));
    assert(n2t_pty_spawn(NULL, NULL, NULL, 80, 24, &p) == -ENOENT);
    assert(!setenv("N2T_TERM_CURSOR_STYLE", "bar", 1));
    assert(!setenv("N2T_TERM_CURSOR_BLINK", "true", 1));
    /* The explicit /bin/sh in start() must still win. */
    n2t_term *t = start("stty -echo; printf '\\033]0;ready\\007'; read x; "
                        "printf '\\033[4 q\\033]0;steady\\007'; read x; "
                        "printf '\\033[0 q\\033]0;reset\\007'; read x");
    unsetenv("N2T_TERM_SHELL");
    unsetenv("N2T_TERM_CURSOR_STYLE");
    unsetenv("N2T_TERM_CURSOR_BLINK");
    n2t_transport *a, *b;
    assert(!n2t_transport_socketpair(&a, &b));
    n2t_client *sender = n2t_client_from_transport(a);
    n2t_term_frame f = {.force = true};
    assert(sender && !n2t_draw_builder_init(&f.draw));
    wait_title(t, "ready");
    assert(!n2t_term_submit_frame(sender, 42, t, &f, 100, false, false));
    screen s = {0};
    decode_draw_list(&f.draw, &s);
    assert(s.cursor && s.cursor_w == 2 && s.cursor_h == 16 && f.blink_deadline == 600);
    assert(!n2t_term_submit_frame(sender, 42, t, &f, 600, false, false));
    s.cursor = false;
    decode_draw_list(&f.draw, &s);
    assert(!s.cursor && s.starts_with_clear && f.blink_deadline == 1100);

    assert(!n2t_term_handle_text(t, "\n", 1));
    wait_title(t, "steady");
    f.dirty = true;
    assert(!n2t_term_submit_frame(sender, 42, t, &f, 700, false, false));
    decode_draw_list(&f.draw, &s);
    assert(s.cursor && s.cursor_w == 8 && s.cursor_h == 2 && !f.blink_deadline);
    assert(!n2t_term_handle_text(t, "\n", 1));
    wait_title(t, "reset");
    f.dirty = true;
    assert(!n2t_term_submit_frame(sender, 42, t, &f, 800, false, false));
    decode_draw_list(&f.draw, &s);
    assert(s.cursor_w == 2 && s.cursor_h == 16 && f.blink_deadline == 1300);
    n2t_draw_builder_free(&f.draw);
    n2t_client_destroy(sender);
    n2t_transport_destroy(b);
    n2t_term_destroy(t);
}

static void selection_repaint_test(bool foot)
{
    n2t_term *t = start_selection("stty -echo; printf 'hello\\033[3;1H\\033]0;ready\\007'; "
                        "read x; printf '\\033]12;#226644\\007\\033]0;done\\007'; read x", foot, false);
    wait_title(t, "ready");
    screen s = {0};
    render(t, &s);
    n2t_pointer_event p = {.button = 1, .action = N2T_POINTER_ACTION_PRESS};
    assert(!n2t_term_handle_pointer(t, &p));
    p.x = 4 * 8;
    p.action = N2T_POINTER_ACTION_MOVE;
    assert(!n2t_term_handle_pointer(t, &p));
    render(t, &s);
    assert(s.foot_cells == (foot ? 5u : 0u));
    render(t, &s);
    assert(!s.commands);

    /* Recolor the cursor two rows away from the highlight. Reapplying
     * the translucent selection requires restoring its underlying text. */
    assert(!n2t_term_handle_text(t, "\n", 1));
    wait_title(t, "done");
    render(t, &s);
    assert(s.starts_with_clear && contains(&s, "hello") && s.commands == (foot ? 3u : 4u));
    assert(s.foot_cells == (foot ? 5u : 0u));
    p.action = N2T_POINTER_ACTION_RELEASE;
    assert(!n2t_term_handle_pointer(t, &p));
    assert(n2t_term_take_selection(t).len == 5);
    n2t_theme theme = n2t_theme_gogh();
    n2t_term_set_theme(t, &theme, "123456/000000");
    render_frame(t, &s);
    assert(s.foot_cells == 5);
    n2t_term_set_theme(t, &theme, "");
    render_frame(t, &s);
    assert(!s.foot_cells && s.commands == 4);
    p.action = N2T_POINTER_ACTION_PRESS;
    bool dirty = false;
    assert(!n2t_term_dispatch_pointer(t, &p, &dirty) && dirty);
    p.action = N2T_POINTER_ACTION_RELEASE;
    assert(!n2t_term_handle_pointer(t, &p));
    assert(!n2t_term_take_selection(t).len);
    render_frame(t, &s);
    assert(!s.foot_cells && s.commands == 3 && contains(&s, "hello"));
    n2t_term_destroy(t);
}

static void live_config_test(void)
{
    char path[] = "/tmp/n2t-live-XXXXXX";
    int fd = mkstemp(path);
    assert(fd >= 0);
    FILE *f = fdopen(fd, "w+");
    assert(f);
    struct stat last = {0};
    n2t_live_config cfg;
    assert(fputs("N2T_THEME=bg=112233ff\nN2T_TERM_SELECTION=\nN2T_TERM_FONT_PATH=/a b=c\n"
                 "N2T_TERM_FONT_SIZE=18\nN2T_TERM_HIDE_MOUSE=1\n", f) >= 0);
    assert(!fflush(f) && n2t_live_read(path, &last, &cfg));
    assert(!strcmp(cfg.theme, "bg=112233ff") && !*cfg.selection);
    assert(!strcmp(cfg.font_path, "/a b=c") && !strcmp(cfg.font_size, "18") &&
           !strcmp(cfg.hide_mouse, "1"));
    assert(!n2t_live_read(path, &last, &cfg));
    last.st_mtim.tv_nsec ^= 1;
    assert(n2t_live_read(path, &last, &cfg));
    last.st_ino ^= 1;
    assert(n2t_live_read(path, &last, &cfg));
    assert(!ftruncate(fileno(f), 8193) && !n2t_live_read(path, &last, &cfg));
    assert(!ftruncate(fileno(f), 0) && n2t_live_read(path, &last, &cfg));
    assert(!cfg.theme && !cfg.font_path && !cfg.selection);
    assert(!fclose(f));
    assert(!unlink(path));
}

static void theme_frame_test(void)
{
    n2t_term *t = start("printf 'a\\033[31mb\\033]0;ready\\007'; read x");
    wait_title(t, "ready");
    screen s = {0};
    render_frame(t, &s);
    render_frame(t, &s);
    assert(!s.commands);
    n2t_theme theme = n2t_theme_parse("bg=112233ff,fg=445566ff,base08=778899ff");
    n2t_term_set_theme(t, &theme, NULL);
    render_frame(t, &s);
    assert(s.starts_with_clear && s.clear_color == 0x112233ff && contains(&s, "ab"));
    assert(s.bg[0] == s.clear_color && s.fg[0] == 0x445566ff && s.fg[1] == 0x778899ff);
    n2t_term_set_theme(t, &theme, "");
    render_frame(t, &s);
    assert(s.starts_with_clear);
    n2t_term_destroy(t);
}

static void background_frame_test(void)
{
    n2t_term *t = start("stty -echo; printf '\\033]11;#173452\\007\\033]0;ready\\007'; "
                        "read x; printf 'hello\\033]0;text\\007'; "
                        "read x; printf '\\033]111\\007\\033]0;reset\\007'; read x");
    assert(!n2t_term_handle_resize(t, 641, 385));
    const char *titles[] = {"ready", "text", "reset"};
    screen s = {0};
    for (unsigned i = 0; i < 3; i++) {
        if (i) assert(!n2t_term_handle_text(t, "\n", 1));
        wait_title(t, titles[i]);
        render_frame(t, &s);
        assert(s.starts_with_clear && s.cursor);
        assert(s.clear_color == (i == 2 ? 0x141617ffu : 0x173452ffu));
        assert(s.cells == (i ? 5u : 0u));
        if (i) assert(contains(&s, "hello"));
    }
    n2t_term_destroy(t);
}

static void repeated_frame_test(void)
{
    n2t_term *t = start("stty -echo; x=; for word in same same same next diff next; do "
                        "if [ \"$x\" = 1 ]; then printf '\\r%80s' ''; fi; "
                        "printf '\\r%s\\033]0;%s\\007' \"$word\" \"$word$x\"; read x; done");
    screen s = {0};
    wait_title(t, "same");
    render_frame(t, &s);
    assert(s.starts_with_clear && contains(&s, "same"));
    uint64_t seq = n2t_term_frame_seq(t);

    /* A real PTY rewrite, with a new title but identical visible commands. */
    assert(!n2t_term_handle_text(t, "0\n", 2));
    wait_title(t, "same0");
    render_frame(t, &s);
    assert(!s.commands && n2t_term_frame_seq(t) == seq);

    /* Replacing the empty tail with explicit spaces leaves the same pixels. */
    assert(!n2t_term_handle_text(t, "1\n", 2));
    wait_title(t, "same1");
    render_frame(t, &s);
    assert(!s.commands && n2t_term_frame_seq(t) == seq);

    n2t_draw_builder b;
    assert(!n2t_draw_builder_init(&b));
    assert(!n2t_term_render_frame(t, &b, true));
    decode_draw_list(&b, &s);
    assert(s.starts_with_clear && contains(&s, "same") && n2t_term_frame_seq(t) == seq + 1);
    n2t_draw_builder_free(&b);

    /* Pixel size changes still require repainting an unchanged grid. */
    assert(!n2t_term_handle_resize(t, 641, 384));
    render_frame(t, &s);
    assert(s.starts_with_clear && contains(&s, "same"));

    /* A same-length replacement with a stationary cursor still matters. */
    assert(!n2t_term_handle_text(t, "2\n", 2));
    wait_title(t, "next2");
    render_frame(t, &s);
    assert(s.starts_with_clear && contains(&s, "next"));

    /* An intervening incremental update invalidates the retained reference. */
    assert(!n2t_term_handle_text(t, "3\n", 2));
    wait_title(t, "diff3");
    render(t, &s);
    assert(contains(&s, "diff"));
    assert(!n2t_term_handle_text(t, "4\n", 2));
    wait_title(t, "next4");
    render_frame(t, &s);
    assert(s.starts_with_clear && contains(&s, "next"));
    n2t_term_destroy(t);
}

static n2t_bytes term_message(n2t_client *peer, uint32_t target, uint16_t *op)
{
    n2t_header h;
    const uint8_t *p;
    size_t len;
    int fd;
    assert(n2t_client_step(peer, 1000) == 1);
    assert(n2t_client_poll_frame(peer, &h, &p, &len, &fd) == 1);
    assert(h.target_id == target && fd == -1);
    *op = h.opcode;
    return (n2t_bytes){p, len};
}

static void kitty_graphics_test(void)
{
    n2t_transport *a, *b;
    assert(!n2t_transport_socketpair(&a, &b));
    n2t_client *sender = n2t_client_from_transport(a), *peer = n2t_client_from_transport(b);
    assert(sender && peer);
    uint64_t caps = N2T_CAP_DRAW_LIST | N2T_CAP_RASTER_TILE;
    n2t_frame_writer reply;
    assert(!n2t_frame_writer_init(&reply, 128));
    uint8_t bytes[32];
    n2t_hello_ack ack = {N2T_MAGIC_U32, N2T_VERSION_MAJOR, N2T_VERSION_MINOR, caps,
                         N2T_CLIENT_ROLE_PLUGIN, 1};
    int n = n2t_encode_hello_ack(bytes, sizeof bytes, &ack);
    assert(n > 0 && !n2t_frame_writer_append(&reply, N2T_OP_HELLO_ACK, 0, 0, bytes, n));
    n = n2t_encode_capabilities(bytes, sizeof bytes, &(n2t_capabilities){caps, 65536});
    assert(n > 0 && !n2t_frame_writer_append(&reply, N2T_OP_CAPABILITIES, 0, 0, bytes, n));
    assert(write(n2t_client_fd(peer), reply.buf.data, reply.buf.len) == (ssize_t)reply.buf.len);
    n2t_frame_writer_free(&reply);
    assert(!n2t_client_handshake(sender, N2T_CLIENT_ROLE_PLUGIN, caps, "term"));
    uint16_t op;
    term_message(peer, 0, &op);
    assert(op == N2T_OP_HELLO);
    term_message(peer, 0, &op);
    assert(op == N2T_OP_CAPABILITIES);

    n2t_term *t = start("stty -echo; printf '\\033[?25l\\033]0;ready\\007'; "
                        "read x; printf '\\033[Htext\\033[2;3HX'; for img in '24,s=1,v=1;AAD/' '32,s=1,v=1;AP8A/w==' "
                        "'100;iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAYAAAAfFcSJAAAA"
                        "DUlEQVR4nGP4z8DwHwAFAAH/iZk9HQAAAABJRU5ErkJggg==' ''; do "
                        "printf '\\033[2;3H\\033_Ga=d,d=A,q=2\\033\\\\'; "
                        "if [ -n \"$img\" ]; then printf '\\033_Ga=T,i=2,c=1,r=1,q=2,f=%s\\033\\\\' \"$img\"; fi; "
                        "printf '\\033[H\\033]0;%s\\007' \"$x\"; read x; done");
    wait_title(t, "ready");
    assert(!n2t_term_handle_resize(t, 64, 48));
    struct winsize size;
    assert(!ioctl(n2t_term_fd(t), TIOCGWINSZ, &size));
    assert(size.ws_xpixel == 64 && size.ws_ypixel == 48);
    n2t_term_frame f = {0};
    assert(!n2t_draw_builder_init(&f.draw));
    const uint8_t colors[][4] = {{0, 0, 255, 255}, {0, 255, 0, 255}, {255, 0, 0, 255}};
    for (int frame = 0; frame < 6; frame++) {
        int i = frame > 2 ? frame - 2 : 0;
        if (frame == 1 || frame == 2) {
            /* The server drops the raster even if the grid never changes. */
            if (frame == 1) assert(!n2t_term_handle_resize(t, 65, 48));
            else {
                assert(!n2t_term_handle_resize(t, 3840, 2160));
                f.dirty = true;
                assert(!n2t_term_submit_frame(sender, 42, t, &f, 100 + frame, false, false));
                screen s = {0};
                n2t_bytes data = term_message(peer, 42, &op);
                assert(op == N2T_OP_DRAW_LIST);
                decode_screen(data, &s);
                assert(s.starts_with_clear && (s.clear_color & 255) == 255);
                assert(s.rows[1][2] == 'X');
                term_message(peer, 42, &op);
                assert(op == N2T_OP_FRAME_COMMIT);
            }
            assert(!n2t_term_handle_resize(t, 64, 48));
        } else {
            char title[] = {'a' + i, 0};
            assert(!n2t_term_handle_text(t, title, 1));
            assert(!n2t_term_handle_text(t, "\n", 1));
            wait_title(t, title);
        }
        f.dirty = true;
        assert(!n2t_term_submit_frame(sender, 42, t, &f, 100 + frame, false, false));
        bool seen = false;
        n2t_bytes data = term_message(peer, 42, &op);
        while (op == N2T_OP_RASTER_TILE) {
            n2t_raster_tile tile;
            assert(n2t_decode_raster_tile(&tile, data.data, data.len) == (int)data.len);
            assert(tile.format == N2T_PIXEL_FORMAT_RGBA8);
            assert(tile.stride >= 4ull * tile.w && (uint64_t)tile.stride * tile.h == tile.pixels.len);
            for (uint32_t y = 0; y < tile.h; y++) {
                for (uint32_t x = 0; x < tile.w; x++) {
                    const uint8_t *pixel = tile.pixels.data + y * tile.stride + x * 4;
                    if (i == 3) {
                        assert(!memcmp(pixel, (uint8_t[4]){0}, 4));
                        seen = true;
                        continue;
                    }
                    if (memcmp(pixel, colors[i], 4)) continue;
                    assert(tile.x + x >= 16 && tile.x + x < 24);
                    assert(tile.y + y >= 16 && tile.y + y < 32);
                    seen = true;
                }
            }
            data = term_message(peer, 42, &op);
        }
        assert(seen && op == N2T_OP_DRAW_LIST);
        screen s = {0};
        decode_screen(data, &s);
        assert(!memcmp(s.rows[0], "text", 4));
        assert(s.rows[1][2] == (i == 3 ? 'X' : ' '));
        assert(s.starts_with_clear && (s.clear_color & 255) == (i == 3 ? 255 : 0));
        term_message(peer, 42, &op);
        assert(op == N2T_OP_FRAME_COMMIT);
    }
    n2t_draw_builder_free(&f.draw);
    n2t_client_destroy(peer);
    n2t_client_destroy(sender);
    n2t_term_destroy(t);
}

static void sync_output_test(bool timeout, bool blocked)
{
    n2t_term *t = start("stty raw -echo; "
                        "printf '\\033[?2026$p'; "
                        "test \"$(head -c 11)\" = '\033[?2026;2$y' || exit 1; "
                        "printf '\\033[?2026hfirst\\033[?2026$p'; "
                        "test \"$(head -c 11)\" = '\033[?2026;1$y' || exit 1; "
                        "printf '\\033]0;first\\007'; head -c 1 >/dev/null; "
                        "printf ' second\\033]0;second\\007'; head -c 1 >/dev/null; "
                        "printf '\\033[?2026l\\033]0;end\\007'; "
                        "while read x; do printf '\\033[?2026h%s\\033[?2026l\\033]0;%s\\007' "
                        "\"$x\" \"$x\"; done");
    assert(!n2t_term_sync_output(t));
    n2t_transport *a, *b;
    assert(!n2t_transport_socketpair(&a, &b));
    n2t_client *sender = n2t_client_from_transport(a);
    n2t_client *peer = n2t_client_from_transport(b);
    assert(sender && peer);
    n2t_term_frame f = {.dirty = true};
    assert(!n2t_draw_builder_init(&f.draw));
    uint64_t seq = n2t_term_frame_seq(t);
    wait_title(t, "first");
    assert(n2t_term_sync_output(t));
    assert(!n2t_term_submit_frame(sender, 42, t, &f, 100, false, false));
    assert(f.sync_deadline == 132 && !n2t_client_want_write(sender));
    assert(!n2t_term_handle_resize(t, 641, 384));
    assert(n2t_term_sync_output(t));

    assert(!n2t_term_handle_text(t, "x", 1));
    wait_title(t, "second");
    f.force = true;
    assert(!n2t_term_submit_frame(sender, 42, t, &f, 131, false, false));
    assert(f.sync_deadline == 132 && !n2t_client_want_write(sender));
    assert(n2t_term_frame_seq(t) == seq);
    assert(!n2t_client_step(peer, 0));

    if (timeout) {
        assert(n2t_term_sync_output(t));
    } else {
        assert(!n2t_term_handle_text(t, "x", 1));
        wait_title(t, "end");
        assert(!n2t_term_sync_output(t));
    }
    /* A full input batch must not delay either release path. */
    f.force = false;
    char filler[4096] = {0};
    size_t queued = 0;
    if (blocked) {
        ssize_t n;
        while ((n = write(n2t_client_write_fd(sender), filler, sizeof filler)) > 0)
            queued += n;
        assert(n == -1 && errno == EAGAIN && queued);
    }
    assert(!n2t_term_submit_frame(sender, 42, t, &f, timeout ? 132 : 131, true, false));
    assert(!f.sync_deadline && !f.dirty && n2t_term_frame_seq(t) == seq + 1);
    assert(n2t_client_want_write(sender) == blocked);
    if (blocked) {
        for (int i = 0; i < 64; i++) {
            char line[16];
            int len = snprintf(line, sizeof line, "update%d\n", i);
            assert(!n2t_term_handle_text(t, line, len));
            line[len - 1] = 0;
            wait_title(t, line);
            f.dirty = true;
            assert(!n2t_term_submit_frame(sender, 42, t, &f, 132 + i, true, false));
            assert(f.dirty && n2t_term_frame_seq(t) == seq + 1);
        }
        while (queued) {
            ssize_t n = read(n2t_client_fd(peer), filler, queued < sizeof filler ? queued : sizeof filler);
            assert(n > 0);
            queued -= n;
        }
        struct pollfd fd = {n2t_client_write_fd(sender), POLLOUT, 0};
        assert(poll(&fd, 1, 0) == 1 && (fd.revents & POLLOUT));
        assert(!n2t_client_flush(sender, 0) && !n2t_client_want_write(sender));
    }
    const uint16_t ops[] = {N2T_OP_DRAW_LIST, N2T_OP_FRAME_COMMIT};
    for (size_t i = 0; i < 2; i++) {
        assert(n2t_client_step(peer, 1000) == 1);
        n2t_header h;
        const uint8_t *p;
        size_t n;
        int fd;
        assert(n2t_client_poll_frame(peer, &h, &p, &n, &fd) == 1);
        assert(h.opcode == ops[i] && h.target_id == 42 && fd == -1);
    }
    assert(!n2t_client_step(peer, 0));
    screen s = {0};
    decode_draw_list(&f.draw, &s);
    assert(contains(&s, "first second"));
    if (blocked) {
        assert(!n2t_term_submit_frame(sender, 42, t, &f, 200, true, false));
        assert(!f.dirty && n2t_term_frame_seq(t) == seq + 2);
        decode_draw_list(&f.draw, &s);
        assert(contains(&s, "update63"));
    }
    n2t_draw_builder_free(&f.draw);
    n2t_client_destroy(peer);
    n2t_client_destroy(sender);
    n2t_term_destroy(t);
}

static void burst_frame_test(void)
{
    int64_t deadline = 0;
    assert(n2t_term_frame_due(false, &deadline));
    assert(!n2t_term_frame_due(true, &deadline) && deadline > 0);

    /* A second full batch must not extend the coalescing window. */
    deadline = INT64_MAX;
    assert(!n2t_term_frame_due(true, &deadline) && deadline == INT64_MAX);
    assert(n2t_term_frame_due(false, &deadline) && !deadline);

    /* A continuously readable stream still gets a frame at expiry. */
    deadline = 1;
    assert(n2t_term_frame_due(true, &deadline) && !deadline);
    assert(!n2t_term_frame_due(true, &deadline) && deadline > 0);
}

static void frame_budget_test(void)
{
    /* Fill every cell so the frame budget test still exercises a large payload. */
    char *args[] = {"/bin/sh", "-c", "printf '%041472d\\033]0;ready\\007' 0; read line", NULL};
    n2t_term_opts opts = {.shell = args[0], .argv = args, .cwd = "/",
                          .cols = 1024, .rows = 910, .cell_w = 10, .cell_h = 20};
    assert(!n2t_term_create(&opts) && errno == EINVAL);

    opts.cols = 384;
    opts.rows = 108;
    n2t_term *t = n2t_term_create(&opts);
    assert(t);
    pid_t pid = n2t_term_pid(t);
    assert(!n2t_term_handle_resize(t, 1024 * 10, 910 * 20));
    assert(!n2t_term_handle_resize(t, UINT32_MAX, UINT32_MAX));
    check_size(t, opts.cols, opts.rows);

    wait_title(t, "ready");

    n2t_draw_builder b;
    n2t_bytes payload;
    n2t_draw_iter it;
    n2t_draw_command cmd;
    assert(!n2t_draw_builder_init(&b));
    assert(!n2t_term_render_frame(t, &b, false));
    assert(!n2t_draw_builder_finish(&b, &payload));
    assert(!n2t_draw_iter_init(&it, payload.data, payload.len));
    assert(n2t_draw_iter_next(&it, &cmd) == 1 && cmd.header.opcode == N2T_DRAW_CLEAR);
    assert(n2t_draw_iter_next(&it, &cmd) == 1 && cmd.header.opcode == N2T_DRAW_CELL_GRID_DELTA);
    assert(cmd.body.cell_grid_delta.cells.len == 19u * opts.cols * opts.rows);
    n2t_draw_builder_free(&b);

    assert(!n2t_term_handle_resize(t, 800, 480));
    check_size(t, 80, 24);
    assert(!n2t_term_handle_text(t, "\n", 1));
    finish(t, pid);
}

static void click(n2t_term *t, unsigned col, const char *want)
{
    n2t_pointer_event p = {.button = 1, .action = N2T_POINTER_ACTION_PRESS, .x = col * 8};
    assert(!n2t_term_handle_pointer(t, &p));
    p.action = N2T_POINTER_ACTION_RELEASE;
    assert(!n2t_term_handle_pointer(t, &p));
    n2t_bytes data = n2t_term_take_selection(t);
    assert(data.len == strlen(want) && (!data.len || !memcmp(data.data, want, data.len)));
}

static void click_test(bool manual)
{
    n2t_term *t = start_selection("printf 'x café hello'; read x", true, manual);
    screen s = {0};
    until(t, &s, "hello");
    assert(!n2t_term_handle_resize(t, 8 * 8, 24 * 16));
    click(t, 0, "");
    click(t, 0, manual ? "" : "x");
    render_frame(t, &s);
    assert(s.foot_cells == 1);
    send_key(t, 0x70006, N2T_MODIFIER_SUPER, N2T_KEY_ACTION_PRESS);
    n2t_bytes data = n2t_term_take_selection(t);
    assert(data.len == 1 && *data.data == 'x');
    click(t, 0, manual ? "" : "x café hello");
    click(t, 3, "");
    click(t, 3, manual ? "" : "café");
    send_key(t, 6, N2T_MODIFIER_CTRL | N2T_MODIFIER_SHIFT, N2T_KEY_ACTION_PRESS);
    data = n2t_term_take_selection(t);
    assert(data.len == 5 && !memcmp(data.data, "café", 5));
    assert(!n2t_term_handle_resize(t, 80 * 8, 24 * 16));
    send_key(t, 6, N2T_MODIFIER_SUPER, N2T_KEY_ACTION_PRESS);
    assert(!n2t_term_take_selection(t).len);
    n2t_term_destroy(t);
}

static void held_click_test(void)
{
    for (int clicks = 2; clicks <= 3; clicks++) {
        n2t_term *t = start_selection("stty -echo; printf '界字 old'; read x; printf '\\rnew text'",
                                      true, false);
        screen s = {0};
        until(t, &s, "old");
        click(t, 1, "");
        if (clicks == 3) click(t, 1, "界字");
        n2t_pointer_event p = {.button = 1, .action = N2T_POINTER_ACTION_PRESS, .x = 8};
        assert(!n2t_term_handle_pointer(t, &p));
        render_frame(t, &s);
        assert(s.foot_cells == (clicks == 2 ? 4u : 8u));
        assert(!n2t_term_handle_text(t, "\n", 1));
        until_draw(t, &s, NULL, render_frame);
        assert(contains(&s, "new text") && !s.foot_cells);
        p.action = N2T_POINTER_ACTION_RELEASE;
        assert(!n2t_term_handle_pointer(t, &p));
        assert(!n2t_term_take_selection(t).len);
        n2t_term_destroy(t);
    }
}

static void scroll_test(void)
{
    n2t_term *t = start("stty -echo; i=0; while [ $i -lt 60 ]; do printf '%02d\\n' $i; "
                        "i=$((i+1)); done; printf '60\\033]0;ready\\007'; read x");
    wait_title(t, "ready");
    screen s = {0};
    render_frame(t, &s);
    assert(!strncmp(s.rows[0], "37", 2));
    assert(!n2t_term_handle_scroll(t, &(n2t_scroll_event){.dy = 0.75f}));
    assert(!n2t_term_handle_focus(t, false));
    assert(!n2t_term_handle_focus(t, true));
    assert(!n2t_term_handle_scroll(t, &(n2t_scroll_event){.dy = 0.25f}));
    assert(!n2t_term_needs_redraw(t));
    n2t_term_cancel_input(t);
    const struct { float dy; const char *top; } wheel[] = {
        {0.25f, NULL}, {0.25f, NULL}, {0.25f, NULL}, {0.25f, "36"},
        {0.75f, NULL}, {-0.5f, NULL}, {-0.5f, "37"},
        {0.75f, NULL}, {-0.0f, NULL}, {0.25f, "36"}, {-1.0f, "37"},
        {1.0f, "36"}, {-1.0f, "37"},
    };
    for (size_t i = 0; i < sizeof wheel / sizeof *wheel; i++) {
        assert(!n2t_term_handle_scroll(t, &(n2t_scroll_event){.dy = wheel[i].dy}));
        assert(n2t_term_needs_redraw(t) == (wheel[i].top != NULL));
        if (wheel[i].top) {
            render_frame(t, &s);
            assert(!strncmp(s.rows[0], wheel[i].top, 2));
        }
    }
    for (int paste = 0; paste <= 1; paste++) {
        send_key(t, 0x4a, N2T_MODIFIER_SHIFT, N2T_KEY_ACTION_PRESS);
        n2t_pointer_event p = {.button = 1, .action = N2T_POINTER_ACTION_PRESS};
        assert(!n2t_term_handle_pointer(t, &p));
        render_frame(t, &s);
        assert(!strncmp(s.rows[0], "00", 2));
        if (paste) assert(!n2t_term_paste(t, "b", 1));
        else assert(!n2t_term_handle_text(t, "a", 1));
        assert(n2t_term_needs_redraw(t));
        render_frame(t, &s);
        assert(!strncmp(s.rows[0], "37", 2));
        p.action = N2T_POINTER_ACTION_RELEASE;
        p.x = 8;
        assert(!n2t_term_handle_pointer(t, &p));
        assert(!n2t_term_take_selection(t).len);
    }
    const unsigned keys[] = {0x70052, 0x52, 0x51, 0x4b, 0x4a, 0x4e, 0x4d, 0x4a};
    const char *tops[] = {"36", "35", "36", "12", "00", "24", "37", "00"};
    for (unsigned i = 0; i < sizeof keys / sizeof *keys; i++) {
        send_key(t, keys[i], N2T_MODIFIER_SHIFT, i == 1 ? N2T_KEY_ACTION_REPEAT : N2T_KEY_ACTION_PRESS);
        assert(n2t_term_needs_redraw(t));
        render_frame(t, &s);
        assert(!strncmp(s.rows[0], tops[i], 2));
    }
    send_key(t, 0x4b, N2T_MODIFIER_SHIFT, N2T_KEY_ACTION_PRESS);
    assert(!n2t_term_needs_redraw(t));
    assert(!n2t_term_handle_text(t, "a", 1));
    render_frame(t, &s);
    assert(!strncmp(s.rows[0], "37", 2));
    send_key(t, 0x52, N2T_MODIFIER_SHIFT, N2T_KEY_ACTION_PRESS);
    render_frame(t, &s);
    assert(!n2t_term_paste(t, "b", 1));
    render_frame(t, &s);
    assert(!strncmp(s.rows[0], "37", 2));
    n2t_term_destroy(t);
}

static void capture_test(void)
{
    n2t_term *t = start("stty raw -echo; printf '\\033[?1003h\\033[?1006hREADY'; "
                        "want=$(printf '\\033[<65;1;1M\\033[<65;1;1m"
                        "\\033[<0;1;1M\\033[<36;3;1M\\033[<0;3;1m"
                        "\\033[<35;4;1M|\\033[<64;2;1M|\\033[<1;1;1M'); "
                        "got=$(head -c ${#want}); [ \"$got\" = \"$want\" ] "
                        "&& printf '\\rMATCH' ");
    screen s = {0};
    until(t, &s, "READY");
    const uint8_t buttons[] = {0, 5, 6, 32, 33};
    for (size_t i = 0; i < sizeof buttons; i++) {
        n2t_pointer_event p = {.button = buttons[i], .action = N2T_POINTER_ACTION_PRESS};
        assert(!n2t_term_handle_pointer(t, &p));
        p.action = N2T_POINTER_ACTION_RELEASE;
        assert(!n2t_term_handle_pointer(t, &p));
    }
    n2t_pointer_event app = {.button = 1, .action = N2T_POINTER_ACTION_PRESS};
    assert(!n2t_term_handle_pointer(t, &app));
    app.button = 0;
    app.action = N2T_POINTER_ACTION_MOVE;
    app.modifiers = N2T_MODIFIER_SHIFT;
    app.x = 16;
    assert(!n2t_term_handle_pointer(t, &app));
    app.button = 1;
    app.action = N2T_POINTER_ACTION_RELEASE;
    app.modifiers = 0;
    assert(!n2t_term_handle_pointer(t, &app));
    n2t_pointer_event local = {.button = 1, .action = N2T_POINTER_ACTION_PRESS,
                               .modifiers = N2T_MODIFIER_SHIFT};
    assert(!n2t_term_handle_pointer(t, &local));
    n2t_term_cancel_input(t);
    n2t_pointer_event hover = {.action = N2T_POINTER_ACTION_MOVE, .x = 24};
    assert(!n2t_term_handle_pointer(t, &hover));
    hover.x = 8;
    hover.modifiers = N2T_MODIFIER_SHIFT;
    assert(!n2t_term_handle_pointer(t, &hover));
    n2t_scroll_event scroll = {.dy = 0.75f, .modifiers = N2T_MODIFIER_SHIFT};
    assert(!n2t_term_handle_scroll(t, &scroll));
    /* Five quarter steps must send one SGR report, ignoring the local remainder. */
    scroll = (n2t_scroll_event){.dy = 0.25f};
    for (int i = 0; i < 5; i++) {
        if (i == 3 || i == 4) assert(!n2t_term_handle_text(t, "|", 1));
        assert(!n2t_term_handle_scroll(t, &scroll));
    }
    for (int cancel = 1; cancel >= 0; --cancel) {
        n2t_pointer_event p = {.button = 1, .action = N2T_POINTER_ACTION_PRESS,
                               .modifiers = N2T_MODIFIER_SHIFT};
        assert(!n2t_term_handle_pointer(t, &p));
        if (cancel) {
            n2t_scroll_event wheel = {.dy = 1, .modifiers = N2T_MODIFIER_SHIFT};
            assert(!n2t_term_handle_scroll(t, &wheel));
        }
        p.modifiers = 0;
        p.x = 32;
        p.button = 0;
        p.action = N2T_POINTER_ACTION_MOVE;
        assert(!n2t_term_handle_pointer(t, &p));
        p.button = 1;
        p.action = N2T_POINTER_ACTION_RELEASE;
        assert(!n2t_term_handle_pointer(t, &p));
        assert(n2t_term_take_selection(t).len == (cancel ? 0u : 5u));
    }
    /* Trigger a PTY rewrite without typing or starting a new selection. */
    n2t_pointer_event middle = {.button = 2, .action = N2T_POINTER_ACTION_PRESS};
    assert(!n2t_term_handle_pointer(t, &middle));
    until(t, &s, NULL);
    assert(contains(&s, "MATCH"));
    send_key(t, 6, N2T_MODIFIER_SUPER, N2T_KEY_ACTION_PRESS);
    assert(!n2t_term_take_selection(t).len);
    n2t_term_destroy(t);
}

static void interrupt_test(void)
{
    /* A shell can defer the trap while entering a blocking read just after READY. */
    n2t_term *t = start("trap 'echo INTERRUPTED; exit' INT; printf READY; while :; do :; done");
    screen s = {0};
    until(t, &s, "READY");
    send_key(t, 6, N2T_MODIFIER_CTRL, N2T_KEY_ACTION_PRESS);
    until(t, &s, NULL);
    assert(contains(&s, "INTERRUPTED"));
    n2t_term_destroy(t);
}

#define EVENT(op, type, ...) do {                                               \
    uint8_t buf[64];                                                            \
    int n = n2t_encode_##type(buf, sizeof buf, &(n2t_##type){__VA_ARGS__});     \
    assert(n > 0 && !n2t_term_dispatch_keyboard(t, N2T_OP_##op, buf, n));       \
} while (0)
#define SOURCE(viewer, epoch, kind) EVENT(INPUT_SOURCE, input_source, viewer, epoch, kind)
#define PASTE(action) EVENT(KEY_EVENT, key_event, 25, N2T_MODIFIER_CTRL | N2T_MODIFIER_SHIFT, action)
#define TEXT(str) EVENT(TEXT_INPUT, text_input, {str, sizeof(str) - 1})

static void scroll_report_test(void)
{
    n2t_term *t = start("stty raw -echo; printf '%30s' '' | tr ' ' '\\n'; "
                        "printf '\\033[?1003h\\033[?1006hREADY'; "
                        "want=$(printf '|\\033[<65;1;1M|\\033[<80;1;1M|\\033[<64;1;1M'; "
                        "printf '\\033[<64;1;1M\\033[<64;1;1M'; "
                        "for b in 64 65; do i=0; while [ $i -lt 100 ]; do "
                        "printf '\\033[<%s;1;1M' $b; i=$((i+1)); done; done); "
                        "IFS= read -r got; [ \"$got\" = \"$want\" ] && printf MATCH");
    screen s = {0};
    until(t, &s, "READY");
#define WHEEL(d, mods) assert(!n2t_term_handle_scroll(t, &(n2t_scroll_event){.dy = d, .modifiers = mods}))
    WHEEL(0.75f, 0);
    WHEEL(0.25f, N2T_MODIFIER_SHIFT);
    assert(!n2t_term_needs_redraw(t));

    for (int i = 0; i < 3; i++) WHEEL(-0.25f, 0);
    TEXT("|");
    WHEEL(-0.25f, 0);
    WHEEL(0.75f, 0);
    WHEEL(0.25f, N2T_MODIFIER_CTRL);
    TEXT("|");
    WHEEL(0.75f, N2T_MODIFIER_CTRL);

    SOURCE(1, 1, N2T_OP_SCROLL_EVENT);
    WHEEL(0.75f, 0);
    SOURCE(2, 1, N2T_OP_SCROLL_EVENT);
    WHEEL(0.25f, 0);
    SOURCE(2, 1, 0);
    SOURCE(2, 2, N2T_OP_SCROLL_EVENT);
    WHEEL(0.75f, 0);
    TEXT("|");
    SOURCE(1, 1, N2T_OP_SCROLL_EVENT);
    WHEEL(0.25f, 0);
    assert(!n2t_term_handle_focus(t, false));
    assert(!n2t_term_handle_focus(t, true));
    SOURCE(2, 2, N2T_OP_SCROLL_EVENT);
    WHEEL(0.25f, 0);

    n2t_term_cancel_input(t);
    for (unsigned i = 1; i <= 64; i++) {
        SOURCE(i, 1, N2T_OP_SCROLL_EVENT);
        WHEEL(0.5f, 0);
    }
    for (int i = 0; i < 2; i++) {
        SOURCE(65, 1, N2T_OP_SCROLL_EVENT);
        WHEEL(0.5f, 0);
        SOURCE(64, 1, N2T_OP_SCROLL_EVENT);
        WHEEL(0.5f, 0);
    }
    WHEEL(150, 0);
    WHEEL(-150, 0);
#undef WHEEL
    TEXT("\n");
    until(t, &s, NULL);
    assert(contains(&s, "MATCH"));
    n2t_term_destroy(t);
}

static void keyboard_test(void)
{
    /* Neovim enables Kitty disambiguation and event reporting. SDL sends
     * physical keys separately from layout/IME commits, including repeats. */
    n2t_term *t = start("export LC_ALL=C; stty raw -echo; printf '\\033[>3uREADY'; "
                        "want=$(printf '\\033[1;1:1A\\033[1;2:2A\\033[1;2:3A"
                        ":q!aa\\033[113;1:3ué雪界\\033[99;5u"
                        "\\033[99;5:2u\\033[99;5:3u\\033[97;1:3u\\r'); "
                        "got=$(head -c ${#want}); "
                        "if [ \"$got\" = \"$want\" ]; then printf MATCH; fi");
    pid_t pid = n2t_term_pid(t);
    screen s = {0};
    until(t, &s, "READY");
    unsigned copy = N2T_MODIFIER_CTRL | N2T_MODIFIER_SHIFT;
    for (int i = 0; i < 2; i++) {
        send_key(t, 6, i ? N2T_MODIFIER_SUPER : copy, N2T_KEY_ACTION_PRESS);
        n2t_term_cancel_input(t);
        send_key(t, 6, 0, N2T_KEY_ACTION_RELEASE);
    }
    send_key(t, 6, copy, N2T_KEY_ACTION_PRESS);
    assert(!n2t_term_take_selection(t).len);
    send_key(t, 6, copy, N2T_KEY_ACTION_RELEASE);
    n2t_pointer_event drag = {.button = 1, .action = N2T_POINTER_ACTION_PRESS};
    assert(!n2t_term_handle_pointer(t, &drag));
    drag.x = 32;
    drag.action = N2T_POINTER_ACTION_MOVE;
    assert(!n2t_term_handle_pointer(t, &drag));
    for (int i = 0; i < 2; i++) {
        if (i) {
            drag.action = N2T_POINTER_ACTION_RELEASE;
            assert(!n2t_term_handle_pointer(t, &drag));
            assert(n2t_term_take_selection(t).len == 5);
        }
        if (i) copy = N2T_MODIFIER_SUPER;
        send_key(t, 6, copy, N2T_KEY_ACTION_PRESS);
        n2t_bytes data = n2t_term_take_selection(t);
        assert(data.len == 5 && !memcmp(data.data, "READY", 5));
        send_key(t, 6, copy, N2T_KEY_ACTION_REPEAT);
        send_key(t, 6, 0, N2T_KEY_ACTION_RELEASE);
    }
    send_key(t, 0x7004b, N2T_MODIFIER_SHIFT, N2T_KEY_ACTION_PRESS);
    send_key(t, 0x4b, 0, N2T_KEY_ACTION_REPEAT);
    send_key(t, 0x4b, 0, N2T_KEY_ACTION_RELEASE);
    PASTE(N2T_KEY_ACTION_PRESS);
    EVENT(KEY_EVENT, key_event, 25, 0, N2T_KEY_ACTION_RELEASE);
    SOURCE(1, 1, N2T_OP_KEY_EVENT);
    EVENT(KEY_EVENT, key_event, 0x52, N2T_MODIFIER_SHIFT, N2T_KEY_ACTION_PRESS);
    /* Disconnect with keys held, then reuse a slot while viewer 1 still owns Up. */
    for (unsigned viewer = 3; viewer < 67; viewer++) {
        SOURCE(viewer, 1, N2T_OP_KEY_EVENT);
        EVENT(KEY_EVENT, key_event, 0x52, N2T_MODIFIER_SHIFT, N2T_KEY_ACTION_PRESS);
        SOURCE(viewer, 1, 0);
    }
    send_key(t, 0x52, N2T_MODIFIER_SHIFT, N2T_KEY_ACTION_PRESS);
    send_key(t, 0x52, 0, N2T_KEY_ACTION_RELEASE);
    SOURCE(2, 1, N2T_OP_KEY_EVENT);
    EVENT(KEY_EVENT, key_event, 0x52, 0, N2T_KEY_ACTION_PRESS);
    SOURCE(1, 1, N2T_OP_KEY_EVENT);
    EVENT(KEY_EVENT, key_event, 0x52, 0, N2T_KEY_ACTION_REPEAT);
    SOURCE(1, 1, N2T_OP_KEY_EVENT);
    EVENT(KEY_EVENT, key_event, 0x52, 0, N2T_KEY_ACTION_RELEASE);
    SOURCE(2, 1, N2T_OP_KEY_EVENT);
    EVENT(KEY_EVENT, key_event, 0x52, N2T_MODIFIER_SHIFT, N2T_KEY_ACTION_REPEAT);
    SOURCE(2, 1, N2T_OP_KEY_EVENT);
    EVENT(KEY_EVENT, key_event, 0x52, N2T_MODIFIER_SHIFT, N2T_KEY_ACTION_RELEASE);
    send_key(t, 0x33, N2T_MODIFIER_SHIFT, N2T_KEY_ACTION_PRESS);
    assert(!n2t_term_handle_text(t, ":", 1));
    send_key(t, 0x14, 0, N2T_KEY_ACTION_PRESS);
    assert(!n2t_term_handle_text(t, "q", 1));
    send_key(t, 0x1e, N2T_MODIFIER_SHIFT, N2T_KEY_ACTION_PRESS);
    assert(!n2t_term_handle_text(t, "!", 1));
    send_key(t, 0x14, 0, N2T_KEY_ACTION_PRESS); /* AZERTY */
    assert(!n2t_term_handle_text(t, "a", 1));
    send_key(t, 0x14, 0, N2T_KEY_ACTION_REPEAT);
    assert(!n2t_term_handle_text(t, "a", 1));
    send_key(t, 0x14, 0, N2T_KEY_ACTION_RELEASE);
    send_key(t, 0x34, 0, N2T_KEY_ACTION_PRESS); /* dead key */
    send_key(t, 0x08, 0, N2T_KEY_ACTION_PRESS);
    assert(!n2t_term_handle_text(t, "é", strlen("é")));
    assert(!n2t_term_handle_text(t, "雪界", strlen("雪界")));
    /* A sender can include the keyboard page in the HID usage. */
    send_key(t, 0x70006, N2T_MODIFIER_CTRL, N2T_KEY_ACTION_PRESS);
    send_key(t, 0x70006, N2T_MODIFIER_CTRL, N2T_KEY_ACTION_REPEAT);
    send_key(t, 0x70006, N2T_MODIFIER_CTRL, N2T_KEY_ACTION_RELEASE);
    /* Replace blocked slots, then cycle through all typing slots. */
    for (unsigned i = 1; i <= 129; i++) {
        SOURCE(i, 1, N2T_OP_KEY_EVENT);
        EVENT(KEY_EVENT, key_event, 4, 0, N2T_KEY_ACTION_PRESS);
    }
    SOURCE(1, 1, N2T_OP_KEY_EVENT);
    EVENT(KEY_EVENT, key_event, 4, 0, N2T_KEY_ACTION_RELEASE);
    send_key(t, 0x28, 0, N2T_KEY_ACTION_PRESS);
    until(t, &s, NULL);
    assert(contains(&s, "MATCH"));
    finish(t, pid);
}

static void mode_test(void)
{
    n2t_term *t = start("cd /tmp; stty raw -echo min 0 time 5; "
                        "printf '\\033]52;c;Y2xpcA==\\007\\033[?1004;\\0072004h\\033[5nREADY'; "
                        "got=$(dd bs=1 count=23 2>/dev/null); "
                        "want=$(printf '\\033[0n\\033[I\\033[O\\033[200~x\\033[201~'); "
                        "if [ \"$got\" = \"$want\" ]; then "
                        "printf '%s/%s/%s' \"$TERM\" \"$COLORTERM\" \"$N2T_SURFACE_ID\"; fi");
    pid_t pid = n2t_term_pid(t);
    screen s = {0};
    until(t, &s, "READY");
    assert(s.clip && !s.cwd);
#ifdef __linux__
    assert(!strcmp(n2t_term_cwd(t), "/tmp"));
#else
    assert(!strcmp(n2t_term_cwd(t), "/"));
#endif
    assert(!n2t_term_handle_focus(t, true));
    assert(!n2t_term_handle_focus(t, false));
    assert(!n2t_term_paste(t, "x", 1));
    until(t, &s, NULL);
    assert(contains(&s, "xterm-256color/truecolor/42"));
    finish(t, pid);
}

static void paste_gesture_test(void)
{
    n2t_term *t = start("export LC_ALL=C; stty raw -echo; printf '\\033[?2004hREADY'; "
                        "want=$(printf '\\033[200~é\\n界🙂\\033[201~\\033[200~ok\\033[201~雪<_¥=,=()!"
                        "\\033[200~one\\ntwo\\033[201~b'); "
                        "got=$(head -c ${#want}); "
                        "if [ \"$got\" = \"$want\" ]; then printf MATCH; fi");
    pid_t pid = n2t_term_pid(t);
    screen s = {0};
    until(t, &s, "READY");
    assert(!n2t_term_handle_focus(t, true));
    assert(n2t_term_paste(t, "x", SIZE_MAX) == -EINVAL);
    assert(n2t_term_paste(t, "a\0b", 3) == -EINVAL);
    assert(n2t_term_paste(t, "\xf4\x90\x80\x80", 4) == -EINVAL);

    PASTE(N2T_KEY_ACTION_PRESS);
    assert(!n2t_term_handle_focus(t, false));
    assert(!n2t_term_handle_focus(t, true));
    EVENT(TEXT_EDITING, text_editing, {"", 0}, 0, 0);
    TEXT("stale");
    PASTE(N2T_KEY_ACTION_PRESS);
    n2t_term_cancel_input(t); /* Surface detach/reattach. */
    TEXT("detached");
    PASTE(N2T_KEY_ACTION_PRESS);
    n2t_term_cancel_input(t);
    EVENT(KEY_EVENT, key_event, 0xe1, N2T_MODIFIER_SHIFT, N2T_KEY_ACTION_PRESS);
    TEXT("late");
    SOURCE(11, 1, N2T_OP_KEY_EVENT);
    PASTE(N2T_KEY_ACTION_PRESS);
    SOURCE(11, 1, 0);
    SOURCE(11, 2, 0);
    SOURCE(11, 3, N2T_OP_TEXT_INPUT);
    TEXT("late");
    SOURCE(1, 2, N2T_OP_KEY_EVENT);
    PASTE(N2T_KEY_ACTION_PRESS);
    SOURCE(1, 2, 0); /* Modal cancellation, even with another viewer focused. */
    SOURCE(1, 2, N2T_OP_TEXT_INPUT);
    TEXT("modal");
    SOURCE(1, 3, N2T_OP_TEXT_INPUT);
    TEXT("late");
    SOURCE(1, 3, N2T_OP_KEY_EVENT);
    PASTE(N2T_KEY_ACTION_PRESS);
    SOURCE(1, 4, N2T_OP_TEXT_INPUT);
    TEXT("wrong epoch");
    SOURCE(1, 4, N2T_OP_KEY_EVENT);
    PASTE(N2T_KEY_ACTION_PRESS);
    SOURCE(2, 4, N2T_OP_TEXT_INPUT);
    TEXT("wrong viewer");
    PASTE(N2T_KEY_ACTION_REPEAT);
    TEXT("repeat");
    PASTE(N2T_KEY_ACTION_PRESS);
    TEXT("\xed\xa0\x80");
    TEXT("retry");
    PASTE(N2T_KEY_ACTION_PRESS);
    TEXT("");
    TEXT("empty retry");
    SOURCE(1, 5, N2T_OP_KEY_EVENT);
    PASTE(N2T_KEY_ACTION_PRESS);
    SOURCE(1, 5, N2T_OP_TEXT_INPUT);
    TEXT("é\n界🙂");
    SOURCE(1, 5, N2T_OP_TEXT_INPUT);
    TEXT("é\n界🙂");
    PASTE(N2T_KEY_ACTION_PRESS);
    SOURCE(1, 5, N2T_OP_KEY_EVENT);
    PASTE(N2T_KEY_ACTION_RELEASE);
    TEXT("ok"); /* Direct attachment without desktop source tags. */
    PASTE(N2T_KEY_ACTION_PRESS);
    EVENT(TEXT_EDITING, text_editing, {"preedit", 7}, 0, 7);
    TEXT("雪");
    SOURCE(1, 5, N2T_OP_KEY_EVENT);
    PASTE(N2T_KEY_ACTION_PRESS);
    /* Each deferred key needs a fresh viewer while viewer 1's paste is pending. */
    static const struct {
        unsigned id, mods;
        const char *text;
    } keys[] = {
        {0x64, 0, "<"}, {0x87, N2T_MODIFIER_SHIFT, "_"}, {0x89, 0, "¥"},
        {0x67, 0, "="}, {0x85, 0, ","}, {0x86, 0, "="},
        {0xb6, 0, "("}, {0xb7, 0, ")"},
    };
    for (unsigned i = 0; i < sizeof keys / sizeof keys[0]; i++) {
        SOURCE(3 + i, 5, N2T_OP_KEY_EVENT);
        EVENT(KEY_EVENT, key_event, keys[i].id, keys[i].mods, N2T_KEY_ACTION_PRESS);
        SOURCE(3 + i, 5, N2T_OP_TEXT_INPUT);
        EVENT(TEXT_INPUT, text_input, {keys[i].text, strlen(keys[i].text)});
    }
    SOURCE(2, 4, N2T_OP_KEY_EVENT);
    EVENT(KEY_EVENT, key_event, 0x1e, N2T_MODIFIER_SHIFT, N2T_KEY_ACTION_PRESS);
    SOURCE(1, 5, N2T_OP_KEY_EVENT);
    PASTE(N2T_KEY_ACTION_RELEASE);
    SOURCE(2, 4, N2T_OP_TEXT_INPUT);
    TEXT("!");
    SOURCE(1, 5, N2T_OP_TEXT_INPUT);
    TEXT("one\ntwo"); /* Viewer 2's typing must leave viewer 1's paste bracketed. */

    SOURCE(1, 5, N2T_OP_KEY_EVENT);
    PASTE(N2T_KEY_ACTION_PRESS);
    SOURCE(2, 4, N2T_OP_KEY_EVENT);
    EVENT(KEY_EVENT, key_event, 5, 0, N2T_KEY_ACTION_PRESS);
    SOURCE(1, 5, 0);
    SOURCE(1, 5, N2T_OP_TEXT_INPUT);
    TEXT("cancelled");
    SOURCE(2, 4, N2T_OP_TEXT_INPUT);
    TEXT("b");
    until(t, &s, NULL);
    assert(contains(&s, "MATCH"));
    finish(t, pid);
}

static void viewer_input_test(void)
{
    n2t_term *t = start("stty raw -echo; printf '\\033[?2004hREADY'; "
                        "want=$(printf 'aaabc雪\\033[200~b\\033[201~'; "
                        "i=0; while [ $i -lt 64 ]; do "
                        "printf '\\033[200~x\\033[201~'; i=$((i+1)); done); "
                        "IFS= read -r got; if [ \"$got\" = \"$want\" ]; then printf MATCH; fi");
    pid_t pid = n2t_term_pid(t);
    screen s = {0};
    until(t, &s, "READY");
    assert(!n2t_term_handle_focus(t, true));

    /* Viewer 64 occupies the first eviction candidate. */
    for (unsigned i = 1; i <= 64; i++) {
        SOURCE(i, 1, N2T_OP_KEY_EVENT);
        EVENT(KEY_EVENT, key_event, 4, 0, N2T_KEY_ACTION_PRESS);
    }
    SOURCE(65, 1, N2T_OP_POINTER_EVENT);
    SOURCE(66, 1, N2T_OP_SCROLL_EVENT);
    assert(!n2t_term_handle_scroll(t, &(n2t_scroll_event){.dy = 0.5f}));
    SOURCE(66, 1, 0);
    SOURCE(65, 1, N2T_OP_TEXT_INPUT);
    TEXT("bare");
    SOURCE(65, 1, N2T_OP_TEXT_EDITING);
    EVENT(TEXT_EDITING, text_editing, {"", 0}, 0, 0);
    SOURCE(65, 1, N2T_OP_TEXT_EDITING);
    EVENT(TEXT_EDITING, text_editing, {"\xed\xa0\x80", 3}, 0, 0);
    SOURCE(64, 1, N2T_OP_TEXT_INPUT);
    TEXT("a");
    SOURCE(1, 1, 0);
    SOURCE(67, 1, N2T_OP_KEY_EVENT);
    EVENT(KEY_EVENT, key_event, 4, 0, N2T_KEY_ACTION_PRESS);
    SOURCE(64, 1, N2T_OP_TEXT_INPUT);
    TEXT("a");

    /* A missing release must preserve both the next candidate (63) and viewer 65. */
    SOURCE(65, 1, N2T_OP_KEY_EVENT);
    EVENT(KEY_EVENT, key_event, 5, 0, N2T_KEY_ACTION_PRESS);
    SOURCE(64, 1, N2T_OP_KEY_EVENT);
    EVENT(KEY_EVENT, key_event, 4, 0, N2T_KEY_ACTION_RELEASE);
    SOURCE(63, 1, N2T_OP_TEXT_INPUT);
    TEXT("a");
    SOURCE(66, 1, N2T_OP_KEY_EVENT);
    EVENT(KEY_EVENT, key_event, 6, 0, N2T_KEY_ACTION_PRESS);
    SOURCE(65, 1, N2T_OP_TEXT_INPUT);
    TEXT("b");
    SOURCE(66, 1, N2T_OP_TEXT_INPUT);
    TEXT("c");

    SOURCE(64, 1, N2T_OP_TEXT_EDITING);
    EVENT(TEXT_EDITING, text_editing, {"preedit", 7}, 0, 7);
    for (unsigned i = 68; i < 132; i++) {
        SOURCE(i, 1, N2T_OP_KEY_EVENT);
        EVENT(KEY_EVENT, key_event, 4, 0, N2T_KEY_ACTION_PRESS);
    }
    SOURCE(64, 1, N2T_OP_TEXT_INPUT);
    TEXT("雪");

    for (unsigned i = 1; i <= 2; i++) {
        SOURCE(i, 2, N2T_OP_KEY_EVENT);
        PASTE(N2T_KEY_ACTION_PRESS);
    }
    SOURCE(1, 2, 0);
    SOURCE(1, 2, N2T_OP_TEXT_INPUT);
    TEXT("cancelled");
    SOURCE(2, 2, N2T_OP_TEXT_INPUT);
    TEXT("b");
    SOURCE(2, 2, N2T_OP_TEXT_INPUT);
    TEXT("duplicate");

    /* Clearing the preedit frees the only slot left beside 63 pending pastes. */
    SOURCE(66, 3, N2T_OP_TEXT_EDITING);
    EVENT(TEXT_EDITING, text_editing, {"preedit", 7}, 0, 7);
    for (unsigned i = 1; i <= 65; i++) {
        if (i == 64) {
            SOURCE(66, 3, N2T_OP_TEXT_EDITING);
            EVENT(TEXT_EDITING, text_editing, {"", 0}, 0, 0);
        }
        SOURCE(i, 3, N2T_OP_KEY_EVENT);
        PASTE(N2T_KEY_ACTION_PRESS);
    }
    SOURCE(65, 3, N2T_OP_TEXT_INPUT);
    TEXT("overflow");
    for (unsigned i = 1; i <= 64; i++) {
        SOURCE(i, 3, N2T_OP_TEXT_INPUT);
        TEXT("x");
    }
    TEXT("\n");
    until(t, &s, NULL);
    assert(contains(&s, "MATCH"));
    finish(t, pid);

    t = start("stty raw -echo; printf READY; want=$(printf '%063d' 0 | tr 0 a; printf 'bc\\r'); "
              "IFS= read -r got; if [ \"$got\" = \"$want\" ]; then printf MATCH; fi");
    pid = n2t_term_pid(t);
    s = (screen){0};
    until(t, &s, "READY");
    for (unsigned i = 1; i <= 63; i++) {
        SOURCE(i, 1, N2T_OP_KEY_EVENT);
        EVENT(KEY_EVENT, key_event, 4, 0, N2T_KEY_ACTION_PRESS);
        SOURCE(i, 1, N2T_OP_TEXT_INPUT);
        TEXT("a");
    }
    SOURCE(64, 1, N2T_OP_KEY_EVENT);
    EVENT(KEY_EVENT, key_event, 5, 0, N2T_KEY_ACTION_PRESS);
    SOURCE(65, 1, N2T_OP_KEY_EVENT);
    EVENT(KEY_EVENT, key_event, 6, 0, N2T_KEY_ACTION_PRESS);
    SOURCE(64, 1, N2T_OP_TEXT_INPUT);
    TEXT("b");
    SOURCE(65, 1, N2T_OP_TEXT_INPUT);
    TEXT("c");

    /* Enter needs no commit slot, even when every viewer is composing. */
    for (unsigned i = 1; i <= 64; i++) {
        SOURCE(i, 1, N2T_OP_TEXT_EDITING);
        EVENT(TEXT_EDITING, text_editing, {"preedit", 7}, 0, 7);
    }
    SOURCE(65, 1, N2T_OP_KEY_EVENT);
    EVENT(KEY_EVENT, key_event, 0x28, 0, N2T_KEY_ACTION_PRESS);
    TEXT("\n");
    until(t, &s, NULL);
    assert(contains(&s, "MATCH"));
    finish(t, pid);

    t = start("stty raw -echo; printf READY; want=$(printf '%064d' 0 | tr 0 x; printf abc); "
              "IFS= read -r got; if [ \"$got\" = \"$want\" ]; then printf MATCH; fi");
    pid = n2t_term_pid(t);
    s = (screen){0};
    until(t, &s, "READY");
    assert(!n2t_term_handle_focus(t, true));
    for (unsigned i = 1; i <= 64; i++) {
        SOURCE(i, 1, N2T_OP_TEXT_INPUT);
        TEXT("x");
        SOURCE(i, 1, 0);
    }
    SOURCE(65, 1, N2T_OP_TEXT_INPUT);
    TEXT("a");
    SOURCE(65, 1, 0);
    SOURCE(65, 1, N2T_OP_TEXT_INPUT);
    TEXT("stale");
    assert(!n2t_term_handle_focus(t, false));
    assert(!n2t_term_handle_focus(t, true));
    SOURCE(65, 2, N2T_OP_TEXT_INPUT);
    TEXT("b");
    SOURCE(65, 2, N2T_OP_TEXT_INPUT);
    TEXT("c");
    TEXT("\n");
    until(t, &s, NULL);
    assert(contains(&s, "MATCH"));
    finish(t, pid);

    t = start("stty raw -echo; printf READY; IFS= read -r got; "
              "if [ \"$got\" = abc ]; then printf MATCH; fi");
    pid = n2t_term_pid(t);
    s = (screen){0};
    until(t, &s, "READY");
    assert(!n2t_term_handle_focus(t, true));
    for (unsigned i = 1; i <= 64; i++) {
        SOURCE(i, 1, N2T_OP_KEY_EVENT);
        PASTE(N2T_KEY_ACTION_PRESS);
        SOURCE(i, 1, 0);
    }
    SOURCE(65, 1, N2T_OP_TEXT_INPUT);
    TEXT("");
    SOURCE(66, 1, N2T_OP_TEXT_INPUT);
    TEXT("abc");
    SOURCE(1, 2, N2T_OP_TEXT_INPUT);
    TEXT("late");
    TEXT("\n");
    until(t, &s, NULL);
    assert(contains(&s, "MATCH"));
    finish(t, pid);

    t = start("stty raw -echo; printf '\\033[>3uREADY'; want=$(printf '\\rb||'); "
              "IFS= read -r got; if [ \"$got\" = \"$want\" ]; then printf MATCH; fi");
    pid = n2t_term_pid(t);
    s = (screen){0};
    until(t, &s, "READY");
    assert(!n2t_term_handle_focus(t, true));

    /* Silent controls and encoded Enter must leave the waiting commit intact. */
    for (unsigned i = 1; i <= 63; i++) {
        SOURCE(i, 1, N2T_OP_TEXT_EDITING);
        EVENT(TEXT_EDITING, text_editing, {"preedit", 7}, 0, 7);
    }
    SOURCE(64, 1, N2T_OP_KEY_EVENT);
    EVENT(KEY_EVENT, key_event, 5, 0, N2T_KEY_ACTION_PRESS);
    SOURCE(66, 1, N2T_OP_KEY_EVENT);
    EVENT(KEY_EVENT, key_event, 0x39, 0, N2T_KEY_ACTION_PRESS);
    SOURCE(66, 1, N2T_OP_KEY_EVENT);
    EVENT(KEY_EVENT, key_event, 0x88, 0, N2T_KEY_ACTION_PRESS); /* Kana */
    SOURCE(66, 1, N2T_OP_KEY_EVENT);
    EVENT(KEY_EVENT, key_event, 0x90, 0, N2T_KEY_ACTION_PRESS); /* Hangul */
    SOURCE(66, 1, N2T_OP_KEY_EVENT);
    EVENT(KEY_EVENT, key_event, 0x9a, 0, N2T_KEY_ACTION_PRESS); /* SysReq */
    SOURCE(66, 1, N2T_OP_KEY_EVENT);
    EVENT(KEY_EVENT, key_event, 0xbb, 0, N2T_KEY_ACTION_PRESS); /* Keypad Backspace */
    SOURCE(65, 1, N2T_OP_KEY_EVENT);
    EVENT(KEY_EVENT, key_event, 0x28, 0, N2T_KEY_ACTION_PRESS);
    SOURCE(64, 1, N2T_OP_TEXT_INPUT);
    TEXT("b");
    TEXT("|");

    /* With all 64 composing, Kitty must see neither paste text nor release. */
    SOURCE(64, 1, N2T_OP_TEXT_EDITING);
    EVENT(TEXT_EDITING, text_editing, {"preedit", 7}, 0, 7);
    SOURCE(65, 1, N2T_OP_KEY_EVENT);
    PASTE(N2T_KEY_ACTION_PRESS);
    SOURCE(65, 1, N2T_OP_TEXT_INPUT);
    TEXT("blocked");
    SOURCE(65, 1, N2T_OP_KEY_EVENT);
    PASTE(N2T_KEY_ACTION_RELEASE);
    TEXT("|\n");
#undef TEXT
#undef PASTE
#undef SOURCE
#undef EVENT
    until(t, &s, NULL);
    assert(contains(&s, "MATCH"));
    finish(t, pid);
}

static void blocked_paste_test(void)
{
    /* Stop before reading so the first paste leaves a partial PTY write.
     * The status query on resume must be answered behind all user input. */
    n2t_term *t = start("export LC_ALL=C; stty raw -echo; printf '\\033[?1004;2004hREADY'; kill -STOP $$; "
                        "printf '\\033[5n'; "
                        "want=$(printf '\\033[200~'; head -c 262144 /dev/zero | tr '\\000' x; "
                        "printf '\\033[201~\\033[O雪\\033[200~界 \\n\\033[201~\\033[0n'); "
                        "got=$(head -c ${#want}); "
                        "if [ \"$got\" = \"$want\" ]; then printf MATCH; fi");
    pid_t pid = n2t_term_pid(t);
    screen s = {0};
    until(t, &s, "READY");
    int status;
    assert(waitpid(pid, &status, WUNTRACED) == pid && WIFSTOPPED(status));
    char *bytes = malloc(262144);
    assert(bytes);
    memset(bytes, 'x', 262144);
    assert(!n2t_term_paste(t, bytes, 262144));
    free(bytes);
    assert(n2t_term_want_write(t));
    assert(!n2t_term_handle_focus(t, false));
    assert(!n2t_term_handle_text(t, "雪", strlen("雪")));
    const char paste[] = "界\033\n";
    assert(!n2t_term_paste(t, paste, sizeof paste - 1));
    assert(!memcmp(paste, "界\033\n", sizeof paste));
    assert(!kill(pid, SIGCONT));
    until(t, &s, NULL);
    assert(contains(&s, "MATCH") && !n2t_term_want_write(t));
    finish(t, pid);
}

static void input_pressure_test(void)
{
    /* A stopped reader must pause dispatch, but the PTY remains pollable
     * for output and writable again once the child resumes. */
    n2t_term *t = start("stty raw -echo; printf READY; kill -STOP $$; "
                        "printf READING; head -c 9437184 | wc -c; "
                        "head -c 3; printf DONE");
    pid_t pid = n2t_term_pid(t);
    screen s = {0};
    until(t, &s, "READY");
    int status;
    assert(waitpid(pid, &status, WUNTRACED) == pid && WIFSTOPPED(status));
    size_t len = 9 * 1024 * 1024;
    char *bytes = malloc(len);
    assert(bytes);
    memset(bytes, 'x', len);
    assert(!n2t_term_input_paused(t));
    assert(!n2t_term_paste(t, bytes, len));
    free(bytes);
    assert(n2t_term_input_paused(t));
    assert(!kill(pid, SIGCONT));
    until(t, &s, "READING");
    for (int i = 0; i < 10000 && n2t_term_want_write(t); i++) {
        struct pollfd fd = {n2t_term_fd(t), POLLOUT, 0};
        assert(poll(&fd, 1, 2000) > 0);
        bool dirty, title, cwd;
        n2t_bytes clip;
        assert(!n2t_term_poll_pty(t, &dirty, &title, &cwd, &clip));
        assert(!clip.data);
        if (dirty) render(t, &s);
    }
    assert(!n2t_term_want_write(t) && !n2t_term_input_paused(t));
    assert(!n2t_term_handle_text(t, "end", 3));
    until(t, &s, NULL);
    assert(contains(&s, "9437184") && contains(&s, "endDONE"));
    finish(t, pid);
}

static void concurrent_test(void)
{
    n2t_term *a = start("stty raw -echo; printf READY; "
                        "head -c 262144 | wc -c; printf DONE");
    n2t_term *b = start("printf SECOND; read line; printf 'got-%s' \"$line\"");
    pid_t pa = n2t_term_pid(a), pb = n2t_term_pid(b);
    screen sa = {0}, sb = {0};
    until(a, &sa, "READY");
    char *bytes = malloc(262144);
    assert(bytes);
    memset(bytes, 'x', 262144);
    assert(!n2t_term_handle_text(a, bytes, 262144));
    free(bytes);
    until(b, &sb, "SECOND");
    assert(!n2t_term_handle_focus(b, true));
    assert(!n2t_term_paste(b, "ok\n", 3));
    until(b, &sb, NULL);
    assert(contains(&sb, "got-ok"));
    finish(b, pb);
    until(a, &sa, NULL);
    assert(contains(&sa, "262144") && contains(&sa, "DONE"));
    finish(a, pa);
}

static void title_pressure_test(void)
{
    n2t_transport *a, *b;
    assert(!n2t_transport_socketpair(&a, &b));
    n2t_client *sender = n2t_client_from_transport(a);
    n2t_client *peer = n2t_client_from_transport(b);
    assert(sender && peer);
    bool pending = true;
    assert(!n2t_term_queue_title(sender, 42, "first", &pending, false));
    assert(!pending);
    /* Withhold the flush to model a blocked transport. */
    for (int i = 0; i < 1000; i++) {
        pending = true;
        assert(!n2t_term_queue_title(sender, 42, "obsolete", &pending, false));
        assert(pending);
    }
    assert(!n2t_client_flush(sender, 1000));
    assert(!n2t_term_queue_title(sender, 42, "latest", &pending, false));
    assert(!pending);
    pending = true;
    assert(!n2t_term_queue_title(sender, 42, "", &pending, true));
    assert(!pending && !n2t_client_flush(sender, 1000));
    const char *expected[] = {"first", "latest", ""};
    for (size_t i = 0; i < sizeof expected / sizeof *expected; i++) {
        assert(n2t_client_step(peer, 1000) == 1);
        n2t_header h;
        const uint8_t *p;
        size_t n;
        int fd;
        assert(n2t_client_poll_frame(peer, &h, &p, &n, &fd) == 1);
        assert(h.opcode == N2T_OP_SURFACE_TITLE && h.target_id == 42 && fd == -1);
        n2t_surface_title title;
        assert(n2t_decode_surface_title(&title, p, n) == (int)n);
        assert(title.title.len == strlen(expected[i]));
        if (title.title.len) assert(!memcmp(title.title.data, expected[i], title.title.len));
    }
    assert(!n2t_client_step(peer, 0));
    n2t_client_destroy(peer);
    n2t_client_destroy(sender);
}

static void held_slave_test(void)
{
#ifdef TIOCGPTPEER
    n2t_term *t = start("stty -echo; printf READY; kill -STOP $$; printf 'FINAL\\033]2;done\\007'");
    pid_t pid = n2t_term_pid(t);
    screen s = {0};
    until(t, &s, "READY");
    int status;
    assert(waitpid(pid, &status, WUNTRACED) == pid && WIFSTOPPED(status));
    int master = n2t_term_fd(t);
    int exit_fd = n2t_term_exit_fd(t);
    if (exit_fd >= 0) {
        /* Model a background job holding the slave without writing to it. */
        int slave = ioctl(master, TIOCGPTPEER, O_RDWR | O_NOCTTY | O_CLOEXEC);
        assert(slave >= 0);
        assert(fcntl(exit_fd, F_GETFD) & FD_CLOEXEC);
        struct pollfd child = {exit_fd, POLLIN, 0};
        assert(!poll(&child, 1, 0));
        assert(!kill(pid, SIGCONT));
        assert(poll(&child, 1, 2000) == 1 && (child.revents & POLLIN));
        until(t, &s, "FINAL");
        assert(!s.eof && s.title && !strcmp(n2t_term_title(t), "done"));
        struct pollfd pty = {master, POLLIN, 0};
        assert(!poll(&pty, 1, 0));
        finish(t, pid);
        close(slave);
    } else {
        assert(!kill(pid, SIGCONT));
        until(t, &s, NULL);
        assert(contains(&s, "FINAL"));
        finish(t, pid);
    }
#endif
}

#ifdef __linux__
static void foreground_test(void)
{
    n2t_term *t = start("set -m; printf 'shell\\tname' > /proc/self/comm; "
                        "sh -c 'printf CHILD; read line'; printf PARENT; read line");
    screen s = {0};
    char name[33];
    until(t, &s, "CHILD");
    /* The managed launch lookup needs the shell, even with a foreground job. */
    FILE *children = fopen("/proc/thread-self/children", "re");
    int shell;
    assert(children && fscanf(children, "%d", &shell) == 1);
    fclose(children);
    assert(shell == n2t_term_pid(t) && getsid(shell) == shell);
    assert(n2t_term_tab_label(t, name, sizeof name) && !strcmp(name, "sh"));
    assert(!n2t_term_handle_text(t, "\n", 1));
    until(t, &s, "PARENT");
    assert(n2t_term_tab_label(t, name, sizeof name) && !strcmp(name, "shell name"));
    n2t_term_destroy(t);

    t = start("set -m; printf ROOT; read line; sh -c 'printf JOB; read line'; "
              "cd /tmp; printf MOVED; read line");
    s = (screen){0};
    until(t, &s, "ROOT");
    assert(n2t_term_tab_label(t, name, sizeof name) && !strcmp(name, "root"));
    assert(!n2t_term_handle_text(t, "\n", 1));
    until(t, &s, "JOB");
    assert(n2t_term_tab_label(t, name, sizeof name) && !strcmp(name, "sh"));
    assert(!n2t_term_handle_text(t, "\n", 1));
    until(t, &s, "MOVED");
    assert(n2t_term_tab_label(t, name, sizeof name) && !strcmp(name, "tmp"));
    n2t_term_destroy(t);
}
#endif

static void cleanup_test(void)
{
    n2t_pty p;
    assert(n2t_pty_spawn(NULL, "/nonexistent/n2t-shell", NULL, 80, 24, &p) == -ENOENT);
    assert(n2t_pty_spawn("/dev/null", "/bin/sh", NULL, 80, 24, &p) == -ENOTDIR);
    n2t_term *t = start("trap '' HUP TERM; printf READY; read line");
    pid_t pid = n2t_term_pid(t);
    screen s = {0};
    until(t, &s, "READY");
    n2t_term_destroy(t);
    reaped(pid);
}

#ifdef __linux__
static n2t_bytes next_message(n2t_client *viewer, uint16_t op, uint32_t *surface)
{
    for (;;) {
        n2t_header h;
        const uint8_t *p;
        size_t len;
        int fd;
        assert(n2t_client_step(viewer, 3000) == 1);
        assert(n2t_client_poll_frame(viewer, &h, &p, &len, &fd) == 1 && fd < 0);
        assert(h.opcode != N2T_OP_ERROR);
        if (h.opcode == N2T_OP_FRAME_COMMIT) {
            n2t_frame_commit m;
            assert(n2t_decode_frame_commit(&m, p, len) > 0);
            assert(!n2t_client_frame_ack(viewer, h.target_id, m.sequence, 4));
        }
        if (h.opcode == op) {
            *surface = h.target_id;
            return (n2t_bytes){p, len};
        }
    }
}

static void clipboard_test(const char *binary, const char *env, const char *flag, bool automatic)
{
    const char *slash = strrchr(binary, '/');
    char server[4096];
    snprintf(server, sizeof server, "%.*s/n2t-server", slash ? (int)(slash - binary) : 1,
             slash ? binary : ".");
    if (access(server, X_OK)) return; /* Standalone test_term builds only the terminal. */
    char dir[] = "/tmp/n2t-term-XXXXXX", path[128], uri[160];
    assert(mkdtemp(dir));
    snprintf(path, sizeof path, "%s/n2t.sock", dir);
    snprintf(uri, sizeof uri, "unix://%s", path);
    pid_t pid = fork();
    assert(pid >= 0);
    if (!pid) {
        prctl(PR_SET_PDEATHSIG, SIGTERM);
        execl(server, server, "--socket", path, NULL);
        _exit(1);
    }
    n2t_client *v = NULL;
    for (int i = 0; i < 500 && !v; i++) {
        usleep(10000);
        v = n2t_client_connect_unix(path);
    }
    assert(v && !n2t_client_handshake(v, N2T_CLIENT_ROLE_VIEWER, N2T_CAP_DRAW_LIST, "term-test"));
    assert(!n2t_client_session_create(v, "test"));
    uint32_t id;
    n2t_bytes b = next_message(v, N2T_OP_SESSION_CREATE, &id);
    n2t_session_create session;
    assert(n2t_decode_session_create(&session, b.data, b.len) > 0);
    char sid[16];
    snprintf(sid, sizeof sid, "%u", session.session_id);
    pid_t term = fork();
    assert(term >= 0);
    if (!term) {
        prctl(PR_SET_PDEATHSIG, SIGTERM);
        /* OSC 52 is denied before focus. The later mouse copy must still work. */
        setenv("PS1", "\033]52;c;Y2xpcA==\007READY", 1);
        unsetenv("ENV");
        if (env) setenv("N2T_TERM_COPY_ON_SELECT", env, 1);
        else unsetenv("N2T_TERM_COPY_ON_SELECT");
        execl(binary, binary, "--connect", uri, "--session", sid, "--shell", "/bin/sh",
              "--cell-w", "8", "--cell-h", "16", flag, NULL);
        _exit(1);
    }
    screen s = {0};
    do {
        decode_screen(next_message(v, N2T_OP_DRAW_LIST, &id), &s);
    } while (!contains(&s, "READY"));
    const char *mime = "text/plain;charset=utf-8";
    assert(!n2t_client_send_focus(v, id, true));
    assert(!n2t_client_clipboard_set(v, id, mime, (n2t_bytes){(uint8_t *)"old", 3}));
    assert(!n2t_client_send_pointer(v, id, &(n2t_pointer_event){0, 0, 1, N2T_POINTER_ACTION_PRESS, 0}));
    assert(!n2t_client_send_pointer(v, id, &(n2t_pointer_event){32, 0, 1, N2T_POINTER_ACTION_RELEASE, 0}));
    n2t_clipboard_data clip;
    if (!automatic) {
        /* The highlighted frame follows any automatic clipboard publication. */
        decode_screen(next_message(v, N2T_OP_DRAW_LIST, &id), &s);
        assert(!n2t_client_clipboard_get(v, id, mime));
        b = next_message(v, N2T_OP_CLIPBOARD_DATA, &id);
        assert(n2t_decode_clipboard_data(&clip, b.data, b.len) > 0);
        assert(clip.data.len == 3 && !memcmp(clip.data.data, "old", 3));
        n2t_key_event copy = {.hid_usage = 6, .modifiers = N2T_MODIFIER_SUPER, .action = N2T_KEY_ACTION_PRESS};
        assert(!n2t_client_send_key(v, id, &copy));
    }
    for (int i = 0; i < 100; i++) {
        assert(!n2t_client_clipboard_get(v, id, mime));
        b = next_message(v, N2T_OP_CLIPBOARD_DATA, &id);
        assert(n2t_decode_clipboard_data(&clip, b.data, b.len) > 0);
        if (clip.data.len == 5) break;
        usleep(10000);
    }
    assert(clip.data.len == 5 && !memcmp(clip.data.data, "READY", 5));
    if (!automatic) {
        /* No history or PTY output. Shift+Home still needs to clear the highlight. */
        n2t_key_event home = {.hid_usage = 0x4a, .modifiers = N2T_MODIFIER_SHIFT, .action = N2T_KEY_ACTION_PRESS};
        assert(!n2t_client_send_key(v, id, &home));
        decode_screen(next_message(v, N2T_OP_DRAW_LIST, &id), &s);
        assert(contains(&s, "READY"));
    }
    assert(!n2t_client_send_text(v, id, "exit\n") && !n2t_client_flush(v, 1000));
    int status;
    assert(waitpid(term, &status, 0) == term && status == 0);
    n2t_client_destroy(v);
    assert(!kill(pid, SIGTERM) && waitpid(pid, &status, 0) == pid);
    assert(!rmdir(dir));
}
#endif

static void help_test(const char *binary)
{
    int fds[2];
    assert(!pipe(fds));
    pid_t pid = fork();
    assert(pid >= 0);
    if (!pid) {
        close(fds[0]);
        assert(dup2(fds[1], STDOUT_FILENO) >= 0);
        close(fds[1]);
        execl(binary, binary, "--help", (char *)NULL);
        _exit(127);
    }
    close(fds[1]);
    char buf[4096] = {0};
    size_t used = 0;
    ssize_t n;
    while ((n = read(fds[0], buf + used, sizeof buf - 1 - used)) > 0) used += n;
    assert(!n);
    close(fds[0]);
    int status;
    assert(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && !WEXITSTATUS(status));
    assert(strstr(buf, "--copy-on-select") && strstr(buf, "--no-copy-on-select"));
    assert(strstr(buf, "--connect") && strstr(buf, "--shell") && strstr(buf, "--cell-h"));
}

int main(int argc, char **argv)
{
    int count = fd_count();
    defaults_test();
    streaming_selection(false);
    streaming_selection(true);
    interrupted_selection();
    wrapped_selection();
    shell_test();
    retained_frame_test();
    selection_repaint_test(false);
    selection_repaint_test(true);
    live_config_test();
    theme_frame_test();
    background_frame_test();
    repeated_frame_test();
    kitty_graphics_test();
    sync_output_test(false, false);
    sync_output_test(true, false);
    sync_output_test(false, true);
    burst_frame_test();
    frame_budget_test();
    click_test(false);
    click_test(true);
    held_click_test();
    scroll_test();
    scroll_report_test();
    capture_test();
    interrupt_test();
    keyboard_test();
    mode_test();
    paste_gesture_test();
    viewer_input_test();
    blocked_paste_test();
    input_pressure_test();
    concurrent_test();
    title_pressure_test();
    held_slave_test();
#ifdef __linux__
    foreground_test();
    const char *binary = argc > 1 ? argv[1] : "build/n2t-term";
    clipboard_test(binary, NULL, NULL, true);
    clipboard_test(binary, "false", NULL, false);
    clipboard_test(binary, "0", NULL, false);
    clipboard_test(binary, "0", "--copy-on-select", true);
    clipboard_test(binary, "true", "--no-copy-on-select", false);
    clipboard_test(binary, "1", NULL, true);
#endif
    cleanup_test();
    help_test(argc > 1 ? argv[1] : "build/n2t-term");
    assert(fd_count() == count);
    assert(waitpid(-1, NULL, WNOHANG) == -1 && errno == ECHILD);
    puts("test_term: ok");
    return 0;
}
