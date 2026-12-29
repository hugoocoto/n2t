// One H.264 access unit per record over a bidirectional pipe. See remote-game-benchmark.md.
#include "game-scene.h"
#ifdef N2T_VIDEO_SOURCE
#include "game-source.h"
#endif
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext.h>
#include <libavutil/opt.h>
#include <libswscale/swscale.h>
#include <poll.h>
#include <signal.h>
#include <stdatomic.h>
#include <string.h>
#include <unistd.h>

enum { BITS = 21, BLOCK = 16, MAX_PACKET = 4 * 1024 * 1024, WINDOW = 3, ACK = 255 };

static void require(bool ok, const char *message)
{
    if (!ok) {
        fprintf(stderr, "video benchmark: %s\n", message);
        exit(1);
    }
}

// Reserved for the driver. Ordinary benchmark failures must never trigger fallback.
enum { CODEC_ERROR = 70, PEER_CLOSED = 71 };

static void codec_require(bool ok, const char *message)
{
    if (!ok) {
        fprintf(stderr, "video codec: %s\n", message);
        exit(CODEC_ERROR);
    }
}

static void av_check(int rc)
{
    if (rc >= 0) return;
    fprintf(stderr, "video benchmark: %s\n", av_err2str(rc));
    exit(rc == AVERROR(ENOMEM) || rc == AVERROR_INVALIDDATA ? 1 : CODEC_ERROR);
}

// Complementary rows make an unreadable block a trial failure even after RGB ↔ YUV.
static void stamp(SDL_Surface *screen, unsigned code)
{
    for (int bit = 0; bit < BITS; bit++) {
        for (int row = 0; row < 2; row++) {
            Uint8 level = ((code >> bit) ^ row) & 1 ? 255 : 0;
            SDL_Rect rect = {bit * BLOCK, row * BLOCK, BLOCK, BLOCK};
            check(SDL_FillSurfaceRect(screen, &rect, SDL_MapSurfaceRGB(screen, level, level, level)));
        }
    }
}

static unsigned read_code(SDL_Renderer *renderer)
{
    SDL_Rect rect = {0, 0, BITS * BLOCK, 2 * BLOCK};
    SDL_Surface *raw = SDL_RenderReadPixels(renderer, &rect);
    check(raw != NULL);
    SDL_Surface *pixels = SDL_ConvertSurface(raw, SDL_PIXELFORMAT_RGBA32);
    SDL_DestroySurface(raw);
    check(pixels != NULL);
    unsigned code = 0;
    for (int bit = 0; bit < BITS; bit++) {
        int levels[2] = {0};
        for (int row = 0; row < 2; row++) {
            for (int y = 4; y < 12; y++) {
                const Uint8 *line = (Uint8 *)pixels->pixels + (row * BLOCK + y) * pixels->pitch;
                for (int x = 4; x < 12; x++)
                    levels[row] += line[4 * (bit * BLOCK + x) + 1];
            }
        }
        int contrast = levels[0] - levels[1];
        require(abs(contrast) >= 100 * 64, "ambiguous marker");
        if (contrast > 0) code |= 1u << bit;
    }
    SDL_DestroySurface(pixels);
    return code;
}

static int remaining_ms(Uint64 deadline, const char *error)
{
    Uint64 now = SDL_GetTicksNS();
    require(now < deadline, error);
    return (deadline - now + SDL_NS_PER_MS - 1) / SDL_NS_PER_MS;
}

static void nonblocking(int fd)
{
    int flags = fcntl(fd, F_GETFL);
    require(flags >= 0 && fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0,
            "cannot set nonblocking mode");
}

static bool read_video(void *data, size_t size, Uint64 deadline, bool header)
{
    Uint8 *bytes = data;
    struct pollfd input = {.fd = STDIN_FILENO, .events = POLLIN};
    while (size) {
        int ms = remaining_ms(deadline, "video read timed out");
        int ready = poll(&input, 1, ms);
        if (ready < 0 && errno == EINTR) continue;
        require(ready >= 0, "video input poll failed");
        if (!ready) continue;
        ssize_t n = read(input.fd, bytes, size);
        if (n < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)) continue;
        require(n >= 0, "video read failed");
        if (!n && header && bytes == data) return false;
        require(n > 0, header ? "truncated video header" : "truncated access unit");
        bytes += n;
        size -= n;
    }
    return true;
}

