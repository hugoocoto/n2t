#define _GNU_SOURCE
#include "n2t_shm.h"
#include "n2t_fd_internal.h"
#include "n2t_transport.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <sys/resource.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define CHECK(expr) do {                                                      \
    if (!(expr)) {                                                            \
        fprintf(stderr, "%s:%d: %s failed (errno=%d)\n",                       \
                __FILE__, __LINE__, #expr, errno);                            \
        exit(EXIT_FAILURE);                                                   \
    }                                                                         \
} while (0)

static int fd_count(void)
{
    DIR *dir = opendir("/proc/self/fd");
    if (dir) {
        int count = 0;
        errno = 0;
        while (readdir(dir))
            ++count;
        CHECK(errno == 0);
        CHECK(closedir(dir) == 0);
        return count;
    }
    struct rlimit lim;
    int max = getrlimit(RLIMIT_NOFILE, &lim) == 0 && lim.rlim_cur < 4096
              ? (int)lim.rlim_cur : 4096;
    int count = 0;
    for (int fd = 0; fd < max; ++fd)
        if (fcntl(fd, F_GETFD) >= 0 || errno != EBADF)
            ++count;
    return count;
}

static void check_fd(int fd)
{
    int flags = fcntl(fd, F_GETFL);
    CHECK(flags >= 0 && (flags & O_NONBLOCK));
    flags = fcntl(fd, F_GETFD);
    CHECK(flags >= 0 && (flags & FD_CLOEXEC));
}

static void test_fd_flags(void)
{
    int pair[2];
    CHECK(pipe(pair) == 0);
    CHECK(n2t_configure_pair(pair, 1) == 0);
    check_fd(pair[0]);
    check_fd(pair[1]);
    CHECK(close(pair[1]) == 0);
    int first = pair[0];
    CHECK(n2t_configure_pair(pair, 0) < 0 && errno == EBADF);
    CHECK(fcntl(first, F_GETFD) < 0 && errno == EBADF);
    CHECK(pair[0] == -1 && pair[1] == -1);
}

static void test_shm(void)
{
    n2t_shm original, ro, rw;
    const size_t size = 4096;
    CHECK(n2t_shm_create(0, &original) == -EINVAL);
    CHECK(n2t_shm_create(SIZE_MAX, &original) == -EOVERFLOW);
    CHECK(n2t_shm_create(size, &original) == 0);
    CHECK(original.size == size && original.fd >= 0);
    memset(original.data, 0x53, size);
#ifdef __linux__
    int seals = fcntl(original.fd, F_GET_SEALS);
    CHECK(seals >= 0 && (seals & F_SEAL_SHRINK));
    CHECK(n2t_shm_seal_shrink(original.fd) == 0);
    CHECK(ftruncate(original.fd, size - 1) == -1 && errno == EPERM);

    /* A read-only descriptor also catches accidental PROT_WRITE on attach. */
    char path[64];
    snprintf(path, sizeof path, "/proc/self/fd/%d", original.fd);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
#else
    CHECK(n2t_shm_seal_shrink(original.fd) == -ENOTSUP);
    int fd = dup(original.fd);
#endif
    CHECK(fd >= 0);
    CHECK(n2t_shm_attach(fd, 0, 0, &ro) == -EINVAL);
    CHECK(n2t_shm_attach(fd, SIZE_MAX, 0, &ro) == -EOVERFLOW);
    CHECK(n2t_shm_attach(fd, size + 1, 0, &ro) == -EINVAL);
#ifdef __linux__
    CHECK(n2t_shm_attach(fd, size, 1, &ro) == -EACCES);
#endif
    CHECK(n2t_shm_attach(fd, size, 0, &ro) == 0);
    CHECK(memcmp(ro.data, original.data, size) == 0);
    int copy = dup(original.fd);
    CHECK(copy >= 0 && fcntl(copy, F_GETFD) == 0);
    CHECK(n2t_shm_attach(copy, size, 1, &rw) == 0);
    CHECK(rw.fd == copy && fcntl(copy, F_GETFD) == FD_CLOEXEC);
    int pipefd[2];
    n2t_shm unused;
    CHECK(pipe(pipefd) == 0);
    CHECK(n2t_shm_attach(pipefd[0], 1, 0, &unused) == -EINVAL);
    CHECK(close(pipefd[0]) == 0 && close(pipefd[1]) == 0);
    memset(rw.data, 0xab, size);
    CHECK(((unsigned char *)original.data)[size - 1] == 0xab);
    CHECK(memcmp(ro.data, rw.data, size) == 0);
    n2t_shm_destroy(&ro);
    CHECK(fcntl(fd, F_GETFD) == -1 && errno == EBADF);
    CHECK(ro.fd == -1 && !ro.data && !ro.size);
    n2t_shm_destroy(&ro);
    n2t_shm_destroy(&rw);
    n2t_shm_destroy(&original);
}

