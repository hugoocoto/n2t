#define _GNU_SOURCE
#include <SDL3/SDL.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#ifdef INTEGRITY
/* Map, edit the inset, then unmap. */
static const SDL_Rect patches[] = {{0, 0, 257, 301}, {249, 287, 7, 13}, {0, 0, 257, 301}};
#endif

#ifdef PROBE
#include <dlfcn.h>
#include <stdatomic.h>

#ifdef FAULTS
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <errno.h>
#include <string.h>
#include <sys/socket.h>

static EGLImageKHR create_image(EGLDisplay d, EGLContext ctx, EGLenum target,
                                EGLClientBuffer buffer, const EGLint *attrs)
{
    if (target == EGL_LINUX_DMA_BUF_EXT && !unlink("fail-import")) return EGL_NO_IMAGE_KHR;
    typeof(&eglGetProcAddress) next = dlsym(RTLD_NEXT, "eglGetProcAddress");
    PFNEGLCREATEIMAGEKHRPROC create = (PFNEGLCREATEIMAGEKHRPROC)next("eglCreateImageKHR");
    return create(d, ctx, target, buffer, attrs);
}

__eglMustCastToProperFunctionPointerType eglGetProcAddress(const char *name)
{
    typeof(&eglGetProcAddress) next = dlsym(RTLD_NEXT, "eglGetProcAddress");
    if (!strcmp(name, "eglCreateImageKHR"))
        return (__eglMustCastToProperFunctionPointerType)create_image;
    return next(name);
}

/* Distinguish a failed send from a silently lost acknowledgement. */
ssize_t send(int fd, const void *buf, size_t len, int flags)
{
    int type;
    socklen_t size = sizeof type;
    if (len == sizeof(Uint32) && flags == (MSG_DONTWAIT | MSG_NOSIGNAL) &&
        !getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &size) && type == SOCK_SEQPACKET) {
        if (!unlink("drop-release")) return len;
        if (!unlink("fail-release")) {
            errno = EPIPE;
            return -1;
        }
    }
    typeof(&send) next = dlsym(RTLD_NEXT, "send");
    return next(fd, buf, len, flags);
}
#endif

#define KEY_INTERVAL_NS 250000000ULL
static Uint64 first_deadline;
static SDL_WindowID playback_window;
static int initial_red;
static _Atomic Uint64 pending;

static void push_key(SDL_WindowID window, SDL_Keycode key, SDL_Scancode scan, bool focus)
{
    SDL_Event e;
    SDL_zero(e);
    e.key.windowID = window;
    if (focus) {
        e.type = SDL_EVENT_WINDOW_FOCUS_GAINED;
        if (!SDL_PushEvent(&e)) exit(1);
    }
    e.type = SDL_EVENT_KEY_DOWN;
    e.key.key = key;
    e.key.scancode = scan;
    e.key.down = true;
    pending = SDL_GetTicksNS();
    if (!SDL_PushEvent(&e)) exit(1);
    e.type = SDL_EVENT_KEY_UP;
    e.key.down = false;
    if (!SDL_PushEvent(&e)) exit(1);
}

static int SDLCALL playback_keys(void *unused)
{
    (void)unused;
    bool red = initial_red;
    Uint64 deadline = first_deadline;
    for (int i = 0; i <= 22; i++, deadline += KEY_INTERVAL_NS) {
        Uint64 now;
        while ((now = SDL_GetTicksNS()) < deadline) SDL_DelayNS(deadline - now);
        if (pending || now >= deadline + KEY_INTERVAL_NS) {
            fprintf(stderr, "Missed playback key deadline or response at interval %d\n", i);
            exit(1);
        }
        if (i == 22) break; /* Allow one interval for the last response. */
        red = !red;
        push_key(playback_window, red ? SDLK_R : SDLK_G,
                 red ? SDL_SCANCODE_R : SDL_SCANCODE_G, false);
    }
    return 0;
}

