#undef NDEBUG
#define _GNU_SOURCE
#include "n2t_client.h"
#include "n2t_keymap.h"
#include "capture_probe.h"
#include <X11/XKBlib.h>
#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/keysym.h>
#include <assert.h>
#include <errno.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <utf8proc/utf8proc.h>

static unsigned tiles, flushes;
static uint32_t pixels[960 * 640];

static int check_tile(n2t_client *client, uint32_t target, const n2t_raster_tile *tile, uint16_t codec) {
    assert(!client && target == 1 && !codec);
    assert(tile->x == (int)(tiles % 960) && tile->y == (int)(tiles / 960));
    assert(tile->w == 1 && tile->h == 1 && tile->stride == 4 && tile->pixels.len == 4);
    assert(!memcmp(tile->pixels.data, &pixels[tiles], 4));
    tiles++;
    return 0;
}

#define N2T_X11_TEST_TILES
#define n2t_client_get_info(c) (&(n2t_client_info){.max_payload_len = 30})
#define n2t_client_send_raster_tile check_tile
#define n2t_client_flush(c, timeout) (++flushes, 0)
#include "../plugins/x11/main.c"
#undef n2t_client_flush
#undef n2t_client_send_raster_tile
#undef n2t_client_get_info

static void test_tile_budget(void) {
    for (unsigned i = 0; i < 960 * 640; i++) pixels[i] = i;
    assert(!send_tiles(NULL, 1, 0, (const uint8_t *)pixels, 0, 0, 960, 640));
    assert(tiles == 960 * 640 && flushes == 4);
}

