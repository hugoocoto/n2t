#!/bin/sh
set -eu

if [ "$#" -gt 1 ]; then
    echo "Usage: $0 [source-root]" >&2
    exit 2
fi

exec python3 - "$(dirname "$0")/.." "$@" <<'PY'
from collections import Counter
import os
from pathlib import Path
import re
import sys

# Each entry identifies a directive by path, expression, and first line of its branch.
# Repeated entries allow only the corresponding number of identical sites.
ALLOWLIST = r"""
gui/main.c | #ifdef __linux__ | #include "n2t_video.h"
gui/main.c | #ifdef __EMSCRIPTEN__ | #include "wasm/n2t_wasm_ws.h"
gui/main.c | #ifdef __linux__ | n2t_video *decoder;
gui/main.c | #ifndef __EMSCRIPTEN__ | gui_upload upload;
gui/main.c | #ifndef __EMSCRIPTEN__ | n2t_log_msg(N2T_LOG_ERROR, "%s: %s", where, error);
gui/main.c | #ifdef __linux__ | if (name && !strncmp(name, "opengl", 6) && a->window && SDL_GL_GetCurrentWindow() == a->window) {
gui/main.c | #ifdef __linux__ | if (!rc && a->exact_stream && !status && h > n2t_gui_origin_height(&a->origin))
gui/main.c | #ifndef __EMSCRIPTEN__ | a->deadline = 0;
gui/main.c | #ifndef __EMSCRIPTEN__ | if (!rc && a->close_fd >= 0 && !SDL_strncmp(a->cfg.connect_uri, "ssh://", 6))
gui/main.c | #ifndef __EMSCRIPTEN__ | static void upload_status(app *a, const char *status)
gui/main.c | #ifndef __EMSCRIPTEN__ | if (a->upload.deadline) a->upload.target_lost = true;
gui/main.c | #ifdef __linux__ | static void stop_decoder(app *a)
gui/main.c | #ifdef __linux__ | stop_decoder(a);
gui/main.c | #ifdef __linux__ | if (a->decoder_stream && a->decoder_stream == id &&
gui/main.c | #ifdef __linux__ | DECODE(h264_frame);
gui/main.c | #ifdef __linux__ | uint32_t stream = a->decoder_stream;
gui/main.c | #ifdef __linux__ | if (stream && (generation != n2t_gui_renderer_stream_generation(r, stream) ||
gui/main.c | #ifndef __EMSCRIPTEN__ | n2t_log_msg(N2T_LOG_WARN, "Desktop error (%d)", m.code);
gui/main.c | #ifndef __EMSCRIPTEN__ | n2t_log_msg(N2T_LOG_WARN, "Server rejected %s (%d)", n2t_opcode_name(m.failed_opcode), m.code);
gui/main.c | #ifndef __EMSCRIPTEN__ | case N2T_OP_SHM_ATTACH: {
gui/main.c | #ifndef __EMSCRIPTEN__ | n2t_log_msg(N2T_LOG_WARN, "Clipboard: %s", SDL_GetError());
gui/main.c | #ifndef __EMSCRIPTEN__ | if (!rc && a->shm_buffer) {
gui/main.c | #ifdef __linux__ | if (!a->detached && id == a->root) {
gui/main.c | #ifndef __EMSCRIPTEN__ | static SDL_AppResult transport_error(app *a, const char *where, int rc);
gui/main.c | #ifndef __EMSCRIPTEN__ | static bool upload_target(app *a)
gui/main.c | #ifndef __EMSCRIPTEN__ | if (upload_event(a, event)) return SDL_APP_CONTINUE;
gui/main.c | #ifndef __EMSCRIPTEN__ | if (a->hide_mouse) {
gui/main.c | #ifndef __EMSCRIPTEN__ | if (a->desktop) return transport_error(a, "input", rc);
gui/main.c | #ifndef __EMSCRIPTEN__ | if (!text || !*text) paste_image(a, gesture);
gui/main.c | #ifndef __EMSCRIPTEN__ | n2t_log_msg(N2T_LOG_WARN, "Input exceeds the server payload limit");
gui/main.c | #ifndef __EMSCRIPTEN__ | if (a->desktop && rc) return transport_error(a, "input", rc);
gui/main.c | #ifndef __EMSCRIPTEN__ | int n2t_desktop_title_fd = -1;
gui/main.c | #ifdef __linux__ | if (!cfg->read_only && (caps & VIDEO_CAPS) == VIDEO_CAPS && n2t_video_available())
gui/main.c | #ifdef __linux__ | if (!rc && n2t_video_trace_enabled())
gui/main.c | #ifdef __linux__ | stop_decoder(a);
gui/main.c | #ifdef __EMSCRIPTEN__ | if (argc != 4) return failure("browser arguments", -EINVAL);
gui/main.c | #ifndef __EMSCRIPTEN__ | if (!cfg->read_only && !strncmp(cfg->connect_uri, "unix://", 7))
gui/main.c | #ifdef __EMSCRIPTEN__ | const char *path = cfg->font_path;
gui/main.c | #ifndef __EMSCRIPTEN__ | int rc = connect_viewer(a);
gui/main.c | #ifdef __EMSCRIPTEN__ | enum n2t_client_role role = cfg->read_only ? N2T_CLIENT_ROLE_SPECTATOR : N2T_CLIENT_ROLE_VIEWER;
gui/main.c | #ifndef __EMSCRIPTEN__ | static void reload_look(app *a)
gui/main.c | #ifndef __EMSCRIPTEN__ | if (!a->desktop && a->tab_fd >= 3) {
gui/main.c | #ifdef __EMSCRIPTEN__ | if (!a->ready) {
gui/main.c | #ifndef __EMSCRIPTEN__ | bool waited = false;
gui/main.c | #ifdef __linux__ | if (a->video_stream) {
gui/main.c | #ifndef __EMSCRIPTEN__ | if (!received && !waited && !a->dirty &&
gui/main.c | #ifndef __EMSCRIPTEN__ | if (fd >= 0) close(fd);
gui/main.c | #ifdef __linux__ | if (a->video_commit) break;
gui/main.c | #ifdef __linux__ | bool retry_root = a->root && n2t_gui_renderer_upload_pending(a->renderer, a->root);
gui/main.c | #ifdef __linux__ | if (retry_root && !n2t_gui_renderer_upload_pending(a->renderer, a->root))
gui/main.c | #ifndef __EMSCRIPTEN__ | poll_upload(a);
gui/main.c | #ifndef __EMSCRIPTEN__ | if (a->show_by && (a->root || (a->desktop_has_layers && a->input_epoch == 2) ||
gui/main.c | #ifndef __EMSCRIPTEN__ | if (!received && !waited && !a->submitted_input && !n2t_client_want_write(c)) {
gui/main.c | #ifdef __linux__ | if (a->video_stream && a->decoder && !a->video_pixels) {
gui/main.c | #ifndef __EMSCRIPTEN__ | static void request_close(int fd)
gui/main.c | #ifndef __EMSCRIPTEN__ | upload_close(&a->upload);
gui/main.c | #ifdef __linux__ | stop_decoder(a);
gui/main.c | #ifndef __EMSCRIPTEN__ | n2t_gui_config_free(&a->cfg);
gui/n2t_gui_config.h | #ifndef __EMSCRIPTEN__ | if (!strncmp(uri, "unix://", 7)) return caps | N2T_CAP_SHM | N2T_CAP_SHM_REPLAY;
gui/n2t_gui_render.c | #ifndef __EMSCRIPTEN__ | #include "n2t_log.h"
gui/n2t_gui_render.c | #ifndef __EMSCRIPTEN__ | bool n2t_gui_resolve_font(const n2t_gui_config *cfg, const n2t_live_config *live,
gui/n2t_gui_render.c | #ifndef __EMSCRIPTEN__ | bool n2t_gui_measure_font(const char *path, float size, int *w, int *h)
gui/n2t_gui_render.c | #ifdef __linux__ | texture = format != SDL_PIXELFORMAT_RGBA32
gui/n2t_gui_render.c | #ifndef __EMSCRIPTEN__ | n2t_log_msg(N2T_LOG_WARN, "raster texture %dx%d: %s", w, h, SDL_GetError());
gui/n2t_gui_render.c | #ifdef __linux__ | void n2t_gui_renderer_discard_video(n2t_gui_renderer *r, uint32_t id)
gui/n2t_gui_render.c | #ifndef __EMSCRIPTEN__ | n2t_log_msg(N2T_LOG_WARN, "scaled texture: %s", SDL_GetError());
gui/n2t_gui_render.h | #ifndef __EMSCRIPTEN__ | bool n2t_gui_measure_font(const char *path, float size, int *w, int *h);
gui/n2t_gui_render.h | #ifdef __linux__ | #include "n2t_gui_video.h"
gui/n2t_gui_wayland_scroll.c | #ifndef __EMSCRIPTEN__ | #ifdef N2T_GUI_WAYLAND_SCROLL
gui/n2t_gui_wayland_scroll.h | #ifndef __EMSCRIPTEN__ | void n2t_gui_wayland_scroll_init(SDL_Window *window);
gui/n2t_theme.h | #ifndef __EMSCRIPTEN__ | #include <fcntl.h>
gui/wasm/n2t_wasm_ws.c | #ifndef __EMSCRIPTEN__ | int n2t_wasm_ws_open(n2t_client **out, const char *url, enum n2t_client_role role, uint64_t caps)
libn2t/n2t_video.c | #ifdef __linux__ | #include "n2t_video_internal.h"
libn2t/n2t_video.h | #ifdef __linux__ | typedef struct n2t_video n2t_video;
plugins/picker/catalog.c | #ifdef __APPLE__ | void *lib = dlopen("libjson-c.dylib", RTLD_NOW | RTLD_LOCAL);
server/n2t_server.c | #ifdef __linux__ | n2t_video *encoder;
server/n2t_server.c | #ifdef __linux__ | struct {
server/n2t_server.c | #ifdef __linux__ | static publication *gpu_slot(client *c)
server/n2t_server.c | #ifdef __linux__ | static bool surface_allowed(room *, client *, uint16_t);
server/n2t_server.c | #ifdef __linux__ | if (delta) v->wake_seq = 0;
server/n2t_server.c | #ifdef __linux__ | if (v->encoder && !v->repair && !v->count && video_writer(c, v) &&
server/n2t_server.c | #ifdef __linux__ | if (!rc && v->video_sent.sequence == m->sequence) {
server/n2t_server.c | #ifdef __linux__ | stop_video(c, v);
server/n2t_server.c | #ifdef __linux__ | stop_video(c, v);
server/n2t_server.c | #ifdef __linux__ | if (v && (changed_size || !c->desktop)) {
server/n2t_server.c | #ifdef __linux__ | if (destroying && !c->desktop && v->video_sent.sequence) {
server/n2t_server.c | #ifdef __linux__ | uint64_t video = N2T_CAP_H264 | N2T_CAP_REMOTE_REPLAY | N2T_CAP_RASTER_TILE;
server/n2t_server.c | #ifdef __linux__ | c->trace_video = c->role == N2T_CLIENT_ROLE_VIEWER && n2t_video_trace_enabled();
server/n2t_server.c | #ifdef __linux__ | if (op == N2T_OP_H264_FAILED) {
server/n2t_server.c | #ifdef __linux__ | const char *overlap = getenv("N2T_VIDEO_OVERLAP");
server/n2t_server.c | #ifdef __linux__ | if (s->encoders)
server/n2t_server.c | #ifdef __linux__ | if (s->encoders)
tests/native/ssh_cli.cpp | #ifdef __linux__ | #include <sched.h>
tests/native/ssh_cli.cpp | #ifdef __linux__ | test("managed SSH reconnect after silent TCP loss", [] {
tests/test_client_sdk.c | #if defined(__linux__) && defined(MFD_ALLOW_SEALING) && defined(F_SEAL_WRITE) | #define HAVE_SNAPSHOTS 1
tests/test_client_sdk.c | #ifdef __ANDROID__ | static char prefix_tmp[PATH_MAX];
tests/test_gui.c | #if defined(__linux__) && defined(MFD_ALLOW_SEALING) && defined(F_SEAL_WRITE) | #define HAVE_SNAPSHOTS 1
tests/test_gui.c | #ifdef __linux__ | #include "n2t_video_internal.h"
tests/test_gui.c | #ifdef __linux__ | encoder_backend = atomic_exchange(&encoded, UNKNOWN);
tests/test_gui.c | #ifdef __linux__ | static uint64_t traced_exact;
tests/test_gui.c | #ifdef __linux__ | traced_exact = 0;
tests/test_gui.c | #ifdef __linux__ | CHECK(!traced_exact);
tests/test_gui.c | #ifdef __linux__ | CHECK(traced_exact == 31);
tests/test_gui.c | #ifdef __linux__ | CHECK(!traced_exact);
tests/test_gui.c | #ifdef __linux__ | a->decoder_stream = ROOT;
tests/test_gui.c | #ifdef __linux__ | static void video_message(int fd, uint16_t op, uint32_t id, const void *data, int len)
tests/test_gui.c | #ifdef __linux__ | if (!ref && frame == 1) fail_scaled = true;
tests/test_gui.c | #ifdef __linux__ | CHECK(!fail_scaled);
tests/test_gui.c | #ifdef __linux__ | if (!ref && !mode && frame == 9) fail_scaled = true;
tests/test_gui.c | #ifdef __linux__ | CHECK(!fail_scaled);
tests/test_gui.c | #ifdef __linux__ | if (argc == 3 && !strcmp(argv[1], "video-yuv")) {
tests/test_server.c | #if defined(__linux__) && defined(MFD_ALLOW_SEALING) && defined(F_SEAL_WRITE) | static const bool snapshots = true;
tests/test_server.c | #ifdef __linux__ | enum peer_fault { PEER_OK, WRONG_UID, CRED_ERROR, SHORT_CRED };
tests/test_server.c | #ifdef __linux__ | start(defaults());
tests/test_server.c | #ifdef __linux__ | check_embedded_replay(false, WRONG_UID, 0);
tests/test_server_pressure.c | #ifndef __linux__ | #include <stdlib.h>
tests/test_server_pressure.c | #ifdef __linux__ | void *__real_calloc(size_t, size_t);
tests/test_server_pressure.c | #ifdef __linux__ | static unsigned video_starts;
tests/test_server_pressure.c | #ifdef __linux__ | static void flush_gpu_link(client *c)
tests/test_server_pressure.c | #ifdef __linux__ | n2t_surface surface = {.surface_id = 1, .generation = 1, .width = 8, .height = 8};
tests/test_server_pressure.c | #ifdef __linux__ | test_gpu_join();
tests/test_term.c | #ifdef __linux__ | #include <sys/prctl.h>
tests/test_term.c | #ifdef __linux__ | assert(!strcmp(n2t_term_cwd(t), "/tmp"));
tests/test_term.c | #ifdef __linux__ | static void group_cleanup_test(bool natural)
tests/test_term.c | #ifdef __linux__ | static void clipboard_test(const char *binary, const char *env, const char *flag, bool automatic)
tests/test_term.c | #ifdef __linux__ | foreground_test();
tests/test_transport.c | #ifdef __linux__ | int seals = fcntl(original.fd, F_GET_SEALS);
tests/test_transport.c | #ifdef __linux__ | CHECK(n2t_shm_attach(fd, size, 1, &ro) == -EACCES);
tests/test_transport.c | #ifdef __linux__ | CHECK(n2t_shm_seal_shrink(fd) == 0);
tests/test_transport.c | #ifdef __ANDROID__ | static char prefix_tmp[PATH_MAX];
tests/test_transport.c | #if defined(__APPLE__) || defined(__ANDROID__) | CHECK(!strcmp(path, "/private/temp/n2t.sock"));
tests/test_transport.c | #ifdef __ANDROID__ | char expected[sizeof tmp + sizeof "/n2t.sock"];
tests/test_transport.c | #ifdef __APPLE__ | CHECK(close(fd) == 0);
tests/test_transport.c | #ifndef __APPLE__ | CHECK(close(fd) == 0);
tests/test_transport.c | #ifdef __ANDROID__ | int runtime = open(ssh_dir, O_RDONLY | O_DIRECTORY);
tests/test_transport.c | #ifdef __ANDROID__ | test_ssh_master(short_dir);
tools/cli/native/capabilities.cpp | #ifdef __linux__ | static const unsigned char idr[] = {
tools/cli/native/catalog.cpp | #ifdef __linux__ | char path[PATH_MAX];
tools/cli/native/catalog.cpp | #ifdef __linux__ | std::istringstream paths(env("PATH"));
tools/cli/native/cli.hpp | #ifdef __APPLE__ | #include <libkern/OSByteOrder.h>
tools/cli/native/cli.hpp | #elif defined(__linux__) | #include <endian.h>
tools/cli/native/test_cli.cpp | #ifdef __linux__ | REQUIRE(args == arr({"--", helper.string(), "demo", "two words"}));
tools/cli/native/test_cli.cpp | #ifdef __linux__ | if (args == Args{"capabilities", "--json"}) {
tools/cli/native/test_cli.cpp | #ifdef __APPLE__ | auto vt = fs::path("ghostty-vt/lib/libghostty-vt.1.dylib");
tools/cli/native/test_pair.cpp | #ifdef __linux__ | if (executable >= 0) {
tools/cli/native/test_pair.cpp | #ifdef __linux__ | const string marker = "private-executable-path-marker";
""".strip().splitlines()

