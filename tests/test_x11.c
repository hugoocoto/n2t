#define _GNU_SOURCE
#include "n2t_client.h"
#include "n2t_keymap.h"
#include "capture_probe.h"
#include <X11/Xatom.h>
#include <X11/Xlib.h>
#include <X11/keysym.h>
#include <assert.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/wait.h>
#include <unistd.h>

static int app(void) {
    const char *name = getenv("DISPLAY");
    char tail;
    int display;
    assert(name && sscanf(name, ":%d%c", &display, &tail) == 1 && display >= 100 && display <= 999);
    assert(!getenv("WAYLAND_DISPLAY") && !getenv("WAYLAND_SOCKET") && getpgrp() == getpid());
    assert(write(1, &display, sizeof display) == sizeof display);
    // Leave a helper in the app group to exercise descendant cleanup.
    pid_t helper = fork();
    assert(helper >= 0);
    if (!helper) for (;;) pause();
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
    XStoreName(d, w, "x11-test-title");
    XSelectInput(d, w, StructureNotifyMask | KeyPressMask | ButtonPressMask | ButtonReleaseMask);
    XMapWindow(d, w);
    Window dialog = XCreateSimpleWindow(d, DefaultRootWindow(d), 3, 4, 12, 10, 1, 0, 0);
    XSetTransientForHint(d, dialog, w);
    XSelectInput(d, dialog, FocusChangeMask);
    bool mapped = false;
    bool maximized = false, resized = false, key = false, click = false, wheel = false;
    unsigned q_count = 0, text_count = 0;
    bool grown = false, moved = false, refitted = false, dialog_focused = false;
    while (!(q_count == 4 && mapped && text_count == 4 && dialog_focused && refitted && resized && key && click && wheel)) {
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
            mapped = true;
        }
        if (e.type == KeyPress && XLookupKeysym(&e.xkey, 0) == XK_a) {
            assert(maximized && (e.xkey.state & ShiftMask) && !key);
            key = true;
            GC gc = DefaultGC(d, 0);
            XSetForeground(d, gc, 0xabcdef);
            XChangeProperty(d, w, XInternAtom(d, "_NET_WM_NAME", False), XInternAtom(d, "UTF8_STRING", False),
                            8, PropModeReplace, (unsigned char *)"updated", 7);
            XFillRectangle(d, w, gc, 4, 5, 7, 9);
        }
        if (e.type == ButtonPress && e.xbutton.button == 4) wheel = true;
        if (e.type == ButtonRelease && e.xbutton.button == 1) {
            assert(grown && resized);
            click = e.xbutton.x == 4 && e.xbutton.y == 5 && (e.xbutton.state & Button1Mask);
            XMoveResizeWindow(d, w, 7, 8, 20, 15);
        }
    }
    XCloseDisplay(d);
    return 0;
}

static n2t_client *viewer;
static uint32_t id;
static n2t_bytes next(uint16_t op) {
    for (;;) {
        n2t_header h;
        const uint8_t *p;
        size_t len;
        int fd;
        assert(n2t_client_step(viewer, 5000) == 1);
        assert(n2t_client_poll_frame(viewer, &h, &p, &len, &fd) == 1 && fd < 0);
        assert(h.opcode != N2T_OP_ERROR);
        if (h.opcode == N2T_OP_SURFACE_CONFIGURE) id = h.target_id;
        if (h.opcode == N2T_OP_FRAME_COMMIT) {
            n2t_frame_commit m;
            assert(n2t_decode_frame_commit(&m, p, len) > 0);
            assert(!n2t_client_frame_ack(viewer, id, m.sequence, 4));
        }
        if (h.opcode == op) return (n2t_bytes){p, len};
    }
}

static void title(const char *expected) {
    n2t_surface_title t;
    do {
        n2t_bytes b = next(N2T_OP_SURFACE_TITLE);
        assert(n2t_decode_surface_title(&t, b.data, b.len) > 0);
    } while (!t.title.len);
    assert(t.title.len == strlen(expected) && !memcmp(t.title.data, expected, t.title.len));
}

static void background(unsigned w, unsigned h) {
    n2t_bytes b = next(N2T_OP_RASTER_TILE);
    n2t_raster_tile tile;
    assert(n2t_decode_raster_tile(&tile, b.data, b.len) > 0);
    assert(tile.format == N2T_PIXEL_FORMAT_RGBA8 && !tile.x && !tile.y && tile.w == w && tile.h == h);
    for (unsigned i = 0; i < w * h; i++) assert(!memcmp(tile.pixels.data + i * 4, "\x12\x34\x56\xff", 4));
    next(N2T_OP_FRAME_COMMIT);
}

