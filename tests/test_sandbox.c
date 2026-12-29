#define _GNU_SOURCE
#undef NDEBUG
#include "n2t_sandbox.h"
#include <assert.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef N2T_HAVE_LANDLOCK
#include <netinet/in.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>

static int abi;
static char watched[] = "/tmp/n2t-watch-XXXXXX";
static char sibling[] = "/tmp/n2t-other-XXXXXX";

static void isolated(void (*test)(void))
{
    pid_t pid = fork();
    assert(pid >= 0);
    if (!pid) {
        test();
        _exit(0);
    }
    int status;
    assert(waitpid(pid, &status, 0) == pid);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

static void denied(const char *path, int flags)
{
    assert(open(path, flags) == -1 && errno == EACCES);
}

static void network_denied(void)
{
    struct sockaddr_in addr = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    for (int udp = 0; udp <= 1; ++udp) {
        if (abi < (udp ? 10 : 4))
            continue;
        int fd = socket(AF_INET, udp ? SOCK_DGRAM : SOCK_STREAM, 0);
        assert(fd >= 0);
        addr.sin_port = 0;
        assert(bind(fd, (struct sockaddr *)&addr, sizeof addr) == -1 && errno == EACCES);
        addr.sin_port = htons(12345);
        assert(connect(fd, (struct sockaddr *)&addr, sizeof addr) == -1 && errno == EACCES);
        if (udp)
            assert(sendto(fd, "x", 1, 0, (struct sockaddr *)&addr, sizeof addr) == -1 &&
                   errno == EACCES);
        close(fd);
    }
}

static void strict(void)
{
    char *before = getcwd(NULL, 0);
    int fd = open(watched, O_RDWR);
    assert(before && fd >= 0);
    int pair[2];
    assert(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
    assert(!n2t_sandbox_no_fs());
    assert(prctl(PR_GET_NO_NEW_PRIVS, 0, 0, 0, 0) == 1);
    denied(watched, O_RDONLY);
    denied("/tmp", O_RDONLY | O_DIRECTORY);
    network_denied();

    char byte;
    assert(pwrite(fd, "x", 1, 0) == 1);
    assert(pread(fd, &byte, 1, 0) == 1 && byte == 'x');
    assert(write(pair[0], "y", 1) == 1);
    assert(read(pair[1], &byte, 1) == 1 && byte == 'y');
    int mem = memfd_create("n2t-shm", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    assert(mem >= 0 && !ftruncate(mem, 4096));
    char *after = getcwd(NULL, 0);
    assert(after && !strcmp(before, after));
    free(before);
    free(after);
}

static void abstract_socket(void)
{
    int server = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    socklen_t len = sizeof addr;
    /* Linux autobind assigns a unique abstract address outside the sandbox. */
    assert(!bind(server, (struct sockaddr *)&addr, sizeof addr.sun_family));
    assert(!getsockname(server, (struct sockaddr *)&addr, &len));
    assert(!listen(server, 1));
    assert(!n2t_sandbox_no_fs());
    int client = socket(AF_UNIX, SOCK_STREAM, 0);
    assert(client >= 0);
    assert(connect(client, (struct sockaddr *)&addr, len) == -1);
    assert(errno == EPERM);
}

static void prompt(void)
{
    assert(!n2t_sandbox_prompt());
    assert(!close(open(watched, O_RDONLY)));
    assert(!close(open(sibling, O_RDONLY)));
    denied(watched, O_WRONLY);
    denied("/tmp", O_RDONLY | O_DIRECTORY);
    network_denied();
    assert(!n2t_sandbox_no_fs());
    denied(watched, O_RDONLY);
}

static void watch(void)
{
    int dir = open("/tmp", O_PATH);
    assert(dir >= 0 && n2t_sandbox_readonly_fd(dir) == -EINVAL);
    int writer = open(watched, O_WRONLY);
    assert(writer >= 0);
    assert(!n2t_sandbox_prompt());
    int fd = open(watched, O_PATH);
    assert(fd >= 0 && !n2t_sandbox_readonly_fd(fd));
    assert(!close(fd));
    denied(watched, O_WRONLY);
    denied(sibling, O_RDONLY);
    assert(write(writer, "z", 1) == 1);
    fd = open(watched, O_RDONLY);
    char byte;
    assert(fd >= 0 && read(fd, &byte, 1) == 1 && byte == 'z');
}

static void unsupported(void)
{
    int before = prctl(PR_GET_NO_NEW_PRIVS, 0, 0, 0, 0);
    assert(!n2t_sandbox_prompt());
    assert(!n2t_sandbox_no_fs());
    assert(prctl(PR_GET_NO_NEW_PRIVS, 0, 0, 0, 0) == before);
    assert(!close(open("/tmp", O_RDONLY | O_DIRECTORY)));
}
#endif

int main(void)
{
#ifdef N2T_HAVE_LANDLOCK
    abi = syscall(__NR_landlock_create_ruleset, NULL, 0, LANDLOCK_CREATE_RULESET_VERSION);
    if (abi < 0) {
        assert(errno == ENOSYS || errno == EOPNOTSUPP);
        isolated(unsupported);
        puts("Landlock unavailable");
        return 0;
    }
    assert(!close(mkstemp(watched)));
    assert(!close(mkstemp(sibling)));
    isolated(strict);
    isolated(prompt);
    isolated(watch);
    if (abi >= 6)
        isolated(abstract_socket);
    assert(!unlink(watched));
    assert(!unlink(sibling));
    printf("Landlock ABI %d passed\n", abi);
#else
    assert(!n2t_sandbox_prompt());
    assert(!n2t_sandbox_no_fs());
#endif
    return 0;
}
