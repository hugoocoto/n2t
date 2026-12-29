/* Link as in check.sh with --wrap=clock_gettime. All I/O after handshake is stepped
 * synchronously so negative checks drain the same turn as positive checks. */
#define _GNU_SOURCE
#include "n2t_client.h"
#include <errno.h>
#include <libgen.h>
#include <signal.h>
#include <sodium.h>
#include <stdlib.h>
#include <sys/wait.h>
#include "n2t_server.h"
#include <assert.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define OK(x) assert((x) == 0)
#define DECODE(type)                                                                               \
    n2t_##type m;                                                                                  \
    assert(n2t_decode_##type(&m, p, len) == (int)len)
#define INPUT(d, op, type, ...)                                                                    \
    do {                                                                                           \
        uint8_t b[128];                                                                            \
        int n = n2t_encode_##type(b, sizeof b, &(n2t_##type){__VA_ARGS__});                        \
        assert(n > 0);                                                                             \
        OK(n2t_client_desktop_input(                                                               \
            (d)->out, &(n2t_desktop_input){(d)->rev, (d)->epoch, N2T_OP_##op, {b, n}}));           \
    } while (0)
enum {
    WRITER = N2T_VIEW_MODE_WRITER,
    PREVIEW = N2T_VIEW_MODE_PREVIEW,
    SPECTATOR = N2T_VIEW_MODE_SPECTATOR
};
static n2t_server *server;
static n2t_client *clients[20];
static unsigned client_count;
static int server_fd[20];

static size_t block_output(n2t_client *c)
{
    unsigned i = 0;
    while (i < client_count && clients[i] != c)
        ++i;
    assert(i < client_count);
    char bytes[4096] = {0};
    size_t filled = 0;
    ssize_t n;
    while ((n = write(server_fd[i], bytes, sizeof bytes)) > 0)
        filled += n;
    assert(n == -1 && errno == EAGAIN && filled);
    return filled;
}

static void unblock_output(n2t_client *c, size_t filled)
{
    char bytes[4096];
    while (filled) {
        ssize_t n = read(n2t_client_fd(c), bytes, filled < sizeof bytes ? filled : sizeof bytes);
        assert(n > 0);
        filled -= n;
    }
    OK(n2t_server_step(server, 0));
}

typedef struct {
    n2t_client *out, *manager;
    uint32_t blit, request, focus, streams[8], layers, nodes, frames, tiles, errors, events,
        results, code;
    uint64_t rev, epoch, seq[32], generation[16];
    uint8_t uuid[16][16];
    uint8_t preview_lease[24];
    n2t_desktop_layer layer[8];
    n2t_raster_tile tile;
    uint8_t pixel;
    bool slow, expiring, testing_stop, drawing_prompt, prompt;
    uint32_t ui_session, ui_root;
    uint32_t temporary, preview_root;
    n2t_desktop_output_size size;
    unsigned placements, expires_in;
} desktop;

typedef struct {
    n2t_client *c;
    uint32_t session, root, last, keys, text, edits, moves, cancels, scrolls, resizes, focus;
    bool ever_focused;
    uint64_t ack;
    n2t_pointer_event pointer;
    n2t_scroll_event scroll;
    unsigned scroll_sources;
    n2t_resize_event size;
    n2t_input_source source;
} app;

static void *setup(void *unused)
{
    (void)unused;
    OK(n2t_server_step(server, 2000));
    OK(n2t_server_step(server, 2000));
    return NULL;
}

static n2t_client *connect_window(n2t_grant g, uint64_t window)
{
    n2t_transport *a, *b;
    OK(n2t_transport_socketpair(&a, &b));
    if (g.view_id)
        OK(n2t_server_admit(server, a, &g));
    else if (window)
        OK(n2t_server_add_viewer(server, a, window));
    else
        OK(n2t_server_add_client(server, a, N2T_CONN_RAW));
    if (g.caps & N2T_CAP_DESKTOP_OUTPUT)
        assert(!n2t_server_desktop_ready(server, g.view_id));
    n2t_client *c = n2t_client_from_transport(b);
    assert(client_count < sizeof clients / sizeof clients[0]);
    server_fd[client_count] = n2t_transport_get_fd(a);
    clients[client_count++] = c;
    pthread_t thread;
    OK(pthread_create(&thread, NULL, setup, NULL));
    OK(n2t_client_handshake(c, g.role, g.caps, "test"));
    OK(pthread_join(thread, NULL));
    assert(n2t_client_get_info(c)->caps == g.caps);
    return c;
}

static n2t_client *connect_peer(n2t_grant g)
{
    return connect_window(g, 0);
}

static void step(n2t_client *c)
{
    OK(n2t_client_flush(c, 1000));
    for (int i = 0; i < 4; i++)
        OK(n2t_server_step(server, 0));
}

static int read_frame(n2t_client *c, n2t_header *h, const uint8_t **p, size_t *len)
{
    int rc = n2t_client_step(c, 0);
    assert(rc >= 0);
    if (!rc)
        return 0;
    int fd;
    assert(n2t_client_poll_frame(c, h, p, len, &fd) == 1 && fd == -1);
    return 1;
}

static void drain_app(app *a)
{
    n2t_header h;
    const uint8_t *p;
    size_t len;
    while (read_frame(a->c, &h, &p, &len)) {
        switch (h.opcode) {
        case N2T_OP_FRAME_ACK: {
            DECODE(frame_ack);
            assert(h.target_id == a->root);
            a->ack = m.sequence;
            break;
        }
        case N2T_OP_SESSION_CREATE: {
            DECODE(session_create);
            a->session = m.session_id;
            break;
        }
        case N2T_OP_SURFACE_CREATE: {
            DECODE(surface_create);
            a->root = m.surface_id;
            break;
        }
        case N2T_OP_SURFACE_CONFIGURE:
            break;
        case N2T_OP_RESIZE_EVENT: {
            DECODE(resize_event);
            a->resizes++;
            a->size = m;
            break;
        }
        case N2T_OP_FOCUS_EVENT: {
            DECODE(focus_event);
            a->focus = m.focused;
            a->ever_focused |= m.focused;
            break;
        }
        case N2T_OP_INPUT_SOURCE: {
            DECODE(input_source);
            a->source = m;
            a->scroll_sources += m.kind == N2T_OP_SCROLL_EVENT;
            if (!m.kind)
                a->cancels++;
            break;
        }
        case N2T_OP_CURSOR_PRESENCE:
            break;
        case N2T_OP_POINTER_EVENT: {
            DECODE(pointer_event);
            a->moves++;
            a->pointer = m;
            break;
        }
        case N2T_OP_KEY_EVENT:
            a->keys++;
            break;
        case N2T_OP_TEXT_INPUT: {
            DECODE(text_input);
            assert(m.text.len == 2 && !memcmp(m.text.data, "é", 2));
            a->text++;
            break;
        }
        case N2T_OP_TEXT_EDITING: {
            DECODE(text_editing);
            assert(m.text.len == 2 && !memcmp(m.text.data, "é", 2) && !m.start && m.length == 1);
            a->edits++;
            break;
        }
        case N2T_OP_SCROLL_EVENT: {
            DECODE(scroll_event);
            a->scroll = m;
            a->scrolls++;
            break;
        }
        default:
            fprintf(stderr, "app got %s\n", n2t_opcode_name(h.opcode));
            assert(0);
        }
        a->last = h.target_id;
    }
}

static app create(const char *name, uint64_t ui)
{
    app a = {.c = connect_peer((n2t_grant){.role = N2T_CLIENT_ROLE_PLUGIN,
                                           .caps = N2T_CAP_INPUT_CONTEXT | N2T_CAP_POINTER_SOURCE |
                                                   (ui ? 0 : N2T_CAP_SCROLL_GESTURES),
                                           .view_id = ui ? 99 + ui : 0,
                                           .desktop_view_id = ui,
                                           .desktop_ui = !!ui})};
    OK(n2t_client_session_create(a.c, name));
    step(a.c);
    drain_app(&a);
    OK(n2t_client_surface_create(a.c, a.session, 640, 480, 1));
    step(a.c);
    drain_app(&a);
    assert(a.root);
    if (!ui)
        OK(n2t_client_set_share_policy(a.c, a.session, false, N2T_RESIZE_POLICY_FIXED_SCALED));
    OK(n2t_client_frame_commit(a.c, a.root, 1));
    step(a.c);
    return a;
}

static void rows(desktop *d, n2t_bytes data)
{
    d->temporary = 0;
    while (data.len) {
        n2t_managed_info row;
        int n = n2t_decode_managed_info(&row, data.data, data.len);
        assert(n > 0 && row.session_id < 16 && row.launch_id.len == 16);
        memcpy(d->uuid[row.session_id], row.launch_id.data, 16);
        if (row.managed) {
            assert(!row.persistent);
            d->temporary = row.session_id;
            d->expiring = row.expiring;
            d->expires_in = row.expires_in;
            if (row.expiring)
                assert(!row.viewers && !row.writers);
        }
        data.data += n;
        data.len -= n;
    }
}

static void manager(desktop *d)
{
    step(d->manager);
    n2t_header h;
    const uint8_t *p;
    size_t len;
    while (read_frame(d->manager, &h, &p, &len)) {
        switch (h.opcode) {
        case N2T_OP_DESKTOP_EVENT: {
            DECODE(desktop_event);
            d->events++;
            d->size = (n2t_desktop_output_size){m.width, m.height, m.scale};
            d->placements = m.stack.len / 77;
            d->rev = m.revision;
            d->epoch = m.input_epoch;
            d->focus = m.surface_id;
            memset(d->generation, 0, sizeof d->generation);
            while (m.sources.len) {
                n2t_desktop_source s;
                int n = n2t_decode_desktop_source(&s, m.sources.data, m.sources.len);
                assert(n == 40 && s.surface_id < 16 && s.session_id < 16);
                if (s.session_id == d->temporary)
                    d->preview_root = s.surface_id;
                if (d->testing_stop) {
                    d->ui_session = s.session_id;
                    d->ui_root = s.surface_id;
                }
                d->generation[s.surface_id] = s.generation;
                memcpy(d->uuid[s.session_id], s.launch_id.data, 16);
                m.sources.data += n;
                m.sources.len -= n;
            }
            break;
        }
        case N2T_OP_DESKTOP_RESULT: {
            DECODE(desktop_result);
            assert(m.revision > d->rev);
            d->results++;
            break;
        }
        case N2T_OP_MGMT_ERROR: {
            DECODE(mgmt_error);
            d->code = m.code;
            break;
        }
        case N2T_OP_SESSION_SNAPSHOT: {
            DECODE(session_snapshot);
            rows(d, m.sessions);
            break;
        }
        case N2T_OP_SESSION_VIEW_REPLY: {
            DECODE(session_view_reply);
            n2t_managed_info r;
            assert(n2t_decode_managed_info(&r, m.row.data, m.row.len) == (int)m.row.len);
            if (m.mode == PREVIEW) {
                assert(m.lease.len == sizeof d->preview_lease);
                memcpy(d->preview_lease, m.lease.data, m.lease.len);
                if (!r.managed)
                    assert(!r.viewers && !r.writers);
            }
            break;
        }
        case N2T_OP_SESSION_RELEASED: {
            DECODE(session_released);
            assert(m.request_id == d->request && !m.ended);
            break;
        }
        default:
            fprintf(stderr, "manager got %s\n", n2t_opcode_name(h.opcode));
            assert(0);
        }
    }
}

static void output(desktop *d)
{
    step(d->out);
    n2t_header h;
    const uint8_t *p;
    size_t len;
    while (read_frame(d->out, &h, &p, &len)) {
        switch (h.opcode) {
        case N2T_OP_DESKTOP_SCENE: {
            DECODE(desktop_scene);
            if (d->testing_stop) {
                d->rev = m.revision;
                d->epoch = m.input_epoch;
            }
            d->layers = d->nodes = 0;
            while (m.layers.len) {
                assert(d->layers < 8);
                int n =
                    n2t_decode_desktop_layer(&d->layer[d->layers++], m.layers.data, m.layers.len);
                assert(n == 40);
                m.layers.data += n;
                m.layers.len -= n;
            }
            while (m.nodes.len) {
                n2t_desktop_node node;
                int n = n2t_decode_desktop_node(&node, m.nodes.data, m.nodes.len);
                assert(n == 44 && d->nodes < 8 && node.stream_id < 32);
                d->streams[d->nodes++] = node.stream_id;
                m.nodes.data += n;
                m.nodes.len -= n;
            }
            break;
        }
        case N2T_OP_FRAME_COMMIT: {
            DECODE(frame_commit);
            unsigned i = 0;
            while (i < d->nodes && d->streams[i] != h.target_id)
                i++;
            assert(i < d->nodes);
            d->seq[h.target_id] = m.sequence;
            d->frames++;
            d->prompt = d->drawing_prompt;
            if (!d->slow && !d->prompt)
                OK(n2t_client_frame_ack(d->out, h.target_id, m.sequence, d->testing_stop ? 3 : 1));
            break;
        }
        case N2T_OP_DRAW_LIST: {
            DECODE(draw_list);
            if (d->testing_stop) {
                d->drawing_prompt = memmem(m.commands.data, m.commands.len, "Stop ", 5) != NULL;
                break;
            }
            if (!m.commands.len) {
                d->blit = 0;
                break;
            }
            n2t_draw_blit_surface blit;
            assert(n2t_decode_draw_blit_surface(&blit, m.commands.data, m.commands.len) == 34);
            d->blit = blit.source_id;
            break;
        }
        case N2T_OP_RASTER_TILE: {
            DECODE(raster_tile);
            d->tiles++;
            assert(m.pixels.len);
            d->pixel = m.pixels.data[0];
            d->tile = m;
            break;
        }
        case N2T_OP_ERROR:
            d->errors++;
            break;
        default:
            fprintf(stderr, "output got %s\n", n2t_opcode_name(h.opcode));
            assert(0);
        }
    }
    step(d->out);
}

static n2t_client *bind_manager(uint64_t id, uint64_t output_id, bool ro, uint32_t scope)
{
    return connect_peer(
        (n2t_grant){.view_id = id,
                    .desktop_view_id = output_id,
                    .session_id = scope,
                    .role = N2T_CLIENT_ROLE_PLUGIN,
                    .caps = N2T_CAP_DESKTOP_LAYOUT | N2T_CAP_SESSION_LIST | N2T_CAP_SESSION_VIEW,
                    .raw = true,
                    .writer = !ro});
}

static desktop scoped_output(uint64_t id, bool ro, uint32_t scope)
{
    desktop d = {0};
    d.out = connect_peer((n2t_grant){
        .view_id = id,
        .session_id = scope,
        .role = ro ? N2T_CLIENT_ROLE_SPECTATOR : N2T_CLIENT_ROLE_VIEWER,
        .caps = N2T_CAP_DESKTOP_OUTPUT | N2T_CAP_DRAW_LIST | N2T_CAP_RASTER_TILE |
                N2T_CAP_COMPOSE | N2T_CAP_SCROLL_GESTURES,
        .writer = !ro,
        .raw = true});
    step(d.out);
    assert(n2t_server_desktop_ready(server, id));
    d.manager = bind_manager(id + 10, id, ro, scope);
    manager(&d);
    assert(d.events == 1 && d.rev == 1);
    OK(n2t_client_desktop_output_size(d.out, &(n2t_desktop_output_size){1000, 600, 1.25f}));
    INPUT((&d), FOCUS_EVENT, focus_event, 1);
    output(&d);
    OK(n2t_client_session_list_managed(d.manager, &(n2t_session_list_managed){++d.request}));
    manager(&d);
    assert(!d.layers && !d.focus);
    return d;
}

static desktop bind_output(uint64_t id, bool ro)
{
    return scoped_output(id, ro, 0);
}

static void attach(desktop *d, app a, int mode)
{
    OK(n2t_client_session_attach_managed(
        d->manager,
        &(n2t_session_attach_managed){++d->request, a.session, {d->uuid[a.session], 16}, mode}));
    manager(d);
    output(d);
    assert(d->generation[a.root]);
}

static n2t_desktop_placement place(desktop *d, app a, int mode, int x, unsigned w)
{
    return (n2t_desktop_placement){a.root,
                                   a.session,
                                   {d->uuid[a.session], 16},
                                   a.root,
                                   d->generation[a.root],
                                   x,
                                   0,
                                   w,
                                   600,
                                   x,
                                   0,
                                   w,
                                   600,
                                   mode,
                                   0,
                                   0,
                                   0};
}

static void layout(desktop *d, n2t_desktop_placement *stack, unsigned count, unsigned focus,
                   bool press, int error)
{
    uint8_t b[512];
    int n = 0;
    for (unsigned i = 0; i < count; i++) {
        int k = n2t_encode_desktop_placement(b + n, sizeof b - n, stack + i);
        assert(k == 77);
        n += k;
    }
    uint64_t rev = d->rev;
    unsigned results = d->results;
    d->code = 0;
    OK(n2t_client_desktop_set_layout(
        d->manager, &(n2t_desktop_set_layout){
                        ++d->request, d->rev, press, focus, focus, d->generation[focus], {b, n}}));
    manager(d);
    output(d);
    if (d->code != (unsigned)error)
        fprintf(stderr, "layout code %u expected %d\n", d->code, error);
    assert(d->code == (unsigned)error && d->results == results + !error);
    if (error)
        assert(rev == d->rev);
    else
        assert(d->layers == count && d->focus == focus);
}

static void queue_tile(app a, unsigned seq, unsigned x)
{
    uint8_t pixel[] = {seq, 2, 3, 255};
    OK(n2t_client_send_raster_tile(
        a.c, a.root, &(n2t_raster_tile){x, 2, 1, 1, N2T_PIXEL_FORMAT_RGBA8, 4, {pixel, 4}}, 0));
    OK(n2t_client_frame_commit(a.c, a.root, seq));
}

static void tile(app a, unsigned seq, unsigned x)
{
    queue_tile(a, seq, x);
    step(a.c);
}

static struct timespec preview_clock;
static bool preview_clock_frozen;
int __real_clock_gettime(clockid_t, struct timespec *);
int __wrap_clock_gettime(clockid_t id, struct timespec *t)
{
    if (preview_clock_frozen && id == CLOCK_MONOTONIC) {
        *t = preview_clock;
        return 0;
    }
    return __real_clock_gettime(id, t);
}

static int catalog(void *ctx, bool refresh, n2t_string priority, uint64_t *generation,
                   const n2t_catalog_item **items, uint32_t *count)
{
    (void)ctx;
    (void)refresh;
    (void)priority;
    static const n2t_catalog_item item = {.plugin_id = {"demo", 4},
                                          .state = N2T_CATALOG_STATE_SELECTED};
    *items = &item;
    *count = 1;
    *generation = 1;
    return 0;
}

static int spawn(void *ctx, const n2t_session_launch *q, uint32_t id, int fd, pid_t *pid, int *stderr_fd)
{
    (void)stderr_fd;
    (void)ctx;
    (void)q;
    *pid = fork();
    assert(*pid >= 0);
    if (*pid)
        return 0;
    alarm(15);
    app a = {.c = n2t_client_from_transport(n2t_transport_unix_from_fd(dup(fd)))};
    OK(n2t_client_handshake(a.c, N2T_CLIENT_ROLE_PLUGIN, 0, "temporary"));
    OK(n2t_client_session_attach(a.c, id, false));
    OK(n2t_client_surface_create(a.c, id, 640, 480, 1));
    assert(n2t_client_step(a.c, 2000) == 1);
    drain_app(&a);
    assert(a.root);
    OK(n2t_client_frame_commit(a.c, a.root, 1));
    OK(n2t_client_flush(a.c, 1000));
    for (;;)
        pause();
}

static void snapshot(desktop *d)
{
    OK(n2t_client_session_list_managed(d->manager, &(n2t_session_list_managed){++d->request}));
    manager(d);
}

static void legacy_preview(desktop *d, app card)
{
    n2t_client *control = connect_peer((n2t_grant){.view_id = 61, .raw = true,
        .role = N2T_CLIENT_ROLE_ADMIN, .control_only = true, .preview_only = true,
        .caps = N2T_CAP_SESSION_VIEW});
    OK(n2t_server_present(server, n2t_client_get_info(control)->client_id, 61));
    n2t_header h;
    const uint8_t *p;
    size_t len;
    uint32_t ids[] = {card.session, d->temporary};
    for (unsigned i = 0; i < 2; i++) {
        OK(n2t_client_session_attach_managed(control, &(n2t_session_attach_managed){
            i + 1, ids[i], {d->uuid[ids[i]], 16}, PREVIEW}));
        step(control);
        assert(read_frame(control, &h, &p, &len) && h.opcode == N2T_OP_SESSION_VIEW_REPLY);
    }
    OK(n2t_client_surface_create(card.c, card.session, 80, 60, 1));
    step(card.c);
    drain_app(&card);
    assert(!read_frame(control, &h, &p, &len));

    n2t_client *picker = connect_window((n2t_grant){.role = N2T_CLIENT_ROLE_SPECTATOR}, 61);
    OK(n2t_client_session_attach(picker, d->temporary, true));
    step(picker);
    bool committed = false;
    while (read_frame(picker, &h, &p, &len)) {
        assert(h.opcode != N2T_OP_ERROR);
        if (h.opcode == N2T_OP_FRAME_COMMIT) {
            DECODE(frame_commit);
            assert(h.target_id == d->preview_root);
            OK(n2t_client_frame_ack(picker, h.target_id, m.sequence, 1));
            committed = true;
        }
    }
    assert(committed);
    /* A spectator can publish cursor presence. A preview has no sharing membership. */
    OK(n2t_client_send_pointer(picker, d->preview_root, &(n2t_pointer_event){0}));
    OK(n2t_client_session_detach(picker, d->temporary));
    step(picker);
    assert(read_frame(picker, &h, &p, &len) && h.opcode == N2T_OP_ERROR);
    DECODE(error);
    assert(m.failed_opcode == N2T_OP_POINTER_EVENT);
    assert(!read_frame(picker, &h, &p, &len));
    for (int revoke = 0; revoke < 2; ++revoke) {
        size_t filled = revoke ? block_output(picker) : 0;
        OK(n2t_client_session_list(picker));
        if (revoke)
            OK(n2t_client_session_attach(picker, d->temporary, true));
        step(picker);
        if (revoke) {
            n2t_server_revoke(server, 61);
            unblock_output(picker, filled);
        }
        assert(read_frame(picker, &h, &p, &len) && h.opcode == N2T_OP_SESSION_LIST_REPLY);
        n2t_session_list_reply list;
        assert(n2t_decode_session_list_reply(&list, p, len) == (int)len);
        bool raw = false, managed = false;
        while (list.sessions.len) {
            n2t_session_info row;
            int n = n2t_decode_session_info(&row, list.sessions.data, list.sessions.len);
            assert(n > 0);
            raw |= row.session_id == card.session;
            managed |= row.session_id == d->temporary;
            list.sessions.data += n;
            list.sessions.len -= n;
        }
        assert(raw && managed == !revoke && !read_frame(picker, &h, &p, &len));
    }
}

static void launch_target(desktop *d)
{
    n2t_client *owner = connect_peer((n2t_grant){.view_id = 60,
        .role = N2T_CLIENT_ROLE_ADMIN, .writer = true,
        .caps = N2T_CAP_SESSION_VIEW | N2T_CAP_SESSION_LAUNCH});
    OK(n2t_client_session_launch(owner, &(n2t_session_launch){
        1, 1, {"demo", 4}, {"temporary", 9}, {0}, {"/", 1}, 0, 0, 0, WRITER, 30}));
    step(owner);
    for (int i = 0; i < 100 && !n2t_client_step(owner, 0); i++)
        OK(n2t_server_step(server, 20));
    snapshot(d);
    assert(d->temporary && !d->expiring);
}

static void preview_expiry(desktop *d, app card)
{
    launch_target(d);
    OK(n2t_client_session_attach_managed(d->manager, &(n2t_session_attach_managed){
        ++d->request, d->temporary, {d->uuid[d->temporary], 16}, PREVIEW}));
    manager(d);
    assert(d->preview_root);
    n2t_desktop_placement preview = place(d, (app){.root = d->preview_root,
                                                  .session = d->temporary}, PREVIEW, 0, 100);
    layout(d, &preview, 1, 0, true, 0);
    OK(__real_clock_gettime(CLOCK_MONOTONIC, &preview_clock));
    preview_clock_frozen = true;
    n2t_server_revoke(server, 60);
    snapshot(d);
    output(d);
    assert(d->temporary && d->expiring && d->expires_in == 30 && d->layers == 1 && !d->focus);
    legacy_preview(d, card);
    preview_clock.tv_sec += 29;
    snapshot(d);
    output(d);
    assert(d->temporary && d->expiring && d->expires_in == 1 && d->layers == 1);
    /* Keep consuming scenes while the unread manager backs up past HIGH_WATER. */
    for (int i = 0; i < 100; i++) {
        for (int j = 0; j < 100; j++)
            OK(n2t_client_desktop_output_size(d->out, &(n2t_desktop_output_size){900 + j, 600, 1}));
        output(d);
    }
    preview_clock.tv_sec++;
    output(d);
    assert(!d->layers); /* The preview expires at 30 seconds even if reaping takes longer. */
    for (int i = 0; i < 100; i++) {
        if (d->placements)
            manager(d);
        else
            snapshot(d);
        output(d);
        if (!d->placements && !d->temporary)
            break;
        /* Give the child CPU time and advance the next nonblocking reap deadline. */
        usleep(20000);
        preview_clock.tv_nsec += 20000000;
        if (preview_clock.tv_nsec >= 1000000000) {
            preview_clock.tv_nsec -= 1000000000;
            preview_clock.tv_sec++;
        }
    }
    assert(!d->placements && !d->temporary && !d->generation[d->preview_root] && !d->layers);
    preview_clock_frozen = false;
}

static void start_server(void)
{
    n2t_server_config cfg;
    OK(n2t_server_config_defaults(&cfg));
    server = n2t_server_create(&cfg);
    n2t_server_config_free(&cfg);
    assert(server);
    n2t_server_set_supervisor(server, &(n2t_supervisor){.catalog = catalog, .spawn = spawn});
}

static void shutdown_server(void)
{
    while (client_count)
        n2t_client_destroy(clients[--client_count]);
    n2t_server_destroy(server);
}

static void scoped_previews(void)
{
    start_server();
    app a[] = {create("left", 0), create("right", 0)};
    desktop d[2], observer[2] = {0};
    for (unsigned i = 0; i < 2; ++i) {
        unsigned other = 1 - i;
        d[i] = scoped_output(i + 1, false, a[i].session);
        assert(!sodium_is_zero(d[i].uuid[a[i].session], 16));
        assert(sodium_is_zero(d[i].uuid[a[other].session], 16));
        n2t_grant grant = {
            .view_id = 20 + i, .desktop_view_id = i + 1,
            .role = N2T_CLIENT_ROLE_PLUGIN, .preview_only = true, .raw = true,
            .caps = N2T_CAP_SESSION_LIST | N2T_CAP_SESSION_WATCH | N2T_CAP_SESSION_VIEW};
        n2t_transport *server_end, *peer_end;
        OK(n2t_transport_socketpair(&server_end, &peer_end));
        assert(n2t_server_admit(server, server_end, &grant) == -EACCES);
        grant.session_id = a[other].session;
        assert(n2t_server_admit(server, server_end, &grant) == -EACCES);
        n2t_transport_destroy(server_end);
        n2t_transport_destroy(peer_end);
        grant.session_id = a[i].session;
        observer[i].manager = connect_peer(grant);
        OK(n2t_client_session_watch(observer[i].manager, &(n2t_session_watch){1, 1}));
        manager(&observer[i]);
        assert(!memcmp(observer[i].uuid[a[i].session], d[i].uuid[a[i].session], 16));
        assert(sodium_is_zero(observer[i].uuid[a[other].session], 16));
        attach(&d[i], a[i], PREVIEW);
        n2t_desktop_placement card = place(&d[i], a[i], PREVIEW, 0, 500);
        layout(&d[i], &card, 1, 0, true, 0);
    }
    create("third", 0);
    for (unsigned i = 0; i < 2; ++i) {
        unsigned other = 1 - i;
        app foreign = a[other];
        OK(n2t_client_session_attach_managed(observer[i].manager, &(n2t_session_attach_managed){
            2, foreign.session, {d[other].uuid[foreign.session], 16}, PREVIEW}));
        manager(&observer[i]); /* Also rejects any foreign WATCH event. */
        assert(observer[i].code == N2T_MGMT_CODE_NOT_FOUND);
        n2t_client *peer = observer[i].manager;
        OK(n2t_client_session_renew(peer, &(n2t_session_renew){
            3, a[i].session, {d[i].uuid[a[i].session], 16},
            {d[other].preview_lease, sizeof d[other].preview_lease}, PREVIEW}));
        manager(&observer[i]);
        assert(observer[i].code == N2T_MGMT_CODE_LEASE_GONE);
        OK(n2t_client_session_attach_managed(peer, &(n2t_session_attach_managed){
            4, a[i].session, {d[i].uuid[a[i].session], 16}, PREVIEW}));
        step(peer);
        n2t_header h;
        const uint8_t *p;
        size_t len;
        assert(read_frame(peer, &h, &p, &len) && h.opcode == N2T_OP_SESSION_VIEW_REPLY);
        assert(read_frame(peer, &h, &p, &len) && h.opcode == N2T_OP_SURFACE_CONFIGURE &&
               h.target_id == a[i].root);
        assert(read_frame(peer, &h, &p, &len) && h.opcode == N2T_OP_SURFACE_TITLE);
        assert(read_frame(peer, &h, &p, &len) && h.opcode == N2T_OP_FRAME_COMMIT &&
               h.target_id == a[i].root);
        n2t_desktop_placement card = place(&d[other], foreign, PREVIEW, 0, 500);
        layout(&d[i], &card, 1, 0, true, N2T_MGMT_CODE_NOT_FOUND);
    }
    desktop all = bind_output(3, false);
    for (unsigned i = 0; i < 2; ++i)
        assert(!memcmp(all.uuid[a[i].session], d[i].uuid[a[i].session], 16));

    size_t filled = block_output(d[0].out);
    tile(a[0], 2, 1);
    n2t_server_revoke(server, 1);
    unblock_output(d[0].out, filled);
    char byte;
    assert(read(n2t_client_fd(d[0].out), &byte, 1) == 0);
    assert(read(n2t_client_fd(observer[0].manager), &byte, 1) == 0);
    tile(a[1], 2, 1);
    for (int i = 0; i < 40 && d[1].frames < 2; ++i)
        output(&d[1]);
    assert(d[1].frames == 2 && d[1].seq[d[1].streams[0]] == 2);
    shutdown_server();
}

static void release_preview(void)
{
    start_server();
    desktop d = bind_output(1, false);
    /* Newer clients dispatch first, queuing both commits before the manager releases. */
    app main = create("main", 0), card = create("card", 0);
    snapshot(&d);
    attach(&d, main, WRITER);
    attach(&d, card, PREVIEW);
    n2t_desktop_placement stack[] = {place(&d, main, WRITER, 0, 500),
                                     place(&d, card, PREVIEW, 500, 500)};
    layout(&d, stack, 2, main.root, true, 0);
    uint32_t live = d.layer[0].root_stream_id, preview = d.layer[1].root_stream_id;
    assert(d.seq[live] == 1 && d.seq[preview] == 1);
    queue_tile(card, 2, 1);
    OK(n2t_client_frame_commit(main.c, main.root, 2));
    OK(n2t_client_flush(card.c, 1000));
    OK(n2t_client_flush(main.c, 1000));
    OK(n2t_client_session_release(d.manager, &(n2t_session_release){
        .request_id = ++d.request, .session_id = card.session, .launch_id = {d.uuid[card.session], 16},
        .lease = {d.preview_lease, sizeof d.preview_lease}, .reason = N2T_RELEASE_REASON_CLOSE}));
    manager(&d);
    assert(n2t_server_desktop_ready(server, 1));
    output(&d);
    assert(d.layers == 1 && d.nodes == 1 && d.streams[0] == live && d.focus == main.root);
    assert(d.seq[live] == 2 && d.seq[preview] == 1);
    tile(card, 3, 1);
    output(&d);
    assert(d.frames == 3 && !d.tiles && !d.errors);
    shutdown_server();
}

static bool consume_key(void *ctx, uint64_t id, uint16_t op, const uint8_t *data, size_t len,
                        n2t_string program, bool readonly)
{
    assert(id == 1 && data && len && program.len == 3 && !memcmp(program.data, "raw", 3));
    unsigned *count = ctx;
    ++*count;
    return !readonly && op == N2T_OP_KEY_EVENT;
}

static void spectator_ui(void)
{
    start_server();
    app shared = create("shared", 0);
    desktop d = bind_output(1, true);
    assert(!n2t_server_desktop_ready(NULL, 1));
    assert(!n2t_server_desktop_ready(server, 0));
    assert(!n2t_server_desktop_ready(server, 11));
    attach(&d, shared, SPECTATOR);
    app ui = create("overview", 1);
    manager(&d);
    n2t_desktop_placement stack[] = {place(&d, shared, SPECTATOR, 0, 1000),
                                     place(&d, ui, WRITER, 350, 300)};
    stack[1].overlay = 1;
    layout(&d, stack, 2, ui.root, true, 0);
    unsigned routed = 0;
    n2t_server_set_supervisor(server, &(n2t_supervisor){.context = &routed, .desktop_input = consume_key});
    INPUT((&d), KEY_EVENT, key_event, 4, 0, N2T_KEY_ACTION_PRESS);
    INPUT((&d), TEXT_INPUT, text_input, {"é", 2});
    INPUT((&d), TEXT_EDITING, text_editing, {"é", 2}, 0, 1);
    INPUT((&d), SCROLL_EVENT, desktop_scroll, 500, 300, 0, 1, 0);
    INPUT((&d), POINTER_EVENT, pointer_event, 500, 300, 1, N2T_POINTER_ACTION_PRESS, 0);
    output(&d);
    drain_app(&ui);
    assert(!routed);
    assert(!d.errors && ui.keys == 1 && ui.text == 1 && ui.edits == 1 && ui.scrolls == 1 &&
           ui.moves == 1);

    INPUT((&d), SCROLL_EVENT, desktop_scroll, 500, 300, 0, 0, N2T_SCROLL_PINCH_BEGIN | N2T_MODIFIER_CTRL);
    INPUT((&d), SCROLL_EVENT, desktop_scroll, 500, 300, 0, .5f, N2T_SCROLL_PINCH_UPDATE | N2T_MODIFIER_CTRL);
    INPUT((&d), SCROLL_EVENT, desktop_scroll, 500, 300, 0, 0, N2T_SCROLL_PINCH_END | N2T_MODIFIER_CTRL);
    output(&d);
    drain_app(&ui);
    assert(!d.errors && ui.scrolls == 2 && ui.scroll_sources == 2 &&
           ui.scroll.modifiers == N2T_MODIFIER_CTRL && ui.scroll.dy == .5f);

    /* Remove the focused UI while it holds pointer capture and a key. */
    layout(&d, stack, 1, 0, true, 0);
    layout(&d, stack, 1, shared.root, true, N2T_MGMT_CODE_DENIED);
    stack[0].mode = WRITER;
    layout(&d, stack, 1, shared.root, true, N2T_MGMT_CODE_DENIED);
    INPUT((&d), POINTER_EVENT, pointer_event, 500, 300, 1, N2T_POINTER_ACTION_RELEASE, 0);
    INPUT((&d), POINTER_EVENT, pointer_event, 500, 300, 1, N2T_POINTER_ACTION_PRESS, 0);
    INPUT((&d), KEY_EVENT, key_event, 5, 0, N2T_KEY_ACTION_PRESS);
    INPUT((&d), TEXT_INPUT, text_input, {"é", 2});
    INPUT((&d), TEXT_EDITING, text_editing, {"é", 2}, 0, 1);
    INPUT((&d), SCROLL_EVENT, desktop_scroll, 500, 300, 0, 1, 0);
    output(&d);
    drain_app(&shared);
    assert(routed == 2);
    assert(!shared.keys && !shared.text && !shared.edits && !shared.scrolls && !shared.moves &&
           !shared.cancels && !shared.ever_focused && !shared.resizes);
    n2t_server_revoke(server, 1);
    assert(!n2t_server_desktop_ready(server, 1));
    shutdown_server();
}

static n2t_transport *admit_plugin(n2t_grant grant)
{
    n2t_transport *a, *b;
    OK(n2t_transport_socketpair(&a, &b));
    grant.role = N2T_CLIENT_ROLE_PLUGIN;
    OK(n2t_server_admit(server, a, &grant));
    return b;
}

static void admission_churn(void)
{
    start_server();
    for (int i = 0; i < 100; ++i) {
        bind_output(1, false);
        n2t_transport *ui = admit_plugin((n2t_grant){
            .view_id = 12, .desktop_view_id = 1, .desktop_ui = true});
        n2t_server_revoke(server, 1);
        n2t_server_revoke(server, 11);
        OK(n2t_server_step(server, 0));
        n2t_server_revoke(server, 12); /* Already disconnected with the output. */
        n2t_transport_destroy(ui);
        while (client_count)
            n2t_client_destroy(clients[--client_count]);
    }
    app a = create("shared", 0);
    desktop d = bind_output(1, false);
    attach(&d, a, WRITER);
    n2t_grant g = {.view_id = 13, .desktop_view_id = 1, .role = N2T_CLIENT_ROLE_PLUGIN};
    n2t_transport *peer = admit_plugin(g);
    n2t_server_desktop_handoff(server, 1, a.session, 13);
    n2t_server_revoke(server, 13);
    OK(n2t_server_step(server, 0));
    n2t_transport_destroy(peer);
    n2t_transport *t;
    OK(n2t_transport_socketpair(&t, &peer));
    assert(n2t_server_admit(server, t, &g) == -EACCES);
    n2t_server_desktop_handoff(server, 1, a.session, 0);
    OK(n2t_server_step(server, 0));
    OK(n2t_server_admit(server, t, &g));
    n2t_transport_destroy(peer);
    shutdown_server();
}

static void tap(desktop *d, unsigned key, unsigned mods)
{
    INPUT(d, KEY_EVENT, key_event, key, mods, N2T_KEY_ACTION_PRESS);
    INPUT(d, KEY_EVENT, key_event, key, mods, N2T_KEY_ACTION_RELEASE);
}

static void wait_ui(desktop *d, bool prompt)
{
    for (int i = 0; i < 250; i++) {
        OK(n2t_server_step(server, 10));
        output(d);
        assert(!d->errors);
        if (d->frames && d->prompt == prompt) return;
    }
    assert(0);
}

static void stop_confirmation(const char *dir, bool picker)
{
    start_server();
    desktop d = bind_output(1, false);
    launch_target(&d);
    uint32_t target = d.temporary;
    desktop observer = {.manager = connect_peer((n2t_grant){
        .view_id = 20, .role = N2T_CLIENT_ROLE_ADMIN, .caps = N2T_CAP_SESSION_LIST})};
    n2t_transport *ui = admit_plugin((n2t_grant){
        .view_id = 21, .desktop_view_id = 1, .desktop_ui = true});
    n2t_transport *mgr = admit_plugin((n2t_grant){
        .view_id = 22, .writer = true, .stop = true, .raw = true,
        .desktop_view_id = picker ? 1 : 0,
        .caps = N2T_CAP_SESSION_MANAGE | N2T_CAP_SESSION_LIST | N2T_CAP_SESSION_WATCH |
                N2T_CAP_SESSION_VIEW | N2T_CAP_DESKTOP_LAYOUT});
    pid_t pid = fork();
    assert(pid >= 0);
    if (!pid) {
        alarm(10);
        OK(chdir(dir));
        char endpoint[40], producer[16], manager[16], id[16], uuid[33];
        int a = dup(n2t_transport_get_fd(mgr)), b = dup(n2t_transport_get_fd(ui));
        assert(a >= 0 && b >= 0);
        if (picker) {
            snprintf(endpoint, sizeof endpoint, "fd:%d,%d", a, b);
            execl("./n2t-picker", "n2t-picker", "running", endpoint, (char *)NULL);
        } else {
            snprintf(manager, sizeof manager, "%d", a);
            snprintf(producer, sizeof producer, "%d", b);
            snprintf(id, sizeof id, "%u", target);
            sodium_bin2hex(uuid, sizeof uuid, d.uuid[target], 16);
            OK(setenv("XDG_CONFIG_HOME", "/nonexistent", 1));
            execl("./n2t-commands", "n2t-commands", "--context", "picker", "--fd", producer,
                  "--manager-fd", manager, "--target", id, "--launch-id", uuid, (char *)NULL);
        }
        perror(picker ? "./n2t-picker" : "./n2t-commands");
        _exit(127);
    }
    n2t_transport_destroy(ui);
    n2t_transport_destroy(mgr);
    d.testing_stop = true;
    if (!picker) {
        for (int i = 0; i < 250 && !d.ui_root; i++) {
            OK(n2t_server_step(server, 10));
            manager(&d);
        }
        assert(d.ui_root);
        app panel = {.session = d.ui_session, .root = d.ui_root};
        n2t_desktop_placement overlay = place(&d, panel, WRITER, 0, 1000);
        overlay.overlay = overlay.modal = 1;
        layout(&d, &overlay, 1, panel.root, false, 0);
    }
    wait_ui(&d, false);
    tap(&d, 76, N2T_MODIFIER_CTRL);
    wait_ui(&d, true);
    /* Esc's redraw proves the plugin processed Y before the ACK. */
    tap(&d, 28, 0);
    tap(&d, 41, 0);
    wait_ui(&d, false);
    snapshot(&observer);
    assert(observer.temporary == target);

    tap(&d, 76, N2T_MODIFIER_CTRL);
    wait_ui(&d, true);
    OK(n2t_client_frame_ack(d.out, d.streams[0], d.seq[d.streams[0]], 1));
    tap(&d, 28, 0);
    output(&d);
    for (int i = 0; i < 250 && observer.temporary; i++) {
        OK(n2t_server_step(server, 10));
        snapshot(&observer);
    }
    assert(!observer.temporary);
    OK(kill(pid, SIGTERM));
    assert(waitpid(pid, NULL, 0) == pid);
    shutdown_server();
}

int main(int argc, char **argv)
{
    assert(argc == 1);
    const char *dir = dirname(argv[0]);
    admission_churn();
    scoped_previews();
    release_preview();
    spectator_ui();
    stop_confirmation(dir, false);
    stop_confirmation(dir, true);
    uint8_t golden[24];
    assert(n2t_encode_header(golden, 12, &(n2t_header){12, N2T_OP_DESKTOP_OUTPUT_SIZE, 0, 0}) ==
           12);
    assert(n2t_encode_desktop_output_size(golden + 12, 12,
                                          &(n2t_desktop_output_size){1000, 600, 1.25f}) == 12);
    assert(
        !memcmp(golden, "\x0c\0\0\0\x01\x07\0\0\0\0\0\0\xe8\x03\0\0\x58\x02\0\0\0\0\xa0\x3f", 24));
    start_server();
    app a = create("one", 0), b = create("two", 0), card = create("preview", 0);
    desktop x = bind_output(1, false), y = bind_output(2, false), z = bind_output(3, true);
    OK(n2t_client_desktop_output_size(x.out, &(n2t_desktop_output_size){1000, 600, NAN}));
    output(&x);
    assert(x.errors == 1);
    attach(&x, a, WRITER);
    attach(&x, b, WRITER);
    OK(n2t_client_set_share_policy(card.c, card.session, false, N2T_RESIZE_POLICY_ACTIVE_CLIENT));
    step(card.c);
    attach(&x, card, PREVIEW);
    attach(&y, a, WRITER);
    attach(&z, a, SPECTATOR);
    uint8_t pending[4] = {1, 2, 3, 255};
    OK(n2t_client_send_raster_tile(
        a.c, a.root, &(n2t_raster_tile){1, 2, 1, 1, N2T_PIXEL_FORMAT_RGBA8, 4, {pending, 4}}, 0));
    step(a.c);
    n2t_desktop_placement split[] = {place(&x, a, WRITER, 0, 500), place(&x, b, WRITER, 500, 500)};
    layout(&x, split, 2, b.root, false, 0);
    assert(a.session != b.session && x.seq[x.streams[0]] == 1 && x.seq[x.streams[1]] == 1);
    assert(!x.tiles && x.nodes == 2 && x.frames == 2 && x.layer[1].content_x == 500);
    INPUT((&x), POINTER_EVENT, pointer_event, 250, 300, 1, N2T_POINTER_ACTION_PRESS, 0);
    output(&x);
    drain_app(&a);
    assert(!a.moves);
    uint64_t before = x.rev;
    OK(n2t_client_desktop_set_focus(x.manager,
                                    &(n2t_desktop_set_focus){++x.request, before - 1, 0, 0, 0}));
    manager(&x);
    assert(x.code == N2T_MGMT_CODE_CONFLICT && x.rev == before);
    split[1] = split[0];
    layout(&x, split, 2, a.root, true, N2T_MGMT_CODE_INVALID_ARGUMENT);
    OK(n2t_client_desktop_set_focus(x.manager, &(n2t_desktop_set_focus){
        ++x.request, x.rev, a.root, a.root, x.generation[a.root]}));
    manager(&x);
    output(&x);
    assert(x.focus == a.root && x.layers == 2);
    /* Replace the split manager with a tab manager on the same live output. */
    x.manager = bind_manager(50, 1, false, 0);
    x.placements = 0;
    x.focus = 0;
    manager(&x);
    assert(x.placements == 2 && x.focus == a.root && x.size.width == 1000 &&
           x.size.height == 600 && x.size.scale == 1.25f);
    n2t_desktop_placement tabs[] = {place(&x, a, WRITER, 0, 1000),
                                    place(&x, card, PREVIEW, 410, 180)};
    tabs[1].overlay = 1;
    layout(&x, tabs, 2, card.root, true, N2T_MGMT_CODE_DENIED);
    layout(&x, tabs, 2, a.root, true, 0);
    assert(x.layer[0].content_x == 100 && x.layer[0].content_w == 800 && x.frames == 3);
    n2t_desktop_placement repeated = tabs[1];
    repeated.id = 99;
    OK(n2t_client_desktop_place(x.manager, &(n2t_desktop_place){++x.request,
                                                                x.rev,
                                                                2,
                                                                repeated.id,
                                                                repeated.session_id,
                                                                repeated.launch_id,
                                                                repeated.surface_id,
                                                                repeated.generation,
                                                                0,
                                                                0,
                                                                60,
                                                                60,
                                                                0,
                                                                0,
                                                                60,
                                                                60,
                                                                PREVIEW,
                                                                1,
                                                                1,
                                                                0}));
    manager(&x);
    output(&x);
    assert(x.layers == 3 && x.nodes == 2 && x.frames == 3 &&
           x.layer[1].root_stream_id == x.layer[2].root_stream_id);
    INPUT((&x), POINTER_EVENT, pointer_event, 99, 300, 0, N2T_POINTER_ACTION_MOVE, 0);
    INPUT((&x), POINTER_EVENT, pointer_event, 900, 300, 0, N2T_POINTER_ACTION_MOVE, 0);
    output(&x);
    drain_app(&a);
    assert(!a.moves);
    INPUT((&x), POINTER_EVENT, pointer_event, 500, 300, 1, N2T_POINTER_ACTION_PRESS, 0);
    output(&x);
    drain_app(&a);
    drain_app(&card);
    assert(a.moves == 1 && a.pointer.x == 320 && a.pointer.y == 240);
    assert(!card.moves && !card.focus && !card.resizes);
    INPUT((&x), POINTER_EVENT, pointer_event, -200, 300, 0, N2T_POINTER_ACTION_MOVE, 0);
    output(&x);
    drain_app(&a);
    assert(a.pointer.x == 0 && a.moves == 2);
    unsigned routed = 0;
    n2t_server_set_supervisor(server, &(n2t_supervisor){.context = &routed, .desktop_input = consume_key});
    INPUT((&x), KEY_EVENT, key_event, 6, 0, N2T_KEY_ACTION_PRESS);
    INPUT((&x), FOCUS_EVENT, focus_event, 0);
    output(&x);
    manager(&x);
    drain_app(&a);
    assert(routed == 2 && !a.keys);
    n2t_server_set_supervisor(server, &(n2t_supervisor){.catalog = catalog, .spawn = spawn});
    assert(a.cancels == 1 && !a.focus);
    unsigned errors = x.errors;
    INPUT((&x), POINTER_EVENT, pointer_event, 500, 300, 0, N2T_POINTER_ACTION_MOVE, 0);
    INPUT((&x), SCROLL_EVENT, desktop_scroll, 500, 300, 0, 1, 0);
    output(&x);
    drain_app(&a);
    assert(x.errors == errors && a.moves == 2 && !a.scrolls);
    INPUT((&x), FOCUS_EVENT, focus_event, 1);
    output(&x);
    manager(&x);
    INPUT((&x), POINTER_EVENT, pointer_event, 500, 300, 1, N2T_POINTER_ACTION_RELEASE, 0);
    INPUT((&x), SCROLL_EVENT, desktop_scroll, 500, 300, 0, 1, 0);
    INPUT((&x), KEY_EVENT, key_event, 4, 0, N2T_KEY_ACTION_PRESS);
    INPUT((&x), TEXT_EDITING, text_editing, {"é", 2}, 0, 1);
    INPUT((&x), TEXT_INPUT, text_input, {"é", 2});
    output(&x);
    drain_app(&a);
    assert(a.moves == 2 && a.keys == 1 && a.edits == 1 && a.text == 1 && a.scrolls == 1);
    n2t_desktop_placement shared = place(&y, a, WRITER, 0, 1000),
                          passive = place(&z, a, SPECTATOR, 0, 1000);
    layout(&y, &shared, 1, a.root, true, 0);
    layout(&z, &passive, 1, 0, false, 0);
    INPUT((&z), KEY_EVENT, key_event, 5, 0, N2T_KEY_ACTION_PRESS);
    INPUT((&z), POINTER_EVENT, pointer_event, 500, 300, 1, N2T_POINTER_ACTION_PRESS, 0);
    INPUT((&z), TEXT_EDITING, text_editing, {"é", 2}, 0, 1);
    OK(n2t_client_send_text(z.out, a.root, "forged"));
    output(&z);
    drain_app(&a);
    assert(z.errors == 4 && a.moves == 2 && a.edits == 1 && a.keys == 1 && a.text == 1);
    app ui = create("search", 1);
    manager(&x);
    manager(&y);
    assert(x.generation[ui.root] && !y.generation[ui.root]);
    unsigned events = y.events;
    tabs[1] = place(&x, ui, WRITER, 350, 300);
    tabs[1].overlay = tabs[1].modal = 1;
    layout(&y, tabs + 1, 1, ui.root, true, N2T_MGMT_CODE_NOT_FOUND);
    uint64_t old_epoch = x.epoch;
    layout(&x, tabs, 2, ui.root, true, 0);
    uint64_t modal_epoch = x.epoch;
    x.epoch = old_epoch;
    INPUT((&x), TEXT_INPUT, text_input, {"é", 2});
    x.epoch = modal_epoch;
    INPUT((&x), POINTER_EVENT, pointer_event, 200, 300, 1, N2T_POINTER_ACTION_PRESS, 0);
    INPUT((&x), TEXT_INPUT, text_input, {"é", 2});
    INPUT((&y), TEXT_INPUT, text_input, {"é", 2});
    output(&x);
    output(&y);
    drain_app(&a);
    drain_app(&ui);
    assert(ui.ack == 1 && !a.ack && !b.ack);
    manager(&y);
    assert(a.moves == 2 && a.text == 2 && a.focus && ui.text == 1 && y.events == events);
    OK(n2t_client_desktop_clear_overlay(
        x.manager, &(n2t_desktop_clear_overlay){++x.request, x.rev, ui.root, a.root, a.root,
                                                x.generation[a.root]}));
    manager(&x);
    output(&x);
    assert(x.focus == a.root && x.layers == 1);
    n2t_desktop_placement tab = place(&x, b, WRITER, 0, 1000);
    layout(&x, &tab, 1, b.root, true, 0);
    manager(&y);
    assert(y.events == events);
    attach(&y, b, WRITER);
    app other = create("menu", 2);
    manager(&x);
    manager(&y);
    assert(!x.generation[other.root] && y.generation[other.root]);
    n2t_desktop_placement menu[] = {place(&y, b, WRITER, 0, 1000),
                                    place(&y, other, WRITER, 350, 300)};
    menu[1].overlay = 1;
    layout(&y, menu, 2, b.root, true, 0);
    INPUT((&y), POINTER_EVENT, pointer_event, 500, 300, 1, N2T_POINTER_ACTION_PRESS, 0);
    INPUT((&y), POINTER_EVENT, pointer_event, 500, 300, 1, N2T_POINTER_ACTION_RELEASE, 0);
    output(&y);
    manager(&y);
    INPUT((&y), TEXT_EDITING, text_editing, {"é", 2}, 0, 1);
    output(&y);
    drain_app(&other);
    drain_app(&b);
    manager(&x);
    output(&x);
    assert(other.moves == 2 && other.edits == 1 && !b.moves && !b.edits);
    assert(y.focus == other.root && x.focus == b.root && x.layers == 1);
    layout(&y, &shared, 1, a.root, true, 0);
    /* Nested focus, immediate button-up with the initiating epoch, and
     * per-output BLIT translation after a topology change. */
    uint32_t root = b.root;
    OK(n2t_client_surface_create(b.c, b.session, 100, 100, 1));
    step(b.c);
    drain_app(&b);
    uint32_t child = b.root;
    b.root = root;
    OK(n2t_client_compose_embed(b.c, root, &(n2t_compose_embed){child, 240, 160, 160, 160, 1}));
    step(b.c);
    manager(&x);
    output(&x);
    assert(x.nodes == 2 && x.generation[child]);
    tab.clip_x = 400;
    tab.clip_w = 200;
    layout(&x, &tab, 1, b.root, true, 0);
    INPUT((&x), POINTER_EVENT, pointer_event, 399, 300, 1, N2T_POINTER_ACTION_PRESS, 0);
    output(&x);
    drain_app(&b);
    assert(!b.moves);
    INPUT((&x), POINTER_EVENT, pointer_event, 500, 300, 1, N2T_POINTER_ACTION_PRESS, 0);
    INPUT((&x), POINTER_EVENT, pointer_event, 500, 300, 1, N2T_POINTER_ACTION_RELEASE, 0);
    output(&x);
    manager(&x);
    drain_app(&b);
    assert(x.focus == child && b.last == child && b.moves == 2 && b.pointer.x == 50 &&
           b.pointer.y == 50);
    INPUT((&x), SCROLL_EVENT, desktop_scroll, 510, 300, 0, 0, N2T_SCROLL_PINCH_BEGIN | N2T_MODIFIER_CTRL);
    output(&x);
    drain_app(&b);
    assert(b.moves == 3 && b.last == child && b.pointer.x > 50 && b.pointer.y == 50 && b.scrolls == 1 &&
           b.scroll.modifiers == (N2T_SCROLL_PINCH_BEGIN | N2T_MODIFIER_CTRL));
    INPUT((&x), SCROLL_EVENT, desktop_scroll, 510, 300, 0, 0, N2T_SCROLL_PINCH_END | N2T_MODIFIER_CTRL);
    INPUT((&x), SCROLL_EVENT, desktop_scroll, 510, 300, 0, 0, N2T_SCROLL_FINGER | N2T_SCROLL_STOP_Y);
    output(&x);
    drain_app(&b);
    assert(b.scrolls == 3 && b.scroll_sources == 3 &&
           b.scroll.modifiers == (N2T_SCROLL_FINGER | N2T_SCROLL_STOP_Y));
    /* Output resize can invalidate the end before the manager resizes the placement. */
    before = x.rev;
    INPUT((&x), SCROLL_EVENT, desktop_scroll, 510, 300, 0, 0, N2T_SCROLL_PINCH_BEGIN | N2T_MODIFIER_CTRL);
    output(&x);
    OK(n2t_client_desktop_output_size(x.out, &(n2t_desktop_output_size){1001, 600, 1.25f}));
    output(&x);
    INPUT((&x), SCROLL_EVENT, desktop_scroll, 510, 300, 0, 0, N2T_SCROLL_PINCH_END | N2T_MODIFIER_CTRL);
    output(&x);
    manager(&x);
    drain_app(&b);
    assert(x.rev > before && x.focus == child && b.last == child && b.scrolls == 4 && b.moves == 4 &&
           b.pointer.action == N2T_POINTER_ACTION_LEAVE);
    INPUT((&x), SCROLL_EVENT, desktop_scroll, 510, 300, 1, 1, N2T_SCROLL_FINGER);
    INPUT((&x), SCROLL_EVENT, desktop_scroll, 510, 300, 0, 0, N2T_SCROLL_FINGER | N2T_SCROLL_STOP_X);
    output(&x);
    OK(n2t_client_desktop_output_size(x.out, &(n2t_desktop_output_size){1000, 600, 1.25f}));
    output(&x);
    manager(&x);
    drain_app(&b);
    assert(b.last == child && b.scrolls == 6 && b.moves == 6 &&
           b.pointer.action == N2T_POINTER_ACTION_LEAVE);
    INPUT((&x), KEY_EVENT, key_event, 7, 0, N2T_KEY_ACTION_PRESS);
    output(&x);
    drain_app(&b);
    assert(b.keys == 1 && b.last == child);
    n2t_draw_builder draw;
    OK(n2t_draw_builder_init(&draw));
    OK(n2t_draw_builder_blit_surface(&draw,
                                     &(n2t_draw_blit_surface){.source_id = child, .w = 5, .h = 5}));
    OK(n2t_client_send_draw_list(b.c, root, &draw));
    n2t_draw_builder_free(&draw);
    OK(n2t_client_frame_commit(b.c, root, 2));
    step(b.c);
    output(&x);
    assert(x.blit == x.streams[1] && x.blit != child);
    OK(n2t_client_compose_remove(b.c, root, child));
    step(b.c);
    manager(&x);
    output(&x);
    assert(!x.focus && x.nodes == 1 && !x.blit);
    layout(&x, tabs, 1, a.root, true, 0);

    /* Withhold the third stream's credit while the two writers keep up. */
    z.slow = true;
    tile(a, 2, 1);
    for (int i = 0; i < 40; i++) {
        output(&x);
        output(&y);
        output(&z);
    }
    assert(x.tiles && y.tiles && z.tiles);
    unsigned tiles = x.tiles, y_tiles = y.tiles, frames = z.frames;
    for (int i = 3; i < 8; i++) {
        tile(a, i, i);
        output(&x);
        output(&y);
        assert(x.seq[x.streams[0]] == (unsigned)i && y.seq[y.streams[0]] == (unsigned)i);
        assert(x.tile.w == 1 && x.tile.h == 1 && x.tile.x == i && x.pixel == i);
        assert(y.tile.w == 1 && y.tile.h == 1 && y.tile.x == i && y.pixel == i);
    }
    output(&z);
    assert(z.frames == frames && x.tiles == tiles + 5 && y.tiles == y_tiles + 5);
    OK(n2t_client_frame_ack(z.out, z.streams[0], 2, 1));
    for (int i = 0; i < 40; i++)
        output(&z);
    assert(z.seq[z.streams[0]] == 7);
    /* One shared canvas follows the most recent writer or component minima. */
    OK(n2t_client_desktop_output_size(y.out, &(n2t_desktop_output_size){800, 700, 1}));
    output(&y);
    manager(&y);
    shared = place(&y, a, WRITER, 0, 800);
    shared.dst_h = shared.clip_h = 700;
    layout(&y, &shared, 1, a.root, true, 0);
    OK(n2t_client_set_share_policy(a.c, a.session, false, N2T_RESIZE_POLICY_MIN));
    step(a.c);
    drain_app(&a);
    assert(a.size.width == 800 && a.size.height == 600 && a.size.scale == 1);
    OK(n2t_client_set_share_policy(a.c, a.session, false, N2T_RESIZE_POLICY_ACTIVE_CLIENT));
    step(a.c);
    drain_app(&a);
    assert(a.size.width == 1000 && a.size.height == 600 && a.size.scale == 1.25f);
    INPUT((&y), FOCUS_EVENT, focus_event, 0);
    INPUT((&y), FOCUS_EVENT, focus_event, 1);
    output(&y);
    drain_app(&a);
    assert(a.size.width == 800 && a.size.height == 700 && a.size.scale == 1);
    manager(&x);
    /* Pressing to focus changes the active canvas before pointer delivery. */
    layout(&x, tabs, 1, 0, true, 0);
    INPUT((&x), POINTER_EVENT, pointer_event, 900, 550, 1, N2T_POINTER_ACTION_PRESS, 0);
    output(&x);
    manager(&x);
    drain_app(&a);
    assert(a.size.width == 1000 && a.size.height == 600);
    assert(a.pointer.x == 900 && a.pointer.y == 550);
    INPUT((&x), POINTER_EVENT, pointer_event, 900, -20, 0, N2T_POINTER_ACTION_LEAVE, 0);
    output(&x);
    drain_app(&a);
    assert(a.pointer.action == N2T_POINTER_ACTION_LEAVE && a.pointer.x == 900 && !a.pointer.y);
    INPUT((&x), POINTER_EVENT, pointer_event, 900, 550, 1, N2T_POINTER_ACTION_RELEASE, 0);
    output(&x);
    drain_app(&a);
    assert(a.pointer.action == N2T_POINTER_ACTION_RELEASE && a.pointer.button == 1);
    x.manager = bind_manager(51, 1, false, 0);
    manager(&x);
    assert(x.focus == a.root && x.generation[b.root]);
    n2t_server_revoke(server, 100);
    manager(&x);
    assert(!x.generation[ui.root] && x.focus == a.root);
    n2t_server_revoke(server, 1);
    manager(&y);
    drain_app(&a);
    assert(y.focus == a.root && a.focus);
    drain_app(&card);
    assert(!card.resizes && !card.ever_focused && !card.moves);
    preview_expiry(&y, card);
    shutdown_server();
    puts("desktop integration passed");
}
