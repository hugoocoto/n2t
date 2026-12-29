#define _GNU_SOURCE
#include "n2t_server.h"
#include "n2t_activity.h"
#include "n2t_keymap.h"
#include "n2t_management_internal.h"
#include "n2t_log.h"
#include "n2t_compress.h"
#include "n2t_crypto.h"
#include "n2t_draw.h"
#include "n2t_frame.h"
#include "n2t_fd_internal.h"
#include "n2t_pixels.h"
#include "n2t_pubsub.h"
#include "n2t_session.h"
#include "n2t_sharing.h"
#include "n2t_ws.h"
#include "n2t_video.h"
#define n2t_shm_attach unused_shm_attach
#include "n2t_shm.h"
#undef n2t_shm_attach

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <math.h>
#include <poll.h>
#include <sodium.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <signal.h>
#include <time.h>
#include <unistd.h>

/* Raster replay checks its budget between tiles. Leave headroom for
 * control messages and retained draw lists already being encoded. */
enum {
    SHM_ATTACH_BYTES = 34,
    SHM_THRESHOLD = 256 * 1024,
    SHM_VIEWER_LIMIT = 64 * 1024 * 1024,
    SHM_SERVER_LIMIT = 256 * 1024 * 1024,
    SHM_SLOTS = 2,
    HIGH_WATER = 1024 * 1024,
    RASTER_TILE_OVERHEAD = 26,
    RASTER_PRESSURE_GRACE_MS = 250,
    RASTER_PRESSURE_MAX_MS = 1000,
    OUTPUT_LIMIT = 128 * 1024 * 1024,
    MAX_PIXELS = 4096 * 4096,
    VIDEO_SLOTS = 4, VIDEO_IDLE_MS = 350, VIDEO_START_MS = 1000, VIDEO_RETRY_MS = 3000,
    VIDEO_BROAD_SAMPLES = 96, VIDEO_PARTIAL_SAMPLES = 24,
    VIDEO_BROAD_MOTION = 3, VIDEO_PARTIAL_MOTION = 4,
    VIDEO_BLOCKED_MIN = 2, VIDEO_QUEUE_BYTES = 256 * 1024,
    WINDOW = 64,
    PREVIEW_INTERVAL_MS = 500, /* Default background rate is 2 fps. */
    HANDSHAKE_MS = 30000,
    MAX_BUFFERS = 64,
    IO_CHUNK = 65536,
    INPUT_RECORD_LIMIT = 4096,
    READS_PER_TURN = 64,
    /* Match the maximum raw bytes read in a turn, even for compressed tiles. */
    RASTER_PER_TURN = READS_PER_TURN * IO_CHUNK,
    /* Match raw key events, which take separate header and payload reads. */
    WRAPPED_BUDGET = READS_PER_TURN / 2,
    PRESENCE_MIN_BYTES = 21
};
typedef struct client client;
typedef struct room room;
enum { MAX_STACK = 256, MAX_NODES = 512, HID_RETURN = 40 };
typedef struct {
    uint32_t placement, surface;
    uint64_t generation;
} target;
typedef struct {
    n2t_desktop_placement stack[MAX_STACK];
    uint64_t since[MAX_STACK]; /* First revision with this placement, generation and mode. */
    unsigned count, layers; /* The host overlay follows the manager-owned stack. */
    bool on_press;
    target focus;
} layout;
typedef struct {
    uint64_t id, revision, epoch, capture_epoch, focus_order;
    uint32_t manager, last_stream, overlay_session;
    n2t_desktop_output_size size;
    bool focused, dirty;
    layout current;
    target capture, hover, pinch;
    unsigned pending_stops;
    uint64_t bootstrap_generation, bootstrap_manager;
    int64_t return_until;
    uint32_t buttons, keys[256], key_count;
    float x, y;
} n2t_desktop;

typedef struct view {
    uint32_t stream, gpu_offer;
    room *room;
    n2t_attachment credit;
    bool writer, wanted, vote, reserved, fresh, blits, remap;
    n2t_surface *surface;
    n2t_attachment *attachment;
    uint64_t sent[WINDOW];
    int64_t sent_at[WINDOW];
    unsigned count;
#ifdef __linux__
    n2t_video *encoder;
    uint64_t encoding, video_base, wake_seq, wake_ref;
    int64_t wake_at;
    n2t_h264_failed video_sent;
    int64_t motion_at, video_sent_at;
    unsigned motion, broad_streak, blocked;
    int64_t encode_at, retry_at, overlap_delay;
    int64_t submit_at, warm_ms, warm_at, ack_ms, ack_at;
    bool lossy, repair, video_failed, video_disabled;
#endif
    uint64_t replay_seq, resume_after, draw_seq, focus_order;
    int64_t replay_started_at;
    uint32_t offset;
    int gpu_fd;
    unsigned gpu_failures;
    int64_t gpu_retry, gpu_started;
    n2t_scene_extent replay_size;
    n2t_surface_configure deferred_resize;
    n2t_scene_regions replay;
    unsigned region, cropped_mask;
    uint32_t pointer_surface, pointer_buttons;
    uint8_t *replay_rgba;
    bool acked, window_ack, dirty, initial, geometry_pending, pinching;
    struct view *next;
} view;

typedef struct owned {
    n2t_surface *surface;
    struct owned *next;
    int visibility;
    uint32_t gpu_link, pointer_client;
    float pointer_x, pointer_y;
    bool gpu_wait;
} owned;

typedef struct lease {
    uint64_t view_id, revision, handoff;
    uint32_t client_id;
    uint16_t mode;
    uint8_t token[24];
    int64_t deadline;
    bool confirmed, rebound, desktop;
    struct lease *next;
} lease;

typedef struct history {
    int dir;
    char file[32];
    uint64_t id, revision;
    uint8_t uuid[16];
    uint32_t session;
    uint16_t mode;
    char *prefix;
    n2t_bytes recipe;
    bool pending, readonly;
    struct history *next;
} history;

typedef struct admission {
    n2t_grant grant;
    history *slot;
    bool readonly, revoked;
    n2t_desktop_status status;
    struct admission *next;
} admission;

typedef struct {
    pid_t pid;
    int stderr_fd;
    client *producer;
    uint32_t requester, request;
    uint16_t op, reason, startup_error;
    n2t_session_released released;
    int64_t startup, committed, kill_at, check_at;
    n2t_bytes recipe;
    n2t_session_launch launch;
    char *term_dir;
    history *continuation;
    bool published, allow_gpu, command, has_status;
    n2t_term_exit status;
} process;

struct room {
    uint64_t private_id;
    uint8_t uuid[16];
    process *app;
    lease *leases;
    int64_t expires;
    bool pinned, auto_named;
    uint8_t activity;
    owned *surfaces;
    n2t_server *server;
    n2t_session *session;
    uint32_t creator, clipboard_surface;
    bool cancelled;
    n2t_pubsub broker;
    n2t_sharing_state sharing;
    room *next;
};

/* Raw outbox offsets exclude the separately transmitted descriptor marker. */
typedef struct {
    uint32_t id, stream;
    int fd;
    size_t bytes, start, marker, end;
} publication;

typedef struct preview_selection {
    room *room;
    struct preview_selection *next;
} preview_selection;

struct client {
    publication snapshots[SHM_SLOTS];
    size_t partial; /* Bytes remaining in a partially written publication. */
    uint32_t last_snapshot, partial_target;
    uint16_t partial_opcode;
    n2t_desktop *desktop;
    bool desktop_pending;
    uint32_t output_id;
    uint64_t desktop_id;
    uint64_t window;
    admission *auth;
    uint16_t attaching; /* Provisional direct view mode during acquire(). */
    room *producer;
    uint32_t last_request, watch, capture_request, capture_session;
    uint64_t sequence;
    n2t_server *server;
    n2t_transport *transport;
    n2t_client_transport_kind kind;
    n2t_crypto crypto;
    n2t_buf input, output, plain;
    bool deferred, can_refill, trace_video;
    uint32_t video_stream, last_preview, retry_stream, prefix_stream;
#ifdef __linux__
    struct {
        uint32_t stream;
        n2t_h264_failed sent;
    } retired_video[VIDEO_SLOTS];
    unsigned next_retired;
#endif
    unsigned in_flight;
    int64_t drain_since, ack_interval, preview_retry;
    uint64_t written;
    uint64_t raster_bytes;
    size_t pressure_bytes;
    uint64_t pressure_epoch;
    int64_t pressure_until, pressure_deadline, write_blocked_since;
    n2t_header pressure_header;
    const uint8_t *pressure_body;
    bool pressure_resized;
    n2t_frame_reader reader;
    n2t_frame_writer writer;
    bool upgraded, fragmented, closing, dead, waiting_fd;
    n2t_shm_attach shm;
    uint32_t shm_surface;
    size_t read_slot, write_slot;
    int64_t deadline;
    uint32_t id, limit;
    uint8_t role;
    uint64_t caps;
    bool ready;
    n2t_string name;
    preview_selection *previews;
    view *views;
    client *next;
};

struct n2t_server {
    uint64_t last_desktop, last_generation, focus_order;
    int64_t next_lease;
    admission *grants;
    bool reclaim_pending;
    history *slots;
    n2t_supervisor supervisor;
    n2t_server_config cfg;
    struct pollfd *pollfds;
    size_t poll_capacity;
    unsigned encoders;
    enum overlap_mode { OVERLAP_OFF, OVERLAP_HALF, OVERLAP_ADAPTIVE, OVERLAP_EARLY, OVERLAP_TIMED } video_overlap;
    int listener[3], wake[2];
    bool stopped, encrypted;
    int lock_fd;
    char *lock_path, *bound_path;
    struct stat bound;
    n2t_keypair key;
    uint8_t psk[32];
    n2t_session_store store;
    room *rooms;
    client *clients;
    size_t shm_bytes, shm_work;
    uint64_t replay_releases;
    uint32_t num_sessions, list_bytes;
    uint32_t num_clients, num_surfaces, last_id;
};

static int64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static client *client_by_id(n2t_server *s, uint32_t id)
{
    for (client *c = s->clients; c; c = c->next)
        if (id && c->id == id)
            return c;
    return NULL;
}

static client *lookup(n2t_server *s, uint32_t id)
{
    client *c = client_by_id(s, id);
    return c && !c->dead && !c->closing ? c : NULL;
}

static bool viewer(const client *c)
{
    if (c->auth)
        return !c->auth->grant.control_only &&
               (!c->auth->grant.desktop_view_id || c->auth->grant.preview_only);
    return c->role == N2T_CLIENT_ROLE_VIEWER || c->role == N2T_CLIENT_ROLE_SPECTATOR;
}

static client *desktop_output(const n2t_server *s, uint64_t id)
{
    if (!s || !id)
        return NULL;
    for (client *v = s->clients; v; v = v->next)
        if (v->desktop && v->ready && !v->dead && !v->closing && !v->auth->revoked &&
            v->auth->grant.view_id == id)
            return v;
    return NULL;
}

bool n2t_server_desktop_ready(const n2t_server *srv, uint64_t desktop_view_id)
{
    return desktop_output(srv, desktop_view_id) != NULL;
}

static client *output(client *c)
{
    client *v = lookup(c->server, c->output_id);
    return v && v->desktop && v->desktop->id == c->desktop_id ? v : NULL;
}

void n2t_server_desktop_overlay(n2t_server *s, uint64_t ui_view_id, bool visible)
{
    for (client *c = s->clients; c; c = c->next) {
        if (!c->auth || c->auth->grant.view_id != ui_view_id || !c->auth->grant.desktop_ui)
            continue;
        client *v = output(c);
        if (v && c->producer) {
            v->desktop->overlay_session = visible ? c->producer->session->session_id : 0;
            v->desktop->dirty = true;
        }
        return;
    }
}

static bool source_room(client *, room *);
static bool granted(client *, room *, uint16_t);
static uint16_t stream_mode(client *, view *);
static bool stream_visible(client *, view *);
static view *eligible(client *, layout *, target);
static void cancel_desktop(client *, bool);
static void refresh_desktops(n2t_server *);
static void send_desktop_scene(client *);
static void invalidate(room *r)
{
    for (client *v = r->server->clients; v; v = v->next)
        if (v->desktop && source_room(v, r)) {
            v->desktop->dirty = true;
            for (view *s = v->views; s; s = s->next)
                if (s->room == r && s->blits)
                    s->remap = true;
        }
}

static n2t_surface *tree_root(n2t_surface *f)
{
    while (f->parent)
        f = f->parent;
    return f;
}

static view *find_view(client *c, n2t_surface *f)
{
    for (view *v = c->views; v; v = v->next)
        if (v->surface == f)
            return v;
    return NULL;
}

static int ws_send(client *c, uint8_t op, const uint8_t *p, size_t len)
{
    n2t_ws_frame f = {true, op, (uint8_t *)p, len};
    n2t_buf *b = &c->output;
    size_t written, cap = len + N2T_WS_MAX_HEADER;
    if (n2t_buf_reserve(b, cap) ||
        n2t_ws_encode_frame(false, NULL, &f, b->data + b->off + b->len, cap, &written))
        return -EIO;
    b->len += written;
    return 0;
}

static int wrap(client *c, const uint8_t *p, size_t len)
{
    if (c->kind == N2T_CONN_WS)
        return ws_send(c, N2T_WS_BINARY, p, len);
    n2t_buf *b = &c->output;
    while (len) {
        size_t n = len > N2T_CRYPTO_MAX_CHUNK ? N2T_CRYPTO_MAX_CHUNK : len;
        size_t written, cap = n + N2T_CRYPTO_OVERHEAD;
        if (n2t_buf_reserve(b, cap) ||
            n2t_crypto_seal(&c->crypto, p, n, b->data + b->off + b->len, cap, &written))
            return -EIO;
        b->len += written;
        p += n;
        len -= n;
    }
    return 0;
}

static n2t_buf *outbox(client *c)
{
    return c->kind == N2T_CONN_RAW ? &c->writer.buf : &c->output;
}

static void report(client *c, uint16_t op, int rc, bool fatal);

static void wrap_writer(client *c)
{
    n2t_buf *b = &c->writer.buf;
    if (b->len && !c->dead && wrap(c, n2t_buf_peek(b), b->len))
        c->dead = true;
    n2t_buf_clear(b);
}

/* Keep whole small frames together only on encrypted streams. Flush
 * before reserving space since wrapping resets the writer. */
static bool prepare_batch(client *c, size_t frame, size_t limit)
{
    if (c->kind != N2T_CONN_CRYPTO)
        return false;
    if (c->writer.buf.len && c->writer.buf.len + frame > limit)
        wrap_writer(c);
    return frame <= limit;
}

static void send_payload_flags(client *c, uint16_t op, uint16_t flags, uint32_t target,
                               const void *data, int len, size_t batch_limit)
{
    if (!c || c->dead || c->closing)
        return;
    if (len == -EMSGSIZE || len > (int)c->limit) {
        report(c, op, -EMSGSIZE, true);
        return;
    }
    bool batch = len >= 0 && prepare_batch(c, N2T_HEADER_SIZE + (size_t)len, batch_limit);
    if (c->dead || len < 0 || n2t_frame_writer_append(&c->writer, op, flags, target, data, len)) {
        c->dead = true;
        return;
    }
    if (c->kind != N2T_CONN_RAW && !batch)
        wrap_writer(c);
}

/* Only called while dispatching viewer input, before this turn's flush. */
static void send_input(client *c, uint16_t op, uint32_t target, const void *data, int len)
{
    send_payload_flags(c, op, 0, target, data, len, INPUT_RECORD_LIMIT);
}

static void send_payload(client *c, uint16_t op, uint32_t target, const void *data, int len)
{
    uint16_t flags = op == N2T_OP_FRAME_COMMIT ? N2T_FLAG_END_OF_FRAME : 0;
    send_payload_flags(c, op, flags, target, data, len, 0);
}

