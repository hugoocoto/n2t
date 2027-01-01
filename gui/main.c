#define SDL_MAIN_USE_CALLBACKS 1
#include <SDL3/SDL.h>
#include <SDL3/SDL_main.h>

#include "n2t_client.h"
#include "n2t_keymap.h"
#ifdef __linux__
#include "n2t_video.h"
#define VIDEO_CAPS (N2T_CAP_REMOTE_REPLAY | N2T_CAP_RASTER_TILE)
#endif
#include "n2t_gui_config.h"
#include "n2t_gui_input.h"
#include "n2t_gui_wayland_scroll.h"
#include "n2t_paste.h"
#include "n2t_gui_render.h"
#include <errno.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef __EMSCRIPTEN__
#include "wasm/n2t_wasm_ws.h"
#include <emscripten/emscripten.h>
#include <emscripten/html5.h>
#else
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <sys/stat.h>
#include "n2t_fd_internal.h"
#include "n2t_gui_upload.h"
#include "n2t_log.h"
#include "../tools/cli/native/desktop_title.h"
#include <unistd.h>
#endif

typedef struct {
    bool enabled, pending;
    Uint64 start, last, gap, sent, rtt, input, response, received;
    unsigned frames;
    n2t_gui_stats text;
} viewer_stats;

typedef struct {
    viewer_stats stats;
#ifdef __linux__
    n2t_video *decoder;
    const void *video_pixels;
    size_t video_bytes;
    n2t_h264_failed video;
    uint32_t video_stream, decoder_stream;
    bool video_commit;
    uint64_t video_base, exact_sequence;
    uint32_t exact_stream;
#endif
    bool stats_key;
    n2t_gui_config cfg;
    n2t_origin origin;
    n2t_gui_notice notice;
#ifndef __EMSCRIPTEN__
    gui_upload upload;
    Uint64 notice_until;
    int close_fd, tab_fd;
    char tab_frame[4 + 4096 + 1];
    size_t tab_used;
    bool connecting;
    pthread_t worker;
    atomic_int handshake;
    unsigned attempts;
    Uint64 deadline, stable, next_check, show_by, active_until;
    const char *live_path;
    struct stat last;
    bool hide_mouse;
#ifdef N2T_GUI_GPU_LINK
    bool gpu;
#endif
#endif
    SDL_Window *window;
    SDL_Renderer *sdl;
    n2t_gui_renderer *renderer;
    n2t_client *client;
    bool desktop, desktop_closed, detached;
    bool desktop_focused, focus_pending, desktop_has_layers, clipboard_bound;
    uint64_t revision, input_epoch, focus_nonce;
    uint32_t session, root, tab_session;
    bool tab_read_only;
    unsigned pending_lists;
    struct { uint32_t id, clients; } *sessions;
    size_t count, next;
    Uint64 retry, next_upload;
    n2t_surface_configure geometry;
    uint32_t shm_stream, shm_buffer;
    uint64_t shm_sequence;
    bool shm_skip;
    SDL_MouseButtonFlags pressed;
    SDL_FPoint pointer;
    bool ready, dirty, frames_pending, hovering, pending_move, submitted_input;
    bool wayland, pinching;
    uint16_t finger_axes;
    SDL_FPoint pinch_origin;
    float pinch_scale;
    n2t_gui_clipboard clipboard;
    n2t_gui_mapped_event move_event;
} app;

static const char mime[] = "text/plain;charset=utf-8";

static SDL_AppResult failure(const char *where, int rc)
{
    const char *error = rc ? strerror(-rc) : SDL_GetError();
#ifndef __EMSCRIPTEN__
    n2t_log_msg(N2T_LOG_ERROR, "%s: %s", where, error);
#endif
    fprintf(stderr, "n2t-gui: %s: %s\n", where, error);
    return SDL_APP_FAILURE;
}

static int update_stats(app *a, Uint64 now, Uint64 received)
{
    viewer_stats *s = &a->stats;
    Uint64 elapsed = now - s->start;
    if (s->start && elapsed < SDL_NS_PER_SECOND) return 0;

    n2t_gui_stats *text = &s->text;
    snprintf(text->fps, sizeof text->fps, "FPS   %6.1f", elapsed ? s->frames * 1e9 / elapsed : 0);
    if (s->frames && s->gap)
        snprintf(text->frame, sizeof text->frame, "Frame %6.1f ms", s->gap / 1e6);
    else strcpy(text->frame, "Frame     -- ms");
    if (s->rtt)
        snprintf(text->ping, sizeof text->ping, "Ping  %6.1f ms", s->rtt / 1e6);
    else strcpy(text->ping, "Ping      -- ms");
    if (s->response)
        snprintf(text->input, sizeof text->input, "In>Frm %6.1fms", s->response / 1e6);
    else strcpy(text->input, "In>Frm     --ms");
    double rate = s->start && elapsed ? (received - s->received) * 1e9 / elapsed : 0;
    if (rate >= 1e6) snprintf(text->rx, sizeof text->rx, "Rx proto %4.2f MB/s", rate / 1e6);
    else if (rate >= 1e3) snprintf(text->rx, sizeof text->rx, "Rx proto %4.2f kB/s", rate / 1e3);
    else snprintf(text->rx, sizeof text->rx, "Rx proto %4.0f  B/s", rate);
    const char *name = SDL_GetRendererName(a->sdl);
    snprintf(text->renderer, sizeof text->renderer, "SDL   %s", name ? name : "unknown");
    const char *model = NULL;
#ifdef __linux__
    if (name && !strncmp(name, "opengl", 6) && a->window && SDL_GL_GetCurrentWindow() == a->window) {
        typedef const unsigned char *(*gl_string)(unsigned);
        gl_string get_string = (gl_string)SDL_GL_GetProcAddress("glGetString");
        if (get_string) model = (const char *)get_string(0x1F01); /* GL_RENDERER */
    }
#endif
#if defined(SDL_PROP_GPU_DEVICE_NAME_STRING) && defined(SDL_PROP_RENDERER_GPU_DEVICE_POINTER)
    SDL_GPUDevice *gpu = SDL_GetPointerProperty(SDL_GetRendererProperties(a->sdl),
                                                SDL_PROP_RENDERER_GPU_DEVICE_POINTER, NULL);
    if (gpu) model = SDL_GetStringProperty(SDL_GetGPUDeviceProperties(gpu), SDL_PROP_GPU_DEVICE_NAME_STRING, NULL);
#endif
    text->device[0] = 0;
    if (model) {
        strcpy(text->device, "Device ");
        SDL_utf8strlcpy(text->device + 7, model, 43);
    }
    s->received = received;
    s->response = 0;
    s->frames = 0;
    s->start = now;
    s->rtt = 0;
    a->dirty = true;
    if (s->sent && now - s->sent < 5 * SDL_NS_PER_SECOND) return 0;
    /* Count down from UINT64_MAX to stay separate from focus nonces. */
    s->sent = now;
    return n2t_client_ping(a->client, ~now);
}

static int present_size(app *a, int w, int h, uint32_t ack_stream)
{
    bool frames_only = a->frames_pending && !a->dirty && !ack_stream;
    a->frames_pending = a->dirty = false;
    bool hidden = w <= 0 || h <= 0 || (SDL_GetWindowFlags(a->window) & SDL_WINDOW_MINIMIZED);
    if (hidden) a->notice.shown = false;
    if (hidden || (frames_only && n2t_gui_renderer_frames_unchanged(a->renderer))) {
        a->stats.pending = false;
#ifdef __linux__
        a->exact_stream = 0;
#endif
        return 0;
    }
    const char *status = a->root || (a->desktop && a->revision) ? NULL :
        !a->ready ? "Connecting..." :
        a->desktop ? "Waiting for a desktop..." :
        a->session || a->cfg.surface_id ? "Waiting for a surface..." : "Waiting for a session...";
    viewer_stats *s = &a->stats;
    if (s->enabled) {
        s->text.peers[0] = 0;
        if (a->session && a->next && a->sessions[a->next - 1].id == a->session)
            snprintf(s->text.peers, sizeof s->text.peers, "Listed clients %u", a->sessions[a->next - 1].clients);
    }
    int rc = n2t_gui_renderer_viewer(a->renderer, a->root, ack_stream, w, h, status, &a->origin,
                                     s->enabled ? &s->text : NULL, &a->notice);
#ifdef __linux__
    if (!rc && a->exact_stream && !status && h > n2t_gui_origin_height(&a->origin))
        n2t_video_trace("exact", a->exact_stream, a->exact_sequence, 0, NULL);
    a->exact_stream = 0;
#endif
    if (!rc && s->pending && !status && h > n2t_gui_origin_height(&a->origin)) {
        Uint64 now = SDL_GetTicksNS();
        if (s->last) s->gap = now - s->last;
        s->last = now;
        ++s->frames;
        if (s->input && now - s->input <= SDL_NS_PER_SECOND)
            s->response = now - s->input;
        s->input = 0;
    }
    s->pending = false;
    return rc;
}

static int present(app *a)
{
    int w, h;
    return SDL_GetRenderOutputSize(a->sdl, &w, &h) ? present_size(a, w, h, 0) : -EIO;
}

static void submitted(app *a, const n2t_gui_mapped_event *e)
{
    a->submitted_input = true;
    if (!a->stats.enabled) return;
    if ((e->opcode == N2T_OP_KEY_EVENT && e->key.action != N2T_KEY_ACTION_RELEASE &&
         (e->scancode < SDL_SCANCODE_LCTRL || e->scancode > SDL_SCANCODE_RGUI)) ||
        e->opcode == N2T_OP_TEXT_INPUT ||
        (e->opcode == N2T_OP_SCROLL_EVENT && (e->scroll.dx || e->scroll.dy)) ||
        (e->opcode == N2T_OP_POINTER_EVENT && e->pointer.action == N2T_POINTER_ACTION_PRESS))
        a->stats.input = e->timestamp ? e->timestamp : SDL_GetTicksNS();
}

