#include "n2t_client.h"
#include "n2t_keymap.h"
#include "n2t_management_internal.h"
#include "n2t_compress.h"
#include "n2t_frame_internal.h"
#include "n2t_io_internal.h"
#include "n2t_ws.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sodium.h>
#include <sys/socket.h>
#include <unistd.h>

#define FRAME_MAX (N2T_HEADER_SIZE + N2T_MAX_PAYLOAD_LEN)
#define QUEUE_MAX (2 * FRAME_MAX + 65536u)
#define STEP_WRITE_BYTES 16384u
#define STEP_IDLE_WRITE_BYTES 131072u
#define STEP_SHORT_READS 8u
#define WRITE_RETRY_READS 8u
#define SETUP_MS 10000
#define PRESENCE_MIN_BYTES 21

struct descriptor {
    struct descriptor *next;
    uint64_t position;
    int fd;
};

struct pending_request {
    uint32_t id;
    uint16_t op, reply, mode;
    uint32_t session;
    uint8_t uuid[16];
    bool enable;
};

struct n2t_client {
    struct pending_request pending[64];
    unsigned count;
    uint32_t last_request, watch;
    uint64_t sequence;
    n2t_transport *transport;
    n2t_client_info info;
    n2t_frame_reader rx;
    uint64_t received_bytes;
    n2t_frame_writer tx;
    n2t_buf wire, fragments, draw, prefix;
    uint32_t gpu_target, gpu_id, video_target;
    uint64_t video_sequence;
    uint32_t prefix_stream;
    uint64_t prefix_seq;
    /* Bound uncommitted stream IDs to the default server surface limit. */
    uint32_t pending_draws[1024];
    unsigned draw_count;
    bool prefix_acked;
    bool ws, fragmented, encrypted, local;
    n2t_crypto crypto;
    uint64_t sent;
    struct descriptor *first, *last;
    int received;
    int write_error;
};

int n2t_client_fd(const n2t_client *c) { return c ? n2t_transport_get_fd(c->transport) : -EINVAL; }

int n2t_client_write_fd(const n2t_client *c)
{
    return c ? n2t_transport_get_write_fd(c->transport) : -EINVAL;
}

bool n2t_client_want_write(const n2t_client *c) { return c && (c->tx.buf.len || c->first); }

uint64_t n2t_client_received_bytes(const n2t_client *c)
{
    return c->received_bytes;
}

const n2t_client_info *n2t_client_get_info(const n2t_client *c)
{
    return c && c->info.client_id ? &c->info : NULL;
}

enum { INPUT_ONLY = 1, OUTPUT_EVENT };

static int wait_io(n2t_client *c, bool read_ready, bool write_ready, int64_t end)
{
    struct pollfd fds[] = {{read_ready ? n2t_client_fd(c) : -1, POLLIN, 0},
                           {write_ready ? n2t_client_write_fd(c) : -1, POLLOUT, 0}};
    for (;;) {
        /* Time spent in a signal handler counts toward the same deadline. */
        int ms = remaining(end);
        if (!ms) return 0;
        int rc = poll(fds, 2, ms);
        if (rc > 0) break;
        if (!rc) return 0;
        if (errno != EINTR) return -errno;
    }
    /* Errors and hangups also need a write to surface the cause. */
    return fds[1].revents ? OUTPUT_EVENT : INPUT_ONLY;
}

static void drop_descriptor(n2t_client *c)
{
    struct descriptor *item = c->first;
    c->first = item->next;
    if (!c->first) c->last = NULL;
    close(item->fd);
    free(item);
}

void n2t_client_destroy(n2t_client *c)
{
    if (!c) return;
    while (c->first)
        drop_descriptor(c);
    if (c->received >= 0) close(c->received);
    n2t_transport_destroy(c->transport);
    n2t_crypto_destroy(&c->crypto);
    n2t_frame_reader_free(&c->rx);
    n2t_frame_writer_free(&c->tx);
    n2t_buf_free(&c->wire);
    n2t_buf_free(&c->fragments);
    n2t_buf_free(&c->draw);
    n2t_buf_free(&c->prefix);
    free(c);
}

static n2t_client *failure(n2t_client *c, int rc)
{
    n2t_client_destroy(c);
    errno = -rc;
    return NULL;
}

n2t_client *n2t_client_from_transport(n2t_transport *t)
{
    if (!t) return failure(NULL, -EINVAL);
    n2t_client *c = calloc(1, sizeof *c);
    if (!c) return NULL;
    c->received = -1;
    c->local = n2t_transport_capabilities(t) & N2T_TRANSPORT_CAP_FD_PASSING;
    c->info.max_payload_len = N2T_MAX_PAYLOAD_LEN;
    n2t_frame_reader_init(&c->rx, QUEUE_MAX);
    n2t_frame_writer_init(&c->tx, QUEUE_MAX);
    n2t_buf_init(&c->wire, QUEUE_MAX);
    n2t_buf_init(&c->fragments, FRAME_MAX);
    c->transport = t;
    int rc = n2t_transport_finish_connect(t);
    if (!rc) return c;
    int64_t end = deadline(SETUP_MS);
    while (rc == -EAGAIN) {
        rc = wait_io(c, false, true, end);
        if (rc <= 0) {
            if (!rc) rc = -ETIMEDOUT;
            break;
        }
        rc = n2t_transport_finish_connect(t);
    }
    if (rc < 0) {
        c->transport = NULL;
        return failure(c, rc);
    }
    return c;
}

static n2t_client *adopt(n2t_transport *t)
{
    if (!t) return NULL;
    n2t_client *c = n2t_client_from_transport(t);
    if (!c) {
        int saved = errno;
        n2t_transport_destroy(t);
        errno = saved;
    }
    return c;
}

n2t_client *n2t_client_connect_unix(const char *path)
{
    char buf[N2T_SOCKET_PATH_CAP];
    if (!path) {
        int rc = n2t_default_socket_path(buf, sizeof buf);
        if (rc < 0) return failure(NULL, rc);
        path = buf;
    }
    n2t_client *c = adopt(n2t_transport_unix_connect(path));
    if (c && !n2t_transport_same_user(c->transport))
        return failure(c, -EACCES);
    return c;
}

n2t_client *n2t_client_connect_ssh(const char *host, const char *remote_cmd)
{
    return adopt(n2t_transport_ssh_spawn(host, remote_cmd ? remote_cmd : "n2t bridge"));
}

/* Peek in chunks so that any WebSocket frames following the upgrade
 * remain in the socket and visible to external pollers. */
static ssize_t read_upgrade(n2t_client *c, uint8_t *reply, size_t pos, size_t size,
                            bool *complete)
{
    ssize_t n = recv(n2t_client_fd(c), reply + pos, size - pos, MSG_PEEK);
    if (n <= 0) return n ? -errno : 0;
    size_t end = pos + (size_t)n;
    for (size_t scan = pos < 3 ? 0 : pos - 3; scan + 4 <= end; ++scan) {
        if (memcmp(reply + scan, "\r\n\r\n", 4)) continue;
        size_t len = scan + 4 - pos;
        n = n2t_transport_read(c->transport, reply + pos, len);
        *complete = n == (ssize_t)len;
        return n;
    }
    return n2t_transport_read(c->transport, reply + pos, (size_t)n);
}

static int exchange(n2t_client *c, const void *request, size_t len, uint8_t *reply, size_t size,
                    const char *ws_key)
{
    int64_t end = deadline(SETUP_MS);
    int rc = n2t_buf_write(&c->tx.buf, request, len);
    if (!rc) rc = n2t_client_flush(c, remaining(end));
    if (rc < 0) return rc;
    size_t pos = 0;
    while (pos < size) {
        if (!remaining(end)) return -ETIMEDOUT;
        bool complete = false;
        ssize_t n = ws_key ? read_upgrade(c, reply, pos, size, &complete)
                           : n2t_transport_read(c->transport, reply + pos, size - pos);
        if (n == -EINTR) continue;
        if (n == -EAGAIN) {
            rc = wait_io(c, true, false, end);
            if (rc <= 0) return rc ? rc : -ETIMEDOUT;
            continue;
        }
        if (n <= 0) return n ? (int)n : -ECONNRESET;
        pos += (size_t)n;
        if (complete) {
            size_t used;
            return n2t_ws_verify_server_accept((char *)reply, pos, ws_key, &used) == N2T_WS_OK
                       ? 0 : -EPROTO;
        }
    }
    return ws_key ? -EMSGSIZE : 0;
}

