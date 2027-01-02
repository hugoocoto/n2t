#define _GNU_SOURCE
#define SDL_MAIN_HANDLED
#include "n2t_gui_config.h"
#include "n2t_gui_input.h"
#include "n2t_gui_render.h"
#include "wasm/n2t_wasm_ws.h"
#include "n2t_compress.h"
#include "n2t_draw.h"
#include "n2t_grid.h"
#include "n2t_frame.h"

/* Avoid the name collision with the protocol's n2t_shm_attach typedef. */
#define n2t_shm_attach unused_shm_attach
#include "n2t_shm.h"
#undef n2t_shm_attach

#include "n2t_transport.h"
#include "n2t_server.h"
#ifdef N2T_GUI_GPU_LINK
#include <drm_fourcc.h>
#endif

#ifdef N2T_HAVE_FONTCONFIG
#include <fontconfig/fontconfig.h>
#include <SDL3_ttf/SDL_ttf.h>
#endif
#include <errno.h>
#include <fcntl.h>
#include <float.h>
#include <math.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <unistd.h>

#if defined(__linux__) && defined(MFD_ALLOW_SEALING) && defined(F_SEAL_WRITE)
#define HAVE_SNAPSHOTS 1
#else
#define HAVE_SNAPSHOTS 0
#endif

#define CHECK(expr) do {                                                       \
    if (!(expr)) {                                                             \
        fprintf(stderr, "%s:%d: %s failed\n", __FILE__, __LINE__, #expr);      \
        exit(EXIT_FAILURE);                                                    \
    }                                                                         \
} while (0)

enum { ROOT = 1, TILES, SHARED, BACK, FRONT, WIDTH = 160, HEIGHT = 96 };

/* Observe the callback's wait choices without wall-clock timing assertions. */
static bool benchmark, paired;
#ifdef __linux__
#include "n2t_video_internal.h"
#include <stdatomic.h>
#define HAVE_VIDEO_TESTS 1
static bool automatic, production, lossless, matched, missed;
static bool fail_present, fail_scaled, fail_atlas;
static unsigned target_creations, atlas_creations, presents;
SDL_Texture *__real_SDL_CreateTexture(SDL_Renderer *, SDL_PixelFormat, SDL_TextureAccess, int, int);
SDL_Texture *__wrap_SDL_CreateTexture(SDL_Renderer *r, SDL_PixelFormat fmt, SDL_TextureAccess access, int w, int h)
{
    if (access == SDL_TEXTUREACCESS_STATIC && fmt == SDL_PIXELFORMAT_ARGB8888) {
        if (fail_atlas) return NULL;
        ++atlas_creations;
    }
    if (access == SDL_TEXTUREACCESS_TARGET) ++target_creations;
    if (fail_scaled && access == SDL_TEXTUREACCESS_TARGET) {
        fail_scaled = false;
        SDL_SetError("Injected scaled texture failure");
        return NULL;
    }
    return __real_SDL_CreateTexture(r, fmt, access, w, h);
}

bool __real_SDL_RenderPresent(SDL_Renderer *);
bool __wrap_SDL_RenderPresent(SDL_Renderer *r)
{
    ++presents;
    if (!fail_present) return __real_SDL_RenderPresent(r);
    fail_present = false;
    return false;
}

static atomic_int encoded;
static enum backend encoder_backend;
static unsigned video_commits;
static bool video_pending;
static uint64_t committed, packet_bytes;
static unsigned idrs, predicted, gaps;

int __real_n2t_video_is_idr(const n2t_video *);
int __wrap_n2t_video_is_idr(const n2t_video *v)
{
    /* The server checks IDR before sending and waits for ACK before sending again. */
    if (benchmark) atomic_store(&encoded, n2t_video_backend(v));
    return __real_n2t_video_is_idr(v);
}
#endif
static int delays, waits, snapshot_fd, step_error, poll_error;
static n2t_client *reply_peer;
static int close_wait_fd = -1, close_waits, close_sends;

static ssize_t viewer_send(int fd, const void *buf, size_t len, int flags)
{
    if (fd == close_wait_fd && ++close_sends <= 2) {
        errno = close_sends == 1 ? EINTR : EAGAIN;
        return -1;
    }
    return send(fd, buf, len, flags);
}

/* Force one short write or error without relying on socket buffer sizes. */
static ssize_t next_upload_write;
static ssize_t viewer_write(n2t_transport *t, const void *buf, size_t len)
{
    ssize_t limit = next_upload_write;
    next_upload_write = 0;
    if (limit < 0) return limit;
    if (limit && (size_t)limit < len) len = (size_t)limit;
    return n2t_transport_write(t, buf, len);
}

static int viewer_wait(struct pollfd *fds, nfds_t count, int timeout)
{
    if (close_wait_fd < 0 || count != 1 || fds->fd != close_wait_fd)
        return poll(fds, count, timeout);
    if (fds->events == POLLOUT) {
        CHECK(close_sends == 2);
        return poll(fds, count, timeout);
    }
    CHECK(fds->events == POLLIN && timeout > 0 && timeout <= 1000);
    if (++close_waits == 1) {
        errno = EINTR;
        return -1;
    }
    return 0;
}

static bool record_wait(SDL_Event *event, Sint32 ms)
{
    CHECK(!event && ms == 16);
    ++delays;
    return benchmark && SDL_WaitEventTimeout(event, ms);
}

static int viewer_step(n2t_client *c, int timeout)
{
    if (step_error) return step_error;
    if (timeout) {
        CHECK(timeout == 1);
        ++waits;
        if (reply_peer) {
            CHECK(!n2t_client_frame_commit(reply_peer, ROOT, 42));
            CHECK(!n2t_client_flush(reply_peer, 0));
            /* The whole reply is queued. A 1 ms deadline can expire between header and body. */
            timeout = 0;
        }
    }
    return n2t_client_step(c, timeout);
}

static bool corrupt_video;
static uint64_t expected_video_base;

static int viewer_poll(n2t_client *c, n2t_header *h, const uint8_t **p, size_t *len, int *fd)
{
    if (poll_error) return poll_error;
    int rc = n2t_client_poll_frame(c, h, p, len, fd);
#ifdef HAVE_VIDEO_TESTS
    if (rc == 1 && h->opcode == N2T_OP_FRAME_COMMIT) {
        ++video_commits;
        if (benchmark) {
            n2t_frame_commit m;
            CHECK(n2t_decode_frame_commit(&m, *p, *len) == (int)*len);
            committed = m.sequence;
        }
    }
#endif
    if (rc == 1 && h->opcode == N2T_OP_H264_FRAME) {
        n2t_h264_frame m;
        CHECK(n2t_decode_h264_frame(&m, *p, *len) == (int)*len);
        CHECK(m.packet.len > 1);
        if (benchmark) {
#ifdef __linux__
            encoder_backend = atomic_exchange(&encoded, UNKNOWN);
            CHECK(!video_pending);
            video_pending = true;
            unsigned slice = 0;
            for (size_t i = 3; i < m.packet.len && !slice; ++i) {
                const uint8_t *nal = m.packet.data + i;
                if (!nal[-3] && !nal[-2] && nal[-1] == 1 && (*nal & 31) <= 5)
                    slice = *nal & 31;
            }
            CHECK(slice == (m.base_sequence ? 1u : 5u));
            packet_bytes += m.packet.len;
            if (m.base_sequence) {
                CHECK(m.base_sequence == expected_video_base && m.sequence > m.base_sequence);
                gaps += m.sequence > m.base_sequence + 1;
                ++predicted;
            } else ++idrs;
#endif
        } else CHECK(m.base_sequence == expected_video_base);
        if (!corrupt_video) return rc;
        /* Corrupt one access unit between the real transport and decoder. */
        static uint8_t bad[29];
        m.packet.len = 1;
        CHECK(n2t_encode_h264_frame(bad, sizeof bad, &m) == sizeof bad);
        *p = bad;
        *len = h->payload_len = sizeof bad;
    }
    if (rc == 1 && *fd >= 0) snapshot_fd = *fd;
    return rc;
}

/* The socket pair has no handshake, and the hidden window has no system clipboard. */
static SDL_Window *keyboard_focus;
static int clipboard_writes, desktop_copies, desktop_pastes, desktop_commits;
static int desktop_clears, desktop_shortcuts;
static bool has_text = true, write_ok = true;
static uint64_t copy_revision, copy_epoch;
static uint64_t viewer_caps;
static n2t_desktop_scroll desktop_scroll;
static int desktop_scrolls, desktop_leaves;
static uint32_t payload_limit = N2T_MAX_PAYLOAD_LEN;
static const char *host_text = "copied";
static uint64_t *invalidate_read;
static bool blur_on_read;

static char *read_host_text(void)
{
    if (invalidate_read) ++*invalidate_read;
    if (blur_on_read) keyboard_focus = NULL;
    return host_text ? SDL_strdup(host_text) : NULL;
}

static bool set_clipboard(const char *text)
{
    CHECK(!strcmp(text, "copied"));
    if (write_ok) host_text = "copied";
    ++clipboard_writes;
    return write_ok;
}

static int desktop_copy(n2t_client *client, const n2t_desktop_input *input)
{
    if (input->kind == N2T_OP_FOCUS_EVENT) {
        n2t_focus_event focus;
        CHECK(n2t_decode_focus_event(&focus, input->body.data, input->body.len) == (int)input->body.len);
        CHECK(focus.focused == (keyboard_focus != NULL));
        return 0;
    }
    if (input->kind == N2T_OP_POINTER_EVENT) {
        n2t_pointer_event pointer;
        CHECK(n2t_decode_pointer_event(&pointer, input->body.data, input->body.len) ==
              (int)input->body.len);
        if (pointer.action == N2T_POINTER_ACTION_LEAVE) ++desktop_leaves;
        return 0;
    }
    if (input->kind == N2T_OP_SCROLL_EVENT) {
        CHECK(n2t_decode_desktop_scroll(&desktop_scroll, input->body.data, input->body.len) ==
              (int)input->body.len);
        ++desktop_scrolls;
        return 0;
    }
    if (input->kind == N2T_OP_KEY_EVENT) {
        n2t_key_event key;
        CHECK(n2t_decode_key_event(&key, input->body.data, input->body.len) == (int)input->body.len);
        CHECK(key.hid_usage == SDL_SCANCODE_V && key.action == N2T_KEY_ACTION_PRESS);
        CHECK(copy_revision == input->revision && copy_epoch == input->input_epoch);
        if (desktop_clears != desktop_shortcuts) {
            CHECK(key.modifiers == N2T_MOD_CTRL && desktop_clears == desktop_shortcuts + 1);
            ++desktop_shortcuts;
            return 0;
        }
        CHECK(key.modifiers == (N2T_MOD_CTRL | (desktop_pastes ? N2T_MOD_SHIFT : 0)));
        CHECK(desktop_copies == 4 + desktop_pastes);
        ++desktop_pastes;
        return 0;
    }
    if (input->kind == N2T_OP_TEXT_INPUT) {
        n2t_text_input commit;
        CHECK(n2t_decode_text_input(&commit, input->body.data, input->body.len) == (int)input->body.len);
        CHECK(desktop_pastes == 2 && commit.text.len == 6 && !memcmp(commit.text.data, "copied", 6));
        ++desktop_commits;
        return 0;
    }
    CHECK(client && input->kind == N2T_OP_CLIPBOARD_SET);
    copy_revision = input->revision;
    copy_epoch = input->input_epoch;
    n2t_clipboard_set set;
    CHECK(n2t_decode_clipboard_set(&set, input->body.data, input->body.len) == (int)input->body.len);
    if (!set.data.len) {
        ++desktop_clears;
        return 0;
    }
    CHECK(set.data.len == strlen(host_text) && !memcmp(set.data.data, host_text, set.data.len));
    ++desktop_copies;
    return 0;
}

static bool minimized;
static int output_override, output_w, output_h;
static bool viewer_output_size(SDL_Renderer *sdl, int *w, int *h)
{
    if (output_override < 0) return false;
    if (output_override > 0) {
        *w = output_w;
        *h = output_h;
        return true;
    }
    return SDL_GetRenderOutputSize(sdl, w, h);
}

#ifdef __linux__
static uint64_t traced_exact;
static void viewer_trace(const char *event, uint32_t stream, uint64_t sequence, uint64_t base,
                         const n2t_video *codec)
{
    if (!strcmp(event, "exact")) traced_exact = sequence;
    n2t_video_trace(event, stream, sequence, base, codec);
}
#define n2t_video_trace viewer_trace
#endif
#define n2t_client_desktop_input desktop_copy
#define SDL_SetClipboardText set_clipboard
#define n2t_client_get_info(c) (paired || (viewer_caps & N2T_CAP_H264) ? n2t_client_get_info(c) : \
    &(n2t_client_info){.max_payload_len = payload_limit, .caps = viewer_caps})
#define SDL_GetKeyboardFocus() keyboard_focus
#define SDL_HasClipboardText() has_text
#define SDL_HasClipboardData(type) (!strcmp(type, "image/png"))
#define SDL_GetClipboardData(type, size) (*(size) = 8, SDL_strdup("\211PNG\r\n\032\n"))
#define SDL_GetClipboardText() read_host_text()
#define SDL_WaitEventTimeout record_wait
#define SDL_GetWindowFlags(w) (minimized ? SDL_WINDOW_MINIMIZED : SDL_GetWindowFlags(w))
#define SDL_GetRenderOutputSize viewer_output_size
#define n2t_client_step viewer_step
#define n2t_client_poll_frame viewer_poll
#define n2t_transport_write viewer_write
#define send viewer_send
#define poll viewer_wait
#define SDL_AppIterate n2t_gui_iterate
#include "../gui/main.c"
#undef poll
#undef send
#undef n2t_transport_write
#undef n2t_video_trace
#undef SDL_AppIterate
#include "../tools/cli/native/desktop_title.c"
#undef main
#undef n2t_client_poll_frame
#undef n2t_client_step
#undef SDL_GetWindowFlags
#undef SDL_GetRenderOutputSize
#undef SDL_WaitEventTimeout
#undef SDL_GetKeyboardFocus
#undef n2t_client_get_info
#undef SDL_HasClipboardText
#undef SDL_GetClipboardData
#undef SDL_HasClipboardData
#undef SDL_GetClipboardText
#undef SDL_SetClipboardText
#undef n2t_client_desktop_input

static void check_theme(n2t_theme t)
{
    static const uint32_t expected[] = {
        0x141617FF, 0x282828FF, 0x1D2021FF, 0x928374FF,
        0xA89984FF, 0xD4BE98FF, 0xDDC7A1FF, 0xFFFFFFFF,
        0xEA6962FF, 0xE78A4EFF, 0xD8A657FF, 0xA9B665FF,
        0x89B482FF, 0x7DAEA3FF, 0xD3869BFF, 0x4B5F9BFF
    };
    for (size_t i = 0; i < SDL_arraysize(expected); ++i)
        CHECK(t.base[i] == expected[i]);
    CHECK(t.bg == expected[0] && t.fg == expected[5]);
    CHECK(t.cursor == expected[6] && t.border == 0x2c2a26ff);
    CHECK(t.accent == 0xdf91acff && t.selection == expected[2]);
    CHECK(t.status_bg == expected[1] && t.status_fg == expected[5]);
    CHECK(n2t_rgba_r(0x1234ABCD) == 0x12 && n2t_rgba_g(0x1234ABCD) == 0x34);
    CHECK(n2t_rgba_b(0x1234ABCD) == 0xAB && n2t_rgba_a(0x1234ABCD) == 0xCD);
}

static void write_lua(char *path, const char *source)
{
    int fd = mkstemp(path);
    CHECK(fd >= 0);
    FILE *file = fdopen(fd, "w");
    CHECK(file);
    CHECK(fputs(source, file) >= 0);
    CHECK(fclose(file) == 0);
}

static void test_origin(void)
{
    n2t_origin local = n2t_origin_parse("unix:///tmp/n2t.sock", false);
    CHECK(!strcmp(local.label, "LOCAL") && local.color == 0x237A57FF && !local.read_only);
    CHECK(n2t_origin_parse("unix://", false).color == local.color);
    const char *invalid[] = {NULL, "", "LOCAL", "unix://host", "ssh://", "ssh://@host",
                             "ssh://host\nLOCAL", "ssh://bad host", "ssh://user:secret@host",
                             "tcp://dev", "tcp://:123", "tcp://dev:65536", "tcp://[bad]:5"};
    for (size_t i = 0; i < SDL_arraysize(invalid); ++i) {
        n2t_origin o = n2t_origin_parse(invalid[i], true);
        CHECK(!strcmp(o.label, "? UNKNOWN") && o.color == 0x596273FF && o.read_only);
    }
    n2t_origin dev = n2t_origin_parse("ssh://dev/n2t bridge --session LOCAL", true);
    CHECK(!strcmp(dev.label, "SSH dev") && dev.color == 0xA13568FF && dev.read_only);
    CHECK(n2t_origin_parse("ssh://dev", false).color == dev.color);
    CHECK(n2t_origin_parse("ssh://prod", false).color == 0x315CA8FF);
    CHECK(n2t_origin_parse("tcp://dev:7420", false).color == 0xA04B16FF);
    CHECK(!strcmp(n2t_origin_parse("ssh://me@dev:22/cmd", false).label, "SSH me@dev:22"));
    CHECK(!strcmp(n2t_origin_parse("tcp://[::1]:7420", false).label, "TCP [::1]:7420"));
    CHECK(!strcmp(n2t_origin_parse("tcp://100.64.0.1:42", false).label, "TCP 100.64.0.1:42"));
    CHECK(!strcmp(n2t_origin_parse("ssh://::1/cmd", false).label, "SSH ::1"));
    CHECK(!strcmp(n2t_origin_parse("ssh://user@::1/cmd", false).label, "SSH user@::1"));
    CHECK(!strcmp(n2t_origin_parse("ssh://bad:1:2/cmd", false).label, "? UNKNOWN"));
    CHECK(!strcmp(n2t_origin_parse("tcp://::1", false).label, "? UNKNOWN"));
}

static void test_viewer_caps(void)
{
    uint64_t local = n2t_gui_viewer_caps("unix:///tmp/n2t.sock");
    CHECK(local & N2T_CAP_DESKTOP_OUTPUT);
    CHECK(!(local & (N2T_CAP_CATALOG | N2T_CAP_SESSION_LIST | N2T_CAP_DESKTOP_LAYOUT)));
    CHECK((local & N2T_CAP_SHM) && (local & N2T_CAP_SHM_REPLAY) && (local & N2T_CAP_ZSTD));
    CHECK(!(local & (N2T_CAP_REMOTE_REPLAY | N2T_CAP_DRAW_ZSTD | N2T_CAP_RGB8_REPLAY)));
    const char *remote[] = {"ssh://host/n2t bridge", "tcp://100.64.0.1:7421",
                            "ws://localhost:7421", "wss://host/n2t"};
    for (size_t i = 0; i < SDL_arraysize(remote); ++i) {
        uint64_t caps = n2t_gui_viewer_caps(remote[i]);
        CHECK(caps == ((local & ~(uint64_t)(N2T_CAP_SHM | N2T_CAP_SHM_REPLAY)) | N2T_CAP_REMOTE_REPLAY | N2T_CAP_DRAW_ZSTD | N2T_CAP_RGB8_REPLAY));
    }
}

static void test_live_config(void)
{
    char path[] = "/tmp/n2t-live-XXXXXX";
    int fd = mkstemp(path);
    CHECK(fd >= 0);
    const char first[] = "N2T_THEME=old", bad[] = "N2T_THEME=broken\0value", next[] = "N2T_THEME=newer";
    struct stat last = {0};
    n2t_live_config cfg;
    CHECK(write(fd, first, sizeof first - 1) == sizeof first - 1);
    CHECK(n2t_live_read(path, &last, &cfg) && !strcmp(cfg.theme, "old"));
    const char *theme = cfg.theme;
    CHECK(pwrite(fd, bad, sizeof bad - 1, 0) == sizeof bad - 1);
    CHECK(!n2t_live_read(path, &last, &cfg) && last.st_size == sizeof first - 1);
    CHECK(cfg.theme == theme && !strcmp(theme, "old"));
    CHECK(!ftruncate(fd, 0) && pwrite(fd, next, sizeof next - 1, 0) == sizeof next - 1);
    CHECK(n2t_live_read(path, &last, &cfg) && !strcmp(cfg.theme, "newer"));
    CHECK(!close(fd) && !unlink(path));
    CHECK(!mkfifo(path, 0600));
    CHECK(!n2t_live_read(path, &last, &cfg) && !strcmp(cfg.theme, "newer"));
    CHECK(!unlink(path));
}

static void test_config(void)
{
    n2t_gui_config c;
    CHECK(n2t_gui_config_defaults(&c) == 0);
    CHECK(c.width == 1280 && c.height == 800 && c.font_size == 29);
    CHECK(!c.session_name && !c.font_path && !c.config_path && !c.read_only && !c.surface_id);
    CHECK(c.resize_policy == N2T_RESIZE_POLICY_ACTIVE_CLIENT && !strcmp(c.title, "n2t"));
    CHECK(!c.connect_uri);
    char *defaults[] = {"test_gui", NULL};
    CHECK(!n2t_gui_config_parse_args(&c, 1, defaults));
    char socket_path[N2T_SOCKET_PATH_CAP];
    CHECK(n2t_default_socket_path(socket_path, sizeof socket_path) == 0);
    CHECK(!strncmp(c.connect_uri, "unix://", 7));
    CHECK(!strcmp(c.connect_uri + 7, socket_path));
    check_theme(c.theme);
    CHECK(n2t_gui_hide_mouse(NULL) && n2t_gui_hide_mouse("1") && !n2t_gui_hide_mouse("0"));

    char dir[] = "/tmp/n2t-config-XXXXXX", module[128], profile[128];
    CHECK(mkdtemp(dir));
    snprintf(module, sizeof module, "%s/base16.lua", dir);
    FILE *f = fopen(module, "w");
    CHECK(f && fputs("return {base00='010203',base0d='#112233',fg='#ffffff'}", f) >= 0);
    CHECK(!fclose(f));
    snprintf(profile, sizeof profile, "%s/profile-XXXXXX", dir);
    write_lua(profile, "local c = require('base16') "
                       "return {theme=c,gui={colors={fg='aabbcc44',readonly_badge=c.base0d}}}");
    CHECK(!n2t_gui_config_load_lua(&c, profile));
    CHECK(c.theme.bg == 0x010203ff && c.theme.accent == 0x112233ff);
    CHECK(c.theme.fg == 0xaabbcc44 && c.theme.readonly_badge == 0x112233ff);
    CHECK(!unlink(profile) && !unlink(module) && !rmdir(dir));
    n2t_gui_config_free(&c);
    CHECK(!n2t_gui_config_defaults(&c));

    char path[] = "/tmp/n2t-gui-XXXXXX";
    write_lua(path,
        "Config = { gui = {connect_uri='unix:///lua', session_name='one', surface_id=7,"
        "read_only=false, resize_policy='min', width=900, height=600, font_size=13.5,"
        "font_path='mono.ttf', title='Lua'}, theme = {base00='#aBcDeF', base05=0x12345678,"
        "base0D='#11223344', fg='#654321', cursor=0xFEDCBA98} }");
    CHECK(n2t_gui_config_load_lua(&c, path) == 0);
    CHECK(!strcmp(c.config_path, path) && !strcmp(c.connect_uri, "unix:///lua"));
    CHECK(!strcmp(c.session_name, "one") && c.surface_id == 7 && !c.read_only);
    CHECK(!strcmp(c.font_path, "mono.ttf") && !strcmp(c.title, "Lua"));
    CHECK(c.resize_policy == N2T_RESIZE_POLICY_MIN);
    CHECK(c.width == 900 && c.height == 600 && c.font_size == 13.5f);
    CHECK(c.theme.bg == 0xABCDEFFF && c.theme.accent == 0x11223344);
    CHECK(c.theme.fg == 0x654321FF && c.theme.status_fg == 0x12345678);
    CHECK(c.theme.cursor == 0xFEDCBA98 && c.theme.border == 0x2c2a26ff);
    n2t_gui_config_free(&c);
    CHECK(!c.connect_uri && !c.session_name && !c.font_path && !c.title && !c.config_path);

    CHECK(!setenv("N2T_TERM_FONT_PATH", "env.ttf", 1));
    CHECK(!setenv("N2T_TERM_FONT_SIZE", "21", 1));
    const char *font;
    float size;
    n2t_live_config live = {.font_path = "live.ttf", .font_size = "24"};
    char *partial[] = {"test_gui", "--font-size", "29", NULL};
    CHECK(!n2t_gui_config_defaults(&c));
    CHECK(!n2t_gui_config_parse_args(&c, 3, partial));
    CHECK(n2t_gui_resolve_font(&c, NULL, &font, &size) && size == 29 && !strcmp(font, "env.ttf"));
    CHECK(n2t_gui_resolve_font(&c, &live, &font, &size) && size == 29 && !strcmp(font, "live.ttf"));
    n2t_gui_config_free(&c);

    char *path_only[] = {"test_gui", "--font-path", "cli.ttf", NULL};
    CHECK(!n2t_gui_config_defaults(&c));
    CHECK(!n2t_gui_config_parse_args(&c, 3, path_only));
    CHECK(n2t_gui_resolve_font(&c, NULL, &font, &size) && size == 21 && !strcmp(font, "cli.ttf"));
    CHECK(n2t_gui_resolve_font(&c, &live, &font, &size) && size == 24 && !strcmp(font, "cli.ttf"));
    n2t_gui_config_free(&c);

    char *args[] = {"test_gui", "--read-only", "--session", "two", "--surface", "42",
                    "--resize-policy", "fixed", "--width", "1024", "--height", "768",
                    "--font-path", "cli.ttf", "--font-size", "18.25",
                    "--connect", "ws://localhost", "--config", path, NULL};
    CHECK(n2t_gui_config_defaults(&c) == 0);
    CHECK(n2t_gui_config_parse_args(&c, SDL_arraysize(args) - 1, args) == 0);
    CHECK(n2t_gui_resolve_font(&c, NULL, &font, &size) && size == 18.25f && !strcmp(font, "cli.ttf"));
    CHECK(n2t_gui_resolve_font(&c, &live, &font, &size) && size == 18.25f && !strcmp(font, "cli.ttf"));
    CHECK(!unsetenv("N2T_TERM_FONT_PATH") && !unsetenv("N2T_TERM_FONT_SIZE"));
    CHECK(unlink(path) == 0);
    CHECK(c.read_only && c.surface_id == 42 && !strcmp(c.session_name, "two"));
    CHECK(c.resize_policy == N2T_RESIZE_POLICY_FIXED_SCALED);
    CHECK(c.width == 1024 && c.height == 768 && c.font_size == 18.25f);
    CHECK(!strcmp(c.connect_uri, "ws://localhost") && !strcmp(c.title, "Lua"));
    CHECK(c.theme.bg == 0xABCDEFFF);
    n2t_gui_config_free(&c);

    CHECK(!n2t_gui_config_defaults(&c));
    char *measure[] = {"test_gui", "--measure-font", NULL};
    CHECK(!n2t_gui_config_parse_args(&c, 2, measure) && c.measure_font && !c.connect_uri);
    for (int i = 0; i < 2; ++i) {
        const char *bad = i ? "257" : "0.5";
        CHECK(!setenv("N2T_TERM_FONT_SIZE", bad, 1));
        CHECK(!n2t_gui_resolve_font(&c, NULL, &font, &size));
        CHECK(!setenv("N2T_TERM_FONT_SIZE", "21", 1));
        live.font_size = bad;
        CHECK(!n2t_gui_resolve_font(&c, &live, &font, &size));
        CHECK(!n2t_gui_measure_font(NULL, i ? 257 : 0.5f, NULL, NULL));
    }
    CHECK(!unsetenv("N2T_TERM_FONT_SIZE"));
    n2t_gui_config_free(&c);

    const char *bad_lua[] = {
        "Config={gui={font_size=0.5}}", "Config={gui={font_size=257}}",
        "Config = {", "Config={gui={width=0}}", "Config={gui={surface_id=1.5}}",
        "Config={gui={resize_policy='bad'}}", "Config={gui={font_size=-1}}",
        "Config={theme={bg='#abc'}}", "Config={theme={base0F='#abcdxy'}}",
        "Config={theme={fg=4294967296}}", "Config={gui={colors={bg='bad'}}}"
    };
    for (size_t i = 0; i < SDL_arraysize(bad_lua); ++i) {
        char bad_path[] = "/tmp/n2t-gui-XXXXXX";
        write_lua(bad_path, bad_lua[i]);
        CHECK(n2t_gui_config_defaults(&c) == 0);
        int rc = n2t_gui_config_load_lua(&c, bad_path);
        CHECK(unlink(bad_path) == 0);
        n2t_gui_config_free(&c);
        CHECK(rc == -1);
    }
    char *bad_cli[][2] = {
        {"--font-size", "0.5"}, {"--font-size", "257"},
        {"--width", "0"}, {"--height", "10px"}, {"--surface", "4294967296"},
        {"--resize-policy", "bad"}, {"--font-size", "nan"}, {"--font-size", "0"}
    };
    for (size_t i = 0; i < SDL_arraysize(bad_cli); ++i) {
        char *argv[] = {"test_gui", bad_cli[i][0], bad_cli[i][1], NULL};
        CHECK(n2t_gui_config_defaults(&c) == 0);
        CHECK(n2t_gui_config_parse_args(&c, 3, argv) == -1);
        n2t_gui_config_free(&c);
    }
}

static n2t_gui_mapped_event translate(SDL_Event e, float scale, uint16_t opcode)
{
    n2t_gui_mapped_event m;
    CHECK(n2t_gui_translate_event(&e, scale, NULL, &m));
    CHECK(m.opcode == opcode);
    if (opcode) CHECK(!m.quit && !m.clipboard_sync);
    return m;
}


static void test_mouse_visibility(void)
{
    SDL_Event e = {.text = {.type = SDL_EVENT_TEXT_INPUT, .text = "a"}};
    CHECK(!n2t_gui_mouse_hidden(false, &e, false));
    CHECK(n2t_gui_mouse_hidden(false, &e, true));
    e = (SDL_Event){.key = {.type = SDL_EVENT_KEY_DOWN, .scancode = SDL_SCANCODE_LSHIFT}};
    CHECK(!n2t_gui_mouse_hidden(false, &e, true));
    e.key.scancode = SDL_SCANCODE_RETURN;
    CHECK(n2t_gui_mouse_hidden(false, &e, true));
    e.type = SDL_EVENT_KEY_UP;
    CHECK(n2t_gui_mouse_hidden(true, &e, true));
    e.type = SDL_EVENT_MOUSE_MOTION;
    CHECK(!n2t_gui_mouse_hidden(true, &e, true));
}

static void test_paste(void)
{
    n2t_gui_clipboard clip = {0};
    SDL_Event e = {.key = {.type = SDL_EVENT_KEY_DOWN, .scancode = SDL_SCANCODE_V,
                           .mod = SDL_KMOD_CTRL | SDL_KMOD_SHIFT}};
    n2t_gui_mapped_event out = translate(e, 1, N2T_OP_KEY_EVENT);
    CHECK(out.paste && out.key.action == N2T_KEY_ACTION_PRESS);
    e.key.repeat = true;
    CHECK(!n2t_gui_translate_event(&e, 1, NULL, &out));
    e.type = SDL_EVENT_KEY_UP;
    CHECK(!translate(e, 1, N2T_OP_KEY_EVENT).paste);
    e = (SDL_Event){.edit = {.type = SDL_EVENT_TEXT_EDITING, .text = "界"}};
    CHECK(!translate(e, 1, N2T_OP_TEXT_EDITING).paste);
    CHECK(!n2t_gui_take_paste(&clip, 0, "x", 128, false, &out));
    const char text[] = "é\n界\r\n🙂";
    for (int desktop = 0; desktop <= 1; desktop++) {
        uint32_t limit = sizeof text - 1 + (desktop ? 26 : 4);
        uint64_t gesture = ++clip.generation;
        CHECK(n2t_gui_take_paste(&clip, gesture, text, limit, desktop, &out));
        CHECK(out.opcode == N2T_OP_TEXT_INPUT && out.text.text.len == sizeof text - 1);
        CHECK(!memcmp(out.text.text.data, text, sizeof text - 1));
        CHECK(!n2t_gui_take_paste(&clip, gesture, text, limit, desktop, &out));
        gesture = ++clip.generation;
        CHECK(!n2t_gui_take_paste(&clip, gesture, text, limit - 1, desktop, &out));
        CHECK(!n2t_gui_take_paste(&clip, gesture, "x", limit, desktop, &out));
        gesture = ++clip.generation;
        CHECK(!n2t_gui_take_paste(&clip, gesture, "x", 1, desktop, &out));
    }
    const char *bad[] = {NULL, "", "\xc0\x80", "\xed\xa0\x80", "ok\xf0\x9f"};
    for (size_t i = 0; i < sizeof bad / sizeof *bad; i++) {
        uint64_t gesture = ++clip.generation;
        CHECK(!n2t_gui_take_paste(&clip, gesture, bad[i], 128, false, &out));
    }

    /* A focus/scene change while SDL is reading cancels even a same-ID return. */
    uint64_t gesture = ++clip.generation;
    clip.requested = gesture;
    clip.outstanding = 1;
    ++clip.generation;
    CHECK(!n2t_gui_take_paste(&clip, gesture, text, 128, true, &out));
    CHECK(!n2t_gui_clipboard_reply(&clip, false));
    /* Refocus before the old GET completes. Only the latest reply may apply. */
    clip.outstanding = 2;
    clip.requested = ++clip.generation;
    CHECK(!n2t_gui_clipboard_reply(&clip, false));
    CHECK(!n2t_gui_clipboard_reply(&clip, false));
    CHECK(!clip.outstanding && !n2t_gui_clipboard_reply(&clip, true));
    clip.outstanding = 1;
    CHECK(n2t_gui_clipboard_reply(&clip, true));
}

