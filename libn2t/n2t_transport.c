#define _GNU_SOURCE
#include "n2t_transport.h"
#include "n2t_io_internal.h"
#include "n2t_fd_internal.h"
#include "n2t_tmp_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <spawn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef __APPLE__
#include <sys/param.h>
#endif
#include <sys/socket.h>
#include <sys/stat.h>
#ifdef __linux__
#include <sys/syscall.h>
/* Linux UAPI value, also needed with older libc headers. */
#ifndef SCM_PIDFD
#define SCM_PIDFD 0x04
#endif
#endif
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
    pid_t child;
    int pidfd;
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

static int signal_child(const n2t_transport *t, int sig)
{
#ifdef SYS_pidfd_send_signal
    if (t->pidfd >= 0)
        return syscall(SYS_pidfd_send_signal, t->pidfd, sig, NULL, 0);
#endif
    /* With exclusive wait ownership, even an exited child holds its PID
     * until we reap it. Automatic reaping would invalidate that guarantee. */
    struct sigaction action;
    if (sigaction(SIGCHLD, NULL, &action) < 0)
        return -1;
    if (action.sa_handler == SIG_IGN || (action.sa_flags & SA_NOCLDWAIT)) {
        errno = ENOTSUP;
        return -1;
    }
    return kill(t->child, sig);
}

static int reap_child(n2t_transport *t)
{
    int64_t end = 0;
    int pidfd = t->pidfd;
    int options = WNOHANG;
    for (;;) {
        pid_t rc;
        do {
            rc = waitpid(t->child, NULL, options);
        } while (rc < 0 && errno == EINTR);
        if (rc == t->child || (rc < 0 && errno == ECHILD))
            return 0;
        if (rc < 0)
            return -errno;

        if (!end) {
            if (signal_child(t, SIGTERM) < 0 && errno != ESRCH)
                return -errno;
            /* Preserve the former 19 x 5 ms grace period across signals. */
            end = deadline(95);
        }
        int ms = remaining(end);
        if (!ms) {
            if (signal_child(t, SIGKILL) < 0 && errno != ESRCH)
                return -errno;
            options = 0; /* Reap without a final sleep. */
            continue;
        }
        if (pidfd >= 0) {
            struct pollfd p = { .fd = pidfd, .events = POLLIN };
            int ready;
            do {
                ready = poll(&p, 1, ms);
            } while (ready < 0 && errno == EINTR && (ms = remaining(end)));
            if (ready < 0 || (ready && !(p.revents & (POLLIN | POLLHUP))))
                pidfd = -1; /* Fall back to sleeps but keep the signaling handle. */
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
            if (t->pidfd >= 0 && close(t->pidfd) < 0)
                status = -errno;
            t->pidfd = -1;
        }
        if (!rc)
            rc = status;
    }
    return rc;
}

static void destroy_stream(n2t_transport *t)
{
    if (t->pidfd >= 0)
        close(t->pidfd);
    free(t);
}

static ssize_t stream_read(n2t_transport *t, const struct iovec *iov, int count)
{
    return readv(t->rfd, iov, count);
}

/* A closed pipe must yield -EPIPE without changing global signal handlers.
 * Consume only a newly generated SIGPIPE before restoring the thread mask. */
static ssize_t guarded_write(int fd, const struct iovec *iov, int count,
                             const struct msghdr *msg)
{
    sigset_t mask, old, pending;
    sigemptyset(&mask);
    sigaddset(&mask, SIGPIPE);
    int rc = pthread_sigmask(SIG_BLOCK, &mask, &old);
    if (rc) {
        errno = rc;
        return -1;
    }
    int was_pending = sigpending(&pending) < 0 || sigismember(&pending, SIGPIPE);
    ssize_t n = msg ? sendmsg(fd, msg, 0) : writev(fd, iov, count);
    int saved = errno;
    if (n < 0 && saved == EPIPE && !was_pending) {
#ifdef __APPLE__
        int sig;
        if (!sigpending(&pending) && sigismember(&pending, SIGPIPE))
            sigwait(&mask, &sig);
#else
        while (sigtimedwait(&mask, NULL, &(struct timespec){0}) < 0 && errno == EINTR)
            continue;
#endif
    }
    pthread_sigmask(SIG_SETMASK, &old, NULL);
    errno = saved;
    return n;
}

