/* Link with the server core and libn2t. The producer uses the private fd
 * provided by the supervisor, never the ordinary listener. */
#define _GNU_SOURCE
#include "n2t_client.h"
#include "n2t_frame.h"
#include "n2t_keymap.h"
#include "n2t_server.h"
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <sys/mman.h>
#include <time.h>
#include <stdatomic.h>
#include <unistd.h>

static _Atomic int *advance;
static n2t_server *running;

int __real_clock_gettime(clockid_t, struct timespec *);
int __wrap_clock_gettime(clockid_t id, struct timespec *t)
{
    int rc = __real_clock_gettime(id, t);
    if (!rc && running && id == CLOCK_MONOTONIC) t->tv_sec += *advance;
    return rc;
}

static void stop_server(int sig)
{
    (void)sig;
    n2t_server_stop(running);
}

#define STR(s) {s, sizeof(s) - 1}
#define OK(expr) assert((expr) == 0)
#define SEND(c, name, ...) OK(n2t_client_##name(c, &(n2t_##name){__VA_ARGS__}))

static n2t_management_reply receive(n2t_client *c, uint16_t op)
{
    for (;;) {
        assert(n2t_client_step(c, 3000) == 1);
        n2t_header h;
        const uint8_t *p;
        size_t len;
        int fd;
        assert(n2t_client_poll_frame(c, &h, &p, &len, &fd) == 1 && fd == -1);
        if (h.opcode < N2T_OP_MGMT_ERROR && h.opcode != N2T_OP_ERROR)
            continue;
        n2t_management_reply m;
        if (h.opcode != op) {
            fprintf(stderr, "expected %s, got %s\n", n2t_opcode_name(op),
                    n2t_opcode_name(h.opcode));
            if (h.opcode == N2T_OP_MGMT_ERROR && !n2t_client_decode_management(&m, &h, p, len))
                fprintf(stderr, "%.*s\n", m.mgmt_error.message.len, m.mgmt_error.message.data);
        }
        assert(h.opcode == op);
        OK(n2t_client_decode_management(&m, &h, p, len));
        return m;
    }
}

static int diagnostic_fd;

static int catalog(void *ctx, bool refresh, n2t_string priority, uint64_t *generation,
                   const n2t_catalog_item **items, uint32_t *count)
{
    (void)ctx;
    (void)priority;
    if (refresh) /* The live producer closed stderr before its first commit. */
        assert(fcntl(diagnostic_fd, F_GETFD) == -1 && errno == EBADF);
    static n2t_catalog_item app = {.plugin_id = STR("demo"),
                                   .tier = STR("dist"),
                                   .origin = STR("/demo"),
                                   .descriptor = STR("{\"id\":\"demo\"}")};
    app.state = refresh ? N2T_CATALOG_STATE_CONFLICT : N2T_CATALOG_STATE_SELECTED;
    *generation = refresh ? 2 : 1;
    *count = 1;
    *items = &app;
    return 0;
}

static int spawn(void *ctx, const n2t_session_launch *q, uint32_t id, int fd, pid_t *pid, int *stderr_fd)
{
    (void)ctx;
    int err[2];
    OK(pipe2(err, O_NONBLOCK | O_CLOEXEC));
    *pid = fork();
    assert(*pid >= 0);
    if (*pid) {
        close(err[1]);
        *stderr_fd = diagnostic_fd = err[0];
        return 0;
    }
    close(err[0]);
    assert(dup2(err[1], STDERR_FILENO) == STDERR_FILENO);
    close(err[1]);
    alarm(20);
    signal(SIGTERM, SIG_DFL);
    n2t_client *p = n2t_client_from_transport(n2t_transport_unix_from_fd(dup(fd)));
    OK(n2t_client_handshake(p, N2T_CLIENT_ROLE_PLUGIN, N2T_MANAGEMENT_CAPS, "producer"));
    assert(!n2t_client_get_info(p)->caps);
    OK(n2t_client_session_attach(p, id, false));
    OK(n2t_client_surface_create(p, id, 40, 40, 1));
    assert(n2t_client_step(p, 1000) == 1);
    n2t_header h;
    const uint8_t *body;
    size_t len;
    int passed;
    assert(n2t_client_poll_frame(p, &h, &body, &len, &passed) == 1);
    assert(h.opcode == N2T_OP_SURFACE_CREATE);
    n2t_surface_create surface;
    assert(n2t_decode_surface_create(&surface, body, len) == (int)len);
    assert(write(2, "first", 5) == 5);
    assert(write(2, " line\nignored", 13) == 13);
    char block[4096] = {0};
    for (int i = 0; i < 64; ++i) {
        while (write(2, block, sizeof block) < 0) {
            assert(errno == EAGAIN);
            struct pollfd out = {2, POLLOUT, 0};
            assert(poll(&out, 1, 1000) == 1 && out.revents == POLLOUT);
        }
    }
    close(2);
    if (q->name.data[0] == 'x')
        _exit(0);
    OK(n2t_client_frame_commit(p, surface.surface_id, 1));
    OK(n2t_client_flush(p, 1000));
    if (q->name.data[0] == 'y')
        _exit(0);
    for (;;)
        pause();
}