static void exercise(const char *self, const char *codec, bool interrupt) {
    viewer = NULL;
    char dir[] = "/tmp/n2t-x11-XXXXXX";
    assert(mkdtemp(dir) && !setenv("XDG_RUNTIME_DIR", dir, 1));
    char path[128];
    snprintf(path, sizeof path, "%s/n2t.sock", dir);
    pid_t server = fork();
    assert(server >= 0);
    if (!server) {
        prctl(PR_SET_PDEATHSIG, SIGTERM);
        execl(BIN_DIR "/n2t-server", "n2t-server", "--socket", path, NULL);
        _exit(1);
    }
    for (int i = 0; i < 500 && !viewer; i++) {
        usleep(10000);
        viewer = n2t_client_connect_unix(path);
    }
    assert(viewer && !n2t_client_handshake(viewer, N2T_CLIENT_ROLE_VIEWER, N2T_CAP_KEYMAP | N2T_CAP_RASTER_TILE, "x11-test"));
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
        close(fds[0]);
        assert(dup2(fds[1], 1) == 1);
        close(fds[1]);
        setenv("WAYLAND_DISPLAY", "host", 1);
        setenv("WAYLAND_SOCKET", "99", 1);
        assert(!setenv("N2T_BACKGROUND_FPS", interrupt ? "false" : "1", 1));
        if (interrupt)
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
    pid_t orphan;
    assert(read(fds[0], &orphan, sizeof orphan) == sizeof orphan && orphan > 1);
    close(fds[0]);
    char lock[64], socket[64];
    snprintf(lock, sizeof lock, "/tmp/.X%d-lock", display);
    snprintf(socket, sizeof socket, "/tmp/.X11-unix/X%d", display);
    FILE *file = fopen(lock, "r");
    pid_t xvfb;
    assert(file && fscanf(file, "%d", &xvfb) == 1 && xvfb > 1 && getpgid(xvfb) == xvfb);
    fclose(file);
    title("x11-test-title");
    background(64, 48);
    for (int i = 0; i < 200 && !kill(orphan, 0); i++) usleep(10000);
    assert(kill(orphan, 0) == -1 && errno == ESRCH);
    assert(!n2t_client_send_focus(viewer, id, true));
    assert(!n2t_client_send_key(viewer, id, &(n2t_key_event){4, N2T_MODIFIER_SHIFT, N2T_KEY_ACTION_PRESS}));
    assert(!n2t_client_send_text(viewer, id, "A"));
    assert(!n2t_client_send_key(viewer, id, &(n2t_key_event){4, 0, N2T_KEY_ACTION_RELEASE}));
    title("updated");
    n2t_raster_tile tile;
    b = next(N2T_OP_RASTER_TILE);
    assert(n2t_decode_raster_tile(&tile, b.data, b.len) > 0);
    assert(tile.x == 4 && tile.y == 5 && tile.w == 7 && tile.h == 9);
    for (unsigned i = 0; i < 63; i++) assert(!memcmp(tile.pixels.data + i * 4, "\xab\xcd\xef\xff", 4));
    next(N2T_OP_FRAME_COMMIT);
    if (!codec || interrupt) {
        char name[16], method;
        snprintf(name, sizeof name, ":%d", display);
        Display *d = XOpenDisplay(name);
        assert(d && pread(counter, &method, 1, 0) == 1 && method == (codec ? 'X' : 'S'));
        Window window;
        int revert;
        XGetInputFocus(d, &window, &revert);
        assert(!n2t_client_surface_detach(viewer, id) && !n2t_client_flush(viewer, 1000));
        usleep(50000);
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
            b = next(N2T_OP_RASTER_TILE);
            assert(n2t_decode_raster_tile(&tile, b.data, b.len) > 0);
            assert(tile.w == 64 && tile.h == 48 && !tile.x && !tile.y);
            for (unsigned j = 0; j < 64 * 48; j++)
                assert(!memcmp(tile.pixels.data + j * 4, i ? "\x11\x22\x0c\xff" : "\x11\x22\x0b\xff", 4));
            next(N2T_OP_FRAME_COMMIT);
            assert(milliseconds() - start < 400 && captures(counter) == ++before);
            if (!i) {
                assert(!n2t_client_surface_detach(viewer, id) && !n2t_client_flush(viewer, 1000));
                usleep(50000);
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
        XCloseDisplay(d);
        if (interrupt) {
            assert(!n2t_client_surface_detach(viewer, id) && !n2t_client_flush(viewer, 1000));
            usleep(50000);
        } else assert(!n2t_client_send_focus(viewer, id, true));
    }
    close(counter);
    if (interrupt) assert(!kill(plugin, SIGTERM));
    else {
        assert(!n2t_client_send_resize(viewer, id, 128, 96, 1));
        background(128, 96);
        assert(!n2t_client_send_resize(viewer, id, 48, 32, 1));
        background(48, 32);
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
        assert(!n2t_client_send_key(viewer, id, &(n2t_key_event){4, held, N2T_KEY_ACTION_RELEASE}));
        assert(!n2t_client_send_key(viewer, id, &(n2t_key_event){230, 0, N2T_KEY_ACTION_RELEASE}));
        assert(!n2t_client_send_scroll(viewer, id, &(n2t_scroll_event){0, 1, 0}));
        assert(!n2t_client_send_pointer(viewer, id, &(n2t_pointer_event){4, 5, 1, N2T_POINTER_ACTION_PRESS, 0}));
        assert(!n2t_client_send_pointer(viewer, id, &(n2t_pointer_event){4, 5, 1, N2T_POINTER_ACTION_RELEASE, 0}));
        assert(!n2t_client_flush(viewer, 1000));
    }
    int status;
    assert(waitpid(plugin, &status, 0) == plugin && status == 0);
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
    if (argc == 2 && !strcmp(argv[1], "--app")) return app();
    assert(!prctl(PR_SET_CHILD_SUBREAPER, 1));
    exercise(argv[0], "raw", false);
    exercise(argv[0], "lz4", false);
    exercise(argv[0], "zstd", false);
    exercise(argv[0], NULL, false);
    exercise(argv[0], "auto", true);
    puts("x11 ok");
}
