#define _GNU_SOURCE
#include "n2t_client.h"
#include <errno.h>

static int send_tiles(n2t_client *client, uint32_t target, int codec, const uint8_t *src,
                      int x, int y, int w, int h) {
    uint32_t limit = n2t_client_get_info(client)->max_payload_len;
    if (limit < 30) return -EMSGSIZE;
    int pixels = (limit - 26) / 4;
    int rows = pixels >= w ? pixels / w : 1;
    size_t queued = 0;
    for (int i = 0; i < h; i += rows) {
        if (rows > h - i) rows = h - i;
        for (int j = 0; j < w; j += pixels) {
            int cols = w - j < pixels ? w - j : pixels;
            n2t_raster_tile tile = {x + j, y + i, cols, rows, N2T_PIXEL_FORMAT_RGBA8, cols * 4,
                                    {src + (i * w + j) * 4, cols * rows * 4}};
            if (queued >= 8u * 1024 * 1024) {
                int rc = n2t_client_flush(client, 5000);
                if (rc) return rc;
                queued = 0;
            }
            int rc = n2t_client_send_raster_tile(client, target, &tile, codec);
            if (rc) return rc;
            queued += tile.pixels.len + 64;
        }
    }
    return 0;
}

#ifndef N2T_X11_TEST_TILES
#include "../keymap.h"
#include "n2t_log.h"
#include "n2t_management_internal.h"
#define n2t_shm_attach n2t_unused_map
#include "n2t_shm.h"
#undef n2t_shm_attach
#include <X11/XKBlib.h>
#include <X11/Xatom.h>
#include <X11/Xutil.h>
#include <X11/extensions/XShm.h>
#include <X11/extensions/XTest.h>
#include <X11/extensions/Xdamage.h>
#include <X11/extensions/Xrandr.h>
#include <X11/keysym.h>
#include <locale.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <sys/shm.h>
#include <sys/signalfd.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <wchar.h>

static n2t_client *client;
static uint32_t session, target;
static int width = 960, height = 640, codec = -1, bg_fps = 2;
static bool no_shm, use_shm, busy, dirty, full, quit, focused = true, throttle = true, hidden;
static uint64_t sequence;
static bool refresh;
static float wheel_acc_x, wheel_acc_y;
static n2t_shm shared;
static Display *dpy;
static Window root, active;
enum { SCREEN_SIDE = 4096, MAX_PIXELS = SCREEN_SIDE * SCREEN_SIDE };
static unsigned max_width = SCREEN_SIDE, max_height = SCREEN_SIDE;
static Atom net_name;
static Damage damage;
static XserverRegion parts;
static int damage_event;
static XImage *image;
static XShmSegmentInfo segment;
static pid_t app, xvfb;
static char authority[] = "/tmp/n2t-xauth-XXXXXX";
static bool have_authority;

static int x_error(Display *d, XErrorEvent *e) {
    (void)d;
    (void)e;
    return 0; // A mapped window may already be gone.
}

static int x_io_error(Display *d) {
    (void)d;
    n2t_log_msg(N2T_LOG_ERROR, "lost connection to Xvfb");
    fprintf(stderr, "n2t-x11: lost connection to Xvfb\n");
    return 0;
}

static void drop_image(void) {
    if (!image) return;
    XShmDetach(dpy, &segment);
    shmdt(segment.shmaddr);
    XDestroyImage(image);
    image = NULL;
}

static void create_image(void) {
    if (no_shm || !XShmQueryExtension(dpy)) return;
    image = XShmCreateImage(dpy, DefaultVisual(dpy, 0), 24, ZPixmap, NULL, &segment, width, height);
    if (!image) return;
    segment.shmid = shmget(IPC_PRIVATE, image->bytes_per_line * height, IPC_CREAT | 0600);
    if (segment.shmid >= 0) {
        image->data = segment.shmaddr = shmat(segment.shmid, NULL, 0);
        shmctl(segment.shmid, IPC_RMID, NULL);
        if (image->data != (void *)-1) {
            if (XShmAttach(dpy, &segment)) return;
            shmdt(segment.shmaddr);
        }
    }
    XDestroyImage(image);
    image = NULL;
}

