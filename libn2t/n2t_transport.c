#define _GNU_SOURCE
#include "n2t_transport.h"
#include "n2t_io_internal.h"
#include "n2t_fd_internal.h"
#include "n2t_tmp_internal.h"
#include "n2t_platform.h"

#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <sodium.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

struct transport_ops {
    unsigned caps;
    ssize_t (*readv)(n2t_transport *, const struct iovec *, int);
    ssize_t (*writev)(n2t_transport *, const struct iovec *, int);
    int (*send_fd)(n2t_transport *, int);
    int (*recv_fd)(n2t_transport *, int *);
    int (*get_fd)(const n2t_transport *, int);
    int (*close)(n2t_transport *);
    void (*destroy)(n2t_transport *);
};

struct n2t_transport {
    const struct transport_ops *ops;
    int rfd, wfd;
    int64_t child;
    int watch_fd, ssh_report;
    int pending;
};

static int io_error(void)
{
    return errno == EWOULDBLOCK ? -EAGAIN : -errno;
}

static int close_error(int fd)
{
    int saved = errno;
    close(fd);
    errno = saved;
    return -saved;
}

static int poll_fd(const n2t_transport *t, int writing)
{
    int fd = writing ? t->wfd : t->rfd;
    return fd < 0 ? -EBADF : fd;
}

static int reap_child(n2t_transport *t)
{
    int64_t end = 0;
    int watch_fd = t->watch_fd;
    int options = WNOHANG;
    for (;;) {
        pid_t rc;
        int status;
        do {
            rc = waitpid(t->child, t->ssh_report >= 0 ? &status : NULL, options);
        } while (rc < 0 && errno == EINTR);
        if (rc == t->child && t->ssh_report >= 0 && WIFEXITED(status)) {
            unsigned char code = WEXITSTATUS(status);
            send(t->ssh_report, &code, 1, MSG_DONTWAIT | N2T_SEND_FLAGS);
        }
        if (rc == t->child || (rc < 0 && errno == ECHILD))
            return 0;
        if (rc < 0)
            return -errno;

        if (!end) {
            if (n2t_plat_signal_child(t->child, t->watch_fd, SIGTERM) < 0 && errno != ESRCH)
                return -errno;
            /* Preserve the former 19 x 5 ms grace period across signals. */
            end = deadline(95);
        }
        int ms = remaining(end);
        if (!ms) {
            if (n2t_plat_signal_child(t->child, t->watch_fd, SIGKILL) < 0 && errno != ESRCH)
                return -errno;
            options = 0; /* Reap without a final sleep. */
            continue;
        }
        if (watch_fd >= 0) {
            struct pollfd p = { .fd = watch_fd, .events = POLLIN };
            int ready;
            do {
                ready = poll(&p, 1, ms);
            } while (ready < 0 && errno == EINTR && (ms = remaining(end)));
            if (ready < 0 || (ready && !(p.revents & (POLLIN | POLLHUP))))
                watch_fd = -1; /* Fall back to sleeps but keep the signaling handle. */
            continue;
        }
        if (ms > 5)
            ms = 5;
        nanosleep(&(struct timespec){ .tv_nsec = ms * 1000000L }, NULL);
    }
}

static int close_stream(n2t_transport *t)
{
    int rc = 0;
    if (t->wfd >= 0 && close(t->wfd) < 0)
        rc = -errno;
    if (t->rfd >= 0 && t->rfd != t->wfd && close(t->rfd) < 0 && !rc)
        rc = -errno;
    t->rfd = t->wfd = -1;
    if (t->child > 0) {
        int status = reap_child(t);
        if (!status) {
            t->child = 0;
            if (t->watch_fd >= 0 && close(t->watch_fd) < 0)
                status = -errno;
            t->watch_fd = -1;
        }
        if (!rc)
            rc = status;
    }
    return rc;
}

static void destroy_stream(n2t_transport *t)
{
    if (t->ssh_report >= 0)
        close(t->ssh_report);
    if (t->watch_fd >= 0)
        close(t->watch_fd);
    free(t);
}

static ssize_t stream_read(n2t_transport *t, const struct iovec *iov, int count)
{
    ssize_t n = readv(t->rfd, iov, count);
    /* Any bridge output rules out a pre-session failure. */
    if (n > 0 && t->ssh_report >= 0) {
        close(t->ssh_report);
        t->ssh_report = -1;
    }
    return n;
}

static ssize_t pipe_write(n2t_transport *t, const struct iovec *iov, int count)
{
    return n2t_plat_write_no_sigpipe(t->wfd, iov, count);
}

static ssize_t socket_send(int fd, const struct msghdr *msg)
{
#if defined(MSG_NOSIGNAL) || defined(SO_NOSIGPIPE)
    return sendmsg(fd, msg, N2T_SEND_FLAGS);
#else
    return n2t_plat_sendmsg_no_sigpipe(fd, msg);
#endif
}

