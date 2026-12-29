#include "game-scene.h"
#include "../../gui/n2t_gui_video.h"
#include "n2t_video_internal.h"
#include <arpa/inet.h>
#include <string.h>
#include <math.h>
#include <poll.h>

enum { frames = 120, p50 = frames / 2 - 1, p95 = frames * 95 / 100 - 1, raw = W * H * 4 };

static void require(bool ok, const char *what)
{
    if (!ok) {
        fprintf(stderr, "video benchmark failed at %s\n", what);
        exit(1);
    }
}

static enum backend finish(n2t_video *v, const void **data, size_t *bytes)
{
    struct pollfd fd = {n2t_video_fd(v), POLLIN, 0};
    int rc;
    while (!(rc = n2t_video_finish(v, data, bytes)))
        require(poll(&fd, 1, 50) >= 0, "poll");
    require(rc == 1, "helper job");
    return n2t_video_backend(v);
}

static void independent(const uint8_t *p, size_t n)
{
    unsigned seen = 0;
    for (size_t i = 3; i < n; i++) {
        if (p[i - 3] || p[i - 2] || p[i - 1] != 1) continue;
        unsigned type = p[i] & 31;
        if (type == 7) seen |= 1;
        if (type == 8) seen |= 2;
        if (type == 5 && seen == 3) return;
    }
    require(false, "Annex B SPS/PPS/IDR");
}

static void transition(const char *job, unsigned frame, enum backend *last, enum backend current)
{
    static const char *names[] = {"auto", "NVIDIA", "VAAPI", "software"};
    if (*last == current) return;
    printf("frame=%u %s=%s previous=%s\n", frame, job, names[current], names[*last]);
    *last = current;
}

static int compare(const void *a, const void *b)
{
    Uint64 x = *(const Uint64 *)a, y = *(const Uint64 *)b;
    return (x > y) - (x < y);
}

static void report(const char *job, Uint64 *times, unsigned *counts)
{
    qsort(times, frames, sizeof(*times), compare);
    printf("%s ms p50 %.3f p95 %.3f jobs NVIDIA %u VAAPI %u software %u\n", job, times[p50] / 1e6,
           times[p95] / 1e6, counts[NVIDIA], counts[VA], counts[SOFTWARE]);
}

#ifdef N2T_VIDEO_PROFILE
static const char *stages[] = {"input copy", "send/receive", "GPU download incl sync", "RGBA conversion",
                               "helper other", "helper total", "caller remainder"};
static Uint64 timings[SDL_arraysize(stages)][frames];

static const char *encode_stages[] = {"preparation incl failed attempts", "submit/retrieve", "validation", "helper other",
                                      "helper total", "caller remainder", "helper CPU"};
static Uint64 encode_times[SDL_arraysize(encode_stages)][frames];
static unsigned packed;

static void record_encode(const uint8_t *packet, unsigned i, Uint64 elapsed, enum backend backend)
{
    struct encode_profile p;
    memcpy(&p, packet + VIDEO_PROFILE_OFFSET, sizeof p);
    require(p.sequence == i + 1, "missing or stale encode profile");
    require(p.start && p.start <= p.prepared && p.prepared <= p.received && p.received <= p.validated &&
            p.validated <= p.end, "encode timestamps");
    Uint64 total = p.end - p.start;
    require(total <= elapsed, "encode helper exceeds roundtrip");
    unsigned rgb = packet[VIDEO_RGB_OFFSET];
    require(!rgb || (backend == NVIDIA && rgb == N2T_PIXEL_FORMAT_RGBA8), "encode input format");
    if (!i) return;
    packed += !!rgb;
    Uint64 parts[] = {p.prepared - p.start, p.received - p.prepared, p.validated - p.received,
                      p.end - p.validated, total, elapsed - total, p.cpu};
    for (unsigned k = 0; k < SDL_arraysize(parts); k++) encode_times[k][i - 1] = parts[k];
}

static void record(const void *pixels, unsigned i, Uint64 elapsed, enum backend backend)
{
    struct video_profile p;
    memcpy(&p, (const uint8_t *)pixels + VIDEO_PROFILE_OFFSET, sizeof p);
    require(p.sequence == i + 1, "missing or stale decode profile");
    require(p.start && p.start <= p.input && p.input <= p.copied && p.copied <= p.decoded &&
            p.decoded <= p.downloaded && p.downloaded <= p.converted && p.converted <= p.end &&
            (backend != SOFTWARE || p.downloaded == p.decoded), "decode timestamps");
    Uint64 total = p.end - p.start;
    Uint64 parts[] = {p.copied - p.input, p.decoded - p.copied, p.downloaded - p.decoded,
                      p.converted - p.downloaded, (p.input - p.start) + (p.end - p.converted)};
    Uint64 sum = 0;
    for (unsigned k = 0; k < SDL_arraysize(parts); k++) {
        sum += parts[k];
        if (i) timings[k][i - 1] = parts[k];
    }
    require(sum == total && total <= elapsed, "decode stage sum");
    if (i) {
        timings[5][i - 1] = total;
        timings[6][i - 1] = elapsed - total;
    }
}

