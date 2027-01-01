#include "pair.hpp"
#include "n2t_client.h"
#include "n2t_tmp_internal.h"
extern "C" {
#include "n2t_server.h"
}
#include <atomic>
#include <future>
#include <math.h>
#include <memory>

namespace
{
// The C theme parser expects memchr to return a character pointer.
const char *memchr(const char *p, int ch, size_t n)
{
    return static_cast<const char *>(std::memchr(p, ch, n));
}
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wmissing-field-initializers"
#pragma GCC diagnostic ignored "-Wc++20-extensions"
#include "../../../gui/n2t_theme.h"
#include "n2t_keys.h"
#pragma GCC diagnostic pop
} // namespace

extern char **environ;

namespace cli
{
namespace
{
constexpr char session[] = "Pair", title[] = "n2t pair";
constexpr int initial_width = 640, initial_height = 740;
std::atomic<int> interrupted;
static_assert(std::atomic<int>::is_always_lock_free);
void stop(int sig) { interrupted = sig; }

int checked(int rc)
{
    if (rc < 0)
        throw std::system_error(-rc, std::generic_category(), "pairing window");
    return rc;
}

constexpr int module_size(int available, int size)
{
    return available / (size + 8);
}
static_assert(module_size(289, 21) == 9 && module_size(290, 21) == 10);

void draw(n2t_draw_builder &b, const PairCard &card, bool toggle, int width, int height,
          bool live, bool paired)
{
    const auto theme = n2t_theme_env();
    n2t_draw_builder_reset(&b);
    n2t_draw_clear clear{theme.bg};
    checked(n2t_draw_builder_clear(&b, &clear));
    auto fill = [&](int x, int y, int w, int h, uint32_t color) {
        n2t_draw_fill_rect rect{x, y, uint32_t(w), uint32_t(h), color};
        checked(n2t_draw_builder_fill_rect(&b, &rect));
    };
    auto text = [&](int x, int y, float size, uint32_t color, const string &s) {
        n2t_draw_text_run run{float(x), float(y), 0, size, color, {s.data(), uint32_t(s.size())}};
        checked(n2t_draw_builder_text_run(&b, &run));
    };

    const int n = card.qr_size;
    const int margin = width < 400 ? 6 : 16;
    const int unit = module_size(std::min(width - 2 * margin - 40, height - 250), n);
    if (unit < 1 || width < 320) {
        text(12, 12, 15, theme.fg, paired ? "Paired!" : "Enlarge window to scan");
        return;
    }
    const int side = (n + 8) * unit;
    const int w = std::min(width - 2 * margin, std::max(592, side + 40));
    const int h = side + 218, left = (width - w) / 2, top = (height - h) / 2;
    const int x = left + 20, y = top + 76;
    n2t_draw_rounded_rect panel{left, top, uint32_t(w), uint32_t(h), 16, theme.border};
    checked(n2t_draw_builder_rounded_rect(&b, &panel));
    panel = {left + 1, top + 1, uint32_t(w - 2), uint32_t(h - 2), 15, theme.selection};
    checked(n2t_draw_builder_rounded_rect(&b, &panel));
    // Dark Mirror mark and its reflection below the horizon.
    constexpr const char *mark[] = {"####  #####  #  ", "#  #      # ### ",
                                    "#  #  #####  #  ", "#  #  #      #  ",
                                    "#  #  #####  ###"};
    for (int i = 0; i < 5; ++i)
        for (int j = 0; j < 16; ++j)
            if (mark[i][j] == '#') {
                uint32_t color = j >= 6 && j <= 10 ? theme.accent : theme.fg;
                fill(x + 4 * j, top + 19 + 4 * i, 4, 4, color);
                fill(x + 4 * j, top + 55 - 2 * i, 4, 2, (color & 0xffffff00u) | (10 + i * 12));
            }
    text(x + 82, top + 18, 18, theme.tab_fg, "Pair your phone");
    fill(x, top + 43, w - 40, 1, theme.border);
    fill(x, top + 43, 64, 1, theme.accent);
    if (paired) {
        text(width / 2 - 60, height / 2 - 18, 28, theme.accent, "Paired!");
        return;
    }

    // Keep the four-module quiet zone and every module independent of theme and font.
    const int start = (width - side) / 2;
    fill(start, y, side, side, 0xffffffffu);
    for (int row = 0; row < n; ++row) {
        for (int col = 0; col < n;) {
            if (!card.qr[row * n + col]) {
                ++col;
                continue;
            }
            int first = col;
            while (col < n && card.qr[row * n + col])
                ++col;
            fill(start + (first + 4) * unit, y + (row + 4) * unit, (col - first) * unit,
                 unit, 0x000000ffu);
        }
    }

    const bool tcp = card.transport == "tcp";
    const int base = y + side + 14;
    string address = (card.user.empty() ? "" : card.user + "@") + card.address();
    const int columns = (w - 40) / 10;
    if (int(address.size()) > columns)
        address = address.substr(0, columns - 12) + "..." + address.substr(address.size() - 9);
    text(x, base, 15, theme.tab_fg, address);
    string label = tcp ? "TCP pin" : "SSH host key   v" + to_string(card.version());
    if (!card.iroh.empty())
        label += " Iroh";
    if (!card.network.empty() && int(label.size() + card.network.size() + 3) <= columns)
        label += "   " + card.network;
    text(x, base + 23, 14, theme.accent, label);
    if (card.fingerprint.size() * 8 <= size_t(w - 40))
        text(x, base + 45, 13, theme.fg, card.fingerprint);
    else {
        text(x, base + 45, 13, theme.fg, card.fingerprint.substr(0, 32));
        text(x, base + 62, 13, theme.fg, card.fingerprint.substr(32));
    }
    if (tcp)
        text(x, base + 83, 13, theme.base[9], "Reusable secret. Keep QR private.");
    else if (live)
        text(x, base + 83, 13, theme.base[9], "Private QR. One phone within 120s.");
    text(x, base + 105, 13, theme.fg, toggle ? "Tab  Next card   q/Esc  Close" : "q/Esc  Close");
}

pid_t launch_viewer(const string &path)
{
    Process gui({binary.parent_path() / "n2t-gui", "--connect", "unix://" + path, "--session",
                 session, "--title", title, "--width", to_string(initial_width), "--height",
                 to_string(initial_height)});
    gui.supervised = true;
    // Pass display settings only. The caller's environment and stdin may contain secrets.
    for (auto p = environ; *p; ++p) {
        string key(*p, strcspn(*p, "="));
        if (!has({"DISPLAY", "XAUTHORITY", "WAYLAND_DISPLAY", "XDG_RUNTIME_DIR", "XDG_SESSION_TYPE",
                  "HOME", "PATH", "LANG", "LC_ALL", "LC_CTYPE", "TMPDIR", "LD_LIBRARY_PATH",
                  "DBUS_SESSION_BUS_ADDRESS", "SDL_VIDEO_DRIVER", "SDL_VIDEODRIVER",
                  "SDL_RENDER_DRIVER", "N2T_TERM_FONT_PATH", "N2T_THEME", "N2T_GUI_COLORS"}, key))
            gui.unset.push_back(key);
    }
    Fd input(check(open("/dev/null", O_RDONLY | O_CLOEXEC)));
    gui.dup_fds.emplace_back(input, STDIN_FILENO);
    return gui.spawn();
}
} // namespace

int pair_gui(const vector<PairCard> &cards, size_t selected, const std::function<bool()> &enroll)
{
    if (selected >= cards.size())
        throw runtime_error("missing pairing card");
    for (const auto &card : cards)
        if (card.qr_size < 1 || card.qr_size > 177 ||
            card.qr.size() != size_t(card.qr_size * card.qr_size))
            throw runtime_error("invalid pairing QR");

    interrupted = 0;
    char tmp[PATH_MAX];
    string dir = string(n2t_tmp_dir(tmp)) + "/n2t-pair-XXXXXX";
    static constexpr int signals[] = {SIGINT, SIGHUP, SIGTERM, SIGQUIT, SIGTSTP};
    struct Cleanup {
        struct sigaction previous[std::size(signals)]{};
        int count = 0;
        char *path = nullptr;
        ~Cleanup()
        {
            std::error_code ec;
            if (path)
                fs::remove_all(path, ec);
            while (count > 0) {
                --count;
                sigaction(signals[count], &previous[count], nullptr);
            }
        }
    } cleanup;
    struct sigaction action{};
    action.sa_handler = stop;
    sigemptyset(&action.sa_mask);
    for (int sig : signals) {
        check(sigaction(sig, &action, &cleanup.previous[cleanup.count]));
        ++cleanup.count;
    }
    if (!(cleanup.path = mkdtemp(dir.data())))
        check(-1, "mkdtemp");
    check(chmod(dir.c_str(), 0700), "pairing directory");
    string path = dir + "/gui";
    n2t_server_config cfg{};
    cfg.max_clients = 2;
    cfg.max_sessions = cfg.max_surfaces = 1;
    cfg.max_payload_len = N2T_MAX_PAYLOAD_LEN;
    std::unique_ptr<n2t_server, decltype(&n2t_server_destroy)> server(n2t_server_create(&cfg),
                                                                    n2t_server_destroy);
    if (!server)
        check(-1, "pairing server");
    checked(n2t_server_listen_unix(server.get(), path.c_str()));
    std::unique_ptr<n2t_client, decltype(&n2t_client_destroy)> client(
        n2t_client_connect_unix(path.c_str()), n2t_client_destroy);
    auto c = client.get();
    if (!c)
        check(-1, "pairing producer");

    // The blocking handshake needs the server loop. Join before Process::spawn forks.
    auto hello = std::async(std::launch::async, [c] {
        return n2t_client_handshake(c, N2T_CLIENT_ROLE_PLUGIN,
                                    N2T_CAP_DRAW_LIST | N2T_CAP_VISIBILITY, "n2t-pair");
    });
    while (hello.wait_for(std::chrono::milliseconds(0)) != std::future_status::ready)
        checked(n2t_server_step(server.get(), 5));
    checked(hello.get());
    checked(n2t_client_session_create(c, session));

    n2t_draw_builder builder{};
    std::unique_ptr<n2t_draw_builder, decltype(&n2t_draw_builder_free)> free_builder(
        &builder, n2t_draw_builder_free);
    checked(n2t_draw_builder_init(&builder));
    PendingViewer viewer;
    uint32_t surface = 0;
    uint64_t sequence = 0;
    int width = initial_width, height = initial_height;
    bool visible = false, dirty = false;
    double close_at = 0;
    viewer.deadline = now() + 15;
    while (!interrupted) {
        if (close_at && now() >= close_at)
            return 0;
        if (viewer.pid && exited(viewer.pid)) {
            int status = wait_child(viewer.pid);
            viewer.pid = 0;
            return status;
        }
        if (viewer.deadline && now() >= viewer.deadline)
            throw runtime_error("pairing viewer failed to connect or disconnected");
        checked(n2t_server_step(server.get(), 16));
        while (checked(n2t_client_step(c, 0))) {
            n2t_header h;
            const uint8_t *p;
            size_t len;
            int fd;
            if (checked(n2t_client_poll_frame(c, &h, &p, &len, &fd)) != 1)
                throw runtime_error("missing pairing frame");
            Fd received(fd);
            if (fd >= 0 || h.opcode == N2T_OP_ERROR)
                throw runtime_error("pairing session failed");
            auto decode = [&](auto &message, auto fn) {
                if (fn(&message, p, len) != int(len))
                    throw runtime_error("invalid pairing frame");
            };
            if (h.opcode == N2T_OP_SESSION_CREATE) {
                n2t_session_create s;
                decode(s, n2t_decode_session_create);
                checked(n2t_client_surface_create(c, s.session_id, width, height, 1));
            } else if (h.opcode == N2T_OP_SURFACE_CREATE) {
                n2t_surface_create s;
                decode(s, n2t_decode_surface_create);
                surface = s.surface_id;
                checked(n2t_client_surface_title(c, surface, title));
                viewer.pid = launch_viewer(path);
                dirty = true;
            } else if (h.opcode == N2T_OP_VISIBILITY_EVENT) {
                n2t_visibility_event v;
                decode(v, n2t_decode_visibility_event);
                if (v.visible)
                    viewer.deadline = 0;
                else if (visible)
                    viewer.deadline = now() + 1;
                visible = v.visible;
            } else if (h.opcode == N2T_OP_RESIZE_EVENT) {
                n2t_resize_event r;
                decode(r, n2t_decode_resize_event);
                if (int(r.width) != width || int(r.height) != height) {
                    width = r.width;
                    height = r.height;
                    dirty = true;
                }
            } else if (h.opcode == N2T_OP_KEY_EVENT) {
                n2t_key_event k;
                decode(k, n2t_decode_key_event);
                if (k.action != N2T_KEY_ACTION_PRESS)
                    continue;
                auto command = n2t_lookup(viewer_keys, k.hid_usage);
                if (command == CMD_QUIT || (k.hid_usage == 0x06 && (k.modifiers & N2T_MODIFIER_CTRL)))
                    return 0;
                if (cards.size() > 1 && (k.hid_usage == 0x2b || command == CMD_LEFT ||
                                         command == CMD_RIGHT)) {
                    size_t offset = command == CMD_LEFT ? cards.size() - 1 : 1;
                    selected = (selected + offset) % cards.size();
                    dirty = true;
                }
            } else if (h.opcode == N2T_OP_TEXT_INPUT) {
                n2t_text_input t;
                decode(t, n2t_decode_text_input);
                if (t.text.len == 1 && *t.text.data == 'q')
                    return 0;
            } else if (h.opcode == N2T_OP_SURFACE_DESTROY)
                return 0;
        }
        if (enroll && !close_at && surface && enroll()) {
            close_at = now() + 1.5;
            dirty = true;
        }
        if (dirty && !n2t_client_want_write(c)) {
            draw(builder, cards[selected], cards.size() > 1, width, height, bool(enroll), close_at != 0);
            checked(n2t_client_send_draw_list(c, surface, &builder));
            checked(n2t_client_frame_commit(c, surface, ++sequence));
            dirty = false;
        }
    }
    return 128 + interrupted;
}
} // namespace cli