static void frame(SDL_Renderer *renderer, int red, int blue, bool video)
{
    static int sent, expected;
    Uint64 now = SDL_GetTicksNS();
    bool keys = getenv("N2T_BENCH_KEYS") != NULL;
    if (video && keys) {
        static int responses, previous_red;
        if (!first_deadline) {
            first_deadline = now + 3000000000ULL;
            initial_red = previous_red = red;
            playback_window = SDL_GetWindowID(SDL_GetRenderWindow(renderer));
            printf("schedule %llu %llu\n", (unsigned long long)first_deadline, KEY_INTERVAL_NS);
            SDL_Thread *thread = SDL_CreateThread(playback_keys, "playback-keys", NULL);
            if (!thread) exit(1);
            SDL_DetachThread(thread);
        } else if (red != previous_red) {
            Uint64 key = pending;
            if (!key || key > now || now >= first_deadline + (responses + 1) * KEY_INTERVAL_NS) {
                fprintf(stderr, "Ambiguous or late playback response %d\n", responses + 1);
                exit(1);
            }
            pending = 0;
            previous_red = red;
            responses++;
            printf("key %llu %llu\n", (unsigned long long)key, (unsigned long long)now);
        }
    } else if (!video && pending && red == expected) {
        printf("key %llu %llu\n", (unsigned long long)pending, (unsigned long long)now);
        pending = 0;
    }
    printf("frame %llu %d %d\n", (unsigned long long)now, blue, red);
    fflush(stdout);
#ifdef FAULTS
    if (!unlink("toggle")) keys = true;
#endif
    if (video || !keys || pending || sent == 26) return;
    expected = 255 - red;
    push_key(SDL_GetWindowID(SDL_GetRenderWindow(renderer)), SDLK_F4, SDL_SCANCODE_F4, !sent);
    sent++;
}

#ifdef INTEGRITY
#include <poll.h>

/* The server shuts down the writer's GPU socket when the spectator joins. */
int poll(struct pollfd *fds, nfds_t n, int timeout)
{
    typeof(&poll) next = dlsym(RTLD_NEXT, "poll");
    int rc = next(fds, n, timeout);
    if (rc > 0 && n == 1 && (fds->revents & POLLHUP) && !access("fail-read", F_OK)) {
        int type;
        socklen_t size = sizeof type;
        if (!getsockopt(fds->fd, SOL_SOCKET, SO_TYPE, &type, &size) && type == SOCK_SEQPACKET)
            fprintf(stderr, "GPU socket revoked\n");
    }
    return rc;
}

static bool uploaded, overlay, retry;
static unsigned patched;

bool SDL_UpdateTexture(SDL_Texture *texture, const SDL_Rect *rect, const void *pixels, int pitch)
{
    typeof(&SDL_UpdateTexture) next = dlsym(RTLD_NEXT, "SDL_UpdateTexture");
    if (texture->w == 1920 && texture->h == 1080) {
        if (!access("fail-read", F_OK)) {
            fprintf(stderr, "Raster arrived before failed read\n");
            exit(1);
        }
        bool partial = rect && (rect->w != 1920 || rect->h != 1080);
        if (partial) {
            if (patched >= SDL_arraysize(patches) || !SDL_RectsEqual(rect, &patches[patched])) {
                fprintf(stderr, "Unexpected upload %d,%d %dx%d\n", rect->x, rect->y, rect->w, rect->h);
                exit(1);
            }
            if (!unlink("fail-upload")) {
                retry = true;
                fprintf(stderr, "Rejected partial upload\n");
                return SDL_SetError("Injected raster upload failure");
            }
        }
        if (!next(texture, rect, pixels, pitch)) exit(1);
        if (partial || retry) patched++;
        retry = false;
        uploaded = true;
        return true;
    }
    return next(texture, rect, pixels, pitch);
}

static void check_paused(SDL_Renderer *renderer)
{
    FILE *f = fopen("expected", "r");
    if (!f) return;
    unsigned id, input;
    if (fscanf(f, "%u %u", &id, &input) != 2 || fclose(f) || !id || id > 32767) exit(1);
    int w, h;
    if (!SDL_GetRenderOutputSize(renderer, &w, &h)) exit(1);
    /* The read-only viewer has four extra rows of trusted chrome at the top. */
    SDL_Rect content = {0, h - 1080, 1920, 1080};
    SDL_Surface *raw = SDL_RenderReadPixels(renderer, overlay ? NULL : &content);
    SDL_Surface *s = raw ? SDL_ConvertSurface(raw, SDL_PIXELFORMAT_RGBA32) : NULL;
    SDL_DestroySurface(raw);
    if (!s || w != 1920 || (h != 1080 && h != 1084) || s->w != 1920 || s->h != 1080) {
        fprintf(stderr, "Cannot read full marker from %dx%d: %s\n", w, h, SDL_GetError());
        exit(1);
    }
    for (int y = 0; y < s->h; y++) {
        const Uint8 *p = (Uint8 *)s->pixels + y * s->pitch;
        for (int x = 0; x < s->w; x++, p += 4) {
            int band = y < 540 ? 0 : 255;
            int red = band ^ input, green = band ^ (id >> 8), blue = id & 255;
            if (patched == 2 && x >= 249 && x < 256 && y >= 287 && y < 300) {
                red = 42;
                green = 99;
                blue = 211;
            } else if ((patched == 1 || patched == 2) && x < 257 && y < 301) {
                red = x & 255;
                green = y & 255;
                blue = 73;
            }
            if (p[0] != red || p[1] != green || p[2] != blue || p[3] != 255) {
                fprintf(stderr, "Frame %u at (%d,%d): expected %d,%d,%d,255 got %d,%d,%d,%d\n",
                        id, x, y, red, green, blue, p[0], p[1], p[2], p[3]);
                exit(1);
            }
        }
    }
    SDL_DestroySurface(s);
    if (patched) fprintf(stderr, "Checked patch %u on frame %u\n", patched, id);
    else fprintf(stderr, "Checked full frame %u\n", id);
}

