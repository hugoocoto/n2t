// Adapted from native/gpu-marker.c. Build twice, as the game and the GUI probe.
#define _GNU_SOURCE
#include "game-scene.h"

#ifndef N2T_BENCH_SECONDS
#define N2T_BENCH_SECONDS 5
#endif
#define INPUT_INTERVAL ((Uint64)N2T_BENCH_SECONDS * SDL_NS_PER_SECOND / 20)

#ifndef PROBE
static void record(FILE *trace, const char *event, unsigned tick, unsigned marker)
{
    if (trace && fprintf(trace, "%s %u %u %llu\n", event, tick, marker,
                         (unsigned long long)SDL_GetTicksNS()) < 0) {
        perror("game trace");
        exit(1);
    }
}

int main(void)
{
    check(SDL_Init(SDL_INIT_VIDEO));
    SDL_Window *window = SDL_CreateWindow("Pan", W, H, SDL_WINDOW_BORDERLESS);
    check(window != NULL);
    SDL_Surface *screen = SDL_GetWindowSurface(window);
    check(screen && screen->w == W && screen->h == H);
    SDL_Surface *map = game_map(screen->format);
    FILE *trace = NULL;
    const char *path = getenv("N2T_BENCH_GAME_TRACE");
    if (path) {
        trace = fopen(path, "wx");
        if (!trace) {
            perror(path);
            return 1;
        }
        setlinebuf(trace);
    }
#ifdef PRODUCTION
    Uint64 freeze = 0;
#endif
#if defined(PRODUCTION) && N2T_BENCH_SECONDS == 60
    const char *stages = getenv("N2T_VIDEO_STAGES");
    const bool timing = trace && stages && SDL_strcmp(stages, "1") == 0;
#else
    const bool timing = false;
#endif
    unsigned input = 0;
    Uint64 start = SDL_GetTicksNS();
    for (unsigned id = 1; id <= 65535; ++id) {
        Uint64 now = SDL_GetTicksNS();
        Uint64 due = start + (id - 1ULL) * SDL_NS_PER_SECOND / 60;
        if (now < due) SDL_DelayNS(due - now);
        Uint64 wake = timing ? SDL_GetTicksNS() : 0;
        SDL_Event e;
        while (SDL_PollEvent(&e)) {
            if (e.type == SDL_EVENT_QUIT) return 0;
            if (e.type == SDL_EVENT_KEY_DOWN && e.key.scancode >= SDL_SCANCODE_A &&
                e.key.scancode <= SDL_SCANCODE_T) {
                input = e.key.scancode - SDL_SCANCODE_A + 1;
#ifdef PRODUCTION
                check(SDL_GetKeyboardFocus() == window && e.key.windowID == SDL_GetWindowID(window));
                // Leave time for the last ACK and idle repair before viewer shutdown.
                if (input == 20) freeze = SDL_GetTicksNS() + INPUT_INTERVAL + 100000000;
#endif
                record(trace, "key", id, input);
            }
        }
#ifdef PRODUCTION
        if (freeze && SDL_GetTicksNS() >= freeze) continue;
#endif
        Uint64 events = timing ? SDL_GetTicksNS() : 0;
        game_pan(map, screen, id);
#ifdef PRODUCTION
        game_stamp(screen, id, input);
#else
        for (int i = 0; i < 2; ++i) {
            SDL_Rect patch = {W / 2 - 24, (1 + 2 * i) * H / 4 - 24, 48, 48};
            unsigned mask = i ? 255 : 0;
            check(SDL_FillSurfaceRect(screen, &patch, SDL_MapSurfaceRGB(screen,
                  input ^ mask, (id >> 8) ^ mask, (id & 255) ^ mask)));
        }
#endif
        Uint64 drawn = timing ? SDL_GetTicksNS() : 0;
        check(SDL_UpdateWindowSurface(window));
        if (timing) {
            Uint64 done = SDL_GetTicksNS();
            if (fprintf(trace, "surface %u %u %llu %llu %llu %llu %llu\n", id, input,
                        (unsigned long long)done, (unsigned long long)due,
                        (unsigned long long)wake, (unsigned long long)events,
                        (unsigned long long)drawn) < 0) {
                perror("game trace");
                return 1;
            }
        } else {
            record(trace, "surface", id, input);
        }
        // Drop missed ticks instead of producing catch-up bursts.
        id = SDL_max(id, (SDL_GetTicksNS() - start) * 60 / SDL_NS_PER_SECOND);
    }
    return 1;
}
#else
#include <dlfcn.h>
#include <stdatomic.h>
#include <sys/uio.h>
#include <time.h>

static _Atomic unsigned long long down, up;
static SDL_WindowID window_id;