static ssize_t socket_write(n2t_transport *t, const struct iovec *iov, int count)
{
    struct msghdr msg = { .msg_iov = (struct iovec *)iov, .msg_iovlen = count };
    return socket_send(t->wfd, &msg);
}

union control_buffer {
    struct cmsghdr align;
    unsigned char bytes[CMSG_SPACE(sizeof(int))];
};

static int unix_send(n2t_transport *t, int fd)
{
    unsigned char marker = 0;
    struct iovec iov = { &marker, 1 };
    union control_buffer control = {0};
    struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1,
        .msg_control = control.bytes, .msg_controllen = sizeof control.bytes };
    struct cmsghdr *c = CMSG_FIRSTHDR(&msg);
    c->cmsg_level = SOL_SOCKET;
    c->cmsg_type = SCM_RIGHTS;
    c->cmsg_len = CMSG_LEN(sizeof fd);
    memcpy(CMSG_DATA(c), &fd, sizeof fd);
    ssize_t n;
    do {
        n = socket_send(t->wfd, &msg);
    } while (n < 0 && errno == EINTR);
    return n < 0 ? io_error() : (int)n;
}

static int unix_recv(n2t_transport *t, int *out)
{
    return n2t_plat_receive_unix_fd(t->rfd, out);
}

#define STREAM_OPS(write_fn) .readv = stream_read, .writev = write_fn, \
    .get_fd = poll_fd, .close = close_stream, .destroy = destroy_stream

static const struct transport_ops unix_ops = {
    STREAM_OPS(socket_write),
    .caps = N2T_TRANSPORT_CAP_STREAM | N2T_TRANSPORT_CAP_LOCAL |
            N2T_TRANSPORT_CAP_FD_PASSING,
    .send_fd = unix_send, .recv_fd = unix_recv
};
static const struct transport_ops tcp_ops = {
    STREAM_OPS(socket_write), .caps = N2T_TRANSPORT_CAP_STREAM
};
static const struct transport_ops stdio_ops = {
    STREAM_OPS(pipe_write), .caps = N2T_TRANSPORT_CAP_STREAM
};
static const struct transport_ops ssh_ops = {
    STREAM_OPS(pipe_write),
    .caps = N2T_TRANSPORT_CAP_STREAM | N2T_TRANSPORT_CAP_ENCRYPTED
};

static n2t_transport *wrap(int rfd, int wfd, const struct transport_ops *ops, int configured)
{
    n2t_transport *t = malloc(sizeof *t);
    if (!t)
        return NULL;
    if (!configured && (n2t_configure_fd(rfd, 1) < 0 || (wfd != rfd && n2t_configure_fd(wfd, 1) < 0))) {
        free(t);
        return NULL;
    }
    *t = (n2t_transport){ .ops = ops, .rfd = rfd, .wfd = wfd, .watch_fd = -1, .ssh_report = -1 };
    return t;
}

unsigned n2t_transport_capabilities(const n2t_transport *t)
{
    return t ? t->ops->caps : 0;
}

int n2t_transport_same_user(const n2t_transport *t)
{
    if (!(n2t_transport_capabilities(t) & N2T_TRANSPORT_CAP_FD_PASSING))
        return 0;
    uint64_t uid;
    return n2t_plat_peer_uid(n2t_transport_get_fd(t), &uid) == 0 && uid == geteuid();
}

int n2t_transport_get_fd(const n2t_transport *t)
{
    return t ? t->ops->get_fd(t, 0) : -EINVAL;
}

int n2t_transport_get_write_fd(const n2t_transport *t)
{
    return t ? t->ops->get_fd(t, 1) : -EINVAL;
}

int n2t_transport_close(n2t_transport *t)
{
    return t ? t->ops->close(t) : -EINVAL;
}

void n2t_transport_destroy(n2t_transport *t)
{
    if (t) {
        n2t_transport_close(t);
        t->ops->destroy(t);
    }
}

static ssize_t transfer(n2t_transport *t, const struct iovec *iov, int count,
                        int writing)
{
    if (!t || count < 0 || (!iov && count))
        return -EINVAL;
    if (t->rfd < 0)
        return -EBADF;
    if (t->pending) {
        int rc = n2t_transport_finish_connect(t);
        if (rc < 0)
            return rc;
    }
    ssize_t n;
    do {
        n = (writing ? t->ops->writev : t->ops->readv)(t, iov, count);
    } while (n < 0 && errno == EINTR);
    return n < 0 ? io_error() : n;
}

ssize_t n2t_transport_readv(n2t_transport *t, const struct iovec *iov, int count)
{
    return transfer(t, iov, count, 0);
}

ssize_t n2t_transport_writev(n2t_transport *t, const struct iovec *iov, int count)
{
    return transfer(t, iov, count, 1);
}