static void wait_ready(int fd, short events)
{
    struct pollfd p = { .fd = fd, .events = events };
    CHECK(fd >= 0);
    CHECK(poll(&p, 1, 3000) == 1);
    CHECK(p.revents & (events | POLLHUP));
}

static void expect_data(n2t_transport *t, const char *expected)
{
    char buf[64];
    size_t left = strlen(expected);
    CHECK(left <= sizeof buf);
    while (left) {
        wait_ready(n2t_transport_get_fd(t), POLLIN);
        ssize_t n = n2t_transport_read(t, buf, left);
        if (n <= 0)
            fprintf(stderr, "expect_data read returned %zd (errno=%d)\n", n, errno);
        CHECK(n > 0 && (size_t)n <= left);
        CHECK(memcmp(buf, expected, n) == 0);
        expected += n;
        left -= n;
    }
}

static void exchange(n2t_transport *a, n2t_transport *b, unsigned caps)
{
    char buf[4];
    struct iovec in[] = {{buf, 2}, {buf + 2, 2}};
    struct iovec out[] = {{"pi", 2}, {"ng", 2}};
    CHECK(a && b);
    CHECK(n2t_transport_capabilities(a) == caps);
    CHECK(n2t_transport_capabilities(b) == caps);
    check_fd(n2t_transport_get_fd(a));
    check_fd(n2t_transport_get_write_fd(a));
    check_fd(n2t_transport_get_fd(b));
    check_fd(n2t_transport_get_write_fd(b));
    CHECK(n2t_transport_read(a, buf, sizeof buf) == -EAGAIN);
    CHECK(n2t_transport_readv(b, in, 2) == -EAGAIN);
    CHECK(n2t_transport_writev(a, out, 2) == 4);
    expect_data(b, "ping");
    CHECK(n2t_transport_write(b, "pong", 4) == 4);
    expect_data(a, "pong");
}

static void close_pair(n2t_transport *a, n2t_transport *b)
{
    char c;
    CHECK(n2t_transport_close(a) == 0);
    CHECK(n2t_transport_close(a) == 0);
    CHECK(n2t_transport_get_fd(a) == -EBADF);
    CHECK(n2t_transport_get_write_fd(a) == -EBADF);
    wait_ready(n2t_transport_get_fd(b), POLLIN);
    CHECK(n2t_transport_read(b, &c, 1) == 0);
    n2t_transport_destroy(a);
    n2t_transport_destroy(b);
}

static void test_stdio(void)
{
    int ab[2], ba[2];
    CHECK(pipe(ab) == 0 && pipe(ba) == 0);
    n2t_transport *a = n2t_transport_stdio_open(ba[0], ab[1]);
    n2t_transport *b = n2t_transport_stdio_open(ab[0], ba[1]);
    CHECK(n2t_transport_get_fd(a) == ba[0]);
    CHECK(n2t_transport_get_write_fd(a) == ab[1]);
    CHECK(n2t_transport_get_fd(b) == ab[0]);
    CHECK(n2t_transport_get_write_fd(b) == ba[1]);
    exchange(a, b, N2T_TRANSPORT_CAP_STREAM);
    CHECK(n2t_transport_send_fd(a, ab[1]) == -ENOTSUP);
    char block[4096] = {0};
    ssize_t n;
    do {
        n = n2t_transport_write(a, block, sizeof block);
    } while (n > 0);
    CHECK(n == -EAGAIN);
    CHECK(n2t_transport_close(b) == 0);
    CHECK(n2t_transport_write(a, "x", 1) == -EPIPE);
    close_pair(b, a);
}

/* Fill the local socket without reading, then drain exactly what was queued. */
static void check_backpressure(n2t_transport *a, n2t_transport *b)
{
    char block[4096] = {0};
    struct iovec vec[] = {{block, 1}, {block + 1, sizeof block - 1}};
    size_t queued = 0;
    ssize_t n;
    while ((n = n2t_transport_write(a, block, sizeof block)) > 0)
        queued += (size_t)n;
    CHECK(n == -EAGAIN && queued > 0);
    CHECK(n2t_transport_writev(a, vec, 2) == -EAGAIN);
    while (queued) {
        n = n2t_transport_readv(b, vec, 2);
        CHECK(n > 0 && (size_t)n <= queued);
        queued -= (size_t)n;
    }
    CHECK(n2t_transport_read(b, block, sizeof block) == -EAGAIN);
}

