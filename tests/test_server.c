#define _GNU_SOURCE
#include "n2t_server.h"
#include "n2t_keymap.h"
#include "n2t_compress.h"
#include "n2t_crypto.h"
#include "n2t_frame.h"
#include "n2t_sharing.h"
#include "n2t_fd_internal.h"
#include "n2t_ws.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <poll.h>
#include <sodium.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

#define CHECK(expr) do { if (!(expr)) { \
    fprintf(stderr, "%s:%d: %s failed (errno %d)\n", __FILE__, __LINE__, #expr, errno); \
    exit(EXIT_FAILURE); \
} } while (0)
#define STR(s) {s, sizeof(s) - 1}
#define COUNT(a) (sizeof(a) / sizeof((a)[0]))
#define SESSION "/home/hugo/code/n2t"

#if defined(__linux__) && defined(MFD_ALLOW_SEALING) && defined(F_SEAL_WRITE)
static const bool snapshots = true;
#else
static const bool snapshots = false;
#endif

static char directory[] = "/tmp/n2t-server-XXXXXX";
static char path[128];
static n2t_server *server;
static _Thread_local int64_t video_ms;

static void write_file(const void *data, size_t size)
{
    FILE *f = fopen(path, "wb");
    CHECK(f && fwrite(data, 1, size, f) == size);
    CHECK(fclose(f) == 0);
}

static n2t_server_config defaults(void)
{
    n2t_server_config cfg;
    CHECK(n2t_server_config_defaults(&cfg) == 0);
    return cfg;
}

static void test_config(void)
{
    CHECK(setenv("XDG_RUNTIME_DIR", directory, 1) == 0);
    CHECK(setenv("XDG_CONFIG_HOME", directory, 1) == 0);
    n2t_server_config c = defaults();
    char sock[128];
    snprintf(sock, sizeof sock, "%s/n2t.sock", directory);
    CHECK(!strcmp(c.unix_path, sock) && !c.config_path);
    CHECK(!c.tcp_bind && !c.ws_bind && !c.crypto_key_path && !c.psk_hex);
    CHECK(c.tcp_port == 7420 && c.ws_port == 7421 && !c.default_read_only);
    CHECK(c.default_resize_policy == N2T_RESIZE_POLICY_ACTIVE_CLIENT);
    CHECK(c.max_clients == 256 && c.max_sessions == 256 && c.max_surfaces == 1024 &&
          c.max_payload_len == N2T_MAX_PAYLOAD_LEN);

    const char lua[] =
        "Config = {server = {unix_path='lua.sock', tcp_bind='127.0.0.1',"
        "tcp_port=8000, ws_bind='::1', ws_port=8001, default_read_only=true,"
        "default_resize_policy='min', max_clients=3*4, max_surfaces=37, max_sessions=5,"
        "max_payload_len=4096, crypto_key_path='key'}}";
    write_file(lua, sizeof lua - 1);
    CHECK(n2t_server_config_load_lua(&c, path) == 0);
    CHECK(!strcmp(c.config_path, path) && !strcmp(c.unix_path, "lua.sock"));
    CHECK(!strcmp(c.tcp_bind, "127.0.0.1") && !strcmp(c.ws_bind, "::1"));
    CHECK(c.tcp_port == 8000 && c.ws_port == 8001 && c.default_read_only);
    CHECK(c.default_resize_policy == N2T_RESIZE_POLICY_MIN && c.max_clients == 12);
    CHECK(c.max_sessions == 5 && c.max_surfaces == 37 && c.max_payload_len == 4096 && !strcmp(c.crypto_key_path, "key"));
    n2t_server_config_free(&c);
    CHECK(!c.config_path && !c.unix_path && !c.tcp_bind && !c.ws_bind && !c.crypto_key_path);
    n2t_server_config_free(&c);

    c = defaults();
    char *args[] = {"server", "--tcp-port", "65535", "--config", path, "--socket", "cli.sock",
                    "--resize-policy", "fixed", "--max-clients", "8", "--max-sessions", "4",
                    "--no-read-only", NULL};
    CHECK(n2t_server_config_parse_args(&c, COUNT(args) - 1, args) == 0);
    CHECK(c.tcp_port == 65535 && !strcmp(c.unix_path, "cli.sock") && c.max_clients == 8);
    CHECK(!c.default_read_only && c.default_resize_policy == N2T_RESIZE_POLICY_FIXED_SCALED);
    CHECK(c.max_sessions == 4 && c.ws_port == 8001 && c.max_surfaces == 37 && !strcmp(c.config_path, path));
    n2t_server_config_free(&c);

    const char *bad[] = {"Config={", "Config={server={tcp_port=65536}}",
                         "Config={server={max_payload_len=9}}",
                         "Config={server={max_clients=1.5}}",
                         "Config={server={default_read_only={}}}",
                         "Config={server={default_resize_policy='other'}}"};
    for (size_t i = 0; i < COUNT(bad); ++i) {
        write_file(bad[i], strlen(bad[i]));
        c = defaults();
        CHECK(n2t_server_config_load_lua(&c, path) == -EINVAL);
        n2t_server_config_free(&c);
    }
    CHECK(unlink(path) == 0);
    char *invalid[][2] = {{"--tcp-port", "0"}, {"--max-clients", "-2"},
                          {"--max-payload-len", "9"}, {"--max-payload-len", "16777217"}, {"--psk-hex", "short"},
                          {"--resize-policy", "unknown"}, {"--read-only", "--no-read-only"}};
    for (size_t i = 0; i < COUNT(invalid); ++i) {
        char *argv[] = {"server", invalid[i][0], invalid[i][1], NULL};
        c = defaults();
        CHECK(n2t_server_config_parse_args(&c, 3, argv) == -EINVAL);
        n2t_server_config_free(&c);
    }
}

typedef struct {
    n2t_transport *io;
    int server_write_fd; /* Borrowed from the injected transport. */
    n2t_client_transport_kind kind;
    uint32_t id;
    n2t_crypto crypto;
    uint8_t body[4096];
    /* Small encrypted input records can hold several complete frames. */
    uint8_t pending[4096];
    size_t offset, remaining, records, wire_bytes;
} peer;

static void start(n2t_server_config cfg)
{
    server = n2t_server_create(&cfg);
    n2t_server_config_free(&cfg);
    CHECK(server);
}

static peer inject(n2t_client_transport_kind kind)
{
    int up[2], down[2];
    CHECK(pipe(up) == 0 && pipe(down) == 0);
    n2t_transport *t = n2t_transport_stdio_open(up[0], down[1]);
    CHECK(t && n2t_server_add_client(server, t, kind) == 0);
    peer p = {.io = n2t_transport_stdio_open(down[0], up[1]), .server_write_fd = down[1],
              .kind = kind};
    CHECK(p.io);
    return p;
}

static void step(void)
{
    CHECK(n2t_server_step(server, 0) == 0);
}

static void disconnect_peer(peer *p)
{
    n2t_transport_destroy(p->io);
    if (p->kind == N2T_CONN_CRYPTO)
        n2t_crypto_destroy(&p->crypto);
    step();
}

static void write_wire(peer *p, const void *buf, size_t size)
{
    const uint8_t *bytes = buf;
    for (unsigned i = 0; size && i < 100; ++i) {
        ssize_t n = n2t_transport_write(p->io, bytes, size);
        CHECK(n > 0 || n == -EAGAIN);
        if (n > 0) {
            bytes += n;
            size -= n;
        }
        step();
    }
    CHECK(!size);
}

static void read_wire(peer *p, void *buf, size_t size)
{
    uint8_t *bytes = buf;
    for (unsigned i = 0; size && i < 200; ++i) {
        ssize_t n = n2t_transport_read(p->io, bytes, size);
        if (n == -EAGAIN) {
            CHECK(n2t_server_step(server, 5) == 0);
            continue;
        }
        CHECK(n > 0);
        bytes += n;
        size -= n;
    }
    CHECK(!size);
}

/* Pipe sends synchronously drive the loop. A quiet peer must still be connected. */
static void quiet(peer *p)
{
    uint8_t byte;
    step();
    CHECK(!p->remaining && n2t_transport_read(p->io, &byte, 1) == -EAGAIN);
}

static uint16_t flags_for(uint16_t op)
{
    return op == N2T_OP_FRAME_COMMIT ? N2T_FLAG_END_OF_FRAME : 0;
}

static size_t ws_packet(uint8_t *wire, size_t cap, uint8_t *packet, size_t size)
{
    uint8_t mask[4];
    randombytes_buf(mask, sizeof mask);
    n2t_ws_frame f = {true, N2T_WS_BINARY, packet, size};
    size_t written;
    CHECK(!n2t_ws_encode_frame(true, mask, &f, wire, cap, &written));
    return written;
}

static void send_packet(peer *p, uint16_t op, uint32_t id, uint16_t flags,
                        uint8_t *packet, int len)
{
    CHECK(len >= 0);
    n2t_header h = {len, op, flags | flags_for(op), id};
    CHECK(n2t_encode_header(packet, N2T_HEADER_SIZE, &h) == N2T_HEADER_SIZE);
    size_t size = N2T_HEADER_SIZE + len, written;
    uint8_t wire[4096];
    if (p->kind == N2T_CONN_RAW) {
        write_wire(p, packet, size);
        return;
    }
    if (p->kind == N2T_CONN_WS) {
        written = ws_packet(wire, sizeof wire, packet, size);
    } else {
        CHECK(!n2t_crypto_seal(&p->crypto, packet, size, wire, sizeof wire, &written));
    }
    write_wire(p, wire, written);
}

static n2t_header receive_packet(peer *p)
{
    uint8_t wire[sizeof p->pending + N2T_CRYPTO_OVERHEAD];
    uint8_t *plain = p->pending;
    size_t size = 0;
    if (p->kind == N2T_CONN_RAW) {
        read_wire(p, plain, N2T_HEADER_SIZE);
    } else if (p->kind == N2T_CONN_WS) {
        /* All server frames in this handshake have short payloads. */
        read_wire(p, wire, 2);
        CHECK(wire[1] < 126);
        read_wire(p, wire + 2, wire[1]);
        n2t_ws_frame f;
        size_t used;
        CHECK(!n2t_ws_decode_frame(false, wire, 2 + wire[1], &f, &used));
        CHECK(f.fin && f.opcode == N2T_WS_BINARY && used == f.len + 2);
        memcpy(plain, f.payload, f.len);
        size = f.len;
    } else {
        if (!p->remaining) {
            read_wire(p, wire, 4);
            uint32_t n = wire[0] | wire[1] << 8 | wire[2] << 16 | (uint32_t)wire[3] << 24;
            CHECK(n <= sizeof wire - 4);
            read_wire(p, wire + 4, n);
            CHECK(!n2t_crypto_open(&p->crypto, wire, n + 4, p->pending, sizeof p->pending,
                                   &p->remaining));
            p->offset = 0;
            ++p->records;
            p->wire_bytes += n + 4;
        }
        size = p->remaining;
        plain += p->offset;
    }
    n2t_header h;
    CHECK(p->kind == N2T_CONN_RAW || size >= N2T_HEADER_SIZE);
    CHECK(n2t_decode_header(&h, plain, N2T_HEADER_SIZE) == N2T_HEADER_SIZE);
    CHECK(h.payload_len <= sizeof p->body);
    if (p->kind == N2T_CONN_RAW)
        read_wire(p, p->body, h.payload_len);
    else {
        size_t frame = N2T_HEADER_SIZE + h.payload_len;
        CHECK(size >= frame);
        if (p->kind == N2T_CONN_CRYPTO) {
            p->remaining -= frame;
            p->offset += frame;
        } else
            CHECK(size == frame);
        memcpy(p->body, plain + N2T_HEADER_SIZE, h.payload_len);
    }
    return h;
}

static int receive(peer *p, uint16_t op, uint32_t id)
{
    n2t_header h = receive_packet(p);
    if (h.opcode != op || h.target_id != id)
        fprintf(stderr, "expected %s/%u, received %s/%u\n", n2t_opcode_name(op), id,
                n2t_opcode_name(h.opcode), h.target_id);
    CHECK(h.opcode == op && h.target_id == id && h.flags == flags_for(op));
    return h.payload_len;
}

