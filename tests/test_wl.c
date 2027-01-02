#undef NDEBUG
#define _GNU_SOURCE
#include "n2t_client.h"
#include "n2t_server.h"
#include "../gui/n2t_paste.h"
#include "n2t_keymap.h"
#include "capture_probe.h"
#include "gestures-client.h"
#include "text-input-client.h"
#include "xdg-shell-client.h"
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>
#include <wayland-client.h>

#define N2T_WL_TEST_POINTER_SOURCE
#include "../plugins/wl/main.c"

static void test_pointer_source(void) {
    uint64_t cap = N2T_CAP_POINTER_SOURCE;
    assert(valid_pointer_source(0, 0, false, N2T_POINTER_ACTION_MOVE));
    assert(!valid_pointer_source(cap, 0, true, N2T_POINTER_ACTION_PRESS));
    assert(!valid_pointer_source(cap, 0, false, N2T_POINTER_ACTION_LEAVE));
    assert(!valid_pointer_source(cap, 7, false, N2T_POINTER_ACTION_MOVE));
    assert(!valid_pointer_source(cap, 7, true, N2T_POINTER_ACTION_LEAVE));
    assert(valid_pointer_source(cap, 7, true, N2T_POINTER_ACTION_RELEASE));
    assert(valid_pointer_source(cap, 7, false, N2T_POINTER_ACTION_LEAVE));
}

#ifdef N2T_WL_HAVE_DMABUF
#include "linux-dmabuf-v1-client.h"
#include <gbm.h>
#define N2T_WL_TEST_PLANE
#include "../plugins/wl/wl_dmabuf.c"

static void test_plane_size(void) {
    uint64_t tiled = I915_FORMAT_MOD_X_TILED;
    assert(plane_fits(8, 64, tiled, 0, 64, 48, 72));
    assert(!plane_fits(8, 64, tiled, 0, 64, 48, 71));
    assert(!plane_fits(8, 64, DRM_FORMAT_MOD_LINEAR, 0, 64, 48, 72));
    assert(!plane_fits(8, 256, DRM_FORMAT_MOD_INVALID, 0, 64, 48, 264));
    assert(plane_fits(8, 256, DRM_FORMAT_MOD_LINEAR, 0, 64, 48, 8 + 256 * 48));
}

static struct zwp_linux_dmabuf_v1 *dmabuf;
static struct wl_buffer *created;
static bool linear, implicit;
#endif

/* The test target has no generated viewporter client binding. */
enum { WP_VIEWPORT_ERROR_BAD_SIZE = 1, WP_VIEWPORT_ERROR_OUT_OF_BUFFER = 2 };
static const struct wl_message viewport_requests[] = {
    {"destroy", "", NULL}, {"set_source", "ffff", NULL}, {"set_destination", "ii", NULL}};
static const struct wl_interface wp_viewport_interface = {"wp_viewport", 1, 3, viewport_requests, 0, NULL};
static const struct wl_interface *viewport_types[] = {&wp_viewport_interface, &wl_surface_interface};
static const struct wl_message viewporter_requests[] = {{"destroy", "", NULL}, {"get_viewport", "no", viewport_types}};
static const struct wl_interface wp_viewporter_interface = {"wp_viewporter", 1, 2, viewporter_requests, 0, NULL};
static struct wl_proxy *viewporter;
static unsigned popup_configures;
static struct wl_compositor *compositor;
static struct wl_shm *shm;
static struct wl_subcompositor *subs;
static struct wl_surface *popup;
static struct wl_pointer *late_pointer;
static unsigned late_buttons;
static bool drag, handoff;
static uint32_t key_serial;
static uint8_t large_paste[65537];
static struct wl_surface *expected_hit;
static bool malformed_copy;
static struct xdg_wm_base *wm;
static struct wl_seat *seat;
static struct zwp_text_input_manager_v3 *text_manager;
static struct zwp_text_input_v3 *editor;
static bool typing;
static uint32_t mods;
static struct zwp_pointer_gestures_v1 *gestures;
static const char *expected;
static unsigned updates;

static void expect_event(const char *event) {
    size_t n = strlen(event);
    if (strncmp(expected, event, n)) fprintf(stderr, "got '%s', expected '%s'\n", event, expected);
    assert(!strncmp(expected, event, n));
    expected += n;
}
static struct wl_data_device_manager *manager;
static struct wl_data_offer *offer;
static unsigned selections, pastes;
static struct wl_surface *surface;
static unsigned version = 2, seat_version = 5;
static bool suspended, capabilities, repositioned;
static bool configured, resized, key, button, motion, frame, entered;
static unsigned keymap;
static uint32_t frame_time;
static unsigned frame_count;
static struct wl_callback *ordered[2];
static bool oversized, stall, hold_copy;
static int held_fd = -1;
static const int orientations[] = {0, 2, 4, 6, 1, 3, 5, 7, 0, 1};
static const char mime[] = "text/plain;charset=utf-8";

/* Keep proxies alive through the last event, including deliberate protocol errors. */
static struct wl_proxy *proxies[64];
static size_t proxy_count;

static void *keep(void *proxy) {
    assert(proxy && proxy_count < sizeof proxies / sizeof *proxies);
    proxies[proxy_count++] = proxy;
    return proxy;
}

