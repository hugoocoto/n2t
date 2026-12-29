#define _GNU_SOURCE
#include <drm_fourcc.h>
#include <stdbool.h>
#include <stdint.h>

static bool plane_fits(uint32_t offset, uint32_t stride, uint64_t modifier, int plane, int w, int h, uint64_t size) {
    uint64_t end = (uint64_t)offset + stride;
    if (!plane && (modifier == DRM_FORMAT_MOD_LINEAR || modifier == DRM_FORMAT_MOD_INVALID)) {
        if (stride < (uint32_t)w * 4) return false;
        end = offset + (uint64_t)stride * (h - 1) + w * 4;
    }
    return !size || end <= size;
}

#ifndef N2T_WL_TEST_PLANE
#include "wl_dmabuf.h"
#include "n2t_log.h"
#include "linux-dmabuf-v1-protocol.h"
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES2/gl2.h>
#include <GLES2/gl2ext.h>
#include <inttypes.h>
#include <errno.h>
#include <fcntl.h>
#include <gbm.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <wayland-server-protocol.h>

typedef struct wl_client Client;
typedef struct wl_resource Resource;
typedef struct {
    uint32_t format, pad;
    uint64_t modifier;
} Format;

struct n2t_wl_dmabuf {
    int fd, table;
    dev_t device;
    struct gbm_device *gbm;
    EGLDisplay dpy;
    EGLContext context;
    PFNEGLCREATEIMAGEKHRPROC create;
    PFNEGLDESTROYIMAGEKHRPROC destroy;
    PFNGLEGLIMAGETARGETTEXTURE2DOESPROC target;
    PFNEGLEXPORTDMABUFIMAGEQUERYMESAPROC query;
    PFNEGLEXPORTDMABUFIMAGEMESAPROC share;
    n2t_wl_buffer *slot;
    GLuint export_texture, export_fbo;
    /* The GLES2 extension header declares the same signature as the ES 3 core call. */
    PFNGLBLITFRAMEBUFFERNVPROC blit;
    EGLImageKHR export_image;
    GLuint texture, fbo;
    struct wl_array formats, indices;
};

typedef struct {
    int fd;
    uint32_t offset, stride;
    uint64_t modifier;
} Plane;

typedef struct n2t_wl_buffer {
    unsigned refs;
    n2t_wl_dmabuf *ctx;
    int w, h, count;
    uint32_t format, flags;
    Plane planes[4];
} Buffer;

static void destroy(Client *client, Resource *r) {
    (void)client;
    wl_resource_destroy(r);
}

static const struct wl_buffer_interface buffer_impl = {.destroy = destroy};

Buffer *n2t_wl_dmabuf_ref(Resource *r) {
    Buffer *b = wl_resource_get_user_data(r);
    b->refs++;
    return b;
}

static void free_buffer(Resource *r) {
    n2t_wl_dmabuf_unref(wl_resource_get_user_data(r));
}

void n2t_wl_dmabuf_unref(Buffer *b) {
    if (!b || --b->refs) return;
    for (int i = 0; i < 4; i++)
        if (b->planes[i].fd >= 0) close(b->planes[i].fd);
    free(b);
}

bool n2t_wl_dmabuf_is_buffer(Resource *r) {
    return r && wl_resource_instance_of(r, &wl_buffer_interface, &buffer_impl);
}

void n2t_wl_dmabuf_size(Resource *r, int *w, int *h) {
    Buffer *b = wl_resource_get_user_data(r);
    *w = b->w;
    *h = b->h;
}