static ssize_t pipe_write(n2t_transport *t, const struct iovec *iov, int count)
{
    return guarded_write(t->wfd, iov, count, NULL);
}

static ssize_t socket_send(int fd, const struct msghdr *msg)
{
#if defined(MSG_NOSIGNAL) || defined(SO_NOSIGPIPE)
    return sendmsg(fd, msg, N2T_SEND_FLAGS);
#else
    return guarded_write(fd, NULL, 0, msg);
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
    unsigned char marker;
    struct iovec iov = { &marker, 1 };
#if defined(__APPLE__) || defined(__linux__)
    union {
        struct cmsghdr align;
#ifdef __APPLE__
        /* XNU installs all rights before truncating copyout. sockargs bounds
         * the entire control message by MCLBYTES. */
        unsigned char bytes[MCLBYTES];
#else
        /* SO_PASSCRED adds SCM_CREDENTIALS alongside SCM_RIGHTS. */
        unsigned char bytes[CMSG_SPACE(sizeof(int)) + CMSG_SPACE(sizeof(struct ucred))];
#endif
    } control;
#else
    union control_buffer control;
#endif
    struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1,
        .msg_control = control.bytes, .msg_controllen = sizeof control.bytes };
    int flags = 0;
#ifdef MSG_CMSG_CLOEXEC
    flags = MSG_CMSG_CLOEXEC;
#endif
    ssize_t n;
    do {
        n = recvmsg(t->rfd, &msg, flags);
    } while (n < 0 && errno == EINTR);
    if (n < 0)
        return io_error();

    /* Alignment padding can fit another fd. Even on MSG_CTRUNC, every
     * descriptor delivered in the visible prefix belongs to us. */
    int fd = -1;
    int error = (msg.msg_flags & (MSG_CTRUNC | MSG_TRUNC)) ? -EMSGSIZE : 0;
    for (struct cmsghdr *c = CMSG_FIRSTHDR(&msg); c; c = CMSG_NXTHDR(&msg, c)) {
        if (c->cmsg_level != SOL_SOCKET)
            continue;
#ifdef SCM_PIDFD
        if (c->cmsg_type == SCM_PIDFD && c->cmsg_len >= CMSG_LEN(sizeof(int))) {
            int pidfd;
            memcpy(&pidfd, CMSG_DATA(c), sizeof pidfd);
            close(pidfd);
            continue;
        }
#endif
        if (c->cmsg_type != SCM_RIGHTS)
            continue;
        size_t available = control.bytes + msg.msg_controllen - (unsigned char *)c;
        size_t len = c->cmsg_len;
        if (len > available) {
            len = available;
            error = -EMSGSIZE;
        }
        for (size_t off = 0; CMSG_LEN(off + sizeof(int)) <= len;
             off += sizeof(int)) {
            int received;
            memcpy(&received, CMSG_DATA(c) + off, sizeof received);
            if (fd < 0) {
                fd = received;
            } else {
                close(received);
                error = -EMSGSIZE;
            }
        }
    }
    if (fd < 0)
        return error ? error : (n ? -EPROTO : 0);
#ifndef MSG_CMSG_CLOEXEC
    if (fcntl(fd, F_SETFD, FD_CLOEXEC) < 0)
        error = -errno;
#endif
    if (error || !n || marker != 0) {
        close(fd);
        return error ? error : -EPROTO;
    }
    *out = fd;
    return 1;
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
    *t = (n2t_transport){ .ops = ops, .rfd = rfd, .wfd = wfd, .pidfd = -1 };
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
    int fd = n2t_transport_get_fd(t);
#if defined(__APPLE__) || defined(__FreeBSD__) || defined(__NetBSD__) || defined(__DragonFly__)
    uid_t uid;
    gid_t gid;
    return getpeereid(fd, &uid, &gid) == 0 && uid == geteuid();
