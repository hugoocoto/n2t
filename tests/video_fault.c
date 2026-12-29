/* Force the seventh send on each hardware backend to fail. The replacement encoder must emit an IDR. */
#include <libavcodec/avcodec.h>
#include <string.h>

int __real_avcodec_send_frame(AVCodecContext *, const AVFrame *);
int __real_avcodec_send_packet(AVCodecContext *, const AVPacket *);

int __wrap_avcodec_send_frame(AVCodecContext *ctx, const AVFrame *frame)
{
    static int n;
    if (strcmp(ctx->codec->name, "libx264") && ++n == 7) {
        n = 0;
        return AVERROR_EXTERNAL;
    }
    return __real_avcodec_send_frame(ctx, frame);
}

int __wrap_avcodec_send_packet(AVCodecContext *ctx, const AVPacket *pkt)
{
    static int n;
    if (ctx->hw_device_ctx && n == 6) {
        n = 0;
        return AVERROR_EXTERNAL;
    }
    int rc = __real_avcodec_send_packet(ctx, pkt);
    if (!rc && ctx->hw_device_ctx) ++n;
    return rc;
}