#define SEND_FLAGS(p, op, id, flags, type, ...) do { \
    uint8_t packet_[2048]; \
    int len_ = n2t_encode_##type(packet_ + N2T_HEADER_SIZE, sizeof packet_ - N2T_HEADER_SIZE, \
                                 &(n2t_##type){__VA_ARGS__}); \
    send_packet(p, N2T_OP_##op, id, flags, packet_, len_); \
} while (0)
#define SEND(p, op, id, type, ...) SEND_FLAGS(p, op, id, 0, type, __VA_ARGS__)
#define READ(p, op, id, type, result) do { \
    int len_ = receive(p, N2T_OP_##op, id); \
    CHECK(n2t_decode_##type(&(result), (p)->body, len_) == len_); \
} while (0)
#define EXPECT(p, op, id, type, ...) do { \
    uint8_t expected_[2048]; \
    int len_ = n2t_encode_##type(expected_, sizeof expected_, &(n2t_##type){__VA_ARGS__}); \
    CHECK(len_ >= 0 && receive(p, N2T_OP_##op, id) == len_); \
    CHECK(!memcmp((p)->body, expected_, len_)); \
} while (0)

static void ping(peer *p)
{
    uint64_t nonce = UINT64_C(0x1020304050607080);
    SEND(p, PING, 0, ping, nonce);
    EXPECT(p, PONG, 0, pong, nonce);
}

static void handshake_named(peer *p, uint8_t role, bool shm, uint32_t limit, uint64_t extra_caps,
                            n2t_string name)
{
    uint64_t caps = N2T_CAP_LZ4 | N2T_CAP_ZSTD | N2T_CAP_DRAW_LIST | N2T_CAP_RASTER_TILE |
                    N2T_CAP_COMPOSE | N2T_CAP_SHARING | N2T_CAP_PUBSUB | extra_caps;
    SEND(p, HELLO, 0, hello, N2T_MAGIC_U32, N2T_VERSION_MAJOR, N2T_VERSION_MINOR,
         caps | N2T_CAP_SHM, role, name);
    n2t_hello_ack ack;
    READ(p, HELLO_ACK, 0, hello_ack, ack);
    CHECK(ack.magic == N2T_MAGIC_U32 && ack.major == N2T_VERSION_MAJOR &&
          ack.minor == N2T_VERSION_MINOR && ack.role == role && ack.client_id);
    p->id = ack.client_id;
    if (shm)
        caps |= N2T_CAP_SHM;
    if (role != N2T_CLIENT_ROLE_PLUGIN)
        caps &= ~(uint64_t)N2T_CAP_VISIBILITY;
    if (!snapshots)
        caps &= ~(uint64_t)N2T_CAP_SHM_REPLAY;
    CHECK(ack.caps == caps);
    EXPECT(p, CAPABILITIES, 0, capabilities, caps, N2T_MAX_PAYLOAD_LEN);
    SEND(p, CAPABILITIES, 0, capabilities, caps, limit);
    if (caps & N2T_CAP_DESKTOP_LAYOUT)
        receive(p, N2T_OP_DESKTOP_EVENT, 0);
    ping(p);
}

static void handshake_caps(peer *p, uint8_t role, bool shm, uint32_t limit, uint64_t extra_caps)
{
    handshake_named(p, role, shm, limit, extra_caps, (n2t_string)STR("peer"));
}

static void handshake_limit(peer *p, uint8_t role, bool shm, uint32_t limit)
{
    handshake_caps(p, role, shm, limit, 0);
}

static void handshake(peer *p, uint8_t role, bool shm)
{
    handshake_limit(p, role, shm, N2T_MAX_PAYLOAD_LEN);
}

static peer raw(uint8_t role)
{
    peer p = inject(N2T_CONN_RAW);
    handshake(&p, role, false);
    return p;
}

static void error_reply(peer *p, uint16_t op, int code)
{
    n2t_error e;
    READ(p, ERROR, 0, error, e);
    CHECK(e.failed_opcode == op && e.code == code);
}

static void test_protocol(void)
{
    peer p = raw(N2T_CLIENT_ROLE_VIEWER);
    SEND(&p, PING, 1, ping, 42);
    error_reply(&p, N2T_OP_PING, -EPROTO);
    step();
    uint8_t byte;
    CHECK(n2t_transport_read(p.io, &byte, 1) == 0);
    disconnect_peer(&p);
}

static uint32_t create_session(peer *p)
{
    SEND(p, SESSION_CREATE, 0, session_create, 0, STR(SESSION));
    n2t_session_create reply;
    READ(p, SESSION_CREATE, 0, session_create, reply);
    CHECK(reply.session_id && reply.name.len == sizeof SESSION - 1 &&
          !memcmp(reply.name.data, SESSION, reply.name.len));
    return reply.session_id;
}

static uint32_t create_surface(peer *p, uint32_t room, unsigned w, unsigned h)
{
    SEND(p, SURFACE_CREATE, room, surface_create, 0, w, h, 1);
    n2t_surface_create reply;
    READ(p, SURFACE_CREATE, room, surface_create, reply);
    CHECK(reply.surface_id && reply.width == w && reply.height == h && reply.scale == 1);
    return reply.surface_id;
}

static void test_preview_cutoff(void)
{
    peer owner = raw(N2T_CLIENT_ROLE_PLUGIN), v = {0};
    uint32_t room = create_session(&owner), root = create_surface(&owner, room, 512, 512);
    n2t_transport *t;
    CHECK(!n2t_transport_socketpair(&t, &v.io));
    int fd = n2t_transport_get_fd(t);
    uint64_t caps = N2T_CAP_SESSION_LIST | N2T_CAP_SESSION_WATCH | N2T_CAP_SESSION_VIEW |
                    N2T_CAP_SHM_REPLAY;
    n2t_grant grant = {.view_id = 42, .role = N2T_CLIENT_ROLE_SPECTATOR, .raw = true,
                       .preview_only = true, .caps = caps | N2T_CAP_SHM};
    CHECK(!n2t_server_admit(server, t, &grant));
    handshake_caps(&v, grant.role, true, N2T_MAX_PAYLOAD_LEN, caps);
    SEND(&v, SESSION_LIST_MANAGED, 0, session_list_managed, 1);
    n2t_session_snapshot list;
    READ(&v, SESSION_SNAPSHOT, 0, session_snapshot, list);
    n2t_managed_info row;
    CHECK(n2t_decode_managed_info(&row, list.sessions.data, list.sessions.len) ==
          (int)list.sessions.len && row.session_id == room && row.launch_id.len == 16);
    uint8_t uuid[16], token[24];
    memcpy(uuid, row.launch_id.data, sizeof uuid);
    n2t_bytes launch = {uuid, sizeof uuid};
    n2t_mgmt_error err;
    for (unsigned mode = N2T_VIEW_MODE_WRITER; mode <= N2T_VIEW_MODE_SPECTATOR; ++mode) {
        SEND(&v, SESSION_ATTACH_MANAGED, 0, session_attach_managed, 1 + mode, room, launch, mode);
        READ(&v, MGMT_ERROR, 0, mgmt_error, err);
        CHECK(err.code == N2T_MGMT_CODE_DENIED);
    }
    SEND(&v, SESSION_RENAME, 0, session_rename, 4, room, launch, STR("blocked"));
    READ(&v, MGMT_ERROR, 0, mgmt_error, err);
    CHECK(err.code == N2T_MGMT_CODE_UNSUPPORTED);
    SEND(&v, SESSION_STOP, 0, session_stop, 5, room, launch);
    READ(&v, MGMT_ERROR, 0, mgmt_error, err);
    CHECK(err.code == N2T_MGMT_CODE_UNSUPPORTED);
    for (unsigned request = 6; request <= (snapshots ? 8u : 6u); request += 2) {
        SEND(&v, SESSION_ATTACH_MANAGED, 0, session_attach_managed, request, room, launch,
             N2T_VIEW_MODE_PREVIEW);
        n2t_session_view_reply reply;
        READ(&v, SESSION_VIEW_REPLY, 0, session_view_reply, reply);
        CHECK(reply.lease.len == sizeof token);
        memcpy(token, reply.lease.data, sizeof token);
        EXPECT(&v, SURFACE_CONFIGURE, root, surface_configure, 512, 512, 1);
        EXPECT(&v, SURFACE_TITLE, root, surface_title, STR(""));
        uint8_t bytes[4096] = {42};
        size_t filled = 0;
        if (request == 6) {
            SEND(&v, KEY_EVENT, root, key_event, 4, 0, N2T_KEY_ACTION_PRESS);
            error_reply(&v, N2T_OP_KEY_EVENT, -EACCES);
            SEND(&v, RESIZE_EVENT, root, resize_event, 100, 100, 1);
            error_reply(&v, N2T_OP_RESIZE_EVENT, -EACCES);
            quiet(&owner);
            ssize_t n;
            while ((n = write(fd, bytes, sizeof bytes)) > 0)
                filled += n;
            CHECK(n == -1 && errno == EAGAIN && filled);
            SEND(&owner, RASTER_TILE, root, raster_tile, 0, 0, 1, 1,
                 N2T_PIXEL_FORMAT_RGBA8, 4, {bytes, 4});
            SEND(&owner, FRAME_COMMIT, root, frame_commit, 1);
        } else {
            /* The attach is on the wire, but the FD marker has its own flush turn. */
            n2t_header h = receive_packet(&v);
            CHECK(h.opcode == N2T_OP_SHM_ATTACH && h.flags == N2T_FLAG_HAS_FD);
        }
        SEND(&v, SESSION_RELEASE, 0, session_release, request + 1, room, launch,
             {token, sizeof token}, N2T_RELEASE_REASON_CLOSE, 0, {0}, 0);
        if (filled) {
            while (filled) {
                size_t n = filled < sizeof bytes ? filled : sizeof bytes;
                read_wire(&v, bytes, n);
                filled -= n;
            }
            EXPECT(&v, SESSION_RELEASED, 0, session_released, request + 1, 0, 0, 0);
            quiet(&v);
        } else {
            step();
            CHECK(n2t_transport_read(v.io, bytes, 1) == 0);
        }
    }
    disconnect_peer(&v);
    disconnect_peer(&owner);
}

enum { WIDTH = 16, HEIGHT = 8, STRIDE = WIDTH * 4 };
static uint8_t pixels[HEIGHT * STRIDE], commands[32];
static int command_len;

static void tile(peer *p, uint32_t id, unsigned y, uint16_t flag)
{
    uint8_t compressed[1024];
    int n = n2t_raster_compress(flag, compressed, sizeof compressed,
                                pixels + y * STRIDE, sizeof pixels / 2);
    CHECK(n > 0);
    SEND_FLAGS(p, RASTER_TILE, id, flag, raster_tile, 0, y, WIDTH, HEIGHT / 2,
               N2T_PIXEL_FORMAT_RGBA8, STRIDE, {compressed, n});
}

static void expect_pixels(peer *p, uint32_t id)
{
    EXPECT(p, RASTER_TILE, id, raster_tile, 0, 0, WIDTH, HEIGHT,
           N2T_PIXEL_FORMAT_RGBA8, STRIDE, {pixels, sizeof pixels});
}

static void snapshot(peer *p, uint32_t id, uint64_t seq)
{
    EXPECT(p, SURFACE_CONFIGURE, id, surface_configure, WIDTH, HEIGHT, 1);
    EXPECT(p, SURFACE_TITLE, id, surface_title, STR("parent"));
    EXPECT(p, DRAW_LIST, id, draw_list, {commands, command_len});
    expect_pixels(p, id);
    EXPECT(p, FRAME_COMMIT, id, frame_commit, seq);
}

static peer attach_draw_viewer(uint32_t room, uint32_t id, unsigned limit, uint64_t caps)
{
    peer v = {0};
    n2t_transport *local;
    CHECK(!n2t_transport_socketpair(&local, &v.io));
    CHECK(!n2t_server_add_client(server, local, N2T_CONN_RAW));
    handshake_caps(&v, N2T_CLIENT_ROLE_VIEWER, true, limit, caps);
    SEND(&v, SESSION_ATTACH, room, session_attach, 0);
    EXPECT(&v, SURFACE_CONFIGURE, id, surface_configure, 1, 1, 1);
    EXPECT(&v, SURFACE_TITLE, id, surface_title, STR(""));
    return v;
}

static void expect_draw(peer *v, uint32_t id, const uint8_t *raw, unsigned seq,
                        bool packed, int parts)
{
    if (packed) {
        size_t expected = 4096 - (seq == 1);
        uint8_t header[4] = {(uint8_t)expected, (uint8_t)(expected >> 8),
                             (uint8_t)(expected >> 16), (uint8_t)(expected >> 24)};
        n2t_header h = receive_packet(v);
        CHECK(h.opcode == N2T_OP_DRAW_LIST && h.target_id == id &&
              h.flags == N2T_FLAG_COMPRESSED_ZSTD && h.payload_len > 4 &&
              h.payload_len <= 3584 && !memcmp(v->body, header, 4));
        uint8_t decoded[4096];
        CHECK(n2t_decompress_zstd(decoded, sizeof decoded, v->body + 4, h.payload_len - 4) ==
              (int)expected);
        CHECK(!memcmp(decoded, raw, expected));
    } else {
        const uint8_t *next = raw + 4;
        for (int i = 0; i < parts; ++i) {
            int chunk = 4092 / parts - (seq == 1 && !i);
            n2t_draw_list list;
            READ(v, DRAW_LIST, id, draw_list, list);
            CHECK(list.commands.len == (unsigned)chunk && !memcmp(list.commands.data, next, chunk));
            next += chunk;
        }
    }
    EXPECT(v, FRAME_COMMIT, id, frame_commit, seq);
}

static void test_draw_zstd(void)
{
    const uint64_t remote = N2T_CAP_REMOTE_REPLAY, packed = N2T_CAP_DRAW_ZSTD;
    const uint64_t offers[] = {packed | N2T_CAP_DRAW_LIST, packed | N2T_CAP_ZSTD,
                               packed | N2T_CAP_DRAW_LIST | N2T_CAP_ZSTD};
    for (unsigned i = 0; i < COUNT(offers); ++i) {
        peer p = inject(N2T_CONN_RAW);
        unsigned role = i == 2 ? N2T_CLIENT_ROLE_PLUGIN : N2T_CLIENT_ROLE_VIEWER;
        SEND(&p, HELLO, 0, hello, N2T_MAGIC_U32, N2T_VERSION_MAJOR, N2T_VERSION_MINOR,
             offers[i] | N2T_CAP_ZSTD_PREFIX, role, STR("peer"));
        n2t_hello_ack ack;
        READ(&p, HELLO_ACK, 0, hello_ack, ack);
        CHECK(ack.caps == (offers[i] & ~packed));
        disconnect_peer(&p);
    }

    peer owner = raw(N2T_CLIENT_ROLE_PLUGIN), slow = inject(N2T_CONN_RAW);
    uint32_t room = create_session(&owner), id = create_surface(&owner, room, 1, 1);
    handshake_caps(&slow, N2T_CLIENT_ROLE_SPECTATOR, false, 4096, packed);
    SEND(&slow, SESSION_ATTACH, room, session_attach, 0);
    EXPECT(&slow, SURFACE_CONFIGURE, id, surface_configure, 1, 1, 1);
    EXPECT(&slow, SURFACE_TITLE, id, surface_title, STR(""));

    const struct { uint64_t caps; unsigned limit; bool compressed; int parts; } cases[] = {
        {packed, 4096, false, 1}, {remote, 4096, false, 1},
        {remote | packed, 1368, false, 3}, {remote | packed, 4096, true, 1},
        {remote | packed, 8192, true, 1}
    };
    peer live[COUNT(cases)];
    for (unsigned i = 0; i < COUNT(live); ++i)
        live[i] = attach_draw_viewer(room, id, cases[i].limit, cases[i].caps);

    /* Three producer lists become one 4095 or 4096 byte retained payload. */
    uint8_t cmds[4092], raw[4096];
    char text[1334];
    uint32_t seed = 1;
    for (unsigned seq = 1; seq <= 4; ++seq) {
        int len = 0;
        for (unsigned i = 0; i < 3; ++i) {
            memset(text, 'a' + seq, sizeof text);
            if (seq == 4) {
                /* High entropy ASCII misses the savings threshold. */
                for (size_t j = 0; j < sizeof text; ++j) {
                    seed = seed * 1664525u + 1013904223u;
                    text[j] = seed >> 25;
                }
            }
            n2t_draw_text_run run = {.size = 12, .text = {text, sizeof text - (seq == 1 && !i)}};
            int n = n2t_encode_draw_text_run(cmds + len, sizeof cmds - len, &run);
            CHECK(n > 0);
            SEND(&owner, DRAW_LIST, id, draw_list, {cmds + len, n});
            len += n;
        }
        SEND(&owner, FRAME_COMMIT, id, frame_commit, seq);
        ping(&owner);
        int size = n2t_encode_draw_list(raw, sizeof raw, &(n2t_draw_list){{cmds, len}});
        CHECK(size == 4096 - (seq == 1));
        for (unsigned i = 0; i < COUNT(live); ++i) {
            peer *v = &live[i];
            expect_draw(v, id, raw, seq, cases[i].compressed && seq <= 3,
                        cases[i].parts);
            SEND(v, FRAME_ACK, id, frame_ack, seq, 1);
            ping(v);
        }
        if (seq == 2) {
            quiet(&slow);
            continue;
        }
        if (seq != 3) {
            expect_draw(&slow, id, raw, seq, seq == 1, 1);
            SEND(&slow, FRAME_ACK, id, frame_ack, seq, 0);
            continue;
        }
        /* Resume at the latest snapshot. Compare late joins on the same scene. */
        quiet(&slow);
        SEND(&slow, FRAME_ACK, id, frame_ack, 1, 1);
        EXPECT(&slow, SURFACE_CONFIGURE, id, surface_configure, 1, 1, 1);
        EXPECT(&slow, SURFACE_TITLE, id, surface_title, STR(""));
        expect_draw(&slow, id, raw, seq, true, 1);
        SEND(&slow, FRAME_ACK, id, frame_ack, seq, 1);

        for (size_t i = 0; i < COUNT(cases); ++i) {
            peer late = attach_draw_viewer(room, id, cases[i].limit, cases[i].caps);
            expect_draw(&late, id, raw, seq, cases[i].compressed, cases[i].parts);
            disconnect_peer(&late);
        }
    }
    for (unsigned i = 0; i < COUNT(live); ++i)
        disconnect_peer(&live[i]);
    disconnect_peer(&slow);

    /* A one-character edit in the high-entropy scene should only cost a few bytes. */
    uint64_t caps = remote | packed | N2T_CAP_ZSTD_PREFIX;
    peer viewer = attach_draw_viewer(room, id, 4096, caps);
    peer legacy = attach_draw_viewer(room, id, 4096, remote | packed);
    expect_draw(&viewer, id, raw, 4, false, 1);
    expect_draw(&legacy, id, raw, 4, false, 1);
    for (unsigned seq = 5; seq <= 8; ++seq) {
        if (seq != 6) { /* Leave frame 5 outstanding for frame 6. */
            SEND(&viewer, FRAME_ACK, id, frame_ack, seq - 1, 2);
            ping(&viewer);
        }
        SEND(&legacy, FRAME_ACK, id, frame_ack, seq - 1, 1);
        ping(&legacy);
        if (seq == 8) {
            SEND(&owner, SURFACE_CONFIGURE, id, surface_configure, 2, 1, 1);
            EXPECT(&viewer, SURFACE_CONFIGURE, id, surface_configure, 2, 1, 1);
            EXPECT(&legacy, SURFACE_CONFIGURE, id, surface_configure, 2, 1, 1);
        }
        uint8_t previous[4096];
        memcpy(previous, raw, sizeof raw);
        raw[4095] = 'a' + seq;
        for (int i = 0; i < 3; ++i)
            SEND(&owner, DRAW_LIST, id, draw_list, {raw + 4 + i * 1364, 1364});
        SEND(&owner, FRAME_COMMIT, id, frame_commit, seq);
        ping(&owner);
        expect_draw(&legacy, id, raw, seq, false, 1);
        if (seq == 6 || seq == 8) {
            expect_draw(&viewer, id, raw, seq, false, 1);
            continue;
        }
        n2t_header h = receive_packet(&viewer);
        CHECK(h.opcode == N2T_OP_DRAW_LIST && h.target_id == id &&
              h.flags == (N2T_FLAG_COMPRESSED_ZSTD | N2T_FLAG_ZSTD_PREFIX) &&
              h.payload_len > 12 && h.payload_len < 128);
        n2t_frame_commit base;
        CHECK(n2t_decode_frame_commit(&base, viewer.body + 4, 8) == 8 && base.sequence == seq - 1);
        uint8_t decoded[4096];
        const uint8_t length[] = {sizeof decoded & 0xff, sizeof decoded >> 8, 0, 0};
        CHECK(!memcmp(viewer.body, length, sizeof length));
        CHECK(n2t_decompress_zstd_prefix(decoded, sizeof decoded, viewer.body + 12,
                                         h.payload_len - 12, (n2t_bytes){previous, sizeof previous})
              == sizeof decoded);
        CHECK(!memcmp(decoded, raw, sizeof raw));
        EXPECT(&viewer, FRAME_COMMIT, id, frame_commit, seq);
        if (seq == 5) {
            peer reconnect = attach_draw_viewer(room, id, 4096, caps);
            expect_draw(&reconnect, id, raw, seq, false, 1);
            disconnect_peer(&reconnect);
        }
    }
    /* Unrelated, highly repetitive text is cheaper without the base sequence. */
    SEND(&viewer, FRAME_ACK, id, frame_ack, 8, 1);
    ping(&viewer);
    for (int i = 0; i < 3; ++i) {
        uint8_t *command = raw + 4 + i * 1364;
        memset(command + 30, 'x', sizeof text);
        SEND(&owner, DRAW_LIST, id, draw_list, {command, 1364});
    }
    SEND(&owner, FRAME_COMMIT, id, frame_commit, 9);
    expect_draw(&viewer, id, raw, 9, true, 1);
    disconnect_peer(&viewer);
    disconnect_peer(&legacy);
    SEND_FLAGS(&owner, DRAW_LIST, id, N2T_FLAG_COMPRESSED_ZSTD, draw_list, {cmds, 1364});
    error_reply(&owner, N2T_OP_DRAW_LIST, -EPROTO);
    disconnect_peer(&owner);
}

static void test_compressed_replacement(void)
{
    peer owner = raw(N2T_CLIENT_ROLE_PLUGIN), v = raw(N2T_CLIENT_ROLE_VIEWER);
    uint32_t room = create_session(&owner);
    uint32_t id = create_surface(&owner, room, 1, 2);
    SEND(&v, SESSION_ATTACH, room, session_attach, 0);
    EXPECT(&v, SURFACE_CONFIGURE, id, surface_configure, 1, 2, 1);
    EXPECT(&v, SURFACE_TITLE, id, surface_title, STR(""));

    /* The padded replacement must discard both padding bytes. */
    const uint8_t input[][10] = {{1,2,3,4,5,6,7,8}, {8,7,6,5,4,3,2,1},
                                 {9,8,7,6,99,5,4,3,2,99}};
    const uint8_t expected[][8] = {{1,2,3,4,5,6,7,8}, {6,7,8,5,2,3,4,1},
                                   {9,8,7,6,5,4,3,2}};
    uint8_t compressed[128];
    for (unsigned i = 0; i < COUNT(input); ++i) {
        uint16_t flags = i ? N2T_FLAG_COMPRESSED_ZSTD : N2T_FLAG_COMPRESSED_LZ4;
        uint16_t format = i == 1 ? N2T_PIXEL_FORMAT_BGRA8 : N2T_PIXEL_FORMAT_RGBA8;
        unsigned stride = i == 2 ? 5 : 4;
        int n = n2t_raster_compress(flags, compressed, sizeof compressed, input[i], stride * 2);
        CHECK(n > 0);
        SEND_FLAGS(&owner, RASTER_TILE, id, flags, raster_tile, 0, 0, 1, 2,
                   format, stride, {compressed, n});
        ping(&owner);
        quiet(&v);
        SEND(&owner, FRAME_COMMIT, id, frame_commit, i + 1);
        EXPECT(&v, RASTER_TILE, id, raster_tile, 0, 0, 1, 2,
               N2T_PIXEL_FORMAT_RGBA8, 4, {expected[i], 8});
        EXPECT(&v, FRAME_COMMIT, id, frame_commit, i + 1);
        SEND(&v, FRAME_ACK, id, frame_ack, i + 1, 1);
        ping(&v);
    }
    /* A valid compressed frame with a short decoded image is still an error. */
    int n = n2t_compress_zstd(compressed, sizeof compressed, input[0], 7);
    CHECK(n > 0);
    SEND_FLAGS(&owner, RASTER_TILE, id, N2T_FLAG_COMPRESSED_ZSTD, raster_tile, 0, 0, 1, 2,
               N2T_PIXEL_FORMAT_RGBA8, 4, {compressed, n});
    error_reply(&owner, N2T_OP_RASTER_TILE, -EPROTO);
    disconnect_peer(&owner);
    disconnect_peer(&v);
}

static void expect_zstd_region(peer *v, uint32_t id, unsigned x, unsigned y,
                               unsigned w, unsigned h, const uint8_t *expected)
{
    n2t_header header = receive_packet(v);
    CHECK(header.opcode == N2T_OP_RASTER_TILE && header.target_id == id &&
          header.flags == N2T_FLAG_COMPRESSED_ZSTD);
    n2t_raster_tile t;
    CHECK(n2t_decode_raster_tile(&t, v->body, header.payload_len) == (int)header.payload_len);
    CHECK(t.x == (int)x && t.y == (int)y && t.w == w && t.h == h &&
          t.stride == w * 4 && t.format == N2T_PIXEL_FORMAT_RGBA8);
    uint8_t decoded[192 * 64 * 4];
    int bytes = w * h * 4;
    CHECK(bytes <= (int)sizeof decoded &&
          n2t_raster_decompress(header.flags, decoded, bytes, t.pixels.data, t.pixels.len) == bytes);
    CHECK(!memcmp(decoded, expected, bytes));
}

static void test_coarse_tiles(void)
{
    peer owner = raw(N2T_CLIENT_ROLE_PLUGIN);
    peer viewers[] = {raw(N2T_CLIENT_ROLE_VIEWER), raw(N2T_CLIENT_ROLE_VIEWER)};
    uint32_t room = create_session(&owner);
    uint32_t id = create_surface(&owner, room, 192, 64);
    for (unsigned i = 0; i < COUNT(viewers); ++i) {
        peer *v = &viewers[i];
        SEND(v, SESSION_ATTACH, room, session_attach, 0);
        EXPECT(v, SURFACE_CONFIGURE, id, surface_configure, 192, 64, 1);
        EXPECT(v, SURFACE_TITLE, id, surface_title, STR(""));
    }

    /* Two web-sized tiles, with an untouched tile between them. */
    uint8_t image[64][192 * 4] = {0}, tile[64][64 * 4], compressed[512];
    uint8_t patch[16 * 16 * 4];
    memset(patch, 77, sizeof patch);
    for (unsigned seq = 1; seq <= 4; ++seq) {
        if (seq == 2) {
            image[0][3] = 9;
            image[63][192 * 4 - 1] = 10;
        }
        if (seq == 4)
            for (unsigned y = 12; y < 28; ++y)
                memset(image[y] + 141 * 4, 77, 16 * 4);
        for (unsigned x = 0; x <= 128; x += 128) {
            for (unsigned y = 0; y < 64; ++y)
                memcpy(tile[y], image[y] + x * 4, sizeof tile[y]);
            int n = n2t_compress_zstd(compressed, sizeof compressed, tile, sizeof tile);
            CHECK(n > 0);
            SEND_FLAGS(&owner, RASTER_TILE, id, N2T_FLAG_COMPRESSED_ZSTD, raster_tile,
                       x, 0, 64, 64, N2T_PIXEL_FORMAT_RGBA8, 256, {compressed, n});
        }
        SEND(&owner, FRAME_COMMIT, id, frame_commit, seq);
        for (unsigned i = 0; i < COUNT(viewers); ++i) {
            peer *v = &viewers[i];
            if (seq == 1 || (seq == 3 && i)) {
                /* Viewer two still has credit but has not ACKed frame two. */
                expect_zstd_region(v, id, 0, 0, 192, 64, image[0]);
            } else if (seq == 2) {
                EXPECT(v, RASTER_TILE, id, raster_tile, 0, 0, 1, 1,
                       N2T_PIXEL_FORMAT_RGBA8, 4, {image[0], 4});
                EXPECT(v, RASTER_TILE, id, raster_tile, 191, 63, 1, 1,
                       N2T_PIXEL_FORMAT_RGBA8, 4, {image[63] + 191 * 4, 4});
            } else if (seq == 4) {
                expect_zstd_region(v, id, 141, 12, 16, 16, patch);
            }
            /* Identical writes in frame three still consume one credit. */
            EXPECT(v, FRAME_COMMIT, id, frame_commit, seq);
            if (seq != 2 || !i) {
                SEND(v, FRAME_ACK, id, frame_ack, seq, 2);
                ping(v);
            }
        }
    }
    for (unsigned i = 0; i < COUNT(viewers); ++i)
        disconnect_peer(&viewers[i]);
    disconnect_peer(&owner);
}

static void test_compressed_rows(void)
{
    peer owner = raw(N2T_CLIENT_ROLE_PLUGIN), v = raw(N2T_CLIENT_ROLE_VIEWER);
    uint32_t room = create_session(&owner);
    uint32_t id = create_surface(&owner, room, 1, 3);
    SEND(&v, SESSION_ATTACH, room, session_attach, 0);
    EXPECT(&v, SURFACE_CONFIGURE, id, surface_configure, 1, 3, 1);
    EXPECT(&v, SURFACE_TITLE, id, surface_title, STR(""));
    uint8_t image[] = {1,2,3,4, 5,6,7,8, 9,10,11,12};
    SEND(&owner, RASTER_TILE, id, raster_tile, 0, 0, 1, 3,
         N2T_PIXEL_FORMAT_RGBA8, 4, {image, sizeof image});
    SEND(&owner, FRAME_COMMIT, id, frame_commit, 1);
    EXPECT(&v, RASTER_TILE, id, raster_tile, 0, 0, 1, 3,
           N2T_PIXEL_FORMAT_RGBA8, 4, {image, sizeof image});
    EXPECT(&v, FRAME_COMMIT, id, frame_commit, 1);

    uint8_t row[] = {23,22,21,24}, compressed[128];
    int n = n2t_compress_zstd(compressed, sizeof compressed, row, sizeof row);
    CHECK(n > 0);
    SEND_FLAGS(&owner, RASTER_TILE, id, N2T_FLAG_COMPRESSED_ZSTD, raster_tile, 0, 1, 1, 1,
               N2T_PIXEL_FORMAT_BGRA8, 4, {compressed, n});
    SEND(&owner, FRAME_COMMIT, id, frame_commit, 2);
    /* The delayed ACK names the exact base of the deferred row. */
    ping(&owner);
    quiet(&v);
    SEND(&v, FRAME_ACK, id, frame_ack, 1, 1);
    EXPECT(&v, SURFACE_CONFIGURE, id, surface_configure, 1, 3, 1);
    EXPECT(&v, SURFACE_TITLE, id, surface_title, STR(""));
    memcpy(image + 4, (uint8_t[]){21,22,23,24}, 4);
    EXPECT(&v, RASTER_TILE, id, raster_tile, 0, 1, 1, 1,
           N2T_PIXEL_FORMAT_RGBA8, 4, {image + 4, 4});
    EXPECT(&v, FRAME_COMMIT, id, frame_commit, 2);
    SEND(&v, FRAME_ACK, id, frame_ack, 2, 1);
    ping(&v);

    SEND_FLAGS(&owner, RASTER_TILE, id, N2T_FLAG_COMPRESSED_ZSTD, raster_tile, 0, 2, 1, 1,
               N2T_PIXEL_FORMAT_RGBA8, 4, {compressed, n});
    SEND(&owner, FRAME_COMMIT, id, frame_commit, 3);
    EXPECT(&v, RASTER_TILE, id, raster_tile, 0, 2, 1, 1,
           N2T_PIXEL_FORMAT_RGBA8, 4, {row, sizeof row});
    EXPECT(&v, FRAME_COMMIT, id, frame_commit, 3);

    /* ACK 3 cannot cover both deferred changes using frame 5's damage alone. */
    memcpy(image + 8, row, sizeof row);
    for (unsigned y = 0; y < 2; ++y) {
        image[y * 4] ^= 0xff;
        SEND(&owner, RASTER_TILE, id, raster_tile, 0, y, 1, 1,
             N2T_PIXEL_FORMAT_RGBA8, 4, {image + y * 4, 4});
        SEND(&owner, FRAME_COMMIT, id, frame_commit, 4 + y);
    }
    ping(&owner);
    quiet(&v);
    SEND(&v, FRAME_ACK, id, frame_ack, 3, 1);
    EXPECT(&v, SURFACE_CONFIGURE, id, surface_configure, 1, 3, 1);
    EXPECT(&v, SURFACE_TITLE, id, surface_title, STR(""));
    EXPECT(&v, RASTER_TILE, id, raster_tile, 0, 0, 1, 3,
           N2T_PIXEL_FORMAT_RGBA8, 4, {image, sizeof image});
    EXPECT(&v, FRAME_COMMIT, id, frame_commit, 5);

    /* A short decode at a nonzero offset is still fatal. */
    SEND_FLAGS(&owner, RASTER_TILE, id, N2T_FLAG_COMPRESSED_ZSTD, raster_tile, 0, 1, 1, 2,
               N2T_PIXEL_FORMAT_RGBA8, 4, {compressed, n});
    error_reply(&owner, N2T_OP_RASTER_TILE, -EPROTO);
    disconnect_peer(&owner);
    disconnect_peer(&v);
}

static void test_credit(peer *owner, peer *v, uint32_t id)
{
    snapshot(v, id, 1);
    SEND(v, FRAME_ACK, id, frame_ack, 1, 0);
    memset(pixels, 0x72, sizeof pixels / 2);
    tile(owner, id, 0, N2T_FLAG_COMPRESSED_LZ4);
    SEND(owner, FRAME_COMMIT, id, frame_commit, 2);
    pixels[sizeof pixels - 1] ^= 0xff;
    tile(owner, id, HEIGHT / 2, N2T_FLAG_COMPRESSED_ZSTD);
    SEND(owner, FRAME_COMMIT, id, frame_commit, 3);
    ping(owner);
    quiet(v);
    SEND(v, FRAME_ACK, id, frame_ack, 1, 1);
    snapshot(v, id, 3);
    SEND(v, FRAME_ACK, id, frame_ack, 3, 1);
    quiet(v);
}

static void presence(peer *to, peer *from, uint32_t id, float x, float y)
{
    n2t_cursor_presence m;
    READ(to, CURSOR_PRESENCE, id, cursor_presence, m);
    CHECK(m.client_id == from->id && m.visible == 1 && m.x == x && m.y == y);
    CHECK(m.name.len == 4 && !memcmp(m.name.data, "peer", 4));
}

static void input(peer *owner, peer *from, peer *other, peer *spectator, uint32_t id)
{
    SEND(from, KEY_EVENT, id, key_event, 4, N2T_MODIFIER_CTRL, N2T_KEY_ACTION_PRESS);
    EXPECT(owner, KEY_EVENT, id, key_event, 4, N2T_MODIFIER_CTRL, N2T_KEY_ACTION_PRESS);
    SEND(from, POINTER_EVENT, id, pointer_event, 1, 2, 0, N2T_POINTER_ACTION_MOVE, 0);
    EXPECT(owner, POINTER_EVENT, id, pointer_event, 1, 2, 0, N2T_POINTER_ACTION_MOVE, 0);
    presence(other, from, id, 1, 2);
    presence(spectator, from, id, 1, 2);
    SEND(from, SCROLL_EVENT, id, scroll_event, 0.5f, -2, N2T_MODIFIER_SHIFT);
    EXPECT(owner, SCROLL_EVENT, id, scroll_event, 0.5f, -2, N2T_MODIFIER_SHIFT);
    quiet(from);
}

static void test_legacy_visibility(void)
{
    peer legacy = raw(N2T_CLIENT_ROLE_PLUGIN);
    uint32_t old_room = create_session(&legacy);
    create_surface(&legacy, old_room, 64, 48);
    quiet(&legacy);
    disconnect_peer(&legacy);
}

static void test_visibility(void)
{
    peer owner = inject(N2T_CONN_RAW), a = inject(N2T_CONN_RAW), b = inject(N2T_CONN_RAW);
    handshake_caps(&owner, N2T_CLIENT_ROLE_PLUGIN, false, N2T_MAX_PAYLOAD_LEN, N2T_CAP_VISIBILITY);
    handshake_caps(&a, N2T_CLIENT_ROLE_VIEWER, false, N2T_MAX_PAYLOAD_LEN, N2T_CAP_VISIBILITY);
    handshake_caps(&b, N2T_CLIENT_ROLE_SPECTATOR, false, N2T_MAX_PAYLOAD_LEN, N2T_CAP_VISIBILITY);
    uint32_t room = create_session(&owner), id = create_surface(&owner, room, 64, 48);
    EXPECT(&owner, VISIBILITY_EVENT, id, visibility_event, 0);
    SEND(&a, SESSION_ATTACH, room, session_attach, 0);
    EXPECT(&owner, VISIBILITY_EVENT, id, visibility_event, 1);
    SEND(&b, SESSION_ATTACH, room, session_attach, 0);
    quiet(&owner);
    SEND(&a, FOCUS_EVENT, id, focus_event, 1);
    EXPECT(&owner, FOCUS_EVENT, id, focus_event, 1);
    SEND(&a, SURFACE_DETACH, id, surface_detach, 0);
    EXPECT(&owner, FOCUS_EVENT, id, focus_event, 0);
    quiet(&owner);
    SEND(&b, SURFACE_DETACH, id, surface_detach, 0);
    EXPECT(&owner, VISIBILITY_EVENT, id, visibility_event, 0);
    uint32_t other = create_surface(&owner, room, 64, 48);
    EXPECT(&owner, VISIBILITY_EVENT, other, visibility_event, 1);
    disconnect_peer(&a);
    quiet(&owner);
    disconnect_peer(&b);
    EXPECT(&owner, VISIBILITY_EVENT, other, visibility_event, 0);
    SEND(&owner, VISIBILITY_EVENT, id, visibility_event, 1);
    error_reply(&owner, N2T_OP_VISIBILITY_EVENT, -EPROTO);
    disconnect_peer(&owner);
}

static void multiplayer(peer *owner, peer *v, uint32_t id)
{
    peer *a = v, *b = v + 1, *s = v + 2;
    input(owner, a, b, s, id);
    input(owner, b, a, s, id);
    SEND(s, KEY_EVENT, id, key_event, 4, 0, N2T_KEY_ACTION_PRESS);
    error_reply(s, N2T_OP_KEY_EVENT, -EACCES);
    SEND(s, SCROLL_EVENT, id, scroll_event, 0, 1, 0);
    error_reply(s, N2T_OP_SCROLL_EVENT, -EACCES);
    SEND(s, RESIZE_EVENT, id, resize_event, 100, 100, 1);
    error_reply(s, N2T_OP_RESIZE_EVENT, -EACCES);
    SEND(s, FOCUS_EVENT, id, focus_event, 1);
    error_reply(s, N2T_OP_FOCUS_EVENT, -EACCES);
    /* A spectator can show a cursor but cannot inject a pointer event. */
    SEND(s, POINTER_EVENT, id, pointer_event, 3, 4, 0, N2T_POINTER_ACTION_MOVE, 0);
    presence(a, s, id, 3, 4);
    presence(b, s, id, 3, 4);
    quiet(owner);

    SEND(a, FOCUS_EVENT, id, focus_event, 1);
    EXPECT(owner, FOCUS_EVENT, id, focus_event, 1);
    const uint8_t copy[] = "live";
    SEND(owner, CLIPBOARD_SET, id, clipboard_set, STR("text/plain;charset=utf-8"), {copy, 4});
    EXPECT(a, CLIPBOARD_SET, id, clipboard_set, STR("text/plain;charset=utf-8"), {copy, 4});
    quiet(b);
    SEND(b, FOCUS_EVENT, id, focus_event, 1);
    /* A copies while B holds the most recent focus. The owner names no viewer. */
    SEND(a, KEY_EVENT, id, key_event, 6, N2T_MODIFIER_CTRL | N2T_MODIFIER_SHIFT, N2T_KEY_ACTION_PRESS);
    EXPECT(owner, KEY_EVENT, id, key_event, 6, N2T_MODIFIER_CTRL | N2T_MODIFIER_SHIFT, N2T_KEY_ACTION_PRESS);
    const uint8_t shared[] = "both";
    SEND(owner, CLIPBOARD_SET, id, clipboard_set, STR("text/plain;charset=utf-8"), {shared, 4});
    quiet(a);
    quiet(b);
    SEND(a, CLIPBOARD_GET, id, clipboard_get, STR("text/plain;charset=utf-8"));
    EXPECT(a, CLIPBOARD_DATA, id, clipboard_data, STR("text/plain;charset=utf-8"), {shared, 4});
    SEND(a, FOCUS_EVENT, id, focus_event, 0);
    SEND(owner, CLIPBOARD_SET, id, clipboard_set, STR("text/plain;charset=utf-8"), {copy, 4});
    EXPECT(b, CLIPBOARD_SET, id, clipboard_set, STR("text/plain;charset=utf-8"), {copy, 4});
    quiet(a);
    quiet(owner);
    SEND(b, FOCUS_EVENT, id, focus_event, 0);
    EXPECT(owner, FOCUS_EVENT, id, focus_event, 0);
    SEND(b, FOCUS_EVENT, id, focus_event, 0);
    quiet(owner);

    const uint8_t data[] = {7, 0, 42};
    SEND(a, CLIPBOARD_SET, id, clipboard_set, STR("text/plain"), {data, sizeof data});
    SEND(owner, CLIPBOARD_GET, id, clipboard_get, STR("text/plain"));
    error_reply(owner, N2T_OP_CLIPBOARD_GET, -EACCES);
    SEND(s, CLIPBOARD_GET, id, clipboard_get, STR("text/plain"));
    error_reply(s, N2T_OP_CLIPBOARD_GET, -EACCES);
    SEND(s, CLIPBOARD_SET, id, clipboard_set, STR("text/plain"), {data, 1});
    error_reply(s, N2T_OP_CLIPBOARD_SET, -EACCES);
    SEND(b, CLIPBOARD_GET, id, clipboard_get, STR("text/plain"));
    EXPECT(b, CLIPBOARD_DATA, id, clipboard_data, STR("text/plain"), {data, sizeof data});
}

/* The wire policy grants reads to writable viewers. Exercise the independent
 * permission at the sharing API too, in both directions. */
static void test_read_grant(void)
{
    n2t_sharing_state sh;
    n2t_sharing_init(&sh);
    n2t_clipboard_set set = {STR("text/plain"), {(const uint8_t *)"abc", 3}};
    n2t_clipboard_get get = {STR("text/plain")};
    n2t_clipboard_data reply;
    CHECK(!n2t_sharing_set_client(&sh, 1, N2T_CLIENT_ROLE_VIEWER, 0, 0));
    CHECK(!n2t_sharing_attach(&sh, 2, 1));
    CHECK(!n2t_sharing_clipboard_set(&sh, 2, 1, &set));
    CHECK(n2t_sharing_clipboard_get(&sh, 2, 1, &get, &reply) == -EACCES);
    CHECK(!n2t_sharing_set_client(&sh, 1, N2T_CLIENT_ROLE_VIEWER, 1, 1));
    CHECK(n2t_sharing_clipboard_set(&sh, 2, 1, &set) == -EACCES);
    CHECK(!n2t_sharing_clipboard_get(&sh, 2, 1, &get, &reply));
    CHECK(reply.data.len == 3 && !memcmp(reply.data.data, "abc", 3));
    n2t_sharing_free(&sh);
}

static void pubsub(peer *a, peer *b, uint32_t room)
{
    const uint8_t cwd[] = SESSION;
    SEND(a, EVENT_SUBSCRIBE, room, event_subscribe, STR("cwd.*"));
    SEND(b, EVENT_PUBLISH, room, event_publish, STR("cwd.a.b"), {cwd, sizeof cwd - 1});
    quiet(a);
    SEND(b, EVENT_PUBLISH, room, event_publish, STR("cwd.changed"), {cwd, sizeof cwd - 1});
    EXPECT(a, EVENT_PUBLISH, room, event_publish, STR("cwd.changed"), {cwd, sizeof cwd - 1});
    SEND(a, EVENT_UNSUBSCRIBE, room, event_unsubscribe, STR("cwd.*"));
    SEND(b, EVENT_PUBLISH, room, event_publish, STR("cwd.changed"), {cwd, sizeof cwd - 1});
    quiet(a);
    quiet(b);
}

static void child_geometry(peer *v, uint32_t child)
{
    EXPECT(v, SURFACE_CONFIGURE, child, surface_configure, 8, 8, 1);
    EXPECT(v, SURFACE_TITLE, child, surface_title, STR(""));
}

static void expect_pointer_source(peer *owner, const peer *from, uint32_t id,
                                  n2t_pointer_event event)
{
    n2t_cursor_presence source;
    READ(owner, CURSOR_PRESENCE, id, cursor_presence, source);
    CHECK(source.client_id == from->id && source.x == event.x && source.y == event.y &&
          source.visible == (event.action != N2T_POINTER_ACTION_LEAVE));
    EXPECT(owner, POINTER_EVENT, id, pointer_event,
           event.x, event.y, event.button, event.action, event.modifiers);
}

static void expect_pointer_cancel(peer *owner, const peer *from, uint32_t id)
{
    n2t_cursor_presence source;
    READ(owner, CURSOR_PRESENCE, id, cursor_presence, source);
    CHECK(source.client_id == from->id && source.visible == 0);
    quiet(owner);
}

static void test_keymap(void)
{
    uint8_t bytes[N2T_LAYOUT_BYTES] = {'q', [4] = 'Q', [8] = '@'};
    for (int capable = 0; capable <= 1; capable++) {
        peer owner = inject(N2T_CONN_RAW), v = inject(N2T_CONN_RAW);
        handshake_caps(&owner, N2T_CLIENT_ROLE_PLUGIN, false, N2T_MAX_PAYLOAD_LEN,
                       capable ? N2T_CAP_KEYMAP : 0);
        SEND(&owner, SESSION_CREATE, 0, session_create, 0, {capable ? "new" : "old", 3});
        n2t_session_create session;
        READ(&owner, SESSION_CREATE, 0, session_create, session);
        uint32_t room = session.session_id;
        uint32_t id = create_surface(&owner, room, WIDTH, HEIGHT);
        handshake_caps(&v, N2T_CLIENT_ROLE_VIEWER, false, N2T_MAX_PAYLOAD_LEN, N2T_CAP_KEYMAP);
        SEND(&v, SESSION_ATTACH, room, session_attach, 0);
        EXPECT(&v, SURFACE_CONFIGURE, id, surface_configure, WIDTH, HEIGHT, 1);
        EXPECT(&v, SURFACE_TITLE, id, surface_title, STR(""));
        SEND(&v, KEYMAP, id, keymap, {bytes, sizeof bytes});
        if (capable) EXPECT(&owner, KEYMAP, id, keymap, {bytes, sizeof bytes});
        SEND(&v, KEYMAP, id, keymap, {bytes, sizeof bytes - 1});
        error_reply(&v, N2T_OP_KEYMAP, -EPROTO);
        quiet(&owner);
        disconnect_peer(&v);
        disconnect_peer(&owner);
    }
}

static void test_invalid_scroll(void)
{
    peer owner = raw(N2T_CLIENT_ROLE_PLUGIN);
    uint32_t room = create_session(&owner);
    uint32_t id = create_surface(&owner, room, WIDTH, HEIGHT);
    const uint16_t ctrl = N2T_MODIFIER_CTRL, finger = N2T_SCROLL_FINGER;
    const n2t_scroll_event bad[] = {
        {1, 0, finger}, /* No negotiation on the first connection. */
        {1, 0, 1024}, {0, 0, N2T_SCROLL_STOP_X}, {0, 0, finger},
        {0, 0, ctrl | finger | N2T_SCROLL_PINCH_BEGIN},
        {0, 0, ctrl | N2T_SCROLL_PINCH_BEGIN | N2T_SCROLL_PINCH_END},
        {0, 1, ctrl | N2T_SCROLL_PINCH_END}, {1, 1, ctrl | N2T_SCROLL_PINCH_UPDATE},
        {0, 1, N2T_SCROLL_PINCH_UPDATE}, {NAN, 1, finger}, {0, INFINITY, ctrl | N2T_SCROLL_PINCH_UPDATE}
    };
    for (size_t i = 0; i < COUNT(bad); i++) {
        peer v = inject(N2T_CONN_RAW);
        handshake_caps(&v, N2T_CLIENT_ROLE_VIEWER, false, N2T_MAX_PAYLOAD_LEN,
                       i ? N2T_CAP_SCROLL_GESTURES : 0);
        SEND(&v, SESSION_ATTACH, room, session_attach, 0);
        EXPECT(&v, SURFACE_CONFIGURE, id, surface_configure, WIDTH, HEIGHT, 1);
        EXPECT(&v, SURFACE_TITLE, id, surface_title, STR(""));
        SEND(&v, SCROLL_EVENT, id, scroll_event, bad[i].dx, bad[i].dy, bad[i].modifiers);
        error_reply(&v, N2T_OP_SCROLL_EVENT, -EPROTO);
        disconnect_peer(&v);
        quiet(&owner);
    }
    disconnect_peer(&owner);
}

static void test_pointer_source(void)
{
    peer legacy = raw(N2T_CLIENT_ROLE_PLUGIN);
    uint32_t room = create_session(&legacy);
    uint32_t root = create_surface(&legacy, room, WIDTH, HEIGHT);
    peer viewers[] = {inject(N2T_CONN_RAW), raw(N2T_CLIENT_ROLE_VIEWER)};
    handshake_caps(&viewers[0], N2T_CLIENT_ROLE_VIEWER, false, N2T_MAX_PAYLOAD_LEN,
                   N2T_CAP_SCROLL_GESTURES);
    for (size_t i = 0; i < COUNT(viewers); ++i) {
        peer *v = &viewers[i];
        SEND(v, SESSION_ATTACH, room, session_attach, 0);
        EXPECT(v, SURFACE_CONFIGURE, root, surface_configure, WIDTH, HEIGHT, 1);
        EXPECT(v, SURFACE_TITLE, root, surface_title, STR(""));
    }
    peer owner = inject(N2T_CONN_RAW);
    handshake_caps(&owner, N2T_CLIENT_ROLE_PLUGIN, false, 21,
                   N2T_CAP_POINTER_SOURCE | N2T_CAP_SCROLL_GESTURES);
    SEND(&owner, SESSION_ATTACH, room, session_attach, 0);
    uint32_t child = create_surface(&owner, room, 8, 8);
    SEND(&legacy, COMPOSE_EMBED, root, compose_embed, child, 4, 2, 4, 4, 1);
    for (size_t i = 0; i < COUNT(viewers); ++i) {
        child_geometry(&viewers[i], child);
        EXPECT(&viewers[i], COMPOSE_EMBED, root, compose_embed, child, 4, 2, 4, 4, 1);
    }

    peer *a = &viewers[0], *b = &viewers[1];
    /* A's events hit the scaled child. Releasing at the same position still needs a source. */
    SEND(a, POINTER_EVENT, root, pointer_event, 5, 5, 1, N2T_POINTER_ACTION_PRESS, 0);
    SEND(b, POINTER_EVENT, child, pointer_event, 3, 4, 0, N2T_POINTER_ACTION_MOVE, 0);
    SEND(a, POINTER_EVENT, root, pointer_event, 5, 5, 1, N2T_POINTER_ACTION_RELEASE, 0);
    expect_pointer_source(&owner, a, child, (n2t_pointer_event){2, 6, 1, N2T_POINTER_ACTION_PRESS, 0});
    expect_pointer_source(&owner, b, child, (n2t_pointer_event){3, 4, 0, N2T_POINTER_ACTION_MOVE, 0});
    expect_pointer_source(&owner, a, child, (n2t_pointer_event){2, 6, 1, N2T_POINTER_ACTION_RELEASE, 0});
    presence(b, a, root, 5, 5);
    presence(a, b, child, 3, 4);
    const uint16_t finger = N2T_SCROLL_FINGER, ctrl = N2T_MODIFIER_CTRL;
    SEND(a, SCROLL_EVENT, root, scroll_event, .5f, -2, finger);
    SEND(a, SCROLL_EVENT, root, scroll_event, 0, 0, finger | N2T_SCROLL_STOP_X);
    /* A displaced release did not reclaim B's hover. Position A's scroll first. */
    expect_pointer_source(&owner, a, child, (n2t_pointer_event){2, 6, 0, N2T_POINTER_ACTION_MOVE, 0});
    EXPECT(&owner, SCROLL_EVENT, child, scroll_event, .5f, -2, finger);
    EXPECT(&owner, SCROLL_EVENT, child, scroll_event, 0, 0, finger | N2T_SCROLL_STOP_X);
    quiet(&legacy);
    quiet(&owner);

    /* A wheel addressed to the leaf uses the move through the scaled root. */
    SEND(a, POINTER_EVENT, root, pointer_event, 5, 5, 0, N2T_POINTER_ACTION_MOVE, 0);
    expect_pointer_source(&owner, a, child, (n2t_pointer_event){2, 6, 0, N2T_POINTER_ACTION_MOVE, 0});
    SEND(a, SCROLL_EVENT, child, scroll_event, 0, 1, 0);
    EXPECT(&owner, SCROLL_EVENT, child, scroll_event, 0, 1, 0);

    /* Neither a cancelled child pinch nor a legacy pinch may follow a moved embed. */
    const unsigned begin = ctrl | N2T_SCROLL_PINCH_BEGIN, update = ctrl | N2T_SCROLL_PINCH_UPDATE;
    SEND(a, SCROLL_EVENT, root, scroll_event, 0, 0, begin);
    EXPECT(&owner, SCROLL_EVENT, child, scroll_event, 0, 0, begin);
    SEND(&legacy, COMPOSE_EMBED, root, compose_embed, child, 8, 2, 4, 4, 1);
    for (size_t i = 0; i < COUNT(viewers); ++i)
        EXPECT(&viewers[i], COMPOSE_EMBED, root, compose_embed, child, 8, 2, 4, 4, 1);
    SEND(a, SCROLL_EVENT, root, scroll_event, 0, 1, update);
    expect_pointer_cancel(&owner, a, child);
    SEND(a, SCROLL_EVENT, root, scroll_event, 0, 1, update);
    SEND(a, SCROLL_EVENT, root, scroll_event, 0, 0, ctrl | N2T_SCROLL_PINCH_END);
    SEND(&legacy, PING, 0, ping, 42);
    EXPECT(&legacy, PONG, 0, pong, 42);

    SEND(a, SCROLL_EVENT, root, scroll_event, 0, 0, begin);
    SEND(&legacy, COMPOSE_EMBED, root, compose_embed, child, 4, 2, 4, 4, 1);
    for (size_t i = 0; i < COUNT(viewers); ++i)
        EXPECT(&viewers[i], COMPOSE_EMBED, root, compose_embed, child, 4, 2, 4, 4, 1);
    SEND(a, SCROLL_EVENT, root, scroll_event, 0, 1, update);
    SEND(a, SCROLL_EVENT, root, scroll_event, 0, 0, ctrl | N2T_SCROLL_PINCH_END);
    quiet(&owner);

    SEND(a, POINTER_EVENT, root, pointer_event, 5, 5, 0, N2T_POINTER_ACTION_MOVE, 0);
    expect_pointer_source(&owner, a, child, (n2t_pointer_event){2, 6, 0, N2T_POINTER_ACTION_MOVE, 0});
    SEND(a, POINTER_EVENT, root, pointer_event, 1, 2, 0, N2T_POINTER_ACTION_MOVE, 0);
    EXPECT(&legacy, POINTER_EVENT, root, pointer_event, 1, 2, 0, N2T_POINTER_ACTION_MOVE, 0);
    expect_pointer_cancel(&owner, a, child);
    presence(b, a, root, 1, 2);
    /* The same viewer now hits the legacy root. */
    SEND(a, SCROLL_EVENT, root, scroll_event, 0, 0, ctrl | N2T_SCROLL_PINCH_BEGIN);
    SEND(a, SCROLL_EVENT, root, scroll_event, 0, .5f, ctrl | N2T_SCROLL_PINCH_UPDATE);
    SEND(a, SCROLL_EVENT, root, scroll_event, 0, 0, ctrl | N2T_SCROLL_PINCH_END);
    SEND(a, SCROLL_EVENT, root, scroll_event, 0, 0, finger | N2T_SCROLL_STOP_X);
    SEND(a, SCROLL_EVENT, root, scroll_event, 1, -2, finger | N2T_MODIFIER_SHIFT);
    EXPECT(&legacy, SCROLL_EVENT, root, scroll_event, 0, .5f, ctrl);
    EXPECT(&legacy, SCROLL_EVENT, root, scroll_event, 1, -2, N2T_MODIFIER_SHIFT);
    quiet(&legacy);

    /* Losing root focus cancels a stroke pressed directly on the child. */
    SEND(a, FOCUS_EVENT, root, focus_event, 1);
    EXPECT(&legacy, FOCUS_EVENT, root, focus_event, 1);
    SEND(a, SCROLL_EVENT, root, scroll_event, 0, 0, begin);
    SEND(a, POINTER_EVENT, child, pointer_event, 2, 3, 1, N2T_POINTER_ACTION_PRESS, 0);
    expect_pointer_source(&owner, a, child, (n2t_pointer_event){2, 3, 1, N2T_POINTER_ACTION_PRESS, 0});
    presence(b, a, child, 2, 3);
    SEND(a, POINTER_EVENT, child, pointer_event, 2, 3, 0, N2T_POINTER_ACTION_LEAVE, 0);
    expect_pointer_source(&owner, a, child, (n2t_pointer_event){2, 3, 0, N2T_POINTER_ACTION_LEAVE, 0});
    expect_pointer_cancel(b, a, child);
    SEND(a, FOCUS_EVENT, root, focus_event, 0);
    EXPECT(&legacy, FOCUS_EVENT, root, focus_event, 0);
    expect_pointer_cancel(&owner, a, child);

    SEND(a, SCROLL_EVENT, root, scroll_event, 0, 1, update);
    quiet(&legacy);

    /* Leaving the root still cancels after input switches to the child view. */
    SEND(a, POINTER_EVENT, root, pointer_event, 6, 3, 1, N2T_POINTER_ACTION_PRESS, 0);
    expect_pointer_source(&owner, a, child, (n2t_pointer_event){4, 2, 1, N2T_POINTER_ACTION_PRESS, 0});
    presence(b, a, root, 6, 3);
    SEND(a, POINTER_EVENT, child, pointer_event, 4, 3, 0, N2T_POINTER_ACTION_MOVE, 0);
    expect_pointer_source(&owner, a, child, (n2t_pointer_event){4, 3, 0, N2T_POINTER_ACTION_MOVE, 0});
    presence(b, a, child, 4, 3);
    SEND(a, POINTER_EVENT, root, pointer_event, 6, 3, 0, N2T_POINTER_ACTION_LEAVE, 0);
    EXPECT(&legacy, POINTER_EVENT, root, pointer_event, 6, 3, 0, N2T_POINTER_ACTION_LEAVE, 0);
    expect_pointer_cancel(&owner, a, child);
    expect_pointer_cancel(b, a, root);

    SEND(a, POINTER_EVENT, root, pointer_event, 6, 3, 0, N2T_POINTER_ACTION_MOVE, 0);
    expect_pointer_source(&owner, a, child, (n2t_pointer_event){4, 2, 0, N2T_POINTER_ACTION_MOVE, 0});
    presence(b, a, root, 6, 3);
    /* The older direct child presence (4,3) must not override (4,2). */
    SEND(a, SCROLL_EVENT, child, scroll_event, 0, 1, 0);
    EXPECT(&owner, SCROLL_EVENT, child, scroll_event, 0, 1, 0);
    disconnect_peer(a);
    expect_pointer_cancel(&owner, a, child);

    /* B's active stream survives A's disconnect and ends with a paired LEAVE. */
    SEND(b, POINTER_EVENT, child, pointer_event, 3, 4, 0, N2T_POINTER_ACTION_LEAVE, 0);
    expect_pointer_source(&owner, b, child, (n2t_pointer_event){3, 4, 0, N2T_POINTER_ACTION_LEAVE, 0});
    quiet(&owner);
    SEND(b, POINTER_EVENT, child, pointer_event, 2, 3, 0, N2T_POINTER_ACTION_ENTER, 0);
    expect_pointer_source(&owner, b, child, (n2t_pointer_event){2, 3, 0, N2T_POINTER_ACTION_ENTER, 0});
    SEND(b, SURFACE_DETACH, child, surface_detach, 0);
    expect_pointer_cancel(&owner, b, child);
    disconnect_peer(b);
    quiet(&owner);
    quiet(&legacy);
    disconnect_peer(&owner);
    disconnect_peer(&legacy);
}

static void test_scene(void)
{
    peer a = raw(N2T_CLIENT_ROLE_PLUGIN);
    uint32_t room = create_session(&a);
    uint32_t id = create_surface(&a, room, WIDTH, HEIGHT);
    SEND(&a, SURFACE_TITLE, id, surface_title, STR("parent"));
    command_len = n2t_encode_draw_clear(commands, sizeof commands, &(n2t_draw_clear){0x102030ff});
    CHECK(command_len > 0);
    SEND(&a, DRAW_LIST, id, draw_list, {commands, command_len});
    for (size_t i = 0; i < sizeof pixels; ++i)
        pixels[i] = (uint8_t)(i / 4);
    tile(&a, id, 0, N2T_FLAG_COMPRESSED_LZ4);
    tile(&a, id, HEIGHT / 2, N2T_FLAG_COMPRESSED_ZSTD);
    SEND(&a, FRAME_COMMIT, id, frame_commit, 1);
    ping(&a);

    peer viewers[3];
    for (int i = 0; i < 3; ++i) {
        viewers[i] = raw(i == 2 ? N2T_CLIENT_ROLE_SPECTATOR : N2T_CLIENT_ROLE_VIEWER);
        SEND(&viewers[i], SESSION_ATTACH, room, session_attach, 0);
        if (!i)
            test_credit(&a, &viewers[i], id);
        else
            snapshot(&viewers[i], id, 3);
    }
    multiplayer(&a, viewers, id);
    peer b = raw(N2T_CLIENT_ROLE_PLUGIN);
    SEND(&b, SESSION_ATTACH, room, session_attach, 0);
    pubsub(&a, &b, room);
    uint32_t child = create_surface(&b, room, 8, 8);
    CHECK(child != id);
    SEND(&b, FRAME_COMMIT, child, frame_commit, 7);
    SEND(&a, COMPOSE_EMBED, id, compose_embed, child, 4, 2, 4, 4, 1);
    for (int i = 0; i < 3; ++i) {
        child_geometry(&viewers[i], child);
        EXPECT(&viewers[i], FRAME_COMMIT, child, frame_commit, 7);
        EXPECT(&viewers[i], COMPOSE_EMBED, id, compose_embed, child, 4, 2, 4, 4, 1);
    }
    SEND(viewers, POINTER_EVENT, id, pointer_event, 5, 5, 1, N2T_POINTER_ACTION_PRESS, 0);
    EXPECT(&b, POINTER_EVENT, child, pointer_event, 2, 6, 1, N2T_POINTER_ACTION_PRESS, 0);
    quiet(&a);
    presence(&viewers[1], viewers, id, 5, 5);
    presence(&viewers[2], viewers, id, 5, 5);
    SEND(viewers, FOCUS_EVENT, id, focus_event, 1);
    EXPECT(&a, FOCUS_EVENT, id, focus_event, 1);
    SEND(viewers, FOCUS_EVENT, child, focus_event, 1);
    EXPECT(&a, FOCUS_EVENT, id, focus_event, 0);
    EXPECT(&b, FOCUS_EVENT, child, focus_event, 1);
    for (int i = 0; i < 3; ++i)
        disconnect_peer(&viewers[i]);
    EXPECT(&b, FOCUS_EVENT, child, focus_event, 0);

    peer late = raw(N2T_CLIENT_ROLE_VIEWER);
    SEND(&late, SESSION_LIST, 0, session_list, 0);
    n2t_session_list_reply list;
    READ(&late, SESSION_LIST_REPLY, 0, session_list_reply, list);
    n2t_session_info info;
    CHECK(n2t_decode_session_info(&info, list.sessions.data, list.sessions.len) ==
          (int)list.sessions.len);
    CHECK(info.session_id == room && info.clients == 2 && info.name.len == sizeof SESSION - 1 &&
          !memcmp(info.name.data, SESSION, info.name.len));
    SEND(&late, SESSION_ATTACH, room, session_attach, 0);
    snapshot(&late, id, 3);
    EXPECT(&late, COMPOSE_EMBED, id, compose_embed, child, 4, 2, 4, 4, 1);
    child_geometry(&late, child);
    EXPECT(&late, FRAME_COMMIT, child, frame_commit, 7);
    quiet(&late);
    disconnect_peer(&late);
    disconnect_peer(&b);
    disconnect_peer(&a);
}

static void test_initial_policy(void)
{
    n2t_server_config cfg = defaults();
    cfg.default_read_only = true;
    start(cfg);
    peer owner = raw(N2T_CLIENT_ROLE_PLUGIN);
    uint32_t room = create_session(&owner);
    peer v = raw(N2T_CLIENT_ROLE_VIEWER);
    SEND(&v, SESSION_ATTACH, room, session_attach, 0);
    EXPECT(&v, SHARE_POLICY, room, share_policy, 1, N2T_RESIZE_POLICY_ACTIVE_CLIENT);
    quiet(&v);
    uint32_t id = create_surface(&owner, room, 8, 8);
    child_geometry(&v, id);
    quiet(&v);
    disconnect_peer(&v);
    disconnect_peer(&owner);
    n2t_server_destroy(server);
}

static void expect_resize(peer *owner, uint32_t id, unsigned size)
{
    EXPECT(owner, SURFACE_CONFIGURE, id, surface_configure, size, size, 1);
    EXPECT(owner, RESIZE_EVENT, id, resize_event, size, size, 1);
}

static void test_scroll_geometry(void)
{
    peer owner = inject(N2T_CONN_RAW), v = inject(N2T_CONN_RAW);
    handshake_caps(&owner, N2T_CLIENT_ROLE_PLUGIN, false, N2T_MAX_PAYLOAD_LEN,
                   N2T_CAP_SCROLL_GESTURES);
    handshake_caps(&v, N2T_CLIENT_ROLE_VIEWER, false, N2T_MAX_PAYLOAD_LEN,
                   N2T_CAP_SCROLL_GESTURES);
    uint32_t room = create_session(&owner), root = create_surface(&owner, room, 8, 8);
    SEND(&v, SESSION_ATTACH, room, session_attach, 0);
    SEND(&v, POINTER_EVENT, root, pointer_event, 6, 1, 0, N2T_POINTER_ACTION_MOVE, 0);
    SEND(&v, SCROLL_EVENT, root, scroll_event, 0, 1, N2T_SCROLL_FINGER);
    EXPECT(&owner, POINTER_EVENT, root, pointer_event, 6, 1, 0, N2T_POINTER_ACTION_MOVE, 0);
    EXPECT(&owner, SCROLL_EVENT, root, scroll_event, 0, 1, N2T_SCROLL_FINGER);
    SEND(&v, RESIZE_EVENT, root, resize_event, 6, 6, 1);
    expect_resize(&owner, root, 6);
    SEND(&v, SCROLL_EVENT, root, scroll_event, 0, 0, N2T_SCROLL_FINGER | N2T_SCROLL_STOP_Y);
    SEND(&owner, PING, 0, ping, 42);
    EXPECT(&owner, POINTER_EVENT, root, pointer_event, 0, 0, 0, N2T_POINTER_ACTION_LEAVE, 0);
    EXPECT(&owner, PONG, 0, pong, 42);

    uint32_t child = create_surface(&owner, room, 2, 2);
    SEND(&owner, COMPOSE_EMBED, root, compose_embed, child, 0, 0, 2, 2, 1);
    SEND(&v, POINTER_EVENT, root, pointer_event, 1, 1, 0, N2T_POINTER_ACTION_MOVE, 0);
    const unsigned begin = N2T_MODIFIER_CTRL | N2T_SCROLL_PINCH_BEGIN;
    SEND(&v, SCROLL_EVENT, root, scroll_event, 0, 0, begin);
    EXPECT(&owner, POINTER_EVENT, child, pointer_event, 1, 1, 0, N2T_POINTER_ACTION_MOVE, 0);
    EXPECT(&owner, SCROLL_EVENT, child, scroll_event, 0, 0, begin);
    SEND(&owner, COMPOSE_EMBED, root, compose_embed, child, 2, 0, 2, 2, 1);
    SEND(&v, SCROLL_EVENT, root, scroll_event, 0, 0, N2T_MODIFIER_CTRL | N2T_SCROLL_PINCH_END);
    EXPECT(&owner, POINTER_EVENT, child, pointer_event, 0, 0, 0, N2T_POINTER_ACTION_LEAVE, 0);
    SEND(&v, SCROLL_EVENT, root, scroll_event, 0, 1, 0);
    EXPECT(&owner, POINTER_EVENT, root, pointer_event, 1, 1, 0, N2T_POINTER_ACTION_MOVE, 0);
    EXPECT(&owner, SCROLL_EVENT, root, scroll_event, 0, 1, 0);
    SEND(&v, POINTER_EVENT, root, pointer_event, 3, 1, 0, N2T_POINTER_ACTION_MOVE, 0);
    EXPECT(&owner, POINTER_EVENT, root, pointer_event, 0, 0, 0, N2T_POINTER_ACTION_LEAVE, 0);
    EXPECT(&owner, POINTER_EVENT, child, pointer_event, 1, 1, 0, N2T_POINTER_ACTION_MOVE, 0);
    /* A moved child can still be hit, at different local coordinates. */
    SEND(&owner, COMPOSE_EMBED, root, compose_embed, child, 3, 0, 2, 2, 1);
    SEND(&v, SCROLL_EVENT, root, scroll_event, 0, 1, 0);
    EXPECT(&owner, POINTER_EVENT, child, pointer_event, 0, 1, 0, N2T_POINTER_ACTION_MOVE, 0);
    EXPECT(&owner, SCROLL_EVENT, child, scroll_event, 0, 1, 0);
    disconnect_peer(&v);
    EXPECT(&owner, POINTER_EVENT, child, pointer_event, 0, 0, 0, N2T_POINTER_ACTION_LEAVE, 0);
    disconnect_peer(&owner);
}

static void test_resize_votes(void)
{
    peer owner = raw(N2T_CLIENT_ROLE_PLUGIN), a = raw(N2T_CLIENT_ROLE_VIEWER),
         b = raw(N2T_CLIENT_ROLE_VIEWER);
    uint32_t room = create_session(&owner), id = create_surface(&owner, room, 8, 8);
    SEND(&a, SESSION_ATTACH, room, session_attach, 0);
    SEND(&b, SESSION_ATTACH, room, session_attach, 0);
    SEND(&a, RESIZE_EVENT, id, resize_event, 12, 12, 1);
    expect_resize(&owner, id, 12);
    SEND(&b, FOCUS_EVENT, id, focus_event, 1);
    EXPECT(&owner, FOCUS_EVENT, id, focus_event, 1);
    SEND(&b, RESIZE_EVENT, id, resize_event, 6, 6, 1);
    expect_resize(&owner, id, 6);
    SEND(&b, SESSION_ATTACH, room, session_attach, 1);
    EXPECT(&owner, FOCUS_EVENT, id, focus_event, 0);
    expect_resize(&owner, id, 12);

    SEND(&owner, SHARE_POLICY, room, share_policy, 0, N2T_RESIZE_POLICY_MIN);
    SEND(&b, SESSION_ATTACH, room, session_attach, 0);
    expect_resize(&owner, id, 6);
    SEND(&b, SESSION_ATTACH, room, session_attach, 1);
    expect_resize(&owner, id, 12);
    SEND(&owner, SHARE_POLICY, room, share_policy, 1, N2T_RESIZE_POLICY_MIN);
    SEND(&b, SESSION_ATTACH, room, session_attach, 0);
    quiet(&owner);
    SEND(&owner, SHARE_POLICY, room, share_policy, 0, N2T_RESIZE_POLICY_MIN);
    expect_resize(&owner, id, 6);
    disconnect_peer(&b);
    expect_resize(&owner, id, 12);
    SEND(&a, SESSION_ATTACH, room, session_attach, 1);
    quiet(&owner);
    disconnect_peer(&a);
    disconnect_peer(&owner);
}

static void test_resize_composition(void)
{
    peer owner = raw(N2T_CLIENT_ROLE_PLUGIN), a = raw(N2T_CLIENT_ROLE_VIEWER),
         b = raw(N2T_CLIENT_ROLE_VIEWER);
    uint32_t room = create_session(&owner), root = create_surface(&owner, room, 8, 8);
    uint32_t parent = create_surface(&owner, room, 6, 6);
    uint32_t child = create_surface(&owner, room, 4, 4);
    uint32_t leaf = create_surface(&owner, room, 2, 2);
    SEND(&owner, COMPOSE_EMBED, root, compose_embed, parent, 0, 0, 6, 6, 1);
    SEND(&owner, COMPOSE_EMBED, parent, compose_embed, child, 0, 0, 4, 4, 1);
    SEND(&owner, COMPOSE_EMBED, child, compose_embed, leaf, 0, 0, 2, 2, 1);
    SEND(&b, SESSION_ATTACH, room, session_attach, 0);
    SEND(&a, SESSION_ATTACH, room, session_attach, 0);
    SEND(&b, RESIZE_EVENT, child, resize_event, 5, 5, 1);
    expect_resize(&owner, child, 5);
    SEND(&a, RESIZE_EVENT, child, resize_event, 4, 4, 1);
    expect_resize(&owner, child, 4);
    SEND(&a, FOCUS_EVENT, root, focus_event, 1);
    EXPECT(&owner, FOCUS_EVENT, root, focus_event, 1);
    SEND(&a, RESIZE_EVENT, root, resize_event, 12, 12, 1);
    expect_resize(&owner, root, 12);
    SEND(&b, RESIZE_EVENT, root, resize_event, 8, 8, 1);
    expect_resize(&owner, root, 12);
    SEND(&b, FOCUS_EVENT, leaf, focus_event, 1);
    EXPECT(&owner, FOCUS_EVENT, leaf, focus_event, 1);
    expect_resize(&owner, root, 8);

    SEND(&owner, COMPOSE_REMOVE, parent, compose_remove, child);
    expect_resize(&owner, root, 12);
    expect_resize(&owner, child, 5);
    SEND(&owner, COMPOSE_EMBED, parent, compose_embed, child, 0, 0, 4, 4, 1);
    expect_resize(&owner, root, 8);
    /* Leaf focus now votes on the outer root, so the child returns to A's vote. */
    expect_resize(&owner, child, 4);
    uint8_t packet[N2T_HEADER_SIZE];
    send_packet(&owner, N2T_OP_SURFACE_DESTROY, parent, 0, packet, 0);
    expect_resize(&owner, child, 5);
    expect_resize(&owner, root, 12);
    disconnect_peer(&b);
    disconnect_peer(&a);
    disconnect_peer(&owner);
}

static void test_fixed_promotion(void)
{
    peer owner = raw(N2T_CLIENT_ROLE_PLUGIN);
    uint32_t room = create_session(&owner), root = create_surface(&owner, room, 8, 8);
    uint32_t parent = create_surface(&owner, room, 6, 6);
    uint32_t child = create_surface(&owner, room, 4, 4);
    SEND(&owner, COMPOSE_EMBED, root, compose_embed, parent, 0, 0, 6, 6, 1);
    SEND(&owner, COMPOSE_EMBED, parent, compose_embed, child, 0, 0, 4, 4, 1);
    SEND(&owner, SHARE_POLICY, room, share_policy, 0, N2T_RESIZE_POLICY_FIXED_SCALED);
    quiet(&owner);
    SEND(&owner, COMPOSE_REMOVE, parent, compose_remove, child);
    expect_resize(&owner, child, 8);
    uint8_t packet[N2T_HEADER_SIZE];
    send_packet(&owner, N2T_OP_SURFACE_DESTROY, root, 0, packet, 0);
    expect_resize(&owner, parent, 8);
    disconnect_peer(&owner);
}

static peer desktop_peer(n2t_grant grant)
{
    peer p = {0};
    n2t_transport *t;
    CHECK(!n2t_transport_socketpair(&t, &p.io));
    CHECK(!n2t_server_admit(server, t, &grant));
    handshake_caps(&p, grant.role, true, N2T_MAX_PAYLOAD_LEN, grant.caps);
    return p;
}

static void desktop_focus(peer *output, uint8_t focused)
{
    SEND(output, DESKTOP_INPUT, 0, desktop_input, 1, 1, N2T_OP_FOCUS_EVENT, {&focused, 1});
}

static void reject_desktop_copy(peer *output)
{
    uint8_t body[64];
    int n = n2t_encode_clipboard_set(body, sizeof body,
        &(n2t_clipboard_set){STR("text/plain;charset=utf-8"), {(const uint8_t *)"bad", 3}});
    CHECK(n > 0);
    /* Drain pending scenes so the rejection uses the current epoch. */
    SEND(output, PING, 0, ping, 42);
    n2t_desktop_scene scene = {0};
    n2t_header h;
    while ((h = receive_packet(output)).opcode == N2T_OP_DESKTOP_SCENE)
        CHECK(n2t_decode_desktop_scene(&scene, output->body, h.payload_len) == (int)h.payload_len);
    CHECK(h.opcode == N2T_OP_PONG && scene.input_epoch);
    SEND(output, DESKTOP_INPUT, 0, desktop_input, scene.revision, scene.input_epoch,
         N2T_OP_CLIPBOARD_SET, {body, n});
    error_reply(output, N2T_OP_DESKTOP_INPUT, -EACCES);
}

static void test_readonly_desktop_copy(void)
{
    /* A private UI can hold writer focus even on a read-only output. */
    peer reader = desktop_peer((n2t_grant){.view_id = 3, .role = N2T_CLIENT_ROLE_VIEWER,
        .raw = true, .caps = N2T_CAP_DESKTOP_OUTPUT | N2T_CAP_SCROLL_GESTURES});
    SEND(&reader, DESKTOP_OUTPUT_SIZE, 0, desktop_output_size, 12, 12, 1);
    desktop_focus(&reader, 1);
    peer manager = desktop_peer((n2t_grant){.view_id = 4, .desktop_view_id = 3,
        .role = N2T_CLIENT_ROLE_PLUGIN, .raw = true, .caps = N2T_CAP_DESKTOP_LAYOUT});
    peer ui = desktop_peer((n2t_grant){.view_id = 5, .desktop_view_id = 3, .desktop_ui = true,
        .role = N2T_CLIENT_ROLE_PLUGIN, .writer = true, .raw = true});
    uint32_t room = create_session(&ui), root = create_surface(&ui, room, 12, 12);
    n2t_desktop_event e;
    READ(&manager, DESKTOP_EVENT, 0, desktop_event, e);
    n2t_desktop_source src;
    CHECK(n2t_decode_desktop_source(&src, e.sources.data, e.sources.len) > 0 && src.surface_id == root);
    uint8_t stack[77];
    int n = n2t_encode_desktop_placement(stack, sizeof stack, &(n2t_desktop_placement){
        .id = 1, .session_id = room, .launch_id = src.launch_id, .surface_id = root,
        .generation = src.generation, .dst_w = 12, .dst_h = 12, .clip_w = 12, .clip_h = 12,
        .mode = N2T_VIEW_MODE_WRITER});
    CHECK(n > 0);
    SEND(&manager, DESKTOP_SET_LAYOUT, 0, desktop_set_layout, 1, e.revision, 0, 1, root,
         src.generation, {stack, n});
    receive(&manager, N2T_OP_DESKTOP_RESULT, 0);
    READ(&manager, DESKTOP_EVENT, 0, desktop_event, e);
    CHECK(e.focused && e.read_only && e.surface_id == root);
    EXPECT(&ui, FOCUS_EVENT, root, focus_event, 1);
    /* The private UI receives legacy Ctrl+wheel only until pointer leave. */
    uint8_t body[64];
    n = n2t_encode_desktop_scroll(body, sizeof body,
        &(n2t_desktop_scroll){1, 1, 0, 0, N2T_MODIFIER_CTRL | N2T_SCROLL_PINCH_BEGIN});
    CHECK(n > 0);
    SEND(&reader, DESKTOP_INPUT, 0, desktop_input, e.revision, e.input_epoch,
         N2T_OP_SCROLL_EVENT, {body, n});
    n = n2t_encode_desktop_scroll(body, sizeof body,
        &(n2t_desktop_scroll){1, 1, 0, 1, N2T_MODIFIER_CTRL | N2T_SCROLL_PINCH_UPDATE});
    CHECK(n > 0);
    SEND(&reader, DESKTOP_INPUT, 0, desktop_input, e.revision, e.input_epoch,
         N2T_OP_SCROLL_EVENT, {body, n});
    EXPECT(&ui, SCROLL_EVENT, root, scroll_event, 0, 1, N2T_MODIFIER_CTRL);
    uint8_t leave[32];
    int len = n2t_encode_pointer_event(leave, sizeof leave,
        &(n2t_pointer_event){1, 1, 0, N2T_POINTER_ACTION_LEAVE, 0});
    CHECK(len > 0);
    SEND(&reader, DESKTOP_INPUT, 0, desktop_input, e.revision, e.input_epoch,
         N2T_OP_POINTER_EVENT, {leave, len});
    SEND(&reader, DESKTOP_INPUT, 0, desktop_input, e.revision, e.input_epoch,
         N2T_OP_SCROLL_EVENT, {body, n});
    SEND(&ui, PING, 0, ping, 42);
    EXPECT(&ui, PONG, 0, pong, 42);
    reject_desktop_copy(&reader);
    disconnect_peer(&ui);
    disconnect_peer(&manager);
    disconnect_peer(&reader);
}

enum desktop_case { RESIZE_FOCUS, LOCK_ROOM, TAGGED_SCROLL, SHORT_SET, LONG_SET };

static void desktop_scroll(peer *output, n2t_desktop_event e, float dy, uint16_t flags)
{
    uint8_t body[32];
    int n = n2t_encode_desktop_scroll(body, sizeof body, &(n2t_desktop_scroll){1, 1, 0, dy, flags});
    CHECK(n > 0);
    SEND(output, DESKTOP_INPUT, 0, desktop_input, e.revision, e.input_epoch,
         N2T_OP_SCROLL_EVENT, {body, n});
}

static void desktop_pointer(peer *output, n2t_desktop_event e, n2t_pointer_event pointer)
{
    uint8_t body[32];
    int n = n2t_encode_pointer_event(body, sizeof body, &pointer);
    CHECK(n > 0);
    SEND(output, DESKTOP_INPUT, 0, desktop_input, e.revision, e.input_epoch,
         N2T_OP_POINTER_EVENT, {body, n});
}

static void test_resize_focus(enum desktop_case scenario)
{
    peer owner = inject(N2T_CONN_RAW), direct = inject(N2T_CONN_RAW);
    handshake_caps(&direct, N2T_CLIENT_ROLE_VIEWER, false, N2T_MAX_PAYLOAD_LEN,
                   N2T_CAP_SCROLL_GESTURES);
    handshake_caps(&owner, N2T_CLIENT_ROLE_PLUGIN, false, N2T_MAX_PAYLOAD_LEN,
                   N2T_CAP_SCROLL_GESTURES | N2T_CAP_KEYMAP |
                   (scenario == TAGGED_SCROLL ? N2T_CAP_POINTER_SOURCE : 0));
    uint32_t room = create_session(&owner), root = create_surface(&owner, room, 8, 8);
    uint32_t child = create_surface(&owner, room, 4, 4);
    SEND(&owner, COMPOSE_EMBED, root, compose_embed, child, 0, 0, 4, 4, 1);
    uint32_t popup = create_surface(&owner, room, 4, 4);
    SEND(&owner, COMPOSE_EMBED, root, compose_embed, popup, 4, 0, 4, 4, 2);

    peer output = desktop_peer((n2t_grant){.view_id = 1, .role = N2T_CLIENT_ROLE_VIEWER,
        .writer = true, .raw = true, .caps = N2T_CAP_DESKTOP_OUTPUT | N2T_CAP_SCROLL_GESTURES | N2T_CAP_KEYMAP});
    SEND(&output, DESKTOP_OUTPUT_SIZE, 0, desktop_output_size, 12, 12, 1);
    desktop_focus(&output, 1);
    reject_desktop_copy(&output); /* No focus target yet. */
    peer manager = desktop_peer((n2t_grant){.view_id = 2, .desktop_view_id = 1,
        .role = N2T_CLIENT_ROLE_PLUGIN, .writer = true, .raw = true,
        .caps = N2T_CAP_DESKTOP_LAYOUT | N2T_CAP_SESSION_LIST | N2T_CAP_SESSION_VIEW});
    SEND(&manager, SESSION_LIST_MANAGED, 0, session_list_managed, 1);
    n2t_session_snapshot list;
    READ(&manager, SESSION_SNAPSHOT, 0, session_snapshot, list);
    n2t_managed_info row;
    CHECK(n2t_decode_managed_info(&row, list.sessions.data, list.sessions.len) > 0);
    SEND(&manager, SESSION_ATTACH_MANAGED, 0, session_attach_managed, 2, room, row.launch_id,
         N2T_VIEW_MODE_WRITER);
    receive(&manager, N2T_OP_SESSION_VIEW_REPLY, 0);
    n2t_desktop_event e;
    READ(&manager, DESKTOP_EVENT, 0, desktop_event, e);
    n2t_desktop_source parent, leaf;
    int n = n2t_decode_desktop_source(&parent, e.sources.data, e.sources.len);
    CHECK(n > 0 && parent.surface_id == root);
    CHECK(n2t_decode_desktop_source(&leaf, e.sources.data + n, e.sources.len - n) > 0);
    CHECK(leaf.surface_id == child);
    uint8_t stack[2 * 77];
    n2t_desktop_placement placement = {
        .id = 1, .session_id = room, .launch_id = parent.launch_id, .surface_id = root,
        .generation = parent.generation, .dst_w = 12, .dst_h = 12, .clip_w = 12, .clip_h = 12,
        .mode = N2T_VIEW_MODE_WRITER};
    int first = n2t_encode_desktop_placement(stack, sizeof stack, &placement);
    CHECK(first > 0);
    SEND(&manager, DESKTOP_SET_LAYOUT, 0, desktop_set_layout, 3, e.revision, 0, 1, child,
         leaf.generation, {stack, first});
    receive(&manager, N2T_OP_DESKTOP_RESULT, 0);
    EXPECT(&owner, FOCUS_EVENT, child, focus_event, 1);
    expect_resize(&owner, root, 12);
    const uint8_t copy[] = "copy", host[] = "host";
    SEND(&owner, CLIPBOARD_SET, root, clipboard_set, STR("text/plain;charset=utf-8"), {copy, 4});
    error_reply(&owner, N2T_OP_CLIPBOARD_SET, -EACCES);
    SEND(&owner, CLIPBOARD_SET, child, clipboard_set, STR("text/plain;charset=utf-8"), {copy, 4});
    n2t_header h;
    do {
        h = receive_packet(&output);
    } while (h.opcode == N2T_OP_DESKTOP_SCENE);
    CHECK(h.opcode == N2T_OP_CLIPBOARD_SET && h.target_id == child);
    n2t_clipboard_set pushed;
    CHECK(n2t_decode_clipboard_set(&pushed, output.body, h.payload_len) == (int)h.payload_len);
    CHECK(pushed.data.len == 4 && !memcmp(pushed.data.data, copy, 4));
    SEND(&output, CLIPBOARD_SET, root, clipboard_set, STR("text/plain;charset=utf-8"), {host, 4});
    error_reply(&output, N2T_OP_CLIPBOARD_SET, -EACCES);
    SEND(&output, CLIPBOARD_SET, 0, clipboard_set, STR("text/plain;charset=utf-8"), {host, 4});
    error_reply(&output, N2T_OP_CLIPBOARD_SET, -EACCES);
    READ(&manager, DESKTOP_EVENT, 0, desktop_event, e);
    uint8_t body[64];
    n = n2t_encode_clipboard_set(body, sizeof body,
        &(n2t_clipboard_set){STR("text/plain;charset=utf-8"), {host, 4}});
    CHECK(n > 0 && (size_t)n < sizeof body && e.input_epoch > 1);
    uint8_t levels[N2T_LAYOUT_BYTES] = {'x'}, map[4 + sizeof levels];
    CHECK(n2t_encode_keymap(map, sizeof map, &(n2t_keymap){{levels, sizeof levels}}) == (int)sizeof map);
    SEND(&output, DESKTOP_INPUT, 0, desktop_input, e.revision, e.input_epoch - 1,
         N2T_OP_KEYMAP, {map, sizeof map});
    quiet(&owner);
    SEND(&output, DESKTOP_INPUT, 0, desktop_input, e.revision, e.input_epoch,
         N2T_OP_KEYMAP, {map, sizeof map});
    EXPECT(&owner, KEYMAP, child, keymap, {levels, sizeof levels});
    SEND(&output, DESKTOP_INPUT, 0, desktop_input, e.revision, e.input_epoch - 1,
         N2T_OP_CLIPBOARD_SET, {body, n});
    SEND(&owner, CLIPBOARD_GET, child, clipboard_get, STR("text/plain;charset=utf-8"));
    EXPECT(&owner, CLIPBOARD_DATA, child, clipboard_data, STR("text/plain;charset=utf-8"), {copy, 4});
    SEND(&output, DESKTOP_INPUT, 0, desktop_input, e.revision, e.input_epoch,
         N2T_OP_CLIPBOARD_SET, {body, n});
    SEND(&owner, CLIPBOARD_GET, child, clipboard_get, STR("text/plain;charset=utf-8"));
    EXPECT(&owner, CLIPBOARD_DATA, child, clipboard_data, STR("text/plain;charset=utf-8"), {host, 4});
    if (scenario != RESIZE_FOCUS) {
        CHECK(e.focused && !e.read_only && e.surface_id == child);
        SEND(&direct, SESSION_ATTACH, room, session_attach, 0);
        if (scenario == TAGGED_SCROLL) {
            const unsigned begin = N2T_MODIFIER_CTRL | N2T_SCROLL_PINCH_BEGIN;
            const unsigned end = N2T_MODIFIER_CTRL | N2T_SCROLL_PINCH_END;
            const unsigned stop = N2T_SCROLL_FINGER | N2T_SCROLL_STOP_Y;
            n2t_pointer_event move = {1, 1, 0, N2T_POINTER_ACTION_MOVE, 0};
            desktop_scroll(&output, e, 1, 0);
            expect_pointer_source(&owner, &output, child, move);
            EXPECT(&owner, SCROLL_EVENT, child, scroll_event, 0, 1, 0);
            desktop_scroll(&output, e, 0, begin);
            EXPECT(&owner, SCROLL_EVENT, child, scroll_event, 0, 0, begin);
            SEND(&direct, POINTER_EVENT, child, pointer_event, 2, 2, 0, N2T_POINTER_ACTION_MOVE, 0);
            expect_pointer_source(&owner, &direct, child,
                                  (n2t_pointer_event){2, 2, 0, N2T_POINTER_ACTION_MOVE, 0});
            SEND(&direct, SCROLL_EVENT, child, scroll_event, 0, 0, begin);
            EXPECT(&owner, SCROLL_EVENT, child, scroll_event, 0, 0, begin);
            desktop_scroll(&output, e, 0, end);
            desktop_scroll(&output, e, 0, stop);
            quiet(&owner);
            desktop_scroll(&output, e, 0, begin);
            expect_pointer_source(&owner, &output, child, move);
            EXPECT(&owner, SCROLL_EVENT, child, scroll_event, 0, 0, begin);
            SEND(&direct, SCROLL_EVENT, child, scroll_event, 0, 0, end);
            SEND(&direct, SCROLL_EVENT, child, scroll_event, 0, 0, stop);
            quiet(&owner);
            desktop_scroll(&output, e, 0, end);
            EXPECT(&owner, SCROLL_EVENT, child, scroll_event, 0, 0, end);

            /* Each writer regains hover after losing its grab to the other writer. */
            n2t_pointer_event press = {1, 1, 1, N2T_POINTER_ACTION_PRESS, 0};
            n2t_pointer_event back = {2, 2, 0, N2T_POINTER_ACTION_MOVE, 0};
            n2t_pointer_event release = {1, 1, 1, N2T_POINTER_ACTION_RELEASE, 0};
            SEND(&direct, POINTER_EVENT, child, pointer_event, 1, 1, 1, N2T_POINTER_ACTION_PRESS, 0);
            expect_pointer_source(&owner, &direct, child, press);
            desktop_pointer(&output, e, press);
            expect_pointer_source(&owner, &output, child, press);
            SEND(&direct, POINTER_EVENT, child, pointer_event, 2, 2, 0, N2T_POINTER_ACTION_MOVE, 0);
            SEND(&direct, POINTER_EVENT, child, pointer_event, 1, 1, 1, N2T_POINTER_ACTION_RELEASE, 0);
            SEND(&direct, SCROLL_EVENT, child, scroll_event, 0, 1, 0);
            expect_pointer_source(&owner, &direct, child, back);
            expect_pointer_source(&owner, &direct, child, release);
            expect_pointer_source(&owner, &direct, child, move);
            EXPECT(&owner, SCROLL_EVENT, child, scroll_event, 0, 1, 0);
            desktop_pointer(&output, e, back);
            desktop_pointer(&output, e, release);
            desktop_scroll(&output, e, 1, 0);
            expect_pointer_source(&owner, &output, child, back);
            expect_pointer_source(&owner, &output, child, release);
            expect_pointer_source(&owner, &output, child, move);
            EXPECT(&owner, SCROLL_EVENT, child, scroll_event, 0, 1, 0);

            /* A producer may ignore button 6, leaving hover at (2,2). */
            press.button = release.button = 6;
            desktop_pointer(&output, e, back);
            desktop_pointer(&output, e, press);
            desktop_pointer(&output, e, release);
            desktop_scroll(&output, e, 1, 0);
            expect_pointer_source(&owner, &output, child, back);
            expect_pointer_source(&owner, &output, child, press);
            expect_pointer_source(&owner, &output, child, release);
            expect_pointer_source(&owner, &output, child, move);
            EXPECT(&owner, SCROLL_EVENT, child, scroll_event, 0, 1, 0);
        } else if (scenario == LOCK_ROOM) {
            SEND(&owner, SHARE_POLICY, room, share_policy, 1, N2T_RESIZE_POLICY_ACTIVE_CLIENT);
            EXPECT(&owner, FOCUS_EVENT, child, focus_event, 0);
            READ(&manager, DESKTOP_EVENT, 0, desktop_event, e);
            CHECK(e.focused && !e.surface_id && !e.stack.len);
            reject_desktop_copy(&output);
            SEND(&owner, SHARE_POLICY, room, share_policy, 0, N2T_RESIZE_POLICY_ACTIVE_CLIENT);
        } else {
            body[n - 1] = 'X';
            body[n] = 0;
            SEND(&output, DESKTOP_INPUT, 0, desktop_input, e.revision, e.input_epoch,
                 N2T_OP_CLIPBOARD_SET, {body, scenario == SHORT_SET ? n - 1 : n + 1});
            error_reply(&output, N2T_OP_DESKTOP_INPUT, -EPROTO);
        }
        goto check_stored;
    }
    /* The old revision's finger stop will be discarded once capture ends. */
    n = n2t_encode_pointer_event(body, sizeof body,
        &(n2t_pointer_event){1, 1, 1, N2T_POINTER_ACTION_PRESS, 0});
    CHECK(n > 0);
    SEND(&output, DESKTOP_INPUT, 0, desktop_input, e.revision, e.input_epoch,
         N2T_OP_POINTER_EVENT, {body, n});
    EXPECT(&owner, POINTER_EVENT, child, pointer_event, 1, 1, 1, N2T_POINTER_ACTION_PRESS, 0);
    n = n2t_encode_desktop_scroll(body, sizeof body,
        &(n2t_desktop_scroll){1, 1, 0, 1, N2T_SCROLL_FINGER});
    CHECK(n > 0);
    SEND(&output, DESKTOP_INPUT, 0, desktop_input, e.revision, e.input_epoch,
         N2T_OP_SCROLL_EVENT, {body, n});
    EXPECT(&owner, SCROLL_EVENT, child, scroll_event, 0, 1, N2T_SCROLL_FINGER);
    SEND(&manager, DESKTOP_SET_LAYOUT, 0, desktop_set_layout, 4, e.revision, 0, 1, child,
         leaf.generation, {stack, first});
    receive(&manager, N2T_OP_DESKTOP_RESULT, 0);
    n = n2t_encode_pointer_event(body, sizeof body,
        &(n2t_pointer_event){1, 1, 1, N2T_POINTER_ACTION_RELEASE, 0});
    CHECK(n > 0);
    SEND(&output, DESKTOP_INPUT, 0, desktop_input, e.revision, e.input_epoch,
         N2T_OP_POINTER_EVENT, {body, n});
    EXPECT(&owner, POINTER_EVENT, child, pointer_event, 1, 1, 1, N2T_POINTER_ACTION_RELEASE, 0);
    n = n2t_encode_desktop_scroll(body, sizeof body,
        &(n2t_desktop_scroll){1, 1, 0, 0, N2T_SCROLL_FINGER | N2T_SCROLL_STOP_Y});
    CHECK(n > 0);
    SEND(&output, DESKTOP_INPUT, 0, desktop_input, e.revision, e.input_epoch,
         N2T_OP_SCROLL_EVENT, {body, n});
    SEND(&owner, PING, 0, ping, 42);
    EXPECT(&owner, POINTER_EVENT, child, pointer_event, 1, 1, 0, N2T_POINTER_ACTION_LEAVE, 0);
    EXPECT(&owner, PONG, 0, pong, 42);
    uint64_t previous_revision = e.revision;
    READ(&manager, DESKTOP_EVENT, 0, desktop_event, e);
    CHECK(e.revision > previous_revision);

    /* A wheel at the same spot restores hover after the revision cancelled the gesture. */
    n = n2t_encode_desktop_scroll(body, sizeof body, &(n2t_desktop_scroll){1, 1, 0, 1, 0});
    CHECK(n > 0);
    SEND(&output, DESKTOP_INPUT, 0, desktop_input, e.revision, e.input_epoch,
         N2T_OP_SCROLL_EVENT, {body, n});
    EXPECT(&owner, POINTER_EVENT, child, pointer_event, 1, 1, 0, N2T_POINTER_ACTION_MOVE, 0);
    EXPECT(&owner, SCROLL_EVENT, child, scroll_event, 0, 1, 0);

    n = n2t_encode_pointer_event(body, sizeof body,
        &(n2t_pointer_event){5, 1, 0, N2T_POINTER_ACTION_MOVE, 0});
    CHECK(n > 0);
    SEND(&output, DESKTOP_INPUT, 0, desktop_input, e.revision, e.input_epoch,
         N2T_OP_POINTER_EVENT, {body, n});
    EXPECT(&owner, POINTER_EVENT, child, pointer_event, 1, 1, 0, N2T_POINTER_ACTION_LEAVE, 0);
    EXPECT(&owner, POINTER_EVENT, popup, pointer_event, 1, 1, 0, N2T_POINTER_ACTION_MOVE, 0);

    SEND(&direct, SESSION_ATTACH, room, session_attach, 0);
    /* Both writers hit the popup. The desktop's cached position survives a direct leave. */
    SEND(&direct, POINTER_EVENT, root, pointer_event, 6, 2, 0, N2T_POINTER_ACTION_MOVE, 0);
    SEND(&direct, SCROLL_EVENT, root, scroll_event, 0, 1, N2T_SCROLL_FINGER);
    SEND(&direct, POINTER_EVENT, root, pointer_event, 6, 2, 0, N2T_POINTER_ACTION_LEAVE, 0);
    EXPECT(&owner, POINTER_EVENT, popup, pointer_event, 0, 0, 0, N2T_POINTER_ACTION_LEAVE, 0);
    EXPECT(&owner, POINTER_EVENT, popup, pointer_event, 2, 2, 0, N2T_POINTER_ACTION_MOVE, 0);
    EXPECT(&owner, SCROLL_EVENT, popup, scroll_event, 0, 1, N2T_SCROLL_FINGER);
    SEND(&owner, PING, 0, ping, 43);
    EXPECT(&owner, POINTER_EVENT, popup, pointer_event, 0, 0, 0, N2T_POINTER_ACTION_LEAVE, 0);
    EXPECT(&owner, PONG, 0, pong, 43);
    const unsigned begin = N2T_MODIFIER_CTRL | N2T_SCROLL_PINCH_BEGIN;
    n = n2t_encode_desktop_scroll(body, sizeof body, &(n2t_desktop_scroll){5, 1, 0, 0, begin});
    CHECK(n > 0);
    SEND(&output, DESKTOP_INPUT, 0, desktop_input, e.revision, e.input_epoch,
         N2T_OP_SCROLL_EVENT, {body, n});
    EXPECT(&owner, POINTER_EVENT, popup, pointer_event, 1, 1, 0, N2T_POINTER_ACTION_MOVE, 0);
    EXPECT(&owner, SCROLL_EVENT, popup, scroll_event, 0, 0, begin);

    /* Taking over the same leaf must cancel the pinch before moving the shared pointer. */
    SEND(&direct, POINTER_EVENT, root, pointer_event, 6, 2, 0, N2T_POINTER_ACTION_MOVE, 0);
    EXPECT(&owner, POINTER_EVENT, popup, pointer_event, 0, 0, 0, N2T_POINTER_ACTION_LEAVE, 0);
    EXPECT(&owner, POINTER_EVENT, popup, pointer_event, 2, 2, 0, N2T_POINTER_ACTION_MOVE, 0);
    SEND(&direct, SCROLL_EVENT, root, scroll_event, 0, 0, begin);
    EXPECT(&owner, SCROLL_EVENT, popup, scroll_event, 0, 0, begin);
    const unsigned end = N2T_MODIFIER_CTRL | N2T_SCROLL_PINCH_END;
    n = n2t_encode_desktop_scroll(body, sizeof body, &(n2t_desktop_scroll){5, 1, 0, 0, end});
    CHECK(n > 0);
    SEND(&output, DESKTOP_INPUT, 0, desktop_input, e.revision, e.input_epoch,
         N2T_OP_SCROLL_EVENT, {body, n});
    quiet(&owner);
    const unsigned finger = N2T_SCROLL_FINGER | N2T_SCROLL_STOP_Y;
    n = n2t_encode_desktop_scroll(body, sizeof body, &(n2t_desktop_scroll){5, 1, 0, 1, finger});
    CHECK(n > 0);
    SEND(&output, DESKTOP_INPUT, 0, desktop_input, e.revision, e.input_epoch,
         N2T_OP_SCROLL_EVENT, {body, n});
    EXPECT(&owner, POINTER_EVENT, popup, pointer_event, 0, 0, 0, N2T_POINTER_ACTION_LEAVE, 0);
    EXPECT(&owner, POINTER_EVENT, popup, pointer_event, 1, 1, 0, N2T_POINTER_ACTION_MOVE, 0);
    EXPECT(&owner, SCROLL_EVENT, popup, scroll_event, 0, 1, finger);

    /* Reclaiming the pointer cannot resume the displaced pinch. */
    n = n2t_encode_desktop_scroll(body, sizeof body,
        &(n2t_desktop_scroll){5, 1, 0, 1, N2T_MODIFIER_CTRL | N2T_SCROLL_PINCH_UPDATE});
    CHECK(n > 0);
    SEND(&output, DESKTOP_INPUT, 0, desktop_input, e.revision, e.input_epoch,
         N2T_OP_SCROLL_EVENT, {body, n});
    quiet(&owner);

    /* Late direct controls must not interrupt the desktop's new pinch. */
    n = n2t_encode_desktop_scroll(body, sizeof body, &(n2t_desktop_scroll){5, 1, 0, 0, begin});
    CHECK(n > 0);
    SEND(&output, DESKTOP_INPUT, 0, desktop_input, e.revision, e.input_epoch,
         N2T_OP_SCROLL_EVENT, {body, n});
    EXPECT(&owner, SCROLL_EVENT, popup, scroll_event, 0, 0, begin);
    SEND(&direct, SCROLL_EVENT, root, scroll_event, 0, 1, N2T_MODIFIER_CTRL | N2T_SCROLL_PINCH_UPDATE);
    SEND(&direct, SCROLL_EVENT, root, scroll_event, 0, 0, end);
    SEND(&direct, SCROLL_EVENT, root, scroll_event, 0, 0, finger);
    SEND(&direct, POINTER_EVENT, root, pointer_event, 6, 2, 0, N2T_POINTER_ACTION_LEAVE, 0);
    quiet(&owner);
    n = n2t_encode_desktop_scroll(body, sizeof body, &(n2t_desktop_scroll){5, 1, 0, 0, end});
    CHECK(n > 0);
    SEND(&output, DESKTOP_INPUT, 0, desktop_input, e.revision, e.input_epoch,
         N2T_OP_SCROLL_EVENT, {body, n});
    EXPECT(&owner, SCROLL_EVENT, popup, scroll_event, 0, 0, end);

    /* A wheel must reclaim the pointer even when the desktop position is cached. */
    SEND(&direct, POINTER_EVENT, root, pointer_event, 6, 2, 0, N2T_POINTER_ACTION_MOVE, 0);
    EXPECT(&owner, POINTER_EVENT, popup, pointer_event, 0, 0, 0, N2T_POINTER_ACTION_LEAVE, 0);
    EXPECT(&owner, POINTER_EVENT, popup, pointer_event, 2, 2, 0, N2T_POINTER_ACTION_MOVE, 0);
    n = n2t_encode_desktop_scroll(body, sizeof body, &(n2t_desktop_scroll){5, 1, 0, 1, 0});
    CHECK(n > 0);
    SEND(&output, DESKTOP_INPUT, 0, desktop_input, e.revision, e.input_epoch,
         N2T_OP_SCROLL_EVENT, {body, n});
    EXPECT(&owner, POINTER_EVENT, popup, pointer_event, 0, 0, 0, N2T_POINTER_ACTION_LEAVE, 0);
    EXPECT(&owner, POINTER_EVENT, popup, pointer_event, 1, 1, 0, N2T_POINTER_ACTION_MOVE, 0);
    EXPECT(&owner, SCROLL_EVENT, popup, scroll_event, 0, 1, 0);

    /* Moving off the composed child must end its gesture before entering the root. */
    SEND(&direct, POINTER_EVENT, root, pointer_event, 1, 1, 0, N2T_POINTER_ACTION_MOVE, 0);
    SEND(&direct, SCROLL_EVENT, root, scroll_event, 0, 0, begin);
    SEND(&direct, POINTER_EVENT, root, pointer_event, 6, 6, 0, N2T_POINTER_ACTION_MOVE, 0);
    EXPECT(&owner, POINTER_EVENT, child, pointer_event, 1, 1, 0, N2T_POINTER_ACTION_MOVE, 0);
    EXPECT(&owner, SCROLL_EVENT, child, scroll_event, 0, 0, begin);
    EXPECT(&owner, POINTER_EVENT, child, pointer_event, 0, 0, 0, N2T_POINTER_ACTION_LEAVE, 0);
    EXPECT(&owner, POINTER_EVENT, root, pointer_event, 6, 6, 0, N2T_POINTER_ACTION_MOVE, 0);
    SEND(&direct, SCROLL_EVENT, root, scroll_event, 0, 1, N2T_MODIFIER_CTRL | N2T_SCROLL_PINCH_UPDATE);
    SEND(&direct, POINTER_EVENT, root, pointer_event, 6, 6, 0, N2T_POINTER_ACTION_LEAVE, 0);
    EXPECT(&owner, POINTER_EVENT, root, pointer_event, 6, 6, 0, N2T_POINTER_ACTION_LEAVE, 0);

    SEND(&direct, RESIZE_EVENT, root, resize_event, 8, 8, 1);
    expect_resize(&owner, root, 12);
    peer fixed = raw(N2T_CLIENT_ROLE_VIEWER);
    SEND(&fixed, SESSION_ATTACH, room, session_attach, 0);
    SEND(&fixed, FOCUS_EVENT, root, focus_event, 1);
    EXPECT(&owner, FOCUS_EVENT, root, focus_event, 1);
    quiet(&owner);
    SEND(&direct, FOCUS_EVENT, root, focus_event, 1);
    expect_resize(&owner, root, 8);
    SEND(&direct, FOCUS_EVENT, child, focus_event, 1);
    quiet(&owner);
    SEND(&direct, FOCUS_EVENT, child, focus_event, 0);
    expect_resize(&owner, root, 12);
    SEND(&direct, FOCUS_EVENT, child, focus_event, 1);
    expect_resize(&owner, root, 8);
    uint8_t packet[N2T_HEADER_SIZE];
    send_packet(&direct, N2T_OP_SURFACE_DETACH, child, 0, packet, 0);
    expect_resize(&owner, root, 12);
    SEND(&direct, FOCUS_EVENT, root, focus_event, 1);
    expect_resize(&owner, root, 8);
    desktop_focus(&output, 1);
    quiet(&owner);
    send_packet(&owner, N2T_OP_SURFACE_DESTROY, popup, 0, packet, 0);
    EXPECT(&owner, POINTER_EVENT, popup, pointer_event, 1, 1, 0, N2T_POINTER_ACTION_LEAVE, 0);
    quiet(&owner);
    desktop_focus(&output, 0);
    EXPECT(&owner, FOCUS_EVENT, child, focus_event, 0);
    desktop_focus(&output, 1);
    EXPECT(&owner, FOCUS_EVENT, child, focus_event, 1);
    expect_resize(&owner, root, 12);
    SEND(&direct, FOCUS_EVENT, root, focus_event, 1);
    quiet(&owner);
    desktop_focus(&output, 0);
    EXPECT(&owner, FOCUS_EVENT, child, focus_event, 0);
    expect_resize(&owner, root, 8);

    uint32_t other = create_surface(&owner, room, 6, 6);
    SEND(&direct, RESIZE_EVENT, other, resize_event, 6, 6, 1);
    expect_resize(&owner, other, 6);
    do {
        READ(&manager, DESKTOP_EVENT, 0, desktop_event, e);
        CHECK(n2t_decode_desktop_source(&leaf, e.sources.data, e.sources.len) > 0);
    } while (leaf.surface_id != other);
    placement.launch_id = leaf.launch_id;
    placement.dst_w = 800;
    placement.dst_h = 600;
    first = n2t_encode_desktop_placement(stack, sizeof stack, &placement);
    CHECK(first > 0);
    n = n2t_encode_desktop_placement(stack + first, sizeof stack - first, &(n2t_desktop_placement){
        .id = 2, .session_id = room, .launch_id = leaf.launch_id, .surface_id = other,
        .generation = leaf.generation, .dst_w = 4, .dst_h = 4, .clip_w = 4, .clip_h = 4,
        .mode = N2T_VIEW_MODE_WRITER});
    CHECK(n > 0);
    SEND(&manager, DESKTOP_SET_LAYOUT, 0, desktop_set_layout, 5, e.revision, 0, 2, other,
         leaf.generation, {stack, first + n});
    receive(&manager, N2T_OP_DESKTOP_RESULT, 0);
    expect_resize(&owner, other, 4);
    desktop_focus(&output, 1);
    EXPECT(&owner, FOCUS_EVENT, other, focus_event, 1);
    /* A Return from the previous keyboard target must not follow the switch. */
    n = n2t_encode_key_event(body, sizeof body, &(n2t_key_event){40, 0, N2T_KEY_ACTION_PRESS});
    CHECK(n > 0);
    SEND(&output, DESKTOP_INPUT, 0, desktop_input, e.revision, e.input_epoch,
         N2T_OP_KEY_EVENT, {body, n});
    quiet(&owner);
    SEND(&owner, COMPOSE_EMBED, root, compose_embed, other, 0, 0, 4, 4, 2);
    EXPECT(&owner, FOCUS_EVENT, other, focus_event, 0);
    expect_resize(&owner, other, 6);
    quiet(&owner);

    SEND(&direct, RESIZE_EVENT, root, resize_event, 1200, 800, 1);
    EXPECT(&owner, SURFACE_CONFIGURE, root, surface_configure, 1200, 800, 1);
    EXPECT(&owner, RESIZE_EVENT, root, resize_event, 1200, 800, 1);
    SEND(&owner, SHARE_POLICY, room, share_policy, 1, N2T_RESIZE_POLICY_ACTIVE_CLIENT);
    EXPECT(&owner, FOCUS_EVENT, root, focus_event, 0);
    quiet(&owner);
    SEND(&owner, SHARE_POLICY, room, share_policy, 0, N2T_RESIZE_POLICY_ACTIVE_CLIENT);
    disconnect_peer(&fixed);
check_stored:
    SEND(&direct, CLIPBOARD_GET, root, clipboard_get, STR("text/plain;charset=utf-8"));
    do {
        h = receive_packet(&direct);
        CHECK(h.opcode != N2T_OP_ERROR);
    } while (h.opcode != N2T_OP_CLIPBOARD_DATA);
    n2t_clipboard_data stored;
    CHECK(n2t_decode_clipboard_data(&stored, direct.body, h.payload_len) == (int)h.payload_len);
    CHECK(stored.data.len == 4 && !memcmp(stored.data.data, host, 4));
    disconnect_peer(&manager);
    disconnect_peer(&output);
    disconnect_peer(&direct);
    disconnect_peer(&owner);
}

static void test_policy_reconnect(void)
{
    peer owner = raw(N2T_CLIENT_ROLE_PLUGIN);
    uint32_t room = create_session(&owner);
    uint32_t id = create_surface(&owner, room, 8, 8);
    peer v = raw(N2T_CLIENT_ROLE_VIEWER);
    SEND(&v, SESSION_ATTACH, room, session_attach, 0);
    child_geometry(&v, id);
    SEND(&owner, SHARE_POLICY, room, share_policy, 1, N2T_RESIZE_POLICY_MIN);
    EXPECT(&v, SHARE_POLICY, room, share_policy, 1, N2T_RESIZE_POLICY_MIN);
    disconnect_peer(&v);

    /* A fresh GUI decides whether to send focus and resize on first configure. */
    v = raw(N2T_CLIENT_ROLE_VIEWER);
    SEND(&v, SESSION_ATTACH, room, session_attach, 0);
    EXPECT(&v, SHARE_POLICY, room, share_policy, 1, N2T_RESIZE_POLICY_MIN);
    child_geometry(&v, id);
    SEND(&v, SESSION_ATTACH, room, session_attach, 0);
    quiet(&v);
    SEND(&v, KEY_EVENT, id, key_event, 4, 0, N2T_KEY_ACTION_PRESS);
    error_reply(&v, N2T_OP_KEY_EVENT, -EACCES);
    quiet(&owner);

    SEND(&owner, SHARE_POLICY, room, share_policy, 0, N2T_RESIZE_POLICY_MIN);
    EXPECT(&v, SHARE_POLICY, room, share_policy, 0, N2T_RESIZE_POLICY_MIN);
    SEND(&v, KEY_EVENT, id, key_event, 4, 0, N2T_KEY_ACTION_PRESS);
    EXPECT(&owner, KEY_EVENT, id, key_event, 4, 0, N2T_KEY_ACTION_PRESS);
    SEND(&v, SESSION_DETACH, room, session_detach, 0);
    SEND(&v, SESSION_ATTACH, room, session_attach, 1);
    /* A private read-only request must not appear as a room lock. */
    EXPECT(&v, SHARE_POLICY, room, share_policy, 0, N2T_RESIZE_POLICY_MIN);
    child_geometry(&v, id);
    SEND(&v, KEY_EVENT, id, key_event, 4, 0, N2T_KEY_ACTION_PRESS);
    error_reply(&v, N2T_OP_KEY_EVENT, -EACCES);
    quiet(&owner);
    disconnect_peer(&v);
    disconnect_peer(&owner);
}

static void test_cancelled_session(void)
{
    n2t_server_config cfg = defaults();
    cfg.max_sessions = 1;
    start(cfg);
    peer manager = inject(N2T_CONN_RAW);
    handshake_named(&manager, N2T_CLIENT_ROLE_SPECTATOR, false, N2T_MAX_PAYLOAD_LEN, 0,
                    (n2t_string)STR("n2t-manager"));
    peer viewer = raw(N2T_CLIENT_ROLE_VIEWER);
    uint32_t room = create_session(&manager);
    SEND(&viewer, SESSION_ATTACH, room, session_attach, 1);
    SEND(&manager, SESSION_DETACH, room, session_detach, 0);
    SEND(&viewer, SESSION_DETACH, room, session_detach, 0);
    uint32_t next = create_session(&manager);
    CHECK(next > room);

    peer plugin = raw(N2T_CLIENT_ROLE_PLUGIN);
    SEND(&plugin, SESSION_ATTACH, next, session_attach, 0);
    SEND(&manager, SESSION_DETACH, next, session_detach, 0);
    create_surface(&plugin, next, 2, 2);
    SEND(&plugin, SESSION_DETACH, next, session_detach, 0);
    SEND(&viewer, SESSION_CREATE, 0, session_create, 0, STR("fresh"));
    error_reply(&viewer, N2T_OP_SESSION_CREATE, -ENOSPC);
    disconnect_peer(&plugin);
    room = create_session(&manager);
    CHECK(room > next);

    SEND(&viewer, SESSION_ATTACH, room, session_attach, 1);
    SEND(&manager, SESSION_DETACH, room, session_detach, 0);
    SEND(&manager, SESSION_ATTACH, room, session_attach, 1);
    disconnect_peer(&manager);
    SEND(&viewer, SESSION_DETACH, room, session_detach, 0);
    SEND(&viewer, SESSION_ATTACH, room, session_attach, 1);
    ping(&viewer);
    disconnect_peer(&viewer);
    n2t_server_destroy(server);
}

static void test_sessions(void)
{
    n2t_server_config cfg = defaults();
    cfg.max_sessions = 1;
    start(cfg);
    peer p = inject(N2T_CONN_RAW);
    handshake_limit(&p, N2T_CLIENT_ROLE_VIEWER, false, 32);
    /* The create request fits, but the list entry would not. */
    SEND(&p, SESSION_CREATE, 0, session_create, 0, STR("12345678901234567"));
    error_reply(&p, N2T_OP_SESSION_CREATE, -ENOSPC);
    SEND(&p, SESSION_CREATE, 0, session_create, 0, STR("1234567890123456"));
    n2t_session_create reply;
    READ(&p, SESSION_CREATE, 0, session_create, reply);
    disconnect_peer(&p);
    p = raw(N2T_CLIENT_ROLE_VIEWER);
    SEND(&p, SESSION_CREATE, 0, session_create, 0, STR("another"));
    error_reply(&p, N2T_OP_SESSION_CREATE, -ENOSPC);
    SEND(&p, SESSION_LIST, 0, session_list, 0);
    CHECK(receive(&p, N2T_OP_SESSION_LIST_REPLY, 0) == 32);
    SEND(&p, SESSION_ATTACH, reply.session_id, session_attach, 0);
    ping(&p);
    disconnect_peer(&p);
    n2t_server_destroy(server);
}

static void check_replay_key(peer *v, peer *owner, uint32_t id, uint16_t key)
{
    SEND(v, KEY_EVENT, id, key_event, key, 0, N2T_KEY_ACTION_PRESS);
    struct pollfd fd = {n2t_transport_get_fd(owner->io), POLLIN, 0};
    CHECK(poll(&fd, 1, 0) == 1 && (fd.revents & POLLIN));
    EXPECT(owner, KEY_EVENT, id, key_event, key, 0, N2T_KEY_ACTION_PRESS);
}

static void test_blocked_compressed_replay(void)
{
    enum { W = 1024, H = 2048, ROW = W * 4, ROWS = 16 };
    peer owner = raw(N2T_CLIENT_ROLE_PLUGIN);
    uint32_t room = create_session(&owner);
    uint32_t id = create_surface(&owner, room, W, H);
    uint8_t zeros[ROW] = {0};
    uint8_t pixels[ROWS][ROW] = {0}, packed[1536];
    /* Each compressed row must be large enough for a batch to span pipe pages. */
    uint32_t sample = 1;
    for (size_t i = 0; i < ROW / 4; ++i) {
        sample = sample * 1664525u + 1013904223u;
        pixels[0][i] = sample >> 24;
    }
    int row_len = n2t_compress_zstd(packed, sizeof packed, pixels[0], ROW);
    CHECK(row_len >= ROW / 4);
    for (size_t i = 1; i < ROWS; ++i)
        memcpy(pixels[i], pixels[0], ROW);
    int len = n2t_compress_zstd(packed, sizeof packed, pixels, sizeof pixels);
    CHECK(len > 0);
    for (int y = 0; y < H; y += ROWS)
        SEND_FLAGS(&owner, RASTER_TILE, id, N2T_FLAG_COMPRESSED_ZSTD, raster_tile,
                   0, y, W, ROWS, N2T_PIXEL_FORMAT_RGBA8, ROW, {packed, len});
    SEND(&owner, FRAME_COMMIT, id, frame_commit, 1);
    peer viewers[2];
    size_t filler[COUNT(viewers)];
    for (size_t a = 0; a < COUNT(viewers); ++a) {
        peer *v = &viewers[a];
        *v = inject(N2T_CONN_RAW);
        handshake_caps(v, N2T_CLIENT_ROLE_VIEWER, false, 26 + ROW, N2T_CAP_REMOTE_REPLAY);

        /* Block the first write regardless of the host's pipe capacity. */
        size_t filled = 0;
        ssize_t n;
        while ((n = write(v->server_write_fd, zeros, sizeof zeros)) > 0)
            filled += n;
        CHECK(n == -1 && errno == EAGAIN && filled);
        SEND(v, SESSION_ATTACH, room, session_attach, 0);
        SEND(v, PING, 0, ping, 1);
        filler[a] = filled;
    }
    for (unsigned i = 0; i < 4; ++i)
        check_replay_key(&viewers[i % COUNT(viewers)], &owner, id, 4 + i);
    for (size_t a = 0; a < COUNT(viewers); ++a)
        SEND(&viewers[a], PING, 0, ping, 2);

    /* Drain only enough filler to make each pipe writable. */
    uint8_t drain[ROW];
    for (size_t a = 0; a < COUNT(viewers); ++a) {
        struct pollfd fd = {viewers[a].server_write_fd, POLLOUT, 0};
        CHECK(poll(&fd, 1, 0) == 0);
        do {
            size_t chunk = filler[a] < sizeof drain ? filler[a] : sizeof drain;
            CHECK(chunk);
            read_wire(&viewers[a], drain, chunk);
            filler[a] -= chunk;
        } while (poll(&fd, 1, 0) == 0);
        CHECK(fd.revents & POLLOUT);
    }
    step();
    for (size_t a = 0; a < COUNT(viewers); ++a) {
        int pending;
        CHECK(ioctl(n2t_transport_get_fd(viewers[a].io), FIONREAD, &pending) == 0);
        /* Even half a replay batch contains at least 128 compressed rows. */
        CHECK((size_t)pending > filler[a] && (size_t)pending - filler[a] < 128u * (size_t)row_len);
    }
    check_replay_key(&viewers[0], &owner, id, 9);
    for (size_t a = 0; a < COUNT(viewers); ++a)
        SEND(&viewers[a], PING, 0, ping, 3);

    for (size_t a = 0; a < COUNT(viewers); ++a) {
        peer *v = &viewers[a];
        size_t filled = filler[a];
        uint8_t row[ROW];
        while (filled) {
            size_t chunk = filled < sizeof row ? filled : sizeof row;
            read_wire(v, row, chunk);
            filled -= chunk;
        }
        EXPECT(v, SURFACE_CONFIGURE, id, surface_configure, W, H, 1);
        EXPECT(v, SURFACE_TITLE, id, surface_title, STR(""));
        bool replied = false;
        for (int y = 0; y < H; ++y) {
            n2t_header h = receive_packet(v);
            if (h.opcode == N2T_OP_PONG) {
                n2t_pong pong;
                CHECK(!replied && y && !h.target_id && !h.flags);
                CHECK(n2t_decode_pong(&pong, v->body, h.payload_len) == (int)h.payload_len);
                CHECK(pong.nonce == 1);
                /* Both blocked and partial writes must keep the replies adjacent. */
                EXPECT(v, PONG, 0, pong, 2);
                EXPECT(v, PONG, 0, pong, 3);
                replied = true;
                h = receive_packet(v);
            }
            n2t_raster_tile t;
            CHECK(h.opcode == N2T_OP_RASTER_TILE && h.target_id == id &&
                  h.flags == N2T_FLAG_COMPRESSED_ZSTD);
            CHECK(n2t_decode_raster_tile(&t, v->body, h.payload_len) == (int)h.payload_len);
            CHECK(!t.x && t.y == y && t.w == W && t.h == 1);
            CHECK(n2t_raster_decompress(h.flags, row, ROW, t.pixels.data, t.pixels.len) == ROW);
            CHECK(!memcmp(row, pixels[0], ROW));
        }
        CHECK(replied);
        EXPECT(v, FRAME_COMMIT, id, frame_commit, 1);
        disconnect_peer(v);
    }
    disconnect_peer(&owner);
}

static void test_composed_reconnect(void)
{
    enum { SIDE = 768, TILE = 256 };
    peer owner = raw(N2T_CLIENT_ROLE_PLUGIN);
    uint32_t room = create_session(&owner);
    uint32_t first = create_surface(&owner, room, 8, 8);
    uint32_t other = create_surface(&owner, room, 8, 8);
    peer v = raw(N2T_CLIENT_ROLE_VIEWER);
    SEND(&v, SESSION_ATTACH, room, session_attach, 0);
    child_geometry(&v, first);
    child_geometry(&v, other);
    disconnect_peer(&v);

    /* Embedding the old root promotes its parent above the older, unrelated tree. */
    uint32_t root = create_surface(&owner, room, SIDE, SIDE);
    uint32_t child = create_surface(&owner, room, 8, 8);
    uint32_t leaf = create_surface(&owner, room, 8, 8);
    SEND(&owner, COMPOSE_EMBED, root, compose_embed, first, 4, 2, 8, 8, 1);
    SEND(&owner, COMPOSE_EMBED, first, compose_embed, child, 0, 0, 8, 8, 1);
    SEND(&owner, COMPOSE_EMBED, child, compose_embed, leaf, 0, 0, 8, 8, 1);
    SEND(&owner, FRAME_COMMIT, first, frame_commit, 7);
    uint8_t zeros[TILE * 4] = {0};
    SEND(&owner, RASTER_TILE, root, raster_tile, 0, 0, 1, 1,
         N2T_PIXEL_FORMAT_RGBA8, 4, {zeros, 4});
    SEND(&owner, FRAME_COMMIT, root, frame_commit, 9);

    v = inject(N2T_CONN_RAW);
    handshake_limit(&v, N2T_CLIENT_ROLE_VIEWER, false, 26 + sizeof zeros);
    SEND(&v, SESSION_ATTACH, room, session_attach, 0);
    SEND(&v, SURFACE_ATTACH, first, surface_attach, 0);
    EXPECT(&v, SURFACE_CONFIGURE, root, surface_configure, SIDE, SIDE, 1);
    EXPECT(&v, SURFACE_TITLE, root, surface_title, STR(""));
    /* A viewer selecting first ignores child-to-leaf placements until it
     * sees first's configure, even when it also requests SURFACE_ATTACH. */
    bool embedded = false, repeated = false;
    for (unsigned i = 0; i < SIDE * SIDE / TILE; ++i) {
        n2t_header h = receive_packet(&v);
        if (h.opcode == N2T_OP_COMPOSE_EMBED && h.target_id == root) {
            n2t_compose_embed m;
            CHECK(!embedded && i && !h.flags);
            CHECK(n2t_decode_compose_embed(&m, v.body, h.payload_len) == (int)h.payload_len);
            CHECK(m.child_id == first && m.x == 4 && m.y == 2 && m.w == 8 && m.h == 8 && m.z == 1);
            EXPECT(&v, SURFACE_CONFIGURE, first, surface_configure, 8, 8, 1);
            EXPECT(&v, COMPOSE_EMBED, first, compose_embed, child, 0, 0, 8, 8, 1);
            EXPECT(&v, SURFACE_CONFIGURE, child, surface_configure, 8, 8, 1);
            EXPECT(&v, COMPOSE_EMBED, child, compose_embed, leaf, 0, 0, 8, 8, 1);
            EXPECT(&v, SURFACE_CONFIGURE, leaf, surface_configure, 8, 8, 1);
            EXPECT(&v, SURFACE_CONFIGURE, other, surface_configure, 8, 8, 1);
            embedded = true;
            h = receive_packet(&v);
        }
        /* The explicit attachment can arrive after more tiles are queued. */
        if (h.opcode == N2T_OP_COMPOSE_EMBED) {
            n2t_compose_embed m;
            CHECK(embedded && !repeated && h.target_id == first && !h.flags);
            CHECK(n2t_decode_compose_embed(&m, v.body, h.payload_len) == (int)h.payload_len);
            CHECK(m.child_id == child);
            EXPECT(&v, COMPOSE_EMBED, child, compose_embed, leaf, 0, 0, 8, 8, 1);
            repeated = true;
            h = receive_packet(&v);
        }
        n2t_raster_tile t;
        CHECK(h.opcode == N2T_OP_RASTER_TILE && h.target_id == root && !h.flags);
        CHECK(n2t_decode_raster_tile(&t, v.body, h.payload_len) == (int)h.payload_len);
        CHECK(t.x == (int)(i * TILE % SIDE) && t.y == (int)(i * TILE / SIDE));
        CHECK(t.w == TILE && t.h == 1 && t.pixels.len == sizeof zeros);
    }
    CHECK(embedded && repeated);
    EXPECT(&v, FRAME_COMMIT, root, frame_commit, 9);
    EXPECT(&v, SURFACE_TITLE, first, surface_title, STR(""));
    EXPECT(&v, FRAME_COMMIT, first, frame_commit, 7);
    EXPECT(&v, SURFACE_TITLE, child, surface_title, STR(""));
    EXPECT(&v, SURFACE_TITLE, leaf, surface_title, STR(""));
    EXPECT(&v, SURFACE_TITLE, other, surface_title, STR(""));
    quiet(&v);
    disconnect_peer(&v);
    disconnect_peer(&owner);
}

static void replay_resize(bool restore)
{
    enum { SIDE = 256 };
    peer owner = raw(N2T_CLIENT_ROLE_PLUGIN);
    uint32_t room = create_session(&owner);
    uint32_t id = create_surface(&owner, room, SIDE, SIDE);
    uint8_t color[] = {1, 2, 3, 4};
    SEND(&owner, RASTER_TILE, id, raster_tile, SIDE - 1, SIDE - 1, 1, 1,
         N2T_PIXEL_FORMAT_RGBA8, 4, {color, 4});
    SEND(&owner, FRAME_COMMIT, id, frame_commit, 1);
    peer v = inject(N2T_CONN_RAW);
    handshake_limit(&v, N2T_CLIENT_ROLE_VIEWER, false, 30);
    SEND(&v, SESSION_ATTACH, room, session_attach, 0);
    SEND(&v, PING, 0, ping, 123);
    peer other = inject(N2T_CONN_RAW);
    handshake_limit(&other, N2T_CLIENT_ROLE_SPECTATOR, false, 30);
    SEND(&other, SESSION_ATTACH, room, session_attach, 0);
    EXPECT(&other, SURFACE_CONFIGURE, id, surface_configure, SIDE, SIDE, 1);
    bool pong = false;
    /* Opposite corners keep the deferred damage large enough to block during resize. */
    uint8_t next[] = {5, 6, 7, 8};
    SEND(&owner, RASTER_TILE, id, raster_tile, 0, 0, 1, 1,
         N2T_PIXEL_FORMAT_RGBA8, 4, {next, 4});
    SEND(&owner, RASTER_TILE, id, raster_tile, SIDE - 1, SIDE - 1, 1, 1,
         N2T_PIXEL_FORMAT_RGBA8, 4, {next, 4});
    SEND(&owner, FRAME_COMMIT, id, frame_commit, 2);
    /* One reader drops its reference before the other reaches the changed pixel. */
    disconnect_peer(&other);
    for (unsigned seq = 1; seq <= 2; ++seq) {
        EXPECT(&v, SURFACE_CONFIGURE, id, surface_configure, SIDE, SIDE, 1);
        EXPECT(&v, SURFACE_TITLE, id, surface_title, STR(""));
        /* Retire the second image while the viewer still needs its original stride. */
        if (seq == 2) {
            /* A scale change alone leaves the old raster intact. */
            SEND(&owner, SURFACE_CONFIGURE, id, surface_configure, SIDE, SIDE, 2);
            SEND(&owner, SURFACE_CONFIGURE, id, surface_configure, SIDE, 4, 2);
            if (restore)
                SEND(&owner, SURFACE_CONFIGURE, id, surface_configure, SIDE, SIDE, 1);
            else
                SEND(&owner, SURFACE_CONFIGURE, id, surface_configure, 8, 4, 1);
            ping(&owner);
        }
        for (int i = 0; i < SIDE * SIDE; ++i) {
            n2t_raster_tile t;
            n2t_header h = receive_packet(&v);
            if (h.opcode == N2T_OP_PONG) {
                n2t_pong reply;
                CHECK(!pong && seq == 1 && i > 0 && !h.target_id && h.payload_len == 8);
                CHECK(n2t_decode_pong(&reply, v.body, 8) == 8);
                CHECK(!memcmp(&reply, &(n2t_pong){123}, sizeof reply));
                pong = true;
                h = receive_packet(&v);
            }
            CHECK(h.opcode == N2T_OP_RASTER_TILE && h.target_id == id && !h.flags);
            CHECK(h.payload_len == 30 && n2t_decode_raster_tile(&t, v.body, 30) == 30);
            CHECK(t.x == i % SIDE && t.y == i / SIDE && t.w == 1 && t.h == 1);
            CHECK(t.stride == 4 && t.pixels.len == 4);
            if (i == SIDE * SIDE - 1)
                CHECK(!memcmp(t.pixels.data, seq == 1 ? color : next, 4));
        }
        CHECK(pong);
        EXPECT(&v, FRAME_COMMIT, id, frame_commit, seq);
        if (seq == 2) {
            if (restore) {
                /* The viewer clears pixels only on a dimension change. */
                EXPECT(&v, SURFACE_CONFIGURE, id, surface_configure, SIDE, 4, 2);
                EXPECT(&v, SURFACE_CONFIGURE, id, surface_configure, SIDE, SIDE, 1);
            } else {
                EXPECT(&v, SURFACE_CONFIGURE, id, surface_configure, 8, 4, 1);
            }
        }
        quiet(&v);
        SEND(&v, FRAME_ACK, id, frame_ack, seq, 2);
    }
    ping(&v);
    SEND(&owner, FRAME_COMMIT, id, frame_commit, 3);
    EXPECT(&v, FRAME_COMMIT, id, frame_commit, 3);
    disconnect_peer(&v);
    disconnect_peer(&owner);
}

static void test_replay(void)
{
    replay_resize(false);
}

static void test_replay_restore(void)
{
    replay_resize(true);
}

static void test_oversized_resize(void)
{
    peer owner = raw(N2T_CLIENT_ROLE_PLUGIN), v = raw(N2T_CLIENT_ROLE_VIEWER);
    uint32_t room = create_session(&owner);
    uint32_t id = create_surface(&owner, room, 8, 8);
    SEND(&v, SESSION_ATTACH, room, session_attach, 0);
    child_geometry(&v, id);
    SEND(&v, RESIZE_EVENT, id, resize_event, 16385, 1, 1);
    error_reply(&v, N2T_OP_RESIZE_EVENT, -EINVAL);
    quiet(&owner);
    disconnect_peer(&v);
    disconnect_peer(&owner);
}

static void test_ack(void)
{
    peer owner = raw(N2T_CLIENT_ROLE_PLUGIN), v = raw(N2T_CLIENT_ROLE_VIEWER);
    uint32_t room = create_session(&owner);
    uint32_t id = create_surface(&owner, room, 8, 8);
    SEND(&v, SESSION_ATTACH, room, session_attach, 0);
    child_geometry(&v, id);
    SEND(&owner, FRAME_COMMIT, id, frame_commit, 1);
    EXPECT(&v, FRAME_COMMIT, id, frame_commit, 1);
    SEND(&v, FRAME_ACK, id, frame_ack, 1, 2);
    for (unsigned seq = 2; seq <= 4; ++seq)
        SEND(&owner, FRAME_COMMIT, id, frame_commit, seq);
    EXPECT(&v, FRAME_COMMIT, id, frame_commit, 2);
    EXPECT(&v, FRAME_COMMIT, id, frame_commit, 3);
    quiet(&v);
    SEND(&v, FRAME_ACK, id, frame_ack, 3, 1);
    child_geometry(&v, id);
    EXPECT(&v, FRAME_COMMIT, id, frame_commit, 4);
    SEND(&v, FRAME_ACK, id, frame_ack, 5, 1);
    error_reply(&v, N2T_OP_FRAME_ACK, -EPROTO);
    disconnect_peer(&v);
    disconnect_peer(&owner);
}

static peer upgrade_ws(void)
{
    peer p = inject(N2T_CONN_WS);
    char request[512], key[25], reply[512];
    uint8_t nonce[16];
    randombytes_buf(nonce, sizeof nonce);
    size_t n, used;
    CHECK(!n2t_ws_build_client_request("localhost", "/", nonce, key, request, sizeof request, &n));
    write_wire(&p, request, n - 1);
    quiet(&p);
    write_wire(&p, request + n - 1, 1);
    n = 0;
    do {
        CHECK(n < sizeof reply);
        read_wire(&p, reply + n++, 1);
    } while (n < 4 || memcmp(reply + n - 4, "\r\n\r\n", 4));
    CHECK(!n2t_ws_verify_server_accept(reply, n, key, &used) && used == n);
    return p;
}

static void test_ws(void)
{
    peer p = upgrade_ws();
    handshake(&p, N2T_CLIENT_ROLE_PLUGIN, false);
    uint8_t packet[N2T_HEADER_SIZE + 8], wire[64];
    uint8_t mask[4];
    size_t n;
    n2t_header h = {8, N2T_OP_PING, 0, 0};
    CHECK(n2t_encode_header(packet, sizeof packet, &h) == N2T_HEADER_SIZE);
    CHECK(n2t_encode_ping(packet + N2T_HEADER_SIZE, 8, &(n2t_ping){42}) == 8);
    size_t offsets[] = {0, 5, N2T_HEADER_SIZE + 2, sizeof packet};
    for (size_t i = 0; i < 3; ++i) {
        n2t_ws_frame f = {i == 2, i ? N2T_WS_CONTINUATION : N2T_WS_BINARY,
                          packet + offsets[i], offsets[i + 1] - offsets[i]};
        randombytes_buf(mask, sizeof mask);
        CHECK(!n2t_ws_encode_frame(true, mask, &f, wire, sizeof wire, &n));
        write_wire(&p, wire, n);
        if (!f.fin)
            quiet(&p);
    }
    EXPECT(&p, PONG, 0, pong, 42);
    uint32_t id = create_surface(&p, create_session(&p), WIDTH, HEIGHT);
    SEND_FLAGS(&p, SHM_ATTACH, id, N2T_FLAG_HAS_FD, shm_attach, 17, 0, sizeof pixels,
               WIDTH, HEIGHT, STRIDE, N2T_PIXEL_FORMAT_RGBA8);
    error_reply(&p, N2T_OP_SHM_ATTACH, -EPROTO);
    disconnect_peer(&p);
}

static void test_ws_fragment_limit(void)
{
    peer p = upgrade_ws();
    handshake_limit(&p, N2T_CLIENT_ROLE_PLUGIN, false, 32);
    const uint8_t first_fragment[] = {N2T_WS_BINARY, 0x85, 0, 0, 0, 0, 8, 0, 0, 0, N2T_OP_PING};
    write_wire(&p, first_fragment, sizeof first_fragment);
    /* Only 39 bytes remain in the message budget. Supply just the next header. */
    const uint8_t oversized[] = {0x80 | N2T_WS_CONTINUATION, 0x80 | 40, 0, 0, 0, 0};
    write_wire(&p, oversized, sizeof oversized);
    error_reply(&p, 0, -EMSGSIZE);
    disconnect_peer(&p);
}

static bool listener_denied(const char *name, int rc)
{
    const char *allow = getenv("N2T_ALLOW_SANDBOX_SKIP");
    if (rc != -EPERM && rc != -EACCES)
        return false;
    fprintf(stderr, "%s listener: %s\n", name, strerror(-rc));
    CHECK(allow && !strcmp(allow, "1"));
    fprintf(stderr, "SKIP %s listener (N2T_ALLOW_SANDBOX_SKIP=1)\n", name);
    return true;
}

#ifdef __linux__
enum peer_fault { PEER_OK, WRONG_UID, CRED_ERROR, SHORT_CRED };
static enum peer_fault peer_fault;

int __real_clock_gettime(clockid_t, struct timespec *);

/* Only the video replay driver advances time. Helper processes and poll stay real. */
int __wrap_clock_gettime(clockid_t clock, struct timespec *ts)
{
    if (clock == CLOCK_MONOTONIC && video_ms) {
        *ts = (struct timespec){video_ms / 1000, (video_ms % 1000) * 1000000};
        return 0;
    }
    return __real_clock_gettime(clock, ts);
}

int __real_getsockopt(int, int, int, void *, socklen_t *);

int __wrap_getsockopt(int fd, int level, int opt, void *value, socklen_t *len)
{
    int rc = __real_getsockopt(fd, level, opt, value, len);
    if (level != SOL_SOCKET || opt != SO_PEERCRED)
        return rc;
    struct ucred *cred = value;
    CHECK(rc == 0 && *len == sizeof *cred && cred->uid == geteuid());
    if (peer_fault == WRONG_UID)
        cred->uid ^= 1;
    else if (peer_fault == SHORT_CRED)
        --*len;
    else if (peer_fault == CRED_ERROR) {
        /* Leave a matching UID in the buffer to test the return code alone. */
        errno = EIO;
        return -1;
    }
    return rc;
}

static void check_embedded_replay(bool admitted, enum peer_fault fault, uint64_t extra)
{
    n2t_transport *t;
    peer v = {0};
    CHECK(!n2t_transport_socketpair(&t, &v.io));
    uint64_t caps = N2T_CAP_SHM | N2T_CAP_SHM_REPLAY;
    if (admitted) {
        n2t_grant grant = {.view_id = 42, .role = N2T_CLIENT_ROLE_SPECTATOR, .caps = caps};
        CHECK(!n2t_server_admit(server, t, &grant));
    } else {
        CHECK(!n2t_server_add_viewer(server, t, 42));
    }
    peer_fault = fault;
    SEND(&v, HELLO, 0, hello, N2T_MAGIC_U32, N2T_VERSION_MAJOR, N2T_VERSION_MINOR,
         caps | extra, N2T_CLIENT_ROLE_SPECTATOR, STR("embedded"));
    n2t_hello_ack ack;
    READ(&v, HELLO_ACK, 0, hello_ack, ack);
    peer_fault = PEER_OK;
    CHECK(!!(ack.caps & N2T_CAP_SHM_REPLAY) == (snapshots && fault == PEER_OK && !extra));
    disconnect_peer(&v);
}

static void check_peer_rejected(enum peer_fault fault)
{
    n2t_transport *io = n2t_transport_unix_connect(path);
    CHECK(io);
    peer_fault = fault;
    step();
    peer_fault = PEER_OK;
    uint8_t byte;
    CHECK(n2t_transport_read(io, &byte, 1) == 0);
    n2t_transport_destroy(io);
}
#endif

static void check_unix_shm(n2t_transport *io);

static void test_unix(void)
{
#ifdef __linux__
    start(defaults());
    int pair[2];
    CHECK(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
    CHECK(!setsockopt(pair[0], SOL_SOCKET, SO_PASSCRED, &(int){1}, sizeof(int)));
    n2t_transport *local = n2t_transport_unix_from_fd(pair[0]);
    CHECK(!n2t_server_add_client(server, local, N2T_CONN_RAW));
    check_unix_shm(n2t_transport_unix_from_fd(pair[1]));

    /* Outside a descriptor transfer the server must reject and close received rights. */
    peer unexpected = {0};
    int ends[2];
    CHECK(!n2t_transport_socketpair(&local, &unexpected.io));
    CHECK(!n2t_server_add_client(server, local, N2T_CONN_RAW));
    CHECK(!pipe(ends));
    CHECK(n2t_transport_send_fd(unexpected.io, ends[1]) == 1 && !close(ends[1]));
    error_reply(&unexpected, 0, -EPROTO);
    struct pollfd reader = {.fd = ends[0]};
    CHECK(poll(&reader, 1, 0) == 1 && (reader.revents & POLLHUP));
    CHECK(!close(ends[0]));
    disconnect_peer(&unexpected);
    n2t_server_destroy(server);
#endif
    start(defaults());
    char lock[sizeof path + 5];
    snprintf(lock, sizeof lock, "%s.lock", path);
    int held = open(lock, O_CREAT | O_EXCL | O_RDWR, 0600);
    CHECK(held >= 0 && !flock(held, LOCK_EX | LOCK_NB));
    CHECK(n2t_server_listen_unix(server, path) == -EADDRINUSE);
    CHECK(!access(lock, F_OK) && !close(held) && !unlink(lock));
    puts("PASS Unix lock contention");

    int rc = n2t_transport_unix_listen(path, 1);
    if (listener_denied("Unix", rc)) {
        n2t_server_destroy(server);
        return;
    }
    CHECK(rc >= 0);
    CHECK(n2t_server_listen_unix(server, path) == -EADDRINUSE);
    CHECK(!close(rc)); /* Leave a stale socket behind. */
    CHECK(!n2t_server_listen_unix(server, path));
    CHECK(!access(lock, F_OK));
    n2t_server_config cfg = defaults();
    n2t_server *other = n2t_server_create(&cfg);
    n2t_server_config_free(&cfg);
    CHECK(other && n2t_server_listen_unix(other, path) == -EADDRINUSE);
    n2t_server_destroy(other);
    CHECK(!access(lock, F_OK));
#ifdef __linux__
    check_embedded_replay(false, WRONG_UID, 0);
    check_embedded_replay(true, CRED_ERROR, 0);
    check_embedded_replay(true, PEER_OK, 0);
    check_embedded_replay(false, PEER_OK, N2T_CAP_REMOTE_REPLAY);
    check_peer_rejected(WRONG_UID);
    check_peer_rejected(CRED_ERROR);
    check_peer_rejected(SHORT_CRED);
    puts("PASS Unix peer rejection before handshake (UID, lookup error, short credentials)");
#endif
    check_unix_shm(n2t_transport_unix_connect(path));
    n2t_server_destroy(server);
    CHECK(access(path, F_OK) == -1 && errno == ENOENT);
    CHECK(access(lock, F_OK) == -1 && errno == ENOENT);
    puts("PASS Unix listener and SCM_RIGHTS SHM");
}

static void check_unix_shm(n2t_transport *io)
{
    peer p = {.io = io};
    CHECK(p.io);
    handshake(&p, N2T_CLIENT_ROLE_PLUGIN, true);
    puts("PASS same-UID Unix handshake");
    uint32_t room = create_session(&p);
    uint32_t id = create_surface(&p, room, WIDTH, HEIGHT);
    peer v = raw(N2T_CLIENT_ROLE_VIEWER);
    SEND(&v, SESSION_ATTACH, room, session_attach, 0);
    EXPECT(&v, SURFACE_CONFIGURE, id, surface_configure, WIDTH, HEIGHT, 1);
    EXPECT(&v, SURFACE_TITLE, id, surface_title, STR(""));

    int fd = n2t_tmpfd("n2t-test");
    CHECK(fd >= 0);
    for (size_t i = 0; i < sizeof pixels; ++i)
        pixels[i] = (uint8_t)(i * 13 + 7);
    CHECK(write(fd, pixels, sizeof pixels) == (ssize_t)sizeof pixels);
    SEND_FLAGS(&p, SHM_ATTACH, id, N2T_FLAG_HAS_FD, shm_attach, 17, 0, sizeof pixels,
               WIDTH, HEIGHT, STRIDE, N2T_PIXEL_FORMAT_RGBA8);
    CHECK(n2t_transport_send_fd(p.io, fd) == 1);
    CHECK(close(fd) == 0);
    SEND(&p, SHM_DAMAGE, id, shm_damage, 17, 0, 0, WIDTH, HEIGHT, 1);
    ping(&p); /* No release until commit, even after the sender closes its fd. */
    quiet(&v);
    SEND(&p, FRAME_COMMIT, id, frame_commit, 1);
    EXPECT(&p, SHM_RELEASE, id, shm_release, 17);
    expect_pixels(&v, id);
    EXPECT(&v, FRAME_COMMIT, id, frame_commit, 1);
    quiet(&p);
    disconnect_peer(&v);
    disconnect_peer(&p);
}

/* There is no listener fd accessor. Ask the kernel for an ephemeral port,
 * retrying if another listener claims it between close and bind. */
static n2t_transport *tcp_connection(void)
{
    const char *host = "127.0.0.1";
    for (int attempt = 0; attempt < 8; ++attempt) {
        int fd = n2t_transport_tcp_listen(host, 0, 1);
        if (listener_denied("TCP", fd))
            return NULL;
        CHECK(fd >= 0);
        struct sockaddr_in addr;
        socklen_t len = sizeof addr;
        CHECK(!getsockname(fd, (struct sockaddr *)&addr, &len));
        uint16_t port = ntohs(addr.sin_port);
        CHECK(port && !close(fd));
        int rc = n2t_server_listen_tcp(server, host, port);
        if (listener_denied("TCP", rc))
            return NULL;
        if (rc == -EADDRINUSE)
            continue;
        CHECK(!rc);
        n2t_transport *t = n2t_transport_tcp_connect(host, port);
        CHECK(t);
        struct pollfd ready = {.fd = n2t_transport_get_write_fd(t), .events = POLLOUT};
        CHECK(poll(&ready, 1, 2000) == 1 && !n2t_transport_finish_connect(t));
        return t;
    }
    CHECK(0 && "no available loopback port");
    return NULL;
}

static void test_tcp(void)
{
    start(defaults());
    peer p = {.io = tcp_connection()};
    if (p.io) {
        handshake(&p, N2T_CLIENT_ROLE_VIEWER, false);
        disconnect_peer(&p);
        puts("PASS TCP listener");
    }
    n2t_server_destroy(server);
}

static void encrypted_handshake(peer *p, const uint8_t pin[32], const uint8_t psk[32])
{
    n2t_keypair client;
    CHECK(!n2t_crypto_keypair(&client));
    CHECK(!n2t_crypto_handshake_init(&p->crypto, N2T_CRYPTO_CLIENT, &client, pin, psk));
    uint8_t hello[N2T_CRYPTO_HELLO_SIZE];
    CHECK(!n2t_crypto_client_hello(&p->crypto, hello));
    write_wire(p, hello, sizeof hello);
    read_wire(p, hello, sizeof hello);
    CHECK(!n2t_crypto_client_finish(&p->crypto, hello, sizeof hello));
}

static void encrypted_exchange(peer *p, const uint8_t pin[32], const uint8_t psk[32])
{
    encrypted_handshake(p, pin, psk);
    handshake(p, N2T_CLIENT_ROLE_PLUGIN, false);
    ping(p);
    disconnect_peer(p);
}

/* Count only raster records. Control frames still travel separately. */
static size_t encrypted_pixels(peer *v, uint32_t id, int width, int height, bool sparse,
                               const uint8_t color[4])
{
    int count = sparse ? 2 : width * height;
    n2t_frame_reader reader;
    CHECK(!n2t_frame_reader_init(&reader, N2T_CRYPTO_MAX_CHUNK + 42));
    size_t records = 0, bytes = 0;
    for (int i = 0; i < count;) {
        uint8_t plain[N2T_CRYPTO_MAX_CHUNK], wire[sizeof plain + N2T_CRYPTO_OVERHEAD];
        read_wire(v, wire, 4);
        uint32_t n = wire[0] | wire[1] << 8 | wire[2] << 16 | (uint32_t)wire[3] << 24;
        CHECK(n <= sizeof wire - 4);
        read_wire(v, wire + 4, n);
        size_t size;
        CHECK(!n2t_crypto_open(&v->crypto, wire, n + 4, plain, sizeof plain, &size));
        ++records;
        bytes += n + 4;
        CHECK(!n2t_frame_reader_feed(&reader, plain, size));
        n2t_header h;
        const uint8_t *payload;
        size_t len;
        while (n2t_frame_reader_pop(&reader, &h, &payload, &len) == 1) {
            n2t_raster_tile t;
            CHECK(h.opcode == N2T_OP_RASTER_TILE && h.target_id == id && !h.flags);
            CHECK(len == 30 && n2t_decode_raster_tile(&t, payload, len) == 30);
            int pixel = sparse && i ? width * height - 1 : i;
            CHECK(t.x == pixel % width && t.y == pixel / width && t.w == 1 && t.h == 1);
            CHECK(t.stride == 4 && t.pixels.len == 4);
            CHECK(!memcmp(t.pixels.data, sparse || i == count - 1 ? color : (uint8_t[4]){0}, 4));
            ++i;
        }
    }
    CHECK(!reader.buf.len);
    n2t_frame_reader_free(&reader);
    CHECK(bytes == (size_t)count * 42 + records * N2T_CRYPTO_OVERHEAD);
    printf("Encrypted raster tiles=%d records=%zu bytes=%zu\n", count, records, bytes);
    return records;
}

static void test_encrypted_replay(const uint8_t pin[32], const uint8_t psk[32])
{
    enum { SIDE = 256 };
    peer owner = raw(N2T_CLIENT_ROLE_PLUGIN), v = inject(N2T_CONN_CRYPTO);
    SEND(&owner, SESSION_CREATE, 0, session_create, 0, STR("encrypted-replay"));
    n2t_session_create reply;
    READ(&owner, SESSION_CREATE, 0, session_create, reply);
    uint32_t room = reply.session_id;
    uint32_t id = create_surface(&owner, room, SIDE, SIDE);
    uint8_t color[] = {7, 6, 5, 4};
    SEND(&owner, RASTER_TILE, id, raster_tile, SIDE - 1, SIDE - 1, 1, 1,
         N2T_PIXEL_FORMAT_RGBA8, 4, {color, 4});
    SEND(&owner, FRAME_COMMIT, id, frame_commit, 1);
    encrypted_handshake(&v, pin, psk);
    handshake_limit(&v, N2T_CLIENT_ROLE_VIEWER, false, 30);
    SEND(&v, SESSION_ATTACH, room, session_attach, 0);
    EXPECT(&v, SURFACE_CONFIGURE, id, surface_configure, SIDE, SIDE, 1);
    EXPECT(&v, SURFACE_TITLE, id, surface_title, STR(""));
    /* Stop draining the snapshot. Input in the opposite direction must
     * still reach the plugin in the turn that reads each key. */
    for (unsigned i = 0; i < 128; ++i) {
        SEND(&v, KEY_EVENT, id, key_event, 4 + i, 0, N2T_KEY_ACTION_PRESS);
        struct pollfd fd = {n2t_transport_get_fd(owner.io), POLLIN, 0};
        CHECK(poll(&fd, 1, 0) == 1 && (fd.revents & POLLIN));
        EXPECT(&owner, KEY_EVENT, id, key_event, 4 + i, 0, N2T_KEY_ACTION_PRESS);
    }
    SEND(&owner, SURFACE_CONFIGURE, id, surface_configure, 8, 4, 1);
    ping(&owner);

    size_t records = encrypted_pixels(&v, id, SIDE, SIDE, false, color);
    EXPECT(&v, FRAME_COMMIT, id, frame_commit, 1);
    EXPECT(&v, SURFACE_CONFIGURE, id, surface_configure, 8, 4, 1);
    ping(&v);
    disconnect_peer(&v);

    /* A default-limit viewer can batch sparse damage from separate regions. */
    SEND(&owner, RASTER_TILE, id, raster_tile, 1, 0, 1, 1,
         N2T_PIXEL_FORMAT_RGBA8, 4, {color, 4});
    SEND(&owner, FRAME_COMMIT, id, frame_commit, 2);
    v = inject(N2T_CONN_CRYPTO);
    encrypted_handshake(&v, pin, psk);
    handshake(&v, N2T_CLIENT_ROLE_VIEWER, false);
    SEND(&v, SESSION_ATTACH, room, session_attach, 0);
    EXPECT(&v, SURFACE_CONFIGURE, id, surface_configure, 8, 4, 1);
    EXPECT(&v, SURFACE_TITLE, id, surface_title, STR(""));
    CHECK(receive(&v, N2T_OP_RASTER_TILE, id) == 26 + 8 * 4 * 4);
    EXPECT(&v, FRAME_COMMIT, id, frame_commit, 2);
    SEND(&v, FRAME_ACK, id, frame_ack, 2, 1);
    ping(&v);
    SEND(&owner, RASTER_TILE, id, raster_tile, 0, 0, 1, 1,
         N2T_PIXEL_FORMAT_RGBA8, 4, {color, 4});
    SEND(&owner, RASTER_TILE, id, raster_tile, 7, 3, 1, 1,
         N2T_PIXEL_FORMAT_RGBA8, 4, {color, 4});
    SEND(&owner, FRAME_COMMIT, id, frame_commit, 3);
    size_t sparse = encrypted_pixels(&v, id, 8, 4, true, color);
    EXPECT(&v, FRAME_COMMIT, id, frame_commit, 3);
    /* Smaller pipes can force a partial record at each write. */
    CHECK(records < SIDE * SIDE / 32 && sparse == 1);
    disconnect_peer(&v);

    /* A compressed tile and a short raw tail share one record. Appending
     * the tail grows the writer while the first frame is still queued. */
    SEND(&owner, SURFACE_CONFIGURE, id, surface_configure, 32, 40, 1);
    SEND(&owner, RASTER_TILE, id, raster_tile, 0, 0, 1, 1,
         N2T_PIXEL_FORMAT_RGBA8, 4, {color, 4});
    SEND(&owner, RASTER_TILE, id, raster_tile, 31, 39, 1, 1,
         N2T_PIXEL_FORMAT_RGBA8, 4, {color, 4});
    SEND(&owner, FRAME_COMMIT, id, frame_commit, 4);
    ping(&owner);
    v = inject(N2T_CONN_CRYPTO);
    encrypted_handshake(&v, pin, psk);
    handshake_caps(&v, N2T_CLIENT_ROLE_VIEWER, false, 26 + 4096, N2T_CAP_REMOTE_REPLAY);
    SEND(&v, SESSION_ATTACH, room, session_attach, 0);
    EXPECT(&v, SURFACE_CONFIGURE, id, surface_configure, 32, 40, 1);
    EXPECT(&v, SURFACE_TITLE, id, surface_title, STR(""));
    size_t prior = v.records;
    n2t_header h = receive_packet(&v);
    CHECK(h.opcode == N2T_OP_RASTER_TILE && h.target_id == id && h.flags == N2T_FLAG_COMPRESSED_ZSTD);
    n2t_raster_tile t;
    CHECK(n2t_decode_raster_tile(&t, v.body, h.payload_len) == (int)h.payload_len);
    CHECK(!t.x && !t.y && t.w == 32 && t.h == 32 && t.stride == 128 &&
          t.format == N2T_PIXEL_FORMAT_RGBA8);
    uint8_t decoded[4096], expected[4096] = {0}, tail[1024] = {0};
    memcpy(expected, color, 4);
    memcpy(tail + sizeof tail - 4, color, 4);
    CHECK(n2t_raster_decompress(h.flags, decoded, sizeof decoded, t.pixels.data, t.pixels.len) == 4096);
    CHECK(!memcmp(decoded, expected, sizeof expected));
    EXPECT(&v, RASTER_TILE, id, raster_tile, 0, 32, 32, 8,
           N2T_PIXEL_FORMAT_RGBA8, 128, {tail, sizeof tail});
    CHECK(v.records == prior + 1 && !v.remaining);
    EXPECT(&v, FRAME_COMMIT, id, frame_commit, 4);
    disconnect_peer(&v);
    disconnect_peer(&owner);
}

static void test_empty_first_record(const uint8_t pin[32], const uint8_t psk[32])
{
    peer p = inject(N2T_CONN_CRYPTO);
    encrypted_handshake(&p, pin, psk);
    /* A valid empty first record arrives before any plaintext storage exists. */
    uint8_t empty[N2T_CRYPTO_OVERHEAD];
    size_t written;
    CHECK(!n2t_crypto_seal(&p.crypto, NULL, 0, empty, sizeof empty, &written));
    write_wire(&p, empty, written);
    quiet(&p);
    handshake(&p, N2T_CLIENT_ROLE_PLUGIN, false);
    ping(&p);
    disconnect_peer(&p);
}

/* Three text frames arrive together. Only two fit the input record limit. */
static void encrypted_text_burst(peer *viewer, peer *owner, uint32_t id)
{
    char text[1500];
    enum { PAYLOAD = 4 + sizeof text, FRAME = N2T_HEADER_SIZE + PAYLOAD };
    uint8_t plain[3 * FRAME], wire[sizeof plain + N2T_CRYPTO_OVERHEAD];
    n2t_header h = {PAYLOAD, N2T_OP_TEXT_INPUT, 0, id};
    for (int i = 0; i < 3; ++i) {
        uint8_t *frame = plain + i * FRAME;
        memset(text, 'a' + i, sizeof text);
        CHECK(n2t_encode_header(frame, FRAME, &h) == N2T_HEADER_SIZE);
        n2t_text_input m = {{text, sizeof text}};
        CHECK(n2t_encode_text_input(frame + N2T_HEADER_SIZE, PAYLOAD, &m) == PAYLOAD);
    }
    size_t written, before = owner->records;
    CHECK(!n2t_crypto_seal(&viewer->crypto, plain, sizeof plain, wire, sizeof wire, &written));
    write_wire(viewer, wire, written);
    for (int i = 0; i < 3; ++i) {
        memset(text, 'a' + i, sizeof text);
        EXPECT(owner, TEXT_INPUT, id, text_input, {text, sizeof text});
        CHECK(owner->records == before + 1 + i / 2);
    }
}

/* Both viewers are readable at the same poll. The newest viewer is visited
 * first. Its burst must yield to the other key and resume without new input. */
static void input_burst(n2t_client_transport_kind kind, const uint8_t *pin, const uint8_t *psk)
{
    peer owner = inject(kind == N2T_CONN_CRYPTO ? N2T_CONN_CRYPTO : N2T_CONN_RAW);
    if (kind == N2T_CONN_CRYPTO)
        encrypted_handshake(&owner, pin, psk);
    handshake_caps(&owner, N2T_CLIENT_ROLE_PLUGIN, false, N2T_MAX_PAYLOAD_LEN,
                   N2T_CAP_POINTER_SOURCE);
    uint32_t room = create_session(&owner);
    uint32_t id = create_surface(&owner, room, WIDTH, HEIGHT);
    peer single = raw(N2T_CLIENT_ROLE_VIEWER);
    peer burst = kind == N2T_CONN_WS ? upgrade_ws() : inject(kind);
    if (kind == N2T_CONN_CRYPTO)
        encrypted_handshake(&burst, pin, psk);
    handshake(&burst, N2T_CLIENT_ROLE_VIEWER, false);
    peer *viewers[] = {&single, &burst};
    for (size_t i = 0; i < COUNT(viewers); ++i) {
        peer *v = viewers[i];
        SEND(v, SESSION_ATTACH, room, session_attach, 0);
        EXPECT(v, SURFACE_CONFIGURE, id, surface_configure, WIDTH, HEIGHT, 1);
        EXPECT(v, SURFACE_TITLE, id, surface_title, STR(""));
    }

    enum { EVENTS = 97, SIZE = N2T_HEADER_SIZE + 7 };
    uint8_t packets[EVENTS][SIZE], wire[4096];
    size_t total = 0;
    for (unsigned i = 0; i < EVENTS; ++i) {
        n2t_header h = {7, N2T_OP_KEY_EVENT, 0, id};
        CHECK(n2t_encode_header(packets[i], SIZE, &h) == N2T_HEADER_SIZE);
        n2t_key_event key = {4 + i, 0, N2T_KEY_ACTION_PRESS};
        CHECK(n2t_encode_key_event(packets[i] + N2T_HEADER_SIZE, 7, &key) == 7);
        if (kind == N2T_CONN_WS)
            total += ws_packet(wire + total, sizeof wire - total, packets[i], SIZE);
    }
    if (kind == N2T_CONN_CRYPTO) {
        /* Yield first with another record buffered, then with only plaintext.
         * The header straddling the records must survive both decoders. */
        const uint8_t *bytes = (const uint8_t *)packets;
        size_t split = 37 * SIZE + 5, n;
        CHECK(!n2t_crypto_seal(&burst.crypto, bytes, split, wire, sizeof wire, &total));
        CHECK(!n2t_crypto_seal(&burst.crypto, bytes + split, sizeof packets - split,
                               wire + total, sizeof wire - total, &n));
        total += n;
    } else if (kind == N2T_CONN_RAW) {
        memcpy(wire, packets, sizeof packets);
        total = sizeof packets;
    }
    owner.records = owner.wire_bytes = 0;
    CHECK(n2t_transport_write(burst.io, wire, total) == (ssize_t)total);
    SEND(&single, KEY_EVENT, id, key_event, 44, N2T_MODIFIER_CTRL, N2T_KEY_ACTION_PRESS);
    unsigned seen = 0, ahead = EVENTS + 1;
    for (unsigned i = 0; i <= EVENTS; ++i) {
        n2t_key_event key;
        READ(&owner, KEY_EVENT, id, key_event, key);
        CHECK(key.action == N2T_KEY_ACTION_PRESS);
        if (key.modifiers) {
            CHECK(key.modifiers == N2T_MODIFIER_CTRL && key.hid_usage == 44);
            ahead = seen;
        } else {
            CHECK(key.hid_usage == 4 + seen);
            ++seen;
        }
    }
    CHECK(seen == EVENTS && ahead <= 32);
    if (kind == N2T_CONN_CRYPTO) {
        printf("Encrypted keys=%u records=%zu bytes=%zu\n", EVENTS + 1, owner.records,
               owner.wire_bytes);
        CHECK(owner.wire_bytes == (EVENTS + 1) * SIZE + owner.records * N2T_CRYPTO_OVERHEAD);
        size_t records = owner.records, bytes = owner.wire_bytes;
        SEND(&burst, POINTER_EVENT, id, pointer_event, 1, 2, 0, N2T_POINTER_ACTION_MOVE, 0);
        /* SEND drove one turn. No timer or extra server step is needed. */
        struct pollfd fd = {n2t_transport_get_fd(owner.io), POLLIN, 0};
        CHECK(poll(&fd, 1, 0) == 1 && (fd.revents & POLLIN));
        expect_pointer_source(&owner, &burst, id,
                              (n2t_pointer_event){1, 2, 0, N2T_POINTER_ACTION_MOVE, 0});
        printf("Encrypted pointer records=%zu bytes=%zu\n", owner.records - records,
               owner.wire_bytes - bytes);
        CHECK(records == 4 && owner.records == records + 1);
        encrypted_text_burst(&burst, &owner, id);
    }
    ping(&burst);
    quiet(&owner);
    disconnect_peer(&burst);
    disconnect_peer(&single);
    disconnect_peer(&owner);
}

/* Queue the producer last so the server handles its entire readable
 * burst ahead of a waiting key unless it yields on decoded work. */
static void raster_burst(n2t_client_transport_kind kind, const uint8_t *pin, const uint8_t *psk)
{
    enum { W = 1024, ROWS = 256, BANDS = 8, BYTES = W * ROWS * 4 };
    peer v = inject(N2T_CONN_RAW);
    handshake_caps(&v, N2T_CLIENT_ROLE_VIEWER, false, 26 + BYTES / 2, N2T_CAP_REMOTE_REPLAY);
    peer owner = kind == N2T_CONN_WS ? upgrade_ws() : inject(kind);
    if (kind == N2T_CONN_CRYPTO)
        encrypted_handshake(&owner, pin, psk);
    handshake(&owner, N2T_CLIENT_ROLE_PLUGIN, false);
    SEND(&owner, SESSION_CREATE, 0, session_create, 0, STR("bands"));
    n2t_session_create reply;
    READ(&owner, SESSION_CREATE, 0, session_create, reply);
    uint32_t room = reply.session_id;
    uint32_t id = create_surface(&owner, room, W, ROWS * BANDS);
    SEND(&v, SESSION_ATTACH, room, session_attach, 0);
    EXPECT(&v, SURFACE_CONFIGURE, id, surface_configure, W, ROWS * BANDS, 1);
    EXPECT(&v, SURFACE_TITLE, id, surface_title, STR(""));

    uint8_t compressed[512], packets[4096], wire[4096];
    uint8_t *band = malloc(BYTES);
    CHECK(band);
    memset(band, 7, BYTES);
    int n = n2t_compress_zstd(compressed, sizeof compressed, band, BYTES);
    CHECK(n > 0);
    size_t total = 0;
    for (unsigned i = 0; i <= BANDS; ++i) {
        CHECK(total + N2T_HEADER_SIZE < sizeof packets);
        uint8_t *packet = packets + total;
        uint8_t *body = packet + N2T_HEADER_SIZE;
        size_t cap = sizeof packets - total - N2T_HEADER_SIZE;
        n2t_header h = {0, N2T_OP_RASTER_TILE, N2T_FLAG_COMPRESSED_ZSTD, id};
        int len;
        if (i < BANDS) {
            n2t_raster_tile tile = {0, i * ROWS, W, ROWS, N2T_PIXEL_FORMAT_RGBA8,
                                    W * 4, {compressed, n}};
            len = n2t_encode_raster_tile(body, cap, &tile);
        } else {
            h = (n2t_header){0, N2T_OP_PING, 0, 0};
            len = n2t_encode_ping(body, cap, &(n2t_ping){42});
        }
        CHECK(len > 0);
        h.payload_len = len;
        CHECK(n2t_encode_header(packet, N2T_HEADER_SIZE, &h) == N2T_HEADER_SIZE);
        if (kind == N2T_CONN_WS)
            total += ws_packet(wire + total, sizeof wire - total, packet, N2T_HEADER_SIZE + len);
        else
            total += N2T_HEADER_SIZE + len;
    }
    if (kind == N2T_CONN_CRYPTO)
        CHECK(!n2t_crypto_seal(&owner.crypto, packets, total, wire, sizeof wire, &total));
    else if (kind == N2T_CONN_RAW)
        memcpy(wire, packets, total);
    CHECK(n2t_transport_write(owner.io, wire, total) == (ssize_t)total);
    SEND(&v, KEY_EVENT, id, key_event, 44, 0, N2T_KEY_ACTION_PRESS);
    EXPECT(&owner, KEY_EVENT, id, key_event, 44, 0, N2T_KEY_ACTION_PRESS);
    /* The trailing ping must resume even if the decoder drained the pipe. */
    EXPECT(&owner, PONG, 0, pong, 42);
    quiet(&v);
    SEND(&owner, FRAME_COMMIT, id, frame_commit, 1);
    /* Each band replays as two tiles, including those after the yield. */
    for (unsigned i = 0; i < BANDS * 2; ++i) {
        n2t_header h = receive_packet(&v);
        CHECK(h.opcode == N2T_OP_RASTER_TILE && h.target_id == id &&
              h.flags == N2T_FLAG_COMPRESSED_ZSTD);
        n2t_raster_tile t;
        CHECK(n2t_decode_raster_tile(&t, v.body, h.payload_len) == (int)h.payload_len);
        CHECK(!t.x && t.y == (int)(i * ROWS / 2) && t.w == W && t.h == ROWS / 2);
        CHECK(n2t_raster_decompress(h.flags, band + BYTES / 2, BYTES / 2,
                                    t.pixels.data, t.pixels.len) == BYTES / 2);
        CHECK(!memcmp(band, band + BYTES / 2, BYTES / 2));
    }
    free(band);
    EXPECT(&v, FRAME_COMMIT, id, frame_commit, 1);
    disconnect_peer(&v);
    disconnect_peer(&owner);
}

static void test_crypto(void)
{
    n2t_keypair key;
    CHECK(!n2t_crypto_keypair(&key));
    write_file(&key, sizeof key);
    uint8_t psk[32];
    randombytes_buf(psk, sizeof psk);
    n2t_server_config cfg = defaults();
    cfg.crypto_key_path = strdup(path);
    cfg.psk_hex = malloc(65);
    CHECK(cfg.crypto_key_path && cfg.psk_hex);
    CHECK(sodium_bin2hex(cfg.psk_hex, 65, psk, sizeof psk));
    start(cfg);
    CHECK(!unlink(path));
    peer p = inject(N2T_CONN_CRYPTO);
    encrypted_exchange(&p, key.pub, psk);
    puts("PASS encrypted pipe");
    test_empty_first_record(key.pub, psk);
    puts("PASS empty first encrypted record");
    test_encrypted_replay(key.pub, psk);
    input_burst(N2T_CONN_CRYPTO, key.pub, psk);
    raster_burst(N2T_CONN_CRYPTO, key.pub, psk);
    peer tcp = {.io = tcp_connection(), .kind = N2T_CONN_CRYPTO};
    if (tcp.io) {
        encrypted_exchange(&tcp, key.pub, psk);
        puts("PASS encrypted TCP listener");
    }
    n2t_server_destroy(server);
}

static void isolated(void (*test)(void))
{
    start(defaults());
    test();
    n2t_server_destroy(server);
}

static void video_replay(const char *scenario)
{
    enum { W = 128, H = 96, BYTES = W * H * 4, IDLE_MS = 350, START_MS = 1000 };
    peer owner = raw(N2T_CLIENT_ROLE_PLUGIN);
    uint32_t room = create_session(&owner), id = create_surface(&owner, room, W, H);
    peer peers[] = {inject(N2T_CONN_RAW), inject(N2T_CONN_RAW)};
    peer *v = peers;
    bool limited = !strcmp(scenario, "limited"), resize = !strcmp(scenario, "resize");
    bool blur = !strcmp(scenario, "blur"), timeout = !strcmp(scenario, "timeout");
    bool delayed = !strcmp(scenario, "delayed");
    bool feedback = !strcmp(scenario, "feedback"), motion = !strcmp(scenario, "motion");
    bool overlap = !strncmp(scenario, "overlap", 7);
    bool stalled = blur || timeout || resize;
    for (unsigned i = 0; i < COUNT(peers); ++i) {
        peer *p = peers + i;
        unsigned limit = limited && !i ? W * 4 + 26 : N2T_MAX_PAYLOAD_LEN;
        handshake_caps(p, N2T_CLIENT_ROLE_VIEWER, false, limit,
                       N2T_CAP_REMOTE_REPLAY | (i ? 0 : N2T_CAP_H264));
        SEND(p, SESSION_ATTACH, room, session_attach, 0);
        EXPECT(p, SURFACE_CONFIGURE, id, surface_configure, W, H, 1);
        EXPECT(p, SURFACE_TITLE, id, surface_title, STR(""));
    }
    SEND(v, FOCUS_EVENT, id, focus_event, 1);
    EXPECT(&owner, FOCUS_EVENT, id, focus_event, 1);
    uint8_t rgba[BYTES], decoded[BYTES], compressed[256];
    unsigned last = stalled ? 6 : limited || delayed ? 4 : motion ? 14 : 9;
    for (unsigned seq = 1; seq <= last; ++seq) {
        memset(rgba, 255, BYTES);
        for (unsigned i = 0; i < BYTES; i += 4) rgba[i] = seq * 25;
        int n = n2t_compress_zstd(compressed, sizeof compressed, rgba, BYTES);
        CHECK(n > 0);
        SEND_FLAGS(&owner, RASTER_TILE, id, N2T_FLAG_COMPRESSED_ZSTD, raster_tile,
                   0, 0, W, H, N2T_PIXEL_FORMAT_RGBA8, W * 4, {compressed, n});
        SEND(&owner, FRAME_COMMIT, id, frame_commit, seq);
        for (int i = 1; i >= 0; --i) {
            peer *p = peers + i;
            if (!i && overlap && seq >= 5 && seq <= 8) {
                n2t_h264_frame m;
                if (seq == 5) {
                    READ(v, H264_FRAME, id, h264_frame, m);
                    CHECK(m.sequence == 5 && m.base_sequence == 4);
                    EXPECT(v, FRAME_COMMIT, id, frame_commit, 5);
                    continue;
                }
                quiet(v);
                if (seq < 8) continue;
                unsigned failed = 5;
                if (!strcmp(scenario, "overlap")) {
                    /* Six is already encoding. Seven coalesces into eight. */
                    SEND(v, FRAME_ACK, id, frame_ack, 5, 2);
                    READ(v, H264_FRAME, id, h264_frame, m);
                    CHECK(m.sequence == 6 && m.base_sequence == 5);
                    EXPECT(v, FRAME_COMMIT, id, frame_commit, 6);
                    quiet(v);
                    SEND(v, FRAME_ACK, id, frame_ack, 6, 2);
                    READ(v, H264_FRAME, id, h264_frame, m);
                    CHECK(m.sequence == 8 && m.base_sequence == 6);
                    EXPECT(v, FRAME_COMMIT, id, frame_commit, 8);
                    failed = 8;
                }
                if (!strcmp(scenario, "overlap-timeout")) {
                    video_ms += IDLE_MS;
                    quiet(v);
                    SEND(v, FRAME_ACK, id, frame_ack, 5, 2);
                } else
                    SEND(v, H264_FAILED, id, h264_failed, failed, W, H);
                EXPECT(v, SURFACE_CONFIGURE, id, surface_configure, W, H, 1);
                EXPECT(v, SURFACE_TITLE, id, surface_title, STR(""));
            }
            /* Hold exact credit through three broad changes, including after repair. */
            if (!i && (seq == 2 || seq == 3 || (!stalled && !motion && (seq == 5 || seq == 6)))) {
                quiet(v);
                continue;
            }
            if (!i && !delayed && (seq == 4 || (!motion && seq == 7)))
                SEND(v, FRAME_ACK, id, frame_ack, seq - 3, 1);
            if (!i && motion && seq >= 5 && seq <= 9) {
                quiet(v);
                /* Refresh motion before idle, but reach the IDR ACK deadline at nine. */
                video_ms += START_MS / 5;
                if (seq < 9) continue;
                SEND(v, FRAME_ACK, id, frame_ack, 4, 2);
                EXPECT(v, SURFACE_CONFIGURE, id, surface_configure, W, H, 1);
                EXPECT(v, SURFACE_TITLE, id, surface_title, STR(""));
            }
            if (!i && stalled && seq >= 4 && seq < last) {
                quiet(v);
                continue;
            }
            /* The same broad motion stays exact with prompt ACKs through 12.
             * Hold its single credit for two updates, then require a fresh IDR. */
            bool reenter = motion && seq == 14;
            if (!i && motion && seq >= 13) {
                quiet(v);
                if (!reenter) continue;
                SEND(v, FRAME_ACK, id, frame_ack, 12, 1);
            }
            if (!i && (stalled ? seq == last : seq == 4 || (!motion && seq == 7) || reenter)) {
                if (resize) {
                    SEND(&owner, SURFACE_CONFIGURE, id, surface_configure, W + 2, H, 1);
                    EXPECT(v, SURFACE_CONFIGURE, id, surface_configure, W + 2, H, 1);
                    quiet(v);
                    break;
                }
                if (blur) {
                    SEND(v, FOCUS_EVENT, id, focus_event, 0);
                    EXPECT(&owner, FOCUS_EVENT, id, focus_event, 0);
                } else if (timeout) {
                    ping(&owner);
                    video_ms += IDLE_MS - 1;
                    quiet(v);
                    ++video_ms;
                    step();
                } else if (delayed) {
                    /* Open exact credit after motion expires. */
                    quiet(v);
                    video_ms += IDLE_MS;
                    SEND(v, FRAME_ACK, id, frame_ack, 1, 2);
                } else if (!limited) {
                    n2t_h264_frame m;
                    READ(v, H264_FRAME, id, h264_frame, m);
                    CHECK(m.sequence == seq && !m.base_sequence && m.width == W &&
                          m.height == H && m.packet.len > 4);
                    EXPECT(v, FRAME_COMMIT, id, frame_commit, seq);
                    if (overlap) {
                        SEND(v, FRAME_ACK, id, frame_ack, seq, 2);
                        continue;
                    }
                    if (motion && seq == 4) continue;
                    if (feedback && seq == 4) {
                        SEND(&owner, SURFACE_CONFIGURE, id, surface_configure, W, H, 1);
                        EXPECT(v, SURFACE_CONFIGURE, id, surface_configure, W, H, 1);
                        EXPECT(peers + 1, SURFACE_CONFIGURE, id, surface_configure, W, H, 1);
                    } else if (feedback) {
                        send_packet(&owner, N2T_OP_SURFACE_DESTROY, id, 0, rgba, 0);
                        CHECK(receive_packet(v).opcode == N2T_OP_SURFACE_DESTROY);
                        SEND(v, H264_FAILED, id, h264_failed, seq, W, H);
                        ping(v);
                        SEND(v, H264_FAILED, id, h264_failed, seq, W, H);
                        goto rejected;
                    }
                    if (!strcmp(scenario, "invalid")) {
                        SEND(v, H264_FAILED, id, h264_failed, seq, W + 2, H);
                        goto rejected;
                    }
                    if (seq == 4)
                        SEND(v, FRAME_ACK, id, frame_ack, seq, 1);
                    else
                        SEND(v, H264_FAILED, id, h264_failed, seq, W, H);
                }
                EXPECT(v, SURFACE_CONFIGURE, id, surface_configure, W, H, 1);
                EXPECT(v, SURFACE_TITLE, id, surface_title, STR(""));
            }
            unsigned rows = limited && !i ? 1 : H;
            for (unsigned y = 0; y < H; y += rows) {
                n2t_header h = receive_packet(p);
                CHECK(h.opcode == N2T_OP_RASTER_TILE && h.target_id == id);
                n2t_raster_tile t;
                CHECK(n2t_decode_raster_tile(&t, p->body, h.payload_len) == (int)h.payload_len);
                CHECK(!t.x && t.y == (int)y && t.w == W && t.h == rows);
                int bytes = W * 4 * rows;
                CHECK(n2t_raster_decompress(h.flags, decoded + W * 4 * y, bytes,
                                             t.pixels.data, t.pixels.len) == bytes);
            }
            CHECK(!memcmp(rgba, decoded, BYTES));
            EXPECT(p, FRAME_COMMIT, id, frame_commit, seq);
            if (i || (seq != 1 && seq != 4 && !(motion && seq == 12)) || seq == last)
                SEND(p, FRAME_ACK, id, frame_ack, seq, !i && motion && seq == 11 ? 1 : 2);
            if (!i && motion && seq >= 9) ping(v);
        }
    }
    SEND(v, H264_FAILED, id, h264_failed, 8, W, H);
rejected:
    error_reply(v, N2T_OP_H264_FAILED, -EPROTO);
    disconnect_peer(v);
    disconnect_peer(peers + 1);
    disconnect_peer(&owner);
}

static void video_partial_replay(void)
{
    enum { W = 128, H = 96, BYTES = W * H * 4, QUARTER = H / 4, QBYTES = W * QUARTER * 4 };
    peer owner = raw(N2T_CLIENT_ROLE_PLUGIN);
    uint32_t room = create_session(&owner), id = create_surface(&owner, room, W, H);
    peer viewer = inject(N2T_CONN_RAW);
    handshake_caps(&viewer, N2T_CLIENT_ROLE_VIEWER, false, N2T_MAX_PAYLOAD_LEN,
                   N2T_CAP_REMOTE_REPLAY | N2T_CAP_H264);
    SEND(&viewer, SESSION_ATTACH, room, session_attach, 0);
    EXPECT(&viewer, SURFACE_CONFIGURE, id, surface_configure, W, H, 1);
    EXPECT(&viewer, SURFACE_TITLE, id, surface_title, STR(""));
    SEND(&viewer, FOCUS_EVENT, id, focus_event, 1);
    EXPECT(&owner, FOCUS_EVENT, id, focus_event, 1);

    uint8_t rgba[BYTES], decoded[BYTES], compressed[512];
    memset(rgba, 255, BYTES);
    int n = n2t_compress_zstd(compressed, sizeof compressed, rgba, BYTES);
    CHECK(n > 0);
    SEND_FLAGS(&owner, RASTER_TILE, id, N2T_FLAG_COMPRESSED_ZSTD, raster_tile,
               0, 0, W, H, N2T_PIXEL_FORMAT_RGBA8, W * 4, {compressed, n});
    SEND(&owner, FRAME_COMMIT, id, frame_commit, 1);
    n2t_header h = receive_packet(&viewer);
    CHECK(h.opcode == N2T_OP_RASTER_TILE && h.target_id == id);
    EXPECT(&viewer, FRAME_COMMIT, id, frame_commit, 1);
    SEND(&viewer, FRAME_ACK, id, frame_ack, 1, 2);
    ping(&viewer);

    /* Fast exact delivery keeps sustained partial updates lossless. */
    for (unsigned seq = 2; seq <= 6; ++seq) {
        for (unsigned i = 0; i < QBYTES; i += 4)
            rgba[i] = (uint8_t)(seq * 20);
        n = n2t_compress_zstd(compressed, sizeof compressed, rgba, QBYTES);
        CHECK(n > 0);
        SEND_FLAGS(&owner, RASTER_TILE, id, N2T_FLAG_COMPRESSED_ZSTD, raster_tile,
                   0, 0, W, QUARTER, N2T_PIXEL_FORMAT_RGBA8, W * 4, {compressed, n});
        SEND(&owner, FRAME_COMMIT, id, frame_commit, seq);
        h = receive_packet(&viewer);
        CHECK(h.opcode == N2T_OP_RASTER_TILE && h.target_id == id);
        n2t_raster_tile t;
        CHECK(n2t_decode_raster_tile(&t, viewer.body, h.payload_len) == (int)h.payload_len);
        CHECK(!t.x && !t.y && t.w == W && t.h == QUARTER &&
              t.format == N2T_PIXEL_FORMAT_RGBA8 && t.stride == W * 4);
        CHECK(n2t_raster_decompress(h.flags, decoded, QBYTES, t.pixels.data, t.pixels.len) == QBYTES);
        CHECK(!memcmp(rgba, decoded, QBYTES));
        EXPECT(&viewer, FRAME_COMMIT, id, frame_commit, seq);
        SEND(&viewer, FRAME_ACK, id, frame_ack, seq, 1);
        ping(&viewer);
    }

    /* A narrow single row resets motion before testing four frame partial entry. */
    for (unsigned i = 0; i < W * 4; i += 4)
        rgba[i] = 9;
    n = n2t_compress_zstd(compressed, sizeof compressed, rgba, W * 4);
    CHECK(n > 0);
    SEND_FLAGS(&owner, RASTER_TILE, id, N2T_FLAG_COMPRESSED_ZSTD, raster_tile,
               0, 0, W, 1, N2T_PIXEL_FORMAT_RGBA8, W * 4, {compressed, n});
    SEND(&owner, FRAME_COMMIT, id, frame_commit, 7);
    h = receive_packet(&viewer);
    CHECK(h.opcode == N2T_OP_RASTER_TILE && h.target_id == id);
    EXPECT(&viewer, FRAME_COMMIT, id, frame_commit, 7);
    SEND(&viewer, FRAME_ACK, id, frame_ack, 7, 1);
    ping(&viewer);

    /* Sustained partial motion under credit pressure enters H.264 on the fourth update. */
    for (unsigned seq = 8; seq <= 11; ++seq) {
        for (unsigned i = 0; i < QBYTES; i += 4)
            rgba[i] = (uint8_t)(seq * 21);
        n = n2t_compress_zstd(compressed, sizeof compressed, rgba, QBYTES);
        CHECK(n > 0);
        SEND_FLAGS(&owner, RASTER_TILE, id, N2T_FLAG_COMPRESSED_ZSTD, raster_tile,
                   0, 0, W, QUARTER, N2T_PIXEL_FORMAT_RGBA8, W * 4, {compressed, n});
        SEND(&owner, FRAME_COMMIT, id, frame_commit, seq);
        if (seq == 8) {
            h = receive_packet(&viewer);
            CHECK(h.opcode == N2T_OP_RASTER_TILE && h.target_id == id);
            EXPECT(&viewer, FRAME_COMMIT, id, frame_commit, 8);
        } else {
            quiet(&viewer);
        }
    }
    SEND(&viewer, FRAME_ACK, id, frame_ack, 8, 1);
    n2t_h264_frame m;
    READ(&viewer, H264_FRAME, id, h264_frame, m);
    CHECK(m.sequence == 11 && m.base_sequence == 0 && m.width == W && m.height == H && m.packet.len > 4);
    EXPECT(&viewer, FRAME_COMMIT, id, frame_commit, 11);
    SEND(&viewer, FRAME_ACK, id, frame_ack, 11, 2);

    /* Another partial update continues on H.264 instead of thrashing back to repair. */
    for (unsigned i = 0; i < QBYTES; i += 4)
        rgba[i] = 240;
    n = n2t_compress_zstd(compressed, sizeof compressed, rgba, QBYTES);
    CHECK(n > 0);
    SEND_FLAGS(&owner, RASTER_TILE, id, N2T_FLAG_COMPRESSED_ZSTD, raster_tile,
               0, 0, W, QUARTER, N2T_PIXEL_FORMAT_RGBA8, W * 4, {compressed, n});
    SEND(&owner, FRAME_COMMIT, id, frame_commit, 12);
    READ(&viewer, H264_FRAME, id, h264_frame, m);
    CHECK(m.sequence == 12 && m.base_sequence == 11 && m.width == W && m.height == H);
    EXPECT(&viewer, FRAME_COMMIT, id, frame_commit, 12);
    SEND(&viewer, FRAME_ACK, id, frame_ack, 12, 2);

    /* A narrow single row edit exits video and restores exact RGBA pixels. */
    for (unsigned i = 0; i < W * 4; i += 4)
        rgba[i] = 17;
    n = n2t_compress_zstd(compressed, sizeof compressed, rgba, W * 4);
    CHECK(n > 0);
    SEND_FLAGS(&owner, RASTER_TILE, id, N2T_FLAG_COMPRESSED_ZSTD, raster_tile,
               0, 0, W, 1, N2T_PIXEL_FORMAT_RGBA8, W * 4, {compressed, n});
    SEND(&owner, FRAME_COMMIT, id, frame_commit, 13);
    EXPECT(&viewer, SURFACE_CONFIGURE, id, surface_configure, W, H, 1);
    EXPECT(&viewer, SURFACE_TITLE, id, surface_title, STR(""));
    h = receive_packet(&viewer);
    CHECK(h.opcode == N2T_OP_RASTER_TILE && h.target_id == id);
    n2t_raster_tile t;
    CHECK(n2t_decode_raster_tile(&t, viewer.body, h.payload_len) == (int)h.payload_len);
    CHECK(!t.x && !t.y && t.w == W && t.h == H);
    CHECK(n2t_raster_decompress(h.flags, decoded, BYTES, t.pixels.data, t.pixels.len) == BYTES);
    CHECK(!memcmp(rgba, decoded, BYTES));
    EXPECT(&viewer, FRAME_COMMIT, id, frame_commit, 13);
    SEND(&viewer, FRAME_ACK, id, frame_ack, 13, 2);
    ping(&viewer);

    disconnect_peer(&viewer);
    disconnect_peer(&owner);
}

int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "partial")) {
        CHECK(sodium_init() >= 0);
        start(defaults());
        video_partial_replay();
        n2t_server_destroy(server);
        return 0;
    }
    if (argc == 2 && (!strcmp(argv[1], "video") || !strcmp(argv[1], "feedback") ||
                      !strcmp(argv[1], "overlap-timeout") ||
                      !strcmp(argv[1], "overlap") || !strcmp(argv[1], "overlap-fail") ||
                      !strcmp(argv[1], "motion") || !strcmp(argv[1], "invalid") ||
                      !strcmp(argv[1], "limited") || !strcmp(argv[1], "resize") ||
                      !strcmp(argv[1], "delayed") || !strcmp(argv[1], "timeout") || !strcmp(argv[1], "blur"))) {
        CHECK(sodium_init() >= 0);
        if (!strcmp(argv[1], "motion") || !strcmp(argv[1], "delayed") ||
            !strcmp(argv[1], "timeout") || !strcmp(argv[1], "overlap-timeout"))
            video_ms = 1000;
        start(defaults());
        video_replay(argv[1]);
        n2t_server_destroy(server);
        return 0;
    }
    CHECK(sodium_init() >= 0);
    CHECK(mkdtemp(directory));
    snprintf(path, sizeof path, "%s/fixture", directory);
    test_config();
    test_read_grant();
    test_sessions();
    test_cancelled_session();
    isolated(test_protocol);
    isolated(test_preview_cutoff);
    isolated(test_legacy_visibility);
    isolated(test_visibility);
    isolated(test_scene);
    isolated(test_draw_zstd);
    isolated(test_compressed_replacement);
    isolated(test_compressed_rows);
    isolated(test_coarse_tiles);
    test_initial_policy();
    isolated(test_policy_reconnect);
    isolated(test_scroll_geometry);
    isolated(test_resize_votes);
    isolated(test_resize_composition);
    isolated(test_fixed_promotion);
    isolated(test_readonly_desktop_copy);
    /* Malformed input closes the output, so each case needs a fresh desktop. */
    for (enum desktop_case scenario = RESIZE_FOCUS; scenario <= LONG_SET; ++scenario) {
        start(defaults());
        test_resize_focus(scenario);
        n2t_server_destroy(server);
    }
    puts("PASS sharing policy, resize votes and direct/desktop focus");
    isolated(test_keymap);
    isolated(test_invalid_scroll);
    isolated(test_pointer_source);
    puts("PASS negotiated pointer source forwarding and cleanup");
    isolated(test_replay);
    isolated(test_blocked_compressed_replay);
    isolated(test_composed_reconnect);
    puts("PASS promoted session root and deferred child replay on reconnect");
    isolated(test_replay_restore);
    puts("PASS deferred resize and return to original size during raster replay");
    isolated(test_oversized_resize);
    isolated(test_ack);
    start(defaults());
    input_burst(N2T_CONN_RAW, NULL, NULL);
    raster_burst(N2T_CONN_RAW, NULL, NULL);
    n2t_server_destroy(server);
    start(defaults());
    input_burst(N2T_CONN_WS, NULL, NULL);
    raster_burst(N2T_CONN_WS, NULL, NULL);
    n2t_server_destroy(server);
    isolated(test_ws);
    isolated(test_ws_fragment_limit);
    puts("PASS config, sharing, raw pipe and WebSocket");
    test_crypto();
    test_unix();
    test_tcp();
    CHECK(rmdir(directory) == 0);
    return 0;
}
