#include "n2t_fd_internal.h"
#include "n2t_ring.h"
#include "n2t_transport.h"

#include <errno.h>
#include <fcntl.h>
#include <flag.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <sys/socket.h>

enum { BUFFER_LIMIT = 65536 };

static volatile sig_atomic_t stopping;
static int wakeup[2];

static void terminate(int sig)
{
    int saved = errno;
    stopping = sig;
    ssize_t ignored = write(wakeup[1], "!", 1);
    (void)ignored;
    errno = saved;
}

static int fill(int fd, n2t_buf *buf, bool *eof)
{
    unsigned char data[16384];
    size_t room = BUFFER_LIMIT - n2t_buf_len(buf);
    ssize_t n = read(fd, data, room < sizeof data ? room : sizeof data);
    if (n < 0) return errno == EINTR || errno == EAGAIN ? 0 : -errno;
    if (!n) *eof = true;
    return n2t_buf_write(buf, data, (size_t)n);
}

static int drain(int fd, n2t_buf *buf)
{
    ssize_t n = write(fd, n2t_buf_peek(buf), n2t_buf_len(buf));
    if (n < 0) return errno == EINTR || errno == EAGAIN ? 0 : -errno;
    return n ? n2t_buf_consume(buf, (size_t)n) : -EIO;
}

static int pump(int fd, n2t_buf *up, n2t_buf *down, int *out_flags)
{
    int status = 0;
    bool stdin_eof = false, socket_eof = false;
    bool write_closed = false, stdout_closed = false;
    for (;;) {
        if (stdin_eof && !up->len && !write_closed) {
            if (shutdown(fd, SHUT_WR) < 0 && errno != ENOTCONN) return -errno;
            write_closed = true;
        }
        if (socket_eof && !down->len && !stdout_closed) {
            if (fcntl(STDOUT_FILENO, F_SETFL, *out_flags) < 0) return -errno;
            *out_flags = -1;
            close(STDOUT_FILENO);
            stdout_closed = true;
        }
        if (write_closed && stdout_closed) return status;

        /* Omit paused descriptors entirely, since poll reports HUP even
         * without requested events. Watch for full close after peer EOF. */
        short events = (!socket_eof && down->len < BUFFER_LIMIT ? POLLIN : 0)
                     | (up->len ? POLLOUT : 0);
        struct pollfd p[] = {
            { !stdin_eof && up->len < BUFFER_LIMIT ? STDIN_FILENO : -1, POLLIN, 0 },
            { down->len ? STDOUT_FILENO : -1, POLLOUT, 0 },
            { wakeup[0], POLLIN, 0 },
            { events || (socket_eof && !write_closed) ? fd : -1, events, 0 }
        };
        int ready_count = poll(p, 4, -1);
        if (stopping) return 0;
        if (ready_count < 0) {
            if (errno == EINTR) continue;
            return -errno;
        }
        int rc;
        if (p[1].revents && (rc = drain(STDOUT_FILENO, down)) < 0) return rc;
        short ready = p[3].revents;
        if (ready & POLLNVAL) return -EBADF;
        if (ready & POLLHUP) {
            /* The peer closed both halves. Still deliver its queued data. */
            stdin_eof = write_closed = true;
            if (up->len) status = -EPIPE;
            n2t_buf_clear(up);
        }
        if ((events & POLLIN) && (ready & (POLLIN | POLLHUP | POLLERR))) {
            bool empty = !down->len;
            rc = fill(fd, down, &socket_eof);
            if (rc == -ECONNRESET) {
                status = rc;
                socket_eof = stdin_eof = write_closed = true;
                n2t_buf_clear(up);
            } else if (rc < 0) return rc;
            if (empty && down->len && (rc = drain(STDOUT_FILENO, down)) < 0) return rc;
        }
        if (!stdin_eof && p[0].revents) {
            rc = fill(STDIN_FILENO, up, &stdin_eof);
            if (rc < 0) return rc;
        }
        // A newly filled buffer hasn't tried the nonblocking socket yet.
        if (up->len && (!(events & POLLOUT) || (ready & (POLLOUT | POLLERR)))) {
            rc = drain(fd, up);
            if (rc == -EPIPE || rc == -ECONNRESET) {
                status = rc;
                stdin_eof = write_closed = true;
                n2t_buf_clear(up);
            } else if (rc < 0) return rc;
        }
    }
}

static int relay(n2t_transport *socket)
{
    int fd = n2t_transport_get_fd(socket);
    int rc;
    while ((rc = n2t_transport_finish_connect(socket)) == -EAGAIN) {
        struct pollfd p[] = { { fd, POLLOUT, 0 }, { wakeup[0], POLLIN, 0 } };
        if (poll(p, 2, -1) < 0 && errno != EINTR) return -errno;
        if (stopping) return 0;
    }
    if (rc < 0) return rc;
    if (!n2t_transport_same_user(socket)) return -EACCES;
    int in_flags = fcntl(STDIN_FILENO, F_GETFL);
    if (in_flags < 0) return -errno;
    int out_flags = fcntl(STDOUT_FILENO, F_GETFL);
    if (out_flags < 0 || fcntl(STDIN_FILENO, F_SETFL, in_flags | O_NONBLOCK) < 0) return -errno;

    n2t_buf up, down;
    n2t_buf_init(&up, BUFFER_LIMIT);
    n2t_buf_init(&down, BUFFER_LIMIT);
    rc = fcntl(STDOUT_FILENO, F_SETFL, out_flags | O_NONBLOCK) < 0
        ? -errno : pump(fd, &up, &down, &out_flags);
    if (fcntl(STDIN_FILENO, F_SETFL, in_flags) < 0 && !rc) rc = -errno;
    if (out_flags >= 0 && fcntl(STDOUT_FILENO, F_SETFL, out_flags) < 0 && !rc) rc = -errno;
    n2t_buf_free(&up);
    n2t_buf_free(&down);
    return rc;
}

int n2t_bridge_run(const char *path)
{
    signal(SIGPIPE, SIG_IGN);
    struct sigaction action = { .sa_handler = terminate };
    sigemptyset(&action.sa_mask);
    if (fcntl(STDIN_FILENO, F_GETFL) < 0 || fcntl(STDOUT_FILENO, F_GETFL) < 0 ||
        n2t_pipe(wakeup, true) < 0 || sigaction(SIGTERM, &action, NULL) < 0 ||
        sigaction(SIGINT, &action, NULL) < 0 || sigaction(SIGHUP, &action, NULL) < 0) {
        perror("n2t bridge");
        return 1;
    }
    n2t_transport *socket = n2t_transport_unix_connect(path);
    int rc = socket ? relay(socket) : -errno;
    if (rc < 0) fprintf(stderr, "n2t bridge: %s: %s\n", path, strerror(-rc));
    n2t_transport_destroy(socket);
    return stopping ? 128 + stopping : rc < 0;
}

int n2t_bridge_main(int argc, char **argv)
{
    const char *path;
    flag_program(.name = "n2t bridge", .help = "Relay standard input and output to n2t-server");
    flag_add(&path, "--socket", .nargs = 1, .help = "Unix socket path");
    if (flag_parse(&argc, &argv) || argc != 1) {
        flag_show_help(STDERR_FILENO);
        flag_free();
        return 1;
    }
    char fallback[N2T_SOCKET_PATH_CAP];
    if (!path) {
        if (n2t_default_socket_path(fallback, sizeof fallback) < 0) {
            fprintf(stderr, "n2t bridge: socket path too long\n");
            flag_free();
            return 1;
        }
        path = fallback;
    }
    int result = n2t_bridge_run(path);
    flag_free();
    return result;
}
