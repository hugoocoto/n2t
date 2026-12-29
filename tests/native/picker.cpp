#include "display.hpp"
#include <SDL3/SDL.h>
#include <sstream>

namespace smoke
{
constexpr int read_only_height = 4;
struct Picker : Fixture {
    Path config = root / ".config/n2t/cli.lua";
    Picker()
    {
        cli = {build / "n2t"};
        cwd = root / "working directory";
        fs::create_directory(cwd);
        env["SHELL"] = root / "shell";
        write_file(root / "shell", R"sh(#!/bin/sh
pwd >> "$HOME/started"
color='0;255;0'
if [ "$PWD" = "$HOME/lilac.dev" ]; then color='255;128;0'; fi
printf '\n\n                    \033[48;2;%smREADY\033[0m\r\n' "$color"
while IFS= read -r line; do
    printf '%s\n' "$line" >> "$HOME/input"
    pwd >> "$HOME/input-cwd"
done
)sh",
                   true);
    }
    void terminal()
    {
        wait_for([] { return pixels(green) > 100; }, "terminal READY");
        CHECK(lines(read_file(root / "started")) == Args{cwd});
    }
    void picker()
    {
        wait_for(picker_selected, "picker selection");
        focus(only_window());
    }
    void overview()
    {
        launch({"picker", "--overview"});
        wait_for([] { return pixels(overview_accent) > 1000; }, "graphical overview");
        focus(only_window());
    }
    void configure(string settings)
    {
        fs::create_directories(config.parent_path());
        write_file(config, "return {term={" + settings + "}}\n");
    }
    void orchid() { command({"term", "--name", "orchid", "--detach"}); }
};
static Path child(Process &parent, string name)
{
    auto task = Path("/proc") / to_string(parent.pid) / "task";
    vector<Path> matches;
    for (auto &t : fs::directory_iterator(task)) {
        std::istringstream children(read_file(t.path() / "children"));
        for (string pid; children >> pid;) {
            auto path = Path("/proc") / pid;
            std::error_code ec;
            if (fs::canonical(path / "exe", ec) == fs::canonical(build / name))
                matches.push_back(path);
        }
    }
    CHECK(matches.size() == 1);
    return matches[0];
}

