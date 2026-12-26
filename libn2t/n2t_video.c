#define _GNU_SOURCE
#include "n2t_video.h"
#ifdef __linux__
#include "n2t_video_internal.h"
#include "n2t_fd_internal.h"
#include <errno.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <limits.h>
#include <signal.h>
#include <pthread.h>
#include <sys/eventfd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

struct n2t_video {
    int pidfd;
    int fd;
    void *map;
    int64_t deadline;
    unsigned expected, formats, upload, colorspace;
};

static int64_t now_ms(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

/* Reserve a waiter before fork so resource exhaustion cannot strand a child. */
static void *reap_video(void *arg)
{
    int fd = (intptr_t)arg;
    pthread_detach(pthread_self());
    eventfd_t value;
    int rc;
    do {
        rc = eventfd_read(fd, &value);
    } while (rc && errno == EINTR);
    close(fd);
    if (!rc && value > 1)
        while (waitpid((pid_t)(value - 1), NULL, 0) < 0 && errno == EINTR) {}
    return NULL;
}

static void shutdown_video(n2t_video *v)
{
    if (v->map) {
        close(v->fd);
#ifdef SYS_pidfd_send_signal
        /* The waiter may already have collected the child and released its PID. */
        syscall(SYS_pidfd_send_signal, v->pidfd, SIGKILL, NULL, 0);
#endif
        close(v->pidfd);
        munmap(v->map, VIDEO_CAPACITY);
    }
    *v = (n2t_video){.fd = -1};
}

void n2t_video_stop(n2t_video *v)
{
    if (v) shutdown_video(v);
    free(v);
}

static int trusted(const struct stat *st)
{
    return (!st->st_uid || st->st_uid == geteuid()) && !(st->st_mode & 0022);
}

static int trusted_dir(int parent, const char *name)
{
    struct stat st;
    int fd = openat(parent, name, O_PATH | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (fd >= 0 && (fstat(fd, &st) || !trusted(&st))) {
        close(fd);
        return -1;
    }
    return fd;
}

/* Walk up from the executable, including the SDL viewer's plugins/ directory. */
static int cached_helper(int dir, const char *path)
{
    const char *layout = strstr(path, "/n2t/");
    while (layout && fnmatch("/n2t/bin/*", layout, FNM_PATHNAME) &&
           fnmatch("/n2t/bin/*/plugins", layout, FNM_PATHNAME) &&
           fnmatch("/n2t/.source.*/*/build", layout, FNM_PATHNAME) &&
           fnmatch("/n2t/.source.*/*/build/plugins", layout, FNM_PATHNAME))
        layout = strstr(layout + 1, "/n2t/");
    if (layout) {
        for (const char *p = layout + 4; *p; ++p) {
            if (*p != '/') continue;
            int parent = trusted_dir(dir, "..");
            close(dir);
            if (parent < 0) return -1;
            dir = parent;
        }
        int video = trusted_dir(dir, "video-v1");
        close(dir);
        if (video < 0) return -1;
        int fd = openat(video, "n2t-video", O_PATH | O_NOFOLLOW | O_CLOEXEC);
        close(video);
        return fd;
    }
    close(dir);
    return -1;
}

int n2t_video_open_helper(char *out, size_t capacity)
{
    struct sigaction action;
    if (sigaction(SIGCHLD, NULL, &action) || action.sa_handler != SIG_DFL || (action.sa_flags & SA_NOCLDWAIT))
        return -1;

    char path[PATH_MAX];
    ssize_t n = readlink("/proc/self/exe", path, sizeof(path));
    if (n <= 0 || (size_t)n >= sizeof(path)) return -1;
    path[n] = 0;
    char *base = strrchr(path, '/');
    if (!base) return -1;
    if (base == path) base++;
    *base = 0;

    struct stat st;
    int dir = trusted_dir(AT_FDCWD, path);
    if (dir < 0) return -1;
    int fd = openat(dir, "n2t-video", O_PATH | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0 && errno == ENOENT)
        fd = cached_helper(dir, path);
    else
        close(dir);
    if (fd < 0) return -1;
    snprintf(path, sizeof(path), "/proc/self/fd/%d", fd);
    if (fstat(fd, &st) || !S_ISREG(st.st_mode) || !trusted(&st) || access(path, X_OK)) {
        close(fd);
        return -1;
    }
    if (out) {
        n = readlink(path, out, capacity);
        if (n <= 0 || (size_t)n >= capacity) {
            close(fd);
            return -1;
        }
        out[n] = 0;
    }
    return fd;
}

int n2t_video_available(void)
{
    int fd = n2t_video_open_helper(NULL, 0);
    if (fd < 0) return 0;
    close(fd);
    return 1;
}

static int parse_fd(const char *s)
{
    if (*s < '0' || *s > '9') return -1;
    unsigned value = 0;
    for (; *s; ++s) {
        if (*s < '0' || *s > '9' || value > (unsigned)(INT_MAX - 9) / 10) return -1;
        value = value * 10 + (unsigned)(*s - '0');
    }
    return (int)value;
}

static int cloexec_from_six(void)
{
#if defined(SYS_close_range) && !defined(N2T_VIDEO_NO_CLOSE_RANGE)
    if (!syscall(SYS_close_range, 6u, ~0u, 0))
        return 0;
    if (errno != ENOSYS && errno != EPERM && errno != EINVAL)
        return -1;
#endif
#ifdef SYS_getdents64
    int dir = open("/proc/self/fd", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (dir >= 0) {
        char buf[4096];
        for (;;) {
            long n = syscall(SYS_getdents64, dir, buf, sizeof buf);
            if (n < 0) {
                if (errno == EINTR) continue;
                close(dir);
                return -1;
            }
            if (!n) break;
            for (long off = 0; off < n;) {
                if (n - off < 20) {
                    close(dir);
                    return -1;
                }
                unsigned short reclen;
                memcpy(&reclen, buf + off + 16, sizeof reclen);
                if (reclen < 20 || off + reclen > n) {
                    close(dir);
                    return -1;
                }
                const char *name = buf + off + 19;
                if (memchr(name, 0, reclen - 19)) {
                    int fd = parse_fd(name);
                    if (fd >= 6 && fd != dir && fcntl(fd, F_SETFD, FD_CLOEXEC) < 0 && errno != EBADF) {
                        close(dir);
                        return -1;
                    }
                }
                off += reclen;
            }
        }
        close(dir);
        return 0;
    }
#endif
    /* A lowered RLIMIT_NOFILE can leave open descriptors above the current limit. */
    return -1;
}

int n2t_video_reset(n2t_video *v)
{
    shutdown_video(v);
    int helper = n2t_video_open_helper(NULL, 0);
    if (helper < 0) return -1;
    int pair[2];
    if (socketpair(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC | SOCK_NONBLOCK, 0, pair)) {
        close(helper);
        return -1;
    }
    int mem = n2t_memfd_create("n2t-video", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    if (mem < 0 || ftruncate(mem, VIDEO_CAPACITY) ||
        fcntl(mem, F_ADD_SEALS, F_SEAL_GROW | F_SEAL_SHRINK | F_SEAL_SEAL))
        goto fail;
    void *map = mmap(NULL, VIDEO_CAPACITY, PROT_READ | PROT_WRITE, MAP_SHARED, mem, 0);
    if (map == MAP_FAILED) goto fail;
    int ready = eventfd(0, EFD_CLOEXEC);
    pthread_t waiter;
    if (ready < 0 || pthread_create(&waiter, NULL, reap_video, (void *)(intptr_t)ready)) {
        if (ready >= 0) close(ready);
        munmap(map, VIDEO_CAPACITY);
        goto fail;
    }
    const char *rgb = getenv("N2T_NVENC_RGB");
    char *env[] = {rgb && !strcmp(rgb, "1") ? "N2T_NVENC_RGB=1" : NULL, NULL};
    pid_t parent = getpid();
    pid_t pid = fork();
    if (!pid) {
        /* Reserve fd 5 for the pinned ELF, even with closed standard fds. */
        int exe = fcntl(helper, F_DUPFD_CLOEXEC, 5);
        int sock = fcntl(pair[1], F_DUPFD_CLOEXEC, 5);
        int shm = fcntl(mem, F_DUPFD_CLOEXEC, 5);
        int null = open("/dev/null", O_RDWR);
        if (prctl(PR_SET_PDEATHSIG, SIGKILL) || getppid() != parent || null < 0 || dup2(null, 0) < 0 ||
            dup2(null, 1) < 0 || dup2(null, 2) < 0 || dup2(sock, VIDEO_SOCKET) < 0 ||
            dup2(shm, VIDEO_MEMORY) < 0 || (exe != 5 && dup3(exe, 5, O_CLOEXEC) < 0) ||
            cloexec_from_six())
            _exit(126);
        /* /proc/self/exe still resolves to the helper for private $ORIGIN libraries. */
#if defined(SYS_execveat) && defined(AT_EMPTY_PATH)
        syscall(SYS_execveat, 5, "", (char *[]){"./n2t-video", NULL}, env, AT_EMPTY_PATH);
        if (errno == ENOSYS)
#endif
#ifdef __ANDROID__
            execve("/proc/self/fd/5", (char *[]){"./n2t-video", NULL}, env);
#else
            fexecve(5, (char *[]){"./n2t-video", NULL}, env);
#endif
        _exit(127);
    }
    int pidfd = -1;
#if defined(SYS_pidfd_open) && defined(SYS_pidfd_send_signal)
    if (pid > 0) pidfd = syscall(SYS_pidfd_open, pid, 0);
#endif
    if (pid > 0 && pidfd < 0) kill(pid, SIGKILL);
    while (eventfd_write(ready, pid > 0 ? (eventfd_t)pid + 1 : 1) && errno == EINTR) {}
    if (pidfd < 0) {
        munmap(map, VIDEO_CAPACITY);
        goto fail;
    }
    close(helper);
    close(mem);
    close(pair[1]);
    *v = (n2t_video){.pidfd = pidfd, .fd = pair[0], .map = map};
    return 0;
fail:
    close(helper);
    if (mem >= 0) close(mem);
    close(pair[0]);
    close(pair[1]);
    return -1;
}

n2t_video *n2t_video_start(void)
{
    n2t_video *v = calloc(1, sizeof(*v));
    if (v && n2t_video_reset(v)) {
        free(v);
        return NULL;
    }
    return v;
}

int n2t_video_fd(const n2t_video *v) { return v->fd; }

enum backend n2t_video_backend(const n2t_video *v)
{
    return v && v->map ? ((const uint8_t *)v->map)[VIDEO_BACKEND_OFFSET] : UNKNOWN;
}

const char *n2t_video_backend_name(const n2t_video *codec)
{
    static const char *names[] = {"unknown", "nvidia", "vaapi", "software"};
    unsigned backend = n2t_video_backend(codec);
    return names[backend <= SOFTWARE ? backend : UNKNOWN];
}

void n2t_video_stage(const char *event, uint32_t stream, uint64_t sequence)
{
    const char *enabled = getenv("N2T_VIDEO_STAGES");
    if (!enabled || strcmp(enabled, "1")) return;
    struct timespec now;
    if (clock_gettime(CLOCK_MONOTONIC, &now)) return;
    fprintf(stderr, "n2t-stage %s %u %llu %llu\n", event, stream,
            (unsigned long long)sequence, now.tv_sec * 1000000000ULL + now.tv_nsec);
}

int n2t_video_trace_enabled(void)
{
    const char *enabled = getenv("N2T_VIDEO_TRACE");
    return enabled && !strcmp(enabled, "1");
}

void n2t_video_trace(const char *event, uint32_t stream, uint64_t sequence, uint64_t base,
                     const n2t_video *codec)
{
    if (!n2t_video_trace_enabled()) return;
    fprintf(stderr, "n2t-video %s %u %llu %s %llu %s\n", event, stream,
            (unsigned long long)sequence, !strcmp(event, "exact") ? "exact" : base ? "P" : "IDR",
            (unsigned long long)base, codec ? n2t_video_backend_name(codec) : "-");
}

int n2t_video_opaque(const void *data, size_t bytes)
{
    if (!data || !bytes || bytes % 4) return 0;
    const uint8_t *p = data;
    for (size_t i = 3; i < bytes; i += 4)
        if (p[i] != 255) return 0;
    return 1;
}

enum backend n2t_video_decoder(unsigned width, unsigned height)
{
    if (width != 1920 || height != 1080) return NVIDIA;
    const char *hint = getenv("N2T_VIDEO_DECODER");
    if (hint && !strcmp(hint, "vaapi")) return VA;
    if (hint && !strcmp(hint, "software")) return SOFTWARE;
    return NVIDIA;
}

static int begin(n2t_video *v, struct video_job j, const void *data, size_t bytes, unsigned formats)
{
    if (!v->map || v->deadline || !data || bytes != j.bytes || !video_valid(j)) return -1;
    if (j.decode) memmove(v->map, data, bytes);
    else if (!video_copy_opaque(v->map, data, bytes)) return -1;
    v->formats = formats;
    v->upload = 0;
    v->colorspace = N2T_VIDEO_BT601_LIMITED;
    if (j.decode) {
        uint8_t *map = v->map;
        map[VIDEO_BACKEND_OFFSET] = VIDEO_REQUEST | formats;
        map[VIDEO_HINT_OFFSET] = n2t_video_decoder(j.width, j.height);
    } else ((uint8_t *)v->map)[VIDEO_RGB_OFFSET] = 0;
    if (video_send(v->fd, &j, sizeof(j)) != sizeof(j)) {
        shutdown_video(v);
        return -1;
    }
    v->expected = j.decode ? j.width * j.height * 4 : 0;
    v->deadline = now_ms() + 3000;
    return 0;
}

int n2t_video_is_idr(const n2t_video *v)
{
    return ((const uint8_t *)v->map)[VIDEO_BACKEND_OFFSET + 1];
}

int n2t_video_encode_frame(n2t_video *v, unsigned w, unsigned h, unsigned fmt, const void *data,
                           size_t bytes, int predict)
{
    return begin(v, (struct video_job){w, h, fmt, 0, bytes, !!predict}, data, bytes, 0);
}

int n2t_video_decode_frame(n2t_video *v, unsigned w, unsigned h, unsigned fmt, const void *data,
                           size_t bytes, int predict)
{
    return begin(v, (struct video_job){w, h, fmt, 1, bytes, !!predict}, data, bytes, 0);
}

int n2t_video_decode_upload(n2t_video *v, unsigned w, unsigned h, unsigned formats, const void *data,
                            size_t bytes, int predict)
{
    if (formats & ~VIDEO_FORMATS) return -1;
    struct video_job j = {w, h, N2T_PIXEL_FORMAT_RGBA8, 1, bytes, !!predict};
    return begin(v, j, data, bytes, formats);
}

unsigned n2t_video_upload_format(const n2t_video *v)
{
    return v->upload;
}

unsigned n2t_video_upload_colorspace(const n2t_video *v)
{
    return v->colorspace;
}

int n2t_video_encode(n2t_video *v, unsigned w, unsigned h, unsigned fmt, const void *data, size_t bytes)
{
    return n2t_video_encode_frame(v, w, h, fmt, data, bytes, 0);
}

int n2t_video_decode(n2t_video *v, unsigned w, unsigned h, unsigned fmt, const void *data, size_t bytes)
{
    return n2t_video_decode_frame(v, w, h, fmt, data, bytes, 0);
}

int n2t_video_finish(n2t_video *v, const void **data, size_t *bytes)
{
    if (!v->deadline || !data || !bytes) return -1;
    unsigned size;
    ssize_t n = recv(v->fd, &size, sizeof(size), MSG_TRUNC);
    if (now_ms() >= v->deadline) goto invalid;
    if (n < 0 && (errno == EAGAIN || errno == EINTR)) return 0;
    if (n != sizeof(size)) goto invalid;
    if (size && v->expected) {
        unsigned tag = ((uint8_t *)v->map)[VIDEO_HINT_OFFSET];
        if ((tag & VIDEO_REPLY) && !(tag & ~(VIDEO_REPLY | VIDEO_FORMATS | VIDEO_COLORSPACE_MASK))) {
            unsigned fmt = tag & VIDEO_FORMATS;
            if (fmt != N2T_VIDEO_NV12 && fmt != N2T_VIDEO_IYUV) goto invalid;
            v->upload = fmt;
            v->colorspace = (tag & VIDEO_COLORSPACE_MASK) >> VIDEO_COLORSPACE_SHIFT;
            if (!(v->formats & v->upload)) goto invalid;
            v->expected = v->expected / 8 * 3;
        } else if (tag < NVIDIA || tag > SOFTWARE) goto invalid;
        if (size != v->expected) goto invalid;
    } else if (size > N2T_MAX_PAYLOAD_LEN) goto invalid;
    v->deadline = 0;
    if (!size) return -1;
    if (!v->expected) {
        const char *stages = getenv("N2T_VIDEO_STAGES");
        if (stages && !strcmp(stages, "1")) {
            unsigned rgb = ((uint8_t *)v->map)[VIDEO_RGB_OFFSET];
            fprintf(stderr, "n2t-encoder %s %s\n", n2t_video_backend_name(v),
                    rgb == N2T_PIXEL_FORMAT_RGBA8 ? "rgba" : rgb == N2T_PIXEL_FORMAT_BGRA8 ? "bgra" :
                    n2t_video_backend(v) == VA ? "nv12" : "yuv420p");
        }
    }
    *data = v->map;
    *bytes = size;
    return 1;

invalid:
    shutdown_video(v);
    return -1;
}
#endif
