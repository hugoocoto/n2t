/* Exercise public WS setup without a listener. The peer releases a chunk
 * on a read wait after the previous chunk has been consumed. The ready
 * case also responds before the first receive attempt. */
#define _GNU_SOURCE
#include "n2t_client.h"
#include "n2t_ws.h"
#undef NDEBUG
#include <assert.h>
#include <errno.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

static struct {
    int client, peer, polls, reads, recvs, chunks, peek_eagain;
    bool short_read, ready;
    size_t tail, chunk_size, request, header, sent, consumed, frame;
    char response[1024];
    uint8_t pong[N2T_HEADER_SIZE + 8];
} io;

/* Older SDKs called tcp_connect directly. */
n2t_transport *__wrap_n2t_transport_tcp_connect(const char *host, uint16_t port)
{
    assert(!strcmp(host, "localhost") && port == 8080);
    return n2t_transport_stdio_open(io.client, io.client);
}

n2t_transport *__wrap_n2t_transport_tcp_dial(const char *host, uint16_t port, int timeout)
{
    assert(timeout > 0);
    return __wrap_n2t_transport_tcp_connect(host, port);
}

static bool respond(void);

static int prepare_read(int fd)
{
    if (fd == io.client && io.ready && !io.sent && !respond()) {
        errno = EPROTO;
        return -1;
    }
    return 0;
}

ssize_t __real_readv(int, const struct iovec *, int);
ssize_t __wrap_readv(int fd, const struct iovec *v, int n)
{
    if (prepare_read(fd)) return -1;
    /* Leave the last CRLF queued even if a peek saw the whole header. */
    struct iovec part;
    if (io.short_read && io.header > io.consumed + 2) {
        assert(n == 1);
        part = *v;
        size_t limit = io.header - io.consumed - 2;
        if (part.iov_len > limit) part.iov_len = limit;
        v = &part;
    }
    io.reads++;
    ssize_t rc = __real_readv(fd, v, n);
    if (rc > 0) io.consumed += (size_t)rc;
    return rc;
}

ssize_t __real_recv(int, void *, size_t, int);
ssize_t __wrap_recv(int fd, void *buf, size_t size, int flags)
{
    if (prepare_read(fd)) return -1;
    io.recvs++;
    ssize_t rc = __real_recv(fd, buf, size, flags);
    if (rc < 0 && errno == EAGAIN && (flags & MSG_PEEK)) io.peek_eagain++;
    if (rc > 0 && !(flags & MSG_PEEK)) io.consumed += (size_t)rc;
    return rc;
}

static bool respond(void)
{
    if (!io.sent) {
        char request[N2T_WS_MAX_HTTP], key[25];
        size_t used;
        ssize_t n = __real_recv(io.peer, request, sizeof request, MSG_DONTWAIT);
        if (n <= 0 || n2t_ws_parse_upgrade(request, n, key, &used) != N2T_WS_OK ||
            used != (size_t)n) return false;
        io.request = used;
        assert(!n2t_ws_build_accept(key, io.response, sizeof io.response, &io.header));
        n2t_ws_frame f = {true, N2T_WS_BINARY, io.pong, sizeof io.pong};
        assert(!n2t_ws_encode_frame(false, NULL, &f, (uint8_t *)io.response + io.header,
                                    sizeof io.response - io.header, &io.frame));
    }
    if (io.sent >= io.header) return false;
    size_t end = io.header + io.frame;
    if (io.chunk_size && io.sent + io.chunk_size < io.header) {
        end = io.sent + io.chunk_size;
    } else if (!io.sent && io.tail) {
        end = io.header - io.tail;
    }
    size_t len = end - io.sent;
    assert(write(io.peer, io.response + io.sent, len) == (ssize_t)len);
    io.sent = end;
    io.chunks++;
    return true;
}

int __real_poll(struct pollfd *, nfds_t, int);
int __wrap_poll(struct pollfd *p, nfds_t n, int ms)
{
    io.polls++;
    for (nfds_t i = 0; i < n; i++) {
        if (p[i].fd == io.client && (p[i].events & POLLIN) && io.sent == io.consumed &&
            !respond()) {
            errno = EPROTO;
            return -1;
        }
    }
    return __real_poll(p, n, ms);
}

static int64_t ns(void)
{
    struct timespec t;
    assert(!clock_gettime(CLOCK_MONOTONIC, &t));
    return (int64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}

static bool delivered(n2t_client *c)
{
    struct pollfd p = {n2t_client_fd(c), POLLIN, 0};
    n2t_header h;
    const uint8_t *payload;
    size_t size;
    int fd;
    return __real_poll(&p, 1, 0) == 1 && (p.revents & POLLIN) &&
           n2t_client_step(c, 0) == 1 &&
           n2t_client_poll_frame(c, &h, &payload, &size, &fd) == 1 &&
           h.opcode == N2T_OP_PONG && !h.target_id && !h.flags && fd == -1 &&
           size == 8 && !memcmp(payload, io.pong + N2T_HEADER_SIZE, size);
}

static void trial(const char *name, size_t tail, size_t chunk_size, bool short_read)
{
    int pair[2];
    assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
    memset(&io, 0, sizeof io);
    io.client = pair[0];
    io.peer = pair[1];
    io.tail = tail;
    io.chunk_size = chunk_size;
    io.short_read = short_read;
    io.ready = !strcmp(name, "ready");
    n2t_header h = {8, N2T_OP_PONG, 0, 0};
    assert(n2t_encode_header(io.pong, sizeof io.pong, &h) == N2T_HEADER_SIZE);
    assert(n2t_encode_pong(io.pong + N2T_HEADER_SIZE, 8, &(n2t_pong){42}) == 8);
    int64_t start = ns();
    n2t_client *c = n2t_client_connect_uri("ws://localhost:8080/", NULL);
    int error = errno;
    int64_t elapsed = ns() - start;
    int reads = io.reads, recvs = io.recvs, polls = io.polls, peek_eagain = io.peek_eagain;
    size_t consumed = io.consumed;
    const char *status = !c ? (error == ETIMEDOUT ? "timeout" : "error") :
                         consumed == io.header && delivered(c) ? "ok" : "no_delivery";
    printf("%s %s %lld %zu %zu %zu %d %d %d %d %d\n", name, status, (long long)elapsed,
           io.request, io.header, consumed, io.chunks, reads, recvs, polls, peek_eagain);
    n2t_client_destroy(c);
    close(io.peer);
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    for (int i = 0; i < atoi(argv[1]); i++) {
        trial("ready", 0, 0, false);
        trial("whole", 0, 0, false);
        trial("tail1", 1, 0, false);
        trial("tail2", 2, 0, false);
        trial("tail3", 3, 0, false);
        trial("chunks48", 0, 48, false);
        trial("short_read", 0, 0, true);
        trial("bytewise", 0, 1, false);
    }
}