ssize_t n2t_transport_read(n2t_transport *t, void *buf, size_t len)
{
    return n2t_transport_readv(t, &(struct iovec){ buf, len }, 1);
}

ssize_t n2t_transport_write(n2t_transport *t, const void *buf, size_t len)
{
    return n2t_transport_writev(t, &(struct iovec){ (void *)buf, len }, 1);
}

int n2t_transport_send_fd(n2t_transport *t, int fd)
{
    if (!t)
        return -EINVAL;
    return t->ops->send_fd ? t->ops->send_fd(t, fd) : -ENOTSUP;
}

int n2t_transport_recv_fd(n2t_transport *t, int *out)
{
    if (!t || !out)
        return -EINVAL;
    *out = -1;
    return t->ops->recv_fd ? t->ops->recv_fd(t, out) : -ENOTSUP;
}

static int prepare_unix(int fd)
{
    struct sockaddr_storage addr;
    socklen_t len = sizeof addr;
    if (getsockname(fd, (struct sockaddr *)&addr, &len) < 0)
        return -1;
    int type;
    len = sizeof type;
    if (getsockopt(fd, SOL_SOCKET, SO_TYPE, &type, &len) < 0)
        return -1;
    if (addr.ss_family != AF_UNIX || type != SOCK_STREAM) {
        errno = EPROTOTYPE;
        return -1;
    }
    return n2t_plat_prepare_unix_stream(fd);
}

enum socket_origin { IMPORTED, ACCEPTED, CONNECTED, PAIRED };

static n2t_transport *wrap_socket(int fd, int tcp, enum socket_origin origin)
{
    /* Only our socket() and socketpair() guarantee Unix stream type and
     * default ancillary options. A listener can have custom options. */
    if (tcp) {
        int one = 1;
        if (setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one) < 0)
            return NULL;
    } else if ((origin == IMPORTED || origin == ACCEPTED) && prepare_unix(fd) < 0) {
        return NULL;
    }

    if (n2t_no_sigpipe(fd) < 0)
        return NULL;
    return wrap(fd, fd, tcp ? &tcp_ops : &unix_ops, origin != IMPORTED);
}

n2t_transport *n2t_transport_unix_from_fd(int fd)
{
    return wrap_socket(fd, 0, IMPORTED);
}

n2t_transport *n2t_transport_tcp_from_fd(int fd)
{
    return wrap_socket(fd, 1, IMPORTED);
}

static n2t_transport *adopt_socket(int fd, int tcp, enum socket_origin origin)
{
    if (fd < 0)
        return NULL;
    n2t_transport *t = wrap_socket(fd, tcp, origin);
    if (!t)
        close_error(fd);
    return t;
}

int n2t_transport_socketpair(n2t_transport **a, n2t_transport **b)
{
    if (!a || !b || a == b)
        return -EINVAL;
    *a = *b = NULL;
    int pair[2];
    if (n2t_socketpair(SOCK_STREAM, pair, 1) < 0)
        return -errno;
    n2t_transport *first = adopt_socket(pair[0], 0, PAIRED);
    if (!first)
        return close_error(pair[1]);
    *b = adopt_socket(pair[1], 0, PAIRED);
    if (!*b) {
        int rc = -errno;
        n2t_transport_destroy(first);
        return rc;
    }
    *a = first;
    return 0;
}

static n2t_transport *accept_socket(int listener, int tcp)
{
    int fd;
    do {
        fd = n2t_accept(listener, 1);
    } while (fd < 0 && errno == EINTR);
    if (fd < 0 && errno == EWOULDBLOCK)
        errno = EAGAIN;
    return adopt_socket(fd, tcp, ACCEPTED);
}

n2t_transport *n2t_transport_unix_accept(int listener)
{
    return accept_socket(listener, 0);
}

n2t_transport *n2t_transport_tcp_accept(int listener)
{
    return accept_socket(listener, 1);
}

/* A NULL pending argument selects listen. Never unlink an existing path. */
static int open_socket(const struct sockaddr *addr, socklen_t len, int backlog,
                       int *pending)
{
    int fd = n2t_socket(addr->sa_family, SOCK_STREAM, 1);
    if (fd < 0)
        return -errno;
    if (pending) {
        *pending = 0;
        if (connect(fd, addr, len) < 0) {
            /* AF_UNIX EAGAIN means backlog full, not an in-flight connect. */
            if (errno != EINPROGRESS && errno != EINTR)
                return close_error(fd);
            *pending = 1;
        }
    } else {
        int one = 1;
        if (addr->sa_family != AF_UNIX &&
            setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one) < 0)
            return close_error(fd);
        if (bind(fd, addr, len) < 0)
            return close_error(fd);
        if (listen(fd, backlog) < 0)
            return close_error(fd);
    }
    return fd;
}

static int connect_result(int fd, int *pending)
{
    int error;
    socklen_t len = sizeof error;
    if (getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &len) < 0)
        return -errno;
    /* SO_ERROR is cleared by getsockopt. Preserve failures for later I/O. */
    *pending = -error;
    return *pending;
}

