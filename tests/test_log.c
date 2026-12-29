#define _GNU_SOURCE
#define _DARWIN_C_SOURCE
#undef NDEBUG
#include "n2t_log.h"
#include "n2t_sandbox.h"
#include "n2t_tmp_internal.h"

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <ftw.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "../libn2t/n2t_log.c"

#define LOG "state/n2t/n2t.log"
#define CRASH "state/n2t/crash.log"
enum { LIMIT = 1024 * 1024 };

static struct stat check_mode(const char *file, mode_t mode)
{
    struct stat st;
    assert(lstat(file, &st) == 0);
    assert(st.st_uid == geteuid() && (st.st_mode & 0777) == mode);
    return st;
}

static void check_path(const char *relative)
{
    char path[PATH_MAX];
    assert(realpath(relative, path));
    assert(n2t_log_path() && !strcmp(n2t_log_path(), path));
}

static void test_paths(void)
{
    char root[PATH_MAX], state[PATH_MAX], tmp[128];
    assert(getcwd(root, sizeof root));
    assert(mkdir("tmp", 0700) == 0 && setenv("PREFIX", root, 1) == 0);
    assert(setenv("TMPDIR", root, 1) == 0);
    assert(unsetenv("HOME") == 0 && unsetenv("XDG_STATE_HOME") == 0);
    snprintf(tmp, sizeof tmp, "n2t-%lu/n2t.log", (unsigned long)geteuid());
    assert(n2t_log_init("tmp") == 0);
    check_path(tmp);

    assert(setenv("TMPDIR", "relative", 1) == 0);
    snprintf(tmp, sizeof tmp, "tmp/n2t-%lu/n2t.log", (unsigned long)geteuid());
    assert(n2t_log_init("prefix") == 0);
    check_path(tmp);
    check_mode(tmp, 0600);

    assert(setenv("HOME", root, 1) == 0);
    assert(setenv("XDG_STATE_HOME", "relative", 1) == 0);
    assert(n2t_log_init("home") == 0);
    check_path(".local/state/n2t/n2t.log");

    assert(mkdir("state", 0700) == 0 && realpath("state", state));
    assert(setenv("XDG_STATE_HOME", state, 1) == 0);
    assert(symlink("../.local/state/n2t", "state/n2t") == 0);
    assert(n2t_log_init("link") == 0);
    check_path(".local/state/n2t/n2t.log");
    assert(unlink("state/n2t") == 0);
    assert(n2t_log_init("test") == 0);
    check_path(LOG);
    check_mode("state/n2t", 0700);
    check_mode(LOG, 0600);
    check_mode(LOG ".lock", 0600);
    check_mode(CRASH, 0600);

    /* Hold the exclusive lock across reset_log() as a busy rotator would. */
    int busy = dup(crash_fd);
    assert(busy >= 0 && flock(busy, LOCK_EX | LOCK_NB) == 0);
    assert(n2t_log_init("busy-crash") == 0);
    check_path(".local/state/n2t/n2t.log");
    assert(close(busy) == 0);

    assert(chmod("state/n2t", 0755) == 0);
    assert(n2t_log_init("public-dir") == 0);
    check_path(".local/state/n2t/n2t.log");
    check_mode("state/n2t", 0755);
    assert(chmod("state/n2t", 0700) == 0);
    assert(chmod(LOG, 0644) == 0);
    assert(n2t_log_init("public-file") == 0);
    check_path(".local/state/n2t/n2t.log");
    check_mode(LOG, 0644);

    assert(symlink("state", "alias") == 0);
    char alias[PATH_MAX];
    assert(snprintf(alias, sizeof alias, "%s/alias", root) < (int)sizeof alias);
    assert(chmod(LOG, 0600) == 0);
    assert(setenv("XDG_STATE_HOME", alias, 1) == 0);
    assert(chmod("state", 0100) == 0);
    assert(n2t_log_init("alias") == 0);
    assert(strstr(n2t_log_path(), "/alias/n2t/n2t.log"));
    assert(chmod("state", 0700) == 0);
    assert(setenv("XDG_STATE_HOME", state, 1) == 0);

    const char *files[] = {LOG, CRASH, LOG ".lock"};
    for (int i = 0; i < 3; i++) {
        assert(unlink(files[i]) == 0 && symlink("target", files[i]) == 0);
        assert(n2t_log_init("link") == 0);
        check_path(".local/state/n2t/n2t.log");
        assert(access("state/n2t/target", F_OK) < 0);
        assert(unlink(files[i]) == 0);
    }

    /* A regular file as parent fails even when running as root. */
    assert(realpath(".local/state/n2t/n2t.log", state));
    assert(setenv("XDG_STATE_HOME", state, 1) == 0);
    assert(setenv("HOME", state, 1) == 0 && setenv("TMPDIR", state, 1) == 0);
    errno = EDOM;
    assert(n2t_log_init("disabled") == -1 && errno == EDOM);
    assert(!n2t_log_path() && n2t_log_crash_init() == -1);
    n2t_log_msg(N2T_LOG_ERROR, "ignored");
    n2t_log_write_raw("plugin", "ignored", 7);
    assert(realpath("state", state) && setenv("XDG_STATE_HOME", state, 1) == 0);
    assert(n2t_log_init("test") == 0);
}