static void write_output(const void *data, size_t size, Uint64 deadline, const char *error)
{
    const Uint8 *bytes = data;
    struct pollfd output = {.fd = STDOUT_FILENO, .events = POLLOUT};
    while (size) {
        int timeout = remaining_ms(deadline, error);
        ssize_t n = write(output.fd, bytes, size);
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            int ready = poll(&output, 1, timeout);
            if (ready < 0 && errno == EINTR) continue;
            require(ready >= 0, "video poll failed");
            continue;
        }
        if (n < 0 && errno == EPIPE) exit(PEER_CLOSED);
        require(n > 0, "video write failed");
        bytes += n;
        size -= n;
    }
}

static const Uint64 timeout = 5 * SDL_NS_PER_SECOND;

struct Pending {
    unsigned codes[WINDOW], count;
};

static unsigned take_marker(struct Pending *pending, int64_t pts)
{
    for (unsigned i = 0; i < pending->count; i++) {
        unsigned code = pending->codes[i];
        if ((code >> 5) == pts) {
            pending->codes[i] = pending->codes[--pending->count];
            return code;
        }
    }
    require(false, "unknown or duplicate codec timestamp");
    return 0;
}

struct Control {
    unsigned input, outstanding;
    Uint64 max_credit;
};

static bool read_control(struct Control *state, const char *socket)
{
#ifndef N2T_VIDEO_SOURCE
    (void)socket;
#endif
    struct pollfd control = {.fd = STDIN_FILENO, .events = POLLIN};
    Uint64 wait_start = SDL_GetTicksNS();
    for (;;) {
        int ms = state->outstanding == WINDOW ? remaining_ms(wait_start + timeout, "viewer stalled") : 0;
        int ready = poll(&control, 1, ms);
        if (ready < 0 && errno == EINTR) continue;
        require(ready >= 0, "input poll failed");
        if (!ready) {
            require(state->outstanding < WINDOW, "viewer stalled");
            return true;
        }
        Uint8 key;
        ssize_t n = read(STDIN_FILENO, &key, 1);
        if (!n) {
            fprintf(stderr, "input pipe closed early\n");
            exit(PEER_CLOSED);
        }
        require(n == 1, "input read failed");
        if (key == ACK) {
            require(state->outstanding > 0, "unexpected frame acknowledgement");
            if (state->outstanding == WINDOW) {
                Uint64 waited = SDL_GetTicksNS() - wait_start;
                state->max_credit = SDL_max(state->max_credit, waited);
            }
            state->outstanding--;
            continue;
        }
        if (!key) {
            require(state->input == 20, "incomplete input sequence");
            return false;
        }
        require(key == state->input + 1 && key <= 20, "invalid input sequence");
        state->input = key;
#ifdef N2T_VIDEO_SOURCE
        if (socket) source_key(key);
#endif
    }
}