// SSH uses stream_read and pipe_write in libn2t/n2t_transport.c.
ssize_t readv(int fd, const struct iovec *iov, int count)
{
    typeof(&readv) next = dlsym(RTLD_NEXT, "readv");
    ssize_t n = next(fd, iov, count);
    if (n > 0) down += n;
    return n;
}

ssize_t writev(int fd, const struct iovec *iov, int count)
{
    typeof(&writev) next = dlsym(RTLD_NEXT, "writev");
    ssize_t n = next(fd, iov, count);
    if (n > 0) up += n;
    return n;
}

static int inject(void *unused)
{
    (void)unused;
    SDL_Event e;
    SDL_zero(e);
    e.window.windowID = window_id;
    e.type = SDL_EVENT_WINDOW_FOCUS_GAINED;
    check(SDL_PushEvent(&e));
    Uint64 due = SDL_GetTicksNS() + SDL_NS_PER_SECOND;
    for (int i = 0; i <= 24; ++i) {
        Uint64 now;
        while ((now = SDL_GetTicksNS()) < due) SDL_DelayNS(due - now);
        if (i == 0 || i == 20) {
#ifdef PRODUCTION
            struct timespec ts;
            check(clock_gettime(CLOCK_MONOTONIC, &ts) == 0);
            unsigned long long mono = ts.tv_sec * 1000000000ULL + ts.tv_nsec;
            printf("bytes %llu %llu %llu %llu\n", (unsigned long long)now, down, up, mono);
#else
            printf("bytes %llu %llu %llu\n", (unsigned long long)now, down, up);
#endif
        }
        if (i < 20) {
            SDL_zero(e);
            e.key.windowID = window_id;
            e.type = SDL_EVENT_KEY_DOWN;
            e.key.scancode = SDL_SCANCODE_A + i;
            e.key.key = SDLK_A + i;
            e.key.down = true;
            now = SDL_GetTicksNS();
            check(SDL_PushEvent(&e));
            printf("key %llu %d %llu\n", (unsigned long long)now, i + 1, (unsigned long long)due);
            e.type = SDL_EVENT_KEY_UP;
            e.key.down = false;
            check(SDL_PushEvent(&e));
        }
        due += i < 20 ? INPUT_INTERVAL : 250000000;
    }
    SDL_zero(e);
    e.type = SDL_EVENT_QUIT;
    check(SDL_PushEvent(&e));
    return 0;
}

bool SDL_RenderPresent(SDL_Renderer *renderer)
{
    typeof(&SDL_RenderPresent) next = dlsym(RTLD_NEXT, "SDL_RenderPresent");
    int w, h;
    static int previous, last_input;
#ifdef PRODUCTION
    check(next && SDL_GetRenderOutputSize(renderer, &w, &h) && w == W && h == H + 4);
    SDL_Rect rect = {0, h - H, GAME_BITS * GAME_BLOCK, 2 * GAME_BLOCK};
    SDL_Surface *s = SDL_RenderReadPixels(renderer, &rect);
    check(s != NULL);
    unsigned code = game_read(s, 0);
    SDL_DestroySurface(s);
    if (N2T_BENCH_SECONDS == 60 && !next(renderer)) return false;
    int id = code & 65535, input = code >> 16;
    if (!code) {
#else
    check(next && SDL_GetRenderOutputSize(renderer, &w, &h) && w == W && h == H);
    Uint8 r[2], g[2], b[2], a;
    for (int i = 0; i < 2; ++i) {
        SDL_Rect rect = {W / 2, (1 + 2 * i) * H / 4, 1, 1};
        SDL_Surface *s = SDL_RenderReadPixels(renderer, &rect);
        check(s && SDL_ReadSurfacePixel(s, 0, 0, r + i, g + i, b + i, &a));
        SDL_DestroySurface(s);
    }
    int input = r[0];
    int id = g[0] * 256 + b[0];
    if (r[0] > 20 || r[0] + r[1] != 255 || g[0] + g[1] != 255 || b[0] + b[1] != 255 || !id) {
#endif
        check(!previous);
    } else if (previous == id) {
        check(input == last_input);
    } else {
        last_input = input;
        check(id > previous);
        printf("frame %llu %d %d\n", (unsigned long long)SDL_GetTicksNS(), id, input);
        fflush(stdout);
        if (!previous) {
            window_id = SDL_GetWindowID(SDL_GetRenderWindow(renderer));
            SDL_Thread *thread = SDL_CreateThread(inject, "game-keys", NULL);
            check(thread != NULL);
            SDL_DetachThread(thread);
        }
        previous = id;
    }
    return N2T_BENCH_SECONDS == 60 || next(renderer);
}
#endif