int n2t_transport_finish_connect(n2t_transport *t)
{
    if (!t)
        return -EINVAL;
    if (t->rfd < 0)
        return -EBADF;
    if (t->pending <= 0)
        return t->pending;
    struct pollfd p = { .fd = t->wfd, .events = POLLOUT };
    int rc;
    do {
        rc = poll(&p, 1, 0);
    } while (rc < 0 && errno == EINTR);
    if (rc <= 0)
        return rc ? io_error() : -EAGAIN;
    return connect_result(t->wfd, &t->pending);
}

int n2t_default_socket_path(char *out, size_t cap)
{
    return n2t_plat_default_socket_path(out, cap);
}

static int unix_socket(const char *path, int backlog, int *pending)
{
    struct sockaddr_un addr = { .sun_family = AF_UNIX };
    if (!path || !*path)
        return -EINVAL;
    size_t len = strlen(path);
    if (len >= sizeof addr.sun_path)
        return -ENAMETOOLONG;
    memcpy(addr.sun_path, path, len + 1);
    return open_socket((struct sockaddr *)&addr, sizeof addr, backlog, pending);
}

int n2t_transport_unix_listen(const char *path, int backlog)
{
    return unix_socket(path, backlog, NULL);
}

static n2t_transport *connected_socket(int fd, int tcp, int pending)
{
    if (fd < 0) {
        errno = -fd;
        return NULL;
    }
    n2t_transport *t = adopt_socket(fd, tcp, CONNECTED);
    if (t)
        t->pending = pending;
    return t;
}

n2t_transport *n2t_transport_unix_connect(const char *path)
{
    int pending = 0;
    int fd = unix_socket(path, 0, &pending);
    return connected_socket(fd, 0, pending);
}

static const struct addrinfo *next_family(const struct addrinfo *ai, int family)
{
    while (ai && family && ai->ai_addr->sa_family != family)
        ai = ai->ai_next;
    return ai;
}

/* Follow resolver order until a pending address stalls. Then allow two
 * attempts, preferring different families while both have candidates. */
static int dial_addresses(const struct addrinfo *list, int64_t end)
{
    enum { STAGGER_MS = 250, ATTEMPT_MS = 2000 };
    struct pollfd fds[2] = {{-1, POLLOUT, 0}, {-1, POLLOUT, 0}};
    const struct addrinfo *next[2] = {list, NULL};
    int family[2] = {0, 0};
    int owner[2] = {0, 1};
    int64_t started[2] = {0, 0};
    int slots = 1, result = -EADDRNOTAVAIL;
    /* Cache the first alternate across refusals in the same family. */
    int preferred = 0;
    for (;;) {
        for (int i = 0; i < slots; ++i) {
            while (fds[i].fd < 0) {
                /* Once the lists are split, an exhausted family can lend
                 * its slot to the next address of the remaining family. */
                int source = slots == 2 && !next[i] ? 1 - i : i;
                const struct addrinfo *ai = next[source];
                if (!ai) break;
                if (!remaining(end)) goto timeout;
                next[source] = next_family(ai->ai_next, family[source]);
                if (slots == 1 && preferred != ai->ai_addr->sa_family) {
                    preferred = ai->ai_addr->sa_family;
                    family[1] = preferred == AF_INET ? AF_INET6 : AF_INET;
                    next[1] = next_family(next[0], family[1]);
                }
                int pending;
                result = open_socket(ai->ai_addr, ai->ai_addrlen, 0, &pending);
                if (result < 0) continue;
                if (!pending) goto done;
                fds[i].fd = result;
                owner[i] = source;
                if (next[source]) started[i] = now_ms();
            }
        }
        if (fds[0].fd < 0 && fds[1].fd < 0) break;
        /* Retire the oldest stalled attempt only if its family has a
         * replacement. The last address keeps the full setup budget. */
        int64_t wake = end;
        int retry = -1;
        for (int i = 0; i < slots; ++i) {
            if (fds[i].fd < 0 || !next[owner[i]]) continue;
            int64_t at = started[i] + (slots == 1 ? STAGGER_MS : ATTEMPT_MS);
            /* Avoid abandoning a socket for a very short final try. */
            if (slots == 2 && end >= 0 && end - at < STAGGER_MS) continue;
            if (wake < 0 || at < wake) {
                wake = at;
                retry = i;
            }
        }
        int rc = poll(fds, fds[1].fd < 0 ? 1 : 2, remaining(wake));
        if (rc < 0) {
            if (errno == EINTR && remaining(end)) continue;
            result = errno == EINTR ? -ETIMEDOUT : io_error();
            break;
        }
        if (!rc) {
            if (retry < 0) goto timeout;
            if (slots == 1) {
                family[0] = preferred;
                next[0] = next_family(next[0], family[0]);
                slots = 2;
            } else {
                close(fds[retry].fd);
                fds[retry].fd = -1;
            }
            continue;
        }
        for (int i = 0; i < slots; ++i) {
            if (fds[i].fd < 0 || !fds[i].revents) continue;
            int pending = 1;
            result = connect_result(fds[i].fd, &pending);
            if (pending > 0) goto done; /* SO_ERROR query failed. */
            if (!result) {
                result = fds[i].fd;
                goto done;
            }
            close(fds[i].fd);
            fds[i].fd = -1;
        }
    }
    goto done;
timeout:
    result = -ETIMEDOUT;
done:
    for (int i = 0; i < slots; ++i)
        if (fds[i].fd >= 0 && fds[i].fd != result)
            close(fds[i].fd);
    return result;
}