/* Read the content viewport just before the GUI overlays the writer's cursor. */
bool SDL_RenderLines(SDL_Renderer *renderer, const SDL_FPoint *points, int count)
{
    typeof(&SDL_RenderLines) next = dlsym(RTLD_NEXT, "SDL_RenderLines");
    if ((uploaded || retry) && !overlay) {
        overlay = true;
        check_paused(renderer);
    }
    return next(renderer, points, count);
}
#endif

/* Sample the rendered output before the offscreen backend can discard it. */
bool SDL_RenderPresent(SDL_Renderer *renderer)
{
    typeof(&SDL_RenderPresent) next = dlsym(RTLD_NEXT, "SDL_RenderPresent");
    int w, h;
    if (!next || !SDL_GetRenderOutputSize(renderer, &w, &h)) exit(1);
#ifdef INTEGRITY
    if ((uploaded || retry) && !overlay) check_paused(renderer);
    uploaded = overlay = false;
#endif
    Uint8 r[2], g[2], b[2], a;
    bool video = getenv("N2T_BENCH_PLAYBACK") != NULL;
    for (int i = 0; i < (video ? 1 : 2); i++) {
        SDL_Rect rect = {w / 2, video ? h / 2 : (i ? 3 * h / 4 : h / 4), 1, 1};
        SDL_Surface *s = SDL_RenderReadPixels(renderer, &rect);
        if (!s || !SDL_ReadSurfacePixel(s, 0, 0, r + i, g + i, b + i, &a)) exit(1);
#ifdef INTEGRITY
        /* The top green bit distinguishes the bands. The other seven extend blue. */
        if (i && g[0] < 128) {
            g[1] ^= g[0];
            g[0] = 0;
        }
#endif
        SDL_DestroySurface(s);
    }
    static int previous = -1;
    if (video && !((r[0] == 255 && !g[0]) || (g[0] == 255 && !r[0]))) return next(renderer);
    if (!video && (r[0] + r[1] != 255 || g[0] || g[1] != 255 || b[0] != b[1])) {
        if (previous >= 0) {
            fprintf(stderr, "Corrupt or flipped marker after frame %d\n", previous);
            exit(1);
        }
    } else if (previous != b[0]) {
        previous = b[0];
        frame(renderer, r[0], previous, video);
    }
    return next(renderer);
}
#else
#ifdef INTEGRITY
#include <sys/mman.h>
#include <wayland-client.h>

static struct wl_shm *shm;
static struct wl_compositor *compositor;
static struct wl_subcompositor *subs;

static void bind_global(void *data, struct wl_registry *registry, uint32_t name,
                        const char *interface, uint32_t version)
{
    (void)data;
    (void)version;
    if (!SDL_strcmp(interface, "wl_shm"))
        shm = wl_registry_bind(registry, name, &wl_shm_interface, 1);
    if (!SDL_strcmp(interface, "wl_compositor"))
        compositor = wl_registry_bind(registry, name, &wl_compositor_interface, 1);
    if (!SDL_strcmp(interface, "wl_subcompositor"))
        subs = wl_registry_bind(registry, name, &wl_subcompositor_interface, 1);
}

static void wait_patch(void)
{
    for (int i = 0; i < 600; i++) {
        if (!unlink("patch")) return;
        SDL_Delay(10);
    }
    exit(1);
}

