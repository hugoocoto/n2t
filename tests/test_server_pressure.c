#ifndef __linux__
#include <stdlib.h>
void *pressure_calloc(size_t, size_t);
#define calloc pressure_calloc
#endif
#define clock_gettime pressure_clock_gettime
#define n2t_transport_write pressure_transport_write
#define n2t_transport_send_fd pressure_send_fd
#define n2t_video_encode_frame pressure_encode_frame
#define n2t_video_start pressure_video_start
#include "../server/n2t_server.c"
#undef n2t_video_encode_frame
#undef n2t_video_start
#undef n2t_transport_send_fd
#undef n2t_transport_write
#undef clock_gettime
#undef calloc
#include <sys/resource.h>

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "%s:%d: %s failed\n", __FILE__, __LINE__, #expr); \
    exit(EXIT_FAILURE); \
} } while (0)

static unsigned attempts, failures;
static bool fail_view;
static size_t write_limit = SIZE_MAX;

enum { STALLED = 4, SIDE = 1024, ROW_BYTES = SIDE * 4, IMAGE_BYTES = SIDE * ROW_BYTES };

typedef struct {
    n2t_transport *transport;
    int input;
    uint32_t id, rows;
    uint64_t committed, acked;
    uint8_t version;
    bool paused;
} pressure_peer;

static n2t_frame_reader received;
static pressure_peer producer, healthy, stalled[STALLED];
static n2t_surface *budget_surface;
static n2t_server *budget_server;
static unsigned denied;
static int64_t test_ms = 1000;

int pressure_clock_gettime(clockid_t clock, struct timespec *ts)
{
    CHECK(clock == CLOCK_MONOTONIC);
    *ts = (struct timespec){test_ms / 1000, (test_ms % 1000) * 1000000};
    return 0;
}

static bool image_budget_full(void)
{
    const uint8_t *images[STALLED + 2] = {budget_surface->committed.rgba};
    size_t count = !!images[0];
    for (client *c = budget_server->clients; c; c = c->next) {
        view *v = find_view(c, budget_surface);
        if (!v || !v->replay_rgba)
            continue;
        size_t i = 0;
        while (i < count && images[i] != v->replay_rgba)
            ++i;
        if (i == count)
            images[count++] = v->replay_rgba;
    }
    return count >= STALLED + 1;
}

#ifdef __linux__
void *__real_calloc(size_t, size_t);
void *__wrap_calloc(size_t n, size_t size)
#else
#define __real_calloc calloc
void *pressure_calloc(size_t n, size_t size)
#endif
{
    if (fail_view && n == 1 && size == sizeof(view)) {
        fail_view = false;
        return NULL;
    }
    if (n * size == sizeof(n2t_pixels) + 4 && ++attempts <= failures)
        return NULL;
    /* Allow five 4 MiB images, reserving the remainder of 30 MiB for
     * other process memory. Count shared references only once. */
    if (budget_surface && n * size == sizeof(n2t_pixels) + IMAGE_BYTES && image_budget_full()) {
        ++denied;
        errno = ENOMEM;
        return NULL;
    }
    return __real_calloc(n, size);
}

static void test_drained_buffers(void)
{
    n2t_server server = {0};
    client viewer = {0}, owner = {.server = &server, .next = &viewer, .limit = 4096};
    server.clients = &owner;
    n2t_surface surface = {.width = 1, .height = 1};
    n2t_buf *reader = &owner.reader.buf, *writer = &viewer.writer.buf;
    n2t_buf *output = &viewer.output, *edge = &owner.output;
    n2t_buf *buffers[] = {reader, writer, output, edge};
    size_t limit = 4 * HIGH_WATER;
    for (size_t i = 0; i < sizeof buffers / sizeof *buffers; ++i) {
        CHECK(!n2t_buf_init(buffers[i], limit));
        CHECK(!n2t_buf_reserve(buffers[i], buffers[i] == edge ? limit / 2 : limit));
    }
    CHECK(!n2t_buf_write(writer, "senttail", 8));
    CHECK(!n2t_buf_consume(writer, 4));
    /* A popped frame still borrows its pixel bytes from an empty reader. */
    CHECK(!n2t_buf_write(reader, "RGBA", 4));
    n2t_raster_tile tile = {0, 0, 1, 1, N2T_PIXEL_FORMAT_RGBA8, 4, {reader->data, 4}};
    CHECK(!n2t_buf_consume(reader, 4));
    CHECK(!raster(&owner, &surface, 0, &tile));
    CHECK(attempts == 1 && output->cap == limit);
    surface.committed = surface.pending;
    surface.pending = (n2t_scene_frame){0};
    memcpy(surface.committed.rgba, "prev", 4);

    attempts = 0;
    failures = 2;
    CHECK(raster(&owner, &surface, 0, &tile) == -ENOMEM && attempts == 2);
    CHECK(!surface.pending.rgba && !output->data && output->limit == limit);
    CHECK(writer->off == 4 && writer->len == 4 && !memcmp(n2t_buf_peek(writer), "tail", 4));
    attempts = 0;
    CHECK(raster(&owner, &surface, 0, &tile) == -ENOMEM && attempts == 1);
    CHECK(!n2t_buf_write(output, "ok", 2));
    CHECK(!n2t_buf_consume(writer, 4));
    attempts = 0;
    failures = 1;
    CHECK(!raster(&owner, &surface, 0, &tile) && attempts == 2);
    CHECK(!writer->data && writer->limit == limit && edge->cap == limit / 2);
    CHECK(reader->data == tile.pixels.data && !memcmp(surface.pending.rgba, "RGBA", 4));
    CHECK(!memcmp(surface.committed.rgba, "prev", 4));
    CHECK(!memcmp(n2t_buf_peek(output), "ok", 2));
    n2t_pixels_release(surface.pending.rgba);
    n2t_pixels_release(surface.committed.rgba);
    for (size_t i = 0; i < sizeof buffers / sizeof *buffers; ++i)
        n2t_buf_free(buffers[i]);
    puts("PASS raster staging under allocation pressure");
}

ssize_t pressure_transport_write(n2t_transport *transport, const void *buf, size_t len)
{
    pressure_peer *p = transport == producer.transport ? &producer :
                       transport == healthy.transport ? &healthy : NULL;
    for (size_t i = 0; !p && i < STALLED; ++i)
        if (stalled[i].transport == transport)
            p = &stalled[i];
    CHECK(p);
    if (p->paused)
        return -EAGAIN;
    if (!budget_surface) {
        if (len > write_limit) len = write_limit;
        CHECK(!n2t_frame_reader_feed(&received, buf, len));
        return (ssize_t)len;
    }
    const uint8_t *bytes = buf;
    for (size_t off = 0; off < len;) {
        n2t_header h;
        CHECK(n2t_decode_header(&h, bytes + off, len - off) == N2T_HEADER_SIZE);
        off += N2T_HEADER_SIZE;
        CHECK(h.payload_len <= len - off);
        CHECK(h.opcode != N2T_OP_ERROR && h.opcode != N2T_OP_SURFACE_DESTROY);
        if (h.opcode == N2T_OP_RASTER_TILE) {
            n2t_raster_tile tile;
            CHECK(!h.flags && h.target_id == budget_surface->surface_id);
            CHECK(n2t_decode_raster_tile(&tile, bytes + off, h.payload_len) == (int)h.payload_len);
            CHECK(tile.format == N2T_PIXEL_FORMAT_RGBA8 && tile.x == 0 && tile.w == SIDE &&
                  tile.y == (int32_t)p->rows && tile.h && tile.h <= SIDE - p->rows &&
                  tile.stride == ROW_BYTES && tile.pixels.len == tile.h * ROW_BYTES);
            if (!p->rows)
                p->version = tile.pixels.data[0];
            for (size_t i = 0; i < tile.pixels.len; ++i)
                CHECK(tile.pixels.data[i] == p->version);
            p->rows += tile.h;
        } else if (h.opcode == N2T_OP_FRAME_COMMIT) {
            n2t_frame_commit commit;
            CHECK(h.flags == N2T_FLAG_END_OF_FRAME && h.target_id == budget_surface->surface_id);
            CHECK(n2t_decode_frame_commit(&commit, bytes + off, h.payload_len) == (int)h.payload_len);
            CHECK(commit.sequence > p->committed);
            CHECK(p->rows ? p->rows == SIDE && commit.sequence == p->version
                          : budget_surface->width == SIDE + 1 && !budget_surface->committed.rgba &&
                            commit.sequence == STALLED + 2);
            p->committed = commit.sequence;
            p->rows = 0;
        }
        off += h.payload_len;
    }
    return (ssize_t)len;
}

static void expect_commit(uint32_t stream, uint64_t seq)
{
    n2t_header h;
    const uint8_t *data;
    size_t len;
    n2t_frame_commit m;
    CHECK(n2t_frame_reader_pop(&received, &h, &data, &len) == 1);
    CHECK(h.opcode == N2T_OP_FRAME_COMMIT && h.target_id == stream);
    CHECK(n2t_decode_frame_commit(&m, data, len) == (int)len && m.sequence == seq);
}

static bool block_fd, tick_fd;

int pressure_send_fd(n2t_transport *transport, int fd)
{
    CHECK(!transport && fd >= 0);
    if (tick_fd) {
        ++test_ms;
        tick_fd = false;
    }
    if (!block_fd)
        return 1;
    block_fd = false;
    return -EAGAIN;
}

static void test_initial_return(void)
{
    n2t_session session = {0};
    room r = {.private_id = 1, .session = &session};
    n2t_surface root = {.surface_id = 5, .generation = 7, .owner_client_id = 2,
                        .width = 8, .height = 8};
    view leaf = {.surface = &root, .room = &r};
    admission auth = {.grant.view_id = 9};
    client owner = {.id = 2, .limit = 4096, .kind = N2T_CONN_RAW};
    client manager = {.id = 3, .auth = &auth, .next = &owner};
    n2t_server server = {.clients = &manager};
    n2t_desktop d = {.id = 1, .size = {8, 8, 1}, .focused = true,
                     .bootstrap_manager = 9, .bootstrap_generation = 7};
    client output = {.id = 1, .desktop = &d, .auth = &auth, .views = &leaf, .server = &server};
    CHECK(!n2t_frame_writer_init(&owner.writer, OUTPUT_LIMIT));
    CHECK(!n2t_sharing_set_client(&r.sharing, output.id, N2T_CLIENT_ROLE_VIEWER, 0, 0));
    CHECK(!n2t_sharing_attach(&r.sharing, 5, output.id));
    uint8_t body[16];
    int n = n2t_encode_key_event(body, sizeof body, &(n2t_key_event){40, 0, N2T_KEY_ACTION_PRESS});
    CHECK(n > 0);
    n2t_desktop_input input = {1, 1, N2T_OP_KEY_EVENT, {body, n}};
    n2t_buf *box = outbox(&owner);
    enum { REPLACED, SWITCHED, BLURRED, EXPIRED, DISCONNECTED, MATCH };
    d.epoch = 1;
    CHECK(!desktop_input(&output, input) && d.return_until);
    CHECK(n2t_encode_key_event(body, sizeof body, &(n2t_key_event){4, 0, N2T_KEY_ACTION_PRESS}) == n);
    CHECK(desktop_input(&output, input) == -EACCES && !d.return_until);
    CHECK(n2t_encode_key_event(body, sizeof body, &(n2t_key_event){40, 0, N2T_KEY_ACTION_PRESS}) == n);
    CHECK(desktop_input(&output, input) == -EACCES && !d.return_until);
    for (int scenario = REPLACED; scenario <= MATCH; ++scenario) {
        d.current = (layout){0};
        d.bootstrap_generation = 7;
        d.bootstrap_manager = 9;
        d.epoch = 1;
        CHECK(!desktop_input(&output, input) && d.return_until && !box->len);
        d.manager = manager.id;
        d.epoch = scenario == BLURRED ? 3 : 2;
        d.current = (layout){.count = 1, .focus = {1, 5, 7}, .stack = {{
            .id = 1, .surface_id = 5, .mode = N2T_VIEW_MODE_WRITER,
            .dst_w = 8, .dst_h = 8, .clip_w = 8, .clip_h = 8}}};
        root.generation = d.current.focus.generation = scenario == REPLACED ? 8 : 7;
        auth.grant.view_id = scenario == SWITCHED ? 10 : 9;
        output.dead = scenario == DISCONNECTED;
        if (scenario == EXPIRED) test_ms = d.return_until;
        initial_return(&output);
        CHECK(!d.return_until && (box->len != 0) == (scenario == MATCH));
        output.dead = false;
    }
    for (int i = 0; i < 2; i++) {
        n2t_header h;
        n2t_key_event key;
        CHECK(n2t_decode_header(&h, n2t_buf_peek(box), box->len) == N2T_HEADER_SIZE);
        CHECK(h.opcode == N2T_OP_KEY_EVENT && h.target_id == 5 && h.payload_len == (unsigned)n);
        CHECK(!n2t_buf_consume(box, N2T_HEADER_SIZE));
        CHECK(n2t_decode_key_event(&key, n2t_buf_peek(box), n) == n && key.hid_usage == 40);
        CHECK(key.action == (i ? N2T_KEY_ACTION_RELEASE : N2T_KEY_ACTION_PRESS));
        CHECK(!n2t_buf_consume(box, n));
    }
    CHECK(!desktop_input(&output, input) && !d.return_until && !box->len);
    n2t_sharing_free(&r.sharing);
    n2t_frame_writer_free(&owner.writer);
}

#ifdef __linux__
static unsigned video_starts;

n2t_video *pressure_video_start(void)
{
    ++video_starts;
    return NULL;
}

static void test_video_admission(void)
{
    n2t_server server = {0};
    client c = {.server = &server};
    uint8_t pixels[128 * 96 * 4];
    uint8_t dummy_draw[4] = {0};
    n2t_surface f = {.width = 128, .height = 96, .committed.rgba = pixels};
    view v = {.stream = 1, .surface = &f};
    memset(pixels, 255, sizeof pixels);
    uint8_t base[sizeof pixels];
    memcpy(base, pixels, sizeof base);
    replay_delta delta = {.base = base};

    /* Separate ineligible frames from eligible frames with narrow, partial or broad motion. */
    f.committed.rgba = NULL;
    video_frame_info info = inspect_video_frame(&f, &delta);
    CHECK(!info.eligible && !strcmp(info.reason, "no_rgba") && !info.changed);
    f.committed.rgba = pixels;
    f.committed.draw_payload = dummy_draw;
    info = inspect_video_frame(&f, &delta);
    CHECK(!info.eligible && !strcmp(info.reason, "draw") && !info.changed);
    f.committed.draw_payload = NULL;
    f.width = 129;
    info = inspect_video_frame(&f, &delta);
    CHECK(!info.eligible && !strcmp(info.reason, "odd_size") && !info.changed);
    f.width = 128;
    f.height = 97;
    info = inspect_video_frame(&f, &delta);
    CHECK(!info.eligible && !strcmp(info.reason, "odd_size") && !info.changed);
    f.height = 96;
    f.width = 126;
    info = inspect_video_frame(&f, &delta);
    CHECK(!info.eligible && !strcmp(info.reason, "too_small") && !info.changed);
    f.width = 4098;
    info = inspect_video_frame(&f, &delta);
    CHECK(!info.eligible && !strcmp(info.reason, "too_large") && !info.changed);
    f.width = 4096;
    f.height = 2162;
    info = inspect_video_frame(&f, &delta);
    CHECK(!info.eligible && !strcmp(info.reason, "too_large") && !info.changed);
    f.width = 128;
    f.height = 96;
    delta.base = NULL;
    info = inspect_video_frame(&f, &delta);
    CHECK(!info.eligible && !strcmp(info.reason, "no_base") && !info.changed);
    delta.base = base;

    /* Static content and single row edits stay narrow and never enter video. */
    info = inspect_video_frame(&f, &delta);
    CHECK(info.eligible && !strcmp(info.reason, "narrow") && !info.changed);
    memset(base, 0, 128 * 6 * 4);
    info = inspect_video_frame(&f, &delta);
    CHECK(info.eligible && !strcmp(info.reason, "narrow") && info.changed == 16);
    memset(base, 0, sizeof base / 4);
    info = inspect_video_frame(&f, &delta);
    CHECK(info.eligible && !strcmp(info.reason, "partial") && info.changed == 64);
    memset(base, 0, sizeof base / 2);
    info = inspect_video_frame(&f, &delta);
    CHECK(info.eligible && !strcmp(info.reason, "broad") && info.changed == 128);

    /* Fast links stay exact for both broad and partial motion. */
    v.attachment = &v.credit;
    v.credit.max_in_flight = 2;
    v.count = 1;
    for (int i = 0; i < 10; ++i)
        CHECK(!video_pressure_motion(&c, &v, i & 1, VIDEO_QUEUE_BYTES - 1));
    v.count = 2;
    CHECK(!video_pressure_motion(&c, &v, true, 0));
    CHECK(v.blocked == 1);
    v.count = WINDOW;
    v.credit.max_in_flight = WINDOW + 1;
    CHECK(video_pressure_motion(&c, &v, true, 0));
    v.credit.max_in_flight = 2;
    v.count = 0;
    CHECK(!video_pressure_motion(&c, &v, true, VIDEO_QUEUE_BYTES));
    CHECK(!v.blocked);
    v.count = 1;
    CHECK(!video_pressure_motion(&c, &v, true, 0));

    /* Crypto queue accounting crosses VIDEO_QUEUE_BYTES cleanly. */
    c.kind = N2T_CONN_CRYPTO;
    c.output.len = VIDEO_QUEUE_BYTES - 100 - N2T_CRYPTO_OVERHEAD;
    c.writer.buf.len = 100;
    CHECK(replay_queued(&c) == VIDEO_QUEUE_BYTES);
    CHECK(!video_pressure_motion(&c, &v, true, replay_queued(&c)));
    CHECK(video_pressure_motion(&c, &v, true, replay_queued(&c)));
    pixels[sizeof pixels - 1] = 254;
    prepare_video(&c, &v);
    CHECK(!video_starts && !v.encoder && !v.motion);
    pixels[sizeof pixels - 1] = 255;

    /* Partial motion requires four sustained moving frames plus real delivery pressure. */
    c.kind = N2T_CONN_RAW;
    c.output.len = c.writer.buf.len = 0;
    v.retry_at = 0;
    v.count = 2;
    for (int i = 0; i < 3; ++i)
        CHECK(!video_pressure_motion(&c, &v, false, 0));
    CHECK(video_pressure_motion(&c, &v, false, 0));

    /* Two partial updates and a broad one still need a fourth moving frame. */
    stop_video(&c, &v);
    CHECK(!video_pressure_motion(&c, &v, false, 0));
    CHECK(!video_pressure_motion(&c, &v, false, 0));
    CHECK(!video_pressure_motion(&c, &v, true, 0));
    CHECK(video_pressure_motion(&c, &v, true, 0));

    /* An idle gap resets partial motion before admission. */
    v.count = 1;
    stop_video(&c, &v);
    for (int i = 0; i < 3; ++i)
        CHECK(!video_pressure_motion(&c, &v, false, VIDEO_QUEUE_BYTES));
    test_ms += VIDEO_IDLE_MS;
    CHECK(!video_pressure_motion(&c, &v, false, VIDEO_QUEUE_BYTES));
    CHECK(v.motion == 1 && v.blocked == 1);

    /* Unfinished raster replay contributes to frame age and admission after backoff. */
    stop_video(&c, &v);
    v.count = 0;
    v.replay_seq = 1;
    v.replay_started_at = test_ms - 80;
    CHECK(exact_frame_age(&v, test_ms) == 80);
    backoff_video(&c, &v);
    for (int i = 1; i <= 3; ++i)
        CHECK(!video_pressure_motion(&c, &v, true, 0));
    int64_t start = test_ms;
    test_ms = v.retry_at;
    CHECK(!video_pressure_motion(&c, &v, true, 0));
    CHECK(!video_pressure_motion(&c, &v, true, 0));
    CHECK(video_pressure_motion(&c, &v, true, 0));
    prepare_video(&c, &v);
    CHECK(video_starts == 1 && !v.encoder && !v.motion && !server.encoders);
    for (int i = 0; i < 3; ++i)
        CHECK(!video_pressure_motion(&c, &v, true, 0));
    v.replay_seq = 0;
    v.replay_started_at = 0;
    test_ms = start;
    v.encoding = 3;
    v.encode_at = v.motion_at = test_ms;
    CHECK(video_deadline(&v) == test_ms + VIDEO_IDLE_MS);
    v.motion_at += 100;
    CHECK(video_deadline(&v) == v.motion_at + VIDEO_IDLE_MS);
    v.motion_at = test_ms + VIDEO_START_MS - 1;
    CHECK(video_deadline(&v) == test_ms + VIDEO_START_MS);
    v.video_base = 2;
    v.motion_at = test_ms + VIDEO_IDLE_MS - 1;
    CHECK(video_deadline(&v) == test_ms + VIDEO_IDLE_MS);
    v.encoding = 0;

    v.video_sent.sequence = 4;
    v.video_sent_at = test_ms;
    v.encoding = 5;
    v.encode_at = test_ms + 100;
    CHECK(video_deadline(&v) == test_ms + VIDEO_IDLE_MS);
    v.encoding = 0;
    CHECK(video_deadline(&v) == test_ms + VIDEO_IDLE_MS);
    v.video_base = 0;
    CHECK(video_deadline(&v) == v.motion_at + VIDEO_IDLE_MS);
    v.motion_at = test_ms + VIDEO_START_MS - 1;
    CHECK(video_deadline(&v) == test_ms + VIDEO_START_MS);
}