static int tcp_socket(const char *host, uint16_t port, int backlog, int *pending,
                      int timeout_ms)
{
    if (pending && (!host || !*host))
        return -EINVAL;
    char service[6];
    snprintf(service, sizeof service, "%u", (unsigned)port);
    struct addrinfo hints = { .ai_family = AF_UNSPEC, .ai_socktype = SOCK_STREAM,
        .ai_protocol = IPPROTO_TCP, .ai_flags = pending ? 0 : AI_PASSIVE };
    struct addrinfo *list;
    int rc = getaddrinfo(host, service, &hints, &list);
    if (rc == EAI_SYSTEM)
        return -errno;
    if (rc == EAI_AGAIN)
        return -EAGAIN;
    if (rc == EAI_MEMORY)
        return -ENOMEM;
    if (rc)
        return -EHOSTUNREACH;
    /* Only the synchronous SDK can switch sockets after EINPROGRESS.
     * The asynchronous API has already promised a stable poll fd. */
    int fd = -EADDRNOTAVAIL;
    if (timeout_ms) {
        fd = dial_addresses(list, deadline(timeout_ms));
    } else {
        for (struct addrinfo *ai = list; ai; ai = ai->ai_next) {
            fd = open_socket(ai->ai_addr, ai->ai_addrlen, backlog, pending);
            if (fd >= 0) break;
        }
    }
    freeaddrinfo(list);
    return fd;
}

int n2t_transport_tcp_listen(const char *host, uint16_t port, int backlog)
{
    return tcp_socket(host, port, backlog, NULL, 0);
}

n2t_transport *n2t_transport_tcp_connect(const char *host, uint16_t port)
{
    int pending = 0;
    int fd = tcp_socket(host, port, 0, &pending, 0);
    return connected_socket(fd, 1, pending);
}

n2t_transport *n2t_transport_tcp_dial(const char *host, uint16_t port, int timeout_ms)
{
    int pending = 0;
    int fd = tcp_socket(host, port, 0, &pending, timeout_ms);
    return connected_socket(fd, 1, pending);
}

n2t_transport *n2t_transport_stdio_open(int rfd, int wfd)
{
    return wrap(rfd, wfd, &stdio_ops, 0);
}

/* Keep both ends above stderr so dup2 works even with closed stdio slots.
 * Only the parent ends become nonblocking. */
static int make_pipe(int p[2])
{
    if (n2t_pipe(p, 0) < 0)
        return -1;
    for (int i = 0; i < 2; ++i) {
        if (p[i] <= STDERR_FILENO) {
            int fd = fcntl(p[i], F_DUPFD_CLOEXEC, STDERR_FILENO + 1);
            if (fd < 0)
                goto fail;
            close(p[i]);
            p[i] = fd;
        }
    }
    return 0;
fail:
    close_error(p[0]);
    close_error(p[1]);
    return -1;
}

static int ssh_open_private(char *path, size_t cap, const char *name)
{
    if (!path || !cap)
        return -EINVAL;
    const char *base = getenv("XDG_CONFIG_HOME");
    const char *suffix = "/n2t";
    if (!base || *base != '/') {
        base = getenv("HOME");
        suffix = "/.config/n2t";
    }
    if (!base || *base != '/')
        return -ENOENT;
    int n = snprintf(path, cap, "%s%s", base, suffix);
    if (n < 0 || (size_t)n >= cap)
        return -ENAMETOOLONG;
    struct stat st;
    if (lstat(path, &st))
        return -errno;
    if (!S_ISDIR(st.st_mode) || st.st_uid != getuid() || (st.st_mode & (S_IWGRP | S_IWOTH)))
        return -EACCES;
    int len = snprintf(path + n, cap - n, "/%s", name);
    if (len < 0 || (size_t)len >= cap - n)
        return -ENAMETOOLONG;
    if ((st.st_mode & 07777) != 0700) {
        /* A directory used only for cli.lua need not be private. */
        return lstat(path, &st) && errno == ENOENT ? -ENOENT : -EACCES;
    }
    int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK | O_NOFOLLOW | O_NOCTTY);
    if (fd < 0)
        return -errno;
    if (fstat(fd, &st))
        return close_error(fd);
    if (!S_ISREG(st.st_mode) || st.st_uid != getuid() || (st.st_mode & 07777) != 0600 ||
        st.st_nlink != 1) {
        close(fd);
        return -EACCES;
    }
    return fd;
}