static n2t_client *channel(n2t_server *s, n2t_grant grant)
{
    n2t_transport *a, *b;
    OK(n2t_transport_socketpair(&a, &b));
    if (grant.view_id)
        OK(n2t_server_admit(s, a, &grant));
    else
        OK(n2t_server_add_client(s, a, N2T_CONN_RAW));
    return n2t_client_from_transport(b);
}

static void event(n2t_client *c, int change)
{
    assert(receive(c, N2T_OP_SESSION_EVENT).session_event.change == change);
}

static n2t_transport *wire_peer(n2t_server *s, n2t_grant grant, uint16_t minor, n2t_hello_ack *ack)
{
    n2t_transport *server, *peer;
    OK(n2t_transport_socketpair(&server, &peer));
    if (grant.view_id)
        OK(n2t_server_admit(s, server, &grant));
    else
        OK(n2t_server_add_client(s, server, N2T_CONN_RAW));
    uint8_t bytes[256];
    n2t_hello hello = {N2T_MAGIC_U32, 1, minor, N2T_MANAGEMENT_CAPS, grant.role, STR("wire")};
    int n = n2t_encode_hello(bytes + 12, 244, &hello);
    assert(n > 0 && n2t_encode_header(bytes, 12, &(n2t_header){n, N2T_OP_HELLO, 0, 0}) == 12);
    assert(n2t_transport_write(peer, bytes, n + 12) == n + 12);
    OK(n2t_server_step(s, 50));
    assert(n2t_transport_read(peer, bytes, sizeof bytes) == 57);
    assert(n2t_decode_hello_ack(ack, bytes + 12, 21) == 21 && ack->minor == minor);
    assert(n2t_encode_header(bytes, 12, &(n2t_header){12, N2T_OP_CAPABILITIES, 0, 0}) == 12);
    assert(n2t_encode_capabilities(bytes + 12, 12, &(n2t_capabilities){ack->caps, 256}) == 12);
    assert(n2t_transport_write(peer, bytes, 24) == 24);
    return peer;
}

static int wire_reply(n2t_server *s, n2t_transport *peer, uint8_t *bytes, uint16_t op)
{
    n2t_header h;
    if (s)
        OK(n2t_server_step(s, 50));
    else {
        struct pollfd fd = {.fd = n2t_transport_get_fd(peer), .events = POLLIN};
        assert(poll(&fd, 1, 3000) == 1);
    }
    int n = n2t_transport_read(peer, bytes, 256);
    assert(n >= 12 && n2t_decode_header(&h, bytes, n) == 12 && h.opcode == op);
    assert(h.payload_len == (uint32_t)n - 12);
    return n - 12;
}

static int exchange(n2t_server *s, n2t_transport *peer, uint8_t *bytes, n2t_header h, uint16_t op)
{
    assert(n2t_encode_header(bytes, 12, &h) == 12);
    assert(h.payload_len <= 244);
    int size = 12 + h.payload_len;
    assert(n2t_transport_write(peer, bytes, size) == size);
    return wire_reply(s, peer, bytes, op);
}

static void invalid_frames(n2t_server *s, n2t_grant grant)
{
    const struct {
        int declared, sent, error;
    } cases[] = {
        {5, 5, -EPROTO},    /* invalid Boolean */
        {4, 4, -EPROTO},    /* missing Boolean */
        {5, 4, -EPROTO},    /* EOF within the payload */
        {257, 0, -EMSGSIZE} /* above the negotiated limit */
    };
    uint8_t bytes[256];
    n2t_hello_ack ack;
    for (size_t i = 0; i < sizeof cases / sizeof *cases; ++i) {
        n2t_transport *peer = wire_peer(s, grant, 1, &ack);
        assert(ack.caps & N2T_CAP_SESSION_WATCH);
        n2t_header h = {cases[i].declared, N2T_OP_SESSION_WATCH, 0, 0};
        assert(n2t_encode_header(bytes, 12, &h) == 12);
        assert(n2t_encode_session_watch(bytes + 12, 244, &(n2t_session_watch){1, 2}) == 5);
        int size = 12 + cases[i].sent;
        assert(n2t_transport_write(peer, bytes, size) == size);
        if (cases[i].sent == 4 && cases[i].declared == 5)
            OK(shutdown(n2t_transport_get_fd(peer), SHUT_WR));
        int n = wire_reply(s, peer, bytes, N2T_OP_ERROR);
        n2t_error err;
        assert(n2t_decode_error(&err, bytes + 12, n) == n && err.failed_opcode == h.opcode);
        assert(err.code == cases[i].error);
        OK(n2t_server_step(s, 0));
        assert(n2t_transport_read(peer, bytes, 1) == 0);
        n2t_transport_destroy(peer);
    }
}