/* SDL queues full damage on its own surface even while paused. */
static void partial_updates(SDL_Window *window)
{
    SDL_PropertiesID props = SDL_GetWindowProperties(window);
    struct wl_display *d = SDL_GetPointerProperty(props, SDL_PROP_WINDOW_WAYLAND_DISPLAY_POINTER, NULL);
    struct wl_surface *parent = SDL_GetPointerProperty(props, SDL_PROP_WINDOW_WAYLAND_SURFACE_POINTER, NULL);
    if (!d || !parent) exit(1);
    struct wl_registry *registry = wl_display_get_registry(d);
    static const struct wl_registry_listener listener = {.global = bind_global};
    wl_registry_add_listener(registry, &listener, NULL);
    if (wl_display_roundtrip(d) < 0 || !shm || !compositor || !subs) exit(1);
    wl_registry_destroy(registry);
    struct wl_surface *surface = wl_compositor_create_surface(compositor);
    struct wl_subsurface *sub = wl_subcompositor_get_subsurface(subs, surface, parent);
    wl_subsurface_set_desync(sub);

    enum { stride = 260, area = stride * 301, size = area * 4 };
    int fd = memfd_create("marker", MFD_CLOEXEC);
    if (fd < 0 || ftruncate(fd, 2 * size)) exit(1);
    Uint32 *pixels = mmap(NULL, 2 * size, PROT_WRITE, MAP_SHARED, fd, 0);
    if (pixels == MAP_FAILED) exit(1);
    struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, 2 * size);
    close(fd);
    if (!pool) exit(1);
    struct wl_buffer *buffers[2];
    for (int i = 0; i < 2; i++) {
        for (int y = 0; y < 301; y++)
            for (int x = 0; x < 257; x++)
                pixels[i * area + y * stride + x] = 0xff000049u | ((x & 255) << 16) | ((y & 255) << 8);
        buffers[i] = wl_shm_pool_create_buffer(pool, i * size, 257, 301, stride * 4, WL_SHM_FORMAT_XRGB8888);
        if (!buffers[i]) exit(1);
    }
    wl_shm_pool_destroy(pool);
    for (unsigned i = 0; i < SDL_arraysize(patches); i++) {
        SDL_Rect r = patches[i];
        /* Both viewers must finish before the script permits the next update. */
        if (i) wait_patch();
        if (i == 1) {
            for (int y = r.y; y < r.y + r.h; y++)
                for (int x = r.x; x < r.x + r.w; x++)
                    pixels[area + y * stride + x] = 0xff2a63d3u;
        }
        wl_surface_attach(surface, i == 2 ? NULL : buffers[i], 0, 0);
        if (i != 2) wl_surface_damage(surface, r.x, r.y, r.w, r.h);
        wl_surface_commit(surface);
        if (wl_display_roundtrip(d) < 0) exit(1);
    }
    munmap(pixels, 2 * size);
    wl_buffer_destroy(buffers[0]);
    wl_buffer_destroy(buffers[1]);
    wl_subsurface_destroy(sub);
    wl_surface_destroy(surface);
    wl_subcompositor_destroy(subs);
    wl_compositor_destroy(compositor);
    wl_shm_destroy(shm);
}
#endif

int main(void)
{
    SDL_Window *w;
    SDL_Renderer *r;
    if (!SDL_Init(SDL_INIT_VIDEO) ||
        !SDL_CreateWindowAndRenderer("marker", 1920, 1080, SDL_WINDOW_BORDERLESS, &w, &r)) {
        fprintf(stderr, "%s\n", SDL_GetError());
        return 1;
    }
    SDL_SetRenderVSync(r, 1);
    Uint8 frame = 0, red = 0, green = 0;
    for (;;) {
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            if (e.type == SDL_EVENT_QUIT) return 0;
            if (e.type == SDL_EVENT_KEY_DOWN && e.key.scancode == SDL_SCANCODE_F4) red = 255 - red;
        }
        if (!access("hold", F_OK)) {
#ifdef INTEGRITY
            if (!unlink("pause-request")) fprintf(stderr, "Paused marker %u %u\n", frame, red);
            if (!unlink("patch")) partial_updates(w);
#endif
            SDL_Delay(10);
            continue;
        }
        frame++;
#ifdef INTEGRITY
        if (!frame) green++; /* Distinguish stale images across blue-channel wrap. */
#endif
        SDL_FRect bottom = {0, 540, 1920, 540};
        if (!SDL_SetRenderDrawColor(r, red, green, frame, 255) || !SDL_RenderClear(r) ||
            !SDL_SetRenderDrawColor(r, 255 - red, 255 - green, frame, 255) || !SDL_RenderFillRect(r, &bottom) ||
            !SDL_RenderPresent(r)) return 1;
    }
}
#endif