SUFFIXES = {".c", ".h", ".cc", ".cpp", ".cxx", ".hh", ".hpp", ".hxx",
            ".inc", ".inl", ".ipp", ".m", ".mm", ".s"}
SKIP_DIRS = {".git", ".cache", ".gradle", ".cxx", ".zig-cache", "zig-out", "zig-pkg",
             "thirdparty", "third_party", "vendor", "node_modules", "_deps",
             "build", "out", "generated", "CMakeFiles"}
DIRECTIVE = re.compile(
    r"^[ \t]*#[ \t]*(if|ifdef|ifndef|elif|elifdef|elifndef)\b"
    r"((?:\\\n|[^\n\\]|\\[^\n])*)", re.MULTILINE
)
# shortcut: checks known OS macros, extend this list when adding a supported target.
OS_MACRO = re.compile(
    r"\b(__linux(?:__)?|__gnu_linux__|linux|__ANDROID__|__ANDROID_API__|ANDROID|"
    r"__APPLE__|__MACH__|TARGET_OS_\w+|__FreeBSD(?:_kernel)?__|__OpenBSD__|"
    r"__NetBSD__|__DragonFly__|__unix(?:__)?|unix|_WIN32|_WIN64|WIN32|WIN64|"
    r"__FreeBSD_version|_WIN32_WINNT|__MINGW(?:32|64)__|"
    r"__CYGWIN__|__EMSCRIPTEN__|__wasi__|__sun(?:__)?|sun|__HAIKU__|__GNU__|"
    r"__Fuchsia__|__QNX(?:NTO)?__|_AIX|__hpux(?:__)?|SDL_PLATFORM_\w+)\b"
)
COMMENT_OR_LITERAL = re.compile(
    r"""/\*[\s\S]*?\*/|//[^\n]*|"(?:\\[\s\S]|[^"\\\n])*"|'(?:\\[\s\S]|[^'\\\n])*'"""
)