static void test_video_overlap(void)
{
    n2t_server server = {.video_overlap = OVERLAP_HALF};
    client c = {.server = &server};
    view v = {.encoder = (n2t_video *)&server, .motion_at = test_ms};
    v.attachment = &v.credit;
    const int intervals[] = {120, 80, 20};
    for (unsigned i = 0; i < 3; ++i) {
        v.video_sent.sequence = v.sent[0] = i + 1;
        v.video_sent_at = test_ms - intervals[i];
        v.count = c.in_flight = 1;
        CHECK(!acknowledge(&c, &v, &(n2t_frame_ack){i + 1, 1}));
        CHECK(v.overlap_delay == (i ? intervals[i] / 2 : 0));
    }
    v.video_sent.sequence = 4;
    v.video_sent_at = test_ms;
    v.motion_at = test_ms + 9;
    CHECK(!video_overlap_ready(&v, OVERLAP_HALF, v.motion_at));
    ++v.motion_at;
    CHECK(video_overlap_ready(&v, OVERLAP_HALF, v.motion_at));
    v.motion_at = test_ms + VIDEO_IDLE_MS;
    CHECK(!video_overlap_ready(&v, OVERLAP_HALF, v.motion_at));
    v.motion_at = test_ms;
    CHECK(!video_overlap_ready(&v, OVERLAP_ADAPTIVE, v.motion_at));
    v.submit_at = test_ms - 8;
    video_encoded(&v, test_ms);
    video_feedback(&v, test_ms + 20);
    v.video_sent_at = test_ms + 30;
    v.motion_at = v.video_sent_at + 9;
    CHECK(!video_overlap_ready(&v, OVERLAP_EARLY, v.motion_at));
    ++v.motion_at;
    CHECK(video_overlap_ready(&v, OVERLAP_EARLY, v.motion_at));
    ++v.motion_at;
    CHECK(!video_overlap_ready(&v, OVERLAP_ADAPTIVE, v.motion_at));
    ++v.motion_at;
    CHECK(video_overlap_ready(&v, OVERLAP_ADAPTIVE, v.motion_at));
    view short_wait = v;
    short_wait.ack_ms = short_wait.warm_ms + 1;
    short_wait.motion_at = short_wait.video_sent_at - 1;
    CHECK(!video_overlap_ready(&short_wait, OVERLAP_EARLY, short_wait.motion_at));
    ++short_wait.motion_at;
    CHECK(video_overlap_ready(&short_wait, OVERLAP_EARLY, short_wait.motion_at));
    CHECK(!video_overlap_ready(&short_wait, OVERLAP_ADAPTIVE, short_wait.motion_at));
    v.motion_at = v.video_sent_at + 40;
    CHECK(!video_overlap_ready(&v, OVERLAP_EARLY, v.motion_at));
    CHECK(!video_overlap_ready(&v, OVERLAP_ADAPTIVE, v.motion_at));
    v.submit_at = -1;
    video_encoded(&v, test_ms + 60);
    CHECK(v.warm_ms == 8 && v.warm_at == test_ms);
    video_feedback(&v, v.video_sent_at + 90);
    CHECK(v.ack_ms == 50);
    video_feedback(&v, v.video_sent_at + 100);
    CHECK(!v.ack_ms && !v.warm_ms);
    CHECK(video_average(10, 90) == 20);
    v.submit_at = test_ms;
    video_encoded(&v, test_ms + 10);
    video_feedback(&v, v.video_sent_at + 20);
    v.video_sent_at = test_ms + 150;
    v.motion_at = v.video_sent_at + 12;
    CHECK(!video_overlap_ready(&v, OVERLAP_ADAPTIVE, v.motion_at));
    v.ack_at = v.video_sent_at;
    CHECK(video_overlap_ready(&v, OVERLAP_ADAPTIVE, v.motion_at));
    v.submit_at = v.video_sent_at - 2;
    video_encoded(&v, v.video_sent_at);
    CHECK(v.warm_ms == 8);
    --v.motion_at;
    CHECK(!video_overlap_ready(&v, OVERLAP_ADAPTIVE, v.motion_at));
    ++v.motion_at;
    CHECK(video_overlap_ready(&v, OVERLAP_ADAPTIVE, v.motion_at));
    v.warm_at = v.motion_at - VIDEO_IDLE_MS;
    CHECK(!video_overlap_ready(&v, OVERLAP_ADAPTIVE, v.motion_at));
    v.video_base = 0;
    video_feedback(&v, v.motion_at);
    CHECK(!v.ack_ms && !v.warm_ms);
    v.encoder = NULL;
    stop_video(&c, &v);
    CHECK(!v.overlap_delay);
}

static unsigned predictions;

int pressure_encode_frame(n2t_video *encoder, unsigned w, unsigned h, unsigned format,
                          const void *pixels, size_t bytes, int predict)
{
    CHECK(encoder && predict && pixels && format == N2T_PIXEL_FORMAT_RGBA8 && bytes == 4 * w * h);
    ++predictions;
    return 0;
}

static void test_timed_overlap(void)
{
    n2t_server server = {.video_overlap = OVERLAP_TIMED};
    uint8_t pixels[128 * 96 * 4], base[sizeof pixels] = {0};
    memset(pixels, 255, sizeof pixels);
    replay_delta delta = {.base = base};
    n2t_surface f = {.surface_id = 1, .width = 128, .height = 96, .committed.rgba = pixels};
    owned node = {.surface = &f};
    room r = {.server = &server, .surfaces = &node};
    client c = {.server = &server, .id = 2, .ready = true, .video_stream = 1,
                .caps = N2T_CAP_H264, .in_flight = 1};
    CHECK(!n2t_sharing_set_client(&r.sharing, c.id, N2T_CLIENT_ROLE_VIEWER, 0, 1));
    CHECK(!n2t_sharing_attach(&r.sharing, 1, c.id));
    CHECK(!n2t_sharing_set_focus(&r.sharing, 1, c.id, 1));
    int64_t start = test_ms;
    enum { ACK, STALE, REF, CREDIT, LATE, BUSY, WAKE };
    for (int scenario = ACK; scenario <= WAKE; ++scenario) {
        test_ms = start;
        f.committed_seq = 8;
        n2t_attachment a = {.last_acked_seq = 6, .max_in_flight = 1};
        view v = {.stream = 1, .room = &r, .surface = &f, .attachment = &a, .acked = true,
                  .encoder = (n2t_video *)&server, .video_base = 6, .video_sent.sequence = 7,
                  .sent = {7}, .count = 1, .video_sent_at = start, .ack_ms = 20,
                  .warm_ms = 8, .ack_at = start, .warm_at = start};
        c.views = &v;
        c.in_flight = 1;
        a.max_in_flight = 0;
        deliver(&c, &v, UPDATE_RASTER, &delta);
        CHECK(!v.wake_seq && video_poll_at(&v) == video_deadline(&v));
        a.max_in_flight = 1;
        deliver(&c, &v, UPDATE_RASTER, &delta);
        CHECK(v.wake_seq == 8 && video_poll_at(&v) == start + 12);
        v.wake_at = video_deadline(&v) + 1;
        CHECK(video_poll_at(&v) == video_deadline(&v));
        test_ms += 11;
        ++f.committed_seq;
        deliver(&c, &v, UPDATE_RASTER, &delta);
        service_video(&c, &v);
        CHECK(!predictions && v.wake_seq == 9 && video_poll_at(&v) == test_ms + 1);
        if (scenario == ACK) {
            CHECK(!acknowledge(&c, &v, &(n2t_frame_ack){7, 0}));
            CHECK(!v.wake_seq && !v.count);
        }
        if (scenario == STALE) ++f.committed_seq;
        if (scenario == REF) ++v.video_sent.sequence;
        if (scenario == CREDIT) a.max_in_flight = 0;
        if (scenario == LATE) test_ms = start + 39;
        if (scenario == BUSY) c.desktop_pending = 1;
        ++test_ms;
        service_video(&c, &v);
        c.desktop_pending = 0;
        service_video(&c, &v);
        CHECK(!v.wake_seq && video_poll_at(&v) == video_deadline(&v) && video_poll_at(&v) > test_ms);
        if (scenario == WAKE) {
            CHECK(predictions == 1 && v.encoding == 9 && v.video_base == 7 && !v.dirty);
            CHECK(v.count == 1 && c.in_flight == 1 && a.last_acked_seq == 6);
            CHECK(video_deadline(&v) == start + VIDEO_IDLE_MS);
        } else CHECK(!predictions && !v.encoding);
    }
    test_ms = start;
    n2t_sharing_free(&r.sharing);
}

static void test_video_rtt(void)
{
    n2t_server server = {0};
    n2t_surface f = {.surface_id = 1, .width = 128, .height = 96};
    owned node = {.surface = &f};
    room r = {.server = &server, .surfaces = &node};
    n2t_attachment a = {.max_in_flight = 2};
    view v = {.stream = 1, .room = &r, .surface = &f, .attachment = &a};
    client c = {.server = &server, .id = 2, .ready = true, .views = &v, .limit = HIGH_WATER,
                .caps = N2T_CAP_H264 | N2T_CAP_RASTER_TILE | N2T_CAP_REMOTE_REPLAY};
    CHECK(!n2t_frame_writer_init(&c.writer, OUTPUT_LIMIT));
    CHECK(!n2t_sharing_set_client(&r.sharing, c.id, N2T_CLIENT_ROLE_VIEWER, 0, 1));
    CHECK(!n2t_sharing_attach(&r.sharing, 1, c.id));
    CHECK(!n2t_sharing_set_focus(&r.sharing, 1, c.id, 1));
    uint8_t base[128 * 96 * 4];
    replay_delta delta = {.base = base};
    f.committed.rgba = n2t_pixels_alloc(sizeof base);
    CHECK(f.committed.rgba);
    memset(f.committed.rgba, 255, sizeof base);

    /* Drain every frame immediately, but leave one ACK outstanding for 50 ms. */
    int64_t start = test_ms;
    FILE *trace = tmpfile();
    int saved = dup(STDERR_FILENO);
    CHECK(trace && saved >= 0);
    for (unsigned seq = 1; seq <= 5; ++seq) {
        f.committed_seq = seq;
        memcpy(base, f.committed.rgba, sizeof base);
        for (size_t i = 0; i < sizeof base / 4; i += 4)
            f.committed.rgba[i] = seq;
        c.trace_video = seq == 5;
        if (c.trace_video) CHECK(dup2(fileno(trace), STDERR_FILENO) >= 0);
        deliver(&c, &v, UPDATE_RASTER, &delta);
        if (c.trace_video) CHECK(dup2(saved, STDERR_FILENO) >= 0);
        CHECK(!v.blocked && !v.encoder && v.count && v.sent[v.count - 1] == seq);
        n2t_buf_clear(&c.writer.buf);
        if (seq > 1) CHECK(!acknowledge(&c, &v, &(n2t_frame_ack){seq - 1, 2}));
        test_ms += 50;
    }
    close(saved);
    rewind(trace);
    char line[256];
    CHECK(fgets(line, sizeof line, trace));
    CHECK(strstr(line, "n2t-select stream=1 seq=5 writer=1 broad=0 motion=4 blocked=0 "
                       "pressure=0 prepare=0 eligible=1 reason=partial changed=64 "
                       "size=128x96 queue=0 age=50 "));
    fclose(trace);
    test_ms = start;
    n2t_pixels_release(f.committed.rgba);
    n2t_sharing_free(&r.sharing);
    n2t_frame_writer_free(&c.writer);
}

static void test_video_recovery(void)
{
    n2t_server server = {0};
    n2t_surface f = {.surface_id = 1, .width = 128, .height = 96};
    owned node = {.surface = &f};
    room r = {.server = &server, .surfaces = &node};
    n2t_attachment a = {.last_acked_seq = 6};
    view v = {.stream = 1, .room = &r, .surface = &f, .attachment = &a, .acked = true};
    client c = {.server = &server, .id = 2, .ready = true, .views = &v,
                .caps = N2T_CAP_H264 | N2T_CAP_RASTER_TILE | N2T_CAP_REMOTE_REPLAY |
                        N2T_CAP_ZSTD | N2T_CAP_RGB8_REPLAY, .limit = HIGH_WATER};
    CHECK(!n2t_frame_writer_init(&c.writer, OUTPUT_LIMIT));
    CHECK(!n2t_sharing_set_client(&r.sharing, c.id, N2T_CLIENT_ROLE_VIEWER, 0, 1));
    CHECK(!n2t_sharing_attach(&r.sharing, 1, c.id));
    CHECK(!n2t_sharing_set_focus(&r.sharing, 1, c.id, 1));
    uint8_t base[128 * 96 * 4] = {0}, buf[16];
    replay_delta delta = {.base = base};
    f.committed.rgba = n2t_pixels_alloc(sizeof base);
    CHECK(f.committed.rgba);
    uint32_t seed = 1;
    for (size_t i = 0; i < sizeof base; ++i) {
        seed = seed * 1664525u + 1013904223u;
        f.committed.rgba[i] = i % 4 == 3 ? 255 : seed >> 24;
    }
    n2t_header h = {.opcode = N2T_OP_H264_FAILED, .target_id = 1};
    unsigned starts = video_starts;
    int64_t start = test_ms;
    for (unsigned seq = 7; seq <= 8; ++seq) {
        f.committed_seq = seq;
        v.video_base = seq == 7 ? 6 : 0;
        v.video_sent = (n2t_h264_failed){seq, 128, 96};
        v.lossy = true;
        v.count = c.in_flight = 1;
        if (seq == 8) CHECK(dispatch(&c, h, buf, sizeof buf) == -EPROTO);
        CHECK(n2t_encode_h264_failed(buf, sizeof buf, &v.video_sent) == sizeof buf);
        CHECK(!dispatch(&c, h, buf, sizeof buf));
        CHECK(!v.video_sent.sequence && !v.video_base && !v.count && !c.in_flight);
        CHECK(v.dirty && v.repair && a.last_acked_seq == seq - 1);
        CHECK(v.video_disabled == (seq == 8));
        CHECK(dispatch(&c, h, buf, sizeof buf) == -EPROTO);
        CHECK(v.retry_at == test_ms + VIDEO_RETRY_MS);
        test_ms = v.retry_at - 1;
        deliver(&c, &v, REFILL, NULL);
        CHECK(v.repair && !v.count && !a.max_in_flight);
        size_t off = c.writer.buf.len;
        CHECK(!acknowledge(&c, &v, &(n2t_frame_ack){seq - 1, 1}));
        n2t_header frame;
        const uint8_t *bytes = n2t_buf_peek(&c.writer.buf);
        do {
            CHECK(n2t_decode_header(&frame, bytes + off, c.writer.buf.len - off) == N2T_HEADER_SIZE);
            off += N2T_HEADER_SIZE;
            CHECK(frame.payload_len <= c.writer.buf.len - off);
            off += frame.payload_len;
        } while (frame.opcode == N2T_OP_SURFACE_CONFIGURE || frame.opcode == N2T_OP_SURFACE_TITLE);
        CHECK(frame.opcode == N2T_OP_RASTER_TILE && !frame.flags);
        n2t_raster_tile repair;
        CHECK(n2t_decode_raster_tile(&repair, bytes + off - frame.payload_len, frame.payload_len) ==
              (int)frame.payload_len);
        CHECK(repair.format == N2T_PIXEL_FORMAT_RGB8 && repair.pixels.len == 128 * 96 * 3);
        for (size_t i = 0; i < 128 * 96; ++i)
            CHECK(!memcmp(repair.pixels.data + 3 * i, f.committed.rgba + 4 * i, 3));
        CHECK(!v.repair && !v.acked && v.count == 1 && v.sent[0] == seq);
        CHECK(!acknowledge(&c, &v, &(n2t_frame_ack){seq, 1}));
        ++f.committed_seq;
        deliver(&c, &v, SNAPSHOT, NULL);
        CHECK(v.count == 1);
        for (int i = 0; i < 3; ++i) deliver(&c, &v, UPDATE_RASTER, &delta);
        CHECK(video_starts == starts);
        ++test_ms;
        CHECK(!acknowledge(&c, &v, &(n2t_frame_ack){seq, 0}));
        for (int i = 0; i < 3; ++i) deliver(&c, &v, UPDATE_RASTER, &delta);
        CHECK(!v.motion && v.count == 1 && video_starts == starts);
        CHECK(!acknowledge(&c, &v, &(n2t_frame_ack){seq, 1}));
        deliver(&c, &v, UPDATE_RASTER, &delta);
        deliver(&c, &v, UPDATE_RASTER, &delta);
        CHECK(video_starts == starts);
        deliver(&c, &v, UPDATE_RASTER, &delta);
        if (seq == 7) ++starts;
        CHECK(video_starts == starts && !v.video_base);
        a.max_in_flight = 0;
    }
    for (unsigned seq = 8; seq <= 9; ++seq) {
        v.count = c.in_flight = 0;
        v.lossy = v.dirty = true;
        f.committed_seq = seq;
        f.raster_base_seq = 8;
        f.committed.raster_damage = (n2t_scene_rect){0, 0, 1, 1};
        c.limit = 4096;
        CHECK(!n2t_buf_reserve(&c.writer.buf, HIGH_WATER));
        c.writer.buf.len = HIGH_WATER - 1024;
        CHECK(!acknowledge(&c, &v, &(n2t_frame_ack){8, 1}));
        CHECK(v.replay_seq == seq && v.offset && !v.count && v.replay.rects[0].w == 128);
        CHECK(!acknowledge(&c, &v, &(n2t_frame_ack){8, 0}));
        CHECK(!a.max_in_flight && !v.count && !c.in_flight);
        CHECK(acknowledge(&c, &v, &(n2t_frame_ack){7, 1}) == -EPROTO);
        CHECK(acknowledge(&c, &v, &(n2t_frame_ack){9, 1}) == -EPROTO);
        CHECK(!acknowledge(&c, &v, &(n2t_frame_ack){8, 1}));
        n2t_buf_clear(&c.writer.buf);
        replay_pixels(&c, &v);
        CHECK(!v.replay_seq && v.count == 1 && c.in_flight == 1);
        CHECK(acknowledge(&c, &v, &(n2t_frame_ack){7, 0}) == -EPROTO);
        CHECK(acknowledge(&c, &v, &(n2t_frame_ack){seq + 1, 0}) == -EPROTO);
        CHECK(a.max_in_flight == 1 && !v.acked);
        if (seq == 9) {
            for (unsigned window = 0; window <= 1; ++window) {
                CHECK(!acknowledge(&c, &v, &(n2t_frame_ack){8, window}));
                CHECK(a.max_in_flight == window && a.last_acked_seq == 8 && !v.acked);
                CHECK(v.count == 1 && v.sent[0] == seq && c.in_flight == 1);
            }
        }
        CHECK(!acknowledge(&c, &v, &(n2t_frame_ack){seq, 1}));
        CHECK(!v.count && !c.in_flight && a.last_acked_seq == seq && v.acked);
        CHECK(acknowledge(&c, &v, &(n2t_frame_ack){seq - 1, 0}) == -EPROTO);
    }
    test_ms = start;
    n2t_pixels_release(f.committed.rgba);
    n2t_sharing_free(&r.sharing);
    n2t_frame_writer_free(&c.writer);
}

