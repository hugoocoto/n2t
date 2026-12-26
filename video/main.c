#include "n2t_video_internal.h"
#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext.h>
#include <libavutil/opt.h>
#include <libavutil/imgutils.h>
#include <libswscale/swscale.h>
#include <limits.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>

#ifdef N2T_BENCH_ON_DEMAND
#define GOP_LIMIT INT_MAX
#else
#define GOP_LIMIT 60
#endif

struct session {
    AVCodecContext *ctx;
    struct SwsContext *scale;
    enum backend backend;
    int64_t pts;
    unsigned frames;
    int packed;
};

static void clear(struct session *s)
{
    avcodec_free_context(&s->ctx);
    sws_freeContext(s->scale);
    s->scale = NULL;
    s->frames = 0;
}

static int retry(struct session *s, enum backend first)
{
    clear(s);
    if (s->packed) {
        s->packed = 0;
        return 1;
    }
#ifdef N2T_VIDEO_TEST_ENCODER
    (void)first;
    return 0;
#else
    enum backend next = video_next(first, s->backend);
    if (!next) return 0;
    s->backend = next;
    return 1;
#endif
}

static enum AVPixelFormat surface(AVCodecContext *ctx, const enum AVPixelFormat *formats)
{
    struct session *s = ctx->opaque;
    enum AVPixelFormat wanted = s->backend == NVIDIA ? AV_PIX_FMT_CUDA : AV_PIX_FMT_VAAPI;
    for (; *formats != AV_PIX_FMT_NONE; ++formats)
        if (*formats == wanted) return wanted;
    return AV_PIX_FMT_NONE;
}

static enum AVPixelFormat packed_format(unsigned format)
{
    if (format == N2T_PIXEL_FORMAT_RGBA8) return AV_PIX_FMT_RGBA;
    if (format == N2T_PIXEL_FORMAT_BGRA8) return AV_PIX_FMT_BGRA;
    return AV_PIX_FMT_NONE;
}

static int init(struct session *s, struct video_job j)
{
    static const char *names[] = {NULL, "h264_nvenc", "h264_vaapi", "libx264"};
    const AVCodec *codec =
        j.decode ? avcodec_find_decoder(AV_CODEC_ID_H264) : avcodec_find_encoder_by_name(names[s->backend]);
    if (!codec) return 0;
    AVCodecContext *c = s->ctx = avcodec_alloc_context3(codec);
    if (!c) return 0;
    c->width = j.width;
    c->height = j.height;
    int large = s->backend == SOFTWARE && j.width * j.height >= 1280 * 720;
    /* Frame threading would delay the only job in flight. */
    c->thread_count = large ? 4 : 1;
    if (large) c->thread_type = FF_THREAD_SLICE;
    if (j.decode) {
        c->max_pixels = (int64_t)((j.width + 63) & ~63u) * ((j.height + 63) & ~63u);
        c->err_recognition = AV_EF_EXPLODE;
        if (s->backend != SOFTWARE) {
            enum AVHWDeviceType type = s->backend == NVIDIA ? AV_HWDEVICE_TYPE_CUDA : AV_HWDEVICE_TYPE_VAAPI;
            if (av_hwdevice_ctx_create(&c->hw_device_ctx, type, NULL, NULL, 0) < 0) return 0;
            c->opaque = s;
            c->get_format = surface;
        }
    } else {
        c->time_base = (AVRational){1, 60};
        c->framerate = (AVRational){60, 1};
        c->gop_size = s->backend == VA ? 60 : GOP_LIMIT;
        c->refs = 1;
        c->max_b_frames = 0;
        c->pix_fmt = AV_PIX_FMT_YUV420P;
        if (s->backend == VA) {
            /* Intel iHD CBR repeated old pixels under pressure despite advancing PTS. */
            if (av_opt_set(c->priv_data, "rc_mode", "CQP", 0) < 0 ||
                av_opt_set_int(c->priv_data, "qp", 32, 0) < 0) return 0;
            c->pix_fmt = AV_PIX_FMT_VAAPI;
            if (av_hwdevice_ctx_create(&c->hw_device_ctx, AV_HWDEVICE_TYPE_VAAPI, NULL, NULL, 0) < 0)
                return 0;
            c->hw_frames_ctx = av_hwframe_ctx_alloc(c->hw_device_ctx);
            if (!c->hw_frames_ctx) return 0;
            AVHWFramesContext *pool = (void *)c->hw_frames_ctx->data;
            pool->format = c->pix_fmt;
            pool->sw_format = AV_PIX_FMT_NV12;
            pool->width = c->width;
            pool->height = c->height;
            if (av_hwframe_ctx_init(c->hw_frames_ctx) < 0 ||
                av_opt_set_int(c->priv_data, "async_depth", 1, 0) < 0)
                return 0;
        } else {
            c->bit_rate = c->rc_max_rate = 12000000;
            c->rc_buffer_size = 3000000;
            int nv = s->backend == NVIDIA;
            if (nv && s->packed) {
                c->pix_fmt = packed_format(j.format);
                if (c->pix_fmt == AV_PIX_FMT_NONE || av_opt_set(c->priv_data, "rgb_mode", "yuv420", 0) < 0)
                    return 0;
                /* avcodec_open2 checks the encoder's supported pixel formats. */
            }
            const char *params = "scenecut=0:repeat-headers=1";
#ifdef N2T_BENCH_ON_DEMAND
            params = "keyint=infinite:scenecut=0:intra-refresh=0:repeat-headers=1";
            if (nv && (av_opt_set_int(c->priv_data, "no-scenecut", 1, 0) < 0 ||
                       av_opt_set_int(c->priv_data, "rc-lookahead", 0, 0) < 0))
                return 0;
#endif
            if (!nv && av_opt_set(c->priv_data, "x264-params", params, 0) < 0)
                return 0;
            const char *preset = nv ? "p4" : large ? "ultrafast" : "superfast";
#if defined(N2T_VIDEO_PROFILE) && defined(N2T_BENCH_NVENC_P1)
            if (nv) preset = "p1";
#endif
            if (av_opt_set(c->priv_data, "preset", preset, 0) < 0 ||
                av_opt_set(c->priv_data, "tune", nv ? "ull" : "zerolatency", 0) < 0)
                return 0;
            if (nv && (av_opt_set_int(c->priv_data, "delay", 0, 0) < 0 ||
                       av_opt_set_int(c->priv_data, "zerolatency", 1, 0) < 0))
                return 0;
        }
    }
    return avcodec_open2(c, codec, NULL) >= 0;
}