static void test_records(void)
{
    const char *paths[] = {"state/n2t", CRASH, LOG ".lock", LOG};
    const int fds[] = {dir_fd, crash_fd, lock_fd, fallback_fd};
    for (size_t i = 0; i < sizeof fds / sizeof *fds; ++i) {
        struct stat expected, actual;
        assert(stat(paths[i], &expected) == 0 && fstat(fds[i], &actual) == 0);
        assert(expected.st_dev == actual.st_dev && expected.st_ino == actual.st_ino);
        assert(fcntl(fds[i], F_GETFD) == FD_CLOEXEC);
    }
    errno = EDOM;
    n2t_log_msg(N2T_LOG_WARN, "answer=%d%c", 42, 0);
    assert(errno == EDOM);
    n2t_log_write_raw("plug\nin", "a\0\n\033\177%", 6);
    assert(errno == EDOM);
    n2t_log_msg(N2T_LOG_INFO, "%05000d", 0);
    char bytes[5000] = {0};
    for (int i = 0; i < 4; i++) {
        n2t_log_write_raw("", bytes, sizeof bytes);
        bytes[i] = 'a';
    }
    assert(n2t_log_init("") == 0);
    n2t_log_msg(N2T_LOG_INFO, "default");
    assert(n2t_log_init("test") == 0);

    FILE *f = fopen(LOG, "r");
    char line[4097], expected[128];
    assert(f && fgets(line, sizeof line, f));
    struct tm utc = {0};
    assert(strptime(line, "%Y-%m-%dT%H:%M:%S", &utc) == line + 19);
    assert(line[19] == '.' && strspn(line + 20, "0123456789") == 3);
    snprintf(expected, sizeof expected, "Z pid=%ld test WARN answer=42\\x00\n", (long)getpid());
    assert(!strcmp(line + 23, expected));
    assert(fgets(line, sizeof line, f) && strstr(line, " plug_in STDERR a\\x00\\x0a\\x1b\\x7f%\n"));
    assert(fgets(line, sizeof line, f) && strlen(line) == 4096 && strstr(line, "[truncated]\n"));
    for (int i = 0; i < 4; i++) {
        assert(fgets(line, sizeof line, f) && strlen(line) >= 4093);
        char *p = strstr(line, " test STDERR ");
        assert(p);
        p += strlen(" test STDERR ");
        assert(strspn(p, "a") == (size_t)i);
        p += i;
        while (!strncmp(p, "\\x00", 4))
            p += 4;
        assert(!strcmp(p, "...[truncated]\n"));
    }
    assert(fgets(line, sizeof line, f) && strstr(line, " n2t INFO default\n"));
    assert(!fgets(line, sizeof line, f));
    fclose(f);
}

static int wait_child(pid_t pid)
{
    int status;
    for (int i = 0; i < 500; i++) {
        pid_t rc = waitpid(pid, &status, WNOHANG);
        if (rc == pid)
            return status;
        assert(rc == 0 || errno == EINTR);
        nanosleep(&(struct timespec){.tv_nsec = 10000000}, NULL);
    }
    kill(pid, SIGKILL);
    waitpid(pid, NULL, 0);
    assert(0 && "child timed out");
    return -1;
}