static void test_retired_video(void)
{
    n2t_desktop desktop = {.last_stream = 2};
    view live = {.stream = 2};
    client c = {.id = 1, .ready = true, .desktop = &desktop, .views = &live, .caps = N2T_CAP_H264};
    uint8_t buf[16];
    int n = n2t_encode_h264_failed(buf, sizeof buf, &(n2t_h264_failed){7, 128, 96});
    CHECK(n == sizeof buf);
    n2t_header h = {.opcode = N2T_OP_H264_FAILED, .target_id = 1};
    CHECK(!dispatch(&c, h, buf, n));
    h.target_id = 2;
    CHECK(dispatch(&c, h, buf, n) == -EPROTO);
    h.target_id = 3;
    CHECK(dispatch(&c, h, buf, n) == -EPROTO);
    h.target_id = 1;
    c.caps = 0;
    CHECK(dispatch(&c, h, buf, n) == -EPROTO);
}
#endif

static void test_desktop_ping(void)
{
    n2t_desktop desktop = {.size = {12, 8, 1}, .epoch = 6};
    client c = {.desktop = &desktop, .limit = 4096};
    CHECK(!n2t_frame_writer_init(&c.writer, OUTPUT_LIMIT));
    n2t_buf *box = outbox(&c);
    CHECK(!n2t_buf_reserve(box, HIGH_WATER));
    box->len = HIGH_WATER;
    desktop_scene(&c);
    CHECK(c.desktop_pending);
    uint8_t ping[8] = {42};
    CHECK(!control(&c, N2T_OP_PING, ping, sizeof ping));
    CHECK(!c.desktop_pending && !n2t_buf_consume(box, HIGH_WATER));
    n2t_header h;
    CHECK(n2t_decode_header(&h, n2t_buf_peek(box), box->len) == N2T_HEADER_SIZE);
    CHECK(h.opcode == N2T_OP_DESKTOP_SCENE);
    CHECK(!n2t_buf_consume(box, N2T_HEADER_SIZE + h.payload_len));
    CHECK(n2t_decode_header(&h, n2t_buf_peek(box), box->len) == N2T_HEADER_SIZE);
    CHECK(h.opcode == N2T_OP_PONG);
    n2t_frame_writer_free(&c.writer);
}

static void test_shm_only_replay(void)
{
    n2t_server server = {0};
    client c = {.server = &server, .caps = N2T_CAP_SHM | N2T_CAP_SHM_REPLAY, .limit = 4096};
    n2t_surface f = {.surface_id = 7, .width = 256, .height = 256, .committed_seq = 1};
    n2t_attachment a = {.max_in_flight = 1};
    view v = {.stream = 7, .surface = &f, .attachment = &a};
    CHECK(!n2t_frame_writer_init(&c.writer, OUTPUT_LIMIT));
    f.committed.rgba = n2t_pixels_alloc(f.width * f.height * 4);
    CHECK(f.committed.rgba);
    f.committed.rgba[0] = 42;
    deliver(&c, &v, UPDATE_RASTER, NULL);
    n2t_header h;
    CHECK(n2t_decode_header(&h, n2t_buf_peek(outbox(&c)), outbox(&c)->len) == N2T_HEADER_SIZE);
    CHECK(h.opcode == N2T_OP_SHM_ATTACH && h.target_id == 7 && (h.flags & N2T_FLAG_HAS_FD));
    CHECK(c.last_snapshot == 1 && v.count == 1 && v.sent[0] == 1);
    for (unsigned i = 0; i < SHM_SLOTS; ++i) {
        publication *p = &c.snapshots[i];
        if (!p->id) continue;
        uint8_t sample;
        CHECK(pread(p->fd, &sample, 1, 0) == 1 && sample == 42);
        retire_snapshot(&c, p);
    }
    n2t_pixels_release(f.committed.rgba);
    n2t_frame_writer_free(&c.writer);
    puts("PASS shared-memory replay without raster tile capability");
}

static void test_video_boundary(void)
{
    admission auth = {0};
    client c = {.auth = &auth, .limit = 4096};
    room r = {0};
    view v = {.stream = 7, .room = &r};
    c.views = &v;
    CHECK(!n2t_frame_writer_init(&c.writer, OUTPUT_LIMIT));
    CHECK(!n2t_frame_reader_init(&received, OUTPUT_LIMIT));
    n2t_h264_frame frame = {42, 0, 8, 8, {(const uint8_t *)"frame", 5}};
    SEND(&c, H264_FRAME, v.stream, h264_frame, &frame);
    write_limit = outbox(&c)->len;
    queue_commit(&c, &v, frame.sequence);
    CHECK(flush(&c, true) && c.partial == N2T_HEADER_SIZE + 8);
    write_limit = SIZE_MAX;
    prune_output(&c, &r);
    CHECK(c.dead && !flush(&c, true));
    n2t_frame_reader_free(&received);
    n2t_frame_writer_free(&c.writer);
}

static void test_snapshot_queue(void)
{
    n2t_server s = {0};
    client *c = calloc(1, sizeof *c);
    CHECK(c);
    c->server = &s;
    c->desktop = calloc(1, sizeof *c->desktop);
    CHECK(c->desktop);
    c->caps = N2T_CAP_SHM | N2T_CAP_SHM_REPLAY;
    c->limit = 4096;
    CHECK(!n2t_frame_writer_init(&c->writer, OUTPUT_LIMIT));
    CHECK(!n2t_frame_reader_init(&received, OUTPUT_LIMIT));
    enum { W = 512, H = 256, SIZE = W * H * 4 };
    view v = {.stream = 7, .replay_size = {W, H},
              .replay = {.count = 1, .rects = {{128, 0, 256, H}}}};
    for (unsigned seq = 1; seq <= 3; ++seq) {
        v.replay_seq = seq;
        v.replay_rgba = n2t_pixels_alloc(SIZE);
        CHECK(v.replay_rgba);
        memset(v.replay_rgba, 42, SIZE);
        CHECK(replay_shm(c, &v));
        publication *p = NULL;
        for (unsigned i = 0; i < SHM_SLOTS; ++i)
            if (c->snapshots[i].id == seq) p = &c->snapshots[i];
        CHECK(p && p->fd >= 0);
        int fd = p->fd;
        uint8_t sample[2];
        CHECK(pread(fd, sample, 2, 128 * 4 - 1) == 2 && !sample[0] && sample[1] == 42);
        if (seq == 1) {
            prune_output(c, NULL);
            CHECK(!s.shm_bytes && !outbox(c)->len);
        } else if (seq == 2) {
            CHECK(flush(c, true) && c->partial && !p->marker);
            prune_output(c, NULL);
            block_fd = true;
            CHECK(!flush(c, true) && !c->dead && p->fd == fd);
            CHECK(flush(c, true) && !c->partial && !outbox(c)->len);
            CHECK(p->fd < 0 && s.shm_bytes == SIZE);
        } else {
            CHECK(s.shm_bytes == 2 * SIZE);
            /* A retired stream whose attach header is already out cannot be pruned. */
            admission auth = {0};
            c->auth = &auth;
            c->id = 1;
            s.clients = c;
            room r = {.server = &s};
            CHECK(flush(c, true) && c->partial && !p->marker);
            detach_lease(&r, &(lease){.client_id = c->id, .mode = N2T_VIEW_MODE_WRITER});
            CHECK(c->dead && !flush(c, true) && p->fd == fd);
            s.clients = NULL;
            free_client(c);
            CHECK(!s.shm_bytes);
        }
        CHECK(fcntl(fd, F_GETFD) < 0 && errno == EBADF);
    }
    n2t_frame_reader_free(&received);
    puts("PASS snapshot pruning, blocked marker, sparse damage and pending disconnect");
}

static void test_live_snapshot_withdrawal(void)
{
    enum { HEADER, DESCRIPTOR, SUFFIX };
    for (int stage = HEADER; stage <= SUFFIX; ++stage) {
        n2t_desktop d = {.id = 1, .current = {.layers = 1, .stack = {{
            .surface_id = 7, .mode = N2T_VIEW_MODE_WRITER}}}};
        admission auth = {.grant.raw = true};
        n2t_session tab = {.session_id = 1}, live = {.session_id = 2};
        lease active = {.client_id = 1, .mode = N2T_VIEW_MODE_WRITER, .desktop = true, .confirmed = true};
        room writer = {.session = &live, .leases = &active};
        room hidden = {.session = &tab, .next = &writer};
        n2t_surface f = {.surface_id = 7, .width = 256, .height = 256};
        view old = {.stream = 1, .room = &hidden};
        view keep = {.stream = 2, .room = &writer, .surface = &f, .replay_size = {256, 256},
                     .replay = {.count = 1, .rects = {{0, 0, 256, 256}}}};
        client c = {.id = 1, .auth = &auth, .desktop = &d, .views = &keep, .limit = 4096,
                    .caps = N2T_CAP_SHM | N2T_CAP_SHM_REPLAY};
        n2t_server server = {.rooms = &hidden, .clients = &c};
        hidden.server = writer.server = c.server = &server;
        hidden.leases = calloc(1, sizeof *hidden.leases);
        CHECK(hidden.leases);
        *hidden.leases = (lease){.client_id = c.id, .mode = N2T_VIEW_MODE_SPECTATOR,
                                 .desktop = true, .deadline = test_ms + 1};
        track_deadline(&server, hidden.leases);
        CHECK(!n2t_frame_writer_init(&c.writer, OUTPUT_LIMIT));
        CHECK(!n2t_frame_reader_init(&received, OUTPUT_LIMIT));
        for (unsigned seq = 1; seq <= 2; ++seq) {
            keep.replay_seq = seq;
            keep.replay_rgba = n2t_pixels_alloc(SHM_THRESHOLD);
            CHECK(keep.replay_rgba && replay_shm(&c, &keep));
            if (seq == 1)
                queue_commit(&c, &old, 9);
        }
        CHECK(flush(&c, true) && c.partial && received.buf.len == N2T_HEADER_SIZE + SHM_ATTACH_BYTES);
        if (stage == SUFFIX) {
            write_limit = 5;
            CHECK(flush(&c, true) && c.partial);
            write_limit = SIZE_MAX;
        }
        if (stage == DESCRIPTOR)
            tick_fd = true;
        else
            ++test_ms;
        /* Pruning the intervening commit moves the second descriptor boundary. */
        CHECK(flush(&c, true) && !hidden.leases && c.partial);
        CHECK(flush(&c, true) && !c.partial && !outbox(&c)->len);
        for (unsigned seq = 1; seq <= 2; ++seq) {
            n2t_header h;
            const uint8_t *data;
            size_t len;
            CHECK(n2t_frame_reader_pop(&received, &h, &data, &len) == 1);
            CHECK(h.opcode == N2T_OP_SHM_ATTACH && h.target_id == keep.stream);
            CHECK(n2t_frame_reader_pop(&received, &h, &data, &len) == 1);
            CHECK(h.opcode == N2T_OP_SHM_DAMAGE && h.target_id == keep.stream);
            expect_commit(keep.stream, seq);
        }
        CHECK(!received.buf.len);
        for (unsigned i = 0; i < SHM_SLOTS; ++i) {
            CHECK(c.snapshots[i].fd < 0 && !c.snapshots[i].end);
            retire_snapshot(&c, &c.snapshots[i]);
        }
        CHECK(!server.shm_bytes);
        n2t_frame_reader_free(&received);
        n2t_frame_writer_free(&c.writer);
    }
}

static void test_queued_desktop_scene(void)
{
    n2t_desktop d = {.id = 1, .size = {8, 8, 1}, .revision = 6, .epoch = 3};
    admission auth = {.grant.raw = true};
    client c = {.id = 1, .auth = &auth, .desktop = &d, .limit = 4096};
    lease grant = {.client_id = c.id, .mode = N2T_VIEW_MODE_SPECTATOR, .desktop = true};
    lease active = grant;
    room live = {.leases = &active}, gone = {.leases = &grant, .next = &live};
    n2t_server server = {.rooms = &gone, .clients = &c};
    gone.server = live.server = c.server = &server;
    CHECK(!n2t_frame_writer_init(&c.writer, OUTPUT_LIMIT));
    CHECK(!n2t_frame_reader_init(&received, OUTPUT_LIMIT));
    n2t_surface *root, *child;
    layout next = {0};
    for (room *r = &gone; r; r = r->next) {
        CHECK(!n2t_session_store_create(&server.store, NULL, &r->session));
        CHECK(!n2t_session_add_surface(r->session, 2, &(n2t_surface_create){0, 8, 8, 1}, &root));
        CHECK(!n2t_session_add_surface(r->session, 2, &(n2t_surface_create){0, 2, 2, 1}, &child));
        root->generation = ++server.last_generation;
        child->generation = ++server.last_generation;
        CHECK(!n2t_scene_embed(root, child, &(n2t_compose_embed){child->surface_id, 3, 4, 2, 2, 0}));
        next.stack[next.count++] = (n2t_desktop_placement){
            .id = r->session->session_id, .session_id = r->session->session_id,
            .launch_id = {r->uuid, 16}, .generation = root->generation,
            .surface_id = root->surface_id, .mode = grant.mode,
            .dst_w = 8, .dst_h = 8, .clip_w = 8, .clip_h = 8};
    }
    CHECK(!install(&c, &next, N2T_OP_DESKTOP_SET_LAYOUT, 0));
    CHECK(outbox(&c)->len == N2T_HEADER_SIZE + 36 + 2 * 40 + 4 * 44);
    view *keep = find_view(&c, child);
    uint32_t parent = find_view(&c, root)->stream;
    queue_commit(&c, keep, 1);
    /* Only the root changes stream. The queued child commit still needs the old tree. */
    CHECK(!configure(&live, root, &(n2t_surface_configure){9, 8, 1}));
    refresh_desktops(&server);
    uint32_t replacement = find_view(&c, root)->stream;
    CHECK(parent != replacement && d.revision == 8);
    gone.leases = NULL;
    detach_lease(&gone, &grant);
    CHECK(flush(&c, true) && !outbox(&c)->len);
    n2t_header h;
    const uint8_t *data;
    size_t len;
    n2t_desktop_scene scene;
    n2t_desktop_layer layer;
    n2t_desktop_node node;
    CHECK(n2t_frame_reader_pop(&received, &h, &data, &len) == 1);
    CHECK(h.opcode == N2T_OP_DESKTOP_SCENE && !h.target_id);
    CHECK(n2t_decode_desktop_scene(&scene, data, len) == (int)len);
    CHECK(scene.revision == 7 && scene.input_epoch == 3 && scene.layers.len == 40 && scene.nodes.len == 88);
    CHECK(n2t_decode_desktop_layer(&layer, scene.layers.data, 40) == 40 && layer.root_stream_id == parent);
    CHECK(n2t_decode_desktop_node(&node, scene.nodes.data, 44) == 44 && node.stream_id == parent);
    CHECK(n2t_decode_desktop_node(&node, scene.nodes.data + 44, 44) == 44);
    CHECK(node.stream_id == keep->stream && node.parent_stream_id == parent && node.x == 3 && node.y == 4);
    CHECK(node.generation == child->generation && node.width == 2 && node.height == 2);
    expect_commit(keep->stream, 1);
    CHECK(n2t_frame_reader_pop(&received, &h, &data, &len) == 1 && h.opcode == N2T_OP_DESKTOP_SCENE);
    CHECK(n2t_decode_desktop_scene(&scene, data, len) == (int)len);
    CHECK(scene.revision == 8 && scene.layers.len == 40 && scene.nodes.len == 88);
    CHECK(n2t_decode_desktop_layer(&layer, scene.layers.data, 40) == 40 && layer.root_stream_id == replacement);
    CHECK(n2t_decode_desktop_node(&node, scene.nodes.data + 44, 44) == 44);
    CHECK(node.stream_id == keep->stream && node.parent_stream_id == replacement);
    CHECK(!received.buf.len);

    /* A preview shares the tree but cannot keep a withdrawn full placement. */
    lease preview = {.client_id = c.id, .mode = N2T_VIEW_MODE_PREVIEW, .desktop = true};
    active.next = &preview;
    next.stack[0] = next.stack[1];
    next.stack[1].id = 99;
    next.stack[1].mode = preview.mode;
    next.stack[1].dst_w = 3;
    CHECK(!install(&c, &next, N2T_OP_DESKTOP_SET_LAYOUT, 0));
    /* Reusing the full placement's ID as a preview must not revive its old geometry. */
    next.stack[0].mode = preview.mode;
    next.stack[0].dst_w = 4;
    CHECK(!install(&c, &next, N2T_OP_DESKTOP_SET_LAYOUT, 0));
    live.leases = &preview;
    detach_lease(&live, &active);
    CHECK(flush(&c, true));
    for (unsigned i = 0; i < 2; ++i) {
        CHECK(n2t_frame_reader_pop(&received, &h, &data, &len) == 1 && h.opcode == N2T_OP_DESKTOP_SCENE);
        CHECK(n2t_decode_desktop_scene(&scene, data, len) == (int)len);
        CHECK(scene.layers.len == 40 * (i + 1) && scene.nodes.len == 88);
        CHECK(n2t_decode_desktop_layer(&layer, scene.layers.data, 40) == 40);
        CHECK(layer.root_stream_id == replacement && layer.content_w == (i ? 4u : 3u));
        CHECK(layer.placement_id == (i ? next.stack[0].id : 99));
    }
    CHECK(!received.buf.len);

    /* A still-mapped stream cannot finish its partial frame once its own lease is gone. */
    queue_commit(&c, keep, 2);
    write_limit = 5;
    CHECK(flush(&c, true) && c.partial);
    write_limit = SIZE_MAX;
    live.leases = NULL;
    detach_lease(&live, &preview);
    CHECK(c.dead && !flush(&c, true) && received.buf.len == 5);
    for (view *v = c.views; v; v = v->next)
        v->wanted = false;
    finish_nodes(&c, true);
    n2t_session_store_destroy(&server.store);
    n2t_frame_reader_free(&received);
    n2t_frame_writer_free(&c.writer);
}

