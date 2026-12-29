#include "n2t_log.h"
#include "n2t_tmp_internal.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define LOG_FILE "n2t.log"
enum { RECORD_SIZE = 4096, LOG_LIMIT = 1024 * 1024 };

static char path[PATH_MAX], component[64];
static int dir_fd = -1, lock_fd = -1, fallback_fd = -1;
static volatile sig_atomic_t crash_fd = -1;
static pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;

static int above_stdio(int fd)
{
    if (fd < 0 || fd > STDERR_FILENO)
        return fd;
    int copy = fcntl(fd, F_DUPFD_CLOEXEC, 3);
    close(fd);
    return copy;
}

static int open_dir(char *name)
{
    struct stat st;
    int flags = O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC;
    int fd = open(name, flags);
    if (fd < 0 && errno == ENOENT) {
        for (char *slash = name + 1; (slash = strchr(slash, '/')); slash++) {
            *slash = 0;
            if (stat(name, &st) && errno == ENOENT && mkdir(name, 0700) && errno != EEXIST)
                return -1;
            *slash = '/';
        }
        if (mkdir(name, 0700) && errno != EEXIST)
            return -1;
        fd = open(name, flags);
    }
    if (fd >= 0 && (fstat(fd, &st) || st.st_uid != geteuid() || (st.st_mode & 07777) != 0700)) {
        close(fd);
        return -1;
    }
    return above_stdio(fd);
}

static int private_file(const struct stat *st)
{
    return S_ISREG(st->st_mode) && st->st_nlink == 1 && st->st_uid == geteuid() &&
           (st->st_mode & 07777) == 0600;
}

static int open_file(const char *name, int access, struct stat *st)
{
    int fd = openat(dir_fd, name, access | O_APPEND | O_CREAT | O_CLOEXEC |
                    O_NOFOLLOW | O_NONBLOCK | O_NOCTTY, 0600);
    if (fd < 0)
        return -1;
    if (fstat(fd, st) || !private_file(st)) {
        close(fd);
        fd = -1;
    }
    fd = above_stdio(fd);
    if (fd < 0 && (access & O_EXCL))
        unlinkat(dir_fd, name, 0);
    return fd;
}

static void unlock_append(void)
{
    struct flock lock = {.l_type = F_UNLCK, .l_whence = SEEK_SET};
    while (fcntl(lock_fd, F_SETLK, &lock) < 0 && errno == EINTR)
        continue;
}

static int lock_append(int cmd)
{
    struct flock lock = {.l_type = F_WRLCK, .l_whence = SEEK_SET};
    int retries = 20;
    while (fcntl(lock_fd, cmd, &lock) < 0) {
        if (cmd == F_SETLKW) {
            if (errno != EINTR)
                return -1;
            continue;
        }
        /* Only startup may give up and skip crash log rotation. */
        if (!retries-- || (errno != EAGAIN && errno != EACCES && errno != EINTR))
            return -1;
        nanosleep(&(struct timespec){.tv_nsec = 1000000}, NULL);
    }
    return 0;
}

static int write_all(int fd, const char *buf, size_t len)
{
    while (len) {
        ssize_t n = write(fd, buf, len);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return -1;
        buf += n;
        len -= n;
    }
    return 0;
}

/* Keep pre-opened sandbox and signal-handler descriptors on the live inode. */
static int copy_truncate(int fd, off_t size, const char *name)
{
    struct stat st;
    if (fstatat(dir_fd, name, &st, AT_SYMLINK_NOFOLLOW) == 0) {
        if (!private_file(&st))
            return -1;
    } else if (errno != ENOENT) {
        return -1;
    }
    char tmp[64];
    int backup;
    for (unsigned attempt = 0;; ++attempt) {
        snprintf(tmp, sizeof tmp, ".%s.%ld.%u", name, (long)getpid(), attempt);
        backup = open_file(tmp, O_WRONLY | O_EXCL, &st);
        if (backup >= 0)
            break;
        if (errno != EEXIST || attempt == 15)
            return -1;
    }
    char buf[16384];
    off_t pos = 0;
    while (pos < size) {
        ssize_t n = pread(fd, buf, sizeof buf, pos);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0 || write_all(backup, buf, n))
            break;
        pos += n;
    }
    if (close(backup) || pos != size || fstat(fd, &st) || st.st_size != size ||
        renameat(dir_fd, tmp, dir_fd, name)) {
        unlinkat(dir_fd, tmp, 0);
        return -1;
    }
    if (fstat(fd, &st) || st.st_size != size)
        return -1;
    return ftruncate(fd, 0);
}