static int app(bool small) {
    const char *name = getenv("DISPLAY");
    char tail;
    int display;
    assert(name && sscanf(name, ":%d%c", &display, &tail) == 1 && display >= 100 && display <= 999);
    assert(!getenv("WAYLAND_DISPLAY") && !getenv("WAYLAND_SOCKET") && getpgrp() == getpid());
    assert(!getenv("LIBVA_DRIVER_NAME") && !getenv("VDPAU_DRIVER"));
    assert(write(1, &display, sizeof display) == sizeof display);
    const char *path = getenv("XAUTHORITY");
    struct stat st;
    assert(path && !stat(path, &st) && S_ISREG(st.st_mode) && (st.st_mode & 0777) == 0600);
    char auth[64] = {0};
    assert(strlen(path) < sizeof auth);
    strcpy(auth, path);
    assert(write(1, auth, sizeof auth) == sizeof auth);
    // Leave a helper in the app group to exercise descendant cleanup.
    pid_t helper = fork();
    assert(helper >= 0);
    if (!helper) {
        signal(SIGTERM, SIG_IGN);
        for (;;) pause();
    }
    pid_t bridge = getppid();
    pid_t parent = fork();
    assert(parent >= 0);
    if (!parent) {
        pid_t self = getpid();
        pid_t orphan = fork();
        assert(orphan >= 0);
        if (!orphan) {
            while (getppid() == self) usleep(1000);
            assert(getppid() == bridge);
            orphan = getpid();
            assert(write(1, &orphan, sizeof orphan) == sizeof orphan);
        }
        _exit(0);
    }
    assert(waitpid(parent, NULL, 0) == parent);
    Display *d = XOpenDisplay(name);
    assert(d);
    Window w = XCreateSimpleWindow(d, DefaultRootWindow(d), 2, 3, 10, 10, 1, 0, 0x123456);
    XStoreName(d, w, small ? "1234567890123456789012345☃" : "x11-test-title");
    XSelectInput(d, w, StructureNotifyMask | KeyPressMask | KeyReleaseMask | ButtonPressMask | ButtonReleaseMask);
    XMapWindow(d, w);
    Window dialog = XCreateSimpleWindow(d, DefaultRootWindow(d), 3, 4, 12, 10, 1, 0, 0);
    XSetTransientForHint(d, dialog, w);
    XSelectInput(d, dialog, FocusChangeMask);
    bool maximized = false, resized = false, key = false, click = false, wheel = false;
    unsigned q_count = 0, q_releases = 0, text_count = 0, down = 0;
    bool grown = false, moved = false, refitted = false, dialog_focused = false;
    while (!(q_count == 4 && text_count == 4 && dialog_focused && refitted && resized && key && click && wheel)) {
        XEvent e;
        XNextEvent(d, &e);
        if (e.type == MappingNotify) XRefreshKeyboardMapping(&e.xmapping);
        if (e.type == KeyPress && q_count == 3) {
            static const KeySym expected[] = {XK_b, XK_x, XK_y, 0x1002603};
            KeySym sym = XLookupKeysym(&e.xkey, 0);
            if (sym == XK_b || sym == XK_x || sym == XK_y || sym == 0x1002603) {
                assert(text_count < 4 && sym == expected[text_count]);
                assert(!(e.xkey.state & (ShiftMask | ControlMask | Mod1Mask | Mod4Mask | Mod5Mask)));
                text_count++;
            }
        }
        if (e.type == ConfigureNotify) {
            XConfigureEvent c = e.xconfigure;
            if (c.width == 64 && c.height == 48) maximized = true;
            if (c.x == 7 && c.y == 8 && c.width == 20 && c.height == 15) moved = true;
            if (c.width == 128 && c.height == 96) {
                assert(!c.x && !c.y && !c.border_width);
                grown = true;
            }
            if (c.width == 48 && c.height == 32) {
                assert(grown && !c.x && !c.y && !c.border_width);
                resized = true;
                if (moved) {
                    assert(!refitted);
                    refitted = true;
                    XMapWindow(d, dialog);
                }
            }
        }
        if (e.type == FocusIn && e.xfocus.window == dialog) {
            XWindowAttributes a;
            assert(XGetWindowAttributes(d, dialog, &a));
            assert(a.x == 3 && a.y == 4 && a.width == 12 && a.height == 10 && a.border_width == 1);
            assert(XGetWindowAttributes(d, DefaultRootWindow(d), &a) && a.width == 48 && a.height == 32);
            dialog_focused = true;
        }
        if (e.type == KeyPress && XLookupKeysym(&e.xkey, 0) == XK_q) {
            static const unsigned states[] = {0, Mod5Mask, Mod5Mask | ShiftMask, Mod5Mask | ShiftMask};
            assert(e.xkey.keycode == 38 && q_count < 4);
            assert((e.xkey.state & (ShiftMask | Mod1Mask | Mod5Mask)) == states[q_count]);
            q_count++;
        }
        if (e.type == KeyPress && XLookupKeysym(&e.xkey, 0) == XK_a) {
            assert(maximized && (e.xkey.state & ShiftMask) && !key);
            key = true;
            GC gc = DefaultGC(d, 0);
            XSetForeground(d, gc, 0xabcdef);
            const char *updated = small ? "updated-12345678901234567☃" : "updated";
            XChangeProperty(d, w, XInternAtom(d, "_NET_WM_NAME", False), XInternAtom(d, "UTF8_STRING", False),
                            8, PropModeReplace, (unsigned char *)updated, strlen(updated));
            XFillRectangle(d, w, gc, 4, 5, 13, 9);
        }
        if (e.type == KeyRelease && XLookupKeysym(&e.xkey, 0) == XK_q) q_releases++;
        if (e.type == ButtonPress && e.xbutton.button == 5) down++;
        if (e.type == ButtonPress && e.xbutton.button == 4) wheel = true;
        if (e.type == ButtonRelease && e.xbutton.button == 1) {
            assert(grown && resized && q_releases == 4 && down == 32 && wheel);
            click = e.xbutton.x == 4 && e.xbutton.y == 5 && (e.xbutton.state & Button1Mask);
            XMoveResizeWindow(d, w, 7, 8, 20, 15);
        }
    }
    XCloseDisplay(d);
    return 0;
}

