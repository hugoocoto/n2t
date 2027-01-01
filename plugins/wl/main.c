#define _GNU_SOURCE
#include "n2t_client.h"

static bool valid_pointer_source(uint64_t caps, uint32_t viewer, bool visible, uint8_t action) {
    return !(caps & N2T_CAP_POINTER_SOURCE) ||
           (viewer && visible == (action != N2T_POINTER_ACTION_LEAVE));
}

#ifndef N2T_WL_TEST_POINTER_SOURCE
#include "n2t_log.h"
#include "../../gui/n2t_paste.h"
#include "../imgui/n2t_utf8.h"
#define n2t_shm_attach n2t_unused_map
#include "n2t_shm.h"
#undef n2t_shm_attach
#include "wl_dmabuf.h"
#include "gestures-protocol.h"
#include "text-input-protocol.h"
#include "xdg-shell-protocol.h"
#include "viewporter-protocol.h"
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pixman.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/signalfd.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <wayland-server.h>
#include "../keymap.h"

#define HAVE_SHM_BUFFER_REF (WAYLAND_VERSION_MAJOR > 1 || WAYLAND_VERSION_MINOR >= 24)

typedef struct wl_resource Resource;
typedef struct Surface Surface;
typedef pixman_region32_t Region;
typedef struct {
    int w, h, x, y, aw, ah, dx, dy, anchor, gravity;
} Position;

typedef struct Commit {
    struct Commit *next;
    int depth, count, w, h;
    pixman_image_t *image;
    pixman_transform_t transform;
    Region damage, input;
    bool has_input;
    struct wl_list callbacks;
    bool constant;
    struct {
        Surface *child;
        int dx, dy;
        bool below;
    } order[];
} Commit;

struct Surface {
    Resource *wl, *xdg, *role, *buffer, *viewport;
    struct wl_listener lost;
    Surface *parent;
    Position position;
    struct wl_list link, children, pending;
    struct wl_list pending_link, pending_children;
    Commit *commits;
    int pending_dx, pending_dy;
    bool pending_below, pending_add;
    Region damage, pixels, input, pending_input;
    bool pending_has_input;
    pixman_image_t *image, *next;
    int x, y, dx, dy, w, h, scale, gx, gy, dw, dh, nw, nh;
    double sx, sy, sw, sh;
    pixman_transform_t transform, staged_transform;
    int orientation;
    bool constant;
    bool attached, sync, below, popup, grabbing, configured, mapped, has_input;
};

typedef struct {
    uint32_t commits;
    bool pending;
} TextInput;

typedef struct {
    struct wl_list link;
    bool compare;
    unsigned request;
    n2t_string text;
} PendingText;

static struct wl_display *display;
static struct wl_list roots, keyboards, pointers, outputs, devices, ready;
/* All wl_seat bindings refer to the same seat. Only one text input can be enabled. */
static struct wl_list text_inputs, pending_text;
static Resource *enabled_text;
static uint32_t paired_char;
static bool paired_paste, held_keys[sizeof hid_names / sizeof *hid_names];
static struct wl_list pinches, active_pinches;
static bool pinch_fallback;
static double pinch_scale;
static unsigned finger_axes;
static Surface *focus, *hover, *grab;
static uint32_t pointer_owner, pointer_source;
static bool pointer_visible;
static float pointer_x, pointer_y;
static struct xkb_keymap *keymap;
static n2t_shm keys, shared;
static n2t_client *client;
static uint32_t session, target;
static int width = 960, height = 640, codec, failure, bg_fps = 2;
static bool use_shm, busy, quit, software, focused = true, throttle = true, hidden;
static bool input_pending, early_frame;
static uint32_t last_mods, last_keys;
enum { LAST_TEXT_HID = 100 }; /* Non-US backslash */
static uint32_t level_mods[4], characters[4][LAST_TEXT_HID + 1];
static n2t_wl_dmabuf *gpu;
static uint64_t sequence;
static pixman_image_t *canvas;
static Region dirty;
#ifdef N2T_WL_HAVE_DMABUF
enum { GPU_RELEASE_MS = 250 };
static int gpu_socket = -1;
static n2t_gpu_frame sent;
static bool waiting_release, restore_snapshot;
static uint32_t sent_at, gpu_link_id;
static n2t_wl_gpu_trace gpu_times, *gpu_trace;
#endif
static struct {
    pixman_image_t *image;
    pixman_box32_t remaining;
    int x;
    struct wl_list callbacks;
} raster;
static const char mime[] = "text/plain;charset=utf-8";
static int copy_fd = -1, paste_fd = -1;
static size_t pending_bytes;
static unsigned clipboard_requests, clipboard_replies, paste_request;
static uint8_t *copy_data, *paste_data;
static size_t copied, remaining, written;

static bool queued_input, trace_input;
static unsigned long long dispatch_ns, damage_ns;

static unsigned long long now_ns(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return t.tv_sec * 1000000000ull + t.tv_nsec;
}

static uint32_t now(void) { return now_ns() / 1000000; }

static void queue_input(void) {
    if (trace_input && !queued_input) dispatch_ns = now_ns();
    queued_input = true;
}

static void flush_clients(bool before_render) {
    wl_display_flush_clients(display);
    if (trace_input && queued_input)
        fprintf(stderr, "n2t-wl-input dispatch_ns=%llu flush_ns=%llu before_render=%d\n",
                dispatch_ns, now_ns(), before_render);
    queued_input = false;
}

static uint32_t serial(void) { return wl_display_next_serial(display); }
static void *data(Resource *r) { return r ? wl_resource_get_user_data(r) : NULL; }
static bool owns(Resource *r, Surface *s) {
    return s && wl_resource_get_client(r) == wl_resource_get_client(s->wl);
}

static void enter(Resource *r, Surface *s) {
    struct wl_array empty = {0};
    wl_keyboard_send_enter(r, serial(), s->wl, &empty);
    wl_keyboard_send_modifiers(r, serial(), last_mods, 0, 0, 0);
}

static void offer_text(Resource *device);

static void cancel_copy(void) {
    if (copy_fd >= 0) close(copy_fd);
    copy_fd = -1;
}

static void cancel_paste(void) {
    if (paste_fd >= 0) close(paste_fd);
    paste_fd = -1;
    written = remaining = 0;
    free(paste_data);
    paste_data = NULL;
}

static void move_list(struct wl_list *to, struct wl_list *from) {
    wl_list_insert_list(to->prev, from);
    wl_list_init(from);
}

static void end_pinch(bool cancelled) {
    Resource *r;
    wl_resource_for_each(r, &active_pinches) {
        queue_input();
        zwp_pointer_gesture_pinch_v1_send_end(r, serial(), now(), cancelled);
    }
    move_list(&pinches, &active_pinches);
    pinch_fallback = false;
}

static void axes(Resource *r, n2t_scroll_event w) {
    bool frame = wl_resource_get_version(r) >= 5;
    bool finger = frame && (w.modifiers & N2T_SCROLL_FINGER);
    uint32_t t = now();
    if (finger) wl_pointer_send_axis_source(r, WL_POINTER_AXIS_SOURCE_FINGER);
    if (w.dy) wl_pointer_send_axis(r, t, WL_POINTER_AXIS_VERTICAL_SCROLL, wl_fixed_from_double(-10 * w.dy));
    if (w.dx) wl_pointer_send_axis(r, t, WL_POINTER_AXIS_HORIZONTAL_SCROLL, wl_fixed_from_double(10 * w.dx));
    if (finger && (w.modifiers & N2T_SCROLL_STOP_Y)) wl_pointer_send_axis_stop(r, t, WL_POINTER_AXIS_VERTICAL_SCROLL);
    if (finger && (w.modifiers & N2T_SCROLL_STOP_X)) wl_pointer_send_axis_stop(r, t, WL_POINTER_AXIS_HORIZONTAL_SCROLL);
    if (frame) wl_pointer_send_frame(r);
}

static void cancel_gestures(void) {
    end_pinch(true);
    if (!finger_axes) return;
    Resource *r;
    wl_resource_for_each(r, &pointers) if (owns(r, hover))
        axes(r, (n2t_scroll_event){0, 0, N2T_SCROLL_FINGER | finger_axes});
    finger_axes = 0;
}

static void reset_keyboard(void) {
    paired_char = 0;
    paired_paste = false;
    memset(held_keys, 0, sizeof held_keys);
}

static void keyboard_focus(Surface *old, Surface *s) {
    reset_keyboard();
    enabled_text = NULL;
    PendingText *p, *next;
    wl_list_for_each_safe(p, next, &pending_text, link) {
        wl_list_remove(&p->link);
        free(p);
    }
    pending_bytes = 0;
    Resource *r;
    wl_resource_for_each(r, &text_inputs) {
        TextInput *input = data(r);
        input->pending = false;
        if (owns(r, old)) zwp_text_input_v3_send_leave(r, old->wl);
    }
    wl_resource_for_each(r, &keyboards) {
        if (owns(r, old)) wl_keyboard_send_leave(r, serial(), old->wl);
        if (owns(r, s)) enter(r, s);
    }
    wl_resource_for_each(r, &text_inputs) if (owns(r, s)) zwp_text_input_v3_send_enter(r, s->wl);
    wl_resource_for_each(r, &devices) if (owns(r, s)) offer_text(r);
}

static void activate(Surface *s) {
    if (focus == s) return;
    cancel_gestures();
    cancel_copy();
    cancel_paste();
    if (focused) keyboard_focus(focus, s);
    focus = s;
}

static uint32_t mod_mask(const char *name) {
    unsigned bit = xkb_keymap_mod_get_index(keymap, name);
    return bit < 32 ? 1u << bit : 0;
}

static uint32_t xkb_mods(uint32_t n2t_mods) {
    static const char *const mods[] = {XKB_MOD_NAME_SHIFT, XKB_MOD_NAME_CTRL, XKB_MOD_NAME_ALT, XKB_MOD_NAME_LOGO};
    uint32_t mask = 0;
    if (right_alt && altgr) {
        mask = mod_mask("Mod5");
        n2t_mods &= ~N2T_MODIFIER_ALT;
    }
    for (int i = 0; i < 4; i++)
        if (n2t_mods & (1u << i)) mask |= mod_mask(mods[i]);
    return mask;
}

static void key(n2t_key_event k) {
    unsigned id = k.hid_usage & 65535, page = k.hid_usage >> 16;
    if (!focused || (page && page != 7) || id >= sizeof held_keys / sizeof *held_keys || !hid_names[id]) return;
    xkb_keycode_t code = xkb_keymap_key_by_name(keymap, hid_names[id]);
    if (code == XKB_KEYCODE_INVALID || code < 8) return;
    bool repeat = k.action == N2T_KEY_ACTION_REPEAT;
    if (!repeat) {
        if (id == 230) right_alt = k.action != N2T_KEY_ACTION_RELEASE;
        last_keys = k.modifiers;
        last_mods = xkb_mods(last_keys);
        held_keys[id] = false;
    }
    Resource *r;
    /* Viewer SET stays on the server. Refresh the selection before Ctrl+[Shift+]V. */
    bool paste = id == 0x19 && k.action == N2T_KEY_ACTION_PRESS &&
                 (k.modifiers & ~N2T_MODIFIER_SHIFT) == N2T_MODIFIER_CTRL;
    if (paste)
        wl_resource_for_each(r, &devices) if (owns(r, focus)) offer_text(r);
    wl_resource_for_each(r, &keyboards) if (!repeat && owns(r, focus)) {
        wl_keyboard_send_modifiers(r, serial(), last_mods, 0, 0, 0);
        queue_input();
        wl_keyboard_send_key(r, serial(), now(), code - 8, k.action);
        input_pending = true;
        held_keys[id] = k.action == N2T_KEY_ACTION_PRESS;
    }
    /* Wayland clients repeat held keys locally. SDL still pairs each repeat with text. */
    if (!held_keys[id]) return;
    paired_paste = paste && (k.modifiers & N2T_MODIFIER_SHIFT);
    bool third = altgr && right_alt;
    unsigned level = !!(k.modifiers & N2T_MODIFIER_SHIFT) + 2 * third;
    if (id <= LAST_TEXT_HID && xkb_mods(k.modifiers) == level_mods[level])
        paired_char = characters[level][id];
}