static EGLImageKHR import(Buffer *b) {
    static const EGLint fd_key[] = {EGL_DMA_BUF_PLANE0_FD_EXT, EGL_DMA_BUF_PLANE1_FD_EXT,
                                    EGL_DMA_BUF_PLANE2_FD_EXT, EGL_DMA_BUF_PLANE3_FD_EXT};
    EGLint attrs[6 + 4 * 10 + 1] = {EGL_WIDTH, b->w, EGL_HEIGHT, b->h, EGL_LINUX_DRM_FOURCC_EXT, b->format};
    int n = 6;
    for (int i = 0; i < b->count; i++) {
        Plane p = b->planes[i];
        attrs[n++] = fd_key[i];
        attrs[n++] = p.fd;
        attrs[n++] = fd_key[i] + 1;
        attrs[n++] = p.offset;
        attrs[n++] = fd_key[i] + 2;
        attrs[n++] = p.stride;
        if (p.modifier != DRM_FORMAT_MOD_INVALID) {
            attrs[n++] = EGL_DMA_BUF_PLANE0_MODIFIER_LO_EXT + 2 * i;
            attrs[n++] = p.modifier;
            attrs[n++] = EGL_DMA_BUF_PLANE0_MODIFIER_HI_EXT + 2 * i;
            attrs[n++] = p.modifier >> 32;
        }
    }
    attrs[n] = EGL_NONE;
    EGLImageKHR image = b->ctx->create(b->ctx->dpy, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, NULL, attrs);
    if (!image) {
        EGLint error = eglGetError();
        n2t_log_msg(N2T_LOG_ERROR, "DMA-BUF EGL import failed format=0x%08x modifier=0x%016" PRIx64 " %dx%d error=0x%x",
                    b->format, b->planes[0].modifier, b->w, b->h, error);
        fprintf(stderr, "n2t-wl: EGL import failed format=0x%08x modifier=0x%016" PRIx64 " %dx%d error=0x%x\n",
                b->format, b->planes[0].modifier, b->w, b->h, error);
    }
    return image;
}

static void detach(n2t_wl_dmabuf *ctx, EGLImageKHR image) {
    // Drop the texture's reference before releasing the client buffer.
    glBindTexture(GL_TEXTURE_2D, ctx->texture);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 0, 0, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    ctx->destroy(ctx->dpy, image);
}

static EGLImageKHR attach(Buffer *b) {
    n2t_wl_dmabuf *ctx = b->ctx;
    EGLImageKHR image = import(b);
    if (!image) return EGL_NO_IMAGE_KHR;
    ctx->target(GL_TEXTURE_2D, image);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, ctx->texture, 0);
    if (glGetError() == GL_NO_ERROR && glCheckFramebufferStatus(GL_FRAMEBUFFER) == GL_FRAMEBUFFER_COMPLETE)
        return image;
    detach(ctx, image);
    return EGL_NO_IMAGE_KHR;
}

int n2t_wl_dmabuf_read(n2t_wl_dmabuf *ctx, Buffer *b, int x, int y, int w, int h,
                       uint32_t *dst, int stride, bool *opaque) {
    if (!ctx || !b || !dst || stride < w) return -EINVAL;
    if (b->ctx != ctx || x < 0 || y < 0 || w <= 0 || h <= 0 || x > b->w - w || y > b->h - h)
        return -EINVAL;
    bool flip = b->flags & ZWP_LINUX_BUFFER_PARAMS_V1_FLAGS_Y_INVERT;
    bool rgb = b->format == DRM_FORMAT_XRGB8888 || b->format == DRM_FORMAT_XBGR8888;
    if (opaque) *opaque = rgb;
    uint32_t *tmp = flip || stride != w ? malloc((size_t)w * h * 4) : dst;
    if (!tmp) return -ENOMEM;
    int rc = -EIO;
    EGLImageKHR image = attach(b);
    if (image) {
        glReadPixels(x, flip ? b->h - y - h : y, w, h, GL_RGBA, GL_UNSIGNED_BYTE, tmp);
        if (glGetError() == GL_NO_ERROR) rc = 0;
        detach(ctx, image);
    }
    if (!rc && (tmp != dst || rgb)) {
        for (int j = 0; j < h; j++) {
            uint32_t *row = dst + (size_t)j * stride;
            if (tmp != dst) memcpy(row, tmp + (flip ? h - 1 - j : j) * w, w * 4);
            if (rgb)
                for (int i = 0; i < w; i++) row[i] |= 0xff000000;
        }
    }
    if (tmp != dst) free(tmp);
    return rc;
}

