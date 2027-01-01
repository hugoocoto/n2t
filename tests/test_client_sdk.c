#define _GNU_SOURCE
#include "n2t_client.h"
#include "n2t_compress.h"
#include "n2t_frame.h"
#include "n2t_server.h"
#include "n2t_ws.h"
#include "n2t_fd_internal.h"
#include "n2t_tmp_internal.h"

#include <fcntl.h>
#include <sys/mman.h>

#if defined(__linux__) && defined(MFD_ALLOW_SEALING) && defined(F_SEAL_WRITE)
#define HAVE_SNAPSHOTS 1
#include "n2t_gpu_link.h"
/* Avoid the protocol's n2t_shm_attach typedef. */
#define n2t_shm_attach unused_shm_attach
#include "n2t_shm.h"
#undef n2t_shm_attach
#else
#define HAVE_SNAPSHOTS 0
#endif

#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "%s:%d: %s failed\n", __FILE__, __LINE__, #expr); abort(); \
} } while (0)
#define STRING_EQ(slice, literal) ((slice).len == sizeof(literal) - 1 && \
                                  !memcmp((slice).data, literal, sizeof(literal) - 1))
#define BYTES(literal) ((n2t_bytes){(const uint8_t *)(literal), sizeof(literal) - 1})

#ifdef N2T_TEST_TCP_FALLBACK
/* Link with --wrap as documented in review-bs3.typ. Real pollable streams
 * model addresses without depending on DNS order or network access. */
#include <netdb.h>
#include <netinet/tcp.h>

static void check_fd(int fd)
{
    int flags = fcntl(fd, F_GETFL);
    CHECK(flags >= 0 && (flags & O_NONBLOCK));
    flags = fcntl(fd, F_GETFD);
    CHECK(flags >= 0 && (flags & FD_CLOEXEC));
}

static struct sockaddr_in addresses[2] = {{.sin_family = AF_INET}, {.sin_family = AF_INET}};
static struct addrinfo candidates[3] = {
    {.ai_addr = (void *)&addresses[0], .ai_addrlen = sizeof addresses[0],
     .ai_next = &candidates[1]},
    {.ai_addr = (void *)&addresses[1], .ai_addrlen = sizeof addresses[1]}
};
static struct sockaddr_in6 ipv6 = {.sin6_family = AF_INET6};
static int attempts, peers[3], sockets[3], errors[3], nodelay, polls, timeout;
static enum { SERIAL, ALTERNATE, REFUSED, STALLED, TIE, RETRY, RESCUE,
              TWO_STALLS, LATE_SUCCESS, LAST_STALL, REPLACE_SECOND } race;
static int first_wait;
static n2t_crypto *handshake_peer;

int __real_poll(struct pollfd *, nfds_t, int);
int __wrap_poll(struct pollfd *fds, nfds_t count, int ms)
{
    if (handshake_peer && count == 2 && fds[0].events == POLLIN) {
        uint8_t hello[N2T_CRYPTO_HELLO_SIZE], reply[N2T_CRYPTO_HELLO_SIZE];
        CHECK(read(peers[0], hello, sizeof hello) == sizeof hello);
        CHECK(n2t_crypto_server_hello(handshake_peer, hello, sizeof hello, reply) == 0);
        CHECK(write(peers[0], reply, sizeof reply) == sizeof reply);
        handshake_peer = NULL;
        return __real_poll(fds, count, ms);
    }
    if (race) {
        ++polls;
        CHECK(ms > 0 && ms <= 10000);
        if (polls == 1) {
            CHECK(count == 1 && attempts == 1);
            first_wait = ms;
            return 0; /* The first address stays silent. */
        }
        if (race >= TWO_STALLS) {
            int replace = race == REPLACE_SECOND ? 1 : 0;
            CHECK(count == 2 && fds[1 - replace].fd == sockets[1 - replace]);
            if (polls == 2) {
                CHECK(attempts == 2 && fds[replace].fd == sockets[replace]);
                CHECK(ms > 250 && ms <= 2000);
                return 0;
            }
            CHECK(polls == 3 && attempts == 3 && fds[replace].fd == sockets[2]);
            char byte;
            CHECK(read(peers[replace], &byte, 1) == 0);
            CHECK(ms > 2000); /* No more candidates. */
            if (race == LAST_STALL) return 0;
            fds[race == LATE_SUCCESS ? 1 : replace].revents = POLLOUT;
            return 1;
        }
        if (race == RETRY && polls == 3) {
            CHECK(attempts == 3 && count == 1 && fds[0].fd == sockets[2]);
            return __real_poll(fds, count, ms);
        }
        if (race == RESCUE && polls == 3) {
            CHECK(attempts == 3 && count == 2);
            CHECK(fds[0].fd == sockets[0] && fds[1].fd == sockets[2]);
            fds[1].revents = POLLOUT;
            return 1;
        }
        CHECK(attempts == 2);
        if (polls == 2) {
            CHECK(count == 2 && fds[0].fd == sockets[0] && fds[1].fd == sockets[1]);
            if (race == STALLED) return 0;
            if (race == TIE || race == RETRY) return __real_poll(fds, count, ms);
            fds[1].revents = POLLOUT;
            return 1;
        }
        CHECK(race == REFUSED && polls == 3 && count == 1 && fds[0].fd == sockets[0]);
        return __real_poll(fds, count, ms);
    }
    CHECK(count == 1 && fds[0].events == POLLOUT);
    ++polls;
    if (timeout) {
        CHECK(ms > 0 && ms <= 10000);
        return 0;
    }
    return __real_poll(fds, count, ms);
}

int __wrap_getaddrinfo(const char *host, const char *service, const struct addrinfo *hints,
                       struct addrinfo **out)
{
    CHECK(!strcmp(host, "test.invalid") && !strcmp(service, "42"));
    CHECK(hints->ai_protocol == IPPROTO_TCP);
    *out = candidates;
    return 0;
}

void __wrap_freeaddrinfo(struct addrinfo *list) { CHECK(list == candidates); }

int __wrap_socket(int family, int type, int protocol)
{
    int pair[2];
    CHECK(!protocol && attempts < 3);
    CHECK(family == candidates[attempts].ai_addr->sa_family);
    CHECK(socketpair(AF_UNIX, type, 0, pair) == 0);
    sockets[attempts] = pair[0];
    peers[attempts] = pair[1];
    return pair[0];
}

int __wrap_connect(int fd, const struct sockaddr *addr, socklen_t len)
{
    check_fd(fd);
    CHECK(addr == candidates[attempts].ai_addr && len == candidates[attempts].ai_addrlen);
    ++attempts;
    errno = EINPROGRESS;
    return -1;
}

int __wrap_getsockopt(int fd, int level, int opt, void *value, socklen_t *len)
{
    CHECK(fd >= 0 && level == SOL_SOCKET && opt == SO_ERROR && *len == sizeof(int));
    int i = attempts - 1;
    while (i >= 0 && fd != sockets[i]) --i;
    CHECK(i >= 0 && fd == sockets[i]);
    *(int *)value = errors[i];
    return 0;
}

int __wrap_setsockopt(int fd, int level, int opt, const void *value, socklen_t len)
{
    CHECK(fd >= 0 && level == IPPROTO_TCP && opt == TCP_NODELAY);
    CHECK(len == sizeof(int) && *(const int *)value == 1);
    ++nodelay;
    return 0;
}

static void check_closed(void)
{
    char byte;
    for (int i = 0; i < attempts; ++i) {
        CHECK(read(peers[i], &byte, 1) == 0);
        CHECK(close(peers[i]) == 0);
    }
    attempts = nodelay = polls = 0;
}

static void test_encrypted_receive(void)
{
    n2t_keypair client, server;
    n2t_crypto peer;
    CHECK(!n2t_crypto_keypair(&client) && !n2t_crypto_keypair(&server));
    CHECK(!n2t_crypto_handshake_init(&peer, N2T_CRYPTO_SERVER, &server, client.pub, NULL));
    handshake_peer = &peer;
    n2t_client_crypto keys = {&client, server.pub, NULL};
    n2t_client *c = n2t_client_connect_tcp("test.invalid", 42, &keys);
    CHECK(c && !handshake_peer);

    /* Authenticate an empty record before the first frame, then split
     * the header across records. Repeat with a corrupt final tag. */
    uint8_t frame[N2T_HEADER_SIZE + 1], wire[sizeof frame + 3 * N2T_CRYPTO_OVERHEAD];
    n2t_header h = {1, N2T_OP_DRAW_LIST, 0, 9};
    CHECK(n2t_encode_header(frame, sizeof frame, &h) == N2T_HEADER_SIZE);
    frame[N2T_HEADER_SIZE] = 42;
    for (int corrupt = 0; corrupt <= 1; ++corrupt) {
        size_t used, n;
        CHECK(!n2t_crypto_seal(&peer, NULL, 0, wire, sizeof wire, &used));
        CHECK(!n2t_crypto_seal(&peer, frame, 5, wire + used, sizeof wire - used, &n));
        used += n;
        CHECK(!n2t_crypto_seal(&peer, frame + 5, sizeof frame - 5, wire + used,
                               sizeof wire - used, &n));
        CHECK(used + n == sizeof wire);
        if (corrupt) wire[sizeof wire - 1] ^= 1;
        CHECK(write(peers[0], wire, sizeof wire) == sizeof wire);
        int expected = corrupt ? -EACCES : 1;
        CHECK(n2t_client_step(c, 0) == expected);
        const uint8_t *p;
        int fd;
        CHECK(n2t_client_poll_frame(c, &h, &p, &n, &fd) == expected);
        if (!corrupt) CHECK(n == 1 && *p == 42 && h.target_id == 9 && fd == -1);
    }
    n2t_crypto_destroy(&peer);
    n2t_client_destroy(c);
    check_closed();
}

int main(void)
{
    n2t_client *c = n2t_client_connect_tcp("test.invalid", 42, NULL);
    CHECK(c && attempts == 1 && polls == 1 && nodelay == 1);
    n2t_client_destroy(c);
    check_closed();

    test_encrypted_receive();
    errors[0] = ECONNREFUSED;
    c = n2t_client_connect_tcp("test.invalid", 42, NULL);
    CHECK(c && attempts == 2 && polls == 2 && nodelay == 1);
    check_fd(n2t_client_fd(c));
    n2t_client_destroy(c);
    check_closed();

    errors[1] = EHOSTUNREACH;
    CHECK(!n2t_client_connect_tcp("test.invalid", 42, NULL) && errno == EHOSTUNREACH);
    CHECK(attempts == 2);
    check_closed();

    timeout = 1;
    candidates[0].ai_next = NULL;
    CHECK(!n2t_client_connect_tcp("test.invalid", 42, NULL) && errno == ETIMEDOUT);
    CHECK(attempts == 1 && polls == 1);
    check_closed();
    candidates[0].ai_next = &candidates[1];
    timeout = 0;

    n2t_transport *t = n2t_transport_tcp_connect("test.invalid", 42);
    CHECK(t);
    int fd = n2t_transport_get_fd(t);
    CHECK(n2t_transport_finish_connect(t) == -ECONNREFUSED);
    CHECK(n2t_transport_finish_connect(t) == -ECONNREFUSED);
    CHECK(attempts == 1 && polls == 1 && n2t_transport_get_fd(t) == fd);
    n2t_transport_destroy(t);
    check_closed();

    /* Two IPv4 addresses with a silent first endpoint. */
    addresses[1].sin_addr.s_addr = htonl(0xc0000202);
    race = ALTERNATE;
    errors[0] = errors[1] = 0;
    c = n2t_client_connect_tcp("test.invalid", 42, NULL);
    CHECK(c && attempts == 2 && first_wait <= 250 && n2t_client_fd(c) == sockets[1]);
    n2t_client_destroy(c);
    check_closed();

    candidates[0].ai_addr = (void *)&ipv6;
    candidates[0].ai_addrlen = sizeof ipv6;
    for (race = ALTERNATE; race <= TIE; ++race) {
        errors[1] = race == REFUSED ? ECONNREFUSED : 0;
        c = n2t_client_connect_tcp("test.invalid", 42, NULL);
        CHECK(attempts == 2 && first_wait <= 250);
        if (race == STALLED) {
            CHECK(!c && errno == ETIMEDOUT && !nodelay);
        } else {
            /* The original wins after refusal or simultaneous completion. */
            int winner = race == ALTERNATE ? 1 : 0;
            CHECK(c && nodelay == 1 && n2t_client_fd(c) == sockets[winner]);
            char byte;
            CHECK(read(peers[1 - winner], &byte, 1) == 0);
            n2t_client_destroy(c);
        }
        check_closed();
    }
    /* Resolver order is v6, v6, v4. Race the first v6 against v4, then
     * use the remaining v6 after both initial attempts fail together. */
    race = RETRY;
    struct sockaddr_in6 another = {.sin6_family = AF_INET6};
    candidates[2] = (struct addrinfo){.ai_addr = (void *)&another,
                                    .ai_addrlen = sizeof another, .ai_next = &candidates[1]};
    candidates[0].ai_next = &candidates[2];
    errors[0] = errors[1] = ECONNREFUSED;
    c = n2t_client_connect_tcp("test.invalid", 42, NULL);
    CHECK(c && attempts == 3 && polls == 3 && nodelay == 1);
    CHECK(n2t_client_fd(c) == sockets[2]);
    n2t_client_destroy(c);
    check_closed();
    /* IPv4 refuses while the first IPv6 address is still pending. */
    race = RESCUE;
    errors[0] = 0;
    c = n2t_client_connect_tcp("test.invalid", 42, NULL);
    CHECK(c && attempts == 3 && polls == 3 && nodelay == 1);
    CHECK(n2t_client_fd(c) == sockets[2]);
    n2t_client_destroy(c);
    check_closed();
    /* A second IPv6 candidate can replace a silent IPv6 socket while
     * the only IPv4 address keeps its chance to finish. */
    errors[1] = 0;
    for (race = TWO_STALLS; race <= REPLACE_SECOND; ++race) {
        if (race == REPLACE_SECOND) {
            /* With two IPv4 candidates, retain the only IPv6 attempt. */
            candidates[0].ai_next = &candidates[1];
            candidates[1].ai_next = &candidates[2];
            candidates[2] = (struct addrinfo){.ai_addr = (void *)&addresses[0],
                                              .ai_addrlen = sizeof addresses[0]};
        }
        c = n2t_client_connect_tcp("test.invalid", 42, NULL);
        CHECK(attempts == 3 && polls == 3);
        if (race == LAST_STALL) {
            CHECK(!c && errno == ETIMEDOUT && !nodelay);
        } else {
            int winner = race == LATE_SUCCESS ? 1 : 2;
            CHECK(c && nodelay == 1 && n2t_client_fd(c) == sockets[winner]);
            n2t_client_destroy(c);
        }
        check_closed();
    }
    puts("SDK address fallback passed");
    return 0;
}
#else