static void type_character(uint32_t ch) {
    if (ch == '\n') ch = '\r';
    if (!n2t_layout_scalar(ch) && ch != '\r' && ch != '\t') return;
    for (unsigned level = 0; level < 4; level++) {
        for (unsigned id = 4; id <= LAST_TEXT_HID; id++) {
            if (characters[level][id] != ch) continue;
            uint32_t code = xkb_keymap_key_by_name(keymap, hid_names[id]) - 8;
            Resource *r;
            wl_resource_for_each(r, &keyboards) if (owns(r, focus)) {
                if (level_mods[level] != last_mods)
                    wl_keyboard_send_modifiers(r, serial(), level_mods[level], 0, 0, 0);
                wl_keyboard_send_key(r, serial(), now(), code, WL_KEYBOARD_KEY_STATE_PRESSED);
                wl_keyboard_send_key(r, serial(), now(), code, WL_KEYBOARD_KEY_STATE_RELEASED);
                if (level_mods[level] != last_mods)
                    wl_keyboard_send_modifiers(r, serial(), last_mods, 0, 0, 0);
            }
            return;
        }
    }
}

static void deliver_text(n2t_string text) {
    queue_input();
    input_pending = true;
    while (text.len) {
        unsigned n;
        if (enabled_text) {
            /* Leave room for Wayland framing and never split a UTF-8 scalar. */
            char chunk[4001];
            n = text.len < sizeof chunk ? text.len : sizeof chunk - 1;
            while (n < text.len && (text.data[n] & 0xc0) == 0x80) n--;
            memcpy(chunk, text.data, n);
            chunk[n] = 0;
            TextInput *input = data(enabled_text);
            zwp_text_input_v3_send_commit_string(enabled_text, chunk);
            zwp_text_input_v3_send_done(enabled_text, input->commits);
        } else {
            int32_t ch;
            int bytes = n2t_utf8_decode(text.data, text.len, &ch);
            if (bytes <= 0) return;
            n = bytes;
            type_character(ch);
        }
        text.data += n;
        text.len -= n;
    }
}

static Surface *hit(struct wl_list *list, double x, double y, Surface *parent) {
    Surface *s;
    for (int below = 0; below <= 1; below++) {
        wl_list_for_each_reverse(s, list, link) {
            if (!s->mapped || s->below != below) continue;
            Surface *found = hit(&s->children, x, y, s);
            if (found) return found;
        }
        if (parent && x >= parent->x && y >= parent->y && x < parent->x + parent->w && y < parent->y + parent->h &&
            (!parent->has_input ||
             pixman_region32_contains_point(&parent->input, x - parent->x, y - parent->y, NULL)))
            return parent;
    }
    return NULL;
}

/* Keep the recipients selected at begin even if subscriptions change mid-gesture. */
static bool handle_gesture(n2t_scroll_event w) {
    Resource *r, *next;
    if (w.modifiers & N2T_SCROLL_PINCH_BEGIN) {
        cancel_gestures();
        pinch_scale = 1;
        wl_resource_for_each_safe(r, next, &pinches) if (data(r) && owns(r, hover)) {
            wl_list_remove(wl_resource_get_link(r));
            wl_list_insert(&active_pinches, wl_resource_get_link(r));
            queue_input();
            zwp_pointer_gesture_pinch_v1_send_begin(r, serial(), now(), hover->wl, 2);
        }
        pinch_fallback = hover && wl_list_empty(&active_pinches);
        return true;
    }
    if (w.modifiers & N2T_SCROLL_PINCH_END) {
        end_pinch(false);
        return true;
    }
    if (w.modifiers & N2T_SCROLL_PINCH_UPDATE) {
        if (pinch_fallback) return false;
        if (wl_list_empty(&active_pinches)) return true;
        pinch_scale *= pow(1.15, w.dy);
        if (!isfinite(pinch_scale) || pinch_scale < wl_fixed_to_double(1) ||
            pinch_scale > wl_fixed_to_double(INT32_MAX)) {
            end_pinch(true);
            return true;
        }
        wl_resource_for_each(r, &active_pinches) {
            queue_input();
            zwp_pointer_gesture_pinch_v1_send_update(r, now(), 0, 0, wl_fixed_from_double(pinch_scale), 0);
            if (focused) input_pending = true;
        }
        return true;
    }
    if (hover && (w.modifiers & N2T_SCROLL_FINGER)) {
        if (w.dx) finger_axes |= N2T_SCROLL_STOP_X;
        if (w.dy) finger_axes |= N2T_SCROLL_STOP_Y;
        finger_axes &= ~w.modifiers;
    }
    return false;
}

static void end_grab(Surface *s) {
    s->grabbing = false;
    if (grab == s) grab = s->parent && s->parent->grabbing ? s->parent : NULL;
}

static const unsigned buttons[] = {0, 0x110, 0x112, 0x111, 0x113, 0x114};

static void leave_pointer(bool notify) {
    cancel_gestures();
    Resource *r;
    wl_resource_for_each(r, &pointers) if (owns(r, hover)) {
        unsigned *held = data(r);
        if (notify) {
            queue_input();
            for (unsigned i = 1; i <= 5; i++)
                if (*held & (1u << i)) wl_pointer_send_button(r, serial(), now(), buttons[i], false);
            wl_pointer_send_leave(r, serial(), hover->wl);
            if (wl_resource_get_version(r) >= 5) wl_pointer_send_frame(r);
        }
        *held = 0;
    }
    hover = NULL;
    pointer_owner = 0;
}

static void dispatch_pointer(Surface *s, n2t_pointer_event p, n2t_scroll_event *wheel, unsigned bit) {
    if (hover != s) cancel_gestures();
    Resource *r;
    wl_resource_for_each(r, &pointers) {
        if (!owns(r, hover) && !owns(r, s)) continue;
        if (!wheel || wheel->dx || wheel->dy || wl_resource_get_version(r) >= 5) queue_input();
        if (hover != s && owns(r, hover)) wl_pointer_send_leave(r, serial(), hover->wl);
        if (owns(r, s)) {
            if (wheel) {
                if (focused && (wheel->dx || wheel->dy)) input_pending = true;
                uint32_t wmask = xkb_mods(wheel->modifiers);
                uint32_t previous = owns(r, focus) ? last_mods : 0;
                bool sync_mods = wmask != previous && (wheel->dx || wheel->dy);
                if (sync_mods) {
                    Resource *kb;
                    wl_resource_for_each(kb, &keyboards) if (owns(kb, s))
                        wl_keyboard_send_modifiers(kb, serial(), wmask, 0, 0, 0);
                }
                axes(r, *wheel);
                if (sync_mods) {
                    Resource *kb;
                    wl_resource_for_each(kb, &keyboards) if (owns(kb, s))
                        wl_keyboard_send_modifiers(kb, serial(), previous, 0, 0, 0);
                }
                continue;
            } else {
                wl_fixed_t x = wl_fixed_from_double(p.x - s->x), y = wl_fixed_from_double(p.y - s->y);
                if (hover != s) wl_pointer_send_enter(r, serial(), s->wl, x, y);
                wl_pointer_send_motion(r, now(), x, y);
                unsigned *held = data(r);
                bool press = p.action == N2T_POINTER_ACTION_PRESS;
                if (bit && (press || (*held & bit))) {
                    if (press) *held |= bit;
                    else *held &= ~bit;
                    wl_pointer_send_button(r, serial(), now(), buttons[p.button], press);
                }
                if (focused && (bit || p.action == N2T_POINTER_ACTION_MOVE)) input_pending = true;
            }
        }
        if (wl_resource_get_version(r) >= 5) wl_pointer_send_frame(r);
    }
    hover = s;
}

static void pointer(n2t_pointer_event p, n2t_scroll_event *wheel, uint32_t source) {
    if (wheel) {
        if (!handle_gesture(*wheel)) dispatch_pointer(hover, p, wheel, 0);
        return;
    }
    if (source && source != pointer_owner &&
        (p.action == N2T_POINTER_ACTION_LEAVE || p.action == N2T_POINTER_ACTION_RELEASE)) return;
    if (source != pointer_owner && hover) leave_pointer(true);
    /* Only pointer resources that received a press participate in its implicit grab. */
    unsigned held = 0;
    Resource *r;
    wl_resource_for_each(r, &pointers) held |= *(unsigned *)data(r);
    if (p.action == N2T_POINTER_ACTION_LEAVE) {
        if (held && source) cancel_gestures();
        else leave_pointer(true);
        return;
    }
    if (!isfinite(p.x) || !isfinite(p.y)) return;
    bool press = p.action == N2T_POINTER_ACTION_PRESS, release = p.action == N2T_POINTER_ACTION_RELEASE;
    unsigned bit = 0;
    if (press || release) {
        if (!p.button || p.button > 5) return;
        bit = 1u << p.button;
    }
    if ((release && !(held & bit)) || (press && (held & bit))) return;
    pointer_owner = source;
    pointer_x = p.x;
    pointer_y = p.y;
    Surface *s = hit(&roots, p.x, p.y, NULL);
    if (grab && !owns(grab->wl, s)) {
        if (press) {
            queue_input();
            xdg_popup_send_popup_done(grab->role);
            if (focused) input_pending = true;
            end_grab(grab);
            return;
        }
        s = NULL;
    }
    dispatch_pointer(held ? hover : s, p, NULL, bit);
    if (release && held == bit && s != hover) {
        p.action = N2T_POINTER_ACTION_MOVE;
        dispatch_pointer(s, p, NULL, 0);
    }
}

static void output(Resource *r) {
    wl_output_send_mode(r, WL_OUTPUT_MODE_CURRENT | WL_OUTPUT_MODE_PREFERRED, width, height, 60000);
    if (wl_resource_get_version(r) >= 2) {
        wl_output_send_scale(r, 1);
        wl_output_send_done(r);
    }
}

static int offset(int anchor, int gravity, int span, int size, bool horizontal) {
    static const int direction[][2] = {{0, 0},   {0, -1}, {0, 1},  {-1, 0}, {1, 0},
                                       {-1, -1}, {-1, 1}, {1, -1}, {1, 1}};
    return (direction[anchor][!horizontal] + 1) * span / 2 + (direction[gravity][!horizontal] - 1) * size / 2;
}

static void configure_popup(Surface *s) {
    Position *pos = &s->position;
    int x = pos->x + pos->dx + offset(pos->anchor, pos->gravity, pos->aw, pos->w, true);
    int y = pos->y + pos->dy + offset(pos->anchor, pos->gravity, pos->ah, pos->h, false);
    s->dx = x + s->parent->gx;
    s->dy = y + s->parent->gy;
    xdg_popup_send_configure(s->role, x, y, pos->w, pos->h);
    xdg_surface_send_configure(s->xdg, serial());
    s->configured = true;
}

static void configure(Surface *s) {
    uint32_t flags[2] = {XDG_TOPLEVEL_STATE_MAXIMIZED};
    size_t count = 1;
    if (focused && !hidden) flags[count++] = XDG_TOPLEVEL_STATE_ACTIVATED;
#ifdef XDG_TOPLEVEL_STATE_SUSPENDED_SINCE_VERSION
    int version = wl_resource_get_version(s->role);
    if (!s->configured && version >= XDG_TOPLEVEL_WM_CAPABILITIES_SINCE_VERSION)
        xdg_toplevel_send_wm_capabilities(s->role, &(struct wl_array){0});
    if (hidden && version >= XDG_TOPLEVEL_STATE_SUSPENDED_SINCE_VERSION)
        flags[count++] = XDG_TOPLEVEL_STATE_SUSPENDED;
#endif
    struct wl_array states = {count * sizeof *flags, sizeof flags, flags};
    xdg_toplevel_send_configure(s->role, width, height, &states);
    xdg_surface_send_configure(s->xdg, serial());
    s->configured = true;
}

static void configure_roots(void) {
    Surface *s;
    wl_list_for_each(s, &roots, link) if (s->role && s->xdg && !s->popup && s->configured) configure(s);
}

static int fatal(const char *reason, int rc) {
    n2t_log_msg(N2T_LOG_ERROR, "%s: %s (%d)", reason, strerror(-rc), rc);
    fprintf(stderr, "n2t-wl: %s: %s (%d)\n", reason, strerror(-rc), rc);
    return rc;
}

#ifdef N2T_WL_HAVE_DMABUF
static void retire_gpu_link(void) {
    if (!gpu_link_id) return;
    int rc = n2t_client_gpu_retired(client, target, gpu_link_id);
    if (rc) failure = fatal("GPU retirement", rc);
    gpu_link_id = 0;
}