static void host(const char *name, const char *socket, bool probe)
{
    bool nvenc = !strcmp(name, "h264_nvenc");
    bool vaapi = !strcmp(name, "h264_vaapi");
    require(vaapi || nvenc || !strcmp(name, "libx264"), "unknown encoder");
    const AVCodec *codec = avcodec_find_encoder_by_name(name);
    codec_require(codec != NULL, "encoder unavailable");
    AVCodecContext *ctx = avcodec_alloc_context3(codec);
    AVFrame *frame = av_frame_alloc();
    AVPacket *packet = av_packet_alloc();
    require(ctx && frame && packet, "allocation failed");
    ctx->width = W;
    ctx->height = H;
    ctx->time_base = (AVRational){1, 60};
    ctx->framerate = (AVRational){60, 1};
    ctx->pix_fmt = vaapi ? AV_PIX_FMT_VAAPI : AV_PIX_FMT_YUV420P;
    // Match production. Intel iHD CBR can repeat the preceding frame.
    if (vaapi) {
        av_check(av_opt_set(ctx->priv_data, "rc_mode", "CQP", 0));
        av_check(av_opt_set_int(ctx->priv_data, "qp", 32, 0));
    } else {
        ctx->bit_rate = ctx->rc_max_rate = 12000000;
        ctx->rc_buffer_size = 3000000;
    }
    ctx->gop_size = 60;
    ctx->max_b_frames = 0;
    AVFrame *upload = NULL;
    if (vaapi) {
        av_check(av_hwdevice_ctx_create(&ctx->hw_device_ctx, AV_HWDEVICE_TYPE_VAAPI, NULL, NULL, 0));
        ctx->hw_frames_ctx = av_hwframe_ctx_alloc(ctx->hw_device_ctx);
        upload = av_frame_alloc();
        require(ctx->hw_frames_ctx && upload, "VAAPI allocation failed");
        AVHWFramesContext *pool = (AVHWFramesContext *)ctx->hw_frames_ctx->data;
        pool->format = AV_PIX_FMT_VAAPI;
        pool->sw_format = AV_PIX_FMT_NV12;
        pool->width = W;
        pool->height = H;
        av_check(av_hwframe_ctx_init(ctx->hw_frames_ctx));
        av_check(av_opt_set_int(ctx->priv_data, "async_depth", 1, 0));
    } else {
        av_check(av_opt_set(ctx->priv_data, "preset", nvenc ? "p4" : "superfast", 0));
        av_check(av_opt_set(ctx->priv_data, "tune", nvenc ? "ull" : "zerolatency", 0));
    }
    if (nvenc) {
        av_check(av_opt_set(ctx->priv_data, "rc", "cbr", 0));
        av_check(av_opt_set_int(ctx->priv_data, "rc-lookahead", 0, 0));
        av_check(av_opt_set_int(ctx->priv_data, "zerolatency", 1, 0));
        av_check(av_opt_set_int(ctx->priv_data, "delay", 0, 0));
    } else if (!vaapi) {
        // Spread refresh over P frames instead of sending a large IDR every second.
        av_check(av_opt_set_int(ctx->priv_data, "intra-refresh", 1, 0));
    }
    av_check(avcodec_open2(ctx, codec, NULL));
    frame->width = W;
    frame->height = H;
    frame->format = vaapi ? AV_PIX_FMT_NV12 : AV_PIX_FMT_YUV420P;
    av_check(av_frame_get_buffer(frame, 32));
    struct SwsContext *convert = sws_getContext(W, H, AV_PIX_FMT_BGRA, W, H, frame->format,
                                                SWS_FAST_BILINEAR, NULL, NULL, NULL);
    require(convert != NULL, "color conversion unavailable");
    SDL_Surface *screen = SDL_CreateSurface(W, H, SDL_PIXELFORMAT_BGRA32);
    check(screen != NULL);
#ifdef N2T_VIDEO_SOURCE
    if (socket) source_open(socket);
#else
    require(!socket, "rebuild with N2T_VIDEO_SOURCE to use a socket");
#endif
    SDL_Surface *map = socket ? NULL : game_map(screen->format);
    nonblocking(STDOUT_FILENO);
    struct Control state = {0};
    struct Pending pending = {0};
    Uint64 start = SDL_GetTicksNS();
    Uint64 max_source = 0, max_encode = 0, max_write = 0;
    for (unsigned tick = 1; tick <= 65535; tick++) {
        if (!socket) {
            Uint64 due = start + (tick - 1ULL) * SDL_NS_PER_SECOND / 60;
            Uint64 now = SDL_GetTicksNS();
            if (now < due) SDL_DelayNS(due - now);
        }
        if (!probe && !read_control(&state, socket)) goto stopped;
        Uint64 source_start = SDL_GetTicksNS();
        unsigned code;
#ifdef N2T_VIDEO_SOURCE
        if (socket) {
            code = source_frame(screen);
            tick = code >> 5;
        } else
#endif
        {
            // After a credit stall, sample the current scene instead of encoding a stale tick.
            unsigned current = 1 + (source_start - start) * 60 / SDL_NS_PER_SECOND;
            tick = SDL_max(tick, current);
            require(tick <= 65535, "tick limit exceeded");
            game_pan(map, screen, tick);
            code = (tick << 5) | state.input;
        }
        stamp(screen, code);
        Uint64 encode_start = SDL_GetTicksNS();
        max_source = SDL_max(max_source, encode_start - source_start);
        av_check(av_frame_make_writable(frame));
        const uint8_t *src[] = {screen->pixels};
        require(sws_scale(convert, src, &screen->pitch, 0, H, frame->data, frame->linesize) == H,
                "incomplete frame conversion");
        if (upload) {
            av_check(av_hwframe_get_buffer(ctx->hw_frames_ctx, upload, 0));
            codec_require(upload->format == AV_PIX_FMT_VAAPI && upload->hw_frames_ctx,
                    "expected VAAPI encoder surface");
            av_check(av_hwframe_transfer_data(upload, frame, 0));
        }
        AVFrame *input = upload ? upload : frame;
        input->pts = tick;
        av_check(avcodec_send_frame(ctx, input));
        if (upload) av_frame_unref(upload);
        pending.codes[pending.count++] = code;
        for (;;) {
            int rc = avcodec_receive_packet(ctx, packet);
            Uint64 ready = SDL_GetTicksNS();
            max_encode = SDL_max(max_encode, ready - encode_start);
            if (rc == AVERROR(EAGAIN)) break;
            av_check(rc);
            require(packet->size > 0 && packet->size <= MAX_PACKET, "invalid access unit size");
            uint32_t header[] = {htonl(packet->size), htonl(take_marker(&pending, packet->pts))};
            if (state.outstanding == WINDOW && !read_control(&state, socket)) goto stopped;
            Uint64 write_start = SDL_GetTicksNS();
            write_output(header, sizeof header, write_start + timeout, "video write timed out");
            write_output(packet->data, packet->size, write_start + timeout, "video write timed out");
            if (probe) goto cleanup;
            Uint64 written = SDL_GetTicksNS();
            max_write = SDL_max(max_write, written - write_start);
            av_packet_unref(packet);
            state.outstanding++;
            encode_start = written;
        }
        codec_require(pending.count < WINDOW, "encoder delay exceeds frame window");
        if (!socket) tick = SDL_max(tick, (SDL_GetTicksNS() - start) * 60 / SDL_NS_PER_SECOND);
    }
    require(false, "tick limit exceeded");

stopped:
    // The viewer has stopped granting credits. Discard unsent encoder output.
    fprintf(stderr, "host max ms credit=%.3f source=%.3f encode=%.3f write=%.3f\n",
            state.max_credit / 1e6, max_source / 1e6, max_encode / 1e6, max_write / 1e6);
cleanup:
    av_packet_free(&packet);
    av_frame_free(&upload);
    av_frame_free(&frame);
    avcodec_free_context(&ctx);
    sws_freeContext(convert);
    SDL_DestroySurface(screen);
    SDL_DestroySurface(map);
}