enum { TIMEOUT = 3000, SIDE = 16, LIMIT = SIDE * SIDE * 4 };
static const uint64_t caps = N2T_CAP_DRAW_LIST | N2T_CAP_RASTER_TILE | N2T_CAP_COMPOSE |
                             N2T_CAP_LZ4 | N2T_CAP_ZSTD | N2T_CAP_PUBSUB | N2T_CAP_SHARING;

static n2t_server *server(void)
{
    n2t_server_config cfg = {.max_clients = 4, .max_surfaces = 4, .max_payload_len = LIMIT};
    n2t_server *s = n2t_server_create(&cfg);
    CHECK(s);
    return s;
}

static void *serve(void *s)
{
    CHECK(n2t_server_run(s) == 0);
    return NULL;
}

static void stop(n2t_server *s, pthread_t thread)
{
    n2t_server_stop(s);
    CHECK(pthread_join(thread, NULL) == 0);
    n2t_server_destroy(s);
}

static uint32_t handshake(n2t_client *c, enum n2t_client_role role, bool local)
{
    CHECK(c);
    CHECK(n2t_client_handshake(c, role, caps | N2T_CAP_SHM | N2T_CAP_SHM_REPLAY, "sdk") == 0);
    const n2t_client_info *info = n2t_client_get_info(c);
    CHECK(info && info->client_id && info->role == role);
    CHECK(info->max_payload_len == LIMIT);
    uint64_t expected = caps | (local ? N2T_CAP_SHM : 0);
    if (HAVE_SNAPSHOTS && local && role == N2T_CLIENT_ROLE_VIEWER) expected |= N2T_CAP_SHM_REPLAY;
    CHECK(info->caps == expected);
    return info->client_id;
}

typedef struct {
    const uint8_t *data;
    size_t len;
} payload;

static payload receive(n2t_client *c, uint16_t op, uint32_t target)
{
    n2t_header h;
    payload p;
    int fd;
    CHECK(n2t_client_step(c, TIMEOUT) == 1);
    CHECK(n2t_client_poll_frame(c, &h, &p.data, &p.len, &fd) == 1);
    CHECK(fd == -1 && h.payload_len == p.len);
    if (h.opcode != op || h.target_id != target) {
        fprintf(stderr, "Expected %s on %u, got %s on %u\n", n2t_opcode_name(op), target,
                n2t_opcode_name(h.opcode), h.target_id);
        n2t_error e;
        if (h.opcode == N2T_OP_ERROR && n2t_decode_error(&e, p.data, p.len) == (int)p.len)
            fprintf(stderr, "%s failed: %d\n", n2t_opcode_name(e.failed_opcode), e.code);
        abort();
    }
    CHECK(h.flags == (op == N2T_OP_FRAME_COMMIT ? N2T_FLAG_END_OF_FRAME : 0));
    return p;
}