static void close_gpu_link(void) {
    if (gpu_socket < 0) return;
    shutdown(gpu_socket, SHUT_RDWR);
    close(gpu_socket);
    gpu_socket = -1;
    waiting_release = false;
    n2t_wl_dmabuf_retire(gpu);
    if (sent.sequence) {
        /* Repair the server's last CPU image even when a static app is paused. */
        restore_snapshot = true;
        pixman_region32_union_rect(&dirty, &dirty, 0, 0, width, height);
        sent = (n2t_gpu_frame){0};
    } else retire_gpu_link();
}
#endif

static void resize(uint32_t w, uint32_t h) {
    if (canvas && w == (unsigned)width && h == (unsigned)height) return;
    if (!extent(w, h)) { failure = fatal("resize", -EINVAL); return; }
    if (raster.image) {
        pixman_image_unref(raster.image);
        raster.image = NULL;
        raster.remaining = (pixman_box32_t){0};
        raster.x = 0;
    }
    if (canvas) {
#ifdef N2T_WL_HAVE_DMABUF
        close_gpu_link();
#endif
        pixman_image_unref(canvas);
        pixman_region32_union_rect(&dirty, &dirty, 0, 0, w, h);
    }
    canvas = pixman_image_create_bits(PIXMAN_a8b8g8r8, w, h, NULL, 0);
    if (!canvas) { failure = fatal("canvas allocation", -ENOMEM); return; }
    width = w;
    height = h;
    Resource *r;
    wl_resource_for_each(r, &outputs) output(r);
    configure_roots();
}

/* Tie the backing to the image so synchronized subsurfaces can stage a separate commit. */
typedef struct {
    Resource *resource;
    struct wl_listener lost;
    struct wl_shm_buffer *shm;
    n2t_wl_buffer *dma;
    unsigned long long commit_ns;
} Backing;

static void lost_backing(struct wl_listener *listener, void *resource) {
    Backing *b = wl_container_of(listener, b, lost);
    (void)resource;
    wl_list_remove(&listener->link);
    b->resource = NULL;
}

static void release_backing(pixman_image_t *image, void *data) {
    Backing *b = data;
    (void)image;
    if (b->resource) {
        wl_list_remove(&b->lost.link);
        if (!wl_resource_get_destroy_listener(b->resource, lost_backing)) wl_buffer_send_release(b->resource);
    }
#if HAVE_SHM_BUFFER_REF
    if (b->shm) wl_shm_buffer_unref(b->shm);
#endif
#ifdef N2T_WL_HAVE_DMABUF
    if (b->dma) n2t_wl_dmabuf_unref(b->dma);
#endif
    free(b);
}

static bool acquire_pixels(pixman_image_t *image) {
    Backing *b = pixman_image_get_destroy_data(image);
    if (!b) return true;
    int w = pixman_image_get_width(image), h = pixman_image_get_height(image);
    uint32_t *dst = pixman_image_get_data(image);
    if (b->shm) {
        int stride = wl_shm_buffer_get_stride(b->shm);
        wl_shm_buffer_begin_access(b->shm);
        uint8_t *src = wl_shm_buffer_get_data(b->shm);
        for (int y = 0; y < h; y++) memcpy(dst + y * w, src + (size_t)y * stride, w * 4);
        wl_shm_buffer_end_access(b->shm);
#ifdef N2T_WL_HAVE_DMABUF
    } else if (n2t_wl_dmabuf_read(gpu, b->dma, 0, 0, w, h, dst, w, NULL)) {
        n2t_log_msg(N2T_LOG_ERROR, "DMA-BUF read failed for %dx%d buffer", w, h);
        return false;
#endif
    }
    pixman_image_set_destroy_function(image, NULL, NULL);
    release_backing(image, b);
    return true;
}

static bool paint(Surface *s, pixman_box32_t b) {
    Surface *c;
    wl_list_for_each(c, &s->children, link)
        if (c->mapped && c->below && !paint(c, b)) return false;
    int x = b.x1 > s->x ? b.x1 : s->x, y = b.y1 > s->y ? b.y1 : s->y;
    int right = b.x2 < s->x + s->w ? b.x2 : s->x + s->w;
    int bottom = b.y2 < s->y + s->h ? b.y2 : s->y + s->h;
    if (x < right && y < bottom) {
        if (!acquire_pixels(s->image)) return false;
        /* Pixman can skip composites whose source extent reaches 32767. */
        pixman_transform_t transform = s->transform;
        for (int i = 0; i < 2; i++) {
            pixman_fixed_t *row = transform.matrix[i];
            row[2] += row[0] * (x - s->x) + row[1] * (y - s->y);
        }
        pixman_image_set_transform(s->image, &transform);
        pixman_image_composite32(PIXMAN_OP_OVER, s->image, NULL, canvas, 0, 0, 0, 0, x, y, right - x, bottom - y);
    }
    wl_list_for_each(c, &s->children, link)
        if (c->mapped && !c->below && !paint(c, b)) return false;
    return true;
}

static int write_shm(int fd, const void *data, size_t size, off_t offset) {
    const uint8_t *p = data;
    while (size) {
        ssize_t n = pwrite(fd, p, size, offset);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0) return -errno;
        if (!n) return -EIO;
        p += n;
        size -= n;
        offset += n;
    }
    return 0;
}

static int send_tile(void) {
    pixman_box32_t *b = &raster.remaining;
    int pixels = ((int)n2t_client_get_info(client)->max_payload_len - 26) / 4;
    if (pixels < 1) return -EMSGSIZE;
    int w = b->x2 - raster.x;
    if (w > pixels) w = pixels;
    int rows = w == b->x2 - b->x1 ? pixels / w : 1;
    if (rows > b->y2 - b->y1) rows = b->y2 - b->y1;
    int stride = pixman_image_get_stride(raster.image) / 4;
    uint32_t *src = pixman_image_get_data(raster.image) + b->y1 * stride + raster.x;
    uint32_t *buf = NULL;
    if (rows > 1 && stride != w) {
        buf = malloc(rows * w * 4);
        if (!buf) return -ENOMEM;
        for (int i = 0; i < rows; i++) memcpy(buf + i * w, src + i * stride, w * 4);
        src = buf;
    }
    n2t_raster_tile t = {raster.x, b->y1, w, rows, N2T_PIXEL_FORMAT_RGBA8, w * 4, {(uint8_t *)src, w * rows * 4}};
    int rc = n2t_client_send_raster_tile(client, target, &t, codec);
    free(buf);
    if (rc) return rc;
    raster.x += w;
    if (raster.x < b->x2) return 0;
    raster.x = b->x1;
    b->y1 += rows;
    if (b->y1 < b->y2) return 0;
    pixman_image_unref(raster.image);
    raster.image = NULL;
    return n2t_client_frame_commit(client, target, ++sequence);
}

/* A decoration outside the damage need not force a full composite. */
static bool single_layer(struct wl_list *layers, pixman_box32_t b, Surface **only) {
    Surface *s;
    wl_list_for_each(s, layers, link) {
        if (!s->mapped) continue;
        if (s->x < b.x2 && s->y < b.y2 && s->x + s->w > b.x1 && s->y + s->h > b.y1) {
            if (*only) return false;
            *only = s;
        }
        if (!single_layer(&s->children, b, only)) return false;
    }
    return true;
}

static Surface *covering_layer(pixman_box32_t b) {
    Surface *s = NULL;
    if (!single_layer(&roots, b, &s) || !s ||
        s->x > b.x1 || s->y > b.y1 || s->x + s->w < b.x2 || s->y + s->h < b.y2 ||
        !pixman_transform_is_identity(&s->transform) ||
        pixman_image_get_width(s->image) != s->w || pixman_image_get_height(s->image) != s->h) return NULL;
    return s;
}

static bool compose(pixman_box32_t b, Surface *cover) {
    /* Keep the original translated source coordinates at the Pixman extent limit. */
    if (cover && cover->w < 32767 && cover->h < 32767) {
        if (!acquire_pixels(cover->image)) return false;
        /* Previous paints may have installed a damage-relative transform. */
        pixman_image_set_transform(cover->image, NULL);
        pixman_image_composite32(PIXMAN_OP_SRC, cover->image, NULL, canvas,
                                 b.x1 - cover->x, b.y1 - cover->y, 0, 0,
                                 b.x1, b.y1, b.x2 - b.x1, b.y2 - b.y1);
        return true;
    }
    pixman_image_fill_boxes(PIXMAN_OP_SRC, canvas, &(pixman_color_t){0}, 1, &b);
    Surface *s;
    wl_list_for_each(s, &roots, link) if (s->mapped && !paint(s, b)) return false;
    return true;
}

#ifdef N2T_WL_HAVE_DMABUF
static bool send_gpu_frame(Surface *s) {
    Backing *b = pixman_image_get_destroy_data(s->image);
    if (!b || !b->dma || s->x < 0 || s->y < 0 || s->x + s->w > width || s->y + s->h > height)
        return false;
    Surface *only = NULL;
    pixman_box32_t layer = {s->x, s->y, s->x + s->w, s->y + s->h};
    if (!single_layer(&roots, layer, &only) || only != s) return false;
    n2t_gpu_frame f = {.sequence = sent.sequence + 1, .base_sequence = sequence,
                       .x = s->x, .y = s->y, .width = s->w, .height = s->h};
    if (!f.sequence || (sent.sequence && (sent.x != f.x || sent.y != f.y ||
        sent.width != f.width || sent.height != f.height))) return false;
    Backing *copy = calloc(1, sizeof *copy);
    if (!copy) return false;
    int fd = n2t_wl_dmabuf_copy(b->dma, &f, &copy->dma, gpu_trace);
    if (gpu_trace) gpu_trace->send = n2t_gpu_now_ns();
    int rc = fd < 0 ? fd : n2t_gpu_send(gpu_socket, &f, fd);
    if (rc) {
        n2t_log_msg(N2T_LOG_WARN, "GPU transfer unavailable: %s", strerror(-rc));
        release_backing(NULL, copy);
        close_gpu_link();
        return false;
    }
    /* Return the app buffer immediately. Read our copy only on CPU fallback. */
    if (gpu_trace) {
        gpu_trace->commit = copy->commit_ns = b->commit_ns;
        gpu_trace->early = early_frame;
    }
    pixman_image_set_destroy_function(s->image, release_backing, copy);
    release_backing(NULL, b);
    if (!sent.sequence) n2t_log_msg(N2T_LOG_INFO, "GPU transfer %ux%u", f.width, f.height);
    sent = f;
    sent_at = now();
    waiting_release = true;
    return true;
}
#endif

enum { RETRY_READ = 1, READ_RETRY_MS = 50 };

static int render(void) {
    pixman_region32_intersect_rect(&dirty, &dirty, 0, 0, width, height);
    if (!pixman_region32_not_empty(&dirty)) return 0;
    pixman_box32_t b = *pixman_region32_extents(&dirty);
    Surface *s = covering_layer(b);
    bool direct = use_shm && s && pixman_image_get_format(s->image) == PIXMAN_a8b8g8r8;
#ifdef N2T_WL_HAVE_DMABUF
    if (gpu_socket >= 0 && !restore_snapshot && sequence && direct && send_gpu_frame(s)) {
        early_frame = false;
        pixman_region32_clear(&dirty);
        return 0;
    }
    if (sent.sequence) close_gpu_link();
    if (restore_snapshot) {
        b = (pixman_box32_t){0, 0, width, height};
        s = NULL;
        direct = false;
    }
#endif
    int w = b.x2 - b.x1, h = b.y2 - b.y1;
    if (!(direct ? acquire_pixels(s->image) : compose(b, s))) return RETRY_READ;
#ifdef N2T_WL_HAVE_DMABUF
    restore_snapshot = false;
#endif
    early_frame = false;
    pixman_region32_clear(&dirty);
    if (use_shm) {
        int stride = pixman_image_get_stride(canvas);
        size_t size = (size_t)stride * height;
        int rc = 0;
        if (shared.size != size) {
            n2t_shm_destroy(&shared);
            rc = n2t_shm_create(size, &shared);
        }
        pixman_image_t *image = direct ? s->image : canvas;
        int pitch = pixman_image_get_stride(image);
        int x = direct ? b.x1 - s->x : b.x1;
        int y = direct ? b.y1 - s->y : b.y1;
        uint8_t *src = (uint8_t *)pixman_image_get_data(image) + y * pitch + x * 4;
        int rows = w == width && pitch == stride ? h : 1;
        for (int i = 0; !rc && i < h; i += rows)
            rc = write_shm(shared.fd, src + i * pitch, rows * w * 4, (b.y1 + i) * stride + b.x1 * 4);
        if (!rc) {
            n2t_shm_attach a = {1, 0, size, width, height, stride, N2T_PIXEL_FORMAT_RGBA8};
            n2t_shm_damage d = {1, b.x1, b.y1, w, h, sequence + 1};
            rc = n2t_client_send_shm_attach(client, target, &a, shared.fd);
            if (!rc) rc = n2t_client_send_shm_damage(client, target, &d);
            if (rc) return rc;
            busy = true;
            return n2t_client_frame_commit(client, target, ++sequence);
        }
        n2t_shm_destroy(&shared);
        use_shm = false;
        if (direct) compose(b, NULL);
    }
    raster.image = pixman_image_ref(canvas);
    raster.remaining = b;
    raster.x = b.x1;
    return send_tile();
}