static void test_input(void)
{
    CHECK(n2t_gui_map_mods(SDL_KMOD_RSHIFT) == N2T_MOD_SHIFT);
    CHECK(n2t_gui_map_mods(SDL_KMOD_LCTRL) == N2T_MOD_CTRL);
    CHECK(n2t_gui_map_mods(SDL_KMOD_RALT) == N2T_MOD_ALT);
    CHECK(n2t_gui_map_mods(SDL_KMOD_LGUI) == N2T_MOD_SUPER);
    CHECK(n2t_gui_map_mods(SDL_KMOD_CAPS | SDL_KMOD_NUM) == 0);
    SDL_Event e = {.key = {.type = SDL_EVENT_KEY_DOWN, .key = SDLK_A, .scancode = SDL_SCANCODE_A,
                           .mod = SDL_KMOD_LSHIFT | SDL_KMOD_RCTRL | SDL_KMOD_LALT | SDL_KMOD_RGUI}};
    n2t_gui_mapped_event m = translate(e, 1, N2T_OP_KEY_EVENT);
    CHECK(m.keysym == SDLK_A && m.scancode == SDL_SCANCODE_A && m.key.hid_usage == 4);
    CHECK(m.key.modifiers == (N2T_MOD_SHIFT | N2T_MOD_CTRL | N2T_MOD_ALT | N2T_MOD_SUPER));
    CHECK(m.key.action == N2T_KEY_ACTION_PRESS);
    e.key.repeat = true;
    CHECK(translate(e, 1, N2T_OP_KEY_EVENT).key.action == N2T_KEY_ACTION_REPEAT);
    e.type = SDL_EVENT_KEY_UP;
    CHECK(translate(e, 1, N2T_OP_KEY_EVENT).key.action == N2T_KEY_ACTION_RELEASE);

    /* A layout-specific symbol must leave the physical mux binding intact. */
    e = (SDL_Event){.key = {.type = SDL_EVENT_KEY_DOWN, .key = SDLK_SPACE,
                            .scancode = SDL_SCANCODE_SPACE, .mod = SDL_KMOD_RCTRL | SDL_KMOD_CAPS}};
    m = translate(e, 1, N2T_OP_KEY_EVENT);
    CHECK(m.key.hid_usage == 44 && m.key.modifiers == N2T_MOD_CTRL);
    e.key = (SDL_KeyboardEvent){.type = SDL_EVENT_KEY_DOWN, .key = 0x0441,
                                .scancode = SDL_SCANCODE_C};
    m = translate(e, 1, N2T_OP_KEY_EVENT);
    CHECK(m.keysym == 0x0441 && m.key.hid_usage == 6 && !m.key.modifiers);

    const char utf8[] = "é界🙂";
    e = (SDL_Event){.text = {.type = SDL_EVENT_TEXT_INPUT, .text = utf8}};
    m = translate(e, 1, N2T_OP_TEXT_INPUT);
    CHECK(m.text.text.data == utf8 && m.text.text.len == sizeof utf8 - 1);
    e.text.text = NULL;
    CHECK(!n2t_gui_translate_event(&e, 1, NULL, &m));

    e = (SDL_Event){.edit = {.type = SDL_EVENT_TEXT_EDITING, .text = utf8, .start = 1, .length = 2}};
    m = translate(e, 1, N2T_OP_TEXT_EDITING);
    CHECK(m.editing.text.len == sizeof utf8 - 1 && m.editing.start == 1 && m.editing.length == 2);
    e.edit.length = 3;
    CHECK(!n2t_gui_translate_event(&e, 1, NULL, &m));
    e.edit.text = "";
    e.edit.start = e.edit.length = -1;
    m = translate(e, 1, N2T_OP_TEXT_EDITING);
    CHECK(!m.editing.text.len && !m.editing.start && !m.editing.length);

    e = (SDL_Event){.motion = {.type = SDL_EVENT_MOUSE_MOTION, .x = 3, .y = 7}};
    m = translate(e, 1.5f, N2T_OP_POINTER_EVENT);
    CHECK(m.pointer.action == N2T_POINTER_ACTION_MOVE && !m.pointer.modifiers && !m.pointer.button);
    CHECK(m.pointer.x == 4.5f && m.pointer.y == 10.5f);
    CHECK(translate(e, NAN, N2T_OP_POINTER_EVENT).pointer.x == 3);
    for (int button = SDL_BUTTON_LEFT; button <= SDL_BUTTON_RIGHT; button++) {
        e.motion.state = SDL_BUTTON_MASK(button);
        m = translate(e, 1, N2T_OP_POINTER_EVENT);
        CHECK(m.pointer.action == N2T_POINTER_ACTION_MOVE && m.pointer.button == button);
    }
    e.motion.state = SDL_BUTTON_LMASK | SDL_BUTTON_RMASK;
    CHECK(translate(e, 1, N2T_OP_POINTER_EVENT).pointer.button == SDL_BUTTON_LEFT);
    e.motion.state = SDL_BUTTON_X1MASK;
    CHECK(!translate(e, 1, N2T_OP_POINTER_EVENT).pointer.button);
    for (int i = 0; i < 2; ++i) {
        e = (SDL_Event){.button = {.type = i ? SDL_EVENT_MOUSE_BUTTON_UP : SDL_EVENT_MOUSE_BUTTON_DOWN,
                                  .button = SDL_BUTTON_RIGHT, .x = 2.5f, .y = 6}};
        m = translate(e, 2, N2T_OP_POINTER_EVENT);
        CHECK(m.pointer.action == (i ? N2T_POINTER_ACTION_RELEASE : N2T_POINTER_ACTION_PRESS));
        CHECK(m.pointer.button == SDL_BUTTON_RIGHT && m.pointer.x == 5 && m.pointer.y == 12);
        e.type = i ? SDL_EVENT_WINDOW_MOUSE_LEAVE : SDL_EVENT_WINDOW_MOUSE_ENTER;
        m = translate(e, 2, N2T_OP_POINTER_EVENT);
        CHECK(m.pointer.action == (i ? N2T_POINTER_ACTION_LEAVE : N2T_POINTER_ACTION_ENTER));
        CHECK(!m.pointer.x && !m.pointer.y && !m.pointer.button && !m.pointer.modifiers);

        e = (SDL_Event){.wheel = {.type = SDL_EVENT_MOUSE_WHEEL, .x = 1.25f, .y = -2,
                                 .mouse_x = 5, .mouse_y = 8,
                                 .direction = i ? SDL_MOUSEWHEEL_FLIPPED : SDL_MOUSEWHEEL_NORMAL}};
        m = translate(e, 1.5f, N2T_OP_SCROLL_EVENT);
        CHECK(m.scroll.dx == (i ? -1.25f : 1.25f) && m.scroll.dy == (i ? 2 : -2));
        CHECK(m.scroll_x == 7.5f && m.scroll_y == 12);
        e.type = i ? SDL_EVENT_WINDOW_FOCUS_LOST : SDL_EVENT_WINDOW_FOCUS_GAINED;
        CHECK(translate(e, 1, N2T_OP_FOCUS_EVENT).focus.focused == !i);
    }
    e = (SDL_Event){.window = {.type = SDL_EVENT_WINDOW_RESIZED, .data1 = 101, .data2 = 80}};
    m = translate(e, 1.5f, N2T_OP_RESIZE_EVENT);
    CHECK(m.resize.width == 152 && m.resize.height == 120 && m.resize.scale == 1.5f);
    e.type = SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED;
    m = translate(e, 2, N2T_OP_RESIZE_EVENT);
    CHECK(m.resize.width == 101 && m.resize.height == 80 && m.resize.scale == 2);
    e.type = SDL_EVENT_CLIPBOARD_UPDATE;
    m = translate(e, 1, 0);
    CHECK(m.clipboard_sync && !m.quit);
    e.type = SDL_EVENT_QUIT;
    m = translate(e, 1, 0);
    CHECK(m.quit && !m.clipboard_sync);
    e.type = SDL_EVENT_USER;
    CHECK(!n2t_gui_translate_event(&e, 1, NULL, &m));
    CHECK(!m.opcode && !m.quit && !m.clipboard_sync);
}

static const struct {
    const char *uri;
    bool read_only;
    int top;
} viewer_cases[] = {
    {"unix://", false, 0},
    {"unix:///tmp/n2t.sock", false, 0},
    {"ssh://dev/LOCAL", false, 4},
    {"tcp://dev:7420", false, 4},
    {NULL, false, 4},
    {"unix://", true, 4},
    {"ssh://dev", true, 4},
};

static void test_viewer_input(void)
{
    CHECK(n2t_gui_origin_height(NULL) == 0);
    for (size_t i = 0; i < SDL_arraysize(viewer_cases); ++i) {
        n2t_origin origin = n2t_origin_parse(viewer_cases[i].uri, viewer_cases[i].read_only);
        int top = viewer_cases[i].top;
        SDL_Rect content = n2t_gui_content(800, top + 600, &origin);
        CHECK(content.x == 0 && content.y == top && content.w == 800 && content.h == 600);
        CHECK(n2t_gui_content(800, 3, &origin).h == (top ? 0 : 3));
        SDL_Event e = {.button = {.type = SDL_EVENT_MOUSE_BUTTON_DOWN, .button = SDL_BUTTON_LEFT,
                                  .x = 100, .y = top / 2.0f}};
        n2t_gui_mapped_event m = translate(e, 2, N2T_OP_POINTER_EVENT);
        CHECK(n2t_gui_viewer_event(&m, content, 0, 0));
        CHECK(m.pointer.x == 200 && m.pointer.y == 0);
        e.button.y += 120;
        m = translate(e, 2, N2T_OP_POINTER_EVENT);
        CHECK(n2t_gui_viewer_event(&m, content, 320, 300));
        CHECK(m.pointer.x == 60 && m.pointer.y == 120);
        m.pointer.y = top - 1;
        CHECK(!n2t_gui_viewer_event(&m, content, 0, 0) && m.outside_canvas);
        m.pointer.action = N2T_POINTER_ACTION_RELEASE;
        CHECK(n2t_gui_viewer_event(&m, content, 0, 0) && m.pointer.y == 0);

        e = (SDL_Event){.wheel = {.type = SDL_EVENT_MOUSE_WHEEL, .y = -2,
                                 .mouse_x = 100, .mouse_y = top / 2.0f + 120}};
        m = translate(e, 2, N2T_OP_SCROLL_EVENT);
        CHECK(n2t_gui_viewer_event(&m, content, 320, 300));
        CHECK(m.scroll_x == 60 && m.scroll_y == 120 && m.scroll.dy == -2);
        m.scroll_y = top - 1;
        CHECK(!n2t_gui_viewer_event(&m, content, 0, 0));
    }
}

static void test_canvas_input(void)
{
    SDL_Rect rect = n2t_gui_fit_canvas(800, 600, 320, 300);
    CHECK(rect.x == 80 && rect.y == 0 && rect.w == 640 && rect.h == 600);
    SDL_Event e = {.button = {.type = SDL_EVENT_MOUSE_BUTTON_DOWN, .button = SDL_BUTTON_LEFT,
                              .x = 100, .y = 120}};
    n2t_gui_mapped_event m = translate(e, 2, N2T_OP_POINTER_EVENT);
    CHECK(n2t_gui_canvas_event(&m, rect, 320, 300));
    CHECK(m.pointer.x == 60 && m.pointer.y == 120);
    m.pointer.x = 79;
    CHECK(!n2t_gui_canvas_event(&m, rect, 320, 300));
    m.pointer.action = N2T_POINTER_ACTION_MOVE;
    m.pointer.x = 720;
    CHECK(!n2t_gui_canvas_event(&m, rect, 320, 300));
    m.pointer.action = N2T_POINTER_ACTION_RELEASE;
    m.pointer.x = 750;
    CHECK(n2t_gui_canvas_event(&m, rect, 320, 300));
    CHECK(m.pointer.x >= 319 && m.pointer.x < 320);

    rect = n2t_gui_fit_canvas(400, 400, 800, 480);
    CHECK(rect.x == 0 && rect.y == 80 && rect.w == 400 && rect.h == 240);
    e = (SDL_Event){.wheel = {.type = SDL_EVENT_MOUSE_WHEEL, .x = 1.25f, .y = -2,
                             .mouse_x = 50, .mouse_y = 140}};
    m = translate(e, 1, N2T_OP_SCROLL_EVENT);
    CHECK(n2t_gui_canvas_event(&m, rect, 800, 480));
    CHECK(m.scroll_x == 100 && m.scroll_y == 120);
    CHECK(m.scroll.dx == 1.25f && m.scroll.dy == -2);
    m.scroll_y = 320;
    CHECK(!n2t_gui_canvas_event(&m, rect, 800, 480));

    /* A drag released in the margin reaches the last logical pixel even at 4:1. */
    rect = n2t_gui_fit_canvas(160, 96, 512, 384);
    e = (SDL_Event){.button = {.type = SDL_EVENT_MOUSE_BUTTON_UP, .button = SDL_BUTTON_LEFT,
                               .x = 75, .y = 23.25f}};
    m = translate(e, 2, N2T_OP_POINTER_EVENT);
    CHECK(n2t_gui_canvas_event(&m, rect, 512, 384) && m.outside_canvas);
    CHECK(m.pointer.x >= 511 && m.pointer.x < 512 && m.pointer.y == 186);

    e = (SDL_Event){.motion = {.type = SDL_EVENT_MOUSE_MOTION, .x = 71.5f, .y = 47.5f}};
    m = translate(e, 2, N2T_OP_POINTER_EVENT);
    CHECK(n2t_gui_canvas_event(&m, rect, 512, 384) && !m.outside_canvas);
    CHECK(m.pointer.x == 508 && m.pointer.y == 380);
}

static void submit(n2t_gui_renderer *r, uint32_t id, n2t_draw_builder *b)
{
    n2t_bytes list;
    CHECK(n2t_draw_builder_finish(b, &list) == 0);
    CHECK(n2t_gui_renderer_apply_draw_list(r, id, list.data, list.len) == 0);
    CHECK(n2t_gui_renderer_apply_draw_list(r, id, list.data, list.len - 1) < 0);
    n2t_draw_builder_reset(b);
}

static void draw_lists(n2t_gui_renderer *r)
{
    n2t_draw_builder b;
    CHECK(n2t_draw_builder_init(&b) == 0);
    CHECK(n2t_draw_builder_clear(&b, &(n2t_draw_clear){N2T_GOGH_BASE01}) == 0);
    CHECK(n2t_draw_builder_clip_push(&b, &(n2t_draw_clip_push){8, 8, 8, 8}) == 0);
    CHECK(n2t_draw_builder_fill_rect(&b, &(n2t_draw_fill_rect){0, 0, 24, 24, N2T_GOGH_BASE08}) == 0);
    CHECK(n2t_draw_builder_clip_pop(&b, &(n2t_draw_clip_pop){0}) == 0);
    CHECK(n2t_draw_builder_fill_rect(&b, &(n2t_draw_fill_rect){24, 4, 16, 16, N2T_GOGH_BASE09}) == 0);
    CHECK(n2t_draw_builder_rounded_rect(&b, &(n2t_draw_rounded_rect){
        48, 4, 20, 20, 8, N2T_GOGH_BASE0A}) == 0);
    CHECK(n2t_draw_builder_line(&b, &(n2t_draw_line){76, 8, 96, 8, 1, N2T_GOGH_BASE0B}) == 0);
    CHECK(!n2t_draw_builder_line(&b, &(n2t_draw_line){96, 16, 76, 16, 4, N2T_GOGH_BASE0B}));
    CHECK(!n2t_draw_builder_line(&b, &(n2t_draw_line){86, 24, 86, 24, 4, N2T_GOGH_BASE0B}));

    uint8_t bytes[128];
    n2t_cell cell = {.fg = N2T_GOGH_BASE07, .bg = N2T_GOGH_BASE0F,
                     .style = N2T_CELL_STYLE_BOLD | N2T_CELL_STYLE_UNDERLINE,
                     .grapheme = {"M", 1}};
    int first = n2t_encode_cell(bytes, sizeof bytes, &cell);
    CHECK(first > 0);
    cell.col = 1;
    cell.style = N2T_CELL_STYLE_ITALIC | N2T_CELL_STYLE_STRIKETHROUGH;
    cell.grapheme = (n2t_string){" ", 1};
    int second = n2t_encode_cell(bytes + first, sizeof bytes - first, &cell);
    CHECK(second > 0);
    CHECK(n2t_draw_builder_cell_grid_delta(&b, &(n2t_draw_cell_grid_delta){
        4, 32, 16, 24, {bytes, (uint32_t)(first + second)}}) == 0);
    CHECK(n2t_draw_builder_text_run(&b, &(n2t_draw_text_run){
        .x = 48, .y = 32, .size = 14, .color = N2T_GOGH_BASE07, .text = {"Hi", 2}}) == 0);
    submit(r, ROOT, &b);
    CHECK(n2t_draw_builder_clear(&b, &(n2t_draw_clear){N2T_GOGH_BASE0C}) == 0);
    submit(r, BACK, &b);
    CHECK(n2t_draw_builder_clear(&b, &(n2t_draw_clear){N2T_GOGH_BASE0D}) == 0);
    submit(r, FRONT, &b);
    n2t_draw_builder_free(&b);
}

static void upload_tiles(n2t_gui_renderer *r)
{
    const uint16_t flags[] = {0, N2T_FLAG_COMPRESSED_LZ4, N2T_FLAG_COMPRESSED_ZSTD};
    const uint16_t formats[] = {N2T_PIXEL_FORMAT_RGBA8, N2T_PIXEL_FORMAT_BGRA8, N2T_PIXEL_FORMAT_RGB8};
    for (int row = 0; row < 3; ++row) {
        for (int col = 0; col < 3; ++col) {
            uint8_t raw[4 * 20] = {0}, encoded[256];
            uint8_t rgba[] = {0x10 + row, 0x20 + col, 0x30, 0xff};
            uint8_t bgra[] = {0x30, 0x20 + col, 0x10 + row, 0xff};
            int bpp = col == 2 ? 3 : 4;
            for (int y = 0; y < 4; ++y)
                for (int x = 0; x < 4; ++x)
                    memcpy(raw + y * 20 + x * bpp, col == 1 ? bgra : rgba, bpp);
            int n = n2t_raster_compress(flags[row], encoded, sizeof encoded, raw, sizeof raw);
            CHECK(n > 0);
            n2t_raster_tile t = {.x = col * 4, .y = row * 4, .w = 4, .h = 4,
                                 .stride = 20, .format = formats[col], .pixels = {encoded, n}};
            CHECK(n2t_gui_renderer_apply_raster_tile(r, TILES, flags[row], &t) == 0);
            --t.pixels.len;
            CHECK(n2t_gui_renderer_apply_raster_tile(r, TILES, flags[row], &t) < 0);
        }
    }
    uint8_t pixel[4] = {0};
    n2t_raster_tile t = {.w = 1, .h = 1, .stride = 4, .format = N2T_PIXEL_FORMAT_RGBA8,
                         .pixels = {pixel, sizeof pixel}};
    t.x = -1;
    CHECK(n2t_gui_renderer_apply_raster_tile(r, TILES, 0, &t) == -EINVAL);
    t.x = INT32_MAX;
    CHECK(n2t_gui_renderer_apply_raster_tile(r, TILES, 0, &t) == -EINVAL);
    t.x = 0;
    t.stride = 3;
    CHECK(n2t_gui_renderer_apply_raster_tile(r, TILES, 0, &t) == -EINVAL);
    t.stride = 4;
    t.format = UINT16_MAX;
    CHECK(n2t_gui_renderer_apply_raster_tile(r, TILES, 0, &t) == -EINVAL);
    CHECK(n2t_gui_renderer_commit_frame(r, TILES) == 0);
}

static void check_closed(int fd)
{
    CHECK(fcntl(fd, F_GETFD) == -1 && errno == EBADF);
}

static n2t_bytes receive_event(n2t_client *peer, uint32_t id, uint16_t opcode)
{
    n2t_header h;
    const uint8_t *p;
    size_t len;
    int fd;
    CHECK(n2t_client_step(peer, 1000) == 1);
    CHECK(n2t_client_poll_frame(peer, &h, &p, &len, &fd) == 1);
    CHECK(h.target_id == id && h.opcode == opcode && fd == -1);
    return (n2t_bytes){p, len};
}

static void test_session_selection(app a, n2t_client *peer)
{
    a.cfg.session_name = "work";
    n2t_session_info rooms[] = {{9, {"work", 4}, 1}, {7, {"work", 4}, 2}};
    uint8_t bytes[64];
    for (int i = 0; i < 2; ++i) {
        int n = n2t_encode_session_info(bytes, sizeof bytes, &rooms[i]);
        CHECK(n > 0);
        int m = n2t_encode_session_info(bytes + n, sizeof bytes - n, &rooms[1 - i]);
        CHECK(m > 0 && !unsetenv("N2T_VIEW_SESSION_ID"));
        CHECK(select_session(&a, (n2t_bytes){bytes, n + m}) == -EINVAL);
        CHECK(!select_session(&a, (n2t_bytes){bytes, n}));
        CHECK(!n2t_client_flush(a.client, 0));
        receive_event(peer, rooms[i].session_id, N2T_OP_SESSION_ATTACH);
        CHECK(!setenv("N2T_VIEW_SESSION_ID", "7", 1));
        CHECK(!select_session(&a, (n2t_bytes){bytes, n + m}));
        CHECK(!n2t_client_flush(a.client, 0));
        receive_event(peer, 7, N2T_OP_SESSION_ATTACH);
        CHECK(!setenv("N2T_VIEW_SESSION_ID", "8", 1));
        CHECK(!select_session(&a, (n2t_bytes){bytes, n}) && !a.count);
        CHECK(!n2t_client_flush(a.client, 0) && !n2t_client_step(peer, 0));
    }
    CHECK(!unsetenv("N2T_VIEW_SESSION_ID"));
    free(a.sessions);
}

