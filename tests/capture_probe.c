#define _GNU_SOURCE
#include <dlfcn.h>
#include <stdlib.h>
#include <unistd.h>

#ifndef PROBE_X11
#include <time.h>
static _Thread_local int clock_fd = -1;
static typeof(&clock_gettime) real_clock;
#endif

/* Count calls in the producer only, before it execs Xvfb or the fixture app. */
static int counter;
__attribute__((constructor)) static void init(void) {
    counter = atoi(getenv("N2T_TEST_COUNTER"));
    unsetenv("LD_PRELOAD");
#ifndef PROBE_X11
    real_clock = dlsym(RTLD_NEXT, "clock_gettime");
    const char *fd = getenv("N2T_TEST_CLOCK");
    if (fd) clock_fd = atoi(fd);
#endif
}

#ifdef PROBE_X11
#include "../protocol/n2t_proto.h"
#include <X11/Xlib.h>
#include <X11/extensions/XShm.h>
#include <endian.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <sys/un.h>

static uint32_t hidden_target;

/* Local read_some() reads one header or payload at a time, possibly in fragments. */
ssize_t readv(int fd, const struct iovec *iov, int count) {
    typeof(&readv) receive = dlsym(RTLD_NEXT, "readv");
    ssize_t n = receive(fd, iov, count);
    if (n <= 0) return n;
    static int server = -1;
    if (server < 0) {
        struct sockaddr_un peer = {0};
        socklen_t len = sizeof peer;
        const char *path = getenv("N2T_TEST_SOCKET");
        if (!path || getpeername(fd, (struct sockaddr *)&peer, &len) || peer.sun_family != AF_UNIX ||
            strncmp(peer.sun_path, path, sizeof peer.sun_path)) return n;
        server = fd;
    }
    if (fd != server) return n;
    if (count != 1) abort();
    static n2t_header header;
    static size_t used, remaining;
    _Static_assert(sizeof header == N2T_HEADER_SIZE, "wire header layout");
    if (remaining) {
        if ((size_t)n > remaining) abort();
        if (le16toh(header.opcode) == N2T_OP_VISIBILITY_EVENT && le32toh(header.payload_len) == 1 &&
            !*(uint8_t *)iov->iov_base) hidden_target = le32toh(header.target_id);
        remaining -= n;
    } else {
        if ((size_t)n > sizeof header - used) abort();
        memcpy((uint8_t *)&header + used, iov->iov_base, n);
        used += n;
        if (used == sizeof header) {
            remaining = le32toh(header.payload_len);
            used = 0;
        }
    }
    return n;
}

/* The bridge drains receive() and applies visibility before polling X events. */
int XPending(Display *d) {
    typeof(&XPending) pending = dlsym(RTLD_NEXT, "XPending");
    if (hidden_target) {
        if (write(STDOUT_FILENO, &hidden_target, sizeof hidden_target) != sizeof hidden_target) abort();
        hidden_target = 0;
    }
    return pending(d);
}

Bool XShmGetImage(Display *d, Drawable w, XImage *image, int x, int y, unsigned long mask) {
    typeof(&XShmGetImage) capture = dlsym(RTLD_NEXT, "XShmGetImage");
    write(counter, "S", 1);
    return capture(d, w, image, x, y, mask);
}

XImage *XGetImage(Display *d, Drawable w, int x, int y, unsigned width, unsigned height,
                  unsigned long mask, int format) {
    typeof(&XGetImage) capture = dlsym(RTLD_NEXT, "XGetImage");
    write(counter, "X", 1);
    return capture(d, w, x, y, width, height, mask, format);
}
#else
#include <wayland-server-core.h>

/* Only the pacing fixture supplies a timestamp. The app and viewer keep real deadlines. */
int clock_gettime(clockid_t id, struct timespec *ts) {
    if (id == CLOCK_MONOTONIC && clock_fd >= 0) {
        ssize_t n = pread(clock_fd, ts, sizeof *ts, 0);
        if (n == sizeof *ts) return 0;
        if (n) abort();
    }
    typeof(&clock_gettime) gettime = real_clock ? real_clock : dlsym(RTLD_NEXT, "clock_gettime");
    return gettime(id, ts);
}

void wl_shm_buffer_begin_access(struct wl_shm_buffer *buffer) {
    typeof(&wl_shm_buffer_begin_access) access_buffer = dlsym(RTLD_NEXT, "wl_shm_buffer_begin_access");
    write(counter, "W", 1);
    access_buffer(buffer);
}

#ifdef N2T_WL_HAVE_DMABUF
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>

/* Report one lost context after the export copy, leaving real readback usable. */
static int lost;
void glFinish(void) {
    typeof(&glFinish) finish = dlsym(RTLD_NEXT, "glFinish");
    finish();
    const char *fault = getenv("N2T_TEST_CONTEXT_LOST");
    if (fault && !unlink(fault)) lost = 1;
}

GLenum glGetError(void) {
    if (lost) {
        lost = 0;
        return GL_CONTEXT_LOST_KHR;
    }
    typeof(&glGetError) error = dlsym(RTLD_NEXT, "glGetError");
    return error();
}

void glGenTextures(GLsizei count, GLuint *textures) {
    const char *fault = getenv("N2T_TEST_FAIL_TEXTURE");
    if (count == 1 && fault && !unlink(fault)) {
        *textures = 0;
        return;
    }
    typeof(&glGenTextures) generate = dlsym(RTLD_NEXT, "glGenTextures");
    generate(count, textures);
}

void glReadPixels(GLint x, GLint y, GLsizei w, GLsizei h, GLenum fmt, GLenum type, void *pixels) {
    typeof(&glReadPixels) capture = dlsym(RTLD_NEXT, "glReadPixels");
    write(counter, "G", 1);
    const char *fault = getenv("N2T_TEST_FAIL_READ");
    if (fault && !unlink(fault)) w = -1; /* One GL_INVALID_VALUE without writing pixels. */
    capture(x, y, w, h, fmt, type, pixels);
}
#endif
#endif
