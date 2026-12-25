#define _GNU_SOURCE
#include "n2t_client.h"
#include "n2t_keymap.h"
#include "capture_probe.h"
#include "gestures-client.h"
#include "xdg-shell-client.h"
#include <assert.h>
#include <errno.h>
#include <poll.h>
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

#ifdef N2T_WL_HAVE_DMABUF
#include "linux-dmabuf-v1-client.h"
#include <fcntl.h>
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
static struct xdg_wm_base *wm;
static struct wl_seat *seat;
static struct zwp_pointer_gestures_v1 *gestures;
static const char *expected;
static unsigned updates;

static void expect_event(const char *event) {
    size_t n = strlen(event);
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
    else if (iface == &wl_keyboard_interface) {
        if (!strcmp(name, "keymap")) {
            char prefix[10];
            assert(a[0].u == WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1 && a[2].u > 100);
            assert(pread(a[1].h, prefix, 10, 0) == 10 && !memcmp(prefix, "xkb_keymap", 10));
            close(a[1].h);
            keymap++;
        } else if (!strcmp(name, "enter")) entered = (void *)a[1].o == surface;
        else if (!strcmp(name, "key") && a[2].u == 47) {
            if (a[3].u) {
                ++pastes;
                assert(selections == pastes);
            }
        } else if (!strcmp(name, "key")) key = entered && a[2].u == 30 && a[3].u == 1;
        else if (button && expected && !strcmp(name, "modifiers")) expect_event(a[1].u ? " ctrl" : " clear");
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
        if (button && expected) {
            if (!strcmp(name, "axis_source")) {
                assert(a[0].u == WL_POINTER_AXIS_SOURCE_FINGER);
                expect_event(" finger");
            } else if (!strcmp(name, "axis")) {
                assert(a[2].f == wl_fixed_from_int(a[1].u ? 5 : -10));
                expect_event(a[1].u ? " x" : " y");
            } else if (!strcmp(name, "axis_stop")) expect_event(a[1].u ? " stop-x" : " stop-y");
            else if (!strcmp(name, "frame")) expect_event(" frame");
            else if (!strcmp(name, "leave")) expect_event(" leave");
        }
        if (!strcmp(name, "motion")) motion = !a[1].f && !a[2].f;
        if (!strcmp(name, "enter")) assert((void *)a[1].o == popup);
        if (!strcmp(name, "button")) button = a[2].u == 0x110 && a[3].u == 1;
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
        if (oversized) {
            static const char bytes[32768 - 8 - (sizeof mime - 1) + 1];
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

static uint32_t repaint(struct wl_display *d, struct wl_buffer *buffer, uint32_t *pixels, uint32_t color) {
    uint32_t previous = frame_time;
    frame = false;
    pixels[3 * 64 + 2] = color;
    wl_surface_attach(surface, buffer, 0, 0);
    wl_surface_damage_buffer(surface, 2, 3, 1, 1);
    LISTEN(wl_surface_frame(surface), wl_callback);
    wl_surface_commit(surface);
    while (!frame) assert(wl_display_dispatch(d) >= 0);
    return frame_time - previous;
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

static int app(const char *mode) {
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
        expected = " frame y frame finger y x frame finger stop-x frame finger stop-y frame"
                   " begin update update end begin cancel leave frame";
    } else if (!strcmp(mode, "shm")) expected = " x ctrl y clear leave";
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
    for (int i = 0; i < 64 * 48; i++) pixels[i] = 0x00123456;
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
    if (!strcmp(mode, "small")) {
        for (int y = 0; y < 48; y++)
            for (int x = 0; x < 64; x++) pixels[y * stride + x] = y * 64 + x;
        wl_surface_attach(surface, buffer, 0, 0);
        wl_surface_damage_buffer(surface, 0, 0, 64, 48);
        wl_surface_commit(surface);
        while (!key) assert(wl_display_dispatch(d) >= 0);
        goto done;
    }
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
    wl_surface_attach(surface, first, 0, 0);
    wl_surface_damage_buffer(surface, 2, 3, 7, 9);
    LISTEN(wl_surface_frame(surface), wl_callback);
    wl_surface_commit(surface);
    if (version == 6) {
        while (!frame) assert(wl_display_dispatch(d) >= 0);
        for (int i = 0; i < 2; i++) {
            while (!suspended) assert(wl_display_dispatch(d) >= 0);
            frame = false;
            LISTEN(wl_surface_frame(surface), wl_callback);
            for (int j = 0; j < 3; j++) {
                struct wl_buffer *latest = buffer;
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
                wl_surface_attach(surface, latest, 0, 0);
                wl_surface_damage(surface, 0, 0, 1, 1);
                wl_surface_commit(surface);
                wl_buffer_destroy(latest);
            }
            assert(wl_display_roundtrip(d) >= 0 && !frame && suspended);
            assert(write(1, "H", 1) == 1);
            while (!frame) assert(wl_display_dispatch(d) >= 0);
        }
    }
    while (!(frame && key)) assert(wl_display_dispatch(d) >= 0);
    if (!strcmp(mode, "shm")) assert(keymap == 2);
    if (!strcmp(mode, "shm") || !strcmp(mode, "software")) {
        assert(repaint(d, buffer, pixels, 0xff0000) < 16);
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
        struct wl_surface *child = keep(wl_compositor_create_surface(compositor));
        struct wl_surface *leaf = keep(wl_compositor_create_surface(compositor));
        struct wl_subsurface *child_role = keep(wl_subcompositor_get_subsurface(subs, child, surface));
        wl_subsurface_set_position(child_role, 2, 3);
        wl_subsurface_set_desync(keep(wl_subcompositor_get_subsurface(subs, leaf, child)));
        pixels[0] = 0x00ff00;
        pixels[1] = 0x80800000;
        pixels[2] = 0x00ffff;
        wl_surface_attach(leaf, green, 0, 0);
        wl_surface_damage(leaf, 0, 0, 1, 1);
        wl_surface_commit(leaf);
        wl_surface_attach(child, keep(wl_shm_pool_create_buffer(pool, 8, 1, 1, 4, WL_SHM_FORMAT_XRGB8888)), 0, 0);
        wl_surface_damage(child, 0, 0, 1, 1);
        wl_surface_commit(child);
        frame = false;
        LISTEN(wl_surface_frame(surface), wl_callback);
        wl_surface_commit(surface);
        while (!frame) assert(wl_display_dispatch(d) >= 0);

        unsigned before = frame_count;
        wl_surface_attach(leaf, red, 0, 0);
        wl_surface_damage(leaf, 0, 0, 1, 1);
        LISTEN(wl_surface_frame(leaf), wl_callback);
        wl_surface_commit(leaf);
        assert(wl_display_roundtrip(d) >= 0 && frame_count == before);
        wl_subsurface_set_desync(child_role);
        while (frame_count == before) assert(wl_display_dispatch(d) >= 0);
        assert(wl_display_roundtrip(d) >= 0 && frame_count == before + 1);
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
    wl_surface_attach(surface, buffer, 0, 0);
    wl_surface_damage(surface, 4, 5, 1, 1);
    selections = 0;
    wl_surface_commit(surface);
    while (!(button && motion && resized && keymap && offer)) assert(wl_display_dispatch(d) >= 0);
    assert(pastes == 2);
    while (expected && *expected) assert(wl_display_dispatch(d) >= 0);
    expected = NULL;
    if (!strcmp(mode, "software")) {
        oversized = true;
        send_selection(d, device);
        /* Process the last bytes and EOF before checking the previous selection. */
        assert(wl_display_roundtrip(d) >= 0 && wl_display_roundtrip(d) >= 0);
    }
    int fds[2];
    assert(!pipe(fds));
    wl_data_offer_receive(offer, mime, fds[1]);
    close(fds[1]);
    assert(wl_display_flush(d) >= 0);
    char text[2];
    assert(read(fds[0], text, 2) == 2 && !memcmp(text, "in", 2));
    close(fds[0]);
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
    wl_surface_attach(popup, NULL, 0, 0);
    wl_surface_commit(popup);
    assert(wl_display_roundtrip(d) >= 0 && popup_configures == before);
    wl_surface_commit(popup);
    assert(wl_display_roundtrip(d) >= 0 && popup_configures == before + 1);
    if (!strcmp(mode, "software") || !strcmp(mode, "invert")) {
        struct wl_buffer *wide = keep(wl_shm_pool_create_buffer(pool, 0, 1024, 1, 4096, WL_SHM_FORMAT_XRGB8888));
        if (!strcmp(mode, "invert")) {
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
                frame = false;
                LISTEN(wl_surface_frame(popup), wl_callback);
                wl_surface_commit(popup);
                while (!frame) assert(wl_display_dispatch(d) >= 0);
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
                frame = false;
                LISTEN(wl_surface_frame(popup), wl_callback);
                wl_surface_commit(popup);
                while (!frame) assert(wl_display_dispatch(d) >= 0);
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
                frame = false;
                LISTEN(wl_surface_frame(surface), wl_callback);
                wl_surface_commit(surface);
                while (!frame) assert(wl_display_dispatch(d) >= 0);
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

static void scroll(float dx, float dy, unsigned flags) {
    assert(!n2t_client_send_scroll(viewer, id, &(n2t_scroll_event){dx, dy, flags}));
}

static void expect_pixel(const char *rgba) {
    n2t_bytes b = next(N2T_OP_RASTER_TILE);
    n2t_raster_tile tile;
    assert(n2t_decode_raster_tile(&tile, b.data, b.len) > 0);
    assert(tile.x == 2 && tile.y == 3 && tile.w == 1 && tile.h == 1);
    assert(!memcmp(tile.pixels.data, rgba, 4));
    next(N2T_OP_FRAME_COMMIT);
}

static void exercise(const char *self, const char *codec, const char *mode, const char *fps) {
    viewer = NULL;
    bool grow = !strcmp(mode, "grow");
    stall = grow || !strcmp(mode, "stall");
    bool small = !strcmp(mode, "small");
    unsigned width = small ? 64 : grow ? 8192 : 1024;
    int height = small ? 48 : 512;
    char dir[] = "/tmp/n2t-wl-XXXXXX";
    assert(mkdtemp(dir) && !setenv("XDG_RUNTIME_DIR", dir, 1));
    char path[128];
    snprintf(path, sizeof path, "%s/n2t.sock", dir);
    pid_t server = fork();
    assert(server >= 0);
    if (!server) {
        prctl(PR_SET_PDEATHSIG, SIGTERM);
        if (small || stall || !strcmp(mode, "software"))
            execl(BIN_DIR "/n2t-server", "n2t-server", "--socket", path, "--max-payload-len", small ? "64" : "32768", NULL);
        else execl(BIN_DIR "/n2t-server", "n2t-server", "--socket", path, NULL);
        _exit(1);
    }
    for (int i = 0; i < 500 && !viewer; i++) {
        usleep(10000);
        viewer = n2t_client_connect_unix(path);
    }
    assert(viewer && !n2t_client_handshake(viewer, N2T_CLIENT_ROLE_VIEWER, N2T_CAP_KEYMAP | N2T_CAP_RASTER_TILE | N2T_CAP_SCROLL_GESTURES, "wl-test"));
    if (small) assert(n2t_client_get_info(viewer)->max_payload_len == 64);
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
            b = next(N2T_OP_RASTER_TILE);
            assert(n2t_decode_raster_tile(&tile, b.data, b.len) > 0);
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
        next(N2T_OP_FRAME_COMMIT);
        if (stall && !grow) {
            do {
                b = next(N2T_OP_RASTER_TILE);
                assert(n2t_decode_raster_tile(&tile, b.data, b.len) > 0);
            } while (tile.y + tile.h < 512);
            assert(tile.x + tile.w == 1024 && !memcmp(tile.pixels.data + tile.pixels.len - 4, "\xff\0\0\xff", 4));
            next(N2T_OP_FRAME_COMMIT);
        }
        assert(!n2t_client_send_focus(viewer, id, true));
        assert(!n2t_client_send_key(viewer, id, &(n2t_key_event){4, 0, N2T_KEY_ACTION_PRESS}));
        assert(!n2t_client_flush(viewer, 1000));
        close(sync[0]);
        close(counter);
        goto done;
    }
    b = next(N2T_OP_RASTER_TILE);
    assert(n2t_decode_raster_tile(&tile, b.data, b.len) > 0);
    /* The server replays a full snapshot before it has an acknowledged base. */
    assert(tile.format == N2T_PIXEL_FORMAT_RGBA8 && tile.w == 64 && tile.h == 48);
    for (int y = 0; y < 48; y++)
        for (int x = 0; x < 64; x++) {
            const char *rgba = x >= 2 && x < 9 && y >= 3 && y < 12 ? "\x12\x34\x56\xff" : "\0\0\0\0";
            assert(!memcmp(tile.pixels.data + y * tile.stride + x * 4, rgba, 4));
        }
    next(N2T_OP_FRAME_COMMIT);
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
            if (!i) usleep(1100000);
            if (eager) before += 3; /* Each commit must copy before wl_buffer_destroy. */
            assert(captures(counter) == before);
            int64_t start = milliseconds();
            assert(!n2t_client_surface_attach(viewer, id));
            next(N2T_OP_FRAME_COMMIT);
            b = next(N2T_OP_RASTER_TILE);
            assert(n2t_decode_raster_tile(&tile, b.data, b.len) > 0);
            assert(tile.w == 64 && tile.h == 48 && !tile.x && !tile.y);
            assert(!memcmp(tile.pixels.data, i ? "\xab\xcd\xee\xff" : "\xab\xcd\xef\xff", 4));
            next(N2T_OP_FRAME_COMMIT);
            if (!eager) before++;
            assert(milliseconds() - start < 400 && captures(counter) == before);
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
    assert(!n2t_client_clipboard_set(viewer, id, mime, (n2t_bytes){(uint8_t *)"in", 2}));
    assert(!n2t_client_send_key(viewer, id, &(n2t_key_event){4, 0, N2T_KEY_ACTION_PRESS}));
    if (!strcmp(mode, "shm") || !strcmp(mode, "software")) {
        expect_pixel("\xff\x00\x00\xff");
        expect_pixel("\x00\xff\x00\xff");
        expect_pixel("\x40\x20\x10\x80");
        assert(!n2t_client_send_focus(viewer, id, false));
        assert(!n2t_client_send_key(viewer, id, &(n2t_key_event){4, 0, N2T_KEY_ACTION_RELEASE}));
        title("background");
        if (!strcmp(mode, "software")) {
            usleep(600000);
            assert(!n2t_client_send_focus(viewer, id, true));
        }
        expect_pixel("\x00\x00\xff\xff");
        if (!strcmp(mode, "shm")) assert(!n2t_client_send_focus(viewer, id, true));
        assert(!n2t_client_send_key(viewer, id, &(n2t_key_event){4, 0, N2T_KEY_ACTION_PRESS}));
        if (!strcmp(mode, "software")) {
            expect_pixel("\x00\xff\x00\xff");
            expect_pixel("\x80\x7f\x7f\xff");
        }
    }
    b = next(N2T_OP_RASTER_TILE);
    assert(n2t_decode_raster_tile(&tile, b.data, b.len) > 0);
    assert(tile.x == 4 && tile.y == 5 && tile.w == 1 && tile.h == 1);
    assert(!memcmp(tile.pixels.data, "\x80\x7f\x00\xff", 4));
    next(N2T_OP_FRAME_COMMIT);
    for (unsigned shift = 0; shift <= 1; ++shift) {
        n2t_key_event paste = {0x19, N2T_MODIFIER_CTRL | (shift ? N2T_MODIFIER_SHIFT : 0), N2T_KEY_ACTION_PRESS};
        assert(!n2t_client_send_key(viewer, id, &paste));
        paste.action = N2T_KEY_ACTION_RELEASE;
        paste.modifiers = 0;
        assert(!n2t_client_send_key(viewer, id, &paste));
    }
    assert(!n2t_client_send_resize(viewer, id, !strcmp(mode, "invert") ? 1028 : 96, 80, 1));
    assert(!n2t_client_send_pointer(viewer, id, &(n2t_pointer_event){4, 5, 1, N2T_POINTER_ACTION_PRESS, 0}));
    if (!strcmp(mode, "software")) {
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
        assert(!n2t_client_send_pointer(viewer, id, &(n2t_pointer_event){.action = N2T_POINTER_ACTION_LEAVE}));
    }
    title("copied");
    n2t_clipboard_data clip;
    for (int i = 0; i < 100; i++) {
        assert(!n2t_client_clipboard_get(viewer, id, mime));
        b = next(N2T_OP_CLIPBOARD_DATA);
        assert(n2t_decode_clipboard_data(&clip, b.data, b.len) > 0);
        if (clip.data.len == 3) break;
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
            b = next(N2T_OP_RASTER_TILE);
            assert(n2t_decode_raster_tile(&tile, b.data, b.len) > 0);
            uint32_t width = i >= 4 ? 256 : 1024;
            assert(tile.x <= 4 && tile.y <= 5 && tile.x + tile.w >= 4 + width && tile.y + tile.h > 5);
            const uint8_t *row = tile.pixels.data + (5 - tile.y) * tile.stride + (4 - tile.x) * 4;
            for (uint32_t x = 0; x < width; x++)
                assert(!memcmp(row + x * 4, rgba[i], 4));
        }
        const char *grid[] = {"123456", "415263", "654321", "362514", "321654", "142536", "456123", "635241"};
        for (int i = 0; i < 10; i++) {
            b = next(N2T_OP_RASTER_TILE);
            assert(n2t_decode_raster_tile(&tile, b.data, b.len) > 0);
            int transform = orientations[i];
            unsigned w = transform % 2 ? 2 : 3;
            assert(tile.x == 4 && tile.y == 5 && tile.w >= w && tile.h >= 6 / w);
            if (i && (orientations[i - 1] % 2 == transform % 2))
                assert(tile.w == w && tile.h == 6 / w);
            for (unsigned j = 0; j < 6; j++) {
                const uint8_t rgba[] = {0, 0, grid[transform][j] - '0', 255};
                assert(!memcmp(tile.pixels.data + j / w * tile.stride + j % w * 4, rgba, 4));
            }
            next(N2T_OP_FRAME_COMMIT);
        }
        b = next(N2T_OP_RASTER_TILE);
        assert(n2t_decode_raster_tile(&tile, b.data, b.len) > 0);
        assert(tile.x == 5 && tile.y == 5 && tile.w == 1 && tile.h == 1);
        assert(!memcmp(tile.pixels.data, "\0\0\x09\xff", 4));

        for (int i = 0; i < 2; i++) {
            b = next(N2T_OP_RASTER_TILE);
            assert(n2t_decode_raster_tile(&tile, b.data, b.len) > 0);
            assert(tile.x == 0 && tile.y == 5 && tile.w >= 2);
            const uint8_t rgba[] = {0, 0, i ? 9 : 3, 255};
            assert(!memcmp(tile.pixels.data, rgba, 4));
            assert(!memcmp(tile.pixels.data + 4, rgba, 4));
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
    if (argc == 2) return app(argv[1]);
#ifdef N2T_WL_HAVE_DMABUF
    test_plane_size();
#endif
    assert(!prctl(PR_SET_CHILD_SUBREAPER, 1));
    exercise(argv[0], "raw", "small", "off");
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