// Independent half-size reference from a native read-only window.
static Image reference(Picker &f, Args args)
{
    Process gui(args, f.env, f.cwd);
    wait_for(
        [&] {
            gui.alive();
            return pixels(green) > 100;
        },
        "native grid");
    auto rgb = capture(only_window(), 0, read_only_height, 160, 80);
    Image half;
    // Desktop previews use nearest-neighbor sampling at pixel centers.
    for (int y = 1; y < 80; y += 2)
        for (int x = 1; x < 160; x += 2)
            half.push_back(rgb[y * 160 + x]);
    return half;
}
static void preview_font()
{
    Picker f;
    auto font = fs::absolute("thirdparty/ghostty/src/font/res/JetBrainsMonoNerdFont-Regular.ttf");
    f.configure("font_path=\"" + font.string() + "\", font_size=28, cell_w=16, cell_h=32");
    // The raw window supplies native glyphs for both samples, one per line.
    string orchid = "\\033[48;2;0;255;0mMgj0\\033[1mMgj0\\033[0m\\r\\n";
    string plain = "\\033[48;2;0;255;0mpQ1x\\033[1mpQ1x\\033[0m\\r\\n";
    write_file(f.root / "shell", "#!/bin/sh\nprintf '" + orchid + "'\nread line\n", true);
    write_file(f.root / "raw", "#!/bin/sh\nprintf '" + plain + orchid + "'\nread line\n", true);
    Args grid = {"--width", "596", "--height", "634", "--cell-w", "20", "--cell-h", "40"};
    f.command(Args{"term", "--name", "orchid", "--detach"} + grid);
    f.start(Args{build / "n2t-term", "--session", "plain", "--shell", f.root / "raw"} + grid);
    wait_for([&] { return f.sessions().size() == 2; }, "raw session");
    Args profile = {"--font-path", font, "--font-size", "28"};
    Args raw = {build / "n2t-gui", "--connect", "unix://", "--read-only",
                "--width", "596", "--height", to_string(634 + read_only_height), "--session"};
    auto native = reference(f, raw + Args{"plain"} + profile);
    auto fallback = reference(f, raw + Args{"plain"});
    CHECK(native != fallback);
    bool bold = false;
    for (size_t i = 0; i < native.size(); i += 80)
        bold |= !std::equal(native.begin() + i, native.begin() + i + 40, native.begin() + i + 40);
    CHECK(bold);
    f.overview();
    auto window = only_window();
    // The center card has 11 rows including its label and 3px of bottom padding.
    XResizeWindow(display, window, 1024, 800);
    XSync(display, False);
    focus(window);
    for (string name : {"orchid", "plain"}) {
        if (name == "plain") tap(XK_Down);
        wait_for([&] {
            auto actual = capture(window, (1008 - 596 / 2) / 2, 8 * 32, 80, 20);
            // Compare glyph coverage independently of blending on the scaled texture.
            auto difference = [&](const Image &sample) {
                size_t start = name == "plain" ? 0 : actual.size();
                int count = 0;
                for (size_t i = 0; i < actual.size(); ++i)
                    count += (actual[i] == green) != (sample[start + i] == green);
                return count;
            };
            return actual.front() == green && difference(native) < difference(fallback);
        }, "selected overview font for " + name);
    }
}
static void overview_switch()
{
    Picker f;
    auto &viewer = f.launch({"term", "--name", "orchid"});
    f.terminal();
    auto w = only_window();
    f.command({"board", "--name", "paper", "--detach"});
    shortcut('o');
    auto both = [] {
        auto image = capture();
        return std::count(image.begin(), image.end(), green) > 20 &&
               std::count(image.begin(), image.end(), 0xf8fafc) > 1000;
    };
    wait_for(both, "current tab and detached board previews");
    CHECK(only_window() == w);
    ctrl('n');
    ctrl('p');
    tap(XK_Down);
    CHECK(viewers(f.sessions()) == vector<int>{0, 1});
    tap(XK_Return);
    wait_for([] { return pixels(0xf8fafc) > 250000; }, "board rendered");
    CHECK(only_window() == w);
    CHECK(viewers(f.sessions()) == vector<int>{0, 1});
    shortcut('o');
    wait_for(both, "board and parked terminal previews");
    tap(XK_Down);
    key(XK_Shift_L);
    tap('k');
    key(XK_Shift_L, false);
    wait_for([&] { return viewers(f.sessions()) == vector<int>{1, 1}; }, "restore terminal");
    tap(XK_Return);
    wait_for([] { return pixels(0xf8fafc) < 1000; }, "select restored tab");
    f.terminal();
    CHECK(viewers(f.sessions()) == vector<int>{1, 1});
    shortcut('d');
    CHECK(viewer.wait() == 0);
    f.overview();
    wait_for(both, "previews of both saved tabs");
    auto picker = only_window();
    focus(picker);
    tap('h');
    tap('l');
    CHECK(viewers(f.sessions()) == vector<int>{0, 0});
    tap(XK_Return);
    wait_for([] { return pixels(0xf8fafc) > 250000; }, "select the second saved tab");
    CHECK(viewers(f.sessions()) == vector<int>{1, 1});
    CHECK(only_window() == picker);
    shortcut('d');
}
void picker_tests()
{
    test("bare picker keeps its window on launch", [] {
        Picker f;
        auto &p = f.launch();
        f.picker();
        CHECK(fs::equivalent(Path("/proc") / to_string(p.pid) / "exe", build / "n2t"));
        auto gui = child(p, "plugins/n2t-sdl");
        auto w = only_window();
        CHECK(f.sessions().empty());
        XSelectInput(display, w, StructureNotifyMask);
        XWindowAttributes initial{};
        CHECK(XGetWindowAttributes(display, w, &initial));
        type("trml");
        tap(XK_Return);
        f.terminal();
        f.term(1, false);
        CHECK(only_window() == w && child(p, "plugins/n2t-sdl") == gui);
        XEvent event{};
        CHECK(!XCheckTypedWindowEvent(display, w, UnmapNotify, &event));
        while (XCheckTypedWindowEvent(display, w, ConfigureNotify, &event))
            CHECK(event.xconfigure.x == initial.x && event.xconfigure.y == initial.y);
        shortcut('d');
    });
    for (string mode : {"--running", "--folders", "--overview", "--tree"}) {
        test("bare picker " + mode + " cancels", [=] {
            Picker f;
            bool empty = mode == "--overview" || mode == "--tree";
            if (!empty)
                f.orchid();
            auto before = f.sessions();
            CHECK(before.size() == (empty ? 0u : 1u));
            auto &p = f.launch({"picker", mode});
            if (empty) {
                wait_for([] { return pixels(0xd4be98) > 20; }, "empty session list");
                focus(only_window());
            } else {
                f.picker();
            }
            child(p, "plugins/n2t-sdl");
            tap(XK_Escape);
            CHECK(p.wait() == 0 && windows().empty() && f.sessions() == before);
        });
    }
    test("folder terminal", [] {
        Picker f;
        auto folder = f.root / "lilac.dev";
        fs::create_directory(folder);
        f.launch({"term", "--name", "orchid"});
        f.terminal();
        auto w = only_window();
        auto original = f.term(1, true, "orchid");
        auto open_folder = [&] {
            shortcut('f');
            f.picker();
            CHECK(only_window() == w);
        };
        focus(w);
        open_folder();
        tap(XK_Escape);
        f.terminal();
        CHECK(f.single() == original);
        Rows prior{original};
        auto select_folder = [&] {
            open_folder();
            type("lilac");
            tap(XK_Return);
            wait_for([] { return !picker_selected() && pixels(orange) > 100; }, "folder tab");
            CHECK(only_window() == w);
            auto rows = f.sessions();
            CHECK(rows.size() == prior.size() + 1);
            for (auto &old : prior) {
                auto it = std::find_if(rows.begin(), rows.end(), [&](const Row &r) {
                    return r["id"] == old["id"];
                });
                CHECK(it != rows.end() && (*it)["persistent"] == old["persistent"]);
                rows.erase(it);
            }
            auto &term = rows.front();
            CHECK(term["program"] == "term" && term["persistent"] == false);
            CHECK(term["name"] != folder.filename().string());
            for (auto &old : prior)
                CHECK(term["id"] != old["id"]);
            prior.push_back(term);
        };
        select_folder();
        shortcut('1');
        wait_for([] { return pixels(green) > 100; }, "original terminal frame");
        tap(XK_Return);
        auto input = f.root / "input-cwd";
        wait_for([&] { return fs::exists(input) && lines(read_file(input)) == Args{f.cwd}; },
                 "input in original tab");
        select_folder();
        tap(XK_Return);
        wait_for([&] { return fs::exists(input) && lines(read_file(input)) == Args{f.cwd, folder}; },
                 "input in original then second folder tab");
        CHECK(lines(read_file(f.root / "started")) == Args{f.cwd, folder, folder});
    });
    test("Image without a path", [] {
        Picker f;
        f.launch({"term", "--name", "orchid"});
        f.terminal();
        auto w = only_window();
        shortcut(' ');
        f.picker();
        type("image");
        tap(XK_Return);
        wait_for(
            [&] { return windows() == Windows{w} && pixels(overview_accent) > 1000; },
            "Image path prompt");
        auto rows = f.sessions();
        CHECK(rows.size() == 2 && (rows[0]["program"] == "image" || rows[1]["program"] == "image"));
        focus(w);
        tap(XK_Escape);
        wait_for([&] { return windows() == Windows{w} && f.sessions().size() == 1; },
                 "Image closed");
        f.terminal();
    });
    test("picker grid click", [] {
        Picker f;
        f.configure("cell_w=13, cell_h=27, font_size=21");
        auto &p = f.launch();
        f.picker();
        auto w = only_window();
        auto selected = [&](int row) {
            auto strip = capture(w, 13, 54, 1, 54);
            return std::count(strip.begin(), strip.end(), selection) == 27 &&
                   std::count(strip.begin() + 27 * row, strip.begin() + 27 * (row + 1), selection) ==
                       27;
        };
        wait_for([&] { return selected(0); }, "initial grid selection");
        ctrl('n');
        wait_for([&] { return selected(1); }, "Ctrl+N moves down");
        ctrl('p');
        wait_for([&] { return selected(0); }, "Ctrl+P moves up");
        XWarpPointer(display, None, w, 0, 0, 0, 0, 14, 81);
        for (bool down : {true, false})
            CHECK(XTestFakeButtonEvent(display, 1, down, 0));
        XSync(display, False);
        wait_for([&] { return selected(1); }, "second row boundary");
        tap(XK_Escape);
        CHECK(p.wait() == 0);
    });
    test("cancel launch form", [] {
        Picker f;
        auto &p = f.launch();
        f.picker();
        tap(XK_BackSpace);
        tap(XK_Tab);
        type("missing");
        tap(XK_Escape);
        f.picker();
        CHECK(f.sessions().empty());
        tap(XK_Escape);
        CHECK(p.wait() == 0 && windows().empty());
    });
    test("picker edits pasted graphemes", [] {
        Picker f;
        f.launch();
        f.picker();
        CHECK(SDL_SetHintWithPriority(SDL_HINT_VIDEO_DRIVER, "x11", SDL_HINT_OVERRIDE));
        CHECK(SDL_Init(SDL_INIT_VIDEO));
        auto paste = [](const char *s, const std::function<bool()> &received, const char *message) {
            CHECK(SDL_SetClipboardText(s));
            key(XK_Shift_L);
            ctrl(XK_v);
            key(XK_Shift_L, false);
            // Serve X11 clipboard requests from the picker.
            wait_for([&] {
                SDL_PumpEvents();
                return received();
            }, message);
        };
        type("tr");
        paste("e\u0301ml", [] { return !picker_selected(); }, "pasted query has no matches");
        tap(XK_Left);
        tap(XK_Left);
        tap(XK_BackSpace);
        wait_for(picker_selected, "restored terminal match");
        tap(XK_Escape);
        tap(XK_BackSpace);
        wait_for([] { return !picker_selected(); }, "terminal launch form");
        auto form = capture();
        paste("ir👩‍💻is", [&] { return capture() != form; }, "pasted session name");
        tap(XK_Home);
        tap(XK_Right);
        tap(XK_Right);
        tap(XK_Delete);
        SDL_Quit();
        tap(XK_Return);
        f.terminal();
        f.term(1, true, "iris");
        shortcut('d');
    });
    test("new named terminal", [] {
        Picker f;
        f.launch();
        f.picker();
        tap(XK_BackSpace);
        type("irisx");
        tap(XK_BackSpace);
        tap(XK_Return);
        f.terminal();
        f.term(1, true, "iris");
        shortcut('d');
    });
    test("ranked attach", [] {
        Picker f;
        f.orchid();
        f.command({"board", "--name", "ocean-hills-road", "--detach"});
        f.launch();
        f.picker();
        auto w = only_window();
        type("ohid");
        wait_for(picker_selected, "fuzzy match");
        CHECK(!pixels(green));
        tap(XK_Return);
        f.terminal();
        CHECK(only_window() == w);
        std::map<string, int> counts;
        for (auto &r : f.sessions())
            counts[r["name"].asString()] = r["viewers"].asInt();
        CHECK(counts == std::map<string, int>{{"orchid", 1}, {"ocean-hills-road", 0}});
        shortcut('d');
    });
    test("named terminal", [] {
        Picker f;
        f.orchid();
        auto row = f.term(0, true, "orchid");
        f.command({"board", "--name", "paper", "--detach"});
        auto before = f.sessions();
        f.overview();
        wait_for([] { return pixels(green) > 20 && pixels(0xf8fafc) > 1000; },
                 "unfiltered overview");
        auto w = only_window();
        focus(w);
        tap(XK_slash);
        tap(XK_Up);
        type("hid");
        wait_for([] { return pixels(green) > 20 && pixels(0xf8fafc) < 1000; },
                 "literal h in session search");
        CHECK(same(f.sessions(), before));
        tap(XK_Return);
        wait_for([&] { return viewers(f.sessions()) == vector<int>{0, 1}; }, "attach");
        wait_for([&] { return pixels(overview_accent) < 1000 && !picker_selected(); },
                 "terminal in original window");
        CHECK(only_window() == w);
        f.terminal();
        auto attached = before;
        auto orchid = std::find(attached.begin(), attached.end(), row);
        CHECK(orchid != attached.end());
        *orchid = changed(row, 1);
        CHECK(same(f.sessions(), attached));
        shortcut('d');
        wait_for([&] { return same(f.sessions(), before); }, "detach named session");
    });
    test("terminal preview font", preview_font);
    test("custom prefix", [] {
        Picker f;
        auto &p = f.launch({"--prefix", "C-b", "term", "--temporary"});
        f.terminal();
        auto gui = child(p, "plugins/n2t-sdl");
        CHECK(fs::canonical(gui / "cwd") == f.cwd);
        auto window = only_window();
        auto original = f.term(1, false);
        for (bool pinned : {true, false}) {
            shortcut('p', 'b');
            wait_for([&] { return f.single() == changed(original, 1, pinned); }, "prefix pin toggle");
            CHECK(only_window() == window);
        }
        tap(XK_Return);
        auto input = f.root / "input";
        wait_for([&] { return fs::exists(input) && fs::file_size(input); }, "Enter");
        CHECK(read_file(input) == "\n");
        shortcut('d', 'b');
        CHECK(p.wait() == 0);
        f.term(0, true);
    });
    test("overview switches to detached and saved tabs", overview_switch);
    test("overview scrolls and reuses preview slots", [] {
        Picker f;
        f.configure("font_size=16"); // Keep enough rows for half-width previews at 1280x800.
        for (int red : {32, 96, 160, 224}) {
            auto name = "red-" + to_string(red);
            auto shell = f.root / name;
            write_file(shell, "#!/bin/sh\nprintf '\\033[48;2;" + to_string(red) +
                                  ";255;0m\\033[2J'\nexec cat\n", true);
            f.command({"term", "--name", name, "--shell", shell, "--detach"});
        }
        auto rows = f.sessions();
        CHECK(rows.size() == 4);
        f.overview();
        auto window = only_window();
        focus(window);
        XWindowAttributes size{};
        CHECK(XGetWindowAttributes(display, window, &size));
        int width = size.width;
        auto visible = [&](int selected) {
            wait_for([&] {
                auto strip = capture(window, 0, size.height / 2, width, 1);
                for (int i = 0; i < 4; ++i) {
                    unsigned color = (std::stoi(rows[i]["name"].asString().substr(4)) << 16) | 0xff00;
                    auto count = std::count(strip.begin(), strip.end(), color);
                    if (i == selected) {
                        auto left = std::find(strip.begin(), strip.end(), color) - strip.begin();
                        if (count < width * 2 / 5 || count > width / 2 ||
                            abs(2 * left + count - width) > 24)
                            return false;
                    } else if (abs(i - selected) == 1) {
                        int x = i < selected ? width / 10 : width * 9 / 10;
                        if (strip[x] != color || count < width / 10 || count > width / 4)
                            return false;
                    } else if (count) return false;
                }
                return true;
            }, "centered preview and clipped neighbors at " + to_string(selected));
        };
        visible(0);
        shortcut(XK_Tab);
        for (int i = 1; i < 4; ++i) {
            tap(XK_Right);
            visible(i);
        }
        for (int i = 2; i >= 0; --i) {
            tap(XK_Left);
            visible(i);
        }
        CHECK(same(f.sessions(), rows));
        auto click = [&](int x) {
            XWarpPointer(display, None, window, 0, 0, 0, 0, x, size.height / 2);
            for (bool down : {true, false})
                CHECK(XTestFakeButtonEvent(display, 1, down, 0));
            XSync(display, False);
            sleep_for(60ms);
        };
        click(width * 9 / 10);
        visible(1);
        CHECK(same(f.sessions(), rows));
        click(width / 2);
        tap(XK_Left);
        visible(0);
        click(width * 9 / 10);
        visible(1);
        CHECK(same(f.sessions(), rows));
        click(width / 2);
        click(width / 2);
        rows[1] = changed(rows[1], 1);
        wait_for([&] { return same(f.sessions(), rows); }, "double-click opens second card");
        CHECK(only_window() == window);
    });
    test("separate window", [] {
        Picker f;
        f.launch({"term", "--name", "orchid"});
        f.terminal();
        auto original = only_window();
        auto orchid = f.term(1, true, "orchid");
        shortcut('C');
        wait_for([&] { return windows().size() == 2 && viewers(f.sessions()) == vector<int>{1, 1}; },
                 "independent terminal window");
        wm_request(new_window({original}));
        wait_for([&] { return f.sessions() == Rows{orchid} && windows() == Windows{original}; },
                 "second terminal close");
    });
    test("picker in running terminal", [] {
        Picker f;
        f.launch({"term", "--temporary"});
        f.terminal();
        shortcut('w');
        f.picker();
        key(XK_Shift_L);
        ctrl('p');
        key(XK_Shift_L, false);
        wait_for([&] { return f.single()["persistent"] == true; }, "picker pin");
        f.picker();
        tap(XK_Escape);
        wait_for([] { return !picker_selected(); }, "dismiss picker");
        f.terminal();
    });
}
} // namespace smoke