static void test_desktop_withdrawal(bool shm)
{
    n2t_desktop d = {.id = 1, .focused = true, .size = {8, 8, 1}};
    admission auth = {.grant.raw = true};
    client c = {.id = 1, .auth = &auth, .desktop = &d, .limit = 4096};
    n2t_session tab = {.session_id = 1}, live = {.session_id = 2};
    room writer = {.session = &live, .private_id = d.id};
    room r = {.session = &tab, .next = &writer};
    n2t_server server = {.rooms = &r, .clients = &c};
    r.server = writer.server = c.server = &server;
    n2t_surface f = {.surface_id = 1, .width = 8, .height = 8};
    n2t_surface other = {.surface_id = 2, .width = 256, .height = 256};
    d.current = (layout){.count = 1, .layers = 1, .focus = {1, 1, 0}, .stack = {{
        .id = 1, .surface_id = 1, .mode = N2T_VIEW_MODE_WRITER,
        .dst_w = 8, .dst_h = 8, .clip_w = 8, .clip_h = 8}}};
    CHECK(!n2t_sharing_set_client(&writer.sharing, c.id, N2T_CLIENT_ROLE_VIEWER, 0, 1));
    CHECK(!n2t_sharing_attach(&writer.sharing, f.surface_id, c.id));
    CHECK(!n2t_sharing_set_focus(&writer.sharing, f.surface_id, c.id, 1));
    CHECK(!n2t_frame_writer_init(&c.writer, OUTPUT_LIMIT));
    CHECK(!n2t_frame_reader_init(&received, OUTPUT_LIMIT));
    CHECK(!reserve_node(&c, &writer, &f, false));
    CHECK(!reserve_node(&c, &r, &other, false));
    finish_nodes(&c, true);
    view *old = find_view(&c, &other), *keep = find_view(&c, &f);
    CHECK(old->stream == f.surface_id && keep->stream == other.surface_id);
    n2t_clipboard_set copy = {text("text/plain;charset=utf-8"), {(const uint8_t *)"ok", 2}};
    SEND(&c, CLIPBOARD_SET, f.surface_id, clipboard_set, &copy);
    SEND(&c, CLIPBOARD_SET, other.surface_id, clipboard_set, &copy);
    queue_commit(&c, old, 1);
    lease preview = {.client_id = c.id, .mode = N2T_VIEW_MODE_PREVIEW};
    detach_lease(&r, &preview);
    CHECK(!c.dead && outbox(&c)->len && d.dirty);

    /* Hide a full tab while its inline and descriptor publications are blocked. */
    r.leases = calloc(1, sizeof *r.leases);
    CHECK(r.leases);
    *r.leases = (lease){.client_id = c.id, .mode = N2T_VIEW_MODE_SPECTATOR, .desktop = true,
                        .deadline = test_ms + 1};
    queue_commit(&c, old, 2);
    if (shm) {
        c.caps = N2T_CAP_SHM | N2T_CAP_SHM_REPLAY;
        old->replay_size = (n2t_scene_extent){256, 256};
        old->replay.count = 1;
        old->replay.rects[0] = (n2t_scene_rect){0, 0, 256, 256};
        old->replay_seq = 3;
        old->replay_rgba = n2t_pixels_alloc(SHM_THRESHOLD);
        CHECK(old->replay_rgba && replay_shm(&c, old) && server.shm_bytes == SHM_THRESHOLD);
    }
    queue_commit(&c, keep, 4);
    CHECK(!flush(&c, false));
    old->wanted = false;
    finish_nodes(&c, true);
    CHECK(c.views == keep && !keep->next);
    service_management(&server, 0, true);
    CHECK(r.leases);
    ++test_ms;
    CHECK(flush(&c, true) && !r.leases && !server.shm_bytes && !outbox(&c)->len);
    n2t_header h;
    const uint8_t *data;
    size_t len;
    CHECK(n2t_frame_reader_pop(&received, &h, &data, &len) == 1);
    CHECK(h.opcode == N2T_OP_CLIPBOARD_SET && h.target_id == f.surface_id);
    expect_commit(keep->stream, 4);
    CHECK(!received.buf.len);
    /* The focused writer survives unrelated withdrawal even after a short write. */
    SEND(&c, CLIPBOARD_SET, f.surface_id, clipboard_set, &copy);
    write_limit = 5;
    CHECK(flush(&c, true) && c.partial);
    write_limit = SIZE_MAX;
    detach_lease(&r, &preview);
    CHECK(flush(&c, true) && !c.partial);
    CHECK(n2t_frame_reader_pop(&received, &h, &data, &len) == 1);
    CHECK(h.opcode == N2T_OP_CLIPBOARD_SET && h.target_id == f.surface_id && !received.buf.len);
    /* A partial clipboard message cannot borrow the identically numbered live stream. */
    SEND(&c, CLIPBOARD_SET, other.surface_id, clipboard_set, &copy);
    write_limit = N2T_HEADER_SIZE;
    CHECK(flush(&c, true) && c.partial);
    write_limit = SIZE_MAX;
    detach_lease(&r, &preview);
    CHECK(c.dead && !flush(&c, true) && received.buf.len == N2T_HEADER_SIZE);
    keep->wanted = false;
    finish_nodes(&c, true);
    n2t_sharing_free(&writer.sharing);
    n2t_frame_reader_free(&received);
    n2t_frame_writer_free(&c.writer);
}

#ifdef __linux__
static void flush_gpu_link(client *c)
{
    CHECK(!n2t_frame_reader_init(&received, OUTPUT_LIMIT));
    CHECK(flush(c, true) && outbox(c)->len);
    CHECK(flush(c, true) && !outbox(c)->len);
    n2t_frame_reader_free(&received);
}

static void expect_gpu_snapshot(client *guest, bool configure, uint64_t seq, const char *pixels)
{
    CHECK(!n2t_frame_reader_init(&received, OUTPUT_LIMIT));
    CHECK(flush(guest, true) && !outbox(guest)->len);
    n2t_header h;
    n2t_raster_tile tile;
    const uint8_t *data;
    size_t len;
    if (configure)
        CHECK(n2t_frame_reader_pop(&received, &h, &data, &len) == 1 && h.opcode == N2T_OP_SURFACE_CONFIGURE);
    CHECK(n2t_frame_reader_pop(&received, &h, &data, &len) == 1 && h.opcode == N2T_OP_SURFACE_TITLE);
    CHECK(n2t_frame_reader_pop(&received, &h, &data, &len) == 1 && h.opcode == N2T_OP_RASTER_TILE);
    CHECK(n2t_decode_raster_tile(&tile, data, len) == (int)len);
    CHECK(tile.pixels.len == 4 && !memcmp(tile.pixels.data, pixels, 4));
    expect_commit(7, seq);
    CHECK(!received.buf.len);
    n2t_frame_reader_free(&received);
}

static void gpu_retired(room *r, client *owner, n2t_surface *f, uint32_t link)
{
    uint8_t bytes[4];
    CHECK(n2t_encode_gpu_retired(bytes, sizeof bytes, &(n2t_gpu_retired){link}) == 4);
    CHECK(!produce(r, owner, f, (n2t_header){.opcode = N2T_OP_GPU_RETIRED}, bytes, sizeof bytes));
}

static void test_gpu_join(void)
{
    n2t_server server = {.store.next_surface_id = 7};
    owned node = {.visibility = 1};
    room r = {.server = &server, .surfaces = &node};
    CHECK(!n2t_session_store_create(&server.store, "gpu", &r.session));
    n2t_surface *f;
    CHECK(!n2t_session_add_surface(r.session, 1, &(n2t_surface_create){0, 1, 1, 1}, &f));
    node.surface = f;
    n2t_attachment writer = {.max_in_flight = 1}, reader = {.max_in_flight = 1, .read_only = true};
    view active = {.room = &r, .surface = f, .stream = 7, .attachment = &writer, .acked = true};
    view late = {.room = &r, .surface = f, .stream = 7, .attachment = &reader, .initial = true};
    client owner = {.server = &server, .id = 1, .caps = N2T_CAP_GPU_LINK | N2T_CAP_VISIBILITY | N2T_CAP_GPU_REPAIR};
    client player = {.server = &server, .id = 2, .views = &active, .caps = N2T_CAP_GPU_LINK};
    client guest = {.server = &server, .id = 3, .views = &late, .role = N2T_CLIENT_ROLE_SPECTATOR,
                    .caps = N2T_CAP_RASTER_TILE};
    server.clients = &owner;
    owner.next = &player;
    player.next = &guest;
    for (client *c = server.clients; c; c = c->next) {
        c->limit = 4096;
        CHECK(!n2t_frame_writer_init(&c->writer, OUTPUT_LIMIT));
    }
    n2t_raster_tile tile = {0, 0, 1, 1, N2T_PIXEL_FORMAT_RGBA8, 4, {(uint8_t *)"old!", 4}};
    CHECK(!raster(&owner, f, 0, &tile) && !n2t_scene_commit(f, 1));
    player.next = NULL;
    /* Exhaust descriptors only in this test process, then retry the same offer. */
    struct rlimit saved;
    CHECK(!getrlimit(RLIMIT_NOFILE, &saved));
    CHECK(!setrlimit(RLIMIT_NOFILE, &(struct rlimit){0, saved.rlim_max}));
    offer_gpu(&player, &active);
    CHECK(!setrlimit(RLIMIT_NOFILE, &saved));
    CHECK(!active.gpu_fd && !node.gpu_wait && !outbox(&owner)->len && !outbox(&player)->len);
    offer_gpu(&player, &active);
    CHECK(active.gpu_fd);
    /* A blocked producer descriptor cannot have carried a frame. */
    CHECK(!n2t_frame_reader_init(&received, OUTPUT_LIMIT));
    CHECK(flush(&owner, true) && outbox(&owner)->len);
    block_fd = true;
    CHECK(!flush(&owner, true) && !owner.dead);
    n2t_frame_reader_free(&received);
    player.next = &guest;
    update_visibility(&r, f);
    deliver(&guest, &late, SNAPSHOT, NULL);
    CHECK(!active.gpu_fd && !node.gpu_wait && late.count == 1);
    expect_gpu_snapshot(&guest, false, 1, "old!");
    reset_delivery(&guest, &late);
    flush_gpu_link(&player);

    player.next = NULL;
    offer_gpu(&player, &active);
    CHECK(active.gpu_fd);
    flush_gpu_link(&owner);
    player.next = &guest;
    /* Direct acquisition attaches provisionally, before it counts the new viewer. */
    admission auth = {.grant = {.view_id = 3, .raw = true}};
    guest.auth = &auth;
    guest.views = NULL;
    CHECK(!acquire(&guest, &r, 1, N2T_VIEW_MODE_SPECTATOR, NULL, text(NULL), false));
    view *joined = guest.views;
    CHECK(!active.gpu_fd && joined && joined->dirty && !joined->count);
    CHECK(!n2t_frame_reader_init(&received, OUTPUT_LIMIT));
    CHECK(flush(&guest, true));
    n2t_header reply;
    const uint8_t *data;
    size_t len;
    CHECK(n2t_frame_reader_pop(&received, &reply, &data, &len) == 1);
    CHECK(reply.opcode == N2T_OP_SESSION_VIEW_REPLY);
    CHECK(n2t_frame_reader_pop(&received, &reply, &data, &len) == 1);
    CHECK(reply.opcode == N2T_OP_SURFACE_CONFIGURE && !received.buf.len);
    n2t_frame_reader_free(&received);
    /* A delayed retirement from the first link cannot release the new barrier. */
    gpu_retired(&r, &owner, f, active.gpu_offer - 1);
    CHECK(node.gpu_wait);
    flush_gpu_link(&player);
    player.next = NULL;
    offer_gpu(&player, &active);
    CHECK(!active.gpu_fd);
    player.next = &guest;
    refill(&guest);
    CHECK(joined->dirty && !joined->count && !outbox(&guest)->len);

    uint8_t bytes[8];
    n2t_header h = {.opcode = N2T_OP_FRAME_COMMIT};
    for (unsigned seq = 2; seq <= 3; ++seq) {
        if (seq == 3) {
            tile.pixels.data = (uint8_t *)"new!";
            CHECK(!raster(&owner, f, 0, &tile));
        }
        CHECK(n2t_encode_frame_commit(bytes, sizeof bytes, &(n2t_frame_commit){seq}) == 8);
        CHECK(!produce(&r, &owner, f, h, bytes, sizeof bytes));
        if (seq == 2) CHECK(joined->dirty && !outbox(&guest)->len);
    }
    CHECK(joined->dirty && !outbox(&guest)->len);
    gpu_retired(&r, &owner, f, active.gpu_offer);
    refill(&guest);
    CHECK(joined->count == 1 && joined->sent[0] == 3 && !joined->dirty);
    expect_gpu_snapshot(&guest, false, 3, "new!");

    /* With the spectator gone, the link must still wait for the queued repair. */
    drop_lease(&r, &r.leases);
    CHECK(!guest.views && !guest.in_flight);
    player.next = NULL;
    guest.auth = NULL;
    guest.views = &late;
    CHECK(!acknowledge(&player, &active, &(n2t_frame_ack){2, 1}));
    CHECK(!active.gpu_fd && active.count == 1 && active.sent[0] == 3);
    CHECK(!acknowledge(&player, &active, &(n2t_frame_ack){3, 1}));
    CHECK(active.gpu_fd);
    flush_gpu_link(&owner);
    for (unsigned i = 0; i < SHM_SLOTS; ++i)
        retire_snapshot(&player, &player.snapshots[i]);
    /* The spectator rejoins after the writer disconnects but before client cleanup. */
    player.dead = true;
    player.next = &guest;
    late.initial = true;
    update_visibility(&r, f);
    deliver(&guest, &late, SNAPSHOT, NULL);
    CHECK(!active.gpu_fd && late.dirty && !late.count && !outbox(&guest)->len);
    CHECK(node.gpu_wait);
    reset_delivery(&player, &active);
    owner.next = &guest;
    test_ms += 5000;
    refill(&guest);
    CHECK(late.dirty && !outbox(&guest)->len);
    tile.pixels.data = (uint8_t *)"late";
    CHECK(!raster(&owner, f, 0, &tile));
    CHECK(n2t_encode_frame_commit(bytes, sizeof bytes, &(n2t_frame_commit){4}) == 8);
    CHECK(!produce(&r, &owner, f, h, bytes, sizeof bytes));
    CHECK(node.gpu_wait && late.dirty && !outbox(&guest)->len);
    gpu_retired(&r, &owner, f, active.gpu_offer);
    refill(&guest);
    CHECK(late.count == 1 && late.sent[0] == 4 && !late.dirty);
    expect_gpu_snapshot(&guest, false, 4, "late");
    test_ms -= 5000;
    owner.next = &player;
    player.dead = false;
    player.next = NULL;
    int64_t start = test_ms;
    for (unsigned i = 0; i < 4; ++i) {
        offer_gpu(&player, &active);
        CHECK(active.gpu_fd);
        flush_gpu_link(&owner);
        flush_gpu_link(&player);
        /* Unused links retire immediately, even before the server observes HUP. */
        gpu_retired(&r, &owner, f, active.gpu_offer);
        if (i == 3) test_ms += 1000;
        offer_gpu(&player, &active);
        CHECK(!active.gpu_fd && active.gpu_retry == test_ms + (i == 2 ? 30000 : 1000));
        test_ms = active.gpu_retry;
    }
    test_ms = start;
    player.next = &guest;
    for (client *c = server.clients; c; c = c->next) {
        for (unsigned i = 0; i < SHM_SLOTS; ++i)
            retire_snapshot(c, &c->snapshots[i]);
        n2t_frame_writer_free(&c->writer);
    }
    n2t_sharing_free(&r.sharing);
    n2t_session_store_destroy(&server.store);
    puts("PASS GPU spectator blocked offer, repair, writer disconnect and late recovery");
}
#endif

static void test_draw_limits(void)
{
    client owner = {.id = 1};
    n2t_surface f = {.owner_client_id = 1};
    n2t_header h = {.opcode = N2T_OP_DRAW_LIST};
    uint8_t cmd[257 * 28], wire[4 + sizeof cmd];
    n2t_draw_text_run t = {.size = 257, .text = {"x", 1}};
    CHECK(n2t_encode_draw_text_run(cmd, sizeof cmd, &t) == 31);
    CHECK(n2t_encode_draw_list(wire, sizeof wire, &(n2t_draw_list){{cmd, 31}}) == 35);
    CHECK(produce(NULL, &owner, &f, h, wire, 35) == -EINVAL);
    for (unsigned depth = 257; depth >= 256; --depth) {
        unsigned n = 0;
        for (unsigned i = 0; i < depth; ++i, n += 22)
            CHECK(n2t_encode_draw_clip_push(cmd + n, 22, &(n2t_draw_clip_push){0, 0, 1, 1}) == 22);
        for (unsigned i = 0; i < depth; ++i, n += 6)
            CHECK(n2t_encode_draw_clip_pop(cmd + n, 6, &(n2t_draw_clip_pop){0}) == 6);
        int len = n2t_encode_draw_list(wire, sizeof wire, &(n2t_draw_list){{cmd, n}});
        CHECK(len > 0);
        CHECK(produce(NULL, &owner, &f, h, wire, len) == (depth == 257 ? -E2BIG : 0));
        CHECK(f.pending.draw_len == (depth == 257 ? 0u : n + 4));
    }
    for (unsigned size = 0; size <= 256; size += 256) {
        t.size = size;
        CHECK(n2t_encode_draw_text_run(cmd, sizeof cmd, &t) == 31);
        CHECK(n2t_encode_draw_list(wire, sizeof wire, &(n2t_draw_list){{cmd, 31}}) == 35);
        CHECK(!produce(NULL, &owner, &f, h, wire, 35));
    }
    uint8_t saved[sizeof wire + 2 * 31];
    size_t pending = f.pending.draw_len;
    CHECK(pending <= sizeof saved);
    memcpy(saved, f.pending.draw_payload, pending);
    uint8_t invalid[4][31];
    int sizes[] = {
        n2t_encode_draw_text_run(invalid[0], 31, &(n2t_draw_text_run){.x = NAN, .size = 12}),
        n2t_encode_draw_text_run(invalid[1], 31, &(n2t_draw_text_run){.y = INFINITY, .size = 12}),
        n2t_encode_draw_line(invalid[2], 31, &(n2t_draw_line){.width = -1}),
        n2t_encode_draw_rounded_rect(invalid[3], 31, &(n2t_draw_rounded_rect){.radius = NAN}),
    };
    for (unsigned i = 0; i < 4; ++i) {
        CHECK(sizes[i] > 0);
        int len = n2t_encode_draw_list(wire, sizeof wire, &(n2t_draw_list){{invalid[i], sizes[i]}});
        CHECK(len > 0 && produce(NULL, &owner, &f, h, wire, len) == -EINVAL);
        CHECK(f.pending.draw_len == pending && !memcmp(saved, f.pending.draw_payload, pending));
    }
    n2t_scene_destroy(&f);
    puts("PASS draw limits before scene staging");
}

static n2t_bytes launch_args(uint8_t buf[128], const char **args)
{
    int len = 0;
    for (; *args; ++args) {
        int n = n2t_encode_text_item(buf + len, 128 - len, &(n2t_text_item){text(*args)});
        CHECK(n > 0);
        len += n;
    }
    return (n2t_bytes){buf, len};
}

static int term_catalog(void *context, bool refresh, n2t_string plugin, uint64_t *generation,
                        const n2t_catalog_item **items, uint32_t *count)
{
    (void)context;
    (void)refresh;
    static n2t_catalog_item item;
    item.plugin_id = plugin;
    item.state = N2T_CATALOG_STATE_SELECTED;
    *generation = 1;
    *items = &item;
    *count = 1;
    return 0;
}

struct term_expectation {
    const char *dir;
    const char **args;
};

static int check_term_spawn(void *context, const n2t_session_launch *m, uint32_t id, int fd,
                            pid_t *child, int *stderr_fd)
{
    (void)id;
    (void)fd;
    (void)child;
    (void)stderr_fd;
    const struct term_expectation *expected = context;
    CHECK(m->cwd.len == strlen(expected->dir) && !memcmp(m->cwd.data, expected->dir, m->cwd.len));
    n2t_bytes args = m->argv;
    for (const char **p = expected->args; *p; ++p) {
        n2t_string arg;
        CHECK(next_arg(&args, &arg));
        CHECK(arg.len == strlen(*p) && !memcmp(arg.data, *p, arg.len));
    }
    CHECK(!args.len);
    return N2T_MGMT_CODE_INCOMPATIBLE;
}

static bool reuse_favorite(void *context, uint32_t index)
{
    (void)context;
    CHECK(index == 0);
    return true;
}

static void test_stderr_budget(void)
{
    int noisy[2], quiet[2];
    CHECK(!n2t_socketpair(SOCK_STREAM, noisy, true) && !n2t_pipe(quiet, true));
    char data[8193] = {0};
    CHECK(write(noisy[1], data, sizeof data) == sizeof data);
    CHECK(write(quiet[1], "ok", 2) == 2);
    client producer = {0};
    process a = {.pid = 1, .published = true, .producer = &producer,
                 .check_at = INT64_MAX, .stderr_fd = noisy[0]};
    process b = a;
    b.stderr_fd = quiet[0];
    room second = {.app = &b}, first = {.app = &a, .next = &second};
    n2t_server server = {.rooms = &first};
    service_management(&server, 0, false);
    service_management(&server, 0, true);
    int left;
    CHECK(!ioctl(noisy[0], FIONREAD, &left) && left == 4097);
    CHECK(!ioctl(quiet[0], FIONREAD, &left) && !left);
    drain_stderr(&a, true);
    CHECK(!ioctl(noisy[0], FIONREAD, &left) && !left);
    close(noisy[0]);
    close(noisy[1]);
    close(quiet[0]);
    close(quiet[1]);
}