static _Atomic unsigned long long received, sent;
static atomic_bool finished;

// Single-byte pipe writes are atomic across the injector and renderer.
static void send_control(Uint8 byte)
{
    write_output(&byte, 1, SDL_GetTicksNS() + timeout, "control write timed out");
    sent++;
}

static int inject(void *data)
{
    FILE *trace = data;
    Uint64 due = SDL_GetTicksNS() + SDL_NS_PER_SECOND;
    for (int i = 0; i <= 24; i++, due += 250000000) {
        Uint64 now;
        while ((now = SDL_GetTicksNS()) < due) SDL_DelayNS(due - now);
        if (i == 0 || i == 20)
            fprintf(trace, "bytes %llu %llu %llu\n", (unsigned long long)now, received, sent);
        if (i < 20) {
            Uint8 key = i + 1;
            now = SDL_GetTicksNS();
            send_control(key);
            fprintf(trace, "key %llu %u %llu\n", (unsigned long long)now, key,
                    (unsigned long long)due);
        }
    }
    finished = true;
    return 0;
}

static enum AVPixelFormat hardware_format(AVCodecContext *ctx, const enum AVPixelFormat *formats)
{
    const enum AVPixelFormat *wanted = ctx->opaque;
    for (; *formats != AV_PIX_FMT_NONE; formats++)
        if (*formats == *wanted) return *formats;
    codec_require(false, "requested hardware decoder format unavailable");
    return AV_PIX_FMT_NONE;
}