static void test_sandbox(void)
{
#ifdef N2T_HAVE_LANDLOCK
    if (syscall(__NR_landlock_create_ruleset, NULL, 0, LANDLOCK_CREATE_RULESET_VERSION) < 0) {
        assert(errno == ENOSYS || errno == EOPNOTSUPP);
        return;
    }
    assert(truncate(LOG, 0) == 0);
    pid_t pid = fork();
    assert(pid >= 0);
    if (!pid) {
        assert(n2t_sandbox_no_fs() == 0);
        assert(open(LOG, O_WRONLY) < 0 && errno == EACCES);
        raise(SIGSTOP);
        n2t_log_msg(N2T_LOG_ERROR, "sandboxed");
        _exit(0);
    }
    int stopped;
    assert(waitpid(pid, &stopped, WUNTRACED) == pid && WIFSTOPPED(stopped));
    for (int i = 0; i < 2; i++) {
        assert(truncate(LOG, LIMIT) == 0);
        n2t_log_msg(N2T_LOG_INFO, "rotation %d", i);
        assert(check_mode(LOG ".1", 0600).st_size == LIMIT);
        assert(check_mode(LOG, 0600).st_size < LIMIT);
    }
    assert(kill(pid, SIGCONT) == 0);
    assert(wait_child(pid) == 0);
    FILE *f = fopen(LOG, "r");
    char line[256];
    assert(f && fgets(line, sizeof line, f) && strstr(line, " test INFO rotation 1\n"));
    assert(fgets(line, sizeof line, f) && strstr(line, " test ERROR sandboxed\n"));
    fclose(f);
#endif
}

static void test_lock_contention(void)
{
    assert(truncate(LOG, 0) == 0);
    assert(truncate(CRASH, LIMIT + 1) == 0);
    int ready[2], resume[2];
    assert(pipe(ready) == 0 && pipe(resume) == 0);
    int fd = open(LOG ".lock", O_WRONLY);
    struct flock lock = {.l_type = F_WRLCK, .l_whence = SEEK_SET};
    assert(fd >= 0 && fcntl(fd, F_SETLK, &lock) == 0);
    pid_t pid = fork();
    assert(pid >= 0);
    if (!pid) {
        alarm(1);
        close(ready[0]);
        close(resume[1]);
        assert(n2t_log_init("busy") == 0);
        check_path(LOG);
        assert(n2t_log_crash_init() == 0);
        assert(check_mode(CRASH, 0600).st_size == LIMIT + 1);
        alarm(5);
        assert(write(ready[1], "!", 1) == 1);
        n2t_log_msg(N2T_LOG_INFO, "retried");
        close(ready[1]);
        char byte;
        assert(read(resume[0], &byte, 1) == 1);
        assert(write(crash_fd, "busy\n", 5) == 5);
        _exit(0);
    }
    close(ready[1]);
    close(resume[0]);
    char line[256];
    assert(read(ready[0], line, 1) == 1);
    /* The append must stay pending past the old retry window, then rotate. */
    assert(poll(&(struct pollfd){ready[0], POLLIN, 0}, 1, 600) == 0);
    assert(check_mode(LOG, 0600).st_size == 0);
    assert(truncate(LOG, LIMIT) == 0);
    close(ready[0]);
    assert(close(fd) == 0);
    /* The child must protect crash.log even though its startup append lock timed out. */
    assert(n2t_log_init("test") == 0);
    assert(check_mode(CRASH, 0600).st_size == LIMIT + 1);
    assert(write(resume[1], "!", 1) == 1);
    close(resume[1]);
    assert(wait_child(pid) == 0);
    assert(check_mode(CRASH, 0600).st_size == LIMIT + 1 + 5);
    assert(check_mode(LOG ".1", 0600).st_size == LIMIT);
    FILE *f = fopen(LOG, "r");
    assert(f && fgets(line, sizeof line, f) && strstr(line, " busy INFO retried\n"));
    assert(fgetc(f) == EOF && feof(f));
    fclose(f);
}