static void rectangle(int x, int y, unsigned w, unsigned h, const char *rgba) {
    for (unsigned col = 0, row = 0; row < h;) {
        n2t_raster_tile t = next_tile();
        assert(t.x == x + (int)col && t.y == y + (int)row);
        assert(t.w && t.w <= w - col && t.h && t.h <= h - row && (t.w == w || t.h == 1));
        for (unsigned i = 0; i < t.w * t.h; i++) assert(!memcmp(t.pixels.data + i * 4, rgba, 4));
        col += t.w;
        if (col == w) {
            col = 0;
            row += t.h;
        }
    }
    next_message(N2T_OP_FRAME_COMMIT, true);
}

static KeySym next_press(Display *d) {
    for (;;) {
        XEvent e;
        XNextEvent(d, &e);
        if (e.type == MappingNotify) XRefreshKeyboardMapping(&e.xmapping);
        if (e.type == KeyPress) return XLookupKeysym(&e.xkey, 0);
    }
}

static void exhaust_spares(Display *d, Window window) {
    XSelectInput(d, window, KeyPressMask);
    XSync(d, False);
    // Keep every physical layout key populated so empty non-modifiers are spares.
    uint8_t levels[N2T_LAYOUT_BYTES] = {'b'};
    for (unsigned i = 1; i < N2T_LAYOUT_KEYS; i++) levels[16 * i] = 'x';
    assert(!n2t_client_send_keymap(viewer, id, &(n2t_keymap){{levels, sizeof levels}}));
    assert(!n2t_client_send_text(viewer, id, "b") && !n2t_client_flush(viewer, 1000));
    assert(next_press(d) == XK_b && XKeysymToKeycode(d, XK_b) == 38);

    XkbDescPtr map = XkbGetMap(d, XkbAllClientInfoMask, XkbUseCoreKbd);
    assert(map && map->map && map->map->modmap);
    unsigned spares = 0;
    for (int k = map->min_key_code; k <= map->max_key_code; k++) {
        bool empty = !map->map->modmap[k];
        for (int j = 0; j < XkbKeyNumSyms(map, k); j++)
            if (XkbKeySym(map, k, j) != NoSymbol) empty = false;
        if (empty) spares++;
    }
    XkbFreeKeyboard(map, XkbAllComponentsMask, True);
    assert(spares > 0);
    enum { first = 0x4e00, sym = 0x1000000 | first };
    uint8_t text[3 * (256 + 2) + 1] = {0};
    for (unsigned i = 0; i < spares + 2; i++) {
        assert(!XKeysymToKeycode(d, sym + i));
        assert(utf8proc_encode_char(first + i, text + 3 * i) == 3);
    }
    assert(!n2t_client_send_text(viewer, id, (char *)text));
    // The two overflow symbols must be skipped before the repeat and mapped key.
    assert(!n2t_client_send_text(viewer, id, "一b") && !n2t_client_flush(viewer, 1000));
    for (unsigned i = 0; i < spares; i++) assert(next_press(d) == sym + i);
    assert(next_press(d) == sym);
    assert(next_press(d) == XK_b);
    printf("X11 used %u spare keycodes, dropped U+%04X and U+%04X\n", spares, first + spares, first + spares + 1);
}

static void check_spare_warning(const char *dir) {
    char path[128], line[4096];
    snprintf(path, sizeof path, "%s/n2t/n2t.log", dir);
    FILE *log = fopen(path, "r");
    assert(log);
    unsigned warnings = 0;
    while (fgets(line, sizeof line, log))
        if (strstr(line, "n2t-x11 WARN no spare X11 keycode, skipping text symbol")) warnings++;
    assert(!ferror(log) && warnings == 1);
    fclose(log);
    assert(!unlink(path));
    snprintf(path, sizeof path, "%s/n2t/n2t.log.lock", dir);
    assert(!unlink(path));
    snprintf(path, sizeof path, "%s/n2t/crash.log", dir);
    assert(!unlink(path));
    snprintf(path, sizeof path, "%s/n2t", dir);
    assert(!rmdir(path));
}

static void detach_surface(int fd) {
    struct pollfd ack = {fd, POLLIN, 0};
    assert(poll(&ack, 1, 0) == 0);
    assert(!n2t_client_surface_detach(viewer, id) && !n2t_client_flush(viewer, 1000));
    uint32_t hidden;
    assert(poll(&ack, 1, 5000) == 1 && read(fd, &hidden, sizeof hidden) == sizeof hidden && hidden == id);
}