n2t_client *n2t_client_connect_tcp(const char *host, uint16_t port, const n2t_client_crypto *keys)
{
    if (!host || !*host || !port || (keys && (!keys->local || !keys->pin)))
        return failure(NULL, -EINVAL);
    n2t_client *c = adopt(n2t_transport_tcp_dial(host, port, SETUP_MS));
    if (!c || !keys) return c;
    uint8_t hello[N2T_CRYPTO_HELLO_SIZE], reply[sizeof hello];
    if (n2t_crypto_handshake_init(&c->crypto, N2T_CRYPTO_CLIENT, keys->local, keys->pin,
                                  keys->psk) ||
        n2t_crypto_client_hello(&c->crypto, hello))
        return failure(c, -EINVAL);
    int rc = exchange(c, hello, sizeof hello, reply, sizeof reply, NULL);
    if (rc < 0) return failure(c, rc);
    if (n2t_crypto_client_finish(&c->crypto, reply, sizeof reply)) return failure(c, -EACCES);
    c->encrypted = true;
    return c;
}

static n2t_client *connect_ws(const char *authority, const char *host, uint16_t port,
                              const char *path)
{
    uint8_t nonce[16], reply[N2T_WS_MAX_HTTP];
    char key[25], request[N2T_WS_MAX_HTTP + 1];
    size_t len;
    randombytes_buf(nonce, sizeof nonce);
    if (n2t_ws_build_client_request(authority, path, nonce, key, request, sizeof request, &len))
        return failure(NULL, -EINVAL);
    n2t_client *c = n2t_client_connect_tcp(host, port, NULL);
    if (!c) return NULL;
    int rc = exchange(c, request, len, reply, sizeof reply, key);
    if (rc < 0) return failure(c, rc);
    c->ws = true;
    return c;
}

n2t_client *n2t_client_connect_uri(const char *uri, const n2t_client_crypto *keys)
{
    if (!uri || (keys && strncmp(uri, "tcp://", 6))) return failure(NULL, -EINVAL);
    if (!strncmp(uri, "unix://", 7)) return n2t_client_connect_unix(uri[7] ? uri + 7 : NULL);
    bool ws = !strncmp(uri, "ws://", 5), ssh = !strncmp(uri, "ssh://", 6);
    if (!ws && !ssh && strncmp(uri, "tcp://", 6)) return failure(NULL, -EINVAL);
    const char *start = uri + (ws ? 5 : 6);
    size_t len = strcspn(start, "/");
    const char *path = start + len;
    char authority[512], host[sizeof authority];
    if (!len || len >= sizeof authority || (!ws && !ssh && *path)) return failure(NULL, -EINVAL);
    memcpy(authority, start, len);
    authority[len] = 0;
    if (ssh) return n2t_client_connect_ssh(authority, *path && path[1] ? path + 1 : NULL);
    const char *colon = strrchr(authority, ':');
    if (!colon || !colon[1] || strspn(colon + 1, "0123456789") != strlen(colon + 1))
        return failure(NULL, -EINVAL);
    unsigned long port = strtoul(colon + 1, NULL, 10);
    if (!port || port > UINT16_MAX) return failure(NULL, -EINVAL);
    len = (size_t)(colon - authority);
    if (len >= 2 && start[0] == '[' && start[len - 1] == ']') {
        start++;
        len -= 2;
    } else if (memchr(start, ':', len))
        return failure(NULL, -EINVAL);
    memcpy(host, start, len);
    host[len] = 0;
    return ws ? connect_ws(authority, host, (uint16_t)port, *path ? path : "/")
              : n2t_client_connect_tcp(host, (uint16_t)port, keys);
}

static int queue_ws(n2t_client *c, uint8_t opcode, uint8_t *data, size_t len)
{
    uint8_t mask[4];
    randombytes_buf(mask, sizeof mask);
    n2t_buf *out = &c->tx.buf;
    size_t written, cap = len + N2T_WS_MAX_HEADER;
    int rc = n2t_buf_reserve(out, cap);
    if (rc < 0) return rc;
    n2t_ws_frame f = {true, opcode, data, len};
    if (n2t_ws_encode_frame(true, mask, &f, out->data + out->off + out->len, cap, &written))
        return -EPROTO;
    out->len += written;
    return 0;
}

static int queue_encrypted(n2t_client *c, const uint8_t *data, size_t len)
{
    n2t_buf *out = &c->tx.buf;
    size_t chunks = (len + N2T_CRYPTO_MAX_CHUNK - 1) / N2T_CRYPTO_MAX_CHUNK;
    int rc = n2t_buf_reserve(out, len + chunks * N2T_CRYPTO_OVERHEAD);
    if (rc < 0) return rc;
    while (len) {
        size_t n = len > N2T_CRYPTO_MAX_CHUNK ? N2T_CRYPTO_MAX_CHUNK : len;
        size_t written;
        if (n2t_crypto_seal(&c->crypto, data, n, out->data + out->off + out->len,
                            n + N2T_CRYPTO_OVERHEAD, &written))
            return -EIO;
        out->len += written;
        data += n;
        len -= n;
    }
    return 0;
}

static int queue(n2t_client *c, uint16_t op, uint16_t flags, uint32_t id, const uint8_t *payload,
                 int len)
{
    if (!c) return -EINVAL;
    if (len < 0) return len;
    if ((unsigned)len > c->info.max_payload_len) return -EMSGSIZE;
    bool global = op == N2T_OP_HELLO || op == N2T_OP_CAPABILITIES || op == N2T_OP_PING ||
                  op == N2T_OP_SESSION_CREATE || op == N2T_OP_SESSION_LIST || op >= N2T_OP_MGMT_ERROR;
    if (global != (id == 0)) return -EINVAL;
    if (!c->ws && !c->encrypted)
        return n2t_frame_writer_append(&c->tx, op, flags, id, payload, len);

    n2t_frame_writer frame;
    n2t_frame_writer_init(&frame, FRAME_MAX);
    int rc = n2t_frame_writer_append(&frame, op, flags, id, payload, len);
    if (!rc) {
        rc = c->ws ? queue_ws(c, N2T_WS_BINARY, frame.buf.data, frame.buf.len)
                   : queue_encrypted(c, frame.buf.data, frame.buf.len);
    }
    n2t_frame_writer_free(&frame);
    return rc;
}

/* Finish at most one descriptor-bearing frame per turn. The marker must
 * follow its bytes in a separate sendmsg, even when later frames are queued. */
static int write_some(n2t_client *c, size_t limit)
{
    n2t_buf *out = &c->tx.buf;
    size_t len = out->len < limit ? out->len : limit;
    if (c->first) {
        uint64_t before = c->first->position - c->sent;
        if (before < len) len = (size_t)before;
    }
    if (len) {
        ssize_t n = n2t_transport_write(c->transport, n2t_buf_peek(out), len);
        if (n <= 0) return n ? (int)n : -EPIPE;
        c->sent += (size_t)n;
        n2t_buf_consume(out, (size_t)n);
    }
    if (!c->first || c->first->position != c->sent) return 1;
    /* On EAGAIN the next turn retries only the marker. */
    int rc = n2t_transport_send_fd(c->transport, c->first->fd);
    if (rc > 0) drop_descriptor(c);
    return rc ? rc : -EPIPE;
}

int n2t_client_flush(n2t_client *c, int timeout_ms)
{
    if (!c) return -EINVAL;
    if (c->write_error) return c->write_error;
    int64_t end = deadline(timeout_ms);
    while (n2t_client_want_write(c)) {
        int rc = write_some(c, SIZE_MAX);
        if (rc == -EAGAIN) {
            if (!remaining(end)) return -EAGAIN;
            rc = wait_io(c, false, true, end);
            if (!rc) return -EAGAIN;
        }
        if (rc < 0) return rc;
        if (timeout_ms > 0 && !remaining(end) && n2t_client_want_write(c)) return -EAGAIN;
    }
    return 0;
}

static int unwrap_ws(n2t_client *c, uint8_t *data, size_t len, size_t *used)
{
    size_t limit = N2T_HEADER_SIZE + c->info.max_payload_len;
    n2t_ws_frame frame;
    int rc = n2t_ws_decode_frame_limited(false, data, len, limit - c->fragments.len, &frame, used);
    if (rc == N2T_WS_MORE) return 0;
    if (rc == N2T_WS_TOO_LARGE) return -EMSGSIZE;
    if (rc != N2T_WS_OK) return -EPROTO;
    switch (frame.opcode) {
    case N2T_WS_CLOSE:
        return -ECONNRESET;
    case N2T_WS_PING:
        rc = queue_ws(c, N2T_WS_PONG, frame.payload, frame.len);
        return rc < 0 ? rc : 1;
    case N2T_WS_PONG:
        return 1;
    case N2T_WS_BINARY:
        if (c->fragmented) return -EPROTO;
        break;
    case N2T_WS_CONTINUATION:
        if (!c->fragmented) return -EPROTO;
        break;
    default:
        return -EPROTO;
    }
    if (c->fragmented || !frame.fin) {
        rc = n2t_buf_write(&c->fragments, frame.payload, frame.len);
        if (rc < 0) return rc;
        c->fragmented = !frame.fin;
        if (!frame.fin) return 1;
        frame.payload = c->fragments.data;
        frame.len = c->fragments.len;
    }
    n2t_header h;
    if (n2t_decode_header(&h, frame.payload, frame.len) < 0 ||
        frame.len != N2T_HEADER_SIZE + h.payload_len || (h.flags & N2T_FLAG_HAS_FD))
        rc = -EPROTO;
    else
        rc = n2t_frame_reader_feed(&c->rx, frame.payload, frame.len);
    n2t_buf_clear(&c->fragments);
    return rc < 0 ? rc : 1;
}