static void invalidate(Surface *s) {
    if (s->mapped) pixman_region32_union_rect(&dirty, &dirty, s->x, s->y, s->w, s->h);
}

static void invalidate_tree(Surface *s) {
    if (!s->mapped) return;
    invalidate(s);
    Surface *c;
    wl_list_for_each(c, &s->children, link) invalidate_tree(c);
}

static void callbacks(struct wl_list *list, bool send) {
    Resource *r, *tmp;
    wl_resource_for_each_safe(r, tmp, list) {
        if (send) wl_callback_send_done(r, now());
        wl_resource_destroy(r);
    }
}

static void drop_state(Commit **slot) {
    Commit *state = *slot;
    *slot = state->next;
    if (state->image) pixman_image_unref(state->image);
    pixman_region32_fini(&state->damage);
    pixman_region32_fini(&state->input);
    callbacks(&state->callbacks, false);
    free(state);
}

static void merge_state(Commit *state) {
    Commit *older = state->next;
    pixman_region32_union(&state->damage, &state->damage, &older->damage);
    wl_list_insert_list(&state->callbacks, &older->callbacks);
    wl_list_init(&older->callbacks);
    drop_state(&state->next);
}

static void apply(Surface *s, Commit *state);

enum state_action { CACHE_STATE, APPLY_STATE, DESYNC_STATE, REMAP };

/* Each synchronized commit carries its children's captured state up one edge.
 * Coalesce damage and callbacks only at the same commit boundary. */
static void advance_commits(Surface *s, int depth, enum state_action action) {
    Commit **slot = &s->commits;
    while (*slot && (*slot)->depth < depth) slot = &(*slot)->next;
    Commit *state = action == REMAP ? NULL : *slot;
    if (action == CACHE_STATE) {
        if (state && state->depth == depth) {
            state->depth++;
            if (state->next && state->next->depth == state->depth) merge_state(state);
        }
    } else if (state) {
        struct wl_list *at = &s->children;
        for (int i = 0; i < state->count; i++) {
            Surface *c = state->order[i].child;
            if (!c) continue;
            c->pending_add = false;
            c->dx = state->order[i].dx;
            c->dy = state->order[i].dy;
            if (c->link.prev != at || c->below != state->order[i].below) {
                invalidate_tree(c);
                wl_list_remove(&c->link);
                wl_list_insert(at, &c->link);
                c->below = state->order[i].below;
            }
            at = &c->link;
        }
        while (state->next) merge_state(state);
    }
    if (action != CACHE_STATE) {
        apply(s, state);
        if (state) drop_state(slot);
    }
    Surface *c;
    wl_list_for_each(c, &s->children, link) {
        if (c->popup || (!depth && action == APPLY_STATE && !c->sync)) {
            if (action != CACHE_STATE) advance_commits(c, 0, REMAP);
            continue;
        }
        /* A desynchronized child loses inherited synchronization with its parent. */
        bool inherits = action == DESYNC_STATE && depth == 1 && !c->sync;
        advance_commits(c, inherits ? 1 : depth + 1, action);
    }
}

static bool synced(Surface *s) {
    for (; s && !s->popup; s = s->parent)
        if (s->sync) return true;
    return false;
}

static void apply(Surface *s, Commit *state) {
    Surface *p = s->parent;
    int x = p ? p->x + s->dx : -s->gx, y = p ? p->y + s->dy : -s->gy;
    bool moved = x != s->x || y != s->y;
    bool visible = s->role && !s->pending_add && (p ? p->mapped : s->xdg != NULL && !s->popup);
    bool replaced = state && state->image != s->image;
    bool mapped = visible && (state ? state->image : s->image);
    bool redraw = moved || mapped != s->mapped;
    if (state && s->image && mapped) redraw |= s->w != state->w || s->h != state->h;
    if (redraw) invalidate(s);
    s->x = x;
    s->y = y;
    if (replaced) {
        if (s->image) pixman_image_unref(s->image);
        s->image = state->image;
        state->image = NULL;
    }
    if (state) {
        s->has_input = state->has_input;
        pixman_region32_fini(&s->input);
        s->input = state->input;
        pixman_region32_init(&state->input);
    }
    if (state && s->image) {
        s->w = state->w;
        s->h = state->h;
        pixman_image_set_repeat(s->image, state->constant ? PIXMAN_REPEAT_PAD : PIXMAN_REPEAT_NONE);
        s->transform = state->transform;
    }
    if (mapped && !s->mapped) {
        Resource *r;
        wl_resource_for_each(r, &outputs) if (owns(r, s)) wl_surface_send_enter(s->wl, r);
        if (!p) activate(s);
    }
    if (!mapped && s->mapped && s->grabbing) end_grab(s);
    s->mapped = mapped;
    if (!mapped && hover == s) leave_pointer(true);
    if (!mapped && focus == s) activate(NULL);
    if (redraw && (!replaced || moved)) invalidate(s);
    if (state) {
        if (mapped) {
            pixman_region32_intersect_rect(&state->damage, &state->damage, 0, 0, s->w, s->h);
            pixman_region32_translate(&state->damage, x, y);
            /* Already queued damage and callback-only commits must stay paced. */
            pixman_box32_t bounds = {0, 0, width, height};
            if (input_pending && pixman_region32_contains_rectangle(&state->damage, &bounds) != PIXMAN_REGION_OUT) {
                if (trace_input && !damage_ns) damage_ns = now_ns();
                input_pending = false;
                early_frame = true;
            }
            pixman_region32_union(&dirty, &dirty, &state->damage);
        }
        move_list(&ready, &state->callbacks);
    }
}

static void detach_buffer(Surface *s) {
    if (s->buffer) wl_list_remove(&s->lost.link);
    s->buffer = NULL;
}

static void lost_buffer(struct wl_listener *listener, void *buffer) {
    Surface *s = wl_container_of(listener, s, lost);
    (void)buffer;
    detach_buffer(s);
}

static void protocol_error(Resource *r, uint32_t code, const char *reason) {
    n2t_log_msg(N2T_LOG_WARN, "Wayland protocol error: %s", reason);
    wl_resource_post_error(r, code, "%s", reason);
}

static void retain_buffer(Surface *s) {
    struct wl_shm_buffer *b = wl_shm_buffer_get(s->buffer);
    int w, h, stride = 0;
    pixman_format_code_t fmt = PIXMAN_a8b8g8r8;
    if (b) {
        w = wl_shm_buffer_get_width(b);
        h = wl_shm_buffer_get_height(b);
        stride = wl_shm_buffer_get_stride(b);
        fmt = wl_shm_buffer_get_format(b) == WL_SHM_FORMAT_XRGB8888 ? PIXMAN_x8r8g8b8 : PIXMAN_a8r8g8b8;
#ifdef N2T_WL_HAVE_DMABUF
    } else if (n2t_wl_dmabuf_is_buffer(s->buffer)) {
        n2t_wl_dmabuf_size(s->buffer, &w, &h);
#endif
    } else {
        protocol_error(s->wl, WL_SURFACE_ERROR_INVALID_SIZE, "unsupported buffer");
        return;
    }
    if (!extent(w, h) || (b && stride < w * 4)) {
        protocol_error(s->wl, WL_SURFACE_ERROR_INVALID_SIZE, "invalid buffer");
        return;
    }
    s->next = pixman_image_create_bits_no_clear(fmt, w, h, NULL, 0);
    if (!s->next) { failure = fatal("buffer image allocation", -ENOMEM); return; }
    Backing *backing = calloc(1, sizeof *backing);
    if (!backing) { failure = fatal("buffer backing allocation", -ENOMEM); return; }
    backing->resource = s->buffer;
    backing->lost.notify = lost_backing;
    wl_resource_add_destroy_listener(s->buffer, &backing->lost);
#if HAVE_SHM_BUFFER_REF
    if (b) backing->shm = wl_shm_buffer_ref(b);
#else
    if (b) backing->shm = b;
#endif
#ifdef N2T_WL_HAVE_DMABUF
    else backing->dma = n2t_wl_dmabuf_ref(s->buffer);
    if (gpu_trace) backing->commit_ns = n2t_gpu_now_ns();
#endif
    pixman_image_set_destroy_function(s->next, release_backing, backing);
#if !HAVE_SHM_BUFFER_REF
    /* Before Wayland 1.24 the borrowed SHM buffer dies with the resource. */
    if (b) acquire_pixels(s->next);
#endif
    detach_buffer(s);
}

static double damage_edge(int edge, double start, double size, int dest) {
    if (edge <= start) return 0;
    if (edge >= start + size) return dest;
    return (edge - start) * dest / size;
}

static pixman_box32_t transpose(pixman_box32_t b) {
    return (pixman_box32_t){b.y1, b.x1, b.y2, b.x2};
}

static pixman_box32_t reflect(pixman_box32_t b, int w, int h, bool flip_x, bool flip_y) {
    if (flip_x) b = (pixman_box32_t){w - b.x2, b.y1, w - b.x1, b.y2};
    if (flip_y) b = (pixman_box32_t){b.x1, h - b.y2, b.x2, h - b.y1};
    return b;
}