static void legacy(n2t_server *s)
{
    n2t_transport *server, *peer;
    n2t_hello_ack ack;
    uint8_t bytes[256];
    n2t_grant grant = {
        .view_id = 99, .role = N2T_CLIENT_ROLE_ADMIN, .caps = N2T_MANAGEMENT_CAPS, .writer = true};
    invalid_frames(s, grant);
    for (int direct = 0; direct <= 1; ++direct) {
        peer = wire_peer(s, direct ? (n2t_grant){.role = N2T_CLIENT_ROLE_PLUGIN} : grant, 0, &ack);
        assert(!ack.caps);
        n2t_header h = {4, N2T_OP_SESSION_LIST_MANAGED, 0, 0};
        assert(n2t_encode_session_list_managed(bytes + 12, 4, &(n2t_session_list_managed){42}) == 4);
        int n = exchange(s, peer, bytes, h, N2T_OP_MGMT_ERROR);
        n2t_mgmt_error err;
        assert(n2t_decode_mgmt_error(&err, bytes + 12, n) == n);
        assert(err.code == N2T_MGMT_CODE_UNSUPPORTED && err.request_id == 42 &&
               err.failed_opcode == h.opcode);
        if (direct) {
            n2t_session_create room = {0, STR("direct")};
            n = n2t_encode_session_create(bytes + 12, 244, &room);
            assert(n > 0);
            h = (n2t_header){n, N2T_OP_SESSION_CREATE, 0, 0};
            n = exchange(s, peer, bytes, h, h.opcode);
            assert(n2t_decode_session_create(&room, bytes + 12, n) == n && room.session_id);
            n2t_surface_create surface = {0, 40, 40, 1};
            n = n2t_encode_surface_create(bytes + 12, 244, &surface);
            assert(n > 0);
            h = (n2t_header){n, N2T_OP_SURFACE_CREATE, 0, room.session_id};
            n = exchange(s, peer, bytes, h, h.opcode);
            assert(n2t_decode_surface_create(&surface, bytes + 12, n) == n && surface.surface_id);
        } else {
            assert(n2t_encode_session_list_managed(bytes + 12, 4, &(n2t_session_list_managed){42}) == 4);
            exchange(s, peer, bytes, h, N2T_OP_ERROR);
        }
        n2t_transport_destroy(peer);
        OK(n2t_server_step(s, 50));
    }

    OK(n2t_transport_socketpair(&server, &peer));
    assert(n2t_encode_header(bytes, 12, &(n2t_header){21, N2T_OP_HELLO_ACK, 0, 0}) == 12);
    ack.role = N2T_CLIENT_ROLE_ADMIN;
    assert(n2t_encode_hello_ack(bytes + 12, 21, &ack) == 21);
    assert(n2t_encode_header(bytes + 33, 12, &(n2t_header){12, N2T_OP_CAPABILITIES, 0, 0}) == 12);
    assert(n2t_encode_capabilities(bytes + 45, 12, &(n2t_capabilities){0, 256}) == 12);
    assert(n2t_transport_write(server, bytes, 57) == 57);
    n2t_client *old = n2t_client_from_transport(peer);
    OK(n2t_client_handshake(old, N2T_CLIENT_ROLE_ADMIN, N2T_MANAGEMENT_CAPS, "new"));
    assert(!n2t_client_get_info(old)->minor);
    assert(n2t_client_session_list_managed(old, &(n2t_session_list_managed){1}) == -ENOTSUP);
    assert(!n2t_client_want_write(old));
    n2t_client_destroy(old);
    n2t_transport_destroy(server);
}

