#define _GNU_SOURCE
#undef NDEBUG
#include "n2t_platform.h"
#include "n2t_shm.h"
#include "n2t_tmp_internal.h"
#include "platform_internal.h"

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static void check_unconnected(int family)
{
    int fd = socket(family, SOCK_STREAM, 0);
    assert(fd >= 0);
    uint64_t uid = UINT64_MAX;
    assert(n2t_plat_peer_uid(fd, &uid) < 0);
    assert(uid == UINT64_MAX);
    int64_t pid = -1;
    assert(n2t_plat_peer_pid(fd, &pid) < 0 && pid == -1);
    close(fd);
}

static void check_prepare(int fd)
{
#ifdef SO_PASSPIDFD
    int enabled = 1;
    int supported = setsockopt(fd, SOL_SOCKET, SO_PASSPIDFD,
                               &enabled, sizeof enabled) == 0;
    if (!supported)
        assert(errno == ENOPROTOOPT || errno == EINVAL);
#endif
    assert(n2t_plat_prepare_unix_stream(fd) == 0);
#ifdef SO_PASSPIDFD
    if (supported) {
        socklen_t len = sizeof enabled;
        assert(getsockopt(fd, SOL_SOCKET, SO_PASSPIDFD, &enabled, &len) == 0);
        assert(enabled == 0);
    }
#endif
}

static void send_rights(int socket, int fd, size_t count, unsigned char marker)
{
    int rights[16];
    assert(count <= sizeof rights / sizeof *rights);
    for (size_t i = 0; i < count; ++i)
        rights[i] = fd;

    size_t size = count * sizeof fd;
    _Alignas(struct cmsghdr) unsigned char control[CMSG_SPACE(sizeof rights)] = {0};
    struct iovec iov = { &marker, 1 };
    struct msghdr msg = { .msg_iov = &iov, .msg_iovlen = 1,
        .msg_control = control, .msg_controllen = CMSG_SPACE(size) };
    struct cmsghdr *c = CMSG_FIRSTHDR(&msg);
    c->cmsg_level = SOL_SOCKET;
    c->cmsg_type = SCM_RIGHTS;
    c->cmsg_len = CMSG_LEN(size);
    memcpy(CMSG_DATA(c), rights, size);
    assert(n2t_plat_sendmsg_no_sigpipe(socket, &msg) == 1);
}

static void check_pipe_eof(int fd)
{
    char byte;
    assert(fcntl(fd, F_SETFL, O_NONBLOCK) == 0);
    assert(read(fd, &byte, 1) == 0);
    assert(close(fd) == 0);
}

static void check_unexpected_rights(const int sockets[2], size_t count)
{
    int fds[2];
    unsigned char byte;
    assert(pipe(fds) == 0);
    send_rights(sockets[0], fds[1], count, 0);
    assert(close(fds[1]) == 0);
    assert(n2t_plat_read_unix_bytes(sockets[1], &byte, 1) == -EPROTO);
    check_pipe_eof(fds[0]);
}

static void check_received_fd(const int sockets[2])
{
    int fds[2], out = -1;
    char byte;
    assert(pipe(fds) == 0);
    assert(fcntl(fds[0], F_SETFL, O_NONBLOCK) == 0);
    send_rights(sockets[0], fds[1], 1, 0);
    assert(write(sockets[0], "x", 1) == 1);
    assert(close(fds[1]) == 0);
    assert(n2t_plat_receive_unix_fd(sockets[1], &out) == 1);
    int flags = fcntl(out, F_GETFD);
    assert(flags >= 0 && (flags & FD_CLOEXEC));
    assert(write(out, "p", 1) == 1);
    assert(read(fds[0], &byte, 1) == 1 && byte == 'p');
    assert(close(out) == 0);
    check_pipe_eof(fds[0]);
    assert(n2t_plat_read_unix_bytes(sockets[1], &byte, 1) == 1 && byte == 'x');
}

static void check_rejected_rights(const int sockets[2], size_t count,
                                  unsigned char marker, int error)
{
    int fds[2], out = 42;
    assert(pipe(fds) == 0);
    send_rights(sockets[0], fds[1], count, marker);
    assert(close(fds[1]) == 0);
    assert(n2t_plat_receive_unix_fd(sockets[1], &out) == error && out == 42);
    check_pipe_eof(fds[0]);
}

static void check_unix_stream(void)
{
    int sockets[2], out = 42;
    const char payload[] = "n2t";
    char bytes[sizeof payload];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
    assert(fcntl(sockets[1], F_SETFL, O_NONBLOCK) == 0);
    check_prepare(sockets[1]);
    assert(n2t_plat_receive_unix_fd(sockets[1], NULL) == -EINVAL);
    assert(n2t_plat_receive_unix_fd(sockets[1], &out) == -EAGAIN && out == 42);
    assert(write(sockets[0], payload, sizeof payload) == (ssize_t)sizeof payload);
    assert(n2t_plat_read_unix_bytes(sockets[1], bytes, sizeof bytes) == (ptrdiff_t)sizeof bytes);
    assert(memcmp(bytes, payload, sizeof bytes) == 0);
    check_unexpected_rights(sockets, 1);
    check_unexpected_rights(sockets, 16);
    check_received_fd(sockets);
    check_rejected_rights(sockets, 1, 1, -EPROTO);
    check_rejected_rights(sockets, 2, 0, -EMSGSIZE);
    /* The large batch truncates on Linux and BSD and fits on Darwin. */
    check_rejected_rights(sockets, 16, 0, -EMSGSIZE);
    assert(write(sockets[0], "\0", 1) == 1);
    assert(n2t_plat_receive_unix_fd(sockets[1], &out) == -EPROTO && out == 42);
    assert(close(sockets[0]) == 0);
    assert(n2t_plat_receive_unix_fd(sockets[1], &out) == 0 && out == 42);
    assert(n2t_plat_read_unix_bytes(sockets[1], bytes, sizeof bytes) == 0);
    assert(close(sockets[1]) == 0);
}