static int desktop_event(app *a, n2t_gui_mapped_event *e)
{
    if (e->opcode == N2T_OP_RESIZE_EVENT) {
        if (!e->resize.width || !e->resize.height) return 0;
        n2t_desktop_output_size size = {e->resize.width, e->resize.height, e->resize.scale};
        return n2t_client_desktop_output_size(a->client, &size);
    }
    if (e->opcode != N2T_OP_FOCUS_EVENT && !a->revision) return 0;
    uint8_t small[32], *body = small;
    int n;
    switch (e->opcode) {
    case N2T_OP_FOCUS_EVENT:
        n = n2t_encode_focus_event(small, sizeof small, &e->focus);
        break;
    case N2T_OP_KEY_EVENT:
        n = n2t_encode_key_event(small, sizeof small, &e->key);
        break;
    case N2T_OP_CLIPBOARD_SET: {
        size_t size = 8 + e->clipboard.mime.len + e->clipboard.data.len;
        if (size + 22 > n2t_client_get_info(a->client)->max_payload_len) return -EMSGSIZE;
        if (!(body = malloc(size))) return -ENOMEM;
        n = n2t_encode_clipboard_set(body, size, &e->clipboard);
        break;
    }
    case N2T_OP_TEXT_INPUT:
    case N2T_OP_TEXT_EDITING: {
        bool editing = e->opcode == N2T_OP_TEXT_EDITING;
        size_t size = editing ? 12 + e->editing.text.len : 4 + e->text.text.len;
        if (size + 22 > n2t_client_get_info(a->client)->max_payload_len) return -EMSGSIZE;
        if (size > sizeof small && !(body = malloc(size))) return -ENOMEM;
        n = editing ? n2t_encode_text_editing(body, size, &e->editing) :
                      n2t_encode_text_input(body, size, &e->text);
        break;
    }
    case N2T_OP_POINTER_EVENT:
        if (e->pointer.action == N2T_POINTER_ACTION_MOVE) e->pointer.button = 0;
        if (e->pointer.button > 32 || !isfinite(e->pointer.x) || !isfinite(e->pointer.y) ||
            (!e->pointer.button && (e->pointer.action == N2T_POINTER_ACTION_PRESS ||
                                    e->pointer.action == N2T_POINTER_ACTION_RELEASE))) return 0;
        n = n2t_encode_pointer_event(small, sizeof small, &e->pointer);
        break;
    case N2T_OP_SCROLL_EVENT: {
        if (!isfinite(e->scroll_x) || !isfinite(e->scroll_y) ||
            !isfinite(e->scroll.dx) || !isfinite(e->scroll.dy)) return 0;
        n2t_desktop_scroll scroll = {e->scroll_x, e->scroll_y, e->scroll.dx, e->scroll.dy,
                                     e->scroll.modifiers};
        n = n2t_encode_desktop_scroll(small, sizeof small, &scroll);
        break;
    }
    default:
        return 0;
    }
    n2t_desktop_input input = {a->revision, a->input_epoch, e->opcode, {body, n}};
    int rc = n < 0 ? n : n2t_client_desktop_input(a->client, &input);
    if (!rc && e->opcode == N2T_OP_FOCUS_EVENT) {
        if (!e->focus.focused) {
            a->desktop_focused = a->focus_pending = false;
        } else if (!a->desktop_focused && !a->focus_pending) {
            /* A delayed tab switch can advance the epoch before the blur scene. */
            rc = n2t_client_ping(a->client, ++a->focus_nonce);
            a->focus_pending = !rc;
        }
    } else if (!rc) submitted(a, e);
    if (body != small) free(body);
    return rc;
}

static int request_target(app *a)
{
    a->retry = 0;
    a->desktop = (n2t_client_get_info(a->client)->caps & N2T_CAP_DESKTOP_OUTPUT) != 0;
    if (a->desktop) {
        a->desktop_focused = a->focus_pending = false;
#ifndef __EMSCRIPTEN__
        a->deadline = 0;
        a->stable = SDL_GetTicks() + 2000;
#endif
        int w, h;
        if (!SDL_GetRenderOutputSize(a->sdl, &w, &h)) return -EIO;
        n2t_gui_mapped_event size = {.opcode = N2T_OP_RESIZE_EVENT,
                                     .resize = {w, n2t_gui_content(w, h, &a->origin).h,
                                                SDL_GetWindowPixelDensity(a->window)}};
        int rc = desktop_event(a, &size);
        bool focused = (SDL_GetWindowFlags(a->window) & SDL_WINDOW_INPUT_FOCUS) != 0;
        n2t_gui_mapped_event focus = {.opcode = N2T_OP_FOCUS_EVENT, .focus = {focused}};
        if (!rc) rc = desktop_event(a, &focus);
#ifndef __EMSCRIPTEN__
        if (!rc && a->close_fd >= 0 && !SDL_strncmp(a->cfg.connect_uri, "ssh://", 6))
            send(a->close_fd, "R", 1, N2T_SEND_FLAGS);
#endif
        return rc;
    }
    if (a->cfg.surface_id && !a->cfg.session_name) {
        a->detached = false;
        return n2t_client_surface_attach(a->client, a->cfg.surface_id);
    }
    ++a->pending_lists;
    return n2t_client_session_list(a->client);
}

/* SESSION_LIST has no surface IDs. When direct attachment needs membership,
 * try one session at a time. SESSION_ATTACH also replays its visible trees. */
static int join_next(app *a)
{
    a->dirty = true;
    if (a->next == a->count) {
        a->retry = SDL_GetTicks() + 1000;
        return 0;
    }
    a->detached = false;
    a->session = a->sessions[a->next++].id;
    int rc = n2t_client_session_attach(a->client, a->session, a->cfg.read_only || a->tab_read_only);
    if (!rc && a->cfg.surface_id)
        rc = n2t_client_surface_attach(a->client, a->cfg.surface_id);
    return rc;
}

static int select_session(app *a, n2t_bytes records)
{
    free(a->sessions);
    a->sessions = NULL;
    a->next = a->count = 0;
    if (records.len) {
        a->sessions = calloc(records.len / 12 + 1, sizeof *a->sessions);
        if (!a->sessions) return -ENOMEM;
    }
    const char *name = a->cfg.session_name;
    const char *resolved = name && !a->tab_session ? getenv("N2T_VIEW_SESSION_ID") : NULL;
    while (records.len) {
        n2t_session_info s;
        int n = n2t_decode_session_info(&s, records.data, records.len);
        if (n <= 0 || !s.session_id) return -EPROTO;
        char id[11];
        if (resolved) snprintf(id, sizeof id, "%u", s.session_id);
        bool match = a->tab_session ? s.session_id == a->tab_session :
            resolved ? !strcmp(resolved, id) :
            !name || (strlen(name) == s.name.len && !memcmp(name, s.name.data, s.name.len));
        if (match) {
            a->sessions[a->count].id = s.session_id;
            a->sessions[a->count++].clients = s.clients;
        }
        records.data += n;
        records.len -= n;
    }
    if ((name || a->tab_session) && a->count > 1) return -EINVAL;
    return join_next(a);
}

static void invalidate_clipboard(app *a)
{
    ++a->clipboard.generation;
    SDL_free(a->clipboard.pushed);
    a->clipboard.pushed = NULL;
}

#ifndef __EMSCRIPTEN__
static void upload_status(app *a, const char *status)
{
    SDL_free(a->upload.data);
    a->upload.data = NULL;
    a->upload.deadline = 0;
    SDL_strlcpy(a->notice.text, status, sizeof a->notice.text);
    a->notice_until = *status ? SDL_GetTicks() + 4000 : 0;
    a->dirty = true;
}
#endif

static void invalidate_target(app *a)
{
    invalidate_clipboard(a);
#ifndef __EMSCRIPTEN__
    if (a->upload.deadline) a->upload.target_lost = true;
    else if (a->upload.data) upload_status(a, "");
#endif
}

static void clear_gestures(app *a)
{
    a->finger_axes = 0;
    a->pinching = false;
    a->pinch_scale = 0;
}

static void clear_hover(app *a)
{
    a->hovering = false;
    if (a->desktop && a->pressed) return; /* The desktop retains pointer capture. */
    clear_gestures(a);
}

#ifdef __linux__
static void stop_decoder(app *a)
{
    n2t_video_stop(a->decoder);
    a->decoder = NULL;
    a->decoder_stream = 0;
    a->video_pixels = NULL;
    a->video_stream = 0;
    a->video_commit = false;
}

static int upload_video(app *a, uint32_t id)
{
    if (!a->video_pixels ||
        !n2t_gui_renderer_video_target(a->renderer, id, a->video.width, a->video.height))
        return -EINVAL;
    unsigned format = n2t_video_upload_format(a->decoder);
    const char *backend = n2t_video_backend_name(a->decoder);
    return format ? n2t_gui_renderer_commit_yuv(a->renderer, id, format,
                    n2t_video_upload_colorspace(a->decoder), a->video_pixels, a->video_bytes, backend)
                  : n2t_gui_renderer_commit_video(a->renderer, id, a->video_pixels, backend);
}

static int finish_video(app *a)
{
    n2t_h264_failed m = a->video;
    if (a->decoder && !a->video_pixels) {
        int rc = n2t_video_finish(a->decoder, &a->video_pixels, &a->video_bytes);
        if (!rc) return 0;
        if (rc > 0) n2t_video_stage("decoded", a->video_stream, m.sequence);
        if (rc < 0) {
            n2t_video_stop(a->decoder);
            a->decoder = NULL;
            a->video_pixels = NULL;
        }
    }
    if (!a->video_commit) return 0;
    uint32_t id = a->video_stream;
    a->video_stream = 0;
    a->video_commit = false;
    int w, h;
    a->exact_stream = 0;
    if (a->video_pixels) n2t_video_stage("upload", id, m.sequence);
    if (SDL_GetRenderOutputSize(a->sdl, &w, &h) && !upload_video(a, id)) {
        n2t_video_stage("uploaded", id, m.sequence);
        bool visible = w > 0 && h > n2t_gui_origin_height(&a->origin) &&
                       !(SDL_GetWindowFlags(a->window) & SDL_WINDOW_MINIMIZED);
        a->stats.pending = a->stats.enabled && visible;
        if (!present_size(a, w, h, id)) {
            if (visible) {
                n2t_video_stage("presented", id, m.sequence);
                n2t_video_trace("present", id, m.sequence, a->video_base, a->decoder);
            }
            int rc = n2t_client_frame_ack(a->client, id, m.sequence, 2);
            if (!rc) {
                n2t_video_stage("ack", id, m.sequence);
                a->decoder_stream = id;
            } else stop_decoder(a);
            return rc;
        }
        n2t_gui_renderer_discard_video(a->renderer, id);
    }
    stop_decoder(a);
    n2t_video_trace("failed", id, m.sequence, a->video_base, NULL);
    return n2t_client_h264_failed(a->client, id, m.sequence, m.width, m.height);
}
/* Decoded pixels stay valid until the decoder starts its next frame. */
static void restore_video(app *a)
{
    if (a->decoder_stream) upload_video(a, a->decoder_stream);
}
#else
static void restore_video(app *a) { (void)a; }
#endif

static int leave(app *a)
{
#ifdef __linux__
    stop_decoder(a);
    a->exact_stream = 0;
#endif
    int rc = a->session ? n2t_client_session_detach(a->client, a->session) : 0;
    invalidate_target(a);
    a->clipboard.host_changed = false;
    n2t_gui_renderer_reset(a->renderer);
    a->pending_move = false;
    a->stats.input = 0;
    a->root = a->session = 0;
    a->detached = true;
    a->pressed = 0;
    a->origin.read_only = a->cfg.read_only || a->tab_read_only;
    clear_hover(a);
    a->dirty = true;
    SDL_SetWindowTitle(a->window, a->cfg.title);
    return rc;
}

static bool writable(app *a)
{
    return a->root && !a->origin.read_only;
}

static int sync_keymap(app *a)
{
    if (!a->client || a->origin.read_only || !(n2t_client_get_info(a->client)->caps & N2T_CAP_KEYMAP) ||
        (a->desktop ? !a->desktop_focused || !a->desktop_has_layers : !a->root)) return 0;

    static const SDL_Keymod mods[] = {0, SDL_KMOD_SHIFT, SDL_KMOD_MODE, SDL_KMOD_MODE | SDL_KMOD_SHIFT};
    uint8_t levels[N2T_LAYOUT_BYTES] = {0};
    for (unsigned i = 0; i < N2T_LAYOUT_KEYS; i++) {
        for (unsigned j = 0; j < 4; j++) {
            SDL_Keycode c = SDL_GetKeyFromScancode(n2t_layout_hid(i), mods[j], false);
            if (n2t_layout_scalar(c)) {
                uint32_t le = SDL_Swap32LE(c);
                memcpy(levels + 16 * i + 4 * j, &le, 4);
            }
        }
    }
    n2t_keymap map = {{levels, sizeof levels}};
    if (!n2t_valid_keymap(map.levels)) return 0;
    if (!a->desktop) return n2t_client_send_keymap(a->client, a->root, &map);
    uint8_t body[4 + sizeof levels];
    int n = n2t_encode_keymap(body, sizeof body, &map);
    if (n < 0) return n;
    n2t_desktop_input input = {a->revision, a->input_epoch, N2T_OP_KEYMAP, {body, n}};
    return n2t_client_desktop_input(a->client, &input);
}