static void test_launch_args(void)
{
    uint8_t buf[128], picker[128];
    n2t_session_launch m = {.plugin_id = text("wl"), .cwd = text("/"), .generation = 1,
                            .mode = N2T_VIEW_MODE_WRITER, .request_id = 1};
    m.argv = launch_args(buf, (const char *[]){"--background-fps", "7", "--", "/bin/xterm", NULL});
    for (int i = 0; i < 2; ++i) {
        n2t_string base = launch_base(m);
        CHECK(base.len == 5 && !memcmp(base.data, "xterm", 5));
        m.plugin_id = text("x11");
    }

    m.plugin_id = text("term");
    m.name = text("tmp");
    m.argv = launch_args(picker, (const char *[]){"--cwd", "/tmp", NULL});
    char dir[PATH_MAX];
    n2t_bytes override;
    process app = {.published = true, .launch = m, .term_dir = dir};
    n2t_session session = {.session_id = 1, .name = "existing"};
    room r = {.session = &session, .app = &app};
    n2t_server server = {.rooms = &r, .supervisor.catalog = term_catalog};
    r.server = &server;
    admission auth = {.grant = {.folder_picker = true, .control_only = true, .view_id = 1}};
    client c = {.server = &server, .id = 1, .auth = &auth, .limit = 4096,
                .caps = N2T_CAP_SESSION_LAUNCH | N2T_CAP_SESSION_VIEW};
    CHECK(!n2t_frame_writer_init(&c.writer, OUTPUT_LIMIT));
    app.launch.argv = launch_args(buf, (const char *[]){"--cwd", "/", NULL});
    CHECK(term_directory(&app.launch, dir, &override));
    CHECK(launch(&c, m, NULL) == N2T_MGMT_CODE_LIMIT && !r.leases);
    app.launch.argv = launch_args(buf, (const char *[]){"--scrollback", "42", "--cwd=tmp/.",
                                                       "--shell", "/bin/sh", NULL});
    CHECK(term_directory(&app.launch, dir, &override));
    CHECK(!launch(&c, m, NULL) && r.leases && r.leases->client_id == c.id && !c.dead);
    free(r.leases);
    r.leases = NULL;
    app.launch.argv = launch_args(buf, (const char *[]){"/tmp", NULL});
    CHECK(term_directory(&app.launch, dir, &override));
    m.argv = launch_args(picker, (const char *[]){"--", "/tmp", NULL});
    CHECK(!launch(&c, m, NULL) && r.leases);
    free(r.leases);
    r.leases = NULL;

    char root[] = "/tmp/n2t-pressure-XXXXXX", link[sizeof root + 6];
    CHECK(mkdtemp(root));
    snprintf(link, sizeof link, "%s/-link", root);
    CHECK(!symlink("/tmp", link));
    app.launch.cwd = text(root);
    app.launch.argv = launch_args(buf, (const char *[]){"--", "-link", NULL});
    CHECK(term_directory(&app.launch, dir, &override));
    n2t_server *srv = n2t_server_create(&(n2t_server_config){
        .max_clients = 4, .max_surfaces = 1, .max_payload_len = N2T_MAX_PAYLOAD_LEN});
    CHECK(srv);
    struct term_expectation expected = {.dir = dir};
    srv->supervisor = (n2t_supervisor){.context = &expected, .catalog = term_catalog,
                                       .spawn = check_term_spawn};
    client requester = {.server = srv, .auth = &auth, .caps = c.caps, .limit = c.limit};
    const char *options[] = {"--scrollback", "42", "--shell", "/bin/sh", NULL};
    struct {
        const char *cwd;
        const char *args[7];
        const char **forwarded;
    } cases[] = {
        {link, {"--scrollback", "42", "--shell", "/bin/sh"}, options},
        {root, {"--scrollback", "42", "--cwd", "-link", "--shell", "/bin/sh"}, options},
        {root, {"--scrollback", "42", "--cwd=-link", "--shell", "/bin/sh"}, options},
        {root, {"--scrollback", "42", link, "--shell", "/bin/sh"}, options},
        {root, {"--scrollback", "42", "--shell", "/bin/sh", "--", "-link"}, options},
        {"/", {"--cwd", "/tmp", "--shell", "/bin/sh", "--"},
         (const char *[]){"--shell", "/bin/sh", "--", NULL}},
        {"/", {"--cwd=tmp", "--"}, (const char *[]){"--", NULL}},
        {"/", {"/tmp", "--scrollback", "42", "--"},
         (const char *[]){"--scrollback", "42", "--", NULL}},
    };
    for (size_t i = 0; i < sizeof cases / sizeof *cases; ++i) {
        n2t_session_launch request = m;
        request.cwd = text(cases[i].cwd);
        request.argv = launch_args(buf, cases[i].args);
        expected.args = cases[i].forwarded;
        CHECK(launch(&requester, request, NULL) == N2T_MGMT_CODE_INCOMPATIBLE);
        CHECK(!n2t_server_step(srv, 0));
    }
    n2t_server_destroy(srv);
    CHECK(!unlink(link) && !symlink("/", link));
    CHECK(!launch(&c, m, NULL) && r.leases);
    free(r.leases);
    r.leases = NULL;
    m.argv = launch_args(picker, (const char *[]){"/", NULL});
    CHECK(launch(&c, m, NULL) == N2T_MGMT_CODE_LIMIT && !r.leases);
    CHECK(!unlink(link) && !rmdir(root));

    m.plugin_id = text("wl");
    m.argv = launch_args(picker, (const char *[]){"--", "xterm", NULL});
    app.launch = m;
    app.launch.argv = launch_args(buf, (const char *[]){"--", "other", NULL});
    CHECK(launch(&c, m, NULL) == N2T_MGMT_CODE_LIMIT && !r.leases);
    app.launch.argv = launch_args(buf, (const char *[]){"--", "xterm", NULL});
    app.launch.cwd = text("/tmp");
    CHECK(launch(&c, m, NULL) == N2T_MGMT_CODE_LIMIT && !r.leases);
    app.launch.cwd = text("/");
    CHECK(!launch(&c, m, NULL) && r.leases && !c.dead);
    free(r.leases);
    r.leases = NULL;

    auth.grant.folder_picker = false;
    m.plugin_id = text("helium");
    m.name = text(NULL);
    m.argv = (n2t_bytes){0};
    app.launch.plugin_id = m.plugin_id;
    app.launch.cwd = text("/tmp");
    CHECK(launch(&c, m, NULL) == N2T_MGMT_CODE_LIMIT);
    server.supervisor.reuse = reuse_favorite;
    m.generation++;
    CHECK(launch(&c, m, NULL) == N2T_MGMT_CODE_CATALOG_CHANGED);
    m.generation--;
    c.caps &= ~N2T_CAP_SESSION_VIEW;
    CHECK(launch(&c, m, NULL) == N2T_MGMT_CODE_LIMIT);
    c.caps |= N2T_CAP_SESSION_VIEW;
    r.private_id = 1;
    CHECK(launch(&c, m, NULL) == N2T_MGMT_CODE_LIMIT);
    r.private_id = 0;
    r.expires = 1;
    CHECK(launch(&c, m, NULL) == N2T_MGMT_CODE_LIMIT);
    r.expires = 0;
    m.name = text("custom");
    CHECK(launch(&c, m, NULL) == N2T_MGMT_CODE_LIMIT);
    m.name = text(NULL);
    m.argv = launch_args(picker, (const char *[]){"--", "https://example.org", NULL});
    CHECK(launch(&c, m, NULL) == N2T_MGMT_CODE_LIMIT);
    m.argv = (n2t_bytes){0};
    auth.grant.pin_on_launch = auth.grant.detach = true;
    m.mode = N2T_VIEW_MODE_NONE;
    m.persistent = 1;
    CHECK(launch(&c, m, NULL) == N2T_MGMT_CODE_LIMIT && !r.pinned && !r.leases);
    r.pinned = true;
    CHECK(!launch(&c, m, NULL) && !r.leases && r.pinned);
    m.mode = N2T_VIEW_MODE_WRITER;
    m.persistent = 0;
    CHECK(!launch(&c, m, NULL) && r.leases && r.pinned && !c.dead);
    free(r.leases);

    /* A picker reselecting an open tab must be able to reclaim its writer lease. */
    n2t_desktop desktop = {.id = 2, .manager = c.id};
    admission viewer = {.grant.view_id = 3};
    client output = {.id = 4, .desktop = &desktop, .auth = &viewer, .ready = true, .server = &server};
    server.clients = &output;
    c.output_id = output.id;
    c.desktop_id = desktop.id;
    c.caps |= N2T_CAP_DESKTOP_LAYOUT;
    auth.grant.desktop_view_id = viewer.grant.view_id;
    lease writer = {.view_id = viewer.grant.view_id, .client_id = output.id, .desktop = true,
                    .mode = N2T_VIEW_MODE_WRITER, .confirmed = true, .token = {42}};
    r.leases = &writer;
    n2t_server_desktop_handoff(&server, viewer.grant.view_id, session.session_id, auth.grant.view_id);
    c.limit = 64;
    CHECK(acquire(&c, &r, 1, writer.mode, NULL, text(NULL), false) == N2T_MGMT_CODE_LIMIT);
    CHECK(writer.handoff == auth.grant.view_id && writer.client_id == output.id && writer.token[0] == 42);
    c.limit = 4096;
    CHECK(!acquire(&c, &r, 2, writer.mode, &writer, text(NULL), false));
    CHECK(writer.handoff == auth.grant.view_id);
    CHECK(!acquire(&c, &r, 3, writer.mode, NULL, text(NULL), false) && !writer.handoff);
    CHECK(acquire(&c, &r, 4, writer.mode, NULL, text(NULL), false) == N2T_MGMT_CODE_CONFLICT);
    CHECK(!launch(&c, m, NULL) && r.leases == &writer && !writer.handoff && !writer.next);

    /* Same unnamed request from the tabs manager must reach the new-room limit. */
    m.plugin_id = app.launch.plugin_id = text("term");
    m.cwd = app.launch.cwd = text("/");
    app.term_dir = "/";
    auth.grant.control_only = false;
    CHECK(!launch(&c, m, NULL));
    auth.grant.history_id = 1;
    CHECK(launch(&c, m, NULL) == N2T_MGMT_CODE_LIMIT);
#ifdef __linux__
    n2t_surface surface = {.surface_id = 1, .generation = 1, .width = 8, .height = 8};
    view leaf = {.surface = &surface, .room = &r};
    output.views = &leaf;
    desktop.size = (n2t_desktop_output_size){8, 8, 1};
    desktop.current = (layout){.count = 1, .focus = {1, 1, 1}, .stack = {{
        .id = 1, .surface_id = 1, .mode = N2T_VIEW_MODE_WRITER,
        .dst_w = 8, .dst_h = 8, .clip_w = 8, .clip_h = 8}}};
    CHECK(!n2t_sharing_set_client(&r.sharing, output.id, N2T_CLIENT_ROLE_VIEWER, 0, 0));
    CHECK(!n2t_sharing_attach(&r.sharing, 1, output.id));
    app.pid = getpid();
    pid_t shell = fork();
    CHECK(shell >= 0);
    if (!shell) {
        CHECK(setsid() > 0);
        execl("/bin/sh", "sh", "-c", "cd /tmp && kill -STOP $$", (char *)NULL);
        _exit(1);
    }
    int status;
    CHECK(waitpid(shell, &status, WUNTRACED) == shell && WIFSTOPPED(status));
    server.cfg.max_clients = server.cfg.max_sessions = 2;
    server.supervisor.spawn = check_term_spawn;
    expected = (struct term_expectation){.dir = "/tmp", .args = (const char *[]){NULL}};
    server.supervisor.context = &expected;
    CHECK(launch(&c, m, NULL) == N2T_MGMT_CODE_INCOMPATIBLE);
    CHECK(server.clients != &output && server.clients->dead);
    writer.confirmed = false;
    CHECK(!focused_term_directory(&c, dir));
    server.rooms = NULL;
    free_client(server.clients);
    n2t_session_store_destroy(&server.store);
    CHECK(!kill(shell, SIGCONT) && waitpid(shell, &status, 0) == shell);
    n2t_sharing_free(&r.sharing);
#endif
    n2t_frame_writer_free(&c.writer);
}

static void test_lease_result(void)
{
    admission auth = {.grant = {.view_id = 1, .desktop_view_id = 2, .timed = true}};
    admission viewer = {.grant.view_id = 2};
    admission control = {.grant = {.view_id = 3, .control_only = true}};
    client old = {.id = 3, .auth = &control};
    n2t_desktop desktop = {.id = 2, .manager = 1};
    client output = {.id = 2, .auth = &viewer, .desktop = &desktop, .ready = true, .next = &old};
    process app = {.published = true};
    n2t_session session = {.session_id = 1, .name = "live"};
    room r = {.app = &app, .session = &session};
    n2t_server server = {.rooms = &r, .clients = &output, .grants = &auth};
    r.server = output.server = old.server = &server;
    client c = {.id = 1, .auth = &auth, .server = &server, .desktop_id = desktop.id,
                .output_id = output.id, .caps = N2T_CAP_DESKTOP_LAYOUT, .limit = 4096};
    CHECK(!n2t_frame_writer_init(&c.writer, 1));
    CHECK(acquire(&c, &r, 1, N2T_VIEW_MODE_WRITER, NULL, text(NULL), false) == N2T_MGMT_CODE_INTERNAL);
    CHECK(c.dead && !r.leases && !desktop.dirty);

    lease writer = {.view_id = viewer.grant.view_id, .client_id = output.id, .desktop = true,
                    .mode = N2T_VIEW_MODE_WRITER, .deadline = test_ms + 1000, .token = {42}};
    r.leases = &writer;
    n2t_server_desktop_handoff(&server, viewer.grant.view_id, session.session_id, auth.grant.view_id);
    for (unsigned i = 0; i < 2; ++i) {
        c.dead = false;
        CHECK(acquire(&c, &r, 2, writer.mode, i ? &writer : NULL, text(NULL), false) ==
              N2T_MGMT_CODE_INTERNAL);
        CHECK(c.dead && !desktop.dirty && !writer.confirmed && writer.deadline == test_ms + 1000);
        CHECK(writer.handoff == auth.grant.view_id && writer.client_id == output.id && writer.token[0] == 42);
    }

    writer.client_id = old.id;
    writer.view_id = control.grant.view_id;
    writer.desktop = false;
    CHECK(n2t_server_desktop_bootstrap(&server, viewer.grant.view_id, auth.grant.view_id,
                                       old.id, session.session_id, r.uuid));
    c.dead = false;
    CHECK(acquire(&c, &r, 3, writer.mode, NULL, text(NULL), false) == N2T_MGMT_CODE_INTERNAL);
    CHECK(c.dead && !old.dead && auth.status.bootstrap == old.id && writer.client_id == old.id);
    CHECK(!writer.desktop && writer.view_id == control.grant.view_id && writer.handoff == auth.grant.view_id);
    CHECK(!writer.confirmed && writer.deadline == test_ms + 1000 && !desktop.dirty);
    n2t_frame_writer_free(&c.writer);
}

static void test_direct_lease(bool shm)
{
    admission auth = {.grant = {.view_id = 1, .timed = true, .raw = true}};
    client c = {.id = 1, .auth = &auth, .limit = 4096};
    client owner = {.id = 2, .role = N2T_CLIENT_ROLE_PLUGIN, .limit = 4096, .next = &c,
                    .caps = N2T_CAP_VISIBILITY};
    n2t_server server = {.clients = &owner, .cfg.max_surfaces = 1, .list_bytes = 4};
    c.server = owner.server = &server;
    CHECK(!n2t_frame_writer_init(&owner.writer, OUTPUT_LIMIT));
    room *r;
    CHECK(!new_room(&owner, "live", NULL, &r));
    CHECK(!create_surface(r, &owner, (n2t_surface_create){0, 256, 256, 1}));
    n2t_buf_clear(outbox(&owner));
    n2t_surface *f = r->surfaces->surface;
    f->committed_seq = 1;
    history slot = {.revision = 7, .pending = true, .dir = -1};
    process app = {.continuation = &slot};
    r->app = &app;
    r->expires = test_ms + 1000;
    for (unsigned i = 0; i < 2; ++i) {
        /* In the second case the reply, configure and title fit, but the commit does not. */
        size_t limit = N2T_HEADER_SIZE + 22 + row_size(describe(r)) + 24 + 2 * N2T_HEADER_SIZE + 16;
        CHECK(!n2t_frame_writer_init(&c.writer, i ? limit : OUTPUT_LIMIT));
        fail_view = !i;
        CHECK(acquire(&c, r, 1, N2T_VIEW_MODE_WRITER, NULL, text(NULL), false) == N2T_MGMT_CODE_INTERNAL);
        CHECK(!fail_view && c.dead == !!i && !outbox(&c)->len && !c.views && !r->leases);
        CHECK(!outbox(&owner)->len && !c.attaching);
        CHECK(!r->session->attachments && slot.pending && slot.revision == 7 && !app.published);
        CHECK(r->expires == test_ms + 1000);
        n2t_frame_writer_free(&c.writer);
        c.dead = false;
    }
    r->app = NULL;
    if (shm) {
        f->committed.rgba = n2t_pixels_alloc(SHM_THRESHOLD);
        CHECK(f->committed.rgba);
        c.caps = N2T_CAP_SHM | N2T_CAP_SHM_REPLAY;
    }
    for (unsigned mode = N2T_VIEW_MODE_WRITER; mode <= N2T_VIEW_MODE_SPECTATOR; ++mode) {
        CHECK(!n2t_frame_writer_init(&c.writer, OUTPUT_LIMIT));
        CHECK(!acquire(&c, r, 2, mode, NULL, text(NULL), false));
        CHECK(c.views && c.in_flight && !flush(&c, false));
        CHECK(!shm || server.shm_bytes == SHM_THRESHOLD);
        r->leases->deadline = test_ms;
        service_management(&server, 0, false);
        CHECK(!r->leases && !c.views && !c.in_flight && !c.dead && !server.shm_bytes);
        n2t_header h;
        CHECK(n2t_decode_header(&h, n2t_buf_peek(outbox(&c)), outbox(&c)->len) == N2T_HEADER_SIZE);
        CHECK(h.opcode == N2T_OP_SESSION_VIEW_REPLY && outbox(&c)->len == N2T_HEADER_SIZE + h.payload_len);
        n2t_frame_writer_free(&c.writer);
    }
    destroy_surface(r, f);
    destroy_room(&server.rooms);
    n2t_frame_writer_free(&owner.writer);
}