static void local_pair(n2t_transport *a, n2t_transport *b)
{
    exchange(a, b, N2T_TRANSPORT_CAP_STREAM | N2T_TRANSPORT_CAP_LOCAL |
                   N2T_TRANSPORT_CAP_FD_PASSING);
    n2t_shm sent, received;
    int fd;
    CHECK(n2t_transport_recv_fd(b, &fd) == -EAGAIN && fd == -1);
    CHECK(n2t_shm_create(4096, &sent) == 0);
    memset(sent.data, 0x35, sent.size);
    CHECK(n2t_transport_send_fd(a, sent.fd) == 1);
    wait_ready(n2t_transport_get_fd(b), POLLIN);
    CHECK(n2t_transport_recv_fd(b, &fd) == 1);
    CHECK(fd >= 0 && fd != sent.fd);
    int flags = fcntl(fd, F_GETFD);
    CHECK(flags >= 0 && (flags & FD_CLOEXEC));
#ifdef __linux__
    CHECK(n2t_shm_seal_shrink(fd) == 0);
#else
    CHECK(n2t_shm_seal_shrink(fd) == -ENOTSUP);
#endif
    CHECK(n2t_shm_attach(fd, sent.size, 1, &received) == 0);
    CHECK(memcmp(sent.data, received.data, sent.size) == 0);
    memset(received.data, 0x72, received.size);
    CHECK(memcmp(sent.data, received.data, sent.size) == 0);
    n2t_shm_destroy(&received);
    CHECK(fcntl(sent.fd, F_GETFD) >= 0);
    n2t_shm_destroy(&sent);
    CHECK(n2t_transport_write(a, "!", 1) == 1);
    CHECK(n2t_transport_recv_fd(b, &fd) == -EPROTO && fd == -1);
    check_backpressure(a, b);
    close_pair(a, b);
}

static int skipped;

static int sandbox_denied(int rc)
{
    const char *flag = getenv("N2T_ALLOW_SANDBOX_SKIP");
    if ((rc != -EPERM && rc != -EACCES) || !flag || strcmp(flag, "1"))
        return 0;
    skipped = -rc;
    return 1;
}

static void malformed_rights(n2t_transport *a, n2t_transport *b, int fd,
                             size_t count, unsigned char marker, int error)
{
    int fds[16];
    size_t bytes = count * sizeof fd;
    CHECK(count <= sizeof fds / sizeof *fds);
    for (size_t i = 0; i < count; ++i)
        fds[i] = fd;
    union {
        struct cmsghdr align;
        unsigned char data[CMSG_SPACE(sizeof fds)];
    } control = {0};
    struct iovec vec = { &marker, 1 };
    struct msghdr msg = { .msg_iov = &vec, .msg_iovlen = 1,
        .msg_control = control.data, .msg_controllen = CMSG_SPACE(bytes) };
    struct cmsghdr *c = CMSG_FIRSTHDR(&msg);
    c->cmsg_level = SOL_SOCKET;
    c->cmsg_type = SCM_RIGHTS;
    c->cmsg_len = CMSG_LEN(bytes);
    memcpy(CMSG_DATA(c), fds, bytes);
    int before = fd_count(), out = 42;
    CHECK(sendmsg(n2t_transport_get_fd(a), &msg, 0) == 1);
    CHECK(n2t_transport_recv_fd(b, &out) == error && out == -1);
    CHECK(fd_count() == before);
}

/* Caller-supplied sockets do not have the type guarantees of our pairs. */
static void test_unix_import(void)
{
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_DGRAM, 0, pair) < 0) {
        CHECK(sandbox_denied(-errno));
        return;
    }
    errno = 0;
    CHECK(!n2t_transport_unix_from_fd(pair[0]));
    CHECK(errno == EPROTOTYPE || sandbox_denied(-errno));
    CHECK(close(pair[0]) == 0 && close(pair[1]) == 0);
    if (skipped)
        return;

    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, pair) == 0);
    n2t_transport *t = n2t_transport_unix_from_fd(pair[0]);
    if (t) {
        check_fd(pair[0]);
        n2t_transport_destroy(t);
    } else {
        CHECK(sandbox_denied(-errno));
        CHECK(close(pair[0]) == 0);
    }
    CHECK(close(pair[1]) == 0);
}

#ifdef SO_PASSPIDFD
static void test_passpidfd(void)
{
    int pair[2], enabled = 1;
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair) < 0) {
        CHECK(sandbox_denied(-errno));
        return;
    }
    if (setsockopt(pair[1], SOL_SOCKET, SO_PASSPIDFD, &enabled, sizeof enabled) < 0) {
        CHECK(errno == ENOPROTOOPT || errno == EINVAL || sandbox_denied(-errno));
        CHECK(close(pair[0]) == 0 && close(pair[1]) == 0);
        return;
    }
    n2t_transport *b = n2t_transport_unix_from_fd(pair[1]);
    CHECK(b);
    socklen_t len = sizeof enabled;
    CHECK(getsockopt(pair[1], SOL_SOCKET, SO_PASSPIDFD, &enabled, &len) == 0);
    CHECK(!enabled);
    /* A duplicate can re-enable the option after adoption. */
    enabled = 1;
    CHECK(setsockopt(pair[1], SOL_SOCKET, SO_PASSPIDFD, &enabled, sizeof enabled) == 0);
    int before = fd_count(), out = 42;
    CHECK(write(pair[0], "!", 1) == 1);
    CHECK(n2t_transport_recv_fd(b, &out) == -EPROTO && out == -1);
    CHECK(fd_count() == before);
    CHECK(close(pair[0]) == 0);
    n2t_transport_destroy(b);
}
#endif