/* Decoded slices are valid only until the next receive on this client. */
#define READ(client, op, id, type, var) \
    n2t_##type var; \
    do { payload msg_ = receive(client, N2T_OP_##op, id); \
         CHECK(n2t_decode_##type(&var, msg_.data, msg_.len) == (int)msg_.len); \
    } while (0)

static uint32_t create_session(n2t_client *plugin)
{
    CHECK(n2t_client_session_create(plugin, "sdk") == 0);
    CHECK(n2t_client_want_write(plugin));
    READ(plugin, SESSION_CREATE, 0, session_create, created);
    CHECK(created.session_id && STRING_EQ(created.name, "sdk"));
    return created.session_id;
}

/* The reply also synchronizes requests from this client with the server. */
static void check_list(n2t_client *c, uint32_t session, unsigned clients)
{
    CHECK(n2t_client_session_list(c) == 0);
    READ(c, SESSION_LIST_REPLY, 0, session_list_reply, list);
    n2t_session_info info;
    CHECK(n2t_decode_session_info(&info, list.sessions.data, list.sessions.len) ==
          (int)list.sessions.len);
    CHECK(info.session_id == session && info.clients == clients && STRING_EQ(info.name, "sdk"));
}

static uint32_t surface(n2t_client *plugin, n2t_client *viewer, uint32_t session)
{
    CHECK(n2t_client_surface_create(plugin, session, SIDE, SIDE, 1) == 0);
    READ(plugin, SURFACE_CREATE, session, surface_create, created);
    uint32_t id = created.surface_id;
    CHECK(id && created.width == SIDE && created.height == SIDE && created.scale == 1);
    READ(viewer, SURFACE_CONFIGURE, id, surface_configure, cfg);
    CHECK(cfg.width == SIDE && cfg.height == SIDE && cfg.scale == 1);
    READ(viewer, SURFACE_TITLE, id, surface_title, title);
    CHECK(!title.title.len);
    return id;
}

static void commit(n2t_client *plugin, uint32_t id, unsigned seq)
{
    CHECK(n2t_client_frame_commit(plugin, id, seq) == 0);
    CHECK(n2t_client_flush(plugin, TIMEOUT) == 0);
    CHECK(!n2t_client_want_write(plugin));
}

static void acknowledge(n2t_client *viewer, uint32_t id, unsigned seq)
{
    READ(viewer, FRAME_COMMIT, id, frame_commit, frame);
    CHECK(frame.sequence == seq);
    CHECK(n2t_client_frame_ack(viewer, id, seq, 1) == 0);
    CHECK(n2t_client_flush(viewer, TIMEOUT) == 0);
}

static void pixels(n2t_client *viewer, uint32_t id, unsigned seq, const uint8_t *expected)
{
    unsigned y = 0;
    while (y < SIDE) {
        READ(viewer, RASTER_TILE, id, raster_tile, t);
        CHECK(t.format == N2T_PIXEL_FORMAT_RGBA8 && t.x == 0 && t.y == (int)y);
        CHECK(t.w == SIDE && t.stride == SIDE * 4 && t.h && t.h <= SIDE - y);
        CHECK(t.pixels.len == t.h * t.stride);
        CHECK(!memcmp(t.pixels.data, expected + y * t.stride, t.pixels.len));
        y += t.h;
    }
    acknowledge(viewer, id, seq);
}

static void rendering(n2t_client *plugin, n2t_client *viewer, uint32_t session, uint32_t id)
{
    CHECK(n2t_client_surface_title(plugin, id, "Canvas") == 0);
    n2t_draw_builder b;
    n2t_draw_clear clear = {0x112233ff};
    CHECK(n2t_draw_builder_init(&b) == 0);
    CHECK(n2t_draw_builder_clear(&b, &clear) == 0);
    CHECK(n2t_client_send_draw_list(plugin, id, &b) == 0);
    n2t_draw_builder_free(&b);
    commit(plugin, id, 1);
    READ(viewer, SURFACE_TITLE, id, surface_title, title);
    CHECK(STRING_EQ(title.title, "Canvas"));
    payload draw = receive(viewer, N2T_OP_DRAW_LIST, id);
    n2t_draw_iter it;
    n2t_draw_command cmd;
    CHECK(n2t_draw_iter_init(&it, draw.data, draw.len) == 0);
    CHECK(n2t_draw_iter_next(&it, &cmd) == 1 && cmd.header.opcode == N2T_DRAW_CLEAR);
    CHECK(cmd.body.clear.color == clear.color && n2t_draw_iter_next(&it, &cmd) == 0);
    acknowledge(viewer, id, 1);

    /* Raw pixels alone fill the negotiated limit. Only compressed tiles fit. */
    uint8_t data[LIMIT];
    n2t_raster_tile tile = {0, 0, SIDE, SIDE, N2T_PIXEL_FORMAT_RGBA8, SIDE * 4, {data, LIMIT}};
    const uint16_t codecs[] = {N2T_FLAG_COMPRESSED_LZ4, N2T_FLAG_COMPRESSED_ZSTD};
    for (unsigned i = 0; i < 2; ++i) {
        check_list(viewer, session, 2);
        memset(data, 0x41 + i, sizeof data);
        CHECK(n2t_client_send_raster_tile(plugin, id, &tile, 0) == -EMSGSIZE);
        CHECK(n2t_client_send_raster_tile(plugin, id, &tile, codecs[i]) == 0);
        commit(plugin, id, 2 + i);
        pixels(viewer, id, 2 + i, data);
    }
}

static void composition(n2t_client *plugin, n2t_client *viewer, uint32_t session, uint32_t id)
{
    uint32_t child = surface(plugin, viewer, session);
    CHECK(child != id);
    n2t_compose_embed placement = {child, 1, 2, 8, 9, 3};
    CHECK(n2t_client_compose_embed(plugin, id, &placement) == 0);
    CHECK(n2t_client_compose_remove(plugin, id, child) == 0);
    CHECK(n2t_client_flush(plugin, TIMEOUT) == 0);
    READ(viewer, COMPOSE_EMBED, id, compose_embed, m);
    CHECK(m.child_id == child && m.x == 1 && m.y == 2 && m.w == 8 && m.h == 9 && m.z == 3);
    READ(viewer, COMPOSE_REMOVE, id, compose_remove, removed);
    CHECK(removed.child_id == child);
}

static void input(n2t_client *plugin, n2t_client *viewer, uint32_t id)
{
    n2t_key_event key = {4, N2T_MODIFIER_CTRL, N2T_KEY_ACTION_PRESS};
    n2t_pointer_event pointer = {4, 5, 1, N2T_POINTER_ACTION_PRESS, 0};
    n2t_scroll_event scroll = {1, -2, N2T_MODIFIER_SHIFT};
    n2t_cursor_presence presence = {.client_id = n2t_client_get_info(viewer)->client_id,
                                    .x = pointer.x, .y = pointer.y, .visible = 1};
    CHECK(n2t_client_send_cursor_presence(viewer, id, &presence) == -ENOTSUP);
    CHECK(n2t_client_send_cursor_presence(NULL, id, &presence) == -EINVAL);
    CHECK(n2t_client_send_cursor_presence(viewer, 0, &presence) == -EINVAL);
    CHECK(n2t_client_send_cursor_presence(viewer, id, NULL) == -EINVAL);
    CHECK(!n2t_client_want_write(viewer));
    CHECK(n2t_client_send_focus(viewer, id, true) == 0);
    CHECK(n2t_client_send_key(viewer, id, &key) == 0);
    CHECK(n2t_client_send_text(viewer, id, "café") == 0);
    CHECK(n2t_client_send_pointer(viewer, id, &pointer) == 0);
    CHECK(n2t_client_send_scroll(viewer, id, &scroll) == 0);
    CHECK(n2t_client_clipboard_set(viewer, id, "text/plain", BYTES("a\0b")) == 0);
    CHECK(n2t_client_clipboard_get(viewer, id, "text/plain") == 0);
    READ(viewer, CLIPBOARD_DATA, id, clipboard_data, clip);
    CHECK(STRING_EQ(clip.mime, "text/plain") && STRING_EQ(clip.data, "a\0b"));
    READ(plugin, FOCUS_EVENT, id, focus_event, focus);
    CHECK(focus.focused == 1);
    READ(plugin, KEY_EVENT, id, key_event, k);
    CHECK(k.hid_usage == 4 && k.modifiers == key.modifiers && k.action == key.action);
    READ(plugin, TEXT_INPUT, id, text_input, t);
    CHECK(STRING_EQ(t.text, "café"));
    READ(plugin, POINTER_EVENT, id, pointer_event, p);
    CHECK(p.x == 4 && p.y == 5 && p.button == 1 && p.action == pointer.action);
    READ(plugin, SCROLL_EVENT, id, scroll_event, s);
    CHECK(s.dx == 1 && s.dy == -2 && s.modifiers == scroll.modifiers);
    CHECK(n2t_client_send_resize(viewer, id, 24, 32, 2) == 0);
    READ(viewer, SURFACE_CONFIGURE, id, surface_configure, cfg);
    CHECK(cfg.width == 24 && cfg.height == 32 && cfg.scale == 2);
    receive(plugin, N2T_OP_SURFACE_CONFIGURE, id);
    READ(plugin, RESIZE_EVENT, id, resize_event, r);
    CHECK(r.width == 24 && r.height == 32 && r.scale == 2);
}

static n2t_client *peer(n2t_server *s)
{
    int up[2], down[2];
    CHECK(pipe(up) == 0 && pipe(down) == 0);
    n2t_transport *a = n2t_transport_stdio_open(up[0], down[1]);
    n2t_transport *b = n2t_transport_stdio_open(down[0], up[1]);
    CHECK(a && b);
    CHECK(n2t_server_add_client(s, a, N2T_CONN_RAW) == 0);
    return n2t_client_from_transport(b);
}

static void test_sdk(void)
{
    n2t_server *s = server();
    n2t_client *plugin = peer(s), *viewer = peer(s), *spectator = peer(s);
    pthread_t thread;
    CHECK(pthread_create(&thread, NULL, serve, s) == 0);
    uint32_t a = handshake(plugin, N2T_CLIENT_ROLE_PLUGIN, false);
    uint32_t b = handshake(viewer, N2T_CLIENT_ROLE_VIEWER, false);
    uint32_t c = handshake(spectator, N2T_CLIENT_ROLE_SPECTATOR, false);
    CHECK(a != b && b != c && a != c);
    uint32_t session = create_session(plugin);
    check_list(viewer, session, 1);
    CHECK(n2t_client_session_attach(viewer, session, false) == 0);
    check_list(viewer, session, 2);
    CHECK(n2t_client_session_attach(spectator, session, true) == 0);
    CHECK(n2t_client_event_subscribe(spectator, session, "cwd.changed") == 0);
    check_list(spectator, session, 3);
    CHECK(n2t_client_event_publish(plugin, session, "cwd.changed", BYTES("/tmp")) == 0);
    check_list(plugin, session, 3);
    READ(spectator, EVENT_PUBLISH, session, event_publish, event);
    CHECK(STRING_EQ(event.topic, "cwd.changed") && STRING_EQ(event.payload, "/tmp"));
    CHECK(n2t_client_event_unsubscribe(spectator, session, "cwd.changed") == 0);
    check_list(spectator, session, 3);
    CHECK(n2t_client_event_publish(plugin, session, "cwd.changed", BYTES("/")) == 0);
    check_list(plugin, session, 3);
    CHECK(n2t_client_session_detach(spectator, session) == 0);
    check_list(spectator, session, 2);
    uint32_t id = surface(plugin, viewer, session);
    rendering(plugin, viewer, session, id);
    composition(plugin, viewer, session, id);
    input(plugin, viewer, id);
    stop(s, thread);
    n2t_client_destroy(spectator);
    n2t_client_destroy(viewer);
    n2t_client_destroy(plugin);
}

static void send_handshake_reply(int fd, uint8_t role, uint64_t granted, uint32_t limit)
{
    n2t_frame_writer reply;
    CHECK(n2t_frame_writer_init(&reply, 128) == 0);
    uint8_t bytes[32];
    n2t_hello_ack ack = {N2T_MAGIC_U32, N2T_VERSION_MAJOR, N2T_VERSION_MINOR, granted,
                         role, 1};
    int n = n2t_encode_hello_ack(bytes, sizeof bytes, &ack);
    CHECK(n > 0 && n2t_frame_writer_append(&reply, N2T_OP_HELLO_ACK, 0, 0, bytes, n) == 0);
    n = n2t_encode_capabilities(bytes, sizeof bytes, &(n2t_capabilities){granted, limit});
    CHECK(n > 0 && n2t_frame_writer_append(&reply, N2T_OP_CAPABILITIES, 0, 0, bytes, n) == 0);
    CHECK(write(fd, reply.buf.data, reply.buf.len) == (ssize_t)reply.buf.len);
    n2t_frame_writer_free(&reply);
}

static void check_handshake_reply(uint8_t role, uint64_t granted, uint32_t limit, int expected)
{
    int up[2], down[2];
    CHECK(pipe(up) == 0 && pipe(down) == 0);
    n2t_client *c = n2t_client_from_transport(n2t_transport_stdio_open(down[0], up[1]));
    CHECK(c);
    send_handshake_reply(down[1], role, granted, limit);
    CHECK(n2t_client_handshake(c, N2T_CLIENT_ROLE_VIEWER, N2T_CAP_POINTER_SOURCE, "sdk") ==
          expected);
    const n2t_client_info *info = n2t_client_get_info(c);
    if (expected)
        CHECK(!info);
    else
        CHECK(info && info->caps == granted && info->max_payload_len == limit);
    if (!expected && limit == LIMIT) {
        char text[LIMIT - 4 + 2];
        memset(text, 'x', sizeof text);
        text[sizeof text - 1] = 0;
        CHECK(n2t_client_send_text(c, 9, text) == -EMSGSIZE);
        CHECK(!n2t_client_want_write(c));
        text[sizeof text - 2] = 0;
        CHECK(n2t_client_send_text(c, 9, text) == 0);
    }
    n2t_client_destroy(c);
    CHECK(close(up[0]) == 0 && close(down[1]) == 0);
}

static void check_watch_exit(bool automation, n2t_bytes trailer, int expected)
{
    int up[2], down[2];
    CHECK(!pipe(up) && !pipe(down));
    n2t_client *c = n2t_client_from_transport(n2t_transport_stdio_open(down[0], up[1]));
    CHECK(c);
    uint64_t watch = N2T_CAP_SESSION_LIST | N2T_CAP_SESSION_WATCH;
    uint64_t requested = watch | N2T_CAP_TERM_AUTOMATION;
    send_handshake_reply(down[1], N2T_CLIENT_ROLE_ADMIN, automation ? requested : watch, LIMIT);
    CHECK(!n2t_client_handshake(c, N2T_CLIENT_ROLE_ADMIN, requested, "watch"));
    CHECK(!n2t_client_session_watch(c, &(n2t_session_watch){1, 1}));

    n2t_frame_writer w;
    CHECK(!n2t_frame_writer_init(&w, 256));
    uint8_t bytes[256], row[128], uuid[16] = {[6] = 0x40, [8] = 0x80};
    int n = n2t_encode_session_snapshot(bytes, sizeof bytes, &(n2t_session_snapshot){1, {0}});
    CHECK(n > 0 && !n2t_frame_writer_append(&w, N2T_OP_SESSION_SNAPSHOT, 0, 0, bytes, n));
    int size = n2t_encode_managed_info(row, sizeof row, &(n2t_managed_info){
        .session_id = 1, .launch_id = {uuid, 16}, .name = {"test", 4},
        .plugin_id = {"term", 4}, .managed = 1});
    CHECK(size > 0 && size + trailer.len <= sizeof row);
    memcpy(row + size, trailer.data, trailer.len);
    n = n2t_encode_session_event(bytes, sizeof bytes, &(n2t_session_event){
        1, 1, N2T_SESSION_CHANGE_EXITED, N2T_END_REASON_APP_EXIT, {row, size + trailer.len}});
    CHECK(n > 0 && !n2t_frame_writer_append(&w, N2T_OP_SESSION_EVENT, 0, 0, bytes, n));
    CHECK(write(down[1], w.buf.data, w.buf.len) == (ssize_t)w.buf.len);
    n2t_frame_writer_free(&w);
    receive(c, N2T_OP_SESSION_SNAPSHOT, 0);
    n2t_header h;
    payload p;
    int fd;
    CHECK(n2t_client_step(c, TIMEOUT) == 1);
    CHECK(n2t_client_poll_frame(c, &h, &p.data, &p.len, &fd) == expected);
    if (expected == 1) {
        n2t_management_reply reply;
        CHECK(!n2t_client_decode_management(&reply, &h, p.data, p.len));
        CHECK(reply.session_event.row.len == size + trailer.len);
    }
    n2t_client_destroy(c);
    CHECK(!close(up[0]) && !close(down[1]));
}

enum { DRAW_CAPS = N2T_CAP_DRAW_LIST | N2T_CAP_ZSTD | N2T_CAP_DRAW_ZSTD };

static void check_draw_frames(unsigned draws, uint64_t granted, const uint8_t *packed, size_t size,
                              n2t_bytes raw, int expected)
{
    int up[2], down[2];
    CHECK(pipe(up) == 0 && pipe(down) == 0);
    n2t_client *c = n2t_client_from_transport(n2t_transport_stdio_open(down[0], up[1]));
    CHECK(c);
    send_handshake_reply(down[1], N2T_CLIENT_ROLE_SPECTATOR, granted, raw.len);
    CHECK(!n2t_client_handshake(c, N2T_CLIENT_ROLE_SPECTATOR, DRAW_CAPS | N2T_CAP_ZSTD_PREFIX,
                                "sdk"));
    /* Three draws interleave another stream between the two on 42. */
    const uint32_t streams[] = {42, draws == 3 ? 43 : 42, 42};
    n2t_frame_writer w;
    CHECK(!n2t_frame_writer_init(&w, 1024));
    CHECK(!n2t_frame_writer_append(&w, N2T_OP_DRAW_LIST, N2T_FLAG_COMPRESSED_ZSTD, 42,
                                   packed, size));
    if (granted & N2T_CAP_ZSTD_PREFIX) {
        uint8_t delta[256] = {8, 16, 0, 0, 7};
        int n = n2t_compress_zstd_prefix(delta + 12, sizeof delta - 12, raw.data, raw.len, raw);
        CHECK(n > 0);
        for (int seq = 7; seq <= 8; ++seq) {
            uint8_t commit[8] = {seq};
            CHECK(!n2t_frame_writer_append(&w, N2T_OP_FRAME_COMMIT, N2T_FLAG_END_OF_FRAME,
                                           42, commit, sizeof commit));
            if (seq == 7 && draws != 1) {
                for (unsigned i = 0; i < draws; ++i)
                    CHECK(!n2t_frame_writer_append(&w, N2T_OP_DRAW_LIST, N2T_FLAG_COMPRESSED_ZSTD,
                                                   streams[i], packed, size));
                /* Try ACK 8 for empty and split commits, stale ACK 7 otherwise. */
                delta[4] = 8;
                continue;
            }
            CHECK(!n2t_frame_writer_append(&w, N2T_OP_DRAW_LIST,
                                           N2T_FLAG_COMPRESSED_ZSTD | N2T_FLAG_ZSTD_PREFIX,
                                           42, delta, n + 12));
        }
    }
    CHECK(!n2t_frame_writer_append(&w, N2T_OP_DRAW_LIST, 0, 43, "\0\0\0\0", 4));
    CHECK(write(down[1], w.buf.data, w.buf.len) == (ssize_t)w.buf.len);
    n2t_frame_writer_free(&w);
    if (granted & N2T_CAP_ZSTD_PREFIX) {
        for (int seq = 7; seq <= 8; ++seq) {
            for (unsigned i = 0; i < (seq == 7 ? 1 : draws); ++i) {
                uint64_t before = n2t_client_received_bytes(c);
                payload p = receive(c, N2T_OP_DRAW_LIST, streams[i]);
                if (seq == 7) CHECK(n2t_client_received_bytes(c) - before == N2T_HEADER_SIZE + size);
                CHECK(p.len == raw.len && !memcmp(p.data, raw.data, p.len));
            }
            receive(c, N2T_OP_FRAME_COMMIT, 42);
            CHECK(!n2t_client_frame_ack(c, 42, seq, 1));
        }
    }
    if (!expected) {
        payload p = receive(c, N2T_OP_DRAW_LIST, 42);
        CHECK(p.len == raw.len && !memcmp(p.data, raw.data, p.len));
        n2t_draw_iter it;
        n2t_draw_command cmd;
        CHECK(!n2t_draw_iter_init(&it, p.data, p.len));
        CHECK(n2t_draw_iter_next(&it, &cmd) == 1 && cmd.header.opcode == N2T_DRAW_CLEAR);
        READ(c, DRAW_LIST, 43, draw_list, next);
        CHECK(!next.commands.len);
    } else {
        int rc = n2t_client_step(c, TIMEOUT);
        n2t_header h;
        payload p;
        int fd;
        if (rc == 1) rc = n2t_client_poll_frame(c, &h, &p.data, &p.len, &fd);
        CHECK(rc == expected);
    }
    n2t_client_destroy(c);
    CHECK(close(up[0]) == 0 && close(down[1]) == 0);
}

static void check_draw_zstd(uint64_t granted, const uint8_t *packed, size_t size,
                            n2t_bytes raw, int expected)
{
    check_draw_frames(1, granted, packed, size, raw, expected);
}

static void test_draw_zstd(void)
{
    n2t_draw_builder b;
    n2t_bytes raw;
    CHECK(!n2t_draw_builder_init(&b));
    for (int i = 0; i < 410; ++i)
        CHECK(!n2t_draw_builder_clear(&b, &(n2t_draw_clear){0x112233ff}));
    CHECK(!n2t_draw_builder_finish(&b, &raw) && raw.len == 4104);
    uint8_t packed[512] = {8, 16, 0, 0};
    int n = n2t_compress_zstd(packed + 4, (sizeof packed - 4) / 2, raw.data, raw.len);
    CHECK(n > 0);
    check_draw_zstd(DRAW_CAPS, packed, n + 4, raw, 0);
    for (unsigned draws = 0; draws <= 3; ++draws)
        check_draw_frames(draws, DRAW_CAPS | N2T_CAP_ZSTD_PREFIX, packed, n + 4, raw, -EPROTO);
    check_draw_zstd(DRAW_CAPS ^ N2T_CAP_DRAW_ZSTD, packed, n + 4, raw, -EPROTO);
    check_draw_zstd(N2T_CAP_ZSTD, packed, n + 4, raw, -EPROTO);
    check_draw_zstd(N2T_CAP_DRAW_LIST, packed, n + 4, raw, -EPROTO);
    check_draw_zstd(DRAW_CAPS, packed, n + 4, (n2t_bytes){NULL, 10}, -EMSGSIZE);
    check_draw_zstd(DRAW_CAPS, packed, 3, raw, -EPROTO);
    check_draw_zstd(DRAW_CAPS, packed, n + 3, raw, -EPROTO);
    memcpy(packed + 4 + n, packed + 4, n);
    check_draw_zstd(DRAW_CAPS, packed, 2 * n + 4, raw, -EPROTO);
    packed[0] = 7;
    check_draw_zstd(DRAW_CAPS, packed, n + 4, raw, -EPROTO);
    packed[0] = 9;
    check_draw_zstd(DRAW_CAPS, packed, n + 4, raw, -EMSGSIZE);
    memset(packed, 0xff, 4);
    check_draw_zstd(DRAW_CAPS, packed, n + 4, raw, -EMSGSIZE);
    memset(packed, 0, 4);
    check_draw_zstd(DRAW_CAPS, packed, n + 4, raw, -EPROTO);
    packed[0] = 8;
    packed[1] = 16;
    b.buf.data[0]--; /* commands length leaves a trailing byte */
    n = n2t_compress_zstd(packed + 4, sizeof packed - 4, raw.data, raw.len);
    CHECK(n > 0);
    check_draw_zstd(DRAW_CAPS, packed, n + 4, raw, -EPROTO);
    n2t_draw_builder_free(&b);
}

static bool denied(int rc, const char *test)
{
    const char *allow = getenv("N2T_ALLOW_SANDBOX_SKIP");
    if ((rc == -EPERM || rc == -EACCES) && allow && !strcmp(allow, "1")) {
        fprintf(stderr, "SKIP %s: %s\n", test, strerror(-rc));
        return true;
    }
    CHECK(rc >= 0);
    return false;
}

static void check_frame_flags(uint16_t opcode, uint16_t flags, int expected)
{
    int up[2], down[2];
    CHECK(pipe(up) == 0 && pipe(down) == 0);
    n2t_client *c = n2t_client_from_transport(n2t_transport_stdio_open(down[0], up[1]));
    CHECK(c);
    uint8_t bytes[N2T_HEADER_SIZE + 8] = {[N2T_HEADER_SIZE] = 1};
    n2t_header h = {8, opcode, flags, opcode == N2T_OP_FRAME_COMMIT ? 1 : 0};
    CHECK(n2t_encode_header(bytes, sizeof bytes, &h) == N2T_HEADER_SIZE);
    CHECK(write(down[1], bytes, sizeof bytes) == sizeof bytes);
    CHECK(n2t_client_step(c, 0) == expected);
    n2t_client_destroy(c);
    CHECK(close(up[0]) == 0 && close(down[1]) == 0);
}

static void test_step_with_queued_output(void)
{
    n2t_transport *a, *b;
    if (denied(n2t_transport_socketpair(&a, &b), "queued output with descriptor passing"))
        return;
    n2t_client *c = n2t_client_from_transport(a), *peer = n2t_client_from_transport(b);
    CHECK(c && peer);

    uint8_t bytes[N2T_HEADER_SIZE + 8];
    n2t_header h = {8, N2T_OP_PONG, 0, 0};
    CHECK(n2t_encode_header(bytes, sizeof bytes, &h) == N2T_HEADER_SIZE);
    CHECK(n2t_encode_pong(bytes + N2T_HEADER_SIZE, 8, &(n2t_pong){42}) == 8);
    CHECK(n2t_transport_write(b, bytes, sizeof bytes) == sizeof bytes);
    CHECK(n2t_client_step(c, 0) == 1);

    int data[2];
    CHECK(pipe(data) == 0);
    n2t_shm_attach attach = {42, 0, 4, 1, 1, 4, N2T_PIXEL_FORMAT_RGBA8};
    CHECK(n2t_client_send_shm_attach(c, 1, &attach, data[0]) == 0);
    CHECK(n2t_client_send_text(c, 1, "input") == 0);
    READ(c, PONG, 0, pong, pong);
    CHECK(pong.nonce == 42 && n2t_client_want_write(c));

    /* A single output turn should finish the attach including its marker,
     * leaving the following text queued. */
    const uint8_t *body;
    size_t len;
    int fd;
    CHECK(n2t_client_step(peer, 0) == 1);
    CHECK(n2t_client_poll_frame(peer, &h, &body, &len, &fd) == 1);
    CHECK(h.opcode == N2T_OP_SHM_ATTACH && fd >= 0);
    char marker = 0;
    CHECK(write(data[1], "X", 1) == 1 && read(fd, &marker, 1) == 1 && marker == 'X');
    CHECK(n2t_client_flush(c, 0) == 0);
    READ(peer, TEXT_INPUT, 1, text_input, input);
    CHECK(STRING_EQ(input.text, "input"));
    CHECK(close(fd) == 0 && close(data[0]) == 0 && close(data[1]) == 0);
    n2t_client_destroy(peer);
    n2t_client_destroy(c);
}

#ifdef N2T_TEST_PARTIAL_IO
static n2t_transport *eof_stream;
#endif

/* A pipe writer stands in for shared storage. Its reader sees EOF only
 * after the final queued, in-flight or received reference is released. */
static void test_descriptor_reconnect(void)
{
    enum { QUEUED, IN_FLIGHT, UNPOLLED, CLAIMED, HALF_CLOSED };
    for (int stage = QUEUED; stage <= HALF_CLOSED; ++stage) {
        n2t_transport *a, *b;
        if (denied(n2t_transport_socketpair(&a, &b), "descriptor reconnect")) return;
        n2t_client *c = n2t_client_from_transport(a), *peer = n2t_client_from_transport(b);
        CHECK(c && peer);
        int data[2], fd = -1;
        CHECK(pipe(data) == 0);
        n2t_shm_attach attach = {42, 0, 4, 1, 1, 4, N2T_PIXEL_FORMAT_RGBA8};
        CHECK(n2t_client_send_shm_attach(c, 1, &attach, data[1]) == 0);
        CHECK(close(data[1]) == 0);
        if (stage == HALF_CLOSED) {
#ifdef N2T_TEST_PARTIAL_IO
            eof_stream = a;
#else
            if (shutdown(n2t_client_fd(peer), SHUT_WR) < 0 && denied(-errno, "Unix half-close")) {
                n2t_client_destroy(c);
                n2t_client_destroy(peer);
                CHECK(close(data[0]) == 0);
                return;
            }
#endif
            CHECK(n2t_client_step(c, 0) == -ECONNRESET);
#ifdef N2T_TEST_PARTIAL_IO
            eof_stream = NULL;
#endif
        } else if (stage != QUEUED) {
            CHECK(n2t_client_flush(c, 0) == 0);
        }
        n2t_client_destroy(c);
        if (stage >= UNPOLLED) CHECK(n2t_client_step(peer, 0) == 1);
        if (stage >= CLAIMED) {
            n2t_header h;
            const uint8_t *body;
            size_t len;
            CHECK(n2t_client_poll_frame(peer, &h, &body, &len, &fd) == 1);
            CHECK(h.opcode == N2T_OP_SHM_ATTACH && fd >= 0);
        }
        n2t_client_destroy(peer);
        if (fd >= 0) {
            CHECK(write(fd, "X", 1) == 1 && close(fd) == 0);
            char byte;
            CHECK(read(data[0], &byte, 1) == 1 && byte == 'X');
        }
        struct pollfd p = {data[0], POLLIN, 0};
        /* OpenBSD can defer closing unread SCM_RIGHTS descriptors. */
        CHECK(poll(&p, 1, stage == IN_FLIGHT ? TIMEOUT : 0) == 1 && (p.revents & POLLHUP));
        CHECK(close(data[0]) == 0);
    }
}

static void fill_pipe(n2t_transport *t)
{
    uint8_t pad[4096] = {0};
    ssize_t n;
    while ((n = n2t_transport_write(t, pad, sizeof pad)) > 0) {}
    CHECK(n == -EAGAIN);
    while ((n = n2t_transport_write(t, pad, 1)) > 0) {}
    CHECK(n == -EAGAIN);
}

#ifdef N2T_TEST_PARTIAL_IO
static n2t_transport *blocked_sender;

int __real_n2t_transport_send_fd(n2t_transport *, int);
int __wrap_n2t_transport_send_fd(n2t_transport *t, int fd)
{
    if (t == blocked_sender) return -EAGAIN;
    return __real_n2t_transport_send_fd(t, fd);
}

/* The first frame has left the byte queue but its marker is blocked.
 * Append another attachment, then either abandon both or resume in order. */
static void test_blocked_marker(bool resume)
{
    n2t_transport *a, *b;
    if (denied(n2t_transport_socketpair(&a, &b), "blocked descriptor")) return;
    n2t_client *c = n2t_client_from_transport(a), *peer = n2t_client_from_transport(b);
    CHECK(c && peer);
    int data[2][2];
    n2t_shm_attach attach = {42, 0, 4, 1, 1, 4, N2T_PIXEL_FORMAT_RGBA8};
    blocked_sender = a;
    for (unsigned i = 0; i < 2; ++i) {
        CHECK(pipe(data[i]) == 0);
        CHECK(n2t_client_send_shm_attach(c, i + 1, &attach, data[i][1]) == 0);
        CHECK(close(data[i][1]) == 0);
        CHECK(n2t_client_flush(c, 0) == -EAGAIN && n2t_client_want_write(c));
        CHECK(n2t_client_step(peer, 0) == 0);
    }
    blocked_sender = NULL;
    if (resume) CHECK(n2t_client_flush(c, 0) == 0 && !n2t_client_want_write(c));
    n2t_client_destroy(c);
    if (resume) {
        for (unsigned i = 0; i < 2; ++i) {
            n2t_header h;
            const uint8_t *body;
            size_t len;
            int fd;
            CHECK(n2t_client_step(peer, 0) == 1);
            CHECK(n2t_client_poll_frame(peer, &h, &body, &len, &fd) == 1);
            CHECK(h.opcode == N2T_OP_SHM_ATTACH && h.target_id == i + 1 && fd >= 0);
            char byte = 'A' + i;
            CHECK(write(fd, &byte, 1) == 1 && close(fd) == 0);
        }
    }
    CHECK(n2t_client_step(peer, 0) == -ECONNRESET);
    n2t_client_destroy(peer);
    for (unsigned i = 0; i < 2; ++i) {
        struct pollfd p = {data[i][0], POLLIN, 0};
        CHECK(poll(&p, 1, 0) == 1 && (p.revents & POLLHUP));
        char byte;
        if (resume) CHECK(read(p.fd, &byte, 1) == 1 && byte == 'A' + (int)i);
        CHECK(read(p.fd, &byte, 1) == 0 && close(p.fd) == 0);
    }
}

/* Feed one byte at each wait, keeping real pipe readiness and writes. */
static n2t_transport *fragment_peer;
static uint8_t input_frame[17];
static size_t injected;
enum fragment_mode { FULL_PIPE, DRAIN_PIPE, PRELOADED };
static enum fragment_mode fragment_mode;
static int writes;
static n2t_client *late_input;
static n2t_transport *closing_stream, *closing_peer;
static unsigned closing_writes, closing_reads;
static _Thread_local uintptr_t last_read_end;
static _Thread_local unsigned interruptions_left;

ssize_t __real_n2t_transport_read(n2t_transport *, void *, size_t);
ssize_t __wrap_n2t_transport_read(n2t_transport *t, void *buf, size_t len)
{
    if (t == eof_stream) return 0;
    if (t == closing_stream) {
        ++closing_reads;
        return __real_n2t_transport_read(t, buf, 1);
    }
    if (fragment_peer && t != fragment_peer && fragment_mode == PRELOADED && len > 1)
        len = 1;
    ssize_t n = __real_n2t_transport_read(t, buf, len);
    if (n > 0) last_read_end = (uintptr_t)buf + (size_t)n;
    return n;
}

ssize_t __real_n2t_transport_write(n2t_transport *, const void *, size_t);
ssize_t __wrap_n2t_transport_write(n2t_transport *t, const void *buf, size_t len)
{
    if (late_input) {
        /* The SDK saw EAGAIN, but input arrives before the bulk copy. */
        n2t_client *peer = late_input;
        late_input = NULL;
        CHECK(n2t_client_flush(peer, 0) == 0);
        CHECK(len <= 128 * 1024);
    }
    if (t == closing_stream && closing_peer) {
        if (++closing_writes == 1) return __real_n2t_transport_write(t, buf, 1);
        CHECK(closing_writes == 2 && closing_reads == 2);
        uint8_t byte;
        CHECK(n2t_transport_read(closing_peer, &byte, 1) == 1);
        n2t_client *peer = n2t_client_from_transport(closing_peer);
        CHECK(peer && n2t_client_send_text(peer, 1, "final") == 0);
        CHECK(n2t_client_flush(peer, 0) == 0);
        n2t_client_destroy(peer);
        closing_peer = NULL;
    }
    if (fragment_peer && t != fragment_peer) ++writes;
    return __real_n2t_transport_write(t, buf, len);
}

int __real_poll(struct pollfd *, nfds_t, int);
int __wrap_poll(struct pollfd *fds, nfds_t count, int ms)
{
    CHECK(!closing_stream);
    if (interruptions_left) {
        /* First interrupt immediately, then model a handler returning
         * after the original wait budget expires. */
        CHECK(interruptions_left > 1 && count == 2 && ms > 0);
        if (--interruptions_left == 1) CHECK(__real_poll(fds, count, ms) == 0);
        errno = EINTR;
        return -1;
    }
    if (fragment_peer) {
        CHECK(fragment_mode != PRELOADED && injected < sizeof input_frame && count == 2 && ms > 0);
        if (fragment_mode == DRAIN_PIPE && injected == 6 && writes == 1) {
            uint8_t pad[4096];
            ssize_t n;
            while ((n = n2t_transport_read(fragment_peer, pad, sizeof pad)) > 0) {}
            CHECK(n == -EAGAIN && fds[1].fd >= 0);
        } else {
            if (fragment_mode == DRAIN_PIPE && injected == 6)
                CHECK(writes == 2 && fds[1].fd < 0);
            CHECK(n2t_transport_write(fragment_peer, input_frame + injected, 1) == 1);
            ++injected;
        }
    }
    return __real_poll(fds, count, ms);
}

/* The peer replies and closes between an empty read and the second
 * write. A final frame is already readable when the write fails. */
static void test_close_during_short_write(bool local)
{
    n2t_transport *a, *b;
    if (local) {
        if (denied(n2t_transport_socketpair(&a, &b), "close during write")) return;
    } else {
        int up[2], down[2];
        CHECK(pipe(up) == 0 && pipe(down) == 0);
        a = n2t_transport_stdio_open(down[0], up[1]);
        b = n2t_transport_stdio_open(up[0], down[1]);
        CHECK(a && b);
    }
    n2t_client *c = n2t_client_from_transport(a);
    CHECK(c && n2t_client_send_text(c, 1, "pending") == 0);
    closing_stream = a;
    closing_peer = b;
    closing_writes = closing_reads = 0;
    int rc = n2t_client_step(c, 0);
    closing_stream = NULL;
    printf("close during write local=%d reads=%u writes=%u rc=%d\n",
           local, closing_reads, closing_writes, rc);
    CHECK(rc == 1 && closing_writes == 2 && !closing_peer);
    n2t_header h;
    const uint8_t *body;
    size_t len;
    int fd;
    n2t_text_input msg;
    CHECK(n2t_client_poll_frame(c, &h, &body, &len, &fd) == 1);
    CHECK(h.opcode == N2T_OP_TEXT_INPUT && fd == -1);
    CHECK(n2t_decode_text_input(&msg, body, len) == (int)len && STRING_EQ(msg.text, "final"));
    CHECK(n2t_client_step(c, 0) == -EPIPE);
    n2t_client_destroy(c);
}

/* A silent open input must not turn a broken write into an infinite wait. */
static void test_broken_write_idle_input(void)
{
    int up[2], down[2];
    CHECK(pipe(up) == 0 && pipe(down) == 0);
    n2t_transport *a = n2t_transport_stdio_open(down[0], up[1]);
    CHECK(a && close(up[0]) == 0);
    n2t_client *c = n2t_client_from_transport(a);
    CHECK(c && n2t_client_send_text(c, 1, "pending") == 0);
    closing_reads = 0;
    closing_stream = a;
    CHECK(n2t_client_step(c, -1) == -EPIPE && closing_reads == 2);
    closing_stream = NULL;
    CHECK(close(down[1]) == 0);
    n2t_client_destroy(c);
}

static void test_step_fragmented_pipe(enum fragment_mode mode)
{
    int up[2], down[2];
    CHECK(pipe(up) == 0 && pipe(down) == 0);
    n2t_transport *a = n2t_transport_stdio_open(down[0], up[1]);
    n2t_transport *b = n2t_transport_stdio_open(up[0], down[1]);
    CHECK(a && b);
    n2t_client *c = n2t_client_from_transport(a), *peer = n2t_client_from_transport(b);
    CHECK(c && peer);
    fill_pipe(a);
    CHECK(n2t_client_send_text(c, 1, "reply") == 0);
    CHECK(n2t_client_send_text(peer, 1, "x") == 0 && n2t_client_flush(peer, 0) == 0);
    if (mode != PRELOADED)
        CHECK(n2t_transport_read(a, input_frame, sizeof input_frame) == sizeof input_frame);
    injected = writes = 0;
    fragment_mode = mode;
    fragment_peer = b;
    READ(c, TEXT_INPUT, 1, text_input, input);
    fragment_peer = NULL;
    CHECK(STRING_EQ(input.text, "x") && (mode == PRELOADED || injected == sizeof input_frame));
    printf("fragmented pipe mode=%d writes=%d\n", mode, writes);
    CHECK(writes == (mode == PRELOADED ? 3 : 2));
    CHECK(n2t_client_want_write(c) == (mode != DRAIN_PIPE));
    if (mode == DRAIN_PIPE) {
        READ(peer, TEXT_INPUT, 1, text_input, reply);
        CHECK(STRING_EQ(reply.text, "reply"));
    }
    n2t_client_destroy(peer);
    n2t_client_destroy(c);
}
#endif

static void test_step_blocked_output(void)
{
    int up[2], down[2];
    CHECK(pipe(up) == 0 && pipe(down) == 0);
    n2t_transport *a = n2t_transport_stdio_open(down[0], up[1]);
    n2t_transport *b = n2t_transport_stdio_open(up[0], down[1]);
    CHECK(a && b);
    n2t_client *c = n2t_client_from_transport(a), *peer = n2t_client_from_transport(b);
    CHECK(c && peer);

#ifdef N2T_TEST_PARTIAL_IO
    /* Leave the wrapper armed after both interruptions to reject another wait. */
    interruptions_left = 3;
    int step = n2t_client_step(c, 20);
    CHECK(interruptions_left == 1);
    interruptions_left = 0;
#endif
    fill_pipe(a);
    CHECK(n2t_client_send_text(c, 1, "reply") == 0);
#ifdef N2T_TEST_PARTIAL_IO
    interruptions_left = 3;
    int flush = n2t_client_flush(c, 20);
    CHECK(interruptions_left == 1);
    interruptions_left = 0;
    printf("interrupted deadline step=%d flush=%d\n", step, flush);
    CHECK(step == 0 && flush == -EAGAIN);
#endif
    CHECK(n2t_client_step(c, 0) == 0 && n2t_client_want_write(c));

    CHECK(n2t_client_send_text(peer, 1, "first") == 0);
    CHECK(n2t_client_send_text(peer, 1, "second") == 0);
    CHECK(n2t_client_flush(peer, 0) == 0);
    READ(c, TEXT_INPUT, 1, text_input, first);
    CHECK(STRING_EQ(first.text, "first") && n2t_client_want_write(c));

    /* The second frame can already be buffered. Still service the reply. */
    uint8_t pad[4096];
    ssize_t n;
    while ((n = n2t_transport_read(b, pad, sizeof pad)) > 0) {}
    CHECK(n == -EAGAIN);
    READ(c, TEXT_INPUT, 1, text_input, second);
    CHECK(STRING_EQ(second.text, "second") && !n2t_client_want_write(c));
    READ(peer, TEXT_INPUT, 1, text_input, reply);
    CHECK(STRING_EQ(reply.text, "reply"));
    n2t_client_destroy(peer);
    n2t_client_destroy(c);
}

static void test_step_half_close(bool blocked)
{
    int up[2], down[2];
    CHECK(pipe(up) == 0 && pipe(down) == 0);
    n2t_transport *t = n2t_transport_stdio_open(down[0], up[1]);
    n2t_client *c = n2t_client_from_transport(t);
    CHECK(c);
    if (blocked) fill_pipe(t);
    CHECK(n2t_client_send_text(c, 1, "final") == 0);
    /* The peer has finished sending but is still reading replies. */
    CHECK(close(down[1]) == 0);
    CHECK(n2t_client_step(c, blocked ? -1 : 0) == -ECONNRESET);
    n2t_client_destroy(c);

    if (!blocked) {
        uint8_t bytes[64];
        ssize_t n = read(up[0], bytes, sizeof bytes);
        CHECK(n == N2T_HEADER_SIZE + 9);
        n2t_header h;
        n2t_text_input text;
        CHECK(n2t_decode_header(&h, bytes, n) == N2T_HEADER_SIZE);
        CHECK(h.opcode == N2T_OP_TEXT_INPUT && h.payload_len == 9);
        CHECK(n2t_decode_text_input(&text, bytes + N2T_HEADER_SIZE, h.payload_len) == 9);
        CHECK(STRING_EQ(text.text, "final"));
    }
    CHECK(close(up[0]) == 0);
}

/* A final diagnostic and reply can arrive while a request is still queued.
 * Unix streams need separate reads for each header and body. */
static void test_step_final_error(bool local, bool truncated)
{
    n2t_transport *a, *b;
    int up[2], down[2];
    if (local) {
        if (denied(n2t_transport_socketpair(&a, &b), "final diagnostic")) return;
    } else {
        CHECK(pipe(up) == 0 && pipe(down) == 0);
        a = n2t_transport_stdio_open(down[0], up[1]);
        b = n2t_transport_stdio_open(up[0], down[1]);
        CHECK(a && b);
    }
    n2t_client *c = n2t_client_from_transport(a);
    CHECK(c && n2t_client_send_text(c, 1, "pending") == 0);
    uint8_t bytes[64];
    n2t_error msg = {-EACCES, N2T_OP_TEXT_INPUT, {"read only", 9}};
    int n = n2t_encode_error(bytes + N2T_HEADER_SIZE, sizeof bytes - N2T_HEADER_SIZE, &msg);
    CHECK(n > 0);
    n2t_header h = {(uint32_t)n, N2T_OP_ERROR, 0, 0};
    CHECK(n2t_encode_header(bytes, sizeof bytes, &h) == N2T_HEADER_SIZE);
    size_t len = N2T_HEADER_SIZE + n - truncated;
    if (!truncated) {
        h = (n2t_header){8, N2T_OP_PONG, 0, 0};
        CHECK(n2t_encode_header(bytes + len, sizeof bytes - len, &h) == N2T_HEADER_SIZE);
        len += N2T_HEADER_SIZE;
        CHECK(n2t_encode_pong(bytes + len, sizeof bytes - len, &(n2t_pong){42}) == 8);
        len += 8;
    }
    CHECK(n2t_transport_write(b, bytes, len) == (ssize_t)len);
    /* With the last byte missing, leave input open but never send more. */
    int hold = truncated ? dup(n2t_transport_get_write_fd(b)) : -1;
    CHECK(!truncated || hold >= 0);
    n2t_transport_destroy(b);
    int rc = n2t_client_step(c, 0);
    if (truncated) {
        CHECK(rc == -EPIPE);
        CHECK(close(hold) == 0);
    } else {
        CHECK(rc == 1);
        const uint8_t *body;
        int fd;
        CHECK(n2t_client_poll_frame(c, &h, &body, &len, &fd) == 1);
        CHECK(h.opcode == N2T_OP_ERROR && fd == -1);
        CHECK(n2t_decode_error(&msg, body, len) == (int)len);
        CHECK(msg.code == -EACCES && STRING_EQ(msg.message, "read only"));
        CHECK(n2t_client_want_write(c));
        CHECK(n2t_client_flush(c, 0) == -EPIPE);
        READ(c, PONG, 0, pong, pong);
        CHECK(pong.nonce == 42);
        CHECK(n2t_client_step(c, 0) == -EPIPE);
    }
    n2t_client_destroy(c);
}

#ifdef N2T_TEST_BULK_ALLOC
static _Thread_local size_t allocations;
void *__real_malloc(size_t);
void *__real_realloc(void *, size_t);
void *__wrap_malloc(size_t size)
{
    ++allocations;
    return __real_malloc(size);
}
void *__wrap_realloc(void *ptr, size_t size)
{
    ++allocations;
    return __real_realloc(ptr, size);
}
#endif

static void test_receive_queue_reuse(void)
{
    int fds[2];
    CHECK(pipe(fds) == 0);
    n2t_transport *t = n2t_transport_stdio_open(fds[0], fds[1]);
    CHECK(t);
    n2t_client *c = n2t_client_from_transport(t);
    CHECK(c);
    enum { TOTAL = 32768, CHUNK = 4096 };
    uint8_t frame[TOTAL];
    n2t_header h = {TOTAL - N2T_HEADER_SIZE, N2T_OP_DRAW_LIST, 0, 9};
    CHECK(n2t_encode_header(frame, sizeof frame, &h) == N2T_HEADER_SIZE);
    for (unsigned pass = 0; pass < 2; ++pass) {
        for (size_t i = N2T_HEADER_SIZE; i < sizeof frame; ++i)
            frame[i] = (uint8_t)(i + pass);
        for (size_t i = 0; i < TOTAL - CHUNK; i += CHUNK) {
            CHECK(write(fds[1], frame + i, CHUNK) == CHUNK);
            CHECK(n2t_client_step(c, 0) == 0);
        }
        CHECK(write(fds[1], frame + TOTAL - CHUNK, CHUNK) == CHUNK);
        payload p = receive(c, h.opcode, h.target_id);
        CHECK(p.len == h.payload_len && !memcmp(p.data, frame + N2T_HEADER_SIZE, p.len));
#ifdef N2T_TEST_PARTIAL_IO
        if (pass) CHECK(last_read_end == (uintptr_t)(p.data + p.len));
#endif
    }

    /* A bad second header must roll back the entire read, even when
     * the first header describes a complete frame. */
    h.payload_len = 0;
    CHECK(n2t_encode_header(frame, sizeof frame, &h) == N2T_HEADER_SIZE);
    h.flags = N2T_FLAG_HAS_FD;
    CHECK(n2t_encode_header(frame + N2T_HEADER_SIZE, N2T_HEADER_SIZE, &h) == N2T_HEADER_SIZE);
    CHECK(write(fds[1], frame, 2 * N2T_HEADER_SIZE) == 2 * N2T_HEADER_SIZE);
    CHECK(n2t_client_step(c, 0) == -EINVAL);
    const uint8_t *data;
    size_t len;
    int fd;
    CHECK(n2t_client_poll_frame(c, &h, &data, &len, &fd) == 0);
    n2t_client_destroy(c);
}

static void test_bulk_encoding(void)
{
    n2t_transport *a, *b;
    if (denied(n2t_transport_socketpair(&a, &b), "bulk encoding")) return;
    n2t_client *c = n2t_client_from_transport(a), *peer = n2t_client_from_transport(b);
    CHECK(c && peer);
    char text[126];
    memset(text, 'x', sizeof text);
    uint8_t bytes[256];
    n2t_bytes data = {bytes, sizeof bytes};
    n2t_raster_tile tile = {0, 0, 8, 8, N2T_PIXEL_FORMAT_RGBA8, 32, data};
    for (unsigned pass = 0; pass < 2; ++pass) {
        /* Text payloads at and just above the stack buffer limit. */
        text[124] = 0;
        text[125] = 0;
        memset(bytes, 0x41, sizeof bytes);
#ifdef N2T_TEST_BULK_ALLOC
        allocations = 0;
#endif
        CHECK(n2t_client_send_text(c, 9, text) == 0);
        text[124] = 'x';
        CHECK(n2t_client_send_text(c, 0, text) == -EINVAL);
        CHECK(n2t_client_send_text(c, 9, text) == 0);
        CHECK(n2t_client_event_publish(c, 9, "test", data) == 0);
        CHECK(n2t_client_clipboard_set(c, 9, "text/plain", data) == 0);
        CHECK(n2t_client_send_raster_tile(c, 9, &tile, 0) == 0);
#ifdef N2T_TEST_BULK_ALLOC
        if (pass) CHECK(allocations == 0);
#endif
        memset(bytes, 0, sizeof bytes);
        CHECK(n2t_client_flush(c, TIMEOUT) == 0);
        memset(bytes, 0x41, sizeof bytes);
        READ(peer, TEXT_INPUT, 9, text_input, first);
        CHECK(first.text.len == 124 && !memcmp(first.text.data, text, 124));
        READ(peer, TEXT_INPUT, 9, text_input, second);
        CHECK(second.text.len == 125 && !memcmp(second.text.data, text, 125));
        READ(peer, EVENT_PUBLISH, 9, event_publish, event);
        CHECK(STRING_EQ(event.topic, "test") && event.payload.len == sizeof bytes);
        CHECK(!memcmp(event.payload.data, bytes, sizeof bytes));
        READ(peer, CLIPBOARD_SET, 9, clipboard_set, clip);
        CHECK(STRING_EQ(clip.mime, "text/plain") && clip.data.len == sizeof bytes);
        CHECK(!memcmp(clip.data.data, bytes, sizeof bytes));
        READ(peer, RASTER_TILE, 9, raster_tile, pixels);
        CHECK(pixels.stride == tile.stride && pixels.pixels.len == sizeof bytes);
        CHECK(!memcmp(pixels.pixels.data, bytes, sizeof bytes));
    }
    n2t_client_destroy(c);
    n2t_client_destroy(peer);
}

enum input_timing { READY_INPUT, BYTE_INPUT, LATE_INPUT };

static void test_step_bulk_fairness(enum input_timing timing)
{
    bool fragmented = timing == BYTE_INPUT;
    n2t_transport *a, *b;
    if (denied(n2t_transport_socketpair(&a, &b), "bulk output with interactive input"))
        return;
    n2t_client *c = n2t_client_from_transport(a), *peer = n2t_client_from_transport(b);
    CHECK(c && peer);
    static uint8_t data[512 * 1024];
    for (size_t i = 0; i < sizeof data; ++i) data[i] = (uint8_t)(i % 251);
    CHECK(n2t_client_clipboard_set(c, 1, "text/plain", (n2t_bytes){data, sizeof data}) == 0);
    CHECK(n2t_client_send_text(c, 1, "tail") == 0);

    /* A fresh local header and body share one output turn. Even under
     * one-byte reads, output must advance during a fragmented frame. */
    n2t_frame_reader reader;
    CHECK(n2t_frame_reader_init(&reader, sizeof data + 256) == 0);
    for (unsigned turn = 0; n2t_client_want_write(c); ++turn) {
        CHECK(turn < 1024);
        CHECK(n2t_client_send_text(peer, 1, "x") == 0);
        if (timing != LATE_INPUT) CHECK(n2t_client_flush(peer, 0) == 0);
#ifdef N2T_TEST_PARTIAL_IO
        if (timing == LATE_INPUT) late_input = peer;
        if (fragmented) {
            writes = 0;
            fragment_mode = PRELOADED;
            fragment_peer = b;
        }
#endif
        READ(c, TEXT_INPUT, 1, text_input, input);
#ifdef N2T_TEST_PARTIAL_IO
        CHECK(!late_input);
        fragment_peer = NULL;
        if (fragmented && !turn) CHECK(writes == 3);
#endif
        CHECK(STRING_EQ(input.text, "x"));
        uint8_t buf[16384];
        size_t sent = 0;
        ssize_t n;
        while ((n = n2t_transport_read(b, buf, sizeof buf)) > 0) {
            CHECK(n2t_frame_reader_feed(&reader, buf, (size_t)n) == 0);
            sent += (size_t)n;
        }
        size_t budget = (fragmented ? 3 : 1) * sizeof buf;
        if (timing == LATE_INPUT) budget += 128 * 1024;
        CHECK(n == -EAGAIN && sent > 0 && sent <= budget);
    }
    n2t_header h;
    const uint8_t *body;
    size_t len;
    n2t_clipboard_set clip;
    n2t_text_input tail;
    CHECK(n2t_frame_reader_pop(&reader, &h, &body, &len) == 1);
    CHECK(h.opcode == N2T_OP_CLIPBOARD_SET);
    CHECK(n2t_decode_clipboard_set(&clip, body, len) == (int)len);
    CHECK(clip.data.len == sizeof data && !memcmp(clip.data.data, data, sizeof data));
    CHECK(n2t_frame_reader_pop(&reader, &h, &body, &len) == 1);
    CHECK(h.opcode == N2T_OP_TEXT_INPUT && n2t_decode_text_input(&tail, body, len) == (int)len);
    CHECK(STRING_EQ(tail.text, "tail") && !reader.buf.len);
    n2t_frame_reader_free(&reader);
    n2t_client_destroy(peer);
    n2t_client_destroy(c);
}

#if HAVE_SNAPSHOTS
static int gpu_endpoint(n2t_client *c, uint32_t id, uint32_t *offer)
{
    n2t_header h;
    payload p;
    int fd;
    CHECK(n2t_client_step(c, TIMEOUT) == 1);
    CHECK(n2t_client_poll_frame(c, &h, &p.data, &p.len, &fd) == 1);
    CHECK(h.opcode == N2T_OP_GPU_LINK && h.target_id == id && fd >= 0);
    n2t_gpu_link link;
    CHECK(n2t_decode_gpu_link(&link, p.data, p.len) == (int)p.len);
    READ(c, GPU_READY, id, gpu_ready, ready);
    CHECK(link.link_id && ready.link_id == link.link_id);
    if (offer) *offer = link.link_id;
    return fd;
}

static void check_gpu_handshake(enum n2t_client_role role, uint64_t requested, uint64_t offered,
                                uint64_t granted, int expected)
{
    n2t_transport *a, *b;
    CHECK(!n2t_transport_socketpair(&a, &b));
    n2t_client *c = n2t_client_from_transport(a), *peer = n2t_client_from_transport(b);
    CHECK(c && peer);
    send_handshake_reply(n2t_transport_get_fd(b), role, granted, LIMIT);
    CHECK(n2t_client_handshake(c, role, requested, "sdk") == expected);
    payload p = receive(peer, N2T_OP_HELLO, 0);
    n2t_hello hello;
    CHECK(n2t_decode_hello(&hello, p.data, p.len) == (int)p.len && hello.caps == offered);
    n2t_client_destroy(peer);
    n2t_client_destroy(c);
}

static void test_gpu_link(void)
{
    uint64_t base = N2T_CAP_RASTER_TILE | N2T_CAP_SHM | N2T_CAP_GPU_LINK;
    uint64_t legacy = base | N2T_CAP_VISIBILITY, repair = legacy | N2T_CAP_GPU_REPAIR;
    uint64_t replay = base | N2T_CAP_SHM_REPLAY;
    check_gpu_handshake(N2T_CLIENT_ROLE_PLUGIN, legacy, legacy & ~(uint64_t)N2T_CAP_GPU_LINK, 0, 0);
    check_gpu_handshake(N2T_CLIENT_ROLE_PLUGIN, repair, repair, legacy, -EPROTO);
    check_gpu_handshake(N2T_CLIENT_ROLE_VIEWER, replay | N2T_CAP_GPU_REPAIR, replay, replay, 0);

    n2t_server *s = server();
    n2t_client *clients[4];
    for (unsigned i = 0; i < 4; ++i) {
        n2t_transport *a, *b;
        CHECK(!n2t_transport_socketpair(&a, &b));
        CHECK(!n2t_server_add_client(s, a, N2T_CONN_RAW));
        clients[i] = n2t_client_from_transport(b);
        CHECK(clients[i]);
    }
    pthread_t thread;
    CHECK(!pthread_create(&thread, NULL, serve, s));
    n2t_client *plugin = clients[0], *viewer = clients[1], *peer = clients[2];
    CHECK(!n2t_client_handshake(plugin, N2T_CLIENT_ROLE_PLUGIN, base | N2T_CAP_VISIBILITY | N2T_CAP_GPU_REPAIR, "wl"));
    CHECK(!n2t_client_handshake(viewer, N2T_CLIENT_ROLE_VIEWER, base | N2T_CAP_SHM_REPLAY, "gui"));
    CHECK(!n2t_client_handshake(peer, N2T_CLIENT_ROLE_VIEWER,
                               base | N2T_CAP_SHM_REPLAY | N2T_CAP_REMOTE_REPLAY, "remote"));
    CHECK(!(n2t_client_get_info(peer)->caps & N2T_CAP_GPU_LINK));
    CHECK(!n2t_client_handshake(clients[3], N2T_CLIENT_ROLE_PLUGIN, base | N2T_CAP_VISIBILITY, "legacy"));
    CHECK(!(n2t_client_get_info(clients[3])->caps & N2T_CAP_GPU_LINK));
    uint32_t session = create_session(plugin);
    CHECK(!n2t_client_session_attach(viewer, session, false));
    check_list(viewer, session, 2);
    uint32_t id = surface(plugin, viewer, session);
    receive(plugin, N2T_OP_VISIBILITY_EVENT, id);
    uint8_t data[LIMIT] = {0};
    n2t_raster_tile tile = {0, 0, 1, 1, N2T_PIXEL_FORMAT_RGBA8, 4, {data, 4}};
    CHECK(!n2t_client_send_raster_tile(plugin, id, &tile, 0));
    commit(plugin, id, 1);
    pixels(viewer, id, 1, data);
    uint32_t offer;
    int src = gpu_endpoint(plugin, id, &offer), dst = gpu_endpoint(viewer, id, NULL);
    int slot = n2t_shm_snapshot_fd(4), fd;
    n2t_gpu_frame frame = {.base_sequence = 1, .sequence = 1, .width = 1, .height = 1, .stride = 4};
    CHECK(slot >= 0 && !n2t_gpu_send(src, &frame, slot));
    n2t_gpu_frame received = {0};
    CHECK(n2t_gpu_receive(dst, &received, &fd) == 1);
    int flags = fcntl(fd, F_GETFD);
    CHECK(flags >= 0 && (flags & FD_CLOEXEC));
    CHECK(close(fd) == 0);
    CHECK(!n2t_gpu_release(dst, frame.sequence) && n2t_gpu_released(src, 1) == 1);
    n2t_gpu_frame invalid[] = {frame, frame, frame, frame};
    invalid[1].sequence = 3;
    invalid[2].sequence = invalid[3].sequence = 2;
    invalid[2].x = 1;
    invalid[3].base_sequence++;
    for (unsigned i = 0; i < sizeof invalid / sizeof *invalid; ++i) {
        CHECK(!n2t_gpu_send(src, &invalid[i], slot));
        CHECK(n2t_gpu_receive(dst, &received, &fd) == -EPROTO && fd == -1);
    }
    frame.sequence++;
    CHECK(!n2t_gpu_send(src, &frame, slot));
    CHECK(n2t_gpu_receive(dst, &received, &fd) == 1 && received.sequence == 2);
    close(fd);
    frame.height = 2;
    frame.sequence = 1;
    received = (n2t_gpu_frame){0};
    CHECK(!n2t_gpu_send(src, &frame, slot));
    CHECK(n2t_gpu_receive(dst, &received, &fd) == -EPROTO && fd == -1);
    close(slot);
    CHECK(!n2t_client_session_attach(peer, session, true));
    receive(peer, N2T_OP_SURFACE_CONFIGURE, id);
    CHECK(n2t_gpu_released(src, 1) == -EPIPE);
    close(src);
    close(dst);
    data[0] = 0xff;
    CHECK(!n2t_client_send_raster_tile(plugin, id, &tile, 0));
    commit(plugin, id, 2);
    CHECK(!n2t_client_gpu_retired(plugin, id, offer));
    CHECK(!n2t_client_flush(plugin, TIMEOUT));
    receive(peer, N2T_OP_SURFACE_TITLE, id);
    pixels(peer, id, 2, data);
    for (unsigned i = 0; i < 4; ++i) n2t_client_destroy(clients[i]);
    stop(s, thread);
}

static void test_snapshot_validation(void)
{
    const int required = F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_WRITE;
    const int all = required | F_SEAL_SEAL;
    const int seals[] = {F_SEAL_SHRINK, all ^ F_SEAL_SHRINK, all ^ F_SEAL_GROW, all ^ F_SEAL_WRITE};
    for (size_t i = 0; i < sizeof seals / sizeof *seals; ++i) {
        int fd = n2t_shm_snapshot_fd(4096);
        CHECK(fd >= 0 && !fcntl(fd, F_ADD_SEALS, seals[i]));
        CHECK(n2t_shm_check_snapshot(fd, 4096) == -EPERM);
        CHECK(!close(fd));
    }
    int fd = n2t_shm_snapshot_fd(4096);
    CHECK(fd >= 0 && !fcntl(fd, F_ADD_SEALS, required));
    /* F_SEAL_SEAL is optional. The three data seals cannot be removed. */
    CHECK(!n2t_shm_check_snapshot(fd, 4096));
    CHECK(n2t_shm_check_snapshot(fd, 4095) == -EINVAL);
    CHECK(!close(fd));
}
#endif

static void test_shm_replay(void)
{
    enum { W = 256, H = 256, SIZE = W * H * 4 };
    n2t_server_config cfg = {.max_clients = 4, .max_surfaces = 4, .max_payload_len = SIZE + 64};
    n2t_server *s = n2t_server_create(&cfg);
    CHECK(s);
    n2t_client *clients[4];
    for (unsigned i = 0; i < 4; ++i) {
        n2t_transport *a, *b;
        CHECK(!n2t_transport_socketpair(&a, &b));
        CHECK(!n2t_server_add_client(s, a, N2T_CONN_RAW));
        clients[i] = n2t_client_from_transport(b);
        CHECK(clients[i]);
    }
    pthread_t thread;
    CHECK(!pthread_create(&thread, NULL, serve, s));
    n2t_client *plugin = clients[0], *viewer = clients[1];
    uint64_t base = N2T_CAP_RASTER_TILE | N2T_CAP_SHM;
    CHECK(!n2t_client_handshake(plugin, N2T_CLIENT_ROLE_PLUGIN, base, "source"));
    uint32_t session = create_session(plugin);
    for (unsigned i = 1; i < 4; ++i) {
        uint64_t offer = base | (i == 2 ? 0 : N2T_CAP_SHM_REPLAY) |
                         (i == 3 ? N2T_CAP_REMOTE_REPLAY : 0);
        CHECK(!n2t_client_handshake(clients[i], N2T_CLIENT_ROLE_VIEWER, offer, "viewer"));
        CHECK(!!(n2t_client_get_info(clients[i])->caps & N2T_CAP_SHM_REPLAY) ==
              (HAVE_SNAPSHOTS && i == 1));
        CHECK(!n2t_client_session_attach(clients[i], session, false));
        check_list(clients[i], session, i + 1);
    }
    CHECK(!n2t_client_surface_create(plugin, session, W, H, 1));
    READ(plugin, SURFACE_CREATE, session, surface_create, created);
    uint32_t id = created.surface_id;
    for (unsigned i = 1; i < 4; ++i) {
        receive(clients[i], N2T_OP_SURFACE_CONFIGURE, id);
        receive(clients[i], N2T_OP_SURFACE_TITLE, id);
    }
    static uint8_t data[SIZE];
#if HAVE_SNAPSHOTS
    static uint8_t copy[SIZE];
    uint32_t buffers[5] = {0};
#endif
    for (unsigned seq = 1; seq <= 4; ++seq) {
        for (size_t j = 0; j < SIZE; ++j) data[j] = (uint8_t)(j * 17 + seq);
        n2t_raster_tile tile = {0, 0, W, H, N2T_PIXEL_FORMAT_RGBA8, W * 4, {data, SIZE}};
        CHECK(!n2t_client_send_raster_tile(plugin, id, &tile, 0));
        commit(plugin, id, seq);
        for (unsigned i = 1; i < 4; ++i) {
            n2t_client *c = clients[i];
#if HAVE_SNAPSHOTS
            if (i == 1 && seq != 3) {
                n2t_header h;
                payload p;
                int fd;
                CHECK(n2t_client_step(c, TIMEOUT) == 1);
                CHECK(n2t_client_poll_frame(c, &h, &p.data, &p.len, &fd) == 1);
                CHECK(h.opcode == N2T_OP_SHM_ATTACH && h.target_id == id && fd >= 0);
                n2t_shm_attach a;
                CHECK(n2t_decode_shm_attach(&a, p.data, p.len) == (int)p.len);
                CHECK(a.buffer_id && a.size == SIZE && !a.offset && a.stride == W * 4);
                CHECK(fcntl(fd, F_GETFD) & FD_CLOEXEC);
                CHECK(!n2t_shm_check_snapshot(fd, SIZE));
                CHECK(pwrite(fd, "x", 1, 0) < 0 && errno == EPERM);
                CHECK(ftruncate(fd, 0) < 0 && errno == EPERM);
                CHECK(pread(fd, copy, SIZE, 0) == SIZE && !memcmp(data, copy, SIZE));
                CHECK(!close(fd));
                READ(c, SHM_DAMAGE, id, shm_damage, d);
                CHECK(d.buffer_id == a.buffer_id && d.sequence == seq &&
                      !d.x && !d.y && d.w == W && d.h == H);
                buffers[seq] = a.buffer_id;
                if (seq == 2) CHECK(a.buffer_id != buffers[1]);
                if (seq == 4) CHECK(a.buffer_id != buffers[2]);
            } else
#endif
            {
                READ(c, RASTER_TILE, id, raster_tile, t);
                CHECK(t.pixels.len == SIZE && !memcmp(t.pixels.data, data, SIZE));
            }
            acknowledge(c, id, seq);
        }
#if HAVE_SNAPSHOTS
        /* Withhold both releases across ACKs. Releasing one restores SHM. */
        if (seq == 3) CHECK(!n2t_client_send_shm_release(viewer, id, buffers[1]));
#endif
        check_list(viewer, session, 4);
    }
#if HAVE_SNAPSHOTS
    CHECK(!n2t_client_send_shm_release(viewer, id, buffers[2]));
#endif
    check_list(viewer, session, 4);
    n2t_raster_tile hover = {9, 7, 1, 1, N2T_PIXEL_FORMAT_RGBA8, 4, BYTES("abcd")};
    CHECK(!n2t_client_send_raster_tile(plugin, id, &hover, 0));
    commit(plugin, id, 5);
    READ(viewer, RASTER_TILE, id, raster_tile, small);
    CHECK(small.x == 9 && small.y == 7 && small.w == 1 && small.h == 1 &&
          !memcmp(small.pixels.data, "abcd", 4));
    acknowledge(viewer, id, 5);
    CHECK(!n2t_client_send_resize(viewer, id, W + 1, H, 1));
    READ(viewer, SURFACE_CONFIGURE, id, surface_configure, resized);
    CHECK(resized.width == W + 1);
#if HAVE_SNAPSHOTS
    CHECK(!n2t_client_send_shm_release(viewer, id, buffers[4]));
#endif
    check_list(viewer, session, 4);
    for (unsigned i = 0; i < 4; ++i) n2t_client_destroy(clients[i]);
    stop(s, thread);
}

static const char *test_tmpdir(void)
{
#ifdef __ANDROID__
    static char prefix_tmp[PATH_MAX];
    return n2t_tmp_dir(prefix_tmp);
#else
    return "/tmp";
#endif
}

static void test_unix(void)
{
    char dir[128], path[N2T_SOCKET_PATH_CAP], uri[192];
    int n = snprintf(dir, sizeof dir, "%s/n2t-sdk-XXXXXX", test_tmpdir());
    CHECK(n > 0 && (size_t)n < sizeof dir);
    CHECK((size_t)n + sizeof "/socket" <= sizeof path);
    CHECK(mkdtemp(dir));
    n = snprintf(path, sizeof path, "%s/socket", dir);
    CHECK(n > 0 && (size_t)n < sizeof path);
    n = snprintf(uri, sizeof uri, "unix://%s", path);
    CHECK(n > 0 && (size_t)n < sizeof uri);
    n2t_server *s = server();
    if (denied(n2t_server_listen_unix(s, path), "Unix listener")) {
        n2t_server_destroy(s);
        CHECK(rmdir(dir) == 0);
        return;
    }
    pthread_t thread;
    CHECK(pthread_create(&thread, NULL, serve, s) == 0);
    n2t_client *plugin = n2t_client_connect_uri(uri, NULL);
    n2t_client *viewer = n2t_client_connect_unix(path);
    handshake(plugin, N2T_CLIENT_ROLE_PLUGIN, true);
    handshake(viewer, N2T_CLIENT_ROLE_VIEWER, true);
    uint32_t session = create_session(plugin);
    CHECK(n2t_client_session_attach(viewer, session, false) == 0);
    check_list(viewer, session, 2);
    uint32_t id = surface(plugin, viewer, session);
    int fd = n2t_tmpfd("sdk");
    if (!denied(fd < 0 ? -errno : 0, "shared memory")) {
        uint8_t data[LIMIT];
        for (size_t i = 0; i < LIMIT; ++i)
            data[i] = (uint8_t)i;
        CHECK(write(fd, data, LIMIT) == LIMIT);
        n2t_shm_attach attach = {42, 0, LIMIT, SIDE, SIDE, SIDE * 4, N2T_PIXEL_FORMAT_RGBA8};
        n2t_shm_damage damage = {42, 0, 0, SIDE, SIDE, 1};
        CHECK(n2t_client_send_shm_attach(plugin, id, &attach, fd) == 0);
        CHECK(n2t_client_send_shm_damage(plugin, id, &damage) == 0);
        commit(plugin, id, 1);
        READ(plugin, SHM_RELEASE, id, shm_release, release);
        CHECK(release.buffer_id == 42);
        pixels(viewer, id, 1, data);
        CHECK(close(fd) == 0);
    }
    stop(s, thread);
    n2t_client_destroy(plugin);
    n2t_client_destroy(viewer);
    CHECK(rmdir(dir) == 0);
}

typedef struct {
    n2t_server *server;
    int listener;
    n2t_client_transport_kind kind;
} endpoint;

static void *accept_one(void *arg)
{
    endpoint *ep = arg;
    struct pollfd p = {ep->listener, POLLIN, 0};
    CHECK(poll(&p, 1, TIMEOUT) == 1);
    n2t_transport *t = n2t_transport_tcp_accept(ep->listener);
    CHECK(t && n2t_server_add_client(ep->server, t, ep->kind) == 0);
    return serve(ep->server);
}

static void test_network_uri(bool ws)
{
    int fd = n2t_transport_tcp_listen("127.0.0.1", 0, 1);
    if (denied(fd, ws ? "WebSocket listener" : "TCP listener")) return;
    struct sockaddr_in addr;
    socklen_t len = sizeof addr;
    CHECK(getsockname(fd, (struct sockaddr *)&addr, &len) == 0);
    char uri[80];
    snprintf(uri, sizeof uri, "%s://127.0.0.1:%u%s", ws ? "ws" : "tcp",
             (unsigned)ntohs(addr.sin_port), ws ? "/sdk" : "");
    endpoint ep = {server(), fd, ws ? N2T_CONN_WS : N2T_CONN_RAW};
    pthread_t thread;
    CHECK(pthread_create(&thread, NULL, accept_one, &ep) == 0);
    n2t_client *c = n2t_client_connect_uri(uri, NULL);
    handshake(c, N2T_CLIENT_ROLE_VIEWER, false);
    stop(ep.server, thread);
    n2t_client_destroy(c);
    CHECK(close(fd) == 0);
}

static void send_ws(int fd, bool fin, uint8_t opcode, uint8_t *payload, size_t len)
{
    uint8_t wire[64];
    size_t n;
    n2t_ws_frame f = {fin, opcode, payload, len};
    CHECK(n2t_ws_encode_frame(false, NULL, &f, wire, sizeof wire, &n) == 0);
    CHECK(send(fd, wire, n, N2T_SEND_FLAGS) == (ssize_t)n);
}

typedef struct {
    int listener;
    int proceed;
} ws_message_peer;

static void *send_ws_messages(void *arg)
{
    ws_message_peer *peer = arg;
    struct pollfd p = {peer->listener, POLLIN, 0};
    CHECK(poll(&p, 1, TIMEOUT) == 1);
    int fd = accept(p.fd, NULL, NULL);
    CHECK(fd >= 0 && !n2t_no_sigpipe(fd));
    char http[512], key[25];
    size_t len = 0, used;
    p.fd = fd;
    do {
        CHECK(len < sizeof http && poll(&p, 1, TIMEOUT) == 1);
        ssize_t got = read(fd, http + len, sizeof http - len);
        CHECK(got > 0);
        len += (size_t)got;
    } while (n2t_ws_parse_upgrade(http, len, key, &used) == N2T_WS_MORE);
    CHECK(n2t_ws_parse_upgrade(http, len, key, &used) == N2T_WS_OK);
    CHECK(n2t_ws_build_accept(key, http, sizeof http, &len) == 0);
    uint8_t packets[2 * (N2T_HEADER_SIZE + 8)];
    n2t_header h = {8, N2T_OP_PONG, 0, 0};
    size_t size = sizeof packets / 2;
    CHECK(n2t_encode_header(packets, size, &h) == N2T_HEADER_SIZE);
    CHECK(n2t_encode_pong(packets + N2T_HEADER_SIZE, 8, &(n2t_pong){42}) == 8);
    memcpy(packets + size, packets, size);
    /* Finish the upgrade and start a fragmented message in one write. */
    CHECK(send(fd, http, len - 2, N2T_SEND_FLAGS) == (ssize_t)len - 2);
    n2t_ws_frame first = {false, N2T_WS_BINARY, packets, 5};
    char *tail = http + len - 2;
    CHECK(n2t_ws_encode_frame(false, NULL, &first, (uint8_t *)tail + 2,
                              sizeof http - len, &used) == 0);
    CHECK(send(fd, tail, used + 2, N2T_SEND_FLAGS) == (ssize_t)used + 2);
    p.fd = peer->proceed;
    char proceed;
    CHECK(poll(&p, 1, TIMEOUT) == 1 && read(p.fd, &proceed, 1) == 1);
    send_ws(fd, true, N2T_WS_CONTINUATION, packets + 5, size - 5);
    send_ws(fd, true, N2T_WS_BINARY, packets, sizeof packets);
    CHECK(close(fd) == 0);
    return NULL;
}

static void test_ws_message_boundary(void)
{
    int fd = n2t_transport_tcp_listen("127.0.0.1", 0, 1);
    if (denied(fd, "WebSocket message boundary")) return;
    struct sockaddr_in addr;
    socklen_t len = sizeof addr;
    CHECK(getsockname(fd, (struct sockaddr *)&addr, &len) == 0);
    char uri[64];
    snprintf(uri, sizeof uri, "ws://127.0.0.1:%u", (unsigned)ntohs(addr.sin_port));
    int proceed[2];
    CHECK(pipe(proceed) == 0);
    ws_message_peer peer = {fd, proceed[0]};
    pthread_t thread;
    CHECK(pthread_create(&thread, NULL, send_ws_messages, &peer) == 0);
    n2t_client *c = n2t_client_connect_uri(uri, NULL);
    CHECK(c);
    struct pollfd read_fd = {n2t_client_fd(c), POLLIN, 0};
    CHECK(poll(&read_fd, 1, TIMEOUT) == 1 && (read_fd.revents & POLLIN));
    CHECK(write(proceed[1], "x", 1) == 1);
    READ(c, PONG, 0, pong, pong);
    CHECK(pong.nonce == 42);
    CHECK(n2t_client_step(c, TIMEOUT) == -EPROTO);
    n2t_client_destroy(c);
    CHECK(pthread_join(thread, NULL) == 0 && close(fd) == 0);
    CHECK(close(proceed[0]) == 0 && close(proceed[1]) == 0);
}

static void test_parser(void)
{
    const char *invalid[] = {NULL, "", "http://host", "tcp://host", "tcp://host:0",
        "tcp://host:65536", "tcp://host:42/path", "ssh:///cmd", "ws://host:abc/path"};
    for (size_t i = 0; i < sizeof invalid / sizeof *invalid; ++i) {
        errno = 0;
        CHECK(!n2t_client_connect_uri(invalid[i], NULL) && errno == EINVAL);
    }
}

static int fake_ssh(int argc, char **argv)
{
    if (argc < 4 || strcmp(argv[argc - 3], "--") || strcmp(argv[argc - 2], "demo") ||
        strcmp(argv[argc - 1], "bridge"))
        return 1;
    return write(STDOUT_FILENO, "x", 1) != 1;
}

static void test_ssh_uri(const char *binary)
{
    char dir[128];
    int n = snprintf(dir, sizeof dir, "%s/n2t-path-XXXXXX", test_tmpdir());
    CHECK(n > 0 && (size_t)n < sizeof dir);
    CHECK(mkdtemp(dir));
    char ssh_path[sizeof dir + sizeof "/ssh"];
    snprintf(ssh_path, sizeof ssh_path, "%s/ssh", dir);
    char *self = realpath(binary, NULL);
    CHECK(self && symlink(self, ssh_path) == 0);
    free(self);
    const char *path = getenv("PATH");
    char *saved = path ? strdup(path) : NULL;
    CHECK(!path || saved);
    CHECK(setenv("PATH", dir, 1) == 0);

    const char *uri = "ssh://demo/bridge";
    n2t_client *c = n2t_client_connect_uri(uri, NULL);
    CHECK(c);
    struct pollfd ready = {n2t_client_fd(c), POLLIN, 0};
    char byte;
    CHECK(poll(&ready, 1, TIMEOUT) == 1 && (ready.revents & POLLIN));
    CHECK(read(ready.fd, &byte, 1) == 1 && byte == 'x');
    n2t_client_destroy(c);

    CHECK(unlink(ssh_path) == 0);
    errno = 0;
    c = n2t_client_connect_uri(uri, NULL);
    if (c) {
        /* POSIX also allows exec failure to surface as child exit 127. */
        CHECK(n2t_client_step(c, TIMEOUT) == -ECONNRESET);
        int status;
        pid_t child;
        /* This test runs before any other test starts children. */
        do {
            child = waitpid(-1, &status, 0);
        } while (child < 0 && errno == EINTR);
        CHECK(child > 0 && WIFEXITED(status) && WEXITSTATUS(status) == 127);
        n2t_client_destroy(c);
    } else {
        CHECK(errno == ENOENT);
    }
    CHECK((saved ? setenv("PATH", saved, 1) : unsetenv("PATH")) == 0);
    free(saved);
    CHECK(rmdir(dir) == 0);
}

int main(int argc, char **argv)
{
    const char *slash = argc ? strrchr(argv[0], '/') : NULL;
    if (argc && !strcmp(slash ? slash + 1 : argv[0], "ssh"))
        return fake_ssh(argc, argv);
    test_parser();
    test_ssh_uri(argv[0]);
    check_handshake_reply(N2T_CLIENT_ROLE_PLUGIN, 0, LIMIT, -EPROTO);
    check_handshake_reply(N2T_CLIENT_ROLE_VIEWER, 0, LIMIT, 0);
    check_handshake_reply(N2T_CLIENT_ROLE_VIEWER, 0, 10, 0);
    check_handshake_reply(N2T_CLIENT_ROLE_VIEWER, N2T_CAP_POINTER_SOURCE, 20, -EPROTO);
    check_handshake_reply(N2T_CLIENT_ROLE_VIEWER, N2T_CAP_POINTER_SOURCE, 21, 0);
    check_watch_exit(false, BYTES(""), 1);
    check_watch_exit(false, BYTES("\7\0"), -EPROTO);
    check_watch_exit(true, BYTES(""), 1);
    check_watch_exit(true, BYTES("\7\0"), 1);
    check_watch_exit(true, BYTES("\0\017"), 1);
    check_watch_exit(true, BYTES("\7\017"), -EPROTO);
    check_watch_exit(true, BYTES("\7"), -EPROTO);
    check_watch_exit(true, BYTES("\7\0\0"), -EPROTO);
    check_frame_flags(N2T_OP_FRAME_COMMIT, N2T_FLAG_END_OF_FRAME, 1);
    check_frame_flags(N2T_OP_FRAME_COMMIT, 0, -EPROTO);
    check_frame_flags(N2T_OP_PONG, N2T_FLAG_END_OF_FRAME, -EPROTO);
    test_draw_zstd();
    test_sdk();
    test_descriptor_reconnect();
    test_step_with_queued_output();
    test_step_blocked_output();
#ifdef N2T_TEST_PARTIAL_IO
    test_blocked_marker(false);
    test_blocked_marker(true);
    test_step_fragmented_pipe(FULL_PIPE);
    test_step_fragmented_pipe(DRAIN_PIPE);
    test_step_fragmented_pipe(PRELOADED);
    test_close_during_short_write(false);
    test_close_during_short_write(true);
    test_broken_write_idle_input();
#endif
    test_step_half_close(false);
    test_step_half_close(true);
    test_step_final_error(false, true);
    test_step_final_error(false, false);
    test_step_final_error(true, false);
    test_receive_queue_reuse();
    test_bulk_encoding();
    test_step_bulk_fairness(READY_INPUT);
#ifdef N2T_TEST_PARTIAL_IO
    test_step_bulk_fairness(BYTE_INPUT);
    test_step_bulk_fairness(LATE_INPUT);
#endif
    test_unix();
#if HAVE_SNAPSHOTS
    test_gpu_link();
    test_snapshot_validation();
#endif
    test_shm_replay();
    test_network_uri(false);
    test_network_uri(true);
    test_ws_message_boundary();
    puts("client SDK tests passed");
    return 0;
}
#endif