#elif defined(SO_PEERCRED) && (defined(__linux__) || defined(__OpenBSD__))
#if defined(__OpenBSD__)
    struct sockpeercred peer;
#else
    struct ucred peer;
#endif
    socklen_t len = sizeof peer;
    return getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &peer, &len) == 0 &&
           len == sizeof peer && peer.uid == geteuid();
#else
    (void)fd;
    return 0;
#endif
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
#ifdef SO_PASSPIDFD
    int off = 0;
    if (setsockopt(fd, SOL_SOCKET, SO_PASSPIDFD, &off, sizeof off) < 0 &&
        errno != ENOPROTOOPT && errno != EINVAL)
        return -1;
#endif
    return 0;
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
    if (!out) return -EINVAL;
    const char *dir = getenv("XDG_RUNTIME_DIR");
#ifdef __ANDROID__
    char prefix_tmp[PATH_MAX];
    if (!dir || !*dir) {
        dir = getenv("TMPDIR");
        if (!dir || *dir != '/')
            dir = n2t_prefix_tmp_dir(prefix_tmp);
    }
#elif defined(__APPLE__)
    if (!dir || !*dir) dir = getenv("TMPDIR");
#endif
    if (cap > N2T_SOCKET_PATH_CAP) cap = N2T_SOCKET_PATH_CAP;
    int n = dir && *dir
        ? snprintf(out, cap, "%s%sn2t.sock", dir, dir[strlen(dir) - 1] == '/' ? "" : "/")
        : snprintf(out, cap, "/tmp/n2t-%lu.sock", (unsigned long)getuid());
    return n < 0 || (size_t)n >= cap ? -ENAMETOOLONG : 0;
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

static int ssh_control_dir(const char *base, char dir[N2T_SOCKET_PATH_CAP])
{
    if (!base || *base != '/' || strpbrk(base, "%$\\'\" \t\r\n"))
        return 0;
    int n = snprintf(dir, N2T_SOCKET_PATH_CAP, "%s/n2t-%lu", base, (unsigned long)getuid());
    /* Allow for /, the destination hash and dash, expanded %C, OpenSSH's temporary suffix and NUL. */
    if (n < 0 || (size_t)n + 1 + 17 + 40 + 17 + 1 > N2T_SOCKET_PATH_CAP)
        return 0;
    if (mkdir(dir, 0700) && errno != EEXIST)
        return 0;
    struct stat st;
    return !lstat(dir, &st) && S_ISDIR(st.st_mode) && st.st_uid == getuid() &&
           (st.st_mode & 0777) == 0700;
}

