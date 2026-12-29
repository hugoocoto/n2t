#include "display.hpp"
#include "n2t_proto.h"
#include <SDL3/SDL.h>
#include <poll.h>
#include <cerrno>
#include <cstring>
#include <regex>
#include <sys/socket.h>
#include <sys/un.h>

namespace smoke
{
struct Socket {
    int fd;
    explicit Socket(int value = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0)) : fd(value)
    {
        CHECK(fd >= 0);
    }
    Socket(const Socket &) = delete;
    ~Socket() { close(fd); }
};
static sockaddr_un address(const Path &path)
{
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    CHECK(path.string().size() < sizeof(addr.sun_path));
    strcpy(addr.sun_path, path.c_str());
    return addr;
}

struct Traffic {
    int attach = -1, acks = 0, inputs = 0;
    bool text = false, clipboard = false, paste = false;
    vector<float> scroll;
    void observe(int op, const uint8_t *data, int size)
    {
        switch (op) {
        case N2T_OP_SESSION_ATTACH: {
            n2t_session_attach msg{};
            CHECK(n2t_decode_session_attach(&msg, data, size) == size);
            attach = msg.read_only;
            break;
        }
        case N2T_OP_FRAME_ACK: {
            n2t_frame_ack msg{};
            CHECK(n2t_decode_frame_ack(&msg, data, size) == size);
            acks++;
            break;
        }
        case N2T_OP_TEXT_INPUT: {
            n2t_text_input msg{};
            CHECK(n2t_decode_text_input(&msg, data, size) == size);
            text |= string(msg.text.data, msg.text.len) == "a";
            inputs++;
            break;
        }
        case N2T_OP_KEY_EVENT: {
            n2t_key_event msg{};
            CHECK(n2t_decode_key_event(&msg, data, size) == size);
            paste |= msg.hid_usage == 25 && msg.modifiers == (N2T_MODIFIER_CTRL | N2T_MODIFIER_SHIFT) &&
                     msg.action == N2T_KEY_ACTION_PRESS;
            inputs++;
            break;
        }
        case N2T_OP_SCROLL_EVENT: {
            n2t_scroll_event msg{};
            CHECK(n2t_decode_scroll_event(&msg, data, size) == size);
            scroll.push_back(msg.dy);
            inputs++;
            break;
        }
        case N2T_OP_CLIPBOARD_SET: {
            n2t_clipboard_set msg{};
            CHECK(n2t_decode_clipboard_set(&msg, data, size) == size);
            clipboard |= string(msg.mime.data, msg.mime.len) == "text/plain;charset=utf-8" &&
                         string((const char *)msg.data.data, msg.data.len) == "allowed";
            inputs++;
            break;
        }
        case N2T_OP_CLIPBOARD_GET:
        case N2T_OP_POINTER_EVENT:
            inputs++;
            break;
        }
    }
};