static void test_rename_result(void)
{
    admission auth = {.grant = {.rename = true, .persist = true}};
    process app = {.published = true};
    room r = {.app = &app, .auto_named = true};
    client watcher = {.auth = &auth, .watch = 1, .limit = 4096};
    n2t_server server = {.rooms = &r, .clients = &watcher};
    r.server = watcher.server = &server;
    CHECK(!n2t_session_store_create(&server.store, "old", &r.session));
    r.session->managed = true;
    n2t_session *raw;
    CHECK(!n2t_session_store_create(&server.store, "old", &raw));
    CHECK(n2t_session_find_by_name(&server.store, "old") == raw);
    CHECK(n2t_session_store_create(&server.store, "old", &raw) == -EEXIST);
    CHECK(!n2t_session_store_create(&server.store, "new", &raw));
    app.recipe = save_recipe((n2t_session_launch){.plugin_id = text("term"), .name = text("old")});
    CHECK(app.recipe.data && n2t_decode_session_launch(&app.launch, app.recipe.data,
                                                      app.recipe.len) == (int)app.recipe.len);
    const uint8_t *saved = app.recipe.data;
    const char *label = app.launch.name.data;
    n2t_session_rename q = {.request_id = 1, .name = text("new")};
    client failed = {.server = &server, .auth = &auth, .limit = 4096};
    CHECK(!n2t_frame_writer_init(&watcher.writer, OUTPUT_LIMIT));
    CHECK(!n2t_frame_writer_init(&failed.writer, 1));
    CHECK(rename_room(&failed, &r, q) == N2T_MGMT_CODE_INTERNAL && failed.dead);
    CHECK(r.auto_named && !strcmp(r.session->name, "old") && !watcher.sequence);
    CHECK(app.recipe.data == saved && app.launch.name.data == label && !memcmp(label, "old", 3));
    CHECK(!rename_room(&watcher, &r, q) && !r.auto_named && watcher.sequence == 1);
    CHECK(!strcmp(r.session->name, "new") && !memcmp(app.launch.name.data, "new", 3));
    n2t_header h;
    n2t_buf *box = outbox(&watcher);
    CHECK(n2t_decode_header(&h, n2t_buf_peek(box), box->len) == N2T_HEADER_SIZE);
    CHECK(h.opcode == N2T_OP_SESSION_RESULT && !n2t_buf_consume(box, N2T_HEADER_SIZE));
    n2t_session_result reply;
    n2t_managed_info row;
    CHECK(n2t_decode_session_result(&reply, n2t_buf_peek(box), box->len) == (int)h.payload_len);
    CHECK(n2t_decode_managed_info(&row, reply.row.data, reply.row.len) == (int)reply.row.len);
    CHECK(row.name.len == 3 && !memcmp(row.name.data, "new", 3));
    CHECK(!n2t_buf_consume(box, h.payload_len));
    CHECK(n2t_decode_header(&h, n2t_buf_peek(box), box->len) == N2T_HEADER_SIZE);
    CHECK(h.opcode == N2T_OP_SESSION_EVENT);
    ++q.request_id;
    CHECK(!rename_room(&watcher, &r, q) && watcher.sequence == 1);
    CHECK(managed_by_name(&server, "new") == r.session && n2t_session_find_by_name(&server.store, "new") == raw);

    n2t_request toggle = {.id = 3, .session = r.session->session_id, .launch = {r.uuid, 16},
                          .caps = N2T_CAP_SESSION_MANAGE,
                          .body.session_set_persist.action = N2T_PERSIST_ACTION_TOGGLE};
    failed.caps = watcher.caps = toggle.caps;
    failed.dead = false;
    r.expires = test_ms + 1000;
    n2t_buf_clear(box);
    CHECK(execute_request(&failed, N2T_OP_SESSION_SET_PERSIST, &toggle) == N2T_MGMT_CODE_INTERNAL);
    CHECK(failed.dead && !r.pinned && r.expires == test_ms + 1000 && !box->len && watcher.sequence == 1);
    CHECK(!execute_request(&watcher, N2T_OP_SESSION_SET_PERSIST, &toggle));
    CHECK(r.pinned && !r.expires && watcher.sequence == 2);
    CHECK(n2t_decode_header(&h, n2t_buf_peek(box), box->len) == N2T_HEADER_SIZE);
    CHECK(h.opcode == N2T_OP_SESSION_RESULT && !n2t_buf_consume(box, N2T_HEADER_SIZE + h.payload_len));
    CHECK(n2t_decode_header(&h, n2t_buf_peek(box), box->len) == N2T_HEADER_SIZE);
    CHECK(h.opcode == N2T_OP_SESSION_EVENT);
    free((void *)app.recipe.data);
    n2t_session_store_destroy(&server.store);
    n2t_frame_writer_free(&failed.writer);
    n2t_frame_writer_free(&watcher.writer);
}

static void test_private_session_limit(void)
{
    n2t_server server = {.cfg.max_sessions = 2, .list_bytes = 4};
    client c = {.server = &server, .role = N2T_CLIENT_ROLE_PLUGIN, .id = 1, .limit = 20};
    CHECK(!n2t_frame_writer_init(&c.writer, OUTPUT_LIMIT));
    uint8_t body[12];
    n2t_session_create create = {0, text("test")};
    CHECK(n2t_encode_session_create(body, sizeof body, &create) == sizeof body);
    CHECK(!control(&c, N2T_OP_SESSION_CREATE, body, sizeof body) && server.list_bytes == c.limit);
    c.desktop_id = 1;
    CHECK(!control(&c, N2T_OP_SESSION_CREATE, body, sizeof body) && !c.dead);
    CHECK(c.producer && !c.producer->session->name && server.list_bytes == c.limit);
    CHECK(n2t_session_store_list(&server.store, NULL, 0) == 1);
    CHECK(control(&c, N2T_OP_SESSION_CREATE, body, sizeof body) == -ENOSPC);
    while (server.rooms)
        destroy_room(&server.rooms);
    n2t_frame_writer_free(&c.writer);
}

static void test_desktop_limit(void)
{
    n2t_desktop desktop = {.id = 1, .manager = 2};
    admission auth = {0};
    client owner = {.id = 2, .role = N2T_CLIENT_ROLE_PLUGIN, .limit = N2T_MAX_PAYLOAD_LEN,
                    .output_id = 1, .desktop_id = 1};
    client output = {.id = 1, .desktop = &desktop, .auth = &auth, .next = &owner};
    room other = {.private_id = 1}, r = {.private_id = 1, .next = &other};
    n2t_server server = {.clients = &output, .rooms = &r, .cfg.max_surfaces = 1024};
    owner.server = output.server = r.server = other.server = &server;
    CHECK(!n2t_frame_writer_init(&owner.writer, OUTPUT_LIMIT));
    CHECK(!n2t_session_store_create(&server.store, NULL, &r.session));
    CHECK(!n2t_session_store_create(&server.store, NULL, &other.session));
    n2t_surface_create m = {0, 1, 1, 1};
    CHECK(!create_surface(&other, &owner, m));
    for (unsigned i = 1; i < 512; ++i)
        CHECK(!create_surface(&r, &owner, m));
    CHECK(create_surface(&r, &owner, m) == -ENOSPC);
    CHECK(server.num_surfaces == 512 && n2t_session_surface_ids(r.session, NULL, 0) == 511);
    n2t_buf_clear(outbox(&owner));
    desktop_event(&output);
    CHECK(!output.dead && !owner.dead && outbox(&owner)->len);
    for (room *it = server.rooms; it; it = it->next)
        while (it->surfaces) {
            owned *node = it->surfaces;
            it->surfaces = node->next;
            free(node);
        }
    n2t_session_store_destroy(&server.store);
    n2t_frame_writer_free(&owner.writer);
    puts("PASS desktop source limit across rooms");
}

static void test_window_preview(void)
{
    admission auth = {.grant.control_only = true};
    client manager = {.id = 1, .auth = &auth, .window = 7};
    client viewer = {.id = 2, .window = 7, .role = N2T_CLIENT_ROLE_VIEWER, .limit = 4096,
                     .next = &manager};
    client owner = {.id = 3, .role = N2T_CLIENT_ROLE_PLUGIN, .limit = 4096, .next = &viewer};
    lease grant = {.client_id = manager.id, .mode = N2T_VIEW_MODE_PREVIEW, .confirmed = true};
    process app = {.published = true};
    room other = {.app = &app, .leases = &grant};
    room r = {.app = &app, .leases = &grant, .next = &other};
    n2t_server server = {.clients = &owner, .rooms = &r, .cfg.max_surfaces = 2};
    r.server = other.server = viewer.server = owner.server = &server;
    CHECK(!n2t_session_store_create(&server.store, NULL, &r.session));
    CHECK(!n2t_session_store_create(&server.store, NULL, &other.session));
    CHECK(!n2t_frame_writer_init(&viewer.writer, OUTPUT_LIMIT));
    CHECK(!n2t_frame_writer_init(&owner.writer, OUTPUT_LIMIT));
    uint8_t ro = 1;
    CHECK(!session_request(&r, &viewer, N2T_OP_SESSION_ATTACH, &ro, 1));
    CHECK(!session_request(&r, &viewer, N2T_OP_SESSION_ATTACH, &ro, 1));
    n2t_surface_create m = {0, 8, 8, 1};
    CHECK(!create_surface(&other, &owner, m) && !viewer.views && !outbox(&viewer)->len);
    for (unsigned i = 0; i < 2; ++i) {
        CHECK(!create_surface(&r, &owner, m));
        view *v = find_view(&viewer, r.surfaces->surface);
        CHECK(v && v->attachment == &v->credit && !n2t_session_attachment(r.session, viewer.id, 0));
        CHECK(outbox(&viewer)->len && !viewer.dead);
        destroy_surface(&r, r.surfaces->surface);
        CHECK(!viewer.views);
        n2t_buf_clear(outbox(&viewer));
    }
    CHECK(!session_request(&r, &viewer, N2T_OP_SESSION_DETACH, NULL, 0));
    CHECK(!receives_surfaces(&r, &viewer));
    CHECK(!session_request(&r, &viewer, N2T_OP_SESSION_ATTACH, &ro, 1));
    grant.confirmed = false;
    CHECK(!receives_surfaces(&r, &viewer));
    detach_presentation(&r, &manager);
    grant.confirmed = true;
    CHECK(!create_surface(&r, &owner, m) && !viewer.views && !outbox(&viewer)->len);

    /* A timed writer can move while the old window still has a configure queued. */
    other.leases = NULL;
    auth.grant.timed = true;
    auth.grant.view_id = grant.view_id = 7;
    grant.mode = N2T_VIEW_MODE_WRITER;
    grant.deadline = test_ms + 1000;
    client replacement = {.id = 4, .server = &server, .auth = &auth, .limit = 4096,
                          .caps = N2T_CAP_SESSION_VIEW};
    CHECK(!n2t_frame_writer_init(&replacement.writer, 1));
    n2t_request renew = {.id = 1, .session = r.session->session_id, .launch = {r.uuid, 16},
                         .caps = N2T_CAP_SESSION_VIEW, .body.session_renew = {
                             .lease = {grant.token, sizeof grant.token}, .mode = grant.mode}};
    for (unsigned closing = 0; closing < 2; ++closing) {
        manager.dead = manager.closing = false;
        grant.client_id = manager.id;
        grant.rebound = false;
        CHECK(presentation(&r, &viewer) == grant.mode && !join(&r, &viewer, false));
        CHECK(viewer.views && receives_surfaces(&r, &viewer) && outbox(&viewer)->len);
        if (!closing) {
            size_t queued = outbox(&viewer)->len;
            CHECK(execute_request(&replacement, N2T_OP_SESSION_RENEW, &renew) == N2T_MGMT_CODE_INTERNAL);
            CHECK(replacement.dead && !manager.dead && !grant.rebound && grant.client_id == manager.id);
            CHECK(grant.confirmed && grant.deadline == test_ms + 1000 && viewer.views &&
                  receives_surfaces(&r, &viewer) && outbox(&viewer)->len == queued);
            n2t_frame_writer_free(&replacement.writer);
            CHECK(!n2t_frame_writer_init(&replacement.writer, OUTPUT_LIMIT));
            replacement.dead = false;
        }
        manager.closing = closing;
        CHECK(!execute_request(&replacement, N2T_OP_SESSION_RENEW, &renew));
        CHECK(manager.dead && grant.rebound && grant.client_id == replacement.id);
        CHECK(!viewer.dead && !viewer.views && !outbox(&viewer)->len && !receives_surfaces(&r, &viewer));
    }
    n2t_frame_writer_free(&replacement.writer);
    destroy_surface(&r, r.surfaces->surface);
    destroy_surface(&other, other.surfaces->surface);
    n2t_sharing_free(&r.sharing);
    n2t_sharing_free(&other.sharing);
    n2t_session_store_destroy(&server.store);
    n2t_frame_writer_free(&owner.writer);
    n2t_frame_writer_free(&viewer.writer);
}

static void test_window_withdrawal(bool shm)
{
    enum { STOP, CONTROL_EOF, CONTROL_DEAD, LIVE_CONFIGURE, LIVE_TITLE, GONE_CONFIGURE, GONE_TITLE,
           OVERFLOW, BEFORE_FD, AFTER_FD, LIVE_FD };
    for (unsigned scenario = STOP; scenario <= (shm ? LIVE_FD : OVERFLOW); ++scenario) {
        admission auth = {.grant = {.view_id = 7, .control_only = true, .timed = true}};
        client manager = {.id = 1, .auth = &auth, .window = 7, .limit = 4096};
        client v = {.id = 2, .window = 7, .role = N2T_CLIENT_ROLE_VIEWER, .limit = 4096,
                    .ready = true, .next = &manager};
        client owner = {.id = 3, .role = N2T_CLIENT_ROLE_PLUGIN, .limit = 4096, .next = &v};
        n2t_server server = {.clients = &owner, .cfg.max_surfaces = 2, .list_bytes = 4};
        manager.server = v.server = owner.server = &server;
        CHECK(!n2t_frame_writer_init(&owner.writer, OUTPUT_LIMIT));
        CHECK(!n2t_frame_writer_init(&manager.writer, OUTPUT_LIMIT));
        CHECK(!n2t_frame_writer_init(&v.writer, OUTPUT_LIMIT));
        CHECK(!n2t_frame_reader_init(&received, OUTPUT_LIMIT));
        process *app = calloc(1, sizeof *app);
        CHECK(app);
        app->published = true;
        app->stderr_fd = -1;
        room *raw = NULL, *managed;
        if (scenario == STOP)
            CHECK(!new_room(&owner, "same", NULL, &raw));
        CHECK(!new_room(&owner, "same", app, &managed));
        if (scenario != STOP)
            CHECK(!new_room(&owner, "same", NULL, &raw));
        /* Allocate surfaces in reverse order so each ID aliases the other room. */
        for (room *r = server.rooms; r; r = r->next)
            CHECK(!create_surface(r, &owner, (n2t_surface_create){0, 8, 8, 1}));
        uint32_t sid = managed->session->session_id, other = raw->session->session_id;
        CHECK(sid == raw->session->root_surface_id && other == managed->session->root_surface_id);
        lease grant = {.client_id = manager.id, .view_id = 7, .mode = N2T_VIEW_MODE_WRITER,
                       .confirmed = true, .deadline = test_ms + 1000};
        managed->leases = &grant;
        CHECK(!control(&v, N2T_OP_SESSION_LIST, NULL, 0));
        uint8_t ro = 0;
        CHECK(!dispatch(&v, (n2t_header){1, N2T_OP_SESSION_ATTACH, 0, sid}, &ro, 1));
        CHECK(v.views && v.views->room == managed && !v.views->next);
        CHECK(!n2t_session_attachment(raw->session, v.id, 0));
        CHECK(!join(raw, &v, false));
        if (scenario >= LIVE_CONFIGURE && scenario <= GONE_TITLE) {
            bool live = scenario == LIVE_CONFIGURE || scenario == LIVE_TITLE;
            n2t_surface *f = (live ? raw : managed)->surfaces->surface;
            n2t_buf_clear(outbox(&v));
            if (scenario == LIVE_TITLE || scenario == GONE_TITLE) {
                CHECK(!n2t_scene_set_title(f, text("window")));
                send_title(&v, f);
            } else
                send_geometry(&v, f);
            uint8_t frame[64];
            size_t len = outbox(&v)->len;
            CHECK(len <= sizeof frame);
            memcpy(frame, n2t_buf_peek(outbox(&v)), len);
            write_limit = N2T_HEADER_SIZE + 1;
            CHECK(flush(&v, true) && v.partial);
            write_limit = SIZE_MAX;
            manager.dead = true;
            CHECK(flush(&v, true) == live);
            CHECK(v.views && v.views->room == raw && !v.views->next);
            if (live) {
                CHECK(!v.dead && !v.partial && !outbox(&v)->len);
                CHECK(received.buf.len == len && !memcmp(n2t_buf_peek(&received.buf), frame, len));
            } else
                CHECK(v.dead && received.buf.len == N2T_HEADER_SIZE + 1);
            goto cleanup;
        }
        for (room *r = server.rooms; r; r = r->next) {
            n2t_share_policy policy = {0};
            n2t_event_publish event = {text("topic"), {0}};
            SEND(&v, SHARE_POLICY, r->session->session_id, share_policy, &policy);
            SEND(&v, EVENT_PUBLISH, r->session->session_id, event_publish, &event);
        }
        CHECK(!flush(&v, false));
        if (scenario == STOP) {
            stop_process(managed, N2T_END_REASON_STOPPED, NULL, 0);
            CHECK(!receives_surfaces(managed, &v) && !grant.client_id);
        } else if (scenario == CONTROL_EOF) {
            n2t_transport *peer;
            CHECK(!n2t_transport_socketpair(&manager.transport, &peer));
            SEND(&manager, PONG, 0, pong, &(n2t_pong){1});
            CHECK(!shutdown(n2t_transport_get_fd(peer), SHUT_WR));
            read_client(&manager);
            CHECK(manager.closing && !manager.dead && outbox(&manager)->len);
            n2t_transport_destroy(peer);
            n2t_transport_destroy(manager.transport);
        } else if (scenario == CONTROL_DEAD)
            manager.dead = true;
        else {
            if (scenario >= BEFORE_FD) {
                n2t_buf_clear(outbox(&v));
                v.caps = N2T_CAP_SHM | N2T_CAP_SHM_REPLAY;
                room *source = scenario == LIVE_FD ? raw : managed;
                view *s = find_view(&v, source->surfaces->surface);
                CHECK(s);
                s->replay_size = (n2t_scene_extent){256, 256};
                s->replay.count = 1;
                s->replay.rects[0] = (n2t_scene_rect){0, 0, 256, 256};
                s->replay_seq = 1;
                s->replay_rgba = n2t_pixels_alloc(SHM_THRESHOLD);
                CHECK(s->replay_rgba && replay_shm(&v, s));
                CHECK(flush(&v, true) && v.partial);
            }
            /* An unrelated expiry overflows the presentation's watching control. */
            auth.grant.raw = true;
            manager.watch = 1;
            CHECK(!n2t_buf_reserve(outbox(&manager), HIGH_WATER + 1));
            outbox(&manager)->len = HIGH_WATER + 1;
            raw->leases = calloc(1, sizeof *raw->leases);
            CHECK(raw->leases);
            tick_fd = scenario == AFTER_FD;
            raw->leases->deadline = test_ms + tick_fd;
            raw->leases->mode = N2T_VIEW_MODE_SPECTATOR;
            track_deadline(&server, raw->leases);
            CHECK(flush(&v, true) == (scenario == OVERFLOW || scenario == LIVE_FD));
            CHECK(!raw->leases && manager.dead && !manager.window && !tick_fd);
        }
        if (scenario < OVERFLOW)
            CHECK(!flush(&v, false));
        CHECK(!receives_surfaces(managed, &v) && !grant.client_id);
        CHECK(grant.deadline == test_ms + 1000 - (scenario == AFTER_FD));
        if (scenario != STOP)
            CHECK(!grant.confirmed);
        CHECK(v.views && v.views->room == raw && !v.views->next);
        if (scenario >= BEFORE_FD) {
            if (scenario == LIVE_FD) {
                n2t_header h;
                const uint8_t *data;
                size_t len;
                CHECK(!v.dead && !v.partial && !outbox(&v)->len);
                CHECK(n2t_frame_reader_pop(&received, &h, &data, &len) == 1);
                CHECK(h.opcode == N2T_OP_SHM_ATTACH && h.target_id == sid);
                CHECK(n2t_frame_reader_pop(&received, &h, &data, &len) == 1);
                CHECK(h.opcode == N2T_OP_SHM_DAMAGE && h.target_id == sid);
                expect_commit(sid, 1);
                CHECK(!received.buf.len);
            } else
                CHECK(v.dead && received.buf.len == N2T_HEADER_SIZE + SHM_ATTACH_BYTES);
            for (unsigned i = 0; i < SHM_SLOTS; ++i)
                if (v.snapshots[i].id) {
                    CHECK((v.snapshots[i].fd < 0) == (scenario != BEFORE_FD));
                    retire_snapshot(&v, &v.snapshots[i]);
                }
            CHECK(!server.shm_bytes);
            goto cleanup;
        }
        CHECK(!v.dead);
        CHECK(flush(&v, true));
        n2t_header h;
        const uint8_t *data;
        size_t len;
        CHECK(n2t_frame_reader_pop(&received, &h, &data, &len) == 1 && h.opcode == N2T_OP_SESSION_LIST_REPLY);
        n2t_session_list_reply list;
        n2t_session_info row;
        CHECK(n2t_decode_session_list_reply(&list, data, len) == (int)len);
        CHECK(n2t_decode_session_info(&row, list.sessions.data, list.sessions.len) == (int)list.sessions.len);
        CHECK(row.session_id == other);
        uint16_t ops[] = {N2T_OP_SURFACE_CONFIGURE, N2T_OP_SURFACE_TITLE, N2T_OP_SHARE_POLICY,
                          N2T_OP_EVENT_PUBLISH, N2T_OP_SURFACE_DESTROY};
        for (unsigned i = 0; i < (scenario == STOP ? 5u : 4u); ++i) {
            CHECK(n2t_frame_reader_pop(&received, &h, &data, &len) == 1 && h.opcode == ops[i]);
            CHECK(h.target_id == (i < 2 ? sid : other));
        }
        CHECK(!received.buf.len);
cleanup:
        managed->leases = NULL;
        while (server.rooms) {
            destroy_surface(server.rooms, server.rooms->surfaces->surface);
            destroy_room(&server.rooms);
        }
        n2t_frame_reader_free(&received);
        n2t_frame_writer_free(&v.writer);
        n2t_frame_writer_free(&manager.writer);
        n2t_frame_writer_free(&owner.writer);
    }
}