static void reset_log(void)
{
    int fd = crash_fd;
    crash_fd = -1;
    if (fd >= 0)
        close(fd);
    if (fallback_fd >= 0)
        close(fallback_fd);
    if (lock_fd >= 0)
        close(lock_fd);
    if (dir_fd >= 0)
        close(dir_fd);
    fallback_fd = lock_fd = dir_fd = -1;
}

static int try_dir(const char *base, const char *suffix)
{
    char dir[PATH_MAX];
    if (!base || *base != '/')
        return -1;
    int n = snprintf(path, sizeof path, "%s/%s/" LOG_FILE, base, suffix);
    if (n < 0 || (size_t)n >= sizeof path)
        return -1;
    strcpy(dir, path);
    *strrchr(dir, '/') = 0;
    dir_fd = open_dir(dir);
    if (dir_fd < 0)
        return -1;
    struct stat st;
    lock_fd = open_file(LOG_FILE ".lock", O_WRONLY, &st);
    if (lock_fd >= 0)
        fallback_fd = open_file(LOG_FILE, O_WRONLY, &st);
    if (fallback_fd >= 0) {
        int locked = lock_append(F_SETLK) == 0;
        int fd = open_file("crash.log", O_RDWR, &st);
        if (fd >= 0) {
            /* Keep the shared lock through fork until the last close so crash() only writes. */
            if (locked && st.st_size > LOG_LIMIT && flock(fd, LOCK_EX | LOCK_NB) == 0)
                copy_truncate(fd, st.st_size, "crash.log.1");
            if (flock(fd, LOCK_SH | LOCK_NB) == 0)
                crash_fd = fd;
            else
                close(fd);
        }
        if (locked)
            unlock_append();
        if (crash_fd >= 0)
            return 0;
    }
    reset_log();
    return -1;
}

static void copy_component(char dest[64], const char *name)
{
    size_t i = 0;
    for (; i < 63 && name[i]; i++) {
        unsigned char c = name[i];
        dest[i] = c > ' ' && c < 127 ? c : '_';
    }
    dest[i] = 0;
}

int n2t_log_init(const char *name)
{
    int saved = errno;
    reset_log();
    copy_component(component, name && *name ? name : "n2t");
    if (try_dir(getenv("XDG_STATE_HOME"), "n2t") &&
        try_dir(getenv("HOME"), ".local/state/n2t")) {
        char suffix[64], prefix_tmp[PATH_MAX];
        snprintf(suffix, sizeof suffix, "n2t-%lu", (unsigned long)geteuid());
        try_dir(n2t_tmp_dir(prefix_tmp), suffix);
    }
    errno = saved;
    return dir_fd < 0 ? -1 : 0;
}

const char *n2t_log_path(void)
{
    return dir_fd < 0 ? NULL : path;
}

static void append(const char *line, size_t len)
{
    /* POSIX record locks serialize processes only. Keep the lock inode across rotations. */
    pthread_mutex_lock(&mutex);
    if (lock_append(F_SETLKW) == 0) {
        struct stat st;
        int fd = open_file(LOG_FILE, O_RDWR, &st);
        off_t limit = LOG_LIMIT - len;
        if (fd >= 0) {
            if (st.st_size <= limit || copy_truncate(fd, st.st_size, LOG_FILE ".1") == 0)
                write_all(fd, line, len);
            close(fd);
        } else if (!fstat(fallback_fd, &st) && private_file(&st) && st.st_size <= limit) {
            /* Landlock can prevent rotation until another process reopens the log. */
            write_all(fallback_fd, line, len);
        }
        unlock_append();
    }
    pthread_mutex_unlock(&mutex);
}