static void exercise(const char *self, const char *codec, bool interrupt, const char *limit) {
    char dir[] = "/tmp/n2t-x11-XXXXXX";
    assert(mkdtemp(dir) && !setenv("XDG_RUNTIME_DIR", dir, 1));
    char path[128];
    snprintf(path, sizeof path, "%s/n2t.sock", dir);
    pid_t server = fork();
    assert(server >= 0);
    if (!server) {
        prctl(PR_SET_PDEATHSIG, SIGTERM);
        if (limit)
            execl(BIN_DIR "/n2t-server", "n2t-server", "--socket", path, "--max-payload-len", limit, NULL);
        else execl(BIN_DIR "/n2t-server", "n2t-server", "--socket", path, NULL);
        _exit(1);
    }
    connect_viewer(path);
    assert(!n2t_client_handshake(viewer, N2T_CLIENT_ROLE_VIEWER, N2T_CAP_KEYMAP | N2T_CAP_RASTER_TILE, "x11-test"));
    if (limit) assert(n2t_client_get_info(viewer)->max_payload_len == strtoul(limit, NULL, 10));
    assert(!n2t_client_session_create(viewer, "test"));
    n2t_bytes b = next(N2T_OP_SESSION_CREATE);
    n2t_session_create session;
    assert(n2t_decode_session_create(&session, b.data, b.len) > 0);
    char sid[16];
    snprintf(sid, sizeof sid, "%u", session.session_id);
    int fds[2];
    assert(!pipe(fds));
    int counter = memfd_create("captures", 0);
    assert(counter >= 0);
    pid_t plugin = fork();
    assert(plugin >= 0);
    if (!plugin) {
        prctl(PR_SET_PDEATHSIG, SIGTERM);
        probe(counter, BIN_DIR "/probe-x11.so");
        assert(!setenv("N2T_TEST_SOCKET", path, 1));
        close(fds[0]);
        assert(dup2(fds[1], 1) == 1);
        close(fds[1]);
        setenv("WAYLAND_DISPLAY", "host", 1);
        setenv("WAYLAND_SOCKET", "99", 1);
        assert(!unsetenv("LIBVA_DRIVER_NAME") && !unsetenv("VDPAU_DRIVER"));
        if (!codec) assert(!setenv("XDG_STATE_HOME", dir, 1));
        assert(!setenv("N2T_BACKGROUND_FPS", interrupt ? "false" : "1", 1));
        if (limit && !strcmp(limit, "30"))
            execl(BIN_DIR "/n2t-x11", "n2t-x11", "--session", sid, "--width", "64", "--height", "48",
                  "--compress", codec, "--", self, "--small", NULL);
        else if (interrupt)
            execl(BIN_DIR "/n2t-x11", "n2t-x11", "--session", sid, "--width", "64", "--height", "48",
                  "--no-shm", "--compress", codec, "--background-fps", "2", "--", self, "--app", NULL);
        else if (codec)
            execl(BIN_DIR "/n2t-x11", "n2t-x11", "--session", sid, "--width", "64", "--height", "48",
                  "--no-shm", "--compress", codec, "--", self, "--app", NULL);
        else
            execl(BIN_DIR "/n2t-x11", "n2t-x11", "--session", sid, "--width", "64", "--height", "48",
                  "--command", self, "--app", NULL);
        _exit(1);
    }
    close(fds[1]);
    int display;
    assert(read(fds[0], &display, sizeof display) == sizeof display && display >= 100 && display <= 999);
    char auth[64];
    assert(read(fds[0], auth, sizeof auth) == sizeof auth && !setenv("XAUTHORITY", auth, 1));
    pid_t orphan;
    assert(read(fds[0], &orphan, sizeof orphan) == sizeof orphan && orphan > 1);
    char lock[64], socket[64];
    snprintf(lock, sizeof lock, "/tmp/.X%d-lock", display);
    snprintf(socket, sizeof socket, "/tmp/.X11-unix/X%d", display);
    FILE *file = fopen(lock, "r");
    pid_t xvfb;
    assert(file && fscanf(file, "%d", &xvfb) == 1 && xvfb > 1 && getpgid(xvfb) == xvfb);
    fclose(file);
    bool small = limit && !strcmp(limit, "30");
    title(small ? "1234567890123456789012345" : "x11-test-title");
    rectangle(0, 0, 64, 48, "\x12\x34\x56\xff");
    for (int i = 0; i < 200 && !kill(orphan, 0); i++) usleep(10000);
    assert(kill(orphan, 0) == -1 && errno == ESRCH);
    assert(!n2t_client_send_focus(viewer, id, true));
    assert(!n2t_client_send_key(viewer, id, &(n2t_key_event){4, N2T_MODIFIER_SHIFT, N2T_KEY_ACTION_PRESS}));
    assert(!n2t_client_send_text(viewer, id, "A"));
    assert(!n2t_client_send_key(viewer, id, &(n2t_key_event){4, 0, N2T_KEY_ACTION_RELEASE}));
    title(small ? "updated-12345678901234567" : "updated");
    rectangle(4, 5, 13, 9, "\xab\xcd\xef\xff");
    if (!codec || (interrupt && !limit)) {
        char name[16], method;
        snprintf(name, sizeof name, ":%d", display);
        Display *d = XOpenDisplay(name);
        assert(d && pread(counter, &method, 1, 0) == 1 && method == (codec ? 'X' : 'S'));
        Window window;
        int revert;
        XGetInputFocus(d, &window, &revert);
        char long_title[4098];
        memset(long_title, 'a', 4095);
        memcpy(long_title + 4095, "☃", 3);
        XChangeProperty(d, window, XInternAtom(d, "_NET_WM_NAME", False), XInternAtom(d, "UTF8_STRING", False),
                        8, PropModeReplace, (unsigned char *)long_title, sizeof long_title);
        XSync(d, False);
        long_title[4095] = 0;
        title(long_title);
        detach_surface(fds[0]);
        off_t before = captures(counter);
        GC gc = DefaultGC(d, 0);
        for (int i = 0; i < 12; i++) {
            XSetForeground(d, gc, 0x112200 + i);
            XFillRectangle(d, window, gc, 0, 0, 64, 48);
            XSync(d, False);
            usleep(100000);
        }
        assert(captures(counter) == before);
        for (int i = 0; i < 2; i++) {
            int64_t start = milliseconds();
            assert(!n2t_client_surface_attach(viewer, id));
            next(N2T_OP_FRAME_COMMIT); /* Retained snapshot. */
            n2t_raster_tile tile = next_tile();
            assert(tile.w == 64 && tile.h == 48 && !tile.x && !tile.y);
            for (unsigned j = 0; j < 64 * 48; j++)
                assert(!memcmp(tile.pixels.data + j * 4, i ? "\x11\x22\x0c\xff" : "\x11\x22\x0b\xff", 4));
            next_message(N2T_OP_FRAME_COMMIT, true);
            assert(milliseconds() - start < 400 && captures(counter) == ++before);
            if (!i) {
                detach_surface(fds[0]);
                XSetForeground(d, gc, 0x11220c);
                XFillRectangle(d, window, gc, 0, 0, 64, 48);
                XSync(d, False);
            }
        }
        int64_t start = milliseconds();
        XSetForeground(d, gc, 0x11220d);
        XFillRectangle(d, window, gc, 0, 0, 64, 48);
        XSync(d, False);
        next(N2T_OP_FRAME_COMMIT);
        assert(milliseconds() - start >= (interrupt ? 400 : 900) && captures(counter) == before + 1);
        if (interrupt) {
            detach_surface(fds[0]);
        } else {
            assert(!n2t_client_send_focus(viewer, id, true));
            exhaust_spares(d, window);
        }
        XCloseDisplay(d);
    }
    close(fds[0]);
    close(counter);
    int64_t start = milliseconds();
    if (interrupt) assert(!kill(plugin, SIGTERM));
    else {
        assert(!n2t_client_send_resize(viewer, id, 128, 96, 1));
        rectangle(0, 0, 128, 96, "\x12\x34\x56\xff");
        assert(!n2t_client_send_resize(viewer, id, 48, 32, 1));
        rectangle(0, 0, 48, 32, "\x12\x34\x56\xff");
        uint8_t levels[N2T_LAYOUT_BYTES] = {'q', [4] = 'Q', [8] = '@', [12] = '#',
                                            [16] = 'b', [20] = 'B'};
        assert(!n2t_client_send_keymap(viewer, id, &(n2t_keymap){{levels, sizeof levels}}));
        assert(!n2t_client_send_key(viewer, id, &(n2t_key_event){4, 0, N2T_KEY_ACTION_PRESS}));
        assert(!n2t_client_send_text(viewer, id, "q"));
        assert(!n2t_client_send_key(viewer, id, &(n2t_key_event){4, 0, N2T_KEY_ACTION_RELEASE}));
        assert(!n2t_client_send_text(viewer, id, "@#"));
        unsigned held = N2T_MODIFIER_ALT | N2T_MODIFIER_SHIFT;
        assert(!n2t_client_send_key(viewer, id, &(n2t_key_event){230, held, N2T_KEY_ACTION_PRESS}));
        assert(!n2t_client_send_text(viewer, id, "b"));
        assert(!n2t_client_send_text(viewer, id, "xy☃"));
        assert(!n2t_client_send_key(viewer, id, &(n2t_key_event){4, held, N2T_KEY_ACTION_PRESS}));
        bool lose_focus = codec && !strcmp(codec, "raw");
        if (!lose_focus) {
            assert(!n2t_client_send_key(viewer, id, &(n2t_key_event){4, held, N2T_KEY_ACTION_RELEASE}));
            assert(!n2t_client_send_key(viewer, id, &(n2t_key_event){230, 0, N2T_KEY_ACTION_RELEASE}));
        }
        assert(!n2t_client_send_scroll(viewer, id, &(n2t_scroll_event){0, -1e30f, 0}));
        for (int i = 0; i < 2; i++)
            assert(!n2t_client_send_scroll(viewer, id, &(n2t_scroll_event){0, .5f, 0}));
        assert(!n2t_client_send_pointer(viewer, id, &(n2t_pointer_event){4, 5, 1, N2T_POINTER_ACTION_PRESS, 0}));
        if (lose_focus) assert(!n2t_client_send_focus(viewer, id, false));
        else assert(!n2t_client_send_pointer(viewer, id, &(n2t_pointer_event){4, 5, 1, N2T_POINTER_ACTION_RELEASE, 0}));
        assert(!n2t_client_flush(viewer, 1000));
    }
    int status;
    assert(waitpid(plugin, &status, 0) == plugin && status == 0);
    if (interrupt) assert(milliseconds() - start < 1000);
    assert(access(auth, F_OK) == -1 && errno == ENOENT);
    if (!codec) check_spare_warning(dir);
    assert(kill(-xvfb, 0) == -1 && errno == ESRCH);
    assert(access(lock, F_OK) == -1 && errno == ENOENT);
    assert(access(socket, F_OK) == -1 && errno == ENOENT);
    n2t_client_destroy(viewer);
    assert(!kill(server, SIGTERM) && waitpid(server, &status, 0) == server);
    assert(waitpid(-1, NULL, WNOHANG) == -1 && errno == ECHILD);
    assert(!rmdir(dir));
}

int main(int argc, char **argv) {
    alarm(30);
    if (argc == 2 && !strcmp(argv[1], "--app")) return app(false);
    if (argc == 2 && !strcmp(argv[1], "--small")) return app(true);
    test_tile_budget();
    assert(!prctl(PR_SET_CHILD_SUBREAPER, 1));
    exercise(argv[0], "raw", false, NULL);
    exercise(argv[0], "lz4", false, NULL);
    exercise(argv[0], "zstd", false, NULL);
    exercise(argv[0], NULL, false, NULL);
    exercise(argv[0], "auto", true, NULL);
    exercise(argv[0], "raw", true, "64");
    exercise(argv[0], "raw", true, "30");
    puts("x11 ok");
}