static int render(void) {
    XRectangle box = {0};
    int count;
    XDamageSubtract(dpy, damage, None, parts);
    XFree(XFixesFetchRegionAndBounds(dpy, parts, &count, &box));
    if (full) box = (XRectangle){0, 0, width, height};
    dirty = full = false;
    int x = box.x, y = box.y, w = box.width, h = box.height;
    if (x + w > width) w = width - x;
    if (y + h > height) h = height - y;
    if (w <= 0 || h <= 0) return 0;
    if (image) {
        // XShmGetImage uses the image dimensions for a tightly packed subrectangle.
        image->width = w;
        image->height = h;
        image->bytes_per_line = w * 4;
        if (!XShmGetImage(dpy, root, image, x, y, AllPlanes)) drop_image();
    }
    XImage *src = image ? image : XGetImage(dpy, root, x, y, w, h, AllPlanes, ZPixmap);
    if (!src) return -EIO;
    for (int i = 0; i < w * h; i++) {
        unsigned char *p = (unsigned char *)src->data + i * 4;
        unsigned char b = p[0];
        p[0] = p[2];
        p[2] = b;
        p[3] = 255;
    }
    int rc = 0;
    if (use_shm) {
        size_t size = width * height * 4;
        if (shared.size != size) {
            n2t_shm_destroy(&shared);
            rc = n2t_shm_create(size, &shared);
        }
        for (int i = 0; !rc && i < h; i++)
            memcpy((char *)shared.data + ((y + i) * width + x) * 4, src->data + i * w * 4, w * 4);
        n2t_shm_attach a = {1, 0, size, width, height, width * 4, N2T_PIXEL_FORMAT_RGBA8};
        n2t_shm_damage d = {1, x, y, w, h, sequence + 1};
        if (!rc) rc = n2t_client_send_shm_attach(client, target, &a, shared.fd);
        if (!rc) rc = n2t_client_send_shm_damage(client, target, &d);
        busy = true;
    } else {
        rc = send_tiles(client, target, codec, (const uint8_t *)src->data, x, y, w, h);
    }
    if (!image) XDestroyImage(src);
    return rc ? rc : n2t_client_frame_commit(client, target, ++sequence);
}

static int title(void) {
    Atom type;
    int format;
    unsigned long n, left;
    unsigned char *name = NULL;
    XGetWindowProperty(dpy, active, net_name, 0, 1024, False, AnyPropertyType, &type, &format, &n, &left, &name);
    if (!name || format != 8) {
        XFree(name);
        if (!XFetchName(dpy, active, (char **)&name) || !name) return 0;
        n = strlen((char *)name);
    } else if (left && n) {
        unsigned long start = n - 1;
        while (start && (name[start] & 0xc0) == 0x80) start--;
        unsigned char lead = name[start];
        unsigned bytes = lead >= 0xf0 ? 4 : lead >= 0xe0 ? 3 : lead >= 0xc0 ? 2 : 1;
        if (n - start < bytes) n = start;
    }
    size_t limit = n2t_client_get_info(client)->max_payload_len;
    int rc = 0;
    if (limit > 4 && n <= UINT32_MAX && n2t_valid_text((n2t_string){(char *)name, n})) {
        if (n > limit - 4) {
            n = limit - 4;
            while (n && (name[n] & 0xc0) == 0x80) n--;
        }
        name[n] = 0;
        rc = n2t_client_surface_title(client, target, (char *)name);
    }
    XFree(name);
    return rc;
}

// Xvfb has one output and fixes the RandR maximum at startup.
static void resize_screen(void) {
    static RRMode previous;
    // Keep both modes inside the framebuffer until the output switches.
    XWindowAttributes a;
    if (!XGetWindowAttributes(dpy, root, &a)) return;
    int w = width > a.width ? width : a.width;
    int h = height > a.height ? height : a.height;
    if (w != a.width || h != a.height) XRRSetScreenSize(dpy, root, w, h, (w + 3) / 4, (h + 3) / 4);

    XRRScreenResources *res = XRRGetScreenResources(dpy, root);
    if (!res) return;
    if (!res->ncrtc || !res->noutput) goto done;

    char name[32];
    XRRModeInfo mode = {.width = width, .height = height, .name = name,
                        .nameLength = snprintf(name, sizeof name, "%dx%d", width, height),
                        .hTotal = width, .vTotal = height, .dotClock = width * height * 60UL};
    RRMode id = XRRCreateMode(dpy, root, &mode);
    if (!id) goto done;
    XRRAddOutputMode(dpy, res->outputs[0], id);

    RRMode unused = id;
    if (XRRSetCrtcConfig(dpy, res, res->crtcs[0], CurrentTime, 0, 0, id, RR_Rotate_0,
                         res->outputs, 1) == Success) {
        if (w != width || h != height)
            XRRSetScreenSize(dpy, root, width, height, (width + 3) / 4, (height + 3) / 4);
        unused = previous;
        previous = id;
    }
    if (unused) {
        XRRDeleteOutputMode(dpy, res->outputs[0], unused);
        XRRDestroyMode(dpy, unused);
    }
done:
    XRRFreeScreenResources(res);
}