static void test_socketpair(void)
{
    n2t_transport *a, *b;
    int rc = n2t_transport_socketpair(&a, &b);
    if (sandbox_denied(rc))
        return;
    CHECK(rc == 0);
    int fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
    CHECK(fd >= 0);
    malformed_rights(a, b, fd, 2, 0, -EMSGSIZE);
    /* Exercise truncation on Linux and full-batch cleanup on Darwin. */
    malformed_rights(a, b, fd, 4, 0, -EMSGSIZE);
    malformed_rights(a, b, fd, 16, 0, -EMSGSIZE);
    malformed_rights(a, b, fd, 1, 1, -EPROTO);
    CHECK(n2t_transport_close(b) == 0);
    CHECK(n2t_transport_write(a, "x", 1) == -EPIPE);
    CHECK(n2t_transport_send_fd(a, fd) == -EPIPE);
    CHECK(close(fd) == 0);
    n2t_transport_destroy(a);
    n2t_transport_destroy(b);
    CHECK(n2t_transport_socketpair(&a, &b) == 0);
    local_pair(a, b);
}

static void finish(n2t_transport *client, int listener)
{
    CHECK(client);
    wait_ready(n2t_transport_get_write_fd(client), POLLOUT);
    CHECK(n2t_transport_finish_connect(client) == 0);
    wait_ready(listener, POLLIN);
}

static char socket_path[sizeof(((struct sockaddr_un *)0)->sun_path)];

static void cleanup_socket(void)
{
    if (*socket_path)
        unlink(socket_path);
}

static void test_default_socket_path(void)
{
    char path[N2T_SOCKET_PATH_CAP + 1];
    CHECK(setenv("TMPDIR", "/private/temp/", 1) == 0);
    CHECK(setenv("XDG_RUNTIME_DIR", "/run/user", 1) == 0);
    CHECK(n2t_default_socket_path(path, sizeof path) == 0);
    CHECK(!strcmp(path, "/run/user/n2t.sock"));
    CHECK(n2t_default_socket_path(path, strlen(path)) == -ENAMETOOLONG);

    CHECK(setenv("XDG_RUNTIME_DIR", "", 1) == 0);
#if defined(__APPLE__) || defined(__ANDROID__)
    CHECK(n2t_default_socket_path(path, sizeof path) == 0);
    CHECK(!strcmp(path, "/private/temp/n2t.sock"));
#endif
    CHECK(unsetenv("TMPDIR") == 0);
    char expected[64];
    snprintf(expected, sizeof expected, "/tmp/n2t-%lu.sock", (unsigned long)getuid());
    CHECK(n2t_default_socket_path(path, sizeof path) == 0);
    CHECK(!strcmp(path, expected));

    char dir[N2T_SOCKET_PATH_CAP - sizeof "/n2t.sock" + 2];
    memset(dir, 'x', sizeof dir);
    dir[sizeof dir - 1] = 0;
    CHECK(setenv("XDG_RUNTIME_DIR", dir, 1) == 0);
    CHECK(n2t_default_socket_path(path, sizeof path) == -ENAMETOOLONG);
    dir[sizeof dir - 2] = 0;
    CHECK(setenv("XDG_RUNTIME_DIR", dir, 1) == 0);
    CHECK(n2t_default_socket_path(path, sizeof path) == 0);
    CHECK(strlen(path) == N2T_SOCKET_PATH_CAP - 1);
}

static void test_unix(void)
{
    char path[sizeof(((struct sockaddr_un *)0)->sun_path) + 1];
    memset(path, 'x', sizeof path - 1);
    path[sizeof path - 1] = 0;
    CHECK(n2t_transport_unix_listen(path, 4) == -ENAMETOOLONG);
    CHECK(!n2t_transport_unix_connect(path) && errno == ENAMETOOLONG);

    const char *tmpdir = getenv("TMPDIR");
    if (!tmpdir || !*tmpdir) tmpdir = "/tmp";
    int n = snprintf(socket_path, sizeof socket_path, "%s/n2t-test-XXXXXX.sock", tmpdir);
    CHECK(n > 0 && (size_t)n < sizeof socket_path);
    int tmp = mkstemps(socket_path, 5);
    CHECK(tmp >= 0);
    int rc = n2t_transport_unix_listen(socket_path, 4);
    struct stat original, current;
    CHECK(fstat(tmp, &original) == 0 && lstat(socket_path, &current) == 0);
    CHECK(original.st_ino == current.st_ino && original.st_dev == current.st_dev);
    CHECK(unlink(socket_path) == 0);
    CHECK(close(tmp) == 0);
    if (sandbox_denied(rc))
        return;
    CHECK(rc == -EADDRINUSE);
    int listener = n2t_transport_unix_listen(socket_path, 4);
    if (sandbox_denied(listener))
        return;
    CHECK(listener >= 0);
    CHECK(atexit(cleanup_socket) == 0);
    check_fd(listener);
    CHECK(!n2t_transport_unix_accept(listener) && errno == EAGAIN);
    n2t_transport *client = n2t_transport_unix_connect(socket_path);
    finish(client, listener);
    n2t_transport *server = n2t_transport_unix_accept(listener);
    CHECK(server);
    CHECK(unlink(socket_path) == 0);
    *socket_path = '\0';
    CHECK(close(listener) == 0);
    local_pair(client, server);
}