/* Generated codecs take disjoint storage. Fixed-size messages fit on stack. */
#define SEND(peer, op, id, type, msg) SEND_WITH(send_payload, peer, op, id, type, msg)
#define SEND_WITH(fn, peer, op, id, type, msg)                                                     \
    do {                                                                                           \
        uint8_t bytes_[64];                                                                        \
        int size_ = n2t_encode_##type(bytes_, sizeof bytes_, msg);                                 \
        fn(peer, N2T_OP_##op, id, bytes_, size_);                                                  \
    } while (0)
#define SEND_VAR(peer, op, id, type, msg, capacity)                                                \
    do {                                                                                           \
        client *dst_ = (peer);                                                                     \
        size_t cap_ = (capacity);                                                                  \
        if (dst_) {                                                                                \
            uint8_t *bytes_ = cap_ <= dst_->limit ? malloc(cap_) : NULL;                           \
            int size_ = bytes_ ? n2t_encode_##type(bytes_, cap_, msg)                              \
                               : (cap_ > dst_->limit ? -EMSGSIZE : -ENOMEM);                       \
            send_payload(dst_, N2T_OP_##op, id, bytes_, size_);                                    \
            free(bytes_);                                                                          \
        }                                                                                          \
    } while (0)

static void report(client *c, uint16_t op, int rc, bool fatal)
{
    n2t_error m = {rc, op, {"", 0}};
    SEND(c, ERROR, 0, error, &m);
    if (fatal)
        c->closing = true;
}

static owned *surface_record(room *r, n2t_surface *f)
{
    owned *o = r->surfaces;
    while (o->surface != f)
        o = o->next;
    return o;
}

static void stop_gpu(view *v)
{
    if (!v->gpu_fd)
        return;
    /* shutdown also revokes copies already queued or passed to the producer. */
    shutdown(v->gpu_fd, SHUT_RDWR);
    close(v->gpu_fd);
    v->gpu_fd = 0;
    owned *node = surface_record(v->room, v->surface);
    /* A producer may already have retired the link before the viewer's ACK. */
    if (node->gpu_link != v->gpu_offer) return;
    /* An unsent producer descriptor cannot have carried any frames. */
    client *owner = lookup(v->room->server, v->surface->owner_client_id);
    if (owner)
        for (unsigned i = 0; i < SHM_SLOTS; ++i)
            if (owner->snapshots[i].id == v->gpu_offer && owner->snapshots[i].fd >= 0)
                return;
    node->gpu_wait = true;
}

#ifdef __linux__
static publication *gpu_slot(client *c)
{
    if (c->dead || c->closing || c->last_snapshot == UINT32_MAX ||
        outbox(c)->len >= HIGH_WATER || n2t_buf_reserve(outbox(c), 2 * (N2T_HEADER_SIZE + 4)))
        return NULL;
    for (unsigned i = 0; i < SHM_SLOTS; ++i)
        if (!c->snapshots[i].id)
            return &c->snapshots[i];
    return NULL;
}

static void send_gpu_link(client *c, publication *p, uint32_t stream, int fd)
{
    uint32_t id = ++c->last_snapshot;
    *p = (publication){.id = id, .stream = stream, .fd = fd, .start = outbox(c)->len};
    uint8_t bytes[4];
    int n = n2t_encode_gpu_link(bytes, sizeof bytes, &(n2t_gpu_link){id});
    send_payload_flags(c, N2T_OP_GPU_LINK, N2T_FLAG_HAS_FD, stream, bytes, n, 0);
    p->marker = outbox(c)->len;
    /* Keep bytes after the descriptor marker so the outbox always drains it. */
    n2t_gpu_ready ready = {id};
    SEND(c, GPU_READY, stream, gpu_ready, &ready);
    p->end = outbox(c)->len;
}

static void offer_gpu(client *c, view *v)
{
    n2t_surface *f = v->surface;
    if (!(c->caps & N2T_CAP_GPU_LINK) || !v->acked || !f->committed.rgba ||
        v->attachment->read_only || v->room->private_id || !v->stream ||
        stream_mode(c, v) != N2T_VIEW_MODE_WRITER || !stream_visible(c, v))
        return;
    if (v->gpu_fd) {
        struct pollfd p = {v->gpu_fd, 0, 0};
        if (poll(&p, 1, 0) <= 0)
            return;
        stop_gpu(v);
        /* Back off repeated import failures on incompatible devices. */
        int64_t now = now_ms();
        if (now - v->gpu_started >= 1000) v->gpu_failures = 0;
        v->gpu_retry = now + (++v->gpu_failures >= 3 ? 30000 : 1000);
    }
    /* An ACK can free credit for the first raster the viewer needs for import. */
    if (v->dirty || v->replay_seq || now_ms() < v->gpu_retry)
        return;
    client *owner = lookup(c->server, f->owner_client_id);
    if (!owner || !(owner->caps & N2T_CAP_GPU_LINK))
        return;
    for (client *other = c->server->clients; other; other = other->next) {
        view *s = find_view(other, f);
        if (other != c && s && s->stream && stream_visible(other, s))
            return;
    }
    owned *node = surface_record(v->room, f);
    if (node->gpu_wait) return;
    publication *a = gpu_slot(owner), *b = gpu_slot(c);
    int pair[2];
    if (!a || !b || n2t_socketpair(SOCK_SEQPACKET, pair, 1))
        return;
    int revoke = fcntl(pair[0], F_DUPFD_CLOEXEC, 3);
    if (revoke < 0) {
        close(pair[0]);
        close(pair[1]);
        return;
    }
    v->gpu_fd = revoke;
    v->gpu_started = now_ms();
    send_gpu_link(c, b, v->stream, pair[1]);
    send_gpu_link(owner, a, f->surface_id, pair[0]);
    node->gpu_link = v->gpu_offer = a->id;
}
#endif

static void update_visibility(room *r, n2t_surface *f)
{
    client *owner = lookup(r->server, f->owner_client_id);
    if (!owner || !(owner->caps & N2T_CAP_VISIBILITY))
        return;
    int visible = 0;
    view *linked = NULL;
    for (client *c = r->server->clients; c; c = c->next) {
        view *v = find_view(c, f);
        if (!v) continue;
        /* A spectator can join before the disconnected writer is detached. */
        bool shown = !c->dead && !c->closing && v->stream && stream_visible(c, v);
        if (v->gpu_fd) {
            if (!shown || stream_mode(c, v) != N2T_VIEW_MODE_WRITER)
                stop_gpu(v);
            else
                linked = v;
        }
        if (shown) {
            ++visible;
            if (!(owner->caps & N2T_CAP_GPU_LINK)) break;
        }
    }
    if (linked && visible != 1)
        stop_gpu(linked);
    visible = !!visible;
    /* Managed sessions cannot acquire their first lease until the root commits. */
    if (!visible && r->app && !r->app->committed && r->session->root_surface_id == f->surface_id)
        return;
    owned *o = surface_record(r, f);
    if (o->visibility != visible) {
        o->visibility = visible;
        n2t_visibility_event m = {visible};
        SEND(owner, VISIBILITY_EVENT, f->surface_id, visibility_event, &m);
    }
}

static void on_focus(void *ctx, uint32_t id, const n2t_focus_event *m)
{
    room *r = ctx;
    n2t_surface *f = n2t_session_find_surface(r->session, id);
    if (f)
        SEND(lookup(r->server, f->owner_client_id), FOCUS_EVENT, id, focus_event, m);
}

static uint32_t cursor_color(uint32_t id)
{
    return (id * 2654435761u) | 255u;
}

static void on_presence(void *ctx, uint32_t id, uint32_t to, const n2t_cursor_presence *m)
{
    room *r = ctx;
    client *from = lookup(r->server, m->client_id);
    n2t_cursor_presence copy = *m;
    client *recipient = lookup(r->server, to);
    if (!recipient || recipient->desktop || recipient->limit < PRESENCE_MIN_BYTES)
        return;
    if (from && from->name.len <= recipient->limit - PRESENCE_MIN_BYTES)
        copy.name = from->name;
    SEND_VAR(recipient, CURSOR_PRESENCE, id, cursor_presence, &copy,
             PRESENCE_MIN_BYTES + copy.name.len);
}

static owned *shared_pointer(client *owner, room *r, n2t_surface *f);
static void forward_pointer(client *owner, owned *seat, uint32_t id, uint32_t source,
                            n2t_pointer_event m);

static void cancel_pointer(room *r, client *c, view *v)
{
    uint32_t id = v->pointer_surface;
    if (!id)
        return;
    v->pointer_surface = 0;
    v->pointer_buttons = 0;
    v->pinching = false;
    n2t_surface *f = n2t_session_find_surface(r->session, id);
    if (!f)
        return;
    client *owner = lookup(r->server, f->owner_client_id);
    owned *seat = shared_pointer(owner, r, f);
    if (owner && (owner->caps & N2T_CAP_POINTER_SOURCE)) {
        if (seat && seat->pointer_client == c->id)
            seat->pointer_client = 0;
        n2t_cursor_presence m = {.client_id = c->id, .color = cursor_color(c->id)};
        SEND(owner, CURSOR_PRESENCE, id, cursor_presence, &m);
    } else if (seat)
        forward_pointer(owner, seat, id, c->id,
                        (n2t_pointer_event){.action = N2T_POINTER_ACTION_LEAVE});
}

static void cancel_pointer_subtree(room *r, client *c, const n2t_surface *root,
                                   bool include_root)
{
    for (view *v = c->views; v; v = v->next) {
        if (!v->pointer_surface)
            continue;
        const n2t_surface *destination = n2t_session_find_surface(r->session, v->pointer_surface);
        if (!include_root && destination == root)
            continue;
        while (destination && destination != root)
            destination = destination->parent;
        if (destination)
            cancel_pointer(r, c, v);
    }
}

static void send_geometry(client *c, n2t_surface *f)
{
    n2t_surface_configure m = {f->width, f->height, f->scale};
    SEND(c, SURFACE_CONFIGURE, f->surface_id, surface_configure, &m);
}

static void send_title(client *c, n2t_surface *f)
{
    const char *name = f->title ? f->title : "";
    n2t_surface_title m = {{name, strlen(name)}};
    SEND_VAR(c, SURFACE_TITLE, f->surface_id, surface_title, &m, 4 + m.title.len);
}

static void clear_replay(client *c, view *v)
{
    if (v->replay_rgba && n2t_pixels_owner(v->replay_rgba)->refs == 1)
        ++c->server->replay_releases;
    n2t_pixels_release(v->replay_rgba);
    v->replay_rgba = NULL;
    v->replay_seq = 0;
    v->replay_started_at = 0;
    v->resume_after = 0;
    v->offset = 0;
}

static void queue_commit(client *c, view *v, uint64_t seq)
{
    n2t_frame_commit m = {seq};
    SEND(c, FRAME_COMMIT, v->stream, frame_commit, &m);
    if (!c->dead && !c->closing) {
        if (!c->in_flight)
            c->drain_since = now_ms();
        ++c->in_flight;
        v->sent[v->count] = seq;
        v->sent_at[v->count] = now_ms();
        ++v->count;
    }
}

/* Yield sooner so spectator compression does not delay the active player. */
static uint32_t replay_budget(const client *c)
{
    uint64_t caps = N2T_CAP_REMOTE_REPLAY | N2T_CAP_ZSTD;
    return c->role == N2T_CLIENT_ROLE_SPECTATOR && (c->caps & caps) == caps
               ? HIGH_WATER / 4 : HIGH_WATER;
}

static uint32_t tile_pixels(const client *c)
{
    uint32_t budget = replay_budget(c);
    uint32_t limit = c->limit < budget ? c->limit : budget;
    return limit >= RASTER_TILE_OVERHEAD ? (limit - RASTER_TILE_OVERHEAD) / 4 : 0;
}

/* Match replay_pixels splitting, including the header for every partial row. */
static uint64_t raster_bytes(n2t_scene_rect r, uint32_t pixels)
{
    uint64_t tiles;
    if (r.w > pixels)
        tiles = (uint64_t)r.h * (1 + (r.w - 1) / pixels);
    else
        tiles = 1 + (r.h - 1) / (pixels / r.w);
    return (uint64_t)r.w * r.h * 4 + tiles * (N2T_HEADER_SIZE + RASTER_TILE_OVERHEAD);
}

/* Producers such as the browser round small invalidations to whole tiles.
 * Bound comparison work to 256 KiB per region and leave tiny writes alone. */
static n2t_scene_rect changed_bounds(const n2t_surface *f, const uint8_t *base,
                                     n2t_scene_rect r)
{
    if (r.w * r.h < 1024 || r.w * r.h > 65536)
        return r;
    size_t stride = (size_t)f->width * 4;
    size_t offset = r.y * stride + r.x * 4;
    const uint8_t *now = f->committed.rgba;
    while (r.h && !memcmp(base + offset, now + offset, r.w * 4)) {
        offset += stride;
        ++r.y;
        --r.h;
    }
    if (!r.h)
        return (n2t_scene_rect){0};
    while (r.h > 1) {
        size_t last = offset + (r.h - 1) * stride;
        if (memcmp(base + last, now + last, r.w * 4))
            break;
        --r.h;
    }
    uint32_t left = r.w, right = 0;
    for (uint32_t y = 0; y < r.h && (left || right < r.w); ++y, offset += stride) {
        const uint8_t *a = base + offset, *b = now + offset;
        if (!memcmp(a, b, r.w * 4))
            continue;
        uint32_t x = 0;
        while (x < left && !memcmp(a + x * 4, b + x * 4, 4))
            ++x;
        left = x;
        x = r.w;
        while (x > right && !memcmp(a + (x - 1) * 4, b + (x - 1) * 4, 4))
            --x;
        right = x;
    }
    return (n2t_scene_rect){r.x + left, r.y, right - left, r.h};
}

typedef struct {
    uint8_t *data;
    int len;
    bool attempted;
} packed_draw;

/* Shared only during synchronous fan-out. Paused viewers copy their plan. */
typedef struct {
    uint8_t *base;
    n2t_scene_regions changed;
    packed_draw draw, prefix;
    n2t_bytes previous;
    uint64_t previous_seq;
} replay_delta;

static void select_damage(client *c, view *v, replay_delta *delta)
{
    const n2t_scene_frame *frame = &v->surface->committed;
    uint32_t pixels = tile_pixels(c);
    if (!pixels)
        return;
    if (delta->base && !delta->changed.count) {
        for (unsigned i = 0; i < frame->regions.count; ++i)
            delta->changed.rects[i] = changed_bounds(v->surface, delta->base,
                                                     frame->regions.rects[i]);
        delta->changed.count = frame->regions.count;
    }
    /* A gap may cost less than another tile header. Fold nearby writes
     * only when this viewer's actual tile splitting permits it. */
    n2t_scene_regions plan = {0};
    unsigned cropped = 0;
    uint64_t bytes = 0;
    for (unsigned i = 0; i < delta->changed.count; ++i) {
        n2t_scene_rect next = delta->changed.rects[i];
        if (!next.w)
            continue;
        uint64_t cost = raster_bytes(next, pixels);
        unsigned j = 0;
        for (; j < plan.count; ++j) {
            n2t_scene_rect box = n2t_scene_bounds(plan.rects[j], next);
            uint64_t previous = raster_bytes(plan.rects[j], pixels);
            uint64_t merged = raster_bytes(box, pixels);
            if (merged <= previous + cost) {
                plan.rects[j] = box;
                bytes = bytes - previous + merged;
                break;
            }
        }
        if (j == plan.count) {
            plan.rects[plan.count++] = next;
            bytes += cost;
        }
        /* Preserve the chance to compress a crop that falls below
         * the usual 4 KiB threshold, only for this output region. */
        n2t_scene_rect original = frame->regions.rects[i];
        if (pixels >= 1024 && next.w * next.h < 1024 && original.w * original.h >= 1024)
            cropped |= 1u << j;
    }
    /* The producer may commit while this viewer's output is paused. */
    if (bytes < raster_bytes(frame->raster_damage, pixels)) {
        v->replay = plan;
        v->cropped_mask = cropped;
    }
}

static size_t replay_queued(client *c)
{
    size_t pending = c->kind == N2T_CONN_CRYPTO ? c->writer.buf.len : 0;
    return outbox(c)->len + (pending ? pending + N2T_CRYPTO_OVERHEAD : 0);
}

/* The tile source lives outside the writer. Encode both parts into the
 * reserved tail and publish them together, avoiding a tile-sized copy. */
static void append_replay_tile(client *c, uint32_t id, uint16_t flags, const n2t_raster_tile *tile)
{
    uint32_t len = RASTER_TILE_OVERHEAD + tile->pixels.len;
    size_t frame = N2T_HEADER_SIZE + len;
    bool batch = prepare_batch(c, frame, N2T_CRYPTO_MAX_CHUNK);
    n2t_buf *b = &c->writer.buf;
    if (c->dead || len > c->limit || n2t_buf_reserve(b, frame)) {
        c->dead = true;
        return;
    }
    uint8_t *dst = b->data + b->off + b->len;
    n2t_header header = {len, N2T_OP_RASTER_TILE, flags, id};
    if (n2t_encode_header(dst, N2T_HEADER_SIZE, &header) != N2T_HEADER_SIZE ||
        n2t_encode_raster_tile(dst + N2T_HEADER_SIZE, len, tile) != (int)len) {
        c->dead = true;
        return;
    }
    b->len += frame;
    if (c->kind != N2T_CONN_RAW && !batch)
        wrap_writer(c);
}

static bool remote_zstd(client *c)
{
    return (c->caps & N2T_CAP_ZSTD) &&
           ((c->caps & N2T_CAP_REMOTE_REPLAY) ||
            !(n2t_transport_capabilities(c->transport) & N2T_TRANSPORT_CAP_LOCAL));
}

/* tile_pixels already bounds the raw payload. Limit optional Zstd scratch
 * to the largest result worth sending, saving at least 1/8 of pixel bytes. */
static size_t send_replay_tile(client *c, view *v, n2t_raster_tile tile)
{
    const uint8_t *rgba = tile.pixels.data;
    uint32_t raw = tile.pixels.len;
    uint16_t flags = 0;
    uint8_t *compressed = NULL;
    uint32_t minimum = (v->cropped_mask & (1u << v->region)) ? 64 : 4096;
    if (raw >= minimum && remote_zstd(c)) {
        size_t cap = raw * 7 / 8;
        compressed = malloc(cap);
        if (compressed) {
            int n = n2t_compress_zstd(compressed, cap, tile.pixels.data, raw);
            if (n > 0 && (size_t)n <= cap) {
                tile.pixels = (n2t_bytes){compressed, (uint32_t)n};
                flags = N2T_FLAG_COMPRESSED_ZSTD;
            }
        }
    }
    /* Keep the winning RGBA encoding intact until every alpha is known. */
    uint32_t rgb = raw / 4 * 3;
    if (!v->acked && !v->count && (c->caps & N2T_CAP_RGB8_REPLAY) &&
        rgb < tile.pixels.len) {
        uint32_t i = 3;
        while (i < raw && rgba[i] == 255)
            i += 4;
        if (i >= raw) {
            if (!compressed)
                compressed = malloc(rgb);
            if (compressed) {
                for (i = 0; i < raw / 4; ++i)
                    memcpy(compressed + 3 * i, rgba + 4 * i, 3);
                tile.format = N2T_PIXEL_FORMAT_RGB8;
                tile.stride = tile.w * 3;
                tile.pixels = (n2t_bytes){compressed, rgb};
                flags = 0;
            }
        }
    }
    append_replay_tile(c, v->stream, flags, &tile);
    free(compressed);
    return raw - tile.pixels.len;
}

static void retire_snapshot(client *c, publication *p)
{
    if (p->id && p->fd >= 0)
        close(p->fd);
    c->server->shm_bytes -= p->bytes;
    *p = (publication){0};
}

static bool replay_shm(client *c, view *v)
{
    if (!(c->caps & N2T_CAP_SHM_REPLAY) || c->limit < SHM_ATTACH_BYTES ||
        c->last_snapshot == UINT32_MAX)
        return false;
    n2t_server *s = c->server;
    publication *slot = NULL;
    size_t used = 0;
    for (unsigned i = 0; i < SHM_SLOTS; ++i) {
        used += c->snapshots[i].bytes;
        if (!c->snapshots[i].id)
            slot = &c->snapshots[i];
    }
    uint32_t w = v->replay_size.width, h = v->replay_size.height;
    uint64_t pixels = (uint64_t)w * h;
    if (!slot || pixels > (SHM_VIEWER_LIMIT - used) / 4 ||
        pixels > (SHM_SERVER_LIMIT - s->shm_bytes) / 4)
        return false;
    uint64_t selected = 0;
    for (unsigned i = 0; i < v->replay.count; ++i) {
        n2t_scene_rect r = v->replay.rects[i];
        selected += (uint64_t)r.w * r.h * 4;
    }
    if (selected < SHM_THRESHOLD || selected > SHM_VIEWER_LIMIT - s->shm_work)
        return false;
    n2t_buf *b = outbox(c);
    if (n2t_buf_reserve(b, (v->replay.count + 2) * (N2T_HEADER_SIZE + SHM_ATTACH_BYTES)))
        return false;
    size_t bytes = pixels * 4;
    int fd = n2t_shm_snapshot_fd(bytes);
    if (fd < 0)
        return false;
    s->shm_work += selected;
    /* pwrite reports backing allocation failure without risking a mapping SIGBUS. */
    for (unsigned i = 0; i < v->replay.count; ++i) {
        n2t_scene_rect r = v->replay.rects[i];
        size_t off = ((size_t)r.y * w + r.x) * 4;
        size_t rows = r.w == w ? r.h : 1;
        size_t len = rows * r.w * 4;
        for (unsigned y = 0; y < r.h; y += rows, off += w * 4)
            if (pwrite(fd, v->replay_rgba + off, len, off) != (ssize_t)len)
                goto fallback;
    }
    if (n2t_shm_publish(fd))
        goto fallback;

    uint32_t id = ++c->last_snapshot;
    *slot = (publication){.id = id, .stream = v->stream, .fd = fd, .bytes = bytes, .start = b->len};
    s->shm_bytes += bytes;
    n2t_shm_attach a = {id, 0, bytes, w, h, w * 4, N2T_PIXEL_FORMAT_RGBA8};
    uint8_t body[SHM_ATTACH_BYTES];
    int len = n2t_encode_shm_attach(body, sizeof body, &a);
    send_payload_flags(c, N2T_OP_SHM_ATTACH, N2T_FLAG_HAS_FD, v->stream, body, len, 0);
    slot->marker = b->len;
    for (unsigned i = 0; i < v->replay.count; ++i) {
        n2t_scene_rect r = v->replay.rects[i];
        n2t_shm_damage d = {id, r.x, r.y, r.w, r.h, v->replay_seq};
        SEND(c, SHM_DAMAGE, v->stream, shm_damage, &d);
    }
    queue_commit(c, v, v->replay_seq);
    slot->end = b->len;
    clear_replay(c, v);
    return true;

fallback:
    close(fd);
    return false;
}

/* A replay reserves one credit, but becomes ACKable only at commit.
 * Use whole rows when possible, otherwise split a row horizontally. */
static void replay_pixels(client *c, view *v)
{
    n2t_surface *f = v->surface;
    uint32_t pixels = tile_pixels(c);
    if (!pixels) {
        report(c, N2T_OP_RASTER_TILE, -EMSGSIZE, true);
        return;
    }
    const uint8_t *rgba = v->replay_rgba;
    uint32_t stride = v->replay_size.width * 4;
    uint8_t *packed = NULL;
    /* Preserve the raw work budget even for highly compressible images. */
    size_t saved = 0;
    while (!c->dead && !c->closing && replay_queued(c) + saved < replay_budget(c)) {
        n2t_scene_rect rect = v->replay.rects[v->region];
        uint32_t y = v->offset / rect.w, x = v->offset % rect.w;
        if (y == rect.h) {
            if (++v->region < v->replay.count) {
                v->offset = 0;
                free(packed);
                packed = NULL;
                continue;
            }
            if (c->kind == N2T_CONN_CRYPTO)
                wrap_writer(c);
            queue_commit(c, v, v->replay_seq);
            clear_replay(c, v);
            if (v->geometry_pending) {
                /* Returning to the replay size would hide the resize that
                 * cleared the scene raster. Let the viewer clear it too. */
                if (v->deferred_resize.width && f->width == v->replay_size.width &&
                    f->height == v->replay_size.height)
                    SEND(c, SURFACE_CONFIGURE, f->surface_id, surface_configure,
                         &v->deferred_resize);
                send_geometry(c, f);
                v->deferred_resize = (n2t_surface_configure){0};
                v->geometry_pending = false;
            }
            break;
        }
        uint32_t w = pixels < rect.w - x ? pixels : rect.w - x;
        uint32_t h = w == rect.w ? pixels / w : 1;
        if (h > rect.h - y)
            h = rect.h - y;
        const uint8_t *src = rgba + (size_t)(rect.y + y) * stride + (rect.x + x) * 4;
        uint32_t row_bytes = w * 4;
        if (h > 1 && row_bytes != stride) {
            /* These tiles have a fixed row width and only the last can
             * have fewer rows, so reuse storage within this rectangle. */
            if (!packed)
                packed = malloc((size_t)row_bytes * h);
            if (!packed) {
                c->dead = true;
                break;
            }
            for (uint32_t row = 0; row < h; ++row)
                memcpy(packed + (size_t)row * row_bytes, src + (size_t)row * stride, row_bytes);
            src = packed;
        }
        n2t_raster_tile tile = {rect.x + x, rect.y + y, w, h, N2T_PIXEL_FORMAT_RGBA8,
                                row_bytes, {src, row_bytes * h}};
        saved += send_replay_tile(c, v, tile);
        v->offset += w * h;
    }
    /* No pending plaintext across a yield, even for a partial record. */
    if (c->kind == N2T_CONN_CRYPTO)
        wrap_writer(c);
    /* A short write already limits raw refills through the replay budget. When
     * compression saved most of the budget, wait for this batch's last
     * byte. Later control traffic must not move that boundary. */
    if (v->replay_seq && saved >= replay_budget(c) / 2)
        v->resume_after = c->written + outbox(c)->len;
    free(packed);
}

static void pack_draw(packed_draw *draw, const n2t_scene_frame *frame, replay_delta *base)
{
    draw->attempted = true;
    uint32_t raw = frame->draw_len;
    size_t cap = raw * 7 / 8;
    size_t header = base ? 12 : 4;
    if (base && base->draw.data)
        cap = base->draw.len - 1;
    if (cap <= header)
        return;
    uint8_t *packed = malloc(cap);
    if (!packed)
        return;
    int n = n2t_compress_zstd_prefix(packed + header, cap - header, frame->draw_payload, raw,
                                     base ? base->previous : (n2t_bytes){0});
    if (n <= 0) {
        free(packed);
        return;
    }
    for (unsigned i = 0; i < 4; ++i)
        packed[i] = (uint8_t)(raw >> (8 * i));
    if (base)
        n2t_encode_frame_commit(packed + 4, 8, &(n2t_frame_commit){base->previous_seq});
    draw->data = packed;
    draw->len = n + header;
}

/* A retained list may concatenate many individually legal DRAW_LISTs.
 * Split it only at balanced command boundaries for smaller peer limits. */
static void replay_draw(client *c, view *v, n2t_scene_frame *frame, replay_delta *delta,
                        bool use_prefix)
{
    uint32_t stream = v->stream;
    if (frame->draw_len <= c->limit) {
        uint16_t flags = N2T_FLAG_COMPRESSED_ZSTD;
        packed_draw local = {0};
        packed_draw *draw = &local;
        if (frame->draw_len >= 512 && (c->caps & N2T_CAP_DRAW_ZSTD) && remote_zstd(c)) {
            if (delta)
                draw = &delta->draw;
            if (!draw->attempted)
                pack_draw(draw, frame, NULL);
            if (use_prefix) {
                if (!delta->prefix.attempted)
                    pack_draw(&delta->prefix, frame, delta);
                if (delta->prefix.data) {
                    draw = &delta->prefix;
                    flags |= N2T_FLAG_ZSTD_PREFIX;
                }
            }
        }
        if (draw->data)
            send_payload_flags(c, N2T_OP_DRAW_LIST, flags, stream,
                               draw->data, draw->len, 0);
        else
            send_payload(c, N2T_OP_DRAW_LIST, stream, frame->draw_payload, frame->draw_len);
        free(local.data);
        return;
    }
    n2t_draw_iter it;
    int rc = n2t_draw_iter_init(&it, frame->draw_payload, frame->draw_len);
    while (!rc && it.remaining && !c->dead && !c->closing) {
        const uint8_t *start = it.next;
        n2t_draw_iter end = it;
        do {
            n2t_draw_command cmd;
            if (n2t_draw_iter_next(&it, &cmd) != 1 || it.next - start + 4 > c->limit)
                break;
            if (!it.depth)
                end = it;
        } while (it.remaining);
        if (end.next == start) {
            rc = -EMSGSIZE;
            break;
        }
        n2t_draw_list list = {{start, end.next - start}};
        SEND_VAR(c, DRAW_LIST, stream, draw_list, &list, 4 + list.commands.len);
        it = end;
    }
    if (rc)
        report(c, N2T_OP_DRAW_LIST, rc, true);
}

/* The session store never recycles surface IDs. Resolve dependencies against
 * live members of this tree only, then rewrite a private copy before packing. */
static bool translate_draw(client *c, view *v, n2t_scene_frame *frame, uint8_t **copy)
{
    n2t_draw_iter it;
    n2t_draw_command cmd;
    if (copy)
        v->blits = false;
    if (n2t_draw_iter_init(&it, frame->draw_payload, frame->draw_len))
        return false;
    while (it.remaining) {
        if (n2t_draw_iter_next(&it, &cmd) != 1)
            return false;
        if (cmd.header.opcode != N2T_DRAW_BLIT_SURFACE)
            continue;
        n2t_surface *src =
            n2t_session_find_surface(v->room->session, cmd.body.blit_surface.source_id);
        view *dep = find_view(c, src);
        if (copy)
            v->blits = true;
        if (!dep || !src || tree_root(src) != tree_root(v->surface))
            return false;
        if (!copy)
            continue;
        if (!*copy) {
            *copy = malloc(frame->draw_len);
            if (!*copy) {
                c->dead = true;
                return false;
            }
            memcpy(*copy, frame->draw_payload, frame->draw_len);
        }
        cmd.body.blit_surface.source_id = dep->stream;
        size_t size = N2T_DRAW_HEADER_SIZE + cmd.header.body_len;
        size_t pos = it.next - frame->draw_payload - size;
        if (n2t_encode_draw_blit_surface(*copy + pos, size, &cmd.body.blit_surface) < 0)
            return false;
    }
    return true;
}

enum { UPDATE_DRAW = 1, UPDATE_RASTER = 2, SNAPSHOT = 4, REFILL = 8 };

static bool defer_preview(client *c, view *v)
{
    if (!c->in_flight)
        return false;
    int64_t now = now_ms();
    /* Successful writes can still be queued downstream of the outbox. */
    if (now - c->drain_since <= PREVIEW_INTERVAL_MS &&
        c->ack_interval <= PREVIEW_INTERVAL_MS / c->in_flight)
        return false;
    /* New commits must not extend the wait for an eligible card. */
    if (!c->preview_retry) {
        c->preview_retry = now + PREVIEW_INTERVAL_MS;
        c->retry_stream = v->stream;
    }
    return now < c->preview_retry;
}

#ifdef __linux__
static bool surface_allowed(room *, client *, uint16_t);
static uint16_t presentation(room *, client *);

static bool video_writer(client *c, view *v)
{
    room *r = v->room;
    if (c->dead || c->closing || !v->stream || !r || r->private_id ||
        stream_mode(c, v) != N2T_VIEW_MODE_WRITER || !stream_visible(c, v) ||
        n2t_sharing_active_viewer(&r->sharing, v->surface->surface_id) != c->id ||
        !n2t_sharing_can_send_input(&r->sharing, v->surface->surface_id, c->id))
        return false;
    if (c->desktop) return true;
    if (c->auth) return surface_allowed(r, c, N2T_OP_KEY_EVENT);
    return !r->app || presentation(r, c) == N2T_VIEW_MODE_WRITER;
}

static void stop_video(client *c, view *v)
{
    if (v->encoder) {
        n2t_video_stop(v->encoder);
        --c->server->encoders;
        v->encoder = NULL;
    }
    if (v->encoding || v->lossy)
        v->repair = v->dirty = true;
    v->wake_seq = 0;
    v->overlap_delay = v->warm_ms = v->ack_ms = 0;
    v->video_base = v->encoding = v->motion = v->broad_streak = v->blocked = 0;
}

typedef struct {
    bool eligible;
    const char *reason;
    unsigned changed;
} video_frame_info;

static int64_t exact_frame_age(const view *v, int64_t now)
{
    int64_t age = 0;
    if (v->count && v->sent_at[0] > 0 && now > v->sent_at[0])
        age = now - v->sent_at[0];
    if (v->replay_seq && v->replay_started_at > 0 && now > v->replay_started_at &&
        now - v->replay_started_at > age)
        age = now - v->replay_started_at;
    return age;
}

/* Producers may submit the whole image even for a blinking cursor. */
static video_frame_info inspect_video_frame(n2t_surface *f, replay_delta *delta)
{
    unsigned w = f->width, h = f->height;
    if (!f->committed.rgba)
        return (video_frame_info){false, "no_rgba", 0};
    if (f->committed.draw_payload)
        return (video_frame_info){false, "draw", 0};
    if ((w | h) & 1)
        return (video_frame_info){false, "odd_size", 0};
    if (w > 4096 || h > 4096 || (uint64_t)w * h > 4096u * 2160u)
        return (video_frame_info){false, "too_large", 0};
    if ((uint64_t)w * h < 128u * 96u)
        return (video_frame_info){false, "too_small", 0};
    if (!delta->base)
        return (video_frame_info){false, "no_base", 0};
    unsigned changed = 0;
    for (unsigned y = 0; y < 16; ++y)
        for (unsigned x = 0; x < 16; ++x) {
            unsigned i = 4 * (((2 * y + 1) * h / 32) * w + (2 * x + 1) * w / 32);
            changed += memcmp(delta->base + i, f->committed.rgba + i, 3) != 0;
        }
    const char *reason = changed >= VIDEO_BROAD_SAMPLES ? "broad" :
                         changed >= VIDEO_PARTIAL_SAMPLES ? "partial" : "narrow";
    return (video_frame_info){true, reason, changed};
}

static bool video_pressure_motion(client *c, view *v, bool broad, size_t queue)
{
    int64_t now = now_ms();
    if (v->video_failed && !v->encoder &&
        (v->repair || !v->acked || now < v->retry_at || !v->attachment->max_in_flight)) {
        v->motion = v->broad_streak = v->blocked = 0;
        return false;
    }
    if (v->motion && now - v->motion_at >= VIDEO_IDLE_MS)
        stop_video(c, v);
    v->motion_at = now;
    if (v->motion < VIDEO_PARTIAL_MOTION) ++v->motion;
    if (!broad) v->broad_streak = 0;
    else if (v->broad_streak < VIDEO_BROAD_MOTION) ++v->broad_streak;
    if (v->encoder || !v->attachment->max_in_flight) return false;
    /* Count pressure on producer updates only. RTT alone does not imply a backlog. */
    bool behind = v->replay_seq || v->count >= v->attachment->max_in_flight ||
                  v->count == WINDOW || (v->count && queue >= VIDEO_QUEUE_BYTES);
    if (behind) {
        if (v->blocked < VIDEO_BLOCKED_MIN) ++v->blocked;
    } else
        v->blocked = 0;
    return (v->broad_streak >= VIDEO_BROAD_MOTION || v->motion >= VIDEO_PARTIAL_MOTION) &&
           v->blocked >= VIDEO_BLOCKED_MIN && now >= v->retry_at;
}

static void backoff_video(client *c, view *v)
{
    stop_video(c, v);
    v->retry_at = now_ms() + VIDEO_RETRY_MS;
}

static void prepare_video(client *c, view *v)
{
    n2t_surface *f = v->surface;
    if (c->server->encoders >= VIDEO_SLOTS ||
        !n2t_video_opaque(f->committed.rgba, 4 * f->width * f->height)) {
        backoff_video(c, v);
        return;
    }
    v->encoder = n2t_video_start();
    if (v->encoder) ++c->server->encoders;
    else backoff_video(c, v);
}

static bool begin_video(client *c, view *v)
{
    n2t_surface *f = v->surface;
    if (v->video_sent.sequence)
        v->video_base = v->video_sent.sequence;
    else if (c->video_stream != v->stream || v->video_base != v->attachment->last_acked_seq ||
        f->committed_seq <= v->video_base)
        v->video_base = 0;
    if (c->server->video_overlap >= OVERLAP_ADAPTIVE)
        v->submit_at = v->video_sent.sequence ? -1 : now_ms();
    n2t_video_stage("encode", v->stream, f->committed_seq);
    if (n2t_video_encode_frame(v->encoder, f->width, f->height,
            N2T_PIXEL_FORMAT_RGBA8, f->committed.rgba, 4 * f->width * f->height, v->video_base != 0)) {
        backoff_video(c, v);
        v->repair = true;
        return false;
    }
    v->encode_at = now_ms();
    v->encoding = f->committed_seq;
    v->dirty = false;
    return true;
}

static int64_t video_deadline(view *v)
{
    if (!v->encoding && !v->video_sent.sequence) return v->motion_at + VIDEO_IDLE_MS;
    /* Starting a prediction must never extend its reference's ACK deadline. */
    int64_t start = v->video_sent.sequence ? v->video_sent_at : v->encode_at;
    if (v->video_base) return start + VIDEO_IDLE_MS;
    /* Either endpoint can be initializing a driver on an IDR. Never extend idle motion. */
    int64_t idle = v->motion_at + VIDEO_IDLE_MS;
    int64_t limit = start + VIDEO_START_MS;
    return idle < limit ? idle : limit;
}

enum { VIDEO_STALL_MS = 100 };

static int64_t video_average(int64_t mean, int64_t sample)
{
    if (sample < 1) sample = 1;
    if (sample > 50) sample = 50;
    return mean ? (3 * mean + sample + 2) / 4 : sample;
}

static void video_encoded(view *v, int64_t now)
{
    /* Overlapped completion includes time waiting for the reference ACK. */
    if (!v->video_base || now - v->warm_at >= VIDEO_IDLE_MS)
        v->warm_ms = v->ack_ms = 0;
    if (v->video_base && v->submit_at >= 0) {
        v->warm_ms = video_average(v->warm_ms, now - v->submit_at);
        v->warm_at = now;
    }
}

static void video_feedback(view *v, int64_t now)
{
    int64_t elapsed = now - v->video_sent_at;
    if (!v->video_base || elapsed >= VIDEO_STALL_MS) {
        v->warm_ms = v->ack_ms = 0;
        return;
    }
    if (now - v->ack_at >= VIDEO_STALL_MS) v->ack_ms = 0;
    v->ack_ms = video_average(v->ack_ms, elapsed);
    v->ack_at = now;
}

static int64_t video_overlap_at(view *v, enum overlap_mode mode)
{
    int64_t delay = v->overlap_delay;
    if (mode >= OVERLAP_ADAPTIVE)
        delay = v->ack_ms - v->warm_ms - (mode == OVERLAP_EARLY ? 2 : 0);
    return v->video_sent_at + (delay > 0 ? delay : 0);
}

static bool video_overlap_ready(view *v, enum overlap_mode mode, int64_t now)
{
    if (mode >= OVERLAP_ADAPTIVE && (!v->ack_ms || !v->warm_ms ||
        now - v->ack_at >= VIDEO_STALL_MS || now - v->warm_at >= VIDEO_IDLE_MS ||
        now - v->video_sent_at >= 2 * v->ack_ms))
        return false;
    return now >= video_overlap_at(v, mode) && now < video_deadline(v);
}

static bool can_overlap(client *c, view *v)
{
    return v->encoder && v->video_sent.sequence && !v->encoding && v->video_base &&
           c->video_stream == v->stream && v->video_base == v->attachment->last_acked_seq &&
           v->surface->committed_seq > v->video_sent.sequence && v->count == 1 &&
           v->attachment->max_in_flight && !v->repair && !c->desktop_pending &&
           !surface_record(v->room, v->surface)->gpu_wait && !replay_queued(c);
}

static int64_t video_poll_at(view *v)
{
    int64_t deadline = video_deadline(v);
    return v->wake_seq && v->wake_at < deadline ? v->wake_at : deadline;
}

static void service_video(client *c, view *v)
{
    if (v->repair || !video_writer(c, v)) {
        stop_video(c, v);
        return;
    }
    if (!v->encoding) {
        int64_t now = now_ms();
        if (now >= video_deadline(v))
            stop_video(c, v);
        else if (v->wake_seq && now >= v->wake_at) {
            uint64_t seq = v->wake_seq;
            v->wake_seq = 0;
            if (v->dirty && seq == v->surface->committed_seq &&
                v->wake_ref == v->video_sent.sequence && v->sent[0] == v->wake_ref &&
                (c->caps & N2T_CAP_H264) && !v->video_disabled && !v->replay_seq &&
                can_overlap(c, v) && video_overlap_ready(v, OVERLAP_TIMED, now) &&
                begin_video(c, v)) {
                const char *stages = getenv("N2T_VIDEO_STAGES");
                if (stages && !strcmp(stages, "1"))
                    fprintf(stderr, "n2t-timed %u %llu\n", v->stream, (unsigned long long)seq);
            }
        }
        return;
    }
    if (now_ms() >= video_deadline(v)) {
        backoff_video(c, v);
        return;
    }
    /* Leave completed work in the helper until exact or video ACK. */
    if (v->count || v->replay_seq) return;
    const void *packet;
    size_t bytes;
    int rc = n2t_video_finish(v->encoder, &packet, &bytes);
    if (!rc) return;
    if (rc > 0) n2t_video_stage("encoded", v->stream, v->encoding);
    /* Include both headers, commit and transport wrapping in the queue budget. */
    if (rc < 0 || now_ms() - v->motion_at >= VIDEO_IDLE_MS || bytes + 28 > c->limit ||
        bytes + 4096 + replay_queued(c) > HIGH_WATER || c->desktop_pending ||
        !v->attachment->max_in_flight) {
        if (rc < 0 || bytes + 28 > c->limit) v->video_disabled = true;
        backoff_video(c, v);
        return;
    }
    n2t_surface *f = v->surface;
    if (v->video_base && (c->video_stream != v->stream ||
                          v->video_base != v->attachment->last_acked_seq ||
                          v->encoding <= v->video_base)) {
        stop_video(c, v);
        return;
    }
    if (n2t_video_is_idr(v->encoder)) v->video_base = 0;
    if (c->server->video_overlap >= OVERLAP_ADAPTIVE) video_encoded(v, now_ms());
    c->video_stream = v->stream;
    n2t_h264_frame m = {v->encoding, v->video_base, f->width, f->height, {packet, bytes}};
    SEND_VAR(c, H264_FRAME, v->stream, h264_frame, &m, bytes + 28);
    queue_commit(c, v, v->encoding);
    if (!c->dead && !c->closing) {
        n2t_video_stage("queued", v->stream, v->encoding);
        n2t_video_trace("encode", v->stream, v->encoding, v->video_base, v->encoder);
    }
    v->video_sent_at = now_ms();
    v->video_sent = (n2t_h264_failed){v->encoding, f->width, f->height};
    v->encoding = 0;
    v->lossy = true;
}
#endif

static void deliver(client *c, view *v, unsigned updates, replay_delta *delta)
{
    n2t_surface *f = v->surface;
    if (c->dead || c->closing)
        return;
    uint16_t mode = stream_mode(c, v);
    if (!mode)
        return;
#ifdef __linux__
    if (delta) v->wake_seq = 0;
    if ((c->caps & N2T_CAP_H264) && !v->video_disabled && delta) {
        bool writer = (updates & UPDATE_RASTER) && video_writer(c, v);
        video_frame_info info = writer ? inspect_video_frame(f, delta)
                                       : (video_frame_info){false, "not_writer", 0};
        bool broad = info.eligible && info.changed >= VIDEO_BROAD_SAMPLES;
        bool moving = info.eligible && info.changed >= VIDEO_PARTIAL_SAMPLES;
        size_t queue = replay_queued(c);
        bool pressure = moving && video_pressure_motion(c, v, broad, queue);
        bool prepare = pressure && !v->repair && !c->desktop_pending &&
                       !surface_record(v->room, f)->gpu_wait;
        if (c->trace_video)
            fprintf(stderr, "n2t-select stream=%u seq=%llu writer=%d broad=%d motion=%u "
                    "blocked=%u pressure=%d prepare=%d eligible=%d reason=%s "
                    "changed=%u size=%ux%u queue=%zu age=%lld encoder=%d\n",
                    v->stream, (unsigned long long)f->committed_seq, writer, broad,
                    moving ? v->motion : 0, moving ? v->blocked : 0, pressure, prepare,
                    info.eligible, info.reason, info.changed, f->width, f->height, queue,
                    (long long)exact_frame_age(v, now_ms()), !!v->encoder);
        if (moving) {
            if (prepare) {
                prepare_video(c, v);
                if (v->encoder && begin_video(c, v)) return;
            }
            /* Only overlap warm predictions. Later commits coalesce via dirty. */
            enum overlap_mode overlap = c->server->video_overlap;
            if (overlap && can_overlap(c, v)) {
                if (video_overlap_ready(v, overlap, v->motion_at)) {
                    if (begin_video(c, v)) return;
                } else if (overlap == OVERLAP_TIMED && !v->replay_seq &&
                           v->sent[0] == v->video_sent.sequence) {
                    int64_t at = video_overlap_at(v, overlap);
                    if (at > v->motion_at && video_overlap_ready(v, overlap, at)) {
                        v->wake_at = at;
                        v->wake_seq = f->committed_seq;
                        v->wake_ref = v->video_sent.sequence;
                    }
                }
            }
        } else
            stop_video(c, v);
    }
    if (v->encoding || v->video_sent.sequence) {
        v->dirty = true;
        return;
    }
#endif
    if ((v->dirty || (updates & SNAPSHOT)) && f->committed.rgba && v->room &&
        surface_record(v->room, f)->gpu_wait) {
        v->dirty = true;
        return;
    }
    /* A dirty preview borrows the latest committed scene until the queue drains. */
    if (c->desktop_pending || v->replay_seq || v->count >= v->attachment->max_in_flight ||
        v->count == WINDOW || replay_queued(c) >= HIGH_WATER ||
        (mode == N2T_VIEW_MODE_PREVIEW &&
         (v->count || replay_queued(c) ||
          (!(updates & REFILL) && (v->dirty || c->preview_retry)) || defer_preview(c, v)))) {
        v->dirty = true;
        return;
    }
    if (mode == N2T_VIEW_MODE_PREVIEW && f->committed_seq) {
        c->last_preview = v->stream;
        if (v->stream == c->retry_stream)
            c->preview_retry = 0;
    }
#ifdef __linux__
    if (v->encoder && !v->repair && !v->count && video_writer(c, v) &&
        f->committed_seq > v->attachment->last_acked_seq &&
        now_ms() - v->motion_at < VIDEO_IDLE_MS && begin_video(c, v))
        return;
    if (v->lossy || v->repair) {
        stop_video(c, v);
        v->lossy = v->repair = false;
        /* The old ACK can update credit but cannot seed a delta. */
        v->window_ack = v->acked && f->committed_seq && f->committed.rgba;
        v->acked = false;
        v->dirty = true;
    }
#endif
    bool snapshot = v->dirty || (updates & SNAPSHOT);
    /* A resize clears raster_base_seq, even if the original size returns. */
    bool has_base = !v->initial && !v->count && v->acked && f->raster_base_seq &&
                    v->attachment->last_acked_seq == f->raster_base_seq;
    v->dirty = false;
    if (snapshot && !c->desktop) {
        if (!v->initial)
            send_geometry(c, f);
        v->initial = false;
        send_title(c, f);
    }
    if (!f->committed_seq)
        return;
    if (f->committed.draw_payload && (snapshot || (updates & UPDATE_DRAW))) {
        /* Only the last unsplit, untranslated draw on the connection can be a base. */
        bool prefix = (c->caps & N2T_CAP_ZSTD_PREFIX) && !snapshot && delta &&
                      delta->previous.len && !v->count && v->acked &&
                      c->prefix_stream == v->stream && v->draw_seq == delta->previous_seq &&
                      v->attachment->last_acked_seq == v->draw_seq;
        c->prefix_stream = 0;
        n2t_scene_frame frame = f->committed;
        uint8_t *copy = NULL;
        if (!c->desktop || translate_draw(c, v, &frame, &copy)) {
            if (copy)
                frame.draw_payload = copy;
            replay_draw(c, v, &frame, copy ? NULL : delta, prefix && !copy);
            if (!copy && frame.draw_len <= c->limit && (c->caps & N2T_CAP_ZSTD_PREFIX)) {
                c->prefix_stream = v->stream;
                v->draw_seq = f->committed_seq;
            }
        } else {
            /* Retire stale commands if a dependency left this source tree. */
            n2t_draw_list empty = {0};
            SEND(c, DRAW_LIST, v->stream, draw_list, &empty);
        }
        free(copy);
    }
    if ((c->caps & (N2T_CAP_RASTER_TILE | N2T_CAP_SHM_REPLAY)) && f->committed.rgba &&
        (snapshot || (updates & UPDATE_RASTER))) {
        /* A commit or resize may retire the scene image between tiles. */
        v->replay_rgba = n2t_pixels_retain(f->committed.rgba);
        v->replay_seq = f->committed_seq;
        v->replay_started_at = now_ms();
        v->replay_size = (n2t_scene_extent){f->width, f->height};
        v->region = 0;
        v->cropped_mask = 0;
        v->replay.count = 1;
        v->replay.rects[0] = (n2t_scene_rect){0, 0, f->width, f->height};
        n2t_scene_rect damage = f->committed.raster_damage;
        if (has_base && damage.w && damage.h && damage.x < f->width && damage.y < f->height &&
            damage.w <= f->width - damage.x && damage.h <= f->height - damage.y) {
            v->replay.rects[0] = damage;
            if (!snapshot && delta)
                select_damage(c, v, delta);
        }
        if (v->replay.count) {
            if (!replay_shm(c, v))
                replay_pixels(c, v);
        } else {
            queue_commit(c, v, v->replay_seq);
            clear_replay(c, v);
        }
    } else
        queue_commit(c, v, f->committed_seq);
}

static int acknowledge(client *c, view *v, n2t_frame_ack *m)
{
    unsigned i = 0;
    while (i < v->count && v->sent[i] != m->sequence)
        ++i;
    if (i == v->count) {
        if ((!v->acked && !v->window_ack) || m->sequence != v->attachment->last_acked_seq)
            return -EPROTO;
    } else {
        int64_t now = now_ms();
        c->ack_interval = (now - c->drain_since) / (i + 1);
        c->drain_since = now;
        c->in_flight -= i + 1;
        v->count -= i + 1;
        memmove(v->sent, v->sent + i + 1, v->count * sizeof *v->sent);
        memmove(v->sent_at, v->sent_at + i + 1, v->count * sizeof *v->sent_at);
        v->window_ack = false;
        v->acked = true;
    }
    int rc = n2t_attachment_ack(v->attachment, m);
#ifdef __linux__
    if (!rc && v->video_sent.sequence == m->sequence) {
        v->wake_seq = 0;
        n2t_video_stage("acked", v->stream, m->sequence);
        int64_t now = now_ms();
        if (v->encoder && (now >= video_deadline(v) ||
                           (v->encoding && v->video_base != m->sequence)))
            stop_video(c, v);
        if (v->encoder && c->server->video_overlap >= OVERLAP_ADAPTIVE)
            video_feedback(v, now);
        else if (v->encoder && c->server->video_overlap == OVERLAP_HALF)
            v->overlap_delay = v->video_base ? (now - v->video_sent_at) / 2 : 0;
        v->video_base = v->encoder ? m->sequence : 0;
        v->video_sent.sequence = 0;
    }
    if (!rc) offer_gpu(c, v);
#endif
    if (!rc && v->dirty && stream_mode(c, v) != N2T_VIEW_MODE_PREVIEW)
        deliver(c, v, SNAPSHOT, NULL);
    return rc;
}

static uint16_t presentation(room *r, client *c)
{
    if (!c->window || c->auth || !r->app || r->app->reason)
        return 0;
    for (lease *l = r->leases; l; l = l->next) {
        client *owner = lookup(r->server, l->client_id);
        if (owner && owner->window == c->window && l->confirmed &&
            (!l->deadline || l->deadline > now_ms()))
            return l->mode;
    }
    return 0;
}

/* Window selections survive surface replacement but confer no access on their own. */
static preview_selection **find_preview(client *c, room *r)
{
    preview_selection **it = &c->previews;
    while (*it && (*it)->room != r)
        it = &(*it)->next;
    return it;
}

static void forget_preview(client *c, room *r)
{
    preview_selection **it = find_preview(c, r);
    if (*it) {
        preview_selection *old = *it;
        *it = old->next;
        free(old);
    }
}

static bool previewing(room *r, client *c)
{
    if (!c->auth)
        return presentation(r, c) == N2T_VIEW_MODE_PREVIEW;
    if (!viewer(c))
        return false;
    for (lease *l = r->leases; l; l = l->next)
        if (l->client_id == c->id && l->mode == N2T_VIEW_MODE_PREVIEW)
            return true;
    return false;
}

static int attach_one(room *r, client *c, n2t_surface *f)
{
    if (find_view(c, f))
        return 0;
    view *v = calloc(1, sizeof *v);
    if (!v)
        return -ENOMEM;
    if (c->attaching == N2T_VIEW_MODE_PREVIEW || previewing(r, c)) {
        /* Preview credit is private to the stream, outside interactive membership. */
        v->credit = (n2t_attachment){.read_only = true, .max_in_flight = 1};
        v->attachment = &v->credit;
    } else {
        int rc = n2t_session_attach_surface(r->session, c->id, f->surface_id);
        if (!rc) {
            rc = n2t_sharing_attach(&r->sharing, f->surface_id, c->id);
            if (rc)
                n2t_session_detach_client(r->session, c->id, f->surface_id);
        }
        if (rc) {
            free(v);
            return rc;
        }
        v->attachment = n2t_session_attachment(r->session, c->id, f->surface_id);
        v->attachment->read_only |= r->session->default_read_only;
    }
    v->room = r;
    v->surface = f;
    v->stream = f->surface_id;
    /* Preserve traversal order for deferred frames and titles. */
    view **tail = &c->views;
    while (*tail)
        tail = &(*tail)->next;
    *tail = v;
    if (!c->attaching)
        update_visibility(r, f);
    /* A viewer selecting this subtree needs its configure before any
     * descendant placements, even when an ancestor fills the queue. */
    send_geometry(c, f);
    v->initial = true;
    /* A direct join can revoke the writer's GPU link only after the lease binds. */
    if (c->attaching && surface_record(r, f)->gpu_link)
        v->dirty = true;
    else
        deliver(c, v, SNAPSHOT, NULL);
    return 0;
}

static int attach_tree(room *r, client *c, n2t_surface *root)
{
    size_t n = n2t_scene_collect_visible(root, NULL, 0);
    n2t_surface **nodes = calloc(n, sizeof *nodes);
    if (!nodes)
        return -ENOMEM;
    n2t_scene_collect_visible(root, nodes, n);
    int rc = 0;
    for (size_t i = 0; !rc && i < n; ++i) {
        n2t_surface *f = nodes[i];
        if (i)
            SEND(c, COMPOSE_EMBED, f->parent->surface_id, compose_embed, &f->placement);
        rc = attach_one(r, c, f);
    }
    free(nodes);
    return rc;
}

static int update_permissions(room *r, client *c, bool requested_ro)
{
    bool locked = requested_ro || r->session->default_read_only;
    uint32_t focus = n2t_sharing_focused_surface(&r->sharing, c->id);
    if (locked && focus)
        n2t_sharing_set_focus(&r->sharing, focus, c->id, 0);
    for (view *v = c->views; v; v = v->next) {
        if (v->surface->session_id == r->session->session_id) {
            if (locked)
                cancel_pointer(r, c, v);
            v->attachment->read_only = locked;
            if (locked) {
                stop_gpu(v);
#ifdef __linux__
                stop_video(c, v);
#endif
            }
        }
    }
    return n2t_sharing_set_client(&r->sharing, c->id, c->auth ? N2T_CLIENT_ROLE_VIEWER : c->role, locked, !locked);
}

static int attach_roots(room *r, client *c)
{
    n2t_session *s = r->session;
    int rc = 0;
    size_t n = n2t_session_surface_ids(s, NULL, 0);
    if (!n)
        return 0;
    uint32_t *ids = calloc(n, sizeof *ids);
    if (!ids)
        return -ENOMEM;
    n2t_session_surface_ids(s, ids, n);
    /* The default viewer selects the first configure. Embedding the
     * original root can promote a tree created after other top-levels. */
    n2t_surface *root = n2t_session_find_surface(s, s->root_surface_id);
    if (root)
        rc = attach_tree(r, c, root);
    while (n && !rc) {
        n2t_surface *f = n2t_session_find_surface(s, ids[--n]);
        if (f != root && !f->parent)
            rc = attach_tree(r, c, f);
    }
    free(ids);
    return rc;
}

static int resize(room *, n2t_surface *, uint32_t, bool);

static int join(room *r, client *c, bool ro)
{
    n2t_session *s = r->session;
    n2t_attachment *a = n2t_session_attachment(s, c->id, 0);
    bool joining = !a;
    if (joining) {
        int rc = n2t_session_attach_client(s, c->id, c->auth ? N2T_CLIENT_ROLE_VIEWER : c->role, ro);
        if (rc)
            return rc;
        r->cancelled = false;
        a = n2t_session_attachment(s, c->id, 0);
    }
    if (!viewer(c))
        return 0;
    /* Keep the requested permission separate from the room-wide policy. */
    bool was_locked = a->read_only || s->default_read_only;
    a->read_only = ro || c->role == N2T_CLIENT_ROLE_SPECTATOR;
    int rc = update_permissions(r, c, a->read_only);
    if (rc)
        return rc;
    if (!joining && was_locked != (a->read_only || s->default_read_only))
        for (view *v = c->views; v; v = v->next)
            if (v->room == r)
                resize(r, v->surface, 0, false);
    /* A viewer can send focus and resize on its first configure. Replay
     * non-default room policy first, even if the room is still empty. */
    if (joining && (c->caps & N2T_CAP_SHARING) &&
        (s->default_read_only || s->resize_policy != N2T_RESIZE_POLICY_ACTIVE_CLIENT)) {
        n2t_share_policy policy = {s->default_read_only, s->resize_policy};
        SEND(c, SHARE_POLICY, s->session_id, share_policy, &policy);
    }
    return attach_roots(r,c);
}

static void release_buffers(room *r, n2t_surface *f)
{
    n2t_shm_release m;
    while (n2t_scene_take_release(f, &m))
        SEND(lookup(r->server, f->owner_client_id), SHM_RELEASE, f->surface_id, shm_release, &m);
}

static void reset_delivery(client *c, view *v)
{
    stop_gpu(v);
#ifdef __linux__
    stop_video(c, v);
    v->video_sent.sequence = 0;
    v->lossy = v->repair = false;
#endif
    clear_replay(c, v);
    c->in_flight -= v->count;
    v->count = 0;
}

static void new_stream(client *c, view *v)
{
    reset_delivery(c, v);
    v->acked = v->window_ack = v->remap = false;
    v->fresh = true;
    v->credit = (n2t_attachment){.max_in_flight = 1};
    v->stream = ++c->desktop->last_stream;
    if (!v->stream)
        c->dead = true;
}

static int configure(room *r, n2t_surface *f, n2t_surface_configure *m)
{
    if ((uint64_t)m->width * m->height > MAX_PIXELS)
        return -EMSGSIZE;
    bool resized = m->width != f->width || m->height != f->height;
    bool changed_size = resized || m->scale != f->scale;
    int rc = n2t_scene_configure(f, m);
    if (rc)
        return rc;
    release_buffers(r, f);
    if (changed_size)
        invalidate(r);
    for (client *c = r->server->clients; c; c = c->next) {
        if (resized && c->id == f->owner_client_id && c->pressure_until &&
            c->pressure_header.target_id == f->surface_id)
            c->pressure_resized = true;
        view *v = find_view(c, f);
        if (v && changed_size)
            stop_gpu(v);
#ifdef __linux__
        /* Direct viewers reset their decoder on every SURFACE_CONFIGURE. */
        if (v && (changed_size || !c->desktop)) {
            bool discard = resized && (v->encoding || v->lossy);
            stop_video(c, v);
            if (discard)
                v->dirty = v->lossy = v->repair = false;
        }
#endif
        if (v)
            v->draw_seq = 0;
        if (c->desktop) {
            if (v && resized)
                new_stream(c, v);
            continue;
        }
        if (v && v->replay_seq) {
            v->geometry_pending = true;
            if (m->width != v->replay_size.width || m->height != v->replay_size.height)
                v->deferred_resize = *m;
        } else if (v)
            send_geometry(c, f);
    }
    return 0;
}

static bool resize_dimensions_ok(uint32_t w, uint32_t h) { return w <= 16384 && h <= 16384; }

static uint32_t active_voter(room *r, n2t_surface *f)
{
    uint32_t id = f->surface_id, active = 0;
    uint64_t latest = 0;
    for (n2t_attachment *a = r->session->attachments; a; a = a->next) {
        if (a->surface_id != id || !n2t_session_vote(r->session, a))
            continue;
        client *c = lookup(r->server, a->attached_client_id);
        if (!c)
            continue;
        uint64_t order;
        if (c->desktop) {
            n2t_desktop *d = c->desktop;
            view *leaf = d->focused ? eligible(c, &d->current, d->current.focus) : NULL;
            if (!leaf || tree_root(leaf->surface) != f)
                continue;
            order = d->focus_order;
        } else {
            uint32_t focus = n2t_sharing_focused_surface(&r->sharing, c->id);
            n2t_surface *leaf = n2t_session_find_surface(r->session, focus);
            if (!leaf || (leaf != f && tree_root(leaf) != f))
                continue;
            view *v = find_view(c, leaf);
            if (!v)
                continue;
            order = v->focus_order;
        }
        if (order > latest) {
            latest = order;
            active = c->id;
        }
    }
    return active;
}

static int resize(room *r, n2t_surface *f, uint32_t fallback, bool notify)
{
    uint32_t id = f->surface_id;
    uint32_t active = r->session->resize_policy == N2T_RESIZE_POLICY_ACTIVE_CLIENT
                          ? active_voter(r, f) : 0;
    n2t_resize_event m;
    int rc = n2t_session_effective_viewport(r->session, id, active ? active : fallback, &m);
    if (rc)
        return rc;
    if (m.width != f->width || m.height != f->height || m.scale != f->scale) {
        n2t_surface_configure geometry = {m.width, m.height, m.scale};
        rc = configure(r, f, &geometry);
        if (rc)
            return rc;
        notify = true;
    }
    if (notify) {
        client *owner = lookup(r->server, f->owner_client_id);
        send_geometry(owner, f);
        SEND(owner, RESIZE_EVENT, id, resize_event, &m);
    }
    return 0;
}

static void detach(room *r, client *c, n2t_surface *f, bool destroying)
{
    view **it = &c->views;
    while (*it) {
        view *v = *it;
        if (v->surface->session_id != r->session->session_id) {
            it = &v->next;
            continue;
        }
        if (!f || f == v->surface || f->surface_id == v->pointer_surface)
            cancel_pointer(r, c, v);
        if (f && f != v->surface) {
            it = &v->next;
            continue;
        }
        uint32_t id = v->surface->surface_id;
        *it = v->next;
        if (c->desktop) {
            if (v->writer) {
                n2t_sharing_detach(&r->sharing, id, c->id);
                n2t_session_detach_client(r->session, c->id, id);
                if (!destroying && !v->surface->parent) resize(r, v->surface, 0, false);
            }
        } else if (v->attachment != &v->credit) {
            bool focused = !destroying && f && f->parent &&
                           n2t_sharing_focused_surface(&r->sharing, c->id) == id;
            n2t_sharing_detach(&r->sharing, id, c->id);
            n2t_session_detach_client(r->session, c->id, id);
            if (!destroying)
                resize(r, v->surface, 0, false);
            if (focused)
                resize(r, tree_root(f), 0, false);
        }
        if (!destroying)
            update_visibility(r, v->surface);
#ifdef __linux__
        /* Bound late failure history per viewer to the last VIDEO_SLOTS destroyed video streams. */
        if (destroying && !c->desktop && v->video_sent.sequence) {
            unsigned i = c->next_retired++ % VIDEO_SLOTS;
            c->retired_video[i].stream = v->stream;
            c->retired_video[i].sent = v->video_sent;
        }
#endif
        reset_delivery(c, v);
        free(v);
    }
    if (!f) {
        forget_preview(c, r);
        n2t_sharing_remove_client(&r->sharing, c->id);
        n2t_pubsub_remove_client(&r->broker, c->id);
        n2t_session_detach_client(r->session, c->id, 0);
    }
}

static void destroy_surface(room *r, n2t_surface *f)
{
    invalidate(r);
    if (r->app && !r->app->published && f->surface_id == r->session->root_surface_id)
        r->app->committed = 0;
    for (client *c = r->server->clients; c; c = c->next) {
        if (!find_view(c, f))
            continue;
        if (c->desktop) {
            n2t_desktop *d = c->desktop;
            if (d->overlay_session == f->session_id)
                d->overlay_session = 0;
            bool focused = d->current.focus.surface == f->surface_id;
            if (focused || d->capture.surface == f->surface_id || d->hover.surface == f->surface_id) {
                cancel_desktop(c, focused);
                if (focused)
                    d->current.focus = (target){0};
            }
            detach(r, c, f, true);
            d->dirty = true;
            continue;
        }
        if (f->parent && find_view(c, f->parent)) {
            n2t_compose_remove m = {f->surface_id};
            SEND(c, COMPOSE_REMOVE, f->parent->surface_id, compose_remove, &m);
        }
        send_payload(c, N2T_OP_SURFACE_DESTROY, f->surface_id, NULL, 0);
        detach(r, c, f, true);
    }
    owned **it = &r->surfaces;
    while ((*it)->surface != f)
        it = &(*it)->next;
    owned *old = *it;
    *it = old->next;
    free(old);
    bool active = r->session->resize_policy == N2T_RESIZE_POLICY_ACTIVE_CLIENT;
    n2t_surface *root = active && f->parent ? tree_root(f) : NULL;
    bool promote = active || r->session->resize_policy == N2T_RESIZE_POLICY_FIXED_SCALED;
    while (promote && f->first_child) {
        n2t_surface *child = f->first_child;
        n2t_scene_remove(f, child->surface_id);
        resize(r, child, 0, false);
    }
    n2t_sharing_remove_surface(&r->sharing, f->surface_id);
    n2t_session_remove_surface(r->session, f->surface_id);
    --r->server->num_surfaces;
    if (root)
        resize(r, root, 0, false);
}

#define DECODE(type)                                                                               \
    n2t_##type m;                                                                                  \
    if (n2t_decode_##type(&m, p, len) != (int)len) {                                               \
        return -EPROTO;                                                                            \
    }

static n2t_session *managed_by_name(n2t_server *s, const char *name)
{
    for (room *r = s->rooms; r; r = r->next)
        if (r->app && !strcmp(name, r->session->name))
            return r->session;
    return NULL;
}

static int new_room(client *c, const char *name, process *app, room **out)
{
    n2t_server *s = c->server;
    if (app && managed_by_name(s, name))
        return -EEXIST;
    room *r = calloc(1, sizeof *r);
    if (!r)
        return -ENOMEM;
    char *label = app ? strdup(name) : NULL;
    int rc = app && !label ? -ENOMEM :
             n2t_session_store_create(&s->store, app ? NULL : name, &r->session);
    if (rc) {
        free(label);
        free(r);
        return rc;
    }
    if (app)
        r->session->name = label;
    ++s->num_sessions;
    r->app = app;
    r->session->managed = app != NULL;
    if (!app)
        s->list_bytes += 12 + (name ? strlen(name) : 0);
    r->creator = c->id;
    r->server = s;
    r->session->resize_policy = s->cfg.default_resize_policy;
    r->session->default_read_only = s->cfg.default_read_only;
    n2t_pubsub_init(&r->broker);
    n2t_sharing_init(&r->sharing);
    r->sharing.context = r;
    r->sharing.on_focus = on_focus;
    r->sharing.on_presence = on_presence;
    r->next = s->rooms;
    s->rooms = r;
    randombytes_buf(r->uuid, sizeof r->uuid);
    r->uuid[6] = (r->uuid[6] & 15) | 64;
    r->uuid[8] = (r->uuid[8] & 63) | 128;
    *out = r;
    return 0;
}

static void name_from_title(room *, n2t_string);
static void changed(room *, uint16_t, uint16_t);
static uint64_t management_caps(client *);

static void desktop_event(client *);

int n2t_server_bind_producer(n2t_server *s, uint32_t session, pid_t child, n2t_transport *t, bool allow_gpu)
{
    if (!s || !t || child <= 0)
        return -EINVAL;
    for (room *r = s->rooms; r; r = r->next) {
        process *app = r->app;
        if (r->session->session_id == session && app && app->pid == child && !app->reason &&
            app->producer && !app->producer->id) {
            n2t_transport_destroy(app->producer->transport);
            app->producer->transport = t;
            app->allow_gpu = allow_gpu;
            return 0;
        }
    }
    return -ENOENT;
}

int n2t_server_add_viewer(n2t_server *s, n2t_transport *t, uint64_t window)
{
    if (!window)
        return -EINVAL;
    int rc = n2t_server_add_client(s, t, N2T_CONN_RAW);
    if (!rc)
        s->clients->window = window;
    return rc;
}

int n2t_server_present(n2t_server *s, uint32_t id, uint64_t window)
{
    if (!s || !window)
        return -EINVAL;
    client *c = lookup(s, id);
    if (!c || !c->auth || !c->auth->grant.control_only)
        return -ENOENT;
    if (c->window && c->window != window)
        return -EACCES;
    c->window = window;
    return 0;
}

static n2t_string text(const char *s)
{
    return (n2t_string){s ? s : "", s ? strlen(s) : 0};
}
static int control(client *c, uint16_t op, const uint8_t *p, size_t len)
{
    n2t_server *s = c->server;
    switch (op) {
    case N2T_OP_HELLO: {
        DECODE(hello);
        if (c->id || m.magic != N2T_MAGIC_U32 || m.major != N2T_VERSION_MAJOR ||
            m.role < N2T_CLIENT_ROLE_PLUGIN || m.role > N2T_CLIENT_ROLE_ADMIN ||
            !n2t_valid_text(m.name) || s->last_id == UINT32_MAX)
            return -EPROTO;
        c->name.data = strndup(m.name.data, m.name.len);
        if (!c->name.data)
            return -ENOMEM;
        c->name.len = m.name.len;
        c->id = ++s->last_id;
        c->role = m.role;
        if ((c->window && !c->auth && !viewer(c)) ||
            (c->auth && c->auth->grant.role != m.role) ||
            (c->producer && m.role != N2T_CLIENT_ROLE_PLUGIN))
            return -EPROTO;
        uint64_t supported = N2T_CAP_LZ4 | N2T_CAP_ZSTD | N2T_CAP_DRAW_LIST | N2T_CAP_RASTER_TILE |
                             N2T_CAP_COMPOSE | N2T_CAP_SHARING;
        if (!c->producer)
            supported |= N2T_CAP_PUBSUB;
        if (c->role == N2T_CLIENT_ROLE_VIEWER || c->role == N2T_CLIENT_ROLE_SPECTATOR) {
            supported |= N2T_CAP_REMOTE_REPLAY;
            uint64_t base = N2T_CAP_REMOTE_REPLAY | N2T_CAP_RASTER_TILE;
            if (m.minor >= 2 && (m.caps & base) == base)
                supported |= N2T_CAP_RGB8_REPLAY;
#if defined(__linux__) && defined(MFD_ALLOW_SEALING) && defined(F_SEAL_WRITE)
            const uint64_t shm = N2T_CAP_SHM | N2T_CAP_SHM_REPLAY;
            if ((m.caps & (shm | N2T_CAP_REMOTE_REPLAY)) == shm &&
                c->kind == N2T_CONN_RAW && viewer(c) &&
                (!c->auth || (c->auth->grant.caps & shm) == shm) &&
                n2t_transport_same_user(c->transport))
                supported |= N2T_CAP_SHM_REPLAY;
#endif
            if ((m.caps & N2T_CAP_DRAW_LIST) && (m.caps & N2T_CAP_ZSTD)) {
                supported |= N2T_CAP_DRAW_ZSTD;
                if (m.caps & N2T_CAP_DRAW_ZSTD)
                    supported |= N2T_CAP_ZSTD_PREFIX;
            }
        }
        if (c->role != N2T_CLIENT_ROLE_ADMIN)
            supported |= N2T_CAP_SCROLL_GESTURES;
        if ((c->role == N2T_CLIENT_ROLE_VIEWER || c->role == N2T_CLIENT_ROLE_PLUGIN) &&
            s->cfg.max_payload_len >= N2T_LAYOUT_BYTES + 26)
            supported |= N2T_CAP_KEYMAP;
        if (s->cfg.max_payload_len >= PRESENCE_MIN_BYTES)
            supported |= N2T_CAP_POINTER_SOURCE;
        if (c->kind == N2T_CONN_RAW &&
            (n2t_transport_capabilities(c->transport) & N2T_TRANSPORT_CAP_FD_PASSING))
            supported |= N2T_CAP_SHM;
        if (m.minor && c->auth && s->cfg.max_payload_len >= 256)
            supported |= management_caps(c);
        if (m.minor >= 2 && c->role == N2T_CLIENT_ROLE_PLUGIN)
            supported |= N2T_CAP_VISIBILITY;
        if (m.minor >= 2 && c->producer && c->producer->app && s->cfg.max_payload_len >= 256 &&
            c->producer->app->launch.plugin_id.len == 4 &&
            !memcmp(c->producer->app->launch.plugin_id.data, "term", 4))
            supported |= N2T_CAP_TERM_AUTOMATION | N2T_CAP_PUBSUB;
        if (m.minor < 2)
            supported &= ~(uint64_t)N2T_CAP_TERM_AUTOMATION;
        if (m.minor >= 2 && c->role == N2T_CLIENT_ROLE_PLUGIN && s->cfg.max_payload_len >= 14)
            supported |= N2T_CAP_INPUT_CONTEXT;
        if (m.minor >= 2 && c->auth && s->cfg.max_payload_len >= 65536) {
            n2t_grant *g = &c->auth->grant;
            uint64_t render = N2T_CAP_DRAW_LIST | N2T_CAP_RASTER_TILE | N2T_CAP_COMPOSE;
            if (!g->control_only && (m.caps & render) == render &&
                (c->role == N2T_CLIENT_ROLE_VIEWER || c->role == N2T_CLIENT_ROLE_SPECTATOR))
                supported |= g->caps & N2T_CAP_DESKTOP_OUTPUT;
            client *v = desktop_output(s, g->desktop_view_id);
            if (v && !g->preview_only) {
                if (!g->desktop_ui &&
                    (g->session_id != v->auth->grant.session_id ||
                     g->raw != v->auth->grant.raw || c->auth->readonly != v->auth->readonly ||
                     v->auth->grant.preview_only))
                    return -EPROTO;
                c->output_id = v->id;
                c->desktop_id = v->desktop->id;
                if (!g->desktop_ui)
                    supported |= g->caps & N2T_CAP_DESKTOP_LAYOUT;
            }
        }
#ifdef __linux__
        uint64_t video = N2T_CAP_H264 | N2T_CAP_REMOTE_REPLAY | N2T_CAP_RASTER_TILE;
        if (m.minor >= 2 && c->role == N2T_CLIENT_ROLE_VIEWER && (m.caps & video) == video &&
            n2t_video_available())
            supported |= N2T_CAP_H264;
        if (m.minor >= 2 && (m.caps & N2T_CAP_GPU_LINK) && (m.caps & supported & N2T_CAP_SHM) &&
            !(m.caps & N2T_CAP_REMOTE_REPLAY) && n2t_transport_same_user(c->transport) &&
            (!c->auth || (c->auth->grant.caps & N2T_CAP_GPU_LINK)) &&
            (!c->producer || (c->producer->app && c->producer->app->allow_gpu)) &&
            ((c->role == N2T_CLIENT_ROLE_PLUGIN && (m.caps & N2T_CAP_VISIBILITY) &&
              (m.caps & N2T_CAP_GPU_REPAIR)) ||
             (c->role == N2T_CLIENT_ROLE_VIEWER && (supported & N2T_CAP_SHM_REPLAY)))) {
            supported |= N2T_CAP_GPU_LINK;
            if (c->role == N2T_CLIENT_ROLE_PLUGIN) supported |= N2T_CAP_GPU_REPAIR;
        }
#endif
        c->caps = m.caps & supported;
        if (c->auth && c->auth->grant.desktop_view_id &&
            (!output(c) || (!c->auth->grant.preview_only && !c->auth->grant.desktop_ui &&
                            !(c->caps & N2T_CAP_DESKTOP_LAYOUT))))
            return -EPROTO;
        if (c->caps & N2T_CAP_DESKTOP_OUTPUT)
            c->caps &= ~(uint64_t)N2T_MANAGEMENT_CAPS;
        if (!(c->caps & N2T_CAP_SESSION_LIST))
            c->caps &= ~(uint64_t)N2T_CAP_SESSION_WATCH;
        if (!(c->caps & N2T_CAP_SESSION_VIEW))
            c->caps &= ~(uint64_t)N2T_CAP_SESSION_LAUNCH;
        uint16_t minor = N2T_VERSION_MINOR;
        if (m.minor < minor)
            minor = m.minor;
        n2t_hello_ack ack = {N2T_MAGIC_U32, N2T_VERSION_MAJOR, minor, c->caps, c->role, c->id};
        SEND(c, HELLO_ACK, 0, hello_ack, &ack);
#ifdef __linux__
        c->trace_video = c->role == N2T_CLIENT_ROLE_VIEWER && n2t_video_trace_enabled();
        if (c->trace_video)
            fprintf(stderr, "n2t-select server offered=%d accepted=%d\n",
                    !!(m.caps & N2T_CAP_H264), !!(c->caps & N2T_CAP_H264));
#endif
        n2t_capabilities caps = {c->caps, s->cfg.max_payload_len};
        SEND(c, CAPABILITIES, 0, capabilities, &caps);
        return 0;
    }
    case N2T_OP_CAPABILITIES: {
        DECODE(capabilities);
        if (((c->caps & (N2T_CAP_DESKTOP_LAYOUT | N2T_CAP_DESKTOP_OUTPUT)) &&
             m.max_payload_len < 65536) ||
            ((c->caps & N2T_CAP_KEYMAP) && m.max_payload_len < N2T_LAYOUT_BYTES + 4) ||
            ((c->caps & N2T_CAP_INPUT_CONTEXT) && m.max_payload_len < 14) || c->ready ||
            m.caps != c->caps || m.max_payload_len < 10 ||
            ((c->caps & N2T_MANAGEMENT_CAPS) && m.max_payload_len < 256) ||
            ((c->caps & N2T_CAP_POINTER_SOURCE) && m.max_payload_len < PRESENCE_MIN_BYTES))
            return -EPROTO;
        c->limit = s->cfg.max_payload_len;
        if (m.max_payload_len < c->limit)
            c->limit = m.max_payload_len;
        if (c->auth)
            for (client *v = s->clients; v; v = v->next)
                if (v != c && v->ready && v->auth == c->auth &&
                    (v->desktop || (c->caps & N2T_CAP_DESKTOP_OUTPUT)))
                    return -EPROTO;
        if (c->caps & N2T_CAP_DESKTOP_OUTPUT) {
            if (s->last_desktop == UINT64_MAX)
                return -EOVERFLOW;
            n2t_desktop *d = c->desktop = calloc(1, sizeof *d);
            if (!d)
                return -ENOMEM;
            d->id = ++s->last_desktop;
            d->revision = d->epoch = 1;
            d->size.scale = 1;
        }
        if (c->caps & N2T_CAP_DESKTOP_LAYOUT) {
            client *v = output(c);
            if (!v)
                return -EPROTO;
            client *old = lookup(s, v->desktop->manager);
            if (old)
                old->dead = true;
            v->desktop->manager = c->id;
            desktop_event(v);
        }
        c->ready = true;
        c->deadline = 0;
        return 0;
    }
    case N2T_OP_ERROR: {
        DECODE(error);
        c->closing = true;
        return 0;
    }
    case N2T_OP_PING: {
        DECODE(ping);
        /* A focus barrier must not overtake a scene deferred by backpressure. */
        if (c->desktop && c->desktop_pending)
            send_desktop_scene(c);
        send_payload(c, N2T_OP_PONG, 0, p, len);
        return 0;
    }
    case N2T_OP_PONG: {
        DECODE(pong);
        return 0;
    }
    case N2T_OP_SESSION_CREATE: {
        DECODE(session_create);
        if (m.session_id || !n2t_valid_text(m.name))
            return -EPROTO;
        uint64_t required = c->desktop_id ? len : (uint64_t)s->list_bytes + 12 + m.name.len;
        if (s->num_sessions >= s->cfg.max_sessions || required > c->limit)
            return -ENOSPC;
        char *name = c->desktop_id ? NULL : strndup(m.name.data, m.name.len);
        if (!c->desktop_id && !name) return -ENOMEM;
        room *r;
        int rc = new_room(c, name, NULL, &r);
        free(name);
        if (rc) return rc;
        m.session_id = r->session->session_id;
        SEND_VAR(c, SESSION_CREATE, 0, session_create, &m, len);
        if (c->desktop_id) {
            r->private_id = c->desktop_id;
            r->session->resize_policy = N2T_RESIZE_POLICY_ACTIVE_CLIENT;
            r->session->managed = true;
            c->producer = r;
            s->list_bytes -= 12;
            return n2t_session_attach_client(r->session, c->id, c->role, false);
        }
        changed(r, N2T_SESSION_CHANGE_CREATED, 0);
        return join(r, c, false);
    }
    case N2T_OP_SESSION_LIST: {
        DECODE(session_list);
        size_t n = s->num_sessions, size = s->list_bytes;
        if (size > c->limit)
            return -EMSGSIZE;
        n2t_session_info *info = calloc(n + 1, sizeof *info);
        if (!info)
            return -ENOMEM;
        n = n2t_session_store_list(&s->store, info, n);
        for (room *r = s->rooms; r; r = r->next)
            if (presentation(r, c)) {
                info[n++] = (n2t_session_info){r->session->session_id, text(r->session->name), 1};
                size += 12 + strlen(r->session->name);
            }
        if (size > c->limit) {
            free(info);
            return -EMSGSIZE;
        }
        uint8_t *buf = malloc(size);
        if (!buf) {
            free(info);
            return -ENOMEM;
        }
        size_t pos = 0;
        for (size_t i = 0; i < n; ++i) {
            int k = n2t_encode_session_info(buf + pos, size - pos, &info[i]);
            if (k < 0) {
                free(info);
                free(buf);
                return k;
            }
            pos += k;
        }
        n2t_session_list_reply reply = {{buf, pos}};
        SEND_VAR(c, SESSION_LIST_REPLY, 0, session_list_reply, &reply, pos + 4);
        free(info);
        free(buf);
        return 0;
    }
    default:
        return -EPROTO;
    }
}

static bool receives_surfaces(room *r, client *c)
{
    if (c->desktop || !viewer(c))
        return false;
    if (n2t_session_attachment(r->session, c->id, 0))
        return true;
    if (!previewing(r, c))
        return false;
    if (c->auth || *find_preview(c, r))
        return true;
    /* A window can cover several rooms. Only follow the picker's selected streams. */
    for (view *v = c->views; v; v = v->next)
        if (v->surface->session_id == r->session->session_id)
            return true;
    return false;
}

static bool desktop_fits(client *v, size_t additional)
{
    for (room *r = v->server->rooms; r; r = r->next)
        if (source_room(v, r))
            additional += n2t_session_surface_ids(r->session, NULL, 0);
    return additional <= MAX_NODES;
}

static int create_surface(room *r, client *c, n2t_surface_create m)
{
    if (c->role != N2T_CLIENT_ROLE_PLUGIN)
        return -EACCES;
    if (m.surface_id || (uint64_t)m.width * m.height > MAX_PIXELS)
        return -EINVAL;
    if (c->server->num_surfaces >= c->server->cfg.max_surfaces)
        return -ENOSPC;
    if (r->private_id && !output(c)) return -EACCES;
    if (c->server->last_generation == UINT64_MAX) return -EOVERFLOW;
    for (client *v = c->server->clients; v; v = v->next)
        if (v->desktop && source_room(v, r) && !desktop_fits(v, 1))
            return -ENOSPC;
    owned *node = malloc(sizeof *node);
    if (!node)
        return -ENOMEM;
    int rc = n2t_session_add_surface(r->session, c->id, &m, &node->surface);
    if (rc) {
        free(node);
        return rc;
    }
    node->surface->generation = ++c->server->last_generation;
    invalidate(r);
    node->pointer_client = 0;
    node->visibility = -1;
    node->gpu_link = 0;
    node->gpu_wait = false;
    node->next = r->surfaces;
    r->surfaces = node;
    ++c->server->num_surfaces;
    if (!r->session->fixed_w) {
        r->session->fixed_w = m.width;
        r->session->fixed_h = m.height;
    }
    m.surface_id = node->surface->surface_id;
    SEND(c, SURFACE_CREATE, r->session->session_id, surface_create, &m);
    for (client *v = c->server->clients; v; v = v->next)
        if (receives_surfaces(r, v) && attach_one(r, v, node->surface))
            v->dead = true;
    update_visibility(r, node->surface);
    return 0;
}

static bool visible(client *c, room *r);

static void send_activity(client *c, room *r)
{
    if (!c->watch || c->dead || !(c->caps & N2T_CAP_DESKTOP_LAYOUT) ||
        !(c->caps & N2T_CAP_PUBSUB) || !visible(c, r))
        return;
    uint8_t data[17];
    memcpy(data, r->uuid, 16);
    data[16] = r->activity;
    n2t_event_publish event = {text(N2T_ACTIVITY_TOPIC), {data, sizeof data}};
    SEND(c, EVENT_PUBLISH, r->session->session_id, event_publish, &event);
}

static void set_activity(room *r, uint8_t state)
{
    if (r->activity == state) return;
    r->activity = state;
    for (client *v = r->server->clients; v; v = v->next)
        send_activity(v, r);
}

static int session_request(room *r, client *c, uint16_t op, const uint8_t *p, size_t len)
{
    n2t_session *s = r->session;
    if (op == N2T_OP_SESSION_ATTACH) {
        DECODE(session_attach);
        if (m.read_only > 1)
            return -EPROTO;
        uint16_t mode = presentation(r, c);
        if (mode == N2T_VIEW_MODE_PREVIEW) {
            preview_selection **it = find_preview(c, r);
            if (*it)
                return attach_roots(r, c);
            preview_selection *selection = malloc(sizeof *selection);
            if (!selection)
                return -ENOMEM;
            int rc = attach_roots(r, c);
            if (rc || c->dead || c->closing)
                free(selection);
            else {
                *selection = (preview_selection){.room = r};
                *it = selection;
            }
            return rc;
        }
        return join(r, c, m.read_only || (r->app && c->window && mode != N2T_VIEW_MODE_WRITER));
    }
    if (!n2t_session_attachment(s, c->id, 0) &&
        !(op == N2T_OP_SESSION_DETACH && previewing(r, c)))
        return -EACCES;
    switch (op) {
    case N2T_OP_SESSION_DETACH:
        if (len)
            return -EPROTO;
        /* The manager explicitly detaches its launch spectator only on failure. */
        if (c->id == r->creator && c->role == N2T_CLIENT_ROLE_SPECTATOR &&
            !strcmp(c->name.data, "n2t-manager"))
            r->cancelled = true;
        detach(r, c, NULL, false);
        return 0;
    case N2T_OP_SURFACE_CREATE: {
        DECODE(surface_create);
        return create_surface(r, c, m);
    }
    case N2T_OP_SHARE_POLICY: {
        DECODE(share_policy);
        if (c->id != r->creator && c->role != N2T_CLIENT_ROLE_ADMIN)
            return -EACCES;
        n2t_surface *root = n2t_session_find_surface(s, s->root_surface_id);
        int rc = n2t_session_set_policy(s, &m, root ? root->width : 0, root ? root->height : 0);
        if (rc)
            return rc;
        for (client *v = c->server->clients; v; v = v->next) {
            n2t_attachment *a = n2t_session_attachment(s, v->id, 0);
            if (!a || !viewer(v) || v->desktop)
                continue;
            update_permissions(r, v, a->read_only);
            send_payload(v, op, s->session_id, p, len);
        }
        invalidate(r);
        for (owned *o = r->surfaces; o; o = o->next)
            resize(r, o->surface, 0, false);
        return 0;
    }
    case N2T_OP_EVENT_SUBSCRIBE: {
        DECODE(event_subscribe);
        if (!n2t_valid_text(m.topic))
            return -EPROTO;
        return n2t_pubsub_subscribe(&r->broker, c->id, m.topic.data, m.topic.len);
    }
    case N2T_OP_EVENT_UNSUBSCRIBE: {
        DECODE(event_unsubscribe);
        if (!n2t_valid_text(m.topic))
            return -EPROTO;
        return n2t_pubsub_unsubscribe(&r->broker, c->id, m.topic.data, m.topic.len);
    }
    case N2T_OP_EVENT_PUBLISH: {
        DECODE(event_publish);
        if (!n2t_valid_text(m.topic))
            return -EPROTO;
        if (c->producer) {
            /* Older terminals publish cwd when offered PUBSUB. Never relay it. */
            if (m.topic.len == 11 && !memcmp(m.topic.data, "cwd.changed", 11))
                return 0;
            if (m.topic.len != sizeof N2T_ACTIVITY_TOPIC - 1 ||
                memcmp(m.topic.data, N2T_ACTIVITY_TOPIC, m.topic.len) ||
                m.payload.len != 1 || m.payload.data[0] > N2T_ACTIVITY_ERROR)
                return -EACCES;
            set_activity(r, m.payload.data[0]);
            return 0;
        }
        size_t n = 0, cap = c->server->num_clients;
        uint32_t *ids = calloc(cap, sizeof *ids);
        if (!ids)
            return -ENOMEM;
        int rc = n2t_pubsub_collect_recipients(&r->broker, m.topic.data, m.topic.len, c->id, 0, ids,
                                               cap, &n);
        if (!rc)
            for (size_t i = 0; i < n; ++i)
                send_payload(lookup(c->server, ids[i]), op, s->session_id, p, len);
        free(ids);
        return rc;
    }
    default:
        return -EPROTO;
    }
}

/* A popped reader can still back the update. Only reclaim drained output. */
static bool trim_drained_output(n2t_server *s)
{
    bool released = false;
    for (client *p = s->clients; p; p = p->next) {
        n2t_buf *buffers[] = {&p->writer.buf, &p->output};
        for (size_t i = 0; i < 2; ++i) {
            n2t_buf *b = buffers[i];
            if (b->len || b->cap <= 2 * HIGH_WATER)
                continue;
            size_t limit = b->limit;
            n2t_buf_free(b);
            n2t_buf_init(b, limit);
            released = true;
        }
    }
    return released;
}

static int stage_tile(client *c, n2t_surface *f, n2t_raster_tile *m)
{
    int rc = n2t_scene_raster_tile(f, m);
    return rc == -ENOMEM && trim_drained_output(c->server) ? n2t_scene_raster_tile(f, m) : rc;
}

static int raster(client *c, n2t_surface *f, uint16_t flags, n2t_raster_tile *m)
{
    uint64_t bytes = (uint64_t)m->stride * m->h;
    if (!bytes || bytes > c->limit)
        return -EMSGSIZE;
    size_t staging = f->pending.rgba ? 0 : (size_t)f->width * f->height * 4;
    if (!flags) {
        int rc = stage_tile(c, f, m);
        if (rc == -ENOMEM)
            c->pressure_bytes = staging;
        return rc;
    }
    if ((flags & c->caps) != flags)
        return -EPROTO;
    /* Decode full-width rows into private staging. Leave padded rows,
     * narrower tiles and resize races to the scene. */
    bool direct = !f->pending.rgba && !m->x && m->y >= 0 &&
                  m->h <= f->height && (uint32_t)m->y <= f->height - m->h &&
                  m->w == f->width && m->stride == f->width * 4 &&
                  (m->format == N2T_PIXEL_FORMAT_RGBA8 || m->format == N2T_PIXEL_FORMAT_BGRA8);
    uint8_t *base = direct ? n2t_pixels_alloc(staging) : malloc(bytes);
    if (!base) {
        c->pressure_bytes = staging + (direct ? 0 : (size_t)bytes);
        return -ENOMEM;
    }
    uint8_t *raw = direct ? base + (size_t)m->y * m->stride : base;
    int n = n2t_raster_decompress(flags, raw, bytes, m->pixels.data, m->pixels.len);
    if (direct) {
        if (n != (int)bytes) {
            n2t_pixels_release(base);
            return -EPROTO;
        }
        n2t_pixels_stage_rows(f, base, m->format, m->y, m->h);
        return 0;
    }
    n2t_raster_tile decoded = *m;
    decoded.pixels = (n2t_bytes){raw, bytes};
    int rc = n == (int)bytes ? stage_tile(c, f, &decoded) : -EPROTO;
    free(raw);
    if (rc == -ENOMEM)
        c->pressure_bytes = staging + (size_t)bytes;
    return rc;
}

/* A first partial write also seeds staging from the committed image.
 * Charge at least the RGBA area touched, including any larger decoded
 * source with padded rows. Yield only between complete messages. */
static void charge_raster(client *c, const n2t_surface *f, uint32_t w, uint32_t h, uint32_t stride)
{
    uint64_t bytes = (uint64_t)stride * h;
    uint64_t area = !f->pending.rgba && f->committed.rgba
                        ? (uint64_t)f->width * f->height * 4
                        : (uint64_t)w * h * 4;
    c->raster_bytes += bytes > area ? bytes : area;
}

static int terminal_reply(room *, client *, uint16_t, const uint8_t *, size_t);

static int produce(room *r, client *c, n2t_surface *f, n2t_header h, const uint8_t *p, size_t len)
{
    if (f->owner_client_id != c->id)
        return -EACCES;
    switch (h.opcode) {
    case N2T_OP_TERM_CAPTURE_REPLY:
    case N2T_OP_TERM_EXIT:
        if (h.flags || !(c->caps & N2T_CAP_TERM_AUTOMATION) || c->producer != r ||
            !r->app || r->app->producer != c || f->surface_id != r->session->root_surface_id)
            return -EACCES;
        return terminal_reply(r, c, h.opcode, p, len);
    case N2T_OP_GPU_RETIRED: {
        DECODE(gpu_retired);
        if (h.flags || !(c->caps & N2T_CAP_GPU_REPAIR) || !m.link_id || m.link_id > c->last_snapshot)
            return -EPROTO;
        owned *node = surface_record(r, f);
        /* A revoked, unsent offer may arrive after its replacement was queued. */
        if (node->gpu_link == m.link_id) {
            node->gpu_wait = false;
            node->gpu_link = 0;
        }
        return 0;
    }
    case N2T_OP_SURFACE_DESTROY:
        if (len)
            return -EPROTO;
        destroy_surface(r, f);
        return 0;
    case N2T_OP_SURFACE_CONFIGURE: {
        DECODE(surface_configure);
        return configure(r, f, &m);
    }
    case N2T_OP_SURFACE_TITLE: {
        DECODE(surface_title);
        if (!n2t_valid_text(m.title))
            return -EPROTO;
        int rc = n2t_scene_set_title(f, m.title);
        if (rc)
            return rc;
        if (r->auto_named)
            name_from_title(r, m.title);
        for (client *v = c->server->clients; v; v = v->next)
            if (!v->desktop && find_view(v, f))
                send_title(v, f);
        return 0;
    }
    case N2T_OP_DRAW_LIST: {
        if (h.flags)
            return -EPROTO;
        DECODE(draw_list);
        n2t_draw_iter it;
        n2t_draw_command cmd;
        int rc = n2t_draw_iter_init_commands(&it, m.commands);
        if (rc)
            return rc;
        while ((rc = n2t_draw_iter_next(&it, &cmd)) > 0) {
            /* Reject commands the renderer cannot replay before staging the list. */
            if (it.depth > 256)
                return -E2BIG;
            if (cmd.header.opcode == N2T_DRAW_TEXT_RUN) {
                n2t_draw_text_run t = cmd.body.text_run;
                if (!isfinite(t.x) || !isfinite(t.y) || !isfinite(t.size) || t.size > 256)
                    return -EINVAL;
            } else if (cmd.header.opcode == N2T_DRAW_LINE) {
                n2t_draw_line l = cmd.body.line;
                if (!isfinite(l.x1) || !isfinite(l.y1) || !isfinite(l.x2) || !isfinite(l.y2) ||
                    !isfinite(l.width) || l.width < 0)
                    return -EINVAL;
            } else if (cmd.header.opcode == N2T_DRAW_ROUNDED_RECT &&
                       !isfinite(cmd.body.rounded_rect.radius))
                return -EINVAL;
            if (cmd.header.opcode == N2T_DRAW_BLIT_SURFACE &&
                !n2t_session_find_surface(r->session, cmd.body.blit_surface.source_id))
                return -EACCES;
        }
        return rc ? rc : n2t_scene_draw_list(f, &m);
    }
    case N2T_OP_RASTER_TILE: {
        DECODE(raster_tile);
        if (c->pressure_resized)
            return 0;
        charge_raster(c, f, m.w, m.h, m.stride);
        int rc = raster(c, f, h.flags, &m);
        if (rc == -ENOMEM && h.flags && trim_drained_output(c->server))
            rc = raster(c, f, h.flags, &m);
        if (rc != -ENOMEM)
            c->pressure_bytes = 0;
        return rc;
    }
    case N2T_OP_SHM_ATTACH: {
        DECODE(shm_attach);
        unsigned count = 0;
        for (n2t_scene_buffer *b = f->buffers; b; b = b->next)
            if (++count >= MAX_BUFFERS)
                return -ENOSPC;
        c->waiting_fd = true;
        c->deadline = now_ms() + HANDSHAKE_MS;
        c->shm = m;
        c->shm_surface = f->surface_id;
        return 0;
    }
    case N2T_OP_SHM_DAMAGE: {
        DECODE(shm_damage);
        charge_raster(c, f, m.w, m.h, 0);
        int rc = n2t_scene_stage_damage(f, &m, c->pressure_resized, &c->pressure_bytes);
        if (c->pressure_bytes && trim_drained_output(c->server)) {
            c->pressure_bytes = 0;
            rc = n2t_scene_stage_damage(f, &m, false, &c->pressure_bytes);
        }
        return rc;
    }
    case N2T_OP_FRAME_COMMIT: {
        DECODE(frame_commit);
        unsigned updates =
            (f->pending.draw_payload ? UPDATE_DRAW : 0) | (f->pending.rgba ? UPDATE_RASTER : 0);
        replay_delta delta = {0};
        if (f->pending.rgba && f->committed.rgba)
            delta.base = n2t_pixels_retain(f->committed.rgba);
        delta.previous_seq = f->committed_seq;
        uint32_t previous_len = f->committed.draw_len;
        uint8_t *retired;
        int rc = n2t_scene_commit_retire_draw(f, m.sequence, &retired);
        if (retired)
            delta.previous = (n2t_bytes){retired, previous_len};
        if (rc) {
            n2t_pixels_release(delta.base);
            return rc;
        }
        if (r->app && !r->app->committed && r->session->root_surface_id == f->surface_id) {
            r->app->committed = now_ms();
            update_visibility(r, f);
        }
        release_buffers(r, f);
        for (client *v = c->server->clients; v; v = v->next) {
            view *slot = find_view(v, f);
            if (slot)
                deliver(v, slot, updates, &delta);
        }
        free(retired);
        free(delta.prefix.data);
        free(delta.draw.data);
        n2t_pixels_release(delta.base);
        return 0;
    }
    case N2T_OP_COMPOSE_EMBED: {
        DECODE(compose_embed);
        n2t_surface *child = n2t_session_find_surface(r->session, m.child_id);
        if (!child)
            return -EACCES;
        bool newly_embedded = !child->parent;
        int rc = n2t_scene_embed(f, child, &m);
        if (rc)
            return rc;
        invalidate(r);
        for (client *v = c->server->clients; v; v = v->next) {
            if (v->desktop || !find_view(v, f))
                continue;
            send_payload(v, h.opcode, f->surface_id, p, len);
            if (attach_tree(r, v, child))
                v->dead = true;
        }
        if (newly_embedded && r->session->resize_policy == N2T_RESIZE_POLICY_ACTIVE_CLIENT) {
            resize(r, tree_root(f), 0, false);
            resize(r, child, 0, false);
        }
        return 0;
    }
    case N2T_OP_COMPOSE_REMOVE: {
        DECODE(compose_remove);
        int rc = n2t_scene_remove(f, m.child_id);
        if (rc)
            return rc;
        invalidate(r);
        for (client *v = c->server->clients; v; v = v->next)
            if (!v->desktop && find_view(v, f))
                send_payload(v, h.opcode, f->surface_id, p, len);
        bool active = r->session->resize_policy == N2T_RESIZE_POLICY_ACTIVE_CLIENT;
        if (active)
            resize(r, tree_root(f), 0, false);
        if (active || r->session->resize_policy == N2T_RESIZE_POLICY_FIXED_SCALED)
            resize(r, n2t_session_find_surface(r->session, m.child_id), 0, false);
        return 0;
    }
    default:
        return -EPROTO;
    }
}

static view *focused_writer(client *v, uint32_t id)
{
    n2t_desktop *d = v->desktop;
    if (!d->focused || v->auth->readonly || (id && id != d->current.focus.surface))
        return NULL;
    return eligible(v, &d->current, d->current.focus);
}

static int clipboard(room *r, client *c, n2t_surface *f, uint16_t op, const uint8_t *p, size_t len)
{
    n2t_sharing_state *sh = &r->sharing;
    uint32_t id = f->surface_id, viewer_id = c->id;
    client *recipient = NULL;
    if (c->id == f->owner_client_id && (c->caps & N2T_CAP_SHARING)) {
        /* Only bridge the focused viewer's grant and values targeting this surface. */
        static const char mime[] = "text/plain;charset=utf-8";
        n2t_clipboard_get prefix;
        viewer_id = n2t_sharing_active_viewer(sh, id);
        recipient = lookup(r->server, viewer_id);
        if (!recipient || (recipient->desktop && !focused_writer(recipient, id)) ||
            (op == N2T_OP_CLIPBOARD_GET && r->clipboard_surface != id) ||
            n2t_decode_clipboard_get(&prefix, p, len) < 0 || prefix.mime.len != sizeof mime - 1 ||
            memcmp(prefix.mime.data, mime, sizeof mime - 1))
            return -EACCES;
    } else if (!find_view(c, f))
        return -EACCES;
    if (op == N2T_OP_CLIPBOARD_SET) {
        DECODE(clipboard_set);
        if (!n2t_valid_text(m.mime))
            return -EPROTO;
        int rc = n2t_sharing_clipboard_set(sh, id, viewer_id, &m);
        if (rc)
            return rc;
        r->clipboard_surface = id;
        /* Forward SET unchanged so only GET replies use DATA. */
        if (recipient && len <= recipient->limit && n2t_sharing_can_push_clipboard(sh, id, viewer_id))
            send_payload(recipient, N2T_OP_CLIPBOARD_SET, id, p, len);
        return 0;
    }
    DECODE(clipboard_get);
    if (!n2t_valid_text(m.mime))
        return -EPROTO;
    n2t_clipboard_data reply;
    int rc = n2t_sharing_clipboard_get(sh, id, viewer_id, &m, &reply);
    if (rc)
        return rc;
    SEND_VAR(c, CLIPBOARD_DATA, id, clipboard_data, &reply, 8 + reply.mime.len + reply.data.len);
    return 0;
}

static bool valid_scroll(const client *v, n2t_scroll_event m)
{
    if (!isfinite(m.dx) || !isfinite(m.dy))
        return false;
    unsigned flags = m.modifiers & ~15u;
    if (!flags)
        return true;
    if (!(v->caps & N2T_CAP_SCROLL_GESTURES))
        return false;
    if (flags & N2T_SCROLL_FINGER)
        return !(flags & ~(N2T_SCROLL_FINGER | N2T_SCROLL_STOP_X | N2T_SCROLL_STOP_Y)) &&
               (m.dx || m.dy || flags != N2T_SCROLL_FINGER);
    if (m.dx || !(m.modifiers & N2T_MODIFIER_CTRL))
        return false;
    return flags == N2T_SCROLL_PINCH_UPDATE ||
           (!m.dy && (flags == N2T_SCROLL_PINCH_BEGIN || flags == N2T_SCROLL_PINCH_END));
}

static void input_source(client *v, client *owner, uint32_t id, uint16_t kind)
{
    if (owner && (owner->caps & N2T_CAP_INPUT_CONTEXT)) {
        n2t_input_source m = {v->id, v->desktop->epoch, kind};
        SEND_WITH(send_input, owner, INPUT_SOURCE, id, input_source, &m);
    }
}

/* Pointer tags identify button owners, but scroll has no tag without INPUT_CONTEXT. */
static owned *shared_pointer(client *owner, room *r, n2t_surface *f)
{
    if (!owner || !(owner->caps & N2T_CAP_SCROLL_GESTURES) ||
        (owner->caps & N2T_CAP_INPUT_CONTEXT))
        return NULL;
    return surface_record(r, f);
}

static bool pointer_at(const owned *seat, uint32_t source, n2t_pointer_event m)
{
    return seat->pointer_client == source && seat->pointer_x == m.x && seat->pointer_y == m.y;
}

static void forward_pointer(client *owner, owned *seat, uint32_t id, uint32_t source,
                            n2t_pointer_event m)
{
    bool tagged = owner && (owner->caps & N2T_CAP_POINTER_SOURCE);
    bool visible = m.action != N2T_POINTER_ACTION_LEAVE;
    if (seat && !visible) {
        if (seat->pointer_client == source) {
            seat->pointer_client = 0;
            /* Detach can cancel a pointer after the input batch has flushed. */
            if (!tagged)
                SEND(owner, POINTER_EVENT, id, pointer_event, &m);
        }
        if (!tagged)
            return;
    } else if (seat && tagged && m.action == N2T_POINTER_ACTION_RELEASE) {
        /* A handoff can cancel the grab even if this source later regained hover. */
        if (seat->pointer_client == source && !pointer_at(seat, source, m))
            seat->pointer_x = NAN;
    } else if (seat) {
        if (seat->pointer_client && seat->pointer_client != source) {
            client *prev = lookup(owner->server, seat->pointer_client);
            if (prev && prev->desktop) {
                if (prev->desktop->pinch.surface == id)
                    prev->desktop->pinch = (target){0};
            } else if (prev) {
                for (view *v = prev->views; v; v = v->next)
                    if (v->pointer_surface == id)
                        v->pinching = false;
            }
            if (!tagged)
                SEND_WITH(send_input, owner, POINTER_EVENT, id, pointer_event,
                          &(n2t_pointer_event){.action = N2T_POINTER_ACTION_LEAVE});
        }
        /* A tagged producer can ignore a button without moving its hover. */
        bool uncertain = tagged && m.action == N2T_POINTER_ACTION_PRESS && !pointer_at(seat, source, m);
        seat->pointer_client = source;
        seat->pointer_x = uncertain ? NAN : m.x;
        seat->pointer_y = m.y;
    }
    if (tagged) {
        n2t_cursor_presence src = {
            .client_id = source, .x = m.x, .y = m.y, .color = cursor_color(source), .visible = visible};
        SEND_WITH(send_input, owner, CURSOR_PRESENCE, id, cursor_presence, &src);
    }
    SEND_WITH(send_input, owner, POINTER_EVENT, id, pointer_event, &m);
}

/* Updates and stop-only frames must never reclaim a displaced pointer. */
static bool positions_pointer(n2t_scroll_event m)
{
    return (m.modifiers & N2T_SCROLL_PINCH_BEGIN) ||
           ((m.modifiers <= 15 || (m.modifiers & N2T_SCROLL_FINGER)) && (m.dx || m.dy));
}

static view *pointer_view(client *c, room *r, uint32_t id)
{
    for (view *v = c->views; v; v = v->next)
        if (v->room == r && v->pointer_surface == id)
            return v;
    return NULL;
}

static void track_pointer(client *c, view *v, uint32_t id, bool visible)
{
    /* Input through an ancestor and through the leaf shares one stream. */
    view *other = v->pointer_surface == id ? NULL : pointer_view(c, v->room, id);
    if (other) {
        v->pointer_buttons = other->pointer_buttons;
        other->pointer_buttons = 0;
        other->pointer_surface = 0;
        other->pinching = false;
    }
    if (!visible)
        v->pinching = false;
    /* A paired boundary LEAVE keeps a tagged grab alive until release or cancellation. */
    v->pointer_surface = visible || v->pointer_buttons ? id : 0;
}

static void send_scroll(client *v, client *owner, uint32_t id, n2t_scroll_event m)
{
    if (!owner)
        return;
    if (m.modifiers > 15 && !(owner->caps & N2T_CAP_SCROLL_GESTURES)) {
        if (!m.dx && !m.dy && !(m.modifiers & N2T_SCROLL_PINCH_UPDATE))
            return;
        m.modifiers &= 15;
    }
    if (v->desktop)
        input_source(v, owner, id, N2T_OP_SCROLL_EVENT);
    SEND_WITH(send_input, owner, SCROLL_EVENT, id, scroll_event, &m);
}

static int events(room *r, client *c, view *v, uint16_t op, const uint8_t *p, size_t len)
{
    n2t_surface *f = v->surface;
    n2t_sharing_state *sh = &r->sharing;
    uint32_t id = f->surface_id;
    n2t_scroll_event scroll = {0};
    n2t_pointer_event position = {0};
    bool positioned = false;
    bool allowed = n2t_sharing_can_send_input(sh, id, c->id);
    switch (op) {
    case N2T_OP_FRAME_ACK: {
        DECODE(frame_ack);
        return acknowledge(c, v, &m);
    }
    case N2T_OP_SURFACE_DETACH:
        if (len)
            return -EPROTO;
        detach(r, c, f, false);
        return 0;
    case N2T_OP_FOCUS_EVENT: {
        DECODE(focus_event);
        if (m.focused > 1)
            return -EPROTO;
        if (!allowed)
            return -EACCES;
        uint32_t old = n2t_sharing_focused_surface(sh, c->id);
        int rc = n2t_sharing_set_focus(sh, id, c->id, m.focused);
        if (rc)
            return rc;
        if (m.focused && old != id)
            v->focus_order = ++c->server->focus_order;
        n2t_surface *prev = n2t_session_find_surface(r->session, old);
        n2t_surface *root = tree_root(f);
        if (prev && old != n2t_sharing_focused_surface(sh, c->id))
            cancel_pointer_subtree(r, c, prev, true);
        if (prev && prev != f) {
            resize(r, prev, 0, false);
            if (prev->parent && tree_root(prev) != root)
                resize(r, tree_root(prev), 0, false);
        }
        if (root != f && root != prev)
            resize(r, root, 0, false);
        return resize(r, f, 0, false);
    }
    case N2T_OP_RESIZE_EVENT: {
        DECODE(resize_event);
        if (!allowed)
            return -EACCES;
        if ((uint64_t)m.width * m.height > MAX_PIXELS)
            return -EMSGSIZE;
        /* Reject oversized votes even when another viewer controls the current size. */
        if (!resize_dimensions_ok(m.width, m.height))
            return -EINVAL;
        int rc = n2t_attachment_resize(v->attachment, &m);
        return rc ? rc : resize(r, f, c->id, true);
    }
    case N2T_OP_KEYMAP: {
        DECODE(keymap);
        if (!n2t_valid_keymap(m.levels)) return -EPROTO;
        break;
    }
    case N2T_OP_KEY_EVENT: {
        DECODE(key_event);
        if (m.action > N2T_KEY_ACTION_REPEAT || m.modifiers > 15)
            return -EPROTO;
        break;
    }
    case N2T_OP_TEXT_INPUT: {
        DECODE(text_input);
        if (!n2t_valid_text(m.text))
            return -EPROTO;
        break;
    }
    case N2T_OP_POINTER_EVENT: {
        DECODE(pointer_event);
        if (m.action > N2T_POINTER_ACTION_LEAVE || m.modifiers > 15)
            return -EPROTO;
        bool visible = m.action != N2T_POINTER_ACTION_LEAVE;
        uint32_t color = cursor_color(c->id);
        int rc = n2t_sharing_update_presence(sh, id, c->id, m.x, m.y, color, visible);
        if (rc)
            return rc;
        if (!allowed)
            return 0;
        if (visible) {
            rc = n2t_scene_hit_test(f, m.x, m.y, &f, &m.x, &m.y);
            if (rc) {
                cancel_pointer(r, c, v);
                return rc;
            }
            if (v->pointer_surface != f->surface_id)
                cancel_pointer(r, c, v);
        } else {
            /* The paired LEAVE below ends the stream on the target itself. */
            cancel_pointer_subtree(r, c, f, false);
        }
        if (!n2t_sharing_can_send_input(sh, f->surface_id, c->id))
            return -EACCES;
        client *owner = lookup(c->server, f->owner_client_id);
        owned *seat = shared_pointer(owner, r, f);
        bool tagged = owner && (owner->caps & N2T_CAP_POINTER_SOURCE);
        if (seat || tagged || !visible)
            track_pointer(c, v, f->surface_id, visible);
        if (tagged && m.button && m.button <= 32) {
            uint32_t bit = 1u << (m.button - 1);
            if (m.action == N2T_POINTER_ACTION_PRESS)
                v->pointer_buttons |= bit;
            else if (m.action == N2T_POINTER_ACTION_RELEASE)
                v->pointer_buttons &= ~bit;
        }
        forward_pointer(owner, seat, f->surface_id, c->id, m);
        return 0;
    }
    case N2T_OP_SCROLL_EVENT: {
        DECODE(scroll_event);
        if (!valid_scroll(c, m))
            return -EPROTO;
        /* The last move may have hit this leaf through a scaled ancestor. */
        view *tracking = pointer_view(c, r, id);
        if (tracking)
            v = tracking;
        if ((m.modifiers & (N2T_SCROLL_PINCH_UPDATE | N2T_SCROLL_PINCH_END)) && !v->pinching)
            return 0;
        scroll = m;
        const n2t_cursor_presence *pos = n2t_sharing_get_presence(sh, v->surface->surface_id, c->id);
        if (pos && pos->visible) {
            positioned = true;
            int rc = n2t_scene_hit_test(v->surface, pos->x, pos->y, &f, &position.x, &position.y);
            if (v->pointer_surface && (rc || v->pointer_surface != f->surface_id)) {
                cancel_pointer(r, c, v);
                if (v->surface->surface_id != id || !positions_pointer(m))
                    return 0;
            }
            if (rc)
                return rc;
        }
        break;
    }
    default:
        return -EPROTO;
    }
    if (op == N2T_OP_KEYMAP && (c->role != N2T_CLIENT_ROLE_VIEWER || !(c->caps & N2T_CAP_KEYMAP)))
        return -EPROTO;
    if (!allowed || !n2t_sharing_can_send_input(sh, f->surface_id, c->id))
        return -EACCES;
    client *owner = lookup(c->server, f->owner_client_id);
    if (op == N2T_OP_KEYMAP && (!owner || !(owner->caps & N2T_CAP_KEYMAP))) return 0;
    if (op == N2T_OP_SCROLL_EVENT) {
        owned *seat = shared_pointer(owner, r, f);
        if (seat) {
            if (!positioned)
                return 0;
            if (positions_pointer(scroll)) {
                track_pointer(c, v, f->surface_id, true);
                if (!pointer_at(seat, c->id, position))
                    forward_pointer(owner, seat, f->surface_id, c->id, position);
            } else if (seat->pointer_client != c->id || v->pointer_surface != f->surface_id)
                return 0;
        }
        if (scroll.modifiers & N2T_SCROLL_PINCH_BEGIN) {
            if (!seat)
                track_pointer(c, v, f->surface_id, true);
            v->pinching = true;
        } else if (scroll.modifiers & N2T_SCROLL_PINCH_END)
            v->pinching = false;
        send_scroll(c, owner, f->surface_id, scroll);
    } else
        send_input(owner, op, f->surface_id, p, len);
    return 0;
}

static void destroy_room(room **link);

static bool reclaim_cancelled(room **link)
{
    room *r = *link;
    if (!r->cancelled || r->session->attachments || r->surfaces || r->leases)
        return false;
    destroy_room(link);
    return true;
}

/* Registry, child transitions and delivery all run
 * on the same event-loop thread as surface dispatch. */

static void clear_history(history *h)
{
    free(h->prefix);
    free((void *)h->recipe.data);
    h->prefix = NULL;
    h->recipe = (n2t_bytes){0};
    h->session = h->mode = 0;
    uint64_t previous = h->revision;
    do
        randombytes_buf(&h->revision, sizeof h->revision);
    while (!h->revision || h->revision == previous);
}

/* Each service owns a private destination directory. Only a recipe can
 * survive the server process. A stored live pair is dead after restart. */
static int open_history(history *h, const char *path)
{
    struct stat st;
    h->dir = open(path, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (h->dir < 0 || fstat(h->dir, &st) || st.st_uid != geteuid() || (st.st_mode & 077))
        return -EACCES;
    snprintf(h->file, sizeof h->file, "%s-%016llx", h->readonly ? "reader" : "writer",
             (unsigned long long)h->id);
    int fd = openat(h->dir, h->file, O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0)
        return errno == ENOENT ? 0 : -errno;
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 077) ||
        st.st_size < 28 || st.st_size > 2 * N2T_MAX_PAYLOAD_LEN) {
        close(fd);
        return -EINVAL;
    }
    size_t size = st.st_size;
    uint8_t *buf = malloc(size);
    ssize_t n = buf ? read(fd, buf, size) : -1;
    close(fd);
    if (n != (ssize_t)size) {
        free(buf);
        return -EIO;
    }
    n2t_session_history_reply row;
    int pos = n2t_decode_session_history_reply(&row, buf, size);
    int rc = -EINVAL;
    if (pos > 0 && row.kind == N2T_HISTORY_KIND_LIVE && (size_t)pos == size)
        rc = 0;
    if (pos > 0 && row.kind == N2T_HISTORY_KIND_RELAUNCH && !h->readonly && row.revision &&
        row.session_id && valid_launch_id(row.launch_id) && row.mode == N2T_VIEW_MODE_WRITER &&
        n2t_valid_text(row.prefix)) {
        n2t_request request;
        if (!decode_request(&request, N2T_OP_SESSION_LAUNCH, buf + pos, size - pos)) {
            h->prefix = strndup(row.prefix.data, row.prefix.len);
            if (!h->prefix) {
                free(buf);
                return -ENOMEM;
            }
            h->session = row.session_id;
            h->mode = row.mode;
            h->revision = row.revision;
            memcpy(h->uuid, row.launch_id.data, 16);
            memmove(buf, buf + pos, size - pos);
            h->recipe = (n2t_bytes){buf, size - pos};
            return 0;
        }
    }
    free(buf);
    return rc;
}

static int store_history(history *h)
{
    if (!h->session)
        return !unlinkat(h->dir, h->file, 0) || errno == ENOENT ? 0 : -EIO;
    n2t_session_history_reply row = {1,
                                     h->revision,
                                     h->recipe.len ? N2T_HISTORY_KIND_RELAUNCH
                                                   : N2T_HISTORY_KIND_LIVE,
                                     h->session,
                                     {h->uuid, 16},
                                     h->mode,
                                     text(h->prefix)};
    size_t size = 44 + row.prefix.len;
    uint8_t *buf = malloc(size);
    if (!buf)
        return -ENOMEM;
    int n = n2t_encode_session_history_reply(buf, size, &row);
    char tmp[48];
    snprintf(tmp, sizeof tmp, ".%s-%08x", h->file, randombytes_random());
    int fd = openat(h->dir, tmp, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
    bool ok = fd >= 0 && n > 0 && write(fd, buf, size) == (ssize_t)size &&
              (!h->recipe.len || write(fd, h->recipe.data, h->recipe.len) == h->recipe.len);
    free(buf);
    if (fd < 0)
        return -EIO;
    if (!close(fd) && ok && !renameat(h->dir, tmp, h->dir, h->file))
        return 0;
    unlinkat(h->dir, tmp, 0);
    return -EIO;
}

static int replace_history(history *h, room *r, uint16_t mode, n2t_string prefix, n2t_bytes recipe)
{
    history next = *h;
    next.prefix = NULL;
    next.recipe = (n2t_bytes){0};
    clear_history(&next);
    if (mode) {
        next.prefix = strndup(prefix.data, prefix.len);
        if (!next.prefix) {
            free((void *)recipe.data);
            return N2T_MGMT_CODE_INTERNAL;
        }
        next.session = r->session->session_id;
        memcpy(next.uuid, r->uuid, 16);
        next.mode = mode;
        next.recipe = recipe;
    }
    if (store_history(&next)) {
        clear_history(&next);
        return N2T_MGMT_CODE_INTERNAL;
    }
    clear_history(h);
    *h = next;
    return 0;
}

void n2t_server_set_supervisor(n2t_server *s, const n2t_supervisor *supervisor)
{
    s->supervisor = *supervisor;
}

int n2t_server_admit(n2t_server *s, n2t_transport *t, const n2t_grant *g)
{
    if (!s || !t || !g || !g->view_id || g->role < N2T_CLIENT_ROLE_PLUGIN ||
        g->role > N2T_CLIENT_ROLE_ADMIN)
        return -EINVAL;
    if ((g->desktop_view_id && g->role != N2T_CLIENT_ROLE_PLUGIN) ||
        (g->desktop_ui && (!g->desktop_view_id || g->preview_only)) ||
        (g->desktop_view_id && g->control_only))
        return -EINVAL;
    /* Observers use management 1.1 and never negotiate desktop layout. */
    client *parent = NULL;
    if (g->desktop_view_id && g->preview_only) {
        parent = desktop_output(s, g->desktop_view_id);
        if (!parent || g->session_id != parent->auth->grant.session_id ||
            (g->raw && !parent->auth->grant.raw))
            return -EACCES;
    }
    admission *a = s->grants;
    while (a && a->grant.view_id != g->view_id)
        a = a->next;
    bool fresh = !a;
    history *new_slot = NULL;
    if (a) {
        if (a->grant.desktop_view_id != g->desktop_view_id ||
            a->grant.folder_picker != g->folder_picker ||
            a->grant.desktop_ui != g->desktop_ui || a->revoked ||
            a->grant.spectator_history != g->spectator_history ||
            a->grant.control_only != g->control_only || a->grant.role != g->role ||
            a->grant.history_id != g->history_id || a->grant.session_id != g->session_id ||
            a->grant.caps != g->caps || a->grant.writer != g->writer ||
            a->grant.preview_only != g->preview_only || a->grant.raw != g->raw ||
            a->grant.timed != g->timed || a->grant.refresh != g->refresh ||
            a->grant.pin_on_launch != g->pin_on_launch || a->grant.rename != g->rename ||
            a->grant.persist != g->persist || a->grant.stop != g->stop ||
            a->grant.detach != g->detach)
            return -EACCES;
    } else {
        a = calloc(1, sizeof *a);
        if (!a)
            return -ENOMEM;
        a->grant = *g;
        a->readonly = !g->writer || g->preview_only || g->role == N2T_CLIENT_ROLE_SPECTATOR;
        if (s->supervisor.history_dir && g->history_id && !g->preview_only &&
            (g->caps & N2T_CAP_SESSION_HISTORY)) {
            bool readonly = a->readonly || g->spectator_history;
            history *h = s->slots;
            while (h && (h->id != g->history_id || h->readonly != readonly))
                h = h->next;
            if (!h) {
                h = calloc(1, sizeof *h);
                if (!h) {
                    free(a);
                    return -ENOMEM;
                }
                h->id = g->history_id;
                h->readonly = readonly;
                clear_history(h);
                int rc = open_history(h, s->supervisor.history_dir);
                if (rc) {
                    if (h->dir >= 0)
                        close(h->dir);
                    free(h);
                    free(a);
                    return rc;
                }
                new_slot = h;
            }
            a->slot = h;
        }
    }
    int rc = n2t_server_add_client(s, t, N2T_CONN_RAW);
    if (rc) {
        if (new_slot) {
            clear_history(new_slot);
            close(new_slot->dir);
            free(new_slot);
        }
        if (fresh)
            free(a);
        return rc;
    }
    if (new_slot) {
        new_slot->next = s->slots;
        s->slots = new_slot;
    }
    if (fresh) {
        a->next = s->grants;
        s->grants = a;
    }
    s->clients->auth = a;
    if (parent) {
        s->clients->output_id = parent->id;
        s->clients->desktop_id = parent->desktop->id;
    }
    return 0;
}

static uint64_t management_caps(client *c)
{
    admission *a = c->auth;
    n2t_grant *g = &a->grant;
    if (g->desktop_ui) return 0;
    uint64_t bits = N2T_CAP_SESSION_LIST | N2T_CAP_SESSION_VIEW | N2T_CAP_SESSION_WATCH;
    if (g->role == N2T_CLIENT_ROLE_ADMIN && !g->preview_only && (g->caps & N2T_CAP_SESSION_VIEW))
        bits |= N2T_CAP_TERM_AUTOMATION;
    if (a->slot)
        bits |= N2T_CAP_SESSION_HISTORY;
    if (!a->readonly && (g->role == N2T_CLIENT_ROLE_ADMIN || g->role == N2T_CLIENT_ROLE_PLUGIN)) {
        if (g->rename || g->persist || g->stop || g->detach)
            bits |= N2T_CAP_SESSION_MANAGE;
        if (c->server->supervisor.catalog) {
            bits |= N2T_CAP_CATALOG;
            if (!g->session_id && c->server->supervisor.spawn)
                bits |= N2T_CAP_SESSION_LAUNCH;
        }
    }
    return bits & g->caps;
}

static void failure(client *c, uint32_t id, uint16_t op, int code)
{
    static const char *const messages[] = {"",
                                           "Operation not negotiated",
                                           "Permission denied",
                                           "Session or provider unavailable",
                                           "Launch changed, refresh the session list",
                                           "Name or selection conflict",
                                           "Check request arguments",
                                           "Catalog changed, refresh before launching",
                                           "Provider incompatible",
                                           "Could not start provider",
                                           "Provider exited during startup",
                                           "Initial commit timed out",
                                           "Lease no longer active",
                                           "Lease mode mismatch",
                                           "History changed, query again",
                                           "History empty",
                                           "Saved session ended",
                                           "Transition in progress",
                                           "Resource or message limit exceeded",
                                           "Service failure"};
    if (code < 1 || code > N2T_MGMT_CODE_INTERNAL)
        code = N2T_MGMT_CODE_INTERNAL;
    n2t_mgmt_error m = {id, op, code, text(messages[code])};
    if (c->limit < 12) {
        report(c, op, -EMSGSIZE, true);
        return;
    }
    if (m.message.len > c->limit - 12)
        m.message.len = c->limit - 12;
    SEND_VAR(c, MGMT_ERROR, 0, mgmt_error, &m, 12 + m.message.len);
}

static bool visible(client *c, room *r)
{
    n2t_grant *g = &c->auth->grant;
    return !r->private_id && !c->auth->revoked && (!g->session_id || g->session_id == r->session->session_id) &&
           (r->app ? r->app->published : g->raw);
}

static int terminal_reply(room *r, client *c, uint16_t op, const uint8_t *p, size_t len)
{
    process *app = r->app;
    if (op == N2T_OP_TERM_EXIT) {
        DECODE(term_exit);
        if (app->has_status || (m.signal && m.exit_code)) return -EPROTO;
        app->status = m;
        app->has_status = true;
        /* Keep fast commands alive through the launch reply and CREATED event. */
        if (!app->command || app->published)
            SEND(c, TERM_EXIT, r->session->root_surface_id, term_exit, &m);
        return 0;
    }
    DECODE(term_capture_reply);
    if (!m.request_id || m.text.len > N2T_CAPTURE_BYTES || !n2t_valid_text(m.text))
        return -EPROTO;
    client *dst = lookup(r->server, m.client_id);
    if (!dst || dst->capture_session != r->session->session_id ||
        dst->capture_request != m.request_id)
        return 0;
    dst->capture_request = dst->capture_session = 0;
    bool allowed = visible(dst, r);
    if (!allowed || m.text.len + 8 > dst->limit) {
        failure(dst, m.request_id, N2T_OP_SESSION_CAPTURE,
                allowed ? N2T_MGMT_CODE_LIMIT : N2T_MGMT_CODE_DENIED);
        return 0;
    }
    n2t_session_capture_reply reply = {m.request_id, m.text};
    SEND_VAR(dst, SESSION_CAPTURE_REPLY, 0, session_capture_reply, &reply, m.text.len + 8);
    return 0;
}

static n2t_managed_info describe(room *r)
{
    n2t_managed_info row = {.session_id = r->session->session_id,
                            .launch_id = {r->uuid, 16},
                            .name = text(r->session->name),
                            .plugin_id = r->app ? r->app->launch.plugin_id : text("raw"),
                            .persistent = r->pinned,
                            .managed = !!r->app,
                            .expiring = !!r->expires};
    for (lease *l = r->leases; l; l = l->next) {
        row.viewers += l->mode != N2T_VIEW_MODE_PREVIEW;
        row.writers += l->mode == N2T_VIEW_MODE_WRITER;
    }
    int64_t left = r->expires - now_ms();
    if (left > 0)
        row.expires_in = (left + 999) / 1000;
    return row;
}

static size_t row_size(n2t_managed_info row) { return 47u + row.name.len + row.plugin_id.len; }

static n2t_bytes encode_row(n2t_managed_info row, const n2t_term_exit *status)
{
    size_t size = row_size(row) + (status ? 2 : 0);
    uint8_t *buf = malloc(size);
    int n = buf ? n2t_encode_managed_info(buf, size, &row) : -1;
    if (n > 0 && status)
        n = n2t_encode_term_exit(buf + n, 2, status) == 2 ? n + 2 : -1;
    if (n < 0) {
        free(buf);
        return (n2t_bytes){0};
    }
    return (n2t_bytes){buf, n};
}

static void changed(room *r, uint16_t change, uint16_t reason)
{
    const n2t_term_exit *status = change >= N2T_SESSION_CHANGE_EXITED && r->app && r->app->has_status
                                      ? &r->app->status : NULL;
    n2t_bytes data = {0};
    for (client *c = r->server->clients; c; c = c->next) {
        if (!c->watch || c->dead || !visible(c, r))
            continue;
        if (!data.data)
            data = encode_row(describe(r), status);
        n2t_bytes row = data;
        if (row.data && status && !(c->caps & N2T_CAP_TERM_AUTOMATION))
            row.len -= 2;
        if (!row.data || row.len + 20 > c->limit || !++c->sequence || outbox(c)->len > HIGH_WATER) {
            c->dead = true;
            continue;
        }
        n2t_session_event event = {c->watch, c->sequence, change, reason, row};
        SEND_VAR(c, SESSION_EVENT, 0, session_event, &event, row.len + 20);
    }
    free((void *)data.data);
}

static int snapshot(client *c, uint32_t id, int watch)
{
    size_t size = 0;
    if (watch)
        for (room *r = c->server->rooms; r; r = r->next) {
            if (!visible(c, r))
                continue;
            size += row_size(describe(r));
            if (size + 8 > c->limit)
                return N2T_MGMT_CODE_LIMIT;
        }
    uint8_t *buf = malloc(size + 1);
    if (!buf)
        return N2T_MGMT_CODE_INTERNAL;
    size_t pos = 0;
    if (watch)
        for (room *r = c->server->rooms; r; r = r->next) {
            if (!visible(c, r))
                continue;
            n2t_managed_info row = describe(r);
            int n = n2t_encode_managed_info(buf + pos, size - pos, &row);
            if (n <= 0) {
                free(buf);
                return N2T_MGMT_CODE_INTERNAL;
            }
            pos += n;
        }
    n2t_session_snapshot m = {id, {buf, pos}};
    SEND_VAR(c, SESSION_SNAPSHOT, 0, session_snapshot, &m, pos + 8);
    free(buf);
    if (watch >= 0) {
        c->watch = watch ? id : 0;
        c->sequence = 0;
    }
    /* A new desktop manager or a newly discovered launch needs the latest report. */
    if (c->watch && (c->caps & N2T_CAP_PUBSUB))
        for (room *r = c->server->rooms; r; r = r->next)
            if (r->activity) send_activity(c, r);
    return 0;
}

static int catalog(client *c, n2t_catalog_list q, bool refresh)
{
    if (refresh && !c->auth->grant.refresh)
        return N2T_MGMT_CODE_DENIED;
    if (!!q.generation != !!q.offset || (q.offset && q.priority_id.len))
        return N2T_MGMT_CODE_INVALID_ARGUMENT;
    n2t_supervisor *host = &c->server->supervisor;
    uint64_t generation = 0;
    const n2t_catalog_item *items = NULL;
    uint32_t count = 0;
    int rc = host->catalog(host->context, refresh, q.priority_id, &generation, &items, &count);
    if (rc)
        return rc;
    if (!generation || (count && !items))
        return N2T_MGMT_CODE_INTERNAL;
    if (q.generation && q.generation != generation)
        return N2T_MGMT_CODE_CATALOG_CHANGED;
    if (q.offset && q.offset >= count)
        return N2T_MGMT_CODE_INVALID_ARGUMENT;
    size_t size = 0;
    uint32_t i = q.offset;
    for (; i < count; ++i) {
        const n2t_catalog_item *m = items + i;
        uint64_t n = 26ull + m->plugin_id.len + m->tier.len + m->origin.len +
                     m->metadata_source.len + m->diagnostic.len + m->descriptor.len;
        if (size + n + 20 > c->limit)
            break;
        size += n;
    }
    if (!size && count)
        return N2T_MGMT_CODE_LIMIT;
    uint8_t *buf = malloc(size + 1);
    if (!buf)
        return N2T_MGMT_CODE_INTERNAL;
    size_t pos = 0;
    for (uint32_t j = q.offset; j < i; ++j) {
        int n = n2t_encode_catalog_item(buf + pos, size - pos, items + j);
        if (n <= 0) {
            free(buf);
            return N2T_MGMT_CODE_INTERNAL;
        }
        pos += n;
    }
    n2t_catalog_reply reply = {q.request_id, generation, i == count ? 0 : i, {buf, pos}};
    SEND_VAR(c, CATALOG_REPLY, 0, catalog_reply, &reply, pos + 20);
    free(buf);
    return 0;
}

static lease **find_lease(room *r, uint64_t view_id)
{
    lease **it = &r->leases;
    while (*it && (*it)->view_id != view_id)
        it = &(*it)->next;
    return it;
}

static bool surface_allowed(room *r, client *c, uint16_t op)
{
    lease *l = *find_lease(r, c->auth->grant.view_id);
    if (!l || l->client_id != c->id || !visible(c, r) || (r->app && r->app->reason) ||
        (l->deadline && now_ms() >= l->deadline))
        return false;
    if (op == N2T_OP_FRAME_ACK || op == N2T_OP_SURFACE_DETACH || op == N2T_OP_SURFACE_ATTACH)
        return true;
    return !c->auth->readonly && l->mode == N2T_VIEW_MODE_WRITER && l->confirmed &&
           ((op >= N2T_OP_KEY_EVENT && op <= N2T_OP_CLIPBOARD_GET) || op == N2T_OP_KEYMAP);
}

static bool session_target(uint16_t op)
{
    return op == N2T_OP_SESSION_ATTACH || op == N2T_OP_SESSION_DETACH ||
           op == N2T_OP_SURFACE_CREATE || op == N2T_OP_SHARE_POLICY ||
           (op >= N2T_OP_EVENT_SUBSCRIBE && op <= N2T_OP_EVENT_PUBLISH);
}

/* Count the complete publication as one message, including during partial writes. */
static size_t queued_frame_size(client *c, size_t pos, n2t_header *h, publication **group)
{
    n2t_buf *b = outbox(c);
    *group = NULL;
    size_t left = b->len - pos;
    if (n2t_decode_header(h, n2t_buf_peek(b) + pos, left) != N2T_HEADER_SIZE ||
        h->payload_len > left - N2T_HEADER_SIZE)
        return 0;
    if (h->opcode == N2T_OP_SHM_ATTACH || h->opcode == N2T_OP_GPU_LINK) {
        for (unsigned i = 0; i < SHM_SLOTS; ++i) {
            publication *p = &c->snapshots[i];
            if (p->end && p->start == pos) {
                if (!p->id || p->stream != h->target_id || p->end > b->len ||
                    p->end <= pos + N2T_HEADER_SIZE + h->payload_len)
                    return 0;
                *group = p;
                return p->end - pos;
            }
        }
        return 0;
    }
    size_t len = N2T_HEADER_SIZE + h->payload_len;
    if (h->opcode == N2T_OP_H264_FRAME) {
        const uint8_t *frame = n2t_buf_peek(b) + pos;
        n2t_header next;
        n2t_h264_frame video;
        n2t_frame_commit commit;
        if (n2t_decode_h264_frame(&video, frame + N2T_HEADER_SIZE, h->payload_len) != (int)h->payload_len ||
            n2t_decode_header(&next, frame + len, left - len) != N2T_HEADER_SIZE ||
            next.opcode != N2T_OP_FRAME_COMMIT || next.target_id != h->target_id ||
            next.flags != N2T_FLAG_END_OF_FRAME || next.payload_len > left - len - N2T_HEADER_SIZE ||
            n2t_decode_frame_commit(&commit, frame + len + N2T_HEADER_SIZE, next.payload_len) !=
                (int)next.payload_len || commit.sequence != video.sequence)
            return 0;
        len += N2T_HEADER_SIZE + next.payload_len;
    }
    return len;
}

/* A legacy list can include a managed room solely through its window grant. */
static bool prune_listing(uint8_t *frame, n2t_header *h, uint32_t session)
{
    uint8_t *payload = frame + N2T_HEADER_SIZE;
    n2t_session_list_reply reply;
    if (n2t_decode_session_list_reply(&reply, payload, h->payload_len) != (int)h->payload_len)
        return false;
    for (size_t pos = 4; pos < h->payload_len;) {
        n2t_session_info row;
        int n = n2t_decode_session_info(&row, payload + pos, h->payload_len - pos);
        if (n <= 0)
            return false;
        if (row.session_id == session) {
            h->payload_len -= n;
            memmove(payload + pos, payload + pos + n, h->payload_len - pos);
            /* The sessions byte string starts with its little-endian length. */
            for (unsigned i = 0; i < 4; ++i)
                payload[i] = (uint8_t)((h->payload_len - 4) >> (8 * i));
            return n2t_encode_header(frame, N2T_HEADER_SIZE, h) == N2T_HEADER_SIZE;
        }
        pos += n;
    }
    return true;
}

static bool queued_stream_allowed(client *c, room *r, uint32_t stream)
{
    if (!stream || (c->desktop && !c->auth))
        return false;
    for (view *v = c->views; v; v = v->next)
        if (v->stream == stream)
            return c->desktop ? stream_mode(c, v) != 0 : v->room != r;
    return false;
}

static bool queued_clipboard_allowed(client *c, uint32_t surface)
{
    /* Clipboard feedback addresses the producer surface, independently of stream IDs. */
    view *v = surface && c->auth ? focused_writer(c, surface) : NULL;
    return v && n2t_sharing_can_push_clipboard(&v->room->sharing, surface, c->id);
}

static bool partial_allowed(client *c, room *r)
{
    switch (c->partial_opcode) {
    case N2T_OP_CLIPBOARD_SET:
        return c->desktop && queued_clipboard_allowed(c, c->partial_target);
    case N2T_OP_SURFACE_CONFIGURE:
    case N2T_OP_SURFACE_TITLE:
    case N2T_OP_COMPOSE_EMBED:
    case N2T_OP_COMPOSE_REMOVE:
        /* Only direct viewers use the surface (parent for composition) as the stream. */
        return !c->desktop && queued_stream_allowed(c, r, c->partial_target);
    case N2T_OP_SHM_ATTACH:
    case N2T_OP_GPU_LINK:
    case N2T_OP_H264_FRAME:
    case N2T_OP_DRAW_LIST:
    case N2T_OP_RASTER_TILE:
    case N2T_OP_FRAME_COMMIT:
        return queued_stream_allowed(c, r, c->partial_target);
    default:
        return false;
    }
}

static bool queued_layer_allowed(client *c, view *root, uint32_t placement, uint64_t revision)
{
    layout *l = &c->desktop->current;
    for (unsigned i = 0; i < l->layers; ++i) {
        n2t_desktop_placement *p = &l->stack[i];
        if (p->id == placement && p->session_id == root->room->session->session_id &&
            p->surface_id == root->surface->surface_id && p->generation == root->surface->generation &&
            revision >= l->since[i] && p->mode && granted(c, root->room, p->mode))
            return true;
    }
    return false;
}

/* Preserve the original scene revision and its position ahead of frame data. */
static bool prune_scene(client *c, uint8_t *frame, n2t_header *h)
{
    uint8_t *payload = frame + N2T_HEADER_SIZE;
    n2t_desktop_scene scene;
    uint8_t layers[MAX_STACK * 40], nodes[MAX_NODES * 44];
    if (!c->auth || h->target_id ||
        n2t_decode_desktop_scene(&scene, payload, h->payload_len) != (int)h->payload_len ||
        scene.layers.len > sizeof layers || scene.nodes.len > sizeof nodes)
        return false;
    uint32_t streams[MAX_NODES];
    view *roots[MAX_NODES];
    unsigned count = 0, a = 0, b = 0;
    /* A resize replaces a stream, but its server-wide creation generation survives. */
    for (size_t pos = 0; pos < scene.nodes.len; pos += 44) {
        n2t_desktop_node node;
        if (n2t_decode_desktop_node(&node, scene.nodes.data + pos, scene.nodes.len - pos) != 44 ||
            !node.generation || !node.stream_id)
            return false;
        view *v = c->views;
        while (v && v->surface->generation != node.generation)
            v = v->next;
        if (!v || !stream_mode(c, v))
            continue;
        if (node.parent_stream_id) {
            unsigned i = 0;
            while (i < count && streams[i] != node.parent_stream_id)
                ++i;
            if (i == count) {
                /* An unprovable ancestor requires a fresh declaration before replay. */
                if (node.stream_id == v->stream) {
                    new_stream(c, v);
                    c->desktop_pending = true;
                }
                continue;
            }
        }
        roots[count] = node.parent_stream_id ? NULL : v;
        streams[count++] = node.stream_id;
        memcpy(nodes + b, scene.nodes.data + pos, 44);
        b += 44;
    }
    for (size_t pos = 0; pos < scene.layers.len; pos += 40) {
        n2t_desktop_layer layer;
        if (n2t_decode_desktop_layer(&layer, scene.layers.data + pos, scene.layers.len - pos) != 40)
            return false;
        for (unsigned i = 0; i < count; ++i)
            if (streams[i] == layer.root_stream_id && roots[i] &&
                queued_layer_allowed(c, roots[i], layer.placement_id, scene.revision)) {
                memcpy(layers + a, scene.layers.data + pos, 40);
                a += 40;
                break;
            }
    }
    scene.layers = (n2t_bytes){layers, a};
    scene.nodes = (n2t_bytes){nodes, b};
    int len = n2t_encode_desktop_scene(payload, h->payload_len, &scene);
    if (len < 0)
        return false;
    h->payload_len = len;
    return n2t_encode_header(frame, N2T_HEADER_SIZE, h) == N2T_HEADER_SIZE;
}

/* A partial publication must finish intact or the connection must close. */
static void prune_output(client *c, room *r)
{
    n2t_buf *b = outbox(c);
    if (!b->len)
        return;
    uint8_t *data = b->data + b->off;
    size_t kept = c->partial;
    if (kept > b->len || (r && kept && !partial_allowed(c, r))) {
        c->dead = true;
        return;
    }
    for (size_t pos = kept; pos < b->len;) {
        n2t_header h;
        publication *group;
        size_t len = queued_frame_size(c, pos, &h, &group);
        if (!len) {
            c->dead = true;
            return;
        }
        if (session_target(h.opcode)) {
            if (r && h.target_id == r->session->session_id) {
                pos += len;
                continue;
            }
        } else if (c->desktop && h.opcode == N2T_OP_CLIPBOARD_SET) {
            if (!queued_clipboard_allowed(c, h.target_id)) {
                pos += len;
                continue;
            }
        } else if (h.target_id && h.opcode != N2T_OP_SURFACE_DESTROY &&
                   !queued_stream_allowed(c, r, h.target_id)) {
            if (group)
                retire_snapshot(c, group);
            pos += len;
            continue;
        }
        if (group) {
            group->start = kept;
            group->marker -= pos - kept;
            group->end -= pos - kept;
        }
        size_t keep = len;
        if (r && c->desktop && h.opcode == N2T_OP_DESKTOP_SCENE) {
            if (!prune_scene(c, data + pos, &h)) {
                c->dead = true;
                return;
            }
            keep = N2T_HEADER_SIZE + h.payload_len;
        } else if (r && r->app && h.opcode == N2T_OP_SESSION_LIST_REPLY) {
            if (!prune_listing(data + pos, &h, r->session->session_id)) {
                c->dead = true;
                return;
            }
            keep = N2T_HEADER_SIZE + h.payload_len;
        }
        if (kept != pos)
            memmove(data + kept, data + pos, keep);
        kept += keep;
        pos += len;
    }
    /* Advance replay watermarks past discarded bytes. */
    c->written += b->len - kept;
    b->len = kept;
}

static void detach_presentation(room *r, client *owner)
{
    if (owner && owner->window)
        for (client *v = r->server->clients; v; v = v->next)
            if (!v->auth && v->window == owner->window) {
                prune_output(v, r);
                if (r->app && r->app->reason)
                    for (view *s = v->views; s; s = s->next)
                        if (s->room == r && s->attachment != &s->credit)
                            send_payload(v, N2T_OP_SURFACE_DESTROY, s->stream, NULL, 0);
                detach(r, v, NULL, false);
            }
}

static client *detach_lease(room *r, lease *l)
{
    /* A closing control can still have a live presentation peer. */
    client *owner = client_by_id(r->server, l->client_id);
    detach_presentation(r, owner);
    if (owner && !owner->auth->grant.control_only)
        prune_output(owner, r);
    if (owner && owner->desktop)
        owner->desktop->dirty = true;
    else if (owner)
        detach(r, owner, NULL, false);
    return owner;
}

static void drop_lease(room *r, lease **it)
{
    lease *l = *it;
    *it = l->next;
    detach_lease(r, l);
    sodium_memzero(l, sizeof *l);
    free(l);
}

static void grace(room *r, int64_t since)
{
    if (r->app && !r->pinned && !r->expires && !describe(r).viewers)
        r->expires = since + 1000LL * r->app->launch.grace_seconds;
}

static void lose(room *r, lease **it)
{
    bool full = (*it)->mode != N2T_VIEW_MODE_PREVIEW;
    int64_t since = now_ms();
    if ((*it)->deadline && (*it)->deadline < since)
        since = (*it)->deadline;
    drop_lease(r, it);
    if (full && (!r->app || !r->app->reason)) {
        grace(r, since);
        changed(r, N2T_SESSION_CHANGE_UPDATED, 0);
    }
}

static void lost_client(room *r, client *c)
{
    if (!c->auth || !c->id)
        return;
    lease **it = find_lease(r, c->auth->grant.view_id);
    if (*it && (*it)->client_id == c->id)
        detach_presentation(r, c);
    while (*it) {
        if ((*it)->client_id != c->id) {
            it = &(*it)->next;
        } else if ((*it)->deadline) {
            (*it)->client_id = 0;
            (*it)->confirmed = false;
            it = &(*it)->next;
        } else
            lose(r, it);
    }
}

static bool admission_in_use(const n2t_server *s, const admission *a)
{
    for (client *c = s->clients; c; c = c->next)
        if (c->auth == a)
            return true;
    for (room *r = s->rooms; r; r = r->next)
        for (lease *l = r->leases; l; l = l->next)
            if (l->view_id == a->grant.view_id || l->handoff == a->grant.view_id)
                return true;
    return false;
}

static void reclaim_admissions(n2t_server *s)
{
    s->reclaim_pending = false;
    for (admission **it = &s->grants; *it;) {
        admission *a = *it;
        if (a->revoked && !admission_in_use(s, a)) {
            *it = a->next;
            free(a);
        } else {
            /* A handoff can outlive the revoked manager's connection. */
            if (a->revoked)
                s->reclaim_pending = true;
            it = &a->next;
        }
    }
}

void n2t_server_revoke(n2t_server *s, uint64_t id)
{
    if (!id)
        return;
    for (admission *a = s->grants; a; a = a->next)
        if (a->grant.view_id == id)
            a->revoked = true;
    for (client *c = s->clients; c; c = c->next)
        if (c->auth && (c->auth->revoked || c->auth->grant.desktop_view_id == id)) {
            if (c->desktop)
                cancel_desktop(c, true);
            for (room *r = s->rooms; r; r = r->next)
                detach(r, c, NULL, false);
            if (c->desktop && !outbox(c)->len)
                report(c, 0, 0, true); /* Flush a successful global status before closing. */
            else
                c->dead = true;
        }
    for (room *r = s->rooms; r; r = r->next) {
        lease **it = find_lease(r, id);
        while (*it) {
            if ((*it)->view_id == id)
                lose(r, it);
            else
                it = &(*it)->next;
        }
    }
    reclaim_admissions(s);
}

void n2t_server_desktop_clear_previews(n2t_server *s, uint64_t output_view_id)
{
    for (room *r = s->rooms; r; r = r->next)
        for (lease **it = &r->leases; *it;) {
            if ((*it)->view_id == output_view_id && (*it)->mode == N2T_VIEW_MODE_PREVIEW)
                drop_lease(r, it);
            else
                it = &(*it)->next;
        }
}

void n2t_server_desktop_handoff(n2t_server *s, uint64_t output_view_id, uint32_t session_id,
                                uint64_t manager_view_id)
{
    client *v = desktop_output(s, output_view_id);
    if (!v) return;
    for (room *r = s->rooms; r; r = r->next)
        if (r->session->session_id == session_id)
            for (lease *l = r->leases; l; l = l->next)
                if (l->client_id == v->id && l->desktop && l->mode != N2T_VIEW_MODE_PREVIEW)
                    l->handoff = manager_view_id;
}

bool n2t_server_desktop_bootstrap(n2t_server *s, uint64_t output_id, uint64_t manager_id,
                                  uint32_t control_id, uint32_t session_id,
                                  const uint8_t launch_id[16])
{
    client *v = desktop_output(s, output_id);
    if (!v || !launch_id) return false;
    client *owner = lookup(s, control_id);
    if (!owner || !owner->auth || !owner->auth->grant.control_only ||
        owner->auth->revoked || owner->window)
        return false;
    admission *a = s->grants;
    while (a && a->grant.view_id != manager_id)
        a = a->next;
    if (!a || a->revoked || a->grant.desktop_view_id != output_id || a->grant.desktop_ui ||
        a->grant.preview_only || (a->grant.session_id && a->grant.session_id != session_id))
        return false;
    for (room *r = s->rooms; r; r = r->next) {
        if (r->session->session_id != session_id || memcmp(r->uuid, launch_id, 16))
            continue;
        lease *l = *find_lease(r, owner->auth->grant.view_id);
        if (!l || l->client_id != control_id || l->desktop ||
            l->mode != (v->auth->readonly ? N2T_VIEW_MODE_SPECTATOR : N2T_VIEW_MODE_WRITER) ||
            (l->deadline && now_ms() >= l->deadline))
            return false;
        /* A scene has no keyboard identity. Only the validated writer lease
         * can identify a root before the initial layout arrives. */
        n2t_surface *root = n2t_session_find_surface(r->session, r->session->root_surface_id);
        if (root && l->mode == N2T_VIEW_MODE_WRITER && v->desktop->epoch == 1) {
            v->desktop->bootstrap_generation = root->generation;
            v->desktop->bootstrap_manager = manager_id;
            v->desktop->return_until = 0;
        }
        a->status.bootstrap = control_id;
        l->handoff = manager_id;
        return true;
    }
    return false;
}

n2t_desktop_status n2t_server_desktop_status(const n2t_server *s, uint64_t manager_id)
{
    for (admission *a = s->grants; a; a = a->next)
        if (a->grant.view_id == manager_id)
            return a->status;
    return (n2t_desktop_status){0};
}

static void track_deadline(n2t_server *s, const lease *l)
{
    if (l->deadline && (!s->next_lease || l->deadline < s->next_lease))
        s->next_lease = l->deadline;
}

static int acquire(client *c, room *r, uint32_t id, uint16_t mode, lease *renew,
                   n2t_string prefix, bool reuse)
{
    admission *a = c->auth;
    if ((mode == N2T_VIEW_MODE_WRITER &&
         (a->readonly || a->grant.spectator_history || r->session->default_read_only)) ||
        (a->grant.preview_only && mode != N2T_VIEW_MODE_PREVIEW))
        return N2T_MGMT_CODE_DENIED;
    if (renew && renew->mode != mode)
        return N2T_MGMT_CODE_MODE_MISMATCH;
    client *bound = (c->caps & N2T_CAP_DESKTOP_LAYOUT) ? output(c) : c;
    if (!bound || (bound != c && bound->desktop->manager != c->id))
        return N2T_MGMT_CODE_DENIED;
    if (bound->desktop && mode && !source_room(bound, r) &&
        !desktop_fits(bound, n2t_session_surface_ids(r->session, NULL, 0)))
        return N2T_MGMT_CODE_LIMIT;
    uint64_t view_id = bound->auth->grant.view_id;
    if (a->status.bootstrap) {
        client *owner = lookup(c->server, a->status.bootstrap);
        if (renew || !owner || !owner->auth || owner->auth->revoked || owner->window)
            return N2T_MGMT_CODE_LEASE_GONE;
        renew = *find_lease(r, owner->auth->grant.view_id);
        if (!renew || renew->handoff != a->grant.view_id || renew->client_id != owner->id ||
            renew->mode != mode || (renew->deadline && now_ms() >= renew->deadline))
            return N2T_MGMT_CODE_LEASE_GONE;
    }
    bool handoff = false;
    for (lease *l = r->leases; !renew && l; l = l->next)
        if (l->view_id == view_id && (!bound->desktop || l->mode == mode)) {
            bool reselect = reuse && l->desktop && mode != N2T_VIEW_MODE_PREVIEW &&
                            desktop_output(c->server, a->grant.desktop_view_id) == bound;
            if (!c->desktop_id || (!reselect && l->handoff != a->grant.view_id) ||
                l->client_id != bound->id || (l->deadline && now_ms() >= l->deadline))
                return N2T_MGMT_CODE_CONFLICT;
            handoff = true;
            renew = l;
        }
    if (!bound->desktop && (mode == N2T_VIEW_MODE_SPECTATOR || mode == N2T_VIEW_MODE_PREVIEW)) {
        for (room *other = c->server->rooms; other; other = other->next) {
            lease *l = *find_lease(other, a->grant.view_id);
            if (l && l->mode == N2T_VIEW_MODE_WRITER)
                return N2T_MGMT_CODE_DENIED;
        }
    }
    n2t_managed_info row = describe(r);
    size_t size = 22 + row_size(row) + (mode ? 24 : 0) + prefix.len;
    if (size > c->limit)
        return N2T_MGMT_CODE_LIMIT;
    bool full = mode && mode != N2T_VIEW_MODE_PREVIEW;
    bool timed = full && (a->grant.timed || bound->auth->grant.timed);
    bool bind = mode && (!renew || renew->client_id != bound->id);
    bool confirm = renew && !renew->confirmed;
    lease *l = renew;
    if (mode && !l) {
        l = calloc(1, sizeof *l);
        if (!l)
            return N2T_MGMT_CODE_INTERNAL;
        randombytes_buf(l->token, sizeof l->token);
        l->view_id = view_id;
        l->desktop = !!bound->desktop;
        l->revision = a->slot ? a->slot->revision : 0;
        l->mode = mode;
        if (full) {
            row.viewers++;
            row.writers += mode == N2T_VIEW_MODE_WRITER;
            row.expiring = row.expires_in = 0;
        }
    }
    n2t_bytes data = encode_row(row, NULL);
    if (!data.data) {
        if (!renew)
            free(l);
        return N2T_MGMT_CODE_INTERNAL;
    }
    size_t queued = outbox(c)->len;
    n2t_session_view_reply reply = {
        id, data, mode, {l ? l->token : NULL, mode ? 24 : 0}, timed ? 45 : 0, prefix};
    SEND_VAR(c, SESSION_VIEW_REPLY, 0, session_view_reply, &reply, size);
    free((void *)data.data);
    bool direct = !a->grant.control_only && !bound->desktop && bind;
    bool cancelled = r->cancelled;
    int rc = N2T_MGMT_CODE_INTERNAL;
    if (c->dead || c->closing)
        goto failed;
    if (direct) {
        c->attaching = mode;
        int error = full ? join(r, c, mode != N2T_VIEW_MODE_WRITER) : attach_roots(r, c);
        c->attaching = 0;
        if (error || c->dead || c->closing)
            goto failed;
    }
    if (r->app && r->app->continuation) {
        history *h = r->app->continuation;
        rc = replace_history(h, r, mode, prefix, (n2t_bytes){0});
        if (rc)
            goto failed;
        l->revision = h->revision;
    }
    if (handoff)
        renew->handoff = 0;
    if (mode) {
        if (!renew) {
            l->next = r->leases;
            r->leases = l;
        } else if (bind) {
            client *old = client_by_id(c->server, l->client_id);
            if (old) {
                detach_presentation(r, old);
                detach(r, old, NULL, false);
                old->dead = true;
            }
            if (a->status.bootstrap) {
                a->status.bootstrap = 0;
                l->handoff = 0;
                l->view_id = view_id;
                l->desktop = true;
            } else
                l->rebound = true;
        }
        if (!bound->desktop && mode != N2T_VIEW_MODE_WRITER) {
            if (!a->readonly && !a->grant.spectator_history)
                a->slot = NULL;
            a->readonly = true;
        }
        if (full)
            r->expires = 0;
        l->client_id = bound->id;
        l->deadline = timed ? now_ms() + 45000 : 0;
        track_deadline(c->server, l);
        l->confirmed = !timed || renew;
    }
    if (bound->desktop && mode && (bind || confirm)) bound->desktop->dirty = true;
    if (direct)
        for (view *v = c->views; v; v = v->next)
            if (v->room == r)
                update_visibility(r, v->surface);
    if (!renew && full && (!r->app || r->app->published))
        changed(r, N2T_SESSION_CHANGE_UPDATED, 0);
    return 0;

failed:
    /* Admitted clients use raw queues, still untouched by flush. */
    if (direct) {
        /* These views have never voted on size or been advertised as visible. */
        detach(r, c, NULL, true);
        r->cancelled = cancelled;
        for (unsigned i = 0; i < SHM_SLOTS; ++i)
            if (c->snapshots[i].end && c->snapshots[i].start >= queued)
                retire_snapshot(c, &c->snapshots[i]);
    }
    outbox(c)->len = queued;
    if (!renew)
        free(l);
    return rc;
}

static int result(client *c, uint32_t id, n2t_managed_info row)
{
    if (row_size(row) + 8 > c->limit)
        return N2T_MGMT_CODE_LIMIT;
    n2t_session_result reply = {id, encode_row(row, NULL)};
    if (!reply.row.data)
        return N2T_MGMT_CODE_INTERNAL;
    SEND_VAR(c, SESSION_RESULT, 0, session_result, &reply, reply.row.len + 8);
    free((void *)reply.row.data);
    return c->dead || c->closing ? N2T_MGMT_CODE_INTERNAL : 0;
}

static void stop_process(room *r, uint16_t reason, client *c, uint32_t request)
{
    process *app = r->app;
    app->reason = reason;
    app->requester = c ? c->id : 0;
    app->request = request;
    app->check_at = 0;
    app->kill_at = now_ms() + 1000;
    for (history *h = r->server->slots; h; h = h->next)
        if (!h->recipe.len && h->session == r->session->session_id) {
            clear_history(h);
            store_history(h);
        }
    for (lease *l = r->leases; l; l = l->next) {
        client *owner = detach_lease(r, l);
        /* An overview can hold previews of several rooms on one channel. */
        if (owner && owner != c && owner->auth && owner->auth->grant.control_only &&
            l->mode != N2T_VIEW_MODE_PREVIEW)
            owner->dead = true;
        l->client_id = 0;
    }
    if (app->pid > 0)
        kill(app->pid, SIGTERM);
}

static n2t_bytes save_recipe(n2t_session_launch m)
{
    size_t size = 39ull + m.plugin_id.len + m.name.len + m.argv.len + m.cwd.len;
    if (size > N2T_MAX_PAYLOAD_LEN)
        return (n2t_bytes){0};
    uint8_t *buf = malloc(size);
    if (!buf || n2t_encode_session_launch(buf, size, &m) != (int)size) {
        free(buf);
        return (n2t_bytes){0};
    }
    return (n2t_bytes){buf, size};
}

static int release_view(client *c, room *r, lease **it, n2t_session_release q)
{
    lease *l = *it;
    bool preview = l->mode == N2T_VIEW_MODE_PREVIEW;
    bool detach_request = q.reason == N2T_RELEASE_REASON_DETACH;
    if (c->desktop_id && c->auth->readonly && q.save_history)
        return N2T_MGMT_CODE_DENIED;
    if (!r->app && (detach_request || q.save_history))
        return N2T_MGMT_CODE_UNSUPPORTED;
    if (detach_request && (!c->auth->grant.detach || !c->auth->grant.persist || c->auth->readonly ||
                           l->mode != N2T_VIEW_MODE_WRITER))
        return N2T_MGMT_CODE_DENIED;
    if ((q.deferred && !l->deadline) || (!q.save_history && q.prefix.len) ||
        (q.save_history && (preview || q.reason == N2T_RELEASE_REASON_LOST)))
        return N2T_MGMT_CODE_INVALID_ARGUMENT;
    bool ends = r->app && !preview && q.reason == N2T_RELEASE_REASON_CLOSE && !r->pinned &&
                describe(r).viewers == 1;
    n2t_session_released reply = {q.request_id, r->pinned || detach_request, ends, 0};
    if (q.save_history) {
        history *h = c->auth->slot;
        if (h->pending)
            return N2T_MGMT_CODE_BUSY;
        if ((q.deferred || l->rebound || l->client_id != (c->desktop_id ? c->output_id : c->id)) && h->revision != l->revision)
            reply.history = N2T_HISTORY_RESULT_SUPERSEDED;
        else {
            if (q.prefix.len + 44 > c->limit)
                return N2T_MGMT_CODE_LIMIT;
            n2t_bytes recipe = {0};
            if (ends && l->mode == N2T_VIEW_MODE_WRITER) {
                recipe = save_recipe(r->app->launch);
                if (!recipe.data)
                    return N2T_MGMT_CODE_INTERNAL;
            }
            uint16_t mode = ends && l->mode != N2T_VIEW_MODE_WRITER ? 0 : l->mode;
            int rc = replace_history(h, r, mode, q.prefix, recipe);
            if (rc)
                return rc;
            reply.history = N2T_HISTORY_RESULT_SAVED;
            if (c->desktop_id) {
                c->auth->status.saved = true;
                c->auth->status.live = !ends;
            }
        }
    }
    bool pin = detach_request && !r->pinned;
    if (pin)
        r->pinned = true;
    drop_lease(r, it);
    if (ends) {
        r->app->released = reply;
        stop_process(r, N2T_END_REASON_CLOSED, c, q.request_id);
        return 0;
    }
    if (!preview)
        grace(r, now_ms());
    SEND(c, SESSION_RELEASED, 0, session_released, &reply);
    if (!preview)
        changed(r, pin ? N2T_SESSION_CHANGE_PINNED : N2T_SESSION_CHANGE_UPDATED, 0);
    return 0;
}

static bool label_ok(n2t_string name)
{
    if (!name.len || name.len > 1800)
        return false;
    bool nonblank = false, digits = true;
    for (uint32_t i = 0; i < name.len; ++i) {
        uint8_t b = name.data[i];
        if (b < 32 || b == 127 || (b == 194 && (uint8_t)name.data[i + 1] < 160))
            return false;
        nonblank |= b != ' ';
        digits &= b >= '0' && b <= '9';
    }
    return nonblank && !digits;
}

static void name_from_title(room *r, n2t_string title)
{
    char label[33];
    size_t len = 0;
    for (uint32_t i = 0; i < title.len && len < sizeof label - 1; ++i) {
        unsigned char b = title.data[i];
        if (b > 32 && b != 127)
            label[len++] = b;
    }
    label[len] = 0;
    while (len && !n2t_valid_text(text(label)))
        label[--len] = 0;
    if (!label_ok(text(label)))
        return;
    for (unsigned n = 2;; ++n) {
        n2t_session *other = managed_by_name(r->server, label);
        if (other == r->session)
            return;
        if (!other)
            break;
        char suffix[12];
        size_t size = snprintf(suffix, sizeof suffix, "-%u", n);
        while (len + size >= sizeof label || ((unsigned char)label[len] & 192) == 128)
            --len;
        strcpy(label + len, suffix);
    }
    char *name = strdup(label);
    if (!name)
        return;
    free(r->session->name);
    r->session->name = name;
    changed(r, N2T_SESSION_CHANGE_RENAMED, 0);
}

static int rename_room(client *c, room *r, n2t_session_rename q)
{
    if (!c->auth->grant.rename)
        return N2T_MGMT_CODE_DENIED;
    if (!label_ok(q.name))
        return N2T_MGMT_CODE_INVALID_ARGUMENT;
    n2t_managed_info row = describe(r);
    row.name = q.name;
    if (row_size(row) + 8 > c->limit)
        return N2T_MGMT_CODE_LIMIT;
    char *name = strndup(q.name.data, q.name.len);
    if (!name)
        return N2T_MGMT_CODE_INTERNAL;
    n2t_session *other = managed_by_name(c->server, name);
    if (other && other != r->session) {
        free(name);
        return N2T_MGMT_CODE_CONFLICT;
    }
    n2t_session_launch m = r->app->launch;
    m.name = q.name;
    n2t_bytes recipe = save_recipe(m);
    if (!recipe.data) {
        free(name);
        return N2T_MGMT_CODE_LIMIT;
    }
    int rc = n2t_decode_session_launch(&m, recipe.data, recipe.len) == (int)recipe.len
                 ? result(c, q.request_id, row) : N2T_MGMT_CODE_INTERNAL;
    if (rc) {
        free((void *)recipe.data);
        free(name);
        return rc;
    }
    free((void *)r->app->recipe.data);
    r->auto_named = false;
    r->app->recipe = recipe;
    r->app->launch = m;
    free(r->session->name);
    r->session->name = name;
    if (!other)
        changed(r, N2T_SESSION_CHANGE_RENAMED, 0);
    return 0;
}

static bool next_arg(n2t_bytes *args, n2t_string *value)
{
    n2t_text_item arg;
    int n = n2t_decode_text_item(&arg, args->data, args->len);
    if (n <= 0)
        return false;
    args->data += n;
    args->len -= n;
    *value = arg.value;
    return true;
}

static bool term_directory(const n2t_session_launch *m, char dir[PATH_MAX], n2t_bytes *override)
{
    n2t_bytes args = m->argv;
    n2t_string arg, path = {0};
    bool literal = false;
    *override = (n2t_bytes){0};
    while (args.len) {
        const uint8_t *start = args.data;
        if (!next_arg(&args, &arg))
            return false;
        if (!literal && arg.len == 2 && !memcmp(arg.data, "--", 2)) {
            literal = true;
            if (!override->len)
                override->data = start;
            continue;
        }
        if (!literal && arg.len == 5 && !memcmp(arg.data, "--cwd", 5)) {
            if (!next_arg(&args, &arg))
                return false;
        } else if (!literal && arg.len >= 6 && !memcmp(arg.data, "--cwd=", 6)) {
            arg.data += 6;
            arg.len -= 6;
        } else if (!literal && arg.len > 1 && arg.data[0] == '-') {
            /* All other terminal options take one value. */
            if (!memchr(arg.data, '=', arg.len) && !next_arg(&args, &arg))
                return false;
            continue;
        }
        if (path.len || !arg.len)
            return false;
        path = arg;
        if (!literal)
            override->data = start;
        override->len = args.data - override->data;
    }
    if (!path.len)
        path = m->cwd;
    if (!path.len)
        return false;
    char buf[PATH_MAX];
    int n;
    if (path.data[0] == '/')
        n = snprintf(buf, sizeof buf, "%.*s", (int)path.len, path.data);
    else {
        const char *sep = m->cwd.len && m->cwd.data[m->cwd.len - 1] == '/' ? "" : "/";
        n = snprintf(buf, sizeof buf, "%.*s%s%.*s", (int)m->cwd.len, m->cwd.data, sep,
                     (int)path.len, path.data);
    }
    return n > 0 && n < (int)sizeof buf && realpath(buf, dir);
}

static n2t_string launch_base(n2t_session_launch m)
{
    if ((m.plugin_id.len == 2 && !memcmp(m.plugin_id.data, "wl", 2)) ||
        (m.plugin_id.len == 3 && !memcmp(m.plugin_id.data, "x11", 3))) {
        bool after_sep = false;
        n2t_string arg;
        while (m.argv.len && next_arg(&m.argv, &arg)) {
            if (!arg.len)
                continue;
            if (!after_sep && arg.data[0] == '-') {
                if (arg.len == 2 && !memcmp(arg.data, "--", 2))
                    after_sep = true;
                else if ((arg.len == 7 && !memcmp(arg.data, "--width", 7)) ||
                         (arg.len == 8 && !memcmp(arg.data, "--height", 8)) ||
                         (arg.len == 10 && !memcmp(arg.data, "--compress", 10)) ||
                         (arg.len == 16 && !memcmp(arg.data, "--background-fps", 16)))
                    next_arg(&m.argv, &arg);
                continue;
            }
            size_t start = arg.len;
            while (start && arg.data[start - 1] != '/')
                --start;
            if (start == arg.len)
                return arg;
            return (n2t_string){arg.data + start, arg.len - start};
        }
    }
    return m.plugin_id;
}

static bool focused_term_directory(client *c, char dir[PATH_MAX])
{
    client *v = output(c);
    if (!v || v->desktop->manager != c->id || !(c->caps & N2T_CAP_SESSION_VIEW))
        return false;
    layout *l = &v->desktop->current;
    view *leaf = eligible(v, l, l->focus);
    if (!leaf || !visible(c, leaf->room))
        return false;
    process *app = leaf->room->app;
    if (!app || app->launch.plugin_id.len != 4 || memcmp(app->launch.plugin_id.data, "term", 4))
        return false;
#ifdef __linux__
    /* The supervisor execs n2t-term, whose direct child starts the PTY session. */
    if (app->pid > 0) {
        char path[80];
        snprintf(path, sizeof path, "/proc/%ld/task/%ld/children", (long)app->pid, (long)app->pid);
        FILE *children = fopen(path, "re");
        if (children) {
            int pid;
            int count = fscanf(children, "%d", &pid);
            fclose(children);
            if (count == 1 && getsid(pid) == pid) {
                snprintf(path, sizeof path, "/proc/%d/cwd", pid);
                if (realpath(path, dir) && n2t_valid_text(text(dir)))
                    return true;
            }
        }
    }
#endif
    return app->term_dir && realpath(app->term_dir, dir);
}

static int launch(client *c, n2t_session_launch m, history *slot)
{
    n2t_server *s = c->server;
    n2t_grant *g = &c->auth->grant;
    if ((g->spectator_history && m.mode != N2T_VIEW_MODE_SPECTATOR) ||
        c->auth->readonly || !(c->caps & N2T_CAP_SESSION_LAUNCH) ||
        (m.persistent && !g->pin_on_launch) || (!m.mode && !g->detach) ||
        (m.mode == N2T_VIEW_MODE_WRITER && s->cfg.default_read_only))
        return N2T_MGMT_CODE_DENIED;
    if (!m.generation || !m.plugin_id.len || !m.cwd.len || m.cwd.data[0] != '/' ||
        !!m.cols != !!m.rows || (!m.mode && !m.persistent) || m.mode == N2T_VIEW_MODE_PREVIEW)
        return N2T_MGMT_CODE_INVALID_ARGUMENT;
    char label[1801];
    bool term = m.plugin_id.len == 4 && !memcmp(m.plugin_id.data, "term", 4);
    bool auto_named = term && !m.name.len;
    n2t_bytes args = m.argv;
    n2t_string first;
    /* Folder pickers use "--" to introduce a literal directory. */
    bool command = term && !g->folder_picker && args.len && next_arg(&args, &first) &&
                   first.len == 2 && !memcmp(first.data, "--", 2) && args.len;
    if (g->folder_picker && !(c->caps & N2T_CAP_SESSION_VIEW))
        return N2T_MGMT_CODE_DENIED;
    char wanted[PATH_MAX];
    /* Only the tabs manager has desktop history. Pickers supply their own cwd. */
    bool new_tab = auto_named && !slot && !m.argv.len && m.mode == N2T_VIEW_MODE_WRITER &&
                   g->desktop_view_id && g->history_id && !g->folder_picker;
    n2t_bytes override = {0};
    bool resolved = (new_tab && focused_term_directory(c, wanted)) ||
                    (term && !command && term_directory(&m, wanted, &override));
    uint64_t generation;
    uint32_t count;
    const n2t_catalog_item *items;
    int rc = s->supervisor.catalog(s->supervisor.context, false, m.plugin_id, &generation, &items,
                                   &count);
    if (rc)
        return rc;
    if (count && !items)
        return N2T_MGMT_CODE_INTERNAL;
    if (m.generation != generation)
        return N2T_MGMT_CODE_CATALOG_CHANGED;
    uint32_t selected = 0;
    int selection = N2T_MGMT_CODE_NOT_FOUND;
    for (uint32_t i = 0; i < count; ++i) {
        const n2t_catalog_item *item = items + i;
        if (item->plugin_id.len != m.plugin_id.len ||
            memcmp(item->plugin_id.data, m.plugin_id.data, m.plugin_id.len))
            continue;
        if (item->state == N2T_CATALOG_STATE_SELECTED) {
            if (!selection)
                return N2T_MGMT_CODE_CONFLICT;
            selected = i;
            selection = 0;
            continue;
        }
        if (item->state == N2T_CATALOG_STATE_CONFLICT)
            return N2T_MGMT_CODE_CONFLICT;
        if (selection)
            selection = N2T_MGMT_CODE_INCOMPATIBLE;
    }
    if (selection)
        return selection;
    bool reuse = !new_tab && !slot && !m.name.len && !m.argv.len &&
                 (c->caps & N2T_CAP_SESSION_VIEW) && s->supervisor.reuse &&
                 s->supervisor.reuse(s->supervisor.context, selected);
    if (g->folder_picker || reuse) {
        if (term && !resolved)
            return N2T_MGMT_CODE_INVALID_ARGUMENT;
        for (room *r = s->rooms; r; r = r->next) {
            if (!r->app || !visible(c, r) || r->app->reason || (!m.mode && !r->pinned) ||
                (r->expires && r->expires <= now_ms()))
                continue;
            n2t_session_launch *q = &r->app->launch;
            if (q->plugin_id.len != m.plugin_id.len ||
                memcmp(q->plugin_id.data, m.plugin_id.data, m.plugin_id.len))
                continue;
            if (term) {
                if (!r->app->term_dir || strcmp(r->app->term_dir, wanted))
                    continue;
            } else if (!reuse && (q->cwd.len != m.cwd.len ||
                                  memcmp(q->cwd.data, m.cwd.data, m.cwd.len) ||
                                  q->argv.len != m.argv.len ||
                                  (m.argv.len && memcmp(q->argv.data, m.argv.data, m.argv.len))))
                continue;
            return acquire(c, r, m.request_id, m.mode, NULL, text(NULL), true);
        }
    }
    if (g->folder_picker && term) {
        if (!m.name.len || m.name.len > 1800)
            return N2T_MGMT_CODE_INVALID_ARGUMENT;
        memcpy(label, m.name.data, m.name.len);
        label[m.name.len] = 0;
        if (!strcmp(label, "/") || !label[strspn(label, " ")])
            strcpy(label, "root");
        size_t base = strlen(label);
        for (unsigned n = 2; !label[strspn(label, "0123456789")] ||
                             managed_by_name(s, label); ++n)
            if ((size_t)snprintf(label + base, sizeof label - base, "-%u", n) >= sizeof label - base)
                return N2T_MGMT_CODE_INVALID_ARGUMENT;
        m.name = text(label);
        if (!label_ok(m.name))
            return N2T_MGMT_CODE_INVALID_ARGUMENT;
    } else if (auto_named || (g->control_only && !reuse && !m.name.len && !m.argv.len)) {
        /* Preserve CLI numbering when the destination declines favorite reuse. */
        unsigned n = 1;
        do {
            if ((size_t)snprintf(label, sizeof label, "%.*s-%u", (int)m.plugin_id.len,
                                 m.plugin_id.data, n++) >= sizeof label)
                return N2T_MGMT_CODE_INVALID_ARGUMENT;
        } while (managed_by_name(s, label));
        if (!label_ok(text(label)))
            return N2T_MGMT_CODE_INVALID_ARGUMENT;
        /* Keep terminal recipes unnamed so history relaunches also follow the foreground. */
        if (!auto_named)
            m.name = text(label);
    } else if (!m.name.len) {
        n2t_string base = launch_base(m);
        size_t out = 0;
        for (size_t i = 0; i < base.len && out < 32; ++i) {
            unsigned char b = (unsigned char)base.data[i];
            if (b > 32 && b != 127)
                label[out++] = (char)b;
        }
        label[out] = 0;
        while (out && !n2t_valid_text(text(label)))
            label[--out] = 0;
        if (out && label_ok(text(label))) {
            for (unsigned n = 2;
                 !label[strspn(label, "0123456789")] || managed_by_name(s, label);
                 ++n)
                snprintf(label + out, sizeof label - out, "-%u", n);
        } else {
            do
                snprintf(label, sizeof label, "session-%08x", randombytes_random());
            while (managed_by_name(s, label));
        }
        m.name = text(label);
    } else {
        if (!label_ok(m.name))
            return N2T_MGMT_CODE_INVALID_ARGUMENT;
        memcpy(label, m.name.data, m.name.len);
        label[m.name.len] = 0;
    }
    if (s->num_sessions >= s->cfg.max_sessions || s->num_clients >= s->cfg.max_clients)
        return N2T_MGMT_CODE_LIMIT;
    if (69ull + m.plugin_id.len + strlen(label) + (m.mode ? 24 : 0) +
            (slot ? text(slot->prefix).len : 0) >
        c->limit)
        return N2T_MGMT_CODE_LIMIT;
    process *app = calloc(1, sizeof *app);
    if (!app)
        return N2T_MGMT_CODE_INTERNAL;
    room *r;
    rc = new_room(c, label, app, &r);
    if (rc) {
        free(app);
        return rc == -EEXIST ? N2T_MGMT_CODE_CONFLICT : N2T_MGMT_CODE_INTERNAL;
    }
    app->command = command;
    r->auto_named = auto_named;
    r->pinned = m.persistent;
    app->stderr_fd = -1;
    uint8_t *argv = NULL;
    if (resolved) {
        app->term_dir = strdup(wanted);
        if (!app->term_dir) {
            destroy_room(&s->rooms);
            return N2T_MGMT_CODE_INTERNAL;
        }
        m.cwd = text(wanted);
        if (override.len) {
            size_t prefix = override.data - m.argv.data;
            m.argv.len -= override.len;
            if (prefix < m.argv.len) {
                argv = malloc(m.argv.len);
                if (!argv) {
                    destroy_room(&s->rooms);
                    return N2T_MGMT_CODE_INTERNAL;
                }
                memcpy(argv, m.argv.data, prefix);
                memcpy(argv + prefix, override.data + override.len, m.argv.len - prefix);
                m.argv.data = argv;
            }
        }
    }
    app->recipe = save_recipe(m);
    free(argv);
    if (!app->recipe.data) {
        destroy_room(&s->rooms);
        return N2T_MGMT_CODE_LIMIT;
    }
    n2t_decode_session_launch(&app->launch, app->recipe.data, app->recipe.len);
    n2t_transport *server = NULL, *child = NULL;
    if (n2t_transport_socketpair(&server, &child) ||
        n2t_server_add_client(s, server, N2T_CONN_RAW)) {
        n2t_transport_destroy(server);
        n2t_transport_destroy(child);
        destroy_room(&s->rooms);
        return N2T_MGMT_CODE_INTERNAL;
    }
    app->producer = s->clients;
    app->producer->producer = r;
    rc = s->supervisor.spawn(s->supervisor.context, &app->launch, r->session->session_id,
                             n2t_transport_get_fd(child), &app->pid, &app->stderr_fd);
    n2t_transport_destroy(child);
    if (rc || app->pid <= 0) {
        app->pid = 0;
        destroy_room(&s->rooms);
        return rc ? rc : N2T_MGMT_CODE_SPAWN_FAILED;
    }
    app->startup = now_ms() + 8000;
    app->requester = c->id;
    app->request = m.request_id;
    app->op = slot ? N2T_OP_SESSION_CONTINUE : N2T_OP_SESSION_LAUNCH;
    app->continuation = slot;
    if (slot)
        slot->pending = true;
    return 0;
}

/* shortcut: plugin stderr goes to user-private 0600 n2t.log, redact before automatic sharing. */
static void drain_stderr(process *app, bool reaped)
{
    char buf[4096];
    int left = sizeof buf;
    /* Descendants may keep writing after exit. Drain only the buffered tail. */
    if (reaped && app->stderr_fd >= 0)
        ioctl(app->stderr_fd, FIONREAD, &left);
    while (app->stderr_fd >= 0 && left > 0) {
        ssize_t n = read(app->stderr_fd, buf, (size_t)left < sizeof buf ? (size_t)left : sizeof buf);
        if (n < 0 && errno == EINTR)
            continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
            return;
        if (n <= 0) {
            close(app->stderr_fd);
            app->stderr_fd = -1;
            return;
        }
        left -= n;
        char label[64];
        snprintf(label, sizeof label, "plugin[%ld]", (long)app->pid);
        n2t_log_write_raw(label, buf, (size_t)n);
    }
}

static void reap_app(process *app, int flags)
{
    int status;
    pid_t pid;
    do {
        pid = waitpid(app->pid, &status, flags);
    } while (pid < 0 && errno == EINTR);
    bool gone = pid < 0 && errno == ECHILD;
    if (pid > 0 || gone)
        drain_stderr(app, true);
    if (pid > 0) {
        if (WIFEXITED(status))
            n2t_log_msg(WEXITSTATUS(status) ? N2T_LOG_WARN : N2T_LOG_INFO,
                        "child=%ld exit=%d", (long)pid, WEXITSTATUS(status));
        else if (WIFSIGNALED(status))
            n2t_log_msg(N2T_LOG_WARN, "child=%ld signal=%d", (long)pid, WTERMSIG(status));
    }
    if (pid > 0 || gone)
        app->pid = 0;
}

static void free_management(room *r)
{
    while (r->leases)
        drop_lease(r, &r->leases);
    process *app = r->app;
    if (!app)
        return;
    if (app->producer) {
        app->producer->dead = true;
        app->producer->producer = NULL;
    }
    if (app->pid > 0) {
        kill(app->pid, SIGKILL);
        reap_app(app, 0);
    }
    if (app->continuation)
        app->continuation->pending = false;
    if (app->stderr_fd >= 0)
        close(app->stderr_fd);
    free((void *)app->recipe.data);
    free(app->term_dir);
    free(app);
}

static void expire_leases(n2t_server *s, int64_t now)
{
    s->next_lease = 0;
    for (room *r = s->rooms; r; r = r->next) {
        if (r->app && r->app->reason)
            continue;
        for (lease **it = &r->leases; *it;) {
            if ((*it)->deadline && (*it)->deadline <= now) {
                lose(r, it);
                continue;
            }
            track_deadline(s, *it);
            it = &(*it)->next;
        }
    }
}

static int service_management(n2t_server *s, int timeout, bool after_poll)
{
    int64_t now = now_ms();
    expire_leases(s, now);
    int64_t next = INT64_MAX;
    room **link = &s->rooms;
    while (*link) {
        room *r = *link;
        process *app = r->app;
        if (!app) {
            link = &r->next;
            continue;
        }
        if (!app->reason && r->expires && r->expires <= now)
            stop_process(r, N2T_END_REASON_TIMEOUT, NULL, 0);
        bool lost = !app->producer || app->producer->dead || app->producer->closing;
        bool publishing = !app->published && app->committed && now >= app->committed + 80;
        if (now >= app->check_at || (!app->reason && (lost || publishing))) {
            reap_app(app, WNOHANG);
            app->check_at = now + (app->reason ? 10 : 250);
        }
        if (after_poll && app->pid)
            drain_stderr(app, false);
        client *c = lookup(s, app->requester);
        if (!app->published && !app->reason) {
            int error = 0;
            if (!app->pid || lost)
                error = N2T_MGMT_CODE_EARLY_EXIT;
            else if (!c || c->auth->readonly)
                error = N2T_MGMT_CODE_DENIED;
            else if ((!app->committed && now >= app->startup) || app->committed > app->startup)
                error = N2T_MGMT_CODE_START_TIMEOUT;
            else if (publishing) {
                history *h = app->continuation;
                error =
                    acquire(c, r, app->request, app->launch.mode, NULL, text(h ? h->prefix : NULL), false);
                if (!error) {
                    if (h) {
                        h->pending = false;
                        app->continuation = NULL;
                    }
                    app->published = true;
                    app->requester = 0;
                    changed(r, N2T_SESSION_CHANGE_CREATED, 0);
                    if (app->command && app->has_status)
                        SEND(app->producer, TERM_EXIT, r->session->root_surface_id, term_exit,
                             &app->status);
                }
            }
            if (error) {
                app->startup_error = error;
                stop_process(r, N2T_END_REASON_APP_EXIT, c, app->request);
            }
        }
        if (!app->reason && (!app->pid || !app->producer))
            stop_process(r, N2T_END_REASON_APP_EXIT, NULL, 0);
        if (app->pid && app->reason && now >= app->kill_at) {
            if (kill(app->pid, SIGKILL) && errno != ESRCH && c) {
                uint16_t op = app->reason == N2T_END_REASON_STOPPED  ? N2T_OP_SESSION_STOP
                              : app->reason == N2T_END_REASON_CLOSED ? N2T_OP_SESSION_RELEASE
                                                                     : app->op;
                failure(c, app->request, op, N2T_MGMT_CODE_INTERNAL);
                app->requester = 0;
            }
            app->kill_at = now + 1000;
        }
        if (!app->pid) {
            if (app->startup_error && c)
                failure(c, app->request, app->op, app->startup_error);
            if (app->published) {
                if (app->reason == N2T_END_REASON_CLOSED && c)
                    SEND(c, SESSION_RELEASED, 0, session_released, &app->released);
                if (app->reason == N2T_END_REASON_STOPPED && c) {
                    int rc = result(c, app->request, describe(r));
                    if (rc)
                        failure(c, app->request, N2T_OP_SESSION_STOP, rc);
                }
                changed(r,
                        app->reason == N2T_END_REASON_TIMEOUT ? N2T_SESSION_CHANGE_EXPIRED
                                                              : N2T_SESSION_CHANGE_EXITED,
                        app->reason);
            }
            while (r->surfaces)
                destroy_surface(r, r->surfaces->surface);
            destroy_room(link);
        } else {
            /* Producer EOF wakes poll. Also reap children whose fd outlives them. */
            int64_t check = app->check_at;
            if (!app->published && !app->reason) {
                int64_t ready = app->committed ? app->committed + 80 : app->startup;
                if (ready < check)
                    check = ready;
            }
            if (!app->reason && r->expires && r->expires < check)
                check = r->expires;
            if (check < next)
                next = check;
            link = &r->next;
        }
    }
    if (s->next_lease && s->next_lease < next)
        next = s->next_lease;
    int64_t left = next - now_ms();
    if (left < INT32_MAX && (timeout < 0 || left < timeout))
        return left > 0 ? (int)left : 0;
    return timeout;
}

static int execute_request(client *c, uint16_t op, n2t_request *q)
{
    if ((q->caps & c->caps) != q->caps)
        return N2T_MGMT_CODE_UNSUPPORTED;
    admission *a = c->auth;
    if (!a || a->revoked || ((q->caps & N2T_CAP_SESSION_HISTORY) && !a->slot) ||
        (a->readonly &&
         (q->caps & (N2T_CAP_SESSION_LAUNCH | N2T_CAP_SESSION_MANAGE | N2T_CAP_CATALOG))))
        return N2T_MGMT_CODE_DENIED;
    n2t_management_request *m = &q->body;
    history *h = a->slot;
    switch (op) {
    case N2T_OP_CATALOG_LIST:
        return catalog(c, m->catalog_list, false);
    case N2T_OP_CATALOG_REFRESH:
        return catalog(c, (n2t_catalog_list){.request_id = q->id}, true);
    case N2T_OP_SESSION_LIST_MANAGED:
        return snapshot(c, q->id, -1);
    case N2T_OP_SESSION_WATCH:
        return snapshot(c, q->id, m->session_watch.enable);
    case N2T_OP_SESSION_LAUNCH:
        return launch(c, m->session_launch, NULL);
    case N2T_OP_SESSION_HISTORY_GET:
    case N2T_OP_SESSION_CONTINUE: {
        if (h->pending)
            return N2T_MGMT_CODE_BUSY;
        if ((a->readonly && h->mode == N2T_VIEW_MODE_WRITER) ||
            (a->grant.session_id && h->session && a->grant.session_id != h->session))
            return N2T_MGMT_CODE_DENIED;
        n2t_bytes uuid = {h->uuid, h->session ? 16 : 0};
        if (op == N2T_OP_SESSION_HISTORY_GET) {
            n2t_session_history_reply reply = {q->id,
                                               h->revision,
                                               h->recipe.len ? N2T_HISTORY_KIND_RELAUNCH
                                               : h->session  ? N2T_HISTORY_KIND_LIVE
                                                             : N2T_HISTORY_KIND_EMPTY,
                                               h->session,
                                               uuid,
                                               h->mode,
                                               text(h->prefix)};
            size_t size = 28 + uuid.len + reply.prefix.len;
            if (size > c->limit)
                return N2T_MGMT_CODE_LIMIT;
            SEND_VAR(c, SESSION_HISTORY_REPLY, 0, session_history_reply, &reply, size);
            return 0;
        }
        n2t_session_continue k = m->session_continue;
        if (k.revision != h->revision || k.launch_id.len != uuid.len ||
            (uuid.len && memcmp(k.launch_id.data, uuid.data, 16)))
            return N2T_MGMT_CODE_HISTORY_CHANGED;
        if (!h->session)
            return N2T_MGMT_CODE_NO_HISTORY;
        if (h->recipe.len) {
            if (!k.allow_relaunch)
                return N2T_MGMT_CODE_NOT_RUNNING;
            n2t_session_launch recipe;
            if (n2t_decode_session_launch(&recipe, h->recipe.data, h->recipe.len) !=
                (int)h->recipe.len)
                return N2T_MGMT_CODE_INTERNAL;
            recipe.request_id = q->id;
            recipe.persistent = 0;
            recipe.mode = N2T_VIEW_MODE_WRITER;
            return launch(c, recipe, h);
        }
        q->session = h->session;
        q->launch = uuid;
        break;
    }
    }
    room *r = c->server->rooms;
    while (r && r->session->session_id != q->session)
        r = r->next;
    if (!r || !visible(c, r))
        return op == N2T_OP_SESSION_CONTINUE ? N2T_MGMT_CODE_NOT_RUNNING : N2T_MGMT_CODE_NOT_FOUND;
    if (memcmp(q->launch.data, r->uuid, 16))
        return N2T_MGMT_CODE_STALE_LAUNCH;
    if (r->app && (r->app->reason || (r->expires && r->expires <= now_ms())))
        return N2T_MGMT_CODE_BUSY;
    switch (op) {
    case N2T_OP_SESSION_CAPTURE: {
        client *owner = r->app ? r->app->producer : NULL;
        if (!owner || !(owner->caps & N2T_CAP_TERM_AUTOMATION))
            return N2T_MGMT_CODE_UNSUPPORTED;
        if (owner->dead || owner->closing || r->app->has_status || !r->session->root_surface_id)
            return N2T_MGMT_CODE_NOT_FOUND;
        if (c->capture_request || outbox(owner)->len >= HIGH_WATER)
            return N2T_MGMT_CODE_BUSY;
        c->capture_session = q->session;
        c->capture_request = q->id;
        n2t_term_capture_request capture = {c->id, q->id, m->session_capture.lines,
                                            m->session_capture.scrollback};
        SEND(owner, TERM_CAPTURE_REQUEST, r->session->root_surface_id, term_capture_request, &capture);
        return 0;
    }
    case N2T_OP_SESSION_CONTINUE:
        return acquire(c, r, q->id, h->mode, NULL, text(h->prefix), false);
    case N2T_OP_SESSION_ATTACH_MANAGED:
        if (!m->session_attach_managed.mode)
            return N2T_MGMT_CODE_INVALID_ARGUMENT;
        return acquire(c, r, q->id, m->session_attach_managed.mode, NULL, text(NULL), false);
    case N2T_OP_SESSION_RENEW:
    case N2T_OP_SESSION_RELEASE: {
        client *bound = (c->caps & N2T_CAP_DESKTOP_LAYOUT) ? output(c) : c;
        if (!bound) return N2T_MGMT_CODE_DENIED;
        uint64_t view_id = bound->auth->grant.view_id;
        lease **it = find_lease(r, view_id);
        n2t_bytes token =
            op == N2T_OP_SESSION_RENEW ? m->session_renew.lease : m->session_release.lease;
        while (*it && ((*it)->view_id != view_id || sodium_memcmp((*it)->token, token.data, 24)))
            it = &(*it)->next;
        lease *l = *it;
        if (!l || l->desktop != !!bound->desktop || (!l->deadline && l->client_id != bound->id) ||
            (l->deadline && now_ms() >= l->deadline))
            return N2T_MGMT_CODE_LEASE_GONE;
        if (op == N2T_OP_SESSION_RELEASE)
            return release_view(c, r, it, m->session_release);
        return acquire(c, r, q->id, m->session_renew.mode, l, text(NULL), false);
    }
    }
    if (!r->app)
        return N2T_MGMT_CODE_UNSUPPORTED;
    if (op == N2T_OP_SESSION_RENAME)
        return rename_room(c, r, m->session_rename);
    if (row_size(describe(r)) + 8 > c->limit)
        return N2T_MGMT_CODE_LIMIT;
    if (op == N2T_OP_SESSION_STOP) {
        if (!a->grant.stop)
            return N2T_MGMT_CODE_DENIED;
        stop_process(r, N2T_END_REASON_STOPPED, c, q->id);
        return 0;
    }
    if (op != N2T_OP_SESSION_SET_PERSIST || !a->grant.persist)
        return N2T_MGMT_CODE_DENIED;
    uint16_t action = m->session_set_persist.action;
    bool pin = action == N2T_PERSIST_ACTION_TOGGLE ? !r->pinned : action == N2T_PERSIST_ACTION_PIN;
    bool update = r->pinned != pin;
    room proposed = *r;
    proposed.pinned = pin;
    if (pin)
        proposed.expires = 0;
    else if (update)
        grace(&proposed, now_ms());
    int rc = result(c, q->id, describe(&proposed));
    if (rc)
        return rc;
    r->pinned = pin;
    r->expires = proposed.expires;
    if (update)
        changed(r, N2T_SESSION_CHANGE_PINNED, 0);
    return 0;
}

static int management(client *c, uint16_t op, const uint8_t *p, size_t len)
{
    n2t_request q;
    if (decode_request(&q, op, p, len) || q.id <= c->last_request)
        return -EPROTO;
    c->last_request = q.id;
    int rc = execute_request(c, op, &q);
    if (rc)
        failure(c, q.id, op, rc);
    return 0;
}

/* Desktop leases belong to the output, independently of manager lifetime. */
static bool granted(client *v, room *r, uint16_t mode)
{
    if (v->auth->revoked)
        return false;
    if (mode == N2T_VIEW_MODE_WRITER &&
        (r->session->default_read_only || (v->auth->readonly && !r->private_id)))
        return false;
    if (r->private_id)
        return r->private_id == v->desktop->id;
    if (!visible(v, r) || (r->app && r->app->reason) || (r->expires && r->expires <= now_ms()))
        return false;
    for (lease *l = r->leases; l; l = l->next)
        if (l->client_id == v->id && (!mode || mode == l->mode) &&
            (!l->deadline || l->deadline > now_ms()) &&
            (mode != N2T_VIEW_MODE_WRITER || l->confirmed))
            return true;
    return false;
}

static bool source_room(client *v, room *r) { return granted(v, r, 0); }

static room *room_by_id(client *v, uint32_t id)
{
    for (room *r = v->server->rooms; r; r = r->next)
        if (r->session->session_id == id)
            return r;
    return NULL;
}

static uint16_t stream_mode(client *v, view *slot)
{
    if (!v->desktop)
        return slot->attachment == &slot->credit ? N2T_VIEW_MODE_PREVIEW :
               slot->attachment->read_only ? N2T_VIEW_MODE_SPECTATOR : N2T_VIEW_MODE_WRITER;
    layout *l = &v->desktop->current;
    uint32_t root = tree_root(slot->surface)->surface_id;
    uint16_t mode = N2T_VIEW_MODE_NONE;
    for (unsigned i = 0; i < l->layers; i++) {
        n2t_desktop_placement *p = &l->stack[i];
        if (p->surface_id == root && granted(v, slot->room, p->mode)) {
            mode = p->mode;
            if (mode != N2T_VIEW_MODE_PREVIEW)
                break;
        }
    }
    return mode;
}

static bool layer(client *v, room *r, n2t_surface *f, n2t_desktop_placement *p,
                  n2t_desktop_layer *out)
{
    n2t_desktop_output_size size = v->desktop->size;
    return n2t_scene_layer(f, p, r->session->resize_policy == N2T_RESIZE_POLICY_FIXED_SCALED,
                           size.width, size.height, out);
}

static bool projects(client *v, view *s, n2t_surface *root, n2t_desktop_placement *p)
{
    n2t_desktop_layer bounds;
    n2t_scene_rect area = {0, 0, s->surface->width, s->surface->height};
    return layer(v, s->room, root, p, &bounds) &&
           n2t_scene_project(s->surface, &bounds, area, &area);
}

static bool stream_visible(client *v, view *s)
{
    if (!v->desktop)
        return true;
    n2t_surface *root = tree_root(s->surface);
    layout *l = &v->desktop->current;
    for (unsigned i = 0; i < l->layers; ++i) {
        n2t_desktop_placement *p = &l->stack[i];
        if (p->surface_id == root->surface_id && p->mode && granted(v, s->room, p->mode) &&
            projects(v, s, root, p))
            return true;
    }
    return false;
}

static bool same(target a, target b)
{
    return a.placement == b.placement && a.surface == b.surface && a.generation == b.generation;
}

static view *by_target(client *v, target t)
{
    for (view *s = v->views; s; s = s->next)
        if (s->surface->surface_id == t.surface && s->surface->generation == t.generation)
            return s;
    return NULL;
}

static view *eligible(client *v, layout *l, target t)
{
    view *s = by_target(v, t);
    if (!s || !granted(v, s->room, N2T_VIEW_MODE_WRITER))
        return NULL;
    n2t_surface *root = tree_root(s->surface);
    for (unsigned i = l->count; i; i--) {
        n2t_desktop_placement *p = &l->stack[i - 1];
        if (p->id == t.placement && p->surface_id == root->surface_id &&
            p->mode == N2T_VIEW_MODE_WRITER && projects(v, s, root, p) &&
            n2t_sharing_can_send_input(&s->room->sharing, root->surface_id, v->id) &&
            n2t_sharing_can_send_input(&s->room->sharing, t.surface, v->id))
            return s;
        if (p->modal)
            break;
    }
    return NULL;
}

static client *input_owner(client *v, view *s, uint16_t kind)
{
    client *owner = lookup(v->server, s->surface->owner_client_id);
    input_source(v, owner, s->surface->surface_id, kind);
    return owner;
}

static void pointer_to(client *v, view *s, n2t_pointer_event m)
{
    uint32_t id = s->surface->surface_id;
    bool visible = m.action != N2T_POINTER_ACTION_LEAVE;
    n2t_sharing_update_presence(&s->room->sharing, id, v->id, m.x, m.y, cursor_color(v->id), visible);
    client *owner = input_owner(v, s, N2T_OP_POINTER_EVENT);
    forward_pointer(owner, shared_pointer(owner, s->room, s->surface), id, v->id, m);
}

static void leave(client *v, bool cancel)
{
    n2t_desktop *d = v->desktop;
    d->pending_stops = 0;
    d->pinch = (target){0};
    view *s = by_target(v, d->hover);
    if (!s)
        return;
    uint32_t id = d->hover.surface;
    client *owner = lookup(v->server, s->surface->owner_client_id);
    if (cancel && owner && (owner->caps & N2T_CAP_INPUT_CONTEXT)) {
        if (!same(d->hover, d->current.focus))
            input_owner(v, s, 0);
        n2t_sharing_update_presence(&s->room->sharing, id, v->id, 0, 0, 0, 0);
        if (owner->caps & N2T_CAP_POINTER_SOURCE)
            SEND(owner, CURSOR_PRESENCE, id, cursor_presence,
                 &(n2t_cursor_presence){.client_id = v->id});
    } else if (granted(v, s->room, N2T_VIEW_MODE_WRITER)) {
        n2t_pointer_event m = {.x = d->x, .y = d->y, .action = N2T_POINTER_ACTION_RELEASE};
        for (unsigned i = 0; i < 32; i++)
            if (d->buttons & (1u << i)) {
                m.button = i + 1;
                pointer_to(v, s, m);
            }
        m.action = N2T_POINTER_ACTION_LEAVE;
        m.button = 0;
        pointer_to(v, s, m);
    }
    d->hover = (target){0};
}

static void cancel_desktop(client *v, bool clear_focus)
{
    n2t_desktop *d = v->desktop;
    view *s = by_target(v, d->current.focus);
    if (s && d->focused) {
        client *owner = input_owner(v, s, 0);
        if (owner && !(owner->caps & N2T_CAP_INPUT_CONTEXT) &&
            granted(v, s->room, N2T_VIEW_MODE_WRITER)) {
            for (unsigned i = 0; i < d->key_count; i++) {
                n2t_key_event m = {d->keys[i], 0, N2T_KEY_ACTION_RELEASE};
                SEND_WITH(send_input, owner, KEY_EVENT, d->current.focus.surface, key_event, &m);
            }
        }
        if (clear_focus)
            n2t_sharing_set_focus(&s->room->sharing, d->current.focus.surface, v->id, 0);
    }
    leave(v, true);
    d->key_count = d->buttons = 0;
    d->capture = d->hover = (target){0};
    d->capture_epoch = 0;
    if (clear_focus)
        d->focus_order = 0;
    if (!++d->epoch)
        v->dead = true;
}

static void desktop_event(client *v)
{
    n2t_desktop *d = v->desktop;
    client *manager = lookup(v->server, d->manager);
    if (!manager)
        return;
    manager->desktop_pending = outbox(manager)->len >= HIGH_WATER;
    if (manager->desktop_pending)
        return;
    uint8_t stack[MAX_STACK * 77], sources[MAX_NODES * 40];
    size_t a = 0, b = 0;
    for (unsigned i = 0; i < d->current.count; i++) {
        int n = n2t_encode_desktop_placement(stack + a, sizeof stack - a, &d->current.stack[i]);
        if (n < 0) {
            v->dead = true;
            return;
        }
        a += n;
    }
    for (room *r = v->server->rooms; r; r = r->next) {
        if (!source_room(v, r))
            continue;
        for (owned *o = r->surfaces; o; o = o->next) {
            if (o->surface->parent)
                continue;
            n2t_surface *nodes[MAX_NODES];
            size_t count = n2t_scene_collect_visible(o->surface, nodes, MAX_NODES);
            if (count > MAX_NODES) {
                v->dead = true;
                return;
            }
            for (size_t i = 0; i < count; i++) {
                n2t_surface *f = nodes[i];
                n2t_desktop_source src = {f->session_id,
                                          {r->uuid, 16},
                                          f->surface_id,
                                          f->generation,
                                          f->parent ? f->parent->surface_id : 0};
                int n = n2t_encode_desktop_source(sources + b, sizeof sources - b, &src);
                if (n < 0) {
                    v->dead = true;
                    return;
                }
                b += n;
            }
        }
    }
    target t = d->current.focus;
    n2t_desktop_event m = {
        d->id,         d->revision,  d->epoch,          d->size.width,       d->size.height,
        d->size.scale, d->focused,   v->auth->readonly, d->current.on_press, t.placement,
        t.surface,     t.generation, {stack, a},        {sources, b}};
    SEND_VAR(manager, DESKTOP_EVENT, 0, desktop_event, &m, 64 + a + b);
}

static void desktop_scene(client *v)
{
    if (!v->desktop->size.width)
        return;
    v->desktop_pending = outbox(v)->len >= HIGH_WATER;
    if (!v->desktop_pending)
        send_desktop_scene(v);
}

static void send_desktop_scene(client *v)
{
    n2t_desktop *d = v->desktop;
    v->desktop_pending = false;
    uint8_t layers[MAX_STACK * 40], nodes[MAX_NODES * 44];
    size_t a = 0, b = 0;
    for (view *s = v->views; s; s = s->next)
        s->wanted = false;
    for (unsigned i = 0; i < d->current.layers; i++) {
        n2t_desktop_placement *p = &d->current.stack[i];
        room *r = room_by_id(v, p->session_id);
        if (!r || !granted(v, r, p->mode))
            continue;
        n2t_surface *root = n2t_session_find_surface(r->session, p->surface_id);
        n2t_desktop_layer l;
        if (!root || !layer(v, r, root, p, &l))
            continue;
        view *slot = find_view(v, root);
        if (!slot) {
            v->dead = true;
            return;
        }
        l.root_stream_id = slot->stream;
        int n = n2t_encode_desktop_layer(layers + a, sizeof layers - a, &l);
        if (n < 0) {
            v->dead = true;
            return;
        }
        a += n;
        if (slot->wanted)
            continue;
        n2t_surface *tree[MAX_NODES];
        size_t count = n2t_scene_collect_visible(root, tree, MAX_NODES);
        if (count > MAX_NODES) {
            v->dead = true;
            return;
        }
        for (size_t j = 0; j < count; j++) {
            n2t_surface *f = tree[j];
            view *s = find_view(v, f);
            if (!s) {
                v->dead = true;
                return;
            }
            s->wanted = true;
            n2t_compose_embed e = f->placement;
            if (!j)
                e = (n2t_compose_embed){.w = f->width, .h = f->height};
            n2t_desktop_node node = {
                s->stream, f->generation, j ? find_view(v, f->parent)->stream : 0,
                e.x,       e.y,           e.w,
                e.h,       f->width,      f->height,
                f->scale};
            n = n2t_encode_desktop_node(nodes + b, sizeof nodes - b, &node);
            if (n < 0) {
                v->dead = true;
                return;
            }
            b += n;
        }
    }
    n2t_desktop_scene scene = {d->revision,   d->epoch,    d->size.width, d->size.height,
                               d->size.scale, {layers, a}, {nodes, b}};
    SEND_VAR(v, DESKTOP_SCENE, 0, desktop_scene, &scene, 36 + a + b);
    for (view *s = v->views; s; s = s->next)
        if (s->fresh) {
            s->fresh = false;
            deliver(v, s, SNAPSHOT, NULL);
        }
}

static bool extent(uint32_t w, uint32_t h) { return w && h && (uint64_t)w * h <= MAX_PIXELS; }

static int validate_placement(client *v, layout *l, unsigned i, bool forced)
{
    n2t_desktop_placement *p = &l->stack[i];
    if (!p->id || p->launch_id.len != 16 || !extent(p->dst_w, p->dst_h) ||
        (p->mode == N2T_VIEW_MODE_WRITER && !resize_dimensions_ok(p->dst_w, p->dst_h)) ||
        !extent(p->clip_w, p->clip_h) || p->fit > 1 || p->modal > 1 || p->overlay > 1 || !p->mode ||
        p->mode > N2T_VIEW_MODE_PREVIEW || (i && l->stack[i - 1].overlay && !p->overlay))
        return N2T_MGMT_CODE_INVALID_ARGUMENT;
    room *r = room_by_id(v, p->session_id);
    if (!r || (!visible(v, r) && r->private_id != v->desktop->id))
        return N2T_MGMT_CODE_NOT_FOUND;
    if (memcmp(r->uuid, p->launch_id.data, 16))
        return N2T_MGMT_CODE_STALE_LAUNCH;
    if (!source_room(v, r))
        return N2T_MGMT_CODE_LEASE_GONE;
    if (!granted(v, r, p->mode) ||
        (p->modal &&
         (!p->overlay || !r->private_id || p->mode != N2T_VIEW_MODE_WRITER || i + 1 != l->count)))
        return N2T_MGMT_CODE_DENIED;
    n2t_surface *f = n2t_session_find_surface(r->session, p->surface_id);
    if (!f || f->parent || f->generation != p->generation)
        return N2T_MGMT_CODE_NOT_FOUND;
    for (unsigned j = 0; j < i; j++) {
        n2t_desktop_placement *q = &l->stack[j];
        if (q->id == p->id || (p->surface_id == q->surface_id && p->mode != N2T_VIEW_MODE_PREVIEW &&
                               q->mode != N2T_VIEW_MODE_PREVIEW))
            return N2T_MGMT_CODE_INVALID_ARGUMENT;
    }
    if (!forced && !layer(v, r, f, p, &(n2t_desktop_layer){0}))
        return N2T_MGMT_CODE_INVALID_ARGUMENT;
    p->launch_id.data = r->uuid;
    return 0;
}

static int reserve_node(client *v, room *r, n2t_surface *f, bool writer)
{
    view *s = find_view(v, f);
    if (!s) {
        s = calloc(1, sizeof *s);
        if (!s)
            return N2T_MGMT_CODE_INTERNAL;
        s->room = r;
        s->surface = f;
        s->credit.max_in_flight = 1;
        s->attachment = &s->credit;
        s->next = v->views;
        v->views = s;
    }
    s->wanted = true;
    if (!writer || s->vote)
        return 0;
    s->vote = true;
    if (s->writer)
        return 0;
    if (!n2t_session_attachment(r->session, v->id, 0)) {
        if (n2t_session_attach_client(r->session, v->id, N2T_CLIENT_ROLE_VIEWER, false) ||
            n2t_sharing_set_client(&r->sharing, v->id, N2T_CLIENT_ROLE_VIEWER, 0, !v->auth->readonly))
            return N2T_MGMT_CODE_INTERNAL;
    }
    if (n2t_session_attach_surface(r->session, v->id, f->surface_id))
        return N2T_MGMT_CODE_INTERNAL;
    s->reserved = true;
    if (n2t_sharing_attach(&r->sharing, f->surface_id, v->id))
        return N2T_MGMT_CODE_INTERNAL;
    return 0;
}

static void update_desktop_visibility(client *v)
{
    for (view *s = v->views; s; s = s->next)
        update_visibility(s->room, s->surface);
}

static void finish_nodes(client *v, bool commit)
{
    view **it = &v->views;
    while (*it) {
        view *s = *it;
        room *r = s->room;
        uint32_t id = s->surface->surface_id;
        if (commit ? (s->writer && !s->vote) : s->reserved) {
            n2t_sharing_detach(&r->sharing, id, v->id);
            n2t_session_detach_client(r->session, v->id, id);
        }
        if (commit && s->wanted && !s->stream)
            new_stream(v, s);
        if (commit)
            s->writer = s->vote;
        s->reserved = false;
        n2t_surface *surface = s->surface;
        if (commit ? !s->wanted : !s->stream) {
            *it = s->next;
            reset_delivery(v, s);
            free(s);
            if (commit)
                update_visibility(r, surface);
        } else
            it = &s->next;
    }
    for (room *r = v->server->rooms; r; r = r->next) {
        if (!n2t_session_attachment(r->session, v->id, 0))
            continue;
        view *s = v->views;
        while (s && (s->room != r || !s->writer))
            s = s->next;
        if (!s) {
            n2t_session_detach_client(r->session, v->id, 0);
            n2t_sharing_remove_client(&r->sharing, v->id);
        }
    }
}

static void remove_at(layout *l, unsigned i)
{
    --l->count;
    memmove(l->stack + i, l->stack + i + 1, (l->count - i) * sizeof *l->stack);
}

static void initial_return(client *v)
{
    n2t_desktop *d = v->desktop;
    int64_t until = d->return_until;
    d->return_until = 0;
    client *manager = lookup(v->server, d->manager);
    target t = d->current.focus;
    if (d->epoch != 2 || !d->focused || v->dead || v->closing || d->overlay_session ||
        !manager || manager->auth->revoked || manager->auth->grant.view_id != d->bootstrap_manager ||
        t.generation != d->bootstrap_generation || now_ms() >= until)
        return;
    view *s = eligible(v, &d->current, t);
    if (!s)
        return;
    /* Balance the tap here even if the native release crosses the epoch change. */
    n2t_key_event key = {HID_RETURN, 0, N2T_KEY_ACTION_PRESS};
    for (int i = 0; i < 2; i++) {
        client *owner = input_owner(v, s, N2T_OP_KEY_EVENT);
        if (!owner)
            return;
        SEND_WITH(send_input, owner, KEY_EVENT, t.surface, key_event, &key);
        key.action = N2T_KEY_ACTION_RELEASE;
    }
}

static bool is_overlay(const layout *l, uint32_t placement)
{
    for (unsigned i = 0; i < l->count; i++)
        if (l->stack[i].id == placement)
            return l->stack[i].overlay && !l->stack[i].modal;
    return false;
}

/* Reserve all streams and memberships before touching focus or viewport votes. */
static int install(client *v, layout *next, uint16_t op, uint32_t request)
{
    n2t_desktop *d = v->desktop;
    bool forced = !op;
    int rc = 0;
    for (unsigned i = 0; i < next->count;) {
        rc = validate_placement(v, next, i, forced);
        if (rc && !forced)
            return rc;
        if (rc)
            remove_at(next, i);
        else
            i++;
    }
    next->layers = next->count;
    if (d->overlay_session && next->count < MAX_STACK && d->size.width) {
        room *r = room_by_id(v, d->overlay_session);
        n2t_surface *f = r && r->private_id == d->id
                             ? n2t_session_find_surface(r->session, r->session->root_surface_id)
                             : NULL;
        if (f)
            next->stack[next->layers++] = (n2t_desktop_placement){
                .id = UINT32_MAX, .session_id = d->overlay_session, .launch_id = {r->uuid, 16},
                .surface_id = f->surface_id, .generation = f->generation,
                .dst_w = d->size.width, .dst_h = d->size.height,
                .clip_w = d->size.width, .clip_h = d->size.height,
                .mode = N2T_VIEW_MODE_WRITER, .overlay = 1};
    }
    for (view *s = v->views; s; s = s->next)
        s->wanted = s->vote = false;
    for (unsigned i = 0; i < next->layers; i++) {
        n2t_desktop_placement *p = &next->stack[i];
        room *r = room_by_id(v, p->session_id);
        n2t_surface *f = n2t_session_find_surface(r->session, p->surface_id);
        if (!layer(v, r, f, p, &(n2t_desktop_layer){0}))
            continue;
        n2t_surface *tree[MAX_NODES];
        size_t count = n2t_scene_collect_visible(f, tree, MAX_NODES);
        if (count > MAX_NODES) {
            rc = N2T_MGMT_CODE_LIMIT;
            goto rollback;
        }
        for (size_t j = 0; j < count; j++) {
            rc = reserve_node(v, r, tree[j], p->mode == N2T_VIEW_MODE_WRITER);
            if (rc)
                goto rollback;
        }
    }
    if (!forced)
        for (view *s = v->views; s; s = s->next)
            if (s->wanted && s->surface->committed.draw_payload &&
                !translate_draw(v, s, &s->surface->committed, NULL)) {
                rc = N2T_MGMT_CODE_DENIED;
                goto rollback;
            }
    if (!same(next->focus, (target){0}) && !eligible(v, next, next->focus)) {
        if (!forced && op != N2T_OP_DESKTOP_PLACE) {
            rc = N2T_MGMT_CODE_DENIED;
            goto rollback;
        }
        next->focus = (target){0};
    }
    if (!forced && next->count && next->stack[next->count - 1].modal && !next->focus.placement) {
        rc = N2T_MGMT_CODE_DENIED;
        goto rollback;
    }
    bool focus_changed = !same(next->focus, d->current.focus);
    if (focus_changed || (d->capture.surface && !eligible(v, next, d->capture)))
        cancel_desktop(v, focus_changed);
    else if (d->capture.surface && d->capture.placement != next->focus.placement &&
             !is_overlay(next, d->capture.placement)) {
        leave(v, true);
        d->buttons = 0;
        d->capture = (target){0};
        d->capture_epoch = 0;
    }
    /* Uncaptured gesture endings from the previous revision will be discarded. */
    else if ((!d->buttons && (d->pending_stops || d->pinch.surface)) ||
             (d->hover.surface && (!eligible(v, next, d->hover) ||
              (d->hover.placement != next->focus.placement && !is_overlay(next, d->hover.placement)))))
        leave(v, false);
    layout previous = d->current;
    d->current = *next;
    /* Scene layers omit the mode. Reusing an ID must not reauthorize an older placement. */
    for (unsigned i = 0; i < next->layers; ++i) {
        n2t_desktop_placement *p = &next->stack[i];
        d->current.since[i] = d->revision + 1;
        for (unsigned j = 0; j < previous.layers; ++j) {
            n2t_desktop_placement *q = &previous.stack[j];
            if (p->id == q->id && p->generation == q->generation && p->mode == q->mode) {
                d->current.since[i] = previous.since[j];
                break;
            }
        }
    }
    finish_nodes(v, true);
    if (d->focused && next->focus.surface && !d->focus_order) {
        view *s = by_target(v, next->focus);
        n2t_sharing_set_focus(&s->room->sharing, next->focus.surface, v->id, 1);
        d->focus_order = ++v->server->focus_order;
    }
    for (view *s = v->views; s; s = s->next)
        if (s->writer)
            n2t_session_attachment(s->room->session, v->id, s->surface->surface_id)->viewport =
                (n2t_resize_event){0};
    for (unsigned i = 0; i < next->layers; i++) {
        n2t_desktop_placement *p = &next->stack[i];
        if (p->mode != N2T_VIEW_MODE_WRITER)
            continue;
        room *r = room_by_id(v, p->session_id);
        n2t_attachment *a = n2t_session_attachment(r->session, v->id, p->surface_id);
        if (a)
            a->viewport = (n2t_resize_event){p->dst_w, p->dst_h, d->size.scale};
    }
    for (unsigned i = 0; i < previous.layers + next->layers; i++) {
        n2t_desktop_placement *p =
            i < previous.layers ? &previous.stack[i] : &next->stack[i - previous.layers];
        if (p->mode != N2T_VIEW_MODE_WRITER)
            continue;
        if (i < previous.layers) {
            unsigned j = 0;
            while (j < next->layers && (next->stack[j].surface_id != p->surface_id ||
                                       next->stack[j].mode != N2T_VIEW_MODE_WRITER))
                j++;
            if (j < next->layers)
                continue;
        }
        room *r = room_by_id(v, p->session_id);
        n2t_surface *f = r ? n2t_session_find_surface(r->session, p->surface_id) : NULL;
        if (f)
            resize(r, f, 0, false);
    }
    /* Resizing roots can invalidate BLIT sources after finish_nodes(). */
    for (view *s = v->views; s; s = s->next)
        if (s->remap)
            new_stream(v, s);
    update_desktop_visibility(v);
    d->dirty = false;
    if (!++d->revision)
        v->dead = true;
    if (request) {
        n2t_desktop_result result = {request, d->revision};
        SEND(lookup(v->server, d->manager), DESKTOP_RESULT, 0, desktop_result, &result);
    }
    desktop_event(v);
    desktop_scene(v);
    if (focus_changed && d->bootstrap_generation) {
        if (d->return_until)
            initial_return(v);
        d->bootstrap_generation = 0;
    }
    return 0;
rollback:
    finish_nodes(v, false);
    return rc;
}

static void refresh_desktops(n2t_server *s)
{
    for (client *v = s->clients; v; v = v->next)
        if (v->desktop && v->desktop->dirty && !v->dead && !v->closing) {
            layout next = v->desktop->current;
            if (install(v, &next, 0, 0))
                v->dead = true;
        }
}

static target hit(client *v, target held, float x, float y, float *local_x, float *local_y)
{
    n2t_desktop *d = v->desktop;
    layout *l = &d->current;
    view *capture = by_target(v, held);
    for (unsigned i = l->count; i; i--) {
        n2t_desktop_placement *p = &l->stack[i - 1];
        if (p->mode == N2T_VIEW_MODE_PREVIEW || (capture && held.placement != p->id))
            continue;
        room *r = room_by_id(v, p->session_id);
        if (!r || !granted(v, r, p->mode))
            break;
        n2t_surface *root = n2t_session_find_surface(r->session, p->surface_id), *leaf;
        n2t_desktop_layer bounds;
        if (root && layer(v, r, root, p, &bounds) &&
            !n2t_scene_map(root, &bounds, x, y, capture ? capture->surface : NULL, &leaf, local_x,
                           local_y)) {
            if (p->mode != N2T_VIEW_MODE_WRITER)
                break;
            return (target){p->id, leaf->surface_id, leaf->generation};
        }
        if (p->modal)
            break;
    }
    return (target){0};
}

static bool intercept(client *v, n2t_desktop_input input)
{
    n2t_supervisor *host = &v->server->supervisor;
    if (!host->desktop_input)
        return false;
    layout *l = &v->desktop->current;
    view *slot = by_target(v, l->focus);
    room *r = slot ? slot->room : NULL;
    if (r && r->private_id)
        return false;
    /* Spectators have a visible app but no writer focus. */
    if (!r && v->auth->readonly && l->count)
        r = room_by_id(v, l->stack[0].session_id);
    return host->desktop_input(host->context, v->auth->grant.view_id, input.kind,
                               input.body.data, input.body.len,
                               r && r->app ? r->app->launch.plugin_id : text(r ? "raw" : "-"),
                               v->auth->readonly);
}

static int desktop_input(client *v, n2t_desktop_input input)
{
    n2t_desktop *d = v->desktop;
    const uint8_t *p = input.body.data;
    size_t len = input.body.len;
    uint16_t op = input.kind;
    n2t_pointer_event pointer = {0};
    n2t_scroll_event scroll = {0};
    n2t_key_event key = {0};
    bool down = false, up = false;
    switch (op) {
    case N2T_OP_CLIPBOARD_SET: {
        if (input.input_epoch != d->epoch) return 0;
        view *leaf = focused_writer(v, 0);
        return leaf ? clipboard(leaf->room, v, leaf->surface, op, p, len) : -EACCES;
    }
    case N2T_OP_FOCUS_EVENT: {
        DECODE(focus_event);
        if (m.focused > 1)
            return -EPROTO;
        if (intercept(v, input))
            return 0;
        if (d->focused != m.focused) {
            if (!m.focused)
                cancel_desktop(v, true);
            d->focused = m.focused;
            d->dirty = true;
        }
        return 0;
    }
    case N2T_OP_POINTER_EVENT: {
        DECODE(pointer_event);
        down = m.action == N2T_POINTER_ACTION_PRESS;
        up = m.action == N2T_POINTER_ACTION_RELEASE;
        if (m.action > N2T_POINTER_ACTION_LEAVE || m.modifiers > 15 || !isfinite(m.x) ||
            !isfinite(m.y) || ((down || up) ? (!m.button || m.button > 32) : m.button))
            return -EPROTO;
        pointer = m;
        break;
    }
    case N2T_OP_SCROLL_EVENT: {
        DECODE(desktop_scroll);
        scroll = (n2t_scroll_event){m.dx, m.dy, m.modifiers};
        if (!isfinite(m.x) || !isfinite(m.y) || !valid_scroll(v, scroll))
            return -EPROTO;
        pointer.x = m.x;
        pointer.y = m.y;
        break;
    }
    case N2T_OP_KEYMAP: {
        DECODE(keymap);
        if (!n2t_valid_keymap(m.levels)) return -EPROTO;
        break;
    }
    case N2T_OP_KEY_EVENT: {
        DECODE(key_event);
        if (m.action > N2T_KEY_ACTION_REPEAT || m.modifiers > 15)
            return -EPROTO;
        key = m;
        break;
    }
    case N2T_OP_TEXT_INPUT: {
        DECODE(text_input);
        if (!n2t_valid_text(m.text))
            return -EPROTO;
        break;
    }
    case N2T_OP_TEXT_EDITING: {
        DECODE(text_editing);
        if (!n2t_valid_text(m.text))
            return -EPROTO;
        uint32_t chars = 0;
        for (uint32_t i = 0; i < m.text.len; i++)
            chars += ((unsigned char)m.text.data[i] & 192) != 128;
        if (m.start > chars || m.length > chars - m.start)
            return -EPROTO;
        break;
    }
    default:
        return -EPROTO;
    }
    if (op == N2T_OP_KEYMAP && !(v->caps & N2T_CAP_KEYMAP)) return -EPROTO;
    if (!d->focused)
        return op == N2T_OP_POINTER_EVENT || op == N2T_OP_SCROLL_EVENT ? 0 : -EACCES;
    if (input.input_epoch != d->epoch &&
        !(up && d->buttons && input.input_epoch == d->capture_epoch)) {
        if (down)
            desktop_scene(v);
        return 0;
    }
    bool enter = op == N2T_OP_KEY_EVENT && key.hid_usage == HID_RETURN && !key.modifiers;
    /* Never submit a Return after dropping part of a command. */
    if (d->bootstrap_generation && op != N2T_OP_KEYMAP && !enter && (op != N2T_OP_POINTER_EVENT || down)) {
        d->bootstrap_generation = 0;
        d->return_until = 0;
    }
    if ((op == N2T_OP_KEY_EVENT || op == N2T_OP_TEXT_INPUT) && intercept(v, input))
        return 0;
    if (d->overlay_session && !d->buttons &&
        (op == N2T_OP_POINTER_EVENT || op == N2T_OP_SCROLL_EVENT || op == N2T_OP_TEXT_EDITING))
        return 0;
    if (enter && d->epoch == 1 && d->bootstrap_generation && !d->overlay_session) {
        if (key.action == N2T_KEY_ACTION_PRESS && !d->return_until)
            d->return_until = now_ms() + 1000;
        return 0;
    }
    target t = d->current.focus;
    if (op == N2T_OP_POINTER_EVENT || op == N2T_OP_SCROLL_EVENT) {
        uint32_t bit = pointer.button ? 1u << (pointer.button - 1) : 0;
        if ((down && (d->buttons & bit)) || (up && !(d->buttons & bit)))
            return 0;
        if (input.revision != d->revision && (!d->buttons || down)) {
            if (down)
                desktop_scene(v);
            return 0;
        }
        /* A captured left drag still needs the leave coordinates in surface space. */
        if (pointer.action == N2T_POINTER_ACTION_LEAVE && !(d->buttons & 1)) {
            if (!d->buttons)
                leave(v, false);
            return 0;
        }
        bool continuing = scroll.modifiers & (N2T_SCROLL_PINCH_UPDATE | N2T_SCROLL_PINCH_END);
        if (continuing && !d->pinch.surface)
            return 0;
        float x = pointer.x, y = pointer.y;
        t = hit(v, d->capture, x, y, &pointer.x, &pointer.y);
        /* Legacy pinch begin has no pointer event and may have no hover. */
        if (!same(t, d->hover.surface ? d->hover : d->pinch)) {
            leave(v, false);
            if (continuing)
                return 0;
        }
        if (!eligible(v, &d->current, t))
            return v->auth->readonly ? -EACCES : 0;
        if (down && !d->buttons && d->current.on_press && !same(t, d->current.focus)) {
            layout next = d->current;
            next.focus = t;
            if (install(v, &next, 0, 0))
                return -EACCES;
            /* ACTIVE_CLIENT may have resized the canvas under the pressed leaf. */
            if (!same(t, hit(v, t, x, y, &pointer.x, &pointer.y)))
                return 0;
        }
        if (t.placement != d->current.focus.placement && !is_overlay(&d->current, t.placement))
            return 0;
        view *s = eligible(v, &d->current, t);
        if (!s)
            return -EACCES;
        if (op == N2T_OP_SCROLL_EVENT) {
            client *owner = lookup(v->server, s->surface->owner_client_id);
            bool begin = scroll.modifiers & N2T_SCROLL_PINCH_BEGIN;
            if (begin) {
                d->pending_stops = 0;
                d->pinch = t;
            } else if (scroll.modifiers & N2T_SCROLL_PINCH_END)
                d->pinch = (target){0};
            if (owner && (owner->caps & N2T_CAP_SCROLL_GESTURES)) {
                unsigned started = 0;
                if (scroll.modifiers & N2T_SCROLL_FINGER) {
                    if (scroll.dx)
                        started |= N2T_SCROLL_STOP_X;
                    if (scroll.dy)
                        started |= N2T_SCROLL_STOP_Y;
                }
                d->pending_stops = (d->pending_stops | started) & ~scroll.modifiers;
                owned *seat = shared_pointer(owner, s->room, s->surface);
                bool displaced = seat && seat->pointer_client != v->id;
                bool position = seat ? positions_pointer(scroll) : begin || started;
                if (displaced && !position)
                    return 0;
                bool moved = seat ? !pointer_at(seat, v->id, pointer)
                                  : d->x != pointer.x || d->y != pointer.y;
                if (position && (!same(t, d->hover) || moved)) {
                    d->hover = t;
                    d->x = pointer.x;
                    d->y = pointer.y;
                    pointer_to(v, s, pointer);
                }
            }
            send_scroll(v, owner, t.surface, scroll);
            return 0;
        }
        if (op == N2T_OP_POINTER_EVENT) {
            if (down) {
                if (!d->buttons) {
                    d->capture = t;
                    d->capture_epoch = input.input_epoch;
                }
                d->buttons |= bit;
            }
            d->hover = t;
            d->x = pointer.x;
            d->y = pointer.y;
            pointer_to(v, s, pointer);
            if (up && !(d->buttons &= ~bit)) {
                d->capture = (target){0};
                d->capture_epoch = 0;
                if (((d->pending_stops || d->pinch.surface) && input.revision != d->revision) ||
                    !same(t, hit(v, d->capture, x, y, &pointer.x, &pointer.y)))
                    leave(v, false);
            }
            return 0;
        }
    }
    view *s = eligible(v, &d->current, t);
    if (!s)
        return -EACCES;
    if (op == N2T_OP_KEY_EVENT) {
        unsigned i = 0;
        while (i < d->key_count && d->keys[i] != key.hid_usage)
            i++;
        if (key.action == N2T_KEY_ACTION_PRESS) {
            if (i < d->key_count)
                return 0;
            if (i == 256) {
                cancel_desktop(v, false);
                d->dirty = true;
                return 0;
            }
            d->keys[d->key_count++] = key.hid_usage;
        } else {
            if (i == d->key_count)
                return 0;
            if (key.action == N2T_KEY_ACTION_RELEASE)
                d->keys[i] = d->keys[--d->key_count];
        }
    }
    if (op == N2T_OP_KEYMAP) {
        client *owner = lookup(v->server, s->surface->owner_client_id);
        if (owner && (owner->caps & N2T_CAP_KEYMAP))
            send_input(owner, op, t.surface, p, len);
        return 0;
    }
    client *owner = input_owner(v, s, op);
    if (owner && (op != N2T_OP_TEXT_EDITING || (owner->caps & N2T_CAP_INPUT_CONTEXT)))
        send_input(owner, op, t.surface, p, len);
    return 0;
}

static int desktop_request(client *c, uint16_t op, const uint8_t *p, size_t len)
{
    if (op == N2T_OP_DESKTOP_OUTPUT_SIZE) {
        DECODE(desktop_output_size);
        if (!c->desktop)
            return -EACCES;
        if (!extent(m.width, m.height) || !resize_dimensions_ok(m.width, m.height) ||
            !isfinite(m.scale) || m.scale <= 0) {
            report(c, op, -EINVAL, false);
            return 0;
        }
        c->desktop->size = m;
        c->desktop->dirty = true;
        return 0;
    }
    if (op == N2T_OP_DESKTOP_INPUT) {
        DECODE(desktop_input);
        return c->desktop ? desktop_input(c, m) : -EACCES;
    }
    client *v = output(c);
    n2t_desktop *d = v ? v->desktop : NULL;
    layout next = d ? d->current : (layout){0};
    uint32_t request;
    uint64_t revision;
    int rc = 0;
    switch (op) {
    case N2T_OP_DESKTOP_SET_LAYOUT: {
        DECODE(desktop_set_layout);
        request = m.request_id;
        revision = m.expected_revision;
        if (m.focus_on_press > 1)
            rc = N2T_MGMT_CODE_INVALID_ARGUMENT;
        next.on_press = m.focus_on_press;
        next.focus = (target){m.placement_id, m.surface_id, m.generation};
        next.count = 0;
        while (m.stack.len) {
            n2t_desktop_placement item;
            int n = n2t_decode_desktop_placement(&item, m.stack.data, m.stack.len);
            if (n <= 0)
                return -EPROTO;
            if (next.count == MAX_STACK)
                rc = N2T_MGMT_CODE_LIMIT;
            else
                next.stack[next.count++] = item;
            m.stack.data += n;
            m.stack.len -= n;
        }
        break;
    }
    case N2T_OP_DESKTOP_PLACE: {
        DECODE(desktop_place);
        request = m.request_id;
        revision = m.expected_revision;
        for (unsigned i = 0; i < next.count; i++)
            if (next.stack[i].id == m.id) {
                remove_at(&next, i);
                break;
            }
        if (next.count == MAX_STACK)
            rc = N2T_MGMT_CODE_LIMIT;
        else if (m.index > next.count)
            rc = N2T_MGMT_CODE_INVALID_ARGUMENT;
        else {
            n2t_desktop_placement *q = next.stack + m.index;
            memmove(q + 1, q, (next.count - m.index) * sizeof *q);
            next.count++;
            *q = (n2t_desktop_placement){
                m.id,     m.session_id, m.launch_id, m.surface_id, m.generation, m.dst_x,
                m.dst_y,  m.dst_w,      m.dst_h,     m.clip_x,     m.clip_y,     m.clip_w,
                m.clip_h, m.mode,       m.fit,       m.overlay,    m.modal};
        }
        break;
    }
    case N2T_OP_DESKTOP_SET_FOCUS: {
        DECODE(desktop_set_focus);
        request = m.request_id;
        revision = m.expected_revision;
        next.focus = (target){m.placement_id, m.surface_id, m.generation};
        break;
    }
    case N2T_OP_DESKTOP_CLEAR_OVERLAY: {
        DECODE(desktop_clear_overlay);
        request = m.request_id;
        revision = m.expected_revision;
        next.focus = (target){m.placement_id, m.surface_id, m.generation};
        unsigned i = 0;
        while (i < next.count && next.stack[i].id != m.id)
            i++;
        if (i == next.count || !next.stack[i].overlay)
            rc = N2T_MGMT_CODE_NOT_FOUND;
        else
            remove_at(&next, i);
        break;
    }
    default:
        return -EPROTO;
    }
    if (request <= c->last_request)
        return -EPROTO;
    c->last_request = request;
    if (!(c->caps & N2T_CAP_DESKTOP_LAYOUT))
        rc = N2T_MGMT_CODE_UNSUPPORTED;
    else if (!d || d->manager != c->id)
        rc = N2T_MGMT_CODE_DENIED;
    else if (revision != d->revision)
        rc = N2T_MGMT_CODE_CONFLICT;
    if (!rc)
        rc = install(v, &next, op, request);
    if (rc)
        failure(c, request, op, rc);
    if (rc == N2T_MGMT_CODE_CONFLICT)
        desktop_event(v);
    return 0;
}

static int dispatch(client *c, n2t_header h, const uint8_t *p, size_t len)
{
    uint16_t op = h.opcode;
    if (!c->id && op != N2T_OP_HELLO)
        return -EPROTO;
    if (c->id && !c->ready && op != N2T_OP_CAPABILITIES && op != N2T_OP_ERROR)
        return -EPROTO;
    if (c->ready && c->desktop_id &&
        (!output(c) || ((c->caps & N2T_CAP_DESKTOP_LAYOUT) && output(c)->desktop->manager != c->id)))
        return -EACCES;
    if (op >= N2T_OP_DESKTOP_OUTPUT_SIZE)
        return h.target_id || h.flags ? -EPROTO : desktop_request(c, op, p, len);
    if (op == N2T_OP_GPU_LINK || op == N2T_OP_GPU_READY || op == N2T_OP_H264_FRAME)
        return -EPROTO;
#ifdef __linux__
    if (op == N2T_OP_H264_FAILED) {
        DECODE(h264_failed);
        if (!(c->caps & N2T_CAP_H264) || h.flags || !m.sequence || !h.target_id)
            return -EPROTO;
        for (view *v = c->views; v; v = v->next) {
            if (v->stream != h.target_id) continue;
            n2t_h264_failed sent = v->video_sent;
            if (sent.sequence != m.sequence || sent.width != m.width || sent.height != m.height ||
                v->count != 1 || !stream_mode(c, v))
                return -EPROTO;
            v->video_sent.sequence = 0;
            v->count = 0;
            --c->in_flight;
            if (v->video_failed) v->video_disabled = true;
            v->video_failed = true;
            backoff_video(c, v);
            return 0;
        }
        for (unsigned i = 0; i < VIDEO_SLOTS; ++i) {
            n2t_h264_failed sent = c->retired_video[i].sent;
            if (c->retired_video[i].stream == h.target_id && sent.sequence == m.sequence &&
                sent.width == m.width && sent.height == m.height) {
                c->retired_video[i].stream = 0;
                return 0;
            }
        }
        /* Like ACK, feedback can race a desktop scene replacement. */
        return c->desktop && h.target_id <= c->desktop->last_stream ? 0 : -EPROTO;
    }
#endif
    if (op == N2T_OP_SHM_RELEASE) {
        DECODE(shm_release);
        if (h.flags || !(c->caps & N2T_CAP_SHM_REPLAY) || !m.buffer_id)
            return -EPROTO;
        for (unsigned i = 0; i < SHM_SLOTS; ++i) {
            publication *slot = &c->snapshots[i];
            if (slot->id == m.buffer_id && slot->stream == h.target_id && !slot->end) {
                retire_snapshot(c, slot);
                return 0;
            }
        }
        return -EPROTO;
    }
    if (c->desktop && op > N2T_OP_CAPABILITIES) {
        if (op != N2T_OP_FRAME_ACK)
            return -EACCES;
        if (!h.target_id || h.flags)
            return -EPROTO;
        DECODE(frame_ack);
        for (view *v = c->views; v; v = v->next)
            if (v->stream == h.target_id && stream_mode(c, v)) {
                int rc = acknowledge(c, v, &m);
                if (!rc && v->room->private_id)
                    send_payload(lookup(c->server, v->surface->owner_client_id), op,
                                 v->surface->surface_id, p, len);
                return rc;
            }
        return h.target_id <= c->desktop->last_stream ? 0 : -EACCES;
    }
    if (op >= N2T_OP_MGMT_ERROR)
        return h.target_id || h.flags ? -EPROTO : management(c, op, p, len);
    if (c->ready && c->auth && c->auth->grant.desktop_ui && !c->producer &&
        op == N2T_OP_SESSION_CREATE)
        return h.target_id ? -EPROTO : control(c, op, p, len);
    if ((c->producer || c->auth) && (op == N2T_OP_SESSION_LIST || op == N2T_OP_SESSION_CREATE))
        return -EACCES;
    if (op <= N2T_OP_SESSION_LIST)
        return h.target_id ? -EPROTO : control(c, op, p, len);
    if (!h.target_id)
        return -EPROTO;
    if (op == N2T_OP_EVENT_PUBLISH && (c->caps & N2T_CAP_DESKTOP_LAYOUT)) {
        DECODE(event_publish);
        client *v = output(c);
        if (h.flags || !v || v->desktop->manager != c->id || !c->watch || c->auth->readonly ||
            !(c->caps & N2T_CAP_PUBSUB) || m.topic.len != sizeof N2T_ACTIVITY_ACK - 1 ||
            memcmp(m.topic.data, N2T_ACTIVITY_ACK, m.topic.len) || m.payload.len != 17)
            return -EACCES;
        /* Focus, the launch, or the reported state may have changed since the click. */
        view *leaf = focused_writer(v, 0);
        if (!leaf || !visible(c, leaf->room)) return 0;
        room *r = leaf->room;
        if (h.target_id != r->session->session_id || memcmp(r->uuid, m.payload.data, 16) ||
            !n2t_needs_attention(r->activity) || r->activity != m.payload.data[16])
            return 0;
        set_activity(r, N2T_ACTIVITY_IDLE);
        send_payload(lookup(c->server, leaf->surface->owner_client_id), op, h.target_id, p, len);
        return 0;
    }
    if ((op == N2T_OP_SHM_ATTACH || op == N2T_OP_SHM_DAMAGE) &&
        !(c->caps & N2T_CAP_SHM))
        return -EPROTO;
    if (op == N2T_OP_SESSION_LIST_REPLY || op == N2T_OP_VISIBILITY_EVENT ||
        op == N2T_OP_CURSOR_PRESENCE || op == N2T_OP_CLIPBOARD_DATA)
        return -EPROTO;
    bool session = session_target(op);
    for (room **link = &c->server->rooms; *link; link = &(*link)->next) {
        room *r = *link;
        if ((r->private_id && c->producer != r) || (c->producer && c->producer != r) ||
            (r->app && c->producer != r && !c->auth && !presentation(r, c)))
            continue;
        if (session) {
            if (r->session->session_id != h.target_id)
                continue;
            if ((r->app && c->window && op != N2T_OP_SESSION_ATTACH &&
                 op != N2T_OP_SESSION_DETACH) ||
                (c->auth && !r->private_id) ||
                (c->producer && op != N2T_OP_SESSION_ATTACH && op != N2T_OP_SURFACE_CREATE &&
                 !(op == N2T_OP_EVENT_PUBLISH && r->app && (c->caps & N2T_CAP_PUBSUB))))
                return -EACCES;
            int rc = session_request(r, c, op, p, len);
            if (!rc && op == N2T_OP_SESSION_DETACH)
                reclaim_cancelled(link);
            return rc;
        }
        n2t_surface *f = n2t_session_find_surface(r->session, h.target_id);
        if (!f)
            continue;
        if (!n2t_session_attachment(r->session, c->id, 0) &&
            (!previewing(r, c) || (op != N2T_OP_FRAME_ACK && op != N2T_OP_SURFACE_ATTACH &&
                                   op != N2T_OP_SURFACE_DETACH)))
            return -EACCES;
        if (c->auth && !r->private_id && !surface_allowed(r, c, op))
            return -EACCES;
        if (op == N2T_OP_SURFACE_ATTACH) {
            if (len)
                return -EPROTO;
            return viewer(c) ? attach_tree(r, c, f) : -EACCES;
        }
        if (op == N2T_OP_CLIPBOARD_SET || op == N2T_OP_CLIPBOARD_GET)
            return clipboard(r, c, f, op, p, len);
        if (op == N2T_OP_FRAME_ACK || op == N2T_OP_SURFACE_DETACH ||
            (op >= N2T_OP_KEY_EVENT && op <= N2T_OP_CLIPBOARD_GET) || op == N2T_OP_KEYMAP) {
            view *v = find_view(c, f);
            return v ? events(r, c, v, op, p, len) : -EACCES;
        }
        return produce(r, c, f, h, p, len);
    }
    return -ENOENT;
}

/* Never read through a raw frame boundary. SCM_RIGHTS travels with the
 * marker immediately following SHM_ATTACH, possibly in a later poll. */
static size_t needed(client *c)
{
    size_t total = c->reader.next_header;
    return (total ? total : N2T_HEADER_SIZE) - c->reader.buf.len;
}

static uint16_t pending_op(client *c)
{
    const uint8_t *p = n2t_buf_peek(&c->reader.buf);
    return c->reader.buf.len >= 6 ? p[4] | p[5] << 8 : 0;
}

/* Pick one reclaimable allocation. All references to it must belong to
 * stalled viewers, and dropping it must actually release the pixel bytes. */
static view *pressure_image(client *owner, int64_t now, bool *waiting)
{
    view *best = NULL;
    size_t best_bytes = 0;
    for (client *c = owner->server->clients; c; c = c->next) {
        if (!viewer(c))
            continue;
        for (view *v = c->views; v; v = v->next) {
            uint8_t *rgba = v->replay_rgba;
            if (!rgba || rgba == v->surface->committed.rgba)
                continue;
            *waiting = true;
            if (!c->dead && (!c->write_blocked_since ||
                             now - c->write_blocked_since < RASTER_PRESSURE_GRACE_MS))
                continue;
            n2t_pixels *pixels = n2t_pixels_owner(rgba);
            if (++pixels->blocked_refs != pixels->refs)
                continue;
            size_t bytes = (size_t)v->replay_size.width * v->replay_size.height * 4;
            /* Prefer the smallest image that could fund the allocation.
             * Otherwise reclaim the largest and retry before touching another. */
            if (!best || (best_bytes < owner->pressure_bytes
                              ? bytes > best_bytes
                              : bytes >= owner->pressure_bytes && bytes < best_bytes)) {
                best = v;
                best_bytes = bytes;
            }
        }
    }
    for (client *c = owner->server->clients; c; c = c->next)
        for (view *v = c->views; v; v = v->next)
            if (v->replay_rgba)
                n2t_pixels_owner(v->replay_rgba)->blocked_refs = 0;
    return best;
}

static void frame_result(client *c, uint16_t op, int rc)
{
    if (rc) {
        bool fatal = rc != -EACCES && rc != -ENOENT && rc != -EEXIST && rc != -ENOSPC && rc != -EBUSY;
        report(c, op, rc, fatal || op == N2T_OP_SHM_ATTACH);
    }
}

static void finish_raster(client *c, int rc)
{
    c->pressure_until = 0;
    c->pressure_body = NULL;
    c->pressure_resized = false;
    frame_result(c, c->pressure_header.opcode, rc);
}

static void resume_raster(client *c)
{
    n2t_header h = c->pressure_header;
    c->pressure_epoch = c->server->replay_releases;
    c->pressure_bytes = 0;
    int rc = dispatch(c, h, c->pressure_body, h.payload_len);
    if (!c->pressure_bytes)
        finish_raster(c, rc);
}

static void service_raster_pressure(n2t_server *s, int64_t now)
{
    client *due = NULL;
    for (client *c = s->clients; c; c = c->next) {
        if (c->dead || c->closing || !c->pressure_until)
            continue;
        if (c->pressure_resized || c->pressure_epoch != s->replay_releases) {
            resume_raster(c);
            if (!c->pressure_until)
                continue;
        }
        if (now >= c->pressure_deadline) {
            finish_raster(c, -ENOMEM);
        } else if (now >= c->pressure_until &&
                   (!due || c->pressure_deadline < due->pressure_deadline)) {
            due = c;
        }
    }
    if (!due)
        return;

    /* One timed selection per turn. Releasing its image wakes all producers. */
    bool waiting = false;
    view *image = pressure_image(due, now, &waiting);
    if (image || !waiting) {
        resume_raster(due);
        if (!due->pressure_until)
            return;
    }
    if (image) {
        uint8_t *rgba = image->replay_rgba;
        for (client *c = s->clients; c; c = c->next)
            for (view *v = c->views; v; v = v->next)
                if (v->replay_rgba == rgba) {
                    c->dead = true;
                    break;
                }
    } else {
        for (client *c = s->clients; c; c = c->next) {
            if (c->dead || c->closing || !c->pressure_until || now < c->pressure_until)
                continue;
            if (waiting) {
                c->pressure_until = now + RASTER_PRESSURE_GRACE_MS;
            } else {
                if (c != due)
                    resume_raster(c);
                if (c->pressure_until)
                    finish_raster(c, -ENOMEM);
            }
        }
    }
}

/* Only encrypted records can contain multiple messages per call. Return
 * the unprocessed suffix when a packed record spans several turns. */
static size_t frames(client *c, const uint8_t *p, size_t len, bool fin, unsigned *left)
{
    bool ws = c->kind == N2T_CONN_WS;
    do {
        size_t n = needed(c);
        if (n > len)
            n = len;
        size_t have = c->reader.buf.len;
        uint16_t op = pending_op(c);
        if (have < 6 && have + n >= 6) {
            unsigned lo = have == 5 ? n2t_buf_peek(&c->reader.buf)[4] : p[4 - have];
            op = lo | (p[5 - have] << 8);
        }
        int rc = n2t_frame_reader_feed(&c->reader, p, n);
        if (rc || c->reader.next_header > c->limit + N2T_HEADER_SIZE) {
            report(c, op, rc ? rc : -EMSGSIZE, true);
            return 0;
        }
        p += n;
        len -= n;
        if (needed(c)) {
            if (!len && ws && fin)
                report(c, op, -EPROTO, true);
            continue;
        }
        if (ws && len) {
            report(c, op, -EPROTO, true);
            return 0;
        }
        if (ws && !fin)
            return 0;
        n2t_header h;
        const uint8_t *body;
        size_t size;
        if (n2t_frame_reader_pop(&c->reader, &h, &body, &size) != 1 ||
            !!(h.flags & N2T_FLAG_END_OF_FRAME) != (h.opcode == N2T_OP_FRAME_COMMIT)) {
            report(c, op, -EPROTO, true);
            return 0;
        }
        c->pressure_bytes = 0;
        rc = dispatch(c, h, body, size);
        refresh_desktops(c->server);
        if (c->pressure_bytes) {
            int64_t now = now_ms();
            /* Keep the popped payload borrowed until we can retry it. */
            c->pressure_header = h;
            c->pressure_body = body;
            c->pressure_epoch = c->server->replay_releases;
            c->pressure_until = now + RASTER_PRESSURE_GRACE_MS;
            c->pressure_deadline = now + RASTER_PRESSURE_MAX_MS;
            *left = 0;
            return len;
        }
        frame_result(c, op, rc);
        if (c->raster_bytes >= RASTER_PER_TURN)
            *left = 0;
        else if (c->kind == N2T_CONN_CRYPTO)
            --*left;
        if (!*left)
            return len;
    } while (len && !c->dead && !c->closing);
    return 0;
}

static int websocket(client *c, unsigned *left)
{
    n2t_buf *b = &c->input;
    while (*left && b->len && !c->closing && !c->dead) {
        uint8_t *p = b->data + b->off;
        size_t used;
        if (!c->upgraded) {
            char key[25], reply[512];
            size_t n;
            int rc = n2t_ws_parse_upgrade((char *)p, b->len, key, &used);
            if (rc == N2T_WS_MORE)
                return 0;
            if (rc || n2t_ws_build_accept(key, reply, sizeof reply, &n) ||
                n2t_buf_write(&c->output, reply, n))
                return -EPROTO;
            c->upgraded = true;
        } else {
            n2t_ws_frame f;
            size_t remaining = c->limit + N2T_HEADER_SIZE - c->reader.buf.len;
            int rc = n2t_ws_decode_frame_limited(true, p, b->len, remaining, &f, &used);
            if (rc == N2T_WS_MORE)
                return 0;
            if (rc == N2T_WS_TOO_LARGE) {
                report(c, pending_op(c), -EMSGSIZE, true);
                return 0;
            }
            if (rc)
                return -EPROTO;
            --*left; /* Count control frames and fragments too. */
            switch (f.opcode) {
            case N2T_WS_PING:
                if (ws_send(c, N2T_WS_PONG, f.payload, f.len))
                    return -EIO;
                break;
            case N2T_WS_PONG:
                break;
            case N2T_WS_CLOSE:
                if (ws_send(c, N2T_WS_CLOSE, f.payload, f.len))
                    return -EIO;
                c->closing = true;
                break;
            default:
                if (f.opcode != (c->fragmented ? N2T_WS_CONTINUATION : N2T_WS_BINARY))
                    return -EPROTO;
                c->fragmented = !f.fin;
                frames(c, f.payload, f.len, f.fin, left);
                break;
            }
        }
        n2t_buf_consume(b, used);
    }
    return 0;
}

static int encrypted(client *c, unsigned *left)
{
    n2t_buf *b = &c->input;
    if (!c->upgraded) {
        uint8_t reply[N2T_CRYPTO_HELLO_SIZE];
        if (b->len < sizeof reply)
            return 0;
        if (n2t_crypto_server_hello(&c->crypto, n2t_buf_peek(b), sizeof reply, reply) ||
            n2t_buf_write(&c->output, reply, sizeof reply))
            return -EPROTO;
        n2t_buf_consume(b, sizeof reply);
        c->upgraded = true;
    }
    /* Keep authenticated bytes separate from subsequent wire records.
     * A paused record must never advance the receive nonce twice. */
    n2t_buf *plain = &c->plain;
    while (*left && !c->closing && !c->dead) {
        if (!plain->len) {
            if (b->len < 4)
                break;
            const uint8_t *p = n2t_buf_peek(b);
            uint32_t size = p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24;
            if (size < 16 || size > N2T_CRYPTO_MAX_CHUNK + 16)
                return -EPROTO;
            if (b->len < size + 4)
                break;
            /* Even an empty first record needs a non-null decryption destination. */
            if (n2t_buf_reserve(plain, size == 16 ? 1 : size - 16) ||
                n2t_crypto_open(&c->crypto, p, size + 4, plain->data, plain->cap, &plain->len))
                return -EPROTO;
            n2t_buf_consume(b, size + 4);
        }
        unsigned before = *left;
        size_t remaining = frames(c, plain->data + plain->off, plain->len, true, left);
        n2t_buf_consume(plain, plain->len - remaining);
        if (*left == before)
            --*left; /* Even an empty record or a partial message costs work. */
    }
    return 0;
}

static void unwrap(client *c, unsigned *left)
{
    int rc = c->kind == N2T_CONN_WS ? websocket(c, left) : encrypted(c, left);
    if (rc)
        c->dead = true;
    c->deferred = !*left && (c->input.len || c->plain.len);
}

static int receive_fd(client *c)
{
    int fd;
    int rc = n2t_transport_recv_fd(c->transport, &fd);
    if (rc == -EAGAIN)
        return rc;
    c->waiting_fd = false;
    c->deadline = 0;
    if (rc == 1) {
        rc = -ENOENT;
        for (room *r = c->server->rooms; r; r = r->next) {
            n2t_surface *f = n2t_session_find_surface(r->session, c->shm_surface);
            if (f && f->owner_client_id == c->id) {
                rc = n2t_scene_shm_attach(f, &c->shm, fd);
                break;
            }
        }
        if (!rc)
            return 0;
        close(fd);
    }
    report(c, N2T_OP_SHM_ATTACH, rc ? rc : -EPROTO, true);
    return 0;
}

static ssize_t read_stream(client *c, uint8_t *buf, size_t len)
{
    if (!(n2t_transport_capabilities(c->transport) & N2T_TRANSPORT_CAP_FD_PASSING))
        return n2t_transport_read(c->transport, buf, len);
    struct iovec iov = {buf, len};
    struct msghdr msg = {.msg_iov = &iov, .msg_iovlen = 1};
    int flags = 0;
#ifdef __linux__
    union {
        struct cmsghdr align;
        unsigned char bytes[CMSG_SPACE(sizeof(struct ucred))];
    } control;
    msg.msg_control = control.bytes;
    msg.msg_controllen = sizeof control.bytes;
    flags = MSG_CMSG_CLOEXEC;
#endif
    ssize_t n = recvmsg(n2t_transport_get_fd(c->transport), &msg, flags);
    if (n < 0)
        return -errno;
#ifdef __linux__
#ifndef SCM_PIDFD
#define SCM_PIDFD 0x04
#endif
    /* Even truncated control data can install descriptors in the visible prefix. */
    for (struct cmsghdr *h = CMSG_FIRSTHDR(&msg); h; h = CMSG_NXTHDR(&msg, h)) {
        if (h->cmsg_level == SOL_SOCKET && h->cmsg_type == SCM_CREDENTIALS &&
            h->cmsg_len == CMSG_LEN(sizeof(struct ucred)))
            continue;
        if (h->cmsg_level == SOL_SOCKET && (h->cmsg_type == SCM_RIGHTS || h->cmsg_type == SCM_PIDFD))
            for (size_t off = 0; CMSG_LEN(off + sizeof(int)) <= h->cmsg_len; off += sizeof(int)) {
                int fd;
                memcpy(&fd, CMSG_DATA(h) + off, sizeof fd);
                close(fd);
            }
        msg.msg_flags |= MSG_CTRUNC;
    }
#endif
    if (msg.msg_flags & (MSG_CTRUNC | MSG_TRUNC))
        return -EPROTO;
    return n;
}

static void read_client(client *c)
{
    uint8_t buf[IO_CHUNK];
    unsigned left = WRAPPED_BUDGET;
    c->raster_bytes = 0;
    if (c->deferred)
        unwrap(c, &left);
    for (unsigned i = 0; i < READS_PER_TURN && left && !c->dead && !c->closing; ++i) {
        if (c->waiting_fd) {
            if (receive_fd(c) == -EAGAIN)
                break;
            continue;
        }
        size_t len = sizeof buf;
        if (c->kind == N2T_CONN_RAW && needed(c) < len)
            len = needed(c);
        ssize_t n = read_stream(c, buf, len);
        if (n == -EAGAIN || n == -EINTR)
            break;
        if (n <= 0) {
            if ((n == 0 && c->reader.buf.len) || n == -EPROTO)
                report(c, pending_op(c), -EPROTO, true);
            else if (!n)
                c->closing = true;
            else
                c->dead = true;
            break;
        }
        if (c->kind == N2T_CONN_RAW)
            frames(c, buf, n, true, &left);
        else if (n2t_buf_write(&c->input, buf, n))
            c->dead = true;
        else
            unwrap(c, &left);
    }
}

/* Dispatch, encoding or descriptor delivery can cross a lease deadline. */
static void check_output(client *c, bool delivering)
{
    n2t_server *s = c->server;
    while (delivering && s && (c->auth || c->window) && s->next_lease) {
        int64_t now = now_ms();
        if (now < s->next_lease)
            break;
        expire_leases(s, now);
    }
    /* Expiry notifications can themselves overflow a watching control's queue. */
    if (c->window && !c->auth)
        for (client *owner = c->server->clients; owner; owner = owner->next)
            if (owner->window == c->window && owner->auth && (owner->closing || owner->dead)) {
                for (room *r = c->server->rooms; r; r = r->next)
                    lost_client(r, owner);
                owner->window = 0;
            }
    if (c->desktop_id && c->auth->grant.preview_only && !output(c))
        c->dead = true;
}

static bool flush(client *c, bool writable)
{
    if (c->kind == N2T_CONN_CRYPTO)
        wrap_writer(c);
    n2t_buf *b = outbox(c);
    check_output(c, writable && b->len);
    if (b->len && !c->dead) {
        if (!writable)
            return false;
        for (unsigned i = 0; i < SHM_SLOTS; ++i) {
            publication *p = &c->snapshots[i];
            if (!p->id || p->fd < 0 || p->marker)
                continue;
            int rc = n2t_transport_send_fd(c->transport, p->fd);
            if (rc != 1) {
                if (rc != -EAGAIN && rc != -EINTR)
                    c->dead = true;
                return false;
            }
            close(p->fd);
            p->fd = -1;
            check_output(c, true);
            if (c->dead || !b->len)
                return false;
            break;
        }
        /* Expiry after descriptor delivery can shrink the queue and move later markers. */
        size_t limit = b->len;
        for (unsigned i = 0; i < SHM_SLOTS; ++i) {
            publication *p = &c->snapshots[i];
            if (p->id && p->fd >= 0 && p->marker < limit)
                limit = p->marker;
        }
        ssize_t n = n2t_transport_write(c->transport, n2t_buf_peek(b), limit);
        if (n > 0) {
            if (c->desktop || c->auth || c->window) {
                size_t end = (size_t)n == b->len ? b->len : c->partial;
                while (end < (size_t)n) {
                    n2t_header h;
                    publication *group;
                    size_t len = queued_frame_size(c, end, &h, &group);
                    if (!len) {
                        c->dead = true;
                        return false;
                    }
                    end += len;
                    if (end > (size_t)n) {
                        c->partial_opcode = h.opcode;
                        c->partial_target = h.target_id;
                    }
                }
                c->partial = end - n;
            }
            for (unsigned i = 0; i < SHM_SLOTS; ++i) {
                publication *p = &c->snapshots[i];
                if (!p->end)
                    continue;
                p->start = p->start > (size_t)n ? p->start - n : 0;
                p->end = p->end > (size_t)n ? p->end - n : 0;
                if (p->fd >= 0)
                    p->marker -= n;
                if (!p->end && !p->bytes)
                    retire_snapshot(c, p);
            }
            n2t_buf_consume(b, n);
            c->written += n;
        } else if (n == -EAGAIN || n == -EINTR)
            return false;
        else
            c->dead = true;
    }
    if (!b->len && c->closing)
        c->dead = true;
    return !c->dead && !c->closing && b->len < HIGH_WATER;
}

static void refill_view(client *c, view *v)
{
    if (v->replay_seq && c->written >= v->resume_after)
        replay_pixels(c, v);
    if (!v->replay_seq && v->dirty)
        deliver(c, v, SNAPSHOT | REFILL, NULL);
}

static void refill(client *c)
{
    if (c->desktop_pending) {
        if (c->desktop)
            desktop_scene(c);
        else if (output(c))
            desktop_event(output(c));
    }
    view *start = c->views;
    bool previews = false;
    for (view *v = c->views; v && outbox(c)->len < HIGH_WATER; v = v->next) {
        if (v->stream == c->last_preview && v->next)
            start = v->next;
        if (!v->replay_seq && !v->dirty)
            continue;
        uint16_t mode = stream_mode(c, v);
        if (!mode)
            continue;
        if (mode == N2T_VIEW_MODE_PREVIEW)
            previews = true;
        else
            refill_view(c, v);
    }
    if (!previews || replay_queued(c))
        return;
    /* Rotate after each drain so busy cards cannot starve the rest. */
    view *v = start;
    do {
        if ((v->replay_seq || v->dirty) && stream_mode(c, v) == N2T_VIEW_MODE_PREVIEW) {
            refill_view(c, v);
            if (replay_queued(c)) {
                c->last_preview = v->stream;
                break;
            }
        }
        v = v->next ? v->next : c->views;
    } while (v != start);
}

static void destroy_room(room **link)
{
    room *r = *link;
    *link = r->next;
    --r->server->num_sessions;
    if (!r->app && !r->private_id) {
        r->server->list_bytes -= 12 + (r->session->name ? strlen(r->session->name) : 0);
        changed(r, N2T_SESSION_CHANGE_EXITED, N2T_END_REASON_APP_EXIT);
    }
    for (client *c = r->server->clients; c; c = c->next) {
        forget_preview(c, r);
        if (c->capture_session == r->session->session_id) {
            failure(c, c->capture_request, N2T_OP_SESSION_CAPTURE, N2T_MGMT_CODE_NOT_FOUND);
            c->capture_request = c->capture_session = 0;
        }
    }
    free_management(r);
    n2t_session_destroy(&r->server->store, r->session->session_id);
    n2t_pubsub_free(&r->broker);
    n2t_sharing_free(&r->sharing);
    free(r);
}

static void free_client(client *c)
{
    if (c->desktop) {
        cancel_desktop(c, true);
        c->desktop->focused = false;
        for (client *p = c->server->clients; p; p = p->next)
            if (p->desktop_id == c->desktop->id)
                p->dead = true;
    }
    if (c->producer && c->producer->app)
        c->producer->app->producer = NULL;
    if (c->producer && c->producer->private_id)
        c->producer->cancelled = true;
    room **link = &c->server->rooms;
    while (*link) {
        room *r = *link;
        lost_client(r, c);
        detach(r, c, NULL, false);
        for (owned *o = r->surfaces, *next; o; o = next) {
            next = o->next;
            if (o->surface->owner_client_id == c->id)
                destroy_surface(r, o->surface);
        }
        if (r->private_id && r->cancelled && !r->surfaces) {
            for (client *v = c->server->clients; v; v = v->next)
                if (v->desktop && v->desktop->id == r->private_id)
                    detach(r, v, NULL, false);
        }
        /* The producer's disconnect may arrive after the manager's. */
        if (!reclaim_cancelled(link))
            link = &r->next;
    }
    /* One-shot control grants cannot rebind a connection-bound lease. */
    if (c->auth && c->auth->grant.control_only && !c->auth->grant.timed) {
        client *other = c->server->clients;
        while (other && other->auth != c->auth)
            other = other->next;
        if (!other) {
            c->auth->revoked = true;
            c->server->reclaim_pending = true;
        }
    }
    for (unsigned i = 0; i < SHM_SLOTS; ++i)
        retire_snapshot(c, &c->snapshots[i]);
    n2t_transport_destroy(c->transport);
    n2t_crypto_destroy(&c->crypto);
    n2t_frame_reader_free(&c->reader);
    n2t_frame_writer_free(&c->writer);
    n2t_buf_free(&c->input);
    n2t_buf_free(&c->plain);
    n2t_buf_free(&c->output);
    free(c->desktop);
    free((void *)c->name.data);
    free(c);
}

int n2t_server_add_client(n2t_server *s, n2t_transport *t, n2t_client_transport_kind kind)
{
    if (!s || !t || kind < N2T_CONN_RAW || kind > N2T_CONN_CRYPTO || n2t_transport_get_fd(t) < 0 ||
        n2t_transport_get_write_fd(t) < 0)
        return -EINVAL;
    if (s->num_clients >= s->cfg.max_clients)
        return -ENOSPC;
    client *c = calloc(1, sizeof *c);
    if (!c)
        return -ENOMEM;
    if (kind == N2T_CONN_CRYPTO &&
        (!s->encrypted ||
         n2t_crypto_handshake_init(&c->crypto, N2T_CRYPTO_SERVER, &s->key, NULL, s->psk))) {
        free(c);
        return -EINVAL;
    }
    c->server = s;
    c->transport = t;
    c->kind = kind;
    c->deadline = now_ms() + HANDSHAKE_MS;
    c->limit = N2T_MAX_PAYLOAD_LEN;
    n2t_frame_reader_init(&c->reader, N2T_HEADER_SIZE + N2T_MAX_PAYLOAD_LEN);
    n2t_frame_writer_init(&c->writer, OUTPUT_LIMIT);
    n2t_buf_init(&c->input, N2T_WS_MAX_PAYLOAD + N2T_WS_MAX_HEADER + IO_CHUNK);
    n2t_buf_init(&c->output, OUTPUT_LIMIT);
    n2t_buf_init(&c->plain, N2T_CRYPTO_MAX_CHUNK);
    c->next = s->clients;
    s->clients = c;
    ++s->num_clients;
    return 0;
}

static int load_crypto(n2t_server *s, const n2t_server_config *cfg)
{
    if (!cfg->crypto_key_path && !cfg->psk_hex)
        return 0;
    if (!cfg->crypto_key_path || !cfg->psk_hex || strlen(cfg->psk_hex) != 64 || sodium_init() < 0 ||
        sodium_hex2bin(s->psk, sizeof s->psk, cfg->psk_hex, 64, NULL, NULL, NULL))
        return -EINVAL;
    FILE *file = fopen(cfg->crypto_key_path, "rb");
    if (!file)
        return -errno;
    uint8_t data[sizeof(n2t_keypair) + 1];
    size_t n = fread(data, 1, sizeof data, file);
    int rc = ferror(file) ? -EIO : 0;
    fclose(file);
    if (n == 32)
        memcpy(s->key.sec, data, 32);
    else if (n == sizeof s->key)
        memcpy(&s->key, data, n);
    else
        rc = -EINVAL;
    sodium_memzero(data, sizeof data);
    uint8_t pub[32];
    if (rc)
        return rc;
    if (crypto_scalarmult_base(pub, s->key.sec) || (n != 32 && sodium_memcmp(pub, s->key.pub, 32)))
        return -EINVAL;
    memcpy(s->key.pub, pub, 32);
    s->encrypted = true;
    return 0;
}

n2t_server *n2t_server_create(const n2t_server_config *cfg)
{
    if (!cfg || !cfg->max_clients || !cfg->max_surfaces || cfg->max_payload_len < 10 ||
        cfg->max_payload_len > N2T_MAX_PAYLOAD_LEN) {
        errno = EINVAL;
        return NULL;
    }
    n2t_server *s = calloc(1, sizeof *s);
    if (!s)
        return NULL;
    for (int i = 0; i < 3; ++i)
        s->listener[i] = -1;
    s->wake[0] = s->wake[1] = -1;
    s->lock_fd = -1;
    s->list_bytes = 4; /* Length prefix of SESSION_LIST_REPLY. */
    s->cfg = *cfg;
#ifdef __linux__
    const char *overlap = getenv("N2T_VIDEO_OVERLAP");
    if (overlap && !strcmp(overlap, "1")) s->video_overlap = OVERLAP_HALF;
    else if (overlap && !strcmp(overlap, "adaptive")) s->video_overlap = OVERLAP_ADAPTIVE;
    else if (overlap && !strcmp(overlap, "timed")) s->video_overlap = OVERLAP_TIMED;
    else if (overlap && !strcmp(overlap, "early")) s->video_overlap = OVERLAP_EARLY;
#endif
    if (!s->cfg.max_sessions)
        s->cfg.max_sessions = 256;
    s->cfg.crypto_key_path = s->cfg.psk_hex = s->cfg.config_path = NULL;
    s->cfg.unix_path = cfg->unix_path ? strdup(cfg->unix_path) : NULL;
    s->cfg.tcp_bind = cfg->tcp_bind ? strdup(cfg->tcp_bind) : NULL;
    s->cfg.ws_bind = cfg->ws_bind ? strdup(cfg->ws_bind) : NULL;
    int rc = load_crypto(s, cfg);
    if ((cfg->unix_path && !s->cfg.unix_path) || (cfg->tcp_bind && !s->cfg.tcp_bind) ||
        (cfg->ws_bind && !s->cfg.ws_bind))
        rc = -ENOMEM;
    if (!rc && n2t_pipe(s->wake, 1))
        rc = -errno;
    if (rc) {
        n2t_server_destroy(s);
        errno = -rc;
        return NULL;
    }
    return s;
}

static bool same_socket(const char *path, const struct stat *st)
{
    struct stat now;
    return !lstat(path, &now) && S_ISSOCK(now.st_mode) && now.st_uid == geteuid() &&
           now.st_dev == st->st_dev && now.st_ino == st->st_ino;
}

static bool owns_lock(int fd, const char *path)
{
    struct stat held, current;
    return !fstat(fd, &held) && S_ISREG(held.st_mode) && held.st_uid == geteuid() &&
           held.st_size == 0 && held.st_nlink == 1 && !lstat(path, &current) &&
           current.st_dev == held.st_dev && current.st_ino == held.st_ino;
}

static void release_lock(n2t_server *s)
{
    if (s->lock_fd < 0)
        return;
    if (owns_lock(s->lock_fd, s->lock_path))
        unlink(s->lock_path);
    close(s->lock_fd);
    s->lock_fd = -1;
    free(s->lock_path);
    s->lock_path = NULL;
}

static void close_listeners(n2t_server *s)
{
    if (s->bound_path && same_socket(s->bound_path, &s->bound))
        unlink(s->bound_path);
    free(s->bound_path);
    s->bound_path = NULL;
    release_lock(s);
    for (int i = 0; i < 3; ++i) {
        if (s->listener[i] >= 0)
            close(s->listener[i]);
        s->listener[i] = -1;
    }
}

void n2t_server_destroy(n2t_server *s)
{
    if (!s)
        return;
    close_listeners(s);
    while (s->clients) {
        client *c = s->clients;
        s->clients = c->next;
        free_client(c);
    }
    while (s->rooms)
        destroy_room(&s->rooms);
    while (s->grants) {
        admission *a = s->grants;
        s->grants = a->next;
        free(a);
    }
    while (s->slots) {
        history *h = s->slots;
        s->slots = h->next;
        clear_history(h);
        close(h->dir);
        free(h);
    }
    n2t_server_config_free(&s->cfg);
    for (int i = 0; i < 2; ++i)
        if (s->wake[i] >= 0)
            close(s->wake[i]);
    free(s->pollfds);
    sodium_memzero(s, sizeof *s);
    free(s);
}

static int bind_unix(n2t_server *s, const char *path)
{
    struct stat prior;
    if (!lstat(path, &prior)) {
        if (!S_ISSOCK(prior.st_mode) || prior.st_uid != geteuid())
            return -EADDRINUSE;
        n2t_transport *probe = n2t_transport_unix_connect(path);
        if (probe) {
            n2t_transport_destroy(probe);
            return -EADDRINUSE;
        }
        if (errno != ECONNREFUSED || !same_socket(path, &prior))
            return -EADDRINUSE;
        if (unlink(path))
            return -errno;
    } else if (errno != ENOENT)
        return -errno;
    char *copy = strdup(path);
    if (!copy)
        return -ENOMEM;
    mode_t mask = umask(0077);
    int fd = n2t_transport_unix_listen(path, 128);
    umask(mask);
    if (fd < 0) {
        free(copy);
        return fd;
    }
    if (lstat(path, &s->bound) || !S_ISSOCK(s->bound.st_mode) || s->bound.st_uid != geteuid()) {
        close(fd);
        free(copy);
        return -EIO;
    }
    s->bound_path = copy;
    s->listener[0] = fd;
    return 0;
}

int n2t_server_listen_unix(n2t_server *s, const char *path)
{
    if (!s || !path)
        return -EINVAL;
    if (s->listener[0] >= 0)
        return -EALREADY;
    if (!*path)
        return -EINVAL;
    char *lock;
    if (asprintf(&lock, "%s.lock", path) < 0)
        return -ENOMEM;
    int fd = open(lock, O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK, 0600);
    if (fd < 0) {
        int rc = -errno;
        free(lock);
        return rc;
    }
    /* A previous owner may have unlinked the file between open and flock.
     * Only the holder of the currently named inode may touch the socket. */
    if (flock(fd, LOCK_EX | LOCK_NB) || !owns_lock(fd, lock)) {
        close(fd);
        free(lock);
        return -EADDRINUSE;
    }
    s->lock_fd = fd;
    s->lock_path = lock;
    int rc = bind_unix(s, path);
    if (rc)
        release_lock(s);
    return rc;
}

static int listen_net(n2t_server *s, int slot, const char *host, uint16_t port)
{
    if (!s)
        return -EINVAL;
    if (s->listener[slot] >= 0)
        return -EALREADY;
    int fd = n2t_transport_tcp_listen(host, port, 128);
    if (fd < 0)
        return fd;
    s->listener[slot] = fd;
    return 0;
}

int n2t_server_listen_tcp(n2t_server *s, const char *host, uint16_t port)
{
    return listen_net(s, 1, host, port);
}

int n2t_server_listen_ws(n2t_server *s, const char *host, uint16_t port)
{
    return listen_net(s, 2, host, port);
}

int n2t_server_listen(n2t_server *s)
{
    if (!s)
        return -EINVAL;
    for (int i = 0; i < 3; ++i)
        if (s->listener[i] >= 0)
            return -EALREADY;
    int rc = 0;
    if (s->cfg.unix_path)
        rc = n2t_server_listen_unix(s, s->cfg.unix_path);
    if (!rc && s->cfg.tcp_bind)
        rc = n2t_server_listen_tcp(s, s->cfg.tcp_bind, s->cfg.tcp_port);
    if (!rc && s->cfg.ws_bind)
        rc = n2t_server_listen_ws(s, s->cfg.ws_bind, s->cfg.ws_port);
    if (rc)
        close_listeners(s);
    return rc;
}

static int accept_clients(n2t_server *s, int slot)
{
    int fd = s->listener[slot];
    n2t_client_transport_kind kind = slot == 2                   ? N2T_CONN_WS
                                     : slot == 1 && s->encrypted ? N2T_CONN_CRYPTO
                                                                 : N2T_CONN_RAW;
    for (unsigned i = 0; i < 32; ++i) {
        n2t_transport *t = slot ? n2t_transport_tcp_accept(fd) : n2t_transport_unix_accept(fd);
        if (!t) {
            if (errno == EAGAIN || errno == EINTR || errno == ECONNABORTED)
                return 0;
            return -errno;
        }
        if (!slot && !n2t_transport_same_user(t)) {
            n2t_transport_destroy(t);
            continue;
        }
        if (n2t_server_add_client(s, t, kind))
            n2t_transport_destroy(t);
    }
    return 0;
}

int n2t_server_step(n2t_server *s, int timeout_ms)
{
    if (!s)
        return -EINVAL;
    if (s->stopped)
        return 0;
    s->shm_work = 0;
    timeout_ms = service_management(s, timeout_ms, false);
    refresh_desktops(s);
    size_t count = 4 + VIDEO_SLOTS + (size_t)s->num_clients * 2 + s->num_sessions;
    if (count > s->poll_capacity) {
        size_t capacity = count * 2;
        struct pollfd *grown = realloc(s->pollfds, capacity * sizeof *grown);
        if (!grown)
            return -ENOMEM;
        s->pollfds = grown;
        s->poll_capacity = capacity;
    }
    struct pollfd *fds = s->pollfds;
    fds[0] = (struct pollfd){s->wake[0], POLLIN, 0};
    size_t k = 1, listeners[3] = {0};
    for (int i = 0; i < 3; ++i) {
        if (s->listener[i] < 0)
            continue;
        listeners[i] = k;
        fds[k++] = (struct pollfd){s->listener[i], POLLIN, 0};
    }
    int64_t now = now_ms();
    for (client *c = s->clients; c; c = c->next) {
#ifdef __linux__
        if (s->encoders)
            for (view *v = c->views; v; v = v->next) {
                if (!v->encoder) continue;
                int64_t left = video_poll_at(v) - now;
                if (v->encoding && !v->count && !v->replay_seq)
                    fds[k++] = (struct pollfd){n2t_video_fd(v->encoder), POLLIN, 0};
                if (timeout_ms < 0 || left < timeout_ms)
                    timeout_ms = left > 0 ? (int)left : 0;
            }
#endif
        int rd = c->dead || c->closing ? -1 : n2t_transport_get_fd(c->transport);
        int output_fd = n2t_transport_get_write_fd(c->transport);
        int wr = !c->dead && outbox(c)->len ? output_fd : -1;
        /* Watch output errors while paused. An input pipe reports HUP even with events zero. */
        if (rd >= 0 && c->pressure_until)
            rd = output_fd;
        /* Slot zero belongs to the wake pipe and denotes an inactive direction. */
        c->read_slot = c->write_slot = 0;
        if (rd >= 0) {
            /* A previous turn may have drained the descriptor before yielding. */
            if (c->deferred && !c->pressure_until)
                timeout_ms = 0;
            short events = c->pressure_until ? 0 : POLLIN;
            c->read_slot = k;
            fds[k++] = (struct pollfd){rd, events, 0};
        }
        if (wr >= 0) {
            if (wr == rd) {
                c->write_slot = c->read_slot;
                fds[c->write_slot].events |= POLLOUT;
            } else {
                c->write_slot = k;
                fds[k++] = (struct pollfd){wr, POLLOUT, 0};
            }
        }
        if (c->preview_retry && wr < 0) {
            int64_t left = c->preview_retry - now;
            if (timeout_ms < 0 || left < timeout_ms)
                timeout_ms = left > 0 ? (int)left : 0;
        }
        if (c->closing && !c->deadline)
            c->deadline = now + HANDSHAKE_MS;
        if (c->deadline) {
            int64_t left = c->deadline - now;
            if (timeout_ms < 0 || left < timeout_ms)
                timeout_ms = left > 0 ? (int)left : 0;
        }
        if (c->pressure_until && (c->pressure_resized || c->pressure_epoch != s->replay_releases)) {
            timeout_ms = 0;
        } else if (c->pressure_until) {
            int64_t left = c->pressure_until - now;
            if (c->pressure_deadline - now < left)
                left = c->pressure_deadline - now;
            if (timeout_ms < 0 || left < timeout_ms)
                timeout_ms = left > 0 ? (int)left : 0;
        }
        if (c->dead || (c->closing && wr < 0))
            timeout_ms = 0;
    }
    for (room *r = s->rooms; r; r = r->next)
        if (r->app && r->app->stderr_fd >= 0)
            fds[k++] = (struct pollfd){r->app->stderr_fd, POLLIN, 0};
    int rc = poll(fds, k, timeout_ms);
    if (rc < 0)
        return errno == EINTR ? 0 : -errno;
    if (fds[0].revents) {
        s->stopped = true;
        return 0;
    }
    service_management(s, 0, true);
    refresh_desktops(s);
    now = now_ms();
    for (client *c = s->clients; c; c = c->next) {
        if (c->dead) continue;
        if (c->deadline && now >= c->deadline) {
            if (c->waiting_fd && !c->closing) {
                report(c, N2T_OP_SHM_ATTACH, -ETIMEDOUT, true);
                c->deadline = 0;
            } else
                c->dead = true;
            continue;
        }
        if (c->read_slot) {
            short closed = POLLERR | POLLNVAL | POLLHUP;
            short events = fds[c->read_slot].revents;
            if (c->pressure_until) {
                if (events & closed)
                    c->dead = true;
            } else if (c->deferred || (events & (POLLIN | closed))) {
                read_client(c);
            }
        }
        if (c->write_slot && (fds[c->write_slot].revents & (POLLERR | POLLNVAL | POLLHUP)))
            c->dead = true;
    }
    /* A previously empty queue had no POLLOUT interest. Try its first
     * write immediately, but wait for readiness on existing backlogs. */
    for (client *c = s->clients; c; c = c->next) {
#ifdef __linux__
        if (s->encoders)
            for (view *v = c->views; v; v = v->next)
                if (v->encoder) service_video(c, v);
#endif
        uint64_t written = c->written;
        c->can_refill = flush(c, !c->write_slot || (fds[c->write_slot].revents & POLLOUT));
        if (written != c->written || !outbox(c)->len)
            c->write_blocked_since = 0;
        else if (!c->write_blocked_since)
            c->write_blocked_since = now;
    }
    /* Forward input to every ready plugin before encoding more tiles. */
    for (client *c = s->clients; c; c = c->next)
        if (c->can_refill) {
            refill(c);
            if (c->preview_retry && c->preview_retry <= now && !replay_queued(c))
                c->preview_retry = 0;
        }
    service_raster_pressure(s, now);
    client **it = &s->clients;
    while (*it) {
        client *c = *it;
        if (c->dead) {
            *it = c->next;
            --s->num_clients;
            free_client(c);
        } else
            it = &c->next;
    }
    if (s->reclaim_pending)
        reclaim_admissions(s);
    rc = 0;
    for (int i = 0; i < 3 && !rc; ++i) {
        if (!listeners[i])
            continue;
        if (fds[listeners[i]].revents & POLLIN)
            rc = accept_clients(s, i);
        else if (fds[listeners[i]].revents)
            rc = -EIO;
    }
    return rc;
}

int n2t_server_run(n2t_server *s)
{
    if (!s)
        return -EINVAL;
    while (!s->stopped) {
        int rc = n2t_server_step(s, -1);
        if (rc)
            return rc;
    }
    return 0;
}

void n2t_server_stop(n2t_server *s)
{
    int saved = errno;
    if (s) {
        char byte = 1;
        ssize_t n;
        do
            n = write(s->wake[1], &byte, 1);
        while (n < 0 && errno == EINTR);
    }
    errno = saved;
}