// Proxy both directions so the test observes input before server permissions apply.
struct Proxy {
    Socket gui, server;
    Window window{};
    Traffic events;
    vector<uint8_t> buffer;
    Proxy(int listener, const Path &path) : gui(accept4(listener, nullptr, nullptr, SOCK_CLOEXEC))
    {
        auto addr = address(path);
        CHECK(!connect(server.fd, (sockaddr *)&addr, sizeof(addr)));
    }
    void forward(int src, Clock::time_point end)
    {
        uint8_t data[65536];
        auto n = recv(src, data, sizeof(data), 0);
        CHECK(n > 0);
        int target = src == gui.fd ? server.fd : gui.fd;
        for (ssize_t i = 0; i < n;) {
            auto left = end - Clock::now();
            if (left <= 0ms)
                fail("viewer traffic timeout");
            auto sent = send(target, data + i, n - i, MSG_DONTWAIT | MSG_NOSIGNAL);
            if (sent < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
                pollfd writable{target, POLLOUT, 0};
                int ready = poll(&writable, 1, std::chrono::ceil<std::chrono::milliseconds>(left).count());
                CHECK(ready >= 0 || errno == EINTR);
                continue;
            }
            if (sent < 0 && errno == EINTR)
                continue;
            CHECK(sent > 0);
            i += sent;
        }
        if (src != gui.fd)
            return;
        buffer.insert(buffer.end(), data, data + n);
        while (buffer.size() >= N2T_HEADER_SIZE) {
            n2t_header h{};
            CHECK(n2t_decode_header(&h, buffer.data(), buffer.size()) == N2T_HEADER_SIZE);
            CHECK(h.payload_len <= N2T_MAX_PAYLOAD_LEN);
            auto length = N2T_HEADER_SIZE + h.payload_len;
            if (buffer.size() < length)
                break;
            events.observe(h.opcode, buffer.data() + N2T_HEADER_SIZE, h.payload_len);
            buffer.erase(buffer.begin(), buffer.begin() + length);
        }
    }
};
struct Clipboard {
    Clipboard()
    {
        CHECK(SDL_SetHintWithPriority(SDL_HINT_VIDEO_DRIVER, "x11", SDL_HINT_OVERRIDE));
        CHECK(SDL_Init(SDL_INIT_VIDEO));
    }
    ~Clipboard() { SDL_Quit(); }
};
struct Readonly : Fixture {
    Clipboard clipboard;
    vector<std::unique_ptr<Proxy>> proxies;
    Path server = root / "server.sock", input = root / "input";
    Args args = {"--session", "test", "--width", "800", "--height", "480"};
    // Stop viewers before closing their proxy sockets.
    ~Readonly() override
    {
        while (!children.empty())
            children.pop_back();
    }
    explicit Readonly(string policy = "active")
    {
        start({build / "n2t-server", "--socket", server, "--resize-policy", policy});
        wait([&] { return fs::is_socket(server); });
        write_file(root / "shell", R"sh(#!/bin/sh
stty raw -echo
printf '\033[?1002h\033[?1006h\033[?2004h\033[48;2;0;255;0m  \033[0mREADY'
exec tee "$HOME/input"
)sh",
                   true);
        start(Args{build / "n2t-term", "--connect", "unix://" + server.string()} + args +
              Args{"--shell", root / "shell"});
        wait([&] { return fs::exists(input); });
    }
    Proxy &open(string name, bool ro)
    {
        auto before = windows();
        Socket listener;
        auto addr = address(root / name);
        CHECK(!bind(listener.fd, (sockaddr *)&addr, sizeof(addr)) && !listen(listener.fd, 1));
        Args cmd = {build / "n2t-gui", "--connect", "unix://" + (root / name).string()};
        start(cmd + args + (ro ? Args{"--read-only"} : Args{}));
        pollfd p{listener.fd, POLLIN, 0};
        CHECK(poll(&p, 1, 5000) == 1);
        proxies.push_back(std::make_unique<Proxy>(listener.fd, server));
        auto &peer = *proxies.back();
        wait([&] { return peer.events.acks > 0 && windows().size() == before.size() + 1; });
        peer.window = new_window(before);
        return peer;
    }
    void wait(std::function<bool()> done)
    {
        auto end = Clock::now() + 6s;
        while (Clock::now() < end) {
            SDL_PumpEvents();
            for (auto &p : children)
                p->alive();
            if (done())
                return;
            vector<pollfd> fds;
            for (auto &peer : proxies)
                for (int fd : {peer->gui.fd, peer->server.fd})
                    fds.push_back({fd, POLLIN, 0});
            CHECK(poll(fds.data(), fds.size(), 10) >= 0);
            for (size_t i = 0; i < fds.size(); i++)
                if (fds[i].revents)
                    proxies[i / 2]->forward(fds[i].fd, end);
        }
        fail("viewer traffic timeout");
    }
    void settle()
    {
        auto until = Clock::now() + 300ms;
        wait([&] { return Clock::now() >= until; });
    }
    void exercise(Window w, const string &text)
    {
        XMoveResizeWindow(display, w, 0, 0, 800, 480);
        XRaiseWindow(display, w);
        focus(w);
        settle();
        Window current;
        int revert;
        XGetInputFocus(display, &current, &revert);
        CHECK(current == w);
        tap('a');
        XSetSelectionOwner(display, XInternAtom(display, "CLIPBOARD", False), None, CurrentTime);
        XSync(display, False);
        settle();
        CHECK(SDL_SetClipboardText(text.c_str()));
        settle();
        CHECK(!has(read_file(input), text));
        key(XK_Control_L);
        key(XK_Shift_L);
        tap('v');
        key(XK_Shift_L, false);
        key(XK_Control_L, false);
        CHECK(XTestFakeMotionEvent(display, 0, 120, 120, 0));
        for (int button : {1, 4, 5}) {
            CHECK(XTestFakeButtonEvent(display, button, True, 0));
            if (button == 1)
                CHECK(XTestFakeMotionEvent(display, 0, 200, 150, 0));
            CHECK(XTestFakeButtonEvent(display, button, False, 0));
        }
        XSync(display, False);
        settle();
    }
};
void readonly_tests()
{
    for (string policy : {"fixed", "active", "min", "viewer-fixed"})
        test("resize and mouse reporting " + policy, [policy] {
            bool fixed = policy == "fixed" || policy == "viewer-fixed";
            Readonly f(policy == "viewer-fixed" ? "active" : policy);
            if (policy == "viewer-fixed")
                f.args.insert(f.args.end(), {"--resize-policy", "fixed"});
            auto &peer = f.open("controller", false);
            XMoveResizeWindow(display, peer.window, 0, 0, 400, 400);
            focus(peer.window);
            f.settle();
            // An 800 x 480 fixed canvas fills rows 80..319 of the square viewer.
            f.wait([&] { return capture(peer.window, 2, fixed ? 82 : 2, 1, 1)[0] == green; });
            if (fixed) {
                CHECK(capture(peer.window, 2, 2, 1, 1)[0] == 0x141617);
                CHECK(XTestFakeMotionEvent(display, 0, 150, 40, 0));
                for (int button : {1, 4}) {
                    CHECK(XTestFakeButtonEvent(display, button, True, 0));
                    CHECK(XTestFakeButtonEvent(display, button, False, 0));
                }
                XSync(display, False);
                f.settle();
                CHECK(read_file(f.input).empty());
            }
            CHECK(XTestFakeMotionEvent(display, 0, 150, 140, 0));
            for (int button : {1, 5}) {
                CHECK(XTestFakeButtonEvent(display, button, True, 0));
                CHECK(XTestFakeButtonEvent(display, button, False, 0));
            }
            XSync(display, False);
            string cell = fixed ? "31;7" : "16;8";
            f.wait([&] { return has(read_file(f.input), "\033[<65;" + cell + "M"); });
            CHECK(has(read_file(f.input), "\033[<0;" + cell + "M"));
            CHECK(peer.events.scroll == vector<float>{-1});
            if (fixed) {
                CHECK(XTestFakeButtonEvent(display, 1, True, 0));
                CHECK(XTestFakeMotionEvent(display, 0, 150, 350, 0));
                CHECK(XTestFakeButtonEvent(display, 1, False, 0));
                XSync(display, False);
                f.wait([&] { return has(read_file(f.input), "\033[<0;31;24m"); });

                CHECK(XTestFakeMotionEvent(display, 0, 100, 180, 0));
                CHECK(XTestFakeButtonEvent(display, 1, True, 0));
                XSync(display, False);
                f.wait([&] { return has(read_file(f.input), "\033[<0;21;11M"); });
                focus(DefaultRootWindow(display));
                f.settle();
                auto held = read_file(f.input);
                CHECK(XTestFakeButtonEvent(display, 1, False, 0));
                XSync(display, False);
                CHECK(has(held, "\033[<0;21;11m"));
            }
        });
    test("read-only viewer and controller", [] {
        Readonly f;
        auto &controller = f.open("controller", false);
        auto &spectator = f.open("spectator", true);
        auto &seen = spectator.events;
        auto &sent = controller.events;
        CHECK(seen.attach == 1 && sent.attach == 0);
        f.exercise(spectator.window, "blocked");
        CHECK(read_file(f.input).empty());
        auto before = seen.acks;
        sent = {};
        f.exercise(controller.window, "allowed");
        f.wait([&] { return seen.acks > before; });
        CHECK(!seen.inputs && sent.text && sent.clipboard && sent.paste);
        CHECK(sent.scroll == vector<float>{1, -1});
        auto data = read_file(f.input);
        CHECK(!has(data, "blocked"));
        CHECK(data.substr(0, data.find("\033[<")) == "a\033[200~allowed\033[201~");
        CHECK(std::regex_search(data, std::regex("\033\\[<0;[0-9]+;[0-9]+m")));
        for (int code : {0, 32, 64, 65})
            CHECK(has(data, "\033[<" + to_string(code) + ";"));
    });
}
} // namespace smoke