static int unwrap(n2t_client *c)
{
    n2t_buf *buf = &c->wire;
    if (!buf->len) return 0;
    uint8_t *p = buf->data + buf->off;
    size_t used;
    if (c->ws) {
        int rc = unwrap_ws(c, p, buf->len, &used);
        if (rc <= 0) return rc;
    } else {
        if (buf->len < 4) return 0;
        uint32_t size = p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
        if (size < 16 || size > N2T_CRYPTO_MAX_CHUNK + 16) return -EPROTO;
        used = size + 4;
        if (buf->len < used) return 0;
        n2t_buf *rx = &c->rx.buf;
        size_t cap = used - N2T_CRYPTO_OVERHEAD;
        int rc = n2t_buf_reserve(rx, cap);
        if (rc < 0) return rc;
        /* Even empty records need a non-null authentication destination. */
        uint8_t empty, *plain = cap ? rx->data + rx->off + rx->len : &empty;
        size_t n;
        if (n2t_crypto_open(&c->crypto, p, used, plain, cap, &n)) return -EACCES;
        rc = n2t_frame_reader_commit(&c->rx, n);
        if (rc < 0) return rc;
    }
    n2t_buf_consume(buf, used);
    return 1;
}

/* FD-capable streams must never read across a frame boundary with read(). */
static int ready(n2t_client *c, size_t *need)
{
    n2t_buf *b = &c->rx.buf;
    if (b->len < N2T_HEADER_SIZE) {
        *need = N2T_HEADER_SIZE - b->len;
        return 0;
    }
    n2t_header h;
    int rc = n2t_decode_header(&h, n2t_buf_peek(b), b->len);
    if (rc < 0) return rc;
    if (!!(h.flags & N2T_FLAG_END_OF_FRAME) != (h.opcode == N2T_OP_FRAME_COMMIT))
        return -EPROTO;
    if (c->info.client_id && (h.opcode == N2T_OP_SHM_ATTACH || h.opcode == N2T_OP_SHM_DAMAGE) &&
        (!(c->info.caps & N2T_CAP_SHM_REPLAY) || !h.target_id))
        return -EPROTO;
    if (h.opcode == N2T_OP_H264_FAILED ||
        (h.opcode == N2T_OP_H264_FRAME &&
         (!(c->info.caps & N2T_CAP_H264) || !h.target_id || h.flags || h.payload_len <= 28)))
        return -EPROTO;
    if ((h.opcode == N2T_OP_GPU_LINK || h.opcode == N2T_OP_GPU_READY) &&
        (!(c->info.caps & N2T_CAP_GPU_LINK) || !h.target_id || h.payload_len != 4))
        return -EPROTO;
    if (h.payload_len > c->info.max_payload_len) return -EMSGSIZE;
    if (h.opcode == N2T_OP_DRAW_LIST && (h.flags & N2T_FLAG_COMPRESSED_ZSTD)) {
        const uint64_t required = N2T_CAP_DRAW_LIST | N2T_CAP_ZSTD | N2T_CAP_DRAW_ZSTD;
        if ((c->info.caps & required) != required ||
            ((h.flags & N2T_FLAG_ZSTD_PREFIX) && !(c->info.caps & N2T_CAP_ZSTD_PREFIX)) ||
            (c->info.role != N2T_CLIENT_ROLE_VIEWER && c->info.role != N2T_CLIENT_ROLE_SPECTATOR) ||
            (!(c->info.caps & N2T_CAP_REMOTE_REPLAY) &&
             (n2t_transport_capabilities(c->transport) & N2T_TRANSPORT_CAP_LOCAL)))
            return -EPROTO;
    }
    if (b->len < N2T_HEADER_SIZE + h.payload_len) {
        *need = N2T_HEADER_SIZE + h.payload_len - b->len;
        return 0;
    }
    if ((h.flags & N2T_FLAG_HAS_FD) && c->received < 0) {
        if (!c->local) return -EPROTO;
        *need = 0;
        return 0;
    }
    return 1;
}

/* One transport read can contain multiple encrypted records or WebSocket
 * messages. Drain buffered records before waiting for another fd event. */
static int buffered(n2t_client *c, size_t *need)
{
    for (;;) {
        int rc = ready(c, need);
        if (rc || !c->wire.len) return rc;
        rc = unwrap(c);
        if (rc <= 0) return rc;
    }
}

static int read_some(n2t_client *c, size_t need)
{
    if (!need) return n2t_transport_recv_fd(c->transport, &c->received);
    uint8_t buf[32768];
    size_t cap = c->local && need < sizeof buf ? need : sizeof buf;
    /* Never grow or compact on an idle probe. Allow less read-ahead
     * when the entire remaining body fits, keeping at least 4 KiB
     * per request on streams that can read across frame boundaries. */
    bool wrapped = c->ws || c->encrypted;
    n2t_buf *b = wrapped ? &c->wire : &c->rx.buf;
    size_t tail = b->off + b->len;
    size_t space = b->cap - tail;
    if (!wrapped && need >= 4096 && need <= space && space < cap) cap = space;
    bool direct = cap <= space;
    ssize_t n = n2t_transport_read(c->transport, direct ? b->data + tail : buf, cap);
    if (n <= 0) return (int)n;
    if (direct && wrapped) {
        b->len += (size_t)n;
        return (int)n;
    }
    int rc;
    if (direct) rc = n2t_frame_reader_commit(&c->rx, (size_t)n);
    else if (wrapped) rc = n2t_buf_write(b, buf, (size_t)n);
    else rc = n2t_frame_reader_feed(&c->rx, buf, (size_t)n);
    return rc < 0 ? rc : (int)n;
}

int n2t_client_step(n2t_client *c, int timeout_ms)
{
    if (!c) return -EINVAL;
    int64_t end = deadline(timeout_ms);
    size_t need;
    int frame = buffered(c, &need);
    if (frame < 0) return frame;
    unsigned retry_reads = 0, short_reads = 0;
    for (;;) {
        bool idle = false;
        if (!frame) {
            if (timeout_ms > 0 && !remaining(end)) return c->write_error;
            int rc = read_some(c, need);
            if (rc <= 0 && c->write_error) return c->write_error;
            if (!rc) {
                /* EOF may be a half-close. Give queued replies one
                 * nonblocking turn without masking the read result. */
                if (n2t_client_want_write(c)) (void)write_some(c, SIZE_MAX);
                return -ECONNRESET;
            }
            if (rc == -EAGAIN) {
                idle = true;
            } else {
                if (rc < 0) return rc;
                frame = buffered(c, &need);
                if (frame < 0) return frame;
                /* A local header and its body require separate reads.
                 * Group short reads before a bulk write, but yield on
                 * the eighth read, a full frame or the first EAGAIN. */
                if (!frame && !retry_reads && c->tx.buf.len > STEP_WRITE_BYTES &&
                    rc < 4096 && ++short_reads < STEP_SHORT_READS)
                    continue;
            }
        }
        short_reads = 0;

        /* Give output a turn even for buffered frames. Bound the copy
         * while receiving and allow bulk writes when input would block. */
        /* After EAGAIN, skip repeated writes during partial input. Probe
         * periodically if continuous reads keep us out of poll, and give
         * every completed frame a final opportunity to advance output. */
        if (retry_reads && !idle) --retry_reads;
        if ((!retry_reads || frame) && !c->write_error && n2t_client_want_write(c)) {
            /* Input can arrive just after EAGAIN. Recheck between
             * bulk chunks even when the peer keeps draining output. */
            int rc = write_some(c, idle ? STEP_IDLE_WRITE_BYTES : STEP_WRITE_BYTES);
            /* A peer can reply and close even between EAGAIN and this
             * write. Recheck input without polling. A saved error stops
             * further writes and ends the step at the first empty read. */
            if (rc == -EPIPE || rc == -ECONNRESET) {
                c->write_error = rc;
                idle = false;
            } else if (rc == -EAGAIN)
                retry_reads = WRITE_RETRY_READS;
            else if (rc < 0)
                return rc;
            if (rc > 0) idle = false;
        }
        if (frame) return frame;
        if (idle) {
            if (!remaining(end)) return 0;
            bool pending = n2t_client_want_write(c);
            int rc = wait_io(c, true, pending, end);
            if (rc <= 0) return rc;
            retry_reads = pending && rc == INPUT_ONLY ? WRITE_RETRY_READS : 0;
        }
    }
}