static void check_tcp(n2t_transport *t)
{
    int fd = n2t_transport_get_fd(t);
    int enabled = 0, received;
    socklen_t len = sizeof enabled;
    CHECK(getsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &enabled, &len) == 0);
    CHECK(enabled != 0);
    CHECK(n2t_transport_send_fd(t, fd) == -ENOTSUP);
    CHECK(n2t_transport_recv_fd(t, &received) == -ENOTSUP);
}

static void test_tcp(const char *host, int family)
{
    int listener = n2t_transport_tcp_listen(host, 0, 4);
    if (sandbox_denied(listener))
        return;
    if (family == AF_INET6 && (listener == -EAFNOSUPPORT ||
        listener == -EADDRNOTAVAIL || listener == -EPROTONOSUPPORT)) {
        skipped = -listener;
        return;
    }
    CHECK(listener >= 0);
    check_fd(listener);
    CHECK(!n2t_transport_tcp_accept(listener) && errno == EAGAIN);
    union {
        struct sockaddr addr;
        struct sockaddr_in v4;
        struct sockaddr_in6 v6;
    } bound;
    socklen_t len = sizeof bound;
    CHECK(getsockname(listener, &bound.addr, &len) == 0);
    CHECK(bound.addr.sa_family == family);
    uint16_t port = ntohs(family == AF_INET ? bound.v4.sin_port : bound.v6.sin6_port);
    CHECK(port != 0);
    n2t_transport *client = n2t_transport_tcp_connect(host, port);
    finish(client, listener);
    n2t_transport *server = n2t_transport_tcp_accept(listener);
    CHECK(server);
    CHECK(close(listener) == 0);
    check_tcp(client);
    check_tcp(server);
    exchange(client, server, N2T_TRANSPORT_CAP_STREAM);
    close_pair(client, server);
}

static void test_refused(void)
{
    /* Reserve a port without listening so no other server can claim it. */
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0 && sandbox_denied(-errno))
        return;
    CHECK(fd >= 0);
    struct sockaddr_in addr = { .sin_family = AF_INET,
                                .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    socklen_t len = sizeof addr;
    if (bind(fd, (struct sockaddr *)&addr, len) < 0) {
        CHECK(sandbox_denied(-errno));
        CHECK(close(fd) == 0);
        return;
    }
    CHECK(getsockname(fd, (struct sockaddr *)&addr, &len) == 0);
#ifdef __APPLE__
    /* macOS can time out on a bound, non-listening port. */
    CHECK(close(fd) == 0);
#endif
    n2t_transport *t = n2t_transport_tcp_connect("127.0.0.1", ntohs(addr.sin_port));
    CHECK(t);
    wait_ready(n2t_transport_get_write_fd(t), POLLOUT);
    CHECK(n2t_transport_finish_connect(t) == -ECONNREFUSED);
    CHECK(n2t_transport_finish_connect(t) == -ECONNREFUSED);
    CHECK(n2t_transport_write(t, "x", 1) == -ECONNREFUSED);
    n2t_transport_destroy(t);
#ifndef __APPLE__
    CHECK(close(fd) == 0);
#endif
}