static void test_rotation(void)
{
    enum { WRITERS = 4, COUNT = 100 };
    pid_t children[WRITERS];
    int start[2];
    assert(pipe(start) == 0);
    assert(truncate(LOG, 0) == 0);
    for (int i = 0; i < WRITERS; i++) {
        children[i] = fork();
        assert(children[i] >= 0);
        if (!children[i]) {
            /* Mix inherited and independently opened lock and log descriptors. */
            if (i % 2)
                assert(n2t_log_init("test") == 0);
            close(start[1]);
            char byte;
            assert(read(start[0], &byte, 1) == 0);
            close(start[0]);
            for (int j = 0; j < COUNT; j++)
                n2t_log_msg(N2T_LOG_INFO, "%d %d %03000d", i, j, 0);
            _exit(0);
        }
    }
    close(start[0]);
    close(start[1]);
    for (int i = 0; i < WRITERS; i++)
        assert(wait_child(children[i]) == 0);

    int count[WRITERS] = {0};
    const char *files[] = {LOG ".1", LOG};
    for (int k = 0; k < 2; k++) {
        off_t size = check_mode(files[k], 0600).st_size;
        assert(size > 0 && size <= LIMIT);
        FILE *f = fopen(files[k], "r");
        assert(f);
        char line[4097];
        while (fgets(line, sizeof line, f)) {
            long pid;
            int i, j, offset = 0;
            assert(sscanf(line + 23, "Z pid=%ld test INFO %d %d %n", &pid, &i, &j, &offset) == 3);
            assert(i >= 0 && i < WRITERS && pid == children[i] && j == count[i]++);
            assert(strspn(line + 23 + offset, "0") == 3000);
            assert(!strcmp(line + 23 + offset + 3000, "\n"));
        }
        fclose(f);
    }
    for (int i = 0; i < WRITERS; i++)
        assert(count[i] == COUNT);
    assert(truncate(LOG, LIMIT) == 0);
    n2t_log_msg(N2T_LOG_ERROR, "rotate again");
    assert(check_mode(LOG ".1", 0600).st_size == LIMIT);
    assert(access(LOG ".2", F_OK) < 0);

    assert(truncate(CRASH, LIMIT) == 0);
    assert(n2t_log_init("test") == 0);
    assert(check_mode(CRASH, 0600).st_size == LIMIT);
}

static void test_rotation_failure(void)
{
    static const char previous[] = "previous log\n";
    int fd = open(LOG ".1", O_WRONLY | O_CREAT | O_TRUNC, 0600);
    assert(fd >= 0 && write(fd, previous, sizeof previous - 1) == sizeof previous - 1);
    assert(close(fd) == 0);
    assert(truncate(LOG, 0) == 0);
    n2t_log_msg(N2T_LOG_INFO, "before rotation");
    assert(truncate(LOG, LIMIT) == 0);

    /* Fail the copy before it can replace the previous log. */
    pid_t pid = fork();
    assert(pid >= 0);
    if (!pid) {
        struct rlimit limit;
        assert(getrlimit(RLIMIT_FSIZE, &limit) == 0);
        limit.rlim_cur = LIMIT / 2;
        assert(setrlimit(RLIMIT_FSIZE, &limit) == 0);
        assert(signal(SIGXFSZ, SIG_IGN) != SIG_ERR);
        n2t_log_msg(N2T_LOG_INFO, "failed rotation");
        _exit(0);
    }
    assert(wait_child(pid) == 0);
    assert(check_mode(LOG, 0600).st_size == LIMIT);
    assert(check_mode(LOG ".1", 0600).st_size == sizeof previous - 1);
    char line[256];
    FILE *f = fopen(LOG ".1", "r");
    assert(f && fgets(line, sizeof line, f) && !strcmp(line, previous));
    fclose(f);

    char stale[64];
    snprintf(stale, sizeof stale, "state/n2t/.n2t.log.1.%ld.0", (long)getpid());
    fd = open(stale, O_WRONLY | O_CREAT | O_EXCL, 0600);
    assert(fd >= 0 && close(fd) == 0);
    n2t_log_msg(N2T_LOG_INFO, "retry rotation");
    assert(check_mode(stale, 0600).st_size == 0 && unlink(stale) == 0);
    n2t_log_msg(N2T_LOG_INFO, "after rotation");
    assert(check_mode(LOG ".1", 0600).st_size == LIMIT);
    assert(check_mode(LOG, 0600).st_size <= LIMIT);
    f = fopen(LOG ".1", "r");
    assert(f && fgets(line, sizeof line, f) && strstr(line, " test INFO before rotation\n"));
    fclose(f);
    f = fopen(LOG, "r");
    assert(f && fgets(line, sizeof line, f) && strstr(line, " test INFO retry rotation\n"));
    assert(fgets(line, sizeof line, f) && strstr(line, " test INFO after rotation\n"));
    assert(fgetc(f) == EOF && feof(f));
    fclose(f);
}