static void commit(Surface *s) {
    if (s->attached && !s->buffer && s->configured) s->configured = false;
    else if (s->role && s->xdg && !s->configured) {
        if (!s->popup) configure(s);
        else if (s->parent) configure_popup(s);
    }
    if (s->attached) {
        if (s->next) pixman_image_unref(s->next);
        s->next = NULL;
        if (s->buffer) retain_buffer(s);
    }
    pixman_image_t *img = s->attached ? s->next : s->commits ? s->commits->image : s->image;
    if (img) {
        /* Surface to buffer is a horizontal flip followed by counterclockwise rotation. */
        int rotation = s->orientation & 3;
        bool swap = rotation & 1;
        bool flip_x = (rotation == 1 || rotation == 2) != (s->orientation >= WL_OUTPUT_TRANSFORM_FLIPPED);
        bool flip_y = rotation >= 2;
        int w = swap ? pixman_image_get_height(img) : pixman_image_get_width(img);
        int h = swap ? pixman_image_get_width(img) : pixman_image_get_height(img);
        if (w % s->scale || h % s->scale) {
            protocol_error(s->wl, WL_SURFACE_ERROR_INVALID_SIZE, "buffer size incompatible with scale");
            return;
        }
        double x = s->sx * s->scale, y = s->sy * s->scale;
        double sw = s->sw ? s->sw * s->scale : w, sh = s->sh ? s->sh * s->scale : h;
        if (x + sw > w || y + sh > h) {
            protocol_error(s->viewport, WP_VIEWPORT_ERROR_OUT_OF_BUFFER, "viewport outside buffer");
            return;
        }
        s->nw = s->dw ? s->dw : (int)sw / s->scale;
        s->nh = s->dh ? s->dh : (int)sh / s->scale;
        if (!s->dw && s->sw && (s->sw != s->nw || s->sh != s->nh)) {
            protocol_error(s->viewport, WP_VIEWPORT_ERROR_BAD_SIZE, "fractional viewport without destination");
            return;
        }
        pixman_fixed_t sx = pixman_double_to_fixed(sw / s->nw), sy = pixman_double_to_fixed(sh / s->nh);
        s->constant = !sx || !sy;
        pixman_fixed_t tx = pixman_double_to_fixed(sx ? x : x + sw * 0.5);
        pixman_fixed_t ty = pixman_double_to_fixed(sy ? y : y + sh * 0.5);
        pixman_transform_t previous = s->staged_transform;
        s->staged_transform = (pixman_transform_t){0};
        s->staged_transform.matrix[swap][0] = flip_x ? -sx : sx;
        s->staged_transform.matrix[swap][2] = flip_x ? pixman_int_to_fixed(w) - tx : tx;
        s->staged_transform.matrix[!swap][1] = flip_y ? -sy : sy;
        s->staged_transform.matrix[!swap][2] = flip_y ? pixman_int_to_fixed(h) - ty : ty;
        s->staged_transform.matrix[2][2] = pixman_fixed_1;
        if ((s->image || s->commits) && memcmp(&previous, &s->staged_transform, sizeof previous))
            pixman_region32_union_rect(&s->damage, &s->damage, 0, 0, s->nw, s->nh);

        /* Clip in raw buffer space before taking extents, then undo the orientation. */
        pixman_box32_t clip = {floor(x), floor(y), ceil(x + sw), ceil(y + sh)};
        clip = reflect(clip, w, h, flip_x, flip_y);
        if (swap) clip = transpose(clip);
        pixman_region32_intersect_rect(&s->pixels, &s->pixels, clip.x1, clip.y1, clip.x2 - clip.x1, clip.y2 - clip.y1);
        if (pixman_region32_not_empty(&s->pixels)) {
            pixman_box32_t b = *pixman_region32_extents(&s->pixels);
            if (swap) b = transpose(b);
            b = reflect(b, w, h, flip_x, flip_y);
            if (sx) { x = pixman_fixed_to_double(tx); sw = pixman_fixed_to_double(sx) * s->nw; }
            if (sy) { y = pixman_fixed_to_double(ty); sh = pixman_fixed_to_double(sy) * s->nh; }
            int l = floor(damage_edge(b.x1, x, sw, s->nw)), t = floor(damage_edge(b.y1, y, sh, s->nh));
            int r = ceil(damage_edge(b.x2, x, sw, s->nw)), bottom = ceil(damage_edge(b.y2, y, sh, s->nh));
            if (!sx) { l = 0; r = s->nw; }
            if (!sy) { t = 0; bottom = s->nh; }
            pixman_region32_union_rect(&s->damage, &s->damage, l, t, r - l, bottom - t);
        }
    }
    int n = wl_list_length(&s->pending_children);
    Commit *state = calloc(1, sizeof *state + n * sizeof *state->order);
    if (!state) { wl_resource_post_no_memory(s->wl); return; }
    pixman_region32_init(&state->input);
    state->has_input = s->pending_has_input;
    if (state->has_input && !pixman_region32_copy(&state->input, &s->pending_input)) {
        pixman_region32_fini(&state->input);
        free(state);
        wl_resource_post_no_memory(s->wl);
        return;
    }
    state->image = s->attached || !img ? img : pixman_image_ref(img);
    s->next = NULL;
    s->attached = false;
    state->w = s->nw;
    state->h = s->nh;
    state->constant = s->constant;
    state->transform = s->staged_transform;
    state->damage = s->damage;
    pixman_region32_init(&s->damage);
    pixman_region32_clear(&s->pixels);
    wl_list_init(&state->callbacks);
    move_list(&state->callbacks, &s->pending);
    Surface *c;
    wl_list_for_each(c, &s->pending_children, pending_link) {
        int i = state->count++;
        state->order[i].child = c;
        state->order[i].below = c->pending_below;
        state->order[i].dx = c->pending_dx;
        state->order[i].dy = c->pending_dy;
    }
    state->next = s->commits;
    s->commits = state;
    advance_commits(s, 0, synced(s) ? CACHE_STATE : APPLY_STATE);
}

static void detach_state(Surface *s) {
    wl_list_remove(&s->pending_link);
    wl_list_init(&s->pending_link);
    for (Commit *state = s->parent->commits; state; state = state->next)
        for (int i = 0; i < state->count; i++)
            if (state->order[i].child == s) state->order[i].child = NULL;
    s->below = s->pending_below = false;
    s->dx = s->dy = s->pending_dx = s->pending_dy = 0;
    advance_commits(s, 1, DESYNC_STATE);
}

static void unmap(Surface *s) {
    end_grab(s);
    s->role = NULL;
    advance_commits(s, 0, REMAP);
    if (!wl_list_empty(&s->pending_link)) {
        detach_state(s);
        wl_list_remove(&s->link);
        wl_list_insert(roots.prev, &s->link);
        s->parent = NULL;
    }
    if (focus) return;
    Surface *other;
    wl_list_for_each_reverse(other, &roots, link) if (other->mapped) {
        activate(other);
        break;
    }
}

static void destroy(Resource *r) {
    Surface *s = data(r);
    wl_list_remove(wl_resource_get_link(r));
    const char *type = wl_resource_get_class(r);
    if (!strcmp(type, "wl_keyboard") && owns(r, focus)) {
        Resource *other;
        wl_resource_for_each(other, &keyboards) if (owns(other, focus)) return;
        reset_keyboard();
        return;
    }
    if (!strcmp(type, "wl_pointer")) {
        Resource *g, *next;
        wl_resource_for_each_safe(g, next, &active_pinches) if (data(g) == r) {
            zwp_pointer_gesture_pinch_v1_send_end(g, serial(), now(), true);
            wl_list_remove(wl_resource_get_link(g));
            wl_list_insert(&pinches, wl_resource_get_link(g));
        }
        wl_resource_for_each(g, &pinches) if (data(g) == r) wl_resource_set_user_data(g, NULL);
        free(data(r));
        return;
    }
    if (!s || !strcmp(type, "wl_data_source") || !strcmp(type, "zwp_pointer_gesture_pinch_v1")) return;
    if (!strcmp(type, "wl_region")) {
        pixman_region32_fini(data(r));
        free(s);
    } else if (!strcmp(type, "zwp_text_input_v3")) {
        if (enabled_text == r) enabled_text = NULL;
        free(s);
    } else if (!strcmp(type, "xdg_positioner")) free(s);
    else if (r == s->viewport) {
        s->viewport = NULL;
        s->dw = s->dh = s->sx = s->sy = s->sw = s->sh = 0;
    } else if (r == s->role) unmap(s);
    else if (r == s->xdg) s->xdg = NULL;
    else if (r == s->wl) {
        if (hover == s) leave_pointer(false);
        if (focus == s) {
            cancel_gestures();
            cancel_copy();
            cancel_paste();
            /* The destroyed wl_surface can no longer be named in leave events. */
            keyboard_focus(NULL, NULL);
            focus = NULL;
        }
        if (s->viewport) wl_resource_set_user_data(s->viewport, NULL);
        if (s->role) wl_resource_set_user_data(s->role, NULL);
        if (s->xdg) wl_resource_set_user_data(s->xdg, NULL);
        unmap(s);
        Surface *c;
        while (s->commits) drop_state(&s->commits);
        wl_list_for_each(c, &s->children, link) {
            if (!wl_list_empty(&c->pending_link)) detach_state(c);
            c->parent = NULL;
        }
        move_list(&roots, &s->children);
        wl_list_remove(&s->link);
        detach_buffer(s);
        callbacks(&s->pending, false);
        pixman_region32_fini(&s->damage);
        pixman_region32_fini(&s->pixels);
        pixman_region32_fini(&s->pending_input);
        pixman_region32_fini(&s->input);
        if (s->image) pixman_image_unref(s->image);
        if (s->next) pixman_image_unref(s->next);
        free(s);
    }
}

static int request(const void *, void *, uint32_t, const struct wl_message *, union wl_argument *);

static Resource *create(struct wl_client *c, const struct wl_interface *iface, int v, uint32_t id,
                        struct wl_list *list) {
    Resource *r = wl_resource_create(c, iface, v, id);
    if (!r) { wl_client_post_no_memory(c); return NULL; }
    wl_resource_set_dispatcher(r, request, iface, NULL, destroy);
    wl_list_init(wl_resource_get_link(r));
    if (list) wl_list_insert(list, wl_resource_get_link(r));
    return r;
}

static void bind_global(struct wl_client *c, void *iface, uint32_t v, uint32_t id) {
    Resource *r = create(c, iface, v, id, iface == &wl_output_interface ? &outputs : NULL);
    if (!r) return;
    if (iface == &wl_output_interface) {
        wl_output_send_geometry(r, 0, 0, width / 4, height / 4, 0, "n2t", "tab", 0);
        output(r);
    } else if (iface == &wl_seat_interface) {
        wl_seat_send_capabilities(r, WL_SEAT_CAPABILITY_KEYBOARD | WL_SEAT_CAPABILITY_POINTER);
        if (v >= 2) wl_seat_send_name(r, "n2t");
    }
}

static void offer_text(Resource *device) {
    Resource *offer = create(wl_resource_get_client(device), &wl_data_offer_interface,
                             wl_resource_get_version(device), 0, NULL);
    if (!offer) return;
    wl_data_device_send_data_offer(device, offer);
    wl_data_offer_send_offer(offer, mime);
    wl_data_device_send_selection(device, offer);
}

static void selection(Resource *device, Resource *source) {
    if (!focused || !owns(device, focus)) return;
    if (source && !owns(source, focus)) return;
    cancel_copy();
    if (!source || !data(source)) return;
    int fds[2];
    if (pipe2(fds, O_CLOEXEC)) return;
    copy_fd = fds[0];
    copied = 0;
    fcntl(copy_fd, F_SETFL, O_NONBLOCK);
    wl_data_source_send_send(source, data(source), fds[1]);
    close(fds[1]);
}

static bool optional_error(uint16_t op, int rc) {
    if (!rc) return false;
    fprintf(stderr, "n2t-wl: %s (%d)\n", n2t_opcode_name(op), rc);
    if (rc != -EAGAIN && rc != -EBUSY && rc != -ENOMEM && rc != -ENOBUFS && rc != -EMSGSIZE &&
        rc != -EACCES && rc != -ENOENT && rc != -EEXIST && rc != -ENOSPC && rc != -EINVAL)
        failure = rc;
    return true;
}

static int text_input(n2t_string text) {
    if (!n2t_valid_text(text)) return -EPROTO;
    if (!focused || !focus || !text.len) return 0;
    int32_t ch;
    if (paired_char && n2t_utf8_decode(text.data, text.len, &ch) == (int)text.len &&
        (paired_char == (uint32_t)ch || (paired_char == '\r' && ch == '\n'))) return 0;

    /* A managed paste is a key plus the clipboard contents. SET stays on the server. */
    bool compare = paired_paste && !optional_error(N2T_OP_CLIPBOARD_GET,
                                                   n2t_client_clipboard_get(client, target, mime));
    if (!compare && wl_list_empty(&pending_text)) {
        deliver_text(text);
        return 0;
    }
    /* Preserve commit order while comparing against the asynchronous GET reply. */
    size_t size = sizeof(PendingText) + text.len;
    if (pending_bytes + size > N2T_MAX_PAYLOAD_LEN + sizeof(PendingText)) return -ENOBUFS;
    PendingText *p = malloc(size);
    if (!p) return -ENOMEM;
    pending_bytes += size;
    p->compare = compare;
    if (compare) clipboard_requests++;
    p->request = clipboard_requests;
    p->text = (n2t_string){memcpy(p + 1, text.data, text.len), text.len};
    wl_list_insert(pending_text.prev, &p->link);
    return 0;
}

static void clipboard_reply(n2t_clipboard_data reply) {
    /* GETs have ordered replies but no wire ID. Cancelled requests still consume one. */
    if (clipboard_replies == clipboard_requests) return;
    clipboard_replies++;
    bool valid = n2t_paste_matches(reply, mime);
    if (paste_fd >= 0 && paste_request == clipboard_replies) {
        if (!valid || !(paste_data = malloc(reply.data.len))) cancel_paste();
        else {
            memcpy(paste_data, reply.data.data, reply.data.len);
            remaining = reply.data.len;
        }
    }
    PendingText *p, *next;
    wl_list_for_each_safe(p, next, &pending_text, link) {
        if (p->request != clipboard_replies) break;
        if (!p->compare || !valid || p->text.len != reply.data.len ||
            memcmp(p->text.data, reply.data.data, p->text.len))
            deliver_text(p->text);
        pending_bytes -= sizeof *p + p->text.len;
        wl_list_remove(&p->link);
        free(p);
    }
}

static void copy(void) {
    size_t payload = n2t_client_get_info(client)->max_payload_len;
    size_t overhead = 8 + sizeof mime - 1;
    if (!copy_data && payload >= overhead) copy_data = malloc(payload - overhead + 1);
    if (payload < overhead || !copy_data) {
        cancel_copy();
        return;
    }
    size_t limit = payload - overhead;
    ssize_t n = read(copy_fd, copy_data + copied, limit + 1 - copied);
    if (n < 0 && (errno == EAGAIN || errno == EINTR)) return;
    if (n > 0 && (copied += n) <= limit) return;
    if (!n && n2t_paste_valid((const char *)copy_data, copied))
        optional_error(N2T_OP_CLIPBOARD_SET,
                       n2t_client_clipboard_set(client, target, mime, (n2t_bytes){copy_data, copied}));
    cancel_copy();
}