static void check_invalid_streams(void)
{
    char byte;
    int fds[2], out = 42;
#ifdef SO_PASSPIDFD
    errno = 0;
    assert(n2t_plat_prepare_unix_stream(-1) == -1 && errno == EBADF);
#else
    assert(n2t_plat_prepare_unix_stream(-1) == 0);
#endif
    assert(n2t_plat_read_unix_bytes(-1, &byte, 1) == -EBADF);
    assert(n2t_plat_receive_unix_fd(-1, &out) == -EBADF && out == 42);
    assert(pipe(fds) == 0);
    assert(n2t_plat_read_unix_bytes(fds[0], &byte, 1) == -ENOTSOCK);
    assert(n2t_plat_receive_unix_fd(fds[0], &out) == -ENOTSOCK && out == 42);
    assert(close(fds[0]) == 0);
    assert(close(fds[1]) == 0);
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    assert(fd >= 0);
    assert(n2t_plat_receive_unix_fd(fd, &out) == -EPROTOTYPE && out == 42);
    assert(close(fd) == 0);
}

static void check_unix_fragment(void)
{
    int sockets[2], fds[2], out = -1;
    char bytes[3];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
    check_prepare(sockets[1]);
    assert(n2t_plat_receive_unix_fragment(-1, bytes, sizeof bytes, &out) == -EBADF && out == -1);
    assert(n2t_plat_receive_unix_fragment(sockets[1], bytes, sizeof bytes, NULL) == -EINVAL);
    assert(n2t_plat_receive_unix_fragment(sockets[1], bytes, sizeof bytes, &out) == -EAGAIN && out == -1);
    assert(write(sockets[0], "ab", 2) == 2);
    assert(n2t_plat_receive_unix_fragment(sockets[1], bytes, 2, &out) == 2);
    assert(memcmp(bytes, "ab", 2) == 0 && out == -1);

    assert(pipe(fds) == 0);
    send_rights(sockets[0], fds[1], 1, 'c');
    assert(n2t_plat_receive_unix_fragment(sockets[1], bytes + 2, 1, &out) == 1);
    assert(memcmp(bytes, "abc", 3) == 0 && fcntl(out, F_GETFD) == FD_CLOEXEC);
    assert(write(out, "p", 1) == 1 && read(fds[0], bytes, 1) == 1 && bytes[0] == 'p');
    assert(close(out) == 0);
    out = -1;
    send_rights(sockets[0], fds[1], 2, 'd');
    assert(close(fds[1]) == 0);
    assert(n2t_plat_receive_unix_fragment(sockets[1], bytes, 1, &out) == -EMSGSIZE && out == -1);
    check_pipe_eof(fds[0]);
    assert(close(sockets[0]) == 0);
    assert(n2t_plat_receive_unix_fragment(sockets[1], bytes, sizeof bytes, &out) == 0 && out == -1);
    assert(close(sockets[1]) == 0);
}

static void check_closed_write(int fd, const struct iovec iov[2], const sigset_t *sigpipe)
{
    assert(signal(SIGPIPE, SIG_DFL) != SIG_ERR);
    assert(sigprocmask(SIG_UNBLOCK, sigpipe, NULL) == 0);
    errno = 0;
    assert(n2t_plat_write_no_sigpipe(fd, iov, 2) == -1 && errno == EPIPE);
}