static int sync_viewer(app *a)
{
    bool focused = (SDL_GetWindowFlags(a->window) & SDL_WINDOW_INPUT_FOCUS) != 0;
    int rc = n2t_client_send_focus(a->client, a->root, focused);
    if (!rc && focused) rc = sync_keymap(a);
    int w, h;
    if (!rc && a->cfg.resize_policy != N2T_RESIZE_POLICY_FIXED_SCALED &&
        SDL_GetRenderOutputSize(a->sdl, &w, &h) && w > 0 && h > n2t_gui_origin_height(&a->origin))
        rc = n2t_client_send_resize(a->client, a->root, w, n2t_gui_content(w, h, &a->origin).h,
                                    SDL_GetWindowPixelDensity(a->window));
    return rc;
}

static int configure(app *a, uint32_t id, n2t_surface_configure m)
{
    if (!id || !m.width || !m.height || !isfinite(m.scale) || m.scale <= 0) return -EPROTO;
    int rc = n2t_gui_renderer_configure(a->renderer, id, m.width, m.height);
    if (rc) return rc;
    a->dirty = true;
    if (id != a->root && (a->root || (a->cfg.surface_id && id != a->cfg.surface_id))) return 0;
    bool first = !a->root;
    if (first) invalidate_target(a);
    a->root = id;
    a->geometry = m;
    return first && writable(a) ? sync_viewer(a) : 0;
}