static void paste(void) {
    if (remaining) {
        ssize_t n = write(paste_fd, paste_data + written, remaining);
        if (n < 0 && (errno == EAGAIN || errno == EINTR)) return;
        if (n > 0 && (remaining -= n)) {
            written += n;
            return;
        }
    }
    cancel_paste();
}

static int bounded(int64_t v) { return v < -32767 ? -32767 : v > 32767 ? 32767 : v; }

static bool fits_depth(Surface *s, int budget) {
    Surface *child;
    wl_list_for_each(child, &s->children, link)
        if (!budget || !fits_depth(child, budget - 1)) return false;
    return true;
}

#define IS(name) (iface == &name##_interface)
#define REQ(method) (!strcmp(msg->name, #method))
static int request(const void *iface, void *object, uint32_t opcode, const struct wl_message *msg,
                   union wl_argument *a) {
    (void)opcode;
    Resource *r = object, *child = NULL;
    struct wl_client *c = wl_resource_get_client(r);
    Surface *s = data(r);
    int v = wl_resource_get_version(r);
    if (REQ(destroy) || REQ(release)) { wl_resource_destroy(r); return 0; }
    /* All constructors in these protocols take a typed new_id first. */
    if (strchr(msg->signature, 'n') && msg->types[0]) {
        const struct wl_interface *type = msg->types[0];
        struct wl_list *list = REQ(get_keyboard)  ? &keyboards
                               : REQ(get_pinch_gesture) ? &pinches
                               : REQ(get_pointer) ? &pointers
                               : REQ(get_data_device) ? &devices
                               : REQ(frame)       ? s->pending.prev
                                                  : NULL;
        child = create(c, type, v < type->version ? v : type->version, a[0].n, list);
        if (!child) return 0;
    }
    if (REQ(create_surface)) {
        s = calloc(1, sizeof *s);
        if (!s) goto oom;
        s->wl = child;
        s->scale = 1;
        s->lost.notify = lost_buffer;
        pixman_region32_init(&s->damage);
        pixman_region32_init(&s->pixels);
        pixman_region32_init(&s->pending_input);
        pixman_region32_init(&s->input);
        wl_list_init(&s->children);
        wl_list_init(&s->pending_link);
        wl_list_init(&s->pending_children);
        wl_list_init(&s->pending);
        wl_list_insert(roots.prev, &s->link);
        wl_resource_set_user_data(child, s);
    } else if (REQ(create_region) || REQ(create_positioner)) {
        void *ptr = calloc(1, REQ(create_region) ? sizeof(Region) : sizeof(Position));
        if (!ptr) goto oom;
        if (REQ(create_region)) pixman_region32_init(ptr);
        wl_resource_set_user_data(child, ptr);
    } else if (IS(wl_region)) {
        Region *reg = data(r), box;
        if (a[2].i < 1 || a[3].i < 1) return 0;
        pixman_region32_init_rect(&box, a[0].i, a[1].i, a[2].i, a[3].i);
        if (REQ(add)) pixman_region32_union(reg, reg, &box);
        else pixman_region32_subtract(reg, reg, &box);
        pixman_region32_fini(&box);
    } else if (IS(wl_surface)) {
        if (REQ(attach)) {
            detach_buffer(s);
            s->buffer = (Resource *)a[0].o;
            if (s->buffer) wl_resource_add_destroy_listener(s->buffer, &s->lost);
            s->attached = true;
        } else if (REQ(damage) || REQ(damage_buffer)) {
            Region *reg = REQ(damage) ? &s->damage : &s->pixels;
            int x = bounded(a[0].i), y = bounded(a[1].i);
            int right = bounded((int64_t)a[0].i + a[2].i), bottom = bounded((int64_t)a[1].i + a[3].i);
            if (right > x && bottom > y) pixman_region32_union_rect(reg, reg, x, y, right - x, bottom - y);
        } else if (REQ(set_input_region)) {
            s->pending_has_input = a[0].o != NULL;
            if (s->pending_has_input && !pixman_region32_copy(&s->pending_input, data((Resource *)a[0].o)))
                goto oom;
        } else if (REQ(set_buffer_transform)) {
            if (a[0].u > WL_OUTPUT_TRANSFORM_FLIPPED_270)
                protocol_error(r, WL_SURFACE_ERROR_INVALID_TRANSFORM, "invalid buffer transform");
            else s->orientation = a[0].i;
        } else if (REQ(set_buffer_scale)) {
            if (a[0].i < 1) goto invalid;
            s->scale = a[0].i;
        } else if (REQ(commit)) commit(s);
    } else if (REQ(get_viewport)) {
        s = data((Resource *)a[1].o);
        if (s->viewport) goto invalid;
        s->viewport = child;
        wl_resource_set_user_data(child, s);
    } else if (IS(wp_viewport)) {
        if (!s) goto invalid;
        if (REQ(set_destination)) {
            int w = a[0].i, h = a[1].i;
            if (!w && !h && !s->mapped) return 0; /* mpv probes before its first frame. */
            if (w == -1 && h == -1) w = h = 0;
            else if (w < 1 || h < 1 || w > 32767 || h > 32767) goto invalid;
            s->dw = w;
            s->dh = h;
        } else {
            s->sx = wl_fixed_to_double(a[0].f);
            s->sy = wl_fixed_to_double(a[1].f);
            s->sw = wl_fixed_to_double(a[2].f);
            s->sh = wl_fixed_to_double(a[3].f);
            if (s->sx == -1 && s->sy == -1 && s->sw == -1 && s->sh == -1) s->sx = s->sy = s->sw = s->sh = 0;
            else if (s->sx < 0 || s->sy < 0 || s->sw <= 0 || s->sh <= 0) goto invalid;
        }
    } else if (REQ(get_xdg_surface)) {
        s = data((Resource *)a[1].o);
        if (s->xdg || s->role) goto invalid;
        s->xdg = child;
        wl_resource_set_user_data(child, s);
    } else if (IS(xdg_positioner)) {
        Position *p = data(r);
        if (REQ(set_reactive) || REQ(set_parent_size) || REQ(set_parent_configure)) return 0;
        int x = bounded(a[0].i);
        if (REQ(set_size)) { p->w = x; p->h = bounded(a[1].i); }
        if (REQ(set_anchor_rect)) {
            p->x = x;
            p->y = bounded(a[1].i);
            p->aw = bounded(a[2].i);
            p->ah = bounded(a[3].i);
        }
        if (REQ(set_offset)) { p->dx = x; p->dy = bounded(a[1].i); }
        if (REQ(set_anchor) && a[0].u <= 8) p->anchor = x;
        if (REQ(set_gravity) && a[0].u <= 8) p->gravity = x;
    } else if (REQ(get_toplevel) || REQ(get_popup) || REQ(get_subsurface)) {
        bool sub = REQ(get_subsurface);
        if (sub) s = data((Resource *)a[1].o);
        if (!s || s->role || (sub && s->xdg)) goto invalid;
        s->popup = REQ(get_popup);
        s->pending_add = sub;
        s->sync = sub;
        s->configured = false;
        if (sub || s->popup) {
            Surface *p = data((Resource *)a[sub ? 2 : 1].o);
            if (!p) goto invalid;
            int depth = 0;
            for (Surface *q = p; q; q = q->parent)
                if (q == s || ++depth > 128) goto invalid;
            if (!fits_depth(s, 128 - depth)) goto invalid;
            s->parent = p;
            wl_list_remove(&s->link);
            struct wl_list *at = p->children.prev;
            Surface *sibling;
            if (sub) wl_list_for_each(sibling, &p->children, link) if (sibling->popup) {
                at = sibling->link.prev;
                break;
            }
            wl_list_insert(at, &s->link);
            if (sub) wl_list_insert(p->pending_children.prev, &s->pending_link);
            if (s->popup) {
                Position *pos = data((Resource *)a[2].o);
                if (pos->w <= 0 || pos->h <= 0) goto invalid;
                s->position = *pos;
            }
        }
        s->role = child;
        wl_resource_set_user_data(child, s);
#ifdef XDG_POPUP_REPOSITION_SINCE_VERSION
    } else if (IS(xdg_popup) && REQ(reposition)) {
        Position *pos = data((Resource *)a[0].o);
        if (!s || !s->parent || !s->xdg || pos->w <= 0 || pos->h <= 0) goto invalid;
        xdg_popup_send_repositioned(r, a[1].u);
        s->position = *pos;
        if (s->configured) configure_popup(s);
#endif
    } else if (IS(wl_subsurface) && s && s->parent) {
        if (REQ(set_position)) {
            s->pending_dx = bounded(a[0].i);
            s->pending_dy = bounded(a[1].i);
        } else if (REQ(set_sync) || REQ(set_desync)) {
            /* Walk with the old inherited sync so desynchronized descendants flush too. */
            if (s->sync && REQ(set_desync) && !synced(s->parent)) {
                advance_commits(s, 1, DESYNC_STATE);
            }
            s->sync = REQ(set_sync);
        } else {
            Surface *ref = data((Resource *)a[0].o), *p = s->parent;
            if (ref == s || (ref != p && (ref->parent != p || wl_list_empty(&ref->pending_link)))) goto invalid;
            bool below = REQ(place_below);
            wl_list_remove(&s->pending_link);
            s->pending_below = ref == p ? below : ref->pending_below;
            struct wl_list *at = ref == p ? &p->pending_children : &ref->pending_link;
            wl_list_insert(below ? at->prev : at, &s->pending_link);
        }
    } else if (REQ(grab) && s) {
        s->grabbing = true;
        grab = s;
    } else if (REQ(set_window_geometry) && s) {
        s->gx = bounded(a[0].i);
        s->gy = bounded(a[1].i);
    } else if (REQ(set_title) && s && *a[0].s) {
        optional_error(N2T_OP_SURFACE_TITLE, n2t_client_surface_title(client, target, a[0].s));
    } else if (REQ(get_pinch_gesture)) {
        wl_resource_set_user_data(child, a[1].o);
    } else if (REQ(get_pointer)) {
        unsigned *held = calloc(1, sizeof *held);
        if (!held) { wl_resource_destroy(child); goto oom; }
        wl_resource_set_user_data(child, held);
        if (owns(child, hover)) {
            wl_pointer_send_enter(child, serial(), hover->wl, wl_fixed_from_double(pointer_x - hover->x),
                                  wl_fixed_from_double(pointer_y - hover->y));
            if (wl_resource_get_version(child) >= 5) wl_pointer_send_frame(child);
        }
    } else if (REQ(get_text_input)) {
        TextInput *input = calloc(1, sizeof *input);
        if (!input) goto oom;
        wl_resource_set_user_data(child, input);
        wl_list_insert(&text_inputs, wl_resource_get_link(child));
        if (focused && owns(child, focus)) zwp_text_input_v3_send_enter(child, focus->wl);
    } else if (IS(zwp_text_input_v3)) {
        TextInput *input = data(r);
        if (REQ(commit)) input->commits++;
        if (!focused || !owns(r, focus)) return 0;
        if (REQ(enable)) input->pending = !enabled_text || enabled_text == r;
        else if (REQ(disable)) input->pending = false;
        else if (REQ(commit)) {
            if (input->pending && !enabled_text) enabled_text = r;
            if (!input->pending && enabled_text == r) enabled_text = NULL;
            input->pending = enabled_text == r;
        }
    } else if (REQ(get_keyboard)) {
        wl_keyboard_send_keymap(child, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, keys.fd, keys.size);
        if (v >= 4) wl_keyboard_send_repeat_info(child, 25, 400);
        if (focused && owns(child, focus)) enter(child, focus);
    } else if (REQ(get_data_device)) {
        if (focused && owns(child, focus)) offer_text(child);
    } else if (IS(wl_data_source) && REQ(offer)) {
        if (!strcmp(a[0].s, mime)) wl_resource_set_user_data(r, (void *)mime);
        else if (!s && !strcmp(a[0].s, "text/plain")) wl_resource_set_user_data(r, "text/plain");
    } else if (REQ(set_selection)) selection(r, (Resource *)a[0].o);
    else if (REQ(receive)) {
        if (paste_fd >= 0 || !focused || !owns(r, focus) ||
            strcmp(a[0].s, mime) || fcntl(a[1].h, F_SETFL, O_NONBLOCK) < 0) close(a[1].h);
        else {
            paste_fd = a[1].h;
            if (optional_error(N2T_OP_CLIPBOARD_GET, n2t_client_clipboard_get(client, target, mime)))
                cancel_paste();
            else paste_request = ++clipboard_requests;
        }
    }
    return 0;
invalid:
    n2t_log_msg(N2T_LOG_WARN, "Wayland protocol error: invalid %s", msg->name);
    wl_resource_post_error(r, 0, "invalid %s", msg->name);
    return 0;
oom:
    wl_client_post_no_memory(c);
    return 0;
}