static void spectator_requests(n2t_client *v, n2t_transport *wire, uint32_t sid, n2t_bytes uuid)
{
    uint8_t bytes[256];
    /* Check both the SDK gate and a peer bypassing it on the wire. */
#define BLOCKED(op, type, ...)                                                                     \
    do {                                                                                           \
        n2t_##type q = {__VA_ARGS__};                                                              \
        assert(n2t_client_##type(v, &q) == -ENOTSUP);                                              \
        int n = n2t_encode_##type(bytes + 12, 244, &q);                                            \
        assert(n > 0);                                                                             \
        n2t_header h = {n, N2T_OP_##op, 0, 0};                                                     \
        n = exchange(NULL, wire, bytes, h, N2T_OP_MGMT_ERROR);                                     \
        n2t_mgmt_error err;                                                                        \
        assert(n2t_decode_mgmt_error(&err, bytes + 12, n) == n);                                   \
        assert(err.request_id == q.request_id && err.failed_opcode == h.opcode &&                  \
               err.code == N2T_MGMT_CODE_UNSUPPORTED);                                             \
    } while (0)
    BLOCKED(SESSION_RENAME, session_rename, 3, sid, uuid, STR("blocked"));
    BLOCKED(SESSION_SET_PERSIST, session_set_persist, 4, sid, uuid, N2T_PERSIST_ACTION_PIN);
    BLOCKED(SESSION_STOP, session_stop, 5, sid, uuid);
    BLOCKED(SESSION_LAUNCH, session_launch, 6, 1, STR("demo"), STR("blocked"), {0}, STR("/"),
            0, 0, 0, 1, 30);
    BLOCKED(SESSION_CAPTURE, session_capture, 7, sid, uuid, 1, 0);
#undef BLOCKED
}

static void integration(const char *dir, uint32_t *previous, uint8_t stale[16])
{
    n2t_server_config cfg;
    OK(n2t_server_config_defaults(&cfg));
    n2t_server *s = n2t_server_create(&cfg);
    n2t_server_config_free(&cfg);
    n2t_server_set_supervisor(s, &(n2t_supervisor){.catalog = catalog, .spawn = spawn, .history_dir = dir});
    n2t_grant grant = {.view_id = 1,
                       .history_id = 1,
                       .role = N2T_CLIENT_ROLE_ADMIN,
                       .caps = N2T_MANAGEMENT_CAPS,
                       .writer = true,
                       .refresh = true,
                       .rename = true,
                       .pin_on_launch = true,
                       .persist = true,
                       .detach = true,
                       .stop = true};
    n2t_client *c = channel(s, grant);
    n2t_client *scoped = channel(s, (n2t_grant){.view_id = 5, .session_id = UINT32_MAX,
        .role = N2T_CLIENT_ROLE_ADMIN, .caps = N2T_CAP_SESSION_VIEW | N2T_CAP_TERM_AUTOMATION});
    grant.view_id = 3;
    grant.timed = true;
    n2t_client *remote = channel(s, grant);
    n2t_client *rebound = channel(s, grant);
    grant.timed = false;
    grant.role = N2T_CLIENT_ROLE_SPECTATOR;
    grant.history_id = grant.view_id = 2;
    n2t_client *v = channel(s, grant);
    n2t_hello_ack ack;
    grant.view_id = 4;
    n2t_transport *wire = wire_peer(s, grant, 1, &ack);
    assert(!(ack.caps & (N2T_CAP_SESSION_MANAGE | N2T_CAP_SESSION_LAUNCH)));
    n2t_client *u = channel(s, (n2t_grant){0});
    advance = mmap(NULL, sizeof *advance, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    assert(advance != MAP_FAILED);
    pid_t pid = fork();
    assert(pid >= 0);
    if (!pid) {
        alarm(20);
        n2t_client_destroy(c);
        n2t_client_destroy(scoped);
        n2t_transport_destroy(wire);
        n2t_client_destroy(v);
        n2t_client_destroy(u);
        n2t_client_destroy(remote);
        n2t_client_destroy(rebound);
        running = s;
        signal(SIGTERM, stop_server);
        OK(n2t_server_run(s));
        n2t_server_destroy(s);
        _exit(0);
    }
    n2t_server_destroy(s);
    OK(n2t_client_handshake(remote, N2T_CLIENT_ROLE_ADMIN, N2T_MANAGEMENT_CAPS, "remote"));
    OK(n2t_client_handshake(rebound, N2T_CLIENT_ROLE_ADMIN, N2T_MANAGEMENT_CAPS, "rebound"));
    OK(n2t_client_handshake(u, N2T_CLIENT_ROLE_ADMIN, N2T_MANAGEMENT_CAPS, "unverified"));
    assert(!n2t_client_get_info(u)->caps);
    assert(n2t_client_session_list_managed(u, &(n2t_session_list_managed){1}) == -ENOTSUP);
    OK(n2t_client_handshake(v, N2T_CLIENT_ROLE_SPECTATOR, N2T_MANAGEMENT_CAPS, "spectator"));
    assert(!(n2t_client_get_info(v)->caps & (N2T_CAP_SESSION_MANAGE | N2T_CAP_SESSION_LAUNCH)));
    OK(n2t_client_handshake(c, N2T_CLIENT_ROLE_ADMIN, N2T_MANAGEMENT_CAPS, "cli"));
    assert(n2t_client_get_info(c)->caps == N2T_MANAGEMENT_CAPS);
    SEND(c, catalog_list, 1, 0, 0, STR(""));
    assert(receive(c, N2T_OP_CATALOG_REPLY).catalog_reply.generation == 1);
    SEND(c, session_watch, 2, 1);
    assert(!receive(c, N2T_OP_SESSION_SNAPSHOT).session_snapshot.sessions.len);
    for (unsigned i = 0; i < 2; ++i) {
        SEND(c, session_launch, 3 + i * 10, 1, STR("demo"), {i ? "y" : "x", 1}, {0}, STR("/"), 0, 0,
             0, 1, 30);
        SEND(c, session_list_managed, 10 + i * 10);
        assert(!receive(c, N2T_OP_SESSION_SNAPSHOT).session_snapshot.sessions.len);
        n2t_mgmt_error error = receive(c, N2T_OP_MGMT_ERROR).mgmt_error;
        assert(error.request_id == 3 + i * 10 && error.failed_opcode == N2T_OP_SESSION_LAUNCH);
        assert(error.code == N2T_MGMT_CODE_EARLY_EXIT);
        /* Exact match excludes both "first line" and any appended child stderr. */
        static const char message[] = "Provider exited during startup";
        assert(error.message.len == sizeof message - 1 &&
               !memcmp(error.message.data, message, sizeof message - 1));
    }
    SEND(c, session_launch, 21, 1, STR("demo"), STR("live"), {0}, STR("/"), 0, 0, 0, 1, 30);
    n2t_session_view_reply view = receive(c, N2T_OP_SESSION_VIEW_REPLY).session_view_reply;
    uint8_t uuid[16], token[24];
    n2t_managed_info row;
    assert(n2t_decode_managed_info(&row, view.row.data, view.row.len) == (int)view.row.len);
    assert(row.viewers == 1 && row.writers == 1 && row.managed);
    uint32_t sid = row.session_id;
    memcpy(uuid, row.launch_id.data, 16);
    memcpy(token, view.lease.data, 24);
    event(c, N2T_SESSION_CHANGE_CREATED);
    OK(n2t_client_handshake(scoped, N2T_CLIENT_ROLE_ADMIN, N2T_MANAGEMENT_CAPS, "scoped"));
    n2t_session_capture capture = {1, sid, {uuid, 16}, N2T_CAPTURE_LINES + 1, 0};
    assert(n2t_client_session_capture(scoped, &capture) == -EINVAL);
    capture.lines = 1;
    OK(n2t_client_session_capture(scoped, &capture));
    assert(receive(scoped, N2T_OP_MGMT_ERROR).mgmt_error.code == N2T_MGMT_CODE_NOT_FOUND);
    n2t_client_destroy(scoped);
    OK(n2t_client_session_list(u));
    assert(n2t_client_step(u, 1000) == 1);
    n2t_header legacy_header;
    const uint8_t *legacy_body;
    size_t legacy_len;
    int legacy_fd;
    assert(n2t_client_poll_frame(u, &legacy_header, &legacy_body, &legacy_len, &legacy_fd) == 1);
    assert(legacy_header.opcode == N2T_OP_SESSION_LIST_REPLY && legacy_len == 4);
    OK(n2t_client_session_attach(u, sid, false));
    assert(n2t_client_step(u, 1000) == 1);
    assert(n2t_client_poll_frame(u, &legacy_header, &legacy_body, &legacy_len, &legacy_fd) == 1);
    assert(legacy_header.opcode == N2T_OP_ERROR);
    SEND(remote, session_attach_managed, 1, sid, {uuid, 16}, N2T_VIEW_MODE_WRITER);
    view = receive(remote, N2T_OP_SESSION_VIEW_REPLY).session_view_reply;
    assert(view.ttl_seconds == 45);
    uint8_t timed_token[24];
    memcpy(timed_token, view.lease.data, 24);
    event(c, N2T_SESSION_CHANGE_UPDATED);
    SEND(remote, session_renew, 2, sid, {uuid, 16}, {timed_token, 24}, N2T_VIEW_MODE_WRITER);
    assert(receive(remote, N2T_OP_SESSION_VIEW_REPLY).session_view_reply.ttl_seconds == 45);
    n2t_client_destroy(remote);
    SEND(rebound, session_renew, 1, sid, {uuid, 16}, {timed_token, 24}, N2T_VIEW_MODE_WRITER);
    view = receive(rebound, N2T_OP_SESSION_VIEW_REPLY).session_view_reply;
    assert(view.ttl_seconds == 45 && !memcmp(timed_token, view.lease.data, 24));
    SEND(rebound, session_release, 2, sid, {uuid, 16}, {timed_token, 24}, 0, 0, STR(""), 1);
    assert(!receive(rebound, N2T_OP_SESSION_RELEASED).session_released.ended);
    event(c, N2T_SESSION_CHANGE_UPDATED);
    SEND(c, catalog_refresh, 22);
    assert(receive(c, N2T_OP_CATALOG_REPLY).catalog_reply.generation == 2);
    if (*previous) {
        assert(*previous == sid && memcmp(stale, uuid, 16));
    } else {
        memcpy(stale, uuid, 16);
        stale[0] ^= 1;
    }
    SEND(c, session_stop, 23, sid, {stale, 16});
    assert(receive(c, N2T_OP_MGMT_ERROR).mgmt_error.code == N2T_MGMT_CODE_STALE_LAUNCH);
    *previous = sid;
    memcpy(stale, uuid, 16);
    SEND(v, session_attach_managed, 1, sid, {uuid, 16}, N2T_VIEW_MODE_WRITER);
    assert(receive(v, N2T_OP_MGMT_ERROR).mgmt_error.code == N2T_MGMT_CODE_DENIED);
    SEND(v, session_attach_managed, 2, sid, {uuid, 16}, N2T_VIEW_MODE_SPECTATOR);
    view = receive(v, N2T_OP_SESSION_VIEW_REPLY).session_view_reply;
    uint8_t other[24];
    memcpy(other, view.lease.data, 24);
    event(c, N2T_SESSION_CHANGE_UPDATED);
    spectator_requests(v, wire, sid, (n2t_bytes){uuid, 16});
    n2t_transport_destroy(wire);
    SEND(v, session_renew, 3, sid, {uuid, 16}, {other, 24}, N2T_VIEW_MODE_WRITER);
    assert(receive(v, N2T_OP_MGMT_ERROR).mgmt_error.code == N2T_MGMT_CODE_DENIED);
    SEND(v, session_release, 4, sid, {uuid, 16}, {other, 24}, 0, 0, STR(""), 0);
    assert(!receive(v, N2T_OP_SESSION_RELEASED).session_released.ended);
    event(c, N2T_SESSION_CHANGE_UPDATED);
    SEND(c, session_rename, 24, sid, {uuid, 16}, STR("a.b/c"));
    receive(c, N2T_OP_SESSION_RESULT);
    event(c, N2T_SESSION_CHANGE_RENAMED);
    SEND(c, session_set_persist, 25, sid, {uuid, 16}, N2T_PERSIST_ACTION_PIN);
    receive(c, N2T_OP_SESSION_RESULT);
    event(c, N2T_SESSION_CHANGE_PINNED);
    SEND(c, session_release, 26, sid, {uuid, 16}, {token, 24}, 0, 1, STR("λ"), 0);
    assert(receive(c, N2T_OP_SESSION_RELEASED).session_released.history ==
           N2T_HISTORY_RESULT_SAVED);
    event(c, N2T_SESSION_CHANGE_UPDATED);
    SEND(c, session_history_get, 27);
    n2t_session_history_reply h = receive(c, N2T_OP_SESSION_HISTORY_REPLY).session_history_reply;
    assert(h.kind == N2T_HISTORY_KIND_LIVE);
    SEND(c, session_continue, 28, h.revision, {uuid, 16}, 0);
    view = receive(c, N2T_OP_SESSION_VIEW_REPLY).session_view_reply;
    assert(view.prefix.len == 2);
    event(c, N2T_SESSION_CHANGE_UPDATED);
    SEND(c, session_stop, 29, sid, {uuid, 16});
    receive(c, N2T_OP_SESSION_RESULT);
    event(c, N2T_SESSION_CHANGE_EXITED);
    SEND(c, session_watch, 30, 0);
    receive(c, N2T_OP_SESSION_SNAPSHOT);
    SEND(c, session_launch, 31, 1, STR("demo"), STR("live"), {0}, STR("/"), 0, 0, 0, 1, 30);
    view = receive(c, N2T_OP_SESSION_VIEW_REPLY).session_view_reply;
    assert(n2t_decode_managed_info(&row, view.row.data, view.row.len) == (int)view.row.len);
    sid = row.session_id;
    memcpy(uuid, row.launch_id.data, 16);
    memcpy(token, view.lease.data, 24);
    SEND(v, session_attach_managed, 5, sid, {uuid, 16}, N2T_VIEW_MODE_PREVIEW);
    view = receive(v, N2T_OP_SESSION_VIEW_REPLY).session_view_reply;
    assert(n2t_decode_managed_info(&row, view.row.data, view.row.len) == (int)view.row.len);
    assert(row.viewers == 1 && row.writers == 1);
    SEND(c, session_release, 32, sid, {uuid, 16}, {token, 24}, 0, 1, STR("λ"), 0);
    assert(receive(c, N2T_OP_SESSION_RELEASED).session_released.ended);
    SEND(c, session_history_get, 33);
    h = receive(c, N2T_OP_SESSION_HISTORY_REPLY).session_history_reply;
    assert(h.kind == N2T_HISTORY_KIND_RELAUNCH);
    SEND(c, session_continue, 34, h.revision, {uuid, 16}, 0);
    assert(receive(c, N2T_OP_MGMT_ERROR).mgmt_error.code == N2T_MGMT_CODE_NOT_RUNNING);
    SEND(c, session_continue, 35, h.revision, {uuid, 16}, 1);
    view = receive(c, N2T_OP_SESSION_VIEW_REPLY).session_view_reply;
    assert(n2t_decode_managed_info(&row, view.row.data, view.row.len) == (int)view.row.len);
    assert(memcmp(uuid, row.launch_id.data, 16));
    SEND(c, session_stop, 36, row.session_id, row.launch_id);
    receive(c, N2T_OP_SESSION_RESULT);
    SEND(c, session_watch, 37, 1);
    receive(c, N2T_OP_SESSION_SNAPSHOT);
    SEND(rebound, session_launch, 3, 1, STR("demo"), STR("timed"), {0}, STR("/"), 0, 0, 0, 1, 30);
    view = receive(rebound, N2T_OP_SESSION_VIEW_REPLY).session_view_reply;
    assert(view.ttl_seconds == 45);
    assert(n2t_decode_managed_info(&row, view.row.data, view.row.len) == (int)view.row.len);
    sid = row.session_id;
    memcpy(uuid, row.launch_id.data, 16);
    memcpy(token, view.lease.data, 24);
    event(c, N2T_SESSION_CHANGE_CREATED);
    SEND(v, session_attach_managed, 6, sid, {uuid, 16}, N2T_VIEW_MODE_PREVIEW);
    receive(v, N2T_OP_SESSION_VIEW_REPLY);
    *advance = 45;
    n2t_session_event change = receive(c, N2T_OP_SESSION_EVENT).session_event;
    assert(change.change == N2T_SESSION_CHANGE_UPDATED);
    assert(n2t_decode_managed_info(&row, change.row.data, change.row.len) == (int)change.row.len);
    assert(!row.viewers && row.expiring && row.expires_in == 30);
    SEND(rebound, session_renew, 4, sid, {uuid, 16}, {token, 24}, N2T_VIEW_MODE_WRITER);
    assert(receive(rebound, N2T_OP_MGMT_ERROR).mgmt_error.code == N2T_MGMT_CODE_LEASE_GONE);
    *advance = 74;
    SEND(c, session_list_managed, 38);
    n2t_bytes rows = receive(c, N2T_OP_SESSION_SNAPSHOT).session_snapshot.sessions;
    assert(n2t_decode_managed_info(&row, rows.data, rows.len) == (int)rows.len);
    assert(!row.viewers && row.expiring && row.expires_in == 1);
    *advance = 75;
    event(c, N2T_SESSION_CHANGE_EXPIRED);
    n2t_client_destroy(rebound);
    n2t_client_destroy(c);
    n2t_client_destroy(v);
    n2t_client_destroy(u);
    kill(pid, SIGTERM);
    int status;
    assert(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && !WEXITSTATUS(status));
    munmap(advance, sizeof *advance);
}

static void failed_admissions(const char *dir)
{
    n2t_server_config cfg;
    OK(n2t_server_config_defaults(&cfg));
    cfg.max_clients = 1;
    n2t_server *s = n2t_server_create(&cfg);
    n2t_server_config_free(&cfg);
    n2t_server_set_supervisor(s, &(n2t_supervisor){.history_dir = dir});
    n2t_client *busy = channel(s, (n2t_grant){0});
    n2t_transport *a, *b;
    OK(n2t_transport_socketpair(&a, &b));
    n2t_grant g = {.role = N2T_CLIENT_ROLE_ADMIN, .caps = N2T_CAP_SESSION_HISTORY};
    int fd = dup(n2t_transport_get_fd(a));
    assert(fd >= 0);
    close(fd);
    for (unsigned i = 10; i < 20; i++) {
        g.view_id = g.history_id = i;
        assert(n2t_server_admit(s, a, &g) == -ENOSPC);
        assert(dup(n2t_transport_get_fd(a)) == fd);
        close(fd);
    }
    n2t_client_destroy(busy);
    OK(n2t_server_step(s, 50));
    g.writer = true;
    OK(n2t_server_admit(s, a, &g));
    n2t_transport_destroy(b);
    n2t_server_destroy(s);
}

static n2t_client *handshake_reply(n2t_transport **peer, uint16_t role, uint16_t minor,
                                   uint64_t caps, uint32_t limit, int expected)
{
    n2t_transport *b;
    OK(n2t_transport_socketpair(peer, &b));
    n2t_client *c = n2t_client_from_transport(b);
    uint8_t bytes[256];
    n2t_frame_writer w;
    OK(n2t_frame_writer_init(&w, 256));
    n2t_hello_ack ack = {N2T_MAGIC_U32, N2T_VERSION_MAJOR, minor, caps, role, 1};
    int n = n2t_encode_hello_ack(bytes, sizeof bytes, &ack);
    assert(n > 0);
    OK(n2t_frame_writer_append(&w, N2T_OP_HELLO_ACK, 0, 0, bytes, n));
    n = n2t_encode_capabilities(bytes, sizeof bytes, &(n2t_capabilities){caps, limit});
    assert(n > 0);
    OK(n2t_frame_writer_append(&w, N2T_OP_CAPABILITIES, 0, 0, bytes, n));
    assert(n2t_transport_write(*peer, w.buf.data, w.buf.len) == (ssize_t)w.buf.len);
    n2t_frame_writer_free(&w);
    assert(n2t_client_handshake(c, role, caps, "test") == expected);
    return c;
}

static void handshake_limits(void)
{
    const uint64_t watch = N2T_CAP_SESSION_LIST | N2T_CAP_SESSION_WATCH | N2T_CAP_TERM_AUTOMATION;
    static const unsigned keymap = N2T_LAYOUT_BYTES + 4;
    const struct {
        uint16_t role, minor;
        uint64_t caps;
        uint32_t limit;
        int expected;
    } cases[] = {
        {N2T_CLIENT_ROLE_ADMIN, 2, watch, 256, 0},
        {N2T_CLIENT_ROLE_ADMIN, 1, watch, 256, -EPROTO},
        {N2T_CLIENT_ROLE_VIEWER, 2, watch, 256, -EPROTO},
        {N2T_CLIENT_ROLE_SPECTATOR, 2, watch, 256, -EPROTO},
        {N2T_CLIENT_ROLE_ADMIN, 2, N2T_CAP_KEYMAP, keymap, -EPROTO},
        {N2T_CLIENT_ROLE_ADMIN, 2, N2T_CAP_SCROLL_GESTURES, 256, -EPROTO},
        {N2T_CLIENT_ROLE_ADMIN, 2, N2T_CAP_REMOTE_REPLAY, 256, -EPROTO},
        {N2T_CLIENT_ROLE_PLUGIN, 2, N2T_CAP_REMOTE_REPLAY, 256, -EPROTO},
        {N2T_CLIENT_ROLE_VIEWER, 2, N2T_CAP_DRAW_ZSTD | N2T_CAP_ZSTD, 256, -EPROTO},
        {N2T_CLIENT_ROLE_VIEWER, 2, N2T_CAP_DRAW_ZSTD | N2T_CAP_DRAW_LIST, 256, -EPROTO},
        {N2T_CLIENT_ROLE_VIEWER, 2, N2T_CAP_DRAW_ZSTD | N2T_CAP_DRAW_LIST | N2T_CAP_ZSTD, 256, 0},
        {N2T_CLIENT_ROLE_SPECTATOR, 2, N2T_CAP_KEYMAP, keymap, -EPROTO},
        {N2T_CLIENT_ROLE_VIEWER, 2, N2T_CAP_KEYMAP, keymap - 1, -EPROTO},
        {N2T_CLIENT_ROLE_VIEWER, 2, N2T_CAP_KEYMAP, keymap, 0},
        {N2T_CLIENT_ROLE_PLUGIN, 2, N2T_CAP_KEYMAP, keymap, 0},
    };
    for (size_t i = 0; i < sizeof cases / sizeof *cases; ++i) {
        n2t_transport *peer;
        n2t_client *c = handshake_reply(&peer, cases[i].role, cases[i].minor, cases[i].caps,
                                        cases[i].limit, cases[i].expected);
        n2t_client_destroy(c);
        n2t_transport_destroy(peer);
    }
}

static void continuation_modes(void)
{
    n2t_transport *a;
    n2t_client *c = handshake_reply(&a, N2T_CLIENT_ROLE_ADMIN, 1,
                                    N2T_CAP_SESSION_HISTORY | N2T_CAP_SESSION_VIEW, 256, 0);
    uint8_t bytes[256], row[128], uuid[16] = {[6] = 0x40, [8] = 0x80}, token[24] = {1};
    int size = n2t_encode_managed_info(row, sizeof row, &(n2t_managed_info){
        .session_id = 1, .launch_id = {uuid, 16}, .name = STR("test"), .plugin_id = STR("demo")});
    assert(size > 0);
    for (unsigned mode = 0; mode <= N2T_VIEW_MODE_PREVIEW; mode++) {
        SEND(c, session_continue, mode + 1, 1, {uuid, 16}, 0);
        int n = n2t_encode_session_view_reply(bytes + 12, sizeof bytes - 12, &(n2t_session_view_reply){
            mode + 1, {row, size}, mode, {token, mode ? 24 : 0}, 0, {0}});
        assert(n > 0);
        n2t_header h = {n, N2T_OP_SESSION_VIEW_REPLY, 0, 0};
        assert(n2t_encode_header(bytes, 12, &h) == 12);
        assert(n2t_transport_write(a, bytes, n + 12) == n + 12);
        assert(n2t_client_step(c, 1000) == 1);
        const uint8_t *body;
        size_t len;
        int fd;
        int rc = n2t_client_poll_frame(c, &h, &body, &len, &fd);
        assert(rc == (mode == N2T_VIEW_MODE_WRITER || mode == N2T_VIEW_MODE_SPECTATOR ? 1 : -EPROTO));
    }
    n2t_client_destroy(c);
    n2t_transport_destroy(a);
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    alarm(30);
    failed_admissions(argv[1]);
    handshake_limits();
    continuation_modes();
    n2t_server_config cfg;
    OK(n2t_server_config_defaults(&cfg));
    n2t_server *s = n2t_server_create(&cfg);
    n2t_server_config_free(&cfg);
    legacy(s);
    n2t_server_destroy(s);
    uint32_t previous = 0;
    uint8_t stale[16];
    integration(argv[1], &previous, stale);
    integration(argv[1], &previous, stale);
    puts("management integration passed");
}
