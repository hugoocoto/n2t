#define _POSIX_C_SOURCE 200809L
#include "n2t_client.h"
#include "n2t_gui_render.h"
#define n2t_shm_attach n2t_shm_attach_function
#include "n2t_shm.h"
#undef n2t_shm_attach
#include <errno.h>
#include <inttypes.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

enum { COLS = 64, ROWS = 24, CW = 10, CH = 18, W = COLS * CW, H = ROWS * CH,
       STRIDE = W * 4, SIZE = STRIDE * H, DIRTY = 64, TIMEOUT = 30000 };
enum { CAPS = N2T_CAP_RASTER_TILE | N2T_CAP_DRAW_LIST };
static const uint32_t enter = 0x28, f5 = 0x3e;

typedef struct {
    n2t_header h;
    const uint8_t *p;
    size_t n;
} message;

typedef struct {
    uint8_t data[32];
    int len;
} cell;

typedef struct {
    SDL_Surface *surface;
    SDL_Renderer *sdl;
    n2t_gui_renderer *renderer;
    n2t_draw_builder list;
    cell cells[ROWS][COLS];
    n2t_draw_fill_rect cursor;
    n2t_draw_clear clear;
    bool has_cursor, has_clear;
} display;

static void require(bool ok, const char *why)
{
    if (!ok) {
        fprintf(stderr, "bench peer: %s\n", why);
        exit(1);
    }
}

static void check(int rc, const char *what)
{
    if (rc < 0) {
        fprintf(stderr, "bench peer: %s: %s\n", what, strerror(-rc));
        exit(1);
    }
}