#define DECODE(type)                                                                                              \
    n2t_##type m;                                                                                                 \
    if (n2t_decode_##type(&m, p, len) != (int)len) return -EPROTO
static int install_keymap(const char *source, bool third) {
    struct xkb_keymap *next = compile_keymap(source);
    if (!next) return -EINVAL;
    char *text = xkb_keymap_get_as_string(next, XKB_KEYMAP_FORMAT_TEXT_V1);
    n2t_shm file = {.fd = -1};
    int rc = text ? n2t_shm_create(strlen(text) + 1, &file) : -ENOMEM;
    if (!rc && (rc = write_shm(file.fd, text, file.size, 0))) n2t_shm_destroy(&file);
    free(text);
    struct xkb_state *state = rc ? NULL : xkb_state_new(next);
    if (!state) {
        if (!rc) n2t_shm_destroy(&file);
        xkb_keymap_unref(next);
        return rc ? rc : -ENOMEM;
    }
    if (keymap) n2t_shm_destroy(&keys);
    xkb_keymap_unref(keymap);
    keys = file;
    keymap = next;
    altgr = third;
    last_mods = xkb_mods(last_keys);
    for (unsigned level = 0; level < 4; level++) {
        level_mods[level] = (level & 1 ? mod_mask(XKB_MOD_NAME_SHIFT) : 0) |
                            (level & 2 ? mod_mask("Mod5") : 0);
        xkb_state_update_mask(state, level_mods[level], 0, 0, 0, 0, 0);
        for (unsigned id = 4; id <= LAST_TEXT_HID; id++) {
            xkb_keycode_t code = xkb_keymap_key_by_name(keymap, hid_names[id]);
            characters[level][id] = code >= 8 && code != XKB_KEYCODE_INVALID ?
                                     xkb_state_key_get_utf32(state, code) : 0;
        }
    }
    xkb_state_unref(state);
    Resource *r;
    wl_resource_for_each(r, &keyboards) {
        wl_keyboard_send_keymap(r, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, keys.fd, keys.size);
        if (focused && owns(r, focus)) wl_keyboard_send_modifiers(r, serial(), last_mods, 0, 0, 0);
    }
    return 0;
}

static int receive(int timeout) {
    int rc = n2t_client_step(client, timeout);
    if (rc <= 0) return timeout && !rc ? -ETIMEDOUT : rc;
    n2t_header h;
    const uint8_t *p;
    size_t len;
    int fd;
    if (n2t_client_poll_frame(client, &h, &p, &len, &fd) != 1) return -EPROTO;
    uint32_t viewer = pointer_source;
    pointer_source = 0;
    if (viewer && viewer == pointer_owner && !pointer_visible &&
        (h.opcode != N2T_OP_POINTER_EVENT || h.target_id != target))
        leave_pointer(true);
#ifdef N2T_WL_HAVE_DMABUF
    if (h.opcode == N2T_OP_GPU_LINK) {
        int type;
        socklen_t size = sizeof type;
        n2t_gpu_link link;
        if (n2t_decode_gpu_link(&link, p, len) != (int)len || !link.link_id ||
            !target || h.target_id != target || fd < 0 ||
            getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &size) || type != SOCK_SEQPACKET) {
            if (fd >= 0) close(fd);
            return -EPROTO;
        }
        close_gpu_link();
        gpu_socket = fd;
        if (n2t_client_get_info(client)->caps & N2T_CAP_GPU_REPAIR)
            gpu_link_id = link.link_id;
        if (!gpu_link_id || !gpu || !use_shm) close_gpu_link();
        return 1;
    }
#endif
    if (fd >= 0) close(fd);
    if (h.opcode == N2T_OP_VISIBILITY_EVENT && h.target_id != target) return -EPROTO;
    if (h.opcode == N2T_OP_ERROR) {
        DECODE(error);
        if (m.code >= 0 || m.code == INT32_MIN) return -EPROTO;
        if (m.failed_opcode == N2T_OP_CLIPBOARD_GET || m.failed_opcode == N2T_OP_CLIPBOARD_SET ||
            m.failed_opcode == N2T_OP_SURFACE_TITLE) {
            if (m.failed_opcode == N2T_OP_CLIPBOARD_GET) clipboard_reply((n2t_clipboard_data){0});
            optional_error(m.failed_opcode, m.code);
            return 1;
        }
        fprintf(stderr, "n2t-wl: %s (%d)\n", n2t_opcode_name(m.failed_opcode), m.code);
        return m.code;
    }
    if (!session && h.opcode == N2T_OP_SESSION_CREATE) {
        DECODE(session_create);
        session = m.session_id;
    } else if (!target && h.opcode == N2T_OP_SURFACE_CREATE && h.target_id == session) {
        DECODE(surface_create);
        target = m.surface_id;
        resize(m.width, m.height);
    } else if (target && h.target_id == target) {
#define EVENT(op, type, action)                                                                                   \
    if (h.opcode == N2T_OP_##op) {                                                                                \
        DECODE(type);                                                                                             \
        action;                                                                                                   \
    }
        EVENT(TEXT_INPUT, text_input, {
            rc = text_input(m.text);
            if (rc) return rc;
        })
        switch (h.opcode) {
        case N2T_OP_KEY_EVENT: case N2T_OP_TEXT_INPUT: case N2T_OP_TEXT_EDITING:
        case N2T_OP_KEYMAP: case N2T_OP_POINTER_EVENT: case N2T_OP_SCROLL_EVENT:
        case N2T_OP_FOCUS_EVENT: case N2T_OP_CURSOR_PRESENCE: case N2T_OP_RESIZE_EVENT:
            paired_char = 0;
            paired_paste = false;
        }
        EVENT(KEYMAP, keymap, {
            bool third;
            char *source = layout_source(m.levels, &third);
            if (source && !install_keymap(source, third)) memcpy(layout, m.levels.data, sizeof layout);
            free(source);
        })
        EVENT(KEY_EVENT, key_event, key(m))
        EVENT(CURSOR_PRESENCE, cursor_presence, {
            if (n2t_client_get_info(client)->caps & N2T_CAP_POINTER_SOURCE) {
                if (!m.client_id || m.visible > 1) return -EPROTO;
                pointer_source = m.client_id;
                pointer_visible = m.visible;
                /* A standalone cancellation needs a following frame even on an idle connection. */
                if (!m.visible && m.client_id == pointer_owner) {
                    rc = n2t_client_ping(client, m.client_id);
                    if (rc) return rc;
                }
            }
        })
        EVENT(POINTER_EVENT, pointer_event, {
            if (!valid_pointer_source(n2t_client_get_info(client)->caps, viewer, pointer_visible, m.action))
                return -EPROTO;
            pointer(m, NULL, viewer);
        })
        EVENT(SCROLL_EVENT, scroll_event, pointer((n2t_pointer_event){0}, &m, 0))
        EVENT(FOCUS_EVENT, focus_event, {
            if (focused != !!m.focused) keyboard_focus(focused ? focus : NULL, m.focused ? focus : NULL);
            focused = m.focused != 0;
            if (!focused) {
                right_alt = false;
                last_mods = last_keys = 0;
                leave_pointer(true);
                cancel_copy();
                cancel_paste();
                input_pending = early_frame = false;
                damage_ns = 0;
            }
            configure_roots();
        })
        EVENT(VISIBILITY_EVENT, visibility_event, {
            if (hidden && m.visible) {
                pixman_region32_union_rect(&dirty, &dirty, 0, 0, width, height);
                early_frame = true;
            }
            hidden = throttle && !m.visible;
            if (hidden) {
                input_pending = early_frame = false;
                damage_ns = 0;
            }
            configure_roots();
        })
        EVENT(RESIZE_EVENT, resize_event, resize(m.width, m.height))
        EVENT(SURFACE_CONFIGURE, surface_configure, resize(m.width, m.height))
        EVENT(SHM_RELEASE, shm_release, if (m.buffer_id == 1) busy = false)
        if (h.opcode == N2T_OP_SURFACE_DESTROY) quit = true;
        EVENT(CLIPBOARD_DATA, clipboard_data, clipboard_reply(m))
    }
    return 1;
}

static int connect_server(const char *url, uint64_t caps) {
    client = n2t_client_connect_uri(url, NULL);
    if (!client) return -errno;
    int rc = n2t_client_handshake(client, N2T_CLIENT_ROLE_PLUGIN, caps, "n2t-wl");
    if (rc) return rc;
    caps = n2t_client_get_info(client)->caps;
    focused = !(caps & N2T_CAP_VISIBILITY);
    use_shm = (caps & N2T_CAP_SHM) && n2t_client_get_info(client)->max_payload_len >= 34;
    if (!(caps & N2T_CAP_RASTER_TILE)) return -ENOTSUP;
    if (codec < 0) codec = caps & N2T_CAP_LZ4 ? N2T_FLAG_COMPRESSED_LZ4 :
                           caps & N2T_CAP_ZSTD ? N2T_FLAG_COMPRESSED_ZSTD : 0;
    rc = session ? n2t_client_session_attach(client, session, false) : n2t_client_session_create(client, "Wayland");
    if (rc) return rc;
    while (!session)
        if ((rc = receive(10000)) < 0) return rc;
    rc = n2t_client_surface_create(client, session, width, height, 1);
    if (rc) return rc;
    while (!target)
        if ((rc = receive(10000)) < 0) return rc;
    return failure;
}

/* Observe exit without releasing the process group ID before escalation. */
static int observe_child(pid_t pid, siginfo_t *info) {
    int rc;
    do rc = waitid(P_PID, pid, info, WEXITED | WNOHANG | WNOWAIT);
    while (rc && errno == EINTR);
    return rc ? -errno : 0;
}