static void viewer(const char *decoder, bool probe)
{
    bool vaapi = !strcmp(decoder, "vaapi");
    bool cuda = !strcmp(decoder, "cuda");
    bool hardware = vaapi || cuda;
    enum AVPixelFormat surface = cuda ? AV_PIX_FMT_CUDA : AV_PIX_FMT_VAAPI;
    require(hardware || !strcmp(decoder, "software"), "unknown decoder");
    FILE *trace = NULL;
    SDL_Renderer *renderer = NULL;
    SDL_Texture *texture = NULL;
    nonblocking(STDIN_FILENO);
    if (!probe) {
        nonblocking(STDOUT_FILENO);
        trace = fopen("trace", "wx");
        require(trace != NULL, "cannot create trace");
        setlinebuf(trace);
        check(SDL_Init(SDL_INIT_VIDEO));
        SDL_Window *window = SDL_CreateWindow("Video probe", W, H, SDL_WINDOW_HIDDEN);
        check(window != NULL);
        renderer = SDL_CreateRenderer(window, NULL);
        check(renderer != NULL);
        fprintf(stderr, "SDL renderer %s\n", SDL_GetRendererName(renderer));
        texture = SDL_CreateTexture(renderer, hardware ? SDL_PIXELFORMAT_NV12 : SDL_PIXELFORMAT_IYUV,
                                    SDL_TEXTUREACCESS_STREAMING, W, H);
        check(texture != NULL);
    }
    const AVCodec *codec = avcodec_find_decoder(AV_CODEC_ID_H264);
    codec_require(codec != NULL, "H.264 decoder unavailable");
    AVCodecContext *ctx = avcodec_alloc_context3(codec);
    AVFrame *decoded = av_frame_alloc(), *download = av_frame_alloc();
    AVPacket *packet = av_packet_alloc();
    require(ctx && decoded && download && packet, "allocation failed");
    ctx->max_pixels = W * 1088;
    ctx->thread_type = FF_THREAD_SLICE;
    ctx->thread_count = 4;
    ctx->err_recognition = AV_EF_EXPLODE;
    if (hardware) {
        enum AVHWDeviceType type = cuda ? AV_HWDEVICE_TYPE_CUDA : AV_HWDEVICE_TYPE_VAAPI;
        av_check(av_hwdevice_ctx_create(&ctx->hw_device_ctx, type, cuda ? "0" : NULL, NULL, 0));
        ctx->opaque = &surface;
        ctx->get_format = hardware_format;
    }
    av_check(avcodec_open2(ctx, codec, NULL));
    SDL_Thread *thread = NULL;
    bool closing = false;
    struct Pending pending = {0};
    unsigned previous = 0;
    Uint64 max_read = 0, max_render = 0;
    for (;;) {
        Uint64 read_start = SDL_GetTicksNS();
        uint32_t header[2];
        bool eof = !read_video(header, sizeof header, read_start + timeout, true);
        Uint64 arrival = SDL_GetTicksNS();
        if (eof) {
            if (!probe && !closing) {
                fprintf(stderr, "video ended early\n");
                exit(PEER_CLOSED);
            }
            av_check(avcodec_send_packet(ctx, NULL));
        } else {
            unsigned size = ntohl(header[0]);
            require(size > 0 && size <= MAX_PACKET, "invalid video size");
            av_check(av_new_packet(packet, size));
            read_video(packet->data, size, read_start + timeout, false);
            arrival = SDL_GetTicksNS();
            if (previous) max_read = SDL_max(max_read, arrival - read_start);
            received += sizeof header + size;
            unsigned marker = ntohl(header[1]);
            packet->pts = marker >> 5;
            pending.codes[pending.count++] = marker;
            av_check(avcodec_send_packet(ctx, packet));
            av_packet_unref(packet);
        }
        for (;;) {
            int rc = avcodec_receive_frame(ctx, decoded);
            if (rc == AVERROR_EOF && eof) break;
            if (rc == AVERROR(EAGAIN) && !eof) break;
            av_check(rc);
            unsigned expected = take_marker(&pending, decoded->pts);
            require(decoded->width == W && decoded->height == H, "unexpected frame size");
            if (hardware) {
                codec_require(decoded->format == surface && decoded->hw_frames_ctx,
                        "unexpected hardware decoder surface");
                download->format = AV_PIX_FMT_NV12;
                av_check(av_hwframe_transfer_data(download, decoded, 0));
                codec_require(download->format == AV_PIX_FMT_NV12, "expected NV12");
                if (probe) goto cleanup;
                check(SDL_UpdateNVTexture(texture, NULL, download->data[0], download->linesize[0],
                                          download->data[1], download->linesize[1]));
                av_frame_unref(download);
            } else {
                codec_require(decoded->format == AV_PIX_FMT_YUV420P, "expected YUV420P");
                if (probe) goto cleanup;
                check(SDL_UpdateYUVTexture(texture, NULL, decoded->data[0], decoded->linesize[0],
                                           decoded->data[1], decoded->linesize[1],
                                           decoded->data[2], decoded->linesize[2]));
            }
            av_frame_unref(decoded);
            check(SDL_RenderTexture(renderer, texture, NULL, NULL));
            unsigned code = read_code(renderer);
            Uint64 observed = SDL_GetTicksNS();
            unsigned tick = code >> 5, input = code & 31;
            require(code == expected && tick > previous && input <= 20, "marker mismatch");
            fprintf(trace, "frame %llu %u %u\n", (unsigned long long)observed, tick, input);
            if (!thread) {
                thread = SDL_CreateThread(inject, "video-keys", trace);
                check(thread != NULL);
            }
            check(SDL_RenderPresent(renderer));
            Uint64 rendered = SDL_GetTicksNS() - arrival;
            if (previous) max_render = SDL_max(max_render, rendered);
            previous = tick;
            if (!closing) {
                closing = finished;
                send_control(closing ? 0 : ACK);
            }
            arrival = SDL_GetTicksNS();
        }
        require(!probe || !eof, "probe produced no frame");
        if (eof) break;
        codec_require(pending.count < WINDOW, "decoder delay exceeds credit window");
    }
    require(!pending.count, "missing decoded frames");
    SDL_WaitThread(thread, NULL);
    require(fclose(trace) == 0, "trace write failed");
    fprintf(stderr, "viewer max ms after first frame read=%.3f decode_render=%.3f\n",
            max_read / 1e6, max_render / 1e6);
cleanup:
    av_packet_free(&packet);
    av_frame_free(&decoded);
    av_frame_free(&download);
    avcodec_free_context(&ctx);
}

int main(int argc, char **argv)
{
    require(argc == 3 || (argc == 4 && !strcmp(argv[1], "host")),
            "expected host ENCODER [SOCKET], viewer DECODER, probe-encoder NAME or probe-decoder NAME");
    signal(SIGPIPE, SIG_IGN);
    av_log_set_level(AV_LOG_WARNING);
    if (!strcmp(argv[1], "host")) host(argv[2], argc == 4 ? argv[3] : NULL, false);
    else if (!strcmp(argv[1], "viewer")) viewer(argv[2], false);
    else if (!strcmp(argv[1], "probe-encoder")) host(argv[2], NULL, true);
    else if (!strcmp(argv[1], "probe-decoder")) viewer(argv[2], true);
    else require(false, "unknown role");
    return 0;
}
