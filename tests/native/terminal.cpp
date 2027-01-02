#include "display.hpp"
#include "n2t_client.h"

namespace smoke
{
struct Terminal : Fixture {
    Path input = root / "input", socket = root / "test.sock";
    Args gui;
    void wait(std::function<bool()> condition, string message)
    {
        wait_for(
            [&] {
                for (auto &p : children)
                    p->alive();
                return condition();
            },
            message, 6);
    }
    explicit Terminal(bool read_only = false)
    {
        if (wayland)
            compositor();
        fs::create_directory(root / "listing");
        for (auto file : {"alpha", "beta", "gamma"})
            write_file(root / "listing" / file);
        write_file(root / "shell", R"sh(#!/bin/sh
echo $$ >> shells
cd listing || exit 1
printf '\033[48;2;0;255;0mREADY\033[0m\r\n'
prompt='> '
while printf '%b' "$prompt" && IFS= read -r line; do
    echo $$ >> ../receivers
    printf '%s\n' "$line" >> ../input
    if [ "$line" = clip ]; then
        printf '\033]52;c;Y2xpcA==\007\033[48;2;255;128;0mCLIP\033[0m\r\n'
    fi
    if [ "$line" = ls ]; then
        printf '\033[48;2;255;0;0m'
        ls -1
        printf '\033[0m'
        # Force the prompt into a later PTY read and draw-list update.
        while [ ! -e ../resume ]; do sleep .02; done
    elif [ -z "$line" ]; then
        prompt='\033[48;2;255;128;0m> \033[0m'
    fi
done
)sh",
                   true);
        start({build / "n2t-server", "--socket", socket});
        wait([&] { return fs::is_socket(socket); }, "server socket");
        Args args = {
            "--connect", "unix://" + socket.string(), "--session", "test", "--width", "800", "--height",
            "480"};
        start(Args{build / "n2t-term"} + args + Args{"--shell", root / "shell"});
        wait([&] { return fs::exists(root / "shells"); }, "shell start");
        gui = Args{build / "n2t-gui"} + args;
        open(read_only);
    }
    void open(bool read_only = false)
    {
        start(gui + (read_only ? Args{"--read-only"} : Args{}));
        wait([] { return pixels(green) > 100; }, "READY line");
    }
    void clipboard_denied()
    {
        // The probe can inspect the session clipboard without taking writer focus.
        std::unique_ptr<n2t_client, decltype(&n2t_client_destroy)> client(
            n2t_client_connect_unix(socket.c_str()), n2t_client_destroy);
        auto c = client.get();
        CHECK(c && !n2t_client_handshake(c, N2T_CLIENT_ROLE_VIEWER,
                                        N2T_CAP_DRAW_LIST | N2T_CAP_SHARING, "clipboard-check"));
        n2t_header h{};
        const uint8_t *data;
        size_t size;
        auto receive = [&](uint16_t opcode) {
            wait([&] {
                int rc = n2t_client_step(c, 0), fd;
                CHECK(rc >= 0);
                if (!rc)
                    return false;
                CHECK(n2t_client_poll_frame(c, &h, &data, &size, &fd) == 1);
                CHECK(fd == -1 && h.opcode != N2T_OP_ERROR);
                return h.opcode == opcode;
            }, "clipboard probe reply " + to_string(opcode));
        };
        CHECK(!n2t_client_session_list(c));
        receive(N2T_OP_SESSION_LIST_REPLY);
        n2t_session_list_reply reply{};
        CHECK(n2t_decode_session_list_reply(&reply, data, size) == int(size));
        n2t_session_info session{};
        CHECK(reply.sessions.len &&
              n2t_decode_session_info(&session, reply.sessions.data, reply.sessions.len) ==
                  int(reply.sessions.len));
        CHECK(!n2t_client_session_attach(c, session.session_id, false));
        receive(N2T_OP_FRAME_COMMIT);
        auto surface = h.target_id;
        const char *mime = "text/plain;charset=utf-8";
        const uint8_t original[] = {'o', 'l', 'd'};
        CHECK(!n2t_client_clipboard_set(c, surface, mime, {original, sizeof original}));
        CHECK(!n2t_client_send_text(c, surface, "clip"));
        n2t_key_event enter{40, 0, N2T_KEY_ACTION_PRESS};
        CHECK(!n2t_client_send_key(c, surface, &enter));
        enter.action = N2T_KEY_ACTION_RELEASE;
        CHECK(!n2t_client_send_key(c, surface, &enter));
        CHECK(!n2t_client_flush(c, 1000));
        wait([] { return pixels(orange) > 100; }, "OSC 52 processed");
        CHECK(read_file(input) == "clip\n");
        CHECK(!n2t_client_clipboard_get(c, surface, mime));
        receive(N2T_OP_CLIPBOARD_DATA);
        n2t_clipboard_data clip{};
        CHECK(n2t_decode_clipboard_data(&clip, data, size) == int(size));
        CHECK(string(reinterpret_cast<const char *>(clip.data.data), clip.data.len) == "old");
    }
    void enter()
    {
        auto previous = read_file(input);
        tap(XK_Return);
        wait([&] { return fs::file_size(input) > previous.size(); }, "Enter");
        auto receivers = lines(read_file(root / "receivers"));
        CHECK(!receivers.empty() && receivers.back() == lines(read_file(root / "shells")).at(0));
        CHECK(read_file(input) == previous + "\n");
    }
};
void terminal_tests()
{
    test("scrollback validation", [] {
        Fixture f;
        for (string value : {"0", "4294967295", "", "-1", "+1", " 1", "1x", "4294967296"}) {
            auto result = run({build / "n2t-term", "--connect",
                               "unix://" + f.root.string() + "/missing.sock", "--scrollback=" + value},
                              f.env, f.cwd, 5, false);
            CHECK(result.status == 1);
            CHECK(has(result.err, "--scrollback") == (value != "0" && value != "4294967295"));
        }
    });
    test("clipboard denial", [] {
        Terminal f(true);
        f.clipboard_denied();
        f.children.pop_back();
        f.open();
        f.enter();
        f.enter();
    });
    test("ls retains output", [] {
        Terminal f;
        type("ls");
        tap(XK_Return);
        f.wait([&] { return fs::exists(f.input) && read_file(f.input) == "ls\n"; }, "shell input");
        auto listing = [] { return pixels(0xff0000) > 100; };
        f.wait(listing, "ls output");
        write_file(f.root / "resume");
        tap(XK_Return);
        f.wait([&] { return read_file(f.input) == "ls\n\n"; }, "second Enter");
        auto retained = [] {
            auto image = capture();
            return std::count(image.begin(), image.end(), orange) > 100 &&
                   std::count(image.begin(), image.end(), 0xff0000) > 100 &&
                   std::count(image.begin(), image.end(), green) > 100;
        };
        f.wait(retained, "READY, listing and prompt after second Enter");
        f.children.pop_back();
        f.start(f.gui);
        f.wait(retained, "READY, listing and prompt after reattach");
    });
}
} // namespace smoke