static void test_preview_visibility(void)
{
    n2t_surface card = {.surface_id = 1, .owner_client_id = 2, .width = 8, .height = 8};
    owned node = {.surface = &card, .visibility = -1};
    client owner = {.id = 2, .caps = N2T_CAP_VISIBILITY, .limit = 4096};
    n2t_desktop desktop = {.id = 1};
    admission auth = {0};
    client output = {.desktop = &desktop, .auth = &auth, .next = &owner};
    n2t_server server = {.clients = &output};
    n2t_session session = {0};
    room r = {.private_id = 1, .server = &server, .surfaces = &node, .session = &session};
    output.server = &server;
    CHECK(!n2t_frame_writer_init(&owner.writer, OUTPUT_LIMIT));
    CHECK(!reserve_node(&output, &r, &card, false));
    finish_nodes(&output, false);
    CHECK(!outbox(&owner)->len && !output.views);

    desktop.current.layers = 1;
    desktop.size.width = desktop.size.height = 8;
    desktop.current.stack[0] = (n2t_desktop_placement){.surface_id = 1, .mode = N2T_VIEW_MODE_PREVIEW,
        .dst_w = 8, .dst_h = 8, .clip_w = 8, .clip_h = 8};
    CHECK(!reserve_node(&output, &r, &card, false));
    finish_nodes(&output, true);
    update_desktop_visibility(&output);
    CHECK(node.visibility == 1 && outbox(&owner)->len == N2T_HEADER_SIZE + 1);
    n2t_buf_clear(outbox(&owner));
    desktop.current.stack[0].mode = N2T_VIEW_MODE_SPECTATOR;
    finish_nodes(&output, true);
    update_desktop_visibility(&output);
    CHECK(!outbox(&owner)->len);
    n2t_surface child = {.surface_id = 3, .owner_client_id = 2, .width = 2, .height = 2};
    owned embedded = {.surface = &child, .visibility = -1};
    node.next = &embedded;
    for (int i = 0; i < 3; ++i) {
        n2t_compose_embed pos = {3, i == 1 ? 8 : 7, 0, 2, 2, 0};
        CHECK(!n2t_scene_embed(&card, &child, &pos));
        CHECK(!reserve_node(&output, &r, &child, false));
        finish_nodes(&output, true);
        update_desktop_visibility(&output);
        CHECK(embedded.visibility == (i != 1) && outbox(&owner)->len == N2T_HEADER_SIZE + 1);
        n2t_buf_clear(outbox(&owner));
    }
    desktop.current.layers = 0;
    for (view *v = output.views; v; v = v->next)
        v->wanted = false;
    finish_nodes(&output, true);
    CHECK(!output.views && !node.visibility && outbox(&owner)->len == 2 * (N2T_HEADER_SIZE + 1));
    n2t_frame_writer_free(&owner.writer);
}

static void test_desktop_resize_visibility(void)
{
    n2t_desktop desktop = {.id = 1, .size = {12, 8, 1}};
    admission auth = {0};
    client owner = {.id = 2, .caps = N2T_CAP_VISIBILITY, .limit = 4096};
    client output = {.id = 1, .desktop = &desktop, .auth = &auth, .next = &owner, .limit = 4096};
    room r = {.private_id = 1};
    n2t_server server = {.clients = &output, .rooms = &r};
    r.server = output.server = owner.server = &server;
    CHECK(!n2t_frame_writer_init(&owner.writer, OUTPUT_LIMIT));
    CHECK(!n2t_frame_writer_init(&output.writer, OUTPUT_LIMIT));
    CHECK(!n2t_session_store_create(&server.store, NULL, &r.session));
    owned child = {0}, root = {.next = &child};
    r.surfaces = &root;
    CHECK(!n2t_session_add_surface(r.session, 2, &(n2t_surface_create){0, 8, 8, 1}, &root.surface));
    CHECK(!n2t_session_add_surface(r.session, 2, &(n2t_surface_create){0, 2, 2, 1}, &child.surface));
    CHECK(!n2t_scene_embed(root.surface, child.surface,
                           &(n2t_compose_embed){child.surface->surface_id, 8, 0, 2, 2, 0}));
    layout next = {.count = 1, .stack = {{.id = 1, .session_id = r.session->session_id,
        .launch_id = {r.uuid, 16}, .surface_id = root.surface->surface_id,
        .mode = N2T_VIEW_MODE_WRITER, .dst_h = 8, .clip_w = 12, .clip_h = 8}}};
    next.stack[0].dst_w = 16385;
    CHECK(install(&output, &next, N2T_OP_DESKTOP_PLACE, 0) == N2T_MGMT_CODE_INVALID_ARGUMENT);
    next.stack[0].dst_w = 8;
    next.stack[0].dst_h = 16385;
    CHECK(install(&output, &next, N2T_OP_DESKTOP_PLACE, 0) == N2T_MGMT_CODE_INVALID_ARGUMENT);
    next.stack[0].dst_h = 8;
    CHECK(!desktop.revision && !output.views);

    uint8_t cmd[34];
    n2t_draw_blit_surface blit = {.source_id = root.surface->surface_id, .w = 2, .h = 2};
    CHECK(n2t_encode_draw_blit_surface(cmd, sizeof cmd, &blit) == sizeof cmd);
    CHECK(!n2t_scene_draw_list(child.surface, &(n2t_draw_list){{cmd, sizeof cmd}}));
    CHECK(!n2t_scene_commit(child.surface, 1));
    CHECK(!n2t_frame_reader_init(&received, OUTPUT_LIMIT));
    uint32_t previous = 0, previous_root = 0;
    for (unsigned i = 0; i < 3; ++i) {
        next.stack[0].dst_w = i == 1 ? 12 : 8;
        CHECK(!install(&output, &next, N2T_OP_DESKTOP_PLACE, 0));
        CHECK(root.surface->width == next.stack[0].dst_w && child.visibility == (i == 1));
        CHECK(desktop.revision == i + 1 && !desktop.dirty && !output.dead && !owner.dead);
        view *slot = find_view(&output, child.surface);
        CHECK(slot && slot->stream != previous && !slot->remap);
        previous = slot->stream;
        uint32_t source = find_view(&output, root.surface)->stream;
        CHECK(source != previous_root);
        previous_root = source;
        n2t_buf *box = outbox(&output);
        CHECK(!n2t_frame_reader_feed(&received, n2t_buf_peek(box), box->len));
        n2t_buf_clear(box);
        n2t_header h;
        const uint8_t *data;
        size_t len;
        CHECK(n2t_frame_reader_pop(&received, &h, &data, &len) == 1 && h.opcode == N2T_OP_DESKTOP_SCENE);
        CHECK(n2t_frame_reader_pop(&received, &h, &data, &len) == 1 && h.opcode == N2T_OP_DRAW_LIST);
        CHECK(h.target_id == slot->stream);
        n2t_draw_iter it;
        n2t_draw_command draw;
        CHECK(!n2t_draw_iter_init(&it, data, len) && n2t_draw_iter_next(&it, &draw) == 1);
        CHECK(draw.header.opcode == N2T_DRAW_BLIT_SURFACE && draw.body.blit_surface.source_id == source);
        expect_commit(slot->stream, 1);
    }
    n2t_frame_reader_free(&received);
    CHECK(!install(&output, &(layout){0}, 0, 0));
    n2t_sharing_free(&r.sharing);
    n2t_session_store_destroy(&server.store);
    n2t_frame_writer_free(&owner.writer);
    n2t_frame_writer_free(&output.writer);
}

static void test_overlay_demotion(void)
{
    n2t_desktop d = {.id = 1, .size = {8, 8, 1}, .focused = true};
    admission auth = {0};
    client owner = {.id = 2, .limit = 4096};
    client output = {.id = 1, .desktop = &d, .auth = &auth, .next = &owner, .limit = 4096};
    room r = {.private_id = 1};
    n2t_server server = {.clients = &output, .rooms = &r};
    r.server = output.server = owner.server = &server;
    CHECK(!n2t_frame_writer_init(&owner.writer, OUTPUT_LIMIT));
    CHECK(!n2t_frame_writer_init(&output.writer, OUTPUT_LIMIT));
    CHECK(!n2t_session_store_create(&server.store, NULL, &r.session));
    layout next = {.count = 2};
    for (unsigned i = 0; i < 2; ++i) {
        n2t_surface *f;
        CHECK(!n2t_session_add_surface(r.session, owner.id, &(n2t_surface_create){0, 8, 8, 1}, &f));
        next.stack[i] = (n2t_desktop_placement){.id = i + 1, .session_id = r.session->session_id,
            .launch_id = {r.uuid, 16}, .surface_id = f->surface_id, .mode = N2T_VIEW_MODE_WRITER,
            .dst_w = 8, .dst_h = 8, .clip_w = 8, .clip_h = 8};
    }
    next.focus = (target){1, next.stack[0].surface_id, 0};
    for (unsigned scenario = 0; scenario < 3; ++scenario) {
        bool context = scenario == 1, hover = scenario == 2;
        owner.caps = context ? N2T_CAP_INPUT_CONTEXT : 0;
        next.stack[1].overlay = 1;
        CHECK(!install(&output, &next, N2T_OP_DESKTOP_SET_LAYOUT, 0));
        d.keys[0] = 4;
        d.key_count = 1;
        uint8_t body[16];
        n2t_pointer_event pointer = {1, 1, 1, N2T_POINTER_ACTION_PRESS, 0};
        n2t_desktop_input input = {d.revision, d.epoch, N2T_OP_POINTER_EVENT, {body, 0}};
        if (hover)
            pointer.action = N2T_POINTER_ACTION_MOVE;
        for (pointer.button = hover ? 0 : 1; pointer.button <= (hover ? 0 : 2); ++pointer.button) {
            int n = n2t_encode_pointer_event(body, sizeof body, &pointer);
            CHECK(n > 0);
            input.body.len = n;
            CHECK(!desktop_input(&output, input));
        }
        CHECK(d.hover.placement == 2);
        CHECK(hover ? !d.buttons && !d.capture.surface : d.buttons == 3 && d.capture.placement == 2);
        n2t_buf *box = outbox(&owner);
        n2t_buf_clear(box);
        next.stack[1].overlay = 0;
        CHECK(!install(&output, &next, N2T_OP_DESKTOP_SET_LAYOUT, 0));
        CHECK(!d.capture.surface && !d.hover.surface && !d.buttons && !d.capture_epoch);
        CHECK(d.epoch == input.input_epoch && same(d.current.focus, next.focus));
        CHECK(d.key_count == 1 && d.keys[0] == 4 && !output.dead && !owner.dead);
        for (unsigned i = hover ? 2 : 0; i < (context ? 1u : 3u); ++i) {
            n2t_header h;
            CHECK(n2t_decode_header(&h, n2t_buf_peek(box), box->len) == N2T_HEADER_SIZE);
            CHECK(h.target_id == next.stack[1].surface_id && !n2t_buf_consume(box, N2T_HEADER_SIZE));
            if (context) {
                n2t_input_source src;
                CHECK(h.opcode == N2T_OP_INPUT_SOURCE);
                CHECK(n2t_decode_input_source(&src, n2t_buf_peek(box), box->len) > 0 && !src.kind);
            } else {
                n2t_pointer_event event;
                CHECK(h.opcode == N2T_OP_POINTER_EVENT);
                CHECK(n2t_decode_pointer_event(&event, n2t_buf_peek(box), box->len) > 0);
                CHECK(event.action == (i < 2 ? N2T_POINTER_ACTION_RELEASE : N2T_POINTER_ACTION_LEAVE));
                CHECK(event.button == (i < 2 ? i + 1 : 0));
            }
            CHECK(!n2t_buf_consume(box, h.payload_len));
        }
        pointer.button = 1;
        pointer.action = N2T_POINTER_ACTION_RELEASE;
        CHECK(n2t_encode_pointer_event(body, sizeof body, &pointer) == (int)input.body.len);
        CHECK(!desktop_input(&output, input) && !box->len);
        input.revision = d.revision;
        pointer.action = N2T_POINTER_ACTION_PRESS;
        CHECK(n2t_encode_pointer_event(body, sizeof body, &pointer) == (int)input.body.len);
        CHECK(!desktop_input(&output, input) && !box->len && !d.buttons);
    }
    CHECK(!install(&output, &(layout){0}, 0, 0));
    n2t_sharing_free(&r.sharing);
    n2t_session_store_destroy(&server.store);
    n2t_frame_writer_free(&owner.writer);
    n2t_frame_writer_free(&output.writer);
}

static void test_preview_pacing(void)
{
    n2t_desktop desktop = {.id = 1, .current = {.layers = 2, .stack = {
        {.surface_id = 1, .mode = N2T_VIEW_MODE_PREVIEW},
        {.surface_id = 2, .mode = N2T_VIEW_MODE_SPECTATOR}}}};
    n2t_session session = {0};
    room r = {.private_id = 1, .session = &session};
    n2t_surface card = {.surface_id = 1}, live = {.surface_id = 2};
    view fg = {.surface = &live, .room = &r, .stream = 2, .attachment = &fg.credit};
    view preview = {.surface = &card, .room = &r, .stream = 1, .next = &fg,
                    .attachment = &preview.credit};
    fg.credit.max_in_flight = preview.credit.max_in_flight = 4;
    admission auth = {0};
    client c = {.desktop = &desktop, .auth = &auth, .views = &preview,
                .kind = N2T_CONN_RAW, .limit = 4096, .transport = producer.transport,
                .caps = N2T_CAP_DRAW_ZSTD | N2T_CAP_ZSTD | N2T_CAP_REMOTE_REPLAY};
    CHECK(!n2t_frame_writer_init(&c.writer, OUTPUT_LIMIT));
    CHECK(!n2t_frame_reader_init(&received, OUTPUT_LIMIT));
    live.committed_seq = 1;
    deliver(&c, &fg, UPDATE_DRAW, NULL);
    producer.paused = true;
    CHECK(!flush(&c, true));
    uint8_t raw[512], cmd[508], decoded[512];
    char text[478];
    card.committed.draw_payload = raw;
    card.committed.draw_len = sizeof raw;
    for (unsigned i = 1; i <= 32; ++i) {
        memset(text, 'A' + i, sizeof text);
        n2t_draw_text_run run = {.size = 12, .text = {text, sizeof text}};
        CHECK(n2t_encode_draw_text_run(cmd, sizeof cmd, &run) == sizeof cmd);
        CHECK(n2t_encode_draw_list(raw, sizeof raw, &(n2t_draw_list){{cmd, sizeof cmd}}) == sizeof raw);
        card.committed_seq = i;
        deliver(&c, &preview, UPDATE_DRAW, NULL);
        CHECK(preview.dirty && !preview.count);
        if (i == 16) {
            desktop.current.stack[1].mode = N2T_VIEW_MODE_WRITER;
            live.committed_seq = 2;
            deliver(&c, &fg, UPDATE_DRAW, NULL);
        }
    }
    SEND(&c, PONG, 0, pong, &(n2t_pong){42});
    producer.paused = false;
    CHECK(flush(&c, true));
    expect_commit(2, 1);
    expect_commit(2, 2);
    n2t_header h;
    const uint8_t *data;
    size_t len;
    CHECK(n2t_frame_reader_pop(&received, &h, &data, &len) == 1);
    CHECK(h.opcode == N2T_OP_PONG && !received.buf.len);
    refill(&c);
    CHECK(flush(&c, true));
    CHECK(n2t_frame_reader_pop(&received, &h, &data, &len) == 1);
    CHECK(h.opcode == N2T_OP_DRAW_LIST && h.target_id == 1 && h.flags == N2T_FLAG_COMPRESSED_ZSTD);
    CHECK(len > 4 && len < sizeof raw && !memcmp(data, "\0\2\0\0", 4));
    CHECK(n2t_decompress_zstd(decoded, sizeof decoded, data + 4, len - 4) == sizeof raw);
    CHECK(!memcmp(decoded, raw, sizeof raw));
    expect_commit(1, 32);
    CHECK(!received.buf.len && !preview.dirty);

    /* A wide ACK window still permits only one unacknowledged preview. */
    for (unsigned i = 33; i <= 34; ++i) {
        card.committed_seq = i;
        deliver(&c, &preview, UPDATE_DRAW, NULL);
        CHECK(preview.dirty && !outbox(&c)->len);
    }
    CHECK(!acknowledge(&c, &preview, &(n2t_frame_ack){32, 4}));
    refill(&c);
    CHECK(!preview.dirty && preview.count == 1 && preview.sent[0] == 34);
    /* Both cards are ready on drain. The second gets its turn first. */
    CHECK(!acknowledge(&c, &fg, &(n2t_frame_ack){2, 4}));
    desktop.current.stack[1].mode = N2T_VIEW_MODE_PREVIEW;
    live.committed_seq = 3;
    deliver(&c, &fg, UPDATE_DRAW, NULL);
    card.committed_seq = 35;
    deliver(&c, &preview, UPDATE_DRAW, NULL);
    CHECK(flush(&c, true));
    SEND(&c, PONG, 0, pong, &(n2t_pong){43});
    CHECK(!acknowledge(&c, &preview, &(n2t_frame_ack){34, 4}));
    CHECK(fg.dirty && preview.dirty);
    CHECK(flush(&c, true));
    refill(&c);
    CHECK(fg.count == 1 && fg.sent[0] == 3);
    n2t_frame_reader_free(&received);
    n2t_frame_writer_free(&c.writer);
    puts("PASS stalled previews coalesce behind foreground and resume on drain and ACK");
}

enum { DRAIN_DRAW_BYTES = 35 };

static void drain_frame(n2t_surface *surface, uint8_t raw[DRAIN_DRAW_BYTES], unsigned seq)
{
    uint8_t cmd[DRAIN_DRAW_BYTES - 4];
    char ch = 'a' + seq;
    n2t_draw_text_run run = {.x = surface->surface_id, .size = 12, .text = {&ch, 1}};
    CHECK(n2t_encode_draw_text_run(cmd, sizeof cmd, &run) == sizeof cmd);
    CHECK(n2t_encode_draw_list(raw, DRAIN_DRAW_BYTES, &(n2t_draw_list){{cmd, sizeof cmd}}) ==
          DRAIN_DRAW_BYTES);
    surface->committed_seq = seq;
    surface->committed.draw_payload = raw;
    surface->committed.draw_len = DRAIN_DRAW_BYTES;
}

static void expect_scene(view *v, uint64_t seq, const uint8_t expected[DRAIN_DRAW_BYTES])
{
    n2t_header h;
    const uint8_t *data;
    size_t len;
    CHECK(n2t_frame_reader_pop(&received, &h, &data, &len) == 1);
    CHECK(h.opcode == N2T_OP_DRAW_LIST && h.target_id == v->stream && !h.flags);
    CHECK(len == DRAIN_DRAW_BYTES && !memcmp(data, expected, len));
    expect_commit(v->stream, seq);
    CHECK(!received.buf.len);
}