static void report_profile(bool encoding, unsigned format)
{
    for (unsigned k = 0; k < SDL_arraysize(stages); k++) {
        Uint64 *t = encoding ? encode_times[k] : timings[k];
        qsort(t, frames, sizeof(*t), compare);
        printf("%s %s ms p50 %.6f p95 %.6f\n", encoding ? "encode" : "decode",
               encoding ? encode_stages[k] : k == 3 && format ? "YUV packing" : stages[k],
               t[p50] / 1e6, t[p95] / 1e6);
    }
}
#endif

int main(int argc, char **argv)
{
    bool save = argc == 3 && !strcmp(argv[1], "encode");
    bool render = argc == 3 && !strcmp(argv[1], "render");
    bool replay = render || (argc == 3 && !strcmp(argv[1], "decode"));
    require(argc == 1 || save || replay, "usage: video-helper [encode|decode|render FILE]");
    FILE *file = argc == 1 ? NULL : fopen(argv[2], save ? "wbx" : "rb");
    require(argc == 1 || file, "open capture");
    enum { budget = 1024 * 1024 - 4096 };
    static uint8_t input[budget];
    SDL_Surface *map = game_map(SDL_PIXELFORMAT_RGBA32);
    SDL_Surface *screen = NULL;
    if (!replay || render) {
        screen = SDL_CreateSurface(W, H, SDL_PIXELFORMAT_RGBA32);
        check(screen && screen->pitch == W * 4);
    }
    SDL_Window *window = NULL;
    SDL_Renderer *renderer = NULL;
    SDL_Texture *texture = NULL;
    unsigned colorspace = 0;
    unsigned formats = 0, format = 0;
    Uint64 upload[frames], present[frames], pipeline[frames];
    if (render) {
        check(SDL_Init(SDL_INIT_VIDEO) &&
              SDL_CreateWindowAndRenderer("video calibration", W, H, SDL_WINDOW_HIDDEN, &window, &renderer));
        formats = n2t_gui_video_formats(renderer);
    }
    n2t_video *enc = replay ? NULL : n2t_video_start();
    n2t_video *dec = save ? NULL : n2t_video_start();
    require((replay || enc) && (save || dec), "start");
    Uint64 et[frames], dt[frames], sizes[frames], elapsed = 0, total = 0, error = 0, samples = 0;
    unsigned ec[4] = {0}, dc[4] = {0};
    enum backend last_e = UNKNOWN, last_d = UNKNOWN;
    size_t max = 0;
    for (unsigned i = 0; i <= frames; i++) {
        if (enc) game_pan(map, screen, i);
        const void *packet, *pixels;
        size_t bytes, len;
        enum backend e = UNKNOWN, d = UNKNOWN;
        uint32_t size;
        bool idr = i % 60 == 0;
        if (replay) {
            require(fread(&size, sizeof size, 1, file) == 1, "packet header");
            bytes = ntohl(size);
            require(bytes && bytes <= budget && fread(input, 1, bytes, file) == bytes, "packet data");
            packet = input;
        }
        Uint64 start = SDL_GetTicksNS(), mid = start;
        if (enc) {
            require(!n2t_video_encode_frame(enc, W, H, N2T_PIXEL_FORMAT_RGBA8, screen->pixels, raw, i != 0), "encode");
            e = finish(enc, &packet, &bytes);
            mid = SDL_GetTicksNS();
            require(e >= NVIDIA && e <= SOFTWARE && bytes <= budget, "encoder result");
            require(n2t_video_is_idr(enc) == idr, "IDR cadence");
            if (i) {
                ec[e]++;
                et[i - 1] = mid - start;
            }
        }
        Uint64 end = mid;
        if (dec) {
            require(!n2t_video_decode_upload(dec, W, H, formats, packet, bytes, !idr), "decode");
            d = finish(dec, &pixels, &len);
            end = SDL_GetTicksNS();
            unsigned actual = n2t_video_upload_format(dec);
            if (!i) format = actual;
            require(actual == format && (!format || (formats & format)) &&
                    len == (format ? W * H * 3 / 2 : raw) && d >= NVIDIA && d <= SOFTWARE, "decoder result");
            if (render) {
                if (!texture || colorspace != n2t_video_upload_colorspace(dec)) {
                    colorspace = n2t_video_upload_colorspace(dec);
                    SDL_DestroyTexture(texture);
                    SDL_PixelFormat pix = n2t_gui_video_format(format);
                    texture = format
                        ? n2t_gui_video_texture(renderer, pix, n2t_gui_video_colorspace(colorspace), W, H)
                        : SDL_CreateTexture(renderer, pix, SDL_TEXTUREACCESS_STREAMING, W, H);
                    check(texture && SDL_SetTextureBlendMode(texture, SDL_BLENDMODE_NONE));
                    printf("renderer=%s formats=%u output=%s\n", SDL_GetRendererName(renderer), formats,
                           format == N2T_VIDEO_NV12 ? "NV12" : format ? "IYUV" : "RGBA");
                }
                Uint64 uploading = SDL_GetTicksNS();
                check(SDL_UpdateTexture(texture, NULL, pixels, format ? W : W * 4));
                Uint64 updated = SDL_GetTicksNS();
                check(SDL_RenderClear(renderer) && SDL_RenderTexture(renderer, texture, NULL, NULL) &&
                      SDL_RenderPresent(renderer));
                Uint64 shown = SDL_GetTicksNS();
                require(mid < end && uploading < updated && updated < shown, "render timestamps");
                if (i) {
                    upload[i - 1] = updated - uploading;
                    present[i - 1] = shown - updated;
                    pipeline[i - 1] = shown - mid;
                }
            }
#ifdef N2T_VIDEO_PROFILE
            record(pixels, i, end - mid, d);
#endif
            if (i) {
                dc[d]++;
                dt[i - 1] = end - mid;
            }
        }
#ifdef N2T_VIDEO_PROFILE
        if (enc) record_encode(packet, i, mid - start, e);
#endif
        if (enc) transition("encoder", i, &last_e, e);
        if (dec) transition("decoder", i, &last_d, d);
        if (idr) independent(packet, bytes);
        if (save) {
            size = htonl(bytes);
            require(fwrite(&size, sizeof size, 1, file) == 1 && fwrite(packet, 1, bytes, file) == bytes, "write capture");
        }
        if (!i) continue; // Cold start
        elapsed += end - start;
        sizes[i - 1] = bytes;
        total += bytes;
        if (bytes > max) max = bytes;
        if (save) continue;
        if (render) {
            // Present invalidates the backbuffer. Redraw for validation outside all timers.
            check(SDL_RenderTexture(renderer, texture, NULL, NULL));
            SDL_Surface *readback = SDL_RenderReadPixels(renderer, NULL);
            check(readback && readback->w == W && readback->h == H &&
                  SDL_ConvertPixels(W, H, readback->format, readback->pixels, readback->pitch,
                                    screen->format, screen->pixels, screen->pitch));
            SDL_DestroySurface(readback);
            pixels = screen->pixels;
        }
        Uint64 current = 0, previous = 0;
        for (int y = 0; y < H; y += 11) {
            const uint8_t *row = (uint8_t *)map->pixels + y * map->pitch;
            for (int x = 0; x < W; x += 13) {
                const uint8_t *p = (const uint8_t *)pixels + 4 * (y * W + x);
                require(p[3] == 255, "opaque output");
                for (int k = 0; k < 3; k++) {
                    int diff = p[k] - row[4 * (x + i * 13 % W) + k];
                    int stale = p[k] - row[4 * (x + (i - 1) * 13 % W) + k];
                    current += diff * diff;
                    previous += stale * stale;
                    samples++;
                }
            }
        }
        require(current < previous, "pan position");
        error += current;
    }
    if (replay) require(fgetc(file) == EOF && !ferror(file), "capture end");
    if (file) require(!fclose(file), "close capture");
    printf(
        "%d frames 1080p serial IPC %.2f fps bytes mean %.1f max %zu Mbps %.3f Mbps@60 %.3f\n",
        frames, frames * 1e9 / elapsed, (double)total / frames, max, total * 8e3 / elapsed, total * 8.0 * 60 / frames / 1e6);
    if (dec) printf("pan pixels=ok sampled RGB PSNR %.2f dB\n", 10 * log10(65025.0 * samples / error));
    qsort(sizes, frames, sizeof(*sizes), compare);
    printf("packet bytes p50 %u p95 %u\n", (unsigned)sizes[p50], (unsigned)sizes[p95]);
    if (enc) report("encode", et, ec);
    if (dec) report("decode", dt, dc);
#ifdef N2T_VIDEO_PROFILE
    if (enc) {
        printf("encode input rgba %u planar %u\n", packed, frames - packed);
        report_profile(true, 0);
    }
    if (dec) report_profile(false, format);
#endif
    if (render) {
        report("upload", upload, dc);
        report("present", present, dc);
        report("pipeline", pipeline, dc);
        SDL_DestroyTexture(texture);
        SDL_DestroyRenderer(renderer);
        SDL_DestroyWindow(window);
        SDL_Quit();
    }
    n2t_video_stop(enc);
    n2t_video_stop(dec);
    SDL_DestroySurface(screen);
    SDL_DestroySurface(map);
}