static bool valid_rows(n2t_bytes data, bool single)
{
    while (data.len) {
        n2t_managed_info row;
        int n = n2t_decode_managed_info(&row, data.data, data.len);
        if (n <= 0 || !row.session_id || !valid_launch_id(row.launch_id) ||
            !n2t_valid_text(row.name) || !n2t_valid_text(row.plugin_id) ||
            row.persistent > 1 || row.expiring > 1 || row.managed > 1 ||
            row.writers > row.viewers || (!row.expiring && row.expires_in))
            return false;
        if (single) return (unsigned)n == data.len;
        data.data += n;
        data.len -= n;
    }
    return !single;
}

static bool valid_catalog(n2t_bytes data)
{
    while (data.len) {
        n2t_catalog_item row;
        int n = n2t_decode_catalog_item(&row, data.data, data.len);
        if (n <= 0 || row.state > N2T_CATALOG_STATE_DEFERRED ||
            !n2t_valid_text(row.plugin_id) || !n2t_valid_text(row.tier) ||
            !n2t_valid_text(row.origin) || !n2t_valid_text(row.metadata_source) ||
            !n2t_valid_text(row.diagnostic) || !n2t_valid_text(row.descriptor))
            return false;
        data.data += n;
        data.len -= n;
    }
    return true;
}