static void test_preview_drain(void)
{
    n2t_server server = {0};
    n2t_session session = {0};
    room r = {.private_id = 1, .session = &session, .server = &server};
    admission auth = {0};
    n2t_desktop desktop[2] = {0};
    client viewers[2] = {0};
    view fg[2], card[2];
    n2t_surface live = {.surface_id = 2}, animation = {.surface_id = 1};
    server.clients = viewers;
    CHECK(!n2t_frame_reader_init(&received, OUTPUT_LIMIT));
    for (unsigned i = 0; i < 2; ++i) {
        desktop[i] = (n2t_desktop){.id = 1, .current = {.layers = 2, .stack = {
            {.surface_id = 1, .mode = N2T_VIEW_MODE_PREVIEW},
            {.surface_id = 2, .mode = N2T_VIEW_MODE_WRITER}}}};
        fg[i] = (view){.surface = &live, .room = &r, .stream = 2, .attachment = &fg[i].credit};
        card[i] = (view){.surface = &animation, .room = &r, .stream = 1,
                         .attachment = &card[i].credit, .next = &fg[i]};
        fg[i].credit.max_in_flight = card[i].credit.max_in_flight = 8;
        viewers[i] = (client){.server = &server, .desktop = &desktop[i], .auth = &auth,
                              .views = &card[i], .kind = N2T_CONN_RAW, .limit = 4096,
                              .next = i ? NULL : &viewers[1]};
        CHECK(!n2t_frame_writer_init(&viewers[i].writer, OUTPUT_LIMIT));
    }

    client *slow = &viewers[0];
    uint8_t live_draw[DRAIN_DRAW_BYTES], card_draw[DRAIN_DRAW_BYTES], other_draw[DRAIN_DRAW_BYTES];
    for (unsigned key = 1; key <= 6; ++key) {
        drain_frame(&live, live_draw, key);
        drain_frame(&animation, card_draw, key);
        for (client *c = server.clients; c; c = c->next) {
            view *typing = find_view(c, &live), *preview = find_view(c, &animation);
            deliver(c, typing, UPDATE_DRAW, NULL);
            CHECK(flush(c, true));
            expect_scene(typing, key, live_draw);
            if (c != slow)
                CHECK(!acknowledge(c, typing, &(n2t_frame_ack){key, 8}));
            if (key < 3)
                continue;
            deliver(c, preview, UPDATE_DRAW, NULL);
            if (c == slow) {
                CHECK(!outbox(c)->len && preview->dirty && !preview->count);
            } else {
                CHECK(flush(c, true));
                expect_scene(preview, key, card_draw);
                CHECK(!acknowledge(c, preview, &(n2t_frame_ack){key, 8}));
            }
        }
        if (key == 2) {
            test_ms += 260;
            CHECK(!acknowledge(slow, &fg[0], &(n2t_frame_ack){1, 8}));
            CHECK(slow->ack_interval == 270 && slow->in_flight == 1 && !defer_preview(slow, &card[0]));
        }
        test_ms += 10;
    }
    CHECK(!acknowledge(slow, &fg[0], &(n2t_frame_ack){6, 8}));
    refill(slow);
    CHECK(flush(slow, true));
    expect_scene(&card[0], 6, card_draw);
    CHECK(!acknowledge(slow, &card[0], &(n2t_frame_ack){6, 8}));

    /* Missing foreground ACKs cannot hold a writable preview forever. */
    drain_frame(&live, live_draw, 7);
    deliver(slow, &fg[0], UPDATE_DRAW, NULL);
    CHECK(flush(slow, true));
    expect_scene(&fg[0], 7, live_draw);
    test_ms += PREVIEW_INTERVAL_MS + 1;
    drain_frame(&animation, card_draw, 7);
    deliver(slow, &card[0], UPDATE_DRAW, NULL);
    CHECK(card[0].dirty && !outbox(slow)->len);
    test_ms += PREVIEW_INTERVAL_MS - 1;
    refill(slow);
    CHECK(card[0].dirty && !outbox(slow)->len);
    /* A different card is next in rotation when the deadline expires. */
    n2t_surface other = {.surface_id = 3};
    drain_frame(&other, other_draw, 7);
    view competing = {.surface = &other, .room = &r, .stream = 3, .attachment = &competing.credit};
    competing.credit.max_in_flight = 1;
    fg[0].next = &competing;
    desktop[0].current.layers = 3;
    desktop[0].current.stack[2] = (n2t_desktop_placement){.surface_id = 3, .mode = N2T_VIEW_MODE_PREVIEW};
    deliver(slow, &competing, UPDATE_DRAW, NULL);
    ++test_ms;
    refill(slow);
    CHECK(flush(slow, true));
    expect_scene(&competing, 7, other_draw);
    CHECK(slow->preview_retry == test_ms && card[0].dirty);
    refill(slow);
    CHECK(!slow->preview_retry);
    write_limit = 5;
    CHECK(flush(slow, true) && slow->partial);
    write_limit = SIZE_MAX;
    uint8_t partial[DRAIN_DRAW_BYTES];
    memcpy(partial, card_draw, sizeof partial);
    drain_frame(&animation, card_draw, 8);
    deliver(slow, &card[0], UPDATE_DRAW, NULL);
    CHECK(card[0].dirty && flush(slow, true) && !slow->partial);
    expect_scene(&card[0], 7, partial);
    CHECK(!acknowledge(slow, &competing, &(n2t_frame_ack){7, 8}));
    CHECK(!acknowledge(slow, &fg[0], &(n2t_frame_ack){7, 8}));
    CHECK(!acknowledge(slow, &card[0], &(n2t_frame_ack){7, 8}));
    refill(slow);
    CHECK(flush(slow, true));
    expect_scene(&card[0], 8, card_draw);

    /* Each ACK arrives with a newer frame already waiting on both cards. */
    desktop[0].current.stack[1].mode = N2T_VIEW_MODE_PREVIEW;
    view *last = &card[0], *next = &fg[0];
    for (unsigned seq = 9; seq <= 20; ++seq) {
        test_ms += PREVIEW_INTERVAL_MS + 1;
        drain_frame(&live, live_draw, seq);
        drain_frame(&animation, card_draw, seq);
        deliver(slow, last, UPDATE_DRAW, NULL);
        deliver(slow, next, UPDATE_DRAW, NULL);
        refill(slow);
        int64_t deadline = slow->preview_retry;
        CHECK(deadline == test_ms + PREVIEW_INTERVAL_MS);
        CHECK(!acknowledge(slow, last, &(n2t_frame_ack){seq - 1, 8}));
        deliver(slow, last, UPDATE_DRAW, NULL);
        CHECK(slow->preview_retry == deadline && !outbox(slow)->len);
        refill(slow);
        CHECK(flush(slow, true));
        expect_scene(next, seq, next == &fg[0] ? live_draw : card_draw);
        view *swap = last;
        last = next;
        next = swap;
    }
    for (unsigned i = 0; i < 2; ++i)
        n2t_frame_writer_free(&viewers[i].writer);
    n2t_frame_reader_free(&received);
    puts("PASS per-viewer ACK drain deferral, foreground latency and preview payloads");
}

static client *connected(pressure_peer *p)
{
    client *c = lookup(budget_server, p->id);
    CHECK(c && !c->dead && !c->closing);
    return c;
}

static void open_peer(pressure_peer *p, uint32_t id, uint8_t role)
{
    int input[2];
    CHECK(!pipe(input));
    /* The write hook leaves the pipe writable without adding input bytes. */
    p->transport = n2t_transport_stdio_open(input[0], input[1]);
    CHECK(p->transport && !n2t_server_add_client(budget_server, p->transport, N2T_CONN_RAW));
    p->input = input[1];
    p->id = id;
    client *c = budget_server->clients;
    c->id = id;
    c->role = role;
    c->caps = N2T_CAP_RASTER_TILE;
    c->ready = true;
    c->deadline = 0;
}

static size_t encode_request(uint8_t *buf, uint16_t op, uint32_t size)
{
    uint16_t flags = op == N2T_OP_FRAME_COMMIT ? N2T_FLAG_END_OF_FRAME : 0;
    n2t_header h = {size, op, flags, budget_surface->surface_id};
    CHECK(n2t_encode_header(buf, N2T_HEADER_SIZE, &h) == N2T_HEADER_SIZE);
    return N2T_HEADER_SIZE + size;
}

static void receive_request(client *c, const uint8_t *buf, size_t size)
{
    unsigned left = READS_PER_TURN;
    c->raster_bytes = 0;
    CHECK(!frames(c, buf, size, true, &left));
}

static void test_raster_half_close(bool timeout, bool pipes)
{
    n2t_server *server = n2t_server_create(&(n2t_server_config){
        .max_clients = 1, .max_surfaces = 1, .max_payload_len = 4096});
    n2t_transport *peer = NULL;
    int input[2], output[2];
    producer = (pressure_peer){0};
    CHECK(server);
    if (pipes) {
        CHECK(!pipe(input) && !pipe(output));
        producer.transport = n2t_transport_stdio_open(input[0], output[1]);
        CHECK(producer.transport);
    } else {
        CHECK(!n2t_transport_socketpair(&producer.transport, &peer));
    }
    CHECK(!n2t_server_add_client(server, producer.transport, N2T_CONN_RAW));
    CHECK(!n2t_frame_reader_init(&received, OUTPUT_LIMIT));
    client *c = server->clients;
    c->ready = true;
    c->deadline = 0;
    c->id = 1;
    c->role = N2T_CLIENT_ROLE_PLUGIN;
    c->caps = N2T_CAP_RASTER_TILE;
    room *r;
    CHECK(!new_room(c, NULL, NULL, &r) && !join(r, c, false));
    CHECK(!create_surface(r, c, (n2t_surface_create){0, 1, 1, 1}));
    n2t_surface *f = r->surfaces->surface;
    uint8_t buf[N2T_HEADER_SIZE + RASTER_TILE_OVERHEAD + 4];
    n2t_raster_tile tile = {0, 0, 1, 1, N2T_PIXEL_FORMAT_RGBA8, 4, {(const uint8_t *)"RGBA", 4}};
    n2t_header h = {RASTER_TILE_OVERHEAD + 4, N2T_OP_RASTER_TILE, 0, f->surface_id};
    CHECK(n2t_encode_header(buf, sizeof buf, &h) == N2T_HEADER_SIZE);
    CHECK(n2t_encode_raster_tile(buf + N2T_HEADER_SIZE, h.payload_len, &tile) == (int)h.payload_len);
    attempts = 0;
    failures = 1;
    receive_request(c, buf, sizeof buf);
    CHECK(c->pressure_until && !f->pending.rgba);
    h = (n2t_header){8, N2T_OP_PING, 0, 0};
    CHECK(n2t_encode_header(buf, sizeof buf, &h) == N2T_HEADER_SIZE);
    CHECK(n2t_encode_ping(buf + N2T_HEADER_SIZE, 8, &(n2t_ping){42}) == 8);
    int fd = pipes ? input[1] : n2t_transport_get_fd(peer);
    CHECK(write(fd, buf, N2T_HEADER_SIZE + 8) == N2T_HEADER_SIZE + 8);
    CHECK(!(pipes ? close(fd) : shutdown(fd, SHUT_WR)));
    CHECK(!n2t_server_step(server, 0) && server->clients == c && c->pressure_until);
    const uint8_t *data;
    size_t len;
    CHECK(n2t_frame_reader_pop(&received, &h, &data, &len) == 1 && h.opcode == N2T_OP_SURFACE_CREATE);
    CHECK(!received.buf.len);
    test_ms = timeout ? c->pressure_deadline : c->pressure_until;
    CHECK(!n2t_server_step(server, 0) && server->clients == c && !c->pressure_until);
    if (!timeout)
        CHECK(f->pending.rgba && !memcmp(f->pending.rgba, "RGBA", 4));
    CHECK(!n2t_server_step(server, 0) && !server->clients);
    CHECK(n2t_frame_reader_pop(&received, &h, &data, &len) == 1 && !received.buf.len);
    CHECK(h.opcode == (timeout ? N2T_OP_ERROR : N2T_OP_PONG));
    n2t_frame_reader_free(&received);
    if (pipes)
        CHECK(!close(output[0]));
    else
        n2t_transport_destroy(peer);
    n2t_server_destroy(server);
}

static void queue_commit_request(uint64_t version)
{
    uint8_t buf[N2T_HEADER_SIZE + 8];
    n2t_frame_commit m = {version};
    CHECK(n2t_encode_frame_commit(buf + N2T_HEADER_SIZE, 8, &m) == 8);
    size_t size = encode_request(buf, N2T_OP_FRAME_COMMIT, 8);
    CHECK(write(producer.input, buf, size) == (ssize_t)size);
}

static void drain_and_ack(pressure_peer *p, unsigned version)
{
    for (unsigned i = 0; i < 24 && p->acked < version; ++i) {
        CHECK(!n2t_server_step(budget_server, 0));
        if (p->committed == p->acked)
            continue;
        uint8_t buf[N2T_HEADER_SIZE + 12];
        n2t_frame_ack m = {p->committed, 1};
        CHECK(n2t_encode_frame_ack(buf + N2T_HEADER_SIZE, 12, &m) == 12);
        receive_request(connected(p), buf, encode_request(buf, N2T_OP_FRAME_ACK, 12));
        view *v = find_view(connected(p), budget_surface);
        CHECK(v && v->attachment->last_acked_seq == p->committed);
        p->acked = p->committed;
    }
    CHECK(p->acked == version);
}

enum stall_outcome { VIEWER_RESUMES, NO_PROGRESS, RESIZE_DURING_GRACE };

static void test_stalled_viewers(enum stall_outcome outcome)
{
    producer = healthy = (pressure_peer){0};
    memset(stalled, 0, sizeof stalled);
    denied = 0;
    n2t_server_config cfg = {.max_clients = STALLED + 2, .max_surfaces = 1,
                             .max_payload_len = N2T_MAX_PAYLOAD_LEN};
    budget_server = n2t_server_create(&cfg);
    CHECK(budget_server);
    bool can_resize = outcome == RESIZE_DURING_GRACE;
    open_peer(&producer, 1, N2T_CLIENT_ROLE_PLUGIN);
    open_peer(&healthy, 2, can_resize ? N2T_CLIENT_ROLE_VIEWER : N2T_CLIENT_ROLE_SPECTATOR);
    uint8_t session_body[12];
    n2t_session_create session = {0, {"test", 4}};
    CHECK(n2t_encode_session_create(session_body, sizeof session_body, &session) == sizeof session_body);
    CHECK(!control(connected(&producer), N2T_OP_SESSION_CREATE, session_body, sizeof session_body));
    room *r = budget_server->rooms;
    n2t_surface_create create = {0, SIDE, SIDE, 1};
    CHECK(!create_surface(r, connected(&producer), create));
    budget_surface = r->surfaces->surface;
    uint32_t surface_id = budget_surface->surface_id;
    CHECK(!join(r, connected(&healthy), !can_resize));

    size_t payload = RASTER_TILE_OVERHEAD + IMAGE_BYTES;
    uint8_t *buf = malloc(N2T_HEADER_SIZE + payload);
    uint8_t *pixels = malloc(IMAGE_BYTES);
    CHECK(buf && pixels);
    for (unsigned version = 1; version <= STALLED + 2; ++version) {
        memset(pixels, version, IMAGE_BYTES);
        n2t_raster_tile tile = {0, 0, SIDE, SIDE, N2T_PIXEL_FORMAT_RGBA8, ROW_BYTES,
                                {pixels, IMAGE_BYTES}};
        CHECK(n2t_encode_raster_tile(buf + N2T_HEADER_SIZE, payload, &tile) == (int)payload);
        client *owner = connected(&producer);
        receive_request(owner, buf, encode_request(buf, N2T_OP_RASTER_TILE, payload));
        CHECK(!owner->dead && !owner->closing);
        queue_commit_request(version);
        if (version == STALLED + 2) {
            CHECK(denied && budget_surface->committed_seq == version - 1);
            int64_t deadline = test_ms + RASTER_PRESSURE_GRACE_MS;
            test_ms = outcome == NO_PROGRESS ? deadline - 1 : test_ms + 83;
            CHECK(!n2t_server_step(budget_server, 0));
            connected(&producer);
            CHECK(budget_surface->committed_seq == version - 1);
            for (size_t i = 0; i < STALLED; ++i)
                CHECK(find_view(connected(&stalled[i]), budget_surface));
            if (outcome == VIEWER_RESUMES) {
                stalled[0].paused = false;
                drain_and_ack(&stalled[0], 1);
                /* Let a timed retry run after the first viewer freed its image. */
                test_ms += 1000;
            } else if (outcome == NO_PROGRESS) {
                test_ms = deadline;
            } else {
                /* Grow so the old tile is still in bounds after resize. */
                uint8_t request[N2T_HEADER_SIZE + 12];
                n2t_resize_event resize = {SIDE + 1, SIDE, 1};
                CHECK(n2t_encode_resize_event(request + N2T_HEADER_SIZE, 12, &resize) == 12);
                size_t size = encode_request(request, N2T_OP_RESIZE_EVENT, 12);
                receive_request(connected(&healthy), request, size);
                CHECK(budget_surface->width == SIDE + 1 && !budget_surface->committed.rgba);
                test_ms = deadline;
                CHECK(!n2t_server_step(budget_server, 0));
                CHECK(!budget_surface->pending.rgba && !budget_surface->committed.rgba);
            }
        }
        drain_and_ack(&healthy, version);
        if (version <= STALLED) {
            pressure_peer *p = &stalled[version - 1];
            open_peer(p, version + 2, N2T_CLIENT_ROLE_SPECTATOR);
            CHECK(!join(r, connected(p), true));
            CHECK(!n2t_server_step(budget_server, 0));
            CHECK(p->version == version && p->rows > 0 && p->rows < SIDE);
            p->paused = true;
            CHECK(!n2t_server_step(budget_server, 0));
        }
    }

    unsigned evicted = 0;
    for (size_t i = 0; i < STALLED; ++i) {
        if (!lookup(budget_server, stalled[i].id)) {
            ++evicted;
            continue;
        }
        stalled[i].paused = false;
        drain_and_ack(&stalled[i], STALLED + 2);
    }
    CHECK(evicted == (outcome == NO_PROGRESS ? 1u : 0u));
    connected(&producer);
    CHECK(n2t_session_find_surface(r->session, surface_id) == budget_surface);
    free(pixels);
    free(buf);
    budget_surface = NULL;
    n2t_server_destroy(budget_server);
}

static void test_replay_budget(void)
{
    client c = {.role = N2T_CLIENT_ROLE_SPECTATOR, .limit = N2T_MAX_PAYLOAD_LEN,
                .caps = N2T_CAP_REMOTE_REPLAY | N2T_CAP_ZSTD};
    CHECK(tile_pixels(&c) == (256 * 1024 - RASTER_TILE_OVERHEAD) / 4);
    c.limit = RASTER_TILE_OVERHEAD + 4;
    CHECK(tile_pixels(&c) == 1);
    c.limit = N2T_MAX_PAYLOAD_LEN;
    c.role = N2T_CLIENT_ROLE_VIEWER;
    CHECK(replay_budget(&c) == HIGH_WATER);
    c.role = N2T_CLIENT_ROLE_SPECTATOR;
    c.caps = N2T_CAP_ZSTD;
    CHECK(replay_budget(&c) == HIGH_WATER);
    c.caps = N2T_CAP_REMOTE_REPLAY;
    CHECK(replay_budget(&c) == HIGH_WATER);
}

int main(void)
{
    test_replay_budget();
    test_drained_buffers();
    test_video_boundary();
    int fd = n2t_shm_snapshot_fd(1);
    if (fd != -ENOTSUP) {
        CHECK(fd >= 0);
        close(fd);
        test_shm_only_replay();
        test_snapshot_queue();
        test_live_snapshot_withdrawal();
    }
#ifdef __linux__
    test_gpu_join();
    test_video_admission();
    test_video_overlap();
    test_timed_overlap();
    test_video_rtt();
    test_video_recovery();
    test_retired_video();
#endif
    test_draw_limits();
    test_stderr_budget();
    test_launch_args();
    test_lease_result();
    test_direct_lease(fd != -ENOTSUP);
    test_rename_result();
    test_private_session_limit();
    test_desktop_limit();
    test_initial_return();
    test_desktop_ping();
    test_window_preview();
    test_window_withdrawal(fd != -ENOTSUP);
    test_queued_desktop_scene();
    test_desktop_withdrawal(fd != -ENOTSUP);
    test_preview_visibility();
    test_desktop_resize_visibility();
    test_overlay_demotion();
    test_preview_pacing();
    test_preview_drain();
    test_raster_half_close(false, false);
    test_raster_half_close(true, false);
    test_raster_half_close(false, true);
    test_raster_half_close(true, true);
    test_stalled_viewers(VIEWER_RESUMES);
    puts("PASS staggered raster viewers recover from staging pressure");
    test_stalled_viewers(NO_PROGRESS);
    puts("PASS permanent staging pressure evicts one stalled viewer");
    test_stalled_viewers(RESIZE_DURING_GRACE);
    puts("PASS resize discards a deferred raster tile");
}