static void global(void *data, struct wl_registry *r, uint32_t id, const char *name, uint32_t v) {
    (void)data;
#define BIND(var, type, version)                                                                                  \
    if (!strcmp(name, type##_interface.name)) {                                                                   \
        assert(v >= version);                                                                                     \
        var = keep(wl_registry_bind(r, id, &type##_interface, version));                                          \
    }
#ifdef N2T_WL_HAVE_DMABUF
    BIND(dmabuf, zwp_linux_dmabuf_v1, 3)
#endif
    BIND(viewporter, wp_viewporter, 1)
    BIND(compositor, wl_compositor, 4)
    BIND(shm, wl_shm, 1)
    BIND(subs, wl_subcompositor, 1)
    BIND(wm, xdg_wm_base, version)
    BIND(seat, wl_seat, seat_version)
    if (typing) BIND(text_manager, zwp_text_input_manager_v3, 1)
    BIND(gestures, zwp_pointer_gestures_v1, 1)
    BIND(manager, wl_data_device_manager, 3)
}

static int event(const void *iface, void *proxy, uint32_t op, const struct wl_message *msg, union wl_argument *a) {
    const char *name = msg->name;
#ifdef N2T_WL_HAVE_DMABUF
    if (iface == &zwp_linux_dmabuf_v1_interface && !strcmp(name, "modifier") && a[0].u == GBM_FORMAT_XRGB8888) {
        uint64_t mod = (uint64_t)a[1].u << 32 | a[2].u;
        linear |= mod == DRM_FORMAT_MOD_LINEAR;
        implicit |= mod == DRM_FORMAT_MOD_INVALID;
    }
    if (iface == &zwp_linux_buffer_params_v1_interface) {
        assert(!strcmp(name, "created"));
        created = (void *)a[0].o;
        return 0;
    }
#endif
    if (iface == &xdg_popup_interface && !strcmp(name, "configure")) {
        assert(a[0].i == 4 && a[1].i == 5 && a[2].i == 1 && a[3].i == 1);
        popup_configures++;
    }
    if (iface == &xdg_popup_interface && !strcmp(name, "repositioned")) {
        assert(a[0].u == 42);
        repositioned = true;
    }
    if (iface == &xdg_popup_interface && !strcmp(name, "popup_done")) expect_event(" done");
    if (iface == &xdg_toplevel_interface && !strcmp(name, "wm_capabilities")) {
        assert(!configured && version >= 5);
        capabilities = true;
    }
    if (iface == &xdg_toplevel_interface && op == 0) {
        assert(capabilities == (version >= 5));
        bool activated = false;
        suspended = false;
        uint32_t *state;
        wl_array_for_each(state, a[2].a) {
            if (*state == XDG_TOPLEVEL_STATE_ACTIVATED) activated = true;
#ifdef XDG_TOPLEVEL_STATE_SUSPENDED_SINCE_VERSION
            if (*state == XDG_TOPLEVEL_STATE_SUSPENDED) suspended = true;
#endif
        }
        assert(!suspended || (version == 6 && !activated));
        if (!configured) {
            assert(a[0].i == (stall ? 1024 : 64) && a[1].i == (stall ? 512 : 48));
            configured = true;
        } else if ((a[0].i == 96 || a[0].i == 1028) && a[1].i == 80) resized = true;
    } else if (iface == &xdg_surface_interface) xdg_surface_ack_configure(proxy, a[0].u);
    else if (iface == &zwp_text_input_v3_interface) {
        if (!strcmp(name, "enter") || !strcmp(name, "leave")) {
            assert((void *)a[0].o == surface);
            expect_event(!strcmp(name, "enter") ? " enter" : " leave");
        } else {
            assert(proxy == editor);
            if (!strcmp(name, "commit_string")) {
                expect_event(" text=");
                expect_event(a[0].s);
            } else {
                assert(!strcmp(name, "done"));
                char serial[24];
                snprintf(serial, sizeof serial, "#%u", a[0].u);
                expect_event(serial);
            }
        }
    } else if (iface == &wl_keyboard_interface) {
        if (!strcmp(name, "keymap")) {
            char prefix[10];
            assert(a[0].u == WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1 && a[2].u > 100);
            assert(pread(a[1].h, prefix, 10, 0) == 10 && !memcmp(prefix, "xkb_keymap", 10));
            close(a[1].h);
            keymap++;
        } else if (!strcmp(name, "enter")) entered = (void *)a[1].o == surface;
        else if (!strcmp(name, "leave")) entered = key = false;
        else if (typing && !strcmp(name, "modifiers")) mods = a[1].u;
        else if (typing && !strcmp(name, "key")) {
            assert(entered);
            char stroke[40];
            snprintf(stroke, sizeof stroke, " %c%u/%u", a[3].u ? '+' : '-', a[2].u, mods);
            expect_event(stroke);
        } else if (!strcmp(name, "key") && a[2].u == 47) {
            if (a[3].u) {
                ++pastes;
                assert(selections == pastes);
            }
        } else if (!strcmp(name, "key")) {
            key_serial = a[0].u;
            key = entered && a[2].u == 30 && a[3].u == 1;
        } else if (button && expected && !strcmp(name, "modifiers")) expect_event(a[1].u ? " ctrl" : " clear");
    } else if (iface == &zwp_pointer_gesture_pinch_v1_interface) {
        if (!strcmp(name, "begin")) {
            assert((void *)a[2].o == popup && a[3].u == 2);
            expect_event(" begin");
        } else if (!strcmp(name, "update")) {
            assert(!a[1].f && !a[2].f && !a[4].f);
            assert(a[3].f == wl_fixed_from_double(updates++ ? 1.15 * 1.15 : 1.15));
            expect_event(" update");
        } else expect_event(a[2].i ? " cancel" : " end");
    } else if (iface == &wl_pointer_interface) {
        if (typing) {
            if (!strcmp(name, "enter")) assert((void *)a[1].o == surface);
            if (!strcmp(name, "button")) {
                assert(a[2].u == 0x110);
                expect_event(a[3].u ? " down" : " up");
            }
            return 0;
        }
        if (handoff) {
            if (!strcmp(name, "button")) {
                assert(a[2].u == 0x110);
                expect_event(a[3].u ? " down" : " up");
            } else if (!strcmp(name, "enter")) {
                assert((void *)a[1].o == popup || (void *)a[1].o == surface);
                expect_event((void *)a[1].o == popup ? " popup" : " parent");
            } else if (!strcmp(name, "leave")) expect_event(" leave");
            return 0;
        }
        if (expected_hit && !strcmp(name, "enter")) {
            assert((void *)a[1].o == expected_hit);
            expected_hit = NULL;
            return 0;
        }
        if (proxy == late_pointer) {
            if (!strcmp(name, "button")) {
                assert(a[2].u == 0x112 && a[3].u == (late_buttons == 0));
                late_buttons++;
            }
            return 0;
        }
        if (drag) {
            if (!strcmp(name, "motion")) {
                assert(a[1].f == wl_fixed_from_int(4) && a[2].f == wl_fixed_from_int(4));
                expect_event(" drag");
            } else if (!strcmp(name, "button")) {
                assert(a[2].u == 0x110 || a[2].u == 0x112);
                if (a[2].u == 0x110) assert(!a[3].u);
                expect_event(a[2].u == 0x110 ? " left-up" : a[3].u ? " middle-down" : " middle-up");
            } else if (!strcmp(name, "leave")) {
                assert((void *)a[1].o == popup);
                expect_event(" leave");
            } else if (!strcmp(name, "enter")) {
                assert((void *)a[1].o == surface);
                expect_event(" parent");
                drag = false;
                return 0;
            } else if (!strcmp(name, "frame")) expect_event(" frame");
            return 0;
        }
        if (button && expected) {
            /* The drag test with a late pointer also gets motion on re-entering the parent. */
            if (!strcmp(name, "motion") && !late_pointer) {
                assert(!a[1].f && !a[2].f);
                expect_event(" motion");
            } else if (!strcmp(name, "axis_source")) {
                assert(a[0].u == WL_POINTER_AXIS_SOURCE_FINGER);
                expect_event(" finger");
            } else if (!strcmp(name, "axis")) {
                assert(a[2].f == wl_fixed_from_int(a[1].u ? 5 : -10));
                expect_event(a[1].u ? " x" : " y");
            } else if (!strcmp(name, "button")) {
                assert(a[2].u == 0x110 && !a[3].u);
                expect_event(" left-up");
            } else if (!strcmp(name, "axis_stop")) expect_event(a[1].u ? " stop-x" : " stop-y");
            else if (!strcmp(name, "frame")) expect_event(" frame");
            else if (!strcmp(name, "leave")) expect_event(" leave");
        }
        if (!strcmp(name, "motion")) motion = !a[1].f && !a[2].f;
        if (!strcmp(name, "enter")) assert((void *)a[1].o == popup);
        if (!strcmp(name, "button") && a[2].u == 0x110 && a[3].u) button = true;
    } else if (iface == &wl_callback_interface) {
        assert(!suspended);
        if (stall) assert(frame_count < 2 && proxy == ordered[frame_count]);
        frame_count++;
        frame_time = a[0].u;
        frame = true;
        wl_callback_destroy(proxy);
    } else if (iface == &wl_data_device_interface && !strcmp(name, "data_offer")) {
        keep(a[0].o);
    } else if (iface == &wl_data_device_interface && !strcmp(name, "selection")) {
        assert(entered);
        offer = (void *)a[0].o;
        ++selections;
    } else if (iface == &wl_data_source_interface && !strcmp(name, "send")) {
        assert(!strcmp(a[0].s, mime));
        if (hold_copy) {
            held_fd = a[1].h;
            hold_copy = false;
            return 0;
        }
        if (malformed_copy) {
            assert(write(a[1].h, "\xc0\x80", 2) == 2);
            malformed_copy = false;
        } else if (oversized) {
            char bytes[32768 - 8 - (sizeof mime - 1) + 1];
            memset(bytes, 'x', sizeof bytes);
            assert(write(a[1].h, bytes, sizeof bytes) == sizeof bytes);
            oversized = false;
        } else assert(write(a[1].h, "out", 3) == 3);
        close(a[1].h);
    }
    return 0;
}

#define LISTEN(obj, type)                                                                                         \
    assert(!wl_proxy_add_dispatcher((struct wl_proxy *)(obj), event, &type##_interface, NULL))
#ifdef N2T_WL_HAVE_DMABUF
static struct wl_buffer *gpu_buffer(struct wl_display *d, bool invert, uint32_t color) {
    int node = open("/dev/dri/renderD128", O_RDWR | O_CLOEXEC);
    assert(node >= 0);
    struct gbm_device *dev = gbm_create_device(node);
    assert(dev);
    struct gbm_bo *bo = gbm_bo_create(dev, 64, 48, GBM_FORMAT_XRGB8888, GBM_BO_USE_RENDERING | GBM_BO_USE_LINEAR);
    assert(bo);
    uint64_t mod = gbm_bo_get_modifier(bo);
    if (!((linear && mod == DRM_FORMAT_MOD_LINEAR) || (implicit && mod == DRM_FORMAT_MOD_INVALID))) {
        gbm_bo_destroy(bo);
        gbm_device_destroy(dev);
        close(node);
        return NULL;
    }
    uint32_t stride;
    void *map = NULL;
    uint8_t *pixels = gbm_bo_map(bo, 0, 0, 64, 48, GBM_BO_TRANSFER_WRITE, &stride, &map);
    assert(pixels);
    for (int y = 0; y < 48; y++) {
        uint32_t *row = (uint32_t *)(pixels + y * stride);
        for (int x = 0; x < 64; x++) row[x] = (y >= 24) == invert ? color : ~color;
    }
    gbm_bo_unmap(bo, map);
    int fd = gbm_bo_get_fd(bo);
    assert(fd >= 0);
    struct zwp_linux_buffer_params_v1 *params = zwp_linux_dmabuf_v1_create_params(dmabuf);
    zwp_linux_buffer_params_v1_add(params, fd, 0, 0, gbm_bo_get_stride(bo), mod >> 32, mod);
    if (invert) {
        LISTEN(params, zwp_linux_buffer_params_v1);
        zwp_linux_buffer_params_v1_create(params, 64, 48, GBM_FORMAT_XRGB8888, ZWP_LINUX_BUFFER_PARAMS_V1_FLAGS_Y_INVERT);
        assert(wl_display_roundtrip(d) >= 0 && created);
    } else {
        created = zwp_linux_buffer_params_v1_create_immed(params, 64, 48, GBM_FORMAT_XRGB8888, 0);
    }
    zwp_linux_buffer_params_v1_destroy(params);
    close(fd);
    gbm_bo_destroy(bo);
    gbm_device_destroy(dev);
    close(node);
    return created;
}
#endif

static void hold_clock(int fd, int64_t ms) {
    struct timespec tick = {ms / 1000, ms % 1000 * 1000000};
    assert(pwrite(fd, &tick, sizeof tick, 0) == sizeof tick);
}

static uint32_t commit_frame(struct wl_display *d, struct wl_surface *target) {
    uint32_t previous = frame_time;
    frame = false;
    LISTEN(wl_surface_frame(target), wl_callback);
    wl_surface_commit(target);
    while (!frame) assert(wl_display_dispatch(d) >= 0);
    return frame_time - previous;
}

static uint32_t repaint(struct wl_display *d, struct wl_buffer *buffer, uint32_t *pixels, uint32_t color) {
    pixels[3 * 64 + 2] = color;
    wl_surface_attach(surface, buffer, 0, 0);
    wl_surface_damage_buffer(surface, 2, 3, 1, 1);
    return commit_frame(d, surface);
}

static void send_selection(struct wl_display *d, struct wl_data_device *device) {
    struct wl_data_source *source = keep(wl_data_device_manager_create_data_source(manager));
    LISTEN(source, wl_data_source);
    wl_data_source_offer(source, mime);
    wl_data_device_set_selection(device, source, 1);
    assert(wl_display_roundtrip(d) >= 0 && !oversized);
}

static void expect_cancelled_copy(void) {
    struct pollfd pending = {held_fd, POLLOUT, 0};
    assert(poll(&pending, 1, 0) == 1 && (pending.revents & POLLERR));
    close(held_fd);
    held_fd = -1;
}

static void check_depth(struct wl_display *d, bool bottom_up, bool cycle) {
    struct wl_surface *nodes[130];
    struct wl_subsurface *roles[129];
    for (int i = 0; i < 130; i++) {
        nodes[i] = wl_compositor_create_surface(compositor);
        assert(nodes[i]);
    }
    for (int i = 0; i < 128; i++) {
        int j = bottom_up ? 127 - i : i;
        roles[i] = wl_subcompositor_get_subsurface(subs, nodes[j + 1], nodes[j]);
        assert(roles[i]);
    }
    assert(wl_display_roundtrip(d) >= 0);
    if (cycle) roles[128] = wl_subcompositor_get_subsurface(subs, nodes[0], nodes[1]);
    else if (bottom_up) roles[128] = wl_subcompositor_get_subsurface(subs, nodes[0], nodes[129]);
    else roles[128] = wl_subcompositor_get_subsurface(subs, nodes[129], nodes[128]);
    assert(roles[128] && wl_display_roundtrip(d) < 0 && wl_display_get_error(d) == EPROTO);
    const struct wl_interface *iface;
    wl_display_get_protocol_error(d, &iface, NULL);
    assert(iface == &wl_subcompositor_interface);
    for (int i = 0; i < 129; i++) wl_proxy_destroy((struct wl_proxy *)roles[i]);
    for (int i = 0; i < 130; i++) wl_proxy_destroy((struct wl_proxy *)nodes[i]);
}

static void await_input(struct wl_display *d, const char *events) {
    expected = events;
    while (*expected) assert(wl_display_dispatch(d) >= 0);
    assert(wl_display_roundtrip(d) >= 0);
}

static void input_round(struct wl_display *d, const char *events) {
    assert(wl_display_roundtrip(d) >= 0 && write(1, "R", 1) == 1);
    await_input(d, events);
}

static void text_app(struct wl_display *d, struct wl_buffer *buffer, bool managed) {
    assert(text_manager);
    wl_surface_attach(surface, buffer, 0, 0);
    wl_surface_commit(surface);
    assert(wl_display_roundtrip(d) >= 0 && write(1, "R", 1) == 1);
    while (!entered) assert(wl_display_dispatch(d) >= 0);
    /* Each signed stroke records press/release, evdev code and depressed modifier mask. */
    if (!managed) input_round(d, " +30/0 -30/0 +30/1 -30/1 +2/1 -2/1");
    editor = zwp_text_input_manager_v3_get_text_input(text_manager, seat);
    LISTEN(editor, zwp_text_input_v3);
    await_input(d, " enter");
    zwp_text_input_v3_enable(editor);
    if (!managed) {
        input_round(d, " +30/0 -30/0 +30/1 -30/1 +30/128 -30/128 +30/129 -30/129");
        assert(!mods);
    }
    zwp_text_input_v3_commit(editor);
    zwp_text_input_v3_commit(editor);
    zwp_text_input_v3_disable(editor);
    input_round(d, " text=á猫🙂#2 text=á猫🙂#2 down up");
    if (managed) {
        selections = 0;
        input_round(d, " +47/5 text=paste🙂#2 text=end#2");
        assert(selections == 1 && offer);
        int fds[2];
        assert(!pipe(fds));
        wl_data_offer_receive(offer, mime, fds[1]);
        close(fds[1]);
        assert(wl_display_flush(d) >= 0);
        char bytes[16];
        assert(read(fds[0], bytes, sizeof bytes) == 9 && !memcmp(bytes, "paste🙂", 9));
        close(fds[0]);
        input_round(d, " -47/0 +47/5 text=other#2 text=end#2");
        input_round(d, " -47/0 +47/5 -47/0 text=paste🙂#2");
    } else {
        char chunks[4040];
        snprintf(chunks, sizeof chunks, " text=%03999d#2 text=🙂#2", 0);
        input_round(d, chunks);
        input_round(d, " +30/0 text=q#2 -30/0 text=q#2 +30/0 -30/0 text=q#2 +30/1 text=q#2 -30/0"
                       " +30/0 down up text=q#2 -30/0 +30/0 text=qq#2 -30/0");
        struct zwp_text_input_v3 *second = zwp_text_input_manager_v3_get_text_input(text_manager, seat);
        LISTEN(second, zwp_text_input_v3);
        await_input(d, " enter");
        /* The first editor's disable is still pending. A competing enable must be ignored. */
        zwp_text_input_v3_enable(second);
        zwp_text_input_v3_commit(second);
        input_round(d, " text=first#2");
        zwp_text_input_v3_commit(editor);
        input_round(d, " +30/0 -30/0");
        zwp_text_input_v3_destroy(editor);
        editor = second;
        zwp_text_input_v3_enable(editor);
        zwp_text_input_v3_commit(editor);
        input_round(d, " text=second#2 +30/0 leave enter +30/0 -30/0");
        zwp_text_input_v3_enable(editor);
        zwp_text_input_v3_commit(editor);
        input_round(d, " text=again#3 +30/0");
        wl_surface_attach(surface, NULL, 0, 0);
        wl_surface_commit(surface);
        await_input(d, " leave");
        wl_surface_attach(surface, buffer, 0, 0);
        wl_surface_commit(surface);
        await_input(d, " enter");
        input_round(d, " +30/0 -30/0");
        zwp_text_input_v3_enable(editor);
        zwp_text_input_v3_commit(editor);
    }
    zwp_text_input_v3_destroy(editor);
    input_round(d, " +30/0 -30/0");
}

static int app(const char *mode) {
    typing = !strcmp(mode, "text") || !strcmp(mode, "managed");
    assert(!getenv("DISPLAY") && !getenv("WAYLAND_SOCKET"));
    assert(!strncmp(getenv("WAYLAND_DISPLAY"), "n2t-wl-", 7) && getpgrp() == getpid());
#ifdef XDG_TOPLEVEL_STATE_SUSPENDED_SINCE_VERSION
    if (!strcmp(mode, "immed") || !strcmp(mode, "hidden-shm")) version = 6;
    if (!strcmp(mode, "invert")) version = 5;
#endif
    if (!strcmp(mode, "shm")) seat_version = 4;
    bool grow = !strcmp(mode, "grow");
    stall = grow || !strcmp(mode, "stall");
    int width = grow ? 8192 : 1024;
    struct wl_display *d = wl_display_connect(NULL);
    assert(d);
    struct wl_registry *reg = keep(wl_display_get_registry(d));
    static const struct wl_registry_listener listener = {.global = global};
    wl_registry_add_listener(reg, &listener, NULL);
    assert(wl_display_roundtrip(d) >= 0 && compositor && wm && seat && shm && manager);
#ifdef N2T_WL_HAVE_DMABUF
    if (dmabuf) LISTEN(dmabuf, zwp_linux_dmabuf_v1);
#endif
    LISTEN(keep(wl_seat_get_keyboard(seat)), wl_keyboard);
    struct wl_pointer *pointer = keep(wl_seat_get_pointer(seat));
    LISTEN(pointer, wl_pointer);
    if (!strcmp(mode, "software")) {
        assert(gestures);
        LISTEN(keep(zwp_pointer_gestures_v1_get_pinch_gesture(gestures, pointer)), zwp_pointer_gesture_pinch_v1);
        expected = " frame motion frame y frame finger y x frame finger stop-x frame finger stop-y frame"
                   " begin update update end begin cancel motion left-up frame leave frame";
    } else if (!strcmp(mode, "shm")) expected = " motion x ctrl y clear motion left-up leave";
    struct wl_data_device *device = keep(wl_data_device_manager_get_data_device(manager, seat));
    LISTEN(device, wl_data_device);
    surface = keep(wl_compositor_create_surface(compositor));
    struct xdg_surface *xdg = keep(xdg_wm_base_get_xdg_surface(wm, surface));
    struct xdg_toplevel *top = keep(xdg_surface_get_toplevel(xdg));
    LISTEN(xdg, xdg_surface);
    LISTEN(top, xdg_toplevel);
    xdg_toplevel_set_title(top, "wl-test-title");
    wl_surface_commit(surface);
    assert(wl_display_roundtrip(d) >= 0 && configured);
    int fd = memfd_create("pixels", MFD_CLOEXEC);
    int stride = !strcmp(mode, "small") ? 65 : 64;
    size_t size = stall ? width * 512 * 4 : stride * 48 * 4, pool_size = size * (version == 6 ? 4 : 1);
    assert(fd >= 0 && !ftruncate(fd, pool_size));
    uint32_t *pixels = mmap(NULL, pool_size, PROT_WRITE, MAP_SHARED, fd, 0);
    assert(pixels != MAP_FAILED);
    struct wl_shm_pool *pool = keep(wl_shm_create_pool(shm, fd, pool_size));
    close(fd);
    if (stall) {
        char signal;
        struct wl_buffer *large = keep(
            wl_shm_pool_create_buffer(pool, 0, width, 512, width * 4, WL_SHM_FORMAT_XRGB8888));
        for (int i = 0; i < width * 512; i++) pixels[i] = i;
        assert(read(1, &signal, 1) == 1);
        wl_surface_attach(surface, large, 0, 0);
        wl_surface_damage_buffer(surface, 0, 0, width, 512);
        for (int i = 0; i < 2; i++) {
            ordered[i] = wl_surface_frame(surface);
            LISTEN(ordered[i], wl_callback);
        }
        wl_surface_commit(surface);
        assert(wl_display_roundtrip(d) >= 0);
        while (!captures(atoi(getenv("N2T_TEST_COUNTER")))) usleep(1000);
        assert(wl_display_roundtrip(d) >= 0 && !frame);
        if (!grow) {
            pixels[1024 * 512 - 1] = 0xff0000;
            wl_surface_attach(surface, large, 0, 0);
            wl_surface_damage_buffer(surface, 1023, 511, 1, 1);
            wl_surface_commit(surface);
            assert(wl_display_roundtrip(d) >= 0 && !frame);
        }
        assert(write(1, "R", 1) == 1);
        while (!key) assert(wl_display_dispatch(d) >= 0);
        assert(frame_count == 2);
        if (grow) {
            struct wl_proxy *viewport = keep(
                wl_proxy_marshal_constructor(viewporter, 1, &wp_viewport_interface, NULL, surface));
            wl_proxy_marshal(viewport, 2, 1, 1);
            wl_surface_set_buffer_scale(surface, 2);
            wl_surface_attach(surface, keep(
                wl_shm_pool_create_buffer(pool, 0, 3, 2, 12, WL_SHM_FORMAT_XRGB8888)), 0, 0);
            wl_surface_commit(surface);
        } else wl_surface_set_buffer_transform(surface, 8);
        assert(wl_display_roundtrip(d) < 0 && wl_display_get_error(d) == EPROTO);
        const struct wl_interface *iface;
        uint32_t error = wl_display_get_protocol_error(d, &iface, NULL);
        assert(error == (grow ? WL_SURFACE_ERROR_INVALID_SIZE : WL_SURFACE_ERROR_INVALID_TRANSFORM));
        assert(iface == &wl_surface_interface);
        goto done;
    }
    struct wl_buffer *buffer = keep(wl_shm_pool_create_buffer(pool, 0, 64, 48, stride * 4, WL_SHM_FORMAT_XRGB8888));
    if (typing) {
        text_app(d, buffer, !strcmp(mode, "managed"));
        goto done;
    }
    if (!strcmp(mode, "small")) {
        for (int y = 0; y < 48; y++)
            for (int x = 0; x < 64; x++) pixels[y * stride + x] = y * 64 + x;
        wl_surface_attach(surface, buffer, 0, 0);
        wl_surface_damage_buffer(surface, 0, 0, 64, 48);
        wl_surface_commit(surface);
        while (!key) assert(wl_display_dispatch(d) >= 0);
        goto done;
    }
    for (int i = 0; i < 64 * 48; i++) pixels[i] = 0x00123456;
    struct wl_buffer *green = keep(wl_shm_pool_create_buffer(pool, 0, 1, 1, 4, WL_SHM_FORMAT_XRGB8888));
    struct wl_buffer *red = keep(wl_shm_pool_create_buffer(pool, 4, 1, 1, 4, WL_SHM_FORMAT_ARGB8888));
    struct wl_buffer *first = buffer;
    if (!strcmp(mode, "software")) {
        struct sigaction action;
        assert(!sigaction(SIGXFSZ, NULL, &action) && action.sa_handler == SIG_DFL);
        assert(getenv("LIBGL_ALWAYS_SOFTWARE") && !strcmp(getenv("LIBGL_ALWAYS_SOFTWARE"), "1"));
#ifdef N2T_WL_HAVE_DMABUF
        assert(!dmabuf);
    } else if (strcmp(mode, "shm") && strcmp(mode, "hidden-shm") && !access("/dev/dri/renderD128", R_OK | W_OK)) {
        struct wl_buffer *gpu = (linear || implicit) ? gpu_buffer(d, !strcmp(mode, "invert"), 0x123456) : NULL;
        if (gpu) first = gpu;
        else fprintf(stderr, "wl dmabuf skipped (no matching EGL modifier)\n");
#endif
    }
    enum { INITIAL_MS = 10000, RESUME_MS = INITIAL_MS + 1100, PACED_MS = INITIAL_MS + 16 };
    bool pacing = !strcmp(mode, "shm") || !strcmp(mode, "software");
    int clock_fd = -1;
    if (version == 6 || pacing) {
        const char *clock_env = getenv("N2T_TEST_CLOCK");
        assert(clock_env);
        clock_fd = atoi(clock_env);
        hold_clock(clock_fd, INITIAL_MS);
    }
    wl_surface_attach(surface, first, 0, 0);
    wl_surface_damage_buffer(surface, 2, 3, 7, 9);
    LISTEN(wl_surface_frame(surface), wl_callback);
    wl_surface_commit(surface);
    if (version == 6) {
        while (!frame) assert(wl_display_dispatch(d) >= 0);
        assert(frame_time == INITIAL_MS);
        for (int i = 0; i < 2; i++) {
            while (!suspended) assert(wl_display_dispatch(d) >= 0);
            frame = false;
            LISTEN(wl_surface_frame(surface), wl_callback);
            for (int j = 0; j < 3; j++) {
                struct wl_buffer *latest;
                uint32_t color = 0xabcdef - i - 2 + j;
#ifdef N2T_WL_HAVE_DMABUF
                if (first != buffer) latest = gpu_buffer(d, false, color);
                else
#endif
                {
                    int offset = (j + 1) * size;
                    for (int k = 0; k < 64 * 48; k++) pixels[offset / 4 + k] = color;
                    latest = wl_shm_pool_create_buffer(pool, offset, 64, 48, 256, WL_SHM_FORMAT_XRGB8888);
                }
                assert(latest && "could not allocate a replacement buffer");
                wl_surface_attach(surface, latest, 0, 0);
                wl_surface_damage(surface, 0, 0, 1, 1);
                wl_surface_commit(surface);
                wl_buffer_destroy(latest);
            }
            assert(wl_display_roundtrip(d) >= 0 && !frame && suspended);
            /* Cross two background ticks while hidden, then freeze through both resumes. */
            if (!i) hold_clock(clock_fd, RESUME_MS);
            assert(wl_display_roundtrip(d) >= 0 && !frame && suspended);
            assert(write(1, "H", 1) == 1);
            while (!frame) assert(wl_display_dispatch(d) >= 0);
            assert(frame_time == RESUME_MS);
        }
        assert(!ftruncate(clock_fd, 0));
        close(clock_fd);
    }
    while (!(frame && key)) assert(wl_display_dispatch(d) >= 0);
    if (!strcmp(mode, "shm")) assert(keymap == 2);
    if (pacing) {
        /* Advance past the initial interval, then hold time across both commits. */
        assert(frame_time == INITIAL_MS);
        hold_clock(clock_fd, PACED_MS);
        commit_frame(d, surface);
        assert(frame_time == PACED_MS);
        /* Only input damage can bypass pacing before the clock advances. */
        assert(repaint(d, buffer, pixels, 0xff0000) == 0);
        assert(!ftruncate(clock_fd, 0));
        close(clock_fd);
        commit_frame(d, surface); /* Rebase the next pacing check on real time. */
        hold_copy = true;
        send_selection(d, device);
        assert(held_fd >= 0);
        assert(repaint(d, buffer, pixels, 0x00ff00) >= 16);
        struct wl_buffer *alpha = keep(wl_shm_pool_create_buffer(pool, 0, 64, 48, 256, WL_SHM_FORMAT_ARGB8888));
        repaint(d, alpha, pixels, 0x80402010);
        while (key) assert(wl_display_dispatch(d) >= 0);
        expect_cancelled_copy();
        xdg_toplevel_set_title(top, "background");
        uint32_t elapsed = repaint(d, buffer, pixels, 0x0000ff);
        if (!strcmp(mode, "software")) assert(elapsed >= 600);
        else if (!strcmp(getenv("N2T_BACKGROUND_FPS"), "1")) assert(elapsed >= 1000);
        else assert(elapsed < 400);
        while (!key) assert(wl_display_dispatch(d) >= 0);
    }
    if (first != buffer) wl_buffer_destroy(first);
    if (!strcmp(mode, "software")) {
        /* Repaint the origin using a commit that predates the new child. */
        frame = false;
        LISTEN(wl_surface_frame(surface), wl_callback);
        wl_surface_damage(surface, 0, 0, 1, 1);
        wl_surface_commit(surface);
        struct wl_surface *added = keep(wl_compositor_create_surface(compositor));
        struct wl_subsurface *added_role = keep(wl_subcompositor_get_subsurface(subs, added, surface));
        wl_subsurface_set_desync(added_role);
        wl_subsurface_set_position(added_role, 40, 30);
        pixels[2] = 0x00ffff;
        wl_surface_attach(added, keep(wl_shm_pool_create_buffer(pool, 8, 1, 1, 4, WL_SHM_FORMAT_XRGB8888)), 0, 0);
        wl_surface_damage(added, 0, 0, 1, 1);
        wl_surface_commit(added);
        while (!frame) assert(wl_display_dispatch(d) >= 0);
        expected_hit = surface;
        xdg_toplevel_set_title(top, "pending child");
        while (expected_hit) assert(wl_display_dispatch(d) >= 0);
        commit_frame(d, surface);
        expected_hit = added;
        xdg_toplevel_set_title(top, "mapped child");
        while (expected_hit) assert(wl_display_dispatch(d) >= 0);

        struct wl_surface *middle = keep(wl_compositor_create_surface(compositor));
        struct wl_surface *child = keep(wl_compositor_create_surface(compositor));
        struct wl_surface *leaf = keep(wl_compositor_create_surface(compositor));
        struct wl_subsurface *middle_role = keep(wl_subcompositor_get_subsurface(subs, middle, surface));
        wl_subsurface_set_position(middle_role, 2, 3);
        struct wl_subsurface *child_role = keep(wl_subcompositor_get_subsurface(subs, child, middle));
        struct wl_subsurface *leaf_role = keep(wl_subcompositor_get_subsurface(subs, leaf, child));
        wl_subsurface_set_desync(leaf_role);
        pixels[0] = 0x00ff00;
        pixels[1] = 0x80800000;
        pixels[2] = 0x00ffff;
        struct wl_proxy *crop = keep(wl_proxy_marshal_constructor(
            viewporter, 1, &wp_viewport_interface, NULL, leaf));
        wl_proxy_marshal(crop, 1, 0, 0, wl_fixed_from_int(1), wl_fixed_from_int(1));
        wl_surface_attach(leaf, keep(wl_shm_pool_create_buffer(pool, 0, 2, 1, 8, WL_SHM_FORMAT_XRGB8888)), 0, 0);
        wl_surface_damage(leaf, 0, 0, 1, 1);
        wl_surface_commit(leaf);
        wl_surface_attach(child, keep(wl_shm_pool_create_buffer(pool, 8, 1, 1, 4, WL_SHM_FORMAT_XRGB8888)), 0, 0);
        wl_surface_damage(child, 0, 0, 1, 1);
        wl_surface_commit(child);
        wl_surface_attach(middle, keep(wl_shm_pool_create_buffer(pool, 12, 1, 1, 4, WL_SHM_FORMAT_XRGB8888)), 0, 0);
        wl_surface_damage(middle, 0, 0, 1, 1);
        wl_surface_commit(middle);
        /* Middle already captured the first image. Flip and change hit testing independently. */
        struct wl_region *empty = wl_compositor_create_region(compositor);
        wl_surface_set_input_region(leaf, empty);
        wl_region_destroy(empty);
        wl_surface_set_buffer_transform(leaf, WL_OUTPUT_TRANSFORM_FLIPPED);
        wl_surface_commit(leaf);
        wl_surface_set_input_region(leaf, NULL);
        /* The root must not pick up a placement made after the child's commit. */
        struct wl_surface *sibling = wl_compositor_create_surface(compositor);
        struct wl_subsurface *sibling_role = wl_subcompositor_get_subsurface(subs, sibling, child);
        wl_subsurface_place_below(sibling_role, child);
        wl_subsurface_place_above(leaf_role, sibling);
        commit_frame(d, surface);
        expected_hit = leaf;
        xdg_toplevel_set_title(top, "first region");
        while (expected_hit) assert(wl_display_dispatch(d) >= 0);
        wl_subsurface_place_above(leaf_role, child);
        wl_surface_commit(child);
        wl_surface_commit(middle);
        commit_frame(d, surface);
        expected_hit = child;
        xdg_toplevel_set_title(top, "empty region");
        while (expected_hit) assert(wl_display_dispatch(d) >= 0);
        wl_surface_commit(leaf);
        wl_surface_commit(child);
        wl_surface_commit(middle);
        commit_frame(d, surface);
        expected_hit = leaf;
        xdg_toplevel_set_title(top, "reset region");
        while (expected_hit) assert(wl_display_dispatch(d) >= 0);
        wl_surface_set_buffer_transform(leaf, WL_OUTPUT_TRANSFORM_NORMAL);
        wl_surface_commit(leaf);
        wl_subsurface_place_above(leaf_role, sibling);

        /* Middle captures below. The next child commit and pending request must both wait. */
        wl_surface_commit(child);
        wl_subsurface_destroy(sibling_role);
        wl_surface_destroy(sibling);
        wl_surface_commit(middle);
        unsigned before = frame_count;
        wl_subsurface_set_position(child_role, 1, 0);
        wl_subsurface_place_above(leaf_role, child);
        wl_surface_attach(child, green, 0, 0);
        wl_surface_damage(child, 0, 0, 1, 1);
        LISTEN(wl_surface_frame(child), wl_callback);
        wl_surface_commit(child);
        wl_subsurface_place_below(leaf_role, child);
        commit_frame(d, surface);
        assert(wl_display_roundtrip(d) >= 0 && frame_count == before + 1);

        wl_subsurface_set_desync(middle_role);
        before = frame_count;
        wl_surface_attach(leaf, red, 0, 0);
        wl_surface_damage(leaf, 0, 0, 1, 1);
        LISTEN(wl_surface_frame(leaf), wl_callback);
        wl_surface_commit(leaf);
        assert(wl_display_roundtrip(d) >= 0 && frame_count == before);
        wl_subsurface_set_desync(child_role);
        while (frame_count < before + 2) assert(wl_display_dispatch(d) >= 0);
        assert(wl_display_roundtrip(d) >= 0 && frame_count == before + 2);
    }
    struct wl_surface *sub = keep(wl_compositor_create_surface(compositor));
    struct wl_subsurface *role = keep(wl_subcompositor_get_subsurface(subs, sub, surface));
    wl_subsurface_set_position(role, 4, 5);
    popup = keep(wl_compositor_create_surface(compositor));
    struct xdg_surface *menu = keep(xdg_wm_base_get_xdg_surface(wm, popup));
    LISTEN(menu, xdg_surface);
    struct xdg_positioner *pos = keep(xdg_wm_base_create_positioner(wm));
    xdg_positioner_set_size(pos, 1, 1);
    xdg_positioner_set_anchor_rect(pos, 4, 4, 2, 2);
    xdg_positioner_set_anchor(pos, XDG_POSITIONER_ANCHOR_LEFT);
    xdg_positioner_set_gravity(pos, XDG_POSITIONER_GRAVITY_BOTTOM_RIGHT);
    struct xdg_popup *menu_role = keep(xdg_surface_get_popup(menu, xdg, pos));
    LISTEN(menu_role, xdg_popup);
    if (!strcmp(mode, "direct")) xdg_popup_grab(menu_role, seat, key_serial);
    assert(wl_display_roundtrip(d) >= 0 && !popup_configures);
    wl_surface_commit(popup);
    assert(wl_display_roundtrip(d) >= 0 && popup_configures == 1);
#ifdef XDG_POPUP_REPOSITION_SINCE_VERSION
    if (version >= 3) {
        xdg_positioner_set_reactive(pos);
        xdg_popup_reposition(menu_role, pos, 42);
        assert(wl_display_roundtrip(d) >= 0 && repositioned);
    }
#endif
    assert(viewporter);
    struct wl_proxy *viewport = keep(wl_proxy_marshal_constructor(viewporter, 1, &wp_viewport_interface, NULL, popup));
    wl_fixed_t half = wl_fixed_from_double(0.5);
    wl_proxy_marshal(viewport, 1, 0, 0, half, half);
    wl_proxy_marshal(viewport, 2, 1, 1);
    pixels[0] = 0x0000ff00;
    pixels[1] = 0x80800000;
    wl_surface_attach(sub, green, 0, 0);
    wl_surface_damage(sub, 0, 0, 1, 1);
    wl_surface_commit(sub);
    wl_surface_attach(popup, red, 0, 0);
    wl_surface_damage(popup, 0, 0, 1, 1);
    wl_surface_commit(popup);
    pixels[5 * 64 + 4] = 0x00abcd12;
    wl_subsurface_place_above(role, surface);
    wl_surface_attach(surface, buffer, 0, 0);
    wl_surface_damage(surface, 4, 5, 1, 1);
    selections = 0;
    wl_surface_commit(surface);
    while (!(button && motion && resized && keymap && offer)) assert(wl_display_dispatch(d) >= 0);
    assert(pastes == 2);
    while (expected && *expected) assert(wl_display_dispatch(d) >= 0);
    expected = NULL;
    if (!strcmp(mode, "direct")) {
        late_pointer = wl_seat_get_pointer(seat);
        LISTEN(late_pointer, wl_pointer);
        assert(wl_display_roundtrip(d) >= 0);
        drag = true;
        expected = " drag frame drag middle-down frame done drag left-up frame drag middle-up frame leave parent frame";
        xdg_toplevel_set_title(top, "drag");
        while (*expected) assert(wl_display_dispatch(d) >= 0);
        expected = NULL;
        assert(wl_display_roundtrip(d) >= 0 && late_buttons == 2);
        wl_pointer_release(late_pointer);
        late_pointer = NULL;
        handoff = true;
        expected = " leave popup down";
        xdg_toplevel_set_title(top, "first writer");
        while (*expected) assert(wl_display_dispatch(d) >= 0);
        expected = " up leave parent down";
        xdg_toplevel_set_title(top, "second writer");
        while (*expected) assert(wl_display_dispatch(d) >= 0);
        expected = " up leave";
        xdg_toplevel_set_title(top, "detach writer");
        while (*expected) assert(wl_display_dispatch(d) >= 0);
        handoff = false;
        expected = NULL;
    }
    if (!strcmp(mode, "software")) {
        malformed_copy = true;
        send_selection(d, device);
        assert(!malformed_copy && wl_display_roundtrip(d) >= 0 && wl_display_roundtrip(d) >= 0);
        oversized = true;
        send_selection(d, device);
        /* Process the last bytes and EOF before checking the previous selection. */
        assert(wl_display_roundtrip(d) >= 0 && wl_display_roundtrip(d) >= 0);
    }
    bool large = !strcmp(mode, "direct");
    for (int i = large ? -1 : 0; i < (large ? 2 : 1); i++) {
        int fds[2];
        assert(!pipe(fds));
        int capacity = 0;
        if (large) {
            capacity = fcntl(fds[0], F_SETPIPE_SZ, 4096);
            if (capacity <= 0 || (size_t)capacity >= sizeof large_paste)
                fprintf(stderr, "SKIP Wayland pipe pressure (capacity %d)\n", capacity);
        }
        wl_data_offer_receive(offer, mime, fds[1]);
        close(fds[1]);
        assert(wl_display_flush(d) >= 0);
        uint8_t text[sizeof large_paste];
        size_t size = large ? sizeof large_paste : 2;
        if (large) {
            assert(poll(&(struct pollfd){fds[0], POLLIN, 0}, 1, 5000) == 1);
            /* Let the nonblocking writer return to dispatch before draining the pipe. */
            assert(wl_display_roundtrip(d) >= 0);
        }
        if (i < 0) {
            /* Leave the pipe full until the bridge has processed the blur. */
            xdg_toplevel_set_title(top, "blur");
            while (key) assert(wl_display_dispatch(d) >= 0);
            ssize_t n = read(fds[0], text, size);
            assert(n > 0 && !memcmp(text, large_paste, n));
            if (capacity > 0 && (size_t)capacity < size) assert((size_t)n < size);
            assert(!read(fds[0], text, 1));
            close(fds[0]);
            assert(!pipe(fds));
            wl_data_offer_receive(offer, mime, fds[1]);
            close(fds[1]);
            assert(wl_display_roundtrip(d) >= 0 && !read(fds[0], text, 1));
            close(fds[0]);
            xdg_toplevel_set_title(top, "refocus");
            while (!key) assert(wl_display_dispatch(d) >= 0);
            continue;
        }
        for (size_t off = 0; off < size;) {
            ssize_t n = read(fds[0], text, sizeof text);
            assert(n > 0 && (size_t)n <= size - off);
            assert(!memcmp(text, large_paste + off, n));
            off += n;
        }
        assert(!read(fds[0], text, 1));
        close(fds[0]);
    }
    if (!strcmp(mode, "software")) {
        const char *titles[] = {"wrong mime", "invalid utf8"};
        for (int i = 0; i < 2; ++i) {
            xdg_toplevel_set_title(top, titles[i]);
            while (key != (i != 0)) assert(wl_display_dispatch(d) >= 0);
            int fds[2];
            assert(!pipe(fds));
            wl_data_offer_receive(offer, mime, fds[1]);
            close(fds[1]);
            assert(wl_display_flush(d) >= 0);
            char byte;
            assert(poll(&(struct pollfd){fds[0], POLLIN, 0}, 1, 5000) == 1 && !read(fds[0], &byte, 1));
            close(fds[0]);
        }
    }
    send_selection(d, device);
    xdg_toplevel_set_title(top, "copied");
    while (key) assert(wl_display_dispatch(d) >= 0);
    if (!strcmp(mode, "shm")) {
        struct wl_data_source *image = keep(wl_data_device_manager_create_data_source(manager));
        LISTEN(image, wl_data_source);
        wl_data_source_offer(image, "image/png");
        struct wl_data_source *replacements[] = {NULL, image};
        for (int i = 0; i < 2; i++) {
            hold_copy = true;
            send_selection(d, device);
            assert(held_fd >= 0 && entered);
            assert(write(held_fd, "stale", 5) == 5);
            wl_data_device_set_selection(device, replacements[i], 1);
            assert(wl_display_roundtrip(d) >= 0);
            expect_cancelled_copy();
        }

        hold_copy = true;
        send_selection(d, device);
        assert(held_fd >= 0 && entered);
        surface = keep(wl_compositor_create_surface(compositor));
        struct xdg_surface *second = keep(xdg_wm_base_get_xdg_surface(wm, surface));
        LISTEN(second, xdg_surface);
        LISTEN(keep(xdg_surface_get_toplevel(second)), xdg_toplevel);
        wl_surface_commit(surface);
        assert(wl_display_roundtrip(d) >= 0);
        struct pollfd pending = {held_fd, POLLOUT, 0};
        assert(poll(&pending, 1, 0) == 1 && pending.revents == POLLOUT);
        entered = false;
        wl_surface_attach(surface, green, 0, 0);
        wl_surface_commit(surface);
        assert(wl_display_roundtrip(d) >= 0 && entered);
        expect_cancelled_copy();
    }
    unsigned before = popup_configures;
    if (!strcmp(mode, "immed")) expected = " left-up leave frame";
    wl_surface_attach(popup, NULL, 0, 0);
    wl_surface_commit(popup);
    assert(wl_display_roundtrip(d) >= 0 && popup_configures == before);
    assert(!expected || !*expected);
    expected = NULL;
    wl_surface_commit(popup);
    assert(wl_display_roundtrip(d) >= 0 && popup_configures == before + 1);
    if (!strcmp(mode, "direct")) check_depth(d, true, false);
    if (!strcmp(mode, "immed")) check_depth(d, false, false);
    if (!strcmp(mode, "hidden-shm")) check_depth(d, false, true);
    if (!strcmp(mode, "software") || !strcmp(mode, "invert")) {
        struct wl_buffer *wide = keep(wl_shm_pool_create_buffer(pool, 0, 1024, 1, 4096, WL_SHM_FORMAT_XRGB8888));
        if (!strcmp(mode, "invert")) {
            commit_frame(d, surface);
            xdg_toplevel_set_title(top, "crop");
            wl_proxy_marshal(viewport, 2, 1024, 1);
            for (int i = 0; i < 6; i++) {
                if (i < 2) wl_proxy_marshal(viewport, 1, 256 - i, 0, 1, wl_fixed_from_int(1));
                else if (i == 2) wl_proxy_marshal(viewport, 1, 255, 0, 3, wl_fixed_from_int(1));
                else if (i == 3) pixels[1] = 0x000000ff;
                else if (i == 4) wl_proxy_marshal(viewport, 1, 255, 0, 5, wl_fixed_from_int(1));
                else pixels[0] = 0x00ff0000;
                if (i != 1) { /* Pan using only the viewport on the second commit. */
                    wl_surface_attach(popup, wide, 0, 0);
                    if (i == 3) wl_surface_damage_buffer(popup, 1, 0, 1, 1);
                    else wl_surface_damage_buffer(popup, 0, 0, i == 5 ? 1 : 2, 1);
                }
                commit_frame(d, popup);
            }
            struct wl_buffer *grid = keep(wl_shm_pool_create_buffer(pool, 0, 3, 2, 12, WL_SHM_FORMAT_XRGB8888));
            for (int i = 0; i < 6; i++) pixels[i] = i + 1;
            wl_proxy_marshal(viewport, 2, -1, -1);
            wl_proxy_marshal(viewport, 1, -256, -256, -256, -256);
            wl_surface_attach(popup, grid, 0, 0);
            wl_surface_damage_buffer(popup, 0, 0, 3, 2);
            for (int i = 0; i <= 10; i++) {
                if (i == 9) wl_proxy_marshal(viewport, 1, 0, 0, wl_fixed_from_int(2), wl_fixed_from_int(3));
                if (i == 10) {
                    pixels[0] = 9;
                    wl_surface_attach(popup, grid, 0, 0);
                    wl_surface_damage_buffer(popup, 0, 0, 1, 1);
                } else wl_surface_set_buffer_transform(popup, orientations[i]);
                commit_frame(d, popup);
            }
            wl_surface_set_buffer_transform(popup, WL_OUTPUT_TRANSFORM_NORMAL);

            /* Only the last two columns of the maximum-width viewport are visible. */
            struct wl_proxy *edge = keep(
                wl_proxy_marshal_constructor(viewporter, 1, &wp_viewport_interface, NULL, sub));
            wl_subsurface_set_position(role, -32765, 5);
            wl_proxy_marshal(edge, 2, 32767, 1);
            wl_surface_attach(sub, grid, 0, 0);
            for (int i = 0; i < 2; i++) {
                if (i) wl_proxy_marshal(edge, 1, 0, 0, 1, 1); /* Zero fixed-point scale. */
                wl_surface_commit(sub);
                commit_frame(d, surface);
            }
        }
        wl_surface_attach(popup, wide, 0, 0);
        wl_proxy_marshal(viewport, 1, 0, 0, 1, 1); /* 1/256 pixel on each axis */
        wl_proxy_marshal(viewport, 2, 8192, 8192);
        wl_surface_damage_buffer(popup, 1, 0, 1023, 1);
        wl_surface_commit(popup);
        assert(wl_display_roundtrip(d) >= 0);
        wl_surface_damage_buffer(popup, 0, 0, 1024, 1);
        wl_surface_commit(popup);
        assert(wl_display_roundtrip(d) >= 0);

        bool bad_size = !strcmp(mode, "software");
        if (bad_size) wl_proxy_marshal(viewport, 2, -1, -1);
        else wl_proxy_marshal(viewport, 1, wl_fixed_from_int(1024), 0, half, half);
        wl_surface_commit(popup);
        assert(wl_display_roundtrip(d) < 0 && wl_display_get_error(d) == EPROTO);
        const struct wl_interface *iface;
        uint32_t error = wl_display_get_protocol_error(d, &iface, NULL);
        assert(iface == &wp_viewport_interface);
        assert(error == (bad_size ? WP_VIEWPORT_ERROR_BAD_SIZE : WP_VIEWPORT_ERROR_OUT_OF_BUFFER));
    }
done:
    while (proxy_count) wl_proxy_destroy(proxies[--proxy_count]);
    munmap(pixels, pool_size);
    wl_display_disconnect(d);
    return 0;
}

static void scroll(float dx, float dy, unsigned flags) {
    assert(!n2t_client_send_scroll(viewer, id, &(n2t_scroll_event){dx, dy, flags}));
}

static void expect_pixel(int x, int y, const char *rgba) {
    n2t_raster_tile tile = next_tile();
    assert(tile.x == x && tile.y == y && tile.w == 1 && tile.h == 1);
    assert(!memcmp(tile.pixels.data, rgba, 4));
    next_message(N2T_OP_FRAME_COMMIT, true);
}

static void ready_for_input(int fd) {
    char ch;
    assert(!n2t_client_flush(viewer, 1000));
    assert(read(fd, &ch, 1) == 1 && ch == 'R');
}

static void standalone_text(int fd) {
    ready_for_input(fd);
    assert(!n2t_client_send_focus(viewer, id, true));
    ready_for_input(fd);
    assert(!n2t_client_send_text(viewer, id, "a🙂A!"));
    ready_for_input(fd);
    uint8_t levels[N2T_LAYOUT_BYTES] = {'q', [4] = 'Q', [8] = '@', [12] = 0xac, [13] = 0x20};
    assert(!n2t_client_send_keymap(viewer, id, &(n2t_keymap){{levels, sizeof levels}}));
    assert(!n2t_client_send_text(viewer, id, "qQ@€"));
    ready_for_input(fd);
    n2t_pointer_event down = {4, 5, 1, N2T_POINTER_ACTION_PRESS, 0}, up = down;
    up.action = N2T_POINTER_ACTION_RELEASE;
    for (int i = 0; i < 2; i++) assert(!n2t_client_send_text(viewer, id, "á猫🙂"));
    assert(!n2t_client_send_pointer(viewer, id, &down));
    assert(!n2t_client_send_pointer(viewer, id, &up));
    ready_for_input(fd);
    char boundary[4004];
    snprintf(boundary, sizeof boundary, "%03999d🙂", 0);
    assert(!n2t_client_send_text(viewer, id, boundary));
    ready_for_input(fd);
    n2t_key_event press = {4, 0, N2T_KEY_ACTION_PRESS}, release = {4, 0, N2T_KEY_ACTION_RELEASE};
    assert(!n2t_client_send_key(viewer, id, &press));
    assert(!n2t_client_send_text(viewer, id, "q"));
    assert(!n2t_client_send_key(viewer, id, &(n2t_key_event){4, 0, N2T_KEY_ACTION_REPEAT}));
    assert(!n2t_client_send_text(viewer, id, "q"));
    assert(!n2t_client_send_text(viewer, id, "q"));
    assert(!n2t_client_send_key(viewer, id, &release));
    assert(!n2t_client_send_text(viewer, id, "q"));
    assert(!n2t_client_send_key(viewer, id, &press));
    assert(!n2t_client_send_key(viewer, id, &release));
    assert(!n2t_client_send_text(viewer, id, "q"));
    assert(!n2t_client_send_key(viewer, id, &(n2t_key_event){4, N2T_MODIFIER_SHIFT, N2T_KEY_ACTION_PRESS}));
    assert(!n2t_client_send_text(viewer, id, "q"));
    assert(!n2t_client_send_key(viewer, id, &release));
    assert(!n2t_client_send_key(viewer, id, &press));
    assert(!n2t_client_send_pointer(viewer, id, &down));
    assert(!n2t_client_send_pointer(viewer, id, &up));
    assert(!n2t_client_send_text(viewer, id, "q"));
    assert(!n2t_client_send_key(viewer, id, &release));
    assert(!n2t_client_send_key(viewer, id, &press));
    assert(!n2t_client_send_text(viewer, id, "qq"));
    assert(!n2t_client_send_key(viewer, id, &release));
    ready_for_input(fd);
    assert(!n2t_client_send_text(viewer, id, "first"));
    ready_for_input(fd);
    assert(!n2t_client_send_text(viewer, id, "q"));
    ready_for_input(fd);
    assert(!n2t_client_send_text(viewer, id, "second"));
    assert(!n2t_client_send_key(viewer, id, &press));
    assert(!n2t_client_send_focus(viewer, id, false));
    assert(!n2t_client_send_text(viewer, id, "q"));
    assert(!n2t_client_send_focus(viewer, id, true));
    assert(!n2t_client_send_text(viewer, id, "q"));
    ready_for_input(fd);
    assert(!n2t_client_send_text(viewer, id, "again"));
    assert(!n2t_client_send_key(viewer, id, &press));
    for (int i = 0; i < 2; i++) {
        ready_for_input(fd);
        assert(!n2t_client_send_text(viewer, id, "q"));
    }
    assert(!n2t_client_flush(viewer, 1000));
}

static void *serve(void *server) {
    assert(!n2t_server_run(server));
    return NULL;
}

static n2t_client *admit(n2t_server *server, n2t_grant grant) {
    n2t_transport *a, *b;
    assert(!n2t_transport_socketpair(&a, &b));
    assert(!n2t_server_admit(server, a, &grant));
    return n2t_client_from_transport(b);
}

static void managed_text(const char *self) {
    char dir[] = "/tmp/n2t-wl-XXXXXX", path[128];
    assert(mkdtemp(dir) && !setenv("XDG_RUNTIME_DIR", dir, 1));
    snprintf(path, sizeof path, "%s/n2t.sock", dir);
    n2t_server_config cfg;
    assert(!n2t_server_config_defaults(&cfg));
    n2t_server *server = n2t_server_create(&cfg);
    assert(server && !n2t_server_listen_unix(server, path));
    uint64_t render = N2T_CAP_DESKTOP_OUTPUT | N2T_CAP_DRAW_LIST | N2T_CAP_RASTER_TILE | N2T_CAP_COMPOSE;
    uint64_t manage = N2T_CAP_DESKTOP_LAYOUT | N2T_CAP_SESSION_LIST | N2T_CAP_SESSION_VIEW;
    n2t_client *output = admit(server, (n2t_grant){.view_id = 1, .role = N2T_CLIENT_ROLE_VIEWER,
                                                   .caps = render, .writer = true, .raw = true});
    n2t_client *controller = admit(server, (n2t_grant){
        .view_id = 2, .desktop_view_id = 1, .role = N2T_CLIENT_ROLE_PLUGIN,
        .caps = manage, .writer = true, .raw = true});
    int sync[2];
    assert(!pipe(sync));
    pid_t plugin = fork();
    assert(plugin >= 0);
    if (!plugin) {
        assert(!prctl(PR_SET_PDEATHSIG, SIGTERM));
        close(sync[0]);
        assert(dup2(sync[1], 1) == 1);
        close(sync[1]);
        execl(BIN_DIR "/n2t-wl", "n2t-wl", "--width", "64", "--height", "48",
              "--software", "--", self, "managed", NULL);
        _exit(1);
    }
    close(sync[1]);
    pthread_t thread;
    assert(!pthread_create(&thread, NULL, serve, server));
    assert(!n2t_client_handshake(output, N2T_CLIENT_ROLE_VIEWER, render, "output"));
    assert(!n2t_client_desktop_output_size(output, &(n2t_desktop_output_size){64, 48, 1}));
    uint8_t bytes[128] = {1};
    assert(!n2t_client_desktop_input(output, &(n2t_desktop_input){1, 1, N2T_OP_FOCUS_EVENT, {bytes, 1}}));
    viewer = output;
    next(N2T_OP_DESKTOP_SCENE);
    viewer = controller;
    assert(!n2t_client_handshake(viewer, N2T_CLIENT_ROLE_PLUGIN, manage, "manager"));
    ready_for_input(sync[0]);
    assert(!n2t_client_session_list_managed(viewer, &(n2t_session_list_managed){1}));
    n2t_bytes b = next(N2T_OP_SESSION_SNAPSHOT);
    n2t_session_snapshot list;
    n2t_managed_info row;
    assert(n2t_decode_session_snapshot(&list, b.data, b.len) > 0);
    assert(n2t_decode_managed_info(&row, list.sessions.data, list.sessions.len) > 0);
    assert(!n2t_client_session_attach_managed(viewer, &(n2t_session_attach_managed){
        2, row.session_id, row.launch_id, N2T_VIEW_MODE_WRITER}));
    n2t_desktop_event layout;
    do {
        b = next(N2T_OP_DESKTOP_EVENT);
        assert(n2t_decode_desktop_event(&layout, b.data, b.len) > 0);
    } while (!layout.sources.len || !layout.width);
    n2t_desktop_source src;
    assert(n2t_decode_desktop_source(&src, layout.sources.data, layout.sources.len) > 0);
    int n = n2t_encode_desktop_placement(bytes, sizeof bytes, &(n2t_desktop_placement){
        1, src.session_id, src.launch_id, src.surface_id, src.generation, 0, 0, 64, 48, 0, 0, 64, 48,
        N2T_VIEW_MODE_WRITER, 0, 0, 0});
    assert(n > 0 && !n2t_client_desktop_set_layout(viewer, &(n2t_desktop_set_layout){
        3, layout.revision, 1, 1, src.surface_id, src.generation, {bytes, n}}));
    next(N2T_OP_DESKTOP_RESULT);
    viewer = output;
    n2t_desktop_scene scene;
    do {
        b = next(N2T_OP_DESKTOP_SCENE);
        assert(n2t_decode_desktop_scene(&scene, b.data, b.len) > 0);
    } while (!scene.layers.len);
#define INPUT(op, type, ...) do { \
    n = n2t_encode_##type(bytes, sizeof bytes, &(n2t_##type){__VA_ARGS__}); \
    assert(n > 0 && !n2t_client_desktop_input(output, &(n2t_desktop_input){ \
        scene.revision, scene.input_epoch, N2T_OP_##op, {bytes, n}})); \
} while (0)
    ready_for_input(sync[0]);
    for (int i = 0; i < 2; i++) INPUT(TEXT_INPUT, text_input, {"á猫🙂", 9});
    INPUT(POINTER_EVENT, pointer_event, 4, 5, 1, N2T_POINTER_ACTION_PRESS, 0);
    INPUT(POINTER_EVENT, pointer_event, 4, 5, 1, N2T_POINTER_ACTION_RELEASE, 0);
    ready_for_input(sync[0]);
    INPUT(CLIPBOARD_SET, clipboard_set, {mime, sizeof mime - 1}, {(const uint8_t *)"paste🙂", 9});
    unsigned paste = N2T_MODIFIER_CTRL | N2T_MODIFIER_SHIFT;
    INPUT(KEY_EVENT, key_event, 0x19, paste, N2T_KEY_ACTION_PRESS);
    INPUT(TEXT_INPUT, text_input, {"paste🙂", 9});
    INPUT(TEXT_INPUT, text_input, {"paste🙂", 9});
    INPUT(TEXT_INPUT, text_input, {"end", 3});
    ready_for_input(sync[0]);
    INPUT(KEY_EVENT, key_event, 0x19, 0, N2T_KEY_ACTION_RELEASE);
    INPUT(KEY_EVENT, key_event, 0x19, paste, N2T_KEY_ACTION_PRESS);
    INPUT(TEXT_INPUT, text_input, {"other", 5});
    INPUT(TEXT_INPUT, text_input, {"end", 3});
    ready_for_input(sync[0]);
    INPUT(KEY_EVENT, key_event, 0x19, 0, N2T_KEY_ACTION_RELEASE);
    INPUT(KEY_EVENT, key_event, 0x19, paste, N2T_KEY_ACTION_PRESS);
    INPUT(KEY_EVENT, key_event, 0x19, 0, N2T_KEY_ACTION_RELEASE);
    INPUT(TEXT_INPUT, text_input, {"paste🙂", 9});
    ready_for_input(sync[0]);
    INPUT(TEXT_INPUT, text_input, {"a", 1});
#undef INPUT
    assert(!n2t_client_flush(output, 1000));
    close(sync[0]);
    int status;
    assert(waitpid(plugin, &status, 0) == plugin && status == 0);
    n2t_server_stop(server);
    assert(!pthread_join(thread, NULL));
    n2t_client_destroy(controller);
    n2t_client_destroy(output);
    n2t_server_destroy(server);
    assert(!rmdir(dir));
}

static void exercise(const char *self, const char *codec, const char *mode, const char *fps) {
    bool grow = !strcmp(mode, "grow");
    stall = grow || !strcmp(mode, "stall");
    bool small = !strcmp(mode, "small");
    const char *payload_limit = small ? (codec ? "64" : "30") : "32768";
    unsigned width = small ? 64 : grow ? 8192 : 1024;
    int height = small ? 48 : 512;
    char dir[] = "/tmp/n2t-wl-XXXXXX";
    assert(mkdtemp(dir) && !setenv("XDG_RUNTIME_DIR", dir, 1));
    char path[128];
    snprintf(path, sizeof path, "%s/n2t.sock", dir);
    pid_t server = fork();
    assert(server >= 0);
    if (!server) {
        /* A stopped server cannot act on SIGTERM if the test exits. */
        assert(!prctl(PR_SET_PDEATHSIG, stall ? SIGKILL : SIGTERM));
        if (small || stall || !strcmp(mode, "software"))
            execl(BIN_DIR "/n2t-server", "n2t-server", "--socket", path, "--max-payload-len", payload_limit, NULL);
        else execl(BIN_DIR "/n2t-server", "n2t-server", "--socket", path, NULL);
        _exit(1);
    }
    connect_viewer(path);
    assert(!n2t_client_handshake(viewer, N2T_CLIENT_ROLE_VIEWER, N2T_CAP_KEYMAP | N2T_CAP_RASTER_TILE | N2T_CAP_SCROLL_GESTURES, "wl-test"));
    if (small) assert(n2t_client_get_info(viewer)->max_payload_len == strtoul(payload_limit, NULL, 10));
    assert(!n2t_client_session_create(viewer, "test"));
    n2t_bytes b = next(N2T_OP_SESSION_CREATE);
    n2t_session_create session;
    assert(n2t_decode_session_create(&session, b.data, b.len) > 0);
    char sid[16];
    snprintf(sid, sizeof sid, "%u", session.session_id);
    int counter = memfd_create("readbacks", 0), sync[2];
    assert(counter >= 0 && !socketpair(AF_UNIX, SOCK_STREAM, 0, sync));
    pid_t plugin = fork();
    assert(plugin >= 0);
    if (!plugin) {
        prctl(PR_SET_PDEATHSIG, SIGTERM);
        probe(counter, BIN_DIR "/probe-wl.so");
        if (!strcmp(mode, "shm") || !strcmp(mode, "software") ||
            !strcmp(mode, "immed") || !strcmp(mode, "hidden-shm")) {
            int clock_fd = memfd_create("frame-clock", 0);
            assert(clock_fd >= 0);
            probe_fd("N2T_TEST_CLOCK", clock_fd);
        } else assert(!unsetenv("N2T_TEST_CLOCK"));
        close(sync[0]);
        assert(dup2(sync[1], 1) == 1);
        close(sync[1]);
        setenv("WAYLAND_DISPLAY", "host", 1);
        setenv("WAYLAND_SOCKET", "99", 1);
        assert(!setenv("N2T_BACKGROUND_FPS", fps, 1));
        if (stall)
            execl(BIN_DIR "/n2t-wl", "n2t-wl", "--session", sid, "--width", "1024", "--height", "512",
                  "--no-shm", "--compress", "raw", "--no-throttle", "--", self, mode, NULL);
        if (!strcmp(fps, "0"))
            execl(BIN_DIR "/n2t-wl", "n2t-wl", "--session", sid, "--width", "64", "--height", "48",
                  "--no-throttle", "--", self, mode, NULL);
        else if (codec)
            execl(BIN_DIR "/n2t-wl", "n2t-wl", "--session", sid, "--width", "64", "--height", "48",
                  "--no-shm", "--compress", codec, "--", self, mode, NULL);
        else
            execl(BIN_DIR "/n2t-wl", "n2t-wl", "--session", sid, "--width", "64", "--height", "48",
                  "--software", "--background-fps", "0", "--command", self, mode, NULL);
        _exit(1);
    }
    close(sync[1]);
    title("wl-test-title");
    n2t_raster_tile tile;
    int status;
    if (!strcmp(mode, "text")) {
        standalone_text(sync[0]);
        close(sync[0]);
        close(counter);
        goto done;
    }
    if (stall) {
        assert(!kill(server, SIGSTOP) && waitpid(server, &status, WUNTRACED) == server && WIFSTOPPED(status));
        assert(write(sync[0], "S", 1) == 1);
        char signal;
        int ready = poll(&(struct pollfd){sync[0], POLLIN, 0}, 1, 2000);
        if (grow) {
            assert(!n2t_client_send_resize(viewer, id, width, 512, 1));
            assert(!n2t_client_flush(viewer, 1000));
        }
        assert(!kill(server, SIGCONT));
        assert(ready == 1 && read(sync[0], &signal, 1) == 1 && signal == 'R');
    }
    if (stall || small) {
        for (int x = 0, y = 0; y < height;) {
            tile = next_tile();
            assert(tile.x == x && tile.y == y && tile.w && x + tile.w <= width);
            assert(tile.h && y + tile.h <= (unsigned)height && (tile.w == width || tile.h == 1));
            for (unsigned i = 0; i < tile.w * tile.h; i++) {
                unsigned pixel = y * width + x + i;
                const uint8_t rgba[] = {pixel >> 16, pixel >> 8, pixel, 255};
                assert(!memcmp(tile.pixels.data + 4 * i, rgba, 4));
            }
            x += tile.w;
            if ((unsigned)x == width) {
                x = 0;
                y += tile.h;
            }
        }
        next_message(N2T_OP_FRAME_COMMIT, true);
        if (stall && !grow) {
            do {
                tile = next_tile();
            } while (tile.y + tile.h < 512);
            assert(tile.x + tile.w == 1024 && tile.y + tile.h == 512 && tile.pixels.len >= 4);
            assert(!memcmp(tile.pixels.data + tile.pixels.len - 4, "\xff\0\0\xff", 4));
            next_message(N2T_OP_FRAME_COMMIT, true);
        }
        assert(!n2t_client_send_focus(viewer, id, true));
        assert(!n2t_client_send_key(viewer, id, &(n2t_key_event){4, 0, N2T_KEY_ACTION_PRESS}));
        assert(!n2t_client_flush(viewer, 1000));
        close(sync[0]);
        close(counter);
        goto done;
    }
    tile = next_tile();
    /* The server replays a full snapshot before it has an acknowledged base. */
    assert(!tile.x && !tile.y && tile.w == 64 && tile.h == 48);
    for (int y = 0; y < 48; y++)
        for (int x = 0; x < 64; x++) {
            const char *rgba = x >= 2 && x < 9 && y >= 3 && y < 12 ? "\x12\x34\x56\xff" : "\0\0\0\0";
            assert(!memcmp(tile.pixels.data + y * tile.stride + x * 4, rgba, 4));
        }
    next_message(N2T_OP_FRAME_COMMIT, true);
#ifdef XDG_TOPLEVEL_STATE_SUSPENDED_SINCE_VERSION
    if (!strcmp(mode, "immed") || !strcmp(mode, "hidden-shm")) {
        off_t before = captures(counter);
        char method;
        assert(before == 1 && pread(counter, &method, 1, 0) == 1);
        if (!strcmp(mode, "hidden-shm")) assert(method == 'W');
        else if (method != 'G') fprintf(stderr, "wl DMA-BUF suspension skipped (using SHM)\n");
        bool eager = method == 'W' && WAYLAND_VERSION_MAJOR == 1 && WAYLAND_VERSION_MINOR < 24;
        for (int i = 0; i < 2; i++) {
            assert(!n2t_client_surface_detach(viewer, id) && !n2t_client_flush(viewer, 1000));
            char signal;
            assert(read(sync[0], &signal, 1) == 1 && signal == 'H');
            if (eager) before += 3; /* Each commit must copy before wl_buffer_destroy. */
            assert(captures(counter) == before);
            int64_t start = milliseconds();
            assert(!n2t_client_surface_attach(viewer, id));
            next(N2T_OP_FRAME_COMMIT);
            tile = next_tile();
            assert(tile.w == 64 && tile.h == 48 && !tile.x && !tile.y);
            assert(!memcmp(tile.pixels.data, i ? "\xab\xcd\xee\xff" : "\xab\xcd\xef\xff", 4));
            next_message(N2T_OP_FRAME_COMMIT, true);
            if (!eager) before++;
            /* Keep the end-to-end deadline independent of the frozen producer clock. */
            assert(milliseconds() - start < 400);
            assert(captures(counter) == before);
        }
    }
#endif
    close(sync[0]);
    close(counter);
    if (!strcmp(mode, "software")) {
        /* Force a short pwrite at (2,3), then EFBIG on retry and any later SHM resize. */
        rlim_t limit = (3 * 64 + 2) * 4 + 1;
        assert(!prlimit(plugin, RLIMIT_FSIZE, &(struct rlimit){limit, limit}, NULL));
    }
    assert(!n2t_client_send_focus(viewer, id, true));
    if (!strcmp(mode, "shm")) {
        uint8_t levels[N2T_LAYOUT_BYTES] = {'q', [4] = 'Q', [8] = '@'};
        assert(!n2t_client_send_keymap(viewer, id, &(n2t_keymap){{levels, sizeof levels}}));
    }
    assert(!n2t_client_clipboard_set(viewer, id, mime,
           (n2t_bytes){large_paste, !strcmp(mode, "direct") ? sizeof large_paste : 2}));
    assert(!n2t_client_send_key(viewer, id, &(n2t_key_event){4, 0, N2T_KEY_ACTION_PRESS}));
    if (!strcmp(mode, "shm") || !strcmp(mode, "software")) {
        expect_pixel(2, 3, "\xff\x00\x00\xff");
        expect_pixel(2, 3, "\x00\xff\x00\xff");
        expect_pixel(2, 3, "\x40\x20\x10\x80");
        assert(!n2t_client_send_focus(viewer, id, false));
        assert(!n2t_client_send_key(viewer, id, &(n2t_key_event){4, 0, N2T_KEY_ACTION_RELEASE}));
        title("background");
        if (!strcmp(mode, "software")) {
            usleep(600000);
            assert(!n2t_client_send_focus(viewer, id, true));
        }
        expect_pixel(2, 3, "\x00\x00\xff\xff");
        if (!strcmp(mode, "shm")) assert(!n2t_client_send_focus(viewer, id, true));
        assert(!n2t_client_send_key(viewer, id, &(n2t_key_event){4, 0, N2T_KEY_ACTION_PRESS}));
        if (!strcmp(mode, "software")) {
            expect_pixel(0, 0, "\x12\x34\x56\xff");
            title("pending child");
            assert(!n2t_client_send_pointer(viewer, id, &(n2t_pointer_event){0, 0, 0, N2T_POINTER_ACTION_MOVE, 0}));
            expect_pixel(40, 30, "\x00\xff\xff\xff");
            title("mapped child");
            assert(!n2t_client_send_pointer(viewer, id, &(n2t_pointer_event){40, 30, 0, N2T_POINTER_ACTION_MOVE, 0}));
            expect_pixel(2, 3, "\x00\xff\x00\xff");
            const char *regions[] = {"first region", "empty region", "reset region"};
            for (int i = 0; i < 3; i++) {
                title(regions[i]);
                assert(!n2t_client_send_pointer(viewer, id,
                    &(n2t_pointer_event){2, 3, 0, N2T_POINTER_ACTION_MOVE, 0}));
                assert(!n2t_client_flush(viewer, 1000));
                if (!i) expect_pixel(2, 3, "\x80\x00\x00\xff");
            }
            expect_pixel(2, 3, "\x00\xff\xff\xff");
            /* The new green child is live, but its parent has not committed the move. */
            expect_pixel(2, 3, "\x80\x7f\x00\xff");
        }
    }
    expect_pixel(4, 5, "\x80\x7f\x00\xff");
    for (unsigned shift = 0; shift <= 1; ++shift) {
        n2t_key_event paste = {0x19, N2T_MODIFIER_CTRL | (shift ? N2T_MODIFIER_SHIFT : 0), N2T_KEY_ACTION_PRESS};
        assert(!n2t_client_send_key(viewer, id, &paste));
        paste.action = N2T_KEY_ACTION_RELEASE;
        paste.modifiers = 0;
        assert(!n2t_client_send_key(viewer, id, &paste));
    }
    assert(!n2t_client_send_resize(viewer, id, !strcmp(mode, "invert") ? 1028 : 96, 80, 1));
    assert(!n2t_client_send_pointer(viewer, id, &(n2t_pointer_event){4, 5, 1, N2T_POINTER_ACTION_PRESS, 0}));
    if (!strcmp(mode, "direct")) {
        title("drag");
        n2t_pointer_event events[] = {{0, 0, 0, N2T_POINTER_ACTION_LEAVE, 0},
                                      {8, 9, 0, N2T_POINTER_ACTION_MOVE, 0},
                                      {8, 9, 2, N2T_POINTER_ACTION_PRESS, 0},
                                      {70, 60, 3, N2T_POINTER_ACTION_PRESS, 0},
                                      {8, 9, 3, N2T_POINTER_ACTION_RELEASE, 0},
                                      {8, 9, 1, N2T_POINTER_ACTION_RELEASE, 0},
                                      {8, 9, 2, N2T_POINTER_ACTION_RELEASE, 0}};
        for (size_t i = 0; i < sizeof events / sizeof *events; i++)
            assert(!n2t_client_send_pointer(viewer, id, &events[i]));
        title("first writer");
        assert(!n2t_client_send_pointer(viewer, id, &(n2t_pointer_event){4, 5, 1, N2T_POINTER_ACTION_PRESS, 0}));
        title("second writer");
        n2t_client *other = n2t_client_connect_unix(path);
        assert(other && !n2t_client_handshake(other, N2T_CLIENT_ROLE_VIEWER, N2T_CAP_RASTER_TILE, "other"));
        assert(!n2t_client_session_attach(other, session.session_id, false));
        assert(!n2t_client_send_focus(other, id, true));
        assert(!n2t_client_send_pointer(other, id, &(n2t_pointer_event){8, 9, 0, N2T_POINTER_ACTION_MOVE, 0}));
        assert(!n2t_client_send_pointer(other, id, &(n2t_pointer_event){8, 9, 1, N2T_POINTER_ACTION_PRESS, 0}));
        assert(!n2t_client_flush(other, 1000));
        title("detach writer");
        assert(!n2t_client_send_pointer(viewer, id, &(n2t_pointer_event){4, 5, 1, N2T_POINTER_ACTION_RELEASE, 0}));
        assert(!n2t_client_flush(viewer, 1000));
        /* Leaving the boundary preserves the grab, detach must still release it. */
        assert(!n2t_client_send_pointer(other, id, &(n2t_pointer_event){.action = N2T_POINTER_ACTION_LEAVE}));
        assert(!n2t_client_surface_detach(other, id) && !n2t_client_flush(other, 1000));
        title("blur");
        n2t_client_destroy(other);
        assert(!n2t_client_send_focus(viewer, id, false));
        assert(!n2t_client_send_key(viewer, id, &(n2t_key_event){4, 0, N2T_KEY_ACTION_RELEASE}));
        title("refocus");
        assert(!n2t_client_send_focus(viewer, id, true));
        assert(!n2t_client_send_key(viewer, id, &(n2t_key_event){4, 0, N2T_KEY_ACTION_PRESS}));
    } else if (!strcmp(mode, "software")) {
        scroll(0, 1, 0);
        scroll(.5, 1, N2T_SCROLL_FINGER);
        scroll(0, 0, N2T_SCROLL_FINGER | N2T_SCROLL_STOP_X);
        scroll(0, 0, N2T_SCROLL_FINGER | N2T_SCROLL_STOP_Y);
        scroll(0, 0, N2T_MODIFIER_CTRL | N2T_SCROLL_PINCH_BEGIN);
        scroll(0, 1, N2T_MODIFIER_CTRL | N2T_SCROLL_PINCH_UPDATE);
        scroll(0, 1, N2T_MODIFIER_CTRL | N2T_SCROLL_PINCH_UPDATE);
        scroll(0, 0, N2T_MODIFIER_CTRL | N2T_SCROLL_PINCH_END);
        scroll(0, 0, N2T_MODIFIER_CTRL | N2T_SCROLL_PINCH_BEGIN);
        assert(!n2t_client_send_pointer(viewer, id, &(n2t_pointer_event){.action = N2T_POINTER_ACTION_LEAVE}));
    } else if (!strcmp(mode, "shm")) {
        scroll(.5, 0, N2T_SCROLL_FINGER);
        scroll(0, 0, N2T_SCROLL_FINGER | N2T_SCROLL_STOP_X);
        scroll(0, 0, N2T_MODIFIER_CTRL | N2T_SCROLL_PINCH_BEGIN);
        scroll(0, 1, N2T_MODIFIER_CTRL | N2T_SCROLL_PINCH_UPDATE);
        scroll(0, 0, N2T_MODIFIER_CTRL | N2T_SCROLL_PINCH_END);
    }
    if (!strcmp(mode, "software") || !strcmp(mode, "shm")) {
        assert(!n2t_client_send_pointer(viewer, id, &(n2t_pointer_event){4, 5, 1, N2T_POINTER_ACTION_RELEASE, 0}));
        assert(!n2t_client_send_pointer(viewer, id, &(n2t_pointer_event){.action = N2T_POINTER_ACTION_LEAVE}));
    }
    if (!strcmp(mode, "software")) {
        title("wrong mime");
        assert(!n2t_client_clipboard_set(viewer, id, "image/png", (n2t_bytes){large_paste, 2}));
        assert(!n2t_client_send_key(viewer, id, &(n2t_key_event){4, 0, N2T_KEY_ACTION_RELEASE}));
        title("invalid utf8");
        assert(!n2t_client_clipboard_set(viewer, id, mime, (n2t_bytes){(const uint8_t *)"\xed\xa0\x80", 3}));
        assert(!n2t_client_send_key(viewer, id, &(n2t_key_event){4, 0, N2T_KEY_ACTION_PRESS}));
    }
    title("copied");
    n2t_clipboard_data clip;
    for (int i = 0; i < 100; i++) {
        assert(!n2t_client_clipboard_get(viewer, id, mime));
        b = next(N2T_OP_CLIPBOARD_DATA);
        assert(n2t_decode_clipboard_data(&clip, b.data, b.len) > 0);
        if (clip.data.len == 3 && !memcmp(clip.data.data, "out", 3)) break;
        usleep(10000);
    }
    assert(clip.data.len == 3 && !memcmp(clip.data.data, "out", 3));
    assert(!n2t_client_send_key(viewer, id, &(n2t_key_event){4, 0, N2T_KEY_ACTION_RELEASE}));
    assert(!n2t_client_flush(viewer, 1000));
    if (!strcmp(mode, "invert")) {
        title("crop");
        const char *rgba[] = {"\x80\x00\x00\xff", "\x00\xff\x00\xff", "\x80\x00\x00\xff", "\x00\x00\xff\xff",
                              "\x00\xff\x00\xff", "\xff\x00\x00\xff"};
        for (int i = 0; i < 6; i++) {
            tile = next_tile();
            uint32_t width = i >= 4 ? 256 : 1024;
            assert(tile.x >= 0 && tile.y >= 0 && tile.x <= 4 && tile.y <= 5);
            assert(tile.w >= 4 - (unsigned)tile.x + width && tile.h > 5 - (unsigned)tile.y);
            const uint8_t *row = tile.pixels.data + (5 - tile.y) * tile.stride + (4 - tile.x) * 4;
            for (uint32_t x = 0; x < width; x++)
                assert(!memcmp(row + x * 4, rgba[i], 4));
            next_message(N2T_OP_FRAME_COMMIT, true);
        }
        const char *grid[] = {"123456", "415263", "654321", "362514", "321654", "142536", "456123", "635241"};
        for (int i = 0; i < 10; i++) {
            tile = next_tile();
            int transform = orientations[i];
            unsigned w = transform % 2 ? 2 : 3;
            assert(tile.x == 4 && tile.y == 5 && tile.w >= w && tile.h >= 6 / w);
            if (i && (orientations[i - 1] % 2 == transform % 2))
                assert(tile.w == w && tile.h == 6 / w);
            for (unsigned j = 0; j < 6; j++) {
                const uint8_t rgba[] = {0, 0, grid[transform][j] - '0', 255};
                assert(!memcmp(tile.pixels.data + j / w * tile.stride + j % w * 4, rgba, 4));
            }
            next_message(N2T_OP_FRAME_COMMIT, true);
        }
        expect_pixel(5, 5, "\0\0\x09\xff");

        for (int i = 0; i < 2; i++) {
            tile = next_tile();
            assert(tile.x == 0 && tile.y == 5 && tile.w >= 2);
            const uint8_t rgba[] = {0, 0, i ? 9 : 3, 255};
            assert(!memcmp(tile.pixels.data, rgba, 4));
            assert(!memcmp(tile.pixels.data + 4, rgba, 4));
            next_message(N2T_OP_FRAME_COMMIT, true);
        }
    }
done:
    assert(waitpid(plugin, &status, 0) == plugin && status == 0);
    n2t_client_destroy(viewer);
    assert(!kill(server, SIGTERM) && waitpid(server, &status, 0) == server);
    assert(waitpid(-1, NULL, WNOHANG) == -1 && errno == ECHILD);
    assert(!rmdir(dir));
}

int main(int argc, char **argv) {
    alarm(30);
    memset(large_paste, 'x', sizeof large_paste);
    memcpy(large_paste, "in", 2);
    large_paste[4096] = 'a';
    large_paste[8192] = 'b';
    large_paste[65536] = 'c';
    if (argc == 2) return app(argv[1]);
    test_pointer_source();
    n2t_clipboard_data reply = {{"text/plain", 10}, {large_paste, 2}};
    assert(!n2t_paste_matches(reply, mime));
    reply.mime = (n2t_string){mime, sizeof mime - 1};
    assert(n2t_paste_matches(reply, mime));
    reply.data = (n2t_bytes){(const uint8_t *)"\xf4\x90\x80\x80", 4};
    assert(!n2t_paste_matches(reply, mime));
#ifdef N2T_WL_HAVE_DMABUF
    test_plane_size();
#endif
    assert(!prctl(PR_SET_CHILD_SUBREAPER, 1));
    assert(!setenv("XKB_DEFAULT_LAYOUT", "us", 1) && !unsetenv("XKB_DEFAULT_VARIANT"));
    exercise(argv[0], NULL, "text", "off");
    managed_text(argv[0]);
    exercise(argv[0], "raw", "small", "off");
    exercise(argv[0], NULL, "small", "0"); /* Negotiate SHM below the attach size. */
    exercise(argv[0], "raw", "stall", "off");
    exercise(argv[0], "raw", "grow", "off");
    exercise(argv[0], "raw", "immed", "2");
    exercise(argv[0], NULL, "direct", "0"); /* DMA-BUF to SHM, then an overlapping child. */
    exercise(argv[0], "lz4", "invert", "2");
    exercise(argv[0], "raw", "hidden-shm", "2");
    exercise(argv[0], "zstd", "shm", "1");
    exercise(argv[0], "raw", "shm", "off");
    exercise(argv[0], NULL, "shm", "0"); /* --no-throttle wins. */
    exercise(argv[0], NULL, "software", "false"); /* --background-fps 0 wins. */
    puts("wl ok");
}
