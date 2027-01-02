#define _GNU_SOURCE
#include "n2t_shm.h"
#include "n2t_fd_internal.h"
#include "n2t_io_internal.h"
#include "n2t_tmp_internal.h"
#include "n2t_transport.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <sodium.h>
#include <sys/ioctl.h>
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

enum { fd_scan_limit = 4096 };

static int count_fds(unsigned char *open_fds)
{
    DIR *dir = opendir("/proc/self/fd");
    if (dir) {
        int count = 0;
        errno = 0;
        struct dirent *entry;
        const int scan_fd = dirfd(dir);
        while ((entry = readdir(dir))) {
            ++count;
            if (open_fds && entry->d_name[0] != '.') {
                long fd = strtol(entry->d_name, NULL, 10);
                if (fd >= 0 && fd < fd_scan_limit && fd != scan_fd)
                    open_fds[fd] = 1;
            }
        }
        CHECK(errno == 0);
        CHECK(closedir(dir) == 0);
        return count;
    }
    struct rlimit lim;
    int max = getrlimit(RLIMIT_NOFILE, &lim) == 0 && lim.rlim_cur < fd_scan_limit
              ? (int)lim.rlim_cur : fd_scan_limit;
    int count = 0;
    for (int fd = 0; fd < max; ++fd)
        if (fcntl(fd, F_GETFD) >= 0 || errno != EBADF) {
            ++count;
            if (open_fds)
                open_fds[fd] = 1;
        }
    return count;
}

static int fd_count(void) { return count_fds(NULL); }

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
    const size_t too_large = (size_t)PTRDIFF_MAX + 1;
    CHECK(n2t_shm_create(0, &original) == -EINVAL);
    CHECK(n2t_shm_create(too_large, &original) == -EOVERFLOW);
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
    CHECK(n2t_shm_attach(fd, too_large, 0, &ro) == -EOVERFLOW);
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

static const char *test_tmpdir(void)
{
#ifdef __ANDROID__
    static char prefix_tmp[PATH_MAX];
    return n2t_tmp_dir(prefix_tmp);
#else
    return "/tmp";
#endif
}

static char socket_path[N2T_SOCKET_PATH_CAP];

static void cleanup_socket(void)
{
    if (*socket_path)
        unlink(socket_path);
}

static void test_default_socket_path(void)
{
    char path[N2T_SOCKET_PATH_CAP + 1];
    char prefix[N2T_SOCKET_PATH_CAP];
    int n = snprintf(prefix, sizeof prefix, "%s/ntXXXXXX", test_tmpdir());
    CHECK(n > 0 && (size_t)n < sizeof prefix && mkdtemp(prefix));
    char tmp[sizeof prefix + sizeof "/tmp"];
    snprintf(tmp, sizeof tmp, "%s/tmp", prefix);
    char fallback[64];
    snprintf(fallback, sizeof fallback, "/tmp/n2t-%lu.sock", (unsigned long)getuid());
    CHECK(!mkdir(tmp, 0700) && !setenv("PREFIX", prefix, 1));
    CHECK(setenv("TMPDIR", "/private/temp/", 1) == 0);
    CHECK(setenv("XDG_RUNTIME_DIR", "/run/user", 1) == 0);
    CHECK(n2t_default_socket_path(path, sizeof path) == 0);
    CHECK(!strcmp(path, "/run/user/n2t.sock"));
    CHECK(n2t_default_socket_path(path, strlen(path)) == -ENAMETOOLONG);

    CHECK(setenv("XDG_RUNTIME_DIR", "", 1) == 0);
    CHECK(n2t_default_socket_path(path, sizeof path) == 0);
#if defined(__APPLE__) || defined(__ANDROID__)
    CHECK(!strcmp(path, "/private/temp/n2t.sock"));
    CHECK(!setenv("TMPDIR", "/tmp", 1));
    CHECK(!n2t_default_socket_path(path, sizeof path));
    CHECK(!strcmp(path, "/tmp/n2t.sock"));
#else
    CHECK(!strcmp(path, fallback));
#endif
    CHECK(unsetenv("TMPDIR") == 0);
    CHECK(n2t_default_socket_path(path, sizeof path) == 0);
#ifdef __ANDROID__
    char expected[sizeof tmp + sizeof "/n2t.sock"];
    snprintf(expected, sizeof expected, "%s/n2t.sock", tmp);
    CHECK(!strcmp(path, expected));
#else
    CHECK(!strcmp(path, fallback));
#endif
    CHECK(!rmdir(tmp) && !rmdir(prefix));
    CHECK(n2t_default_socket_path(path, sizeof path) == 0);
    CHECK(!strcmp(path, fallback));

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

    int n = snprintf(socket_path, sizeof socket_path, "%s/n2t-test-XXXXXX.sock", test_tmpdir());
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
    int fd, retries = 1;
retry:
    fd = socket(AF_INET, SOCK_STREAM, 0);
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
    /* Connecting to a bound, non-listening port can time out on macOS and OpenBSD. */
    CHECK(close(fd) == 0);
    n2t_transport *t = n2t_transport_tcp_connect("127.0.0.1", ntohs(addr.sin_port));
    if (!t) {
        CHECK(errno == ECONNREFUSED || errno == ECONNRESET);
        return;
    }
    wait_ready(n2t_transport_get_write_fd(t), POLLOUT);
    int error = n2t_transport_finish_connect(t);
    if (!error && retries) {
        /* Retry only if the released port was reused (including a TCP self-connect). */
        struct sockaddr_in peer;
        len = sizeof peer;
        CHECK(getpeername(n2t_transport_get_fd(t), (struct sockaddr *)&peer, &len) == 0);
        CHECK(peer.sin_family == AF_INET && peer.sin_addr.s_addr == addr.sin_addr.s_addr &&
              peer.sin_port == addr.sin_port);
        n2t_transport_destroy(t);
        --retries;
        goto retry;
    }
    CHECK(error == -ECONNREFUSED || error == -ECONNRESET);
    CHECK(n2t_transport_finish_connect(t) == error);
    CHECK(n2t_transport_write(t, "x", 1) == error);
    n2t_transport_destroy(t);
}