/* Re-exec this test as ssh in a private PATH, without network or credentials. */
static int fake_ssh(int argc, char **argv)
{
    const char *scenario = getenv("N2T_TEST_MASTER");
    if (scenario) {
        const char *host = getenv("N2T_TEST_HOST");
        const char *hash = !strcmp(host, "user@box") ? "ba4c7f698bc212c3" :
                           !strcmp(host, "user@box2") ? "520f71587ac62f83" : "171bc963afc32d94";
        char option[128];
        snprintf(option, sizeof option, "ControlPath=%s/n2t-%lu/%s-%%C",
                 getenv("XDG_RUNTIME_DIR"), (unsigned long)getuid(), hash);
        int log = atoi(getenv("N2T_TEST_LOG_FD"));
        if (!strcmp(argv[1], "-T")) {
            CHECK(!strcmp(argv[3], "BatchMode=yes"));
            if (!strcmp(scenario, "disabled") || !strcmp(scenario, "redirected") ||
                !strcmp(scenario, "configured") || !strcmp(scenario, "query-failed")) {
                CHECK(argc == 7 && !strcmp(argv[4], "--"));
            } else if (!strcmp(scenario, "supplied")) {
                CHECK(argc == 11 && !strcmp(argv[4], "-S") && !strcmp(argv[5], "existing"));
                CHECK(!strcmp(argv[6], "-oStrictHostKeyChecking=yes"));
                CHECK(!strcmp(argv[7], "-oUpdateHostKeys=no"));
            } else {
                CHECK(argc == 9 && !strcmp(argv[4], "-o") && !strcmp(argv[5], option));
            }
            CHECK(!strcmp(argv[argc - 3], "--") && !strcmp(argv[argc - 2], host));
            CHECK(!strcmp(argv[argc - 1], "remote cmd"));
            CHECK(write(log, "T", 1) == 1);
            return write(1, "ok", 2) != 2;
        }
        CHECK(!strcmp(argv[argc - 2], "--") && !strcmp(argv[argc - 1], host));
        if (!strcmp(argv[1], "-G")) {
            CHECK(argc == 4 && write(log, "G", 1) == 1);
            puts("hostname box");
            if (!strcmp(scenario, "configured")) puts("controlpath /tmp/my socket");
            if (!strcmp(scenario, "key")) puts("controlpath none");
            return !strcmp(scenario, "query-failed");
        }
        if (!strcmp(argv[1], "-O")) {
            CHECK(argc == 7 && !strcmp(argv[2], "check") && !strcmp(argv[4], option));
            CHECK(!isatty(0) && !isatty(1) && !isatty(2));
            CHECK(write(log, "C", 1) == 1);
            return strcmp(scenario, "live") != 0;
        }
        CHECK((argc == 12 || argc == 10) && !strcmp(argv[1], "-MNf"));
        CHECK(!strcmp(argv[argc - 7], "ControlMaster=auto") && !strcmp(argv[argc - 5], option));
        CHECK(!strcmp(argv[argc - 3], "ControlPersist=10m"));
        if (argc == 12) {
            CHECK(!strcmp(argv[3], "BatchMode=yes"));
            CHECK(write(log, "B", 1) == 1);
            return strcmp(scenario, "key") != 0;
        }
        for (int i = 2; i < argc; ++i)
            CHECK(!strstr(argv[i], "BatchMode"));
        CHECK(isatty(0) && isatty(2));
        CHECK(write(log, "I", 1) == 1);
        return !strcmp(scenario, "denied");
    }
    CHECK(argc == 7);
    CHECK(!strcmp(argv[1], "-T") && !strcmp(argv[2], "-o"));
    CHECK(!strcmp(argv[3], "BatchMode=yes") && !strcmp(argv[4], "--"));
    CHECK(!strcmp(argv[5], "test.invalid"));
    if (!strcmp(argv[6], "ignore term")) {
        CHECK(signal(SIGTERM, SIG_IGN) != SIG_ERR);
        alarm(5);
        CHECK(write(STDOUT_FILENO, "ready", 5) == 5);
        for (;;)
            pause();
    }
    CHECK(!strcmp(argv[6], "remote cmd"));
    char c;
    CHECK(read(STDIN_FILENO, &c, 1) == 1);
    CHECK(write(STDOUT_FILENO, &c, 1) == 1);
    /* Remain alive until the parent closes the transport. */
    while (read(STDIN_FILENO, &c, 1) > 0)
        continue;
    return 0;
}

static char ssh_dir[128];
static char ssh_path[sizeof ssh_dir + 4];

static void cleanup_ssh(void)
{
    if (*ssh_path)
        unlink(ssh_path);
    if (*ssh_dir)
        rmdir(ssh_dir);
}

static volatile sig_atomic_t child_signal;

#ifdef N2T_TEST_SSH_WAIT
/* Interrupt both pidfd polling and the sleep fallback. Counting interrupted
 * attempts as elapsed time used to exhaust the entire grace period. */
static int interrupts, poll_timeouts;

int __real_poll(struct pollfd *, nfds_t, int);
int __wrap_poll(struct pollfd *fds, nfds_t n, int ms)
{
    if (interrupts > 0) {
        --interrupts;
        errno = EINTR;
        return -1;
    }
    int rc = __real_poll(fds, n, ms);
    if (!rc)
        ++poll_timeouts;
    return rc;
}

int __real_nanosleep(const struct timespec *, struct timespec *);
int __wrap_nanosleep(const struct timespec *req, struct timespec *rem)
{
    if (interrupts > 0) {
        --interrupts;
        if (rem)
            *rem = *req;
        errno = EINTR;
        return -1;
    }
    return __real_nanosleep(req, rem);
}
#endif