#define DECODE(type) \
    n2t_##type m; \
    if (n2t_decode_##type(&m, p, len) != (int)len) return -EPROTO

static int sync_clipboard(app *a, bool paste);

static int dispatch(app *a, n2t_header h, const uint8_t *p, size_t len, int *fd)
{
    uint32_t id = h.target_id;
    n2t_gui_renderer *r = a->renderer;
#ifdef __linux__
    if (a->decoder_stream && a->decoder_stream == id &&
        (h.opcode == N2T_OP_SURFACE_CONFIGURE || h.opcode == N2T_OP_SURFACE_DESTROY ||
         h.opcode == N2T_OP_RASTER_TILE ||
         h.opcode == N2T_OP_DRAW_LIST || h.opcode == N2T_OP_SHM_ATTACH ||
         (h.opcode == N2T_OP_FRAME_COMMIT && !a->video_stream)))
        stop_decoder(a);
    if (a->video_stream && h.opcode == N2T_OP_FRAME_COMMIT) {
        if (a->video_commit || id != a->video_stream ||
            h.flags != N2T_FLAG_END_OF_FRAME || *fd >= 0) return -EPROTO;
        DECODE(frame_commit);
        if (m.sequence != a->video.sequence) return -EPROTO;
        a->video_commit = true;
        return 0;
    }
#endif
    if (a->shm_buffer && (id != a->shm_stream ||
        (h.opcode != N2T_OP_SHM_DAMAGE && h.opcode != N2T_OP_FRAME_COMMIT)))
        return -EPROTO;
#ifdef N2T_GUI_GPU_LINK
    if (h.opcode == N2T_OP_GPU_LINK) {
        DECODE(gpu_link);
        if (!id || !m.link_id || *fd < 0 || !a->gpu ||
            !(n2t_client_get_info(a->client)->caps & N2T_CAP_GPU_LINK)) return -EPROTO;
        if (!a->detached && (!a->desktop || n2t_gui_renderer_stream_generation(r, id)) &&
            n2t_gui_renderer_gpu_link(r, id, *fd)) *fd = -1;
        return 0;
    }
    if (h.opcode == N2T_OP_GPU_READY) {
        DECODE(gpu_ready);
        return !id || !m.link_id || !(n2t_client_get_info(a->client)->caps & N2T_CAP_GPU_LINK)
               ? -EPROTO : 0;
    }
#endif
    if (h.opcode == N2T_OP_PONG) {
        DECODE(pong);
        if (id || h.flags) return -EPROTO;
        if (a->stats.sent && m.nonce == ~a->stats.sent) {
            a->stats.rtt = SDL_GetTicksNS() - a->stats.sent;
            a->stats.sent = 0;
            return 0;
        }
        if (!a->desktop || !a->focus_pending || m.nonce != a->focus_nonce) return 0;
        a->focus_pending = false;
        a->desktop_focused = true;
        int layout_rc = sync_keymap(a);
        if (layout_rc) return layout_rc;
        return a->clipboard.host_changed ? sync_clipboard(a, false) : 0;
    }
    if (h.opcode == N2T_OP_H264_FRAME) {
#ifdef __linux__
        DECODE(h264_frame);
        const n2t_client_info *info = n2t_client_get_info(a->client);
        uint64_t required = VIDEO_CAPS | N2T_CAP_H264;
        if ((info->caps & required) != required || info->minor < 2 ||
            info->role != N2T_CLIENT_ROLE_VIEWER || h.flags || *fd >= 0 ||
            !id || !m.sequence || !m.packet.len || len > info->max_payload_len ||
            len > N2T_MAX_PAYLOAD_LEN || !m.width || !m.height || ((m.width | m.height) & 1) ||
            m.width > 4096 || m.height > 4096 || m.width * m.height > 4096 * 2160) return -EPROTO;
        if (a->detached) return 0;
        if ((a->desktop && !n2t_gui_renderer_stream_generation(r, id)) ||
            !n2t_gui_renderer_video_target(r, id, m.width, m.height)) return -EPROTO;
        if (a->decoder_stream != id || a->video.width != m.width || a->video.height != m.height ||
            (m.base_sequence && (m.base_sequence != a->video.sequence || m.sequence <= m.base_sequence)))
            stop_decoder(a);
        if (!m.base_sequence && !a->decoder) a->decoder = n2t_video_start();
        a->video_pixels = NULL;
        if (a->decoder) n2t_video_stage("decode", id, m.sequence);
        if (a->decoder && n2t_video_decode_upload(a->decoder, m.width, m.height, n2t_gui_video_formats(a->sdl),
                                                 m.packet.data, m.packet.len, m.base_sequence != 0))
            stop_decoder(a);
        a->decoder_stream = 0;
        a->video = (n2t_h264_failed){m.sequence, m.width, m.height};
        a->video_base = m.base_sequence;
        a->video_stream = id;
        return 0;
#else
        return -EPROTO;
#endif
    }
    /* An output has no direct session or surface controls. */
    if (a->desktop) {
        switch (h.opcode) {
        case N2T_OP_DESKTOP_SCENE: {
            DECODE(desktop_scene);
            if (id || h.flags || m.revision < a->revision || m.input_epoch < a->input_epoch)
                return -EPROTO;
#ifdef __linux__
            uint32_t stream = a->decoder_stream;
            uint64_t generation = stream ? n2t_gui_renderer_stream_generation(r, stream) : 0;
#endif
            int rc = n2t_gui_renderer_scene(r, m);
            if (rc) return rc;
#ifdef __linux__
            if (stream && (generation != n2t_gui_renderer_stream_generation(r, stream) ||
                !n2t_gui_renderer_video_target(r, stream, a->video.width, a->video.height)))
                stop_decoder(a);
#endif
            if (a->input_epoch != m.input_epoch) {
                /* A focus-on-press may still need the matching button release. */
                clear_gestures(a);
                /* The first focus after a drop can itself advance the epoch. */
                if (!a->desktop_focused && a->focus_pending) invalidate_clipboard(a);
                else invalidate_target(a);
                if (a->clipboard_bound) a->clipboard.host_changed = false;
                a->pending_move = false;
                if (a->input_epoch) SDL_ClearComposition(a->window);
            }
            bool layout_changed = a->input_epoch != m.input_epoch || !a->desktop_has_layers;
            a->revision = m.revision;
            a->input_epoch = m.input_epoch;
            a->desktop_has_layers = m.layers.len != 0;
            if (layout_changed) {
                int layout_rc = sync_keymap(a);
                if (layout_rc) return layout_rc;
            }
            a->dirty = true;
            return a->clipboard.host_changed ? sync_clipboard(a, false) : 0;
        }
        case N2T_OP_CLIPBOARD_SET:
            break;
        case N2T_OP_DRAW_LIST:
        case N2T_OP_SHM_ATTACH:
        case N2T_OP_SHM_DAMAGE:
        case N2T_OP_RASTER_TILE:
        case N2T_OP_CURSOR_PRESENCE:
        case N2T_OP_FRAME_COMMIT:
            if (!n2t_gui_renderer_stream_generation(r, id)) return -EPROTO;
            break;
        case N2T_OP_ERROR: {
            DECODE(error);
            if (!id && !h.flags && !m.code && !m.failed_opcode && !m.message.len) {
                a->desktop_closed = true;
                return 0;
            }
#ifndef __EMSCRIPTEN__
            n2t_log_msg(N2T_LOG_WARN, "Desktop error (%d)", m.code);
#endif
            SDL_Log("Desktop rejected %s (%d)", n2t_opcode_name(m.failed_opcode), m.code);
            return 0;
        }
        default:
            return 0;
        }
    }
    /* Probe replays can supply BLIT sources. Only drain stale frames after detach. */
    if (a->detached && h.opcode >= N2T_OP_SURFACE_DESTROY &&
        h.opcode != N2T_OP_SHM_ATTACH && h.opcode != N2T_OP_SHM_DAMAGE &&
        h.opcode != N2T_OP_FRAME_COMMIT && h.opcode != N2T_OP_CLIPBOARD_DATA)
        return 0;
    switch (h.opcode) {
    case N2T_OP_SESSION_LIST_REPLY: {
        DECODE(session_list_reply);
        /* Only the list requested after the last detach can select the new target. */
        if (a->tab_session && !a->pending_lists) return -EPROTO;
        if (a->pending_lists && --a->pending_lists) return 0;
        /* Lease withdrawal can discard GET replies queued before this barrier. */
        if (a->detached) a->clipboard.outstanding = 0;
        return select_session(a, m.sessions);
    }
    case N2T_OP_ERROR: {
        DECODE(error);
        if (m.failed_opcode == N2T_OP_SURFACE_ATTACH && !a->root) {
            if (!a->session) return n2t_client_session_list(a->client);
            int rc = leave(a);
            return rc ? rc : join_next(a);
        }
        if (m.failed_opcode == N2T_OP_SESSION_ATTACH && !a->cfg.surface_id) {
            if (a->detached) return 0;
            a->session = 0;
            return join_next(a);
        }
        if (m.failed_opcode == N2T_OP_CLIPBOARD_GET)
            n2t_gui_clipboard_reply(&a->clipboard, false);
        else {
#ifndef __EMSCRIPTEN__
            n2t_log_msg(N2T_LOG_WARN, "Server rejected %s (%d)", n2t_opcode_name(m.failed_opcode), m.code);
#endif
            SDL_Log("Server rejected %s (%d)", n2t_opcode_name(m.failed_opcode), m.code);
        }
        return 0;
    }
    case N2T_OP_SHARE_POLICY: {
        DECODE(share_policy);
        if (id == a->session) {
            bool read_only = a->cfg.read_only || a->tab_read_only || m.read_only;
            if (a->origin.read_only == read_only) return 0;
            invalidate_target(a);
            a->origin.read_only = read_only;
            a->dirty = true;
            if (writable(a)) return sync_viewer(a);
            a->pressed = 0;
            clear_hover(a);
            a->pending_move = false;
        }
        return 0;
    }
    case N2T_OP_SURFACE_CONFIGURE: {
        DECODE(surface_configure);
        return configure(a, id, m);
    }
    case N2T_OP_SURFACE_TITLE: {
        DECODE(surface_title);
        if (id != a->root) return 0;
        char *title = SDL_strndup(m.title.data, m.title.len);
        if (!title) return -ENOMEM;
        SDL_SetWindowTitle(a->window, *title ? title : a->cfg.title);
        SDL_free(title);
        return 0;
    }
    case N2T_OP_SURFACE_DESTROY: {
        if (len || !id) return -EPROTO;
        a->dirty = true;
        int rc = n2t_gui_renderer_remove_surface(r, id);
        if (rc || id != a->root) return rc;
        a->retry = SDL_GetTicks() + 250;
        return leave(a);
    }
    case N2T_OP_DRAW_LIST:
        return n2t_gui_renderer_stage_draw_list(r, id, p, len);
    case N2T_OP_RASTER_TILE: {
        DECODE(raster_tile);
        const n2t_client_info *info = n2t_client_get_info(a->client);
        /* Raw tiles are also the fallback for SHM replay. */
        if (h.flags) {
            uint64_t codec = h.flags == N2T_FLAG_COMPRESSED_LZ4 ? N2T_CAP_LZ4 :
                             h.flags == N2T_FLAG_COMPRESSED_ZSTD ? N2T_CAP_ZSTD : 0;
            if (!(info->caps & N2T_CAP_RASTER_TILE) || !(info->caps & codec)) return -EPROTO;
        }
        if (len > info->max_payload_len || (uint64_t)m.stride * m.h > info->max_payload_len)
            return -EMSGSIZE;
        return n2t_gui_renderer_apply_raster_tile(r, id, h.flags, &m);
    }
#ifndef __EMSCRIPTEN__
    case N2T_OP_SHM_ATTACH: {
        DECODE(shm_attach);
        if (!id || !m.buffer_id || *fd < 0) return -EPROTO;
        a->shm_stream = id;
        a->shm_buffer = m.buffer_id;
        a->shm_sequence = 0;
        a->shm_skip = a->detached;
        if (a->shm_skip) return 0;
        int rc = n2t_gui_renderer_apply_shm_attach(r, id, &m, *fd);
        if (rc == -E2BIG) {
            a->shm_skip = true;
            return 0;
        }
        if (!rc) *fd = -1;
        return rc;
    }
    case N2T_OP_SHM_DAMAGE: {
        DECODE(shm_damage);
        if (!m.sequence || !a->shm_buffer || m.buffer_id != a->shm_buffer ||
            (a->shm_sequence && m.sequence != a->shm_sequence)) return -EPROTO;
        a->shm_sequence = m.sequence;
        return a->shm_skip ? 0 : n2t_gui_renderer_apply_shm_damage(r, id, &m);
    }
#else
    case N2T_OP_SHM_ATTACH:
    case N2T_OP_SHM_DAMAGE:
        (void)fd;
        return -EPROTO;
#endif
    case N2T_OP_COMPOSE_EMBED: {
        DECODE(compose_embed);
        a->dirty = true;
        return n2t_gui_renderer_apply_compose_embed(r, id, &m);
    }
    case N2T_OP_COMPOSE_REMOVE: {
        DECODE(compose_remove);
        a->dirty = true;
        return n2t_gui_renderer_apply_compose_remove(r, id, &m);
    }
    case N2T_OP_CURSOR_PRESENCE: {
        DECODE(cursor_presence);
        a->dirty = true;
        return n2t_gui_renderer_apply_cursor_presence(r, id, &m);
    }
    case N2T_OP_CLIPBOARD_SET:
    case N2T_OP_CLIPBOARD_DATA: {
        DECODE(clipboard_data);
        bool focused = SDL_GetKeyboardFocus() == a->window;
        if (h.opcode == N2T_OP_CLIPBOARD_DATA && !n2t_gui_clipboard_reply(&a->clipboard, focused))
            return 0;
        if (!focused || a->origin.read_only ||
            (a->desktop && !a->desktop_focused) ||
            (!a->desktop && (!a->root || id != a->root)) ||
            (!n2t_paste_matches(m, mime) && !n2t_paste_matches(m, "text/plain"))) return 0;
        char *text = SDL_strndup((const char *)m.data.data, m.data.len);
        if (!text) return -ENOMEM;
        invalidate_clipboard(a);
        a->clipboard.pushed = text;
        if (!SDL_SetClipboardText(text)) {
#ifndef __EMSCRIPTEN__
            n2t_log_msg(N2T_LOG_WARN, "Clipboard: %s", SDL_GetError());
#endif
            SDL_Log("Clipboard: %s", SDL_GetError());
            SDL_free(a->clipboard.pushed);
            a->clipboard.pushed = NULL;
        }
        return 0;
    }
    case N2T_OP_FRAME_COMMIT: {
        DECODE(frame_commit);
        if (!id) return -EPROTO;
        if (a->shm_buffer && (!a->shm_sequence || m.sequence != a->shm_sequence))
            return -EPROTO;
        int rc = a->detached ? 0 : n2t_gui_renderer_commit_frame(r, id);
#ifdef N2T_GUI_GPU_LINK
        if (!rc && a->gpu && !a->detached) n2t_gui_renderer_gpu_base(r, id, m.sequence);
#endif
#ifndef __EMSCRIPTEN__
        if (!rc && a->shm_buffer) {
            if (!a->shm_skip) rc = n2t_gui_renderer_release_shm(r, id, a->shm_buffer);
            if (!rc) rc = n2t_client_send_shm_release(a->client, id, a->shm_buffer);
            a->shm_buffer = 0;
        }
#endif
        if (!rc && !a->detached) rc = n2t_client_frame_ack(a->client, id, m.sequence, 2);
        if (!rc && (a->desktop || a->root)) {
            bool pending = n2t_gui_renderer_upload_pending(r, id);
#ifdef __linux__
            if (!a->detached && id == a->root) {
                a->exact_stream = pending ? 0 : id;
                a->exact_sequence = m.sequence;
            }
#endif
            a->frames_pending = true;
            if (!pending) a->stats.pending = a->stats.enabled;
        }
        return rc;
    }
    default:
        return 0;
    }
}
#undef DECODE

static int send_scroll(app *a, n2t_gui_mapped_event *e)
{
    unsigned flags = e->scroll.modifiers;
    /* Continuations and stops must not reclaim the pointer from a newer writer. */
    bool position = (flags & N2T_SCROLL_PINCH_BEGIN) ||
                    (!(flags & (N2T_SCROLL_PINCH_UPDATE | N2T_SCROLL_PINCH_END)) &&
                     (e->scroll.dx || e->scroll.dy));
    if (position && !a->desktop) {
        /* Direct SCROLL_EVENT carries only deltas. */
        n2t_pointer_event pos = {.x = e->scroll_x, .y = e->scroll_y,
                                 .action = N2T_POINTER_ACTION_MOVE,
                                 .modifiers = e->scroll_pointer_mods};
        int rc = n2t_client_send_pointer(a->client, a->root, &pos);
        if (rc) return rc;
    }
    int rc = a->desktop ? desktop_event(a, e) : n2t_client_send_scroll(a->client, a->root, &e->scroll);
    if (rc) return rc;
    if (position) {
        a->pointer = (SDL_FPoint){e->scroll_x, e->scroll_y};
        a->hovering = true;
    }
    if (flags & N2T_SCROLL_PINCH_BEGIN) {
        a->pinching = true;
        a->finger_axes = 0;
    }
    if (flags & N2T_SCROLL_FINGER) {
        n2t_gui_wayland_scroll_flags(&a->finger_axes, true, true,
                                     flags & (N2T_SCROLL_STOP_X | N2T_SCROLL_STOP_Y),
                                     e->scroll.dx, e->scroll.dy);
    }
    if (!a->desktop) submitted(a, e);
    return 0;
}

static int send_event(app *a, n2t_gui_mapped_event *e)
{
    n2t_client *c = a->client;
    uint32_t id = a->root;
    if (e->opcode == N2T_OP_POINTER_EVENT || e->opcode == N2T_OP_SCROLL_EVENT) {
        bool wheel = e->opcode == N2T_OP_SCROLL_EVENT;
        int w, h;
        if (!SDL_GetRenderOutputSize(a->sdl, &w, &h)) return -EIO;
        SDL_Rect content = n2t_gui_content(w, h, &a->origin);
        e->left_drag = !wheel && (a->pressed & SDL_BUTTON_LMASK) &&
                       (e->pointer.action == N2T_POINTER_ACTION_MOVE ||
                        e->pointer.action == N2T_POINTER_ACTION_LEAVE);
        if (!wheel && e->pointer.action == N2T_POINTER_ACTION_RELEASE &&
            e->pointer.button && SDL_RectEmpty(&content)) {
            e->pointer.x = a->pointer.x;
            e->pointer.y = a->pointer.y;
            e->outside_canvas = true;
        } else if (!n2t_gui_viewer_event(e, content, a->desktop ? 0 : a->geometry.width,
                                        a->desktop ? 0 : a->geometry.height)) {
            if (wheel) {
                if (a->desktop && !a->pressed) return 0;
                /* Stop only previously forwarded axes at the last valid pointer. */
                unsigned stops = e->scroll.modifiers & a->finger_axes;
                e->scroll_x = a->pointer.x;
                e->scroll_y = a->pointer.y;
                if (stops) {
                    e->scroll = (n2t_scroll_event){
                        .modifiers = N2T_SCROLL_FINGER | stops | e->scroll_pointer_mods};
                    return send_scroll(a, e);
                }
                if (!(e->scroll.modifiers & N2T_SCROLL_PINCH_END)) return 0;
                if (a->desktop) return send_scroll(a, e);
                wheel = false;
                e->opcode = N2T_OP_POINTER_EVENT;
                e->pointer.modifiers = e->scroll_pointer_mods;
            } else if (!e->outside_canvas || !a->hovering || a->pressed) return 0;
            e->pointer = (n2t_pointer_event){.action = N2T_POINTER_ACTION_LEAVE,
                                             .modifiers = e->pointer.modifiers};
        }
        if (wheel) return send_scroll(a, e);
        uint16_t button = e->pointer.button;
        if (button > 32) return 0;
        if (button) {
            SDL_MouseButtonFlags mask = SDL_BUTTON_MASK(button);
            if (e->pointer.action == N2T_POINTER_ACTION_PRESS)
                a->pressed |= mask;
            else if (!(a->pressed & mask))
                return 0;
            else if (e->pointer.action == N2T_POINTER_ACTION_RELEASE)
                a->pressed &= ~mask;
        }
        if (e->pointer.action == N2T_POINTER_ACTION_LEAVE) clear_hover(a);
        else a->hovering = true;
        if (a->hovering || e->left_drag)
            a->pointer = (SDL_FPoint){e->pointer.x, e->pointer.y};
        int rc = a->desktop ? desktop_event(a, e) : n2t_client_send_pointer(c, id, &e->pointer);
        if (!rc && !a->desktop) submitted(a, e);
        if (rc || !a->hovering || !e->outside_canvas || a->pressed) return rc;
        clear_hover(a);
        e->pointer.action = N2T_POINTER_ACTION_LEAVE;
        e->pointer.button = 0;
        return a->desktop ? desktop_event(a, e) : n2t_client_send_pointer(c, id, &e->pointer);
    }
    if (a->desktop) {
        if (e->opcode == N2T_OP_FOCUS_EVENT && !e->focus.focused) {
            a->pressed = 0;
            clear_hover(a);
        }
        return desktop_event(a, e);
    }
    switch (e->opcode) {
    case N2T_OP_KEY_EVENT:
    case N2T_OP_TEXT_INPUT: {
        int rc = e->opcode == N2T_OP_KEY_EVENT ? n2t_client_send_key(c, id, &e->key) :
                                                 n2t_client_send_text(c, id, e->text.text.data);
        if (!rc) submitted(a, e);
        return rc;
    }
    case N2T_OP_RESIZE_EVENT:
        if (a->cfg.resize_policy == N2T_RESIZE_POLICY_FIXED_SCALED) return 0;
        if (!e->resize.width || !e->resize.height) return 0;
        return n2t_client_send_resize(c, id, e->resize.width, e->resize.height,
                                      e->resize.scale);
    case N2T_OP_FOCUS_EVENT: {
        if (!e->focus.focused) {
            /* A release delivered to another window must not leave the app dragging. */
            if (a->pressed || a->hovering) {
                n2t_pointer_event p = {.x = a->pointer.x, .y = a->pointer.y,
                                       .action = N2T_POINTER_ACTION_RELEASE};
                for (unsigned button = 1; button <= 32; ++button) {
                    if (!(a->pressed & SDL_BUTTON_MASK(button))) continue;
                    p.button = button;
                    int rc = n2t_client_send_pointer(c, id, &p);
                    if (rc) return rc;
                }
                p.action = N2T_POINTER_ACTION_LEAVE;
                p.button = 0;
                int rc = n2t_client_send_pointer(c, id, &p);
                if (rc) return rc;
            }
            a->pressed = 0;
            clear_hover(a);
        }
        int rc = n2t_client_send_focus(c, id, e->focus.focused);
        if (!rc && e->focus.focused) rc = sync_keymap(a);
        if (!rc && e->focus.focused && !a->clipboard.host_changed) {
            rc = n2t_client_clipboard_get(c, id, mime);
            if (!rc) {
                a->clipboard.requested = a->clipboard.generation;
                ++a->clipboard.outstanding;
            }
        }
        return rc;
    }
    default:
        return 0;
    }
}

#ifndef __EMSCRIPTEN__
static SDL_AppResult transport_error(app *a, const char *where, int rc);
#endif

static int flush_pending_move(app *a)
{
    if (!a->pending_move) return 0;
    a->pending_move = false;
    if (!a->ready || !a->client || (!a->desktop && !writable(a))) return 0;
    return send_event(a, &a->move_event);
}

static int send_clipboard(app *a, const char *text, size_t len)
{
    size_t overhead = 8 + sizeof mime - 1 + (a->desktop ? 22 : 0);
    if (len + overhead > n2t_client_get_info(a->client)->max_payload_len) return -EMSGSIZE;
    n2t_bytes data = {(const uint8_t *)text, (uint32_t)len};
    if (!a->desktop) return n2t_client_clipboard_set(a->client, a->root, mime, data);
    n2t_gui_mapped_event e = {.opcode = N2T_OP_CLIPBOARD_SET,
                              .clipboard = {{mime, sizeof mime - 1}, data}};
    return desktop_event(a, &e);
}

static int sync_clipboard(app *a, bool paste)
{
    int cancelled = paste ? 1 : 0;
    if (a->origin.read_only || SDL_GetKeyboardFocus() != a->window) return cancelled;
    if (a->desktop) {
        if (!a->desktop_focused || !a->desktop_has_layers) return cancelled;
        a->clipboard_bound = true;
    }
    uint64_t generation = ++a->clipboard.generation;
    bool available = SDL_HasClipboardText();
    if (!available && !paste) {
        if (!a->desktop && generation == a->clipboard.generation && SDL_GetKeyboardFocus() == a->window)
            a->clipboard.host_changed = false;
        return cancelled;
    }
    char *text = available ? SDL_GetClipboardText() : NULL;
    int rc = 0;
    if (generation != a->clipboard.generation || SDL_GetKeyboardFocus() != a->window ||
        (!paste && (!text || !*text))) {
        SDL_free(text);
        return cancelled;
    }
    if (paste || !a->clipboard.pushed || strcmp(text, a->clipboard.pushed)) {
        size_t n = text ? SDL_strnlen(text, N2T_PASTE_MAX + 1) : 0;
        bool usable = n2t_paste_valid(text, n);
        if (usable) rc = send_clipboard(a, text, n);
        /* Ctrl+V can be a shortcut. Clear stale Wayland text before forwarding it. */
        if (!usable || rc == -EMSGSIZE) rc = paste ? send_clipboard(a, "", 0) : 0;
        SDL_free(a->clipboard.pushed);
        a->clipboard.pushed = NULL;
    }
    if (!rc) a->clipboard.host_changed = false;
    SDL_free(text);
    return rc;
}

#ifndef __EMSCRIPTEN__
static bool upload_target(app *a)
{
    return a->ready && a->client && !a->origin.read_only &&
           !strncmp(a->origin.label, "SSH ", 4) &&
           (a->desktop ? a->desktop_has_layers : writable(a));
}

static void offer_upload(app *a, const char *name, void *data, size_t size)
{
    gui_upload *u = &a->upload;
    u->data = data;
    if (size > UPLOAD_MAX || !data) {
        upload_status(a, size > UPLOAD_MAX ? "File exceeds the 25 MiB upload limit" :
                                            "Cannot read file or clipboard image");
        return;
    }
    u->size = size;
    u->target_lost = false;
    upload_name(u, name);
    char display[256];
    SDL_utf8strlcpy(display, name, sizeof display);
    for (char *p = display; *p; ++p)
        if ((unsigned char)*p < 32 || *p == 127) *p = '_';
    snprintf(a->notice.text, sizeof a->notice.text,
             "Upload to %s?\nFile: %s\n%zu bytes\nEnter/y: upload   Esc/n: cancel",
             a->origin.label, display, size);
    a->notice.shown = false;
    a->notice_until = 0;
    a->dirty = true;
}

static void drop_file(app *a, const char *path)
{
    if (!path || a->upload.data || !upload_target(a)) return;
    int fd = open(path, O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
    struct stat st;
    if (fd < 0 || fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_size < 0) {
        if (fd >= 0) close(fd);
        upload_status(a, "Drop a readable regular file");
        return;
    }
    /* Snapshot the file once so confirmation covers exactly these bytes. */
    Uint8 *data = NULL;
    if (st.st_size <= UPLOAD_MAX) {
        data = SDL_malloc(st.st_size + 1);
        for (off_t pos = 0; data && pos < st.st_size;) {
            ssize_t n = read(fd, data + pos, st.st_size - pos);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) {
                SDL_free(data);
                data = NULL;
                break;
            }
            pos += n;
        }
    }
    close(fd);
    const char *base = strrchr(path, '/');
    offer_upload(a, base ? base + 1 : path, data, st.st_size);
}

static void paste_image(app *a, uint64_t gesture)
{
    static const char *const types[][2] = {
        {"image/png", "clipboard.png"}, {"image/jpeg", "clipboard.jpg"},
        {"image/webp", "clipboard.webp"}, {"image/gif", "clipboard.gif"},
        {"image/bmp", "clipboard.bmp"}
    };
    if (a->upload.data || !upload_target(a) || gesture != a->clipboard.generation ||
        SDL_HasClipboardText()) return;
    for (size_t i = 0; i < SDL_arraysize(types); ++i) {
        if (!SDL_HasClipboardData(types[i][0])) continue;
        size_t size = 0;
        void *data = SDL_GetClipboardData(types[i][0], &size);
        if (gesture == a->clipboard.generation && SDL_GetKeyboardFocus() == a->window &&
            !a->upload.data && upload_target(a))
            offer_upload(a, types[i][1], data, size);
        else SDL_free(data);
        return;
    }
}

static bool same_upload_target(app *a)
{
    return !a->upload.target_lost && upload_target(a) && (!a->desktop || a->desktop_focused) &&
           SDL_GetKeyboardFocus() == a->window;
}

static bool upload_event(app *a, const SDL_Event *event)
{
    gui_upload *u = &a->upload;
    bool asking = u->data && !u->deadline;
    if (event->type == SDL_EVENT_DROP_FILE) {
        drop_file(a, event->drop.data);
        return true;
    }
    if (event->type == SDL_EVENT_TEXT_EDITING) return asking;
    if (event->type == SDL_EVENT_TEXT_INPUT) {
        const char *text = event->text.text;
        SDL_Keycode key = u->pending_text;
        u->pending_text = SDLK_UNKNOWN;
        return asking || (key && text && *text && !text[1] &&
                          (SDL_Keycode)SDL_tolower((unsigned char)*text) == key);
    }
    if (event->type == SDL_EVENT_WINDOW_FOCUS_LOST ||
        (event->type == SDL_EVENT_KEY_UP && u->consumed && event->key.scancode == u->consumed)) {
        u->consumed = SDL_SCANCODE_UNKNOWN;
        u->pending_text = SDLK_UNKNOWN;
        return event->type == SDL_EVENT_KEY_UP;
    }
    if (event->type != SDL_EVENT_KEY_DOWN) return false;
    u->pending_text = SDLK_UNKNOWN;
    if (u->consumed && event->key.scancode == u->consumed && event->key.repeat) {
        u->pending_text = SDL_tolower(event->key.key);
        return true;
    }
    if (!asking) return false;
    SDL_Keycode key = n2t_gui_stop_key(event->key);
    bool cancel = key == SDLK_ESCAPE || key == SDLK_N;
    bool accept = key == SDLK_RETURN || key == SDLK_KP_ENTER || key == SDLK_Y;
    if (!cancel && !accept) return true;
    u->consumed = event->key.scancode;
    u->pending_text = key;
    if (cancel) upload_status(a, "");
    else if (a->notice.shown && same_upload_target(a)) {
        if (upload_start(u, a->origin.label + 4)) {
            strcpy(a->notice.text, "Uploading...");
            a->dirty = true;
        } else {
            upload_close(u);
            upload_status(a, "SSH upload failed");
        }
    }
    return true;
}

static void poll_upload(app *a)
{
    gui_upload *u = &a->upload;
    if (a->notice_until && SDL_GetTicks() >= a->notice_until) upload_status(a, "");
    if (!u->deadline) return;
    int rc = upload_step(u);
    if (!rc) return;
    if (rc < 0) {
        upload_close(u);
        upload_status(a, "SSH upload failed");
        return;
    }
    char path[sizeof u->directory + sizeof u->name], quoted[4 * sizeof path + 2];
    snprintf(path, sizeof path, "%s/%s", u->directory, u->name);
    if (!same_upload_target(a) || !shell_quote(quoted, sizeof quoted, path)) {
        upload_status(a, "Uploaded, but the input target changed");
        return;
    }
    /* A fresh Paste key distinguishes this commit from a duplicate clipboard commit. */
    n2t_gui_mapped_event key = {.opcode = N2T_OP_KEY_EVENT,
                                .key = {SDL_SCANCODE_PASTE, 0, N2T_KEY_ACTION_PRESS}};
    n2t_gui_mapped_event text = {.opcode = N2T_OP_TEXT_INPUT, .text = {{quoted, strlen(quoted)}}};
    rc = send_event(a, &key);
    if (!rc) {
        rc = send_event(a, &text);
        key.key.action = N2T_KEY_ACTION_RELEASE;
        if (send_event(a, &key)) rc = -EIO;
    }
    upload_status(a, rc ? "Cannot insert uploaded path" : "");
}
#endif

SDL_AppResult SDL_AppEvent(void *appstate, SDL_Event *event)
{
    app *a = appstate;
#ifndef __EMSCRIPTEN__
    if (upload_event(a, event)) return SDL_APP_CONTINUE;
#endif
    if (event->type == SDL_EVENT_KEYMAP_CHANGED && a->ready && SDL_GetKeyboardFocus() == a->window) {
        int rc = sync_keymap(a);
        return rc ? failure("keymap", rc) : SDL_APP_CONTINUE;
    }
    if (event->type == SDL_EVENT_WINDOW_CLOSE_REQUESTED) return SDL_APP_SUCCESS;
    if (event->type == SDL_EVENT_WINDOW_FOCUS_LOST) {
        a->pinching = false;
        a->stats_key = false;
        a->stats.input = 0;
    }
    if ((event->type == SDL_EVENT_KEY_DOWN || event->type == SDL_EVENT_KEY_UP) &&
        event->key.scancode == SDL_SCANCODE_F) {
        if (event->type == SDL_EVENT_KEY_DOWN && !event->key.repeat &&
            n2t_gui_map_mods(event->key.mod) == (N2T_MOD_CTRL | N2T_MOD_SHIFT)) {
            a->stats = (viewer_stats){.enabled = !a->stats.enabled};
            a->stats_key = a->dirty = true;
        }
        if (a->stats_key) {
            if (event->type == SDL_EVENT_KEY_UP) a->stats_key = false;
            return SDL_APP_CONTINUE;
        }
    }
    if (event->type == SDL_EVENT_RENDER_TARGETS_RESET ||
        event->type == SDL_EVENT_RENDER_DEVICE_RESET) {
        bool device_reset = event->type == SDL_EVENT_RENDER_DEVICE_RESET;
        n2t_gui_renderer_invalidate_targets(a->renderer, device_reset);
        if (device_reset) restore_video(a);
        a->dirty = true;
        return SDL_APP_CONTINUE;
    }
    if (event->type == SDL_EVENT_WINDOW_EXPOSED || event->type == SDL_EVENT_WINDOW_RESTORED) a->dirty = true;
#ifndef __EMSCRIPTEN__
    if (a->hide_mouse) {
        bool hidden = !SDL_CursorVisible();
        if (n2t_gui_mouse_hidden(hidden, event, true) != hidden) {
            if (hidden) SDL_ShowCursor();
            else SDL_HideCursor();
        }
    }
#endif
    n2t_gui_mapped_event e;
    float density = SDL_GetWindowPixelDensity(a->window);
    bool native_scroll = n2t_gui_wayland_scroll_event(event, density, &e);
    if (!native_scroll &&
        !n2t_gui_translate_event(event, density, a->wayland ? &a->pinch_scale : NULL, &e))
        return SDL_APP_CONTINUE;
    if (e.quit) return SDL_APP_SUCCESS;
    if (e.opcode == N2T_OP_FOCUS_EVENT) {
        if (e.focus.focused) invalidate_clipboard(a);
        else invalidate_target(a);
    }
    if (e.opcode == N2T_OP_RESIZE_EVENT) {
        a->dirty = true;
        e.resize.height -= SDL_min(e.resize.height, (uint32_t)n2t_gui_origin_height(&a->origin));
    }
    if (!a->ready || (!a->desktop && !writable(a))) return SDL_APP_CONTINUE;
    if (e.opcode == N2T_OP_POINTER_EVENT) {
        e.pointer.modifiers = n2t_gui_map_mods(SDL_GetModState());
        if (e.pointer.action == N2T_POINTER_ACTION_ENTER ||
            e.pointer.action == N2T_POINTER_ACTION_LEAVE) {
            SDL_GetMouseState(&e.pointer.x, &e.pointer.y);
            e.pointer.x *= density;
            e.pointer.y *= density;
        }
    } else if (e.opcode == N2T_OP_SCROLL_EVENT) {
        unsigned flags = e.scroll.modifiers;
        const unsigned keys = N2T_MOD_SHIFT | N2T_MOD_CTRL | N2T_MOD_ALT | N2T_MOD_SUPER;
        e.scroll_pointer_mods = native_scroll ? flags & keys : n2t_gui_map_mods(SDL_GetModState());
        bool gestures = n2t_client_get_info(a->client)->caps & N2T_CAP_SCROLL_GESTURES;
        if (flags & (N2T_SCROLL_PINCH_BEGIN | N2T_SCROLL_PINCH_UPDATE | N2T_SCROLL_PINCH_END)) {
            if (flags & N2T_SCROLL_PINCH_BEGIN)
                a->pinching = !gestures;
            else if (!a->pinching && (gestures || a->desktop))
                return SDL_APP_CONTINUE;
            if (!gestures || (flags & N2T_SCROLL_PINCH_BEGIN))
                SDL_GetMouseState(&a->pinch_origin.x, &a->pinch_origin.y);
            e.scroll_x = a->pinch_origin.x * density;
            e.scroll_y = a->pinch_origin.y * density;
            if (flags & N2T_SCROLL_PINCH_END) a->pinching = false;
        }
        if (!gestures && flags) {
            if (!e.scroll.dx && !e.scroll.dy) return SDL_APP_CONTINUE;
            e.scroll.modifiers &= keys;
        }
        e.scroll.modifiers |= e.scroll_pointer_mods;
    }
    if (e.opcode == N2T_OP_POINTER_EVENT && e.pointer.action == N2T_POINTER_ACTION_MOVE) {
        a->move_event = e;
        a->pending_move = true;
        return SDL_APP_CONTINUE;
    }
    int rc = flush_pending_move(a);
    if (rc) {
#ifndef __EMSCRIPTEN__
        if (a->desktop) return transport_error(a, "input", rc);
#endif
        return failure("input", rc);
    }
    if (e.clipboard_sync) {
        if (a->origin.read_only || event->clipboard.owner) return SDL_APP_CONTINUE;
        /* Other windows can receive the change before they regain focus. */
        a->clipboard_bound = false;
        a->clipboard.host_changed = true;
        rc = sync_clipboard(a, false);
    } else if (e.paste) {
        if (a->origin.read_only || (a->desktop && (!a->desktop_focused || !a->desktop_has_layers)) ||
            SDL_GetKeyboardFocus() != a->window) return SDL_APP_CONTINUE;
        /* Clipboard access can pump events. Validate before arming the terminal. */
        uint64_t gesture = ++a->clipboard.generation;
        uint32_t limit = n2t_client_get_info(a->client)->max_payload_len;
        char *text = SDL_GetClipboardText();
#ifndef __EMSCRIPTEN__
        if (!text || !*text) paste_image(a, gesture);
#endif
        n2t_gui_mapped_event commit;
        if (n2t_gui_take_paste(&a->clipboard, gesture, text, limit, a->desktop, &commit) &&
            SDL_GetKeyboardFocus() == a->window) {
            /* Wayland reads the selection on keypress. Terminals consume the text commit. */
            if (a->desktop) rc = send_clipboard(a, text, commit.text.text.len);
            if (!rc) rc = send_event(a, &e);
            if (!rc) rc = send_event(a, &commit);
        }
        SDL_free(text);
    } else {
        /* Wayland requests the focused surface's clipboard when it receives Ctrl+V. */
        if (a->desktop && e.opcode == N2T_OP_KEY_EVENT && e.key.action == N2T_KEY_ACTION_PRESS &&
            e.scancode == SDL_SCANCODE_V && e.key.modifiers == N2T_MOD_CTRL) {
            rc = sync_clipboard(a, true);
            if (rc > 0) return SDL_APP_CONTINUE;
        }
        if (!rc) rc = send_event(a, &e);
        if (!rc && e.opcode == N2T_OP_FOCUS_EVENT && e.focus.focused && a->clipboard.host_changed)
            rc = sync_clipboard(a, false);
    }
    if (rc == -EMSGSIZE) {
#ifndef __EMSCRIPTEN__
        n2t_log_msg(N2T_LOG_WARN, "Input exceeds the server payload limit");
#endif
        SDL_Log("Input exceeds the server payload limit");
        return SDL_APP_CONTINUE;
    }
#ifndef __EMSCRIPTEN__
    if (a->desktop && rc) return transport_error(a, "input", rc);
#endif
    return rc ? failure("input", rc) : SDL_APP_CONTINUE;
}

#ifndef __EMSCRIPTEN__
int n2t_desktop_title_fd = -1;

static int desktop_fd(const char *name, bool nonblock)
{
    const char *value = getenv(name);
    if (!value) return -1;
    char *end;
    errno = 0;
    long fd = strtol(value, &end, 10);
    if (errno || *end || fd < 3 || fd > INT_MAX || n2t_configure_fd((int)fd, nonblock))
        return -EINVAL;
    return (int)fd;
}

/* Tabs sends length-prefixed frames on a stream. Never wait for a partial frame. */
static int poll_tab(app *a)
{
    size_t size = 4;
    for (;;) {
        if (a->tab_used >= 4) {
            uint32_t len;
            memcpy(&len, a->tab_frame, sizeof len);
            len = SDL_Swap32LE(len);
            if (!len || len > sizeof a->tab_frame - 5) return -EPROTO;
            size = 4 + len;
        }
        ssize_t n = recv(a->tab_fd, a->tab_frame + a->tab_used, size - a->tab_used, MSG_DONTWAIT);
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return 0;
        if (n <= 0) return n ? -errno : -EPIPE;
        a->tab_used += n;
        if (a->tab_used < size) return 0;
        if (size > 4) break;
    }
    a->tab_used = 0;
    a->tab_frame[size] = 0;
    char *packet = a->tab_frame + 4;
    if (strncmp(packet, "switch\t", 7)) return 0;
    char *id = packet + 7, *end;
    errno = 0;
    unsigned long session = strtoul(id, &end, 10);
    if (*id < '1' || *id > '9' || errno || session > UINT32_MAX || *end != '\t' ||
        memchr(packet, 0, size - 4)) return -EPROTO;
    /* Skip the display name and program. Only the numeric ID selects a room. */
    char *program = strchr(end + 1, '\t');
    char *mode = program ? strchr(program + 1, '\t') : NULL;
    if (!mode || mode == program + 1 || (mode[1] != '0' && mode[1] != '1') ||
        mode[2] != '\t' || !mode[3]) return -EPROTO;
    a->tab_session = (uint32_t)session;
    a->tab_read_only = mode[1] == '1';
    int rc = leave(a);
    if (rc) return rc;
    a->shm_skip = true;
    SDL_ClearComposition(a->window);
    return request_target(a);
}

static int handshake(app *a)
{
    n2t_gui_config *cfg = &a->cfg;
    enum n2t_client_role role = cfg->read_only ? N2T_CLIENT_ROLE_SPECTATOR : N2T_CLIENT_ROLE_VIEWER;
    uint64_t caps = n2t_gui_viewer_caps(cfg->connect_uri) | N2T_CAP_SCROLL_GESTURES | N2T_CAP_KEYMAP;
#ifdef N2T_GUI_GPU_LINK
    if (a->gpu) caps |= N2T_CAP_GPU_LINK;
#endif
#ifdef __linux__
    if (!cfg->read_only && (caps & VIDEO_CAPS) == VIDEO_CAPS && n2t_video_available())
        caps |= N2T_CAP_H264;
#endif
    const char *prefix = getenv("N2T_ZSTD_PREFIX");
    if ((caps & N2T_CAP_DRAW_ZSTD) && prefix && !strcmp(prefix, "1"))
        caps |= N2T_CAP_ZSTD_PREFIX;
    int rc = n2t_client_handshake(a->client, role, caps, "n2t-gui");
#ifdef __linux__
    if (!rc && n2t_video_trace_enabled())
        fprintf(stderr, "n2t-select viewer offered=%d accepted=%d\n",
                !!(caps & N2T_CAP_H264), !!(n2t_client_get_info(a->client)->caps & N2T_CAP_H264));
#endif
    return rc;
}

/* Only the worker touches the client until SDL joins it. */
static void *handshake_worker(void *arg)
{
    app *a = arg;
    int rc = handshake(a);
    atomic_store(&a->handshake, rc ? rc : 1);
    return NULL;
}

static void cancel_handshake(app *a)
{
    if (!a->connecting) return;
    pthread_cancel(a->worker);
    pthread_join(a->worker, NULL);
    a->connecting = false;
}

static void viewer_ready(app *a)
{
    if (n2t_client_get_info(a->client)->role == N2T_CLIENT_ROLE_SPECTATOR)
        a->origin.read_only = a->cfg.read_only = true;
    if (a->wayland && !a->origin.read_only &&
        (n2t_client_get_info(a->client)->caps & N2T_CAP_SCROLL_GESTURES))
        n2t_gui_wayland_scroll_init(a->window);
    a->ready = a->dirty = true;
}

static int connect_viewer(app *a)
{
    a->client = n2t_client_connect_uri(a->cfg.connect_uri, NULL);
    if (!a->client) return -errno;
    if (a->desktop) {
        atomic_store(&a->handshake, 0);
        int err = pthread_create(&a->worker, NULL, handshake_worker, a);
        if (err) return -err;
        a->connecting = true;
        a->deadline = SDL_GetTicks() + 10000;
        return 0;
    }
    int rc = handshake(a);
    if (rc) return rc;
    viewer_ready(a);
    return request_target(a);
}

/* A fresh stream discards old queued frames and descriptors even when IDs
 * are reused. */
static void reset_viewer(app *a)
{
    invalidate_target(a);
    upload_close(&a->upload);
    if (a->upload.data || a->upload.deadline) upload_status(a, "");
    a->clipboard.outstanding = 0;
    a->clipboard.host_changed = false;
    cancel_handshake(a);
    n2t_gui_wayland_scroll_quit();
    a->deadline = a->stable = 0;
    a->stats = (viewer_stats){.enabled = a->stats.enabled};
#ifdef __linux__
    stop_decoder(a);
#endif
    n2t_client_destroy(a->client);
    a->client = NULL;
    a->shm_buffer = 0;
    a->detached = false;
    n2t_gui_renderer_reset(a->renderer);
    free(a->sessions);
    a->sessions = NULL;
    a->count = a->next = a->retry = 0;
    a->root = a->session = a->cfg.surface_id = 0;
    a->geometry = (n2t_surface_configure){0};
    a->pressed = 0;
    a->pending_move = a->submitted_input = false;
    a->origin.read_only = a->cfg.read_only;
    clear_hover(a);
    a->ready = false;
    a->dirty = true;
    SDL_ClearComposition(a->window);
}

static SDL_AppResult transport_error(app *a, const char *where, int rc)
{
    unsigned attempts = a->stable && SDL_GetTicks() >= a->stable ? 0 : a->attempts;
    if (!a->desktop || attempts >= 4 ||
        (rc != -EPIPE && rc != -ECONNRESET && rc != -ETIMEDOUT))
        return failure(where, rc);
    n2t_log_msg(N2T_LOG_WARN, "%s: %s, reconnecting", where, strerror(-rc));
    reset_viewer(a);
    a->revision = a->input_epoch = 0;
    a->desktop_has_layers = false;
    a->retry = SDL_GetTicks() + (250u << attempts);
    a->attempts = attempts + 1;
    return SDL_APP_CONTINUE;
}

static SDL_AppResult poll_connection(app *a)
{
    if (a->deadline && SDL_GetTicks() >= a->deadline)
        return transport_error(a, "connection", -ETIMEDOUT);
    if (a->connecting) {
        int rc = atomic_load(&a->handshake);
        if (!rc) return SDL_APP_CONTINUE;
        pthread_join(a->worker, NULL);
        a->connecting = false;
        if (rc < 0) return transport_error(a, "handshake", rc);
        viewer_ready(a);
        if (!(n2t_client_get_info(a->client)->caps & N2T_CAP_DESKTOP_OUTPUT))
            return failure("desktop unavailable", -EPROTO);
        if ((rc = request_target(a))) return transport_error(a, "desktop setup", rc);
    }
    return SDL_APP_CONTINUE;
}
#else
#define transport_error(a, where, rc) failure(where, rc)
#endif

SDL_AppResult SDL_AppInit(void **appstate, int argc, char *argv[])
{
    app *a = calloc(1, sizeof *a);
    if (!a) return failure("allocation", -ENOMEM);
    *appstate = a;
    n2t_gui_config *cfg = &a->cfg;
#ifdef __EMSCRIPTEN__
    /* index.html passes the URL, surface ID and spectator flag in argv. */
    if (argc != 4) return failure("browser arguments", -EINVAL);
    double w, h;
    if (emscripten_get_element_css_size("#canvas", &w, &h) != EMSCRIPTEN_RESULT_SUCCESS)
        return failure("canvas", -EINVAL);
    *cfg = (n2t_gui_config){.connect_uri = argv[1], .surface_id = (uint32_t)strtoul(argv[2], NULL, 10),
                            .read_only = !strcmp(argv[3], "1"), .title = "n2t",
                            .width = (int)w, .height = (int)h, .theme = n2t_theme_env(),
                            .font_path = "/mono.ttf", .font_size = N2T_GUI_DEFAULT_FONT_SIZE};
    EM_ASM({
        if (Module['styleStatus']) {
            const path = UTF8ToString($4);
            Module['styleStatus']($0, $1, $2, $3, () => FS.readFile(path));
        }
    }, cfg->theme.bg, cfg->theme.fg, cfg->theme.base[8], cfg->font_size, cfg->font_path);
    SDL_SetHint(SDL_HINT_EMSCRIPTEN_CANVAS_SELECTOR, "#canvas");
#else
    a->close_fd = -1;
    SDL_SetHintWithPriority(SDL_HINT_APP_ID, "n2t", SDL_HINT_OVERRIDE);
    if (argc == 2 && !strcmp(argv[1], "--probe-dmabuf")) {
#ifdef N2T_GUI_GPU_LINK
        if (SDL_Init(SDL_INIT_VIDEO)) {
            SDL_SetHintWithPriority(SDL_HINT_RENDER_DRIVER, "opengles2,opengl,software", SDL_HINT_DEFAULT);
            if (SDL_CreateWindowAndRenderer("n2t", 64, 64, SDL_WINDOW_HIDDEN, &a->window, &a->sdl) &&
                n2t_gui_gpu_supported(a->sdl))
                puts("import");
        }
#endif
        return SDL_APP_SUCCESS;
    }
    if (n2t_gui_config_defaults(cfg) || n2t_gui_config_parse_args(cfg, argc, argv))
        return failure("configuration", -EINVAL);
    const char *path;
    float size;
    if (!n2t_gui_resolve_font(cfg, NULL, &path, &size)) return failure("font", 0);
    if (cfg->measure_font) {
        int w, h;
        if (!n2t_gui_measure_font(path, size, &w, &h))
            return failure("font measurement", 0);
        printf("%d %d\n", w, h);
        return SDL_APP_SUCCESS;
    }
    n2t_log_init("n2t-gui");
    n2t_log_crash_init();
    a->close_fd = desktop_fd("N2T_DESKTOP_CLOSE_FD", false);
    if (a->close_fd < -1 || (a->close_fd >= 0 && n2t_no_sigpipe(a->close_fd)))
        return failure("desktop close socket", -EINVAL);
    n2t_desktop_title_fd = desktop_fd("N2T_DESKTOP_TITLE_FD", true);
    if (n2t_desktop_title_fd < -1) return failure("desktop title socket", -EINVAL);
    if (a->close_fd < 0) {
        a->tab_fd = desktop_fd("N2T_TAB_FD", true);
        if (a->tab_fd < -1) return failure("tab socket", -EINVAL);
    }
    /* SDL would turn termination signals into a clean quit event. */
    if (a->close_fd >= 0)
        SDL_SetHintWithPriority(SDL_HINT_NO_SIGNAL_HANDLERS, "1", SDL_HINT_OVERRIDE);
#endif
    a->origin = n2t_origin_parse(cfg->connect_uri, cfg->read_only);
    if (!SDL_Init(SDL_INIT_VIDEO)) return failure("SDL startup", 0);
    a->wayland = !strcmp(SDL_GetCurrentVideoDriver(), "wayland");
    /* Avoid initializing a second, accelerated framebuffer for X11 software rendering. */
    const char *driver = SDL_GetHint(SDL_HINT_RENDER_DRIVER);
#ifdef N2T_GUI_GPU_LINK
    const char *gpu = getenv("N2T_GPU_LINK");
    a->gpu = (gpu ? !strcmp(gpu, "1") : a->close_fd >= 0) && !cfg->read_only &&
             (n2t_gui_viewer_caps(cfg->connect_uri) & N2T_CAP_SHM_REPLAY);
    if (a->gpu && !driver)
        SDL_SetHintWithPriority(SDL_HINT_RENDER_DRIVER, "opengles2,opengl,software", SDL_HINT_DEFAULT);
#endif
    if (driver && !strcmp(driver, "software") && !strcmp(SDL_GetCurrentVideoDriver(), "x11"))
        SDL_SetHintWithPriority(SDL_HINT_FRAMEBUFFER_ACCELERATION, "0", SDL_HINT_DEFAULT);
    SDL_WindowFlags flags = SDL_WINDOW_RESIZABLE | SDL_WINDOW_HIGH_PIXEL_DENSITY;
#ifndef __EMSCRIPTEN__
    /* A local writer needs a surface or desktop scene to route its first key. */
    if (!cfg->read_only && !strncmp(cfg->connect_uri, "unix://", 7))
        flags |= SDL_WINDOW_HIDDEN;
#endif
    if (!SDL_CreateWindowAndRenderer(cfg->title, cfg->width, cfg->height, flags,
                                     &a->window, &a->sdl) ||
        !SDL_StartTextInput(a->window)) return failure("SDL startup", 0);
#ifdef __EMSCRIPTEN__
    const char *path = cfg->font_path;
    float size = cfg->font_size;
#else
    /* Keep synchronous SSH config checks and prompts off the SDL event loop. */
    if (setenv("N2T_SSH_AUTO", "0", 1)) return failure("SSH setup", -errno);
#ifdef N2T_GUI_GPU_LINK
    if (a->gpu && !n2t_gui_gpu_supported(a->sdl)) {
        n2t_log_msg(N2T_LOG_INFO, "GPU link unavailable on %s, using raster replay", SDL_GetRendererName(a->sdl));
        a->gpu = false;
    }
#endif
#endif
    a->renderer = n2t_gui_renderer_create(a->sdl, path, size, &cfg->theme);
    if (!a->renderer) return failure("renderer", 0);
#ifndef __EMSCRIPTEN__
    int rc = connect_viewer(a);
    if (rc) return failure("connection setup", rc);
    a->live_path = getenv("N2T_LIVE_CONFIG");
    a->hide_mouse = n2t_gui_hide_mouse(getenv("N2T_TERM_HIDE_MOUSE"));
    /* Managed writers also wait for the tab manager to assign keyboard focus. */
    if (flags & SDL_WINDOW_HIDDEN) a->show_by = SDL_GetTicks() + (a->desktop ? 2000 : 1000);
#endif
    a->dirty = true;
#ifdef __EMSCRIPTEN__
    enum n2t_client_role role = cfg->read_only ? N2T_CLIENT_ROLE_SPECTATOR : N2T_CLIENT_ROLE_VIEWER;
    uint64_t caps = n2t_gui_viewer_caps(cfg->connect_uri) | N2T_CAP_SCROLL_GESTURES | N2T_CAP_KEYMAP;
    int rc = n2t_wasm_ws_open(&a->client, cfg->connect_uri, role, caps);
    if (rc) return failure("connection setup", rc);
#endif
    return SDL_APP_CONTINUE;
}

#ifndef __EMSCRIPTEN__
static void reload_look(app *a)
{
    n2t_live_config cfg;
    if (!n2t_live_read(a->live_path, &a->last, &cfg)) return;
    a->cfg.theme = n2t_gui_theme(n2t_theme_parse(cfg.theme), cfg.gui_colors);
    a->hide_mouse = n2t_gui_hide_mouse(cfg.hide_mouse);
    if (!a->hide_mouse) SDL_ShowCursor();
    const char *path;
    float size;
    if (!n2t_gui_resolve_font(&a->cfg, &cfg, &path, &size)) size = 0;
    if (n2t_gui_renderer_reload_look(a->renderer, path, size, &a->cfg.theme)) {
        n2t_log_msg(N2T_LOG_WARN, "keeping current font after failed reload");
        SDL_Log("n2t-gui: keeping current font after failed reload");
    }
    a->dirty = true;
}
#endif

SDL_AppResult SDL_AppIterate(void *appstate)
{
    app *a = appstate;
#ifndef __EMSCRIPTEN__
    if (!a->desktop && a->tab_fd >= 3) {
        int rc = poll_tab(a);
        if (rc) return failure("tab switch", rc);
    }
    if (a->live_path && SDL_GetTicks() >= a->next_check) {
        a->next_check = SDL_GetTicks() + 500;
        reload_look(a);
    }
    if (a->desktop && !a->ready) {
        if (!a->client && SDL_GetTicks() >= a->retry) {
            int rc = connect_viewer(a);
            /* Closing the last tab removes the coordinator's per-window socket. */
            if (rc == -ENOENT && a->close_fd >= 0 && SDL_strncmp(a->cfg.connect_uri, "unix://", 7) == 0)
                return SDL_APP_SUCCESS;
            if (rc) return transport_error(a, "connection", rc);
        }
        SDL_AppResult result = poll_connection(a);
        if (result != SDL_APP_CONTINUE || !a->ready) {
            if (result == SDL_APP_CONTINUE && a->dirty && present(a))
                return failure("waiting screen", 0);
            if (result == SDL_APP_CONTINUE) SDL_WaitEventTimeout(NULL, 16);
            return result;
        }
    }
#endif
    n2t_client *c = a->client;
    int rc;
#ifdef __EMSCRIPTEN__
    if (!a->ready) {
        rc = n2t_wasm_ws_ready(c);
        if (rc < 0) return failure("WebSocket handshake", rc);
        if (!rc) return a->dirty && present(a) ? failure("waiting screen", 0) : SDL_APP_CONTINUE;
        a->ready = a->dirty = true;
        if ((rc = request_target(a))) return failure("attach", rc);
    }
#endif
    if (a->retry && SDL_GetTicks() >= a->retry && (rc = request_target(a)))
        return transport_error(a, "session discovery", rc);

    /* A local stream may stop at every header/FD boundary. Step again
     * after draining, but yield to SDL even under continuous traffic. */
    unsigned received = 0;
#ifndef __EMSCRIPTEN__
    bool waited = false;
#endif
    for (;;) {
#ifdef __linux__
        /* Keep later replay (including scene replacements) behind this commit. */
        if (a->video_stream) {
            bool committed = a->video_commit;
            rc = finish_video(a);
            if (!rc && committed) rc = flush_pending_move(a);
            if (rc) return transport_error(a, "video", rc);
            if (committed) {
                if (!a->video_stream) ++received;
                break;
            }
        }
#endif
        rc = received < 128 ? n2t_client_step(c, 0) : 0;
        if (!rc) {
            rc = flush_pending_move(a);
            if (rc) return transport_error(a, "input", rc);
#ifndef __EMSCRIPTEN__
            /* Drain scene changes before sending motion. Wait at most once,
             * and never hold up a frame that's ready to present. */
            if (!received && !waited && !a->dirty && !a->frames_pending &&
                (a->submitted_input || n2t_client_want_write(c))) {
                waited = true;
                rc = n2t_client_step(c, 1);
            }
#endif
        }
        if (rc < 0) return transport_error(a, "receive", rc);
        if (!rc) break;
        do {
            n2t_header h;
            const uint8_t *p;
            size_t len;
            int fd;
            rc = n2t_client_poll_frame(c, &h, &p, &len, &fd);
            if (rc < 0) return transport_error(a, "frame", rc);
            if (!rc) break;
            ++received;
            rc = dispatch(a, h, p, len, &fd);
#ifndef __EMSCRIPTEN__
            if (fd >= 0) close(fd);
#endif
            if (a->desktop_closed) return SDL_APP_SUCCESS;
            if (rc) return transport_error(a, n2t_opcode_name(h.opcode), rc);
#ifdef __linux__
            if (a->video_commit) break;
#endif
        } while (received < 128);
    }
#ifdef N2T_GUI_GPU_LINK
    if (a->gpu && n2t_gui_renderer_gpu_poll(a->renderer)) {
        a->dirty = true;
        a->stats.pending = a->stats.enabled;
        ++received;
    }
#endif
    if (SDL_GetTicks() >= a->next_upload) {
        a->next_upload = SDL_GetTicks() + 250;
#ifdef __linux__
        bool retry_root = a->root && n2t_gui_renderer_upload_pending(a->renderer, a->root);
#endif
        if (n2t_gui_renderer_retry_scaled(a->renderer)) a->dirty = true;
        if (n2t_gui_renderer_retry_uploads(a->renderer)) {
#ifdef __linux__
            if (retry_root && !n2t_gui_renderer_upload_pending(a->renderer, a->root))
                a->exact_stream = a->root;
#endif
            a->dirty = true;
            a->stats.pending = a->stats.enabled;
        }
    }
#ifndef __EMSCRIPTEN__
    poll_upload(a);
#endif
    if (a->stats.enabled && (rc = update_stats(a, SDL_GetTicksNS(), n2t_client_received_bytes(c))))
        return transport_error(a, "ping", rc);
    rc = n2t_client_flush(c, 0);
    if (rc && rc != -EAGAIN) return transport_error(a, "flush", rc);
#ifndef __EMSCRIPTEN__
    /* Only the first transition from epoch 1 is unambiguous. Later changes can remove focus. */
    if (a->show_by && (a->root || (a->desktop_has_layers && a->input_epoch == 2) ||
                       a->retry || SDL_GetTicks() >= a->show_by)) {
        a->show_by = 0;
        if (!SDL_ShowWindow(a->window)) return failure("show viewer", 0);
        a->dirty = true;
    }
#endif
    if (a->dirty || a->frames_pending) {
        if (present(a)) return failure("present", 0);
    }
#ifndef __EMSCRIPTEN__
    if (received || a->submitted_input) a->active_until = SDL_GetTicks() + 100;
    if (!received && !waited && !a->submitted_input && !n2t_client_want_write(c)) {
#ifdef __linux__
        if (a->video_stream && a->decoder && !a->video_pixels) {
            struct pollfd decoder = {n2t_video_fd(a->decoder), POLLIN, 0};
            poll(&decoder, 1, 1);
        } else
#endif
        if (SDL_GetTicks() < a->active_until || a->upload.deadline) {
            struct pollfd input = {n2t_client_fd(c), POLLIN, 0};
            poll(&input, 1, 2);
        } else {
            /* Leave events queued for SDL_AppEvent. Bound the wait for unsolicited I/O. */
            SDL_WaitEventTimeout(NULL, 16);
        }
    }
#endif
    a->submitted_input = false;
    return SDL_APP_CONTINUE;
}

#ifndef __EMSCRIPTEN__
static void request_close(int fd)
{
    Uint64 deadline = SDL_GetTicks() + 1000;
    struct pollfd peer = {.fd = fd, .events = POLLOUT};
    for (;;) {
        Uint64 now = SDL_GetTicks();
        if (now >= deadline) return;
        if (peer.events == POLLOUT) {
            ssize_t n = send(fd, "C", 1, N2T_SEND_FLAGS | MSG_DONTWAIT);
            if (n == 1) {
                peer.events = POLLIN;
                continue;
            }
            if (n < 0 && errno == EINTR) continue;
            if (!n || (errno != EAGAIN && errno != EWOULDBLOCK)) return;
        }
        int rc = poll(&peer, 1, (int)(deadline - now));
        if (rc < 0 && errno == EINTR) continue;
        if (rc <= 0) return;
        if (peer.events == POLLOUT) continue;
        char ack;
        if (recv(fd, &ack, 1, MSG_DONTWAIT) >= 0 ||
            (errno != EINTR && errno != EAGAIN && errno != EWOULDBLOCK)) return;
    }
}
#endif

void SDL_AppQuit(void *appstate, SDL_AppResult result)
{
    (void)result;
    app *a = appstate;
    if (!a) return;
#ifndef __EMSCRIPTEN__
    upload_close(&a->upload);
    SDL_free(a->upload.data);
    if (a->tab_fd >= 3) close(a->tab_fd);
    if (n2t_desktop_title_fd >= 0) {
        close(n2t_desktop_title_fd);
        n2t_desktop_title_fd = -1;
    }
    if (a->close_fd >= 0) {
        if (a->desktop && !a->desktop_closed && result == SDL_APP_SUCCESS)
            request_close(a->close_fd);
        close(a->close_fd);
    }
    cancel_handshake(a);
#endif
    n2t_gui_wayland_scroll_quit();
    if (a->window) SDL_StopTextInput(a->window);
#ifdef __linux__
    stop_decoder(a);
#endif
    n2t_client_destroy(a->client);
    free(a->sessions);
    n2t_gui_renderer_destroy(a->renderer);
    SDL_DestroyRenderer(a->sdl);
    SDL_DestroyWindow(a->window);
#ifndef __EMSCRIPTEN__
    n2t_gui_config_free(&a->cfg);
#endif
    SDL_free(a->clipboard.pushed);
    free(a);
}