static bool fit(Window win) {
    XWindowAttributes a;
    Window parent;
    if (!XGetWindowAttributes(dpy, win, &a) || a.override_redirect || a.map_state != IsViewable ||
        a.class == InputOnly) return false;
    // Transients can take focus but keep their own geometry.
    if (XGetTransientForHint(dpy, win, &parent)) return true;
    if (a.border_width) XSetWindowBorderWidth(dpy, win, 0);
    if (a.x || a.y || a.width != width || a.height != height)
        XMoveResizeWindow(dpy, win, 0, 0, width, height);
    return true;
}

static int windows(uint32_t w, uint32_t h) {
    if (!w || !h || w > 32767 || h > 32767 || w * h > MAX_PIXELS) return -EINVAL;
    if (!dpy) {
        width = w;
        height = h;
        return 0;
    }
    if (w > max_width) w = max_width;
    if (h > max_height) h = max_height;
    if ((int)w != width || (int)h != height) {
        width = w;
        height = h;
        drop_image();
        resize_screen();
        create_image();
        full = true;
    }

    Window parent, r, *children;
    unsigned n;
    if (!XQueryTree(dpy, root, &r, &parent, &children, &n)) return -EIO;
    active = None;
    for (unsigned i = 0; i < n; i++)
        if (fit(children[i])) active = children[i];
    XFree(children);
    if (!active) return 0;
    full = true;
    XSelectInput(dpy, active, PropertyChangeMask);
    XSetInputFocus(dpy, active, RevertToPointerRoot, CurrentTime);
    return title();
}

static unsigned mods;
static void modifiers(unsigned mask) {
    if (right_alt && altgr) mask &= ~N2T_MODIFIER_ALT;
    static const KeySym keys[] = {XK_Shift_L, XK_Control_L, XK_Alt_L, XK_Super_L};
    for (int i = 0; i < 4; i++)
        if ((mods ^ mask) & (1 << i))
            XTestFakeKeyEvent(dpy, XKeysymToKeycode(dpy, keys[i]), !!(mask & (1 << i)), 0);
    mods = mask;
}

static struct xkb_keymap *keymap;
static KeySym typed;

static KeySym spare[256];
static bool exhausted;
static bool held_keys[256], held_buttons[4];

static void inject_key(unsigned code, bool press) {
    if (code && code < 256 && XTestFakeKeyEvent(dpy, code, press, 0)) held_keys[code] = press;
}

static void switch_layout(bool third) {
    memset(spare, 0, sizeof spare);
    exhausted = false;
    typed = NoSymbol;
    if (altgr == third) return;
    altgr = third;
    if (right_alt) {
        inject_key(xkb_keymap_key_by_name(keymap, "RALT"), third);
        modifiers(mods | N2T_MODIFIER_ALT);
    }
}

// Clients can look up queued events long after injection. Never recycle a code within a layout.
static KeyCode spare_key(KeySym sym) {
    for (unsigned i = 8; i < 256; i++)
        if (spare[i] == sym) return i;

    if (exhausted) return 0;
    XkbDescPtr map = XkbGetMap(dpy, XkbAllClientInfoMask, XkbUseCoreKbd);
    struct xkb_keymap *physical = keymap ? keymap : compile_keymap(NULL);
    KeyCode code = 0;
    if (map && map->map && map->map->modmap && physical) {
        bool reserved[256] = {0};
        for (unsigned i = 0; i < sizeof hid_names / sizeof *hid_names; i++) {
            if (!hid_names[i]) continue;
            xkb_keycode_t k = xkb_keymap_key_by_name(physical, hid_names[i]);
            if (k < 256) reserved[k] = true;
        }
        for (int i = map->min_key_code; i <= map->max_key_code; i++) {
            if (reserved[i] || spare[i] || map->map->modmap[i]) continue;
            int j = 0;
            while (j < XkbKeyNumSyms(map, i) && XkbKeySym(map, i, j) == NoSymbol) j++;
            if (j != XkbKeyNumSyms(map, i)) continue;
            code = i;
            spare[i] = sym;
            XChangeKeyboardMapping(dpy, code, 1, &sym, 1);
            break;
        }
        if (!code) exhausted = true;
    }
    if (!keymap) xkb_keymap_unref(physical);
    if (map) XkbFreeKeyboard(map, XkbAllComponentsMask, True);
    if (!code) n2t_log_msg(N2T_LOG_WARN, "no spare X11 keycode, skipping text symbol");
    return code;
}

static void install_keymap(n2t_bytes levels) {
    bool third;
    char *source = layout_source(levels, &third);
    if (!source) return;
    struct xkb_keymap *next = compile_keymap(source);
    FILE *file = next ? tmpfile() : NULL;
    if (file && fputs(source, file) >= 0 && !fseek(file, 0, SEEK_SET)) {
        XSync(dpy, False);
        pid_t pid = fork();
        if (!pid) {
            if (dup2(fileno(file), STDIN_FILENO) >= 0)
                execlp("xkbcomp", "xkbcomp", "-w", "0", "-", DisplayString(dpy), (char *)NULL);
            _exit(127);
        }
        int status;
        if (pid > 0 && waitpid(pid, &status, 0) == pid && WIFEXITED(status) && !WEXITSTATUS(status)) {
            xkb_keymap_unref(keymap);
            keymap = next;
            next = NULL;
            memcpy(layout, levels.data, sizeof layout);
            switch_layout(third);
        }
    }
    if (file) fclose(file);
    xkb_keymap_unref(next);
    free(source);
}

