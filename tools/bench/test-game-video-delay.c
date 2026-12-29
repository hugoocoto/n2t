// Exercise the live loops with real buffering, without adding benchmark options.
#include <libavcodec/avcodec.h>
#include <libavutil/opt.h>
#include <SDL3/SDL.h>
#undef NDEBUG
#include <assert.h>

static AVCodecContext *encoder;
static int64_t last_pts;

static int delayed_open(AVCodecContext *ctx, const AVCodec *codec, AVDictionary **options)
{
    bool excessive = getenv("EXCESSIVE") != NULL;
    if (av_codec_is_encoder(codec)) {
        encoder = ctx;
        ctx->thread_count = 1;
        assert(av_opt_set(ctx->priv_data, "x264-params",
                          excessive ? "rc-lookahead=5:mbtree=1" : "rc-lookahead=1:mbtree=1", 0) >= 0);
    } else {
        ctx->thread_type = FF_THREAD_FRAME;
        ctx->thread_count = excessive ? 4 : 2;
    }
    return avcodec_open2(ctx, codec, options);
}

static int delayed_send(AVCodecContext *ctx, const AVFrame *frame)
{
    if (!last_pts) SDL_Delay(60); // Force skipped source ticks.
    last_pts = frame->pts;
    return avcodec_send_frame(ctx, frame);
}

static bool draining;

static int send_packet(AVCodecContext *ctx, const AVPacket *packet)
{
    draining = !packet;
    return avcodec_send_packet(ctx, packet);
}

static int receive_frame(AVCodecContext *ctx, AVFrame *frame)
{
    int rc = avcodec_receive_frame(ctx, frame);
    if (!rc && draining) fprintf(stderr, "drained %lld\n", (long long)frame->pts);
    return rc;
}

static void check_pending_and_free(AVCodecContext **ctx)
{
    if (*ctx == encoder) {
        // Only the offline check flushes the encoder. No more records go on the wire.
        AVPacket *packet = av_packet_alloc();
        assert(packet);
        assert(avcodec_send_frame(encoder, NULL) == 0);
        assert(avcodec_receive_packet(encoder, packet) == 0);
        assert(packet->pts == last_pts);
        fprintf(stderr, "unsent %lld\n", (long long)packet->pts);
        assert(avcodec_receive_packet(encoder, packet) == AVERROR_EOF);
        av_packet_free(&packet);
    }
    avcodec_free_context(ctx);
}

#define avcodec_free_context check_pending_and_free
#define avcodec_send_packet send_packet
#define avcodec_open2 delayed_open
#define avcodec_send_frame delayed_send
#define avcodec_receive_frame receive_frame
#include "game-video.c"