def walk_error(error):
    sys.exit(str(error))


def source_paths(root):
    for directory, dirs, files in os.walk(root, onerror=walk_error):
        relative = Path(directory).relative_to(root)
        dirs[:] = [d for d in dirs if d not in SKIP_DIRS and not d.startswith("cmake-build-")
                   and relative / d not in (Path("platform"), Path("tests/bin"))]
        for name in files:
            path = relative / name
            source = path.with_suffix("") if path.suffix == ".in" else path
            if source.suffix.lower() in SUFFIXES:
                yield path


def sites(root):
    for path in sorted(source_paths(root)):
        source_path = root / path
        if source_path.is_symlink() or not source_path.is_file():
            continue
        source = source_path.read_text(encoding="utf-8", errors="surrogateescape")
        source = COMMENT_OR_LITERAL.sub(
            lambda match: " " + "\n" * match[0].count("\n") if match[0].startswith("/") else match[0],
            source,
        )
        for match in DIRECTIVE.finditer(source):
            expression = " ".join(match[2].replace("\\\n", "").split())
            if OS_MACRO.search(expression):
                directive = f"#{match[1]} {expression}"
                anchor = source[match.end():].lstrip().partition("\n")[0].strip()
                yield path, source.count("\n", 0, match.start()) + 1, directive, anchor


root = Path(sys.argv[-1])
if not root.is_dir():
    sys.exit(f"Source root is not a directory: {root}")

remaining = Counter(ALLOWLIST)
failed = False
for path, line, directive, anchor in sites(root):
    site = f"{path} | {directive} | {anchor}"
    remaining[site] -= 1
    if remaining[site] < 0:
        print(f"{path}:{line}: move OS conditional to platform/ ({directive})", file=sys.stderr)
        failed = True

# An explicit source root may be a partial test fixture.
if root.resolve() == Path(sys.argv[1]).resolve():
    for site in remaining.elements():
        print(f"Remove stale platform allowlist entry: {site}", file=sys.stderr)
        failed = True
sys.exit(failed)
PY