static void key(n2t_key_event k) {
    static const KeySym keys[] = {
        [40] = XK_Return, XK_Escape, XK_BackSpace, XK_Tab, XK_space, XK_minus, XK_equal, XK_bracketleft,
        XK_bracketright, XK_backslash, XK_numbersign, XK_semicolon, XK_apostrophe, XK_grave, XK_comma,
        XK_period, XK_slash, XK_Caps_Lock, [70] = XK_Print, XK_Scroll_Lock, XK_Pause, XK_Insert, XK_Home,
        XK_Page_Up, XK_Delete, XK_End, XK_Page_Down, XK_Right, XK_Left, XK_Down, XK_Up, XK_Num_Lock,
        XK_KP_Divide, XK_KP_Multiply, XK_KP_Subtract, XK_KP_Add, XK_KP_Enter, XK_KP_1, XK_KP_2, XK_KP_3,
        XK_KP_4, XK_KP_5, XK_KP_6, XK_KP_7, XK_KP_8, XK_KP_9, XK_KP_0, XK_KP_Decimal, XK_less, XK_Menu};
    unsigned id = k.hid_usage & 65535, page = k.hid_usage >> 16;
    if (page && page != 7) return;
    if (id == 230) right_alt = k.action != N2T_KEY_ACTION_RELEASE;
    if (keymap && id < 232 && hid_names[id]) {
        bool level3 = altgr && right_alt;
        modifiers(k.modifiers);
        typed = NoSymbol;
        if (id >= 224 && !(id == 230 && altgr)) return;
        xkb_keycode_t code = xkb_keymap_key_by_name(keymap, hid_names[id]);
        if (code > 255) return;
        if (k.action) {
            const xkb_keysym_t *syms;
            unsigned level = (mods & 1) + 2 * level3;
            if (xkb_keymap_key_get_syms_by_level(keymap, code, 0, level, &syms) == 1)
                typed = *syms;
        }
        if (k.action != N2T_KEY_ACTION_REPEAT) inject_key(code, k.action);
        return;
    }
    modifiers(k.modifiers);
    KeySym sym = NoSymbol;
    if (id >= 4 && id <= 29) sym = XK_a + id - 4;
    else if (id >= 30 && id <= 39) sym = XK_0 + (id - 29) % 10;
    else if (id >= 58 && id <= 69) sym = XK_F1 + id - 58;
    else if (id < sizeof keys / sizeof *keys) sym = keys[id];
    KeyCode code = sym ? XKeysymToKeycode(dpy, sym) : 0;
    typed = code && k.action ? XkbKeycodeToKeysym(dpy, code, 0, mods & 1) : NoSymbol;
    if (k.action != N2T_KEY_ACTION_REPEAT) inject_key(code, k.action);
}

static void text(n2t_string s) {
    unsigned saved = mods;
    bool third = altgr && right_alt;
    KeyCode ralt = altgr ? xkb_keymap_key_by_name(keymap, "RALT") : 0;
    mbstate_t state = {0};
    while (s.len) {
        wchar_t c;
        size_t n = mbrtowc(&c, s.data, s.len, &state);
        if (!n || n > s.len) break;
        KeySym sym = c == '\n' ? XK_Return : c == '\t' ? XK_Tab : c < 256 ? c : 0x1000000 | c;
        if (n == s.len && (sym == typed || xkb_keysym_to_utf32(typed) == (uint32_t)c ||
            (keymap && typed && xkb_keysym_to_lower(typed) == xkb_keysym_to_lower(xkb_utf32_to_keysym(c)))))
            break;
        typed = NoSymbol;
        KeyCode code = 0;
        unsigned level = 0;
        for (unsigned i = 0; keymap && i < N2T_LAYOUT_KEYS * 4; i++) {
            if (n2t_layout_get(layout + i * 4) != (uint32_t)c) continue;
            code = xkb_keymap_key_by_name(keymap, hid_names[n2t_layout_hid(i / 4)]);
            level = i % 4;
            break;
        }
        /* Xlib may still cache the previous layout after xkbcomp. */
        if (!code && (!keymap || c <= ' ')) {
            code = XKeysymToKeycode(dpy, sym);
            level = code && XkbKeycodeToKeysym(dpy, code, 0, 0) != sym;
        }
        if (!code && n2t_layout_scalar(c)) code = spare_key(sym);
        if (code) {
            modifiers(level & N2T_MODIFIER_SHIFT);
            if (third != (level >= 2)) {
                third = level >= 2;
                XTestFakeKeyEvent(dpy, ralt, third, 0);
            }
            XTestFakeKeyEvent(dpy, code, True, 0);
            XTestFakeKeyEvent(dpy, code, False, 0);
        }
        s.data += n;
        s.len -= n;
    }
    typed = NoSymbol;
    if (third != (altgr && right_alt)) XTestFakeKeyEvent(dpy, ralt, right_alt, 0);
    modifiers(saved);
}