static int ssh_control_option(const char *host, char *option, size_t cap)
{
    char dir[N2T_SOCKET_PATH_CAP], prefix_tmp[PATH_MAX];
    if (!ssh_control_dir(getenv("XDG_RUNTIME_DIR"), dir) &&
        !ssh_control_dir(getenv("TMPDIR"), dir) &&
        !ssh_control_dir(n2t_prefix_tmp_dir(prefix_tmp), dir) &&
        !ssh_control_dir("/tmp", dir))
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

static int ssh_needs_control_path(char *host)
{
    char *query[] = {"ssh", "-G", "--", host, NULL};
    int configured = 0;
    return ssh_run(query, 1, &configured) == 0 && !configured;
}

static int ssh_master(char *host, char *option)
{
    char *check[] = {"ssh", "-O", "check", "-o", option, "--", host, NULL};
    char *master[] = {"ssh", "-MNf", "-o", "BatchMode=yes", "-o", "ControlMaster=auto",
                      "-o", option, "-o", "ControlPersist=10m", "--", host, NULL};
    int rc = ssh_run(check, 1, NULL);
    if (rc <= 0) return rc;
    rc = ssh_run(master, 1, NULL);
    if (rc <= 0) return rc;
    /* Drop -o BatchMode=yes so the retry inherits the host policy. */
    master[2] = master[0];
    master[3] = master[1];
    return ssh_run(master + 2, 0, NULL);
}

#ifdef __ANDROID__
static int find_path_exec(const char *name, char *out, size_t size)
{
    const char *env = getenv("PATH");
    if (!env) env = "/bin:/usr/bin";
    for (const char *p = env;; ) {
        const char *sep = strchr(p, ':');
        size_t len = sep ? (size_t)(sep - p) : strlen(p);
        const char *dir = len ? p : ".";
        size_t dlen = len ? len : 1, nlen = strlen(name);
        if (dlen + 1 + nlen < size) {
            memcpy(out, dir, dlen);
            out[dlen] = '/';
            memcpy(out + dlen + 1, name, nlen + 1);
            struct stat st;
            if (stat(out, &st) == 0 && S_ISREG(st.st_mode) && access(out, X_OK) == 0)
                return 1;
        }
        if (!sep) return 0;
        p = sep + 1;
    }
}
#endif

n2t_transport *n2t_transport_ssh_spawn(const char *host, const char *remote_cmd)
{
    if (!host || !*host || !remote_cmd || !*remote_cmd) {
        errno = EINVAL;
        return NULL;
    }
#ifdef __ANDROID__
    char ssh_exec[4096];
    if (!find_path_exec("ssh", ssh_exec, sizeof ssh_exec)) {
        errno = ENOENT;
        return NULL;
    }
#endif
    char *argv[12] = { "ssh", "-T", "-o", "BatchMode=yes" };
    int n = 4;
    char option[N2T_SOCKET_PATH_CAP];
    const char *auto_ssh = getenv("N2T_SSH_AUTO");
    const char *batch = getenv("N2T_SSH_BATCH");
    char *path = getenv("N2T_SSH_CONTROL_PATH");
    const char *target = getenv("N2T_SSH_CONTROL_HOST");
    if (path && *path && target && !strcmp(host, target)) {
        argv[n++] = "-S";
        argv[n++] = path;
        /* A lost master can cause OpenSSH to start a fresh connection. */
        argv[n++] = "-oStrictHostKeyChecking=yes";
        argv[n++] = "-oUpdateHostKeys=no";
    } else if ((!auto_ssh || strcmp(auto_ssh, "0")) &&
               isatty(STDIN_FILENO) && isatty(STDERR_FILENO) &&
               ssh_needs_control_path((char *)host) && ssh_control_option(host, option, sizeof option)) {
        if (!batch || strcmp(batch, "1")) {
            int rc = ssh_master((char *)host, option);
            if (rc) {
                errno = rc < 0 ? -rc : EACCES;
                return NULL;
            }
        }
        argv[n++] = "-o";
        argv[n++] = option;
    }
    argv[n++] = "--";
    argv[n++] = (char *)host;
    argv[n++] = (char *)remote_cmd;
    int in[2], out[2];
    if (make_pipe(in) < 0)
        return NULL;
    if (make_pipe(out) < 0)
        goto fail_in;
    n2t_transport *t = wrap(out[0], in[1], &ssh_ops, 0);
    if (!t)
        goto fail_out;

    posix_spawn_file_actions_t actions;
    int error = posix_spawn_file_actions_init(&actions);
    if (!error) {
        error = posix_spawn_file_actions_adddup2(&actions, in[0], STDIN_FILENO);
        if (!error)
            error = posix_spawn_file_actions_adddup2(&actions, out[1], STDOUT_FILENO);
        for (int i = 0; !error && i < 2; ++i) {
            error = posix_spawn_file_actions_addclose(&actions, in[i]);
            if (!error)
                error = posix_spawn_file_actions_addclose(&actions, out[i]);
        }
        if (!error)
#ifdef __ANDROID__
            error = posix_spawn(&t->child, ssh_exec, &actions, NULL, argv, environ);
#else
            error = posix_spawnp(&t->child, argv[0], &actions, NULL, argv, environ);
#endif
#if defined(SYS_pidfd_open) && defined(SYS_pidfd_send_signal)
        if (!error) {
            t->pidfd = syscall(SYS_pidfd_open, t->child, 0);
            if (t->pidfd < 0 && errno == ESRCH)
                t->child = 0; /* Already reaped. */
        }
#endif
        posix_spawn_file_actions_destroy(&actions);
    }
    if (error) {
        free(t);
        errno = error;
        goto fail_out;
    }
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