static int decode_management(n2t_management_reply *out, const n2t_header *h,
                             const uint8_t *p, size_t len, uint64_t caps)
{
    if (!out || !h || !p) return -EINVAL;
    if (h->flags || h->target_id || h->payload_len != len || len > N2T_MAX_PAYLOAD_LEN)
        return -EPROTO;
#define REPLY(type) n2t_##type *m = &out->type; \
    if (n2t_decode_##type(m, p, len) != (int)len) return -EPROTO
    bool valid;
    switch (h->opcode) {
    case N2T_OP_MGMT_ERROR: {
        REPLY(mgmt_error);
        valid = m->request_id && m->code && m->code <= N2T_MGMT_CODE_INTERNAL &&
                n2t_valid_text(m->message);
        break;
    }
    case N2T_OP_CATALOG_REPLY: {
        REPLY(catalog_reply);
        valid = m->request_id && m->generation && valid_catalog(m->entries);
        break;
    }
    case N2T_OP_SESSION_CAPTURE_REPLY: {
        REPLY(session_capture_reply);
        valid = m->request_id && m->text.len <= N2T_CAPTURE_BYTES && n2t_valid_text(m->text);
        break;
    }
    case N2T_OP_SESSION_SNAPSHOT: {
        REPLY(session_snapshot);
        valid = m->request_id && valid_rows(m->sessions, false);
        break;
    }
    case N2T_OP_SESSION_EVENT: {
        REPLY(session_event);
        n2t_bytes row = m->row;
        if ((caps & N2T_CAP_TERM_AUTOMATION) && m->change >= N2T_SESSION_CHANGE_EXITED &&
            !valid_rows(row, true)) {
            n2t_term_exit status;
            if (row.len < 2 || n2t_decode_term_exit(&status, row.data + row.len - 2, 2) != 2 ||
                (status.signal && status.exit_code))
                return -EPROTO;
            row.len -= 2;
        }
        valid = m->watch_id && m->sequence && valid_rows(row, true) &&
                (m->change < N2T_SESSION_CHANGE_EXITED ? !m->reason :
                 m->change == N2T_SESSION_CHANGE_EXITED ? m->reason >= N2T_END_REASON_CLOSED &&
                 m->reason <= N2T_END_REASON_APP_EXIT :
                 m->change == N2T_SESSION_CHANGE_EXPIRED && m->reason == N2T_END_REASON_TIMEOUT);
        break;
    }
    case N2T_OP_SESSION_RESULT: {
        REPLY(session_result);
        valid = m->request_id && valid_rows(m->row, true);
        break;
    }
    case N2T_OP_SESSION_VIEW_REPLY: {
        REPLY(session_view_reply);
        valid = m->request_id && valid_rows(m->row, true) && n2t_valid_text(m->prefix) &&
                m->mode <= N2T_VIEW_MODE_PREVIEW &&
                (m->mode ? m->lease.len == 24 : !m->lease.len && !m->ttl_seconds);
        break;
    }
    case N2T_OP_SESSION_RELEASED: {
        REPLY(session_released);
        valid = m->request_id && m->persistent <= 1 && m->ended <= 1 &&
                m->history <= N2T_HISTORY_RESULT_SUPERSEDED;
        break;
    }
    case N2T_OP_SESSION_HISTORY_REPLY: {
        REPLY(session_history_reply);
        valid = m->request_id && m->revision && n2t_valid_text(m->prefix) &&
                (m->kind == N2T_HISTORY_KIND_EMPTY ?
                 !m->mode && !m->session_id && !m->prefix.len && !m->launch_id.len :
                 m->session_id && valid_launch_id(m->launch_id) &&
                 (m->kind == N2T_HISTORY_KIND_LIVE || m->kind == N2T_HISTORY_KIND_RELAUNCH) &&
                 (m->mode == N2T_VIEW_MODE_WRITER ||
                  (m->mode == N2T_VIEW_MODE_SPECTATOR && m->kind == N2T_HISTORY_KIND_LIVE)));
        break;
    }
    default: return -EPROTO;
    }
#undef REPLY
    return valid ? 0 : -EPROTO;
}

int n2t_client_decode_management(n2t_management_reply *out, const n2t_header *h,
                                 const uint8_t *p, size_t len)
{
    /* poll_frame already checked negotiation for this borrowed payload. */
    return decode_management(out, h, p, len, N2T_MANAGEMENT_CAPS);
}

static int match_reply(n2t_client *c, n2t_header *h, const uint8_t *p, size_t len)
{
    n2t_management_reply msg;
    uint32_t id;
    if (h->opcode == N2T_OP_DESKTOP_RESULT) {
        n2t_desktop_result result;
        if (h->flags || h->target_id || n2t_decode_desktop_result(&result, p, len) != (int)len ||
            !result.revision)
            return -EPROTO;
        id = result.request_id;
    } else {
        if (decode_management(&msg, h, p, len, c->info.caps)) return -EPROTO;
        memcpy(&id, &msg, sizeof id);
    }
    if (h->opcode == N2T_OP_SESSION_EVENT) {
        n2t_session_event *e = &msg.session_event;
        return e->watch_id == c->watch && e->sequence == ++c->sequence ? 0 : -EPROTO;
    }
    for (unsigned i = 0; i < c->count; ++i) {
        struct pending_request r = c->pending[i];
        if (r.id != id) continue;
        if (h->opcode == N2T_OP_MGMT_ERROR) {
            if (r.op != msg.mgmt_error.failed_opcode) return -EPROTO;
        } else if (r.reply != h->opcode) {
            return -EPROTO;
        } else if (r.reply == N2T_OP_SESSION_VIEW_REPLY || r.reply == N2T_OP_SESSION_RESULT) {
            bool view = r.reply == N2T_OP_SESSION_VIEW_REPLY;
            if (view) {
                uint16_t mode = msg.session_view_reply.mode;
                if (r.op == N2T_OP_SESSION_CONTINUE) {
                    if (mode != N2T_VIEW_MODE_WRITER && mode != N2T_VIEW_MODE_SPECTATOR)
                        return -EPROTO;
                } else if (mode != r.mode)
                    return -EPROTO;
            }
            if (r.session) {
                n2t_bytes data = view ? msg.session_view_reply.row : msg.session_result.row;
                n2t_managed_info row;
                if (n2t_decode_managed_info(&row, data.data, data.len) != (int)data.len ||
                    row.session_id != r.session || memcmp(row.launch_id.data, r.uuid, 16))
                    return -EPROTO;
            }
        } else if (r.op == N2T_OP_SESSION_WATCH) {
            c->watch = r.enable ? id : 0;
            c->sequence = 0;
        }
        c->pending[i] = c->pending[--c->count];
        return 0;
    }
    return -EPROTO;
}

int n2t_client_poll_frame(n2t_client *c, n2t_header *h, const uint8_t **payload, size_t *len,
                          int *fd)
{
    if (!c || !h || !payload || !len || !fd) return -EINVAL;
    *fd = -1;
    size_t need;
    int rc = buffered(c, &need);
    if (rc <= 0) return rc;
    rc = n2t_frame_reader_pop(&c->rx, h, payload, len);
    if (rc != 1) return rc;
    c->received_bytes += N2T_HEADER_SIZE + *len;
    if (c->video_target) {
        n2t_frame_commit commit;
        if (h->opcode != N2T_OP_FRAME_COMMIT || h->target_id != c->video_target ||
            h->flags != N2T_FLAG_END_OF_FRAME ||
            n2t_decode_frame_commit(&commit, *payload, *len) != (int)*len ||
            commit.sequence != c->video_sequence) return -EPROTO;
        c->video_target = 0;
    } else if (h->opcode == N2T_OP_H264_FRAME) {
        n2t_h264_frame frame;
        if (n2t_decode_h264_frame(&frame, *payload, *len) != (int)*len ||
            !frame.sequence || !frame.packet.len) return -EPROTO;
        c->video_target = h->target_id;
        c->video_sequence = frame.sequence;
    }
    if (c->gpu_id || h->opcode == N2T_OP_GPU_READY) {
        n2t_gpu_ready ready;
        if (h->opcode != N2T_OP_GPU_READY || h->target_id != c->gpu_target ||
            n2t_decode_gpu_ready(&ready, *payload, *len) != (int)*len || ready.link_id != c->gpu_id)
            return -EPROTO;
        c->gpu_id = c->gpu_target = 0;
    } else if (h->opcode == N2T_OP_GPU_LINK) {
        n2t_gpu_link link;
        if (c->received < 0 || n2t_decode_gpu_link(&link, *payload, *len) != (int)*len || !link.link_id)
            return -EPROTO;
        c->gpu_target = h->target_id;
        c->gpu_id = link.link_id;
    }
    if (h->opcode == N2T_OP_KEYMAP) {
        n2t_keymap map;
        if ((c->info.client_id && !(c->info.caps & N2T_CAP_KEYMAP)) || h->flags || !h->target_id ||
            n2t_decode_keymap(&map, *payload, *len) != (int)*len || !n2t_valid_keymap(map.levels))
            return -EPROTO;
    }
    if (h->opcode == N2T_OP_VISIBILITY_EVENT &&
        (!(c->info.caps & N2T_CAP_VISIBILITY) || h->flags || !h->target_id ||
         *len != 1 || **payload > 1))
        return -EPROTO;
    if (h->opcode == N2T_OP_DRAW_LIST && (h->flags & N2T_FLAG_COMPRESSED_ZSTD)) {
        const uint8_t *p = *payload;
        n2t_bytes base = {0};
        size_t header = 4;
        if (h->flags & N2T_FLAG_ZSTD_PREFIX) {
            n2t_frame_commit commit;
            header += 8;
            if (*len <= header || !c->prefix_acked || h->target_id != c->prefix_stream ||
                n2t_decode_frame_commit(&commit, p + 4, 8) != 8 || commit.sequence != c->prefix_seq)
                return -EPROTO;
            base = (n2t_bytes){c->prefix.data, c->prefix.len};
        }
        if (*len <= header) return -EPROTO;
        uint32_t raw = p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
        if (raw < 4) return -EPROTO;
        int result = n2t_buf_reserve(&c->draw, raw);
        if (result < 0) return result;
        result = n2t_decompress_zstd_prefix(c->draw.data, raw, p + header, *len - header, base);
        if (result == -ENOMEM) return result;
        n2t_draw_list list;
        if (result != (int)raw || n2t_decode_draw_list(&list, c->draw.data, raw) != result)
            return -EPROTO;
        *payload = c->draw.data;
        *len = h->payload_len = raw;
        h->flags &= ~(N2T_FLAG_COMPRESSED_ZSTD | N2T_FLAG_ZSTD_PREFIX);
    }
    if ((c->info.caps & N2T_CAP_ZSTD_PREFIX) &&
        (h->opcode == N2T_OP_DRAW_LIST || h->opcode == N2T_OP_FRAME_COMMIT ||
         h->opcode == N2T_OP_SURFACE_CONFIGURE || h->opcode == N2T_OP_SURFACE_DESTROY)) {
        unsigned i = 0;
        while (i < c->draw_count && c->pending_draws[i] != h->target_id) ++i;
        bool pending = i < c->draw_count;
        if (h->opcode == N2T_OP_DRAW_LIST) {
            /* Only the first draw per stream can supply the connection's prefix. */
            c->prefix_stream = h->target_id;
            c->prefix_seq = 0;
            c->prefix_acked = false;
            n2t_buf_clear(&c->prefix);
            if (!pending) {
                if (i == sizeof c->pending_draws / sizeof *c->pending_draws) return -E2BIG;
                rc = n2t_buf_write(&c->prefix, *payload, *len);
                if (rc < 0) return rc;
                c->pending_draws[c->draw_count++] = h->target_id;
            }
        } else {
            if (pending) c->pending_draws[i] = c->pending_draws[--c->draw_count];
            if (h->target_id == c->prefix_stream) {
                c->prefix_acked = false;
                if (h->opcode == N2T_OP_FRAME_COMMIT) {
                    n2t_frame_commit commit;
                    if (n2t_decode_frame_commit(&commit, *payload, *len) != (int)*len)
                        return -EPROTO;
                    c->prefix_seq = pending && c->prefix.len ? commit.sequence : 0;
                } else {
                    c->prefix_stream = 0;
                    c->prefix_seq = 0;
                }
            }
        }
    }
    if (h->opcode >= N2T_OP_DESKTOP_OUTPUT_SIZE && h->opcode != N2T_OP_DESKTOP_RESULT) {
        uint64_t cap;
        switch (h->opcode) {
        case N2T_OP_DESKTOP_EVENT: cap = N2T_CAP_DESKTOP_LAYOUT; break;
        case N2T_OP_DESKTOP_SCENE: cap = N2T_CAP_DESKTOP_OUTPUT; break;
        case N2T_OP_INPUT_SOURCE:
        case N2T_OP_TEXT_EDITING: cap = N2T_CAP_INPUT_CONTEXT; break;
        default: return -EPROTO;
        }
        if (h->flags || !(c->info.caps & cap) || !!h->target_id != (cap == N2T_CAP_INPUT_CONTEXT))
            return -EPROTO;
    } else if (h->opcode >= N2T_OP_MGMT_ERROR && match_reply(c, h, *payload, *len))
        return -EPROTO;
    *fd = c->received;
    c->received = -1;
    return 1;
}

static int queue_request(n2t_client *c, uint16_t op, const uint8_t *buf, int len)
{
    if (!c) return -EINVAL;
    if (len < 0) return len;
    n2t_request r = {0};
    if (op == N2T_OP_DESKTOP_OUTPUT_SIZE || op == N2T_OP_DESKTOP_INPUT)
        return c->info.caps & N2T_CAP_DESKTOP_OUTPUT ? queue(c, op, 0, 0, buf, len) : -ENOTSUP;
    if (op >= N2T_OP_DESKTOP_SET_LAYOUT && op <= N2T_OP_DESKTOP_CLEAR_OVERLAY) {
        r.caps = N2T_CAP_DESKTOP_LAYOUT;
        r.reply = N2T_OP_DESKTOP_RESULT;
        r.id = buf[0] | (uint32_t)buf[1] << 8 | (uint32_t)buf[2] << 16 | (uint32_t)buf[3] << 24;
    } else if (decode_request(&r, op, buf, len))
        return -EINVAL;
    if (r.id <= c->last_request) return -EINVAL;
    if ((c->info.caps & r.caps) != r.caps) return -ENOTSUP;
    if (c->count == sizeof c->pending / sizeof *c->pending) return -EAGAIN;
    int rc = queue(c, op, 0, 0, buf, len);
    if (!rc) {
        c->last_request = r.id;
        struct pending_request *pending = &c->pending[c->count++];
        *pending = (struct pending_request){.id = r.id, .op = op, .reply = r.reply,
                                             .session = r.session};
        if (r.session) memcpy(pending->uuid, r.launch.data, 16);
        if (op == N2T_OP_SESSION_WATCH) pending->enable = r.body.session_watch.enable;
        if (op == N2T_OP_SESSION_LAUNCH) pending->mode = r.body.session_launch.mode;
        if (op == N2T_OP_SESSION_ATTACH_MANAGED) pending->mode = r.body.session_attach_managed.mode;
        if (op == N2T_OP_SESSION_RENEW) pending->mode = r.body.session_renew.mode;
    }
    return rc;
}

/* Generated encoders return -ENOBUFS before touching short buffers.
 * Keep small messages on the stack and grow only for variable fields. */
#define SEND(type, op, id, flags, msg)                                                             \
    do {                                                                                           \
        uint8_t small[128], *buf = small;                                                          \
        size_t cap = sizeof small;                                                                 \
        int count;                                                                                 \
        while ((count = n2t_encode_##type(buf, cap, (msg))) == -ENOBUFS &&                         \
               cap < N2T_MAX_PAYLOAD_LEN) {                                                        \
            if (buf != small) free(buf);                                                           \
            cap *= 2;                                                                              \
            buf = malloc(cap);                                                                     \
            if (!buf) return -ENOMEM;                                                              \
        }                                                                                          \
        int result = N2T_OP_##op >= N2T_OP_MGMT_ERROR                                             \
                         ? queue_request(c, N2T_OP_##op, buf, count)                              \
                         : queue(c, N2T_OP_##op, flags, id, buf, count);                          \
        if (buf != small) free(buf);                                                               \
        return result;                                                                             \
    } while (0)

/* These four targeted messages contain length-prefixed slices. After the
 * encoder validates the slices and reports ENOBUFS, encoding empty slices
 * gives the exact fixed cost without duplicating the wire layout here.
 * Only raster accepts flags, already checked by send_raster_tile. */
static int begin_bulk(n2t_client *c, uint16_t op, uint16_t flags, uint32_t id, size_t len,
                      uint8_t **frame)
{
    if (!c) return -EINVAL;
    if (len > c->info.max_payload_len) return -EMSGSIZE;
    if (!id) return -EINVAL;
    n2t_header h = {(uint32_t)len, op, flags, id};
    uint8_t header[N2T_HEADER_SIZE];
    int rc = n2t_encode_header(header, sizeof header, &h);
    if (rc < 0) return rc;
    size_t size = sizeof header + len;
    if (c->ws || c->encrypted) {
        *frame = malloc(size);
        if (!*frame) return -ENOMEM;
    } else {
        n2t_buf *out = &c->tx.buf;
        rc = n2t_buf_reserve(out, size);
        if (rc < 0) return rc;
        *frame = out->data + out->off + out->len;
    }
    memcpy(*frame, header, sizeof header);
    return 0;
}

/* Publish only a complete encoding. Wrapped transports need separate
 * plaintext while masking or sealing into the output queue. */
static int end_bulk(n2t_client *c, uint8_t *frame, size_t len, int count)
{
    int rc = count < 0 ? count : (size_t)count == len ? 0 : -EPROTO;
    size_t size = N2T_HEADER_SIZE + len;
    if (!c->ws && !c->encrypted) {
        if (!rc) c->tx.buf.len += size;
        return rc;
    }
    if (!rc)
        rc = c->ws ? queue_ws(c, N2T_WS_BINARY, frame, size) : queue_encrypted(c, frame, size);
    free(frame);
    return rc;
}

#define SEND_BULK(type, op, id, flags, msg, variable)                                              \
    do {                                                                                           \
        uint8_t small[128], *frame;                                                                \
        int count = n2t_encode_##type(small, sizeof small, (msg));                                 \
        if (count != -ENOBUFS) return queue(c, N2T_OP_##op, flags, id, small, count);              \
        int fixed = n2t_encode_##type(small, sizeof small, &(n2t_##type){0});                      \
        if (fixed < 0) return fixed;                                                               \
        size_t size = (size_t)fixed + (variable);                                                  \
        int rc = begin_bulk(c, N2T_OP_##op, flags, id, size, &frame);                              \
        if (rc < 0) return rc;                                                                     \
        count = n2t_encode_##type(frame + N2T_HEADER_SIZE, size, (msg));                           \
        return end_bulk(c, frame, size, count);                                                    \
    } while (0)

static n2t_string string(const char *s)
{
    /* A missing argument yields an invalid slice for the generated encoder. */
    return (n2t_string){s, s ? (uint32_t)strnlen(s, N2T_MAX_PAYLOAD_LEN + 1) : 1};
}

static int hello(n2t_client *c, enum n2t_client_role role, uint64_t caps, const char *name)
{
    n2t_hello m = {N2T_MAGIC_U32, N2T_VERSION_MAJOR, N2T_VERSION_MINOR, caps, role, string(name)};
    SEND(hello, HELLO, 0, 0, &m);
}

static int capabilities(n2t_client *c, uint64_t caps)
{
    n2t_capabilities m = {caps, N2T_MAX_PAYLOAD_LEN};
    SEND(capabilities, CAPABILITIES, 0, 0, &m);
}

static int expect(n2t_client *c, int64_t end, uint16_t op, const uint8_t **data, size_t *len)
{
    int rc = n2t_client_step(c, remaining(end));
    if (rc <= 0) return rc ? rc : -ETIMEDOUT;
    n2t_header h;
    int fd;
    rc = n2t_client_poll_frame(c, &h, data, len, &fd);
    if (fd >= 0) close(fd);
    if (rc != 1 || h.opcode != op || h.flags || h.target_id) return -EPROTO;
    return 0;
}

int n2t_client_handshake(n2t_client *c, enum n2t_client_role role, uint64_t caps, const char *name)
{
    if (!c || !name || role < N2T_CLIENT_ROLE_PLUGIN || role > N2T_CLIENT_ROLE_ADMIN)
        return -EINVAL;
    if (c->info.client_id) return -EALREADY;
    if (role == N2T_CLIENT_ROLE_ADMIN)
        caps &= ~(uint64_t)N2T_CAP_SCROLL_GESTURES;
    if (role != N2T_CLIENT_ROLE_VIEWER && role != N2T_CLIENT_ROLE_SPECTATOR)
        caps &= ~(uint64_t)(N2T_CAP_REMOTE_REPLAY | N2T_CAP_DRAW_ZSTD | N2T_CAP_ZSTD_PREFIX);
    if (!c->local) caps &= ~(uint64_t)N2T_CAP_SHM;
    if ((caps & N2T_CAP_SHM_REPLAY) &&
        (!(caps & N2T_CAP_SHM) || (caps & N2T_CAP_REMOTE_REPLAY) || c->ws || c->encrypted ||
         (role != N2T_CLIENT_ROLE_VIEWER && role != N2T_CLIENT_ROLE_SPECTATOR) ||
         !n2t_transport_same_user(c->transport)))
        caps &= ~(uint64_t)N2T_CAP_SHM_REPLAY;
    uint64_t replay_base = N2T_CAP_REMOTE_REPLAY | N2T_CAP_RASTER_TILE;
    if (role != N2T_CLIENT_ROLE_VIEWER || (caps & replay_base) != replay_base)
        caps &= ~(uint64_t)N2T_CAP_H264;
    if ((role != N2T_CLIENT_ROLE_VIEWER && role != N2T_CLIENT_ROLE_SPECTATOR) ||
        (caps & replay_base) != replay_base)
        caps &= ~(uint64_t)N2T_CAP_RGB8_REPLAY;
    uint64_t gpu_base = N2T_CAP_SHM | (role == N2T_CLIENT_ROLE_PLUGIN
                                      ? N2T_CAP_VISIBILITY | N2T_CAP_GPU_REPAIR
                                      : N2T_CAP_SHM_REPLAY);
    if ((caps & N2T_CAP_GPU_LINK) &&
        ((caps & gpu_base) != gpu_base || (caps & N2T_CAP_REMOTE_REPLAY) ||
         (role != N2T_CLIENT_ROLE_PLUGIN && role != N2T_CLIENT_ROLE_VIEWER) ||
         !n2t_transport_same_user(c->transport)))
        caps &= ~(uint64_t)N2T_CAP_GPU_LINK;
    if (role != N2T_CLIENT_ROLE_PLUGIN || !(caps & N2T_CAP_GPU_LINK))
        caps &= ~(uint64_t)N2T_CAP_GPU_REPAIR;
    if (role != N2T_CLIENT_ROLE_ADMIN && role != N2T_CLIENT_ROLE_PLUGIN)
        caps &= ~(uint64_t)(N2T_CAP_SESSION_MANAGE | N2T_CAP_SESSION_LAUNCH | N2T_CAP_CATALOG |
                            N2T_CAP_TERM_AUTOMATION);
    if (role != N2T_CLIENT_ROLE_VIEWER && role != N2T_CLIENT_ROLE_PLUGIN)
        caps &= ~(uint64_t)N2T_CAP_KEYMAP;
    int64_t end = deadline(SETUP_MS);
    int rc = hello(c, role, caps, name);
    const uint8_t *data;
    size_t len;
    if (!rc) rc = expect(c, end, N2T_OP_HELLO_ACK, &data, &len);
    if (rc < 0) return rc;
    n2t_hello_ack ack;
    uint64_t render = N2T_CAP_DRAW_LIST | N2T_CAP_RASTER_TILE | N2T_CAP_COMPOSE;
    uint64_t draw_zstd = N2T_CAP_DRAW_LIST | N2T_CAP_ZSTD | N2T_CAP_DRAW_ZSTD;
    if (n2t_decode_hello_ack(&ack, data, len) != (int)len || !ack.client_id ||
        ((ack.caps & (N2T_CAP_H264 | N2T_CAP_RGB8_REPLAY)) &&
         (ack.minor < 2 || (ack.caps & replay_base) != replay_base)) ||
        ((ack.caps & N2T_CAP_GPU_REPAIR) && !(ack.caps & N2T_CAP_GPU_LINK)) ||
        ((ack.caps & N2T_CAP_GPU_LINK) && (ack.caps & gpu_base) != gpu_base) ||
        ((ack.caps & N2T_CAP_SHM_REPLAY) && !(ack.caps & N2T_CAP_SHM)) ||
        ((ack.caps & (N2T_CAP_DRAW_ZSTD | N2T_CAP_ZSTD_PREFIX)) &&
         (ack.caps & draw_zstd) != draw_zstd) ||
        ((ack.caps & N2T_CAP_DESKTOP_OUTPUT) &&
         ((role != N2T_CLIENT_ROLE_VIEWER && role != N2T_CLIENT_ROLE_SPECTATOR) ||
          (ack.caps & render) != render)) ||
        ((ack.caps & (N2T_CAP_INPUT_CONTEXT | N2T_CAP_VISIBILITY | N2T_CAP_DESKTOP_LAYOUT)) &&
         role != N2T_CLIENT_ROLE_PLUGIN) ||
        (ack.minor < 2 && (ack.caps & (N2T_CAP_DESKTOP_OUTPUT | N2T_CAP_DESKTOP_LAYOUT |
                                      N2T_CAP_INPUT_CONTEXT | N2T_CAP_VISIBILITY | N2T_CAP_GPU_LINK |
                                      N2T_CAP_TERM_AUTOMATION))) ||
        (!ack.minor && (ack.caps & N2T_MANAGEMENT_CAPS)) ||
        ((ack.caps & N2T_CAP_SESSION_WATCH) && !(ack.caps & N2T_CAP_SESSION_LIST)) ||
        ((ack.caps & N2T_CAP_SESSION_LAUNCH) && !(ack.caps & N2T_CAP_SESSION_VIEW)) ||
        ack.major != N2T_VERSION_MAJOR || ack.minor > N2T_VERSION_MINOR ||
        (ack.caps & ~caps) || ack.role != role)
        return -EPROTO;

    rc = capabilities(c, ack.caps);
    if (!rc) rc = n2t_client_flush(c, remaining(end));
    if (!rc) rc = expect(c, end, N2T_OP_CAPABILITIES, &data, &len);
    if (rc < 0) return rc;
    n2t_capabilities peer;
    if (n2t_decode_capabilities(&peer, data, len) != (int)len || peer.caps != ack.caps ||
        peer.max_payload_len < 10 ||
        ((ack.caps & N2T_MANAGEMENT_CAPS) && peer.max_payload_len < 256) ||
        ((ack.caps & (N2T_CAP_DESKTOP_OUTPUT | N2T_CAP_DESKTOP_LAYOUT)) &&
         peer.max_payload_len < 65536) ||
        ((ack.caps & N2T_CAP_INPUT_CONTEXT) && peer.max_payload_len < 14) ||
        ((ack.caps & N2T_CAP_KEYMAP) && peer.max_payload_len < N2T_LAYOUT_BYTES + 4) ||
        ((ack.caps & N2T_CAP_POINTER_SOURCE) && peer.max_payload_len < PRESENCE_MIN_BYTES))
        return -EPROTO;
    c->info.minor = ack.minor;
    c->info.client_id = ack.client_id;
    c->info.caps = ack.caps;
    c->info.role = ack.role;
    if (peer.max_payload_len < c->info.max_payload_len)
        c->info.max_payload_len = peer.max_payload_len;
    n2t_buf_init(&c->draw, c->info.max_payload_len);
    n2t_buf_init(&c->prefix, c->info.max_payload_len);
    return 0;
}

int n2t_client_catalog_list(n2t_client *c, const n2t_catalog_list *request)
{
    SEND(catalog_list, CATALOG_LIST, 0, 0, request);
}

int n2t_client_catalog_refresh(n2t_client *c, const n2t_catalog_refresh *request)
{
    SEND(catalog_refresh, CATALOG_REFRESH, 0, 0, request);
}

int n2t_client_session_launch(n2t_client *c, const n2t_session_launch *request)
{
    SEND(session_launch, SESSION_LAUNCH, 0, 0, request);
}

int n2t_client_session_list_managed(n2t_client *c, const n2t_session_list_managed *request)
{
    SEND(session_list_managed, SESSION_LIST_MANAGED, 0, 0, request);
}

int n2t_client_session_capture(n2t_client *c, const n2t_session_capture *request)
{
    SEND(session_capture, SESSION_CAPTURE, 0, 0, request);
}

int n2t_client_term_capture_reply(n2t_client *c, uint32_t surface, const n2t_term_capture_reply *reply)
{
    SEND(term_capture_reply, TERM_CAPTURE_REPLY, surface, 0, reply);
}

int n2t_client_term_exit(n2t_client *c, uint32_t surface, const n2t_term_exit *status)
{
    SEND(term_exit, TERM_EXIT, surface, 0, status);
}

int n2t_client_session_watch(n2t_client *c, const n2t_session_watch *request)
{
    SEND(session_watch, SESSION_WATCH, 0, 0, request);
}

int n2t_client_session_attach_managed(n2t_client *c, const n2t_session_attach_managed *request)
{
    SEND(session_attach_managed, SESSION_ATTACH_MANAGED, 0, 0, request);
}

int n2t_client_session_renew(n2t_client *c, const n2t_session_renew *request)
{
    SEND(session_renew, SESSION_RENEW, 0, 0, request);
}

int n2t_client_session_release(n2t_client *c, const n2t_session_release *request)
{
    SEND(session_release, SESSION_RELEASE, 0, 0, request);
}

int n2t_client_session_rename(n2t_client *c, const n2t_session_rename *request)
{
    SEND(session_rename, SESSION_RENAME, 0, 0, request);
}

int n2t_client_session_set_persist(n2t_client *c, const n2t_session_set_persist *request)
{
    SEND(session_set_persist, SESSION_SET_PERSIST, 0, 0, request);
}

int n2t_client_session_stop(n2t_client *c, const n2t_session_stop *request)
{
    SEND(session_stop, SESSION_STOP, 0, 0, request);
}

int n2t_client_session_history_get(n2t_client *c, const n2t_session_history_get *request)
{
    SEND(session_history_get, SESSION_HISTORY_GET, 0, 0, request);
}

int n2t_client_session_continue(n2t_client *c, const n2t_session_continue *request)
{
    SEND(session_continue, SESSION_CONTINUE, 0, 0, request);
}

int n2t_client_ping(n2t_client *c, uint64_t nonce)
{
    SEND(ping, PING, 0, 0, &(n2t_ping){nonce});
}

int n2t_client_session_create(n2t_client *c, const char *name)
{
    n2t_session_create m = {0, string(name)};
    SEND(session_create, SESSION_CREATE, 0, 0, &m);
}

int n2t_client_session_list(n2t_client *c) { return queue(c, N2T_OP_SESSION_LIST, 0, 0, NULL, 0); }

int n2t_client_session_attach(n2t_client *c, uint32_t id, bool read_only)
{
    n2t_session_attach m = {read_only};
    SEND(session_attach, SESSION_ATTACH, id, 0, &m);
}

int n2t_client_session_detach(n2t_client *c, uint32_t id)
{
    return queue(c, N2T_OP_SESSION_DETACH, 0, id, NULL, 0);
}

int n2t_client_surface_create(n2t_client *c, uint32_t id, uint32_t w, uint32_t h, float scale)
{
    n2t_surface_create m = {0, w, h, scale};
    SEND(surface_create, SURFACE_CREATE, id, 0, &m);
}

int n2t_client_surface_destroy(n2t_client *c, uint32_t id)
{
    return queue(c, N2T_OP_SURFACE_DESTROY, 0, id, NULL, 0);
}

int n2t_client_surface_attach(n2t_client *c, uint32_t id)
{
    return queue(c, N2T_OP_SURFACE_ATTACH, 0, id, NULL, 0);
}

int n2t_client_surface_detach(n2t_client *c, uint32_t id)
{
    return queue(c, N2T_OP_SURFACE_DETACH, 0, id, NULL, 0);
}

int n2t_client_surface_title(n2t_client *c, uint32_t id, const char *title)
{
    n2t_surface_title m = {string(title)};
    SEND(surface_title, SURFACE_TITLE, id, 0, &m);
}

int n2t_client_send_draw_list(n2t_client *c, uint32_t id, n2t_draw_builder *builder)
{
    n2t_bytes data;
    int rc = n2t_draw_builder_finish(builder, &data);
    return rc < 0 ? rc : queue(c, N2T_OP_DRAW_LIST, 0, id, data.data, data.len);
}

static int raster(n2t_client *c, uint32_t id, const n2t_raster_tile *tile, uint16_t flags)
{
    SEND_BULK(raster_tile, RASTER_TILE, id, flags, tile, tile->pixels.len);
}

int n2t_client_send_raster_tile(n2t_client *c, uint32_t id, const n2t_raster_tile *tile,
                                uint16_t flags)
{
    if (!c || !tile || !tile->pixels.data || !tile->pixels.len ||
        (uint64_t)tile->stride * tile->h != tile->pixels.len)
        return -EINVAL;
    size_t len = tile->pixels.len;
    if (len > c->info.max_payload_len) return -EMSGSIZE;
    if (!flags) return raster(c, id, tile, 0);
    uint64_t cap;
    if (flags == N2T_FLAG_COMPRESSED_LZ4)
        cap = N2T_CAP_LZ4;
    else if (flags == N2T_FLAG_COMPRESSED_ZSTD)
        cap = N2T_CAP_ZSTD;
    else
        return -EINVAL;
    if (c->info.client_id && !(c->info.caps & cap)) return raster(c, id, tile, 0);

    uint8_t *buf = malloc(len);
    if (!buf) return -ENOMEM;
    int n = n2t_raster_compress(flags, buf, len, tile->pixels.data, len);
    int rc;
    if (n == -ENOBUFS || n == (int)len)
        rc = raster(c, id, tile, 0);
    else if (n < 0)
        rc = n;
    else {
        n2t_raster_tile compressed = *tile;
        compressed.pixels = (n2t_bytes){buf, (uint32_t)n};
        rc = raster(c, id, &compressed, flags);
    }
    free(buf);
    return rc;
}

int n2t_client_send_shm_attach(n2t_client *c, uint32_t id, const n2t_shm_attach *attach, int fd)
{
    if (!c || !attach || fd < 0) return -EINVAL;
    if (!c->local || (c->info.client_id && !(c->info.caps & N2T_CAP_SHM))) return -ENOTSUP;
    struct descriptor *item = calloc(1, sizeof *item);
    if (!item) return -ENOMEM;
    item->fd = fcntl(fd, F_DUPFD_CLOEXEC, 0);
    if (item->fd < 0) {
        int rc = -errno;
        free(item);
        return rc;
    }
    uint8_t buf[64];
    int n = n2t_encode_shm_attach(buf, sizeof buf, attach);
    int rc = queue(c, N2T_OP_SHM_ATTACH, N2T_FLAG_HAS_FD, id, buf, n);
    if (rc < 0) {
        close(item->fd);
        free(item);
        return rc;
    }
    item->position = c->sent + c->tx.buf.len;
    if (c->last)
        c->last->next = item;
    else
        c->first = item;
    c->last = item;
    return 0;
}

int n2t_client_send_shm_damage(n2t_client *c, uint32_t id, const n2t_shm_damage *damage)
{
    SEND(shm_damage, SHM_DAMAGE, id, 0, damage);
}

int n2t_client_send_shm_release(n2t_client *c, uint32_t id, uint32_t buffer_id)
{
    n2t_shm_release m = {buffer_id};
    SEND(shm_release, SHM_RELEASE, id, 0, &m);
}

int n2t_client_gpu_retired(n2t_client *c, uint32_t id, uint32_t link_id)
{
    if (!c || !id || !link_id || !(c->info.caps & N2T_CAP_GPU_REPAIR)) return -EINVAL;
    n2t_gpu_retired m = {link_id};
    SEND(gpu_retired, GPU_RETIRED, id, 0, &m);
}

int n2t_client_h264_failed(n2t_client *c, uint32_t id, uint64_t seq, uint32_t width, uint32_t height)
{
    if (!c || !id || !seq || !width || !height || !(c->info.caps & N2T_CAP_H264)) return -EINVAL;
    n2t_h264_failed m = {seq, width, height};
    SEND(h264_failed, H264_FAILED, id, 0, &m);
}

int n2t_client_frame_commit(n2t_client *c, uint32_t id, uint64_t seq)
{
    n2t_frame_commit m = {seq};
    SEND(frame_commit, FRAME_COMMIT, id, N2T_FLAG_END_OF_FRAME, &m);
}

int n2t_client_frame_ack(n2t_client *c, uint32_t id, uint64_t seq, uint32_t max_in_flight)
{
    n2t_frame_ack m = {seq, max_in_flight};
    uint8_t buf[12];
    int len = n2t_encode_frame_ack(buf, sizeof buf, &m);
    int rc = queue(c, N2T_OP_FRAME_ACK, 0, id, buf, len);
    if (!rc && seq && id == c->prefix_stream && seq == c->prefix_seq)
        c->prefix_acked = true;
    return rc;
}

int n2t_client_send_keymap(n2t_client *c, uint32_t id, const n2t_keymap *map)
{
    SEND(keymap, KEYMAP, id, 0, map);
}

int n2t_client_send_key(n2t_client *c, uint32_t id, const n2t_key_event *key)
{
    SEND(key_event, KEY_EVENT, id, 0, key);
}

int n2t_client_send_text(n2t_client *c, uint32_t id, const char *text)
{
    n2t_text_input m = {string(text)};
    SEND_BULK(text_input, TEXT_INPUT, id, 0, &m, m.text.len);
}

int n2t_client_send_pointer(n2t_client *c, uint32_t id, const n2t_pointer_event *pointer)
{
    SEND(pointer_event, POINTER_EVENT, id, 0, pointer);
}

int n2t_client_send_scroll(n2t_client *c, uint32_t id, const n2t_scroll_event *scroll)
{
    SEND(scroll_event, SCROLL_EVENT, id, 0, scroll);
}

int n2t_client_send_resize(n2t_client *c, uint32_t id, uint32_t w, uint32_t h, float scale)
{
    n2t_resize_event m = {w, h, scale};
    SEND(resize_event, RESIZE_EVENT, id, 0, &m);
}

int n2t_client_send_focus(n2t_client *c, uint32_t id, bool focused)
{
    n2t_focus_event m = {focused};
    SEND(focus_event, FOCUS_EVENT, id, 0, &m);
}

int n2t_client_clipboard_set(n2t_client *c, uint32_t id, const char *mime, n2t_bytes data)
{
    n2t_clipboard_set m = {string(mime), data};
    SEND_BULK(clipboard_set, CLIPBOARD_SET, id, 0, &m, m.mime.len + data.len);
}

int n2t_client_clipboard_get(n2t_client *c, uint32_t id, const char *mime)
{
    n2t_clipboard_get m = {string(mime)};
    SEND(clipboard_get, CLIPBOARD_GET, id, 0, &m);
}

int n2t_client_compose_embed(n2t_client *c, uint32_t id, const n2t_compose_embed *embed)
{
    SEND(compose_embed, COMPOSE_EMBED, id, 0, embed);
}

int n2t_client_compose_remove(n2t_client *c, uint32_t id, uint32_t child)
{
    n2t_compose_remove m = {child};
    SEND(compose_remove, COMPOSE_REMOVE, id, 0, &m);
}

int n2t_client_set_share_policy(n2t_client *c, uint32_t id, bool read_only,
                                enum n2t_resize_policy policy)
{
    n2t_share_policy m = {read_only, policy};
    SEND(share_policy, SHARE_POLICY, id, 0, &m);
}

int n2t_client_send_cursor_presence(n2t_client *c, uint32_t id, const n2t_cursor_presence *presence)
{
    if (!c || !id || !presence) return -EINVAL;
    /* The server derives presence from n2t_client_send_pointer(). */
    return -ENOTSUP;
}

int n2t_client_event_subscribe(n2t_client *c, uint32_t id, const char *topic)
{
    n2t_event_subscribe m = {string(topic)};
    SEND(event_subscribe, EVENT_SUBSCRIBE, id, 0, &m);
}

int n2t_client_event_unsubscribe(n2t_client *c, uint32_t id, const char *topic)
{
    n2t_event_unsubscribe m = {string(topic)};
    SEND(event_unsubscribe, EVENT_UNSUBSCRIBE, id, 0, &m);
}

int n2t_client_event_publish(n2t_client *c, uint32_t id, const char *topic, n2t_bytes payload)
{
    n2t_event_publish m = {string(topic), payload};
    SEND_BULK(event_publish, EVENT_PUBLISH, id, 0, &m, m.topic.len + payload.len);
}

int n2t_client_desktop_output_size(n2t_client *c, const n2t_desktop_output_size *msg)
{
    SEND(desktop_output_size, DESKTOP_OUTPUT_SIZE, 0, 0, msg);
}

int n2t_client_desktop_set_layout(n2t_client *c, const n2t_desktop_set_layout *msg)
{
    SEND(desktop_set_layout, DESKTOP_SET_LAYOUT, 0, 0, msg);
}

int n2t_client_desktop_place(n2t_client *c, const n2t_desktop_place *msg)
{
    SEND(desktop_place, DESKTOP_PLACE, 0, 0, msg);
}

int n2t_client_desktop_set_focus(n2t_client *c, const n2t_desktop_set_focus *msg)
{
    SEND(desktop_set_focus, DESKTOP_SET_FOCUS, 0, 0, msg);
}

int n2t_client_desktop_clear_overlay(n2t_client *c, const n2t_desktop_clear_overlay *msg)
{
    SEND(desktop_clear_overlay, DESKTOP_CLEAR_OVERLAY, 0, 0, msg);
}

int n2t_client_desktop_input(n2t_client *c, const n2t_desktop_input *msg)
{
    SEND(desktop_input, DESKTOP_INPUT, 0, 0, msg);
}