static uint32_t now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint32_t)((uint64_t)t.tv_sec * 1000u + (uint64_t)t.tv_nsec / 1000000u);
}

static void wheel(float delta, float *acc, int positive, int negative) {
    if (!isfinite(delta)) return;
    if ((*acc > 0.0f && delta < 0.0f) || (*acc < 0.0f && delta > 0.0f)) *acc = 0.0f;
    float steps;
    *acc = modff(*acc + delta, &steps);
    int b = steps > 0 ? positive : negative;
    int count = (int)fminf(32, fabsf(steps));
    for (int i = 0; i < count; i++) {
        XTestFakeButtonEvent(dpy, b, True, 0);
        XTestFakeButtonEvent(dpy, b, False, 0);
    }
}

static void send_pointer(n2t_pointer_event p) {
    if (!isfinite(p.x) || !isfinite(p.y)) return;
    modifiers(p.modifiers);
    XTestFakeMotionEvent(dpy, -1, fminf(width - 1, fmaxf(0, p.x)), fminf(height - 1, fmaxf(0, p.y)), 0);
    if (p.button && p.button <= 3 && (p.action == N2T_POINTER_ACTION_PRESS || p.action == N2T_POINTER_ACTION_RELEASE)) {
        bool press = p.action == N2T_POINTER_ACTION_PRESS;
        if (XTestFakeButtonEvent(dpy, p.button, press, 0)) held_buttons[p.button] = press;
    }
}