int n2t_ssh_open_config(char *path, size_t cap)
{
    return ssh_open_private(path, cap, "ssh_config");
}

static int ssh_config(const char *host, char *path, size_t cap, crypto_generichash_state *hash)
{
    if (!host || !*host || !path || !cap || strpbrk(host, " \t\r\n*?!"))
        return 0;
    int fd = n2t_ssh_open_config(path, cap);
    if (fd < 0)
        return fd == -ENOENT ? 0 : fd;
    if (hash && (sodium_init() < 0 ||
                 crypto_generichash_init(hash, NULL, 0, crypto_generichash_BYTES))) {
        close(fd);
        return -EIO;
    }
    FILE *file = fdopen(fd, "r");
    if (!file)
        return close_error(fd);
    char *line = NULL;
    size_t size = 0, len = strlen(host);
    int found = 0;
    ssize_t count;
    while ((count = getline(&line, &size, file)) >= 0) {
        if (memchr(line, 0, count)) {
            found = -EINVAL;
            break;
        }
        if (hash)
            crypto_generichash_update(hash, (const unsigned char *)line, count);
        if (count && line[count - 1] == '\n') --count;
        if (count && line[count - 1] == '\r') --count;
        if ((size_t)count == 5 + len && !memcmp(line, "Host ", 5) && !memcmp(line + 5, host, len))
            found = 1;
    }
    if (found >= 0 && (ferror(file) || !feof(file)))
        found = -EIO;
    free(line);
    fclose(file);
    return found;
}

int n2t_ssh_config_for_host(const char *host, char *path, size_t cap)
{
    return ssh_config(host, path, cap, NULL);
}

static int ssh_control_dir(const char *base, char dir[N2T_SOCKET_PATH_CAP], size_t name_len)
{
    if (!base || *base != '/' || strpbrk(base, "%$\\'\" \t\r\n"))
        return 0;
    int n = snprintf(dir, N2T_SOCKET_PATH_CAP, "%s/n2t-%lu", base, (unsigned long)getuid());
    /* Allow for /, the expanded socket name, OpenSSH's temporary suffix and NUL. */
    if (n < 0 || (size_t)n + 1 + name_len + 17 + 1 > N2T_SOCKET_PATH_CAP)
        return 0;
    if (mkdir(dir, 0700) && errno != EEXIST)
        return 0;
    struct stat st;
    return !lstat(dir, &st) && S_ISDIR(st.st_mode) && st.st_uid == getuid() &&
           (st.st_mode & 0777) == 0700;
}

static int ssh_control_base(char dir[N2T_SOCKET_PATH_CAP], size_t name_len)
{
    char prefix_tmp[PATH_MAX];
    return ssh_control_dir(getenv("XDG_RUNTIME_DIR"), dir, name_len) ||
           ssh_control_dir(getenv("TMPDIR"), dir, name_len) ||
           ssh_control_dir(n2t_prefix_tmp_dir(prefix_tmp), dir, name_len) ||
           ssh_control_dir("/tmp", dir, name_len);
}

static int ssh_saved_policy(const char *destination, char *path, size_t cap,
                            char digest[N2T_SSH_DIGEST_CAP])
{
    crypto_generichash_state hash;
    unsigned char bytes[crypto_generichash_BYTES];
    const char *at = strrchr(destination, '@');
    int rc = ssh_config(at ? at + 1 : destination, path, cap, &hash);
    if (rc <= 0)
        return rc;
    /* NUL cannot occur in config text, paths or destinations. */
    crypto_generichash_update(&hash, (const unsigned char *)"", 1);
    crypto_generichash_update(&hash, (const unsigned char *)path, strlen(path) + 1);
    crypto_generichash_update(&hash, (const unsigned char *)destination, strlen(destination) + 1);
    char known[PATH_MAX];
    int fd = ssh_open_private(known, sizeof known, "known_hosts");
    if (fd < 0)
        return fd;
    unsigned char buf[4096];
    ssize_t count;
    int empty = 1;
    while ((count = read(fd, buf, sizeof buf)) > 0) {
        crypto_generichash_update(&hash, buf, count);
        empty = 0;
    }
    if (count < 0)
        return close_error(fd);
    close(fd);
    if (empty)
        return -EACCES;
    crypto_generichash_final(&hash, bytes, sizeof bytes);
    sodium_bin2base64(digest, N2T_SSH_DIGEST_CAP, bytes, sizeof bytes,
                      sodium_base64_VARIANT_URLSAFE_NO_PADDING);
    return 1;
}

