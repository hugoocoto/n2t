#include "display.hpp"

namespace smoke
{
void multiview_tests()
{
    test("two writers and a read-only viewer share a named terminal", [] {
        Fixture f;
        f.cli = {build / "n2t"};
        f.env["SHELL"] = f.root / "shell";
        write_file(f.root / "shell", R"sh(#!/bin/sh
printf '\033[48;2;0;255;0mREADY\033[0m\n'
while IFS= read -r line; do
    echo "$line" >> "$HOME/input"
    case "$line" in
        first) printf '\033[48;2;255;128;0mFIRST\033[0m\n' ;;
        second) printf '\033[48;2;0;255;255mSECOND\033[0m\n' ;;
    esac
done
)sh",
                   true);

        auto visible = [](Window w, unsigned color) {
            auto frame = capture(w, 0, 0, 400, 300);
            return std::count(frame.begin(), frame.end(), color) > 100;
        };
        auto open = [&](const Args &args) {
            auto before = windows();
            auto &process = f.launch(args);
            Window w{};
            wait_for(
                [&] {
                    process.alive();
                    std::map<Window, string> titles;
                    if (windows(&titles).size() != before.size() + 1)
                        return false;
                    for (auto id : before)
                        titles.erase(id);
                    if (titles.empty())
                        return false;
                    w = titles.begin()->first;
                    XWindowAttributes attr{};
                    return has(titles[w], "work") && XGetWindowAttributes(display, w, &attr) &&
                           attr.map_state == IsViewable;
                },
                "mapped work viewer");
            // Keep each window unobscured for XGetImage.
            XMoveResizeWindow(display, w, 410 * before.size(), 0, 400, 480);
            wait_for([&] { return visible(w, green); }, "terminal ready " + to_string(before.size()));
            return w;
        };
        auto first = open({"term", "--name", "work"});
        auto work = f.term(1, true, "work");
        auto second = open({"attach", "work"});
        CHECK(f.single() == changed(work, 2));
        auto reader = open({"attach", "work", "--read-only"});
        CHECK(f.single() == changed(work, 3));

        auto enter = [](Window w, const string &line) {
            focus(w);
            Window current;
            int revert;
            XGetInputFocus(display, &current, &revert);
            CHECK(current == w);
            type(line);
            tap(XK_Return);
        };
        auto shared = [&](unsigned color) {
            return visible(first, color) && visible(second, color) && visible(reader, color);
        };
        enter(first, "first");
        wait_for([&] { return shared(orange); }, "first writer on all three displays");
        enter(reader, "blocked");
        enter(second, "second");
        wait_for([&] { return shared(0x00ffff); }, "second writer on all three displays");
        CHECK(read_file(f.root / "input") == "first\nsecond\n");

        size_t closed = 0;
        for (auto w : {first, second, reader}) {
            wm_request(w);
            CHECK(f.children[closed]->wait() == 0);
            ++closed;
            CHECK(windows().size() == 3 - closed);
            CHECK(f.single() == changed(work, 3 - closed));
        }
    });
}
} // namespace smoke
