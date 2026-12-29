#define _GNU_SOURCE
#include "pty.h"
#include "n2t_log.h"
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/ioctl.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static struct winsize window_size(uint16_t cols, uint16_t rows, uint16_t cw, uint16_t ch)
{
    uint32_t width = (uint32_t)cols * cw, height = (uint32_t)rows * ch;
    return (struct winsize){.ws_col = cols, .ws_row = rows,
                            .ws_xpixel = width <= UINT16_MAX ? width : 0,
                            .ws_ypixel = height <= UINT16_MAX ? height : 0};
}

int n2t_pty_resize(n2t_pty *p, uint16_t cols, uint16_t rows, uint16_t cw, uint16_t ch)
{
    if (!p || !cols || !rows) return -EINVAL;
    struct winsize size = window_size(cols, rows, cw, ch);
    return ioctl(p->master_fd, TIOCSWINSZ, &size) < 0 ? -errno : 0;
}

static void reap(n2t_pty *p, int flags)
{
    pid_t rc;
    do rc = waitpid(p->pid, &p->status, flags); while (rc < 0 && errno == EINTR);
    if (rc > 0) p->reaped = true;
    if (rc > 0 && WIFEXITED(p->status))
        n2t_log_msg(N2T_LOG_INFO, "child exited with status %d", WEXITSTATUS(p->status));
    else if (rc > 0 && WIFSIGNALED(p->status))
        n2t_log_msg(N2T_LOG_WARN, "child killed by signal %d", WTERMSIG(p->status));
    if (rc > 0 || (rc < 0 && errno == ECHILD)) p->pid = 0;
}

bool n2t_pty_alive(n2t_pty *p)
{
    if (!p || p->pid <= 0) return false;
    reap(p, WNOHANG);
    return p->pid > 0;
}

bool n2t_pty_status(n2t_pty *p, uint8_t *exit_code, uint8_t *signal)
{
    if (!p || !exit_code || !signal || n2t_pty_alive(p) || !p->reaped) return false;
    *exit_code = WIFEXITED(p->status) ? WEXITSTATUS(p->status) : 0;
    *signal = WIFSIGNALED(p->status) ? WTERMSIG(p->status) : 0;
    return true;
}

void n2t_pty_close(n2t_pty *p)
{
    if (!p) return;
    /* Closing the master can itself hang up the leader. Check ownership first. */
    struct sigaction action;
    bool owned = p->pid > 1 && !p->reaped && !sigaction(SIGCHLD, NULL, &action) &&
                 action.sa_handler == SIG_DFL && !(action.sa_flags & SA_NOCLDWAIT) &&
                 n2t_pty_alive(p);
    bool group = owned && getsid(p->pid) == p->pid && getpgid(p->pid) == p->pid;
    if (p->master_fd >= 0) close(p->master_fd);
    p->master_fd = -1;
    if (!owned) return;
    const int signals[] = {SIGHUP, SIGTERM, SIGKILL};
    for (size_t i = 0; i < 3; i++) {
        if (group) {
            /* Keep the child's PID reserved until the last group signal. */
            siginfo_t info;
            int rc;
            do {
                rc = waitid(P_PID, p->pid, &info, WEXITED | WNOHANG | WNOWAIT);
            } while (rc < 0 && errno == EINTR);
            if (rc < 0 && errno == ECHILD) {
                p->pid = 0;
                return;
            }
            if (rc < 0 || kill(-p->pid, signals[i]) < 0) group = false;
        }
        if (!group) {
            if (!n2t_pty_alive(p)) return;
            kill(p->pid, signals[i]);
        }
        if (signals[i] == SIGKILL) reap(p, 0);
        else for (int j = 0; j < 20 && (group || n2t_pty_alive(p)); j++)
            nanosleep(&(struct timespec){.tv_nsec = 5000000}, NULL);
    }
}

int n2t_pty_spawn_surface(const char *cwd, const char *shell, char *const argv[],
                          uint16_t cols, uint16_t rows, uint16_t cw, uint16_t ch,
                          uint32_t surface, n2t_pty *out)
{
    if (!out || !cols || !rows) return -EINVAL;
    *out = (n2t_pty){.master_fd = -1};
    if ((!shell || !*shell) && (!argv || !argv[0])) shell = getenv("N2T_TERM_SHELL");
    if (!shell || !*shell) shell = getenv("SHELL");
    if (!shell || !*shell) shell = "/bin/sh";
    char *defaults[] = {(char *)shell, NULL};
    char id[16];
    snprintf(id, sizeof id, "%u", surface);

    int master = posix_openpt(O_RDWR | O_NOCTTY | O_NONBLOCK | O_CLOEXEC);
    if (master < 0) return -errno;
    int slave = -1, errpipe[2], error;
    if (grantpt(master) || unlockpt(master)) goto fail;
    char *path = ptsname(master);
    if (!path) goto fail;
    slave = open(path, O_RDWR | O_NOCTTY);
    if (slave < 0) goto fail;
    struct winsize size = window_size(cols, rows, cw, ch);
    if (ioctl(slave, TIOCSWINSZ, &size) < 0 || pipe(errpipe)) goto fail;
    /* EOF on this pipe confirms exec, including completion of chdir. */
    if (fcntl(errpipe[1], F_SETFD, FD_CLOEXEC) < 0) goto fail_pipe;
    pid_t pid = fork();
    if (pid < 0) goto fail_pipe;
    if (!pid) {
        close(errpipe[0]);
        close(master);
        signal(SIGPIPE, SIG_DFL);
        if (setsid() < 0 || ioctl(slave, TIOCSCTTY, 0) < 0) goto child_error;
        for (int fd = 0; fd < 3; fd++)
            if (dup2(slave, fd) < 0) goto child_error;
        if (slave > 2) close(slave);
        if ((cwd && chdir(cwd)) || setenv("TERM", "xterm-256color", 1) ||
            setenv("COLORTERM", "truecolor", 1) || setenv("N2T_SURFACE_ID", id, surface != 0))
            goto child_error;
        execvp(shell, argv && argv[0] ? argv : defaults);
child_error:
        error = errno;
        while (write(errpipe[1], &error, sizeof error) < 0 && errno == EINTR) {}
        _exit(127);
    }
    close(slave);
    close(errpipe[1]);
    *out = (n2t_pty){.master_fd = master, .pid = pid};
    ssize_t n;
    do n = read(errpipe[0], &error, sizeof error); while (n < 0 && errno == EINTR);
    if (n < 0) error = errno;
    close(errpipe[0]);
    if (!n) return 0;
    n2t_pty_close(out);
    return -error;

fail_pipe:
    error = errno;
    close(errpipe[0]);
    close(errpipe[1]);
    errno = error;
fail:
    error = errno;
    if (slave >= 0) close(slave);
    close(master);
    return -error;
}

int n2t_pty_spawn(const char *cwd, const char *shell, char *const argv[],
                  uint16_t cols, uint16_t rows, n2t_pty *out)
{
    return n2t_pty_spawn_surface(cwd, shell, argv, cols, rows, 0, 0, 0, out);
}

ssize_t n2t_pty_read(n2t_pty *p, void *data, size_t len)
{
    ssize_t n;
    do n = read(p->master_fd, data, len); while (n < 0 && errno == EINTR);
    if (n < 0 && errno == EIO) return 0; /* Linux slave closed */
    return n < 0 ? -errno : n;
}

ssize_t n2t_pty_write(n2t_pty *p, const void *data, size_t len)
{
    ssize_t n;
    do n = write(p->master_fd, data, len); while (n < 0 && errno == EINTR);
    return n < 0 ? -errno : n;
}