int n2t_ssh_policy_for_destination(const char *destination, char *path, size_t cap,
                                   n2t_ssh_policy *policy)
{
    if (!destination || !path || !cap || !policy)
        return -EINVAL;
    *policy = (n2t_ssh_policy){0};
    int saved = ssh_saved_policy(destination, path, cap, policy->digest);
    if (saved < 0)
        return saved;
    const char *socket = getenv("N2T_SSH_CONTROL_PATH");
    const char *target = getenv("N2T_SSH_CONTROL_HOST");
    const char *expected = getenv("N2T_SSH_CONTROL_POLICY");
    if (socket && *socket && target && !strcmp(destination, target) &&
        !strcmp(expected ? expected : "", policy->digest)) {
        policy->supplied = socket;
    } else if (saved) {
        const char *auto_ssh = getenv("N2T_SSH_AUTO");
        if ((!auto_ssh || strcmp(auto_ssh, "0")) &&
            ssh_control_base(policy->control, strlen(policy->digest))) {
            size_t len = strlen(policy->control);
            snprintf(policy->control + len, sizeof policy->control - len, "/%s", policy->digest);
        } else {
            strcpy(policy->control, "none");
        }
    }
    return saved;
}

static int ssh_control_option(const char *host, char *option, size_t cap)
{
    char dir[N2T_SOCKET_PATH_CAP];
    if (!ssh_control_base(dir, 17 + 40))
        return 0;
    /* %C alone can merge distinct aliases or ambiguous host/port pairs. */
    uint64_t hash = UINT64_C(14695981039346656037);
    for (const unsigned char *p = (const unsigned char *)host; *p; ++p)
        hash = (hash ^ *p) * UINT64_C(1099511628211);
    int n = snprintf(option, cap, "ControlPath=%s/%016llx-%%C", dir, (unsigned long long)hash);
    return n > 0 && (size_t)n < cap;
}

static int ssh_run(char *const argv[], int quiet, int *configured)
{
    posix_spawn_file_actions_t actions;
    int error = posix_spawn_file_actions_init(&actions);
    if (error)
        return -error;
    int out[2];
    if (configured && make_pipe(out) < 0) {
        posix_spawn_file_actions_destroy(&actions);
        return -errno;
    }
    for (int fd = 0; quiet && !error && fd <= STDERR_FILENO; ++fd) {
        if (configured && fd == STDOUT_FILENO)
            error = posix_spawn_file_actions_adddup2(&actions, out[1], fd);
        else
            error = posix_spawn_file_actions_addopen(&actions, fd, "/dev/null", O_RDWR, 0);
    }
    pid_t pid;
    if (!error)
        error = posix_spawnp(&pid, argv[0], &actions, NULL, argv, environ);
    posix_spawn_file_actions_destroy(&actions);
    if (configured) {
        close(out[1]);
        FILE *config = error ? NULL : fdopen(out[0], "r");
        if (config) {
            char *line = NULL;
            size_t cap = 0;
            while (getline(&line, &cap, config) >= 0) {
                if (!strncmp(line, "controlpath ", 12) && strcmp(line + 12, "none\n"))
                    *configured = 1;
            }
            if (!feof(config)) *configured = 1;
            free(line);
            fclose(config);
        } else {
            close(out[0]);
            *configured = 1;
        }
    }
    if (error)
        return -error;
    int status;
    while (waitpid(pid, &status, 0) < 0)
        if (errno != EINTR) return -errno;
    return WIFEXITED(status) ? WEXITSTATUS(status) : -EINTR;
}

static void ssh_target(char **args, char *config, const char *host, const char *remote_cmd)
{
    while (*args)
        ++args;
    if (config) {
        *args++ = "-F";
        *args++ = config;
    }
    *args++ = "--";
    *args++ = (char *)host;
    *args = (char *)remote_cmd;
}

static int ssh_needs_control_path(const char *host)
{
    char *query[] = {"ssh", "-G", "--", (char *)host, NULL};
    int configured = 0;
    return ssh_run(query, 1, &configured) == 0 && !configured;
}

static int ssh_master_step(char **args, int quiet, const char *host, const char *digest)
{
    int rc = ssh_run(args, quiet, NULL);
    /* A check or password prompt can outlive a re-pair. Revalidate before the next -F. */
    if (rc >= 0 && *digest) {
        char path[PATH_MAX], current[N2T_SSH_DIGEST_CAP];
        int saved = ssh_saved_policy(host, path, sizeof path, current);
        if (saved < 0)
            return saved;
        if (!saved || strcmp(current, digest))
            return -EACCES;
    }
    return rc;
}