static void record_exit(int sig, siginfo_t *info, void *context)
{
    (void)sig;
    (void)context;
    if (info->si_code == CLD_KILLED)
        child_signal = info->si_status;
}

static char *self;

static void test_ssh_master(void)
{
    int master = posix_openpt(O_RDWR | O_NOCTTY);
    CHECK(master >= 0 && !grantpt(master) && !unlockpt(master));
    int tty = open(ptsname(master), O_RDWR | O_NOCTTY);
    int saved = dup(2);
    CHECK(tty >= 0 && saved >= 0 && dup2(tty, 0) == 0);
    int log[2];
    CHECK(pipe(log) == 0);
    char fd[32];
    snprintf(fd, sizeof fd, "%d", log[1]);
    CHECK(!setenv("N2T_TEST_LOG_FD", fd, 1));
    int nullfd = open("/dev/null", O_WRONLY);
    CHECK(nullfd >= 0);
    const char *cases[][2] = {
        {"password", "GCBIT"}, {"key", "GCBT"}, {"live", "GCT"}, {"denied", "GCBI"},
        {"configured", "GT"}, {"query-failed", "GT"},
        {"batch", "GT"}, {"disabled", "T"}, {"redirected", "T"}, {"supplied", "T"}
    };
    for (size_t i = 0; i < sizeof cases / sizeof *cases; ++i) {
        const char *scenario = cases[i][0];
        const char *host = !strcmp(scenario, "key") ? "user@box" :
                           !strcmp(scenario, "live") ? "user@box2" : "test.invalid";
        CHECK(!setenv("N2T_TEST_HOST", host, 1));
        CHECK(!setenv("N2T_TEST_MASTER", scenario, 1));
        CHECK(!setenv("N2T_SSH_BATCH", !strcmp(scenario, "batch") ? "1" : "0", 1));
        CHECK(!setenv("N2T_SSH_AUTO", !strcmp(scenario, "disabled") ? "0" : "1", 1));
        if (!strcmp(scenario, "supplied")) {
            CHECK(!setenv("N2T_SSH_CONTROL_HOST", "test.invalid", 1));
            CHECK(!setenv("N2T_SSH_CONTROL_PATH", "existing", 1));
        }
        CHECK(dup2(!strcmp(scenario, "redirected") ? nullfd : tty, 2) == 2);
        n2t_transport *t = n2t_transport_ssh_spawn(host, "remote cmd");
        int error = errno;
        CHECK(dup2(saved, 2) == 2);
        if (!strcmp(scenario, "denied")) {
            CHECK(!t && error == EACCES);
        } else {
            CHECK(t);
            expect_data(t, "ok");
            n2t_transport_destroy(t);
        }
        char buf[16];
        size_t len = strlen(cases[i][1]);
        wait_ready(log[0], POLLIN);
        CHECK(read(log[0], buf, sizeof buf) == (ssize_t)len);
        CHECK(!memcmp(buf, cases[i][1], len));
    }
    close(nullfd);
    close(log[0]);
    close(log[1]);
    close(saved);
    close(tty);
    close(master);
    char dir[128];
    snprintf(dir, sizeof dir, "%s/n2t-%lu", ssh_dir, (unsigned long)getuid());
    struct stat st;
    CHECK(!lstat(dir, &st) && S_ISDIR(st.st_mode) && (st.st_mode & 0777) == 0700);
    CHECK(!rmdir(dir));
}