#define DECODE(type)                                                                                              \
    n2t_##type m;                                                                                                 \
    if (n2t_decode_##type(&m, p, len) != (int)len) return -EPROTO
static int receive(int timeout) {
    int rc = n2t_client_step(client, timeout);
    if (rc <= 0) return timeout && !rc ? -ETIMEDOUT : rc;
    n2t_header h;
    const uint8_t *p;
    size_t len;
    int fd;
    if (n2t_client_poll_frame(client, &h, &p, &len, &fd) != 1) return -EPROTO;
    if (fd >= 0) close(fd);
    if (h.opcode == N2T_OP_VISIBILITY_EVENT && h.target_id != target) return -EPROTO;
    if (h.opcode == N2T_OP_ERROR) return -EPROTO;
    if (!session && h.opcode == N2T_OP_SESSION_CREATE) {
        DECODE(session_create);
        session = m.session_id;
    } else if (!target && h.opcode == N2T_OP_SURFACE_CREATE && h.target_id == session) {
        DECODE(surface_create);
        target = m.surface_id;
        rc = windows(m.width, m.height);
    } else if (target && h.target_id == target) {
#define EVENT(op, type, action)                                                                                   \
    if (h.opcode == N2T_OP_##op) {                                                                                \
        DECODE(type);                                                                                             \
        action;                                                                                                   \
    }
        EVENT(TEXT_INPUT, text_input, text(m.text))
        EVENT(KEYMAP, keymap, install_keymap(m.levels))
        EVENT(KEY_EVENT, key_event, key(m))
        EVENT(POINTER_EVENT, pointer_event, send_pointer(m))
        EVENT(SCROLL_EVENT, scroll_event, {
            unsigned phys_mods = mods;
            modifiers(m.modifiers);
            wheel(m.dy, &wheel_acc_y, 4, 5);
            wheel(m.dx, &wheel_acc_x, 7, 6);
            modifiers(phys_mods);
        })
        EVENT(FOCUS_EVENT, focus_event, {
            focused = m.focused != 0;
            if (!focused) {
                for (unsigned i = 1; i < 256; i++)
                    if (held_keys[i]) inject_key(i, false);
                for (unsigned i = 1; i <= 3; i++)
                    if (held_buttons[i] && XTestFakeButtonEvent(dpy, i, False, 0)) held_buttons[i] = false;
                right_alt = false;
                modifiers(0);
                typed = NoSymbol;
            }
        })
        EVENT(VISIBILITY_EVENT, visibility_event, {
            if (hidden && m.visible) refresh = full = dirty = true;
            hidden = throttle && !m.visible;
        })
        EVENT(RESIZE_EVENT, resize_event, rc = windows(m.width, m.height))
        EVENT(SURFACE_CONFIGURE, surface_configure, rc = windows(m.width, m.height))
        EVENT(SHM_RELEASE, shm_release, if (m.buffer_id == 1) busy = false)
        if (h.opcode == N2T_OP_SURFACE_DESTROY) quit = true;
    }
    return rc < 0 ? rc : 1;
}

static int connect_server(const char *url, uint64_t caps) {
    client = n2t_client_connect_uri(url, NULL);
    if (!client) return -errno;
    int rc = n2t_client_handshake(client, N2T_CLIENT_ROLE_PLUGIN, caps, "n2t-x11");
    if (rc) return rc;
    caps = n2t_client_get_info(client)->caps;
    focused = !(caps & N2T_CAP_VISIBILITY);
    use_shm = (caps & N2T_CAP_SHM) && n2t_client_get_info(client)->max_payload_len >= 34;
    if (!(caps & N2T_CAP_RASTER_TILE)) return -ENOTSUP;
    if (codec < 0) codec = caps & N2T_CAP_LZ4 ? N2T_FLAG_COMPRESSED_LZ4 :
                           caps & N2T_CAP_ZSTD ? N2T_FLAG_COMPRESSED_ZSTD : 0;
    rc = session ? n2t_client_session_attach(client, session, false) : n2t_client_session_create(client, "X11");
    if (rc) return rc;
    while (!session)
        if ((rc = receive(10000)) < 0) return rc;
    rc = n2t_client_surface_create(client, session, width, height, 1);
    if (rc) return rc;
    while (!target)
        if ((rc = receive(10000)) < 0) return rc;
    return 0;
}

/* Keep both leaders waitable until cleanup has sent the last group signal. */
static int child_exit(bool *finished) {
    for (;;) {
        siginfo_t info = {0};
        if (waitid(P_ALL, 0, &info, WEXITED | WNOHANG | WNOWAIT)) {
            if (errno == EINTR) continue;
            return -errno;
        }
        if (!info.si_pid) return 0;
        if (info.si_pid == app || info.si_pid == xvfb) {
            *finished = true;
            int code = info.si_code == CLD_EXITED ? info.si_status : 128 + info.si_status;
            n2t_log_msg(N2T_LOG_INFO, "%s exited (%d)", info.si_pid == app ? "child" : "Xvfb", code);
            return info.si_pid == app ? code : -EIO;
        }
        while (waitpid(info.si_pid, NULL, 0) < 0 && errno == EINTR) {}
    }
}

static int loop(int signals) {
    uint32_t last = 0;
    for (;;) {
        int rc = 0;
        while (!quit && (rc = receive(0)) > 0) {}
        if (quit) return 0;
        if (rc < 0) return rc;
        while (XPending(dpy)) {
            XEvent e;
            XNextEvent(dpy, &e);
            if (e.type == MappingNotify) XRefreshKeyboardMapping(&e.xmapping);
            if (e.type == damage_event + XDamageNotify) dirty = true;
            if ((e.type == MapNotify && !e.xmap.override_redirect) ||
                (e.type == UnmapNotify && e.xunmap.window == active)) rc = windows(width, height);
            if (e.type == ConfigureNotify && !e.xconfigure.override_redirect) fit(e.xconfigure.window);
            if (e.type == PropertyNotify && e.xproperty.window == active &&
                (e.xproperty.atom == net_name || e.xproperty.atom == XA_WM_NAME)) rc = title();
            if (rc) return rc;
        }
        int delay = -1;
        bool background = !focused && throttle;
        bool paused = hidden || (background && !bg_fps && sequence);
        if (!paused && !busy && !n2t_client_want_write(client) &&
            (dirty || full)) {
            uint32_t interval = background && bg_fps ? (uint32_t)(1000 / bg_fps) : 16u;
            uint32_t elapsed = now_ms() - last;
            delay = refresh || elapsed >= interval ? 0 : (int)(interval - elapsed);
        }
        if (!delay) {
            last = now_ms();
            if ((rc = render())) return rc;
            refresh = false;
            delay = -1;
        }
        struct pollfd fds[] = {{ConnectionNumber(dpy), POLLIN, 0}, {n2t_client_fd(client), POLLIN, 0},
                               {signals, POLLIN, 0},
                               {n2t_client_want_write(client) ? n2t_client_write_fd(client) : -1, POLLOUT, 0}};
        if (poll(fds, 4, XPending(dpy) ? 0 : delay) < 0 && errno != EINTR) return -errno;
        if (fds[2].revents) {
            struct signalfd_siginfo info;
            if (read(signals, &info, sizeof info) != sizeof info) return -EIO;
            if (info.ssi_signo != SIGCHLD) return 0;
            bool finished = false;
            int result = child_exit(&finished);
            if (finished || result < 0) return result;
        }
    }
}

static bool terminate_group(pid_t pid) {
    if (pid <= 1) return false;
    siginfo_t info;
    while (waitid(P_PID, pid, &info, WEXITED | WNOHANG | WNOWAIT))
        if (errno != EINTR) return false;
    return !kill(-pid, SIGTERM);
}

static void cleanup(void) {
    if (have_authority) unlink(authority);
    bool stop_app = terminate_group(app);
    bool stop_xvfb = terminate_group(xvfb);
    if (stop_app || stop_xvfb) usleep(500000);
    if (stop_app) kill(-app, SIGKILL);
    if (stop_xvfb) kill(-xvfb, SIGKILL);
    if (app > 1) while (waitpid(-app, NULL, 0) > 0 || errno == EINTR) {}
    if (xvfb > 1) while (waitpid(-xvfb, NULL, 0) > 0 || errno == EINTR) {}
}

static int authorize(const char *number) {
    /* Xauthority FamilyWild, no address, three-digit display, name and cookie. */
    struct {
        unsigned char family[2], address_len[2], number_len[2], display[3];
        unsigned char name_len[2], name[18], cookie_len[2], cookie[16];
    } record = {.family = {255, 255}, .number_len = {0, 3}, .name_len = {0, 18},
                .name = "MIT-MAGIC-COOKIE-1", .cookie_len = {0, 16}};
    memcpy(record.display, number, sizeof record.display);
    if (getrandom(record.cookie, sizeof record.cookie, 0) != sizeof record.cookie) return -EIO;
    int fd = mkstemp(authority);
    if (fd < 0) return -errno;
    have_authority = true;
    int rc = 0;
    if (fchmod(fd, 0600) || write(fd, &record, sizeof record) != sizeof record) rc = -EIO;
    if (close(fd) && !rc) rc = -errno;
    if (!rc && setenv("XAUTHORITY", authority, 1)) rc = -errno;
    return rc;
}

static pid_t spawn(char **cmd, const sigset_t *old) {
    pid_t pid = fork();
    if (!pid) {
        if (setpgid(0, 0) || sigprocmask(SIG_SETMASK, old, NULL)) _exit(126);
        signal(SIGPIPE, SIG_DFL);
        if (!xvfb) signal(SIGUSR1, SIG_IGN);
        execvp(*cmd, cmd);
        perror(*cmd);
        _exit(127);
    }
    if (pid > 0) setpgid(pid, pid);
    return pid;
}

static int run(char **cmd) {
    char name[16], path[64], size[32];
    int i;
    for (i = 0; i < 900; i++) {
        int n = 100 + (getpid() % 800 + i) % 900;
        snprintf(path, sizeof path, "/tmp/.X11-unix/X%d", n);
        if (!access(path, F_OK) || errno != ENOENT) continue;
        snprintf(path, sizeof path, "/tmp/.X%d-lock", n);
        if (!access(path, F_OK) || errno != ENOENT) continue;
        snprintf(name, sizeof name, ":%d", n);
        break;
    }
    if (i == 900) return -EADDRINUSE;
    if (prctl(PR_SET_CHILD_SUBREAPER, 1)) return -errno;
    sigset_t mask, old;
    sigemptyset(&mask);
    if (signal(SIGCHLD, SIG_DFL) == SIG_ERR) return -errno;
    sigaddset(&mask, SIGCHLD);
    sigaddset(&mask, SIGINT);
    sigaddset(&mask, SIGTERM);
    sigaddset(&mask, SIGUSR1);
    if (sigprocmask(SIG_BLOCK, &mask, &old)) return -errno;
    int signals = signalfd(-1, &mask, SFD_CLOEXEC);
    if (signals < 0) return -errno;
    if (width > SCREEN_SIDE) {
        max_width = width;
        max_height = MAX_PIXELS / width;
    } else if (height > SCREEN_SIDE) {
        max_height = height;
        max_width = MAX_PIXELS / height;
    }
    snprintf(size, sizeof size, "%ux%ux24", max_width, max_height);
    int rc = authorize(name + 1);
    if (rc) return rc;
    char *args[] = {"Xvfb", name, "-auth", authority, "-screen", "0", size, "-nolisten", "tcp", "-noreset", NULL};
    if (setenv("DISPLAY", name, 1) || setenv("MOZ_NO_REMOTE", "1", 0) ||
        setenv("MOZ_DBUS_REMOTE", "0", 0) || unsetenv("WAYLAND_DISPLAY") ||
        unsetenv("WAYLAND_SOCKET")) return -errno;
    xvfb = spawn(args, &old);
    if (xvfb < 0) return -errno;
    // Wait for our own X server's ready signal before connecting to the selected display.
    struct signalfd_siginfo info;
    if (poll(&(struct pollfd){signals, POLLIN, 0}, 1, 3000) != 1) return -ETIMEDOUT;
    if (read(signals, &info, sizeof info) != sizeof info || info.ssi_signo != SIGUSR1 ||
        info.ssi_pid != (unsigned)xvfb) return -EIO;
    dpy = XOpenDisplay(name);
    if (!dpy) return -ENODEV;
    XSetErrorHandler(x_error);
    XSetIOErrorHandler(x_io_error);
    int error;
    if (!XDamageQueryExtension(dpy, &damage_event, &error)) return -ENOTSUP;
    root = DefaultRootWindow(dpy);
    resize_screen();
    net_name = XInternAtom(dpy, "_NET_WM_NAME", False);
    XSelectInput(dpy, root, SubstructureNotifyMask | PropertyChangeMask);
    damage = XDamageCreate(dpy, root, XDamageReportNonEmpty);
    parts = XFixesCreateRegion(dpy, NULL, 0);
    create_image();
    XDamageSubtract(dpy, damage, None, None);
    XSync(dpy, True);
    app = spawn(cmd, &old);
    if (app < 0) return -errno;
    rc = loop(signals);
    close(signals);
    return rc;
}

static int background_fps(const char *value) {
    char *end;
    unsigned long long n = strtoull(value, &end, 10);
    return n > 60 || *end || *value < '0' || *value > '9' ? -1 : (int)n;
}

int main(int argc, char **argv) {
    const char *background = getenv("N2T_BACKGROUND_FPS");
    const char *url = "unix://";
    uint64_t caps = N2T_CAP_KEYMAP | N2T_CAP_VISIBILITY | N2T_CAP_SHARING | N2T_CAP_RASTER_TILE |
                    N2T_CAP_SHM | N2T_CAP_LZ4 | N2T_CAP_ZSTD;
    int i = 1;
    while (i < argc && argv[i][0] == '-') {
        char *opt = argv[i++];
        if (!strcmp(opt, "--") || !strcmp(opt, "--command")) break;
        if (!strcmp(opt, "--no-shm")) { no_shm = true; caps &= ~N2T_CAP_SHM; continue; }
        if (!strcmp(opt, "--no-throttle")) { throttle = false; continue; }
        if (i == argc) goto usage;
        char *v = argv[i++];
        if (!strcmp(opt, "--connect")) url = v;
        else if (!strcmp(opt, "--compress")) {
            if (!strcmp(v, "raw")) codec = 0;
            else if (!strcmp(v, "lz4")) codec = N2T_FLAG_COMPRESSED_LZ4;
            else if (!strcmp(v, "zstd")) codec = N2T_FLAG_COMPRESSED_ZSTD;
            else if (!strcmp(v, "auto")) codec = -1;
            else goto usage;
        } else if (!strcmp(opt, "--background-fps")) {
            background = NULL;
            bg_fps = background_fps(v);
            if (bg_fps < 0) goto usage;
        } else {
            char *end;
            unsigned long long n = strtoull(v, &end, 10);
            if (!n || n > UINT32_MAX || *end || *v < '0' || *v > '9') goto usage;
            if (!strcmp(opt, "--session")) session = n;
            else if (!strcmp(opt, "--width")) width = n;
            else if (!strcmp(opt, "--height")) height = n;
            else goto usage;
        }
    }
    if (i == argc || !*argv[i] || windows(width, height)) goto usage;
    if (background) {
        if (!strcmp(background, "off") || !strcmp(background, "false")) throttle = false;
        else {
            int fps = background_fps(background);
            if (fps >= 0) bg_fps = fps;
        }
    }
    n2t_log_init("n2t-x11");
    n2t_log_crash_init();
    signal(SIGPIPE, SIG_IGN);
    setlocale(LC_CTYPE, "C.UTF-8");
    if (atexit(cleanup)) return 1;
    int rc = connect_server(url, caps);
    if (!rc) rc = run(argv + i);
    if (dpy) {
        drop_image();
        xkb_keymap_unref(keymap);
        XCloseDisplay(dpy);
    }
    /* Leave time for both groups within the managed one-second shutdown window. */
    if (target && !quit && !n2t_client_surface_destroy(client, target)) n2t_client_flush(client, 250);
    if (client) n2t_client_destroy(client);
    n2t_shm_destroy(&shared);
    if (rc < 0) {
        n2t_log_msg(N2T_LOG_ERROR, "bridge failed: %s (%d)", strerror(-rc), rc);
        fprintf(stderr, "n2t-x11: %s\n", strerror(-rc));
    }
    return rc < 0 ? 1 : rc;
usage:
    fprintf(stderr, "usage: n2t-x11 [--connect URL] [--session ID] [--width W] [--height H] "
                    "[--compress auto|raw|lz4|zstd] [--no-shm] [--background-fps N] [--no-throttle] "
                    "[--] COMMAND [ARGS...]\n");
    return 2;
}
#endif