#define CHECK(expr) check((expr), #expr)
#define DECODE(type, name, msg) \
    n2t_##type name; \
    require(n2t_decode_##type(&name, (msg).p, (msg).n) == (int)(msg).n, #type)

static uint64_t now_ns(void)
{
    struct timespec t;
    require(clock_gettime(CLOCK_MONOTONIC, &t) == 0, "monotonic clock");
    return (uint64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}

static message receive(n2t_client *c, uint64_t deadline)
{
    message m;
    int fd;
    uint64_t now = now_ns();
    require(now < deadline, "frame deadline exceeded");
    int rc = n2t_client_step(c, (int)((deadline - now + 999999) / 1000000));
    CHECK(rc);
    require(rc == 1, "timed out waiting for server");
    rc = n2t_client_poll_frame(c, &m.h, &m.p, &m.n, &fd);
    CHECK(rc);
    require(rc == 1 && fd < 0, "unexpected file descriptor or empty frame");
    if (m.h.opcode == N2T_OP_ERROR) {
        DECODE(error, e, m);
        fprintf(stderr, "server error %d for %s: %.*s\n", e.code,
                n2t_opcode_name(e.failed_opcode), (int)e.message.len, e.message.data);
        exit(1);
    }
    return m;
}

static uint64_t timeout(void)
{
    return now_ns() + (uint64_t)TIMEOUT * 1000000;
}

static message expect(n2t_client *c, uint16_t opcode)
{
    uint64_t deadline = timeout();
    message m;
    do {
        m = receive(c, deadline);
    } while (m.h.opcode != opcode);
    return m;
}

static n2t_client *connect_to(const char *uri, enum n2t_client_role role, uint64_t caps)
{
    n2t_client *c = n2t_client_connect_uri(uri, NULL);
    if (!c)
        CHECK(-errno);
    CHECK(n2t_client_handshake(c, role, caps, "bench"));
    require((n2t_client_get_info(c)->caps & caps) == caps, "missing negotiated capabilities");
    return c;
}

static uint32_t session(n2t_client *c, const char *name)
{
    CHECK(n2t_client_session_create(c, name));
    message m = expect(c, N2T_OP_SESSION_CREATE);
    DECODE(session_create, s, m);
    require(s.session_id != 0, "zero session");
    return s.session_id;
}

static uint32_t surface(n2t_client *c, uint32_t id)
{
    CHECK(n2t_client_session_attach(c, id, false));
    CHECK(n2t_client_surface_create(c, id, W, H, 1));
    message m = expect(c, N2T_OP_SURFACE_CREATE);
    DECODE(surface_create, s, m);
    require(s.surface_id != 0, "zero surface");
    return s.surface_id;
}

static void key(n2t_client *c, uint32_t id, uint32_t usage)
{
    CHECK(n2t_client_send_key(c, id, &(n2t_key_event){usage, 0, N2T_KEY_ACTION_PRESS}));
    CHECK(n2t_client_flush(c, TIMEOUT));
}

static void display_init(display *d, const char *font)
{
    d->surface = SDL_CreateSurface(W, H, SDL_PIXELFORMAT_RGBA32);
    require(d->surface != NULL, SDL_GetError());
    d->sdl = SDL_CreateSoftwareRenderer(d->surface);
    require(d->sdl != NULL, SDL_GetError());
    d->renderer = n2t_gui_renderer_create(d->sdl, font, 14, NULL);
    require(d->renderer != NULL, SDL_GetError());
    CHECK(n2t_draw_builder_init(&d->list));
}

static void display_free(display *d)
{
    n2t_draw_builder_free(&d->list);
    n2t_gui_renderer_destroy(d->renderer);
    SDL_DestroyRenderer(d->sdl);
    SDL_DestroySurface(d->surface);
}

/* Retain text deltas across commits. Rebuild the current grid for the same
 * software renderer on either side of the emulated link. */
static void apply_draw(display *d, message m)
{
    n2t_draw_iter it;
    n2t_draw_command cmd;
    CHECK(n2t_draw_iter_init(&it, m.p, m.n));
    int rc;
    while ((rc = n2t_draw_iter_next(&it, &cmd)) > 0) {
        switch (cmd.header.opcode) {
        case N2T_DRAW_CLEAR:
            memset(d->cells, 0, sizeof d->cells);
            d->clear = cmd.body.clear;
            d->has_clear = true;
            break;
        case N2T_DRAW_FILL_RECT:
            require(!d->has_cursor, "unexpected second cursor rectangle");
            d->cursor = cmd.body.fill_rect;
            d->has_cursor = true;
            break;
        case N2T_DRAW_CELL_GRID_DELTA: {
            n2t_draw_cell_grid_delta grid = cmd.body.cell_grid_delta;
            require(grid.x == 0 && grid.y == 0 && grid.cell_w == CW && grid.cell_h == CH,
                    "unexpected grid geometry");
            for (n2t_bytes data = grid.cells; data.len;) {
                n2t_cell value;
                int n = n2t_decode_cell(&value, data.data, data.len);
                require(n > 0 && value.row < ROWS && value.col < COLS &&
                        (size_t)n <= sizeof d->cells[0][0].data, "invalid fixture cell");
                cell *entry = &d->cells[value.row][value.col];
                memcpy(entry->data, data.data, (size_t)n);
                entry->len = n;
                data.data += n;
                data.len -= (uint32_t)n;
            }
            break;
        }
        default:
            require(false, "unexpected draw command in fixture");
        }
    }
    CHECK(rc);
}

static bool marker(const display *d, unsigned seq, bool terminal)
{
    char expected[8];
    snprintf(expected, sizeof expected, "B%05u", seq);
    /* The final terminal line ends with a newline and scrolls up one row. */
    unsigned y = terminal ? ROWS - 2 : 0;
    char actual[8] = {0};
    for (size_t x = 0; x < (terminal ? sizeof actual : 6); x++) {
        const cell *entry = &d->cells[y][x];
        n2t_cell value;
        if (entry->len && n2t_decode_cell(&value, entry->data, entry->len) > 0 &&
            value.grapheme.len == 1)
            actual[x] = value.grapheme.data[0];
    }
    return !memcmp(actual, expected, 6) && (!terminal || actual[7] == '3');
}

/* Check the retained grid independently of the marker and pixel hashes.
 * The editor owns its command line. The PTY ends on an empty line. */
static void check_text(const display *d, unsigned seq, bool terminal)
{
    for (unsigned y = 0; y < (terminal ? ROWS : ROWS - 1); y++) {
        char line[COLS + 1] = {0};
        if (!terminal) {
            if (y == 0)
                snprintf(line, sizeof line, "B%05u counter = %u", seq, seq);
            else
                snprintf(line, sizeof line, "local item_%03u = { enabled = true, count = %u }", y, y);
        } else if (y < ROWS - 1) {
            /* Job zero immediately follows boot log 031. */
            int job = 4 * ((int)seq + 1) - (ROWS - 1) + (int)y;
            if (job < 0)
                snprintf(line, sizeof line, "boot log %03d ready", 32 + job);
            else
                snprintf(line, sizeof line, "B%05d %d worker=%02d job=%06d completed",
                         job / 4, job % 4, job / 4 % 13, job);
        }
        size_t len = strlen(line);
        for (unsigned x = 0; x < COLS; x++) {
            const cell *entry = &d->cells[y][x];
            n2t_cell value = {0};
            if (entry->len)
                require(n2t_decode_cell(&value, entry->data, entry->len) > 0, "bad retained cell");
            char expected = x < len ? line[x] : ' ';
            if (value.grapheme.len > 1 ||
                (value.grapheme.len ? value.grapheme.data[0] : ' ') != expected) {
                fprintf(stderr, "bench peer: %s action %u text mismatch at row %u column %u\n",
                        terminal ? "terminal" : "nvim", seq, y, x);
                exit(1);
            }
        }
    }
}

static void render(display *d)
{
    uint8_t cells[ROWS * COLS * sizeof d->cells[0][0].data];
    uint32_t n = 0;
    for (unsigned y = 0; y < ROWS; y++)
        for (unsigned x = 0; x < COLS; x++) {
            cell *entry = &d->cells[y][x];
            memcpy(cells + n, entry->data, (size_t)entry->len);
            n += (uint32_t)entry->len;
        }
    n2t_draw_builder_reset(&d->list);
    if (d->has_clear)
        CHECK(n2t_draw_builder_clear(&d->list, &d->clear));
    n2t_draw_cell_grid_delta grid = {0, 0, CW, CH, {cells, n}};
    CHECK(n2t_draw_builder_cell_grid_delta(&d->list, &grid));
    if (d->has_cursor)
        CHECK(n2t_draw_builder_fill_rect(&d->list, &d->cursor));
    n2t_bytes payload;
    CHECK(n2t_draw_builder_finish(&d->list, &payload));
    CHECK(n2t_gui_renderer_apply_draw_list(d->renderer, 1, payload.data, payload.len));
    CHECK(n2t_gui_renderer_render_only(d->renderer, 1, W, H));
    require(SDL_FlushRenderer(d->sdl), SDL_GetError());
    require(d->surface->pitch == STRIDE, "unexpected RGBA pitch");
}

static void tile(n2t_client *c, uint32_t id, const uint8_t *rgba, unsigned x, unsigned y,
                 unsigned w, unsigned h, uint16_t flags)
{
    n2t_raster_tile t = {(int32_t)x, (int32_t)y, w, h, N2T_PIXEL_FORMAT_RGBA8,
                         w * 4, {rgba, w * h * 4}};
    CHECK(n2t_client_send_raster_tile(c, id, &t, flags));
}

static uint64_t frame(n2t_client *c, uint32_t *id, display *d, uint8_t *rgba,
                      unsigned seq, bool terminal, uint64_t *committed)
{
    uint64_t deadline = timeout();
    size_t copied = 0;
    uint64_t previous = *committed;
    bool drew = false;
    for (;;) {
        message m = receive(c, deadline);
        if (m.h.opcode == N2T_OP_SURFACE_CONFIGURE && !*id) {
            DECODE(surface_configure, geometry, m);
            require(geometry.width == W && geometry.height == H, "unexpected viewport");
            *id = m.h.target_id;
        }
        if (m.h.opcode == N2T_OP_DRAW_LIST) {
            require(d != NULL && *id == m.h.target_id, "unexpected draw list");
            if (!drew)
                d->has_cursor = false;
            drew = true;
            apply_draw(d, m);
        } else if (m.h.opcode == N2T_OP_RASTER_TILE) {
            require(rgba != NULL && *id == m.h.target_id, "unexpected raster tile");
            DECODE(raster_tile, t, m);
            require(!m.h.flags && t.format == N2T_PIXEL_FORMAT_RGBA8 &&
                    t.x >= 0 && t.x < W && t.y >= 0 && t.y < H &&
                    t.w > 0 && t.w <= W - (unsigned)t.x &&
                    t.h > 0 && t.h <= H - (unsigned)t.y &&
                    t.stride == t.w * 4 && t.pixels.len == t.h * t.stride,
                    "invalid raster replay tile");
            size_t offset = (size_t)t.y * STRIDE + (size_t)t.x * 4;
            if (!seq)
                require(offset == copied && (t.h == 1 || t.w == W),
                        "non-contiguous initial raster replay");
            if (t.w == W)
                memcpy(rgba + offset, t.pixels.data, t.pixels.len);
            else
                for (uint32_t row = 0; row < t.h; row++)
                    memcpy(rgba + offset + row * STRIDE,
                           t.pixels.data + row * t.stride, t.stride);
            copied += t.pixels.len;
        } else if (m.h.opcode == N2T_OP_FRAME_COMMIT) {
            DECODE(frame_commit, commit, m);
            require(*id == m.h.target_id && commit.sequence > previous, "invalid commit");
            previous = commit.sequence;
            bool complete = d ? marker(d, seq, terminal) : (seq ? copied > 0 : copied == SIZE);
            if (!d)
                require(complete && commit.sequence == (uint64_t)seq + 1, "bad raster frame");
            if (complete && d)
                render(d);
            uint64_t done = now_ns();
            CHECK(n2t_client_frame_ack(c, *id, commit.sequence, 4));
            CHECK(n2t_client_flush(c, TIMEOUT));
            if (complete) {
                *committed = commit.sequence;
                return done;
            }
            drew = false;
        }
    }
}

static uint64_t checksum(const uint8_t *data)
{
    uint64_t hash = UINT64_C(14695981039346656037);
    for (size_t i = 0; i < SIZE; i++) {
        hash ^= data[i];
        hash *= UINT64_C(1099511628211);
    }
    return hash;
}

static void viewer(const char *uri, bool text, bool terminal, const char *font)
{
    n2t_client *c = connect_to(uri, N2T_CLIENT_ROLE_VIEWER, CAPS);
    printf("session %u\n", session(c, "bench-viewer"));
    display *d = text ? calloc(1, sizeof *d) : NULL;
    uint8_t *rgba = text ? NULL : malloc(SIZE);
    require(text ? d != NULL : rgba != NULL, "viewer allocation");
    if (d)
        display_init(d, font);
    uint32_t id = 0;
    unsigned seq = 0;
    uint64_t committed = 0;
    uint64_t start = now_ns();
    for (;;) {
        uint64_t done = frame(c, &id, d, rgba, seq, terminal, &committed);
        if (d)
            check_text(d, seq, terminal);
        printf("frame %u %" PRIu64 " %016" PRIx64 " %" PRIu64 "\n", seq, done - start,
               checksum(d ? d->surface->pixels : rgba), committed);
        int command = getchar();
        if (command == EOF || command == 'q')
            break;
        require(command == '\n' && ++seq < 100000, "invalid action");
        start = now_ns();
        key(c, id, terminal ? enter : f5);
    }
    if (d) {
        display_free(d);
        free(d);
    }
    free(rgba);
    n2t_client_destroy(c);
}

static void framebuffer(const char *uri, uint32_t destination, bool terminal, const char *font)
{
    n2t_client *source = connect_to(uri, N2T_CLIENT_ROLE_VIEWER, CAPS);
    printf("session %u\n", session(source, "bench-source"));
    n2t_client *output = connect_to(uri, N2T_CLIENT_ROLE_PLUGIN, CAPS);
    uint32_t id = surface(output, destination), source_id = 0;
    display d = {0};
    display_init(&d, font);
    uint64_t committed = 0;
    for (unsigned seq = 0;; seq++) {
        if (seq) {
            message m = expect(output, N2T_OP_KEY_EVENT);
            require(m.h.target_id == id, "unexpected input surface");
            DECODE(key_event, k, m);
            key(source, source_id, k.hid_usage);
        }
        frame(source, &source_id, &d, NULL, seq, terminal, &committed);
        tile(output, id, d.surface->pixels, 0, 0, W, H, 0);
        CHECK(n2t_client_frame_commit(output, id, (uint64_t)seq + 1));
        CHECK(n2t_client_flush(output, TIMEOUT));
    }
}

static void paint(uint8_t *rgba, unsigned x, unsigned y, unsigned w, unsigned h, unsigned seq)
{
    for (unsigned j = y; j < y + h; j++)
        for (unsigned i = x; i < x + w; i++) {
            uint8_t *p = rgba + j * STRIDE + i * 4;
            /* A stationary patterned background and one changing 64x64 patch
             * per action. Both transport variants mutate identical pixels. */
            p[0] = (uint8_t)(i / 4 + seq * 11);
            p[1] = (uint8_t)(j / 4 + seq * 7);
            p[2] = (uint8_t)((i / 8) ^ (j / 8) ^ seq);
            p[3] = 255;
        }
}

typedef struct { unsigned x, y, w, h; } region;

static region paint_frame(uint8_t *rgba, unsigned seq)
{
    region r = {0, 0, W, H};
    if (seq)
        r = (region){((seq * 3) % (W / DIRTY)) * DIRTY,
                     ((seq * 5) % (H / DIRTY)) * DIRTY, DIRTY, DIRTY};
    paint(rgba, r.x, r.y, r.w, r.h, seq);
    return r;
}

static unsigned reference_count(const char *s)
{
    char *end;
    errno = 0;
    unsigned long count = strtoul(s, &end, 10);
    require(*s >= '0' && *s <= '9' && !errno && !*end && count < 100000,
            "invalid reference range");
    return (unsigned)count;
}

/* Generate the source images once, outside any measured process tree. */
static void raster_reference(unsigned warmup, unsigned actions)
{
    require(actions && actions < 100000 - warmup, "invalid reference range");
    uint8_t *rgba = malloc(SIZE);
    require(rgba != NULL, "reference allocation");
    for (unsigned seq = 0; seq <= warmup + actions; seq++) {
        paint_frame(rgba, seq);
        if (seq > warmup)
            printf("%016" PRIx64 "\n", checksum(rgba));
    }
    free(rgba);
}

static void raster(const char *uri, uint32_t session_id, const char *mode)
{
    bool shared = !strcmp(mode, "shm");
    bool full = !strcmp(mode, "full-zstd");
    bool compressed = full || !strcmp(mode, "dirty-zstd");
    require(shared || compressed || !strcmp(mode, "dirty-raw"), "invalid raster mode");
    n2t_client *c = connect_to(uri, N2T_CLIENT_ROLE_PLUGIN, CAPS |
                               (shared ? N2T_CAP_SHM : 0) | (compressed ? N2T_CAP_ZSTD : 0));
    uint32_t id = surface(c, session_id);
    n2t_shm shm = {.fd = -1};
    if (shared)
        CHECK(n2t_shm_create(SIZE, &shm));
    uint8_t *rgba = shared ? shm.data : malloc(SIZE);
    require(rgba != NULL, "raster allocation");
    for (unsigned seq = 0;; seq++) {
        if (seq) {
            message m = expect(c, N2T_OP_KEY_EVENT);
            require(m.h.target_id == id, "unexpected raster input");
        }
        region r = paint_frame(rgba, seq);
        unsigned x = r.x, y = r.y, w = r.w, h = r.h;
        if (shared) {
            n2t_shm_attach a = {1, 0, SIZE, W, H, STRIDE, N2T_PIXEL_FORMAT_RGBA8};
            CHECK(n2t_client_send_shm_attach(c, id, &a, shm.fd));
            n2t_shm_damage damage = {1, (int32_t)x, (int32_t)y, w, h, (uint64_t)seq + 1};
            CHECK(n2t_client_send_shm_damage(c, id, &damage));
        } else if (!seq || full) {
            tile(c, id, rgba, 0, 0, W, H, compressed ? N2T_FLAG_COMPRESSED_ZSTD : 0);
        } else {
            uint8_t patch[DIRTY * DIRTY * 4];
            for (unsigned row = 0; row < h; row++)
                memcpy(patch + row * w * 4, rgba + (y + row) * STRIDE + x * 4, w * 4);
            tile(c, id, patch, x, y, w, h, compressed ? N2T_FLAG_COMPRESSED_ZSTD : 0);
        }
        CHECK(n2t_client_frame_commit(c, id, (uint64_t)seq + 1));
        CHECK(n2t_client_flush(c, TIMEOUT));
        if (shared) {
            message m = expect(c, N2T_OP_SHM_RELEASE);
            DECODE(shm_release, release, m);
            require(m.h.target_id == id && release.buffer_id == 1, "wrong SHM release");
        }
    }
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    signal(SIGPIPE, SIG_IGN);
    require(argc >= 2, "expected peer role");
    if (!strcmp(argv[1], "viewer") && argc == 6)
        viewer(argv[2], !strcmp(argv[3], "draw"), !strcmp(argv[4], "terminal"), argv[5]);
    else if (!strcmp(argv[1], "framebuffer") && argc == 6)
        framebuffer(argv[2], (uint32_t)strtoul(argv[3], NULL, 10),
                    !strcmp(argv[4], "terminal"), argv[5]);
    else if (!strcmp(argv[1], "raster") && argc == 5)
        raster(argv[2], (uint32_t)strtoul(argv[3], NULL, 10), argv[4]);
    else if (!strcmp(argv[1], "raster-reference") && argc == 4)
        raster_reference(reference_count(argv[2]), reference_count(argv[3]));
    else
        require(false, "invalid peer arguments");
    return 0;
}