static void check_write_no_sigpipe(void)
{
    char first[] = "n2t", second[] = "write";
    struct iovec iov[] = { { first, sizeof first }, { second, sizeof second } };
    const char expected[] = "n2t\0write";
    char bytes[sizeof expected + 1];
    int fds[2];
    assert(pipe(fds) == 0);
    assert(n2t_plat_write_no_sigpipe(fds[1], iov, 2) == (ptrdiff_t)sizeof expected);
    assert(close(fds[1]) == 0);
    assert(read(fds[0], bytes, sizeof bytes) == (ssize_t)sizeof expected);
    assert(memcmp(bytes, expected, sizeof expected) == 0);
    assert(close(fds[0]) == 0);

    pid_t child = fork();
    assert(child >= 0);
    if (child == 0) {
        sigset_t sigpipe, pending;
        assert(sigemptyset(&sigpipe) == 0);
        assert(sigaddset(&sigpipe, SIGPIPE) == 0);

        int sockets[2];
        assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
        assert(close(sockets[0]) == 0);
        check_closed_write(sockets[1], iov, &sigpipe);
        struct msghdr msg = { .msg_iov = iov, .msg_iovlen = 2 };
        errno = 0;
        assert(n2t_plat_sendmsg_no_sigpipe(sockets[1], &msg) == -1 && errno == EPIPE);
        assert(close(sockets[1]) == 0);

        assert(pipe(fds) == 0);
        assert(close(fds[0]) == 0);
        check_closed_write(fds[1], iov, &sigpipe);

        assert(sigprocmask(SIG_BLOCK, &sigpipe, NULL) == 0);
        errno = 0;
        assert(write(fds[1], first, 1) == -1 && errno == EPIPE);
        assert(sigpending(&pending) == 0 && sigismember(&pending, SIGPIPE) == 1);
        errno = 0;
        assert(n2t_plat_write_no_sigpipe(fds[1], iov, 2) == -1 && errno == EPIPE);
        assert(sigpending(&pending) == 0 && sigismember(&pending, SIGPIPE) == 1);
        assert(close(fds[1]) == 0);
        /* Keep the pending SIGPIPE blocked until the child exits. */
        _exit(0);
    }
    int status;
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

static void check_process_info(void)
{
    struct utsname os;
    assert(uname(&os) == 0);
    bool is_linux = strcmp(os.sysname, "Linux") == 0;
    const char untouched[PATH_MAX] = "untouched";
    char dir[PATH_MAX];
    memcpy(dir, untouched, sizeof dir);
    int error = is_linux ? -EINVAL : -ENOTSUP;
    assert(n2t_plat_child_session_cwd(getpid(), NULL, sizeof dir) == error);
    assert(n2t_plat_process_cwd(getpid(), NULL, sizeof dir) == error);
    assert(n2t_plat_process_name(getpid(), NULL, sizeof dir) == error);
    const int64_t invalid_pids[] = { -1, 0, INT64_MAX };
    for (size_t i = 0; i < sizeof invalid_pids / sizeof *invalid_pids; ++i) {
        errno = 0;
        assert(n2t_plat_watch_child(invalid_pids[i]) == -1 && errno == EINVAL);
        errno = 0;
        assert(n2t_plat_signal_child(invalid_pids[i], -1, 0) == -1 && errno == EINVAL);
        assert(n2t_plat_child_session_cwd(invalid_pids[i], dir, sizeof dir) == error);
        assert(n2t_plat_process_cwd(invalid_pids[i], dir, sizeof dir) == error);
        assert(n2t_plat_process_name(invalid_pids[i], dir, sizeof dir) == error);
        assert(memcmp(dir, untouched, sizeof dir) == 0);
    }

    char prefix_tmp[PATH_MAX], path[PATH_MAX], expected[PATH_MAX];
    int n = snprintf(path, sizeof path, "%s/n2t-child-cwd-XXXXXX", n2t_tmp_dir(prefix_tmp));
    assert(n > 0 && (size_t)n < sizeof path && mkdtemp(path));
    assert(realpath(path, expected));
    size_t len = strlen(expected) + 1;

    int sockets[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
    pid_t child = fork();
    assert(child >= 0);
    char ready;
    if (child == 0) {
        assert(close(sockets[0]) == 0);
        assert(setsid() == getpid());
        assert(chdir(path) == 0);
        assert(write(sockets[1], "r", 1) == 1);
        assert(read(sockets[1], &ready, 1) == 0);
        assert(n2t_plat_disable_core_dumps() == (is_linux ? 0 : -ENOTSUP));
        _exit(0);
    }
    assert(close(sockets[1]) == 0);
    assert(read(sockets[0], &ready, 1) == 1 && ready == 'r');

    int range_error = is_linux ? -ERANGE : -ENOTSUP;
    assert(n2t_plat_process_name(child, dir, 1) == range_error);
    assert(n2t_plat_process_cwd(child, dir, len - 1) == range_error);
    assert(memcmp(dir, untouched, sizeof dir) == 0);
    assert(n2t_plat_process_name(child, dir, sizeof dir) == (is_linux ? 0 : -ENOTSUP));
    if (is_linux) {
        assert(*dir && !strchr(dir, '\n'));
        memcpy(dir, untouched, sizeof dir);
    }
    assert(n2t_plat_process_cwd(child, dir, len) == (is_linux ? 0 : -ENOTSUP));
    if (is_linux) {
        assert(!strcmp(dir, expected));
        memcpy(dir, untouched, sizeof dir);
    }
    assert(n2t_plat_child_session_cwd(getpid(), dir, 0) == range_error);
    assert(memcmp(dir, untouched, sizeof dir) == 0);
    assert(n2t_plat_child_session_cwd(getpid(), dir, len - 1) == range_error);
    assert(memcmp(dir, untouched, sizeof dir) == 0);
    assert(n2t_plat_child_session_cwd(getpid(), dir, len) == (is_linux ? 0 : -ENOTSUP));
    if (is_linux)
        assert(memcmp(dir, expected, len) == 0);
    else
        assert(memcmp(dir, untouched, sizeof dir) == 0);

    assert(close(sockets[0]) == 0);
    int status;
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    memcpy(dir, untouched, sizeof dir);
    assert(n2t_plat_child_session_cwd(getpid(), dir, sizeof dir) == (is_linux ? -ENOENT : -ENOTSUP));
    assert(memcmp(dir, untouched, sizeof dir) == 0);
    assert(rmdir(path) == 0);
}

static void check_default_socket_path(void)
{
    const char suffix[] = "/n2t.sock";
    const char runtime_path[] = "/run/n2t-test/n2t.sock";
    char path[sizeof(((struct sockaddr_un *)0)->sun_path) + 1];
    char dir[sizeof path - sizeof suffix + 1];
    assert(setenv("TMPDIR", "/tmp/n2t-other", 1) == 0);
    assert(setenv("XDG_RUNTIME_DIR", "/run/n2t-test", 1) == 0);
    assert(n2t_plat_default_socket_path(NULL, sizeof path) == -EINVAL);
    assert(n2t_plat_default_socket_path(path, 0) == -ENAMETOOLONG);
    assert(n2t_plat_default_socket_path(path, sizeof runtime_path) == 0);
    assert(strcmp(path, runtime_path) == 0);
    assert(n2t_plat_default_socket_path(path, sizeof runtime_path - 1) == -ENAMETOOLONG);

    memset(dir, 'x', sizeof dir - 1);
    dir[0] = '/';
    dir[sizeof dir - 1] = '\0';
    assert(setenv("XDG_RUNTIME_DIR", dir, 1) == 0);
    assert(n2t_plat_default_socket_path(path, sizeof path) == -ENAMETOOLONG);
    dir[sizeof dir - 2] = '\0';
    assert(setenv("XDG_RUNTIME_DIR", dir, 1) == 0);
    assert(n2t_plat_default_socket_path(path, sizeof path - 1) == 0);
    assert(strlen(path) == sizeof path - 2);
    assert(strncmp(path, dir, strlen(dir)) == 0 && strcmp(path + strlen(dir), suffix) == 0);

    assert(unsetenv("XDG_RUNTIME_DIR") == 0);
    assert(unsetenv("TMPDIR") == 0);
    assert(unsetenv("PREFIX") == 0);
    char fallback[sizeof path];
    int n = snprintf(fallback, sizeof fallback, "/tmp/n2t-%lu.sock", (unsigned long)getuid());
    assert(n > 0 && (size_t)n < sizeof fallback);
    assert(n2t_plat_default_socket_path(path, sizeof path) == 0);
    assert(strcmp(path, fallback) == 0);
}

static pid_t wait_for_child(pid_t child, int *status)
{
    for (int attempt = 0; attempt < 500; ++attempt) {
        pid_t waited = waitpid(child, status, WNOHANG);
        if (waited != 0)
            return waited;
        nanosleep(&(struct timespec){ .tv_nsec = 10000000 }, NULL);
    }
    assert(!"child wait timed out");
    return 0;
}

static void check_exec_fds(void)
{
    pid_t child = fork();
    assert(child >= 0);
    if (child == 0) {
        int fds[2];
        assert(pipe(fds) == 0 && fds[0] < fds[1]);
        int high = fcntl(fds[0], F_DUPFD, fds[1] + 8);
        assert(high > fds[1]);
        assert(n2t_plat_prepare_exec_fds(-1) == -EINVAL);
        assert(n2t_plat_prepare_exec_fds(fds[1]) == 0);
        assert(fcntl(fds[0], F_GETFD) == 0);
        assert(fcntl(fds[1], F_GETFD) == FD_CLOEXEC);
        assert(fcntl(high, F_GETFD) == FD_CLOEXEC);
        _exit(0);
    }
    int status;
    assert(wait_for_child(child, &status) == child);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

static void check_child_lifetime(void)
{
    pid_t supervisor = fork();
    assert(supervisor >= 0);
    if (supervisor == 0) {
        int adopted = n2t_plat_adopt_descendants();
        assert(adopted == 0 || adopted == -ENOTSUP);
        int gate[2];
        assert(pipe(gate) == 0);
        pid_t parent = fork();
        assert(parent >= 0);
        if (parent == 0) {
            pid_t expected_parent = getpid();
            pid_t child = fork();
            assert(child >= 0);
            if (child == 0) {
                assert(close(gate[0]) == 0);
                int bound = n2t_plat_bind_child_lifetime(expected_parent);
                assert(bound == adopted);
                if (bound == 0) {
                    assert(n2t_plat_bind_child_lifetime(getpid()) == -ESRCH);
                    assert(n2t_plat_bind_child_lifetime(expected_parent) == 0);
                }
                assert(write(gate[1], "r", 1) == 1);
                if (bound == 0) {
                    alarm(3);
                    for (;;)
                        pause();
                }
                _exit(0);
            }
            assert(close(gate[1]) == 0);
            char byte;
            assert(read(gate[0], &byte, 1) == 1 && byte == 'r');
            if (adopted == -ENOTSUP) {
                int status;
                assert(wait_for_child(child, &status) == child);
                assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
            }
            _exit(0);
        }
        assert(close(gate[0]) == 0 && close(gate[1]) == 0);
        int status;
        assert(wait_for_child(parent, &status) == parent);
        assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
        if (adopted == 0) {
            assert(wait_for_child(-1, &status) > 0);
            assert(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
        }
        _exit(0);
    }
    int status;
    assert(wait_for_child(supervisor, &status) == supervisor);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

static bool check_self_executable(void)
{
    char path[PATH_MAX];
    assert(n2t_plat_self_executable(NULL, sizeof path) == -EINVAL);
    int rc = n2t_plat_self_executable(path, sizeof path);
    assert(rc == 0 || rc == -ENOTSUP);
    if (rc == 0) {
        struct stat st;
        assert(memchr(path, 0, sizeof path) && stat(path, &st) == 0 && S_ISREG(st.st_mode));
        assert(n2t_plat_self_executable(path, 1) < 0);
    }
    return rc == 0;
}

static void write_script(int dir, const char *name, const char *body)
{
    const char *shell = access("/bin/sh", X_OK) == 0 ? "/bin/sh" : "/system/bin/sh";
    assert(access(shell, X_OK) == 0);
    int fd = openat(dir, name, O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0700);
    assert(fd >= 0);
    assert(dprintf(fd, "#!%s\n%s\n", shell, body) > 0);
    assert(fchmod(fd, 0700) == 0 && close(fd) == 0);
}

static void check_catalog(int dir)
{
    const char *termux = "/data/data/com.termux/files";
    const char *base = n2t_plat_catalog_traversal_root(termux);
    assert(!strcmp(base, "/") || !strcmp(base, termux));
    assert(!strcmp(n2t_plat_catalog_traversal_root("/data/data/com.termux/files/sub"), base));
    assert(!strcmp(n2t_plat_catalog_traversal_root("/data/data/com.termux/files-other"), "/"));
    uint64_t uid = geteuid(), gid = getegid();
    assert(n2t_plat_catalog_forbidden_mode(false, uid, gid) == 0022);
    assert(n2t_plat_catalog_forbidden_mode(true, uid ^ 1, gid) == 0022);
    assert(n2t_plat_catalog_forbidden_mode(true, uid, gid ^ 1) == 0022);
    assert(n2t_plat_catalog_forbidden_mode(true, uid, gid) == (!strcmp(base, termux) ? 0002 : 0022));

    int fd = n2t_plat_open_catalog_entry(dir, "missing");
    assert(fd == -1 && errno == ENOENT);
    assert(n2t_plat_open_catalog_entry(dir, "../launch") == -1 && errno == EINVAL);
    assert(symlinkat("launch", dir, "link") == 0);
    fd = n2t_plat_open_catalog_entry(dir, "link");
    if (fd >= 0) {
        struct stat st;
        assert(fstat(fd, &st) == 0 && S_ISLNK(st.st_mode));
        assert(close(fd) == 0);
    } else {
        assert(errno == ELOOP || errno == EMLINK);
    }
    assert(unlinkat(dir, "link", 0) == 0);

    assert(fchmodat(dir, "launch", 0600, 0) == 0);
    fd = n2t_plat_open_catalog_entry(dir, "launch");
    assert(fd >= 0 && fcntl(fd, F_GETFD) == FD_CLOEXEC);
    int readable = fd;
    assert(n2t_plat_catalog_entry_access(dir, "launch", true, &readable) == -EACCES);
    assert(readable == fd && fcntl(fd, F_GETFD) == FD_CLOEXEC);
    assert(n2t_plat_catalog_entry_access(dir, "launch", false, &readable) == 0);
    if (readable != fd)
        assert(fcntl(fd, F_GETFD) == -1 && errno == EBADF);
    char bytes[2];
    assert(fcntl(readable, F_GETFD) == FD_CLOEXEC);
    assert(read(readable, bytes, sizeof bytes) == sizeof bytes && !memcmp(bytes, "#!", 2));
    assert(close(readable) == 0 && fchmodat(dir, "launch", 0700, 0) == 0);
}

static void check_verified_exec(int dir, bool supports_exec, bool needs_stage)
{
    int fd = n2t_plat_open_catalog_entry(dir, "launch");
    assert(fd >= 0 && n2t_plat_catalog_entry_access(dir, "launch", true, &fd) == 0);
    struct n2t_exec_stage *stage = NULL, *other = NULL;
    assert(n2t_plat_stage_verified_file(fd, dir, "launch", NULL) == -EINVAL);
    assert(n2t_plat_stage_verified_file(fd, dir, "launch", &stage) == 0);
    assert((stage != NULL) == needs_stage);
    struct stat st;
    assert(fstat(fd, &st) == 0 && st.st_nlink == (stage ? 2 : 1));
    assert(renameat(dir, "launch", dir, "original") == 0);
    write_script(dir, "launch", "exit 99");
    if (stage)
        assert(n2t_plat_stage_verified_file(fd, dir, "launch", &other) < 0 && !other);
    else
        assert(n2t_plat_stage_verified_file(fd, -1, NULL, &other) == 0 && !other);

    pid_t child = fork();
    assert(child >= 0);
    if (child == 0) {
        char program[] = "launch", arg[] = "one argument", setting[] = "N2T_EXEC_TEST=ok";
        char *argv[] = { program, arg, NULL }, *envp[] = { setting, NULL };
        errno = 0;
        assert(n2t_plat_exec_verified_file(-1, NULL, false, argv, envp) == -1 && errno != 0);
        assert(n2t_plat_exec_verified_file(fd, stage, true, argv, envp) == -1);
        assert(errno == ENOTSUP);
        _exit(77);
    }
    int status;
    assert(wait_for_child(child, &status) == child);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == (supports_exec ? 43 : 77));
    n2t_plat_release_exec_stage(stage);
    n2t_plat_release_exec_stage(NULL);
    assert(fstat(fd, &st) == 0 && st.st_nlink == 1);
    assert(close(fd) == 0);
}

static void check_exchange(int dir, const char *path)
{
    char launch[PATH_MAX], original[PATH_MAX];
    int n = snprintf(launch, sizeof launch, "%s/launch", path);
    assert(n > 0 && (size_t)n < sizeof launch);
    n = snprintf(original, sizeof original, "%s/original", path);
    assert(n > 0 && (size_t)n < sizeof original);
    struct stat before_launch, before_original, after;
    assert(fstatat(dir, "launch", &before_launch, 0) == 0);
    assert(fstatat(dir, "original", &before_original, 0) == 0);
    int rc = n2t_plat_exchange_files(launch, original);
    assert(rc == 0 || rc == -ENOSYS);
    if (rc == 0) {
        assert(fstatat(dir, "original", &after, 0) == 0 && after.st_ino == before_launch.st_ino);
        assert(fstatat(dir, "launch", &after, 0) == 0 && after.st_ino == before_original.st_ino);
        assert(n2t_plat_exchange_files(launch, "/dev/null/n2t-missing") == -ENOTDIR);
    }
    assert(unlinkat(dir, "launch", 0) == 0 && unlinkat(dir, "original", 0) == 0);
}

static void check_url_opener(int dir, const char *path)
{
    char description[256];
    assert(n2t_plat_os_description("FixtureOS", description, sizeof description) == 0);
    assert(memchr(description, 0, sizeof description) && strstr(description, "FixtureOS"));
    assert(n2t_plat_os_description("FixtureOS", description, 1) == -ERANGE);
    assert(n2t_plat_os_description("FixtureOS", NULL, sizeof description) == -EINVAL);

    write_script(dir, "open", "test \"$#\" = 1 && test \"$1\" = 'https://example.invalid/?a=1&b=2'");
    assert(linkat(dir, "open", dir, "xdg-open", 0) == 0);
    pid_t child = fork();
    assert(child >= 0);
    if (child == 0) {
        assert(setenv("PATH", path, 1) == 0);
        assert(unsetenv("DISPLAY") == 0 && unsetenv("WAYLAND_DISPLAY") == 0);
        int eligible = n2t_plat_open_url(NULL);
        assert(eligible == 0 || eligible == -ENOTSUP);
        assert(setenv("DISPLAY", ":fixture", 1) == 0);
        assert(n2t_plat_open_url(NULL) == 0);
        assert(n2t_plat_open_url("") == -EINVAL);
        assert(n2t_plat_open_url("https://example.invalid/?a=1&b=2") == 0);
        assert(n2t_plat_open_url("https://example.invalid/wrong") < 0);
        _exit(0);
    }
    int status;
    assert(wait_for_child(child, &status) == child);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    assert(unlinkat(dir, "open", 0) == 0 && unlinkat(dir, "xdg-open", 0) == 0);
}

static void check_file_contracts(bool supports_exec)
{
    struct utsname system;
    assert(uname(&system) == 0);
    bool needs_stage = !strcmp(system.sysname, "Darwin");
    char prefix_tmp[PATH_MAX], path[PATH_MAX];
    /* Darwin's launch alias needs protected ancestors, as do the CLI fixtures. */
    const char *base = needs_stage ? getenv("HOME") : n2t_tmp_dir(prefix_tmp);
    assert(base && *base == '/');
    int n = snprintf(path, sizeof path, "%s/n2t-platform-XXXXXX", base);
    assert(n > 0 && (size_t)n < sizeof path && mkdtemp(path));
    int dir = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    assert(dir >= 0);
    write_script(dir, "launch", "test \"$N2T_EXEC_TEST\" = ok && test \"$1\" = 'one argument' && exit 43\nexit 42");
    check_catalog(dir);
    check_verified_exec(dir, supports_exec, needs_stage);
    check_exchange(dir, path);
    check_url_opener(dir, path);
    assert(close(dir) == 0 && rmdir(path) == 0);
}

static void check_resolve_ssh(void)
{
    char path[PATH_MAX] = "untouched";
    assert(n2t_plat_resolve_ssh(NULL, sizeof path) == -EINVAL);
    assert(n2t_plat_resolve_ssh(path, 0) == -EINVAL);
    assert(setenv("PATH", "/dev/null", 1) == 0);
    int rc = n2t_plat_resolve_ssh(path, sizeof path);
    assert(rc == -ENOENT || (rc == 0 && !*path));
}

static void check_spawn_ssh(const char *path, int expected)
{
    int in[2], out[2];
    assert(pipe(in) == 0 && pipe(out) == 0);
    for (int i = 0; i < 2; ++i) {
        assert(fcntl(in[i], F_SETFD, FD_CLOEXEC) == 0);
        assert(fcntl(out[i], F_SETFD, FD_CLOEXEC) == 0);
    }

    char program[] = "cat";
    char *argv[] = { program, NULL };
    int64_t child = -1;
    assert(n2t_plat_spawn_ssh(NULL, argv, in, out, &child) == -EINVAL && child == -1);
    int rc = n2t_plat_spawn_ssh(path, argv, in, out, &child);
    assert(close(in[0]) == 0 && close(out[1]) == 0);
    if (rc != 0) {
        if (rc != expected)
            fprintf(stderr, "spawn %s returned %d, expected %d\n",
                    *path ? path : "cat via PATH", rc, expected);
        assert(rc == expected && child == -1);
        assert(close(in[1]) == 0 && close(out[0]) == 0);
        return;
    }

    assert(child > 0 && (pid_t)child == child);
    if (expected == 0) {
        assert(write(in[1], "x", 1) == 1 && close(in[1]) == 0);
        struct pollfd ready = { .fd = out[0], .events = POLLIN };
        assert(poll(&ready, 1, 5000) == 1 && (ready.revents & POLLIN));
        char byte;
        assert(read(out[0], &byte, 1) == 1 && byte == 'x');
    } else {
        assert(close(in[1]) == 0);
    }
    assert(close(out[0]) == 0);
    int status;
    assert(wait_for_child((pid_t)child, &status) == child);
    /* POSIX allows exec failure to surface as child exit 127 (libandroid-spawn). */
    assert(WIFEXITED(status) && WEXITSTATUS(status) == (expected ? 127 : 0));
}

static pid_t start_waiting_child(int *release_fd)
{
    int gate[2];
    assert(pipe(gate) == 0);
    pid_t child = fork();
    assert(child >= 0);
    if (child == 0) {
        close(gate[1]);
        char byte;
        _exit(read(gate[0], &byte, 1) != 0);
    }
    assert(close(gate[0]) == 0);
    *release_fd = gate[1];
    return child;
}

static void check_watch_and_signal_child(void)
{
    int release_fd;
    pid_t child = start_waiting_child(&release_fd);
    errno = 0;
    int watch = n2t_plat_watch_child(child);
    if (watch < 0)
        assert(watch == -1 && errno != 0 && errno != ESRCH);
    assert(n2t_plat_signal_child(child, -1, 0) == 0);
    assert(n2t_plat_signal_child(child, watch, SIGKILL) == 0);
    if (watch >= 0) {
        assert(fcntl(watch, F_GETFD) == FD_CLOEXEC);
        struct pollfd exited = { .fd = watch, .events = POLLIN };
        assert(poll(&exited, 1, 5000) == 1 && (exited.revents & POLLIN));
        assert(close(watch) == 0);
    }
    int status;
    assert(wait_for_child(child, &status) == child);
    assert(WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
    assert(close(release_fd) == 0);
    if (watch >= 0) {
        errno = 0;
        assert(n2t_plat_watch_child(child) == -1 && errno == ESRCH);
    }
}

static void check_signal_with_automatic_reaping(void)
{
    struct sigaction ignore = { .sa_handler = SIG_IGN }, old;
    assert(sigemptyset(&ignore.sa_mask) == 0);
    assert(sigaction(SIGCHLD, &ignore, &old) == 0);
    int release_fd;
    pid_t child = start_waiting_child(&release_fd);
    /* A plain kill(child, 0) would succeed while the child holds the pipe. */
    errno = 0;
    assert(n2t_plat_signal_child(child, -1, 0) == -1 && errno == ENOTSUP);
    assert(close(release_fd) == 0);
    assert(wait_for_child(child, NULL) == -1 && errno == ECHILD);
    assert(sigaction(SIGCHLD, &old, NULL) == 0);
}

static void check_file_times(void)
{
    struct stat st = { .st_mtim = { 12, 345 }, .st_ctim = { 67, 890 } };
    struct timespec modified = n2t_plat_file_mtime(&st);
    struct timespec changed = n2t_plat_file_ctime(&st);
    assert(modified.tv_sec == 12 && modified.tv_nsec == 345);
    assert(changed.tv_sec == 67 && changed.tv_nsec == 890);
}

static void check_helper_access(void)
{
    pid_t child = fork();
    assert(child >= 0);
    if (child == 0) {
        int dir = open(".", O_RDONLY | O_DIRECTORY);
        assert(dir >= 0);
        int rc = n2t_plat_restrict_helper_access(dir, false);
        assert(rc == -EINVAL || rc == 0);
        assert(close(dir) == 0);
        /* An unavailable backend skips file validation as well. */
        assert(n2t_plat_restrict_helper_access(dir, false) == (rc ? -EBADF : 0));
        assert(n2t_plat_restrict_helper_access(-1, true) == 0);
        assert(n2t_plat_restrict_helper_access(-1, false) == 0);
        _exit(0);
    }
    int status;
    assert(wait_for_child(child, &status) == child);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

static void check_fd_flags(int fd, bool nonblock)
{
    assert(fcntl(fd, F_GETFD) == FD_CLOEXEC);
    int flags = fcntl(fd, F_GETFL);
    assert(flags >= 0 && !!(flags & O_NONBLOCK) == nonblock);
}

static void check_descriptors(void)
{
    errno = 0;
    assert(n2t_plat_accept_connection(-1, false) == -1 && errno == EBADF);
    int listener = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in addr = { .sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK) };
    socklen_t len = sizeof addr;
    assert(listener >= 0 && bind(listener, (struct sockaddr *)&addr, len) == 0);
    assert(getsockname(listener, (struct sockaddr *)&addr, &len) == 0);
    assert(listen(listener, 1) == 0);
    for (int nonblock = 0; nonblock <= 1; ++nonblock) {
        int pair[2];
        assert(n2t_plat_open_pipe(pair, nonblock) == 0);
        check_fd_flags(pair[0], nonblock);
        check_fd_flags(pair[1], nonblock);
        char byte;
        assert(write(pair[1], "p", 1) == 1);
        assert(read(pair[0], &byte, 1) == 1 && byte == 'p');
        assert(close(pair[0]) == 0 && close(pair[1]) == 0);

        int client = socket(AF_INET, SOCK_STREAM, 0);
        assert(client >= 0 && connect(client, (struct sockaddr *)&addr, len) == 0);
        int accepted = n2t_plat_accept_connection(listener, nonblock);
        assert(accepted >= 0);
        check_fd_flags(accepted, nonblock);
        uint64_t uid = UINT64_MAX;
        assert(n2t_plat_peer_uid(accepted, &uid) == -EAFNOSUPPORT);
        assert(uid == UINT64_MAX);
        assert(close(accepted) == 0 && close(client) == 0);
    }
    assert(close(listener) == 0);
}

static void check_buffer_descriptors(void)
{
    struct stat st;
    int fd = n2t_plat_open_temporary_buffer("n2t-test");
    assert(fd >= 0 && fcntl(fd, F_GETFD) == FD_CLOEXEC);
    assert(fstat(fd, &st) == 0 && st.st_size == 0);
    assert(write(fd, "a", 1) == 1);
    n2t_shm map = {.fd = -1};
    assert(n2t_plat_map_shared_buffer(-1, 1, false, &map) == -EBADF);
    int dir = open(".", O_RDONLY | O_DIRECTORY);
    assert(dir >= 0);
    assert(n2t_plat_map_shared_buffer(dir, 1, false, &map) == -EINVAL);
    assert(close(dir) == 0);
    assert(n2t_plat_map_shared_buffer(fd, 1, false, NULL) == -EINVAL);
    assert(n2t_plat_map_shared_buffer(fd, 0, false, &map) == -EINVAL);
    assert(n2t_plat_map_shared_buffer(fd, SIZE_MAX, false, &map) == -EOVERFLOW);
    assert(n2t_plat_map_shared_buffer(fd, 2, false, &map) == -EINVAL);
    assert(map.fd == -1 && !map.data && !map.size);
    assert(n2t_plat_map_shared_buffer(fd, 1, false, &map) == 0);
    assert(map.fd == fd && map.size == 1 && *(char *)map.data == 'a');
    n2t_shm_destroy(&map);
    assert(fcntl(fd, F_GETFD) == -1 && errno == EBADF);

    fd = n2t_plat_open_shared_buffer();
    assert(fd >= 0 && fcntl(fd, F_GETFD) == FD_CLOEXEC);
    assert(fstat(fd, &st) == 0 && st.st_size == 0);
    size_t boundary = 2 * getpagesize();
    assert(ftruncate(fd, boundary + 1) == 0);
    int rc = n2t_plat_prevent_buffer_shrink(fd);
    assert(rc == 0 || rc == -ENOTSUP);
    if (rc == 0) {
        assert(n2t_plat_prevent_buffer_shrink(fd) == 0);
        assert(ftruncate(fd, 1) == -1 && errno == EPERM);
    }
    assert(fcntl(fd, F_SETFD, 0) == 0);
    assert(n2t_plat_map_shared_buffer(fd, boundary + 1, true, &map) == 0);
    assert(map.fd == fd && map.size == boundary + 1 && fcntl(fd, F_GETFD) == FD_CLOEXEC);
    memcpy((char *)map.data + boundary - 1, "bc", 2);
    assert(n2t_plat_prepare_shared_read(fd, boundary - 1, 2) == 0);
    char bytes[2];
    assert(pread(fd, bytes, 2, boundary - 1) == 2 && !memcmp(bytes, "bc", 2));
    n2t_shm_destroy(&map);
    assert(fcntl(fd, F_GETFD) == -1 && errno == EBADF);
}

static void check_snapshots(void)
{
    bool supported = n2t_plat_can_seal_snapshot();
    assert(n2t_shm_snapshot_fd(0) == (supported ? -EINVAL : -ENOTSUP));
    assert(n2t_plat_create_snapshot(SIZE_MAX) == (supported ? -EOVERFLOW : -ENOTSUP));
    assert(n2t_plat_seal_snapshot(-1) == (supported ? -EBADF : -ENOTSUP));
    assert(n2t_plat_is_sealed_snapshot(-1, 1) == (supported ? -EBADF : -ENOTSUP));
    int fd = n2t_plat_create_snapshot(1);
    if (!supported) {
        assert(fd == -ENOTSUP);
        return;
    }
    if (fd < 0) {
        /* Build support does not guarantee kernel or sandbox permission. */
        assert(fd == -ENOSYS || fd == -EINVAL || fd == -EPERM || fd == -EACCES);
        return;
    }
    assert(fcntl(fd, F_GETFD) == FD_CLOEXEC);
    char byte;
    assert(pread(fd, &byte, 1, 0) == 1 && byte == 0);
    assert(n2t_plat_is_sealed_snapshot(fd, 1) == -EPERM);
    assert(n2t_plat_seal_snapshot(fd) == 0);
    assert(n2t_plat_is_sealed_snapshot(fd, 1) == 0);
    assert(n2t_plat_is_sealed_snapshot(fd, 2) == -EINVAL);
    assert(pwrite(fd, "x", 1, 0) == -1 && errno == EPERM);
    assert(ftruncate(fd, 2) == -1 && errno == EPERM);
    assert(ftruncate(fd, 0) == -1 && errno == EPERM);
    assert(close(fd) == 0);
}

int main(void)
{
    int sockets[2];
    uint64_t uid = UINT64_MAX;
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
    assert(n2t_plat_peer_uid(sockets[0], NULL) == -EINVAL);
    assert(n2t_plat_peer_uid(sockets[0], &uid) == 0);
    assert(uid == (uint64_t)geteuid());
    int64_t pid = -1;
    int rc = n2t_plat_peer_pid(sockets[0], &pid);
    assert(rc == 0 || rc == -ENOTSUP);
    assert(pid == (rc == 0 ? getpid() : -1));
    assert(n2t_plat_peer_pid(sockets[0], NULL) == (rc == 0 ? -EINVAL : -ENOTSUP));
    pid = -1;
    assert(n2t_plat_peer_pid(-1, &pid) < 0 && pid == -1);
    close(sockets[0]);
    close(sockets[1]);

    uid = UINT64_MAX;
    assert(n2t_plat_peer_uid(-1, &uid) < 0);
    assert(uid == UINT64_MAX);

    int fds[2];
    assert(pipe(fds) == 0);
    assert(n2t_plat_peer_uid(fds[0], &uid) < 0);
    assert(uid == UINT64_MAX);
    close(fds[0]);
    close(fds[1]);

    check_unconnected(AF_INET);
    check_unconnected(AF_UNIX);
    check_unix_stream();
    check_invalid_streams();
    check_unix_fragment();
    check_write_no_sigpipe();
    check_process_info();
    check_exec_fds();
    check_child_lifetime();
    check_file_contracts(check_self_executable());
    check_file_times();
    check_helper_access();
    check_descriptors();
    check_buffer_descriptors();
    check_snapshots();

    check_resolve_ssh();
    assert(setenv("PATH", "/bin:/system/bin", 1) == 0);
    const char *cat = access("/bin/cat", X_OK) == 0 ? "/bin/cat" : "/system/bin/cat";
    assert(access(cat, X_OK) == 0);
    check_spawn_ssh(cat, 0);
    check_spawn_ssh("", 0);
    check_spawn_ssh("/dev/null/n2t-ssh", -ENOTDIR);
    check_watch_and_signal_child();
    check_signal_with_automatic_reaping();
    check_default_socket_path();
    return 0;
}