/* Re-exec this test as ssh in a private PATH, without network or credentials. */
static int fake_ssh(int argc, char **argv)
{
    const char *saved = getenv("N2T_TEST_SAVED");
    if (saved) {
        if (!strcmp(argv[1], "-O")) {
            CHECK(argc == 9 && !strcmp(argv[2], "check") && !strcmp(argv[5], "-F"));
            CHECK(!strcmp(argv[6], getenv("N2T_TEST_CONFIG")));
            if (getenv("N2T_TEST_REPAIR"))
                CHECK(!chmod(argv[6], 0660));
            return strncmp(argv[4], "ControlPath=", 12) || strcmp(argv[4] + 12, saved);
        }
        CHECK(argc == 12 && !strcmp(argv[1], "-T") && !strcmp(argv[4], "-o"));
        CHECK(!strncmp(argv[5], "ControlPath=", 12) && !strcmp(argv[5] + 12, saved));
        CHECK(!strcmp(argv[6], "-oStrictHostKeyChecking=yes"));
        CHECK(!strcmp(argv[7], "-F") && !strcmp(argv[8], getenv("N2T_TEST_CONFIG")));
        CHECK(!strcmp(argv[9], "--") && !strcmp(argv[10], "test.invalid"));
        return write(1, "ok", 2) != 2;
    }
    const char *scenario = getenv("N2T_TEST_MASTER");
    if (scenario) {
        const char *host = getenv("N2T_TEST_HOST");
        const char *hash = !strcmp(host, "user@box") ? "ba4c7f698bc212c3" :
                           !strcmp(host, "user@box2") ? "520f71587ac62f83" : "171bc963afc32d94";
        char option[128];
        int n = snprintf(option, sizeof option, "ControlPath=%s/n2t-%lu/%s-%%C",
                         getenv("N2T_TEST_RUNTIME"), (unsigned long)getuid(), hash);
        CHECK(n > 0 && (size_t)n < sizeof option);
        int log = atoi(getenv("N2T_TEST_LOG_FD"));
        if (!strcmp(argv[1], "-T")) {
            CHECK(!strcmp(argv[3], "BatchMode=yes"));
            if (!strcmp(scenario, "disabled") || !strcmp(scenario, "redirected") ||
                !strcmp(scenario, "configured") || !strcmp(scenario, "query-failed")) {
                CHECK(argc == 7 && !strcmp(argv[4], "--"));
            } else if (!strcmp(scenario, "supplied")) {
                CHECK(argc == 12 && !strcmp(argv[4], "-S") && !strcmp(argv[5], "existing"));
                CHECK(!strcmp(argv[6], "-oControlMaster=no"));
                CHECK(!strcmp(argv[7], "-oStrictHostKeyChecking=yes"));
                CHECK(!strcmp(argv[8], "-oUpdateHostKeys=no"));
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
            *strrchr(option, '/') = 0;
            CHECK(access(option + strlen("ControlPath="), X_OK) == 0);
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

/* OpenBSD's SIGCHLD need not carry the child's exit status. Capture the
 * status that transport close discards, in the same wait that reaps it. */
static int *reap_status;

pid_t waitpid(pid_t pid, int *status, int options)
{
    return wait4(pid, status ? status : reap_status, options, NULL);
}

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

static char *self;

static void saved_file(const char *path, const char *data)
{
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    CHECK(fd >= 0 && write(fd, data, strlen(data)) == (ssize_t)strlen(data));
    CHECK(!close(fd));
}

static void test_saved_ssh(int tty, int saved)
{
    CHECK(!setenv("N2T_SSH_CONTROL_HOST", "test.invalid", 1));
    CHECK(!setenv("N2T_SSH_CONTROL_PATH", "existing", 1));
    CHECK(!setenv("N2T_SSH_AUTO", "1", 1) && !unsetenv("N2T_SSH_BATCH"));
    char dir[PATH_MAX], config[PATH_MAX], known[PATH_MAX], moved[PATH_MAX], path[PATH_MAX];
    snprintf(dir, sizeof dir, "%s/n2t", ssh_dir);
    snprintf(config, sizeof config, "%s/n2t/ssh_config", ssh_dir);
    snprintf(known, sizeof known, "%s/n2t/known_hosts", ssh_dir);
    snprintf(moved, sizeof moved, "%s/moved", ssh_dir);
    CHECK(!mkdir(dir, 0700));
    saved_file(config, "Host test.invalid\n  HostName one\n  ControlPath old\n");
    CHECK(!n2t_transport_ssh_spawn("test.invalid", "cmd") && errno == ENOENT);
    saved_file(known, "pin1\n");
    n2t_ssh_policy initial, changed;
    CHECK(n2t_ssh_policy_for_destination("test.invalid", path, sizeof path, &initial) == 1);
    CHECK(!strcmp(path, config) && !initial.supplied && initial.control[0] == '/');
    CHECK(strlen(initial.digest) == 43 && strstr(initial.control, initial.digest));
    CHECK(!setenv("N2T_SSH_CONTROL_POLICY", initial.digest, 1));
    CHECK(n2t_ssh_policy_for_destination("test.invalid", path, sizeof path, &changed) == 1);
    CHECK(changed.supplied && !strcmp(changed.supplied, "existing"));
    saved_file(known, "pin2\n");
    CHECK(n2t_ssh_policy_for_destination("test.invalid", path, sizeof path, &changed) == 1);
    CHECK(!changed.supplied && strcmp(initial.control, changed.control));
    CHECK(!setenv("N2T_TEST_SAVED", changed.control, 1) && !setenv("N2T_TEST_CONFIG", config, 1));
    CHECK(dup2(tty, 2) == 2);
    n2t_transport *t = n2t_transport_ssh_spawn("test.invalid", "cmd");
    CHECK(dup2(saved, 2) == 2);
    CHECK(t);
    expect_data(t, "ok");
    n2t_transport_destroy(t);
    /* A policy change during ssh -O check must stop the subsequent -F invocation. */
    CHECK(!setenv("N2T_TEST_REPAIR", "1", 1) && dup2(tty, 2) == 2);
    t = n2t_transport_ssh_spawn("test.invalid", "cmd");
    int error = errno;
    CHECK(dup2(saved, 2) == 2);
    CHECK(!t && error == EACCES);
    CHECK(!chmod(config, 0600));
    saved_file(known, "pin1\n");
    saved_file(config, "Host test.invalid\n  HostName two\n  ControlPath old\n");
    CHECK(n2t_ssh_policy_for_destination("test.invalid", path, sizeof path, &changed) == 1);
    CHECK(!changed.supplied && strcmp(initial.control, changed.control));
    CHECK(n2t_ssh_policy_for_destination("user@test.invalid", path, sizeof path, &initial) == 1);
    CHECK(strcmp(initial.control, changed.control));
    CHECK(!n2t_ssh_policy_for_destination("other", path, sizeof path, &changed));
    CHECK(!setenv("N2T_SSH_AUTO", "0", 1));
    CHECK(n2t_ssh_policy_for_destination("test.invalid", path, sizeof path, &changed) == 1);
    CHECK(!changed.supplied && !strcmp(changed.control, "none"));

    const char *files[] = {config, known, dir};
    for (size_t i = 0; i < 3; ++i) {
        const char *file = files[i];
        mode_t mode = file == dir ? 0700 : 0600;
        CHECK(!chmod(file, mode | 0020));
        CHECK(!n2t_transport_ssh_spawn("test.invalid", "cmd") && errno == EACCES);
        CHECK(!chmod(file, mode));
        CHECK(!rename(file, moved) && !symlink(moved, file));
        CHECK(!n2t_transport_ssh_spawn("test.invalid", "cmd"));
        CHECK(!unlink(file) && !rename(moved, file));
    }
    CHECK(!unlink(known) && !unlink(config));
    CHECK(!chmod(dir, 0770));
    CHECK(n2t_ssh_policy_for_destination("test.invalid", path, sizeof path, &changed) == -EACCES);
    CHECK(!chmod(dir, 0755));
    CHECK(!n2t_ssh_policy_for_destination("test.invalid", path, sizeof path, &changed));
    CHECK(!changed.supplied && !rmdir(dir));
}

static void test_ssh_master(const char *runtime)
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
    char tmp[sizeof ssh_dir + sizeof "/tmp"];
    snprintf(tmp, sizeof tmp, "%s/tmp", runtime);
    CHECK(!mkdir(tmp, 0700) && !setenv("PREFIX", runtime, 1));
    /* A usable directory whose expanded ControlPath would exceed sun_path. */
    char overlong[sizeof ssh_dir + 40];
    int size = snprintf(overlong, sizeof overlong, "%s/./././././././././././././././.", runtime);
    CHECK(size > 0 && (size_t)size < sizeof overlong);
    const char *cases[][2] = {
        {"no-ctty", "GCB"}, {"password", "GCBIT"}, {"key", "GCBT"}, {"live", "GCT"}, {"denied", "GCBI"},
        {"configured", "GT"}, {"query-failed", "GT"},
        {"batch", "GT"}, {"disabled", "T"}, {"redirected", "T"}, {"overlong", "GCBIT"},
        {"overlong-tmp", "GCBIT"}, {"supplied", "T"}, {"other-host", "GCB"}
    };
    for (size_t i = 0; i < sizeof cases / sizeof *cases; ++i) {
        const char *scenario = cases[i][0];
        if (!strcmp(scenario, "password")) {
            CHECK(setsid() >= 0 && !ioctl(tty, TIOCSCTTY, 0));
            CHECK(signal(SIGHUP, SIG_IGN) != SIG_ERR);
        }
        const char *host = !strcmp(scenario, "key") || !strcmp(scenario, "other-host") ? "user@box" :
                           !strcmp(scenario, "live") ? "user@box2" : "test.invalid";
        CHECK(!setenv("N2T_TEST_HOST", host, 1));
        CHECK(!setenv("N2T_TEST_MASTER", scenario, 1));
        CHECK(!setenv("N2T_SSH_BATCH", !strcmp(scenario, "batch") ? "1" : "0", 1));
        CHECK(!setenv("N2T_SSH_AUTO", !strcmp(scenario, "disabled") ? "0" : "1", 1));
        int use_tmp = !strcmp(scenario, "overlong");
        int use_prefix = !strcmp(scenario, "overlong-tmp");
        CHECK(!setenv("XDG_RUNTIME_DIR", use_tmp || use_prefix ? overlong : runtime, 1));
        CHECK(!setenv("TMPDIR", use_tmp ? runtime : overlong, 1));
        CHECK(!setenv("N2T_TEST_RUNTIME", use_prefix ? tmp : runtime, 1));
        if (!strcmp(scenario, "supplied")) {
            CHECK(!setenv("N2T_SSH_CONTROL_HOST", "test.invalid", 1));
            CHECK(!setenv("N2T_SSH_CONTROL_PATH", "existing", 1));
        }
        CHECK(dup2(!strcmp(scenario, "redirected") ? nullfd : tty, 2) == 2);
        n2t_transport *t = n2t_transport_ssh_spawn(host, "remote cmd");
        int error = errno;
        CHECK(dup2(saved, 2) == 2);
        if (!strcmp(scenario, "denied") || !strcmp(scenario, "no-ctty") ||
            !strcmp(scenario, "other-host")) {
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
    test_saved_ssh(tty, saved);
    close(nullfd);
    close(log[0]);
    close(log[1]);
    close(saved);
    close(tty);
    close(master);
    char dir[sizeof tmp + sizeof "/n2t-4294967295"];
    int n = snprintf(dir, sizeof dir, "%s/n2t-%lu", ssh_dir, (unsigned long)getuid());
    CHECK(n > 0 && (size_t)n < sizeof dir);
    struct stat st;
    CHECK(!lstat(dir, &st) && S_ISDIR(st.st_mode) && (st.st_mode & 0777) == 0700);
    CHECK(!rmdir(dir));
    snprintf(dir, sizeof dir, "%s/n2t-%lu", tmp, (unsigned long)getuid());
    CHECK(!rmdir(dir) && !rmdir(tmp));
}

static void test_ssh(void)
{
    int saved = dup(0);
    int nullfd = open("/dev/null", O_RDONLY);
    CHECK(saved >= 0 && nullfd >= 0 && dup2(nullfd, 0) == 0);
    close(nullfd);
    int n = snprintf(ssh_dir, sizeof ssh_dir, "%s/ntXXXXXX", test_tmpdir());
    CHECK(n > 0 && (size_t)n < sizeof ssh_dir);
    CHECK(mkdtemp(ssh_dir));
    CHECK(!setenv("XDG_CONFIG_HOME", ssh_dir, 1));
    CHECK(!unsetenv("N2T_SSH_CONTROL_POLICY") && !unsetenv("N2T_TEST_SAVED"));
    CHECK(!unsetenv("N2T_TEST_REPAIR"));
#ifdef __ANDROID__
    /* Leave room for OpenSSH's expanded control socket name under Termux. */
    /* The fake ssh inherits this descriptor to resolve /proc/self/fd after exec. */
    int runtime = open(ssh_dir, O_RDONLY | O_DIRECTORY);
    CHECK(runtime >= 0);
    char short_dir[32];
    snprintf(short_dir, sizeof short_dir, "/proc/self/fd/%d", runtime);
#endif
    CHECK(!unsetenv("N2T_SSH_CONTROL_PATH") && !unsetenv("N2T_SSH_AUTO"));
    CHECK(!unsetenv("N2T_TEST_MASTER"));
    CHECK(atexit(cleanup_ssh) == 0);
    snprintf(ssh_path, sizeof ssh_path, "%s/ssh", ssh_dir);
    CHECK(setenv("PATH", ssh_dir, 1) == 0);
    CHECK(!n2t_transport_ssh_spawn(NULL, "cmd") && errno == EINVAL);
    CHECK(!n2t_transport_ssh_spawn("host", NULL) && errno == EINVAL);
    CHECK(!n2t_transport_ssh_spawn("", "cmd") && errno == EINVAL);
    CHECK(!n2t_transport_ssh_spawn("host", "") && errno == EINVAL);
    n2t_transport *t = n2t_transport_ssh_spawn("host", "cmd");
    if (t) {
        /* posix_spawnp may report exec failure through the child's exit status. */
        siginfo_t info = {0};
        CHECK(waitid(P_ALL, 0, &info, WEXITED | WNOWAIT) == 0);
        CHECK(info.si_code == CLD_EXITED && info.si_status == 127);
        CHECK(n2t_transport_close(t) == 0);
        n2t_transport_destroy(t);
    } else {
        CHECK(errno == ENOENT);
    }
    /* macOS can briefly report a pending child after a failed spawn. */
    int64_t until = deadline(1000);
    pid_t rc = waitpid(-1, NULL, WNOHANG);
    while ((rc == 0 || (rc < 0 && errno == EINTR)) && remaining(until)) {
        CHECK(!nanosleep(&(struct timespec){.tv_nsec = 10000000}, NULL) || errno == EINTR);
        rc = waitpid(-1, NULL, WNOHANG);
    }
    if (rc != -1 || errno != ECHILD) {
        fprintf(stderr, "waitpid after failed ssh spawn returned %ld (errno=%d)\n",
                (long)rc, errno);
        exit(EXIT_FAILURE);
    }

    CHECK(symlink(self, ssh_path) == 0);
    t = n2t_transport_ssh_spawn("test.invalid", "remote cmd");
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

    t = n2t_transport_ssh_spawn("test.invalid", "ignore term");
    CHECK(t);
    expect_data(t, "ready");
#ifdef N2T_TEST_SSH_WAIT
    interrupts = 40;
    poll_timeouts = 0;
#endif
    int status = 0;
    struct timespec start, end;
    reap_status = &status;
    CHECK(clock_gettime(CLOCK_MONOTONIC, &start) == 0);
    CHECK(n2t_transport_close(t) == 0);
    CHECK(clock_gettime(CLOCK_MONOTONIC, &end) == 0);
    reap_status = NULL;
    CHECK(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
    long long elapsed_ns = (end.tv_sec - start.tv_sec) * 1000000000LL +
                           end.tv_nsec - start.tv_nsec;
    CHECK(elapsed_ns >= 90000000 && elapsed_ns < 3000000000LL);
#ifdef N2T_TEST_SSH_WAIT
    CHECK(poll_timeouts <= 1);
#endif
    CHECK(waitpid(-1, NULL, WNOHANG) == -1 && errno == ECHILD);
    n2t_transport_destroy(t);
#ifdef __ANDROID__
    test_ssh_master(short_dir);
    CHECK(close(runtime) == 0);
#else
    test_ssh_master(ssh_dir);
#endif
    CHECK(dup2(saved, 0) == 0);
    close(saved);
    CHECK(unlink(ssh_path) == 0);
    *ssh_path = '\0';
    CHECK(rmdir(ssh_dir) == 0);
    *ssh_dir = '\0';
}

static void test_ipv4(void) { test_tcp("127.0.0.1", AF_INET); }
static void test_ipv6(void) { test_tcp("::1", AF_INET6); }

static void report_added_fd(int fd)
{
    struct stat st;
    fprintf(stderr, "  added fd %d", fd);
    if (fstat(fd, &st) == 0)
        fprintf(stderr, " mode=%#o dev=%ju ino=%ju", (unsigned)st.st_mode,
                (uintmax_t)st.st_dev, (uintmax_t)st.st_ino);
    else
        fprintf(stderr, " fstat failed (errno=%d)", errno);
#ifdef F_GETPATH
    char path[PATH_MAX];
    if (fcntl(fd, F_GETPATH, path) >= 0)
        fprintf(stderr, " path=%s", path);
    else
        fprintf(stderr, " F_GETPATH failed (errno=%d)", errno);
#endif
    fputc('\n', stderr);
}

static void run(const char *name, void (*test)(void))
{
    skipped = 0;
    unsigned char before_fds[fd_scan_limit] = {0}, after_fds[fd_scan_limit] = {0};
    int before = count_fds(before_fds);
    test();
    int after = count_fds(after_fds);
    if (after != before) {
        int saved = errno;
        fprintf(stderr, "%s: descriptor count before=%d after=%d\n", name, before, after);
        for (int fd = 0; fd < fd_scan_limit; ++fd) {
            if (before_fds[fd] == after_fds[fd])
                continue;
            if (after_fds[fd])
                report_added_fd(fd);
            else
                fprintf(stderr, "  removed fd %d\n", fd);
        }
        errno = saved;
    }
    CHECK(after == before);
    if (skipped)
        printf("SKIP %s (%s)\n", name, strerror(skipped));
    else
        printf("PASS %s\n", name);
}

static void run_isolated(const char *name, void (*test)(void))
{
    CHECK(!fflush(stdout));
    pid_t pid = fork();
    CHECK(pid >= 0);
    if (!pid) {
        if (test == test_ssh) {
            /* Hashing saved ssh_config can leave libsodium's /dev/urandom open on macOS. */
            CHECK(sodium_init() >= 0);
            /* OpenBSD libc keeps /var/run/dev.db open after the first PTY
             * name lookup. Warm that cache before run() counts descriptors. */
            int master = posix_openpt(O_RDWR | O_NOCTTY);
            CHECK(master >= 0 && !grantpt(master) && !unlockpt(master));
            CHECK(ptsname(master) != NULL);
            CHECK(close(master) == 0);
        }
        run(name, test);
        exit(EXIT_SUCCESS);
    }
    int status;
    CHECK(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && !WEXITSTATUS(status));
}

int main(int argc, char **argv)
{
    const char *slash = argc ? strrchr(argv[0], '/') : NULL;
    if (argc && !strcmp(slash ? slash + 1 : argv[0], "ssh"))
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
    run_isolated("ssh", test_ssh);
    free(self);
    run_isolated("default socket path", test_default_socket_path);
    return 0;
}