void n2t_wl_dmabuf_retire(n2t_wl_dmabuf *ctx) {
    if (!ctx) return;
    if (ctx->export_image) ctx->destroy(ctx->dpy, ctx->export_image);
    if (ctx->export_fbo) glDeleteFramebuffers(1, &ctx->export_fbo);
    ctx->export_fbo = 0;
    if (ctx->export_texture) glDeleteTextures(1, &ctx->export_texture);
    n2t_wl_dmabuf_unref(ctx->slot);
    ctx->export_image = EGL_NO_IMAGE_KHR;
    ctx->export_texture = 0;
    ctx->slot = NULL;
}

/* Export only bridge-owned storage. Retain the fd for a later CPU repaint. */
static bool allocate_slot(n2t_wl_dmabuf *ctx, int w, int h) {
    if (!ctx->query || !ctx->share) return false;
    Buffer *slot = calloc(1, sizeof *slot);
    if (!slot) return false;
    ctx->slot = slot;
    slot->refs = 1;
    slot->ctx = ctx;
    slot->w = w;
    slot->h = h;
    for (int i = 0; i < 4; i++) slot->planes[i].fd = -1;
    glGenTextures(1, &ctx->export_texture);
    if (!ctx->export_texture) return false;
    glBindTexture(GL_TEXTURE_2D, ctx->export_texture);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    glBindTexture(GL_TEXTURE_2D, ctx->texture);
    if (glGetError() != GL_NO_ERROR) return false;
    ctx->export_image = ctx->create(ctx->dpy, ctx->context, EGL_GL_TEXTURE_2D_KHR,
                                    (EGLClientBuffer)(uintptr_t)ctx->export_texture, NULL);
    EGLuint64KHR mods[4];
    int format, fd, stride, offset;
    if (!ctx->export_image || !ctx->query(ctx->dpy, ctx->export_image, &format, &slot->count, mods) ||
        format != DRM_FORMAT_ABGR8888 || slot->count != 1 ||
        !ctx->share(ctx->dpy, ctx->export_image, &fd, &stride, &offset)) return false;
    slot->format = format;
    slot->planes[0] = (Plane){fd, offset, stride, mods[0]};
    if (fd < 0 || stride < w * 4 || offset < 0 || mods[0] == DRM_FORMAT_MOD_INVALID ||
        fcntl(fd, F_SETFD, FD_CLOEXEC)) return false;
    /* A paused app may leave only this copy for the next spectator. */
    EGLImageKHR probe = attach(slot);
    if (!probe) return false;
    detach(ctx, probe);
    return true;
}

bool n2t_wl_dmabuf_probe_export(n2t_wl_dmabuf *ctx) {
    bool ok = allocate_slot(ctx, 64, 64);
    n2t_wl_dmabuf_retire(ctx);
    return ok;
}