static int loop(int signals, pid_t pid) {
    struct wl_event_loop *events = wl_display_get_event_loop(display);
    uint32_t last = 0, finished = 0;
    bool copy_ready = false, paste_ready = false, retry_read = false;
    while (!failure && !quit) {
        int rc;
        while ((rc = receive(0)) > 0 && !quit && !failure) {}
        if (rc < 0) return fatal("server receive", rc);
        if (quit || failure) break;
        /* Process queued focus changes before transferring clipboard data. */
        if (copy_ready && copy_fd >= 0) copy();
        if (paste_ready && remaining) paste();
        copy_ready = paste_ready = false;
        int delay = -1;
        bool background = !focused && throttle;
        bool suspended = hidden || (background && !bg_fps && sequence);
        bool paused = suspended;
#ifdef N2T_WL_HAVE_DMABUF
        if (waiting_release && now() - sent_at >= GPU_RELEASE_MS) {
            n2t_log_msg(N2T_LOG_WARN, "GPU release timed out");
            close_gpu_link();
        }
        if (restore_snapshot) {
            paused = false;
            early_frame = true;
        }
        if (waiting_release) paused = true;
#endif
        if (raster.image && !n2t_client_want_write(client)) delay = 0;
        else if (!paused && !busy && !n2t_client_want_write(client) &&
            (!wl_list_empty(&ready) || pixman_region32_not_empty(&dirty))) {
            uint32_t interval = background && bg_fps ? (uint32_t)(1000 / bg_fps) : 16u;
            uint32_t elapsed = now() - (background ? finished : last);
            delay = early_frame || elapsed >= interval ? 0 : (int)(interval - elapsed);
            if (retry_read) {
                elapsed = now() - finished;
                if (elapsed < READ_RETRY_MS) delay = READ_RETRY_MS - elapsed;
            }
        }
        if (!delay) {
            /* Count composition toward the interval on regular frames. */
            bool paced = !raster.image && !early_frame && use_shm;
            if (queued_input) flush_clients(true);
            if (damage_ns && !raster.image) {
                fprintf(stderr, "n2t-wl-input damage_ns=%llu render_ns=%llu\n", damage_ns, now_ns());
                damage_ns = 0;
            }
            if (paced) last = now();
            if (!raster.image && !suspended) move_list(&raster.callbacks, &ready);
            rc = raster.image ? send_tile() : render();
            retry_read = rc == RETRY_READ;
            if (rc && !retry_read) return fatal("render", rc);
#ifdef N2T_WL_HAVE_DMABUF
            /* The retirement follows the final repair commit on the same stream. */
            if (gpu_socket < 0 && !restore_snapshot && !raster.image) retire_gpu_link();
#endif
            if (!raster.image) {
                callbacks(&raster.callbacks, true);
                finished = now();
#ifdef N2T_WL_HAVE_DMABUF
                if (gpu_trace && waiting_release) gpu_trace->callbacks = n2t_gpu_now_ns();
                /* An early GPU frame can carry video queued before input.
                 * Keep the next tick for the actual response if still ahead. */
                if (waiting_release && finished - last < 16u) paced = true;
#endif
                if (!paced) last = finished;
            }
            delay = retry_read ? READ_RETRY_MS : -1;
        }
        struct pollfd fds[] = {{wl_event_loop_get_fd(events), POLLIN, 0},
                               {n2t_client_fd(client), POLLIN, 0},
                               {signals, POLLIN, 0},
                               {n2t_client_want_write(client) ? n2t_client_write_fd(client) : -1, POLLOUT, 0},
                               {copy_fd, POLLIN, 0},
                               {remaining ? paste_fd : -1, POLLOUT, 0},
#ifdef N2T_WL_HAVE_DMABUF
                               {gpu_socket, POLLIN, 0},
#endif
        };
#ifdef N2T_WL_HAVE_DMABUF
        if (waiting_release) {
            uint32_t elapsed = now() - sent_at;
            delay = elapsed < GPU_RELEASE_MS ? GPU_RELEASE_MS - elapsed : 0;
        }
#endif
        flush_clients(false);
        if (poll(fds, sizeof fds / sizeof *fds, delay) < 0) {
            if (errno == EINTR) continue;
            return fatal("poll", -errno);
        }
#ifdef N2T_WL_HAVE_DMABUF
        if (fds[6].revents) {
            if (fds[6].revents != POLLIN || !waiting_release ||
                n2t_gpu_released(gpu_socket, sent.sequence) != 1)
                close_gpu_link();
            else {
                waiting_release = false;
                if (gpu_trace) {
                    unsigned long long released = n2t_gpu_now_ns();
                    fprintf(stderr, "N2T_GPU_TRACE side=wl stream=%u seq=%u base=%llu start_ns=%llu "
                            "copy_ns=%llu finish_ns=%llu send_ns=%llu released_ns=%llu slot_ns=%llu "
                            "commit_ns=%llu callbacks_ns=%llu early=%d\n",
                            target, sent.sequence, (unsigned long long)sent.base_sequence, gpu_trace->start,
                            gpu_trace->send - gpu_trace->start, gpu_trace->done - gpu_trace->finish,
                            gpu_trace->send, released, released - gpu_trace->send,
                            gpu_trace->commit, gpu_trace->callbacks, gpu_trace->early);
                }
            }
        }
#endif
        if (fds[2].revents) {
            struct signalfd_siginfo info;
            if (read(signals, &info, sizeof info) != sizeof info) return fatal("signal read", -errno);
            if (info.ssi_signo != SIGCHLD) break;
            siginfo_t child = {0};
            rc = observe_child(pid, &child);
            if (rc) return rc;
            if (child.si_pid) {
                int code = child.si_code == CLD_EXITED ? child.si_status : 128 + child.si_status;
                n2t_log_msg(N2T_LOG_INFO, "child exited (%d)", code);
                return code;
            }
        }
        if (fds[0].revents && wl_event_loop_dispatch(events, 0) < 0) return fatal("Wayland dispatch", -errno);
        copy_ready = fds[4].revents && copy_fd == fds[4].fd;
        paste_ready = fds[5].revents && paste_fd == fds[5].fd;
    }
    return failure;
}

static int run(char **cmd) {
    int rc = install_keymap(NULL, false);
    if (rc) return rc;
    display = wl_display_create();
    if (!display || wl_display_init_shm(display)) return -ENOMEM;
    wl_display_add_shm_format(display, WL_SHM_FORMAT_ARGB8888);
    wl_display_add_shm_format(display, WL_SHM_FORMAT_XRGB8888);
    char name[64];
    snprintf(name, sizeof name, "n2t-wl-%ld", (long)getpid());
    if (wl_display_add_socket(display, name)) {
        const char *fallback = wl_display_add_socket_auto(display);
        if (!fallback) return -EADDRNOTAVAIL;
        snprintf(name, sizeof name, "%s", fallback);
    }
#define GLOBAL(type, v)                                                                                           \
    if (!wl_global_create(display, &type##_interface, v, (void *)&type##_interface, bind_global)) return -ENOMEM
    GLOBAL(wl_compositor, 4);
    GLOBAL(wp_viewporter, 1);
    GLOBAL(wl_subcompositor, 1);
    GLOBAL(wl_output, 2);
#ifdef XDG_TOPLEVEL_STATE_SUSPENDED_SINCE_VERSION
    GLOBAL(xdg_wm_base, 6);
#else
    GLOBAL(xdg_wm_base, 2);
#endif
    GLOBAL(wl_seat, 5);
    GLOBAL(zwp_text_input_manager_v3, 1);
    if (n2t_client_get_info(client)->caps & N2T_CAP_SCROLL_GESTURES) GLOBAL(zwp_pointer_gestures_v1, 1);
    GLOBAL(wl_data_device_manager, 3);
    sigset_t mask, old;
    sigemptyset(&mask);
    sigaddset(&mask, SIGINT);
    sigaddset(&mask, SIGTERM);
    if (signal(SIGCHLD, SIG_DFL) == SIG_ERR) return -errno;
    sigaddset(&mask, SIGCHLD);
    if (sigprocmask(SIG_BLOCK, &mask, &old)) return -errno;
    int signals = signalfd(-1, &mask, SFD_CLOEXEC);
    if (signals < 0) return -errno;
#ifdef N2T_WL_HAVE_DMABUF
    const char *trace = getenv("N2T_GPU_TRACE");
    if (trace && !strcmp(trace, "1")) gpu_trace = &gpu_times;
    if (!software) gpu = n2t_wl_dmabuf_init(display, n2t_client_get_info(client)->caps & N2T_CAP_GPU_LINK);
#endif
    pid_t pid = fork();
    if (pid < 0) return -errno;
    if (!pid) {
        if (setpgid(0, 0) || sigprocmask(SIG_SETMASK, &old, NULL)) _exit(126);
        signal(SIGPIPE, SIG_DFL);
        signal(SIGXFSZ, SIG_DFL);
        unsetenv("DISPLAY");
        unsetenv("WAYLAND_SOCKET");
        const char *vars[] = {"GDK_BACKEND", "QT_QPA_PLATFORM", "SDL_VIDEODRIVER", "SDL_VIDEO_DRIVER",
                              "EGL_PLATFORM", "CLUTTER_BACKEND", NULL};
        for (int i = 0; vars[i]; i++)
            if (setenv(vars[i], "wayland", 1)) _exit(126);
        if (setenv("WAYLAND_DISPLAY", name, 1) || setenv("MOZ_ENABLE_WAYLAND", "1", 1) ||
            setenv("MOZ_NO_REMOTE", "1", 0) || setenv("MOZ_DBUS_REMOTE", "0", 0) ||
            (!gpu && setenv("LIBGL_ALWAYS_SOFTWARE", "1", 1)))
            _exit(126);
        execvp(*cmd, cmd);
        perror(*cmd);
        _exit(127);
    }
    setpgid(pid, pid);
    rc = loop(signals, pid);
    siginfo_t child;
    if (!observe_child(pid, &child) && !kill(-pid, SIGTERM)) {
        usleep(500000);
        kill(-pid, SIGKILL);
    }
    while (waitpid(pid, NULL, 0) < 0 && errno == EINTR) {}
    close(signals);
    return rc;
}

static int background_fps(const char *value) {
    char *end;
    unsigned long long n = strtoull(value, &end, 10);
    return n > 60 || *end || *value < '0' || *value > '9' ? -1 : (int)n;
}

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "--probe-dmabuf")) {
#ifdef N2T_WL_HAVE_DMABUF
        struct wl_display *probe = wl_display_create();
        if (!probe) return 1;
        n2t_wl_dmabuf *ctx = n2t_wl_dmabuf_init(probe, true);
        if (ctx) {
            puts(n2t_wl_dmabuf_probe_export(ctx) ? "export" : "import");
            n2t_wl_dmabuf_destroy(ctx);
        }
        wl_display_destroy(probe);
#endif
        return 0;
    }
    const char *stages = getenv("N2T_VIDEO_STAGES");
    trace_input = stages && !strcmp(stages, "1");
    const char *background = getenv("N2T_BACKGROUND_FPS");
    const char *url = "unix://";
    uint64_t caps = N2T_CAP_KEYMAP | N2T_CAP_POINTER_SOURCE | N2T_CAP_SCROLL_GESTURES |
                    N2T_CAP_VISIBILITY | N2T_CAP_SHARING | N2T_CAP_RASTER_TILE |
                    N2T_CAP_SHM | N2T_CAP_LZ4 | N2T_CAP_ZSTD;
    codec = -1;
    int i = 1;
    while (i < argc && argv[i][0] == '-') {
        char *opt = argv[i++];
        if (!strcmp(opt, "--") || !strcmp(opt, "--command")) break;
        if (!strcmp(opt, "--software")) { software = true; continue; }
        if (!strcmp(opt, "--no-shm")) { caps &= ~N2T_CAP_SHM; continue; }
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
    if (i == argc || !*argv[i] || !extent(width, height)) goto usage;
#ifdef N2T_WL_HAVE_DMABUF
    const char *link = getenv("N2T_GPU_LINK");
    bool automatic = session && link && !strcmp(link, "auto");
    if (link && (automatic || !strcmp(link, "1")) && !software && (caps & N2T_CAP_SHM))
        caps |= N2T_CAP_GPU_LINK | N2T_CAP_GPU_REPAIR;
    if (automatic) unsetenv("N2T_GPU_LINK");
#endif
    if (background) {
        if (!strcmp(background, "off") || !strcmp(background, "false")) throttle = false;
        else {
            int fps = background_fps(background);
            if (fps >= 0) bg_fps = fps;
        }
    }
    n2t_log_init("n2t-wl");
    n2t_log_crash_init();
    signal(SIGPIPE, SIG_IGN);
    signal(SIGXFSZ, SIG_IGN);
    wl_list_init(&roots);
    wl_list_init(&ready);
    wl_list_init(&raster.callbacks);
    pixman_region32_init(&dirty);
    wl_list_init(&keyboards);
    wl_list_init(&text_inputs);
    wl_list_init(&pending_text);
    wl_list_init(&pointers);
    wl_list_init(&pinches);
    wl_list_init(&active_pinches);
    wl_list_init(&outputs);
    wl_list_init(&devices);
    int rc = connect_server(url, caps);
    if (!rc) rc = run(argv + i);
    if (display) {
        wl_display_destroy_clients(display);
        wl_display_destroy(display);
    }
#ifdef N2T_WL_HAVE_DMABUF
    close_gpu_link();
    n2t_wl_dmabuf_destroy(gpu);
#endif
    if (target && !quit && !n2t_client_surface_destroy(client, target)) n2t_client_flush(client, 1000);
    if (client) n2t_client_destroy(client);
    if (canvas) pixman_image_unref(canvas);
    if (raster.image) pixman_image_unref(raster.image);
    pixman_region32_fini(&dirty);
    n2t_shm_destroy(&shared);
    n2t_shm_destroy(&keys);
    xkb_keymap_unref(keymap);
    free(copy_data);
    cancel_paste();
    if (rc < 0) {
        n2t_log_msg(N2T_LOG_ERROR, "bridge failed: %s (%d)", strerror(-rc), rc);
        fprintf(stderr, "n2t-wl: %s\n", strerror(-rc));
    }
    return rc < 0 ? 1 : rc;
usage:
    fprintf(stderr, "usage: n2t-wl [--connect URL] [--session ID] [--width W] [--height H] "
                    "[--compress auto|raw|lz4|zstd] [--no-shm] [--software] "
                    "[--background-fps N] [--no-throttle] [--] COMMAND [ARGS...]\n");
    return 2;
}
#endif