static void test_crash(int sig, const char *name)
{
    /* Reinitializing the parent must not release the child's inherited lock. */
    assert(n2t_log_init("crash-test") == 0);
    pid_t pid = fork();
    assert(pid >= 0);
    if (!pid) {
        struct rlimit limit = {0, 0};
        assert(setrlimit(RLIMIT_CORE, &limit) == 0);
        assert(signal(sig, SIG_DFL) != SIG_ERR);
        assert(n2t_log_crash_init() == 0);
        stack_t alt;
        assert(sigaltstack(NULL, &alt) == 0 && !(alt.ss_flags & SS_DISABLE));
        if (sig == SIGABRT)
            raise(SIGSTOP);
        raise(sig);
        _exit(99);
    }
    if (sig == SIGABRT) {
        int stopped;
        assert(waitpid(pid, &stopped, WUNTRACED) == pid && WIFSTOPPED(stopped));
        for (int i = 1; i <= 2; i++) {
            int fd = open(CRASH, O_WRONLY);
            assert(fd >= 0 && pwrite(fd, &i, sizeof i, LIMIT) == sizeof i);
            close(fd);
            assert(n2t_log_init("test") == 0);
            assert(check_mode(CRASH, 0600).st_size == LIMIT + (off_t)sizeof i);
            int marker;
            fd = open(CRASH, O_RDONLY);
            assert(fd >= 0 && pread(fd, &marker, sizeof marker, LIMIT) == sizeof marker);
            assert(marker == i);
            close(fd);
        }
        assert(kill(pid, SIGCONT) == 0);
    }
    int status = wait_child(pid);
    assert(WIFSIGNALED(status) && WTERMSIG(status) == sig);
    char expected[128], line[256];
    snprintf(expected, sizeof expected, "pid=%ld crash-test FATAL signal=%d %s\n",
             (long)pid, sig, name);
    FILE *f;
    if (sig == SIGABRT) {
        off_t offset = LIMIT + sizeof(int);
        assert(n2t_log_init("test") == 0);
        assert(check_mode(CRASH, 0600).st_size == 0);
        assert(check_mode(CRASH ".1", 0600).st_size == offset + (off_t)strlen(expected));
        f = fopen(CRASH ".1", "r");
        assert(f && fseeko(f, offset, SEEK_SET) == 0);
    } else {
        f = fopen(CRASH, "r");
        assert(f);
    }
    while (fgets(line, sizeof line, f) && strcmp(line, expected))
        continue;
    assert(!feof(f) && !ferror(f));
    fclose(f);
}

static int cleanup(const char *file, const struct stat *st, int type, struct FTW *info)
{
    (void)st;
    (void)type;
    (void)info;
    return remove(file);
}

int main(void)
{
    char root[PATH_MAX], prefix_tmp[PATH_MAX];
    int n = snprintf(root, sizeof root, "%s/n2t-log-XXXXXX", n2t_tmp_dir(prefix_tmp));
    assert(n > 0 && (size_t)n < sizeof root);
    umask(077);
    assert(mkdtemp(root) && chdir(root) == 0);
    test_paths();
    test_records();
    test_sandbox();
    test_lock_contention();
    test_rotation();
    test_rotation_failure();
    test_crash(SIGABRT, "SIGABRT");
    test_crash(SIGSEGV, "SIGSEGV");
    test_crash(SIGBUS, "SIGBUS");
    test_crash(SIGFPE, "SIGFPE");
    test_crash(SIGILL, "SIGILL");
    assert(chdir("/") == 0 && nftw(root, cleanup, 8, FTW_DEPTH | FTW_PHYS) == 0);
    return 0;
}
