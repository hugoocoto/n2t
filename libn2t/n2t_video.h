#ifndef N2T_VIDEO_H
#define N2T_VIDEO_H
#include "n2t_proto.h"

#ifdef __linux__
typedef struct n2t_video n2t_video;

/* Trusted sibling or release cache helper with default child handling. */
int n2t_video_available(void);

/* Return a caller-owned executable fd and optionally its path, or -1. */
int n2t_video_open_helper(char *path, size_t capacity);

/* Start one n2t-video per session. Caller owns SIGCHLD for this
 * child (no automatic or external reaping). NULL on setup failure. Missing
 * helper or codec can also fail asynchronously. Requires Linux pidfd support
 * and one waiter thread per child. Use from one stable thread. */
n2t_video *n2t_video_start(void);

int n2t_video_opaque(const void *pixels, size_t bytes);

/* One outstanding job. Returns 0 after copying input, -1 if invalid, busy
 * or disconnected. Use even dimensions <= 4096 each, <= 4096*2160 pixels.
 * Format is N2T_PIXEL_FORMAT_RGBA8 (server committed.rgba and GUI) or BGRA8.
 * Encode takes tightly packed opaque pixels. Decode takes one independent
 * Annex B H.264 access unit including SPS/PPS and IDR, <= N2T_MAX_PAYLOAD_LEN.
 * Width and height must match the expected output. */
int n2t_video_encode(n2t_video *, unsigned width, unsigned height, unsigned format, const void *pixels,
                     size_t bytes);
int n2t_video_decode(n2t_video *, unsigned width, unsigned height, unsigned format, const void *packet,
                     size_t bytes);

/* Streaming jobs use one ordered reference per direction. Pass predict only
 * with the previous frame available. An encoder may still emit an IDR.
 * Query is_idr after successful encode, before submitting the next job. */
int n2t_video_encode_frame(n2t_video *, unsigned, unsigned, unsigned, const void *, size_t, int predict);
int n2t_video_decode_frame(n2t_video *, unsigned, unsigned, unsigned, const void *, size_t, int predict);
/* Allow packed BT.601 or BT.709 YUV output. Zero means RGBA fallback. */
enum { N2T_VIDEO_NV12 = 1, N2T_VIDEO_IYUV = 2 };
enum {
    N2T_VIDEO_BT601_LIMITED = 0,
    N2T_VIDEO_BT709_LIMITED = 1,
    N2T_VIDEO_BT601_FULL = 2,
    N2T_VIDEO_BT709_FULL = 3,
};
int n2t_video_decode_upload(n2t_video *, unsigned, unsigned, unsigned formats, const void *, size_t, int predict);
unsigned n2t_video_upload_format(const n2t_video *);
unsigned n2t_video_upload_colorspace(const n2t_video *);
int n2t_video_is_idr(const n2t_video *);
const char *n2t_video_backend_name(const n2t_video *);
void n2t_video_stage(const char *event, uint32_t stream, uint64_t sequence);
int n2t_video_trace_enabled(void);
void n2t_video_trace(const char *event, uint32_t stream, uint64_t sequence, uint64_t base,
                     const n2t_video *codec);

/* Optional poll(POLLIN) fd. Call finish regularly even without readiness
 * to enforce the 3 second deadline. Returns 0 pending, 1 complete (borrowed
 * packet or packed pixels valid until next begin/reset/stop), -1 failure.
 * After transport failure or timeout reset before retrying. Reset discards
 * pending work and restarts the helper. Stop frees the session. A detached waiter
 * reaps the helper asynchronously, even after stop returns. A child in an
 * uninterruptible driver wait retains its waiter until the kernel allows exit. */
int n2t_video_fd(const n2t_video *);
int n2t_video_finish(n2t_video *, const void **data, size_t *bytes);
int n2t_video_reset(n2t_video *);
void n2t_video_stop(n2t_video *);
#endif
#endif