/* Require in-band configuration before every IDR, including hardware output. */
static int access_unit(const uint8_t *p, size_t n, int idr)
{
    int sps = 0, pps = 0, slice = 0;
    for (size_t i = 3; i < n; ++i) {
        if (p[i - 3] || p[i - 2] || p[i - 1] != 1) continue;
        unsigned type = p[i] & 31;
        if (type == 7) sps = 1;
        if (type == 8) pps = 1;
        if (type >= 1 && type <= 5) {
            if (idr ? type != 5 || !sps || !pps : type != 1) return 0;
            slice = 1;
        }
    }
    return slice;
}

#ifdef N2T_VIDEO_PROFILE
#include <time.h>

static struct video_profile profile;

static struct encode_profile encode;

static uint64_t clock_ns(clockid_t clock)
{
    struct timespec t;
    if (clock_gettime(clock, &t)) abort();
    return (uint64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}
#define STAMP(field) (profile.field = clock_ns(CLOCK_MONOTONIC))
#define ENCODE_STAMP(field) (encode.field = clock_ns(CLOCK_MONOTONIC))
#else
#define ENCODE_STAMP(field) ((void)0)
#define STAMP(field) ((void)0)
#endif

static int yuv_colorspace(const AVFrame *source)
{
    unsigned cs;
    switch (source->colorspace) {
    case AVCOL_SPC_UNSPECIFIED:
    case AVCOL_SPC_BT470BG:
    case AVCOL_SPC_SMPTE170M: cs = N2T_VIDEO_BT601_LIMITED; break;
    case AVCOL_SPC_BT709: cs = N2T_VIDEO_BT709_LIMITED; break;
    default: return -1;
    }
    if (source->color_range == AVCOL_RANGE_JPEG ||
        (source->color_range == AVCOL_RANGE_UNSPECIFIED && source->format == AV_PIX_FMT_YUVJ420P))
        cs |= N2T_VIDEO_BT601_FULL;
    else if (source->color_range != AVCOL_RANGE_UNSPECIFIED && source->color_range != AVCOL_RANGE_MPEG)
        return -1;
    return (int)cs;
}

static int configure_rgb(struct SwsContext *scale, const AVFrame *source)
{
    int cs = yuv_colorspace(source);
    if (cs < 0) return -1;
    const int *coeff = sws_getCoefficients((cs & N2T_VIDEO_BT709_LIMITED) ? SWS_CS_ITU709 : SWS_CS_ITU601);
    return sws_setColorspaceDetails(scale, coeff, !!(cs & N2T_VIDEO_BT601_FULL),
                                   coeff, 1, 0, 1 << 16, 1 << 16);
}

static void keep_mapping(void *opaque, uint8_t *data)
{
    (void)opaque;
    (void)data;
}

static unsigned process(struct session *s, struct video_job j, uint8_t *map, AVFrame *cpu, AVFrame *gpu,
                        AVPacket *pkt)
{
    AVCodecContext *c = s->ctx;
    int w = j.width, h = j.height;
    enum AVPixelFormat rgb = packed_format(j.format);
    uint8_t *planes[4] = {map};
    int stride[4] = {4 * w};
    if (j.decode) {
        if (!access_unit(map, j.bytes, !j.predict)) return 0;
        if (av_new_packet(pkt, j.bytes) < 0) return 0;
        STAMP(input);
        memcpy(pkt->data, map, j.bytes);
        STAMP(copied);
        AVFrame *out = s->backend == SOFTWARE ? cpu : gpu;
        if (avcodec_send_packet(c, pkt) < 0 || avcodec_receive_frame(c, out) < 0 || out->width != w ||
            out->height != h || out->decode_error_flags ||
            out->pict_type != (j.predict ? AV_PICTURE_TYPE_P : AV_PICTURE_TYPE_I) ||
            !!(out->flags & AV_FRAME_FLAG_KEY) == j.predict ||
            (out->flags & AV_FRAME_FLAG_CORRUPT))
            return 0;
        STAMP(decoded);
        if (out == gpu) {
            if (av_hwframe_transfer_data(cpu, gpu, 0) < 0) return 0;
            STAMP(downloaded);
        }
#ifdef N2T_VIDEO_PROFILE
        else profile.downloaded = profile.decoded;
#endif
        unsigned format = cpu->format == AV_PIX_FMT_NV12 ? N2T_VIDEO_NV12 :
                          cpu->format == AV_PIX_FMT_YUV420P || cpu->format == AV_PIX_FMT_YUVJ420P ? N2T_VIDEO_IYUV : 0;
        unsigned request = map[VIDEO_BACKEND_OFFSET] ^ VIDEO_REQUEST;
        int cs = yuv_colorspace(out);
        if (j.format == N2T_PIXEL_FORMAT_RGBA8 && !(request & ~VIDEO_FORMATS) &&
            (request & format) && cs >= 0) {
            int bytes = w * h * 3 / 2;
            if (av_image_copy_to_buffer(map, bytes, (const uint8_t *const *)cpu->data, cpu->linesize,
                                        cpu->format, w, h, 1) != bytes) return 0;
            map[VIDEO_HINT_OFFSET] = (uint8_t)(VIDEO_REPLY | format | ((unsigned)cs << VIDEO_COLORSPACE_SHIFT));
            STAMP(converted);
            return bytes;
        }
        s->scale =
            sws_getCachedContext(s->scale, w, h, cpu->format, w, h, rgb, SWS_FAST_BILINEAR, NULL, NULL, NULL);
        if (!s->scale || configure_rgb(s->scale, out) < 0 ||
            sws_scale(s->scale, (const uint8_t *const *)cpu->data, cpu->linesize, 0, h, planes, stride) != h)
            return 0;
        STAMP(converted);
        return w * h * 4;
    }
    cpu->width = w;
    cpu->height = h;
    if (s->packed) {
        cpu->format = rgb;
        cpu->data[0] = map;
        cpu->linesize[0] = stride[0];
        cpu->buf[0] = av_buffer_create(map, j.bytes, keep_mapping, NULL, AV_BUFFER_FLAG_READONLY);
        if (!cpu->buf[0]) return 0;
    } else {
        cpu->format = s->backend == VA ? AV_PIX_FMT_NV12 : AV_PIX_FMT_YUV420P;
        s->scale =
            sws_getCachedContext(s->scale, w, h, rgb, w, h, cpu->format, SWS_FAST_BILINEAR, NULL, NULL, NULL);
        if (!s->scale || av_frame_get_buffer(cpu, 32) < 0 ||
            sws_scale(s->scale, (const uint8_t *const *)planes, stride, 0, h, cpu->data, cpu->linesize) != h)
            return 0;
    }
    AVFrame *in = cpu;
    if (s->backend == VA) {
        if (av_hwframe_get_buffer(c->hw_frames_ctx, gpu, 0) < 0 || av_hwframe_transfer_data(gpu, cpu, 0) < 0)
            return 0;
        in = gpu;
    }
    in->pts = s->pts++;
    ENCODE_STAMP(prepared);
    if (avcodec_send_frame(c, in) < 0 || avcodec_receive_packet(c, pkt) < 0) return 0;
    ENCODE_STAMP(received);
    if (pkt->size <= 0 || (unsigned)pkt->size > N2T_MAX_PAYLOAD_LEN)
        return 0;
    /* The packet replaces the shared input. Tear down before retry if still borrowed. */
    if (s->packed && av_buffer_get_ref_count(cpu->buf[0]) != 1) return 0;
    int idr = !!(pkt->flags & AV_PKT_FLAG_KEY);
    if ((!idr && (!s->frames || s->frames >= GOP_LIMIT)) || !access_unit(pkt->data, pkt->size, idr)) return 0;
    ENCODE_STAMP(validated);
    if (idr) s->frames = 0;
    map[VIDEO_RGB_OFFSET] = s->packed ? j.format : 0;
    map[VIDEO_BACKEND_OFFSET + 1] = idr;
    memcpy(map, pkt->data, pkt->size);
    return pkt->size;
}

#ifndef N2T_CLI_VERSION
#define N2T_CLI_VERSION "unknown"
#endif

int main(int argc, char **argv)
{
    if (argc == 2 && !strcmp(argv[1], "--version")) {
        puts("n2t-video " N2T_CLI_VERSION);
        return 0;
    }
    av_log_set_level(AV_LOG_QUIET);
    uint8_t *map = mmap(NULL, VIDEO_CAPACITY, PROT_READ | PROT_WRITE, MAP_SHARED, VIDEO_MEMORY, 0);
    if (map == MAP_FAILED) return 1;
    close(VIDEO_MEMORY);
    enum backend preferred = NVIDIA;
#ifdef N2T_VIDEO_TEST_ENCODER
    struct session sessions[2] = {{.backend = N2T_VIDEO_TEST_ENCODER}, {.backend = N2T_VIDEO_TEST_DECODER}};
#else
    struct session sessions[2] = {{.backend = NVIDIA}, {.backend = NVIDIA}};
#endif
    const char *rgb = getenv("N2T_NVENC_RGB");
    sessions[0].packed = sessions[0].backend == NVIDIA && rgb && !strcmp(rgb, "1");
    AVFrame *cpu = av_frame_alloc(), *gpu = av_frame_alloc();
    AVPacket *pkt = av_packet_alloc();
    if (!cpu || !gpu || !pkt) return 1;
    struct pollfd fd = {VIDEO_SOCKET, POLLIN, 0};
    struct video_job j;
    while (poll(&fd, 1, -1) > 0 && recv(fd.fd, &j, sizeof(j), MSG_TRUNC) == sizeof(j) && j.decode <= 1 &&
           video_valid(j)) {
#ifdef N2T_VIDEO_PROFILE
        if (j.decode) STAMP(start);
        else {
            ENCODE_STAMP(start);
            encode.cpu = clock_ns(CLOCK_PROCESS_CPUTIME_ID);
        }
#endif
        struct session *s = &sessions[j.decode];
#ifndef N2T_VIDEO_TEST_ENCODER
        if (j.decode) {
            enum backend hint = map[VIDEO_HINT_OFFSET];
            if (hint < NVIDIA || hint > SOFTWARE) hint = NVIDIA;
            if (preferred != hint) {
                clear(s);
                preferred = s->backend = hint;
            }
        }
#endif
        if (s->ctx && (s->ctx->width != (int)j.width || s->ctx->height != (int)j.height ||
                       (s->packed && s->ctx->pix_fmt != packed_format(j.format)) ||
                       (!j.decode && !j.predict) || (j.decode && j.predict && s->frames >= GOP_LIMIT))) clear(s);
        if (j.decode && !j.predict && s->ctx) {
            /* Keep the hardware device warm across independent IDRs. */
            avcodec_flush_buffers(s->ctx);
            s->frames = 0;
        }
        unsigned size = 0;
        for (;;) {
            if (j.decode && j.predict && !s->frames) break;
            if (s->ctx || init(s, j)) size = process(s, j, map, cpu, gpu, pkt);
            av_frame_unref(cpu);
            av_frame_unref(gpu);
            av_packet_unref(pkt);
            if (size) { ++s->frames; break; }
            if (!retry(s, j.decode ? preferred : NVIDIA)) break;
        }
        map[VIDEO_BACKEND_OFFSET] = size ? s->backend : UNKNOWN;
#ifdef N2T_VIDEO_PROFILE
        if (j.decode && size) {
            profile.sequence++;
            STAMP(end);
            memcpy(map + VIDEO_PROFILE_OFFSET, &profile, sizeof profile);
        } else if (size) {
            encode.sequence++;
            encode.cpu = clock_ns(CLOCK_PROCESS_CPUTIME_ID) - encode.cpu;
            ENCODE_STAMP(end);
            memcpy(map + VIDEO_PROFILE_OFFSET, &encode, sizeof encode);
        }
#endif
        if (video_send(fd.fd, &size, sizeof(size)) != sizeof(size)) break;
    }
    clear(&sessions[0]);
    clear(&sessions[1]);
    av_frame_free(&cpu);
    av_frame_free(&gpu);
    av_packet_free(&pkt);
    return 0;
}