static void test_tab_switch(app a, n2t_client *peer)
{
    int pair[2];
    CHECK(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
    a.tab_fd = pair[0];
    a.cfg.session_name = "work";
    n2t_session_info rooms[] = {{9, {"work", 4}, 1}, {7, {"work", 4}, 2}};
    uint8_t bytes[64];
    CHECK(!setenv("N2T_VIEW_SESSION_ID", "9", 1));
    int n = n2t_encode_session_info(bytes, sizeof bytes, &rooms[0]);
    CHECK(n > 0);
    int m = n2t_encode_session_info(bytes + n, sizeof bytes - n, &rooms[1]);
    CHECK(m > 0 && !select_session(&a, (n2t_bytes){bytes, n + m}));
    CHECK(!n2t_client_flush(a.client, 0));
    receive_event(peer, 9, N2T_OP_SESSION_ATTACH);
    char packet[] = "switch\t7\twork\tterm\t1\tC-b\t1 work | \t2 work\t";
    uint32_t len = SDL_Swap32LE(sizeof packet - 1);
    CHECK(write(pair[1], &len, 2) == 2);
    CHECK(SDL_AppIterate(&a) == SDL_APP_CONTINUE && a.session == 9);
    CHECK(write(pair[1], (char *)&len + 2, 2) == 2);
    CHECK(write(pair[1], packet, sizeof packet - 1) == sizeof packet - 1);
    a.root = ROOT;
    SDL_Event gained = {.type = SDL_EVENT_WINDOW_FOCUS_GAINED};
    keyboard_focus = a.window;
    CHECK(SDL_AppEvent(&a, &gained) == SDL_APP_CONTINUE && !n2t_client_flush(a.client, 0));
    receive_event(peer, ROOT, N2T_OP_FOCUS_EVENT);
    receive_event(peer, ROOT, N2T_OP_CLIPBOARD_GET); /* Withdrawn without a reply. */
    a.pressed = 1;
    a.pending_move = a.clipboard.host_changed = true;
    uint64_t generation = a.clipboard.generation;
    CHECK(SDL_AppIterate(&a) == SDL_APP_CONTINUE && !a.session && !a.root && a.detached);
    CHECK(!a.pending_move && !a.pressed && !a.clipboard.host_changed &&
          a.clipboard.generation != generation && a.origin.read_only);
    receive_event(peer, 9, N2T_OP_SESSION_DETACH);
    receive_event(peer, 0, N2T_OP_SESSION_LIST);
    /* A second switch makes the first session list stale. */
    char *mode = strstr(packet, "term\t") + 5;
    *mode = '0';
    CHECK(write(pair[1], &len, sizeof len) == sizeof len);
    CHECK(write(pair[1], packet, sizeof packet - 1) == sizeof packet - 1);
    CHECK(SDL_AppIterate(&a) == SDL_APP_CONTINUE);
    receive_event(peer, 0, N2T_OP_SESSION_LIST);
    uint8_t reply[80];
    int size = n2t_encode_session_list_reply(reply, sizeof reply,
                                             &(n2t_session_list_reply){{bytes, n + m}});
    n2t_header list = {.opcode = N2T_OP_SESSION_LIST_REPLY};
    CHECK(size > 0 && !dispatch(&a, list, reply, size, NULL) && !a.session);
    CHECK(a.clipboard.outstanding == 1);
    CHECK(!n2t_client_flush(a.client, 0) && !n2t_client_step(peer, 0));
    CHECK(!dispatch(&a, list, reply, size, NULL));
    CHECK(!n2t_client_flush(a.client, 0));
    n2t_bytes payload = receive_event(peer, 7, N2T_OP_SESSION_ATTACH);
    n2t_session_attach attach;
    CHECK(n2t_decode_session_attach(&attach, payload.data, payload.len) == (int)payload.len &&
          !attach.read_only);
    a.root = TILES;
    CHECK(SDL_AppEvent(&a, &gained) == SDL_APP_CONTINUE && !n2t_client_flush(a.client, 0));
    receive_event(peer, TILES, N2T_OP_FOCUS_EVENT);
    receive_event(peer, TILES, N2T_OP_CLIPBOARD_GET);
    n2t_clipboard_data data = {{"text/plain", 10}, {(const uint8_t *)"copied", 6}};
    int data_len = n2t_encode_clipboard_data(bytes, sizeof bytes, &data);
    n2t_header clip = {.opcode = N2T_OP_CLIPBOARD_DATA, .target_id = TILES};
    CHECK(data_len > 0 && !dispatch(&a, clip, bytes, data_len, NULL));
    CHECK(!a.clipboard.outstanding && clipboard_writes == 1 && a.clipboard.pushed);
    clipboard_writes = 0;
    keyboard_focus = NULL;
    /* Replacing a presented lease requires a fresh attachment to the same room. */
    *mode = '1';
    CHECK(write(pair[1], &len, sizeof len) == sizeof len);
    CHECK(write(pair[1], packet, sizeof packet - 1) == sizeof packet - 1);
    CHECK(SDL_AppIterate(&a) == SDL_APP_CONTINUE && !a.session);
    receive_event(peer, 7, N2T_OP_SESSION_DETACH);
    receive_event(peer, 0, N2T_OP_SESSION_LIST);
    CHECK(!dispatch(&a, list, reply, size, NULL) && !n2t_client_flush(a.client, 0));
    payload = receive_event(peer, 7, N2T_OP_SESSION_ATTACH);
    CHECK(n2t_decode_session_attach(&attach, payload.data, payload.len) == (int)payload.len &&
          attach.read_only);
    len = SDL_Swap32LE(4097);
    CHECK(write(pair[1], &len, sizeof len) == sizeof len);
    CHECK(poll_tab(&a) == -EPROTO && a.session == 7);
    close(pair[0]);
    close(pair[1]);
    CHECK(!unsetenv("N2T_VIEW_SESSION_ID"));
    free(a.sessions);
}

static void test_dispatch_shm(app *a, n2t_client *peer, uint32_t id, uint32_t width, bool skip)
{
    if (!HAVE_SNAPSHOTS) return;
    n2t_shm_attach attach = {.buffer_id = 10 + id, .width = width, .height = 8,
                             .stride = width * 4, .size = width * 32, .format = N2T_PIXEL_FORMAT_RGBA8};
    n2t_shm_damage damage = {.buffer_id = attach.buffer_id, .w = width, .h = 8, .sequence = 20 + id};
    int fd = n2t_shm_snapshot_fd(attach.size);
    CHECK(fd >= 0 && !n2t_shm_publish(fd));
    CHECK(!n2t_client_send_shm_attach(peer, id, &attach, fd));
    CHECK(!close(fd));
    CHECK(!n2t_client_send_shm_damage(peer, id, &damage));
    CHECK(!n2t_client_frame_commit(peer, id, damage.sequence));
    CHECK(!n2t_client_flush(peer, 0));
    snapshot_fd = -1;
    CHECK(SDL_AppIterate(a) == SDL_APP_CONTINUE);
    CHECK(snapshot_fd >= 0 && a->shm_skip == skip);
    check_closed(snapshot_fd);
    n2t_bytes data = receive_event(peer, id, N2T_OP_SHM_RELEASE);
    n2t_shm_release release;
    CHECK(n2t_decode_shm_release(&release, data.data, data.len) == (int)data.len);
    CHECK(release.buffer_id == attach.buffer_id);
    if (a->detached) {
        /* Release borrowed storage, but the server has already removed ACK credit. */
        CHECK(!n2t_client_step(peer, 0));
        return;
    }
    data = receive_event(peer, id, N2T_OP_FRAME_ACK);
    n2t_frame_ack ack;
    CHECK(n2t_decode_frame_ack(&ack, data.data, data.len) == (int)data.len);
    CHECK(ack.sequence == damage.sequence && !n2t_client_step(peer, 0));
}

static void test_detach(app *a, n2t_client *peer)
{
    a->session = 6;
    n2t_surface_configure m = {.width = 16385, .height = 8, .scale = 1};
    CHECK(!configure(a, 10, m) && SDL_AppIterate(a) == SDL_APP_CONTINUE);
    receive_event(peer, 10, N2T_OP_FOCUS_EVENT);
    receive_event(peer, 10, N2T_OP_RESIZE_EVENT);
    uint8_t pixel[4] = {0};
    n2t_raster_tile tile = {.x = 16384, .w = 1, .h = 1, .stride = 4,
                            .format = N2T_PIXEL_FORMAT_RGBA8, .pixels = {pixel, sizeof pixel}};
    CHECK(!n2t_client_send_raster_tile(peer, 10, &tile, 0));
    CHECK(!n2t_client_frame_commit(peer, 10, 29));
    CHECK(!n2t_client_flush(peer, 0) && SDL_AppIterate(a) == SDL_APP_CONTINUE);
    receive_event(peer, 10, N2T_OP_FRAME_ACK);
    CHECK(n2t_gui_renderer_apply_raster_tile(a->renderer, 10, N2T_FLAG_COMPRESSED_ZSTD, &tile) == -EINVAL);
    tile.x = m.width;
    CHECK(n2t_gui_renderer_apply_raster_tile(a->renderer, 10, 0, &tile) == -EINVAL);
    tile.x = 0;
    tile.format = UINT16_MAX;
    CHECK(n2t_gui_renderer_apply_raster_tile(a->renderer, 10, 0, &tile) == -EINVAL);
    test_dispatch_shm(a, peer, 10, m.width, true);
    m.width = 8;
    CHECK(!configure(a, 10, m) && SDL_AppIterate(a) == SDL_APP_CONTINUE);
    SDL_PropertiesID props = SDL_GetRendererProperties(a->sdl);
    const char *key = SDL_PROP_RENDERER_MAX_TEXTURE_SIZE_NUMBER;
    Sint64 limit = SDL_GetNumberProperty(props, key, 16384);
    CHECK(SDL_SetNumberProperty(props, key, 4));
    a->stats = (viewer_stats){.enabled = true, .start = SDL_GetTicksNS()};
#ifdef __linux__
    traced_exact = 0;
#endif
    test_dispatch_shm(a, peer, 10, m.width, false);
    /* Exceed the texture limit even without a preceding SHM snapshot. */
    tile.x = m.width - 1;
    tile.format = N2T_PIXEL_FORMAT_RGBA8;
    CHECK(!n2t_client_send_raster_tile(peer, 10, &tile, 0));
    CHECK(!n2t_client_frame_commit(peer, 10, 31) && !n2t_client_flush(peer, 0));
    CHECK(SDL_AppIterate(a) == SDL_APP_CONTINUE);
    receive_event(peer, 10, N2T_OP_FRAME_ACK);
    CHECK(!a->stats.frames && !a->stats.pending);
#ifdef __linux__
    CHECK(!traced_exact);
#endif
    CHECK(SDL_SetNumberProperty(props, key, limit));
    /* No further producer events. The idle viewer retries the latest commit. */
    a->next_upload = 0;
    CHECK(!a->dirty && SDL_AppIterate(a) == SDL_APP_CONTINUE);
    CHECK(a->next_upload && !n2t_gui_renderer_retry_uploads(a->renderer));
#ifdef __linux__
    CHECK(traced_exact == 31);
    traced_exact = 0;
#endif
    CHECK(a->stats.frames == 1 && !present(a) && a->stats.frames == 1);
#ifdef __linux__
    CHECK(!traced_exact);
#endif
    a->stats = (viewer_stats){0};
    CHECK(!n2t_client_step(peer, 0));
    CHECK(!configure(a, 11, m));
    CHECK(!dispatch(a, (n2t_header){.opcode = N2T_OP_SURFACE_DESTROY, .target_id = 10},
                    NULL, 0, NULL));
    uint8_t buf[32];
    int len = n2t_encode_surface_configure(buf, sizeof buf, &m);
    CHECK(len > 0 && !dispatch(a, (n2t_header){.opcode = N2T_OP_SURFACE_CONFIGURE, .target_id = 11},
                              buf, len, NULL));
    CHECK(!a->root && !n2t_client_flush(a->client, 0));
    receive_event(peer, 6, N2T_OP_SESSION_DETACH);
    CHECK(!n2t_client_step(peer, 0));
    a->retry = 0;
}

static void expect_pixel(SDL_Surface *s, int x, int y, uint32_t expected);

static void test_probe(app *a, n2t_client *peer)
{
    a->cfg.surface_id = ROOT;
    a->origin = n2t_origin_parse("unix://", true);
    a->sessions = malloc(sizeof *a->sessions);
    CHECK(a->sessions);
    a->sessions[0].id = 7;
    a->sessions[0].clients = 3;
    a->count = 1;
    CHECK(!join_next(a));
    a->stats.enabled = true;
    CHECK(!present(a) && !strcmp(a->stats.text.peers, "Listed clients 3"));
    a->stats.enabled = false;
    n2t_surface_configure m = {.width = 8, .height = 8, .scale = 1};
    CHECK(!configure(a, TILES, m) && !a->root);
    n2t_draw_builder b;
    CHECK(!n2t_draw_builder_init(&b));
    CHECK(!n2t_draw_builder_clear(&b, &(n2t_draw_clear){N2T_GOGH_BASE08}));
    CHECK(!n2t_client_send_draw_list(peer, TILES, &b));
    CHECK(!n2t_client_frame_commit(peer, TILES, 1));
    CHECK(!n2t_client_flush(peer, 0) && SDL_AppIterate(a) == SDL_APP_CONTINUE);
    receive_event(peer, 7, N2T_OP_SESSION_ATTACH);
    receive_event(peer, ROOT, N2T_OP_SURFACE_ATTACH);
    receive_event(peer, TILES, N2T_OP_FRAME_ACK);
    CHECK(!configure(a, ROOT, m) && a->root == ROOT);
    n2t_draw_builder_reset(&b);
    CHECK(!n2t_draw_builder_blit_surface(&b, &(n2t_draw_blit_surface){.source_id = TILES, .w = 8, .h = 8}));
    submit(a->renderer, ROOT, &b);
    n2t_draw_builder_free(&b);
    CHECK(!n2t_gui_renderer_render_only(a->renderer, ROOT, 8, 4));
    SDL_Surface *pixels = SDL_RenderReadPixels(a->sdl, NULL);
    CHECK(pixels);
    expect_pixel(pixels, 1, 1, N2T_GOGH_BASE08);
    SDL_DestroySurface(pixels);
}

static void SDLCALL check_error(void *count, int category, SDL_LogPriority priority, const char *message)
{
    (void)category;
    (void)priority;
    CHECK(!strstr(message, "private") && !strchr(message, '\033'));
    if (strstr(message, "rejected") && strstr(message, "(-22)")) ++*(int *)count;
}

static void test_clipboard_wire(app *a, n2t_client *peer)
{
    SDL_LogOutputFunction previous_log_callback;
    void *userdata;
    int count = 0;
    SDL_GetLogOutputFunction(&previous_log_callback, &userdata);
    SDL_SetLogOutputFunction(check_error, &count);
    uint8_t bytes[64];
    n2t_error error = {.failed_opcode = N2T_OP_DRAW_LIST, .code = -22, .message = {"private\033", 8}};
    int size = n2t_encode_error(bytes, sizeof bytes, &error);
    for (int desktop = 0; desktop <= 1; desktop++) {
        a->desktop = desktop;
        CHECK(size > 0 && !dispatch(a, (n2t_header){.opcode = N2T_OP_ERROR}, bytes, size, NULL));
    }
    a->desktop = false;
    SDL_SetLogOutputFunction(previous_log_callback, userdata);
    CHECK(count == 2);
    keyboard_focus = a->window;
    CHECK(SDL_AppEvent(a, &(SDL_Event){.type = SDL_EVENT_WINDOW_FOCUS_GAINED}) == SDL_APP_CONTINUE);
    SDL_Event update = {.clipboard = {.type = SDL_EVENT_CLIPBOARD_UPDATE, .owner = false}};
    uint8_t buf[128];
    n2t_clipboard_set push = {{"text/plain", 10}, {(const uint8_t *)"copied", 6}};
    int len = n2t_encode_clipboard_set(buf, sizeof buf, &push);
    n2t_header h = {.opcode = N2T_OP_CLIPBOARD_SET, .target_id = ROOT};
    CHECK(len > 0 && !dispatch(a, h, buf, len, NULL) && clipboard_writes == 1);
    CHECK(a->clipboard.outstanding == 1);
    host_text = "newest";
    payload_limit = 32 + 5;
    CHECK(SDL_AppEvent(a, &update) == SDL_APP_CONTINUE && !a->clipboard.host_changed);
    payload_limit = 32 + 6;
    CHECK(SDL_AppEvent(a, &update) == SDL_APP_CONTINUE);
    payload_limit = N2T_MAX_PAYLOAD_LEN;
    h.opcode = N2T_OP_CLIPBOARD_DATA;
    CHECK(!dispatch(a, h, buf, len, NULL) && clipboard_writes == 1);
    CHECK(!a->clipboard.outstanding);
    h.opcode = N2T_OP_CLIPBOARD_SET;
    host_text = "copied";
    keyboard_focus = NULL;
    CHECK(!n2t_client_flush(a->client, 0));
    receive_event(peer, ROOT, N2T_OP_FOCUS_EVENT);
    const char expected[] = "text/plain;charset=utf-8";
    n2t_bytes data = receive_event(peer, ROOT, N2T_OP_CLIPBOARD_GET);
    n2t_clipboard_get get;
    CHECK(n2t_decode_clipboard_get(&get, data.data, data.len) == (int)data.len);
    CHECK(get.mime.len == sizeof expected - 1 && !memcmp(get.mime.data, expected, get.mime.len));
    data = receive_event(peer, ROOT, N2T_OP_CLIPBOARD_SET);
    n2t_clipboard_set set;
    CHECK(n2t_decode_clipboard_set(&set, data.data, data.len) == (int)data.len);
    CHECK(set.mime.len == sizeof expected - 1 && !memcmp(set.mime.data, expected, set.mime.len));
    CHECK(set.data.len == 6 && !memcmp(set.data.data, "newest", 6));

    CHECK(!dispatch(a, h, buf, len, NULL) && clipboard_writes == 1);
    keyboard_focus = a->window;
    buf[4] = 'X';
    CHECK(!dispatch(a, h, buf, len, NULL) && clipboard_writes == 1);
    buf[4] = 't';
    buf[len - 1] = 0xff;
    CHECK(!dispatch(a, h, buf, len, NULL) && clipboard_writes == 1);
    buf[len - 1] = 'd';
    CHECK(!dispatch(a, h, buf, len, NULL) && clipboard_writes == 2);
    CHECK(SDL_AppEvent(a, &update) == SDL_APP_CONTINUE);
    CHECK(!n2t_client_flush(a->client, 0) && !n2t_client_step(peer, 0));

    write_ok = false;
    CHECK(!dispatch(a, h, buf, len, NULL) && clipboard_writes == 3 && !a->clipboard.pushed);
    write_ok = true;

    a->desktop = true;
    SDL_Event gained = {.type = SDL_EVENT_WINDOW_FOCUS_GAINED};
    SDL_Event lost = {.type = SDL_EVENT_WINDOW_FOCUS_LOST};
    CHECK(SDL_AppEvent(a, &gained) == SDL_APP_CONTINUE);
    CHECK(!n2t_client_flush(a->client, 0));
    data = receive_event(peer, 0, N2T_OP_PING);
    n2t_header pong = {.opcode = N2T_OP_PONG};
    uint8_t previous[8];
    CHECK(data.len == sizeof previous);
    memcpy(previous, data.data, sizeof previous);
    CHECK(!dispatch(a, pong, previous, sizeof previous, NULL));
    a->revision = 1;
    a->desktop_has_layers = true;
    h.target_id = TILES;
    CHECK(!dispatch(a, h, buf, len, NULL) && clipboard_writes == 4);
    CHECK(SDL_AppEvent(a, &update) == SDL_APP_CONTINUE && !desktop_copies);
    CHECK(SDL_AppEvent(a, &update) == SDL_APP_CONTINUE && !desktop_copies);
    host_text = "host";
    a->revision = 0;
    a->desktop_has_layers = false;
    CHECK(SDL_AppEvent(a, &update) == SDL_APP_CONTINUE && !desktop_copies);
    CHECK(a->clipboard.host_changed);
    n2t_desktop_scene scene = {.revision = 6, .input_epoch = 2, .width = 8, .height = 4, .scale = 1};
    len = n2t_encode_desktop_scene(buf, sizeof buf, &scene);
    h = (n2t_header){.opcode = N2T_OP_DESKTOP_SCENE};
    payload_limit = 54 + 4;
    CHECK(len > 0 && !dispatch(a, h, buf, len, NULL));
    CHECK(!desktop_copies && a->clipboard.host_changed && !a->clipboard_bound);
    CHECK(SDL_AppEvent(a, &update) == SDL_APP_CONTINUE && !desktop_copies);
    uint8_t layer[40], node[44];
    CHECK(n2t_encode_desktop_layer(layer, sizeof layer,
          &(n2t_desktop_layer){1, ROOT, 0, 0, 8, 4, 0, 0, 8, 4}) == 40);
    CHECK(n2t_encode_desktop_node(node, sizeof node,
          &(n2t_desktop_node){ROOT, 1, 0, 0, 0, 8, 4, 8, 4, 1}) == 44);
    scene.revision = 7;
    scene.input_epoch = 3;
    scene.layers = (n2t_bytes){layer, sizeof layer};
    scene.nodes = (n2t_bytes){node, sizeof node};
    len = n2t_encode_desktop_scene(buf, sizeof buf, &scene);
    CHECK(len > 0 && !dispatch(a, h, buf, len, NULL));
#ifdef __linux__
    a->decoder_stream = ROOT;
    a->video = (n2t_h264_failed){1, 8, 4};
    CHECK(!dispatch(a, h, buf, len, NULL) && a->decoder_stream == ROOT);
    CHECK(n2t_encode_desktop_node(node, sizeof node,
          &(n2t_desktop_node){ROOT, 2, 0, 0, 0, 8, 4, 8, 4, 1}) == 44);
    len = n2t_encode_desktop_scene(buf, sizeof buf, &scene);
    CHECK(len > 0 && !dispatch(a, h, buf, len, NULL) && !a->decoder_stream);
#endif
    CHECK(desktop_copies == 1 && !a->clipboard.host_changed);
    CHECK(copy_revision == 7 && copy_epoch == 3);
    payload_limit = 54 + 3;
    CHECK(SDL_AppEvent(a, &update) == SDL_APP_CONTINUE && desktop_copies == 1);
    CHECK(!a->clipboard.host_changed);
    payload_limit = N2T_MAX_PAYLOAD_LEN;

    /* Retry unavailable text and a failed read within the same epoch. */
    has_text = false;
    CHECK(SDL_AppEvent(a, &update) == SDL_APP_CONTINUE && a->clipboard.host_changed);
    has_text = true;
    host_text = NULL;
    CHECK(!dispatch(a, h, buf, len, NULL) && a->clipboard.host_changed);
    host_text = "host";
    CHECK(!dispatch(a, h, buf, len, NULL) && !a->clipboard.host_changed);
    CHECK(desktop_copies == 2 && copy_epoch == 3);

    /* A failed focused read must not follow an application switch. */
    host_text = NULL;
    CHECK(SDL_AppEvent(a, &update) == SDL_APP_CONTINUE && a->clipboard.host_changed);
    host_text = "host";
    scene.revision = 8;
    scene.input_epoch = 4;
    len = n2t_encode_desktop_scene(buf, sizeof buf, &scene);
    CHECK(len > 0 && !dispatch(a, h, buf, len, NULL));
    CHECK(!a->clipboard.host_changed && desktop_copies == 2);

    /* A delayed tab switch arrives before the blur and refocus scenes. */
    keyboard_focus = NULL;
    CHECK(SDL_AppEvent(a, &lost) == SDL_APP_CONTINUE);
    CHECK(SDL_AppEvent(a, &lost) == SDL_APP_CONTINUE);
    CHECK(SDL_AppEvent(a, &update) == SDL_APP_CONTINUE && a->clipboard.host_changed);
    keyboard_focus = a->window;
    CHECK(SDL_AppEvent(a, &gained) == SDL_APP_CONTINUE);
    CHECK(!dispatch(a, h, buf, len, NULL) && a->clipboard.host_changed && desktop_copies == 2);
    uint8_t delayed[64];
    int push_len = n2t_encode_clipboard_set(delayed, sizeof delayed, &push);
    n2t_header incoming = {.opcode = N2T_OP_CLIPBOARD_SET, .target_id = TILES};
    CHECK(push_len > 0 && !dispatch(a, incoming, delayed, push_len, NULL));
    CHECK(clipboard_writes == 4 && a->clipboard.host_changed);
    scene.revision = 9;
    scene.input_epoch = 5;
    len = n2t_encode_desktop_scene(buf, sizeof buf, &scene);
    CHECK(len > 0 && !dispatch(a, h, buf, len, NULL));
    CHECK(a->clipboard.host_changed && desktop_copies == 2);
    scene.revision = 10;
    scene.input_epoch = 6;
    len = n2t_encode_desktop_scene(buf, sizeof buf, &scene);
    CHECK(len > 0 && !dispatch(a, h, buf, len, NULL));
    scene.revision = 11;
    len = n2t_encode_desktop_scene(buf, sizeof buf, &scene);
    CHECK(len > 0 && !dispatch(a, h, buf, len, NULL));
    CHECK(!dispatch(a, pong, previous, sizeof previous, NULL));
    CHECK(a->clipboard.host_changed && desktop_copies == 2);
    CHECK(!n2t_client_flush(a->client, 0));
    data = receive_event(peer, 0, N2T_OP_PING);
    CHECK(!dispatch(a, pong, data.data, data.len, NULL));
    CHECK(!a->clipboard.host_changed && desktop_copies == 3 && copy_revision == 11 && copy_epoch == 6);

    /* A later tab switch must not replay the host copy. */
    scene.revision = 12;
    scene.input_epoch = 7;
    len = n2t_encode_desktop_scene(buf, sizeof buf, &scene);
    CHECK(len > 0 && !dispatch(a, h, buf, len, NULL));
    CHECK(desktop_copies == 3 && !a->clipboard.host_changed);
    /* A copy from TILES follows focus to ROOT only on explicit paste. */
    CHECK(!dispatch(a, incoming, delayed, push_len, NULL) && clipboard_writes == 5);
    CHECK(a->clipboard.pushed && !strcmp(a->clipboard.pushed, host_text));
    CHECK(SDL_AppEvent(a, &update) == SDL_APP_CONTINUE && desktop_copies == 3);
    scene.revision = 13;
    scene.input_epoch = 8;
    len = n2t_encode_desktop_scene(buf, sizeof buf, &scene);
    CHECK(len > 0 && !dispatch(a, h, buf, len, NULL) && desktop_copies == 3 && !a->clipboard.pushed);
    SDL_Event paste = {.key = {.type = SDL_EVENT_KEY_DOWN, .scancode = SDL_SCANCODE_V,
                               .mod = SDL_KMOD_CTRL | SDL_KMOD_CAPS | SDL_KMOD_NUM}};
    const char *invalid[] = {NULL, "", "\xff"};
    for (size_t i = 0; i < SDL_arraysize(invalid); i++) {
        host_text = invalid[i];
        CHECK(SDL_AppEvent(a, &paste) == SDL_APP_CONTINUE && desktop_shortcuts == (int)i + 1);
    }
    host_text = "copied";
    has_text = false;
    CHECK(SDL_AppEvent(a, &paste) == SDL_APP_CONTINUE && desktop_shortcuts == 4);
    has_text = true;
    blur_on_read = true;
    CHECK(SDL_AppEvent(a, &paste) == SDL_APP_CONTINUE && desktop_copies == 3 && !desktop_pastes);
    blur_on_read = false;
    keyboard_focus = a->window;
    invalidate_read = &a->clipboard.generation;
    CHECK(SDL_AppEvent(a, &paste) == SDL_APP_CONTINUE && desktop_copies == 3 && !desktop_pastes);
    invalidate_read = NULL;
    CHECK(desktop_clears == 4 && desktop_shortcuts == 4);
    a->clipboard.pushed = SDL_strdup(host_text);
    CHECK(a->clipboard.pushed);
    payload_limit = 54 + 5;
    CHECK(SDL_AppEvent(a, &paste) == SDL_APP_CONTINUE && desktop_shortcuts == 5 && !desktop_pastes);
    payload_limit = 54 + 6;
    CHECK(SDL_AppEvent(a, &paste) == SDL_APP_CONTINUE && desktop_pastes == 1);
    CHECK(copy_revision == 13 && copy_epoch == 8 && !desktop_commits);
    paste.key.mod |= SDL_KMOD_SHIFT;
    a->desktop_focused = false;
    CHECK(SDL_AppEvent(a, &paste) == SDL_APP_CONTINUE && desktop_copies == 4 && desktop_pastes == 1);
    a->desktop_focused = true;
    payload_limit = 54 + 5;
    CHECK(SDL_AppEvent(a, &paste) == SDL_APP_CONTINUE && desktop_copies == 4 &&
          desktop_pastes == 1 && !desktop_commits);
    payload_limit = 54 + 6;
    CHECK(SDL_AppEvent(a, &paste) == SDL_APP_CONTINUE && desktop_pastes == 2 && desktop_commits == 1);
    payload_limit = N2T_MAX_PAYLOAD_LEN;
    host_text = "host";

    a->desktop = false;
    a->revision = 0;
    keyboard_focus = NULL;
    CHECK(SDL_AppEvent(a, &update) == SDL_APP_CONTINUE);
    CHECK(!n2t_client_flush(a->client, 0) && !n2t_client_step(peer, 0));
    keyboard_focus = a->window;
    CHECK(SDL_AppEvent(a, &(SDL_Event){.type = SDL_EVENT_WINDOW_FOCUS_GAINED}) == SDL_APP_CONTINUE);
    CHECK(!n2t_client_flush(a->client, 0));
    receive_event(peer, ROOT, N2T_OP_FOCUS_EVENT);
    data = receive_event(peer, ROOT, N2T_OP_CLIPBOARD_SET);
    CHECK(n2t_decode_clipboard_set(&set, data.data, data.len) == (int)data.len);
    CHECK(set.data.len == 4 && !memcmp(set.data.data, "host", 4));

    /* A cleared or non-text clipboard must not block later focus requests. */
    has_text = false;
    keyboard_focus = NULL;
    CHECK(SDL_AppEvent(a, &lost) == SDL_APP_CONTINUE);
    CHECK(SDL_AppEvent(a, &update) == SDL_APP_CONTINUE && a->clipboard.host_changed);
    keyboard_focus = a->window;
    CHECK(SDL_AppEvent(a, &gained) == SDL_APP_CONTINUE && !a->clipboard.host_changed);
    keyboard_focus = NULL;
    CHECK(SDL_AppEvent(a, &lost) == SDL_APP_CONTINUE);
    keyboard_focus = a->window;
    CHECK(SDL_AppEvent(a, &gained) == SDL_APP_CONTINUE);
    CHECK(!n2t_client_flush(a->client, 0));
    for (int i = 0; i < 4; ++i) receive_event(peer, ROOT, N2T_OP_FOCUS_EVENT);
    receive_event(peer, ROOT, N2T_OP_CLIPBOARD_GET);
    has_text = true;
    keyboard_focus = NULL;
}

static void test_restore_write(app *a, n2t_client *peer)
{
    n2t_header h = {.opcode = N2T_OP_SHARE_POLICY, .target_id = a->session};
    uint8_t buf[8];
    int len = n2t_encode_share_policy(buf, sizeof buf, &(n2t_share_policy){0});
    CHECK(len > 0 && !dispatch(a, h, buf, len, NULL) && writable(a));
    CHECK(!dispatch(a, h, buf, len, NULL));
    CHECK(!n2t_client_flush(a->client, 0));
    receive_event(peer, ROOT, N2T_OP_FOCUS_EVENT);
    n2t_bytes data = receive_event(peer, ROOT, N2T_OP_RESIZE_EVENT);
    n2t_resize_event resize;
    CHECK(n2t_decode_resize_event(&resize, data.data, data.len) == (int)data.len);
    CHECK(resize.width == 32 && resize.height == N2T_GUI_ORIGIN_HEIGHT);
    CHECK(!n2t_client_step(peer, 0));
}

static void test_titles(app *a, int pair[2])
{
    CHECK(!socketpair(AF_UNIX, SOCK_DGRAM, 0, pair));
    char value[32];
    snprintf(value, sizeof value, "%d", pair[0]);
    CHECK(!setenv("N2T_DESKTOP_TITLE_FD", value, 1));
    n2t_desktop_title_fd = desktop_fd("N2T_DESKTOP_TITLE_FD", true);
    CHECK(!unsetenv("N2T_DESKTOP_TITLE_FD"));
    CHECK(n2t_desktop_title_fd == pair[0]);
    int descriptor_flags = fcntl(pair[0], F_GETFD);
    int status_flags = fcntl(pair[0], F_GETFL);
    CHECK(descriptor_flags >= 0 && (descriptor_flags & FD_CLOEXEC));
    CHECK(status_flags >= 0 && (status_flags & O_NONBLOCK));
    CHECK(write(pair[1], "old\n", 4) == 4);
    CHECK(write(pair[1], "new\n", 4) == 4);
    CHECK(SDL_AppIterate(a) == SDL_APP_CONTINUE);
    CHECK(!strcmp(SDL_GetWindowTitle(a->window), "new"));
    CHECK(n2t_desktop_title_fd == pair[0]);
}

static void test_empty_release(app *a, n2t_client *peer)
{
    n2t_gui_mapped_event event = {.opcode = N2T_OP_POINTER_EVENT,
        .pointer = {.action = N2T_POINTER_ACTION_PRESS, .button = SDL_BUTTON_LEFT,
                    .x = 15.5f, .y = 2.5f}};
    CHECK(!send_event(a, &event) && a->pressed == SDL_BUTTON_LMASK);
    a->origin = n2t_origin_parse("ssh://dev", false);
    event.pointer.action = N2T_POINTER_ACTION_RELEASE;
    event.pointer.x = event.pointer.y = 0;
    CHECK(!send_event(a, &event) && !a->pressed && !a->hovering);
    CHECK(SDL_AppIterate(a) == SDL_APP_CONTINUE);
    receive_event(peer, ROOT, N2T_OP_POINTER_EVENT);
    n2t_bytes data = receive_event(peer, ROOT, N2T_OP_POINTER_EVENT);
    n2t_pointer_event pointer;
    CHECK(n2t_decode_pointer_event(&pointer, data.data, data.len) == (int)data.len);
    CHECK(pointer.action == N2T_POINTER_ACTION_RELEASE && pointer.button == SDL_BUTTON_LEFT);
    CHECK(pointer.x == 3 && pointer.y == 5);
    data = receive_event(peer, ROOT, N2T_OP_POINTER_EVENT);
    CHECK(n2t_decode_pointer_event(&pointer, data.data, data.len) == (int)data.len);
    CHECK(pointer.action == N2T_POINTER_ACTION_LEAVE);
}

static void test_stats(app *a, n2t_client *peer)
{
    SDL_Event key = {.key = {.type = SDL_EVENT_KEY_DOWN, .scancode = SDL_SCANCODE_F,
                             .mod = SDL_KMOD_CTRL | SDL_KMOD_SHIFT}};
    CHECK(SDL_AppEvent(a, &key) == SDL_APP_CONTINUE && a->stats.enabled);
    key.key.repeat = true;
    CHECK(SDL_AppEvent(a, &key) == SDL_APP_CONTINUE && a->stats.enabled);
    key.type = SDL_EVENT_KEY_UP;
    key.key.mod = 0;
    CHECK(SDL_AppEvent(a, &key) == SDL_APP_CONTINUE);
    CHECK(SDL_AppIterate(a) == SDL_APP_CONTINUE && !a->stats.frames);
    n2t_bytes data = receive_event(peer, 0, N2T_OP_PING);
    n2t_header pong = {.opcode = N2T_OP_PONG};
    CHECK(!dispatch(a, pong, data.data, data.len, NULL) && !a->stats.sent);

    n2t_gui_mapped_event scroll = {.opcode = N2T_OP_SCROLL_EVENT, .timestamp = 10,
                                   .scroll = {.dx = 1, .modifiers = N2T_SCROLL_FINGER}};
    submitted(a, &scroll);
    scroll.timestamp = 25;
    scroll.scroll = (n2t_scroll_event){.modifiers = N2T_SCROLL_FINGER | N2T_SCROLL_STOP_X};
    submitted(a, &scroll);
    CHECK(a->stats.input == 10);
    scroll.timestamp = 30;
    scroll.scroll = (n2t_scroll_event){.dy = 1, .modifiers = N2T_MOD_CTRL | N2T_SCROLL_PINCH_UPDATE};
    submitted(a, &scroll);
    scroll.timestamp = 40;
    scroll.scroll = (n2t_scroll_event){.modifiers = N2T_MOD_CTRL | N2T_SCROLL_PINCH_END};
    submitted(a, &scroll);
    CHECK(a->stats.input == 30);

    SDL_Event text = {.text = {.type = SDL_EVENT_TEXT_INPUT, .text = "a"}};
    text.text.timestamp = SDL_GetTicksNS();
    CHECK(SDL_AppEvent(a, &text) == SDL_APP_CONTINUE && a->stats.input == text.text.timestamp);
    CHECK(!present(a) && a->stats.input && !a->stats.response);
    CHECK(!n2t_client_frame_commit(peer, ROOT, 40));
    CHECK(!n2t_client_frame_commit(peer, ROOT, 41));
    CHECK(!n2t_client_flush(peer, 0));
    CHECK(SDL_AppIterate(a) == SDL_APP_CONTINUE && a->stats.frames == 1);
    CHECK(!a->stats.input && a->stats.response);
    receive_event(peer, ROOT, N2T_OP_TEXT_INPUT);
    receive_event(peer, ROOT, N2T_OP_FRAME_ACK);
    receive_event(peer, ROOT, N2T_OP_FRAME_ACK);
    CHECK(!present(a) && a->stats.frames == 1);
    a->stats.gap = 16500000;
    a->stats.rtt = 2500000;
    a->stats.response = 7200000;
    Uint64 received = n2t_client_received_bytes(a->client);
    CHECK(received - a->stats.received == 2 * (N2T_HEADER_SIZE + 8));
    CHECK(!update_stats(a, a->stats.start + SDL_NS_PER_SECOND, received));
    CHECK(strstr(a->stats.text.renderer, SDL_GetRendererName(a->sdl)));
    CHECK(!strcmp(a->stats.text.rx, "Rx proto   40  B/s"));
    CHECK(strstr(a->stats.text.fps, "1.0") && strstr(a->stats.text.frame, "16.5 ms") &&
          strstr(a->stats.text.ping, "2.5 ms") && !strcmp(a->stats.text.input, "In>Frm    7.2ms"));
    CHECK(!update_stats(a, a->stats.start + SDL_NS_PER_SECOND, received));
    CHECK(!strcmp(a->stats.text.input, "In>Frm     --ms"));
    CHECK(!strcmp(a->stats.text.rx, "Rx proto    0  B/s"));
    CHECK(!update_stats(a, a->stats.start + 2 * SDL_NS_PER_SECOND, received + 2500000));
    CHECK(!strcmp(a->stats.text.rx, "Rx proto 1.25 MB/s"));
    CHECK(!update_stats(a, a->stats.start + SDL_NS_PER_SECOND, received + 2501500));
    CHECK(!strcmp(a->stats.text.rx, "Rx proto 1.50 kB/s"));
    CHECK(strstr(a->stats.text.fps, "0.0") && !strstr(a->stats.text.frame, "16.5 ms"));
    CHECK(!n2t_client_flush(a->client, 0));
    receive_event(peer, 0, N2T_OP_PING);
    key.type = SDL_EVENT_KEY_DOWN;
    key.key.mod = SDL_KMOD_CTRL | SDL_KMOD_SHIFT;
    key.key.repeat = false;
    CHECK(SDL_AppEvent(a, &key) == SDL_APP_CONTINUE && !a->stats.enabled);
}

static void test_viewer_wait(app *a, n2t_client *peer)
{
    a->active_until = 0;
    delays = waits = 0;
    CHECK(SDL_AppIterate(a) == SDL_APP_CONTINUE);
    CHECK(delays == 1 && !waits);

    n2t_gui_mapped_event input = {.opcode = N2T_OP_TEXT_INPUT, .text = {{"x", 1}}};
    CHECK(!send_event(a, &input));
    reply_peer = peer;
    CHECK(SDL_AppIterate(a) == SDL_APP_CONTINUE);
    reply_peer = NULL;
    CHECK(delays == 1 && waits == 1 && !a->submitted_input);
    receive_event(peer, ROOT, N2T_OP_TEXT_INPUT);
    n2t_bytes data = receive_event(peer, ROOT, N2T_OP_FRAME_ACK);
    n2t_frame_ack ack;
    CHECK(n2t_decode_frame_ack(&ack, data.data, data.len) == (int)data.len);
    CHECK(ack.sequence == 42 && !n2t_client_step(peer, 0));

    char buf[4096] = {0};
    while (write(n2t_client_write_fd(a->client), buf, sizeof buf) > 0) {}
    CHECK(errno == EAGAIN || errno == EWOULDBLOCK);
    CHECK(!n2t_client_send_focus(a->client, ROOT, true));
    CHECK(SDL_AppIterate(a) == SDL_APP_CONTINUE);
    CHECK(delays == 1 && waits == 2 && n2t_client_want_write(a->client));
}

static void test_desktop_ready(app a)
{
    int pair[2];
    CHECK(!socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
    a.close_fd = pair[0];
    a.cfg.connect_uri = "ssh://dev";
    a.origin = n2t_origin_parse(a.cfg.connect_uri, false);
    viewer_caps = N2T_CAP_DESKTOP_OUTPUT;
    output_override = -1;
    CHECK(request_target(&a) == -EIO);
    char signal;
    CHECK(recv(pair[1], &signal, 1, MSG_DONTWAIT) < 0 && (errno == EAGAIN || errno == EWOULDBLOCK));

    output_override = 1;
    output_w = 640;
    output_h = 480;
    /* The socket pair has no handshake, so the resize request fails too. */
    CHECK(request_target(&a) == -ENOTSUP);
    CHECK(recv(pair[1], &signal, 1, MSG_DONTWAIT) < 0 && (errno == EAGAIN || errno == EWOULDBLOCK));
    output_h = N2T_GUI_ORIGIN_HEIGHT;
    CHECK(!request_target(&a));
    CHECK(recv(pair[1], &signal, 1, MSG_DONTWAIT) == 1 && signal == 'R');
    close_wait_fd = pair[0];
    request_close(pair[0]);
    CHECK(close_sends == 3 && close_waits == 2 && recv(pair[1], &signal, 1, MSG_DONTWAIT) == 1 && signal == 'C');
    close_wait_fd = -1;
    CHECK(!shutdown(pair[1], SHUT_WR));
    request_close(pair[0]);
    CHECK(recv(pair[1], &signal, 1, MSG_DONTWAIT) == 1 && signal == 'C');
    output_override = viewer_caps = 0;
    close(pair[0]);
    close(pair[1]);
}

static void test_transport_recovery(app *a)
{
    a->desktop = true;
    step_error = -EPROTO;
    CHECK(SDL_AppIterate(a) == SDL_APP_FAILURE);
    CHECK(a->client && !a->retry && !a->attempts);
    step_error = -EPIPE;
    n2t_transport *upload_peer = NULL;
    CHECK(!n2t_transport_socketpair(&a->upload.ssh, &upload_peer));
    a->upload.data = SDL_malloc(4);
    CHECK(a->upload.data);
    a->upload.size = 4;
    strcpy(a->upload.name, "1-test");
    next_upload_write = 2;
    CHECK(upload_start(&a->upload, NULL) && a->upload.header_sent == 2);
    CHECK(SDL_AppIterate(a) == SDL_APP_CONTINUE);
    CHECK(!a->client && !a->ready && a->retry && a->attempts == 1);
    CHECK(!a->upload.ssh && !a->upload.data && !a->upload.deadline);
    CHECK(!a->upload.header_len && !a->upload.header_sent && !*a->notice.text);
    poll_upload(a);
    n2t_transport_destroy(upload_peer);
    step_error = 0;

    n2t_transport *viewer, *server;
    CHECK(!n2t_transport_socketpair(&viewer, &server));
    a->client = n2t_client_from_transport(viewer);
    n2t_client *peer = n2t_client_from_transport(server);
    CHECK(a->client && peer);
    a->retry = a->attempts = 0;
    viewer_ready(a);
    CHECK(!n2t_client_frame_commit(peer, ROOT, 42));
    CHECK(!n2t_client_flush(peer, 0));
    poll_error = -EPIPE;
    CHECK(SDL_AppIterate(a) == SDL_APP_CONTINUE);
    CHECK(!a->client && !a->ready && a->retry && a->attempts == 1);
    poll_error = 0;
    n2t_client_destroy(peer);
}

static int upload_shared_surface(n2t_gui_renderer *r)
{
    n2t_shm_attach a = {.buffer_id = 17, .width = 8, .height = 8,
                        .stride = 32, .size = 8 * 32, .format = N2T_PIXEL_FORMAT_RGBA8};
    CHECK(!n2t_gui_renderer_configure(r, SHARED, 8, 8));
    const uint8_t rgba[] = {0x41, 0x72, 0xbc, 0xff};
    int source = n2t_shm_snapshot_fd(a.size);
    if (!HAVE_SNAPSHOTS) {
        CHECK(source == -ENOTSUP);
        n2t_raster_tile tile = {.x = 3, .y = 4, .w = 1, .h = 1, .stride = 4,
                                .format = a.format, .pixels = {rgba, sizeof rgba}};
        CHECK(!n2t_gui_renderer_apply_raster_tile(r, SHARED, 0, &tile));
        CHECK(!n2t_gui_renderer_commit_frame(r, SHARED));
        return -1;
    }
    CHECK(source >= 0);
    CHECK(pwrite(source, rgba, sizeof rgba, 4 * a.stride + 3 * 4) == sizeof rgba);
    CHECK(n2t_gui_renderer_apply_shm_attach(r, SHARED, &a, source) == -EPERM);
#ifdef F_ADD_SEALS
    CHECK(!fcntl(source, F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW));
    CHECK(n2t_shm_check_snapshot(source, a.size) == -EPERM);
#endif
    CHECK(!n2t_shm_publish(source));
    CHECK(n2t_shm_check_snapshot(source, a.size - 1) == -EINVAL);
    CHECK(n2t_shm_check_snapshot(source, a.size + 1) == -EINVAL);
    int fd = dup(source);
    CHECK(fd >= 0);
    CHECK(n2t_gui_renderer_apply_shm_attach(r, SHARED, &a, fd) == 0);
    CHECK(n2t_gui_renderer_apply_shm_attach(r, SHARED, &a, source) == -EEXIST);
    n2t_shm_damage d = {.buffer_id = 17, .x = 2, .y = 3, .w = 7, .h = 3, .sequence = 1};
    CHECK(n2t_gui_renderer_apply_shm_damage(r, SHARED, &d) == -EINVAL);
    d.w = 4;
    CHECK(!n2t_gui_renderer_configure(r, SHARED, 7, 8));
    CHECK(n2t_gui_renderer_apply_shm_damage(r, SHARED, &d) == -EINVAL);
    CHECK(!n2t_gui_renderer_configure(r, SHARED, 8, 7));
    CHECK(n2t_gui_renderer_apply_shm_damage(r, SHARED, &d) == -EINVAL);
    CHECK(!n2t_gui_renderer_release_shm(r, SHARED, 17));
    check_closed(fd);
    CHECK(!n2t_gui_renderer_configure(r, SHARED, 8, 8));
    fd = dup(source);
    CHECK(fd >= 0 && !n2t_gui_renderer_apply_shm_attach(r, SHARED, &a, fd));
    CHECK(n2t_gui_renderer_apply_shm_damage(r, SHARED, &d) == 0);
    CHECK(pwrite(source, "x", 1, 0) == -1 && errno == EPERM);
    CHECK(n2t_gui_renderer_release_shm(r, SHARED, 17) == 0);
    check_closed(fd);
    CHECK(n2t_gui_renderer_apply_shm_damage(r, SHARED, &d) == -ENOENT);
    CHECK(n2t_gui_renderer_commit_frame(r, SHARED) == 0);

    /* Leave a second mapping attached for surface removal. */
    fd = dup(source);
    CHECK(fd >= 0);
    CHECK(n2t_gui_renderer_apply_shm_attach(r, SHARED, &a, fd) == 0);
    CHECK(!close(source));
    return fd;
}

static void test_wayland_scroll_stops(void)
{
    uint16_t active = 0;
    CHECK(n2t_gui_wayland_scroll_flags(&active, true, true, 0, 1, 1) == N2T_SCROLL_FINGER);
    CHECK(n2t_gui_wayland_scroll_flags(&active, false, false, N2T_SCROLL_STOP_X, 0, 1) ==
          (N2T_SCROLL_FINGER | N2T_SCROLL_STOP_X));
    CHECK(n2t_gui_wayland_scroll_flags(&active, false, false, N2T_SCROLL_STOP_Y, 0, 0) ==
          (N2T_SCROLL_FINGER | N2T_SCROLL_STOP_Y));
    CHECK(!active);
    CHECK(!n2t_gui_wayland_scroll_flags(&active, false, false, N2T_SCROLL_STOP_X, 0, 1));
}

#if SDL_VERSION_ATLEAST(3, 4, 0)
static void test_scroll_wire(app a, n2t_client *peer)
{
    a.root = ROOT;
    a.revision = 1;
    a.wayland = true;
    a.geometry.width = 32;
    a.geometry.height = N2T_GUI_ORIGIN_HEIGHT;
    SDL_Event events[] = {
        {.type = SDL_EVENT_PINCH_BEGIN},
        {.pinch = {.type = SDL_EVENT_PINCH_UPDATE, .scale = 1.15f}},
        {.type = SDL_EVENT_PINCH_END},
    };
    const unsigned phases[] = {N2T_SCROLL_PINCH_BEGIN, N2T_SCROLL_PINCH_UPDATE, N2T_SCROLL_PINCH_END};
    for (int desktop = 0; desktop <= 1; ++desktop) {
        a.desktop = desktop;
        for (int capable = 0; capable <= 1; ++capable) {
            clear_hover(&a);
            viewer_caps = capable ? N2T_CAP_SCROLL_GESTURES : 0;
            for (size_t i = 0; i < SDL_arraysize(events); ++i) {
                desktop_scrolls = 0;
                CHECK(SDL_AppEvent(&a, &events[i]) == SDL_APP_CONTINUE);
                CHECK(!n2t_client_flush(a.client, 0));
                if (!capable && i != 1) {
                    CHECK(!desktop_scrolls && !n2t_client_step(peer, 0));
                    continue;
                }
                unsigned mods = N2T_MOD_CTRL | (capable ? phases[i] : 0);
                CHECK(a.hovering);
                if (desktop) {
                    CHECK(desktop_scrolls == 1 && desktop_scroll.modifiers == mods);
                    CHECK(!desktop_scroll.dx && fabs(desktop_scroll.dy - (i == 1)) < 1e-5);
                } else {
                    n2t_bytes data;
                    if (!capable || i == 0) {
                        data = receive_event(peer, ROOT, N2T_OP_POINTER_EVENT);
                        n2t_pointer_event pos;
                        CHECK(n2t_decode_pointer_event(&pos, data.data, data.len) == (int)data.len);
                        CHECK(!pos.modifiers);
                    }
                    data = receive_event(peer, ROOT, N2T_OP_SCROLL_EVENT);
                    n2t_scroll_event scroll;
                    CHECK(n2t_decode_scroll_event(&scroll, data.data, data.len) == (int)data.len);
                    CHECK(scroll.modifiers == mods && !scroll.dx && fabs(scroll.dy - (i == 1)) < 1e-5);
                }
            }
        }
    }
    /* A narrower surface puts the original pinch position in the left margin. */
    a.desktop = false;
    CHECK(SDL_AppEvent(&a, &events[0]) == SDL_APP_CONTINUE && a.pinching);
    a.geometry.width = 16;
    CHECK(SDL_AppEvent(&a, &events[2]) == SDL_APP_CONTINUE && !a.pinching);
    CHECK(!n2t_client_flush(a.client, 0));
    receive_event(peer, ROOT, N2T_OP_POINTER_EVENT);
    receive_event(peer, ROOT, N2T_OP_SCROLL_EVENT);
    n2t_bytes data = receive_event(peer, ROOT, N2T_OP_POINTER_EVENT);
    n2t_pointer_event leave;
    CHECK(n2t_decode_pointer_event(&leave, data.data, data.len) == (int)data.len);
    CHECK(leave.action == N2T_POINTER_ACTION_LEAVE && !a.hovering);

    /* Capture survives a scene refresh, but a new epoch cancels even a held pinch. */
    a.desktop = true;
    a.pressed = SDL_BUTTON_LMASK;
    a.input_epoch = 1;
    n2t_desktop_scene scene = {.revision = 2, .input_epoch = 1, .width = 32, .height = 4, .scale = 1};
    n2t_header h = {.opcode = N2T_OP_DESKTOP_SCENE};
    uint8_t buf[64];
    for (int capable = 1; capable >= 0; --capable) {
        viewer_caps = capable ? N2T_CAP_SCROLL_GESTURES : 0;
        a.wayland = capable;
        desktop_scrolls = 0;
        CHECK(SDL_AppEvent(&a, &events[0]) == SDL_APP_CONTINUE);
        int len = n2t_encode_desktop_scene(buf, sizeof buf, &scene);
        CHECK(len > 0 && !dispatch(&a, h, buf, len, NULL));
        CHECK(SDL_AppEvent(&a, &events[1]) == SDL_APP_CONTINUE);
        CHECK(desktop_scrolls == capable + 1);
        ++scene.input_epoch;
        len = n2t_encode_desktop_scene(buf, sizeof buf, &scene);
        CHECK(len > 0 && !dispatch(&a, h, buf, len, NULL));
        events[1].pinch.scale = 1.3f;
        CHECK(SDL_AppEvent(&a, &events[1]) == SDL_APP_CONTINUE);
        CHECK(SDL_AppEvent(&a, &events[2]) == SDL_APP_CONTINUE);
        CHECK(desktop_scrolls == capable + 1 && a.pressed);
        ++scene.revision;
    }
    viewer_caps = N2T_CAP_SCROLL_GESTURES;
    a.pressed = 0;

    /* Blur cancels the gesture remotely. Ignore late SDL updates and end. */
    a.desktop = true;
    a.wayland = false;
    desktop_scrolls = 0;
    CHECK(SDL_AppEvent(&a, &events[0]) == SDL_APP_CONTINUE && a.pinching);
    CHECK(SDL_AppEvent(&a, &(SDL_Event){.type = SDL_EVENT_WINDOW_FOCUS_LOST}) == SDL_APP_CONTINUE);
    CHECK(SDL_AppEvent(&a, &events[1]) == SDL_APP_CONTINUE);
    CHECK(SDL_AppEvent(&a, &events[2]) == SDL_APP_CONTINUE);
    CHECK(!a.pinching && desktop_scrolls == 1);
    viewer_caps = 0;
}
#endif

static void test_desktop_stops(app a, n2t_client *peer)
{
    SDL_Surface *target = SDL_CreateSurface(32, 32, SDL_PIXELFORMAT_RGBA32);
    CHECK(target);
    a.sdl = SDL_CreateSoftwareRenderer(target);
    CHECK(a.sdl);
    a.desktop = true;
    a.revision = a.input_epoch = 1;
    a.origin = n2t_origin_parse("ssh://dev", false);
    desktop_scrolls = 0;
    n2t_gui_mapped_event press = {.opcode = N2T_OP_POINTER_EVENT,
        .pointer = {.action = N2T_POINTER_ACTION_PRESS, .button = 1, .x = 5, .y = 9}};
    CHECK(!send_event(&a, &press) && a.pressed);
    /* Board strokes and image pans must still receive a leave while pressed. */
    desktop_leaves = 0;
    n2t_gui_mapped_event leave = {.opcode = N2T_OP_POINTER_EVENT,
        .pointer = {.action = N2T_POINTER_ACTION_LEAVE, .x = 5, .y = -1}};
    CHECK(!send_event(&a, &leave) && desktop_leaves == 1 && a.pressed && !a.hovering);
    n2t_gui_mapped_event motion = {.opcode = N2T_OP_SCROLL_EVENT, .scroll_x = 7, .scroll_y = 10,
                                   .scroll = {1, 0, N2T_SCROLL_FINGER}};
    CHECK(!send_event(&a, &motion) && desktop_scrolls == 1);
    /* Over the origin strip only the captured axis ending belongs to the leaf. */
    n2t_gui_mapped_event stop = {.opcode = N2T_OP_SCROLL_EVENT, .scroll_y = 1,
        .scroll = {0, 1, N2T_SCROLL_FINGER | N2T_SCROLL_STOP_X | N2T_MOD_SHIFT},
        .scroll_pointer_mods = N2T_MOD_SHIFT};
    CHECK(!send_event(&a, &stop) && desktop_scrolls == 2);
    CHECK(desktop_scroll.x == 7 && desktop_scroll.y == 10 - N2T_GUI_ORIGIN_HEIGHT);
    CHECK(!desktop_scroll.dx && !desktop_scroll.dy &&
          desktop_scroll.modifiers == (N2T_SCROLL_FINGER | N2T_SCROLL_STOP_X | N2T_MOD_SHIFT));
    stop.scroll_y = 1;
    CHECK(!send_event(&a, &stop) && desktop_scrolls == 2);
    press.pointer.action = N2T_POINTER_ACTION_RELEASE;
    press.pointer.y = 9;
    CHECK(!send_event(&a, &press) && !a.pressed);

    /* Keyboard refocus need not generate a mouse move before finger scrolling. */
    CHECK(SDL_AppEvent(&a, &(SDL_Event){.type = SDL_EVENT_WINDOW_FOCUS_LOST}) == SDL_APP_CONTINUE);
    keyboard_focus = a.window;
    CHECK(SDL_AppEvent(&a, &(SDL_Event){.type = SDL_EVENT_WINDOW_FOCUS_GAINED}) == SDL_APP_CONTINUE);
    CHECK(!n2t_client_flush(a.client, 0));
    n2t_bytes ping = receive_event(peer, 0, N2T_OP_PING);
    CHECK(!dispatch(&a, (n2t_header){.opcode = N2T_OP_PONG}, ping.data, ping.len, NULL));
    CHECK(a.desktop_focused && !a.hovering);
    motion.scroll_y = N2T_GUI_ORIGIN_HEIGHT;
    CHECK(!send_event(&a, &motion) && desktop_scrolls == 3 && desktop_scroll.y == 0);
    desktop_leaves = 0;
    SDL_Event move = {.motion = {.type = SDL_EVENT_MOUSE_MOTION, .x = 7,
                                 .y = N2T_GUI_ORIGIN_HEIGHT - 1}};
    CHECK(SDL_AppEvent(&a, &move) == SDL_APP_CONTINUE && !flush_pending_move(&a));
    CHECK(desktop_leaves == 1 && !a.hovering && !a.finger_axes);
    stop.scroll_y = move.motion.y;
    CHECK(!send_event(&a, &stop) && desktop_scrolls == 3);
    stop.scroll_y = N2T_GUI_ORIGIN_HEIGHT;
    CHECK(!send_event(&a, &stop) && desktop_scrolls == 4 && !a.hovering);
    keyboard_focus = NULL;
    SDL_DestroyRenderer(a.sdl);
    SDL_DestroySurface(target);
}

static void test_drag_edges(app a, n2t_client *peer)
{
    a.root = ROOT;
    a.geometry.width = 16;
    a.geometry.height = N2T_GUI_ORIGIN_HEIGHT;
    n2t_gui_mapped_event event = {.opcode = N2T_OP_POINTER_EVENT};
    const n2t_pointer_event events[] = {
        {.x = 13, .y = 2, .button = SDL_BUTTON_LEFT, .action = N2T_POINTER_ACTION_PRESS},
        {.x = 13, .y = -3, .action = N2T_POINTER_ACTION_LEAVE},
        {.x = 13, .y = 100, .button = SDL_BUTTON_LEFT, .action = N2T_POINTER_ACTION_MOVE},
        {.x = 2, .y = 2, .button = SDL_BUTTON_LEFT, .action = N2T_POINTER_ACTION_MOVE},
        {.x = 13, .y = 2, .button = SDL_BUTTON_LEFT, .action = N2T_POINTER_ACTION_RELEASE},
        {.x = 13, .y = -3, .action = N2T_POINTER_ACTION_MOVE},
    };
    for (size_t i = 0; i < SDL_arraysize(events); i++) {
        event.pointer = events[i];
        CHECK(!send_event(&a, &event));
        CHECK(!n2t_client_flush(a.client, 0));
        n2t_bytes data = receive_event(peer, ROOT, N2T_OP_POINTER_EVENT);
        n2t_pointer_event p;
        CHECK(n2t_decode_pointer_event(&p, data.data, data.len) == (int)data.len);
        if (i >= 1 && i <= 3) {
            CHECK(!a.hovering && a.pressed && p.action == N2T_POINTER_ACTION_LEAVE && !p.button);
            if (i == 3) CHECK(p.x == 0 && p.y == 2);
            else CHECK(p.x == 5 && p.y == (i == 1 ? 0 : nextafterf(a.geometry.height, 0)));
        } else if (i == 5) {
            CHECK(!a.hovering && !a.pressed && p.action == N2T_POINTER_ACTION_LEAVE);
        } else CHECK(p.action == events[i].action);
    }
}

static void test_margin_stops(app a, n2t_client *peer)
{
    a.root = ROOT;
    a.geometry.width = 32;
    a.geometry.height = N2T_GUI_ORIGIN_HEIGHT;
    n2t_gui_mapped_event motion = {.opcode = N2T_OP_SCROLL_EVENT,
                                   .scroll = {1, 1, N2T_SCROLL_FINGER}};
    CHECK(!send_event(&a, &motion));
    CHECK(!n2t_client_flush(a.client, 0));
    receive_event(peer, ROOT, N2T_OP_POINTER_EVENT);
    receive_event(peer, ROOT, N2T_OP_SCROLL_EVENT);

    /* A stop alone must not reclaim the pointer from another writer. */
    n2t_gui_mapped_event end = {.opcode = N2T_OP_SCROLL_EVENT,
        .scroll = {.modifiers = N2T_SCROLL_FINGER | N2T_SCROLL_STOP_X}};
    CHECK(!send_event(&a, &end) && !send_event(&a, &motion));
    CHECK(!n2t_client_flush(a.client, 0));
    receive_event(peer, ROOT, N2T_OP_SCROLL_EVENT);
    receive_event(peer, ROOT, N2T_OP_POINTER_EVENT);
    receive_event(peer, ROOT, N2T_OP_SCROLL_EVENT);

    /* After resize only the stops belong to the old target, even on a mixed frame. */
    a.geometry.width = 16;
    const unsigned stops[] = {N2T_SCROLL_STOP_X, N2T_SCROLL_STOP_Y};
    for (size_t i = 0; i < SDL_arraysize(stops); ++i) {
        n2t_gui_mapped_event stop = {.opcode = N2T_OP_SCROLL_EVENT,
                                     .scroll = {0, i == 0, N2T_SCROLL_FINGER | stops[i]}};
        CHECK(!send_event(&a, &stop) && a.hovering);
        CHECK(!n2t_client_flush(a.client, 0));
        n2t_bytes data = receive_event(peer, ROOT, N2T_OP_SCROLL_EVENT);
        n2t_scroll_event scroll;
        CHECK(n2t_decode_scroll_event(&scroll, data.data, data.len) == (int)data.len);
        CHECK(!scroll.dx && !scroll.dy && scroll.modifiers == (N2T_SCROLL_FINGER | stops[i]));
        CHECK(!send_event(&a, &stop));
        CHECK(!n2t_client_flush(a.client, 0) && !n2t_client_step(peer, 0));
    }

    /* A pinch supersedes both axes. A late stop must not cancel it. */
    a.geometry.width = 32;
    motion.scroll_x = motion.scroll_y = 0;
    CHECK(!send_event(&a, &motion));
    n2t_gui_mapped_event pinch = {.opcode = N2T_OP_SCROLL_EVENT,
                                  .scroll = {.modifiers = N2T_MOD_CTRL | N2T_SCROLL_PINCH_BEGIN}};
    CHECK(!send_event(&a, &pinch));
    CHECK(!n2t_client_flush(a.client, 0));
    for (int i = 0; i < 2; ++i) {
        receive_event(peer, ROOT, N2T_OP_POINTER_EVENT);
        receive_event(peer, ROOT, N2T_OP_SCROLL_EVENT);
    }
    a.geometry.width = 16;
    n2t_gui_mapped_event late = {.opcode = N2T_OP_SCROLL_EVENT,
        .scroll = {.modifiers = N2T_SCROLL_FINGER | N2T_SCROLL_STOP_X | N2T_SCROLL_STOP_Y}};
    CHECK(!send_event(&a, &late) && a.pinching && a.hovering);
    CHECK(!n2t_client_flush(a.client, 0) && !n2t_client_step(peer, 0));
}

static void upload_key(app *a, SDL_Keycode key, SDL_Scancode scan)
{
    SDL_Event e = {.key = {.type = SDL_EVENT_KEY_DOWN, .key = key, .scancode = scan}};
    CHECK(SDL_AppEvent(a, &e) == SDL_APP_CONTINUE);
    if (key == SDLK_Y || key == SDLK_N) {
        SDL_Event text = {.text = {.type = SDL_EVENT_TEXT_INPUT, .text = key == SDLK_Y ? "y" : "n"}};
        CHECK(SDL_AppEvent(a, &text) == SDL_APP_CONTINUE);
    }
    e.type = SDL_EVENT_KEY_UP;
    CHECK(SDL_AppEvent(a, &e) == SDL_APP_CONTINUE);
}

static void wait_upload(app *a)
{
    Uint64 until = SDL_GetTicks() + 3000;
    while (a->upload.data && SDL_GetTicks() < until) {
        poll_upload(a);
        SDL_Delay(1);
    }
    CHECK(!a->upload.data);
}

static void check_paste(app *a, n2t_client *peer, uint32_t usage, uint16_t mods, const char *expected)
{
    CHECK(!n2t_client_flush(a->client, 0));
    n2t_bytes data = receive_event(peer, ROOT, N2T_OP_KEY_EVENT);
    n2t_key_event key;
    CHECK(n2t_decode_key_event(&key, data.data, data.len) == (int)data.len);
    CHECK(key.hid_usage == usage && key.modifiers == mods && key.action == N2T_KEY_ACTION_PRESS);
    data = receive_event(peer, ROOT, N2T_OP_TEXT_INPUT);
    n2t_text_input text;
    CHECK(n2t_decode_text_input(&text, data.data, data.len) == (int)data.len);
    CHECK(text.text.len == strlen(expected) && !memcmp(text.text.data, expected, text.text.len));
    data = receive_event(peer, ROOT, N2T_OP_KEY_EVENT);
    CHECK(n2t_decode_key_event(&key, data.data, data.len) == (int)data.len);
    CHECK(key.hid_usage == usage && key.action == N2T_KEY_ACTION_RELEASE);
}

static void test_upload_receipt(void)
{
    gui_upload u = {.deadline = SDL_GetTicks() + 3000};
    n2t_transport *remote;
    CHECK(!n2t_transport_socketpair(&u.ssh, &remote));
    const char valid[] = "/data/local/tmp/café b'$(id)/n2t.aB01234567";
    for (size_t i = 0; i < sizeof valid - 1; ++i) {
        CHECK(n2t_transport_write(remote, valid + i, 1) == 1);
        CHECK(!upload_step(&u));
    }
    CHECK(!upload_step(&u));
    CHECK(n2t_transport_write(remote, "\n", 1) == 1);
    CHECK(upload_step(&u) == 1 && !strcmp(u.directory, valid));

    static const char *invalid[] = {
        "\n", "relative/n2t.0123456789\n", "/tmp/xn2t.0123456789\n",
        "/tmp/n2t.012345678\n", "/tmp/n2t.01234567890\n", "/tmp/n2t.abc;$(id)z\n",
        "/a\rb/n2t.0123456789\n", "/a\033b/n2t.0123456789\n", "/a\177b/n2t.0123456789\n",
        "/caf\xc3/n2t.0123456789\n",
        "/tmp/n2t.0123456789\nextra", "/a\n/n2t.0123456789\n",
    };
    for (size_t i = 0; i < SDL_arraysize(invalid); ++i) {
        u.received = 0;
        size_t len = strlen(invalid[i]);
        CHECK(n2t_transport_write(remote, invalid[i], len) == (ssize_t)len);
        CHECK(upload_step(&u) == -EPROTO);
    }
    u.received = 0;
    const char nul[] = "/a\0b/n2t.0123456789\n";
    CHECK(n2t_transport_write(remote, nul, sizeof nul - 1) == sizeof nul - 1);
    CHECK(upload_step(&u) == -EPROTO);
    u.received = 0;
    char oversized[sizeof u.directory + 1];
    memset(oversized, '/', sizeof oversized);
    const char suffix[] = "n2t.0123456789\n";
    memcpy(oversized + sizeof oversized - (sizeof suffix - 1), suffix, sizeof suffix - 1);
    CHECK(n2t_transport_write(remote, oversized, sizeof oversized) == sizeof oversized);
    CHECK(upload_step(&u) == -EPROTO);
    upload_close(&u);
    n2t_transport_destroy(remote);
}

static void test_upload_header(void)
{
    gui_upload nb = {.name = "1-a.txt", .data = (Uint8 *)"hi", .size = 2};
    n2t_transport *remote;
    CHECK(!n2t_transport_socketpair(&nb.ssh, &remote));
    next_upload_write = -EAGAIN;
    CHECK(upload_start(&nb, NULL) && nb.deadline && !nb.header_sent);
    next_upload_write = 3;
    CHECK(!upload_step(&nb) && nb.header_sent == 3 && !nb.sent);
    next_upload_write = -EAGAIN;
    CHECK(!upload_step(&nb) && nb.header_sent == 3 && !nb.sent);
    CHECK(!upload_step(&nb) && nb.header_sent == nb.header_len && !nb.sent);
    CHECK(!upload_step(&nb) && nb.sent == nb.size);
    const char expected[] = "2 1-a.txt\nhi";
    char wire[sizeof expected];
    CHECK(n2t_transport_read(remote, wire, sizeof wire) == sizeof expected - 1);
    CHECK(!memcmp(wire, expected, sizeof expected - 1));
    const char receipt[] = "/tmp/n2t.0123456789\n";
    CHECK(n2t_transport_write(remote, receipt, sizeof receipt - 1) == sizeof receipt - 1);
    CHECK(upload_step(&nb) == 1 && !strcmp(nb.directory, "/tmp/n2t.0123456789"));
    /* Once any header bytes arrive, a broken pipe must fail without replay. */
    nb.deadline = 0;
    next_upload_write = 2;
    CHECK(upload_start(&nb, NULL) && nb.header_sent == 2);
    n2t_transport_destroy(remote);
    CHECK(upload_step(&nb) == -EIO && nb.header_sent == 2 && !nb.sent);
    upload_close(&nb);
}

static void test_upload(app a, n2t_client *peer)
{
    test_upload_receipt();
    test_upload_header();
    char remote[sizeof a.upload.directory + sizeof a.upload.name], quoted[4 * sizeof remote + 2];
    CHECK(shell_quote(quoted, sizeof quoted, "a b'c$HOME`id`\nx"));
    CHECK(!strcmp(quoted, "'a b'\\''c$HOME`id`\nx'"));
    CHECK(shell_quote(quoted, 3, "") && !strcmp(quoted, "''"));
    CHECK(!shell_quote(quoted, 6, "'"));

    char dir[] = "/tmp/n2t upload'$(id)-XXXXXX", path[128], ssh[128];
    CHECK(mkdtemp(dir));
    char preferred[128], fallback[128];
    snprintf(preferred, sizeof preferred, "%s/preferred", dir);
    snprintf(fallback, sizeof fallback, "%s/tmp", dir);
    CHECK(!mkdir(preferred, 0700) && !mkdir(fallback, 0700));
    /* Only the stand-in is on PATH. Execute the exact remote command locally. */
    snprintf(ssh, sizeof ssh, "%s/ssh", dir);
    FILE *f = fopen(ssh, "w");
    CHECK(f && fputs("#!/bin/sh\n"
                     "while [ $# -gt 3 ]; do shift; done\n"
                     "[ \"$1\" = -- ] && [ \"$2\" = me@dev ] || exit 1\n"
                     "export TMPDIR=relative PREFIX=\"$PATH\"\n"
                     "if [ -d \"$PATH/preferred\" ]; then TMPDIR=\"$PATH/preferred\"; fi\n"
                     "PATH=\"$PATH:/usr/bin:/bin\" exec /bin/sh -c \"$3\"\n", f) >= 0);
    CHECK(!fclose(f) && !chmod(ssh, 0700));
    char head[128];
    snprintf(head, sizeof head, "%s/head", dir);
    f = fopen(head, "w");
    CHECK(f && fputs("#!/bin/sh\n[ \"$1\" = -c ] && [ \"$2\" = 0 ] && exit 99\nexec /usr/bin/head \"$@\"\n", f) >= 0);
    CHECK(!fclose(f) && !chmod(head, 0700));
    char *saved = strdup(getenv("PATH") ? getenv("PATH") : "");
    CHECK(saved && !setenv("PATH", dir, 1));

    snprintf(path, sizeof path, "%s/-a b'$(id)`ls`;\n.png", dir);
    int fd = open(path, O_CREAT | O_EXCL | O_RDWR, 0600);
    CHECK(fd >= 0 && !ftruncate(fd, UPLOAD_MAX + 1));
    SDL_Event drop = {.drop = {.type = SDL_EVENT_DROP_FILE, .data = path}};
    keyboard_focus = a.window;
    CHECK(SDL_AppEvent(&a, &drop) == SDL_APP_CONTINUE && !*a.notice.text);
    a.clipboard = (n2t_gui_clipboard){0};
    a.cfg.connect_uri = "ssh://me@dev/n2t bridge";
    a.origin = n2t_origin_parse(a.cfg.connect_uri, true);
    CHECK(SDL_AppEvent(&a, &drop) == SDL_APP_CONTINUE && !*a.notice.text);
    a.origin.read_only = false;
    CHECK(SDL_AppEvent(&a, &drop) == SDL_APP_CONTINUE && !a.upload.data);
    CHECK(strstr(a.notice.text, "25 MiB") && !a.upload.ssh);
    a.desktop = a.desktop_has_layers = true;
    a.desktop_focused = false;
    CHECK(!ftruncate(fd, UPLOAD_MAX));
    CHECK(SDL_AppEvent(&a, &drop) == SDL_APP_CONTINUE && a.upload.size == UPLOAD_MAX);
    CHECK(!strcmp(a.upload.name, "1--a_b___id__ls___.png"));
    CHECK(!present_size(&a, 640, 300, 0) && a.notice.shown);
    upload_key(&a, SDLK_RETURN, SDL_SCANCODE_RETURN);
    CHECK(a.upload.data && !a.upload.ssh);
    upload_key(&a, SDLK_ESCAPE, SDL_SCANCODE_ESCAPE);
    a.desktop = a.desktop_has_layers = false;
    CHECK(!a.upload.data && !a.upload.ssh);

    host_text = NULL;
    has_text = false;
    SDL_Event paste = {.key = {.type = SDL_EVENT_KEY_DOWN, .scancode = SDL_SCANCODE_V,
                               .mod = SDL_KMOD_CTRL | SDL_KMOD_SHIFT}};
    SDL_Event update = {.clipboard = {.type = SDL_EVENT_CLIPBOARD_UPDATE}};
    CHECK(SDL_AppEvent(&a, &update) == SDL_APP_CONTINUE && !a.upload.data);
    CHECK(SDL_AppEvent(&a, &paste) == SDL_APP_CONTINUE && a.upload.data);
    CHECK(strstr(a.notice.text, "clipboard.png") && strstr(a.notice.text, "8 bytes"));
    SDL_Event cancel = {.key = {.type = SDL_EVENT_KEY_DOWN, .key = SDLK_N, .scancode = SDL_SCANCODE_N}};
    SDL_Event text = {.text = {.type = SDL_EVENT_TEXT_INPUT, .text = "n"}};
    CHECK(SDL_AppEvent(&a, &cancel) == SDL_APP_CONTINUE);
    CHECK(SDL_AppEvent(&a, &text) == SDL_APP_CONTINUE);
    CHECK(!a.upload.data && !a.upload.ssh);
    CHECK(!upload_event(&a, &text));
    /* A second key can be typed before the cancel key is released. */
    SDL_Event next = {.key = {.type = SDL_EVENT_KEY_DOWN, .key = SDLK_A, .scancode = SDL_SCANCODE_A}};
    CHECK(SDL_AppEvent(&a, &next) == SDL_APP_CONTINUE);
    text.text.text = "a";
    CHECK(SDL_AppEvent(&a, &text) == SDL_APP_CONTINUE);
    next.type = cancel.type = SDL_EVENT_KEY_UP;
    CHECK(SDL_AppEvent(&a, &next) == SDL_APP_CONTINUE);
    CHECK(SDL_AppEvent(&a, &cancel) == SDL_APP_CONTINUE);
    check_paste(&a, peer, SDL_SCANCODE_A, 0, "a");
    host_text = "copied";
    has_text = true;

    static const char contents[] = "ab\0cd\n";
    CHECK(!ftruncate(fd, 0) && write(fd, contents, sizeof contents) == sizeof contents);
    CHECK(SDL_AppEvent(&a, &paste) == SDL_APP_CONTINUE);
    SDL_Event release = paste;
    release.type = SDL_EVENT_KEY_UP;
    CHECK(SDL_AppEvent(&a, &release) == SDL_APP_CONTINUE);
    check_paste(&a, peer, SDL_SCANCODE_V, N2T_MOD_CTRL | N2T_MOD_SHIFT, host_text);
    CHECK(SDL_AppEvent(&a, &drop) == SDL_APP_CONTINUE && a.upload.data);
    CHECK(strstr(a.notice.text, "SSH me@dev?") && !strstr(a.notice.text, "bridge"));
    CHECK(strstr(a.notice.text, "-a b'$(id)") && strstr(a.notice.text, "7 bytes"));
    CHECK(!ftruncate(fd, 0) && !close(fd) && !unlink(path));
    CHECK(!present_size(&a, 32, 32, 0) && !a.notice.shown);
    upload_key(&a, SDLK_RETURN, SDL_SCANCODE_RETURN);
    CHECK(a.upload.data && !a.upload.ssh);
    CHECK(!present_size(&a, 640, 300, 0) && a.notice.shown);
    upload_key(&a, SDLK_Y, SDL_SCANCODE_Y);
    CHECK(a.upload.ssh && a.upload.deadline);
    wait_upload(&a);
    CHECK(!*a.notice.text);
    struct stat st;
    CHECK(!stat(a.upload.directory, &st) && (st.st_mode & 0777) == 0700);
    CHECK(!strncmp(a.upload.directory, preferred, strlen(preferred)));
    char buf[16];
    snprintf(remote, sizeof remote, "%s/%s", a.upload.directory, a.upload.name);
    fd = open(remote, O_RDONLY);
    CHECK(fd >= 0 && read(fd, buf, sizeof buf) == sizeof contents && !close(fd));
    CHECK(!memcmp(buf, contents, sizeof contents));
    CHECK(shell_quote(quoted, sizeof quoted, remote));
    check_paste(&a, peer, SDL_SCANCODE_PASTE, 0, quoted);
    CHECK(!n2t_client_step(peer, 0));

    CHECK(SDL_AppEvent(&a, &paste) == SDL_APP_CONTINUE);
    CHECK(SDL_AppEvent(&a, &release) == SDL_APP_CONTINUE);
    check_paste(&a, peer, SDL_SCANCODE_V, N2T_MOD_CTRL | N2T_MOD_SHIFT, host_text);
    host_text = NULL;
    has_text = false;
    CHECK(SDL_AppEvent(&a, &paste) == SDL_APP_CONTINUE && a.upload.data);
    CHECK(!present_size(&a, 640, 300, 0) && a.notice.shown);
    upload_key(&a, SDLK_RETURN, SDL_SCANCODE_RETURN);
    wait_upload(&a);
    CHECK(!*a.notice.text);
    char clipboard[sizeof remote];
    snprintf(clipboard, sizeof clipboard, "%s/%s", a.upload.directory, a.upload.name);
    CHECK(shell_quote(quoted, sizeof quoted, clipboard));
    check_paste(&a, peer, SDL_SCANCODE_PASTE, 0, quoted);

    /* Later uploads share the directory but must never type into a new tab. */
    CHECK(SDL_AppEvent(&a, &paste) == SDL_APP_CONTINUE && a.upload.data);
    CHECK(!present_size(&a, 640, 300, 0) && a.notice.shown);
    upload_key(&a, SDLK_RETURN, SDL_SCANCODE_RETURN);
    CHECK(a.upload.deadline);
    invalidate_target(&a);
    wait_upload(&a);
    CHECK(strstr(a.notice.text, "target changed"));
    CHECK(!n2t_client_flush(a.client, 0) && !n2t_client_step(peer, 0));
    CHECK(!stat(remote, &st) && st.st_size == sizeof contents);
    snprintf(remote, sizeof remote, "%s/%s", a.upload.directory, a.upload.name);
    CHECK(!stat(remote, &st) && st.st_size == 8);
    host_text = "copied";
    has_text = true;
    upload_close(&a.upload);
    CHECK(stat(a.upload.directory, &st) && errno == ENOENT);

    /* The helper can exit before the idle poll or race the first write. */
    for (int i = 0; i < 2; ++i) {
        gui_upload probe = {.name = "respawn"};
        n2t_transport *other;
        CHECK(!n2t_transport_socketpair(&probe.ssh, &other));
        if (i) next_upload_write = -EPIPE;
        else n2t_transport_destroy(other);
        CHECK(upload_start(&probe, "me@dev"));
        if (i) n2t_transport_destroy(other);
        int rc;
        while (!(rc = upload_step(&probe))) SDL_Delay(1);
        CHECK(rc == 1 && !strncmp(probe.directory, preferred, strlen(preferred)));
        probe.deadline = 0;
        upload_close(&probe);
        CHECK(stat(probe.directory, &st) && errno == ENOENT);
    }
    CHECK(!rmdir(preferred));
    for (int i = 0; i < 2; ++i) {
        gui_upload probe = {.name = "probe"};
        CHECK(upload_start(&probe, "me@dev"));
        int rc;
        while (!(rc = upload_step(&probe))) SDL_Delay(1);
        CHECK(rc == 1);
        const char *parent = i ? "/tmp" : fallback;
        CHECK(!strncmp(probe.directory, parent, strlen(parent)));
        CHECK(!strncmp(probe.directory + strlen(parent), "/n2t.", 5));
        probe.deadline = 0;
        upload_close(&probe);
        if (!i) CHECK(!rmdir(fallback));
    }
    CHECK(!setenv("PATH", saved, 1));
    free(saved);
    CHECK(!unlink(ssh) && !unlink(head) && !rmdir(dir));
    keyboard_focus = NULL;
}

static void test_callbacks(void)
{
    n2t_transport *viewer, *server;
    CHECK(!n2t_transport_socketpair(&viewer, &server));
    n2t_client *peer = n2t_client_from_transport(server);
    app *a = calloc(1, sizeof *a);
    CHECK(a);
    a->client = n2t_client_from_transport(viewer);
    a->ready = true;
    a->close_fd = -1;
    a->cfg.title = strdup("n2t");
    a->origin = n2t_origin_parse("unix://", false);
    CHECK(a->cfg.title);
    CHECK(peer && a->client);
    SDL_Surface *target = SDL_CreateSurface(32, N2T_GUI_ORIGIN_HEIGHT, SDL_PIXELFORMAT_RGBA32);
    CHECK(target);
    a->sdl = SDL_CreateSoftwareRenderer(target);
    a->renderer = n2t_gui_renderer_create(a->sdl, NULL, 16, NULL);
    CHECK(a->renderer);
    a->window = SDL_CreateWindow("n2t", 32, 32, SDL_WINDOW_HIDDEN);
    CHECK(a->window);
    test_desktop_ready(*a);
    test_session_selection(*a, peer);
    test_tab_switch(*a, peer);
#if SDL_VERSION_ATLEAST(3, 4, 0)
    test_scroll_wire(*a, peer);
#endif
    test_desktop_stops(*a, peer);
    test_drag_edges(*a, peer);
    test_margin_stops(*a, peer);
    /* A focus removal can leave just the tab strip at epoch 3. */
    a->desktop = a->desktop_has_layers = true;
    a->show_by = SDL_GetTicks() + 1000;
    a->input_epoch = 3;
    CHECK(SDL_AppIterate(a) == SDL_APP_CONTINUE && a->show_by);
    /* A replacement target cannot extend the original deadline. */
    a->input_epoch = 4;
    a->show_by = 1;
    CHECK(SDL_AppIterate(a) == SDL_APP_CONTINUE && !a->show_by);
    CHECK(!(SDL_GetWindowFlags(a->window) & SDL_WINDOW_HIDDEN));
    CHECK(SDL_HideWindow(a->window));
    a->desktop = a->desktop_has_layers = false;
    a->input_epoch = a->show_by = 0;
    test_detach(a, peer);
    test_dispatch_shm(a, peer, TILES, 8, true);
    test_probe(a, peer);
    test_dispatch_shm(a, peer, ROOT, 8, false);
    test_restore_write(a, peer);
    keyboard_focus = a->window;
    viewer_caps = N2T_CAP_KEYMAP;
    CHECK(SDL_AppEvent(a, &(SDL_Event){.type = SDL_EVENT_KEYMAP_CHANGED}) == SDL_APP_CONTINUE);
    CHECK(!n2t_client_flush(a->client, 0));
    n2t_bytes data = receive_event(peer, ROOT, N2T_OP_KEYMAP);
    n2t_keymap map;
    CHECK(n2t_decode_keymap(&map, data.data, data.len) == (int)data.len && n2t_valid_keymap(map.levels));
    CHECK(n2t_layout_get(map.levels.data) == SDL_GetKeyFromScancode(SDL_SCANCODE_A, 0, false));
    viewer_caps = 0;
    keyboard_focus = NULL;
    test_upload(*a, peer);
    test_clipboard_wire(a, peer);
    /* Closing the writer early makes recv report ECONNRESET on macOS. */
    int title_pair[2];
    test_titles(a, title_pair);
    a->origin = n2t_origin_parse("unix://", false);
    test_stats(a, peer);
    test_empty_release(a, peer);
    test_viewer_wait(a, peer);

    int fd = upload_shared_surface(a->renderer);
    a->pending_move = true;
    CHECK(!leave(a) && !a->pending_move && !a->root);
    if (fd >= 0) check_closed(fd);
    test_transport_recovery(a);
    SDL_AppQuit(a, SDL_APP_SUCCESS);
    CHECK(n2t_desktop_title_fd == -1);
    check_closed(title_pair[0]);
    CHECK(!close(title_pair[1]));
    n2t_client_destroy(peer);
    SDL_DestroySurface(target);
}

static uint32_t pixel(SDL_Surface *s, int x, int y)
{
    Uint8 r, g, b, a;
    CHECK(SDL_ReadSurfacePixel(s, x, y, &r, &g, &b, &a));
    return ((uint32_t)r << 24) | ((uint32_t)g << 16) | ((uint32_t)b << 8) | a;
}

static void expect_pixel(SDL_Surface *s, int x, int y, uint32_t expected)
{
    uint32_t actual = pixel(s, x, y);
    if (actual != expected) {
        fprintf(stderr, "pixel (%d,%d) expected %08x, got %08x\n", x, y, expected, actual);
        exit(EXIT_FAILURE);
    }
}

static SDL_Surface *snapshot(n2t_gui_renderer *r, SDL_Renderer *out)
{
    CHECK(n2t_gui_renderer_render_only(r, ROOT, WIDTH, HEIGHT) == 0);
    SDL_Surface *s = SDL_RenderReadPixels(out, NULL);
    CHECK(s);
    return s;
}

static void reset_event(n2t_gui_renderer *r, SDL_EventType type)
{
    app a = {.renderer = r};
    CHECK(SDL_AppEvent(&a, &(SDL_Event){.type = type}) == SDL_APP_CONTINUE && a.dirty);
}

static void check_picture_path(n2t_gui_renderer *r, const char *path)
{
    n2t_gui_stats stats = {.fps = "FPS"};
    n2t_origin origin = {0};
    CHECK(!n2t_gui_renderer_viewer(r, ROOT, 0, WIDTH, HEIGHT, NULL, &origin, &stats, NULL));
    CHECK(!strcmp(stats.path, path) && !*stats.decoder);
}

static void test_partial_shm_damage(n2t_gui_renderer *r, SDL_Renderer *out)
{
    uint8_t rgba[WIDTH * HEIGHT * 4];
    _Static_assert(sizeof rgba % 4096 == 0, "SHM must end on a page boundary");
    memset(rgba, 0xff, sizeof rgba);
    n2t_raster_tile tile = {.w = WIDTH, .h = HEIGHT, .stride = WIDTH * 4,
                            .format = N2T_PIXEL_FORMAT_RGBA8, .pixels = {rgba, sizeof rgba}};
    CHECK(!n2t_gui_renderer_configure(r, ROOT, WIDTH, HEIGHT));
    CHECK(!n2t_gui_renderer_apply_raster_tile(r, ROOT, 0, &tile));

    n2t_shm_attach a = {.buffer_id = 1, .width = WIDTH, .height = HEIGHT,
                        .stride = WIDTH * 4, .size = sizeof rgba, .format = N2T_PIXEL_FORMAT_RGBA8};
    int fd = n2t_shm_snapshot_fd(a.size);
    CHECK(fd >= 0);
    for (size_t i = 0; i < sizeof rgba; i += 4)
        rgba[i] = 0;
    CHECK(pwrite(fd, rgba, sizeof rgba, 0) == sizeof rgba);
    CHECK(!n2t_shm_publish(fd));
    CHECK(!n2t_gui_renderer_apply_shm_attach(r, ROOT, &a, fd));
    n2t_shm_damage d = {.buffer_id = 1, .x = 62, .w = WIDTH - 62, .h = HEIGHT, .sequence = 1};
    CHECK(!n2t_gui_renderer_apply_shm_damage(r, ROOT, &d));
    CHECK(!n2t_gui_renderer_commit_frame(r, ROOT));
    reset_event(r, SDL_EVENT_RENDER_DEVICE_RESET);
    SDL_Surface *s = snapshot(r, out);
    for (int y = 0; y < HEIGHT; ++y)
        for (int x = 0; x < WIDTH; ++x)
            expect_pixel(s, x, y, x < d.x ? 0xffffffff : 0x00ffffff);
    SDL_DestroySurface(s);
    check_picture_path(r, "SHM + tiles");
    ++d.sequence;
    CHECK(!n2t_gui_renderer_apply_shm_damage(r, ROOT, &d));
    CHECK(!n2t_gui_renderer_release_shm(r, ROOT, a.buffer_id));
    check_picture_path(r, "SHM + tiles");
    CHECK(!n2t_gui_renderer_commit_frame(r, ROOT));
    check_picture_path(r, "Local SHM");
    CHECK(!n2t_gui_renderer_apply_raster_tile(r, ROOT, 0, &tile));
    check_picture_path(r, "Local SHM");
    CHECK(!n2t_gui_renderer_commit_frame(r, ROOT));
    check_picture_path(r, "Raster tiles");
    CHECK(!n2t_gui_renderer_remove_surface(r, ROOT));
}

static void test_raster_limits(n2t_gui_renderer *r, SDL_Renderer *out)
{
    app a = {.renderer = r};
    n2t_header h = {.opcode = N2T_OP_RASTER_TILE, .target_id = ROOT};
    uint8_t raw[4 * 20], encoded[128], payload[192];
    memset(raw, 0xff, sizeof raw);
    n2t_raster_tile tile = {.w = 4, .h = 4, .stride = 20, .format = N2T_PIXEL_FORMAT_RGBA8,
                            .pixels = {raw, sizeof raw}};
    CHECK(!n2t_gui_renderer_configure(r, ROOT, 8, 4));
    int len = n2t_encode_raster_tile(payload, sizeof payload, &tile);
    CHECK(len > 0);
    viewer_caps = N2T_CAP_RASTER_TILE;
    payload_limit = len - 1;
    CHECK(dispatch(&a, h, payload, len, NULL) == -EMSGSIZE);
    payload_limit = len;
    CHECK(!dispatch(&a, h, payload, len, NULL));

    const uint16_t flags[] = {N2T_FLAG_COMPRESSED_LZ4, N2T_FLAG_COMPRESSED_ZSTD};
    const uint64_t caps[] = {N2T_CAP_LZ4, N2T_CAP_ZSTD};
    for (int i = 0; i < 2; ++i) {
        for (size_t j = 0; j < sizeof raw; j += 4) raw[j + i] = 0;
        int n = n2t_raster_compress(flags[i], encoded, sizeof encoded, raw, sizeof raw);
        CHECK(n > 0);
        tile.pixels = (n2t_bytes){encoded, n};
        tile.x = 4;
        len = n2t_encode_raster_tile(payload, sizeof payload, &tile);
        CHECK(len > 0 && (size_t)len < sizeof raw);
        h.flags = flags[i];
        viewer_caps = caps[i];
        CHECK(dispatch(&a, h, payload, len, NULL) == -EPROTO);
        viewer_caps = N2T_CAP_RASTER_TILE | caps[1 - i];
        CHECK(dispatch(&a, h, payload, len, NULL) == -EPROTO);
        viewer_caps = N2T_CAP_RASTER_TILE | caps[i];
        payload_limit = sizeof raw - 1;
        CHECK(dispatch(&a, h, payload, len, NULL) == -EMSGSIZE);
        payload_limit = sizeof raw;
        tile.x = 0;
        len = n2t_encode_raster_tile(payload, sizeof payload, &tile);
        CHECK(len > 0 && !dispatch(&a, h, payload, len, NULL));
        CHECK(!n2t_gui_renderer_commit_frame(r, ROOT));
        SDL_Surface *s = snapshot(r, out);
        expect_pixel(s, 3, 3, i ? 0x0000ffff : 0x00ffffff);
        expect_pixel(s, 4, 3, N2T_GOGH_BASE00);
        SDL_DestroySurface(s);
    }
    viewer_caps |= N2T_CAP_LZ4;
    h.flags = flags[0] | flags[1];
    CHECK(dispatch(&a, h, payload, len, NULL) == -EPROTO);
    viewer_caps = 0;
    payload_limit = N2T_MAX_PAYLOAD_LEN;
    CHECK(!n2t_gui_renderer_commit_frame(r, ROOT));
    SDL_Surface *s = snapshot(r, out);
    expect_pixel(s, 3, 3, 0x0000ffff);
    expect_pixel(s, 4, 3, N2T_GOGH_BASE00);
    SDL_DestroySurface(s);
    CHECK(!n2t_gui_renderer_remove_surface(r, ROOT));
}

static void test_zstd_replay(n2t_gui_renderer *r, SDL_Renderer *out)
{
    uint8_t base[12 * 4 * 3], patch[4 * 4 * 4], compressed[128], payload[192];
    memset(base, 0xff, sizeof base);
    n2t_raster_tile tile = {.w = 12, .h = 4, .stride = 36, .format = N2T_PIXEL_FORMAT_RGB8,
                            .pixels = {base, sizeof base}};
    CHECK(n2t_gui_renderer_configure(r, ROOT, 12, 4) == 0);
    CHECK(n2t_gui_renderer_apply_raster_tile(r, ROOT, 0, &tile) == 0);
    CHECK(n2t_gui_renderer_commit_frame(r, ROOT) == 0);

    for (size_t i = 0; i < sizeof patch; i += 4)
        memcpy(patch + i, (uint8_t[]){0x12, 0x34, 0x56, 0xff}, 4);
    const uint16_t flags = N2T_FLAG_COMPRESSED_ZSTD;
    int n = n2t_raster_compress(flags, compressed, sizeof compressed, patch, sizeof patch);
    CHECK(n > 0 && (size_t)n < sizeof patch);
    tile.w = 4;
    tile.format = N2T_PIXEL_FORMAT_RGBA8;
    tile.stride = 16;
    tile.pixels.data = compressed;
    tile.pixels.len = n;
    int len = n2t_encode_raster_tile(payload, sizeof payload, &tile);
    CHECK(len > 0 && n2t_decode_raster_tile(&tile, payload, len) == len);
    CHECK(n2t_gui_renderer_apply_raster_tile(r, ROOT, flags, &tile) == 0);

    /* A rejected middle tile must leave the retained pixels intact. */
    tile.x = 4;
    tile.stride = 20;
    CHECK(n2t_gui_renderer_apply_raster_tile(r, ROOT, flags, &tile) == -EINVAL);
    tile.stride = 16;
    --tile.pixels.len;
    CHECK(n2t_gui_renderer_apply_raster_tile(r, ROOT, flags, &tile) < 0);
    ++tile.pixels.len;
    tile.x = 8;
    CHECK(n2t_gui_renderer_apply_raster_tile(r, ROOT, flags, &tile) == 0);
    SDL_Surface *s = snapshot(r, out);
    expect_pixel(s, 0, 0, 0xffffffff);
    expect_pixel(s, 11, 3, 0xffffffff);
    SDL_DestroySurface(s);

    CHECK(n2t_gui_renderer_commit_frame(r, ROOT) == 0);
    s = snapshot(r, out);
    expect_pixel(s, 0, 0, 0x123456ff);
    expect_pixel(s, 4, 0, 0xffffffff);
    expect_pixel(s, 11, 3, 0x123456ff);
    SDL_DestroySurface(s);
    CHECK(n2t_gui_renderer_remove_surface(r, ROOT) == 0);
}

#ifdef N2T_GUI_GPU_LINK
static int gpu_copies;

static bool software_copy(SDL_Renderer *out, SDL_Texture *dst, const n2t_gpu_frame *f,
                          int fd, unsigned long long *finish_ns)
{
    (void)out;
    (void)finish_ns;
    CHECK(fd >= 0);
    ++gpu_copies;
    uint8_t rgba[] = {0xaa, 0xbb, 0xcc, 0xff};
    bool fail = f->sequence == 2 && !f->x;
    if (f->sequence == 2) rgba[0] = 0xee;
    CHECK(SDL_UpdateTexture(dst, &(SDL_Rect){f->x, f->y, 1, 1}, rgba, 4));
    return !fail; /* Simulate a late error after writing the texture. */
}

static void test_gpu_recovery(n2t_gui_renderer *r, SDL_Renderer *out)
{
    uint8_t rgba[] = {0x10, 0x20, 0x30, 0xff, 0x40, 0x50, 0x60, 0xff};
    n2t_raster_tile tile = {.w = 2, .h = 1, .stride = 8, .format = N2T_PIXEL_FORMAT_RGBA8,
                            .pixels = {rgba, sizeof rgba}};
    CHECK(!n2t_gui_renderer_configure(r, ROOT, 2, 1));
    CHECK(!n2t_gui_renderer_apply_raster_tile(r, ROOT, 0, &tile));
    CHECK(!n2t_gui_renderer_commit_frame(r, ROOT));
    n2t_gui_renderer_gpu_base(r, ROOT, 1);

    int pair[2], fd = n2t_shm_snapshot_fd(4);
    CHECK(fd >= 0 && !socketpair(AF_UNIX, SOCK_SEQPACKET, 0, pair));
    CHECK(n2t_gui_renderer_gpu_link(r, ROOT, pair[0]));
    n2t_gpu_frame f = {.sequence = 1, .base_sequence = 2, .width = 1, .height = 1,
                       .format = DRM_FORMAT_ABGR8888, .stride = 4};
    CHECK(!n2t_gpu_send(pair[1], &f, fd));
    CHECK(!n2t_gui_renderer_gpu_poll_with_copy(r, software_copy));
    CHECK(!gpu_copies && !n2t_gpu_released(pair[1], 1));
    check_picture_path(r, "Raster tiles");
    CHECK(!n2t_gui_renderer_commit_frame(r, ROOT));
    n2t_gui_renderer_gpu_base(r, ROOT, 2);
    CHECK(n2t_gui_renderer_gpu_poll_with_copy(r, software_copy));
    CHECK(gpu_copies == 1 && n2t_gpu_released(pair[1], 1) == 1);
    reset_event(r, SDL_EVENT_RENDER_TARGETS_RESET);
    check_picture_path(r, "GPU link");
    SDL_Surface *s = snapshot(r, out);
    expect_pixel(s, 0, 0, 0xaabbccff);
    expect_pixel(s, 1, 0, 0x405060ff);
    SDL_DestroySurface(s);

    SDL_PropertiesID props = SDL_GetRendererProperties(out);
    const char *key = SDL_PROP_RENDERER_MAX_TEXTURE_SIZE_NUMBER;
    Sint64 limit = SDL_GetNumberProperty(props, key, 16384);
    CHECK(SDL_SetNumberProperty(props, key, 1));
    f.sequence = 2;
    CHECK(!n2t_gpu_send(pair[1], &f, fd));
    CHECK(!n2t_gui_renderer_gpu_poll_with_copy(r, software_copy));
    CHECK(gpu_copies == 2 && n2t_gpu_released(pair[1], 2) == -EPIPE);
    check_closed(pair[0]);
    close(pair[1]);
    s = snapshot(r, out);
    expect_pixel(s, 0, 0, 0xaabbccff);
    expect_pixel(s, 1, 0, 0x405060ff);
    CHECK(SDL_SetNumberProperty(props, key, limit));
    SDL_DestroySurface(s);

    /* A replacement link covers a different rectangle on both alternating textures. */
    CHECK(!socketpair(AF_UNIX, SOCK_SEQPACKET, 0, pair));
    CHECK(n2t_gui_renderer_gpu_link(r, ROOT, pair[0]));
    f.x = f.sequence = 1;
    CHECK(!n2t_gpu_send(pair[1], &f, fd));
    CHECK(n2t_gui_renderer_gpu_poll_with_copy(r, software_copy));
    CHECK(n2t_gpu_released(pair[1], 1) == 1);
    /* Fail the release after a successful copy without hanging up the sender. */
    f.sequence = 2;
    CHECK(!n2t_gpu_send(pair[1], &f, fd));
    CHECK(!shutdown(pair[1], SHUT_RD));
    CHECK(n2t_gui_renderer_gpu_poll_with_copy(r, software_copy));
    CHECK(gpu_copies == 4);
    f.sequence = 1;
    check_closed(pair[0]);
    close(pair[1]);
    s = snapshot(r, out);
    expect_pixel(s, 0, 0, 0x102030ff);
    expect_pixel(s, 1, 0, 0xeebbccff);
    SDL_DestroySurface(s);

    CHECK(!socketpair(AF_UNIX, SOCK_SEQPACKET, 0, pair));
    CHECK(n2t_gui_renderer_gpu_link(r, ROOT, pair[0]));
    f.base_sequence = 1;
    CHECK(!n2t_gpu_send(pair[1], &f, fd));
    CHECK(!n2t_gui_renderer_gpu_poll_with_copy(r, software_copy));
    CHECK(gpu_copies == 4 && n2t_gpu_released(pair[1], 1) == -EPIPE);
    close(pair[1]);

    /* The real importer must reject a software texture and leave replay usable. */
    CHECK(!socketpair(AF_UNIX, SOCK_SEQPACKET, 0, pair));
    CHECK(n2t_gui_renderer_gpu_link(r, ROOT, pair[0]));
    f.base_sequence = 2;
    CHECK(!n2t_gpu_send(pair[1], &f, fd));
    CHECK(!n2t_gui_renderer_gpu_poll(r));
    CHECK(n2t_gpu_released(pair[1], 1) == -EPIPE);
    close(pair[1]);
    CHECK(SDL_SetNumberProperty(props, key, 1));
    tile.x = tile.w = 1;
    tile.stride = tile.pixels.len = 4;
    rgba[0] = 0x70;
    CHECK(!n2t_gui_renderer_apply_raster_tile(r, ROOT, 0, &tile));
    CHECK(!n2t_gui_renderer_commit_frame(r, ROOT));
    n2t_gui_renderer_gpu_base(r, ROOT, 3);
    CHECK(SDL_SetNumberProperty(props, key, limit));
    CHECK(!socketpair(AF_UNIX, SOCK_SEQPACKET, 0, pair));
    CHECK(!n2t_gui_renderer_gpu_link(r, ROOT, pair[0]));
    check_picture_path(r, "GPU link");
    close(pair[0]);
    close(pair[1]);
    s = snapshot(r, out);
    expect_pixel(s, 1, 0, 0xeebbccff);
    SDL_DestroySurface(s);
    CHECK(n2t_gui_renderer_retry_uploads(r));
    check_picture_path(r, "Raster tiles");

    /* A device reset closes the active link and restores its committed CPU base. */
    n2t_gui_renderer_gpu_base(r, ROOT, 3);
    CHECK(!socketpair(AF_UNIX, SOCK_SEQPACKET, 0, pair));
    CHECK(n2t_gui_renderer_gpu_link(r, ROOT, pair[0]));
    f.base_sequence = 3;
    CHECK(!n2t_gpu_send(pair[1], &f, fd));
    close(fd);
    CHECK(n2t_gui_renderer_gpu_poll_with_copy(r, software_copy));
    CHECK(n2t_gpu_released(pair[1], 1) == 1);
    reset_event(r, SDL_EVENT_RENDER_DEVICE_RESET);
    check_closed(pair[0]);
    close(pair[1]);
    check_picture_path(r, "Raster tiles");
    s = snapshot(r, out);
    expect_pixel(s, 0, 0, 0x102030ff);
    expect_pixel(s, 1, 0, 0x702030ff);
    SDL_DestroySurface(s);
    CHECK(!n2t_gui_renderer_remove_surface(r, ROOT));
}
#endif

static void expect_waiting(n2t_gui_renderer *r, SDL_Renderer *out, const n2t_origin *origin,
                           SDL_Surface *waiting)
{
    CHECK(!n2t_gui_renderer_viewer(r, ROOT, 0, WIDTH, HEIGHT, NULL, origin, NULL, NULL));
    SDL_Surface *s = SDL_RenderReadPixels(out, NULL);
    CHECK(s);
    for (int y = 0; y < HEIGHT; ++y)
        for (int x = 0; x < WIDTH; ++x)
            expect_pixel(s, x, y, pixel(waiting, x, y));
    SDL_DestroySurface(s);
}

static void test_empty_draw_list(n2t_gui_renderer *r, SDL_Renderer *out)
{
    CHECK(!n2t_gui_renderer_configure(r, ROOT, WIDTH, HEIGHT));
    n2t_draw_builder b;
    CHECK(!n2t_draw_builder_init(&b));
    CHECK(!n2t_draw_builder_clear(&b, &(n2t_draw_clear){N2T_GOGH_BASE09}));
    submit(r, ROOT, &b);
    submit(r, ROOT, &b); /* An explicit empty list clears the previous drawing. */
    n2t_draw_builder_free(&b);
    CHECK(!n2t_gui_renderer_viewer(r, ROOT, 0, WIDTH, HEIGHT, NULL, &(n2t_origin){0}, NULL, NULL));
    SDL_Surface *s = SDL_RenderReadPixels(out, NULL);
    CHECK(s);
    for (int y = 0; y < HEIGHT; ++y)
        for (int x = 0; x < WIDTH; ++x)
            expect_pixel(s, x, y, N2T_GOGH_BASE00);
    SDL_DestroySurface(s);
    CHECK(!n2t_gui_renderer_remove_surface(r, ROOT));
}

static void test_first_upload(n2t_gui_renderer *r, SDL_Renderer *out)
{
    n2t_origin origin = n2t_origin_parse("unix:///test", false);
    CHECK(!n2t_gui_renderer_viewer(r, ROOT, 0, WIDTH, HEIGHT, "Waiting for a frame...", &origin, NULL, NULL));
    SDL_Surface *waiting = SDL_RenderReadPixels(out, NULL);
    CHECK(waiting);
    CHECK(!n2t_gui_renderer_configure(r, ROOT, WIDTH, HEIGHT));
    n2t_cursor_presence cursor = {.client_id = 1, .visible = 1, .x = 30, .y = 30,
                                  .color = N2T_GOGH_BASE09};
    CHECK(!n2t_gui_renderer_apply_cursor_presence(r, ROOT, &cursor));
    expect_waiting(r, out, &origin, waiting);

    uint8_t rgba[] = {0x10, 0x20, 0x30, 0xff};
    n2t_raster_tile tile = {.x = 2, .w = 1, .h = 1, .stride = 4, .format = N2T_PIXEL_FORMAT_RGBA8,
                            .pixels = {rgba, sizeof rgba}};
    CHECK(!n2t_gui_renderer_apply_raster_tile(r, ROOT, 0, &tile));
    SDL_PropertiesID props = SDL_GetRendererProperties(out);
    const char *key = SDL_PROP_RENDERER_MAX_TEXTURE_SIZE_NUMBER;
    Sint64 limit = SDL_GetNumberProperty(props, key, 16384);
    CHECK(SDL_SetNumberProperty(props, key, 2));
    CHECK(!n2t_gui_renderer_commit_frame(r, ROOT));
    CHECK(SDL_SetNumberProperty(props, key, limit));
    expect_waiting(r, out, &origin, waiting);
    SDL_DestroySurface(waiting);

    CHECK(n2t_gui_renderer_retry_uploads(r));
    CHECK(!n2t_gui_renderer_viewer(r, ROOT, 0, WIDTH, HEIGHT, NULL, &origin, NULL, NULL));
    SDL_Surface *s = SDL_RenderReadPixels(out, NULL);
    CHECK(s);
    expect_pixel(s, 2, 0, 0x102030ff);
    SDL_DestroySurface(s);
    CHECK(!n2t_gui_renderer_remove_surface(r, ROOT));
}

static void test_retained_raster(n2t_gui_renderer *r, SDL_Renderer *out)
{
    uint8_t rgba[] = {0x10, 0x20, 0x30, 0xff};
    n2t_raster_tile tile = {.w = 1, .h = 1, .stride = 4, .format = N2T_PIXEL_FORMAT_RGBA8,
                            .pixels = {rgba, sizeof rgba}};
    CHECK(n2t_gui_renderer_configure(r, ROOT, 4, 4) == 0);
    tile.x = 4;
    CHECK(n2t_gui_renderer_apply_raster_tile(r, ROOT, 0, &tile) == -EINVAL);
    tile.x = 0;
    tile.y = 4;
    CHECK(n2t_gui_renderer_apply_raster_tile(r, ROOT, 0, &tile) == -EINVAL);
    tile.y = 0;
    CHECK(n2t_gui_renderer_apply_raster_tile(r, ROOT, 0, &tile) == 0);
    CHECK(n2t_gui_renderer_commit_frame(r, ROOT) == 0);
    rgba[0] = 0x40;
    tile.x = 2;
    CHECK(n2t_gui_renderer_apply_raster_tile(r, ROOT, 0, &tile) == 0);
    CHECK(n2t_gui_renderer_commit_frame(r, BACK) == 0);
    n2t_draw_builder b;
    n2t_bytes list;
    CHECK(!n2t_draw_builder_init(&b));
    CHECK(!n2t_draw_builder_fill_rect(&b, &(n2t_draw_fill_rect){1, 0, 1, 1, N2T_GOGH_BASE09}));
    CHECK(!n2t_draw_builder_finish(&b, &list));
    CHECK(!n2t_gui_renderer_stage_draw_list(r, ROOT, list.data, list.len));
    SDL_PropertiesID props = SDL_GetRendererProperties(out);
    const char *key = SDL_PROP_RENDERER_MAX_TEXTURE_SIZE_NUMBER;
    Sint64 limit = SDL_GetNumberProperty(props, key, 16384);
    CHECK(SDL_SetNumberProperty(props, key, 2));
    CHECK(n2t_gui_renderer_commit_frame(r, ROOT) == 0);
    CHECK(!n2t_gui_renderer_retry_uploads(r));
    CHECK(SDL_SetNumberProperty(props, key, limit));
    SDL_Surface *s = snapshot(r, out);
    expect_pixel(s, 0, 0, 0x102030ff);
    expect_pixel(s, 1, 0, N2T_GOGH_BASE00);
    expect_pixel(s, 2, 0, N2T_GOGH_BASE00);
    SDL_DestroySurface(s);

    /* Retry the paused frame while newer pixels and an empty list are staged. */
    tile.x = 0;
    CHECK(!n2t_gui_renderer_apply_raster_tile(r, ROOT, 0, &tile));
    n2t_draw_builder empty;
    n2t_bytes clear;
    CHECK(!n2t_draw_builder_init(&empty));
    CHECK(!n2t_draw_builder_finish(&empty, &clear));
    CHECK(!n2t_gui_renderer_stage_draw_list(r, ROOT, clear.data, clear.len));
    n2t_draw_builder_free(&empty);
    CHECK(SDL_SetNumberProperty(props, key, 2));
    reset_event(r, SDL_EVENT_RENDER_DEVICE_RESET);
    CHECK(n2t_gui_renderer_upload_pending(r, ROOT));
    CHECK(SDL_SetNumberProperty(props, key, limit));
    CHECK(n2t_gui_renderer_retry_uploads(r));
    CHECK(!n2t_gui_renderer_retry_uploads(r));
    s = snapshot(r, out);
    expect_pixel(s, 0, 0, 0x102030ff);
    expect_pixel(s, 1, 0, N2T_GOGH_BASE09);
    expect_pixel(s, 2, 0, 0x402030ff);
    SDL_DestroySurface(s);
    CHECK(n2t_gui_renderer_commit_frame(r, ROOT) == 0);
    CHECK(SDL_SetNumberProperty(props, key, 2));
    reset_event(r, SDL_EVENT_RENDER_DEVICE_RESET);
    CHECK(n2t_gui_renderer_upload_pending(r, ROOT));
    CHECK(SDL_SetNumberProperty(props, key, limit));
    CHECK(n2t_gui_renderer_retry_uploads(r));
    s = snapshot(r, out);
    expect_pixel(s, 0, 0, 0x402030ff);
    expect_pixel(s, 1, 0, N2T_GOGH_BASE00);
    expect_pixel(s, 2, 0, 0x402030ff);
    SDL_DestroySurface(s);

    tile.x = 3;
    CHECK(n2t_gui_renderer_apply_raster_tile(r, ROOT, 0, &tile) == 0);
    CHECK(SDL_SetNumberProperty(props, key, 2));
    CHECK(!n2t_gui_renderer_commit_frame(r, ROOT));
    CHECK(SDL_SetNumberProperty(props, key, limit));
    CHECK(n2t_gui_renderer_configure(r, ROOT, 6, 4) == 0);
    CHECK(!n2t_gui_renderer_retry_uploads(r));
    tile.x = 0;
    CHECK(n2t_gui_renderer_apply_raster_tile(r, ROOT, 0, &tile) == 0);
    CHECK(n2t_gui_renderer_commit_frame(r, ROOT) == 0);
    s = snapshot(r, out);
    expect_pixel(s, 0, 0, 0x402030ff);
    expect_pixel(s, 2, 0, N2T_GOGH_BASE00);
    expect_pixel(s, 3, 0, N2T_GOGH_BASE00);
    SDL_DestroySurface(s);

    CHECK(n2t_gui_renderer_configure(r, ROOT, 8, 4) == 0);
    CHECK(!n2t_gui_renderer_stage_draw_list(r, ROOT, list.data, list.len));
    n2t_draw_builder_free(&b);
    s = snapshot(r, out);
    expect_pixel(s, 0, 0, 0x402030ff);
    SDL_DestroySurface(s);
    CHECK(!n2t_gui_renderer_commit_frame(r, ROOT));
    s = snapshot(r, out);
    expect_pixel(s, 0, 0, N2T_GOGH_BASE00);
    expect_pixel(s, 1, 0, N2T_GOGH_BASE09);
    SDL_DestroySurface(s);
    CHECK(n2t_gui_renderer_remove_surface(r, ROOT) == 0);
}

static void test_video_reset(n2t_gui_renderer *r, SDL_Renderer *out)
{
    uint8_t rgba[] = {0x10, 0x20, 0x30, 0xff, 0x40, 0x50, 0x60, 0xff};
    CHECK(!n2t_gui_renderer_configure(r, ROOT, 2, 1));
    CHECK(!n2t_gui_renderer_commit_video(r, ROOT, rgba, "software"));
    n2t_raster_tile tile = {.w = 2, .h = 1, .stride = 8, .format = N2T_PIXEL_FORMAT_RGBA8,
                            .pixels = {rgba, sizeof rgba}};
    rgba[0] = 0xaa;
    CHECK(!n2t_gui_renderer_apply_raster_tile(r, ROOT, 0, &tile));
    reset_event(r, SDL_EVENT_RENDER_TARGETS_RESET);
    SDL_Surface *s = snapshot(r, out);
    expect_pixel(s, 0, 0, 0x102030ff);
    SDL_DestroySurface(s);

    /* A lost video texture cannot be replaced with uncommitted repair pixels. */
    reset_event(r, SDL_EVENT_RENDER_DEVICE_RESET);
    CHECK(!n2t_gui_renderer_retry_uploads(r));
    s = snapshot(r, out);
    expect_pixel(s, 0, 0, N2T_GOGH_BASE00);
    SDL_DestroySurface(s);
    CHECK(!n2t_gui_renderer_commit_frame(r, ROOT));
    check_picture_path(r, "Raster tiles");
    s = snapshot(r, out);
    expect_pixel(s, 0, 0, 0xaa2030ff);
    expect_pixel(s, 1, 0, 0x405060ff);
    SDL_DestroySurface(s);

    /* A partial tile overwrites the CPU base in place. Wait for its commit. */
    rgba[0] = 0xbb;
    tile.w = 1;
    tile.stride = tile.pixels.len = 4;
    CHECK(!n2t_gui_renderer_apply_raster_tile(r, ROOT, 0, &tile));
    reset_event(r, SDL_EVENT_RENDER_DEVICE_RESET);
    CHECK(!n2t_gui_renderer_retry_uploads(r));
    s = snapshot(r, out);
    expect_pixel(s, 0, 0, N2T_GOGH_BASE00);
    SDL_DestroySurface(s);
    CHECK(!n2t_gui_renderer_commit_frame(r, ROOT));
    s = snapshot(r, out);
    expect_pixel(s, 0, 0, 0xbb2030ff);
    expect_pixel(s, 1, 0, 0x405060ff);
    SDL_DestroySurface(s);
    CHECK(!n2t_gui_renderer_remove_surface(r, ROOT));
}

static void test_retained_draw_lists(n2t_gui_renderer *r, SDL_Renderer *out)
{
    n2t_draw_builder b;
    n2t_bytes list;
    CHECK(n2t_draw_builder_init(&b) == 0);
    n2t_draw_line stroke = {-FLT_MAX, FLT_MAX, FLT_MAX, FLT_MAX, FLT_MAX, N2T_GOGH_BASE01};
    CHECK(!n2t_draw_builder_line(&b, &stroke));
    submit(r, ROOT, &b);
    CHECK(n2t_gui_renderer_render_only(r, ROOT, WIDTH, HEIGHT) == -EIO);
    stroke.x1 = stroke.x2;
    CHECK(!n2t_draw_builder_line(&b, &stroke));
    submit(r, ROOT, &b);
    CHECK(n2t_gui_renderer_render_only(r, ROOT, WIDTH, HEIGHT) == -EIO);
    CHECK(n2t_draw_builder_clear(&b, &(n2t_draw_clear){N2T_GOGH_BASE01}) == 0);
    submit(r, ROOT, &b);

    CHECK(n2t_draw_builder_clear(&b, &(n2t_draw_clear){N2T_GOGH_BASE08}) == 0);
    CHECK(n2t_draw_builder_finish(&b, &list) == 0);
    CHECK(n2t_gui_renderer_stage_draw_list(r, ROOT, list.data, list.len) == 0);
    n2t_draw_builder_reset(&b);
    CHECK(n2t_draw_builder_fill_rect(&b, &(n2t_draw_fill_rect){0, 0, 8, 8, N2T_GOGH_BASE09}) == 0);
    CHECK(!n2t_draw_builder_fill_rect(&b, &(n2t_draw_fill_rect){0, 0, 8, 8, 0xffffff00}));
    CHECK(n2t_draw_builder_finish(&b, &list) == 0);
    CHECK(n2t_gui_renderer_stage_draw_list(r, ROOT, list.data, list.len) == 0);
    CHECK(n2t_gui_renderer_stage_draw_list(r, ROOT, list.data, list.len - 1) < 0);

    CHECK(n2t_gui_renderer_commit_frame(r, BACK) == 0);
    SDL_Surface *s = snapshot(r, out);
    expect_pixel(s, 1, 1, N2T_GOGH_BASE01);
    expect_pixel(s, 10, 10, N2T_GOGH_BASE01);
    SDL_DestroySurface(s);

    CHECK(n2t_gui_renderer_commit_frame(r, ROOT) == 0);
    CHECK(n2t_gui_renderer_commit_frame(r, ROOT) == 0);
    s = snapshot(r, out);
    expect_pixel(s, 1, 1, N2T_GOGH_BASE09);
    expect_pixel(s, 10, 10, N2T_GOGH_BASE08);
    SDL_DestroySurface(s);

    n2t_draw_builder_reset(&b);
    CHECK(n2t_draw_builder_finish(&b, &list) == 0);
    CHECK(n2t_gui_renderer_stage_draw_list(r, ROOT, list.data, list.len) == 0);
    CHECK(n2t_gui_renderer_commit_frame(r, ROOT) == 0);
    s = snapshot(r, out);
    expect_pixel(s, 1, 1, N2T_GOGH_BASE00);
    SDL_DestroySurface(s);
    n2t_draw_builder_free(&b);
}

static void test_blank_runs(n2t_gui_renderer *r, SDL_Renderer *out)
{
    const uint32_t bg = N2T_GOGH_BASE08, selection = N2T_GOGH_BASE0C;
    const n2t_cell cells[] = {
        {.col = 0, .bg = bg}, {.col = 1, .bg = bg, .grapheme = {" ", 1}},
        {.col = 2, .bg = selection}, {.col = 3, .bg = selection},
        {.col = 4, .bg = selection, .fg = bg, .style = N2T_CELL_STYLE_UNDERLINE},
        {.col = 5, .bg = selection, .fg = bg, .style = N2T_CELL_STYLE_STRIKETHROUGH},
        {.col = 6, .bg = bg}, {.col = 7, .bg = bg},
        {.col = 6, .bg = bg, .fg = selection, .grapheme = {"M", 1}},
        {.col = 6, .bg = 0x11223380}, {.col = 6, .bg = 0x11223380},
        {.row = 1, .col = 0, .bg = bg}, {.row = 1, .col = 1, .bg = bg},
        {.row = 1, .col = 3, .bg = bg}, {.row = 1, .col = 4, .bg = bg},
    };
    n2t_draw_builder b;
    CHECK(!n2t_draw_builder_init(&b));
    SDL_Surface *images[2];
    /* Separate grid commands force the reference to paint one cell at a time. */
    for (int split = 0; split < 2; ++split) {
        CHECK(!n2t_draw_builder_clip_push(&b, &(n2t_draw_clip_push){3, 2, 74, 34}));
        uint8_t bytes[512];
        unsigned len = 0;
        for (size_t i = 0; i < SDL_arraysize(cells); ++i) {
            int n = n2t_encode_cell(bytes + len, sizeof bytes - len, &cells[i]);
            CHECK(n > 0);
            len += n;
            if (split || i + 1 == SDL_arraysize(cells)) {
                CHECK(!n2t_draw_builder_cell_grid_delta(&b, &(n2t_draw_cell_grid_delta){
                    0, 0, 10, 20, {bytes, len}}));
                len = 0;
            }
        }
        CHECK(!n2t_draw_builder_clip_pop(&b, &(n2t_draw_clip_pop){0}));
        CHECK(!n2t_grid_fill(&b, 10, 20, 30, 20, 0xabcdef55));
        submit(r, ROOT, &b);
        images[split] = snapshot(r, out);
    }
    for (int y = 0; y < HEIGHT; ++y)
        for (int x = 0; x < WIDTH; ++x)
            expect_pixel(images[0], x, y, pixel(images[1], x, y));
    expect_pixel(images[0], 2, 2, N2T_GOGH_BASE00);
    expect_pixel(images[0], 3, 2, bg);
    expect_pixel(images[0], 30, 2, selection);
    expect_pixel(images[0], 45, 18, bg);
    expect_pixel(images[0], 55, 10, bg);
    expect_pixel(images[0], 76, 2, bg);
    expect_pixel(images[0], 77, 2, N2T_GOGH_BASE00);
    SDL_DestroySurface(images[0]);
    SDL_DestroySurface(images[1]);
    n2t_draw_builder_free(&b);
}

static SDL_Surface *font_sample(n2t_gui_renderer *r, SDL_Renderer *out, bool styled)
{
    const uint16_t styles[] = {0, N2T_CELL_STYLE_BOLD, N2T_CELL_STYLE_ITALIC,
                               N2T_CELL_STYLE_BOLD | N2T_CELL_STYLE_ITALIC};
    uint8_t bytes[256];
    int len = 0;
    for (int col = 0; col < 4; ++col) {
        n2t_cell cell = {.col = col, .fg = N2T_GOGH_BASE07, .bg = N2T_GOGH_BASE00,
                         .style = styled ? styles[col] : 0, .grapheme = {"M", 1}};
        int n = n2t_encode_cell(bytes + len, sizeof bytes - len, &cell);
        CHECK(n > 0);
        len += n;
    }
    n2t_draw_builder b;
    CHECK(n2t_draw_builder_init(&b) == 0);
    CHECK(n2t_draw_builder_cell_grid_delta(&b, &(n2t_draw_cell_grid_delta){
        0, 0, 15, 37, {bytes, (uint32_t)len}}) == 0);
    CHECK(!n2t_draw_builder_text_run(&b, &(n2t_draw_text_run){
        .y = 40, .size = 23, .color = N2T_GOGH_BASE07, .text = {"MMMM", 4}}));
    submit(r, ROOT, &b);
    n2t_draw_builder_free(&b);
    CHECK(n2t_gui_renderer_commit_frame(r, ROOT) == 0);
    return snapshot(r, out);
}

static bool same_cell(SDL_Surface *a, int col, SDL_Surface *b, int other)
{
    for (int y = 0; y < 37; ++y)
        for (int x = 0; x < 15; ++x)
            if (pixel(a, x + 15 * col, y) != pixel(b, x + 15 * other, y)) return false;
    return true;
}

static void test_font_faces(SDL_Renderer *out, const char *const paths[4])
{
    CHECK(!setenv("N2T_TERM_CELL_W", "15", 1));
    CHECK(!setenv("N2T_TERM_CELL_H", "37", 1));
    n2t_theme theme = n2t_theme_env();
    n2t_gui_renderer *r = n2t_gui_renderer_create(out, paths[0], 29, &theme);
    CHECK(r);
    SDL_Surface *clean = font_sample(r, out, false);
    SDL_Surface *mixed = font_sample(r, out, true);
    for (int y = 40; y < HEIGHT; ++y)
        for (int x = 0; x < WIDTH; ++x)
            expect_pixel(mixed, x, y, pixel(clean, x, y));
    SDL_DestroySurface(clean);
    for (int i = 1; i < 4; ++i) {
        for (int j = 0; j < i; ++j) CHECK(!same_cell(mixed, i, mixed, j));
        if (!paths[i]) continue;
        CHECK(!n2t_gui_renderer_reload_look(r, paths[i], 29, &theme));
        SDL_Surface *reference = font_sample(r, out, false);
        CHECK(same_cell(mixed, i, reference, i));
        SDL_DestroySurface(reference);
    }
    CHECK(!n2t_gui_renderer_reload_look(r, paths[0], 24, &theme));
    CHECK(!n2t_gui_renderer_reload_look(r, paths[0], 29, &theme));
    SDL_Surface *again = font_sample(r, out, true);
    for (int i = 0; i < 4; ++i) CHECK(same_cell(mixed, i, again, i));
    SDL_DestroySurface(again);
    SDL_DestroySurface(mixed);
    n2t_gui_renderer_destroy(r);
    unsetenv("N2T_TERM_CELL_W");
    unsetenv("N2T_TERM_CELL_H");
}

static void test_terminal_styles(SDL_Renderer *out)
{
    const char *families[][4] = {
        {"/usr/share/fonts/TTF/IosevkaNerdFontMono-Regular.ttf",
         "/usr/share/fonts/TTF/IosevkaNerdFontMono-Bold.ttf",
         "/usr/share/fonts/TTF/IosevkaNerdFontMono-Italic.ttf",
         "/usr/share/fonts/TTF/IosevkaNerdFontMono-BoldItalic.ttf"},
        {"thirdparty/ghostty/src/font/res/JetBrainsMonoNerdFont-Regular.ttf",
         "thirdparty/ghostty/src/font/res/JetBrainsMonoNerdFont-Bold.ttf",
         "thirdparty/ghostty/src/font/res/JetBrainsMonoNerdFont-Italic.ttf",
         "thirdparty/ghostty/src/font/res/JetBrainsMonoNerdFont-BoldItalic.ttf"},
        {"thirdparty/ghostty/src/font/res/GeistMono-Regular.ttf"},
    };
    for (size_t i = 0; i < SDL_arraysize(families); ++i) {
        int j = 0;
        while (j < 4 && (!families[i][j] || !access(families[i][j], R_OK))) ++j;
        if (j == 4) test_font_faces(out, families[i]);
    }
#ifdef N2T_HAVE_FONTCONFIG
    if (!access("/usr/share/fonts/TTF/Iosevka-Regular.ttc", R_OK) &&
        !access("/usr/share/fonts/TTF/Iosevka-Bold.ttc", R_OK)) {
        const char *collection[] = {"Iosevka Term:style=Regular", "Iosevka Term:style=Bold",
                                    "Iosevka Term:style=Italic", "Iosevka Term:style=Bold Italic"};
        test_font_faces(out, collection);
    }
#endif
}

static void test_cell_edges(SDL_Renderer *out)
{
    const char *path = "/usr/share/fonts/TTF/IosevkaNerdFontMono-Regular.ttf";
    n2t_gui_renderer *r = n2t_gui_renderer_create(out, path, 29, NULL);
    CHECK(r);
    const char *rows[] = {"██▀▌▗──│", "██▄▐▚──│"};
    uint8_t bytes[512];
    int len = 0;
    for (int row = 0; row < 2; row++) {
        for (int col = 0; col < 8; col++) {
            n2t_cell cell = {.row = row, .col = col, .fg = N2T_GOGH_BASE07, .bg = N2T_GOGH_BASE00,
                             .grapheme = {rows[row] + 3 * col, 3}};
            int n = n2t_encode_cell(bytes + len, sizeof bytes - len, &cell);
            CHECK(n > 0);
            len += n;
        }
    }
    n2t_draw_builder b;
    CHECK(!n2t_draw_builder_init(&b));
    CHECK(!n2t_draw_builder_cell_grid_delta(&b, &(n2t_draw_cell_grid_delta){
        0, 0, 15, 37, {bytes, (uint32_t)len}}));
    submit(r, ROOT, &b);
    n2t_draw_builder_free(&b);
    CHECK(!n2t_gui_renderer_commit_frame(r, ROOT));
    SDL_Surface *s = snapshot(r, out);
    for (int y = 0; y < 74; ++y) {
        bool top = y % 37 < 18;
        for (int x = 0; x < 30; ++x)
            expect_pixel(s, x, y, N2T_GOGH_BASE07);
        for (int x = 0; x < 15; ++x) {
            bool left = x < 7;
            bool quadrant = y < 37 ? !top && !left : top == left;
            expect_pixel(s, 30 + x, y, top == (y < 37) ? N2T_GOGH_BASE07 : N2T_GOGH_BASE00);
            expect_pixel(s, 45 + x, y, left == (y < 37) ? N2T_GOGH_BASE07 : N2T_GOGH_BASE00);
            expect_pixel(s, 60 + x, y, quadrant ? N2T_GOGH_BASE07 : N2T_GOGH_BASE00);
        }
    }
    if (!access(path, R_OK)) {
        for (int x = 75; x < 105; ++x) expect_pixel(s, x, 18, N2T_GOGH_BASE07);
        for (int y = 0; y < 74; ++y) expect_pixel(s, 112, y, N2T_GOGH_BASE07);
    }
    SDL_DestroySurface(s);
    n2t_gui_renderer_destroy(r);
}

static void test_font_replacement(SDL_Renderer *out)
{
    const char *mono = "/usr/share/fonts/TTF/IBMPlexMono-Regular.ttf";
    const char *sans = "/usr/share/fonts/TTF/IBMPlexSans-Regular.ttf";
    if (access(mono, R_OK) || access(sans, R_OK)) return;
    char path[] = "/tmp/n2t-font-XXXXXX";
    int fd = mkstemp(path);
    CHECK(fd >= 0 && !close(fd) && SDL_CopyFile(mono, path));
    n2t_gui_renderer *r = n2t_gui_renderer_create(out, path, 29, NULL);
    CHECK(r);
    int w, h, expected_w, expected_h;
    n2t_gui_renderer_cell_size(r, &w, &h);
    CHECK(n2t_gui_measure_font(sans, 29, &expected_w, &expected_h));
    CHECK(w != expected_w || h != expected_h);
    char replacement[] = "/tmp/n2t-font-XXXXXX";
    fd = mkstemp(replacement);
    CHECK(fd >= 0 && !close(fd) && SDL_CopyFile(sans, replacement));
    CHECK(!rename(replacement, path));
    n2t_theme theme = n2t_theme_gogh();
    CHECK(!n2t_gui_renderer_reload_look(r, path, 29, &theme));
    n2t_gui_renderer_cell_size(r, &w, &h);
    CHECK(w == expected_w && h == expected_h);
    n2t_gui_renderer_destroy(r);
    CHECK(!unlink(path));
}

#ifdef N2T_HAVE_FONTCONFIG
static void test_collection_face(void)
{
    const char *spec = "Iosevka Term:style=Extended";
    FcPattern *pattern = FcNameParse((const FcChar8 *)spec);
    CHECK(pattern && FcConfigSubstitute(NULL, pattern, FcMatchPattern));
    FcDefaultSubstitute(pattern);
    FcResult result;
    FcPattern *match = FcFontMatch(NULL, pattern, &result);
    FcPatternDestroy(pattern);
    if (!match) return;
    FcChar8 *file;
    int index;
    if (FcPatternGetString(match, FC_FILE, 0, &file) == FcResultMatch &&
        SDL_strcasestr((const char *)file, ".ttc") &&
        FcPatternGetInteger(match, FC_INDEX, 0, &index) == FcResultMatch && index > 0) {
        SDL_PropertiesID props = SDL_CreateProperties();
        CHECK(props && SDL_SetStringProperty(props, TTF_PROP_FONT_CREATE_FILENAME_STRING, (const char *)file));
        CHECK(SDL_SetNumberProperty(props, TTF_PROP_FONT_CREATE_FACE_NUMBER, index));
        CHECK(SDL_SetFloatProperty(props, TTF_PROP_FONT_CREATE_SIZE_FLOAT, 29));
        TTF_Font *reference = TTF_OpenFontWithProperties(props);
        SDL_DestroyProperties(props);
        int w, h, expected_w, expected_h;
        CHECK(reference && TTF_GetStringSize(reference, "M", 1, &expected_w, &expected_h));
        TTF_CloseFont(reference);
        CHECK(n2t_gui_measure_font(spec, 29, &w, &h));
        CHECK(w == expected_w && h == expected_h);
    }
    FcPatternDestroy(match);
}
#endif

static void test_shared_grid(SDL_Renderer *out)
{
    CHECK(!setenv("N2T_TERM_CELL_W", "15", 1));
    CHECK(!setenv("N2T_TERM_CELL_H", "30", 1));
    CHECK(!setenv("N2T_TERM_FONT_SIZE", "21", 1));
    const char *path = NULL;
    float size = 16;
    CHECK(n2t_gui_terminal_font(&path, &size) && size == 21);
    n2t_gui_renderer *r = n2t_gui_renderer_create(out, path, size, NULL);
    CHECK(r);
    int cw, ch;
    n2t_gui_renderer_cell_size(r, &cw, &ch);
    CHECK(cw == 15 && ch == 30);
    n2t_theme t = n2t_theme_gogh();
    n2t_draw_builder b;
    CHECK(!n2t_draw_builder_init(&b));
    CHECK(!n2t_grid_fill(&b, 0, 0, WIDTH, HEIGHT, t.status_bg));
    uint8_t bytes[64];
    n2t_cell cell = {.fg = t.status_fg, .bg = t.base[15], .grapheme = {"M", 1}};
    int len = n2t_encode_cell(bytes, sizeof bytes, &cell);
    CHECK(len > 0);
    CHECK(!n2t_draw_builder_cell_grid_delta(&b, &(n2t_draw_cell_grid_delta){
        0, 0, cw, ch, {bytes, (uint32_t)len}}));
    CHECK(!n2t_grid_fill(&b, cw, ch, cw, ch, t.base[15]));
    CHECK(!n2t_grid_text(&b, 0, ch, " M", t.status_fg));
    submit(r, ROOT, &b);
    n2t_draw_builder_free(&b);
    CHECK(!n2t_gui_renderer_commit_frame(r, ROOT));
    CHECK(!n2t_gui_renderer_render_only(r, ROOT, WIDTH, HEIGHT));
    SDL_Surface *s = SDL_RenderReadPixels(out, NULL);
    CHECK(s);
    bool ink = false;
    for (int y = 0; y < ch; y++) {
        for (int x = 0; x < cw; x++) {
            uint32_t c = pixel(s, x, y);
            ink |= c != t.base[15];
            CHECK(c == pixel(s, x + cw, y + ch));
        }
    }
    CHECK(ink);
    SDL_DestroySurface(s);
    n2t_gui_renderer_destroy(r);
    unsetenv("N2T_TERM_CELL_W");
    unsetenv("N2T_TERM_CELL_H");
    unsetenv("N2T_TERM_FONT_SIZE");
    const char *args[] = {N2T_GUI_PATH, "--measure-font", "--font-size", "29", NULL};
    SDL_Process *process = SDL_CreateProcess(args, true);
    CHECK(process);
    int status;
    char *result = SDL_ReadProcess(process, NULL, &status);
    CHECK(result && status == 0);
    SDL_DestroyProcess(process);
    r = n2t_gui_renderer_create(out, NULL, 29, NULL);
    CHECK(r);
    int mw, mh;
    n2t_gui_renderer_cell_size(r, &mw, &mh);
    char expected[64];
    snprintf(expected, sizeof expected, "%d %d\n", mw, mh);
    CHECK(mw > 0 && mh > 0 && !strcmp(result, expected));
    SDL_free(result);
    n2t_gui_renderer_destroy(r);

    /* Without N2T_TERM_CELL_W/H, a larger font size must keep its measured cell grid. */
    n2t_gui_renderer *small = n2t_gui_renderer_create(out, NULL, 16, NULL);
    n2t_gui_renderer *large = n2t_gui_renderer_create(out, NULL, 32, NULL);
    CHECK(small && large);
    int sw = 0, sh = 0, lw = 0, lh = 0;
    n2t_gui_renderer_cell_size(small, &sw, &sh);
    n2t_gui_renderer_cell_size(large, &lw, &lh);
    CHECK(lw > sw && lh > sh);

    /* Both viewers receive the same grid, including a cell at the far corner. */
    CHECK(!n2t_draw_builder_init(&b));
    cell.col = 3;
    cell.row = 1;
    len = n2t_encode_cell(bytes, sizeof bytes, &cell);
    CHECK(len > 0);
    CHECK(!n2t_draw_builder_cell_grid_delta(&b, &(n2t_draw_cell_grid_delta){
        0, 0, 20, 24, {bytes, (uint32_t)len}}));
    n2t_bytes list;
    CHECK(!n2t_draw_builder_finish(&b, &list));
    int rows[2] = {0};
    for (int i = 0; i < 2; ++i) {
        r = i ? large : small;
        CHECK(!n2t_gui_renderer_configure(r, ROOT, 80, 48));
        CHECK(!n2t_gui_renderer_apply_draw_list(r, ROOT, list.data, list.len));
        CHECK(!n2t_gui_renderer_present(r, ROOT, WIDTH, HEIGHT));
        s = SDL_RenderReadPixels(out, NULL);
        CHECK(s);
        expect_pixel(s, 119, 48, t.bg);
        expect_pixel(s, 120, 48, cell.bg);
        expect_pixel(s, 159, 95, cell.bg);
        for (int y = 48; y < HEIGHT; y += 2) {
            ink = false;
            for (int x = 120; x < WIDTH; x += 2) {
                uint32_t c = pixel(s, x, y);
                ink |= c != cell.bg;
                CHECK(c == pixel(s, x + 1, y + 1));
            }
            rows[i] += ink;
        }
        SDL_DestroySurface(s);
    }
    CHECK(rows[0] > 0 && abs(rows[0] - rows[1]) <= 2);
    n2t_draw_builder_free(&b);

    /* A smaller viewer fits the entire composition, including the scaled child. */
    CHECK(!n2t_gui_renderer_configure(large, BACK, 512, 384));
    CHECK(!n2t_gui_renderer_apply_compose_embed(large, BACK,
        &(n2t_compose_embed){ROOT, 352, 288, 160, 96, 0}));
    CHECK(!n2t_gui_renderer_present(large, BACK, WIDTH, HEIGHT));
    s = SDL_RenderReadPixels(out, NULL);
    CHECK(s);
    expect_pixel(s, 143, 95, cell.bg);
    expect_pixel(s, 144, 95, t.bg);
    SDL_DestroySurface(s);
    n2t_gui_renderer_destroy(small);
    n2t_gui_renderer_destroy(large);
}

static void test_graphemes(SDL_Renderer *out)
{
    const char *mono = "/usr/share/fonts/TTF/IBMPlexMono-Regular.ttf";
    n2t_gui_renderer *r = n2t_gui_renderer_create(out, mono, 16, NULL);
    CHECK(r);
    int cw, ch;
    n2t_gui_renderer_cell_size(r, &cw, &ch);
    n2t_theme t = n2t_theme_gogh();
    n2t_draw_builder b;
    CHECK(!n2t_draw_builder_init(&b));
    CHECK(!n2t_grid_fill(&b, 0, 0, WIDTH, HEIGHT, t.status_bg));
    CHECK(!n2t_grid_text(&b, 0, 0, "e\xcc\x81M", t.fg));
    CHECK(!n2t_grid_text(&b, 0, ch, "中M文", t.fg));
    CHECK(!n2t_grid_text(&b, 0, 2 * ch, " M", t.fg));
    submit(r, ROOT, &b);
    n2t_draw_builder_free(&b);
    CHECK(!n2t_gui_renderer_commit_frame(r, ROOT));
    CHECK(!n2t_gui_renderer_render_only(r, ROOT, WIDTH, HEIGHT));
    SDL_Surface *s = SDL_RenderReadPixels(out, NULL);
    CHECK(s);
    bool distinct = false;
    for (int y = 0; y < ch; y++) {
        for (int x = 0; x < cw; x++) {
            uint32_t m = pixel(s, cw + x, 2 * ch + y);
            CHECK(pixel(s, cw + x, y) == m);
            CHECK(pixel(s, 2 * cw + x, ch + y) == m);
        }
        for (int x = 0; x < 2 * cw; x++)
            distinct |= pixel(s, x, ch + y) != pixel(s, 3 * cw + x, ch + y);
    }
    /* Two different ideographs must not both render as the missing glyph. */
#ifdef N2T_HAVE_FONTCONFIG
    if (!access(mono, R_OK) && !access("/usr/share/fonts/TTF/IBMPlexSansJP-Regular.ttf", R_OK))
        CHECK(distinct);
#else
    (void)distinct;
#endif
    SDL_DestroySurface(s);
    n2t_gui_renderer_destroy(r);
}

static void test_desktop(SDL_Renderer *out)
{
    n2t_gui_renderer *r = n2t_gui_renderer_create(out, NULL, 16, NULL);
    CHECK(r);
    uint8_t layers[80], nodes[88];
    n2t_desktop_layer layer = {1, ROOT, -4, 0, 40, 40, 2, 0, 28, 40};
    n2t_desktop_node root = {ROOT, 7, 0, 0, 0, 20, 20, 20, 20, 1};
    n2t_desktop_node child = {FRONT, 8, ROOT, 4, 2, 8, 8, 4, 4, 1};
    CHECK(n2t_encode_desktop_node(nodes, 44, &root) == 44);
    CHECK(n2t_encode_desktop_node(nodes + 44, 44, &child) == 44);
    CHECK(n2t_encode_desktop_layer(layers, 40, &layer) == 40);
    layer = (n2t_desktop_layer){2, ROOT, 60, 0, 20, 20, 60, 0, 20, 20};
    CHECK(n2t_encode_desktop_layer(layers + 40, 40, &layer) == 40);
    n2t_desktop_scene scene = {4, 3, WIDTH, HEIGHT, 1.5f, {layers, 80}, {nodes, 88}};
    CHECK(!n2t_gui_renderer_scene(r, scene));
    n2t_draw_builder b;
    CHECK(!n2t_draw_builder_init(&b));
    /* A ready child must remain visible while its parent has no frame. */
    CHECK(!n2t_draw_builder_clear(&b, &(n2t_draw_clear){N2T_GOGH_BASE09}));
    submit(r, FRONT, &b);
    CHECK(!n2t_gui_renderer_viewer(r, 0, 0, WIDTH, HEIGHT, NULL, &(n2t_origin){0}, NULL, NULL));
    SDL_Surface *child_only = SDL_RenderReadPixels(out, NULL);
    CHECK(child_only);
    expect_pixel(child_only, 19, 19, N2T_GOGH_BASE09);
    SDL_DestroySurface(child_only);
    CHECK(!n2t_draw_builder_clear(&b, &(n2t_draw_clear){N2T_GOGH_BASE08}));
    submit(r, ROOT, &b);
    n2t_draw_builder_free(&b);
    CHECK(!n2t_gui_renderer_desktop(r));
    SDL_Surface *s = SDL_RenderReadPixels(out, NULL);
    CHECK(s);
    expect_pixel(s, 1, 0, N2T_GOGH_BASE00);
    expect_pixel(s, 2, 0, N2T_GOGH_BASE08);
    expect_pixel(s, 19, 19, N2T_GOGH_BASE09);
    expect_pixel(s, 20, 19, N2T_GOGH_BASE08);
    expect_pixel(s, 30, 0, N2T_GOGH_BASE00);
    expect_pixel(s, 71, 9, N2T_GOGH_BASE09);
    SDL_DestroySurface(s);

    /* The same scaled targets alternate between content and cursor overlays. */
    n2t_cursor_presence cursor = {.client_id = 1, .visible = 1, .x = 1, .y = 1,
                                  .color = N2T_GOGH_BASE0E};
    for (int pass = 0; pass < 2; pass++) {
        CHECK(!n2t_gui_renderer_apply_cursor_presence(r, FRONT, &cursor));
        CHECK(!n2t_gui_renderer_desktop(r));
        s = SDL_RenderReadPixels(out, NULL);
        CHECK(s);
        expect_pixel(s, 8, 12, cursor.visible ? cursor.color : N2T_GOGH_BASE09);
        expect_pixel(s, 66, 6, cursor.visible ? cursor.color : N2T_GOGH_BASE09);
        SDL_DestroySurface(s);
        cursor.visible = 0;
    }

    /* A replacement scene can move an existing stream without replaying it. */
    scene.nodes.len = 44;
    scene.layers.len = 40;
    layer.content_x = layer.visible_x = 40;
    CHECK(n2t_encode_desktop_layer(layers, 40, &layer) == 40);
    CHECK(!n2t_gui_renderer_scene(r, scene));
    CHECK(!n2t_gui_renderer_stream_generation(r, FRONT));
    CHECK(!n2t_gui_renderer_desktop(r));
    s = SDL_RenderReadPixels(out, NULL);
    CHECK(s);
    expect_pixel(s, 45, 5, N2T_GOGH_BASE08);
    expect_pixel(s, 71, 9, N2T_GOGH_BASE00);
    SDL_DestroySurface(s);
    /* Even an oversized scene claiming the entire window starts below local chrome. */
    layer = (n2t_desktop_layer){1, ROOT, 0, 0, WIDTH, HEIGHT, 0, 0, WIDTH, HEIGHT};
    CHECK(n2t_encode_desktop_layer(layers, 40, &layer) == 40);
    CHECK(!n2t_gui_renderer_scene(r, scene));
    CHECK(!n2t_draw_builder_init(&b));
    CHECK(!n2t_draw_builder_clear(&b, &(n2t_draw_clear){N2T_GOGH_BASE08}));
    CHECK(!n2t_draw_builder_fill_rect(&b, &(n2t_draw_fill_rect){0, 0, 20, 1, N2T_GOGH_BASE0A}));
    submit(r, ROOT, &b);
    n2t_draw_builder_free(&b);
    for (size_t i = 0; i < SDL_arraysize(viewer_cases); ++i) {
        n2t_origin origin = n2t_origin_parse(viewer_cases[i].uri, viewer_cases[i].read_only);
        int top = viewer_cases[i].top;
        CHECK(!n2t_gui_renderer_viewer(r, 0, 0, WIDTH, HEIGHT, NULL, &origin, NULL, NULL));
        s = SDL_RenderReadPixels(out, NULL);
        CHECK(s);
        for (int y = 0; y < top; ++y)
            for (int x = 0; x < WIDTH; ++x)
                expect_pixel(s, x, y, origin.read_only && x >= WIDTH - 30
                                      ? N2T_ORIGIN_RO_COLOR : origin.color);
        expect_pixel(s, 0, top, N2T_GOGH_BASE0A);
        expect_pixel(s, 0, HEIGHT - 1, N2T_GOGH_BASE08);
        SDL_DestroySurface(s);
    }

    n2t_theme custom = n2t_gui_theme(n2t_theme_gogh(), "readonly_badge=345678ff");
    CHECK(!n2t_gui_renderer_reload_look(r, NULL, 16, &custom));
    n2t_origin readonly = n2t_origin_parse("unix://", true);
    CHECK(!n2t_gui_renderer_viewer(r, 0, 0, WIDTH, HEIGHT, NULL, &readonly, NULL, NULL));
    s = SDL_RenderReadPixels(out, NULL);
    CHECK(s);
    expect_pixel(s, WIDTH - 1, 0, 0x345678ff);
    SDL_DestroySurface(s);

    n2t_origin origin = n2t_origin_parse("ssh://dev", false);
    CHECK(!n2t_gui_renderer_viewer(r, ROOT, 0, WIDTH, HEIGHT, NULL, &origin, NULL, NULL));
    s = SDL_RenderReadPixels(out, NULL);
    CHECK(s);
    expect_pixel(s, WIDTH - 1, 0, origin.color);
    expect_pixel(s, WIDTH / 2, N2T_GUI_ORIGIN_HEIGHT, N2T_GOGH_BASE0A);
    expect_pixel(s, 0, N2T_GUI_ORIGIN_HEIGHT, N2T_GOGH_BASE00);
    SDL_DestroySurface(s);

    root.generation++;
    CHECK(n2t_encode_desktop_node(nodes, 44, &root) == 44);
    CHECK(!n2t_gui_renderer_scene(r, scene));
    CHECK(!n2t_gui_renderer_desktop(r));
    s = SDL_RenderReadPixels(out, NULL);
    CHECK(s);
    expect_pixel(s, 45, 5, N2T_GOGH_BASE00);
    SDL_DestroySurface(s);
    scene.nodes.len--;
    CHECK(n2t_gui_renderer_scene(r, scene) == -EPROTO);
    scene.nodes.len = 0;
    CHECK(n2t_gui_renderer_scene(r, scene) == -EPROTO);
    scene.layers.len = 0;
    CHECK(!n2t_gui_renderer_scene(r, scene));
    CHECK(!n2t_gui_renderer_stream_generation(r, ROOT));
    n2t_gui_renderer_destroy(r);
}

static void test_viewer_text(SDL_Renderer *out)
{
    CHECK(!setenv("N2T_TERM_CELL_W", "8", 1));
    CHECK(!setenv("N2T_TERM_CELL_H", "14", 1));
    n2t_theme t = n2t_theme_gogh();
    t.status_bg = 0x321056ff;
    t.status_fg = 0xabcdefff;
    n2t_gui_renderer *r = n2t_gui_renderer_create(out, NULL, 13, &t);
    CHECK(r);
    unsetenv("N2T_TERM_CELL_W");
    unsetenv("N2T_TERM_CELL_H");

    n2t_gui_stats stats = {.fps = "FPS", .frame = "Frame", .ping = "Ping",
                           .input = "In>Frm 1000.0ms", .rx = "Rx proto 1.25 MB/s"};
    const char *rows[] = {stats.fps, stats.frame, stats.ping, stats.input, stats.rx};
    n2t_origin origin = n2t_origin_parse("ssh://dev", false);
    int top = n2t_gui_origin_height(&origin);
    int cw, ch;
    n2t_gui_renderer_cell_size(r, &cw, &ch);
    int pad = cw / 2, x = WIDTH - 18 * cw - 2 * pad;
    n2t_draw_builder b;
    CHECK(!n2t_draw_builder_init(&b));
    CHECK(!n2t_grid_fill(&b, 0, 0, WIDTH, HEIGHT, t.status_bg));
    for (size_t i = 0; i < SDL_arraysize(rows); ++i)
        CHECK(!n2t_grid_text(&b, 0, i * ch, rows[i], t.status_fg));
    CHECK(!n2t_grid_fill(&b, 0, 5 * ch, WIDTH, ch, t.bg));
    CHECK(!n2t_grid_text(&b, 0, 5 * ch, "Connecting...", t.fg));
    submit(r, ROOT, &b);
    n2t_draw_builder_free(&b);
    CHECK(!n2t_gui_renderer_commit_frame(r, ROOT));
    SDL_Surface *reference = snapshot(r, out);

    CHECK(!n2t_gui_renderer_viewer(r, 0, 0, WIDTH, HEIGHT, "Connecting...", &origin, NULL, NULL));
    SDL_Surface *s = SDL_RenderReadPixels(out, NULL);
    CHECK(s);
    int step = ch + ch / 2;
    int y = top + (HEIGHT - top - ch - step) / 2 + step;
    for (int j = 0; j < ch; ++j)
        for (int i = 0; i < 13 * cw; ++i)
            expect_pixel(s, (WIDTH - 13 * cw) / 2 + i, y + j, pixel(reference, i, 5 * ch + j));
    SDL_DestroySurface(s);

    CHECK(!n2t_gui_renderer_viewer(r, 0, 0, WIDTH, HEIGHT, "Connecting...", &origin, &stats, NULL));
    CHECK(!SDL_RenderClipEnabled(out) && !SDL_RenderViewportSet(out));
    s = SDL_RenderReadPixels(out, NULL);
    CHECK(s);
    expect_pixel(s, x, 0, origin.color);
    expect_pixel(s, x - pad, top + pad, t.status_bg);
    for (int j = 0; j < 5 * ch; ++j)
        for (int i = 0; i < 18 * cw; ++i)
            expect_pixel(s, x + i, top + 2 * pad + j, pixel(reference, i, j));
    SDL_DestroySurface(s);

    CHECK(!n2t_gui_renderer_viewer(r, ROOT, 0, WIDTH, HEIGHT, NULL, &origin, &stats, NULL));
    CHECK(!strcmp(stats.path, "Draw list") && !*stats.decoder);
    /* A narrow viewport clips the panel and keeps the trusted strip visible. */
    CHECK(!n2t_gui_renderer_viewer(r, 0, 0, 4 * cw, top + 2 * ch, "Connecting...", &origin, &stats, NULL));
    CHECK(!*stats.path && !*stats.source && !*stats.decoder);
    s = SDL_RenderReadPixels(out, NULL);
    CHECK(s);
    expect_pixel(s, 0, top - 1, origin.color);
    expect_pixel(s, 0, top + pad, t.status_bg);
    expect_pixel(s, 4 * cw, top + pad, t.bg);
    expect_pixel(s, 0, top + 2 * ch, t.bg);
    SDL_DestroySurface(s);
    SDL_DestroySurface(reference);
    n2t_gui_renderer_destroy(r);
}

#ifdef __linux__
static void video_message(int fd, uint16_t op, uint32_t id, const void *data, int len)
{
    n2t_frame_writer w;
    CHECK(len > 0 && !n2t_frame_writer_init(&w, len + N2T_HEADER_SIZE));
    CHECK(!n2t_frame_writer_append(&w, op, op == N2T_OP_FRAME_COMMIT ? N2T_FLAG_END_OF_FRAME : 0,
                                    id, data, len));
    CHECK(write(fd, w.buf.data, w.buf.len) == (ssize_t)w.buf.len);
    n2t_frame_writer_free(&w);
}

static void *video_server(void *arg)
{
    CHECK(!n2t_server_run(arg));
    return NULL;
}

static n2t_client *video_client(n2t_server *s)
{
    n2t_transport *local, *remote;
    CHECK(!n2t_transport_socketpair(&local, &remote));
    CHECK(!n2t_server_add_client(s, remote, N2T_CONN_RAW));
    return n2t_client_from_transport(local);
}

static const uint8_t *video_reply(n2t_client *c, uint16_t op, size_t *len)
{
    n2t_header h;
    const uint8_t *p;
    int fd;
    CHECK(n2t_client_step(c, 3000) == 1);
    CHECK(n2t_client_poll_frame(c, &h, &p, len, &fd) == 1 && fd < 0 && h.opcode == op);
    return p;
}

static void video_event(n2t_client *owner, uint16_t op, bool active)
{
    size_t len;
    const uint8_t *p = video_reply(owner, op, &len);
    CHECK(len == 1 && *p == active);
}

static void video_barrier(n2t_client *owner, unsigned through)
{
    CHECK(!n2t_client_ping(owner, through) && !n2t_client_flush(owner, 1000));
    size_t len;
    const uint8_t *p = video_reply(owner, N2T_OP_PONG, &len);
    n2t_pong pong;
    CHECK(n2t_decode_pong(&pong, p, len) == (int)len && pong.nonce == through);
}

#include "../tools/bench/game-scene.h"

enum { MAX_FRAMES = 480, INPUTS = 20 };
static unsigned frames = 180, seq_bits = 8;

struct video_source {
    n2t_client *owner;
    uint32_t root;
    SDL_Surface *map, *screen;
    bool received_id[INPUTS + 1];
    unsigned received, input[MAX_FRAMES + 1];
    Uint64 start, sent[MAX_FRAMES + 1], flushed;
};

static void produce_frames(struct video_source *s, unsigned first, unsigned last, Uint64 start)
{
    n2t_raster_tile tile = {.w = W, .h = H, .stride = W * 4,
        .format = N2T_PIXEL_FORMAT_RGBA8, .pixels = {s->screen->pixels, W * H * 4}};
    for (unsigned seq = first; seq <= last; ++seq) {
        Uint64 due = start + (seq - first) * 1000000000ULL / 60;
        Uint64 now = SDL_GetTicksNS();
        if (start && now < due) SDL_DelayNS(due - now);
        s->input[seq] = s->input[seq - 1];
        while (paired) {
            int rc = n2t_client_step(s->owner, 0);
            CHECK(rc >= 0);
            if (!rc) break;
            n2t_header h;
            const uint8_t *p;
            size_t len;
            int fd;
            n2t_text_input text;
            CHECK(n2t_client_poll_frame(s->owner, &h, &p, &len, &fd) == 1 && fd < 0);
            if (production) {
                n2t_key_event key;
                CHECK(h.target_id == s->root && h.opcode == N2T_OP_KEY_EVENT);
                CHECK(n2t_decode_key_event(&key, p, len) == (int)len);
                CHECK(key.hid_usage == SDL_SCANCODE_A + s->received);
                CHECK(key.action == N2T_KEY_ACTION_PRESS);
                s->input[seq] = ++s->received;
                continue;
            }
            CHECK(h.target_id == s->root && h.opcode == N2T_OP_TEXT_INPUT);
            CHECK(n2t_decode_text_input(&text, p, len) == (int)len && text.text.len == 1);
            unsigned id = text.text.data[0] - 'a' + 1;
            CHECK(id > s->input[seq] && id <= INPUTS);
            s->received_id[id] = true;
            ++s->received;
            s->input[seq] = id;
        }
        s->sent[seq] = SDL_GetTicksNS();
        game_pan(s->map, s->screen, seq);
        unsigned code = seq | (s->input[seq] << seq_bits);
        if (production) game_stamp(s->screen, seq, s->input[seq]);
        else for (unsigned bit = 0; bit < seq_bits + (paired ? 5 : 0); ++bit) {
            SDL_Rect block = {bit * 32, 0, 32, 32};
            Uint8 level = code & (1u << bit) ? 255 : 0;
            CHECK(SDL_FillSurfaceRect(s->screen, &block, SDL_MapSurfaceRGB(s->screen, level, level, level)));
        }
        CHECK(!n2t_client_send_raster_tile(s->owner, s->root, &tile, 0));
        CHECK(!n2t_client_frame_commit(s->owner, s->root, seq) && !n2t_client_flush(s->owner, 3000));
    }
}

static void *produce_video(void *arg)
{
    struct video_source *s = arg;
    produce_frames(s, production ? 5 : 1, frames, production ? SDL_GetTicksNS() : s->start);
    s->flushed = SDL_GetTicksNS();
    return NULL;
}

static int compare_latency(const void *left, const void *right)
{
    Uint64 a = *(const Uint64 *)left, b = *(const Uint64 *)right;
    return (a > b) - (a < b);
}

static void benchmark_video(n2t_client *owner, app *a, SDL_Surface *target)
{
    SDL_Surface *map = game_map(SDL_PIXELFORMAT_RGBA32);
    SDL_Surface *screen = SDL_CreateSurface(W, H, map->format);
    CHECK(screen && screen->pitch == W * 4);
    if (production) {
        game_stamp(screen, 65535, 20);
        CHECK(game_read(screen, 0) == (65535 | (20 << 16)));
        SDL_Rect block = {0, 0, GAME_BLOCK, GAME_BLOCK};
        CHECK(SDL_FillSurfaceRect(screen, &block, SDL_MapSurfaceRGB(screen, 215, 215, 215)));
        CHECK(game_read(screen, 0) == (65535 | (20 << 16)));
        CHECK(SDL_FillSurfaceRect(screen, &block, SDL_MapSurfaceRGB(screen, 0, 0, 0)));
        CHECK(!game_read(screen, 0));
        game_stamp(screen, 0, 1);
        CHECK(!game_read(screen, 0));
        game_stamp(screen, 1, 21);
        CHECK(!game_read(screen, 0));
    }
    Uint64 shown[MAX_FRAMES + 1] = {0}, latency[MAX_FRAMES], total = 0;
    Uint64 initial = n2t_client_received_bytes(a->client), end = 0, bytes = 0;
    unsigned presented = 0, failed = 0;
    Uint64 sent[INPUTS + 1] = {0}, seen[INPUTS + 1] = {0}, holds[MAX_FRAMES];
    unsigned marker[MAX_FRAMES + 1] = {0}, injected = 0, count = 0, last = 0;
    enum backend enc[MAX_FRAMES + 1] = {0}, dec[MAX_FRAMES + 1];
    struct video_source source = {.owner = owner, .root = a->root, .map = map,
                                  .screen = screen, .start = SDL_GetTicksNS()};
    pthread_t producer;
    if (production) {
        /* Hold the only exact credit until the server sees all three broad changes. */
        produce_frames(&source, 1, 4, 0);
        video_barrier(owner, 4);
    }
    /* Keep motion live while the cold IDR is encoded and decoded. */
    CHECK(!pthread_create(&producer, NULL, produce_video, &source));
    Uint64 first = 0, transfer_end;
    sent[0] = source.start;
    for (;;) {
        Uint64 now = SDL_GetTicksNS();
        if (paired && injected < INPUTS &&
            (matched ? first && now >= first + SDL_NS_PER_SECOND + injected * 250000000ULL
                     : now - sent[injected] >= 100000000ULL)) {
            char key[] = {(char)('a' + injected), 0};
            SDL_Event event = {.text = {.type = SDL_EVENT_TEXT_INPUT, .text = key}};
            if (production)
                event = (SDL_Event){.key = {.type = SDL_EVENT_KEY_DOWN, .scancode = SDL_SCANCODE_A + injected}};
            sent[++injected] = now;
            CHECK(SDL_AppEvent(a, &event) == SDL_APP_CONTINUE);
        }
        CHECK(SDL_AppIterate(a) == SDL_APP_CONTINUE);
        now = SDL_GetTicksNS();
        CHECK(now - source.start < 30000000000ULL);
        if (!a->video_stream && committed) {
            CHECK(committed <= frames);
            bool video = video_pending;
            video_pending = false;
            if (production && count < 3) {
                /* The first prediction may skip frames coalesced during codec startup. */
                bool expected = !count ? committed == 1 && !video :
                                count == 1 ? committed == 4 && video && idrs == 1 :
                                committed > 4 && video && predicted == 1;
                if (!expected || (video && !a->decoder_stream)) {
                    fprintf(stderr, "expected exact 1, IDR 4, P from 4; last=%u seq=%llu "
                            "video=%d decoder=%u IDR=%u P=%u commits=%u elapsed_ms=%.2f\n",
                            last, (unsigned long long)committed, video, a->decoder_stream,
                            idrs, predicted, video_commits, (now - source.start) / 1e6);
                    exit(EXIT_FAILURE);
                }
            }
            if (video) {
                CHECK(committed == a->video.sequence && !shown[committed]);
                if (!a->decoder_stream) {
                    ++failed;
                    expected_video_base = committed = 0;
                    continue;
                }
                CHECK(a->decoder_stream == a->root);
                expected_video_base = committed;
                enc[committed] = encoder_backend;
                dec[committed] = n2t_video_backend(a->decoder);
            } else {
                CHECK(!a->decoder_stream);
                expected_video_base = 0;
            }
            unsigned code = 0;
            const Uint8 *row = (Uint8 *)target->pixels + (N2T_GUI_ORIGIN_HEIGHT + 16) * target->pitch;
            if (production) code = game_read(target, N2T_GUI_ORIGIN_HEIGHT);
            else for (unsigned bit = 0; bit < seq_bits + (paired ? 5 : 0); ++bit) {
                Uint8 green = row[4 * (bit * 32 + 16) + 1];
                CHECK(green > 180 || green < 75);
                if (green > 180) code |= 1u << bit;
            }
            unsigned id = code >> seq_bits;
            CHECK((code & ((1u << seq_bits) - 1)) == committed && id <= injected && committed >= last);
            if (shown[committed]) {
                CHECK(!video && enc[committed] && marker[committed] == id);
            } else {
                if (last) holds[count - 1] = now - shown[last];
                else first = now;
                ++count;
                shown[committed] = now;
                marker[committed] = id;
                if (id && !seen[id]) seen[id] = now;
                last = committed;
            }
            if (committed == frames) {
                if (!end) {
                    end = now;
                    bytes = n2t_client_received_bytes(a->client) - initial;
                }
                if (!video) {
                    transfer_end = now;
                    break;
                }
            }
            committed = 0;
        }
    }
    double repair = (transfer_end - end) / 1e6;
    CHECK(!pthread_join(producer, NULL));
    enum backend last_e = UNKNOWN, last_d = UNKNOWN;
    for (unsigned seq = 1; seq <= frames; ++seq) {
        if (!shown[seq]) continue;
        CHECK(marker[seq] == source.input[seq]);
        if (!enc[seq]) continue;
        static const char *names[] = {"auto", "NVIDIA", "VAAPI", "software"};
        enum backend e = enc[seq], d = dec[seq];
        CHECK(e >= NVIDIA && e <= SOFTWARE && d >= NVIDIA && d <= SOFTWARE);
        CHECK(automatic || (e == SOFTWARE && d == SOFTWARE));
        printf("seq=%u encoder=%s decoder=%s", seq, names[e], names[d]);
        if (automatic && e > NVIDIA && e > last_e) printf(" encoder_fallback=%s->%s", names[last_e], names[e]);
        if (automatic && last_d && d != last_d) printf(" decoder_change=%s->%s", names[last_d], names[d]);
        puts("");
        last_e = e;
        last_d = d;
        latency[presented] = shown[seq] - source.sent[seq];
        total += latency[presented++];
    }
    CHECK(presented + failed == idrs + predicted);
    CHECK(lossless ? !presented : idrs && predicted && presented);
    if (presented) printf("first_video_ms=%.2f\n", latency[0] / 1e6);
    qsort(latency, presented, sizeof *latency, compare_latency);
    for (int y = 0; y < H; ++y)
        CHECK(!memcmp((char *)target->pixels + (y + N2T_GUI_ORIGIN_HEIGHT) * target->pitch,
                      (char *)screen->pixels + y * screen->pitch, W * 4));
    if (paired) {
        if (matched) {
            printf("matched cold_ms=%.2f injected=%u source=%u\n", (first - source.start) / 1e6, injected, frames);
            missed = injected != INPUTS || source.flushed < first + 7 * SDL_NS_PER_SECOND ||
                     source.flushed < sent[INPUTS] + SDL_NS_PER_SECOND;
            if (missed) puts("incomplete input schedule or drain");
        }
        CHECK((matched || injected == INPUTS) && count >= 2 && count + !!enc[frames] <= video_commits);
        if (production) CHECK(source.received == INPUTS && seen[INPUTS]);
        CHECK(source.received <= injected && (!lossless || (!packet_bytes && bytes == n2t_client_received_bytes(a->client) - initial)));
        unsigned n = count - 1, timely = 0;
        Uint64 response[INPUTS];
        qsort(holds, n, sizeof *holds, compare_latency);
        for (unsigned id = 1; id <= INPUTS; ++id) {
            if (matched && !source.received_id[id]) printf("missing_source_id=%u\n", id);
            CHECK(!seen[id] || seen[id] >= sent[id]);
            if (seen[id] && seen[id] - sent[id] <= 1000000000ULL)
                response[timely++] = seen[id] - sent[id];
            else printf("missed_id=%u\n", id);
        }
        CHECK(timely <= source.received);
        if (matched && (source.received != INPUTS || timely != INPUTS)) missed = true;
        qsort(response, timely, sizeof *response, compare_latency);
        Uint64 all = n2t_client_received_bytes(a->client) - initial;
        printf("paired mode=%s source_fps=%.2f received=%u presentations=%u fps=%.2f viewer_total=%llu Mbps=%.2f "
               "hold_p50_ms=%.2f hold_p95_ms=%.2f hold_max_ms=%.2f timely=%u missed=%u ",
               lossless ? "lossless" : "auto", frames * 1e9 / (source.flushed - source.start),
               source.received, count, count * 1e9 / (end - source.start),
               (unsigned long long)all, all * 8000.0 / (transfer_end - source.start),
               holds[(n - 1) / 2] / 1e6, holds[(95 * n - 1) / 100] / 1e6, holds[n - 1] / 1e6,
               timely, INPUTS - timely);
        if (timely)
            printf("input_p50_ms=%.2f input_p95_ms=%.2f ", response[(timely - 1) / 2] / 1e6,
                   response[(95 * timely - 1) / 100] / 1e6);
        else printf("input_p50_ms=NA input_p95_ms=NA ");
        printf("repair_ms=%.2f repair_bytes=%llu exact=yes\n", repair, (unsigned long long)(all - bytes));
    }
    if (!lossless) printf("1080p mode=%s markers=%u source=%u source_fps=%.2f video_fps=%.2f IDR=%u P=%u gaps=%u "
           "exact_commits=%u failed=%u h264_bytes=%llu viewer_bytes=%llu latency_ms=%.2f "
           "p50_ms=%.2f p95_ms=%.2f max_ms=%.2f repair_ms=%.2f repair_bytes=%llu exact=yes\n",
           automatic ? "auto" : "software", presented, frames, frames * 1e9 / (source.flushed - source.start),
           presented * 1e9 / (end - source.start), idrs, predicted, gaps,
           video_commits - idrs - predicted, failed,
           (unsigned long long)packet_bytes, (unsigned long long)bytes, total / 1e6 / presented,
           latency[(presented - 1) / 2] / 1e6, latency[(95 * presented - 1) / 100] / 1e6,
           latency[presented - 1] / 1e6, repair,
           (unsigned long long)(n2t_client_received_bytes(a->client) - initial - bytes));
    CHECK(!failed);
    SDL_DestroySurface(screen);
    SDL_DestroySurface(map);
}

static void check_video(n2t_client *owner, app *viewer, SDL_Surface *target)
{
    uint8_t rgba[WIDTH * HEIGHT * 4];
    n2t_raster_tile tile = {.w = WIDTH, .h = HEIGHT, .stride = WIDTH * 4,
        .format = N2T_PIXEL_FORMAT_RGBA8, .pixels = {rgba, sizeof rgba}};
    memset(rgba, 255, sizeof rgba);
    unsigned source = 0;
    for (unsigned seq = 1; seq <= 73; ++seq) {
        if (seq == 2 || seq == 3 || seq == 5 || seq == 6 || seq == 69 || seq == 71) continue;
        /* The 61st encoded frame is an IDR, regardless of skipped source commits. */
        expected_video_base = seq >= 7 && seq <= 68 && seq != 66 ? viewer->video.sequence : 0;
        corrupt_video = seq == 72;
        unsigned red = (seq * 21) % 256;
        /* Exhaust initial credit (one), then post-repair credit (two). */
        unsigned through = seq == 1 ? 4 : seq == 4 ? 7 : seq == 70 ? 72 : seq;
        while (source < through) {
            ++source;
            for (size_t j = 0; j < sizeof rgba; j += 4) rgba[j] = source * 21;
            CHECK(!n2t_client_send_raster_tile(owner, viewer->root, &tile, 0));
            CHECK(!n2t_client_frame_commit(owner, viewer->root, source) && !n2t_client_flush(owner, 1000));
        }
        if (through > seq) video_barrier(owner, through);
        unsigned commits = video_commits;
        Uint64 end = SDL_GetTicks() + 3000;
        do {
            CHECK(SDL_AppIterate(viewer) == SDL_APP_CONTINUE && SDL_GetTicks() < end);
            SDL_Delay(1);
        } while (video_commits < commits + (seq == 70 ? 2 : 1) || viewer->video_stream);
        bool video = seq == 4 || (seq >= 7 && seq <= 68) || seq == 72;
        CHECK((viewer->video.sequence == seq) == video);
        int x = WIDTH / 2, y = HEIGHT / 2 + N2T_GUI_ORIGIN_HEIGHT;
        if (video && seq != 72)
            CHECK(abs((int)(pixel(target, x, y) >> 24) - (int)red) < 10);
        if (seq == 68 || seq == 72) {
            /* Idle and failed decode both repair the same committed sequence. */
            while (video_commits == commits + 1) {
                CHECK(SDL_AppIterate(viewer) == SDL_APP_CONTINUE && SDL_GetTicks() < end);
                SDL_Delay(1);
            }
        }
        if (seq < 4 || seq >= 68)
            for (int row = N2T_GUI_ORIGIN_HEIGHT; row < target->h; ++row)
                for (int col = 0; col < WIDTH; ++col)
                    expect_pixel(target, col, row, (red << 24) | 0xffffff);
    }
}

static void test_server_video(void)
{
    int width = benchmark ? W : WIDTH, height = benchmark ? H : HEIGHT;
    n2t_server_config cfg = {.max_clients = 2, .max_surfaces = 4,
                             .max_payload_len = N2T_MAX_PAYLOAD_LEN};
    n2t_server *s = n2t_server_create(&cfg);
    CHECK(s);
    n2t_client *owner = video_client(s);
    app a = {.client = video_client(s), .ready = true, .cfg.connect_uri = "ssh://dev",
             .cfg.title = "video", .origin = n2t_origin_parse("ssh://dev", false)};
    pthread_t thread;
    CHECK(owner && a.client && !pthread_create(&thread, NULL, video_server, s));
    CHECK(!n2t_client_handshake(owner, N2T_CLIENT_ROLE_PLUGIN,
                                N2T_CAP_RASTER_TILE | N2T_CAP_VISIBILITY, "source"));
    CHECK(!handshake(&a));
    viewer_caps = n2t_client_get_info(a.client)->caps;
    CHECK((viewer_caps & VIDEO_CAPS) == VIDEO_CAPS);
    CHECK(!!(viewer_caps & N2T_CAP_H264) == !lossless);
    CHECK(!(viewer_caps & (N2T_CAP_SHM_REPLAY | N2T_CAP_GPU_LINK)));
    CHECK(!n2t_client_session_create(owner, "video"));
    size_t len;
    const uint8_t *p = video_reply(owner, N2T_OP_SESSION_CREATE, &len);
    n2t_session_create room;
    CHECK(n2t_decode_session_create(&room, p, len) == (int)len);
    CHECK(!n2t_client_surface_create(owner, room.session_id, width, height, 1));
    p = video_reply(owner, N2T_OP_SURFACE_CREATE, &len);
    n2t_surface_create surface;
    CHECK(n2t_decode_surface_create(&surface, p, len) == (int)len);
    video_event(owner, N2T_OP_VISIBILITY_EVENT, false);
    a.session = room.session_id;
    a.root = surface.surface_id;
    SDL_Surface *target = SDL_CreateSurface(width, height + N2T_GUI_ORIGIN_HEIGHT, SDL_PIXELFORMAT_RGBA32);
    CHECK(target && (a.sdl = SDL_CreateSoftwareRenderer(target)));
    a.renderer = n2t_gui_renderer_create(a.sdl, NULL, 16, NULL);
    CHECK(a.renderer && !n2t_client_session_attach(a.client, a.session, false));
    if (production) {
        a.clipboard.host_changed = true;
        CHECK(SDL_AppEvent(&a, &(SDL_Event){.type = SDL_EVENT_WINDOW_FOCUS_GAINED}) == SDL_APP_CONTINUE);
    } else CHECK(!n2t_client_send_focus(a.client, a.root, true));
    CHECK(!n2t_client_flush(a.client, 1000));
    video_event(owner, N2T_OP_VISIBILITY_EVENT, true);
    video_event(owner, N2T_OP_FOCUS_EVENT, true);
    if (benchmark) benchmark_video(owner, &a, target);
    else check_video(owner, &a, target);
    CHECK(!leave(&a) && !n2t_client_flush(a.client, 1000));
    video_event(owner, N2T_OP_FOCUS_EVENT, false);
    video_event(owner, N2T_OP_VISIBILITY_EVENT, false);
    n2t_server_stop(s);
    CHECK(!pthread_join(thread, NULL));
    n2t_server_destroy(s);
    n2t_client_destroy(owner);
    n2t_client_destroy(a.client);
    n2t_gui_renderer_destroy(a.renderer);
    SDL_DestroyRenderer(a.sdl);
    SDL_DestroySurface(target);
    viewer_caps = 0;
}

static int finish_encode(n2t_video *encoder, const void **packet, size_t *bytes)
{
    Uint64 end = SDL_GetTicks() + 5000;
    int rc;
    while (!(rc = n2t_video_finish(encoder, packet, bytes))) {
        CHECK(SDL_GetTicks() < end);
        SDL_Delay(1);
    }
    return rc;
}

static void test_video(SDL_Renderer *gpu)
{
    CHECK(n2t_video_available());
    n2t_transport *viewer, *server;
    CHECK(!n2t_transport_socketpair(&viewer, &server));
    int fd = n2t_transport_get_fd(server);
    app a = {.client = n2t_client_from_transport(viewer), .ready = true, .root = ROOT,
             .cfg.connect_uri = "ssh://dev", .origin = n2t_origin_parse("ssh://dev", false)};
    CHECK(a.client);
    viewer_caps = VIDEO_CAPS | N2T_CAP_H264;
    uint8_t buf[65536], rgba[WIDTH * HEIGHT * 4];
    n2t_hello_ack hello = {N2T_MAGIC_U32, N2T_VERSION_MAJOR, N2T_VERSION_MINOR, viewer_caps,
                           N2T_CLIENT_ROLE_VIEWER, 1};
    video_message(fd, N2T_OP_HELLO_ACK, 0, buf, n2t_encode_hello_ack(buf, sizeof buf, &hello));
    n2t_capabilities caps = {viewer_caps, sizeof buf};
    video_message(fd, N2T_OP_CAPABILITIES, 0, buf, n2t_encode_capabilities(buf, sizeof buf, &caps));
    CHECK(!handshake(&a));
    while (read(fd, buf, sizeof buf) > 0) {}
    SDL_Surface *target = SDL_CreateSurface(WIDTH, HEIGHT + N2T_GUI_ORIGIN_HEIGHT, SDL_PIXELFORMAT_RGBA32);
    CHECK(target && (a.sdl = gpu ? gpu : SDL_CreateSoftwareRenderer(target)));
    a.renderer = n2t_gui_renderer_create(a.sdl, NULL, 16, NULL);
    CHECK(a.renderer && !n2t_gui_renderer_configure(a.renderer, ROOT, WIDTH, HEIGHT));
    unsigned formats = n2t_gui_video_formats(a.sdl);
    CHECK(gpu ? (formats & N2T_VIDEO_IYUV) : !formats);
    if (formats & N2T_VIDEO_NV12) {
        uint8_t nv[WIDTH * HEIGHT * 3 / 2];
        memset(nv, 81, WIDTH * HEIGHT);
        for (size_t j = WIDTH * HEIGHT; j < sizeof nv; j += 2) {
            nv[j] = 90;
            nv[j + 1] = 240;
        }
        CHECK(n2t_gui_renderer_commit_yuv(a.renderer, ROOT, N2T_VIDEO_NV12, N2T_VIDEO_BT601_LIMITED,
                                          nv, sizeof nv - 1, "software") == -EINVAL);
        CHECK(n2t_gui_renderer_commit_yuv(a.renderer, ROOT, 3, N2T_VIDEO_BT601_LIMITED,
                                          nv, sizeof nv, "software") == -EINVAL);
        CHECK(n2t_gui_renderer_commit_yuv(a.renderer, ROOT, N2T_VIDEO_NV12, 4,
                                          nv, sizeof nv, "software") == -EINVAL);
        CHECK(!n2t_gui_renderer_commit_yuv(a.renderer, ROOT, N2T_VIDEO_NV12, N2T_VIDEO_BT601_LIMITED,
                                           nv, sizeof nv, "software"));
        SDL_PropertiesID props = SDL_GetRendererProperties(gpu);
        const char *key = SDL_PROP_RENDERER_MAX_TEXTURE_SIZE_NUMBER;
        Sint64 limit = SDL_GetNumberProperty(props, key, 16384);
        CHECK(SDL_SetNumberProperty(props, key, 2));
        CHECK(n2t_gui_renderer_commit_yuv(a.renderer, ROOT, N2T_VIDEO_IYUV, N2T_VIDEO_BT601_LIMITED,
                                          nv, sizeof nv, "software") == -EIO);
        CHECK(SDL_SetNumberProperty(props, key, limit));
        SDL_Surface *red = snapshot(a.renderer, a.sdl);
        uint32_t color = pixel(red, 10, 10);
        CHECK((color >> 24) > 250 && ((color >> 16) & 255) < 5 && ((color >> 8) & 255) < 5);
        SDL_DestroySurface(red);

        /* Verify direct YUV colorspace transitions on the same surface without resizing. */
        memset(nv, 100, WIDTH * HEIGHT);
        for (size_t j = WIDTH * HEIGHT; j < sizeof nv; j += 2) {
            nv[j] = 90;
            nv[j + 1] = 200;
        }
        const unsigned cs_cases[][4] = {
            {N2T_VIDEO_BT601_LIMITED, 213, 54, 21},
            {N2T_VIDEO_BT709_LIMITED, 227, 68, 18},
            {N2T_VIDEO_BT709_FULL, 213, 73, 29},
            {N2T_VIDEO_BT601_LIMITED, 213, 54, 21},
        };
        for (size_t c = 0; c < SDL_arraysize(cs_cases); ++c) {
            CHECK(!n2t_gui_renderer_commit_yuv(a.renderer, ROOT, N2T_VIDEO_NV12, cs_cases[c][0],
                                               nv, sizeof nv, "software"));
            SDL_Surface *sample = snapshot(a.renderer, a.sdl);
            uint32_t p = pixel(sample, 10, 10);
            int r = (int)((p >> 24) & 255), g = (int)((p >> 16) & 255), b = (int)((p >> 8) & 255);
            CHECK(abs(r - (int)cs_cases[c][1]) <= 4 && abs(g - (int)cs_cases[c][2]) <= 4 &&
                  abs(b - (int)cs_cases[c][3]) <= 4 && (p & 255) == 255);
            SDL_DestroySurface(sample);
        }
    }
    memset(rgba, 255, sizeof rgba);
    if (gpu)
        for (size_t j = 0; j < sizeof rgba; j += 4) rgba[j + 1] = rgba[j + 2] = 0;
    n2t_video *encoder = n2t_video_start();
    CHECK(encoder && !n2t_video_encode(encoder, WIDTH, HEIGHT, N2T_PIXEL_FORMAT_RGBA8, rgba, sizeof rgba));
    const void *packet;
    size_t bytes;
    int rc;
    rc = finish_encode(encoder, &packet, &bytes);
    CHECK(rc == 1);
    for (int i = -2; i < 3; ++i) {
        if (i == -2) {
            uint8_t layer[40], node[44];
            CHECK(n2t_encode_desktop_layer(layer, 40,
                &(n2t_desktop_layer){1, ROOT, 0, 0, 80, 48, 0, 0, 80, 48}) == 40);
            CHECK(n2t_encode_desktop_node(node, 44,
                &(n2t_desktop_node){ROOT, 1, 0, 0, 0, WIDTH, HEIGHT, WIDTH, HEIGHT, 1}) == 44);
            CHECK(!n2t_gui_renderer_scene(a.renderer, (n2t_desktop_scene){
                1, 1, WIDTH, HEIGHT, 1, {layer, 40}, {node, 44}}));
            a.desktop = true;
            a.revision = 1;
            a.root = 0;
        }
        uint64_t seq = i < 0 ? 6 : i ? 8 : 7;
        if (i < 2) {
            if (i == 1) {
                /* A decodable P with the wrong base must never be acknowledged. */
                CHECK(!n2t_video_encode_frame(encoder, WIDTH, HEIGHT, N2T_PIXEL_FORMAT_RGBA8,
                                               rgba, sizeof rgba, 1));
                rc = finish_encode(encoder, &packet, &bytes);
                CHECK(rc == 1 && !n2t_video_is_idr(encoder));
                expected_video_base = 6;
            }
            n2t_h264_frame m = {seq, expected_video_base, WIDTH, HEIGHT, {packet, bytes}};
            int len = n2t_encode_h264_frame(buf, sizeof buf, &m);
            CHECK(len > 0);
            n2t_header h = {.opcode = N2T_OP_H264_FRAME, .target_id = TILES};
            int none = -1;
            CHECK(dispatch(&a, h, buf, len, &none) == -EPROTO);
            h.target_id = ROOT;
            if (i == -2) {
                a.detached = true;
                CHECK(!dispatch(&a, h, buf, len, &none));
                CHECK(!a.decoder && !a.video_stream && !a.video.sequence);
                a.detached = false;
            }
            m.width -= 2;
            CHECK(n2t_encode_h264_frame(buf, sizeof buf, &m) == len);
            CHECK(dispatch(&a, h, buf, len, &none) == -EPROTO);
            m.width += 2;
            CHECK(n2t_encode_h264_frame(buf, sizeof buf, &m) == len);
            h.flags = N2T_FLAG_COMPRESSED_LZ4;
            CHECK(dispatch(&a, h, buf, len, &none) == -EPROTO);
            video_message(fd, N2T_OP_H264_FRAME, ROOT, buf, len);
            CHECK(SDL_AppIterate(&a) == SDL_APP_CONTINUE && a.video_stream == ROOT);
            Uint64 deadline = SDL_GetTicks() + 5000;
            while (i <= 0 && !a.video_pixels) {
                CHECK(SDL_AppIterate(&a) == SDL_APP_CONTINUE && SDL_GetTicks() < deadline);
                SDL_Delay(1);
            }
            if (!i) CHECK(n2t_video_upload_format(a.decoder) == (gpu ? N2T_VIDEO_IYUV : 0));
            CHECK(read(fd, buf, sizeof buf) < 0 && errno == EAGAIN);
            n2t_header pong = {.opcode = N2T_OP_PONG};
            a.stats.sent = 42;
            CHECK(n2t_encode_pong(buf, sizeof buf, &(n2t_pong){~a.stats.sent}) == 8);
            CHECK(!dispatch(&a, pong, buf, 8, &none) && !a.stats.sent && a.video_stream == ROOT);
            h.opcode = N2T_OP_FRAME_COMMIT;
            h.flags = N2T_FLAG_END_OF_FRAME;
            n2t_frame_commit wrong = {seq + 1};
            CHECK(n2t_encode_frame_commit(buf, sizeof buf, &wrong) == 8);
            CHECK(dispatch(&a, h, buf, 8, &none) == -EPROTO);
        } else {
            memset(rgba, 255, sizeof rgba);
            for (size_t j = 0; j < sizeof rgba; j += 4) rgba[j] = 0;
            n2t_raster_tile t = {.w = WIDTH, .h = HEIGHT, .stride = WIDTH * 4,
                .format = N2T_PIXEL_FORMAT_RGBA8, .pixels = {rgba, sizeof rgba}};
            video_message(fd, N2T_OP_RASTER_TILE, ROOT, buf, n2t_encode_raster_tile(buf, sizeof buf, &t));
        }
        fail_scaled = i == -2;
        fail_present = i == -1;
        n2t_frame_commit commit = {seq};
        video_message(fd, N2T_OP_FRAME_COMMIT, ROOT, buf, n2t_encode_frame_commit(buf, sizeof buf, &commit));
        Uint64 end = SDL_GetTicks() + 5000;
        ssize_t n;
        do {
            bool pending = a.video_commit;
            int before = delays;
            CHECK(SDL_AppIterate(&a) == SDL_APP_CONTINUE && SDL_GetTicks() < end);
            if (pending && !a.video_stream) CHECK(delays == before);
            n = read(fd, buf, sizeof buf);
            if (n < 0) { CHECK(errno == EAGAIN); SDL_Delay(1); }
        } while (n < 0);
        n2t_header h;
        CHECK(n > 0 && n2t_decode_header(&h, buf, n) == N2T_HEADER_SIZE && h.target_id == ROOT);
        CHECK(n == N2T_HEADER_SIZE + h.payload_len && !h.flags);
        if (i < 0 || i == 1) {
            n2t_h264_failed fail;
            CHECK(h.opcode == N2T_OP_H264_FAILED &&
                  n2t_decode_h264_failed(&fail, buf + N2T_HEADER_SIZE, h.payload_len) == 16);
            CHECK(fail.sequence == seq && fail.width == WIDTH && fail.height == HEIGHT);
        } else {
            n2t_frame_ack ack;
            CHECK(h.opcode == N2T_OP_FRAME_ACK &&
                  n2t_decode_frame_ack(&ack, buf + N2T_HEADER_SIZE, h.payload_len) == 12);
            CHECK(ack.sequence == seq && ack.max_in_flight == 2);
        }
        if (i < 0) {
            CHECK(!fail_scaled && !fail_present);
            a.desktop = false;
            a.root = ROOT;
            CHECK(!present(&a));
            n2t_gui_stats stats = {.fps = "FPS"};
            CHECK(!n2t_gui_renderer_viewer(a.renderer, ROOT, 0, WIDTH, HEIGHT, NULL, &a.origin, &stats, NULL));
            CHECK(!*stats.path && !*stats.decoder);
            SDL_Surface *frame = snapshot(a.renderer, a.sdl);
            CHECK((pixel(frame, WIDTH / 2, HEIGHT / 2) >> 24) < 245);
            SDL_DestroySurface(frame);
            continue;
        }
        if (!i) {
            SDL_Surface *before = snapshot(a.renderer, a.sdl);
            CHECK(SDL_AppEvent(&a, &(SDL_Event){.type = SDL_EVENT_RENDER_DEVICE_RESET}) == SDL_APP_CONTINUE);
            SDL_Surface *after = snapshot(a.renderer, a.sdl);
            expect_pixel(after, WIDTH / 2, HEIGHT / 2, pixel(before, WIDTH / 2, HEIGHT / 2));
            SDL_DestroySurface(after);
            SDL_DestroySurface(before);
            a.dirty = false;
            CHECK(read(fd, buf, sizeof buf) < 0 && errno == EAGAIN);
        }
        if (!i && !gpu) {
            /* Reuse the half-size desktop scene after the native frame was ACKed. */
            a.desktop = true;
            a.root = 0;
            fail_scaled = true;
            CHECK(!present(&a) && !fail_scaled);
            CHECK(read(fd, buf, sizeof buf) < 0 && errno == EAGAIN);
            CHECK(n2t_gui_renderer_retry_scaled(a.renderer) && !a.dirty);
            a.next_upload = 0;
            CHECK(SDL_AppIterate(&a) == SDL_APP_CONTINUE);
            CHECK(!n2t_gui_renderer_retry_scaled(a.renderer));
            expect_pixel(target, WIDTH / 4, HEIGHT / 4 + N2T_GUI_ORIGIN_HEIGHT, 0xffffffff);
            CHECK(read(fd, buf, sizeof buf) < 0 && errno == EAGAIN);
            a.desktop = false;
            a.root = ROOT;
            CHECK(!present(&a));
        }
        if (gpu) {
            SDL_Surface *frame = snapshot(a.renderer, a.sdl);
            if (i == 2) expect_pixel(frame, WIDTH / 2, HEIGHT / 2, 0x00ffffff);
            else {
                uint32_t color = pixel(frame, WIDTH / 2, HEIGHT / 2);
                CHECK((color >> 24) > 245 && ((color >> 16) & 255) < 10 && ((color >> 8) & 255) < 10);
            }
            SDL_DestroySurface(frame);
        } else expect_pixel(target, WIDTH / 2, HEIGHT / 2 + N2T_GUI_ORIGIN_HEIGHT,
                            i == 2 ? 0x00ffffff : 0xffffffff);
        n2t_gui_stats stats = {.fps = "FPS"};
        CHECK(!n2t_gui_renderer_viewer(a.renderer, ROOT, 0, WIDTH, HEIGHT, NULL, &a.origin, &stats, NULL));
        CHECK(!strcmp(stats.source, "Src   160x96"));
        if (i == 2) CHECK(!strcmp(stats.path, "Raster tiles") && !*stats.decoder);
        else {
            CHECK(!strncmp(stats.path, "H.264 ", 6) && !strcmp(stats.decoder, "Decode software"));
            if (!gpu) CHECK(!strcmp(stats.path, "H.264 RGBA"));
            CHECK(!present(&a)); /* Restore the unoccluded frame for the next pixel check. */
        }
    }

    /* Force a full retry of a partial update after the cyan exact repair. */
    uint8_t red[] = {255, 0, 0, 255};
    n2t_raster_tile tile = {.w = 1, .h = 1, .stride = 4, .format = N2T_PIXEL_FORMAT_RGBA8,
                            .pixels = {red, sizeof red}};
    SDL_PropertiesID props = SDL_GetRendererProperties(a.sdl);
    const char *key = SDL_PROP_RENDERER_MAX_TEXTURE_SIZE_NUMBER;
    Sint64 limit = SDL_GetNumberProperty(props, key, 16384);
    CHECK(!n2t_gui_renderer_apply_raster_tile(a.renderer, ROOT, 0, &tile));
    CHECK(SDL_SetNumberProperty(props, key, 2));
    CHECK(!n2t_gui_renderer_commit_frame(a.renderer, ROOT));
    CHECK(SDL_SetNumberProperty(props, key, limit));
    CHECK(n2t_gui_renderer_retry_uploads(a.renderer));
    SDL_Surface *shot = snapshot(a.renderer, a.sdl);
    expect_pixel(shot, 0, 0, 0xff0000ff);
    expect_pixel(shot, 1, 0, 0x00ffffff);
    SDL_DestroySurface(shot);

    tile.x = 2;
    CHECK(!n2t_gui_renderer_apply_raster_tile(a.renderer, ROOT, 0, &tile));
    CHECK(!n2t_gui_renderer_commit_frame(a.renderer, ROOT));
    shot = snapshot(a.renderer, a.sdl);
    expect_pixel(shot, 1, 0, 0x00ffffff);
    expect_pixel(shot, 2, 0, 0xff0000ff);
    SDL_DestroySurface(shot);

    /* Video supersedes a queued repair, but failed video cannot be retried. */
    tile.x = 1;
    CHECK(!n2t_gui_renderer_apply_raster_tile(a.renderer, ROOT, 0, &tile));
    CHECK(SDL_SetNumberProperty(props, key, 2));
    CHECK(!n2t_gui_renderer_commit_frame(a.renderer, ROOT));
    CHECK(SDL_SetNumberProperty(props, key, limit));
    CHECK(!n2t_gui_renderer_commit_video(a.renderer, ROOT, rgba, "software"));
    memset(rgba, 255, sizeof rgba);
    CHECK(!n2t_gui_renderer_retry_uploads(a.renderer));
    CHECK(SDL_SetNumberProperty(props, key, 2));
    CHECK(n2t_gui_renderer_commit_video(a.renderer, ROOT, rgba, "software") == -EIO);
    CHECK(SDL_SetNumberProperty(props, key, limit));
    CHECK(!n2t_gui_renderer_retry_uploads(a.renderer));
    CHECK(!n2t_gui_renderer_commit_frame(a.renderer, ROOT));
    shot = snapshot(a.renderer, a.sdl);
    expect_pixel(shot, 0, 0, 0x00ffffff);
    expect_pixel(shot, 1, 0, 0x00ffffff);
    SDL_DestroySurface(shot);

    /* Minimized or collapsed windows must acknowledge valid video frames instead of
     * reporting H264_FAILED, while a genuine output query error still fails. */
    for (int step = 0; step < 4; ++step) {
        uint64_t seq = 10 + (uint64_t)step;
        uint64_t base = step ? seq - 1 : 0;
        for (size_t j = 0; j < sizeof rgba; j += 4) {
            rgba[j] = step == 2 ? 255 : 0;
            rgba[j + 1] = 255;
            rgba[j + 2] = 0;
            rgba[j + 3] = 255;
        }
        CHECK(!n2t_video_encode_frame(encoder, WIDTH, HEIGHT, N2T_PIXEL_FORMAT_RGBA8,
                                      rgba, sizeof rgba, step != 0));
        rc = finish_encode(encoder, &packet, &bytes);
        CHECK(rc == 1 && n2t_video_is_idr(encoder) == (step == 0));
        expected_video_base = base;
        output_override = step == 3 ? -1 : 1;
        output_w = step == 0 ? 0 : WIDTH;
        fail_present = minimized = step == 2;
        output_h = minimized ? HEIGHT + N2T_GUI_ORIGIN_HEIGHT : step == 0 ? 0 : N2T_GUI_ORIGIN_HEIGHT;
        a.stats.enabled = step < 3;
        a.stats.sent = a.stats.start = SDL_GetTicksNS();
        a.stats.frames = 0;
        n2t_h264_frame m = {seq, base, WIDTH, HEIGHT, {packet, bytes}};
        int mlen = n2t_encode_h264_frame(buf, sizeof buf, &m);
        CHECK(mlen > 0);
        video_message(fd, N2T_OP_H264_FRAME, ROOT, buf, mlen);
        n2t_frame_commit c = {seq};
        video_message(fd, N2T_OP_FRAME_COMMIT, ROOT, buf, n2t_encode_frame_commit(buf, sizeof buf, &c));
        Uint64 end = SDL_GetTicks() + 5000;
        ssize_t n;
        do {
            CHECK(SDL_AppIterate(&a) == SDL_APP_CONTINUE && SDL_GetTicks() < end);
            n = read(fd, buf, sizeof buf);
            if (n < 0) { CHECK(errno == EAGAIN); SDL_Delay(1); }
        } while (n < 0);
        n2t_header rh;
        CHECK(n > 0 && n2t_decode_header(&rh, buf, n) == N2T_HEADER_SIZE && rh.target_id == ROOT);
        CHECK(n == N2T_HEADER_SIZE + rh.payload_len && !rh.flags);
        if (step < 3) {
            n2t_frame_ack ack;
            CHECK(rh.opcode == N2T_OP_FRAME_ACK &&
                  n2t_decode_frame_ack(&ack, buf + N2T_HEADER_SIZE, rh.payload_len) == 12);
            CHECK(ack.sequence == seq && ack.max_in_flight == 2);
            CHECK(a.decoder && a.decoder_stream == ROOT && !a.stats.frames && !a.stats.pending);
        } else {
            n2t_h264_failed fail;
            CHECK(rh.opcode == N2T_OP_H264_FAILED &&
                  n2t_decode_h264_failed(&fail, buf + N2T_HEADER_SIZE, rh.payload_len) == 16);
            CHECK(fail.sequence == seq && fail.width == WIDTH && fail.height == HEIGHT);
            CHECK(!a.decoder && !a.decoder_stream);
        }
        if (minimized) {
            CHECK(fail_present);
            fail_present = minimized = false;
            a.dirty = false;
            CHECK(SDL_AppEvent(&a, &(SDL_Event){.type = SDL_EVENT_WINDOW_RESTORED}) == SDL_APP_CONTINUE && a.dirty);
            output_override = 0;
            a.stats.enabled = false;
            CHECK(SDL_AppIterate(&a) == SDL_APP_CONTINUE && !a.dirty);
            shot = snapshot(a.renderer, a.sdl);
            uint32_t color = pixel(shot, WIDTH / 2, HEIGHT / 2);
            CHECK((color >> 24) > 230 && ((color >> 16) & 255) > 230 && ((color >> 8) & 255) < 25);
            SDL_DestroySurface(shot);
        }
    }
    output_override = 0;
    a.stats.enabled = false;
    memset(rgba, 255, sizeof rgba);

    CHECK(!n2t_gui_renderer_configure(a.renderer, TILES, WIDTH, HEIGHT));
    expected_video_base = 0;
    CHECK(!n2t_video_encode(encoder, WIDTH, HEIGHT, N2T_PIXEL_FORMAT_RGBA8, rgba, sizeof rgba));
    rc = finish_encode(encoder, &packet, &bytes);
    CHECK(rc == 1 && n2t_video_is_idr(encoder));
    n2t_h264_frame child = {9, 0, WIDTH, HEIGHT, {packet, bytes}};
    int len = n2t_encode_h264_frame(buf, sizeof buf, &child);
    CHECK(len > 0);
    video_message(fd, N2T_OP_H264_FRAME, TILES, buf, len);
    CHECK(SDL_AppIterate(&a) == SDL_APP_CONTINUE && a.video_stream == TILES);
    CHECK(!leave(&a) && !a.video_stream && !a.decoder);
    n2t_frame_commit last = {9};
    video_message(fd, N2T_OP_FRAME_COMMIT, TILES, buf, n2t_encode_frame_commit(buf, sizeof buf, &last));
    video_message(fd, N2T_OP_H264_FRAME, ROOT, buf, n2t_encode_h264_frame(buf, sizeof buf, &child));
    video_message(fd, N2T_OP_FRAME_COMMIT, ROOT, buf, n2t_encode_frame_commit(buf, sizeof buf, &last));
    CHECK(SDL_AppIterate(&a) == SDL_APP_CONTINUE && !a.video_stream && !a.decoder);
    CHECK(!n2t_client_want_write(a.client) && read(fd, buf, sizeof buf) < 0 && errno == EAGAIN);
    video_message(fd, N2T_OP_H264_FRAME, ROOT, buf, n2t_encode_h264_frame(buf, sizeof buf, &child));
    video_message(fd, N2T_OP_PONG, 0, buf, 8);
    size_t size;
    video_reply(a.client, N2T_OP_H264_FRAME, &size);
    n2t_header header;
    const uint8_t *payload;
    int received_fd;
    CHECK(n2t_client_step(a.client, 1000) == 1);
    CHECK(n2t_client_poll_frame(a.client, &header, &payload, &size, &received_fd) == -EPROTO);
    viewer_caps = 0;
    n2t_video_stop(encoder);
    n2t_gui_renderer_destroy(a.renderer);
    SDL_DestroyRenderer(a.sdl);
    SDL_DestroySurface(target);
    n2t_client_destroy(a.client);
    n2t_transport_destroy(server);
}
#endif

#ifdef HAVE_VIDEO_TESTS
static void test_terminal_presents(SDL_Renderer *out)
{
    n2t_transport *viewer, *server;
    CHECK(!n2t_transport_socketpair(&viewer, &server));
    n2t_client *peer = n2t_client_from_transport(server);
    app a = {.client = n2t_client_from_transport(viewer), .root = ROOT, .sdl = out,
             .renderer = n2t_gui_renderer_create(out, NULL, 16, NULL),
             .window = SDL_CreateWindow("test", WIDTH, HEIGHT, SDL_WINDOW_HIDDEN)};
    CHECK(a.window && a.renderer && a.client && peer);
    CHECK(!n2t_gui_renderer_configure(a.renderer, ROOT, WIDTH, HEIGHT));
    n2t_draw_builder b;
    CHECK(!n2t_draw_builder_init(&b));
    for (unsigned i = 1; i <= 9; i++) {
        unsigned before = presents;
        n2t_draw_builder_reset(&b);
        if (i == 2) {
            /* A superseded empty list must not discard the painted target. */
            CHECK(!n2t_client_send_draw_list(peer, ROOT, &b));
            CHECK(!n2t_client_frame_commit(peer, ROOT, 2 * i - 1));
        }
        CHECK(!n2t_draw_builder_clear(&b, &(n2t_draw_clear){0x102030ff}));
        CHECK(!n2t_draw_builder_cell_grid_delta(&b, &(n2t_draw_cell_grid_delta){0, 0, 10, 16, {0}}));
        if (i >= 3)
            CHECK(!n2t_draw_builder_fill_rect(&b, &(n2t_draw_fill_rect){10, 16, 2, 16, 0xffeeccff}));
        CHECK(!n2t_client_send_draw_list(peer, ROOT, &b));
        CHECK(!n2t_client_frame_commit(peer, ROOT, 2 * i) && !n2t_client_flush(peer, 0));
        if (i == 5) CHECK(SDL_AppEvent(&a, &(SDL_Event){.type = SDL_EVENT_WINDOW_EXPOSED}) == SDL_APP_CONTINUE);
        if (i == 6) CHECK(SDL_AppEvent(&a, &(SDL_Event){.window = {
            .type = SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED, .data1 = WIDTH, .data2 = HEIGHT}}) == SDL_APP_CONTINUE);
        if (i == 7) upload_status(&a, "Completed");
        if (i == 8) CHECK(SDL_AppEvent(&a, &(SDL_Event){.type = SDL_EVENT_RENDER_DEVICE_RESET}) == SDL_APP_CONTINUE);
        CHECK(SDL_AppIterate(&a) == SDL_APP_CONTINUE);
        CHECK(presents == before + (i != 2 && i != 4 && i != 9));
        if (i == 2) receive_event(peer, ROOT, N2T_OP_FRAME_ACK);
        n2t_bytes data = receive_event(peer, ROOT, N2T_OP_FRAME_ACK);
        n2t_frame_ack ack;
        CHECK(n2t_decode_frame_ack(&ack, data.data, data.len) == (int)data.len && ack.sequence == 2 * i);
    }
    n2t_draw_builder_free(&b);
    n2t_gui_renderer_destroy(a.renderer);
    SDL_DestroyWindow(a.window);
    n2t_client_destroy(a.client);
    n2t_client_destroy(peer);
}
#endif

static void test_terminal_shift_replay(n2t_gui_renderer *r[2], SDL_Renderer *out)
{
    enum { W = 92, H = 88, X = 3, Y = 4, CW = 12, CH = 10, ROWS = 8 };
    const int top[] = {20, 21, 20, 19, 21, 19, 20, 21, 22, 22, 23,
                       24, 25, 26, 25, 24, 23, 24, 23, 24, 25};
    const uint32_t bg = 0x223344ff, fg = 0xaaffeeff;
    n2t_draw_builder b;
    CHECK(!n2t_draw_builder_init(&b));
    for (int ref = 0; ref < 2; ref++) {
        n2t_gui_renderer_reset(r[ref]);
        CHECK(!n2t_gui_renderer_configure(r[ref], ROOT, W, H));
    }
    for (unsigned frame = 0; frame < SDL_arraysize(top); frame++) {
        n2t_draw_builder_reset(&b);
        CHECK(!n2t_draw_builder_clear(&b, &(n2t_draw_clear){bg}));
        uint8_t bytes[ROWS * 5 * 24];
        unsigned len = 0;
        for (int row = 0; row < ROWS; row++) {
            char marker = 'A' + (top[frame] + row) % 26;
            n2t_cell cells[] = {
                {.row = row, .col = 0, .bg = bg, .fg = fg, .grapheme = {&marker, 1}},
                {.row = row, .col = 2, .bg = bg, .fg = fg, .grapheme = {"中", 3}},
                {.row = row, .col = 3, .bg = bg, .fg = 0xffaa3399, .grapheme = {"x", 1}},
                {.row = row, .col = 4, .bg = 0x776655ff, .fg = fg, .grapheme = {"e\xcc\x81", 3},
                 .style = N2T_CELL_STYLE_BOLD | N2T_CELL_STYLE_UNDERLINE},
                {.row = row, .col = 5, .bg = bg, .fg = fg, .grapheme = {"─", 3}},
            };
            for (unsigned i = 0; i < SDL_arraysize(cells); i++) {
                int n = n2t_encode_cell(bytes + len, sizeof bytes - len, &cells[i]);
                CHECK(n > 0);
                len += n;
            }
        }
        CHECK(!n2t_draw_builder_cell_grid_delta(&b, &(n2t_draw_cell_grid_delta){X, Y, CW, CH, {bytes, len}}));
        CHECK(!n2t_draw_builder_fill_rect(&b, &(n2t_draw_fill_rect){X + CW, Y + (frame + 2) % ROWS * CH, 2, CH, fg}));
        if (frame == 9)
            CHECK(!n2t_draw_builder_fill_rect(&b, &(n2t_draw_fill_rect){X, Y, 60, CH, 0x55667766}));
        for (int ref = 0; ref < 2; ref++) {
            if (ref) CHECK(!n2t_draw_builder_fill_rect(&b, &(n2t_draw_fill_rect){0, 0, 1, 1, 0}));
            n2t_bytes list;
            CHECK(!n2t_draw_builder_finish(&b, &list));
            CHECK(!n2t_gui_renderer_stage_draw_list(r[ref], ROOT, list.data, list.len));
            CHECK(!n2t_gui_renderer_commit_frame(r[ref], ROOT));
        }
        if (frame == 6 || frame == 11 || frame == 12 || frame == 14 || frame == 15 ||
            frame == 17) continue;
        if (frame == 19) reset_event(r[0], SDL_EVENT_RENDER_TARGETS_RESET);
        if (frame == 20) reset_event(r[0], SDL_EVENT_RENDER_DEVICE_RESET);
        SDL_Surface *images[2];
        for (int ref = 0; ref < 2; ref++) {
#ifdef HAVE_VIDEO_TESTS
            fail_atlas = ref;
            if (!ref && frame == 1) fail_scaled = true;
            unsigned before = target_creations;
#endif
            if (frame >= 3 && frame % 2)
                CHECK(!n2t_gui_renderer_fixed(r[ref], ROOT, (SDL_Rect){4, 2, 120, 90}, W, H));
            else
                CHECK(!n2t_gui_renderer_render_only(r[ref], ROOT, W, H));
#ifdef HAVE_VIDEO_TESTS
            fail_atlas = false;
            CHECK(!fail_scaled);
            /* Frame 10 has one target. The net +3 shift needs a second for the copy. */
            if (!ref && frame == 13) CHECK(target_creations == before + 1);
            if (!ref && frame == 19) CHECK(target_creations == before + 2); /* Canvas and grid. */
            if (!ref && frame == 20) CHECK(target_creations == before + 1);
#endif
            images[ref] = SDL_RenderReadPixels(out, NULL);
            CHECK(images[ref]);
        }
        for (int y = 0; y < HEIGHT; y++)
            for (int x = 0; x < WIDTH; x++)
                expect_pixel(images[0], x, y, pixel(images[1], x, y));
        SDL_DestroySurface(images[0]);
        SDL_DestroySurface(images[1]);
    }
    n2t_draw_builder_free(&b);
}

static void test_terminal_cache_eviction(n2t_gui_renderer *r, n2t_gui_renderer *ref, SDL_Renderer *out)
{
    enum { COLS = 257, ROWS = 5, CW = 7, CH = 14, W = COLS * CW, H = ROWS * CH };
    uint8_t bytes[COLS * ROWS * 20];
    unsigned len = 0;
    /* Revisit the first row after more distinct keys than the 1024 glyph slots. */
    for (int i = 0; i < COLS * ROWS; ++i) {
        int key = i % (4 * COLS);
        char text[] = {'A' + key / 64, '!' + key % 64};
        n2t_cell cell = {.row = i / COLS, .col = i % COLS, .fg = 0xffeeddff,
                         .bg = key % 2 ? 0x123456ff : 0x334455ff, .grapheme = {text, 2}};
        if (key == COLS - 1) cell.grapheme = (n2t_string){" ", 1};
        int n = n2t_encode_cell(bytes + len, sizeof bytes - len, &cell);
        CHECK(n > 0);
        len += n;
    }
    n2t_gui_renderer_reset(r);
    CHECK(!n2t_gui_renderer_configure(r, ROOT, W, H));
    n2t_draw_builder b;
    CHECK(!n2t_draw_builder_init(&b));
    CHECK(!n2t_draw_builder_clear(&b, &(n2t_draw_clear){0x102030ff}));
    CHECK(!n2t_draw_builder_cell_grid_delta(&b, &(n2t_draw_cell_grid_delta){0, 0, CW, CH, {bytes, len}}));
    n2t_bytes list;
    CHECK(!n2t_draw_builder_finish(&b, &list));
    CHECK(!n2t_gui_renderer_apply_draw_list(r, ROOT, list.data, list.len));
    CHECK(!n2t_draw_builder_fill_rect(&b, &(n2t_draw_fill_rect){0, 0, 1, 1, 0}));
    submit(ref, ROOT, &b);
    n2t_draw_builder_free(&b);

    SDL_Texture *target = SDL_CreateTexture(out, SDL_PIXELFORMAT_RGBA32, SDL_TEXTUREACCESS_TARGET, W, H);
    CHECK(target && SDL_SetRenderTarget(out, target));
    reset_event(r, SDL_EVENT_RENDER_DEVICE_RESET);
#ifdef HAVE_VIDEO_TESTS
    unsigned before = atlas_creations;
#endif
    CHECK(!n2t_gui_renderer_render_only(r, ROOT, W, H));
    SDL_Surface *image = SDL_RenderReadPixels(out, NULL);
#ifdef HAVE_VIDEO_TESTS
    CHECK(atlas_creations >= before + 2);
    fail_atlas = true;
#endif
    CHECK(!n2t_gui_renderer_render_only(ref, ROOT, W, H));
    SDL_Surface *generic = SDL_RenderReadPixels(out, NULL);
#ifdef HAVE_VIDEO_TESTS
    fail_atlas = false;
#endif
    CHECK(image && generic && SDL_SetRenderTarget(out, NULL));
    for (int y = 0; y < H; ++y)
        for (int x = 0; x < W; ++x)
            expect_pixel(image, x, y, pixel(generic, x, y));
    SDL_DestroySurface(generic);
    SDL_DestroyTexture(target);
    bool ink = false;
    for (int y = 0; y < CH; ++y)
        for (int x = 0; x < W; ++x) {
            expect_pixel(image, x, H - CH + y, pixel(image, x, y));
            ink |= pixel(image, x, y) != (x / CW % 2 ? 0x123456ff : 0x334455ff);
        }
    CHECK(ink);
    expect_pixel(image, W - 1, 0, 0x334455ff);
    SDL_DestroySurface(image);
}

static void test_terminal_damage_replay(SDL_Renderer *out)
{
    n2t_gui_renderer *r[2] = {n2t_gui_renderer_create(out, NULL, 16, NULL),
                             n2t_gui_renderer_create(out, NULL, 16, NULL)};
    CHECK(r[0] && r[1]);
    n2t_draw_builder b;
    CHECK(!n2t_draw_builder_init(&b));
    const uint32_t bg = 0x223344ff, fg = 0xaaffeeff;
    for (unsigned frame = 0; frame < 10; frame++) {
        unsigned w = frame >= 5 ? 80 : 96, h = 60;
        uint8_t layer_bytes[40], node_bytes[44];
        n2t_desktop_layer layer = {1, ROOT, 6, 2, 120, 90, 8, 3, 118, 89};
        n2t_desktop_node node = {ROOT, 1, 0, 0, 0, w, h, w, h, 1};
        CHECK(n2t_encode_desktop_layer(layer_bytes, sizeof layer_bytes, &layer) == sizeof layer_bytes);
        CHECK(n2t_encode_desktop_node(node_bytes, sizeof node_bytes, &node) == sizeof node_bytes);
        for (int ref = 0; ref < 2; ref++) {
            if (frame == 7 || frame == 9) n2t_gui_renderer_reset(r[ref]);
            CHECK(!n2t_gui_renderer_scene(r[ref], (n2t_desktop_scene){
                      1, 1, WIDTH, HEIGHT, 1, {layer_bytes, sizeof layer_bytes},
                      {node_bytes, sizeof node_bytes}}));
            if (frame == 6) {
                n2t_theme theme = n2t_theme_gogh();
                theme.bg = 0x112233ff;
                CHECK(!n2t_gui_renderer_reload_look(r[ref], NULL, 14, &theme));
            }
            if (frame == 8) {
                uint8_t rgba[] = {255, 0, 0, 255};
                n2t_raster_tile tile = {.w = 1, .h = 1, .stride = 4, .format = N2T_PIXEL_FORMAT_RGBA8,
                                        .pixels = {rgba, sizeof rgba}};
                CHECK(!n2t_gui_renderer_apply_raster_tile(r[ref], ROOT, 0, &tile));
            }
            n2t_draw_builder_reset(&b);
            CHECK(!n2t_draw_builder_clear(&b, &(n2t_draw_clear){frame == 8 ? 0 : bg}));
            n2t_cell cells[] = {
                {.row = 0, .col = 0, .bg = fg, .fg = bg, .grapheme = {"M", 1}},
                {.row = 1, .col = 1, .bg = bg, .fg = fg, .grapheme = {"中", 3}},
                {.row = 2, .col = 2, .bg = frame >= 3 ? fg : bg, .fg = frame >= 3 ? bg : fg,
                 .grapheme = {"e\xcc\x81", 3}},
            };
            uint8_t bytes[128];
            unsigned len = 0;
            for (unsigned i = frame ? 1 : 0; i < SDL_arraysize(cells); i++) {
                int n = n2t_encode_cell(bytes + len, sizeof bytes - len, &cells[i]);
                CHECK(n > 0);
                len += n;
            }
            CHECK(!n2t_draw_builder_cell_grid_delta(&b, &(n2t_draw_cell_grid_delta){
                      0, 0, 10, 20, {bytes, len}}));
            CHECK(!n2t_draw_builder_fill_rect(&b, &(n2t_draw_fill_rect){10, frame % 3 * 20, 2, 20, fg}));
            if (frame == 4)
                CHECK(!n2t_draw_builder_fill_rect(&b, &(n2t_draw_fill_rect){0, 20, 40, 20, 0xfedcba55}));
            if (ref)
                CHECK(!n2t_draw_builder_fill_rect(&b, &(n2t_draw_fill_rect){0, 0, 1, 1, 0}));
            n2t_bytes list;
            CHECK(!n2t_draw_builder_finish(&b, &list));
            CHECK(!n2t_gui_renderer_stage_draw_list(r[ref], ROOT, list.data, list.len));
            CHECK(!n2t_gui_renderer_commit_frame(r[ref], ROOT));
        }
        for (int mode = 0; mode < 3; mode++) {
            SDL_Surface *images[2];
            for (int ref = 0; ref < 2; ref++) {
#ifdef HAVE_VIDEO_TESTS
                fail_atlas = ref;
                if (!ref && !mode && frame == 9) fail_scaled = true;
#endif
                if (mode == 0) CHECK(!n2t_gui_renderer_render_only(r[ref], ROOT, w, h));
                if (mode == 1) CHECK(!n2t_gui_renderer_fixed(r[ref], ROOT, (SDL_Rect){4, 2, 120, 90}, w, h));
                if (mode == 2) CHECK(!n2t_gui_renderer_desktop(r[ref]));
#ifdef HAVE_VIDEO_TESTS
                fail_atlas = false;
                CHECK(!fail_scaled);
#endif
                images[ref] = SDL_RenderReadPixels(out, NULL);
                CHECK(images[ref]);
            }
            for (int y = 0; y < HEIGHT; y++)
                for (int x = 0; x < WIDTH; x++)
                    expect_pixel(images[0], x, y, pixel(images[1], x, y));
            SDL_DestroySurface(images[0]);
            SDL_DestroySurface(images[1]);
        }
    }
    test_terminal_shift_replay(r, out);
    test_terminal_cache_eviction(r[0], r[1], out);
#ifdef HAVE_VIDEO_TESTS
    test_terminal_presents(out);
#endif
    n2t_draw_builder_free(&b);
    n2t_gui_renderer_destroy(r[0]);
    n2t_gui_renderer_destroy(r[1]);
}

static void test_render(void)
{
    if (!getenv("SDL_VIDEODRIVER")) CHECK(SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "dummy"));
    CHECK(SDL_Init(SDL_INIT_VIDEO));
    test_callbacks();
    SDL_Surface *target = SDL_CreateSurface(WIDTH, HEIGHT, SDL_PIXELFORMAT_RGBA32);
    CHECK(target);
    SDL_Renderer *out = SDL_CreateSoftwareRenderer(target);
    CHECK(out);
    test_terminal_damage_replay(out);
    test_terminal_styles(out);
    test_shared_grid(out);
    test_font_replacement(out);
    test_cell_edges(out);
    test_graphemes(out);
    test_desktop(out);
    test_viewer_text(out);
    n2t_gui_renderer *r = n2t_gui_renderer_create(out, NULL, 16, NULL);
    CHECK(r);
    n2t_theme theme = n2t_theme_gogh();
    CHECK(n2t_gui_renderer_reload_look(r, NULL, 0.5f, &theme) == -EINVAL);
    CHECK(n2t_gui_renderer_reload_look(r, NULL, 257, &theme) == -EINVAL);
    int cw, ch;
    n2t_gui_renderer_cell_size(r, &cw, &ch);
    CHECK(cw > 0 && ch > 0 && cw <= ch);
#ifdef N2T_HAVE_FONTCONFIG
    test_collection_face();
    {
        n2t_theme th = n2t_theme_gogh();
        CHECK(n2t_gui_renderer_reload_look(r, "monospace", 20, &th) == 0);
        CHECK(n2t_gui_renderer_reload_look(r, "/nonexistent/n2t-missing.ttf", 20, &th) == -ENOENT);
        CHECK(n2t_gui_renderer_reload_look(r, NULL, 16, &th) == 0);
    }
#endif
    draw_lists(r);
    upload_tiles(r);
    int fd = upload_shared_surface(r);
    const n2t_compose_embed layers[] = {
        {TILES, 4, 64, 12, 12, 0}, {SHARED, 24, 64, 8, 8, 0},
        {FRONT, 112, 40, 32, 32, 2}, {BACK, 96, 32, 40, 32, 1}
    };
    for (size_t i = 0; i < SDL_arraysize(layers); ++i)
        CHECK(n2t_gui_renderer_apply_compose_embed(r, ROOT, &layers[i]) == 0);
    n2t_cursor_presence cursor = {.client_id = 9, .visible = 1, .x = 120, .y = 48,
                                  .color = N2T_GOGH_BASE0E};
    CHECK(n2t_gui_renderer_apply_cursor_presence(r, ROOT, &cursor) == 0);

    SDL_Rect rect = n2t_gui_fit_canvas(WIDTH, HEIGHT, 64, 48);
    CHECK(SDL_SetRenderDrawColor(out, 10, 20, 30, 255));
    CHECK(!n2t_gui_renderer_fixed(r, ROOT, rect, 64, 48));
    SDL_Color restored;
    CHECK(SDL_GetRenderDrawColor(out, &restored.r, &restored.g, &restored.b, &restored.a));
    CHECK(restored.r == 10 && restored.g == 20 && restored.b == 30 && restored.a == 255);
    SDL_Surface *s = SDL_RenderReadPixels(out, NULL);
    CHECK(s);
    expect_pixel(s, 15, 22, N2T_GOGH_BASE00);
    expect_pixel(s, 16, 22, N2T_GOGH_BASE01);
    expect_pixel(s, 38, 22, N2T_GOGH_BASE08);
    expect_pixel(s, 76, 20, N2T_GOGH_BASE09);
    expect_pixel(s, 144, 22, N2T_GOGH_BASE00);
    SDL_DestroySurface(s);

    /* A fixed frame must leave the following unscaled frame at native coordinates. */
    s = snapshot(r, out);
    expect_pixel(s, 0, 0, N2T_GOGH_BASE01);
    expect_pixel(s, 7, 8, N2T_GOGH_BASE01);
    expect_pixel(s, 8, 8, N2T_GOGH_BASE08);
    expect_pixel(s, 15, 15, N2T_GOGH_BASE08);
    expect_pixel(s, 15, 16, N2T_GOGH_BASE01);
    expect_pixel(s, 25, 5, N2T_GOGH_BASE09);
    expect_pixel(s, 48, 4, N2T_GOGH_BASE01);
    expect_pixel(s, 58, 14, N2T_GOGH_BASE0A);
    expect_pixel(s, 80, 8, N2T_GOGH_BASE0B);
    expect_pixel(s, 80, 15, N2T_GOGH_BASE0B);
    expect_pixel(s, 85, 23, N2T_GOGH_BASE0B);
    expect_pixel(s, 5, 54, N2T_GOGH_BASE07);
    expect_pixel(s, 21, 44, N2T_GOGH_BASE07);
    expect_pixel(s, 21, 45, N2T_GOGH_BASE0F);
    /* Font metrics vary across systems. Require visible ink in the run. */
    bool ink = false;
    for (int y = 32; y < 60; ++y)
        for (int x = 48; x < 88; ++x)
            ink |= pixel(s, x, y) != N2T_GOGH_BASE01;
    CHECK(ink);
    for (int row = 0; row < 3; ++row)
        for (int col = 0; col < 3; ++col)
            expect_pixel(s, 6 + 4 * col, 66 + 4 * row, 0x102030FFu + (row << 24) + (col << 16));
    expect_pixel(s, 27, 68, 0x4172BCFF);
    expect_pixel(s, 26, 68, N2T_GOGH_BASE01);
    expect_pixel(s, 100, 36, N2T_GOGH_BASE0C);
    expect_pixel(s, 114, 42, N2T_GOGH_BASE0D);
    expect_pixel(s, 144, 42, N2T_GOGH_BASE01);
    expect_pixel(s, 122, 52, N2T_GOGH_BASE0E);
    SDL_DestroySurface(s);

    cursor.visible = 0;
    CHECK(n2t_gui_renderer_apply_cursor_presence(r, ROOT, &cursor) == 0);
    s = snapshot(r, out);
    expect_pixel(s, 122, 52, N2T_GOGH_BASE0D);
    SDL_DestroySurface(s);
    CHECK(n2t_gui_renderer_remove_surface(r, FRONT) == 0);
    CHECK(n2t_gui_renderer_remove_surface(r, SHARED) == 0);
    if (fd >= 0) check_closed(fd);
    CHECK(n2t_gui_renderer_apply_compose_remove(r, ROOT, &(n2t_compose_remove){TILES}) == 0);
    s = snapshot(r, out);
    expect_pixel(s, 122, 52, N2T_GOGH_BASE0C);
    expect_pixel(s, 27, 68, N2T_GOGH_BASE01);
    expect_pixel(s, 6, 66, N2T_GOGH_BASE01);
    SDL_DestroySurface(s);
    CHECK(n2t_gui_renderer_remove_surface(r, ROOT) == 0);
    s = snapshot(r, out);
    expect_pixel(s, 25, 5, N2T_GOGH_BASE00);
    SDL_DestroySurface(s);
#ifdef N2T_GUI_GPU_LINK
    test_gpu_recovery(r, out);
#endif
    test_first_upload(r, out);
    test_empty_draw_list(r, out);
    test_retained_raster(r, out);
    test_video_reset(r, out);
    if (HAVE_SNAPSHOTS) test_partial_shm_damage(r, out);
    test_raster_limits(r, out);
    test_zstd_replay(r, out);
    test_retained_draw_lists(r, out);
    test_blank_runs(r, out);
    n2t_gui_renderer_destroy(r);
    SDL_DestroyRenderer(out);
    SDL_DestroySurface(target);
    SDL_Quit();
}

static void test_ws_message(void)
{
    n2t_frame_reader rx;
    CHECK(!n2t_frame_reader_init(&rx, 1024));
    uint8_t data[2 * N2T_HEADER_SIZE] = {0};
    n2t_header h = {.opcode = N2T_OP_SESSION_LIST};
    CHECK(n2t_encode_header(data, sizeof data, &h) == N2T_HEADER_SIZE);
    memcpy(data + N2T_HEADER_SIZE, data, N2T_HEADER_SIZE);
    CHECK(n2t_wasm_ws_message(&rx, data, N2T_HEADER_SIZE - 1) == -EPROTO);
    CHECK(n2t_wasm_ws_message(&rx, data, sizeof data) == -EPROTO);
    CHECK(!n2t_wasm_ws_message(&rx, data, N2T_HEADER_SIZE));
    h.payload_len = 1;
    CHECK(n2t_encode_header(data, sizeof data, &h) == N2T_HEADER_SIZE);
    CHECK(n2t_wasm_ws_message(&rx, data, N2T_HEADER_SIZE) == -EPROTO);
    CHECK(!n2t_wasm_ws_message(&rx, data, N2T_HEADER_SIZE + 1));
    h = (n2t_header){.opcode = N2T_OP_SHM_ATTACH, .flags = N2T_FLAG_HAS_FD};
    CHECK(n2t_encode_header(data, sizeof data, &h) == N2T_HEADER_SIZE);
    CHECK(n2t_wasm_ws_message(&rx, data, N2T_HEADER_SIZE) == -EPROTO);
    h = (n2t_header){.opcode = N2T_OP_DRAW_LIST, .flags = N2T_FLAG_COMPRESSED_ZSTD};
    for (int i = 0; i < 2; i++) {
        CHECK(n2t_encode_header(data, sizeof data, &h) == N2T_HEADER_SIZE);
        CHECK(n2t_wasm_ws_message(&rx, data, N2T_HEADER_SIZE) == -EPROTO);
        h.flags |= N2T_FLAG_ZSTD_PREFIX;
    }
    h = (n2t_header){.opcode = N2T_OP_SESSION_LIST, .flags = N2T_FLAG_END_OF_FRAME};
    CHECK(n2t_encode_header(data, sizeof data, &h) == N2T_HEADER_SIZE);
    CHECK(n2t_wasm_ws_message(&rx, data, N2T_HEADER_SIZE) == -EPROTO);
    h = (n2t_header){.opcode = N2T_OP_FRAME_COMMIT, .target_id = ROOT, .payload_len = 8};
    CHECK(n2t_encode_frame_commit(data + N2T_HEADER_SIZE, 8, &(n2t_frame_commit){1}) == 8);
    CHECK(n2t_encode_header(data, sizeof data, &h) == N2T_HEADER_SIZE);
    CHECK(n2t_wasm_ws_message(&rx, data, N2T_HEADER_SIZE + 8) == -EPROTO);
    CHECK(rx.buf.len == 2 * N2T_HEADER_SIZE + 1);
    h.flags = N2T_FLAG_END_OF_FRAME;
    CHECK(n2t_encode_header(data, sizeof data, &h) == N2T_HEADER_SIZE);
    CHECK(!n2t_wasm_ws_message(&rx, data, N2T_HEADER_SIZE + 8));
    CHECK(rx.buf.len == 3 * N2T_HEADER_SIZE + 9);
    n2t_frame_reader_free(&rx);
}

static void test_pinch_input(void)
{
#if SDL_VERSION_ATLEAST(3, 4, 0)
    SDL_Event ev = {0};
    ev.type = SDL_EVENT_PINCH_UPDATE;
    ev.pinch.scale = 1.15f;
    n2t_gui_mapped_event out;
    CHECK(n2t_gui_translate_event(&ev, 2.0f, NULL, &out));
    CHECK(out.opcode == N2T_OP_SCROLL_EVENT);
    CHECK(out.scroll.modifiers == (N2T_MOD_CTRL | N2T_SCROLL_PINCH_UPDATE));
    CHECK(out.scroll.dy > 0.9f && out.scroll.dy < 1.1f);
    ev.pinch.scale = 1.0f / 1.15f;
    CHECK(n2t_gui_translate_event(&ev, 1.0f, NULL, &out));
    CHECK(out.scroll.modifiers == (N2T_MOD_CTRL | N2T_SCROLL_PINCH_UPDATE));
    CHECK(out.scroll.dy < -0.9f && out.scroll.dy > -1.1f);
    ev.pinch.scale = 1.0f;
    CHECK(!n2t_gui_translate_event(&ev, 1.0f, NULL, &out));
    ev.pinch.scale = 0.0f;
    CHECK(!n2t_gui_translate_event(&ev, 1.0f, NULL, &out));

    float previous = 0;
    for (int samples = 1; samples <= 64; samples *= 8) {
        ev.type = SDL_EVENT_PINCH_BEGIN;
        CHECK(n2t_gui_translate_event(&ev, 1, &previous, &out));
        CHECK(out.scroll.modifiers == (N2T_MOD_CTRL | N2T_SCROLL_PINCH_BEGIN) && !out.scroll.dx && !out.scroll.dy);
        ev.type = SDL_EVENT_PINCH_UPDATE;
        double total = 0;
        for (int i = 1; i <= samples; ++i) {
            ev.pinch.scale = 1 + 0.25f * i / samples;
            CHECK(n2t_gui_translate_event(&ev, 1, &previous, &out));
            CHECK(out.opcode == N2T_OP_SCROLL_EVENT && out.scroll.modifiers == (N2T_MOD_CTRL | N2T_SCROLL_PINCH_UPDATE));
            total += out.scroll.dy;
        }
        CHECK(fabs(total - log(1.25) / log(1.15)) < 1e-6);
        for (int i = 0; i < 100; ++i)
            CHECK(!n2t_gui_translate_event(&ev, 1, &previous, &out));
        const float invalid[] = {0, -1, NAN, INFINITY};
        for (size_t i = 0; i < SDL_arraysize(invalid); ++i) {
            ev.pinch.scale = invalid[i];
            CHECK(!n2t_gui_translate_event(&ev, 1, &previous, &out));
        }
        ev.pinch.scale = 1.125f;
        CHECK(n2t_gui_translate_event(&ev, 1, &previous, &out) && out.scroll.dy < 0);
        total += out.scroll.dy;
        ev.pinch.scale = 1;
        CHECK(n2t_gui_translate_event(&ev, 1, &previous, &out));
        CHECK(fabs(total + out.scroll.dy) < 1e-6);
        ev.type = SDL_EVENT_PINCH_END;
        CHECK(n2t_gui_translate_event(&ev, 1, &previous, &out));
        CHECK(out.scroll.modifiers == (N2T_MOD_CTRL | N2T_SCROLL_PINCH_END) && !out.scroll.dx && !out.scroll.dy);
        ev.type = SDL_EVENT_PINCH_UPDATE;
        ev.pinch.scale = 1.25f;
        CHECK(!n2t_gui_translate_event(&ev, 1, &previous, &out));
    }
    ev.type = SDL_EVENT_PINCH_BEGIN;
    CHECK(n2t_gui_translate_event(&ev, 1, &previous, &out));
    CHECK(out.scroll.modifiers == (N2T_MOD_CTRL | N2T_SCROLL_PINCH_BEGIN) && !out.scroll.dx && !out.scroll.dy);
    ev.type = SDL_EVENT_PINCH_UPDATE;
    CHECK(n2t_gui_translate_event(&ev, 1, &previous, &out));
    SDL_Event wheel = {.wheel = {.type = SDL_EVENT_MOUSE_WHEEL, .y = 2}};
    CHECK(n2t_gui_translate_event(&wheel, 1, &previous, &out));
    CHECK(out.scroll.dy == 2 && !out.scroll.modifiers && previous == 1.25f);
    SDL_Event lost = {.type = SDL_EVENT_WINDOW_FOCUS_LOST};
    CHECK(n2t_gui_translate_event(&lost, 1, &previous, &out));
    ev.pinch.scale = 1.5f;
    CHECK(!n2t_gui_translate_event(&ev, 1, &previous, &out));
#endif
}

int main(int argc, char **argv)
{
#ifdef __linux__
    if (argc == 3 && !strcmp(argv[1], "video-yuv")) {
        CHECK(SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "offscreen") && SDL_Init(SDL_INIT_VIDEO));
        SDL_Window *window = SDL_CreateWindow("video", WIDTH, HEIGHT + N2T_GUI_ORIGIN_HEIGHT, SDL_WINDOW_HIDDEN);
        SDL_Renderer *gpu = window ? SDL_CreateRenderer(window, argv[2]) : NULL;
        CHECK(gpu);
        printf("%s native YUV mask %u\n", SDL_GetRendererName(gpu), n2t_gui_video_formats(gpu));
        test_video(gpu);
        SDL_DestroyWindow(window);
        SDL_Quit();
        return 0;
    }
    production = argc == 2 && !strcmp(argv[1], "production");
    if (production) seq_bits = 16;
    matched = argc == 2 && (!strcmp(argv[1], "matched-auto") || !strcmp(argv[1], "matched-lossless"));
    if (matched) {
        frames = MAX_FRAMES;
        seq_bits = 9;
    }
    lossless = argc == 2 && (!strcmp(argv[1], "bench-lossless") || !strcmp(argv[1], "matched-lossless"));
    paired = production || matched || lossless || (argc == 2 && !strcmp(argv[1], "bench-paired-auto"));
    if (paired) alarm(45);
    automatic = paired || (argc == 2 && !strcmp(argv[1], "bench-video-auto"));
    benchmark = automatic || (argc == 2 && !strcmp(argv[1], "bench-video"));
    if (benchmark || (argc == 2 && !strcmp(argv[1], "video"))) {
        CHECK(SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "dummy") && SDL_Init(SDL_INIT_VIDEO));
        if (!benchmark) test_video(NULL);
        test_server_video();
        SDL_Quit();
        if (missed) return 1;
        puts("test_gui video: OK");
        return 0;
    }
#else
    (void)argc;
    (void)argv;
#endif
    check_theme(n2t_theme_gogh());
    test_origin();
    test_viewer_caps();
    test_ws_message();
    test_live_config();
    test_config();
    test_input();
    test_paste();
    test_pinch_input();
    test_wayland_scroll_stops();
    test_viewer_input();
    test_canvas_input();
    test_mouse_visibility();
    test_render();
    n2t_client *client = NULL;
    CHECK(n2t_wasm_ws_open(&client, "ws://localhost", N2T_CLIENT_ROLE_VIEWER, 0) == -ENOTSUP);
    CHECK(!client && n2t_wasm_ws_ready(client) == -ENOTSUP);
    puts("test_gui: OK");
    return 0;
}
