#include "display.hpp"
#include <csignal>
#include <sstream>

namespace smoke
{
static int occurrences(const string &s, const string &part)
{
    int count = 0;
    for (size_t i = 0; (i = s.find(part, i)) != string::npos; i += part.size())
        count++;
    return count;
}
struct Tabs : Fixture {
    Process *viewer = nullptr;
    Window window{};
    Row work;
    Args expected;
    Path trace_path = root / "wayland.log";
    XWindowAttributes initial{};
    size_t offset = 0;
    size_t mapped_offset = 0;
    explicit Tabs(bool profile = false, bool bare = false, bool temporary = false)
    {
        cli = {build / "n2t"};
        env["SHELL"] = root / "shell";
        write_file(root / "shell", R"sh(#!/bin/sh
cd "$HOME" || exit 1
if [ -e shells ]; then color='255;128;0'; else color='0;255;0'; fi
echo $$ >> shells
printf '\033[48;2;%smREADY\033[0m\r\n' "$color"
while IFS= read -r line; do
    [ "$line" = exit ] && exit 0
    printf '%s:%s\n' "$$" "$line" >> received
done
)sh",
                   true);
        if (wayland)
            compositor();
        if (bare) {
            env.erase("SDL_RENDER_DRIVER");
            open({});
            return;
        }
        if (profile) {
            auto dir = root / ".config/n2t";
            fs::create_directories(dir);
            fs::copy_file("contrib/foot.lua", dir / "cli.lua");
        }
        open(temporary ? Args{"term", "--name", "work", "--temporary"} :
                         Args{"term", "--name", "work"});
        active(1);
        work = term(1, !temporary, "work");
    }
    void wait(std::function<bool()> condition, string message)
    {
        try {
            wait_for(
                [&] {
                    viewer->alive();
                    return condition();
                },
                message);
        } catch (...) {
            if (wayland) {
                auto log = trace();
                std::cerr << log.substr(log.size() > 800 ? log.size() - 800 : 0);
            }
            throw;
        }
    }
    void open(const Args &args)
    {
        if (wayland)
            offset = fs::file_size(trace_path);
        viewer = &launch(args);
        if (!wayland) {
            wait([] { return windows().size() == 1; }, "mapped SDL window");
            window = only_window();
        }
        // SDL can change the initial mapping before the first visible frame.
        wait([&] {
            if (wayland && !has(trace(), ".get_toplevel("))
                return false;
            auto rgb = capture();
            return (args.empty() && picker_selected()) ||
                   std::count(rgb.begin(), rgb.end(), green) > 100 ||
                   std::count(rgb.begin(), rgb.end(), orange) > 100;
        }, "initial tab frame");
        if (wayland) {
            mapped_offset = trace().size();
            return;
        }
        XSync(display, True); // X11 may reuse an earlier fixture’s window ID.
        XSelectInput(display, window, StructureNotifyMask);
        CHECK(XGetWindowAttributes(display, window, &initial) && initial.map_state == IsViewable);
    }
    string trace() { return read_file(trace_path).substr(offset); }
    int destroyed()
    {
        int count = 0;
        for (auto &line : lines(trace()))
            if (has(line, "xdg_toplevel") && has(line, ".destroy("))
                count++;
        return count;
    }
    void check_terminal(int number)
    {
        wait(
            [&] {
                // A live overview can already contain both terminals' colors.
                auto rgb = capture();
                auto count = [&](unsigned color) { return std::count(rgb.begin(), rgb.end(), color); };
                return count(number == 1 ? green : orange) > 100 &&
                       count(number == 1 ? orange : green) < 100;
            },
            "frame for terminal " + to_string(number));
        expected.push_back(lines(read_file(root / "shells")).at(number - 1) + ":");
        tap(XK_Return);
        auto log = root / "received";
        wait([&] { return fs::exists(log) && lines(read_file(log)).size() >= expected.size(); },
             "Enter");
        CHECK(lines(read_file(log)) == expected);
    }
    void check_windows()
    {
        if (wayland) {
            auto log = trace();
            CHECK(occurrences(log, ".get_toplevel(") == 1 && destroyed() == 0);
            auto shell = log.find(".get_xdg_surface(");
            CHECK(shell != string::npos);
            auto surface = log.find("wl_surface", shell);
            auto end = log.find(')', shell);
            CHECK(surface < end && end != string::npos);
            auto attach = log.substr(surface, end - surface) + ".attach(";
            CHECK(has(log, attach));
            for (auto &line : lines(log.substr(mapped_offset))) {
                if (has(line, attach))
                    CHECK(!has(line, ".attach(nil,") && !has(line, ".attach(null,") &&
                          !has(line, ".attach(wl_buffer@0,") && !has(line, ".attach(wl_buffer#0,"));
                if (has(line, "xdg_toplevel"))
                    CHECK(!has(line, ".move("));
            }
            return;
        }
        CHECK(only_window() == window);
        XWindowAttributes current{};
        CHECK(XGetWindowAttributes(display, window, &current) && current.map_state == IsViewable);
        CHECK(current.x == initial.x && current.y == initial.y);
        XEvent event{};
        CHECK(!XCheckTypedWindowEvent(display, window, UnmapNotify, &event));
        while (XCheckTypedWindowEvent(display, window, ConfigureNotify, &event))
            CHECK(event.xconfigure.x == initial.x && event.xconfigure.y == initial.y);
    }
    void active(int number, bool files = false)
    {
        check_windows();
        if (files)
            wait([] { return pixels(0x2c2a26) > 200 && pixels(green) < 100 && pixels(orange) < 100; },
                 "Files frame");
        else
            check_terminal(number);
    }
    void detach()
    {
        shortcut('d');
        CHECK(viewer->wait() == 0);
        if (wayland)
            CHECK(destroyed() == 1);
        else
            CHECK(windows().empty());
    }
    void open_picker(char key, const string &label)
    {
        shortcut(key);
        wait([&] {
            if (key == 'o') return pixels(overview_accent) > 1000;
            if (key == 's') return pixels(overview_accent) > 20 && pixels(0x282828) > 1000;
            return picker_selected();
        }, label + " picker");
        check_windows();
    }
    std::pair<int, int> focused_card(unsigned color)
    {
        int width = DisplayWidth(display, DefaultScreen(display));
        int height = DisplayHeight(display, DefaultScreen(display));
        std::pair<int, int> center;
        wait([&] {
            auto image = capture();
            // Long runs distinguish the border from labels in the same accent color.
            auto first = std::search_n(image.begin(), image.end(), width / 3, overview_accent);
            auto last = std::search_n(image.rbegin(), image.rend(), width / 3, overview_accent);
            if (first == image.end() || last == image.rend())
                return false;
            int a = first - image.begin(), b = last.base() - image.begin() - 1;
            int left = a % width, right = b % width, top = a / width, bottom = b / width;
            int x = (left + right) / 2, y = (top + bottom) / 2;
            if (left >= right || std::abs(x - width / 2) > 20 || std::abs(y - height / 2) > 40 ||
                image[y * width + left] != overview_accent ||
                image[y * width + right] != overview_accent)
                return false;
            center = {x, y};
            int count = 0;
            for (int row = top + 1; row < bottom; ++row) {
                auto start = image.begin() + row * width;
                count += std::count(start + left + 1, start + right, color);
            }
            return count >= 20;
        }, "centered overview border around RGB " + to_string(color));
        check_windows();
        return center;
    }
    void pick(char key, const string &label, const string &query)
    {
        open_picker(key, label);
        type(query);
        tap(XK_Return);
    }
    void second()
    {
        shortcut('c');
        active(2);
    }
};
static void group_exit(int sig, bool gui = false)
{
    Tabs f(false, false, true);
    f.second();
    auto before = f.sessions();
    CHECK(before.size() == 2);
    Args launches;
    for (const auto &row : before) {
        CHECK(row["persistent"] == false && row["viewers"] == 1 && row["launch_id"].isString());
        launches.push_back(row["launch_id"].asString());
    }

    auto pid = f.viewer->pid;
    if (gui) {
        auto parent = to_string(pid);
        std::istringstream children(read_file(Path("/proc") / parent / "task" / parent / "children"));
        pid = 0;
        auto binary = fs::canonical(build / "plugins/n2t-sdl");
        for (string child; children >> child;) {
            std::error_code ec;
            if (fs::canonical(Path("/proc") / child / "exe", ec) == binary)
                pid = std::stoi(child);
        }
        CHECK(pid > 0);
    }
    if (sig)
        CHECK(kill(pid, sig) == 0);
    else
        wm_request(f.window);
    auto status = f.viewer->wait();
    auto after = f.sessions();
    if (sig) {
        Args surviving;
        for (const auto &row : after) {
            CHECK(row["viewers"] == 0 && row["persistent"] == false && row["expires_in"].isUInt64());
            surviving.push_back(row["launch_id"].asString());
        }
        CHECK(std::is_permutation(launches.begin(), launches.end(), surviving.begin(), surviving.end()));
        CHECK(status == 128 + SIGTERM);
        if (gui) {
            f.command({"shutdown"});
            CHECK(f.sessions().empty());
        }
    } else {
        CHECK(after.empty());
        CHECK(status == 0);
    }
}
static void tab_cycle()
{
    Tabs f;
    auto highlight = [] {
        auto rgb = capture();
        auto it = std::search_n(rgb.begin(), rgb.end(), 16, 0xdf91ac);
        CHECK(it != rgb.end());
        return it - rgb.begin();
    };
    auto position = highlight();
    ctrl(' ');
    CHECK(highlight() == position);
    tap('c');
    f.wait([&] { return f.sessions().size() == 2; }, "new terminal");
    f.active(2);
    CHECK(highlight() > position);
    auto rows = f.sessions();
    CHECK(rows.size() == 2);
    auto second = rows[0]["id"] == f.work["id"] ? rows[1] : rows[0];
    CHECK(second["id"] != f.work["id"] && second["program"] == "term" &&
          second["persistent"] == false && second["viewers"] == 1);
    shortcut(XK_Tab);
    f.active(1);
    shortcut(XK_ISO_Left_Tab);
    f.active(2);
    shortcut('1');
    f.active(1);
    CHECK(same(f.sessions(), {f.work, second}));
    f.detach();
    CHECK(same(f.sessions(), {changed(f.work, 0), changed(second, 0)}));
    f.open({"attach", "work"});
    f.active(1);
    CHECK(same(f.sessions(), {f.work, changed(second, 1)}));
    shortcut(XK_Tab);
    f.active(2);
    CHECK(lines(read_file(f.root / "shells")).size() == 2);
}
static void overview_tab()
{
    Tabs f;
    f.second();
    constexpr unsigned blue = 0x0080ff, purple = 0xc000ff;
    auto shell = f.root / "outside";
    write_file(shell, R"sh(#!/bin/sh
printf '\033[48;2;0;128;255mREADY\033[0m\r\n'
while [ ! -e "$HOME/repaint" ]; do sleep .05; done
printf '\033[H\033[48;2;192;0;255mREADY\033[0m'
exec cat
)sh",
               true);
    f.command({"term", "--detach", "--name", "outside", "--shell", shell});
    auto rows = f.sessions();
    CHECK(rows.size() == 3 && viewers(rows) == vector<int>{0, 1, 1});
    shortcut('o');
    auto center = f.focused_card(orange);
    tap('h');
    CHECK(f.focused_card(green) == center);
    tap('j');
    CHECK(f.focused_card(blue) == center);
    write_file(f.root / "repaint");
    CHECK(f.focused_card(purple) == center);
    for (auto [key, color] : {std::pair<KeySym, unsigned>{'k', green}, {'l', orange},
                             {XK_Left, green}, {XK_Down, purple}, {XK_Up, green},
                             {XK_Right, orange}, {XK_Down, purple}}) {
        tap(key);
        CHECK(f.focused_card(color) == center);
    }
    CHECK(same(f.sessions(), rows));
    tap(XK_Escape);
    f.active(2);
    CHECK(same(f.sessions(), rows));

    shortcut('o');
    CHECK(f.focused_card(orange) == center);
    tap(XK_Left);
    CHECK(f.focused_card(green) == center);
    tap(XK_Return);
    f.active(1);
    CHECK(same(f.sessions(), rows));
}
static void overview_actions()
{
    Tabs f;
    f.second();
    auto rows = f.sessions();
    f.open_picker('o', "Overview");
    type("/work");
    tap(XK_Return);
    f.active(1);
    CHECK(same(f.sessions(), rows));
    f.open_picker('o', "Overview");
    tap(XK_Right);
    auto center = f.focused_card(orange);
    key(XK_Shift_L);
    ctrl('p');
    key(XK_Shift_L, false);
    f.wait(
        [&] {
            auto sessions = f.sessions();
            return sessions.size() == 2 && std::all_of(sessions.begin(), sessions.end(),
                                                       [](auto &r) { return r["persistent"] == true; });
        },
        "pin");
    CHECK(f.focused_card(orange) == center);
    auto before_stop = capture();
    tap('x');
    f.wait([&] { return pixels(orange) == 0 && capture() != before_stop; }, "stop confirmation");
    auto cancel = capture();
    tap(XK_Right);
    f.wait([&] { return capture() != cancel; }, "select stop");
    tap(XK_Return);
    f.wait([&] { return f.sessions() == Rows{f.work}; }, "stop selected session");
    f.focused_card(green);
    tap(XK_Escape);
    f.active(1);
    f.detach();
}
static void overview_edit()
{
    Tabs f;
    auto shift = [](KeySym sym) {
        key(XK_Shift_L);
        tap(sym);
        key(XK_Shift_L, false);
    };
    ctrl(XK_space);
    shift(XK_slash);
    f.wait([] { return pixels(0xa9b665) > 30; }, "command popup");
    tap(XK_Escape);
    f.second();
    f.open_picker('o', "Overview");
    auto rows = f.sessions();
    CHECK(rows.size() == 2);
    auto edited = rows[rows[0] == f.work ? 1 : 0];
    auto expect = [&](string action) {
        f.wait([&] { return same(f.sessions(), {f.work, edited}); }, action);
    };
    shift('h');
    tap('g');
    f.focused_card(orange);
    tap('r');
    type("test.foo");
    tap(XK_Return);
    edited["name"] = "test.foo";
    expect("rename temporary tab");
    tap('p');
    edited["persistent"] = true;
    expect("pin renamed tab");
    shift('l');
    tap('g');
    f.focused_card(green);
    tap('l');
    f.focused_card(orange);
    tap('d');
    edited["viewers"] = 0;
    expect("detach tab");
    shift('k');
    edited["viewers"] = 1;
    expect("move into window");
    shift('j');
    edited["viewers"] = 0;
    expect("move out of window");
    auto before_stop = capture();
    tap('x');
    f.wait([&] { return pixels(orange) == 0 && capture() != before_stop; }, "stop confirmation");
    tap('y');
    f.wait([&] { return f.sessions() == Rows{f.work}; }, "stop detached tab");
    tap(XK_Escape);
    f.active(1);
    shortcut('c');
    f.check_terminal(3);
    auto replacement = f.sessions();
    CHECK(replacement.size() == 2);
    shortcut('D');
    f.active(1);
    auto &detached = replacement[replacement[0] == f.work ? 1 : 0];
    CHECK(same(f.sessions(), {f.work, changed(detached, 0)}));
}
static void confirm_stop()
{
    Tabs f;
    f.second();
    auto rows = f.sessions();
    auto warning = [] { return pixels(overview_accent); };
    auto baseline = warning();
    auto prompt = [&] {
        shortcut('x');
        f.wait([&] { return warning() > baseline + 20; }, "stop prompt");
    };
    prompt();
    if (!wayland) {
        auto root = DefaultRootWindow(display);
        XSelectInput(display, root, SubstructureNotifyMask);
        auto ping = wm_request(f.window, "_NET_WM_PING");
        XEvent reply{};
        f.wait([&] { return XCheckTypedWindowEvent(display, root, ClientMessage, &reply); },
               "WM ping while confirming");
        XSelectInput(display, root, 0);
        CHECK(std::equal(ping.xclient.data.l, ping.xclient.data.l + 3, reply.xclient.data.l));
    }
    tap('q');
    tap(XK_Return);
    f.wait([&] { return warning() == baseline; }, "Cancel");
    f.active(2);
    CHECK(f.sessions() == rows);
    prompt();
    auto cancel = capture();
    tap(XK_Right);
    f.wait([&] { return capture() != cancel; }, "selection repaint");
    tap(XK_Escape);
    f.wait([&] { return warning() == baseline; }, "Escape");
    CHECK(f.sessions() == rows);
    prompt();
    tap(XK_Right);
    f.wait([&] { return capture() != cancel; }, "Stop selected");
    tap(XK_Return);
    f.active(1);
    CHECK(f.sessions() == Rows{f.work});
}
static void nvim_grid()
{
    Tabs f(true);
    auto ink = [] {
        // Compare glyph locations for the first tab in the bottom 15x37 cell row.
        auto rgb = capture();
        vector<size_t> positions;
        for (int y = 0; y < 37; y++)
            for (int x = 10; x < 100; x++) {
                size_t i = rgb.size() - (37 - y) * 1280 + x;
                if (rgb.at(i) == 0xf5eedb || rgb.at(i) == 0x928374)
                    positions.push_back(i);
            }
        return positions;
    };
    auto before = ink();
    CHECK(!before.empty());
    f.command({"nvim", "--detach", "--name", "edit[or]"});
    f.pick('w', "Running", "edit");
    f.wait([&] {
        return viewers(f.sessions()) == vector<int>{1, 1} && pixels(green) < 100 && !picker_selected();
    }, "Neovim tab");
    f.check_windows();
    CHECK(ink() == before);
    // Let an AppImage unmount before the fixture removes its runtime directory.
    key(XK_Shift_L);
    tap(XK_semicolon);
    key(XK_Shift_L, false);
    tap('q');
    tap(XK_Return);
    f.wait([&] { return f.sessions() == Rows{f.work}; }, "Neovim exit");
    f.active(1);
    CHECK(ink() == before);
}
static void files_picker()
{
    Tabs f(true);
    f.second();
    f.pick(' ', "All", "files");
    f.active(3, true);
    Args programs;
    for (auto &row : f.sessions()) {
        CHECK(row["viewers"] == 1);
        programs.push_back(row["program"].asString());
    }
    std::sort(programs.begin(), programs.end());
    CHECK(programs == Args{"files", "term", "term"});
    shortcut(XK_ISO_Left_Tab);
    f.active(2);
    shortcut('1');
    f.active(1);
    shortcut(XK_ISO_Left_Tab);
    f.active(3, true);
    shortcut(XK_Tab);
    f.active(1);
    auto rows = f.sessions();
    Rows detached, remaining;
    string id;
    for (auto &r : rows) {
        detached.push_back(changed(r, 0));
        if (r["program"] == "term" && r != f.work)
            id = r["id"].asString();
        else
            remaining.push_back(changed(r, 1));
    }
    CHECK(!id.empty() && remaining.size() == 2);
    f.detach();
    CHECK(same(f.sessions(), detached));
    f.command({"stop", id});
    f.open({"attach", "work"});
    f.active(1);
    shortcut(XK_Tab);
    f.active(2, true);
    CHECK(same(f.sessions(), remaining));
}
void tabs_tests()
{
    if (wayland) {
        test("Foot selection and right Ctrl new tab", [] {
            Tabs f(true);
            // Drag across READY in the Foot profile's 15 × 37 cells.
            CHECK(XTestFakeMotionEvent(display, 0, 3, 18, 0));
            CHECK(XTestFakeButtonEvent(display, 1, True, 0));
            CHECK(XTestFakeMotionEvent(display, 0, 70, 18, 0));
            XSync(display, False);
            f.wait([] {
                auto row = capture(DefaultRootWindow(display), 0, 0, 75, 37);
                return std::count(row.begin(), row.end(), 0xa9b665) > 1500 &&
                       std::count(row.begin(), row.end(), 0xffffff) > 50;
            }, "Foot selection colors");
            CHECK(XTestFakeButtonEvent(display, 1, False, 0));
            key(XK_Control_R);
            tap(XK_space);
            key(XK_Control_R, false);
            tap('c');
            f.active(2);
        });
        test("bare Wayland picker", [] {
            Tabs f(false, true);
            f.wait(picker_selected, "Wayland picker");
            f.check_windows();
            type("trml");
            tap(XK_Return);
            f.active(1);
            CHECK(f.destroyed() == 0);
            f.detach();
        });
    } else {
        test("named close", [] {
            Tabs f;
            wm_request(f.window);
            CHECK(f.viewer->wait() == 0);
            CHECK(f.sessions() == Rows{changed(f.work, 0)});
            f.open({"attach", "work"});
            f.active(1);
            CHECK(f.sessions() == Rows{f.work});
        });
        test("window close stops temporary tabs", [] { group_exit(0); });
        test("GUI SIGTERM starts temporary tab grace", [] { group_exit(SIGTERM, true); });
        for (int sig : {SIGTERM, SIGHUP, SIGINT})
            test("coordinator signal " + to_string(sig) + " starts temporary tab grace",
                 [=] { group_exit(sig); });
    }
    test("read-only shortcuts leave the session attached", [] {
        Tabs f;
        f.detach();
        f.open({"attach", "work", "--read-only"});
        f.wait([] { return pixels(green) > 100; }, "read-only terminal");
        if (!wayland)
            focus(f.window);
        shortcut('p');
        shortcut('x');
        tap('y');
        shortcut('d');
        f.open_picker('o', "Overview");
        CHECK(f.sessions() == Rows{f.work});
    });
    test("tab cycle", tab_cycle);
    test("overview tab navigation", overview_tab);
    test("overview search, pin and stop", overview_actions);
    test("command popup and overview edits", overview_edit);
    test("cancel temporary pickers", [] {
        Tabs f;
        f.second();
        fs::create_directory(f.root / "project");
        auto rows = f.sessions();
        const std::pair<char, const char *> modes[] = {
            {' ', "All"}, {'w', "Running"}, {'f', "Folders"}, {'s', "Tree"}, {'o', "Overview"}};
        for (auto [key, label] : modes) {
            f.open_picker(key, label);
            tap(XK_Escape);
            f.active(2);
            CHECK(same(f.sessions(), rows));
        }
        f.detach();
    });
    test("duplicate and exit", [] {
        Tabs f;
        f.second();
        auto rows = f.sessions();
        f.pick('w', "Running", "work");
        f.active(1);
        CHECK(same(f.sessions(), rows));
        shortcut(XK_Tab);
        f.active(2);
        type("exit");
        tap(XK_Return);
        f.active(1);
        CHECK(f.sessions() == Rows{f.work});
    });
    test("confirm stop", confirm_stop);
    test("separate window", [] {
        Tabs f;
        shortcut('C');
        f.wait([] { return pixels(orange) > 100; }, "second terminal");
        if (wayland)
            CHECK(occurrences(f.trace(), ".get_toplevel(") == 2);
        else
            CHECK(windows().size() == 2);
        shortcut('d');
        f.wait([&] { return viewers(f.sessions()) == vector<int>{0, 1}; }, "independent detach");
        auto rows = f.sessions();
        CHECK(std::find(rows.begin(), rows.end(), f.work) != rows.end());
    });
    const char *path = getenv("PATH");
    std::istringstream paths(path ? path : "");
    bool nvim = false;
    for (string dir; std::getline(paths, dir, ':');)
        if (access((Path(dir) / "nvim").c_str(), X_OK) == 0)
            nvim = true;
    if (nvim && fs::exists(build / "n2t-nvim"))
        test("Neovim grid", nvim_grid);
    else
        std::cerr << "Skipping Neovim grid (Neovim unavailable)\n";
    test("Files picker", files_picker);
}
} // namespace smoke