static int ssh_master(const char *host, char *option, char *config, const char *digest)
{
    char *check[10] = {"ssh", "-O", "check", "-o", option};
    char *master[15] = {"ssh", "-MNf", "-o", "BatchMode=yes", "-o", "ControlMaster=auto",
                        "-o", option, "-o", "ControlPersist=10m"};
    ssh_target(check, config, host, NULL);
    ssh_target(master, config, host, NULL);
    int rc = ssh_master_step(check, 1, host, digest);
    if (rc <= 0) return rc;
    rc = ssh_master_step(master, 1, host, digest);
    if (rc <= 0) return rc;
    /* Never prompt from a background worker or after a scoped login lost its policy. */
    const char *control = getenv("N2T_SSH_CONTROL_PATH");
    if (tcgetpgrp(STDIN_FILENO) != getpgrp() || (control && *control))
        return rc;
    /* Drop -o BatchMode=yes so the retry inherits the host policy. */
    master[2] = master[0];
    master[3] = master[1];
    return ssh_master_step(master + 2, 0, host, digest);
}

n2t_transport *n2t_transport_ssh_spawn(const char *host, const char *remote_cmd)
{
    if (!host || !*host || !remote_cmd || !*remote_cmd) {
        errno = EINVAL;
        return NULL;
    }
    char ssh_exec[4096];
    int rc = n2t_plat_resolve_ssh(ssh_exec, sizeof ssh_exec);
    if (rc < 0) {
        errno = -rc;
        return NULL;
    }
    char file[PATH_MAX];
    n2t_ssh_policy policy;
    rc = n2t_ssh_policy_for_destination(host, file, sizeof file, &policy);
    if (rc < 0) {
        errno = -rc;
        return NULL;
    }
    char *config = rc ? file : NULL;
    char *argv[17] = { "ssh", "-T", "-o", "BatchMode=yes" };
    int n = 4;
    char option[sizeof "ControlPath=" + N2T_SOCKET_PATH_CAP];
    const char *auto_ssh = getenv("N2T_SSH_AUTO");
    const char *batch = getenv("N2T_SSH_BATCH");
    const char *attempt = getenv("N2T_SSH_ATTEMPT_FD");
    int interactive = !attempt && (!auto_ssh || strcmp(auto_ssh, "0")) &&
                      isatty(STDIN_FILENO) && isatty(STDERR_FILENO);
    if (policy.supplied) {
        argv[n++] = "-S";
        argv[n++] = (char *)policy.supplied;
        argv[n++] = "-oControlMaster=no";
        /* A lost master can cause OpenSSH to start a fresh connection. */
        argv[n++] = "-oStrictHostKeyChecking=yes";
        argv[n++] = "-oUpdateHostKeys=no";
    } else if (config || (interactive && ssh_needs_control_path(host) &&
                          ssh_control_option(host, option, sizeof option))) {
        if (config)
            snprintf(option, sizeof option, "ControlPath=%s", policy.control);
        if (interactive && strcmp(policy.control, "none") && (!batch || strcmp(batch, "1"))) {
            rc = ssh_master(host, option, config, policy.digest);
            if (rc) {
                errno = rc < 0 ? -rc : EACCES;
                return NULL;
            }
        }
        argv[n++] = "-o";
        argv[n++] = option;
        if (config)
            argv[n++] = "-oStrictHostKeyChecking=yes";
    }
    int in[2], out[2];
    if (make_pipe(in) < 0)
        return NULL;
    if (make_pipe(out) < 0)
        goto fail_in;
    n2t_transport *t = wrap(out[0], in[1], &ssh_ops, 0);
    if (!t)
        goto fail_out;

    /* --connect owns prompting. The private socket must not reach ssh or the app's command. */
    char request[N2T_SSH_DIGEST_CAP + N2T_SOCKET_PATH_CAP];
    if (attempt) {
        if (!strcmp(attempt, "3")) {
            t->ssh_report = 3;
            size_t digest = strlen(policy.digest);
            ssize_t len = recv(t->ssh_report, request, sizeof request - 1, MSG_DONTWAIT);
            if (len <= (ssize_t)digest + 1 || memcmp(request, policy.digest, digest) ||
                request[digest] != '\n' || request[digest + 1] != '/' ||
                n2t_configure_fd(t->ssh_report, 0) < 0) {
                destroy_stream(t);
                errno = EACCES;
                goto fail_out;
            }
            request[len] = '\0';
            argv[n++] = "-E";
            argv[n++] = request + digest + 1;
        }
        unsetenv("N2T_SSH_ATTEMPT_FD");
    }
    ssh_target(argv, config, host, remote_cmd);
    rc = n2t_plat_spawn_ssh(ssh_exec, argv, in, out, &t->child);
    if (rc < 0) {
        destroy_stream(t);
        errno = -rc;
        goto fail_out;
    }
    t->watch_fd = n2t_plat_watch_child(t->child);
    if (t->watch_fd < 0 && errno == ESRCH)
        t->child = 0; /* Already reaped. */
    close(in[0]);
    close(out[1]);
    return t;

fail_out:
    close_error(out[0]);
    close_error(out[1]);
fail_in:
    close_error(in[0]);
    close_error(in[1]);
    return NULL;
}