int n2t_wl_dmabuf_copy(Buffer *source, n2t_gpu_frame *frame, Buffer **retained,
                       n2t_wl_gpu_trace *trace) {
    if (trace) trace->start = n2t_gpu_now_ns();
    n2t_wl_dmabuf *ctx = source->ctx;
    if (source->flags) return -ENOTSUP;
    if (!ctx->slot && !allocate_slot(ctx, source->w, source->h)) {
        n2t_wl_dmabuf_retire(ctx);
        return -ENOTSUP;
    }
    Buffer *slot = ctx->slot;
    if (slot->refs != 1 || slot->w != source->w || slot->h != source->h) return -EBUSY;
    EGLImageKHR image = attach(source);
    if (!image) return -EIO;
    glBindTexture(GL_TEXTURE_2D, ctx->export_texture);
    /* Some drivers reject RGB to RGBA texture copies when the source has no alpha. */
    GLint alpha = 0;
    if (ctx->blit) glGetIntegerv(GL_ALPHA_BITS, &alpha);
    if (ctx->blit && !alpha) {
        if (!ctx->export_fbo) glGenFramebuffers(1, &ctx->export_fbo);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER_NV, ctx->export_fbo);
        glFramebufferTexture2D(GL_DRAW_FRAMEBUFFER_NV, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, ctx->export_texture, 0);
        if (glCheckFramebufferStatus(GL_DRAW_FRAMEBUFFER_NV) == GL_FRAMEBUFFER_COMPLETE)
            ctx->blit(0, 0, slot->w, slot->h, 0, 0, slot->w, slot->h, GL_COLOR_BUFFER_BIT, GL_NEAREST);
        else {
            glBindFramebuffer(GL_FRAMEBUFFER, ctx->fbo);
            detach(ctx, image);
            return -EIO;
        }
        glBindFramebuffer(GL_FRAMEBUFFER, ctx->fbo);
    } else {
        glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 0, 0, slot->w, slot->h);
    }
    if (source->format == DRM_FORMAT_XRGB8888 || source->format == DRM_FORMAT_XBGR8888) {
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, ctx->export_texture, 0);
        glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_TRUE);
        glClearColor(0, 0, 0, 1);
        glClear(GL_COLOR_BUFFER_BIT);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, 0, 0);
    }
    if (trace) trace->finish = n2t_gpu_now_ns();
    glFinish();
    if (trace) trace->done = n2t_gpu_now_ns();
    detach(ctx, image);
    if (glGetError() != GL_NO_ERROR) return -EIO;
    frame->format = slot->format;
    frame->stride = slot->planes[0].stride;
    frame->offset = slot->planes[0].offset;
    frame->modifier = slot->planes[0].modifier;
    slot->refs++;
    *retained = slot;
    return slot->planes[0].fd;
}

