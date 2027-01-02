// Reuse the private pipe-connected sshd without running the unrelated SSH suite.
#define N2T_SMOKE_CONNECT
#include "ssh_cli.cpp"
#include "../../gui/n2t_gui_defaults.h"
#include <SDL3/SDL.h>
#include <fcntl.h>
#include <sstream>

namespace smoke
{
static void sync_dialog(Window w)
{
    // SDL processes earlier X11 events before replying to the ping.
    auto root = DefaultRootWindow(display);
    XSelectInput(display, root, SubstructureNotifyMask);
    auto ping = wm_request(w, "_NET_WM_PING");
    XEvent reply{};
    wait_for([&] {
        if (SDL_WasInit(SDL_INIT_VIDEO))
            SDL_PumpEvents();
        return XCheckTypedWindowEvent(display, root, ClientMessage, &reply);
    }, "dialog ping");
    XSelectInput(display, root, 0);
    CHECK(std::equal(ping.xclient.data.l, ping.xclient.data.l + 3, reply.xclient.data.l));
}

static void dialog(Process &p, const string &name, unsigned accent = overview_accent)
{
    wait_for(
        [&] {
            p.alive();
            std::map<Window, string> titles;
            windows(&titles);
            return titles.size() == 1 && has(titles.begin()->second, name);
        },
        name);
    wait_for([&] { return pixels(name == "SSH confirmation" ? 0x282828 : accent) > 100; },
             "initial dialog frame");
    auto w = only_window();
    focus(w);
    Window current;
    int revert;
    XGetInputFocus(display, &current, &revert);
    CHECK(current == w);
    sync_dialog(w);
}

static void paste(const string &text)
{
    static const Atom utf8 = XInternAtom(display, "UTF8_STRING", False);
    static bool requested;
    CHECK(SDL_SetClipboardText(text.c_str()));
    sync_dialog(only_window());
    requested = false;
    SDL_SetX11EventHook([](void *, XEvent *event) {
        if (event->type == SelectionRequest && event->xselectionrequest.target == utf8)
            requested = true;
        return true;
    }, nullptr);
    ctrl(XK_v);
    wait_for([] {
        SDL_PumpEvents();
        return requested;
    }, "clipboard request for UTF8_STRING");
    SDL_SetX11EventHook(nullptr, nullptr);
}

static void appearance()
{
    Fixture f;
    f.env["N2T_THEME"] = "accent=00ff00ff,bg=112233ff";
    std::istringstream metrics(run({build / "n2t-gui", "--measure-font"}, f.env, f.cwd).out);
    int cw, ch;
    CHECK(metrics >> cw >> ch);
    auto title = [&] {
        Process p({build / "n2t-connect", "--login"}, f.env, f.cwd);
        dialog(p, "Connect", green);
        auto w = only_window();
        XWindowAttributes attr{};
        CHECK(XGetWindowAttributes(display, w, &attr) && attr.height == 15 * ch);
        auto image = capture(w, 0, ch, 20 * cw, ch);
        CHECK(image.front() == 0x112233);
        CHECK(std::any_of(image.begin(), image.end(), [&](auto c) { return c != image.front(); }));
        tap(XK_Escape);
        CHECK(p.wait() == 0);
        return image;
    };
    auto standalone = title();
    f.env["N2T_TERM_CELL_W"] = to_string(cw);
    f.env["N2T_TERM_CELL_H"] = to_string(ch);
    CHECK(title() == standalone);
    f.env["N2T_TERM_FONT_SIZE"] = to_string(N2T_GUI_DEFAULT_FONT_SIZE);
    CHECK(title() == standalone);
    f.env["N2T_TERM_FONT_PATH"] = "monospace";
    f.env["N2T_TERM_FONT_SIZE"] = "16";
    CHECK(title() != standalone);
}

static void scaled_login()
{
    Fixture f;
    // XRandR can advertise a larger desktop than the Xvfb screen.
    auto screen = DefaultScreen(display);
    f.env[SDL_HINT_DISPLAY_USABLE_BOUNDS] = "0,0," + to_string(DisplayWidth(display, screen)) +
                                           "," + to_string(DisplayHeight(display, screen));
    // 80 by 15 cells make a square taller than the test display.
    f.env["N2T_TERM_CELL_W"] = "12";
    f.env["N2T_TERM_CELL_H"] = "64";
    Process p({build / "n2t-connect", "--login"}, f.env, f.cwd);
    dialog(p, "Connect");
    XWindowAttributes attr{};
    CHECK(XGetWindowAttributes(display, only_window(), &attr));
    CHECK(attr.width == attr.height && attr.height == DisplayHeight(display, screen));
    // Click Cancel at column 60, row 12.5 in logical coordinates.
    CHECK(XTestFakeMotionEvent(display, -1, attr.x + attr.width * 3 / 4,
                               attr.y + attr.height * 5 / 6, 0));
    CHECK(XTestFakeButtonEvent(display, 1, True, 0));
    CHECK(XTestFakeButtonEvent(display, 1, False, 0));
    XSync(display, False);
    CHECK(p.wait() == 0);
}

static void compact_grid(Fixture &f)
{
    f.env["N2T_TERM_CELL_W"] = "10";
    f.env["N2T_TERM_CELL_H"] = "20";
    f.env["N2T_TERM_FONT_SIZE"] = "16";
}

static void login()
{
    Fixture f;
    compact_grid(f);
    f.env["N2T_THEME"] = "bg=ffffffff,fg=000000ff,status_bg=000000ff,status_fg=ffffffff";
    auto output = f.root / "login";
    int fd = open(output.c_str(), O_WRONLY | O_CREAT | O_EXCL, 0600);
    CHECK(fd >= 0);
    Process p({build / "n2t-connect", "--login"}, f.env, f.cwd, fd);
    close(fd);
    dialog(p, "Connect");
    auto w = only_window();
    auto footer = capture(w, 300, 260, 80, 20);
    CHECK(std::any_of(footer.begin(), footer.end(), [&](auto c) { return c != footer.front(); }));
    focus(DefaultRootWindow(display));
    XClearArea(display, w, 300, 260, 80, 20, False);
    focus(w);
    wait_for([&] { return capture(w, 300, 260, 80, 20) == footer; }, "footer after focus");
    type("a");
    wait_for([&] {
        auto typed = capture(w, 32, 80, 8, 20);
        return std::any_of(typed.begin(), typed.end(), [](auto c) { return c != 0; });
    }, "text on field background");
    XResizeWindow(display, w, 800, 400);
    XFlush(display);
    wait_for([] { return capture(only_window(), 675, 325, 1, 1).front() == overview_accent; },
             "resized Connect button");
    paste("ñ");
    type("b");
    tap(XK_Tab);
    type("host");
    tap(XK_Return);
    p.alive();
    tap(XK_Left);
    tap(XK_BackSpace);
    tap(XK_Tab);
    paste("bad\nname");
    tap(XK_Return);
    p.alive();
    ctrl(XK_u);
    type("-host");
    tap(XK_Return);
    p.alive();
    tap(XK_Home);
    tap(XK_Delete);
    tap(XK_End);
    paste("ñ");
    tap(XK_Return);
    p.alive();
    tap(XK_BackSpace);
    paste("@");
    tap(XK_Return);
    p.alive();
    tap(XK_BackSpace);
    paste(":1");
    paste(string(503, 'x'));
    tap(XK_Return);
    p.alive();
    tap(XK_BackSpace);
    tap(XK_Return);
    CHECK(p.wait() == 0 && read_file(output) == "ab@host:1" + string(502, 'x') + "\n");
}

static void prompt(string mode, string name, int status, string output, char shortcut = 0)
{
    Fixture f;
    compact_grid(f);
    f.env["N2T_THEME"] = "cursor=00ff00ff";
    if (!mode.empty())
        f.env["SSH_ASKPASS_PROMPT"] = mode;
    int fd[2];
    CHECK(pipe2(fd, O_CLOEXEC) == 0);
    string question = "Test password:";
    if (mode == "confirm")
        question = "Host dummy.invalid\nED25519 key fingerprint is SHA256:" + string(43, 'A') + ".";
    Process p({build / "n2t-connect", question}, f.env, f.cwd, fd[1]);
    close(fd[1]);
    dialog(p, name);
    if (mode.empty()) {
        auto field = [] {
            SDL_PumpEvents();
            return capture(only_window(), 3 * 10, 10 * 20, 74 * 10, 20);
        };
        // X11 maps the window before SDL presents the first frame.
        wait_for([&] { return field().front() == green; }, "password cursor");
        auto empty = field();
        type("iiii");
        wait_for([&] { return field()[4 * 10] == green; }, "cursor after four characters");
        auto masked = field();
        CHECK(masked != empty);
        ctrl(XK_u);
        wait_for([&] { return field() == empty; }, "cleared password");
        paste("é猫👩‍💻🇪🇸");
        wait_for([&] { return field() == masked; }, "four masked characters");
        tap(XK_Left);
        tap(XK_BackSpace);
        tap(XK_Delete);
        tap(XK_BackSpace);
        tap(XK_BackSpace);
        wait_for([&] { return field() == empty; }, "empty field after grapheme deletion");
        paste("añbw");
        wait_for([&] { return field() == masked; }, "four masked characters");
    } else if (mode == "confirm") {
        wait_for([] {
            auto last = capture(only_window(), 77 * 10, 3 * 20, 10, 20);
            return std::any_of(last.begin(), last.end(), [&](auto c) { return c != last.front(); });
        }, "last fingerprint character");
        if (shortcut ? output.empty() : !output.empty())
            tap(XK_Tab);
    }
    if (shortcut) {
        bool shift = shortcut == 'Y' || shortcut == 'N';
        if (shift) key(XK_Shift_L);
        tap(shortcut == 'Y' || shortcut == 'y' ? XK_y : XK_n);
        if (shift) key(XK_Shift_L, false);
    } else
        tap(XK_Return);
    CHECK(p.wait() == status);
    char buf[64];
    auto size = read(fd[0], buf, sizeof buf);
    close(fd[0]);
    CHECK(size >= 0 && string(buf, size) == output);
}

static void small_confirmation()
{
    Fixture f;
    compact_grid(f);
    // The dialog grows to fit short rows. Constrain its width below the modal's minimum.
    f.env[SDL_HINT_DISPLAY_USABLE_BOUNDS] = "0,0,64,800";
    f.env["N2T_TERM_CELL_W"] = "1";
    f.env["N2T_TERM_CELL_H"] = "10";
    f.env["SSH_ASKPASS_PROMPT"] = "confirm";
    int fd[2];
    CHECK(pipe2(fd, O_CLOEXEC) == 0);
    Process p({build / "n2t-connect", "Fixture question"}, f.env, f.cwd, fd[1]);
    close(fd[1]);
    // The resize hint uses the window background instead of the modal panel.
    dialog(p, "confirmation", 0x141617);
    tap(XK_y);
    tap(XK_Tab);
    tap(XK_Return);
    p.alive();
    tap(XK_Escape);
    CHECK(p.wait() == 1);
    char byte;
    CHECK(read(fd[0], &byte, 1) == 0);
    close(fd[0]);
}

static Path child(Process &p, string name)
{
    auto pid = to_string(p.pid);
    std::istringstream children(read_file("/proc/" + pid + "/task/" + pid + "/children"));
    for (string id; children >> id;) {
        auto path = Path("/proc") / id;
        std::error_code ec;
        if (fs::read_symlink(path / "exe", ec).filename() == name)
            return path;
    }
    fail("missing child " + name);
}

static void fallback()
{
    Remote f(true);
    auto bin = f.remote / "build '$(touch injected)'";
    fs::create_directory(bin);
    fs::copy_file(build / "n2t", bin / "n2t");
    auto env = environment(f.remote);
    env["XDG_STATE_HOME"] = f.remote / "state dir";
    env["N2T_PLUGIN_PATH"] = build / "plugins";
    run({bin / "n2t", "--help"}, env, f.remote);
    auto record = Path(env["XDG_STATE_HOME"]) / "n2t/bin-path";
    CHECK(read_file(record) == (bin / "n2t").string() + "\n");
    CHECK(fs::status(record).permissions() == (fs::perms::owner_read | fs::perms::owner_write));

    // Keep an installed system n2t out of this fixture's search path.
    env["PATH"] = f.remote;
    fs::create_symlink("/usr/bin/touch", f.remote / "touch");
    string script = "#!/bin/sh\ncd " + quote(f.remote) + " || exit 1\n"
                    "echo \"$SSH_ORIGINAL_COMMAND\" >> commands\nexec env -i";
    for (auto &[key, value] : env)
        script += " " + quote(key + "=" + value);
    write_file(f.root / "remote-command", script + " /bin/sh -c \"$SSH_ORIGINAL_COMMAND\"\n", true);
    write_file(f.shell, reconnect_shell, true);
    auto &p = f.launch({"term", "--shell", f.shell});
    // Sample the screen while the terminal window settles to its final size.
    wait_for([&] {
        p.alive();
        return windows().size() == 1 && pixels(green) > 100;
    }, "rendered remote terminal", 10);
    wm_request(only_window());
    CHECK(p.wait() == 0);
    auto commands = read_file(f.remote / "commands");
    CHECK(commands.find("n2t _rpc") == 0 && commands.rfind("n2t _rpc") == 0);
    CHECK(has(commands, quote(bin / "n2t") + " _rpc"));
    CHECK(has(commands, quote(bin / "n2t") + " _view "));
    CHECK(!fs::exists(f.remote / "injected"));
}

static void workflow()
{
    Remote f(true);
    auto helper = f.cwd / "n2t-connect";
    fs::create_symlink(build / "n2t-connect", helper);
    auto user = string(getpwuid(getuid())->pw_name);
    auto host = user + "@n2t-smoke";
    f.cli = {f.cwd / "n2t", "connect"};
    auto config = f.root / "ssh.conf";
    write_file(config,
               "HostName 127.0.0.1\nHostKeyAlias n2t-smoke\nStrictHostKeyChecking accept-new\n"
               "NumberOfPasswordPrompts 1\n" +
                   read_file(config));
    auto known = f.root / "known_hosts";
    write_file(known);
    int err[2];
    CHECK(pipe2(err, O_CLOEXEC) == 0);
    auto &cancel = f.start(f.cli, err[1]);
    close(err[1]);
    dialog(cancel, "Connect");
    tap(XK_Escape);
    CHECK(cancel.wait() == 0 && windows().empty());
    char byte;
    CHECK(read(err[0], &byte, 1) == 0);
    close(err[0]);

    // Encrypt only the fixture identity. A fresh BatchMode connection cannot use it.
    auto env = f.env;
    env["SSH_ASKPASS"] = helper;
    env["SSH_ASKPASS_REQUIRE"] = "force";
    Process encrypt({"ssh-keygen", "-q", "-p", "-f", f.root / "user"}, env, f.cwd);
    for (int i = 0; i < 2; ++i) {
        dialog(encrypt, "SSH authentication");
        type("q7fixture9");
        tap(XK_Return);
    }
    CHECK(encrypt.wait() == 0);

    write_file(f.shell, "#!/bin/sh\nprintf '\\033[48;2;0;255;0mREADY\\033[0m\\r\\n'\nexec cat\n",
               true);
    run({build / "n2t", "term", "--detach", "--shell", f.shell}, environment(f.remote), f.remote);
    enum { reject, denied, cancel_picker, attach };
    for (auto attempt : {reject, denied, cancel_picker, attach}) {
        if (attempt == attach)
            write_file(known, "n2t-smoke " + read_file(f.root / "host.pub"));
        auto trusted = read_file(known);
        auto &p = f.launch();
        dialog(p, "Connect");
        for (char c : user) {
            bool shift = c == '_' || (c >= 'A' && c <= 'Z');
            if (shift)
                key(XK_Shift_L);
            tap(c);
            if (shift)
                key(XK_Shift_L, false);
        }
        tap(XK_Tab);
        type("n2t-smoke");
        tap(XK_Return);
        dialog(p, attempt == attach ? "SSH authentication" : "SSH confirmation");
        auto master = child(p, "ssh");
        auto vars = read_file(master / "environ");
        CHECK(has(vars, "SSH_ASKPASS=" + helper.string()) &&
              has(vars, "SSH_ASKPASS_REQUIRE=force"));
        auto cmd = read_file(master / "cmdline");
        std::replace(cmd.begin(), cmd.end(), '\0', '\n');
        auto args = lines(cmd);
        auto flag = std::find(args.begin(), args.end(), "-S");
        CHECK(flag != args.end() && flag + 1 != args.end());
        Path socket = flag[1];
        CHECK(fs::status(socket.parent_path()).permissions() == fs::perms::owner_all);
        if (attempt != attach) {
            if (attempt != reject)
                tap(XK_Tab);
            tap(XK_Return);
        }
        if (attempt != reject) {
            if (attempt != attach)
                dialog(p, "SSH authentication");
            type(attempt == denied ? "wrong" : "q7fixture9");
            tap(XK_Return);
        }
        bool accepted = attempt == cancel_picker || attempt == attach;
        if (accepted) {
            wait_for([&] {
                p.alive();
                return windows().size() == 1 && pixels(selection) > 1000;
            }, "rendered remote session picker", 10);
            auto w = only_window();
            focus(w);
            if (attempt == attach)
                XSelectInput(display, w, StructureNotifyMask);
            CHECK(fs::is_socket(socket));
            auto picker = read_file(child(p, "n2t") / "environ");
            CHECK(has(picker, "N2T_SSH_CONTROL_HOST=" + host));
            CHECK(has(picker, "N2T_SSH_CONTROL_PATH=" + socket.string()));
            CHECK(!has(picker, "SSH_ASKPASS") && !has(picker, "q7fixture9"));
            if (attempt == cancel_picker)
                tap(XK_Escape);
            else {
                tap(XK_Return);
                wait_for(
                    [&] {
                        p.alive();
                        return windows() == Windows{w} && pixels(green) > 100;
                    },
                    "remote terminal");
                CHECK(fs::exists(f.remote / "bridge.pid"));
                XEvent event{};
                CHECK(!XCheckTypedWindowEvent(display, w, UnmapNotify, &event));
                wm_request(w);
            }
        }
        CHECK(p.wait() == (accepted ? 0 : 1));
        CHECK(windows().empty() && !fs::exists(master) && !fs::exists(socket.parent_path()));
        CHECK(read_file(known) == trusted && !fs::exists(f.cwd / "n2t.sock"));
    }
}

void ssh_tests()
{
    CHECK(SDL_SetHintWithPriority(SDL_HINT_VIDEO_DRIVER, "x11", SDL_HINT_OVERRIDE));
    CHECK(SDL_Init(SDL_INIT_VIDEO));
    test("GUI font metrics and theme", appearance);
    test("scaled login", scaled_login);
    test("editable invalid login", login);
    test("masked askpass", [] { prompt("", "SSH authentication", 0, "añbw\n"); });
    SDL_Quit();
    test("confirmation defaults to cancel", [] { prompt("confirm", "SSH confirmation", 1, ""); });
    test("explicit confirmation", [] { prompt("confirm", "SSH confirmation", 0, "yes\n"); });
    test("small grid only allows cancellation", small_confirmation);
    for (char c : string("yYnN"))
        test(string("confirmation shortcut ") + c, [c] {
            bool yes = c == 'y' || c == 'Y';
            prompt("confirm", "SSH confirmation", yes ? 0 : 1, yes ? "yes\n" : "", c);
        });
    test("notice", [] { prompt("none", "SSH notice", 0, ""); });
    test("remote executable outside PATH", fallback);
    test("connect to private sshd", workflow);
}
} // namespace smoke
