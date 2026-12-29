#define _GNU_SOURCE
#include <sys/socket.h>
#include "n2t_client.c" /* Exercise the private HTTP exchange without TCP or a peer thread. */
#undef NDEBUG
#include <assert.h>

static struct {
    int reads, polls, writes, recvs, peeks, peek_bytes, blocked, written;
} io;

ssize_t __real_writev(int, const struct iovec *, int);
ssize_t __wrap_writev(int fd, const struct iovec *v, int n)
{
    assert(n == 1);
    struct iovec part = *v;
    if (part.iov_len > 1024) part.iov_len = 1024;
    io.writes++;
    ssize_t rc = __real_writev(fd, &part, 1);
    if (rc < 0 && errno == EAGAIN) io.blocked++;
    if (rc > 0) io.written += (int)rc;
    return rc;
}

ssize_t __real_recv(int, void *, size_t, int);
ssize_t __wrap_recv(int fd, void *buf, size_t size, int flags)
{
    io.recvs++;
    ssize_t n = __real_recv(fd, buf, size, flags);
    if (flags & MSG_PEEK) {
        io.peeks++;
        if (n > 0) io.peek_bytes += (int)n;
    }
    return n;
}

int __real_poll(struct pollfd *, nfds_t, int);
int __wrap_poll(struct pollfd *p, nfds_t n, int ms)
{
    io.polls++;
    return __real_poll(p, n, ms);
}

ssize_t __real_readv(int, const struct iovec *, int);
ssize_t __wrap_readv(int fd, const struct iovec *v, int n)
{
    io.reads++;
    return __real_readv(fd, v, n);
}

static int64_t ns(void)
{
    struct timespec t;
    assert(clock_gettime(CLOCK_MONOTONIC, &t) == 0);
    return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}

static void report(const char *name, const char *status, int64_t elapsed, size_t bytes,
                   n2t_client *c)
{
    printf("%s %s %lld %zu %d %d %d %d %d %d %d %d %d\n", name, status,
           (long long)elapsed, bytes, io.reads, io.polls, io.writes, io.recvs, io.peeks,
           io.peek_bytes, io.blocked, io.written, n2t_client_want_write(c));
}

enum transport { STDIO_SOCKET, STDIO_PIPE };

static void trial(const char *name, enum transport transport, int count)
{
    n2t_transport *a, *b;
    if (transport == STDIO_PIPE) {
        int in[2], out[2];
        assert(!pipe(in) && !pipe(out));
        a = n2t_transport_stdio_open(in[0], out[1]);
        b = n2t_transport_stdio_open(out[0], in[1]);
    } else {
        int pair[2];
        assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
        a = n2t_transport_stdio_open(pair[0], pair[0]);
        b = n2t_transport_stdio_open(pair[1], pair[1]);
    }
    assert(a && b);
    n2t_client *c = n2t_client_from_transport(a);
    assert(c);
    char request[1024], key[25], accept[1024];
    uint8_t reply[N2T_WS_MAX_HTTP], payload[64];
    size_t req_len, bytes;
    if (count < 0) {
        assert(!n2t_ws_build_client_request("localhost", "/", (uint8_t[16]){0}, key,
                                            request, sizeof request, &req_len));
        assert(!n2t_ws_build_accept(key, accept, sizeof accept, &bytes));
        assert(n2t_transport_write(b, accept, bytes) == (ssize_t)bytes);
    } else {
        if (count) {
            char body[65536];
            memset(body, 'a', sizeof body - 1);
            body[sizeof body - 1] = 0;
            assert(!n2t_client_send_text(c, 1, body));
        }
        n2t_key_event event = {4, 0, N2T_KEY_ACTION_PRESS};
        int len = n2t_encode_key_event(payload, sizeof payload, &event);
        assert(len > 0);
        n2t_client *peer = n2t_client_from_transport(b);
        assert(peer && !n2t_client_send_key(peer, 1, &event));
        assert(!n2t_client_flush(peer, 0));
        bytes = N2T_HEADER_SIZE + len;
        /* Keep the peer open without draining the output queue. */
        memset(&io, 0, sizeof io);
        int64_t start = ns();
        int rc = n2t_client_step(c, 10);
        int fd;
        n2t_header h;
        const uint8_t *data;
        size_t size;
        int got = rc == 1 ? n2t_client_poll_frame(c, &h, &data, &size, &fd) : 0;
        int64_t elapsed = ns() - start;
        if (got == 1)
            assert(h.opcode == N2T_OP_KEY_EVENT && h.target_id == 1 && fd == -1 &&
                   size == (size_t)len && !memcmp(data, payload, size));
        const char *status = rc < 0 || got < 0 ? "error" : !rc ? "timeout" :
                             got ? "ok" : "no_delivery";
        report(name, status, elapsed, bytes, c);
        n2t_client_destroy(peer);
        n2t_client_destroy(c);
        return;
    }
    memset(&io, 0, sizeof io);
    int64_t start = ns();
    int rc = exchange(c, request, req_len, reply, sizeof reply, key);
    int64_t elapsed = ns() - start;
    report(name, !rc ? "ok" : rc == -ETIMEDOUT ? "timeout" : "error", elapsed, bytes, c);
    n2t_transport_destroy(b);
    n2t_client_destroy(c);
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    for (int i = 0; i < atoi(argv[1]); ++i) {
        trial("upgrade", STDIO_SOCKET, -1);
        trial("key0", STDIO_SOCKET, 0);
        trial("key64", STDIO_SOCKET, 64);
        trial("pipe64", STDIO_PIPE, 64);
    }
}