static void record(const char *name, const char *level, const char *buf, size_t len)
{
    struct timespec now;
    struct tm utc;
    char line[RECORD_SIZE], stamp[32];
    if (clock_gettime(CLOCK_REALTIME, &now) || !gmtime_r(&now.tv_sec, &utc) ||
        !strftime(stamp, sizeof stamp, "%Y-%m-%dT%H:%M:%S", &utc))
        return;
    size_t pos = snprintf(line, sizeof line, "%s.%03ldZ pid=%ld %s %s ",
                          stamp, now.tv_nsec / 1000000, (long)getpid(), name, level);
    if (pos >= sizeof line)
        return;
    static const char hex[] = "0123456789abcdef";
    static const char mark[] = "...[truncated]";
    size_t cut = pos;
    for (size_t i = 0; i < len; i++) {
        if (pos <= sizeof line - sizeof mark)
            cut = pos;
        unsigned char c = buf[i];
        int escape = c < 32 || c == 127;
        if (pos + (escape ? 4 : 1) >= sizeof line) {
            pos = cut;
            memcpy(line + pos, mark, sizeof mark - 1);
            pos += sizeof mark - 1;
            break;
        }
        if (escape) {
            line[pos++] = '\\';
            line[pos++] = 'x';
            line[pos++] = hex[c >> 4];
            line[pos++] = hex[c & 15];
        } else {
            line[pos++] = c;
        }
    }
    line[pos++] = '\n';
    append(line, pos);
}

void n2t_log_msg(n2t_log_level level, const char *fmt, ...)
{
    static const char *levels[] = {"INFO", "WARN", "ERROR"};
    if (dir_fd < 0 || !fmt || (unsigned)level > N2T_LOG_ERROR)
        return;
    int saved = errno;
    char buf[RECORD_SIZE];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    if (n >= 0)
        record(component, levels[level], buf, (size_t)n < sizeof buf ? (size_t)n : sizeof buf - 1);
    errno = saved;
}

void n2t_log_write_raw(const char *name, const char *buf, size_t len)
{
    if (dir_fd < 0 || !buf || !len)
        return;
    int saved = errno;
    char label[64];
    copy_component(label, name && *name ? name : component);
    record(label, "STDERR", buf, len);
    errno = saved;
}

static const struct {
    int sig;
    const char *name;
} fatal[] = {
    {SIGSEGV, "SIGSEGV"}, {SIGABRT, "SIGABRT"}, {SIGBUS, "SIGBUS"},
    {SIGFPE, "SIGFPE"}, {SIGILL, "SIGILL"}
};

static char *put_number(char *p, unsigned long value)
{
    if (value >= 10)
        p = put_number(p, value / 10);
    *p++ = '0' + value % 10;
    return p;
}

static void crash(int sig)
{
    char line[192];
    char *p = stpcpy(line, "pid=");
    p = put_number(p, (unsigned long)getpid());
    *p++ = ' ';
    p = stpcpy(p, component);
    p = stpcpy(p, " FATAL signal=");
    p = put_number(p, sig);
    *p++ = ' ';
    for (size_t i = 0; i < sizeof fatal / sizeof fatal[0]; i++)
        if (fatal[i].sig == sig)
            p = stpcpy(p, fatal[i].name);
    *p++ = '\n';
    ssize_t written = write(crash_fd, line, p - line);
    (void)written;

    /* SA_RESETHAND may exempt SIGILL. */
    struct sigaction dfl = {.sa_handler = SIG_DFL};
    sigemptyset(&dfl.sa_mask);
    if (sigaction(sig, &dfl, NULL))
        _exit(128 + sig);
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, sig);
    pthread_sigmask(SIG_UNBLOCK, &set, NULL);
    raise(sig);
    _exit(128 + sig);
}

int n2t_log_crash_init(void)
{
    static unsigned char stack[64 * 1024];
    stack_t alt = {.ss_sp = stack, .ss_size = sizeof stack}, old;
    struct sigaction action = {.sa_handler = crash, .sa_flags = SA_RESETHAND | SA_ONSTACK};
    int saved = errno, result = -1;
    sigfillset(&action.sa_mask);
    if (crash_fd < 0 || sigaltstack(NULL, &old) ||
        ((old.ss_flags & SS_DISABLE) && sigaltstack(&alt, NULL)))
        goto done;
    for (size_t i = 0; i < sizeof fatal / sizeof fatal[0]; i++) {
        struct sigaction current;
        if (sigaction(fatal[i].sig, NULL, &current))
            goto done;
        if (current.sa_handler == SIG_DFL && sigaction(fatal[i].sig, &action, NULL))
            goto done;
    }
    result = 0;
done:
    errno = saved;
    return result;
}