#define PARAM_ERROR(code) do { \
    n2t_log_msg(N2T_LOG_WARN, "Wayland DMA-BUF protocol error: " #code); \
    wl_resource_post_error(r, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_##code, #code); \
} while (0)

static void add(Client *client, Resource *r, int fd, uint32_t index, uint32_t offset, uint32_t stride,
                uint32_t hi, uint32_t lo) {
    (void)client;
    Buffer *b = wl_resource_get_user_data(r);
    if (!b) PARAM_ERROR(ALREADY_USED);
    else if (index >= 4) PARAM_ERROR(PLANE_IDX);
    else if (b->planes[index].fd >= 0) PARAM_ERROR(PLANE_SET);
    else if (!stride || stride > INT32_MAX || offset > INT32_MAX) PARAM_ERROR(OUT_OF_BOUNDS);
    else {
        b->planes[index] = (Plane){fd, offset, stride, (uint64_t)hi << 32 | lo};
        b->count++;
        return;
    }
    close(fd);
}

static bool supported(n2t_wl_dmabuf *ctx, uint32_t format, uint64_t modifier) {
    Format *f;
    wl_array_for_each(f, &ctx->formats)
        if (f->format == format && f->modifier == modifier) return true;
    return false;
}

static void create_immed(Client *client, Resource *r, uint32_t id, int32_t w, int32_t h,
                         uint32_t format, uint32_t flags) {
    Buffer *b = wl_resource_get_user_data(r);
    if (!b) { PARAM_ERROR(ALREADY_USED); return; }
    if (!extent(w, h)) {
        PARAM_ERROR(INVALID_DIMENSIONS);
        return;
    }
    if (!b->count || (b->count > 1 && b->planes[0].modifier == DRM_FORMAT_MOD_LINEAR)) {
        PARAM_ERROR(INCOMPLETE);
        return;
    }
    for (int i = 0; i < b->count; i++) {
        Plane p = b->planes[i];
        if (p.fd < 0) { PARAM_ERROR(INCOMPLETE); return; }
        if (!supported(b->ctx, format, p.modifier)) { PARAM_ERROR(INVALID_FORMAT); return; }
        struct stat st;
        if (fstat(p.fd, &st) || !plane_fits(p.offset, p.stride, p.modifier, i, w, h, st.st_size)) {
            PARAM_ERROR(OUT_OF_BOUNDS);
            return;
        }
    }
    b->w = w;
    b->h = h;
    b->format = format;
    b->flags = flags;
    EGLImageKHR image = EGL_NO_IMAGE_KHR;
    if (flags & ~ZWP_LINUX_BUFFER_PARAMS_V1_FLAGS_Y_INVERT)
        n2t_log_msg(N2T_LOG_WARN, "DMA-BUF import rejected flags=0x%x", flags);
    else image = import(b);
    if (!image) {
        if (id) PARAM_ERROR(INVALID_WL_BUFFER);
        else zwp_linux_buffer_params_v1_send_failed(r);
        free_buffer(r);
        wl_resource_set_user_data(r, NULL);
        return;
    }
    b->ctx->destroy(b->ctx->dpy, image);
    Resource *buffer = wl_resource_create(client, &wl_buffer_interface, 1, id);
    if (!buffer) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(buffer, &buffer_impl, b, free_buffer);
    wl_resource_set_user_data(r, NULL);
    if (!id) zwp_linux_buffer_params_v1_send_created(r, buffer);
}

static void create(Client *client, Resource *r, int32_t w, int32_t h, uint32_t format, uint32_t flags) {
    create_immed(client, r, 0, w, h, format, flags);
}

static void create_params(Client *client, Resource *r, uint32_t id) {
    static const struct zwp_linux_buffer_params_v1_interface impl = {
        .destroy = destroy, .add = add, .create = create, .create_immed = create_immed};
    Buffer *b = calloc(1, sizeof *b);
    if (!b) { wl_client_post_no_memory(client); return; }
    Resource *params = wl_resource_create(client, &zwp_linux_buffer_params_v1_interface, wl_resource_get_version(r), id);
    if (!params) { free(b); wl_client_post_no_memory(client); return; }
    b->refs = 1;
    b->ctx = wl_resource_get_user_data(r);
    for (int i = 0; i < 4; i++) b->planes[i].fd = -1;
    wl_resource_set_implementation(params, &impl, b, free_buffer);
}

static void feedback(Client *client, Resource *r, uint32_t id) {
    static const struct zwp_linux_dmabuf_feedback_v1_interface impl = {.destroy = destroy};
    n2t_wl_dmabuf *ctx = wl_resource_get_user_data(r);
    Resource *f = wl_resource_create(client, &zwp_linux_dmabuf_feedback_v1_interface, 4, id);
    if (!f) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(f, &impl, NULL, NULL);
    struct wl_array device = {.size = sizeof ctx->device, .data = &ctx->device};
    zwp_linux_dmabuf_feedback_v1_send_format_table(f, ctx->table, ctx->formats.size);
    zwp_linux_dmabuf_feedback_v1_send_main_device(f, &device);
    zwp_linux_dmabuf_feedback_v1_send_tranche_target_device(f, &device);
    zwp_linux_dmabuf_feedback_v1_send_tranche_flags(f, 0);
    zwp_linux_dmabuf_feedback_v1_send_tranche_formats(f, &ctx->indices);
    zwp_linux_dmabuf_feedback_v1_send_tranche_done(f);
    zwp_linux_dmabuf_feedback_v1_send_done(f);
}

static void surface_feedback(Client *client, Resource *r, uint32_t id, Resource *surface) {
    (void)surface;
    feedback(client, r, id);
}

static void bind_dmabuf(Client *client, void *data, uint32_t version, uint32_t id) {
    static const struct zwp_linux_dmabuf_v1_interface impl = {
        .destroy = destroy, .create_params = create_params,
        .get_default_feedback = feedback, .get_surface_feedback = surface_feedback};
    Resource *r = wl_resource_create(client, &zwp_linux_dmabuf_v1_interface, version, id);
    if (!r) { wl_client_post_no_memory(client); return; }
    wl_resource_set_implementation(r, &impl, data, NULL);
    if (version >= 4) return;
    n2t_wl_dmabuf *ctx = data;
    Format *f;
    wl_array_for_each(f, &ctx->formats) {
        if (version == 3) zwp_linux_dmabuf_v1_send_modifier(r, f->format, f->modifier >> 32, f->modifier);
        else if (f->modifier == DRM_FORMAT_MOD_INVALID) zwp_linux_dmabuf_v1_send_format(r, f->format);
    }
}

static bool formats(n2t_wl_dmabuf *ctx) {
    PFNEGLQUERYDMABUFMODIFIERSEXTPROC query =
        (PFNEGLQUERYDMABUFMODIFIERSEXTPROC)eglGetProcAddress("eglQueryDmaBufModifiersEXT");
    if (!query) return false;
    const uint32_t codes[] = {DRM_FORMAT_XRGB8888, DRM_FORMAT_ARGB8888, DRM_FORMAT_XBGR8888, DRM_FORMAT_ABGR8888};
    for (int i = 0; i < 4; i++) {
        // shortcut: advertise up to 128 driver modifiers per format, query the count first if drivers exceed it.
        EGLuint64KHR mods[128];
        EGLBoolean external[128];
        EGLint count;
        if (!query(ctx->dpy, codes[i], 128, mods, external, &count)) continue;
        for (int j = 0; j < count; j++) {
            if (external[j] || supported(ctx, codes[i], mods[j])) continue;
            uint16_t *index = wl_array_add(&ctx->indices, sizeof *index);
            Format *f = wl_array_add(&ctx->formats, sizeof *f);
            if (!index || !f) return false;
            *index = ctx->formats.size / sizeof *f - 1;
            *f = (Format){codes[i], 0, mods[j]};
        }
    }
    ctx->table = memfd_create("dmabuf-formats", MFD_CLOEXEC | MFD_ALLOW_SEALING);
    return ctx->formats.size && ctx->table >= 0 &&
           write(ctx->table, ctx->formats.data, ctx->formats.size) == (ssize_t)ctx->formats.size &&
           !fcntl(ctx->table, F_ADD_SEALS, F_SEAL_WRITE | F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL);
}

void n2t_wl_dmabuf_destroy(n2t_wl_dmabuf *ctx) {
    if (!ctx) return;
    if (ctx->context) {
        n2t_wl_dmabuf_retire(ctx);
        if (ctx->texture) glDeleteTextures(1, &ctx->texture);
        if (ctx->fbo) glDeleteFramebuffers(1, &ctx->fbo);
        eglMakeCurrent(ctx->dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
        eglDestroyContext(ctx->dpy, ctx->context);
    }
    if (ctx->dpy) eglTerminate(ctx->dpy);
    if (ctx->gbm) gbm_device_destroy(ctx->gbm);
    close(ctx->fd);
    if (ctx->table >= 0) close(ctx->table);
    wl_array_release(&ctx->formats);
    wl_array_release(&ctx->indices);
    free(ctx);
}

static bool extension(const char *list, const char *name) {
    size_t n = strlen(name);
    const char *p = list;
    while (p && (p = strstr(p, name))) {
        if ((p == list || p[-1] == ' ') && (!p[n] || p[n] == ' ')) return true;
        p += n;
    }
    return false;
}

static bool setup(n2t_wl_dmabuf *ctx, bool gpu_link) {
    struct stat st;
    if (fstat(ctx->fd, &st)) return false;
    ctx->device = st.st_rdev;
    ctx->gbm = gbm_create_device(ctx->fd);
    if (!ctx->gbm) return false;
    ctx->dpy = eglGetPlatformDisplay(EGL_PLATFORM_GBM_KHR, ctx->gbm, NULL);
    if (!ctx->dpy || !eglInitialize(ctx->dpy, NULL, NULL) || !eglBindAPI(EGL_OPENGL_ES_API)) return false;
    const char *ext = eglQueryString(ctx->dpy, EGL_EXTENSIONS);
    if (!extension(ext, "EGL_EXT_image_dma_buf_import") ||
        !extension(ext, "EGL_EXT_image_dma_buf_import_modifiers") ||
        !extension(ext, "EGL_KHR_surfaceless_context") || !extension(ext, "EGL_KHR_no_config_context")) return false;
    if (extension(ext, "EGL_MESA_image_dma_buf_export") && extension(ext, "EGL_KHR_gl_texture_2D_image")) {
        ctx->query = (PFNEGLEXPORTDMABUFIMAGEQUERYMESAPROC)eglGetProcAddress("eglExportDMABUFImageQueryMESA");
        ctx->share = (PFNEGLEXPORTDMABUFIMAGEMESAPROC)eglGetProcAddress("eglExportDMABUFImageMESA");
    }
    EGLint attrs[] = {EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE};
    if (gpu_link) ctx->context = eglCreateContext(ctx->dpy, EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, attrs);
    if (!ctx->context) {
        attrs[1] = 2;
        ctx->context = eglCreateContext(ctx->dpy, EGL_NO_CONFIG_KHR, EGL_NO_CONTEXT, attrs);
    }
    if (!ctx->context || !eglMakeCurrent(ctx->dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, ctx->context)) return false;
    const char *version = (const char *)glGetString(GL_VERSION);
    if (version && strstr(version, "OpenGL ES 3."))
        ctx->blit = (PFNGLBLITFRAMEBUFFERNVPROC)eglGetProcAddress("glBlitFramebuffer");
    ext = (const char *)glGetString(GL_EXTENSIONS);
    ctx->create = (PFNEGLCREATEIMAGEKHRPROC)eglGetProcAddress("eglCreateImageKHR");
    ctx->destroy = (PFNEGLDESTROYIMAGEKHRPROC)eglGetProcAddress("eglDestroyImageKHR");
    ctx->target = (PFNGLEGLIMAGETARGETTEXTURE2DOESPROC)eglGetProcAddress("glEGLImageTargetTexture2DOES");
    if (!extension(ext, "GL_OES_EGL_image") || !ctx->create || !ctx->destroy || !ctx->target) return false;
    glGenTextures(1, &ctx->texture);
    glBindTexture(GL_TEXTURE_2D, ctx->texture);
    glGenFramebuffers(1, &ctx->fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, ctx->fbo);
    return glGetError() == GL_NO_ERROR && formats(ctx);
}

n2t_wl_dmabuf *n2t_wl_dmabuf_init(struct wl_display *display, bool gpu_link) {
    for (int i = 128; i <= 135; i++) {
        char path[32];
        snprintf(path, sizeof path, "/dev/dri/renderD%d", i);
        int fd = open(path, O_RDWR | O_CLOEXEC);
        if (fd < 0) continue;
        n2t_wl_dmabuf *ctx = calloc(1, sizeof *ctx);
        if (!ctx) { close(fd); return NULL; }
        ctx->fd = fd;
        ctx->table = -1;
        if (setup(ctx, gpu_link) && wl_global_create(display, &zwp_linux_dmabuf_v1_interface, 4, ctx, bind_dmabuf))
            return ctx;
        n2t_wl_dmabuf_destroy(ctx);
    }
    return NULL;
}
#endif