static void test_ssh(void)
{
    int saved = dup(0);
    int nullfd = open("/dev/null", O_RDONLY);
    CHECK(saved >= 0 && nullfd >= 0 && dup2(nullfd, 0) == 0);
    close(nullfd);
    const char *tmpdir = getenv("TMPDIR");
    if (!tmpdir || !*tmpdir) tmpdir = "/tmp";
    int n = snprintf(ssh_dir, sizeof ssh_dir, "%s/ntXXXXXX", tmpdir);
    CHECK(n > 0 && (size_t)n < sizeof ssh_dir);
    CHECK(mkdtemp(ssh_dir));
    CHECK(!setenv("XDG_RUNTIME_DIR", ssh_dir, 1));
    CHECK(!unsetenv("N2T_SSH_CONTROL_PATH") && !unsetenv("N2T_SSH_AUTO"));
    CHECK(!unsetenv("N2T_TEST_MASTER"));
    CHECK(atexit(cleanup_ssh) == 0);
    snprintf(ssh_path, sizeof ssh_path, "%s/ssh", ssh_dir);
    CHECK(setenv("PATH", ssh_dir, 1) == 0);
    CHECK(!n2t_transport_ssh_spawn(NULL, "cmd") && errno == EINVAL);
    CHECK(!n2t_transport_ssh_spawn("host", NULL) && errno == EINVAL);
    CHECK(!n2t_transport_ssh_spawn("", "cmd") && errno == EINVAL);
    CHECK(!n2t_transport_ssh_spawn("host", "") && errno == EINVAL);
    CHECK(!n2t_transport_ssh_spawn("host", "cmd") && errno == ENOENT);
    /* macOS can briefly report a pending child after a failed spawn. */
    pid_t rc = waitpid(-1, NULL, WNOHANG);
    for (int i = 0; rc == 0 && i < 10; ++i) {
        nanosleep(&(struct timespec){.tv_nsec = 10000000}, NULL);
        rc = waitpid(-1, NULL, WNOHANG);
    }
    if (rc != -1 || errno != ECHILD) {
        fprintf(stderr, "waitpid after failed ssh spawn returned %ld (errno=%d)\n",
                (long)rc, errno);
        exit(EXIT_FAILURE);
    }

    CHECK(symlink(self, ssh_path) == 0);
    n2t_transport *t = n2t_transport_ssh_spawn("test.invalid", "remote cmd");
    CHECK(t);
    CHECK(n2t_transport_capabilities(t) ==
          (N2T_TRANSPORT_CAP_STREAM | N2T_TRANSPORT_CAP_ENCRYPTED));
    check_fd(n2t_transport_get_fd(t));
    check_fd(n2t_transport_get_write_fd(t));
    CHECK(n2t_transport_get_fd(t) != n2t_transport_get_write_fd(t));
    CHECK(n2t_transport_write(t, "Q", 1) == 1);
    expect_data(t, "Q");
    CHECK(waitpid(-1, NULL, WNOHANG) == 0);
    CHECK(n2t_transport_close(t) == 0);
    CHECK(waitpid(-1, NULL, WNOHANG) == -1 && errno == ECHILD);
    n2t_transport_destroy(t);

    struct sigaction action = { .sa_sigaction = record_exit, .sa_flags = SA_SIGINFO };
    struct sigaction old;
    sigemptyset(&action.sa_mask);
    CHECK(sigaction(SIGCHLD, &action, &old) == 0);
    t = n2t_transport_ssh_spawn("test.invalid", "ignore term");
    CHECK(t);
    expect_data(t, "ready");
#ifdef N2T_TEST_SSH_WAIT
    struct timespec start, end;
    CHECK(clock_gettime(CLOCK_MONOTONIC, &start) == 0);
    interrupts = 40;
    poll_timeouts = 0;
#endif
    CHECK(n2t_transport_close(t) == 0);
#ifdef N2T_TEST_SSH_WAIT
    CHECK(clock_gettime(CLOCK_MONOTONIC, &end) == 0);
    CHECK((end.tv_sec - start.tv_sec) * 1000000000LL +
          end.tv_nsec - start.tv_nsec >= 90000000);
    CHECK(poll_timeouts <= 1);
#endif
    CHECK(child_signal == SIGKILL);
    CHECK(waitpid(-1, NULL, WNOHANG) == -1 && errno == ECHILD);
    CHECK(sigaction(SIGCHLD, &old, NULL) == 0);
    n2t_transport_destroy(t);
    test_ssh_master();
    CHECK(dup2(saved, 0) == 0);
    close(saved);
    CHECK(unlink(ssh_path) == 0);
    *ssh_path = '\0';
    CHECK(rmdir(ssh_dir) == 0);
    *ssh_dir = '\0';
}

static void test_ipv4(void) { test_tcp("127.0.0.1", AF_INET); }
static void test_ipv6(void) { test_tcp("::1", AF_INET6); }

static void run(const char *name, void (*test)(void))
{
    skipped = 0;
    int before = fd_count();
    test();
    CHECK(fd_count() == before);
    if (skipped)
        printf("SKIP %s (%s)\n", name, strerror(skipped));
    else
        printf("PASS %s\n", name);
}

int main(int argc, char **argv)
{
    if (argc && !strcmp(argv[0], "ssh"))
        return fake_ssh(argc, argv);
    CHECK(signal(SIGPIPE, SIG_DFL) != SIG_ERR);
    sigset_t signals;
    sigemptyset(&signals);
    sigaddset(&signals, SIGPIPE);
    sigaddset(&signals, SIGCHLD);
    CHECK(sigprocmask(SIG_UNBLOCK, &signals, NULL) == 0);
    run("descriptor flags", test_fd_flags);
    run("shm", test_shm);
    run("stdio", test_stdio);
    run("socketpair", test_socketpair);
    run("Unix import", test_unix_import);
#ifdef SO_PASSPIDFD
    run("Unix SO_PASSPIDFD", test_passpidfd);
#endif
    run("unix", test_unix);
    run("tcp IPv4", test_ipv4);
    run("tcp IPv6", test_ipv6);
    run("tcp refused", test_refused);
    self = realpath(argv[0], NULL);
    CHECK(self);
    run("ssh", test_ssh);
    free(self);
    run("default socket path", test_default_socket_path);
    return 0;
}
