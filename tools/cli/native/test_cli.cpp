#include "managed.hpp"
#include "version.h"
#include "../../../gui/n2t_gui_defaults.h"
#include "n2t_client.h"
#include <cerrno>
#include <exception>
extern "C" {
#include "n2t_video.h"
}
#include <fstream>
#include <iomanip>
#include <sstream>
#include <memory>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <tuple>
#include <utility>

using namespace cli;
namespace cli
{
void update_config(const string &, void (*)(const string &));
}
namespace
{
fs::path self;
#define REQUIRE(...)                                                                               \
    do {                                                                                           \
        if (!(__VA_ARGS__))                                                                        \
            throw runtime_error("line " + to_string(__LINE__) + ": " + #__VA_ARGS__);              \
    } while (0)

template <class F> void fails(F f, string fragment = "")
{
    try {
        f();
    } catch (const exception &e) {
        if (string(e.what()).find(fragment) == string::npos)
            throw runtime_error("expected " + fragment + ", received " + e.what());
        return;
    }
    throw runtime_error("expected failure: " + fragment);
}
void set(string key, string value)
{
    check(setenv(key.c_str(), value.c_str(), 1));
}
void script(const fs::path &file, const string &body)
{
    std::ofstream(file) << "#!/bin/sh\n" << body << "\n";
    check(chmod(file.c_str(), 0755));
}
string config_text(const fs::path &path)
{
    std::ifstream file(path);
    REQUIRE(file);
    return string(std::istreambuf_iterator<char>(file), {});
}
void expect_auto_rejection(const string &source, const string &diagnostic)
{
    auto log = fs::path(env("XDG_STATE_HOME")) / "n2t/n2t.log";
    auto offset = fs::exists(log) ? fs::file_size(log) : 0;
    auto path = config_path();
    REQUIRE(std::ofstream(path + ".new") << source);
    fs::rename(path + ".new", path);
    // Wait for this edit's rejection without forcing a manual reload.
    for (auto end = now() + 5; now() < end;) {
        std::ifstream in(log);
        in.seekg(offset);
        for (string line; std::getline(in, line);)
            if (line.find(diagnostic) != string::npos)
                return;
        usleep(10000);
    }
    throw runtime_error("missing automatic reload diagnostic: " + diagnostic);
}
struct Sandbox {
    fs::path root;
    const char *test;
    explicit Sandbox(const char *test = __builtin_FUNCTION()) : test(test)
    {
        const auto pattern = "n2t-cli-XXXXXX";
        auto tmp = (fs::canonical(fs::temp_directory_path()) / pattern).string();
        // Honor TMPDIR unless the longest nested socket path would overflow sun_path.
        const auto suffix =
            "/remote/n2t-manager-" + to_string(getuid()) + "/0123456789abcdef/n2t.sock";
        if (tmp.size() + suffix.size() + 1 > N2T_SOCKET_PATH_CAP)
            tmp = (fs::canonical("/tmp") / pattern).string();
        if (!mkdtemp(tmp.data()))
            check(-1);
        root = tmp;
        for (auto key : {"HOME", "XDG_RUNTIME_DIR", "XDG_CONFIG_HOME"})
            set(key, root);
        set("XDG_STATE_HOME", root / "state");
        // Pairing tests cover autostart without leaving detached relays behind.
        set("N2T_IROH_AUTO", "0");
        for (auto key : {"N2T_TABS", "N2T_TAB_SOCKET", "N2T_TAB_FD", "N2T_PICKER_PREFIX"})
            unsetenv(key);
    }
    ~Sandbox()
    {
        if (std::uncaught_exceptions())
            std::cerr << "Failed subtest: " << test << "\n";
        try {
            request("", "shutdown", obj());
        } catch (...) {
        }
        std::error_code ec;
        fs::remove_all(root, ec);
    }
};
struct Errors {
    Fd saved{check(dup(2))};
    Fd fd;
    Errors()
    {
        auto tmp = (fs::temp_directory_path() / "n2t-errors-XXXXXX").string();
        fd = Fd(check(mkstemp(tmp.data())));
        check(unlink(tmp.c_str()));
        check(dup2(fd, 2));
    }
    ~Errors() { dup2(saved, 2); }
    string text()
    {
        string s(lseek(fd, 0, SEEK_END), 0);
        REQUIRE(pread(fd, s.data(), s.size(), 0) == ssize_t(s.size()));
        return s;
    }
};
void report(const fs::path &root)
{
    fs::create_directory(root);
    auto opener = root / "xdg-open";
    std::ofstream(opener) << "#!/bin/sh\ntest \"$#\" = 1 && echo \"$1\" > opened\n";
    check(chmod(opener.c_str(), 0755));
    fs::create_symlink(opener, root / "open");
    Process cli({binary, "--report"});
    cli.cwd = root;
    cli.vars = {{"PATH", root}, {"HOME", root}, {"XDG_STATE_HOME", root},
                {"XDG_RUNTIME_DIR", root}, {"XDG_CONFIG_HOME", root},
                {"XDG_CURRENT_DESKTOP", "private-value"}, {"DISPLAY", "private-value:1"},
                {"WAYLAND_DISPLAY", "/private-value"}, {"USER", "private-value"}};
    Errors errors;
    Process version({binary, "--version"});
    version.vars = cli.vars;
    J manifest;
    std::ifstream(N2T_SOURCE_DIR "/.release-please-manifest.json") >> manifest;
    auto release = manifest["."].asString();
    string built = N2T_CLI_VERSION;
    REQUIRE(!release.empty() && built.substr(0, built.find(' ')) == release);
    REQUIRE(version.capture("", 5) == "n2t " N2T_CLI_VERSION "\n");
    REQUIRE(errors.text().empty() && !fs::exists(root / "n2t"));
    auto body = cli.capture("", 5);
    for (auto field : {"Steps to reproduce", "Expected", "Actual", "n2t build: SHA-256",
                       "Protocol:", "OS:",
                       "Kernel:", "Architecture:", "Desktop:", "Wayland", "X11"})
        REQUIRE(body.find(field) != string::npos);
    REQUIRE(body.find("private-value") == string::npos && body.find(root) == string::npos);
    REQUIRE(errors.text().empty() && !fs::exists(root / "n2t") && !fs::exists(root / "opened"));

    Fd master(check(posix_openpt(O_RDWR | O_NOCTTY)));
    check(grantpt(master));
    check(unlockpt(master));
    Fd tty(check(open(ptsname(master), O_RDWR | O_NOCTTY)));
    cli.dup_fds = {{tty, STDIN_FILENO}};
    REQUIRE(cli.capture("", 5) == body && errors.text().empty());
    cli.dup_fds.clear();
    auto answer = [&](string line) {
        auto pid = cli.spawn(tty);
        string preview;
        while (preview.find("[y/N]") == string::npos && readable(master, 5000)) {
            char buf[1024];
            auto n = check(read(master, buf, sizeof buf));
            if (!n)
                break;
            preview.append(buf, n);
        }
        REQUIRE(write(master, line.data(), line.size()) == ssize_t(line.size()));
        REQUIRE(wait_child(pid) == 0);
        REQUIRE(preview.find("[y/N]") != string::npos);
    };
    answer("\n");
    REQUIRE(!fs::exists(root / "opened"));
    answer("y\n");
    string url;
    REQUIRE(std::ifstream(root / "opened") >> url);
    REQUIRE(url.find("https://github.com/hugoocoto/n2t/issues/new?body=") == 0);
    REQUIRE(url.find("Steps%20to%20reproduce") != string::npos);
    REQUIRE(url.find("private-value") == string::npos);
}
J installed()
{
    return catalog_page(obj())["rows"];
}
void discovery(const fs::path &root)
{
    Sandbox box;
    auto first = root / "a", second = root / "b", data = root / "data";
    auto user = data / "n2t/plugins";
    for (auto &path : {first, second, user, box.root / "n2t"})
        fs::create_directories(path);
    auto d = application(installed(), "board")["descriptor"];
    REQUIRE(reserved("capabilities"));
    fails([] { Options({"capabilities", "check"}); }, "expected capabilities");
    fails([] { Options({"capabilities", "check", "bad host"}); }, "expected capabilities");
    fails([] { Options({"--host", "dev", "capabilities"}); }, "expected capabilities");
    std::ofstream(config_path()) << R"(local f=assert(io.open(os.getenv("HOME").."/loads","a"))
        f:write("x") f:close() return {})";
    auto caps = parse(Process({binary, "capabilities", "--json"}).capture("", 15));
    REQUIRE(config_text(box.root / "loads") == "x");
    fs::remove(config_path());
    REQUIRE(caps["runtime"]["egl_dmabuf_import"] == true);
    for (auto key : {"DRAW_ZSTD", "SHM", "COMPOSE", "DESKTOP_OUTPUT", "DESKTOP_ACTIONS", "TERM_AUTOMATION"})
        REQUIRE(caps["wire"][key] == true);
    for (auto key : {"wl_dmabuf", "wl_dmabuf_export", "gpu_link", "h264_encode", "h264_decode"})
        REQUIRE(caps["runtime"][key].isBool());
    auto basic = parse(Process({binary, "version", "--json"}).capture("", 5));
    REQUIRE(basic["cli"] == N2T_CLI_VERSION);
    REQUIRE(basic["protocol"] == to_string(N2T_VERSION_MAJOR) + "." + to_string(N2T_VERSION_MINOR));
    REQUIRE(basic["gui"] == local_viewer("sdl")["descriptor"]["version"]);
    REQUIRE(local_viewer("")["id"] == "sdl");
    REQUIRE(local_viewer("tui")["descriptor"]["capabilities"]["required"] == arr({"DRAW_LIST"}));
    REQUIRE(!basic.isMember("plugins") && !basic.isMember("ghostty_vt"));
    REQUIRE(Process({binary.parent_path() / "n2t-server", "--version"}).capture("", 5) ==
            "n2t-server " N2T_CLI_VERSION "\n");
    REQUIRE(Process({binary, "version"}).capture("", 5).find("n2t " N2T_CLI_VERSION "\n") == 0);
    fails([] { Options({"version", "extra"}); }, "unexpected argument");
    auto old = env("N2T_PLUGIN_PATH");
    set("XDG_DATA_HOME", data);
    set("N2T_PLUGIN_PATH", first);
    auto original = binary;
    auto key = string(64, 'a') + "-" + string(64, '0');
    auto release = root / "n2t/bin" / key;
    auto staged = release / "plugins";
    fs::create_directories(staged);
    for (auto file : {"n2t-sdl", "sdl.n2t.json"})
        fs::copy_file(fs::path(old) / file, staged / file);
    binary = release / "n2t";
    fails([] { local_viewer("sdl"); }, "Cannot select local viewer");
    unsetenv("N2T_PLUGIN_PATH");
    REQUIRE(local_viewer("sdl")["path"] == (staged / "n2t-sdl").string());
    fs::copy_file(staged / "n2t-sdl", staged / "n2t-video");
    for (const auto &row : installed())
        REQUIRE(row["id"] != "video");
    d["id"] = "video";
    for (auto &dir : {user, first}) {
        fs::copy_file(staged / "n2t-sdl", dir / "n2t-video");
        std::ofstream(dir / "video.n2t.json") << dump(d);
        REQUIRE(application(installed(), "video")["path"] == (dir / "n2t-video").string());
        set("N2T_PLUGIN_PATH", first);
    }
    // Both tiers provide video. An unreadable standard root must prevent fallback to user.
    set("N2T_PLUGIN_PATH", first / string(4096, 'a'));
    fails([] { installed(); }, std::generic_category().message(ENAMETOOLONG));
    fails([] { catalog_stamp(); }, std::generic_category().message(ENAMETOOLONG));
    unsetenv("N2T_PLUGIN_PATH");
    check(chmod(staged.c_str(), 0777));
    fails([] { local_viewer("sdl"); }, "unsafe ownership");
    check(chmod(staged.c_str(), 0755));
    binary = root / "n2t";
    REQUIRE(!cached_release());
    binary = root / "n2t/bin" / ("z" + key.substr(1)) / "n2t";
    REQUIRE(!cached_release());
    binary = original;
    set("N2T_PLUGIN_PATH", first);
    auto marker = box.root / "probed";
    auto cli = box.root / "n2t-cli";
    fs::copy_file(binary, cli);
    for (auto app : {"n2t-term", "n2t-wl"})
        script(box.root / app, R"(printf '%s\n' "${0##*/}" "$@")");
    REQUIRE(Process({cli, "--connect", "me@dev", "term", "--session", "two words"}).capture("", 5)
            == "n2t-term\n--connect\nssh://me@dev\n--session\ntwo words\n");
    REQUIRE(Process({cli, "--connect=dev", "wl", "--", "app", "--host", "other"}).capture("", 5)
            == "n2t-wl\n--connect\nssh://dev\n--\napp\n--host\nother\n");
    REQUIRE(Process({cli, "--connect=dev", "term", "--", "app", "--host", "other", "--connect=alt"}).capture("", 5)
            == "n2t-term\n--connect\nssh://dev\n--\napp\n--host\nother\n--connect=alt\n");
    REQUIRE(Process({cli, "--connect", "dev", "term", "--session", "work", "--", "n2t", "--host", "other", "list"}).capture("", 5)
            == "n2t-term\n--connect\nssh://dev\n--session\nwork\n--\nn2t\n--host\nother\nlist\n");
    for (string name : {"--host", "--connect"})
        REQUIRE(Process({cli, "--connect", "dev", "term", "--session", name}).capture("", 5)
                == "n2t-term\n--connect\nssh://dev\n--session\n" + name + "\n");
    for (string uri : {"unix://", "tcp://dev:42", "ssh://dev", "ssh://::1", "ssh://user@::1",
                       "ws://dev:80/path"})
        REQUIRE(Process({cli, "--connect", uri, "term"}).capture("", 5)
                == "n2t-term\n--connect\n" + uri + "\n");
    {
        Errors errors;
        for (Args args : vector<Args>{{"--connect"}, {"--connect", "dev"}, {"--connect=", "term"},
                                      {"--connect", "bad host", "term"}, {"--connect", "http://dev", "term"},
                                      {"--connect", "ssh://::1 bad", "term"},
                                      {"--connect", "ssh://user@-dev", "term"},
                                      {"--connect", "ssh://::invalid", "term"},
                                      {"--connect", "dev", "list"}, {"--connect", "dev", "wl", "--"},
                                      {"--connect", "dev", "term", "--host", "other"},
                                      {"--connect", "dev", "term", "--session", "--host", "--connect", "other"},
                                      {"--connect", "dev", "term", "--connect=other"}}) {
            args.insert(args.begin(), cli);
            REQUIRE(wait_child(Process(args).spawn()) == 1);
        }
    }
    auto path = first / "script";
    script(path, "exit 42");
    Fd verified(check(open(path.c_str(), O_RDONLY | O_CLOEXEC)));
    {
        Fd dir(check(open(first.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC)));
        Executable file(Fd(check(fcntl(verified, F_DUPFD_CLOEXEC, 3))), dir, "script");
        fs::remove(path);
        script(path, "exit 1");
        Process launch({path});
        launch.executable = &file;
        REQUIRE(wait_child(launch.spawn()) == 42);
    }
    struct stat original_script{};
    REQUIRE(!fstat(verified, &original_script) && !original_script.st_nlink);
    string fail = "touch '" + marker.string() + "'; exit 1";
    for (auto name : {"n2t-server", "n2t-unsafe", "n2t-static", "n2t-link"})
        script(first / name, fail);
    check(chmod((first / "n2t-unsafe").c_str(), 0777));
    d["id"] = "static";
    std::ofstream(first / "static.n2t.json") << dump(d);
    fs::create_symlink("static.n2t.json", first / "link.n2t.json");
    script(first / "n2t-unprobed", fail);
    auto all = parse(Process({binary, "version", "--all", "--json"}).capture("", 5));
    REQUIRE(all["plugins"]["static"] == d["version"]);
    REQUIRE(!all["plugins"].isMember("unprobed") && !fs::exists(marker));
    auto many = root / "many";
    fs::create_directory(many);
    set("N2T_PLUGIN_PATH", many);
    set("XDG_DATA_HOME", many);
    for (int i = 0; i < 257; ++i) {
        auto id = "app" + to_string(i);
        d["id"] = id;
        fs::create_hard_link(first / "n2t-static", many / ("n2t-" + id));
        std::ofstream(many / (id + ".n2t.json")) << dump(d);
    }
    fails([] { versions(true); }, "incomplete plugin scan");
    // app99 sorts last. Its oversized manifest must wait for the next scan.
    fs::resize_file(many / "app99.n2t.json", 65537);
    auto batch = discover_apps("", defaults());
    fails([&] { application(batch, "app99"); }, "deferred");
    REQUIRE(application(batch, "app98")["source"] == "manifest");
    batch = discover_apps("", defaults());
    fails([&] { application(batch, "app99"); }, "oversized manifest");
    fails([&] { application(batch, "app98"); }, "deferred");
    fs::remove(many / "app99.n2t.json");
    REQUIRE(versions(true)["plugins"].size() == 256 && !fs::exists(marker));
    set("XDG_DATA_HOME", data);
    set("N2T_PLUGIN_PATH", first);
    fs::remove(first / "n2t-unprobed");
    script(first / "n2t-hang", "sleep 30");
    script(first / "n2t-flood", "head -c 4097 /dev/zero >&2");
    script(first / "n2t-broken", "echo '{invalid}'");
    script(first / "n2t-duplicate", "echo '{\"id\":1,\"id\":2}'");
    script(first / "n2t-bad", "exit 2");
    d["id"] = "music_box";
    d["arguments"] =
        arr({obj({{"name", "track"}, {"type", "file"}, {"required", true}, {"positional", true}}),
             obj({{"name", "loop"}, {"type", "boolean"}, {"required", false}, {"option", true}})});
    script(first / "n2t-music_box", R"(set -e
test "$#" = 1 && test "$1" = --n2t-describe || exit 1
test "$N2T_DESCRIBE" = 1
test "$LC_ALL" = C
test "$PATH" = /usr/bin:/bin
test "$PWD" = /
test -z "$HOME$DISPLAY$WAYLAND_DISPLAY$XDG_RUNTIME_DIR"
echo ')" + dump(d) + "'");
    script(user / "n2t-music_box", fail);
    auto start = now();
    auto rows = installed();
    REQUIRE(now() - start < 5);
    REQUIRE(application(rows, "static")["source"] == "manifest");
    auto music = application(rows, "music_box");
    REQUIRE(music["source"] == "probe");
    {
        Executable file;
        REQUIRE(checked_plugin("music_box", "app", file)["revision"] == music["revision"]);
    }
    auto forms = snapshot(arr(), "", "all", {}, arr({music}));
    REQUIRE(forms.size() == 1 && forms[0][0] == "app:music_box" &&
            forms[0][5] == "!file\ttrack *\nboolean\tloop" && forms[0][6] == "file");
    std::ofstream(box.root / "n2t/cli.lua") << "return {persistent={music_box=false}}";
    REQUIRE(defaults()["persistent.music_box"] == false);
    REQUIRE(!fs::exists(marker));
    fails([&] { application(rows, "hang"); }, "timeout");
    fails([&] { application(rows, "flood"); }, "stderr overflow");
    fails([&] { Options({"music_box"}, rows); }, "missing required track");
    REQUIRE(Options({"music_box", "Música/Track 1.ogg", "--loop"}, rows).plugin_args(obj()) ==
            arr({"--loop", "Música/Track 1.ogg"}));
    for (auto id : {"hang", "flood", "broken", "bad", "duplicate"})
        fs::remove(first / (string("n2t-") + id));
    REQUIRE(application(installed(), "music_box")["revision"] == music["revision"]);
    auto program = first / "n2t-static";
    auto modified = fs::last_write_time(program);
    script(program, fail.substr(0, fail.size() - 1) + "2");
    fs::last_write_time(program, modified);
    REQUIRE(application(installed(), "static")["revision"] != application(rows, "static")["revision"]);
    fs::remove(user / "n2t-music_box");
    fs::rename(first / "n2t-music_box", root / "disabled");
    fails([&] { Options({"music_box", "song"}, installed()); }, "unavailable plugin music_box");
    fs::rename(root / "disabled", first / "n2t-music_box");
    REQUIRE(Options({"music_box", "song"}, installed()).plugin_args(obj()) == arr({"song"}));
    script(user / "n2t-music_box", fail);
    script(second / "n2t-music_box", fail);
    set("N2T_PLUGIN_PATH", first.string() + ":" + second.string());
    rows = installed();
    fails([&] { application(rows, "music_box"); }, "conflict");
    set("N2T_PLUGIN_PATH", second.string() + ":" + first.string());
    REQUIRE(rows == installed());
    std::ofstream(box.root / "n2t/cli.lua") << "return {plugin_overrides={music_box='user'}}";
    auto sidecar = user / "music_box.n2t.json";
    auto manifest = dump(d);
    std::ofstream(sidecar) << manifest;
    REQUIRE(application(installed(), "music_box")["tier"] == "user");
    // Simulate a stale descriptor with matching file metadata on any filesystem.
    auto cache = directory("catalog") + "/" + digest(user / "n2t-music_box");
    auto stale = read_private(cache, limit);
    REQUIRE(stale["manifest"] == digest(manifest));
    stale["descriptor"]["name"] = string(str(d["name"]).size(), 'X');
    stale["manifest"] = digest(dump(stale["descriptor"]));
    publish(cache, stale);
    REQUIRE(application(installed(), "music_box")["descriptor"] == d);
    manifest[0] = '!';
    std::ofstream(sidecar) << manifest;
    fails([&] { application(installed(), "music_box"); }, "invalid descriptor JSON");
    std::ofstream(sidecar) << dump(d);
    REQUIRE(application(installed(), "music_box")["descriptor"] == d);
    fs::resize_file(sidecar, 0);
    fails([&] { application(installed(), "music_box"); }, "invalid descriptor JSON");
    REQUIRE(!fs::exists(marker));
    fails([] { local_viewer(""); }, "Install n2t-sdl");
    fails([] { local_viewer("static"); }, "Cannot select local viewer");
    J viewer;
    std::ifstream(fs::path(old) / "sdl.n2t.json") >> viewer;
    fs::create_symlink(self, box.root / "check-viewer");
    for (string id : {"first", "second"}) {
        viewer["id"] = id;
        script(user / ("n2t-" + id), R"(test -z "$N2T_TAB_FD" || exit 1
"$HOME/check-viewer" "$XDG_DATA_HOME/n2t/plugins/n2t-)" + id + R"(" < "$0" || exit 1
printf '%s\n' "$@")");
        std::ofstream(user / (id + ".n2t.json")) << dump(viewer);
        if (id == "first")
            REQUIRE(local_viewer("")["id"] == id);
    }
    fails([] { local_viewer(""); }, "first second");
    set("N2T_PLUGIN_PATH", old);
    std::ofstream(box.root / "n2t/cli.lua") << "return {viewer='second'}";
    REQUIRE(Options({"gui", "--viewer=first"}).flags["viewer"] == "first");
    REQUIRE(Process({binary, "gui", "--viewer", "first", "--title", "two words"}).capture("", 5)
            == (user / "n2t-first").string() + "\n--connect\nunix://\n--title\ntwo words\n");
    REQUIRE(Process({binary}).capture("", 5).find("n2t-second") != string::npos);
    REQUIRE(request("", "status", obj())["running"] == true);
    REQUIRE(Process({binary, "board", "--temporary", "--read-only"}).capture("", 5)
                .find("--session\nboard-1\n--read-only") != string::npos);
    REQUIRE(request("", "list", obj())["sessions"].empty());
    Process({binary, "board", "--name", "resume"}).capture("", 5);
    for (bool spectator : {false, true}) {
        if (spectator)
            Process({binary, "attach", "resume", "--read-only"}).capture("", 5);
        auto output = Process({binary, "--continue"}).capture("", 5);
        REQUIRE(output.find("--session\nresume\n") != string::npos);
        REQUIRE((output.find("--read-only\n") != string::npos) == spectator);
    }
    request("", "stop", obj({{"target", "resume"}}));
    request("", "shutdown", obj());
    unsetenv("XDG_DATA_HOME");
}

void automation_arguments()
{
    auto rows = arr({obj({{"id", 2}, {"name", "1"}, {"managed", false}}),
                     obj({{"id", 1}, {"name", "work"}, {"managed", true}})});
    REQUIRE(resolve_session(rows, "1")["id"] == 1);
    REQUIRE(resolve_session(rows, "work")["id"] == 1);
    fails([&] { resolve_session(arr({rows[0]}), "1", true); }, "session not found");
    fails([&] { resolve_session(rows, "unknown"); });
    rows[0]["name"] = "work";
    for (auto list : {rows, arr({rows[1], rows[0]})}) {
        fails([&] { resolve_session(list, "work"); }, "ambiguous");
        REQUIRE(resolve_session(list, "1")["managed"] == true);
        REQUIRE(resolve_session(list, "2")["managed"] == false);
    }

    auto capture = Options({"capture", "name", "--scrollback", "--lines=3", "--json"});
    REQUIRE(capture.flags["lines"] == 3 && capture.flags["scrollback"] == true &&
            capture.flags["json"] == true && capture.paths == Args{"name"});
    REQUIRE(Options({"wait", "1", "--contains", "a b", "--timeout", "23"}).flags["timeout"] == 23);
    REQUIRE(Options({"wait", "1", "--regex", "a.*b"}).flags["regex"] == "a.*b");
    REQUIRE(Options({"wait", "1", "--exit"}).flags["exit"] == true);
    REQUIRE(Options({"events", "--json"}).flags["json"] == true);
    auto run = Options({"run", "--wait", "--json", "--", "echo", "--host", "", "--"});
    REQUIRE(run.tokens == Args{"echo", "--host", "", "--"});
    for (Args args : vector<Args>{{"capture"}, {"capture", "1", "--lines", "0"},
                                  {"capture", "1", "--lines", "10001"}, {"wait", "1"},
                                  {"wait", "1", "--exit", "--regex", "."},
                                  {"wait", "1", "--exit", "--timeout", "-1"},
                                  {"run", "--wait", "echo"}, {"run", "--", "echo"},
                                  {"run", "--wait", "--"}, {"events", "extra", "--json"}})
        fails([&] { Options invalid(args); });
    Errors errors;
    REQUIRE(command({"wait", "1", "--regex", "[", "--json"}) != 0);
    REQUIRE(parse(errors.text())["error"] == "invalid regular expression");
}

void automation_test(const Sandbox &box, Args &command)
{
    int pair[2];
    check(n2t_socketpair(SOCK_STREAM, pair, false));
    Fd stream(pair[0]), output(pair[1]);
    struct EventsChild {
        pid_t pid;
        ~EventsChild()
        {
            bool done = exited(pid);
            if (!done)
                kill(pid, SIGTERM);
            int status;
            while (waitpid(pid, &status, 0) < 0)
                if (errno != EINTR) {
                    perror("events --json waitpid");
                    return;
                }
            if (WIFEXITED(status))
                fprintf(stderr, "events --json exited with status %d\n", WEXITSTATUS(status));
            else if (WIFSIGNALED(status) && (done || WTERMSIG(status) != SIGTERM))
                fprintf(stderr, "events --json killed by signal %d\n", WTERMSIG(status));
        }
    } events{Process({binary, "events", "--json"}).spawn(output)};
    output = Fd();
    auto next = [&](const char *expected) {
        string line;
        char ch;
        pollfd p{stream, POLLIN, 0};
        do {
            int ready = poll(&p, 1, 5000);
            auto n = ready > 0 ? read(stream, &ch, 1) : ready;
            if (n != 1) {
                if (n < 0)
                    fprintf(stderr, "events --json waiting for %s: %s error: %s\n", expected,
                            ready < 0 ? "poll" : "read", strerror(errno));
                else
                    fprintf(stderr, "events --json waiting for %s: %s\n", expected,
                            ready ? "clean EOF" : "timeout after 5000 ms");
                throw runtime_error("missing event: " + string(expected));
            }
            line += ch;
        } while (ch != '\n');
        return parse(line);
    };
    REQUIRE(next("snapshot")["event"] == "snapshot");
    auto ready = box.root / "ready";
    script(ready, "printf 'first\\nREADY 42'\n"
                  "while ! test -f \"$HOME/done\"; do sleep .02; done\nexit 17");
    auto row = request("", "launch", obj({{"program", "term"}, {"name", "script"},
                      {"args", arr({"--shell", ready.string()})}, {"detached", true}}))["session"];
    auto id = row["id"].asString();
    auto event = next("created");
    REQUIRE(event["event"] == "created" && event["session_id"] == id);
    auto foreground = [&](Args args) {
        args.insert(args.begin(), binary);
        command = args;
        return Process(std::move(args));
    };
    auto cli = [&](Args args) { return foreground(std::move(args)).capture("", 6); };
    REQUIRE(parse(cli({"list", "--json"}))["sessions"][0]["id"] == row["id"]);
    REQUIRE(parse(cli({"wait", id, "--contains", "READY", "--timeout", "2000", "--json"}))["matched"] == true);
    REQUIRE(cli({"wait", id, "--regex", "READY [0-9]+", "--timeout", "1000"}).empty());
    REQUIRE(cli({"capture", "script", "--lines", "1"}) == "READY 42\n");
    auto captured = parse(cli({"capture", id, "--scrollback", "--json"}));
    REQUIRE(captured["text"] == "first\nREADY 42" && captured["session_id"] == id);
    {
        Errors errors;
        bool timed_out = false;
        try {
            cli({"wait", id, "--contains", "missing", "--timeout", "25", "--json"});
        } catch (const ProcessExit &) {
            try {
                timed_out = parse(errors.text())["error"] == "timeout";
            } catch (...) {
            }
            if (!timed_out)
                throw;
        }
        REQUIRE(timed_out);
    }
    for (bool killed : {false, true}) {
        check(n2t_socketpair(SOCK_STREAM, pair, false));
        Fd reader(pair[0]), writer(pair[1]);
        auto child = foreground({"run", "--wait", "--json", "--", "/bin/sh", "-c",
                                 killed ? "kill -TERM $$" : "exit 23"}).spawn(writer);
        writer = Fd();
        REQUIRE(readable(reader, 6000));
        auto status = read_line(reader);
        REQUIRE(wait_child(child) == (killed ? 128 + SIGTERM : 23));
        REQUIRE(status["session_id"].isString() && status.size() == 2);
        REQUIRE(killed ? status["signal"] == SIGTERM : status["exit_code"] == 23);
    }
    auto result = parse(cli({"run", "--wait", "--json", "--", "/bin/sh", "-c",
                             "test \"$1\" = --json", "sh", "--json"}));
    REQUIRE(result["exit_code"] == 0 && result["session_id"].isString());
    auto finish = Process({"/bin/sh", "-c", "sleep 1; touch \"$HOME/done\""}).spawn();
    result = parse(cli({"wait", id, "--exit", "--timeout", "4000", "--json"}));
    REQUIRE(wait_child(finish) == 0 && result["exit_code"] == 17);
    do {
        event = next("exited");
    } while (event["event"] != "exited" || event["session_id"] != id);
    REQUIRE(event["exit_code"] == 17);
}

void automation_test()
{
    Sandbox box;
    Args command;
    try {
        automation_test(box, command);
    } catch (...) {
        try {
            if (!command.empty()) {
                auto argv = arr();
                for (const auto &arg : command)
                    argv.append(arg);
                std::cerr << "automation last foreground CLI argv: " << dump(argv) << "\n";
            }
            for (auto name : {"n2t.log", "crash.log"}) {
                auto path = box.root / "state/n2t" / name;
                std::error_code ec;
                if (fs::canonical(path, ec) != path || !fs::is_regular_file(path, ec) ||
                    fs::hard_link_count(path, ec) != 1)
                    continue;
                std::ifstream log(path);
                if (log.peek() != EOF)
                    std::cerr << path << ":\n" << log.rdbuf() << "\n";
            }
        } catch (...) {
        }
        throw;
    }
}

void arguments()
{
    Sandbox box;
    {
        auto original = binary;
        binary = box.root / "n2t";
        auto gui = box.root / "n2t-gui", font = box.root / "font";
        std::ofstream(gui) << "#!/bin/sh\ntest ! -f \"$5.blocked\" && cat \"$5\"\n";
        check(chmod(gui.c_str(), 0755));
        auto profile = obj({{"term.font_path", font.string()}});
        std::ofstream(font) << "11 22  ";
        std::ofstream(font.string() + ".blocked");
        REQUIRE(grid(profile).isNull());
        fs::remove(font.string() + ".blocked");
        REQUIRE(grid(profile) == arr({11, 22}));
        std::ofstream(box.root / "replacement") << "12 24  ";
        fs::rename(box.root / "replacement", font);
        REQUIRE(grid(profile) == arr({12, 24}));
        binary = original;
    }
    REQUIRE(Options({}).op == "picker");
    for (auto args : vector<Args>{{"server", "status"}, {"list"}, {"attach", "1"}, {"stop", "1"},
                                  {"pin", "1"}, {"unpin", "1"}, {"toggle", "1"}, {"connect"},
                                  {"picker"}, {"plugins"}, {"shutdown"}})
        REQUIRE(Options(args, arr()).op == args.front());
    fails([] { Options({"--host", "dev", "connect"}); });
    fails([] { Options({"connect", "dev"}); });
    for (auto op : {"list", "plugins", "version", "shutdown", "capabilities", "connect", "server",
                    "config", "stop", "pin", "unpin", "toggle"})
        fails([&] { Options({"--viewer", "sdl", op}); }, "does not accept --viewer");
    REQUIRE(Options({"--viewer", "sdl", "--continue"}).op == "continue");
    REQUIRE(Options({"--viewer", "sdl", "attach", "1"}).flags["viewer"] == "sdl");
    REQUIRE(login_destination("me@dev-1.local\n") == "me@dev-1.local");
    for (auto line : {"", "dev\n", "@dev\n", "me@\n", "a@b@c\n", "me@-dev\n", "me@dev",
                      "me@dev\nextra\n", "me:x@dev\n", "me@dev --flag\n"})
        fails([&] { login_destination(line); });
    REQUIRE(Options({"picker", "--folders"}).flags["folders"] == true);
    for (string flag : {"--overview", "--tree"}) {
        REQUIRE(Options({"picker", flag}).flags["overview"] == true);
        for (string other : {"--running", "--folders"})
            fails([&] { Options({"picker", flag, other}); });
    }
    auto path = box.root / "n2t/cli.lua";
    fs::create_directory(path.parent_path());
    std::ofstream(path) << R"(return {folder_roots={"~/my projects", "/srv/code"}})";
    REQUIRE(defaults()["folder_roots"] == arr({"~/my projects", "/srv/code"}));
    REQUIRE(defaults().get("picker.hosts", "") == "");
    std::ofstream(path) << "return {picker={hosts={}}}";
    REQUIRE(defaults()["picker.hosts"] == "");
    std::ofstream(path) << R"(return {picker={hosts={"dev","me@prod-1.example"},colors={fg="abcdef"}}})";
    auto cfg = defaults();
    REQUIRE(cfg["picker.hosts"] == "dev,me@prod-1.example" && cfg["picker.colors"] == "fg=abcdefff");
    for (auto hosts : {"'dev'", "{1}", "{''}", "{[2]='dev'}", "{dev=true}", "{'dev','dev'}",
                       "{'-oProxyCommand=x'}", "{'dev prod'}", "{'a,b'}", "{'me@-dev'}",
                       "{'dev\\nprod'}", "{'x;id'}", "{string.rep('a', 256)}"}) {
        std::ofstream(path) << "return {picker={hosts=" << hosts << "}}";
        Errors errors;
        fails(defaults);
        REQUIRE(errors.text().find("picker.hosts") != string::npos);
    }
    std::ofstream(path) << R"(return {leader=false, mappings={["desktop.help"]={"?", "Ctrl+="},
                                ["term.paste"]=false, ["overview.persist"]=""}})";
    cfg = defaults();
    REQUIRE(cfg["leader"] == "" && cfg["mappings.desktop.help"] == arr({"?", "Ctrl+="}) &&
            cfg["mappings.term.paste"] == false && cfg["mappings.overview.persist"] == false);
    for (auto setting : {"leader=true", "leader='C-C-x'", "mappings={['bad']=false}",
                         "mappings={['desktop.help']={'?', 'Shift+/'}}",
                         "mappings={['term.paste']={[2]='v'}}"}) {
        std::ofstream(path) << "return {" << setting << "}";
        Errors errors;
        fails(defaults);
    }
    auto commands = binary.parent_path() / "plugins/n2t-commands";
    validate_descriptor(parse(Process({commands, "--n2t-describe"}).capture()), "commands");
    std::ofstream(path) << R"(return {leader="C-b", mappings={["desktop.tab.new"]="t",
                               ["term.paste"]=false, ["overview.persist"]=""}})";
    auto help = Process({commands, "--dump-help"}).capture();
    REQUIRE(help.find("Ctrl+b then t") != string::npos && help.find("term.paste") == string::npos &&
            help.find("overview.persist") == string::npos);
    {
        Errors errors;
        std::ofstream(path) << R"(return {mappings={["overview.move_left"]={"Shift+Left","Alt+h"},
                                   ["overview.move_right"]="Shift+Left"}})";
        fails([&] { Process({commands, "--check-mappings"}).capture(); });
        REQUIRE(errors.text().find("overview Shift+Left overview.move_left overview.move_right") != string::npos);
        help = Process({commands, "--dump-help"}).capture();
        REQUIRE(help.find("Alt+h") != string::npos && help.find("Shift+Left") == string::npos);
    }
    for (auto roots : {"'~/code'", "{'~/code', 1}"}) {
        std::ofstream(path) << "return {folder_roots=" << roots << "}";
        Errors errors;
        fails(defaults);
    }
    for (auto root : {"relative/path", "~other/code"}) {
        std::ofstream(path) << "return {folder_roots={'" << root << "'}}";
        Errors errors;
        fails(defaults);
        REQUIRE(errors.text().find("expected an absolute or ~/ path in folder_roots") != string::npos);
    }
    std::ofstream(path) << "return {persistent={nvim=false, term=true}}";
    cfg = defaults();
    REQUIRE(!cfg["persistent.nvim"].asBool() && cfg["persistent.term"].asBool());
    std::ofstream(path) << "return {persistent={typo=true}}";
    REQUIRE(defaults()["persistent.typo"] == true);
    std::ofstream(path)
        << R"(return {persistent={["music-box_1"]=true}, plugin_overrides={image="user"},viewer="sdl",desktop={picker="default-picker"}})";
    auto dynamic = defaults();
    REQUIRE(dynamic["persistent.music-box_1"] == true &&
            dynamic["plugin_overrides.image"] == "user" && dynamic["viewer"] == "sdl" &&
            dynamic["desktop.picker"] == "default-picker");
    {
        Errors errors;
        std::ofstream(path) << "return {desktop={layout='unused'}}";
        fails(defaults);
        std::ofstream(path) << R"(return {persistent={["bad.id"]=true}})";
        fails(defaults);
    }
    for (string setting : {"typo=true", "scrollback=-1", "scrollback=4294967296", "cell_w=0",
                           "cell_h=65536", "font_size=1.5", "font_path=\"\"", "font_path=\"a\\nb\"",
                           "hide_mouse=1", "copy_on_select=0", "selection=\"fff/000\""}) {
        std::ofstream(path) << "return {term={" << setting << "}}";
        Errors errors;
        fails(defaults);
        REQUIRE(errors.text().find("term." + setting.substr(0, setting.find('='))) != string::npos);
    }
    for (string setting : {"unknown='112233'", "bg='12345'", "fg='zzzzzz'", "cursor=123456",
                           "base0a='123456',base0A='abcdef'"}) {
        std::ofstream(path) << "return {theme={" << setting << "}}";
        Errors errors;
        fails(defaults);
        REQUIRE(errors.text().find("theme.") != string::npos);
    }
    std::ofstream(path.parent_path() / "base16.lua")
        << "return {base00='010203',base0D='#ABCDEF',fg='44556677'}";
    for (int first : {0, 1}) {
        std::ofstream(path) << "local first = " << first << R"lua(
            local c = require("base16")
            local palette = {}
            for i = 0, 15 do palette[first+i] = string.format("#%06x", i) end
            return {theme=c, tabs={colors={indicator=c.base0D, fg=c.fg}},
                    gui={colors={bg="#12345678"}}, picker={colors={muted=c.base00}},
                    term={cell_w=8, selection="ffffff/000000",
                          colors={fg=c.base0D, palette=palette}}}
        )lua";
        auto colors = defaults();
        viewer_env(colors);
        REQUIRE(env("N2T_THEME") == "base00=010203ff,base0d=abcdefff,fg=44556677");
        REQUIRE(env("N2T_TABS_COLORS") == "fg=44556677,indicator=abcdefff");
        REQUIRE(env("N2T_GUI_COLORS") == "bg=12345678");
        REQUIRE(env("N2T_PICKER_COLORS") == "muted=010203ff");
        auto term = env("N2T_TERM_COLORS");
        REQUIRE(term.find("fg=abcdefff,palette0=000000ff,") == 0 &&
                term.find("palette15=00000fff") != string::npos);
        REQUIRE(colors["term.selection"] == "ffffff/000000");
    }
    viewer_env(obj());
    for (auto key : {"N2T_TABS_COLORS", "N2T_GUI_COLORS", "N2T_PICKER_COLORS", "N2T_TERM_COLORS"})
        REQUIRE(!getenv(key));
    for (auto setting : {"term={colors={palette={'123456'}}}", "tabs={colors={typo='123456'}}",
                         "picker={colors={accent='xyz'}}", "gui={colors=false}"}) {
        std::ofstream(path) << "return {" << setting << "}";
        Errors errors;
        fails(defaults);
        REQUIRE(errors.text().find(".colors") != string::npos);
    }
    std::ofstream(path)<<"return {}";
    J last;
    int count = 0;
    Call call = [&](string, J kw) {
        last = kw;
        return obj({{"prefix", "C-b"}, {"read_only", true}});
    };
    Viewer viewer = [&](Call, J, string, string, bool) {
        ++count;
        return 0;
    };
    auto execute = [&](Args args) { Options(args).execute(call, "dev", "", cfg, viewer); };
    for (auto args : vector<Args>{{"--host=-bad", "list"},
                                  {"--host=dev bad", "list"},
                                  {"--host=", "list"},
                                  {"term", "--prefix=C-1"},
                                  {"term", "--prefix=ctrl-space"},
                                  {"term", "--detach", "--temporary"},
                                  {"term", "--timeout", "-1"},
                                  {"term", "a", "--cwd", "b"},
                                  {"term", "--detach", "--read-only"},
                                  {"--name", "work"},
                                  {"picker", "--name", "work"},
                                  {"-c", "picker"}})
        fails([&] { execute(args); });
    REQUIRE(last.isNull());
    REQUIRE(Options({"--host", "_user@dev-1.local:22", "list"}).op == "list");
    for (auto args : vector<Args>{{"term", "--cell-w", "9"}, {"attach", "1"}, {"--continue"}}) {
        bool hide = args[0] != "attach";
        std::ofstream(path)
            << R"(return {theme={base0A="#ABC123",base0f="112233",fg="ABCDEF44",tab_pin="#12345678"},
                       term={scrollback=0,cell_w=8,cell_h=18,selection="ffffff/a9b665",font_path="/my font.ttf",font_size=14,hide_mouse=)"
            << (hide ? "true" : "false") << "}}";
        cfg = defaults();
        execute(args);
        if (args[0] == "term")
            REQUIRE(last["args"] == arr({"--cell-w", "9", "--cell-h", "18", "--scrollback", "0",
                                         "--selection", "ffffff/a9b665"}));
        REQUIRE(cfg["theme.base0a"] == "abc123ff");
        REQUIRE(env("N2T_THEME") == "base0a=abc123ff,base0f=112233ff,fg=abcdef44,tab_pin=12345678");
        REQUIRE(env("N2T_TERM_FONT_PATH") == "/my font.ttf" && env("N2T_TERM_FONT_SIZE") == "14" &&
                env("N2T_TERM_HIDE_MOUSE") == (hide ? "1" : "0"));
    }
    REQUIRE(count == 3);
    execute({"term", "--scrollback", "42", "--cell-h", "16"});
    REQUIRE(last["args"] == arr({"--cell-w", "8", "--cell-h", "16", "--scrollback", "42",
                                 "--selection", "ffffff/a9b665"}));
    std::ofstream(path) << "return {}";
    cfg = defaults();
    execute({"term"});
    REQUIRE(last["args"] == arr() && last["persistent"] == true);
    auto apps = installed();
    for (bool enabled : {false, true}) {
        auto config = obj({{"term.copy_on_select", enabled}});
        Options({"term"}, apps).execute(call, "", "", config, viewer);
        REQUIRE(last["args"] == arr());
        string flag = enabled ? "--no-copy-on-select" : "--copy-on-select";
        Options({"term", flag}, apps).execute(call, "", "", config, viewer);
        REQUIRE(last["args"] == arr({flag}));
    }
    auto pair = application(apps, "board");
    pair["descriptor"]["arguments"] = parse(R"([
        {"name":"first","type":"string","positional":true,"required":false},
        {"name":"second","type":"string","positional":true,"required":false,"default":"two"}
    ])");
    fails([&] { Options({"board"}, arr({pair})); }, "missing earlier positional field");
    REQUIRE(Options({"board", "one"}, arr({pair})).plugin_args(obj()) == arr({"one", "two"}));
    for (string id : {"term", "nvim", "board"}) {
        REQUIRE(application(apps, id)["descriptor"]["default_persistent"] == (id != "term"));
        Options({id}, apps).execute(call, "", "", cfg, viewer);
        REQUIRE(last["program"] == id && last["persistent"] == (id != "term"));
    }
    for (auto v : {"N2T_TERM_FONT_PATH", "N2T_TERM_FONT_SIZE", "N2T_TERM_HIDE_MOUSE"})
        REQUIRE(!getenv(v));
    cfg["term.cell_w"] = "13";
    cfg["term.font_size"] = "21";
    cfg["term.scrollback"] = "30";
    viewer_env(cfg);
    REQUIRE(env("N2T_TERM_CELL_W") == "13" && env("N2T_TERM_CELL_H") == "20" &&
            env("N2T_TERM_FONT_SIZE") == "21");
    execute({"nvim", "notes", "--cell-h", "25"});
    REQUIRE(last["args"] == arr({"--cell-w", "13", "--cell-h", "25", "notes"}));
    execute({"nvim", "--cell-w", "9"});
    REQUIRE(last["args"] == arr({"--cell-w", "9"}));
    execute({"files"});
    REQUIRE(last["args"] == arr() && last["grid"] == arr({13, 20}));
    viewer_env(obj());
    REQUIRE(!getenv("N2T_THEME"));
    REQUIRE(env("N2T_TERM_CELL_W") + " " + env("N2T_TERM_CELL_H") + "\n" ==
            Process({N2T_BUILD_DIR "/n2t-gui", "--measure-font"}).capture());
    for (auto &[args, expected] : vector<std::pair<Args, J>>{
             {{"nvim", "one", "--host", "dev", "two", "--no-cwd-sync"},
              arr({"--no-cwd-sync", "one", "two"})},
             {{"nvim", "one", "--host", "dev", "--", "-two"}, arr({"one", "./-two"})},
             {{"term", "a b", "--cell-w", "8"}, arr({"--cwd", "a b", "--cell-w", "8"})},
             {{"files", "--", "--help"}, arr({"./--help"})},
             {{"image", "--no-hud", "--", "-x"}, arr({"--file=-x", "--no-hud"})},
             {{"pdf", "x", "--no-watch"}, arr({"--file", "x", "--no-watch"})},
             {{"web", "--no-shm", "https://example.invalid/a?b&c"},
              arr({"--no-shm", "https://example.invalid/a?b&c"})}})
        if (args.front() != "web" || fs::exists(fs::path(env("N2T_PLUGIN_PATH")) / "n2t-web"))
            REQUIRE(Options(args, installed()).plugin_args(obj()) == expected);
}

// Simulate a terminal that configures its surface, then fails a slow PTY exec.
int failed_term(Args args)
{
    unsigned id = std::stoul(args.at(3));
    using Client = std::unique_ptr<n2t_client, decltype(&n2t_client_destroy)>;
    auto producer = [&](n2t_surface_create &surface) {
        Client client(n2t_client_connect_uri(args.at(1).c_str(), nullptr), n2t_client_destroy);
        auto c = client.get();
        REQUIRE(c && !n2t_client_handshake(c, N2T_CLIENT_ROLE_PLUGIN, N2T_CAP_DRAW_LIST, "test"));
        REQUIRE(!n2t_client_session_attach(c, id, false));
        REQUIRE(!n2t_client_surface_create(c, id, 800, 480, 1));
        REQUIRE(n2t_client_step(c, 2000) == 1);
        n2t_header h{};
        const uint8_t *data;
        size_t len;
        int fd;
        REQUIRE(n2t_client_poll_frame(c, &h, &data, &len, &fd) == 1);
        REQUIRE(h.opcode == N2T_OP_SURFACE_CREATE);
        REQUIRE(n2t_decode_surface_create(&surface, data, len) == int(len));
        return client;
    };
    n2t_surface_create own{};
    auto client = producer(own);
    if (has(args, "log-exit") || has(args, "log-signal")) {
        REQUIRE(!n2t_client_frame_commit(client.get(), own.surface_id, 1));
        REQUIRE(!n2t_client_flush(client.get(), 2000));
        for (auto end = now() + 5; !fs::exists(env("HOME") + "/finish");) {
            REQUIRE(now() < end);
            usleep(10000);
        }
        std::ofstream(env("HOME") + "/plugin-pid") << getpid();
        string marker = has(args, "log-signal") ? "signal" : "exit";
        std::cerr << marker + " diagnostic one\n" + marker + " diagnostic two\n";
        if (has(args, "log-signal"))
            raise(SIGKILL);
        // Keep the producer socket open until exit so disconnect cleanup cannot send SIGTERM first.
        _exit(128 + SIGKILL);
    }
    if (has(args, "race")) {
        REQUIRE(!n2t_client_frame_commit(client.get(), own.surface_id, 1) &&
                !n2t_client_flush(client.get(), 2000));
        std::ofstream("committed") << id;
        return 1;
    }
    usleep(300000);
    std::ofstream("failed-exec") << id;
    return 1;
}

// Model OpenSSH's separate client log, controlling terminal and multiplexed channels.
int tty_ssh(const Args &args, const string &scenario)
{
    REQUIRE(!getenv("N2T_SSH_ATTEMPT_FD"));
    auto option = [&](string key) {
        auto i = std::find(args.begin(), args.end(), key);
        return i != args.end() && ++i != args.end() ? *i : "";
    };
    auto record = [](char step) { std::ofstream(env("HOME") + "/steps", std::ios::app) << step; };
    if (has(args, "-G")) {
        record('G');
        std::cout << "userknownhostsfile none\nstricthostkeychecking ask\n";
        if (scenario == "config-batch")
            std::cout << "batchmode yes\n";
        return 0;
    }
    REQUIRE(option("--") == "me@dev");
    if (has(args, "-F"))
        REQUIRE(has(args, "-oStrictHostKeyChecking=yes"));
    if (has(args, "BatchMode=no")) {
        record('I');
        REQUIRE(has(args, "-M") && has(args, "-N") && has(args, "ControlPersist=no"));
        REQUIRE(env("SSH_ASKPASS_REQUIRE") == "never" && tcgetpgrp(0) == getpgrp());
        auto path = fs::path(option("-S"));
        REQUIRE(fs::status(path.parent_path()).permissions() == fs::perms::owner_all);
        if (scenario == "unknown") {
            REQUIRE(has(args, "StrictHostKeyChecking=ask"));
            std::cerr << "Trust fixture? ";
            string answer;
            REQUIRE(std::getline(std::cin, answer) && answer == "yes");
        }
        termios original{};
        check(tcgetattr(0, &original));
        auto hidden = original;
        hidden.c_lflag &= ~ECHO;
        check(tcsetattr(0, TCSANOW, &hidden));
        for (int attempt = 0;; ++attempt) {
            std::cerr << (scenario == "encrypted" ? "Passphrase: " : "Password: ");
            string answer;
            REQUIRE(std::getline(std::cin, answer));
            if (answer == "fixture-response")
                break;
            REQUIRE(!attempt);
        }
        check(tcsetattr(0, TCSANOW, &original));
        if (scenario == "repaired")
            std::ofstream(env("HOME") + "/n2t/known_hosts") << "new pin\n";
        Fd socket(listen_on(path, SOCK_STREAM));
        for (;;)
            pause();
    }
    REQUIRE(has(args, "BatchMode=yes"));
    if (!env("N2T_SSH_CONTROL_PATH").empty() && scenario != "inherited") {
        REQUIRE(option("-S") == env("N2T_SSH_CONTROL_PATH") && fs::is_socket(option("-S")));
        REQUIRE(env("N2T_SSH_CONTROL_HOST") == "me@dev" && getenv("N2T_SSH_CONTROL_POLICY"));
        REQUIRE(has(args, "-oControlMaster=no") && has(args, "-oStrictHostKeyChecking=yes"));
        REQUIRE(env("N2T_SSH_CONTROL_POLICY").empty() == option("-F").empty());
        record(args.back() == "n2t bridge" ? 'T' : 'R');
        return -1;
    }
    record(args.back() == "n2t bridge" ? 'T' : 'B');
    if (scenario == "key" || scenario == "missing-tmp")
        return -1;
    string message = "me@dev: Permission denied (publickey,password).\n";
    if (scenario == "changed")
        message = "WARNING: REMOTE HOST IDENTIFICATION HAS CHANGED!\nHost key verification failed.\n";
    if (scenario == "revoked")
        message = "WARNING: REVOKED HOST KEY DETECTED!\n" + message;
    if (scenario == "unknown" || scenario == "pinned")
        message = "Host key verification failed.\n";
    if (scenario == "offline")
        message = "Connection refused\n";
    if (scenario == "remote-exit" || option("-E").empty())
        std::cerr << message;
    else
        std::ofstream(option("-E")) << message;
    if (scenario == "started")
        std::cout << "bridge output\n" << std::flush;
    return scenario == "other-status" ? 1 : 255;
}

// Both RPC and the binary bridge use the staged programs.
int ssh(Args args)
{
    if (auto scenario = env("TEST_TTY"); !scenario.empty()) {
        int status = tty_ssh(args, scenario);
        if (status >= 0)
            return status;
    } else {
        REQUIRE(args.size() == 6);
        REQUIRE(Args(args.begin(), args.begin() + 5) ==
                Args({"-T", "-o", "BatchMode=yes", "--", "me@dev"}));
    }
    for (auto key : {"HOME", "XDG_RUNTIME_DIR", "XDG_CONFIG_HOME"})
        set(key, env("REMOTE"));
    set("XDG_STATE_HOME", env("REMOTE") + "/state");
    set("N2T_PLUGIN_PATH",env("REMOTE_PLUGINS"));
    fs::current_path(env("REMOTE"));
    if (args.back() == "n2t bridge") {
        auto socket = env("TEST_TTY_SOCKET");
        REQUIRE(!socket.empty());
        execlp("n2t", "n2t", "bridge", "--socket", socket.c_str(), nullptr);
        check(-1);
    }
    if (args.back().rfind("n2t _view ", 0) == 0) {
        auto key = args.back().substr(10);
        if (env("TEST_REMOTE_CLOSE") == "1") {
            string display;
            if (std::ifstream("display") >> display && key == digest(display).substr(0, 16)) {
                if (!fs::exists("refused")) {
                    std::ofstream("refused");
                    return 255; // MaxSessions 1
                }
                request("", "present", obj({{"window", display}, {"close", true}}));
                return 0;
            }
            std::ofstream("display", std::ios::app) << key << "\n";
        }
        if (env("TEST_WINDOW") == "1" && !fs::exists(key + ".reconnected") &&
            !fs::exists(directory("manager") + "/" + digest(key).substr(0, 16))) {
            // Lose the first event in transit, then lose its acknowledgment on retry.
            auto socket = connect_to(directory("manager") + "/" + key + "/n2t.sock", SOCK_STREAM, 5);
            auto header = packet_data(socket, 5, MSG_WAITALL);
            REQUIRE(header.size() == 5 && header[0] == 'T');
            {
                uint32_t len;
                memcpy(&len, header.data() + 1, sizeof len);
                REQUIRE(le32toh(len) < 4096);
                std::cout << header << packet_data(socket, le32toh(len), MSG_WAITALL) << std::flush;
            }
            if (!fs::exists(key + ".lost")) {
                std::ofstream(key + ".broken");
                REQUIRE(packet_data(socket, 1) == "W");
                std::ofstream(key + ".lost") << getpid();
                return 255;
            }
            auto event = packet_data(socket, 5, MSG_WAITALL);
            REQUIRE(event.size() == 5 && event[0] == 'W');
            // Withdraw only this fixture's local launcher for the first delivered request.
            auto launcher = fs::path(env("REMOTE")).parent_path() / "bin/n2t";
            if (!fs::exists(key + ".retry")) {
                fs::rename(launcher, launcher.string() + ".offline");
                std::ofstream(key + ".retry") << event;
                std::cout << event << std::flush;
                REQUIRE(std::cin.get() == EOF);
                return 255;
            }
            REQUIRE(config_text(key + ".retry") == event);
            if (!fs::exists(launcher))
                fs::rename(launcher.string() + ".offline", launcher);
            std::cout << event << std::flush;
            event[0] = 'A';
            string ack(5, 0);
            REQUIRE(std::cin.read(ack.data(), 5) && ack == event);
            if (!fs::exists(key + ".acked")) {
                std::ofstream(key + ".acked");
                return 255;
            }
            send_data(socket, ack);
            check(shutdown(socket, SHUT_WR));
            REQUIRE(packet_data(socket, 1).empty());
            std::ofstream(key + ".reconnected");
            return 0;
        }
        execlp("n2t", "n2t", "_view", key.c_str(), nullptr);
        check(-1);
    }
    std::ostringstream input;
    input << std::cin.rdbuf();
    if (fs::exists("outside-path")) {
        if (args.back() == "n2t _rpc") {
            std::cerr << "n2t: command not found\n";
            return 127;
        }
        if (args.back().find("bin-path") != string::npos) {
            std::cout << "/remote/n2t";
            return 0;
        }
        REQUIRE(args.back() == "'/remote/n2t' _rpc");
    } else
        REQUIRE(args.back() == "n2t _rpc");
    std::ofstream("requests", std::ios::app) << input.str() << "\n";
    const auto rpc = parse(input.str());
    if (rpc["op"] == "list" && fs::remove("text-list")) {
        std::cout << R"({"sessions":[{"id":7,"name":"猫\n\u001b","program":"raw\troom",
                         "persistent":true,"viewers":0}]})";
        return 0;
    }
    if (rpc["op"] == "list" && fs::remove("invalid-count")) {
        std::cout << R"({"sessions":[{"id":7,"name":"x","program":"raw",
                         "persistent":true,"viewers":"2"}]})";
        return 0;
    }
    if (rpc["op"] == "list" && fs::remove("text-error")) {
        std::cout << R"({"error":"猫\r\n\u001b"})";
        return 0;
    }
    if (rpc["op"] == "launch" && fs::remove("private-error")) {
        std::cerr << "private diagnostic\n";
        std::cout << R"({"error":"private detail"})";
        return 0;
    }
    if (rpc["op"] == "launch" && fs::remove("text-launch")) {
        std::cout << R"({"session":{"id":7,"name":"猫\n\u001b"}})";
        return 0;
    }
    if (rpc["op"] == "attach" && fs::remove("fail-attach")) {
        std::cout << R"({"error":"session unavailable"})";
        return 0;
    }
    if (rpc["op"] == "list" && fs::remove("mixed-list")) {
        std::cerr << "\033\r" << string(2 * limit, 'x');
        std::cout << R"({"sessions":[
            {"id":1,"name":"unmanaged\tsession","program":"raw","managed":false,"persistent":true,
             "launch_id":"fedcba9876543210fedcba9876543210"},
            {"id":3,"name":"bad\tname","program":"term","persistent":true,
             "launch_id":"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"},
            {"id":4,"name":"legacy","program":"raw","persistent":true},
            {"id":5,"name":"bad launch","program":"term","persistent":true,"launch_id":"bad"},
            {"id":1.0,"name":"decimal","program":"term","managed":true,"persistent":true,
             "launch_id":"aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"},
            {"id":1e0,"name":"exponent","program":"term","managed":true,"persistent":true,
             "launch_id":"bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb"},
            42,
            {"id":2,"name":"work","program":"term","managed":true,"persistent":true,
             "launch_id":"0123456789ab4def8123456789abcdef"}]})";
        return 0;
    }
    if (rpc["op"] == "list" && fs::exists("large-list")) {
        string reply = R"({"sessions":[]})";
        reply.resize(limit, ' ');
        std::cout << reply;
        if (fs::exists("overflow")) {
            std::cout << ' ' << std::flush;
            pause(); // The reader must reject the extra byte without waiting for EOF.
        }
        return 0;
    }
    if (rpc["op"] == "present" && rpc["close"] == true && fs::remove("fail-window"))
        return 255;
    if (rpc["op"] == "release" && !rpc["context"].isNull() && fs::remove("fail-release"))
        return 255;
    std::cout << Process({"n2t", "_rpc"}).capture(input.str(), 12);
    return 0;
}
Peer desktop_observer()
{
    Peer observer;
    auto uri = "unix://" + directory("manager") + "/picker";
    observer.client.reset(n2t_client_connect_uri(uri.c_str(), nullptr));
    auto c = observer.get();
    REQUIRE(c && !n2t_client_handshake(c, N2T_CLIENT_ROLE_PLUGIN, N2T_MANAGEMENT_CAPS, "count"));
    REQUIRE(n2t_client_get_info(c)->caps ==
            (N2T_CAP_SESSION_LIST | N2T_CAP_SESSION_WATCH | N2T_CAP_SESSION_VIEW));
    return observer;
}

bool desktop_counts(unsigned viewers, unsigned writers)
{
    auto observer = desktop_observer();
    auto c = observer.get();
    n2t_session_list_managed q{1};
    auto data = observer.reply(n2t_client_session_list_managed(c, &q)).session_snapshot.sessions;
    n2t_managed_info row{};
    REQUIRE(n2t_decode_managed_info(&row, data.data, data.len) == int(data.len));
    REQUIRE(row.viewers == viewers && row.writers == writers);
    return row.persistent;
}

string group_checkpoint()
{
    std::ifstream file(directory("manager") + "/groups-" + digest("") + ".bin", std::ios::binary);
    REQUIRE(file);
    return {std::istreambuf_iterator<char>(file), {}};
}

string draw_text(const uint8_t *data, size_t len)
{
    n2t_draw_iter it;
    REQUIRE(!n2t_draw_iter_init(&it, data, len));
    n2t_draw_command cmd;
    string text;
    int rc;
    while ((rc = n2t_draw_iter_next(&it, &cmd)) > 0) {
        if (cmd.header.opcode == N2T_DRAW_TEXT_RUN) {
            auto run = cmd.body.text_run.text;
            text.append(run.data, run.len);
        } else if (cmd.header.opcode == N2T_DRAW_CELL_GRID_DELTA) {
            auto cells = cmd.body.cell_grid_delta.cells;
            while (cells.len) {
                n2t_cell cell;
                int n = n2t_decode_cell(&cell, cells.data, cells.len);
                REQUIRE(n > 0);
                text.append(cell.grapheme.data, cell.grapheme.len);
                cells.data += n;
                cells.len -= n;
            }
        } else
            continue;
        text += '\n';
    }
    REQUIRE(rc == 0);
    return text;
}

void desktop_hello(n2t_client *c, n2t_client_role role, uint64_t extra = 0)
{
    auto caps = N2T_CAP_DESKTOP_OUTPUT | N2T_CAP_DRAW_LIST | N2T_CAP_RASTER_TILE | N2T_CAP_COMPOSE;
    REQUIRE(c && !n2t_client_handshake(c, role, caps | extra, "desktop-test"));
    auto info = n2t_client_get_info(c);
    REQUIRE(info->minor >= 2 && (info->caps & N2T_CAP_DESKTOP_OUTPUT));
}

void desktop_tap(n2t_client *c, const n2t_desktop_scene &scene, uint32_t usage, uint16_t mods = 0,
                 char text = 0)
{
    uint8_t body[32];
    for (uint8_t action : {N2T_KEY_ACTION_PRESS, N2T_KEY_ACTION_RELEASE}) {
        n2t_key_event k{usage, mods, action};
        int n = n2t_encode_key_event(body, sizeof body, &k);
        REQUIRE(n > 0);
        n2t_desktop_input key{scene.revision, scene.input_epoch, N2T_OP_KEY_EVENT,
                              {body, uint32_t(n)}};
        REQUIRE(!n2t_client_desktop_input(c, &key));
        if (text && action == N2T_KEY_ACTION_PRESS) {
            n2t_text_input t{{&text, 1}};
            n = n2t_encode_text_input(body, sizeof body, &t);
            key.kind = N2T_OP_TEXT_INPUT;
            key.body.len = n;
            REQUIRE(n > 0 && !n2t_client_desktop_input(c, &key));
        }
    }
    REQUIRE(!n2t_client_flush(c, 4000));
}

int gui(Args args)
{
    if (args == Args{"--probe-dmabuf"}) {
        std::cout << "import\n";
        return 0;
    }
    if (env("TEST_SIZE") == "1") {
        REQUIRE(args.size() == 6 && args[2] == "--height" && args[3] == "633" &&
                args[4] == "--width" && args[5] == "944");
        return 0;
    }
    for (auto [flag, expected] : Env{{"--width", "1280"}, {"--height", "800"}}) {
        auto it = std::find(args.begin() + std::min<size_t>(2, args.size()), args.end(), flag);
        if (it != args.end()) {
            REQUIRE(it + 1 != args.end() && it[1] == expected);
            args.erase(it, it + 2);
        }
    }
    if (args.size() == 4 && args[2] == "--config") {
        REQUIRE(config_text(args[3]) == "Config = {gui = {surface_id = 7}}");
        REQUIRE(!getenv("N2T_TAB_FD") && !getenv("N2T_TAB_SOCKET"));
        REQUIRE((getenv("N2T_DESKTOP_CLOSE_FD") != nullptr) == (env("N2T_DESKTOP") != "0"));
        return 0;
    }
    if (env("N2T_DESKTOP") != "0") {
        bool spectator = env("TEST_SPECTATOR") == "1";
        if (spectator) {
            REQUIRE(!args.empty() && args.back() == "--read-only");
            args.pop_back();
        }
        bool picker_attach = !env("TEST_PICKER_ATTACH").empty();
        bool remote = !env("REMOTE").empty() && (!picker_attach || args.at(1).rfind("ssh://", 0) == 0);
        if (picker_attach && remote && fs::remove(fs::path(env("REMOTE")) / "fail-viewer"))
            return 1;
        REQUIRE(args.size() == 2 && args[0] == "--connect" &&
                args[1].rfind(remote ? "ssh://me@dev/n2t _view " : "unix://", 0) == 0);
        for (auto key : {"N2T_TAB_FD", "N2T_TAB_SOCKET", "N2T_TABS", "N2T_CLOSE_FILE"})
            REQUIRE(!getenv(key));
        if (env("TEST_REMOTE_CLOSE") == "1") {
            set("SDL_VIDEO_DRIVER", "dummy");
            set("SDL_RENDER_DRIVER", "software");
            execl(N2T_BUILD_DIR "/n2t-gui", "n2t-gui", "--connect", args[1].c_str(), nullptr);
            check(-1);
        }
        auto close_window = [] {
            int fd = std::stoi(env("N2T_DESKTOP_CLOSE_FD"));
            send_data(fd, "C");
            REQUIRE(packet_data(fd, 1).empty());
        };
        uint64_t terminal_generation = 0;
        string terminal_id;
        for (bool reconnected = false;; reconnected = true) {
            std::unique_ptr<n2t_client, decltype(&n2t_client_destroy)> client(
                n2t_client_connect_uri(args[1].c_str(), nullptr), n2t_client_destroy);
            auto c = client.get();
            desktop_hello(c, spectator ? N2T_CLIENT_ROLE_SPECTATOR : N2T_CLIENT_ROLE_VIEWER);
            n2t_desktop_output_size size{1280, 900, 1};
            REQUIRE(!n2t_client_desktop_output_size(c, &size) && !n2t_client_flush(c, 4000));
            uint8_t body[32] = {1};
            n2t_desktop_input focus{1, 1, N2T_OP_FOCUS_EVENT, {body, 1}};
            REQUIRE(!n2t_client_desktop_input(c, &focus) && !n2t_client_flush(c, 4000));
            bool select = !reconnected && env("TEST_PICKER") == "1";
            n2t_desktop_scene scene{};
            auto tap = [&](uint32_t usage, uint16_t mods = 0, char text = 0) {
                desktop_tap(c, scene, usage, mods, text);
            };
            uint32_t app_stream = 0, label_stream = 0;
            auto wait_scene = [&](bool picker, bool app_frame = false, const char *label = nullptr,
                                  uint32_t previous_label_stream = 0, const char *absent_label = nullptr) {
                auto end = now() + 5;
                uint32_t matched_stream = 0;
                for (;;) {
                    n2t_header h{};
                    const uint8_t *data;
                    size_t len;
                    int fd;
                    if (now() >= end || n2t_client_step(c, 4000) != 1)
                        throw runtime_error(string("missing desktop scene for ") +
                                            (label ? label : picker ? "picker" : "app"));
                    REQUIRE(n2t_client_poll_frame(c, &h, &data, &len, &fd) == 1 && fd < 0);
                    REQUIRE(h.opcode != N2T_OP_ERROR);
                    if (label && label_stream != previous_label_stream &&
                        h.opcode == N2T_OP_DRAW_LIST && h.target_id == label_stream) {
                        auto text = draw_text(data, len);
                        if ((picker || text.find("Commands") != string::npos) &&
                            text.find(label) != string::npos) {
                            REQUIRE(!absent_label || text.find(absent_label) == string::npos);
                            matched_stream = h.target_id;
                        }
                    }
                    if (h.opcode == N2T_OP_FRAME_COMMIT) {
                        n2t_frame_commit frame{};
                        REQUIRE(n2t_decode_frame_commit(&frame, data, len) == int(len));
                        REQUIRE(!n2t_client_frame_ack(c, h.target_id, frame.sequence, 4));
                        if ((app_frame && h.target_id == app_stream) ||
                            (matched_stream && matched_stream == label_stream &&
                             h.target_id == matched_stream))
                            return;
                    }
                    if (h.opcode != N2T_OP_DESKTOP_SCENE)
                        continue;
                    REQUIRE(n2t_decode_desktop_scene(&scene, data, len) == int(len));
                    // The picker fills the output. Tabs places the app and strip together.
                    if (!picker && scene.layers.len >= 80) {
                        n2t_desktop_layer app{};
                        REQUIRE(n2t_decode_desktop_layer(&app, scene.layers.data, 40) == 40);
                        if (app.visible_h == scene.height)
                            continue;
                        app_stream = app.root_stream_id;
                        if (label && scene.layers.len == 120) {
                            n2t_desktop_layer overlay{};
                            REQUIRE(n2t_decode_desktop_layer(&overlay, scene.layers.data + 80, 40) == 40);
                            REQUIRE(overlay.visible_w == scene.width && overlay.visible_h == scene.height);
                            label_stream = overlay.root_stream_id;
                        }
                        if (!label && !app_frame)
                            return;
                    }
                    if (picker && scene.layers.len >= 40) {
                        n2t_desktop_layer layer{};
                        REQUIRE(n2t_decode_desktop_layer(&layer, scene.layers.data, 40) == 40);
                        if (layer.visible_h == scene.height) {
                            if (!label)
                                return;
                            label_stream = layer.root_stream_id;
                        }
                    }
                }
            };
            if (env("TEST_RELOAD_PICKER") == "1") {
                wait_scene(true, false, "Original Reload App");
                auto next = config_path() + ".next";
                std::ofstream(next)
                    << "return {apps={reload_app={name='Updated Reload App',cmd={'fixture'}}}}";
                fs::rename(next, config_path());
                wait_scene(true, false, "Updated Reload App", 0, "Original Reload App");
                close_window();
                return 0;
            }
            if (select) {
                auto pairing = env("TEST_PICKER_PAIR");
                if (pairing == "allowed")
                    wait_scene(true, false, "Pair phone");
                else if (pairing == "denied") {
                    wait_scene(true, false, "Esc Close", 0, "Pair phone");
                    tap(63); // F6 must leave the read-only picker usable.
                } else
                    wait_scene(true);
                tap(40);
            }
            wait_scene(false);
            if (env("TEST_TOP_TABS") == "1") {
                n2t_desktop_layer app{}, strip{};
                REQUIRE(n2t_decode_desktop_layer(&app, scene.layers.data, 40) == 40);
                REQUIRE(n2t_decode_desktop_layer(&strip, scene.layers.data + 40, 40) == 40);
                REQUIRE(strip.visible_y == 0 && strip.visible_h > 0);
                REQUIRE(app.visible_y == int32_t(strip.visible_h) &&
                        app.visible_h + strip.visible_h == scene.height);
            }
            if (picker_attach) {
                int fd = std::stoi(env("N2T_DESKTOP_CLOSE_FD"));
                auto race = fs::path(env("REMOTE")) / "cancel-race";
                if (remote) {
                    if (fs::is_socket(race)) {
                        auto peer = connect_to(race, SOCK_STREAM, 5);
                        REQUIRE(packet_data(peer, 1) == "R");
                        send_data(fd, "R");
                        REQUIRE(packet_data(peer, 1).empty());
                        return 1;
                    }
                    send_data(fd, "R");
                } else {
                    bool cancel = env("TEST_PICKER_ATTACH") == "cancel";
                    Fd listener = cancel ? listen_on(race, SOCK_STREAM) : Fd();
                    tap(44, N2T_MODIFIER_CTRL);
                    tap(26);
                    for (int attempt = 0; attempt < 3; ++attempt) {
                        wait_scene(true, false, "[me@dev] retry");
                        tap(81);
                        tap(40);
                        if (cancel) {
                            REQUIRE(readable(listener, 4000));
                            Fd peer(check(n2t_accept(listener, false)));
                            // Release the viewer's ready signal alongside Esc. It must be reaped.
                            tap(41);
                            send_data(peer, "R");
                            REQUIRE(readable(peer, 3000) && packet_data(peer, 1).empty());
                            break;
                        }
                        if (attempt < 2) {
                            wait_scene(true, false, "Remote attach failed");
                            tap(62);
                        }
                    }
                    wait_scene(false);
                }
                close_window();
                return 0;
            }
            auto active = [&] {
                n2t_desktop_node app{};
                REQUIRE(n2t_decode_desktop_node(&app, scene.nodes.data, scene.nodes.len) > 0);
                REQUIRE(app.stream_id == app_stream);
                return app.generation;
            };
            if (env("TEST_FOLDERS") == "1") {
                auto observer = desktop_observer();
                auto board = active();
                REQUIRE(env("N2T_LIVE_CONFIG") == directory("manager") + "/live.env");
                auto strip = [&] {
                    n2t_desktop_layer layer{};
                    REQUIRE(n2t_decode_desktop_layer(&layer, scene.layers.data + 40, 40) == 40);
                    return layer.root_stream_id;
                };
                auto initial = strip();
                auto font = fs::path(env("HOME")) / "font";
                std::ofstream(font) << "11 22";
                string config = "return {term={font_path='" + font.string() + R"('},
                    leader='C-b',timeout=73,persistent={term=true},
                    tabs={position='top',height=54,indicator_height=0,padding=7},
                    folder_roots={'~/extra','~/uni','~'},
                    desktop={tabs='test-tabs',commands='test-commands',overview='test-default-picker'}})";
                std::ofstream(config_path()) << config;
                do {
                    wait_scene(false);
                } while (strip() == initial);
                REQUIRE(active() == board);
                n2t_desktop_layer app{};
                REQUIRE(n2t_decode_desktop_layer(&app, scene.layers.data, 40) == 40);
                REQUIRE(app.visible_y == 54 && app.visible_h == scene.height - 54);
                auto single = config;
                single.insert(single.find("height=54"), "show_single=false,");
                std::ofstream(config_path()) << single;
                wait_scene(true); // The only app now fills the output.
                REQUIRE(scene.layers.len == 40 && n2t_decode_desktop_layer(&app, scene.layers.data, 40) == 40);
                app_stream = app.root_stream_id;
                REQUIRE(app.placement_id == 1 && active() == board);
                string settings;
                REQUIRE(std::getline(std::ifstream(env("HOME") + "/tabs.ran"), settings));
                REQUIRE(settings == "73 11 22 0 0 7");
                std::ofstream(config_path()) << config;
                wait_scene(false);
                auto overview = [&] {
                    tap(5, N2T_MODIFIER_CTRL);
                    tap(18); // o
                    wait_scene(true, false, "This window");
                };
                auto tabs = fs::path(env("N2T_PLUGIN_PATH")) / "n2t-test-tabs";
                fs::rename(tabs, tabs.string() + ".removed");
                expect_auto_rejection(config.substr(0, config.size() - 1) + ",theme={base00='010203'}}",
                                      "unavailable plugin test-tabs");
                string theme;
                REQUIRE(std::getline(std::ifstream(env("N2T_LIVE_CONFIG")), theme) && theme == "N2T_THEME=");
                fs::rename(tabs.string() + ".removed", tabs);
                overview();
                auto previous = label_stream;
                std::ofstream(font.string() + ".new") << "12 24";
                fs::rename(font.string() + ".new", font);
                std::ofstream(config_path()) << config << "\n";
                wait_scene(true, false, "This window", previous);
                string timeout, width, height;
                REQUIRE(std::ifstream(env("HOME") + "/default-picker.ran") >> timeout >> width >> height);
                REQUIRE(width == "12" && height == "24");
                tap(41);
                wait_scene(false);
                expect_auto_rejection("return {leader='C-b',desktop={tabs='default-picker'}}",
                                      "wrong provider for desktop.tabs");
                for (auto key : {9, 44}) { // f, Space
                    overview();
                    tap(5, N2T_MODIFIER_CTRL);
                    tap(key, 0, key == 9 ? 'f' : ' ');
                    wait_scene(true, false, key == 9 ? "project" : "Whiteboard");
                    tap(41);
                    wait_scene(false);
                    REQUIRE(active() == board && observer.list().size() == 1);
                }
                overview();
                tap(5, N2T_MODIFIER_CTRL);
                tap(6, 0, 'c');
                do {
                    wait_scene(false);
                } while (active() == board);
                auto terminal = active();
                auto launched = observer.list();
                REQUIRE(std::any_of(launched.begin(), launched.end(), [](const J &r) {
                    return r["program"] == "term" && r["persistent"] == true;
                }));
                overview();
                REQUIRE(scene.layers.len == 120); // Picker and both previews, including the old board.
                tap(41);
                wait_scene(false);
                REQUIRE(active() == terminal && observer.list().size() == 2);
                overview();
                tap(27, 0, 'x');
                wait_scene(true, false, "Stop #");
                tap(28, 0, 'y');
                auto deadline = now() + 5;
                while (observer.list().size() != 1) {
                    REQUIRE(now() < deadline);
                    usleep(10000);
                }
                tap(40); // Still looking at the Stop prompt. Ignore Enter until the new frame.
                wait_scene(true, false, "1 tab");
                tap(40);
                wait_scene(false);
                REQUIRE(active() == board);
                tap(5, N2T_MODIFIER_CTRL);
                tap(9);
                wait_scene(true, false, "project");
                std::ofstream(config_path()) << "return {leader='C-b',folder_roots={'~/fresh-root'}}";
                wait_scene(true, false, "fresh-root");
                std::ofstream(config_path()) << "return {leader='C-b',folder_roots={'~/extra','~/uni','~'}}";
                wait_scene(true, false, "project");
                tap(41);
                wait_scene(false);
                REQUIRE(active() == board);
                auto pick = [&](string path, unsigned count) {
                    auto previous = active();
                    tap(5, N2T_MODIFIER_CTRL);
                    tap(9); // Folder picker
                    wait_scene(true);
                    n2t_text_input text{wire_text(path)};
                    int n = n2t_encode_text_input(body, sizeof body, &text);
                    n2t_desktop_input input{scene.revision, scene.input_epoch, N2T_OP_TEXT_INPUT,
                                            {body, uint32_t(n)}};
                    REQUIRE(n > 0 && !n2t_client_desktop_input(c, &input));
                    tap(40);
                    // Tabs restores the previous layout before opening the selection.
                    do {
                        wait_scene(false);
                    } while (active() == previous);
                    auto rows = observer.list();
                    REQUIRE(rows.size() == count);
                    REQUIRE(std::any_of(rows.begin(), rows.end(), [&](const J &row) {
                        return row["id"].asUInt() == active() && row["program"] == "term" &&
                               row["name"] != fs::path(path).filename().string();
                    }));
                    return active();
                };
                auto link = fs::path(env("HOME")) / "project-link";
                fs::create_directory_symlink(link.parent_path() / "extra/project", link);
                auto existing = request("", "launch", obj({{"program", "term"}, {"name", "project"},
                                                            {"args", arr({"--cwd=" + link.string()})},
                                                            {"detached", true}}));
                auto first = pick("extra/project", 3);
                REQUIRE(first != existing["session"]["id"].asUInt());
                REQUIRE(pick("uni/project", 4) != first);
                REQUIRE(pick("extra/project", 5) != first);
                pick("2026", 6);
                pick("taken", 7);
                for (unsigned count : {8u, 9u}) {
                    // Overview previews can show other existing tabs before the new terminal gains focus.
                    auto before = observer.list();
                    if (count == 8)
                        overview();
                    tap(5, N2T_MODIFIER_CTRL);
                    tap(6, 0, 'c'); // Ordinary terminals in the same cwd stay distinct.
                    do {
                        wait_scene(false);
                    } while (std::any_of(before.begin(), before.end(), [&](const J &row) {
                        return row["id"].asUInt() == active();
                    }));
                    auto rows = observer.list();
                    REQUIRE(rows.size() == count);
                    REQUIRE(std::any_of(rows.begin(), rows.end(), [&](const J &row) {
                        return row["id"].asUInt() == active() && row["program"] == "term";
                    }));
                }
            } else if (env("TEST_FILES") == "1") {
                wait_scene(false, true);
                for (char ch : string("jk/jk")) {
                    tap(ch == '/' ? 56 : ch == 'j' ? 13 : 14, 0, ch);
                    wait_scene(false, true);
                }
            }
            if (env("TEST_FILES") == "1" || env("TEST_FOLDERS") == "1") {
                close_window();
                return 0;
            }
            auto expect_title = [](string name) {
                int fd = std::stoi(env("N2T_DESKTOP_TITLE_FD"));
                REQUIRE(readable(fd, 4000));
                REQUIRE(packet_data(fd, 4096) == name + "\n");
            };
            if (env("TEST_TITLES") == "1" && spectator) {
                auto rows = desktop_observer().list();
                REQUIRE(rows.size() == 2);
                for (auto &row : rows)
                    REQUIRE(row["viewers"].asUInt() == (row["program"] == "term" ? 1 : 2));
                if (!reconnected)
                    continue;
                close_window();
                return 0;
            }
            if (env("TEST_TITLES") == "1" && !reconnected) {
                expect_title("first");
                request("", "rename", obj({{"target", "first"}, {"name", "dev/a.b"}}));
                expect_title("dev/a.b");
                auto first = app_stream;
                tap(44, N2T_MODIFIER_CTRL);
                tap(6);
                while (app_stream == first)
                    wait_scene(false);
                auto rows = request("", "list", obj())["sessions"];
                REQUIRE(rows.size() == 2);
                auto &term = rows[0]["program"] == "term" ? rows[0] : rows[1];
                REQUIRE(term["program"] == "term");
                expect_title(str(term["name"]));
                terminal_generation = active();
                terminal_id = term["id"].asString();
                continue;
            }
            if (terminal_generation) {
                REQUIRE(active() == terminal_generation);
                for (char ch : string("echo rejoined"))
                    tap(ch == ' ' ? 44 : 4 + ch - 'a', 0, ch);
                tap(40);
                Process wait({env("TEST_BINARY"), "wait", terminal_id, "--contains", "\nrejoined",
                              "--timeout", "4000"});
                REQUIRE(wait.capture("", 6).empty());
                Process reader({env("TEST_BINARY"), "attach", "dev/a.b", "--read-only"});
                reader.vars["TEST_SPECTATOR"] = "1";
                REQUIRE(wait_child(reader.spawn()) == 0);
                tap(44, N2T_MODIFIER_CTRL);
                tap(30);
                expect_title("dev/a.b");
                close_window();
                return 0;
            }
            if (env("TEST_WINDOW") == "1") {
                auto path = env("HOME") + "/original-window";
                bool second = fs::exists(path);
                if (second) {
                    string original;
                    REQUIRE(std::getline(std::ifstream(path), original) && original != args[1]);
                } else {
                    // The desktop plugin must retain the destination across an Overview refresh.
                    tap(44, N2T_MODIFIER_CTRL);
                    tap(18);
                    wait_scene(true, false, "This window");
                    tap(62); // F5
                    wait_scene(true, false, remote ? "SSH me@dev" : "LOCAL");
                    tap(41);
                    wait_scene(false);
                    std::ofstream(path) << args[1];
                    auto wait_file = [](const string &file) {
                        auto end = now() + 10;
                        while (!fs::exists(file)) {
                            REQUIRE(now() < end);
                            usleep(10000);
                        }
                    };
                    auto key = digest(args[1].substr(args[1].size() - 16)).substr(0, 16);
                    auto bridge = env("REMOTE") + "/" + key;
                    if (remote) {
                        send_data(std::stoi(env("N2T_DESKTOP_CLOSE_FD")), "R");
                        wait_file(bridge + ".broken");
                        expect_title("original @ me@dev");
                    }
                    tap(44, N2T_MODIFIER_CTRL);
                    tap(6, N2T_MODIFIER_SHIFT);
                    if (remote) {
                        wait_file(bridge + ".reconnected");
                        REQUIRE(fs::exists(bridge + ".retry") && fs::exists(bridge + ".acked"));
                        pid_t pid;
                        REQUIRE(std::ifstream(bridge + ".lost") >> pid && pid > 1);
                        REQUIRE(kill(pid, 0) < 0 && errno == ESRCH);
                    }
                    wait_file(path + ".closed");
                }
                close_window();
                if (second)
                    std::ofstream(path + ".closed") << args[1];
                return 0;
            }
            auto group = env("TEST_GROUP");
            if (!group.empty()) {
                auto first = app_stream;
                tap(44, N2T_MODIFIER_CTRL);
                if (group == "detach")
                    tap(6); // New terminal tab
                else
                    tap(30); // Restored Board is the first tab.
                while (app_stream == first)
                    wait_scene(false);
                if (group == "redetach" || group == "close-last") {
                    // Both windows restored the same pair. Finish the inner window first.
                    auto saved = group_checkpoint();
                    Process other({env("TEST_BINARY"), "attach", env("TEST_TARGET")});
                    other.vars["TEST_GROUP"] = group == "redetach" ? "restore" : "detach-again";
                    REQUIRE(wait_child(other.spawn()) == 0);
                    REQUIRE(group_checkpoint() != saved);
                }
                if (has({"detach", "redetach", "detach-again"}, group)) {
                    tap(44, N2T_MODIFIER_CTRL);
                    tap(7); // Detach both tabs and wait for window teardown.
                    auto end = now() + 5;
                    while (fs::exists(args[1].substr(7))) {
                        REQUIRE(now() < end);
                        usleep(10000);
                    }
                    return 0;
                }
            } else if (!remote && env("TEST_PICKER") != "1")
                desktop_counts(env("TEST_SECOND") == "1" ? 2 : 1,
                               spectator && env("TEST_SECOND") != "1" ? 0 : 1);
            if (!reconnected && group.empty())
                continue;
            if (env("TEST_CRASH") == "1")
                raise(SIGKILL);
            if (group.empty() && !remote && !spectator && env("TEST_PICKER") != "1") {
                wait_scene(false, true); // Initial Board frame
                for (int close : {41, 20}) {
                    tap(44, N2T_MODIFIER_CTRL);
                    tap(56, N2T_MODIFIER_SHIFT, '?');
                    wait_scene(false, false, "All apps and sessions");
                    tap(13, 0, 'j');
                    tap(78); // Page down to the focused app's bindings.
                    wait_scene(false, false, "Clear board");
                    tap(close, 0, close == 20 ? 'q' : 0);
                    do {
                        wait_scene(false);
                    } while (scene.layers.len != 80);
                    tap(6); // Each board.clear press must publish a fresh frame.
                    wait_scene(false, true);
                }
                // Dismissing the private stop prompt must restore shortcuts in the same app.
                auto epoch = scene.input_epoch;
                tap(44, N2T_MODIFIER_CTRL);
                tap(27); // x
                while (scene.input_epoch == epoch)
                    wait_scene(false);
                epoch = scene.input_epoch;
                tap(41); // Escape
                while (scene.input_epoch == epoch)
                    wait_scene(false);
                // Exercise the real commands -> tabs path, including persistence changes.
                for (bool pinned : {true, false}) {
                    tap(44, N2T_MODIFIER_CTRL);
                    tap(19); // p
                    auto deadline = now() + 4;
                    while (desktop_counts(1, 1) != pinned) {
                        REQUIRE(now() < deadline);
                        usleep(10000);
                    }
                }
                tap(44, N2T_MODIFIER_CTRL);
                tap(26); // Running sessions
                wait_scene(true);
                tap(41); // Escape restores the current tab.
                wait_scene(false);
                Process second({env("TEST_BINARY"), "attach", env("TEST_TARGET"), "--read-only"});
                second.vars = {{"TEST_SECOND", "1"}, {"TEST_SPECTATOR", "1"}};
                REQUIRE(wait_child(second.spawn()) == 0);
                desktop_counts(1, 1);
                tap(44, N2T_MODIFIER_CTRL);
                tap(22); // Close normally from Overview.
                wait_scene(true);
            }
            close_window();
            return 0;
        }
    }
    auto host = env("N2T_HOST");
    REQUIRE(host == "me@dev" && args.size() >= 2 && args[0] == "--connect" &&
            args[1].rfind("ssh://" + host + "/n2t _view ", 0) == 0);
    if (args.size() == 2) {
        if (!env("TEST_TTY").empty()) {
            REQUIRE(env("N2T_SSH_CONTROL_HOST") == host && fs::is_socket(env("N2T_SSH_CONTROL_PATH")));
            REQUIRE(getenv("N2T_SSH_CONTROL_POLICY"));
            std::ofstream(env("HOME") + "/steps", std::ios::app) << 'V';
        }
        REQUIRE(!env("N2T_TAB_FD").empty());
        return 0;
    }
    REQUIRE(args.size() >= 4 && args[2] == "--session");
    bool ro = has(args, "--read-only");
    std::unique_ptr<n2t_client, decltype(&n2t_client_destroy)> client(
        n2t_client_connect_uri(args[1].c_str(), nullptr), n2t_client_destroy);
    auto c = client.get();
    REQUIRE(c);
    REQUIRE(!n2t_client_handshake(c, N2T_CLIENT_ROLE_VIEWER, N2T_CAP_DRAW_LIST, "remote-test"));
    REQUIRE(!n2t_client_session_list(c));
    n2t_header h{};
    const uint8_t *data;
    size_t len;
    int fd;
    auto receive = [&] {
        REQUIRE(n2t_client_step(c, 4000) == 1);
        REQUIRE(n2t_client_poll_frame(c, &h, &data, &len, &fd) == 1);
        if (fd >= 0)
            close(fd);
        REQUIRE(h.opcode != N2T_OP_ERROR);
    };
    receive();
    REQUIRE(h.opcode == N2T_OP_SESSION_LIST_REPLY);
    n2t_session_list_reply reply{};
    n2t_session_info info{};
    REQUIRE(n2t_decode_session_list_reply(&reply, data, len) == int(len));
    REQUIRE(n2t_decode_session_info(&info, reply.sessions.data, reply.sessions.len) > 0);
    REQUIRE(string(info.name.data, info.name.len) == args[3]);
    REQUIRE(env("N2T_VIEW_SESSION_ID") == to_string(info.session_id));
    REQUIRE(!n2t_client_session_attach(c, info.session_id, ro));
    do {
        receive();
    } while (h.opcode != N2T_OP_FRAME_COMMIT);
    client.reset();
    std::cout << env("N2T_PREFIX") << " " << env("N2T_TARGET") << " " << (ro ? "True" : "False")
              << "\n";
    std::ofstream(env("N2T_CLOSE_FILE")) << "close";
    return 0;
}
void ssh_prompts(const fs::path &root)
{
    struct Child {
        pid_t pid;
        bool group = false;
        void kill_group()
        {
            // The unreaped PTY leader keeps its process group ID from being reused.
            if (group)
                kill(-pid, SIGKILL);
        }
        int wait()
        {
            REQUIRE(pid > 0);
            kill_group();
            return wait_child(std::exchange(pid, 0));
        }
        ~Child()
        {
            if (!pid)
                return;
            kill(pid, SIGKILL);
            kill_group();
            while (waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {}
        }
    };
    auto bin = root / "bin";
    auto socket = root / "tty.sock";
    fs::create_symlink(binary.parent_path() / "n2t-term", bin / "n2t-term");
    auto run = [&](string scenario, string steps, bool success, Args command = {"--host", "me@dev", "ls"}) {
        auto label = scenario + (fs::exists(root / "n2t/ssh_config") ? " pinned" : " unpinned") +
                     (command.front() == "--connect" ? " term" : " rpc");
        REQUIRE(std::ofstream(root / "steps"));
        if (scenario == "json")
            command.push_back("--json");
        command.insert(command.begin(), bin / "n2t");
        Fd master(check(posix_openpt(O_RDWR | O_NOCTTY | O_CLOEXEC)));
        check(grantpt(master));
        check(unlockpt(master));
        check(n2t_configure_fd(master, true));
        Fd tty(check(open(ptsname(master), O_RDWR | O_NOCTTY | O_CLOEXEC)));
        termios original{};
        check(tcgetattr(tty, &original), "read fixture terminal mode");
        original.c_lflag |= ECHO;
        check(tcsetattr(tty, TCSANOW, &original), "enable fixture terminal echo");
        pid_t pid = check(fork());
        if (!pid) {
            if (setsid() < 0 || ioctl(tty, TIOCSCTTY, 0) < 0)
                _exit(125);
            // macOS can revoke the slave when its session leader exits.
            master = Fd();
            // Ignore Ctrl-C before the CLI can display its first prompt.
            auto previous_sigint = signal(SIGINT, SIG_IGN);
            if (previous_sigint == SIG_ERR)
                _exit(125);
            pid_t cli = fork();
            if (cli < 0)
                _exit(125);
            if (cli) {
                try {
                    int status = wait_child(cli);
                    termios restored{};
                    check(tcgetattr(tty, &restored), "read restored mode");
                    if (!(restored.c_lflag & ECHO))
                        throw runtime_error("echo not restored (before " + to_string(original.c_lflag) +
                                            ", after " + to_string(restored.c_lflag) + ")");
                    _exit(status);
                } catch (const exception &e) {
                    std::cerr << "SSH PTY scenario " << label << ": " << e.what() << "\n";
                    _exit(125);
                }
            }
            if (signal(SIGINT, previous_sigint) == SIG_ERR)
                _exit(125);
            if (dup2(tty, 0) || dup2(tty, 1) != 1 || dup2(tty, 2) != 2 || chdir(root.c_str()))
                _exit(125);
            if (scenario == "redirected" && !freopen("/dev/null", "r", stdin))
                _exit(125);
            set("PATH", bin.string() + ":/usr/bin:/bin");
            set("REMOTE", root / "remote");
            set("TEST_TTY", scenario);
            set("TEST_TTY_SOCKET", socket);
            set("TMPDIR", scenario == "missing-tmp" ? root / "missing" : root);
            set("N2T_SSH_BATCH", scenario == "batch" ? "1" : "0");
            set("N2T_SSH_AUTO", scenario == "disabled" ? "0" : "1");
            set("SSH_ASKPASS_REQUIRE", "force");
            if (scenario == "inherited")
                set("N2T_SSH_CONTROL_PATH", "existing");
            vector<char *> argv;
            for (auto &arg : command)
                argv.push_back(arg.data());
            argv.push_back(nullptr);
            execv(argv[0], argv.data());
            _exit(126);
        }
        Child child{pid, true};
        string output;
        auto read_output = [&] {
            char buf[4096];
            ssize_t n;
            do {
                n = read(master, buf, sizeof buf);
            } while (n < 0 && errno == EINTR);
            if (!n || (n < 0 && (errno == EIO || errno == EAGAIN)))
                return false;
            output.append(buf, check(n, "read fixture terminal"));
            REQUIRE(output.size() <= 64 * 1024);
            if (output.find("fixture-response") != string::npos ||
                (scenario == "retry" && output.find("wrong") != string::npos))
                throw runtime_error("SSH PTY scenario echoed a response: " + label);
            return true;
        };
        int prompts = 0;
        double end = now() + 15;
        while (!exited(pid) && now() < end) {
            if (!readable(master, 50) || !read_output())
                continue;
            string answer;
            if (output.find("Trust fixture? ") != string::npos)
                answer = "yes\n";
            if (output.find("Password: ") != string::npos || output.find("Passphrase: ") != string::npos) {
                ++prompts;
                answer = scenario == "cancel" ? "\003" :
                         scenario == "retry" && prompts == 1 ? "wrong\n" : "fixture-response\n";
            }
            if (!answer.empty()) {
                REQUIRE(write(master, answer.data(), answer.size()) == ssize_t(answer.size()));
                output.clear();
            }
        }
        if (!exited(pid))
            throw runtime_error("SSH PTY scenario timed out: " + label);
        int status = child.wait();
        // The last diagnostic can arrive with the leader's exit. The parent still holds the slave.
        while (read_output()) {}
        auto actual = config_text(root / "steps");
        if (status != (success ? 0 : 1) || actual != steps) {
            for (auto pos = output.find(root); pos != string::npos; pos = output.find(root))
                output.replace(pos, root.string().size(), "<fixture>");
            throw runtime_error("SSH PTY scenario failed: " + label + " status " + to_string(status) +
                                " steps " + safe(actual, 32) + " expected " + steps +
                                " output " + safe(output, 2048));
        }
        REQUIRE(prompts == (scenario == "retry" ? 2 : int(steps.find('I') != string::npos)));
        if (scenario == "offline")
            REQUIRE(output.find("Connection refused") != string::npos);
        for (auto &entry : fs::directory_iterator(root))
            REQUIRE(entry.path().filename().string().rfind("n2t-connect-", 0) != 0);
    };
    run("key", "B", true);
    for (auto name : {"json", "batch", "disabled", "redirected", "inherited", "changed", "offline",
                      "remote-exit"})
        run(name, "B", false);
    run("config-batch", "BG", false);
    run("retry", "BGIR", true);
    run("unknown", "BGIR", true);
    run("cancel", "BGI", false);
    run("encrypted", "BGIRVR", true, {"--host", "me@dev", "picker", "--running"});
    // The real terminal bridge must work independently of the picker's managed destination.
    Child server{Process({binary, "server", "run", "--socket", socket}).spawn()};
    {
        Peer probe;
        auto end = now() + 5;
        do {
            probe.client.reset(n2t_client_connect_unix(socket.c_str()));
            if (probe.get())
                break;
            if (errno != ENOENT && errno != ECONNREFUSED)
                check(-1, "connect to PTY fixture server");
            REQUIRE(!exited(server.pid) && now() < end);
            usleep(10000);
        } while (true);
        REQUIRE(!n2t_client_handshake(probe.get(), N2T_CLIENT_ROLE_ADMIN, N2T_CAP_DRAW_LIST, "tty-test"));
    }
    Args term{"--connect", "me@dev", "term", "--session", "tty-test", "--", "/bin/true"};
    run("key", "T", true, term);
    run("missing-tmp", "T", true, term);
    for (auto name : {"remote-exit", "started", "other-status", "changed", "revoked", "offline"})
        run(name, "T", false, term);
    run("password", "TGIT", true, term);
    run("cancel", "TGI", false, term);
    fs::create_directories(root / "n2t");
    std::ofstream(root / "n2t/ssh_config") << "Host dev\n  StrictHostKeyChecking yes\n";
    std::ofstream(root / "n2t/known_hosts") << "fixture pin\n";
    check(chmod((root / "n2t").c_str(), 0700));
    check(chmod((root / "n2t/ssh_config").c_str(), 0600));
    check(chmod((root / "n2t/known_hosts").c_str(), 0600));
    run("pinned", "B", false);
    run("pinned", "T", false, term);
    run("key", "T", true, term);
    run("encrypted", "TIT", true, term);
    check(kill(server.pid, SIGTERM));
    for (auto end = now() + 3; !exited(server.pid);) {
        REQUIRE(now() < end);
        usleep(10000);
    }
    REQUIRE(server.wait() == 0 && !fs::exists(socket));
    run("encrypted", "BIR", true);
    run("repaired", "BI", false);
    fs::remove(root / "n2t/ssh_config");
    fs::remove(root / "n2t/known_hosts");
}

void remote(bool config)
{
    Sandbox box(config ? "remote(true)" : "remote(false)");
    // Exercise deferred per-viewer releases on the legacy SSH path.
    set("N2T_DESKTOP", "0");
    auto bin = box.root / "bin", remote = box.root / "remote";
    fs::create_directory(bin);
    fs::create_directories(remote / "n2t");
    std::ofstream(remote / "n2t/cli.lua") << "return {viewer='remote-only'}";
    fs::copy_file(binary, bin / "n2t");
    fs::copy_file(binary.parent_path() / "n2t_config.lua", bin / "n2t_config.lua");
    std::istringstream paths(env("PATH"));
    for (string dir; std::getline(paths, dir, ':');) {
        auto lua = fs::path(dir) / "lua";
        std::error_code ec;
        if (fs::is_regular_file(lua, ec) && !access(lua.c_str(), X_OK)) {
            fs::create_symlink(fs::absolute(lua), bin / "lua");
            break;
        }
    }
    fs::create_symlink(binary.parent_path() / "n2t-board", bin / "n2t-board");
    fs::create_symlink(self, bin / "ssh");
    auto runtime = box.root;
    auto run = [&](Args args) {
        args.insert(args.begin(), bin / "n2t");
        Process p(args);
        p.cwd = box.root;
        p.vars = {{"REMOTE", remote},
                  {"PATH", bin.string() + ":/usr/bin:/bin"},
                  {"XDG_RUNTIME_DIR", runtime}};
        return trim(p.capture("", 15));
    };
    auto info = parse(run({"--host", "me@dev", "version", "--json", "--all"}));
    REQUIRE(info["cli"] == N2T_CLI_VERSION && info["gui"].isNull());
    REQUIRE(info["plugins"].isMember("board") && !info["plugins"].isMember("sdl"));
    auto caps = parse(run({"capabilities", "check", "me@dev", "--json"}));
    REQUIRE(caps["host"] == "me@dev" && caps["available"]["DRAW_ZSTD"] == true);
    for (auto key : {"SHM", "SHM_REPLAY", "GPU_LINK", "GPU_REPAIR"}) {
        REQUIRE(caps["local"]["wire"][key] == true && caps["remote"]["wire"][key] == true);
        REQUIRE(caps["available"][key] == false);
    }
    REQUIRE(run({"capabilities", "check", "me@dev"}).find("SSH") != string::npos);
    auto list = [&] { return parse(run({"list", "--host", "me@dev", "--json"}))["sessions"]; };
    auto launches = [&] {
        std::ifstream in(remote / "requests");
        J launches = arr();
        for (string line; std::getline(in, line);) {
            auto r = parse(line);
            if (r["op"] == "launch")
                launches.append(r);
        }
        return launches;
    };
    auto stop = [&] { run({"--host", "me@dev", "shutdown"}); };
    try {
        if (config) {
            fs::create_directory(box.root / "n2t");
            std::ofstream(box.root / "n2t/cli.lua")
                << R"(return {prefix="C-b", timeout=7, remote_persistent=false, term={cell_h=23}})";
            auto plugins = fs::path(env("REMOTE_PLUGINS"));
            auto external = plugins / "n2t-music-box";
            auto d = application(installed(), "board")["descriptor"];
            d["id"] = "music-box";
            d["arguments"] = arr({obj(
                {{"name", "track"}, {"type", "file"}, {"required", true}, {"positional", true}})});
            std::ofstream(external)
                << "#!/bin/sh\nif test \"$1\" = --n2t-describe; then echo '" << dump(d)
                << "'; exit; fi\ntest \"$#\" = 5 && test \"$5\" = 'Música/Track 1.ogg' || exit 1\n"
                   "exec n2t-board \"$1\" \"$2\" \"$3\" \"$4\"\n";
            check(chmod(external.c_str(), 0755));
            REQUIRE(run({"music-box", "--help", "--host=me@dev"}).find("TRACK") != string::npos);
            {
                Errors errors;
                fails([&] { run({"--host", "me@dev", "music-box"}); });
                REQUIRE(errors.text().find("missing required track") != string::npos);
            }
            {
                std::ofstream(remote / "outside-path") << "1";
                Errors errors;
                REQUIRE(list().empty());
                REQUIRE(errors.text().empty());
                fs::remove(remote / "outside-path");
            }
            run({"--host", "me@dev", "music-box", "Música/Track 1.ogg", "--name", "work",
                 "--detach"});
            fs::remove(external);
            REQUIRE(run({"--host", "me@dev", "--help"}).find("music-box") == string::npos);
            REQUIRE(list()[0]["program"] == "music-box");
            run({"--host", "me@dev", "stop", "work"});
            REQUIRE(run({"--host", "me@dev", "board"}) == "C-b board-1 False");
            REQUIRE(list().empty());
            run({"board", "--host", "me@dev", "--detach", "--timeout", "0"});
            auto rows = list();
            REQUIRE(rows.size() == 1 && rows[0]["persistent"].asBool());
            auto choices = run({"_picker_list", "me@dev"});
            auto key = "me@dev " + rows[0]["id"].asString() + " " + str(rows[0]["launch_id"]);
            REQUIRE(choices.find(key + '\0' + "[me@dev] " + str(rows[0]["name"])) == 0);
            {
                std::ofstream(remote / "mixed-list") << "1";
                Errors errors;
                auto mixed = run({"_picker_list", "me@dev"});
                REQUIRE(mixed.find("me@dev 2 0123456789ab4def8123456789abcdef") == 0);
                REQUIRE(mixed.find("[me@dev] work") != string::npos);
                REQUIRE(std::count(mixed.begin(), mixed.end(), '\0') == 7);
                REQUIRE(errors.text() == "\\x1b\\x0d" + string(64 * 1024 - 8, 'x'));
            }
            {
                std::ofstream(remote / "large-list") << "1";
                REQUIRE(run({"_picker_list", "me@dev"}).empty());
                std::ofstream(remote / "overflow") << "1";
                Errors errors;
                fails([&] { run({"_picker_list", "me@dev"}); });
                REQUIRE(errors.text().find("output too large") != string::npos);
                fs::remove(remote / "large-list");
                fs::remove(remote / "overflow");
            }
            auto data = launches();
            REQUIRE(data.size() == 3 && data[0]["program"] == "music-box");
            REQUIRE(data[1]["timeout"] == 7 && data[2]["timeout"] == 0);
            for (auto &r : data)
                REQUIRE(r["grid"] == arr({10, 23}));
            Errors errors;
            fails([&] { run({"term", "--host", "me@dev", "--detach"}); });
            REQUIRE(errors.text().find("term exited during startup") != string::npos);
            REQUIRE(fs::exists(remote / "failed-exec") && list() == rows);
            fails([&] { run({"term", "--host", "me@dev", "--detach", "--shell", "race"}); });
            REQUIRE(fs::exists(remote / "committed"));
            REQUIRE(list() == rows);
            {
                std::ofstream(remote / "text-list") << "1";
                REQUIRE(run({"list", "--host", "me@dev"}).find(
                            "\n7\t猫\\x0a\\x1b\traw\\x09room\tpersistent\t0") != string::npos);
                std::ofstream(remote / "text-list") << "1";
                REQUIRE(list()[0]["name"] == "猫\n\033");
                std::ofstream(remote / "text-launch") << "1";
                REQUIRE(run({"board", "--host", "me@dev", "--detach"}) == "7 猫\\x0a\\x1b");
                Errors errors;
                std::ofstream(remote / "invalid-count") << "1";
                fails([&] { run({"list", "--host", "me@dev"}); });
                REQUIRE(errors.text().find("invalid session viewers") != string::npos);
                std::ofstream(remote / "text-error") << "1";
                fails([&] { run({"list", "--host", "me@dev"}); });
                REQUIRE(errors.text().find("猫\\x0d\\x0a\\x1b") != string::npos);
                std::ofstream(remote / "private-error") << "1";
                fails([&] { run({"board", "--host", "me@dev", "--detach"}); });
                REQUIRE(errors.text().find("remote application launch failed") != string::npos);
                REQUIRE(errors.text().find("private") == string::npos);
            }
        } else {
            ssh_prompts(box.root);
            stop();
            auto check_ops = [&](Args args, Args expected) {
                auto path = remote / "requests";
                auto offset = fs::file_size(path);
                auto output = run(args);
                std::ifstream input(path);
                input.seekg(offset);
                Args ops;
                for (string line; std::getline(input, line);) {
                    auto q = parse(line);
                    ops.push_back(q["close"] == true ? "close" : str(q["op"]));
                }
                REQUIRE(ops == expected);
                return output;
            };
            REQUIRE(check_ops({"--host", "me@dev", "board"},
                              {"catalog", "launch", "close", "release"}) == "C-Space board-1 False");
            auto rows = list();
            REQUIRE(rows.size() == 1 && rows[0]["persistent"].asBool() && rows[0]["viewers"] == 0);
            check_ops({"--host", "me@dev", "picker", "--running"}, {"start", "close"});
            {
                Errors errors;
                std::ofstream(remote / "fail-window");
                check_ops({"--host", "me@dev", "picker", "--overview"}, {"start", "close"});
                REQUIRE(!errors.text().empty());
            }
            check_ops({"--host", "me@dev"}, {"close", "start", "catalog", "close"});
            auto dir = directory("manager");
            auto prefix = dir + "/lost-" + digest("me@dev") + "-";
            for (char c : {'a', 'b'}) {
                string token(48, c);
                publish(prefix + digest(token) + ".json", token);
            }
            // Corrupt the first record regardless of directory iteration order.
            auto records = fs::directory_iterator(dir);
            auto first = records->path();
            auto second = (++records)->path();
            std::ofstream(first) << "{";
            string legacy_token(48, 'c');
            auto legacy = prefix + digest(legacy_token) + ".json";
            publish(legacy, obj({{"token", legacy_token}, {"reason", "detach"}}));
            string invalid_token(48, 'd');
            auto invalid = prefix + digest(invalid_token) + ".json";
            publish(invalid, obj({{"token", invalid_token},
                                  {"reason", "close"},
                                  {"queued_history", obj({{"context", "me@dev"}, {"prefix", "M-a"},
                                                          {"read_only", "true"}})}}));
            {
                Errors errors;
                REQUIRE(list() == rows);
                REQUIRE(errors.text().find("lost viewer cleanup failed") != string::npos);
            }
            REQUIRE(fs::exists(first) && !fs::exists(second) && !fs::exists(legacy));
            REQUIRE(fs::exists(invalid));
            fs::remove(first);
            fs::remove(invalid);
            REQUIRE(fs::is_socket(remote / "n2t.sock") && !fs::exists(box.root / "n2t.sock"));
            run({"--host", "me@dev", "pin", rows[0]["id"].asString(), "--name", "stats"});
            REQUIRE(run({"attach", "stats", "--host", "me@dev", "--read-only", "--prefix",
                         "M-a"}) == "M-a stats True");
            run({"--host", "me@dev", "stop", "stats"});
            REQUIRE(list().empty());
            auto data = launches();
            REQUIRE(data.size() == 1 && data[0]["args"] == arr() &&
                    data[0]["timeout"] == 30 && !data[0].isMember("cwd"));
            run({"board", "--name", "once", "--host", "me@dev", "--temporary"});
            REQUIRE(list().empty());
            {
                Errors errors;
                fails([&] { run({"--host", "me@dev", "attach", "once"}); });
                REQUIRE(errors.text().find("session not found: once") != string::npos);
            }
            auto offline_close = [&](Args args, string name) {
                std::ofstream(remote / "fail-release");
                Errors errors;
                REQUIRE(run(args) == "M-a " + name + " False");
                REQUIRE(errors.text().find("release failed") != string::npos);
            };
            auto temporary = [](string name) {
                return Args{"board", "--host", "me@dev", "--temporary", "--name", name,
                            "--prefix", "M-a"};
            };
            const Args resume = {"--host", "me@dev", "--continue"};
            set("N2T_SSH_LEASES","1");
            offline_close(temporary("deferred"), "deferred");
            offline_close(resume, "deferred");
            REQUIRE(run(resume) == "M-a deferred False");

            offline_close(temporary("obsolete"), "obsolete");
            runtime = box.root / "other";
            fs::create_directory(runtime);
            REQUIRE(run({"board", "--host", "me@dev", "--temporary", "--name", "newest",
                         "--prefix", "C-b"}) == "C-b newest False");
            runtime = box.root;
            REQUIRE(run(resume) == "C-b newest False");
            unsetenv("N2T_DESKTOP");
            check_ops(temporary("desktop"), {"catalog", "launch", "close"});
            REQUIRE(list().empty());
            set("N2T_DESKTOP", "0");
            REQUIRE(run(resume) == "M-a desktop False");
            unsetenv("N2T_SSH_LEASES");
            REQUIRE(list().empty());
            unsetenv("N2T_DESKTOP");
            set("TEST_REMOTE_CLOSE", "1");
            run({"board", "--host", "me@dev", "--temporary"});
            unsetenv("TEST_REMOTE_CLOSE");
            REQUIRE(fs::exists(remote / "refused") && fs::file_size(remote / "display") == 17);
            auto before = launches().size();
            set("TEST_WINDOW", "1");
            run({"board", "--host", "me@dev", "--temporary", "--name", "original"});
            unsetenv("TEST_WINDOW");
            auto windows = launches();
            REQUIRE(windows.size() == before + 2 && windows[before]["program"] == "board" &&
                    windows[before + 1]["program"] == "term");
            run({"--host", "me@dev", "board", "--detach", "--name", "retry"});
            fs::create_directories(box.root / "n2t");
            std::ofstream(box.root / "n2t/cli.lua") << "return {viewer='tui',picker={hosts={'me@dev'}}}";
            std::ofstream(remote / "fail-attach") << "1";
            std::ofstream(remote / "fail-viewer") << "1";
            set("TEST_PICKER_ATTACH", "1");
            run({"--viewer", "sdl", "board", "--temporary"});
            set("TEST_PICKER_ATTACH", "cancel");
            run({"--viewer", "sdl", "board", "--temporary"});
            unsetenv("TEST_PICKER_ATTACH");
            REQUIRE(!fs::exists(remote / "fail-attach") && !fs::exists(remote / "fail-viewer"));
        }
    } catch (...) {
        stop();
        throw;
    }
    stop();
    unsetenv("N2T_DESKTOP");
}

void startup_tests()
{
    Sandbox box;
    auto launch = [&](string shell) {
        return request("", "launch", obj({{"program", "term"},
                                          {"name", "startup"},
                                          {"args", arr({"--shell", shell})},
                                          {"persistent", false}}));
    };
    auto release = [](J view, string reason) {
        request("", "release", obj({{"token", view["token"]},
                                    {"reason", reason},
                                    {"context", ""},
                                    {"prefix", "C-b"}}));
    };
    try {
        auto helper = box.root / "n2t-connect";
        auto cli = box.root / "n2t-cli";
        fs::copy_file(binary, cli);
        std::ofstream(helper) << "#!/bin/sh\nexit 0\n";
        check(chmod(helper.c_str(), 0755));
        {
            Errors errors;
            REQUIRE(wait_child(Process({cli, "connect"}).spawn()) == 0);
            REQUIRE(errors.text().empty());
            std::ofstream(helper) << "#!/bin/sh\nexit 1\n";
            REQUIRE(wait_child(Process({cli, "connect"}).spawn()) == 1);
            REQUIRE(errors.text().find("connection helper failed") != string::npos);
        }
        auto png = (box.root / "missing.png").string();
        auto pdf = (box.root / "bad.pdf").string();
        auto app = [&](string program, string file) {
            request("", "launch", obj({{"program", program}, {"args", arr({file})},
                                       {"persistent", false}}));
        };
        auto failed_launch = [&](string program, string file, string expected) {
            try {
                app(program, file);
            } catch (const runtime_error &e) {
                REQUIRE(e.what() == expected);
                REQUIRE(request("", "list", obj())["sessions"].empty());
                return;
            }
            throw runtime_error("unexpected launch success: " + program);
        };
        // Distinguish an absent plugin, an exec failure and a running plugin rejecting input.
        auto image = fs::path(env("N2T_PLUGIN_PATH")) / "n2t-image";
        auto saved = image.parent_path() / "saved-image";
        fs::rename(image, saved);
        fails([&] { app("image", png); }, "unavailable plugin image");
        request("", "shutdown", obj());
        std::ofstream(image) << "#!" << (box.root / "missing-interpreter").string() << "\n";
        check(chmod(image.c_str(), 0755));
        failed_launch("image", png, "image failed to start");
        request("", "shutdown", obj());
        fs::rename(saved, image);
        failed_launch("image", png, "image exited during startup");
        failed_launch("pdf", pdf, "pdf exited during startup");
        std::ofstream(pdf) << "invalid";
        failed_launch("pdf", pdf, "pdf exited during startup");
        std::ofstream(box.root / "denied") << "not executable";
        for (string shell :
             Args{box.root / "missing", box.root / "denied", "/bin/false", "/bin/true"}) {
            fails([&] { launch(shell); }, "term exited during startup");
            REQUIRE(request("", "list", obj())["sessions"].empty());
        }
        auto first = launch("/bin/sh");
        auto attach = dump(obj({{"op", "attach"}, {"target", "startup"}}));
        auto delivered = parse(Process({binary, "_rpc"}).capture(attach, 5));
        REQUIRE(delivered["session"]["launch_id"] == first["session"]["launch_id"]);
        auto viewers = [&] { return request("", "list", obj())["sessions"][0]["viewers"]; };
        REQUIRE(viewers().asUInt() == 2);
        {
            Errors errors;
            Fd readonly(check(open("/dev/null", O_RDONLY | O_CLOEXEC)));
            Process broken({binary, "_rpc"});
            broken.dup_fds = {{readonly, STDOUT_FILENO}};
            fails([&] { broken.capture(attach, 5); }, "exited with status 1");
            REQUIRE(errors.text().find("failed to write RPC reply") != string::npos);
        }
        REQUIRE(viewers().asUInt() == 2);
        release(delivered, "lost");
        release(first, "close");
        auto resumed = request("", "continue", obj({{"context", ""}}));
        REQUIRE(resumed["session"]["launch_id"] != first["session"]["launch_id"]);
        release(resumed, "detach");
        auto attached = request("", "attach", obj({{"target", "startup"}}));
        REQUIRE(attached["session"]["launch_id"] == resumed["session"]["launch_id"]);
        release(attached, "close");
    } catch (...) {
        request("", "shutdown", obj());
        throw;
    }
    request("", "shutdown", obj());
}

void desktop_stdio_test()
{
    Sandbox box;
    auto shell = box.root / "raw-shell", receipt = box.root / "input";
    script(shell, "stty raw -echo || exit 1\nexec cat > \"$HOME/input\"");
    fs::create_directories(fs::path(config_path()).parent_path());
    std::ofstream(config_path()) << "return {term={shell=" << std::quoted(shell.string()) << "}}\n";
    string errors;
    fails([&] { Process({binary, "desktop-stdio", "--socket", "other"}).capture("", 5, &errors); });
    REQUIRE(errors.find("usage: n2t desktop-stdio") != string::npos);

    auto receive = [](n2t_client *c, uint16_t op, n2t_desktop_scene *latest = nullptr,
                      uint32_t stream = 0) {
        for (auto end = now() + 5;;) {
            REQUIRE(now() < end && n2t_client_step(c, 4000) == 1);
            n2t_header h{};
            const uint8_t *data;
            size_t len;
            int fd;
            REQUIRE(n2t_client_poll_frame(c, &h, &data, &len, &fd) == 1 && fd < 0);
            REQUIRE(h.opcode != N2T_OP_ERROR);
            if (latest && h.opcode == N2T_OP_DESKTOP_SCENE)
                REQUIRE(n2t_decode_desktop_scene(latest, data, len) == int(len));
            if (h.opcode == N2T_OP_FRAME_COMMIT) {
                n2t_frame_commit frame{};
                REQUIRE(n2t_decode_frame_commit(&frame, data, len) == int(len));
                REQUIRE(!n2t_client_frame_ack(c, h.target_id, frame.sequence, 4));
            }
            if (h.opcode == op && (!stream || h.target_id == stream))
                return n2t_bytes{data, uint32_t(len)};
            REQUIRE(h.opcode != N2T_OP_DESKTOP_WINDOW);
        }
    };
    auto resize = [&](n2t_client *c, n2t_desktop_output_size size, unsigned layers = 1) {
        REQUIRE(!n2t_client_desktop_output_size(c, &size) && !n2t_client_flush(c, 4000));
        for (;;) {
            auto b = receive(c, N2T_OP_DESKTOP_SCENE);
            n2t_desktop_scene scene{};
            REQUIRE(n2t_decode_desktop_scene(&scene, b.data, b.len) == int(b.len));
            if (scene.width != size.width || scene.height != size.height ||
                scene.layers.len < layers * 40u)
                continue;
            // The output resizes before Tabs replaces the previous layout.
            if (layers == 2) {
                n2t_desktop_layer strip{};
                REQUIRE(n2t_decode_desktop_layer(&strip, scene.layers.data + 40, 40) == 40);
                if (strip.content_w != size.width)
                    continue;
                // Drain any newer revisions queued before the focus barrier.
                REQUIRE(!n2t_client_ping(c, scene.revision) && !n2t_client_flush(c, 4000));
                receive(c, N2T_OP_PONG, &scene);
            }
            return scene;
        }
    };
    auto open = [](Peer &peer, Args args, bool ro = false, uint64_t cap = N2T_CAP_DESKTOP_ACTIONS) {
        int pair[2];
        check(n2t_socketpair(SOCK_STREAM, pair, false));
        auto pid = Process(args).spawn(Fd(pair[1]));
        peer.client.reset(n2t_client_from_transport(n2t_transport_stdio_open(pair[0], pair[0])));
        desktop_hello(peer.get(), ro ? N2T_CLIENT_ROLE_SPECTATOR : N2T_CLIENT_ROLE_VIEWER, cap);
        REQUIRE(n2t_client_get_info(peer.get())->caps & cap);
        uint8_t focused = 1;
        n2t_desktop_input focus{1, 1, N2T_OP_FOCUS_EVENT, {&focused, 1}};
        REQUIRE(!n2t_client_desktop_input(peer.get(), &focus));
        return pid;
    };
    auto finish = [](Peer &peer, pid_t pid, bool closed = false) {
        if (!closed)
            check(shutdown(n2t_client_fd(peer.get()), SHUT_WR));
        for (auto end = now() + 5; !exited(pid) && now() < end;)
            usleep(10000);
        REQUIRE(exited(pid) && wait_child(pid) == 0);
    };
    auto action = [](Peer &peer, n2t_desktop_scene scene, string id) {
        n2t_desktop_action msg{scene.revision, scene.input_epoch, wire_text(id)};
        REQUIRE(!n2t_client_desktop_action(peer.get(), &msg) && !n2t_client_flush(peer.get(), 4000));
    };
    auto event = [&](Peer &peer) {
        auto b = receive(peer.get(), N2T_OP_DESKTOP_WINDOW);
        n2t_desktop_window msg{};
        REQUIRE(n2t_decode_desktop_window(&msg, b.data, b.len) == int(b.len) && msg.sequence);
        return msg;
    };
    auto ack = [](Peer &peer, uint32_t sequence, bool attached) {
        n2t_desktop_window_ack msg{sequence, attached};
        REQUIRE(!n2t_client_desktop_window_ack(peer.get(), &msg) && !n2t_client_flush(peer.get(), 4000));
    };
    auto sockets = [] {
        std::set<fs::path> paths;
        for (auto &entry : fs::directory_iterator(directory("manager")))
            if (entry.is_directory() && fs::is_socket(entry.path() / "n2t.sock"))
                paths.insert(entry.path());
        return paths;
    };
    auto window = request("", "start", obj({{"_picker", "running"}, {"desktop", true}}));
    auto key = str(window["window"]);
    Peer laptop, phone;
    auto path = directory("manager") + "/" + key + "/n2t.sock";
    laptop.client.reset(n2t_client_connect_unix(path.c_str()));
    desktop_hello(laptop.get(), N2T_CLIENT_ROLE_VIEWER, N2T_CAP_DESKTOP_ACTIONS);
    REQUIRE(!(n2t_client_get_info(laptop.get())->caps & N2T_CAP_DESKTOP_ACTIONS));
    resize(laptop.get(), {1280, 900, 1});
    auto original = sockets();

    // Keep the picker from placing its own layer until New tab replaces it.
    auto picker = fs::path(env("N2T_PLUGIN_PATH")) / "n2t-default-picker";
    auto saved = picker.parent_path() / "saved-picker";
    fs::rename(picker, saved);
    script(picker, ": > \"$HOME/picker-ready\"\nread command");
    auto pid = open(phone, {binary, "desktop-stdio"});
    for (auto end = now() + 5; !fs::exists(box.root / "picker-ready");) {
        REQUIRE(now() < end);
        usleep(10000);
    }
    fs::rename(saved, picker);
    REQUIRE(sockets().size() > original.size());
    REQUIRE(request("", "list", obj())["sessions"].empty());
    auto scene = resize(phone.get(), {480, 800, 1}, 0);
    REQUIRE(!scene.layers.len);
    action(phone, scene, "desktop.tab.new");
    for (auto end = now() + 5;;) {
        auto rows = request("", "list", obj())["sessions"];
        if (!rows.empty()) {
            REQUIRE(rows.size() == 1 && rows[0]["program"] == "term" && rows[0]["viewers"] == 1);
            break;
        }
        REQUIRE(now() < end);
        usleep(10000);
    }
    scene = resize(phone.get(), {481, 800, 1}, 2);
    for (auto end = now() + 5; !fs::exists(receipt);) {
        REQUIRE(now() < end);
        usleep(10000);
    }
    const string first = "first 猫\t\r", second = "\nsecond é!";
    for (const auto &part : {first, second}) {
        uint8_t body[64];
        n2t_text_input text{wire_text(part)};
        int n = n2t_encode_text_input(body, sizeof body, &text);
        REQUIRE(n > 0);
        n2t_desktop_input input{scene.revision, scene.input_epoch, N2T_OP_TEXT_INPUT, {body, uint32_t(n)}};
        REQUIRE(!n2t_client_desktop_input(phone.get(), &input));
    }
    REQUIRE(!n2t_client_flush(phone.get(), 4000));
    for (auto end = now() + 5; fs::file_size(receipt) < first.size() + second.size();) {
        REQUIRE(now() < end);
        usleep(10000);
    }
    REQUIRE(config_text(receipt) == first + second);

    action(phone, scene, "desktop.window.new");
    auto fresh = event(phone);
    REQUIRE(!fresh.session_id && !fresh.launch_id.len && !fresh.read_only);
    Peer source, target, spectator;
    auto source_pid = open(source, {binary, "desktop-stdio", "--new"});
    auto app = resize(source.get(), {480, 800, 1}, 2);
    ack(phone, fresh.sequence, true);
    REQUIRE(request("", "list", obj())["sessions"].size() == 2);

    auto old = app;
    old.revision--;
    action(source, old, "desktop.window.new");
    action(source, app, "desktop.tab.popout");
    auto move = event(source);
    auto id = to_string(move.session_id), launch = unpack(move.launch_id);
    REQUIRE(move.session_id && hex_id(launch, 32) && !move.read_only);
    ack(source, move.sequence + 1, true);
    ack(source, move.sequence, true); // No destination has acquired this launch.
    action(source, app, "desktop.tab.popout");
    auto rejected = event(source);
    REQUIRE(rejected.sequence != move.sequence && rejected.session_id == move.session_id);
    ack(source, rejected.sequence, false);
    action(source, app, "desktop.tab.popout");
    auto retry = event(source);
    REQUIRE(retry.sequence != rejected.sequence && retry.session_id == move.session_id &&
            unpack(retry.launch_id) == launch);
    ack(source, move.sequence, true);
    auto stale = launch;
    stale.front() = stale.front() == '0' ? '1' : '0';
    fails([&] { Process({binary, "desktop-stdio", "--attach", id, stale}).capture("", 5, &errors); });
    REQUIRE(errors.find("session was replaced") != string::npos);
    auto target_pid = open(target, {binary, "desktop-stdio", "--attach", id, launch});
    resize(target.get(), {480, 800, 1}, 2);
    auto rows = request("", "list", obj())["sessions"];
    REQUIRE(resolve_session(rows, id)["viewers"] == 2);
    ack(source, retry.sequence, true);
    finish(source, source_pid, true);
    rows = request("", "list", obj())["sessions"];
    REQUIRE(resolve_session(rows, id)["viewers"] == 1);

    auto spectator_pid = open(spectator, {binary, "desktop-stdio", "--attach", id, launch, "--read-only"}, true);
    auto ro = resize(spectator.get(), {480, 800, 1}, 2);
    action(spectator, ro, "desktop.window.new");
    action(spectator, ro, "desktop.tab.new");
    action(spectator, ro, "desktop.tab.popout");
    auto copy = event(spectator);
    REQUIRE(copy.session_id == move.session_id && unpack(copy.launch_id) == launch && copy.read_only);
    ack(spectator, copy.sequence, false);
    REQUIRE(request("", "list", obj())["sessions"].size() == 2);
    finish(spectator, spectator_pid);
    finish(target, target_pid);
    resize(laptop.get(), {1200, 900, 1});
    finish(phone, pid);

    Peer mobile;
    auto mobile_pid = open(mobile, {binary, "desktop-stdio", "--headless"}, false, N2T_CAP_MOBILE_WORKSPACE);
    auto command = [&](n2t_mobile_command msg) {
        REQUIRE(!n2t_client_mobile_command(mobile.get(), &msg) && !n2t_client_flush(mobile.get(), 4000));
        auto b = receive(mobile.get(), N2T_OP_MOBILE_RESULT);
        n2t_mobile_result result{};
        REQUIRE(n2t_decode_mobile_result(&result, b.data, b.len) == int(b.len));
        REQUIRE(result.request_id == msg.request_id && !result.code);
        return result;
    };
    auto empty = resize(mobile.get(), {480, 800, 1}, 0);
    REQUIRE(!empty.layers.len && !empty.nodes.len);
    auto created = command({1, N2T_MOBILE_ACTION_NEW_TERMINAL, 0, {}, {}, 0});
    auto terminal = unpack(created.launch_id);
    REQUIRE(created.session_id && hex_id(terminal, 32));
    auto b = receive(mobile.get(), N2T_OP_DESKTOP_SCENE);
    n2t_desktop_scene app_only{};
    REQUIRE(n2t_decode_desktop_scene(&app_only, b.data, b.len) == int(b.len));
    n2t_desktop_layer layer{};
    REQUIRE(app_only.layers.len == 40 && n2t_decode_desktop_layer(&layer, app_only.layers.data, 40) == 40);
    REQUIRE(layer.root_stream_id && layer.visible_w == 480 && layer.visible_h == 800);
    receive(mobile.get(), N2T_OP_FRAME_COMMIT, nullptr, layer.root_stream_id);
    command({2, N2T_MOBILE_ACTION_STOP, created.session_id, wire_text(terminal), {}, 0});
    empty = resize(mobile.get(), {481, 800, 1}, 0);
    REQUIRE(!empty.layers.len && !empty.nodes.len);
    finish(mobile, mobile_pid);

    for (auto end = now() + 2; sockets() != original && now() < end;)
        usleep(10000);
    REQUIRE(sockets() == original);
    resize(laptop.get(), {1280, 900, 1});
    leases.erase(key);
}

void desktop_test()
{
    Sandbox box;
    auto result = request("", "launch", obj({{"program", "board"}, {"args", arr()}, {"persistent", false},
                                            {"_window", true}, {"desktop", true}}));
    REQUIRE(result["_desktop"] == true);
    auto root = directory("manager") + "/" + str(result["window"]);
    REQUIRE(fs::is_socket(root + "/n2t.sock"));
    set("TEST_BINARY", binary);
    set("TEST_TARGET", result["session"]["id"].asString());
    Process picker({binary, "picker", "--running"});
    picker.vars = {{"TEST_PICKER", "1"}, {"TEST_TOP_TABS", "1"}, {"TEST_PICKER_PAIR", "allowed"}};
    REQUIRE(wait_child(picker.spawn()) == 0);
    Process spectator({binary, "gui", "--read-only"});
    spectator.vars = {{"TEST_PICKER", "1"}, {"TEST_SPECTATOR", "1"}, {"TEST_PICKER_PAIR", "denied"}};
    REQUIRE(wait_child(spectator.spawn()) == 0);
    REQUIRE(view([](string op, J q) { return request("", op, q); },
                 result, "", "", false, defaults(), local_viewer("sdl")) == 0);
    REQUIRE(!fs::exists(root) && request("", "list", obj())["sessions"].empty());
    Process crash({binary, "--continue"});
    crash.vars["TEST_CRASH"] = "1";
    REQUIRE(wait_child(crash.spawn()) == 128 + SIGKILL);
    auto rows = request("", "list", obj())["sessions"];
    REQUIRE(rows.size() == 1 && rows[0]["viewers"] == 0 && rows[0]["expires_in"].asUInt() > 0);
    Process reader({binary, "attach", rows[0]["id"].asString(), "--read-only"});
    reader.vars = {{"TEST_SPECTATOR", "1"}, {"N2T_TAB_FD", "3"}, {"N2T_TAB_SOCKET", "stale"},
                   {"N2T_CLOSE_FILE", "stale"}, {"N2T_TABS", "[]"}};
    REQUIRE(wait_child(reader.spawn()) == 0);
    REQUIRE(request("", "list", obj())["sessions"].empty());
    for (auto path : {"n2t", "fresh-root", "extra/project", "uni/project", "2026", "taken"})
        fs::create_directories(box.root / path);
    std::ofstream(config_path()) << "return {window={width=900,height=633}}";
    Process sized({binary, "gui", "--width", "944"});
    sized.vars["TEST_SIZE"] = "1";
    REQUIRE(wait_child(sized.spawn()) == 0);
    fs::remove(config_path());
    auto surface = box.root / "surface.lua";
    std::ofstream(surface) << "Config = {gui = {surface_id = 7}}";
    for (auto desktop : {"0", "1"}) {
        Process configured({binary, "gui", "--config", surface});
        configured.vars = {{"N2T_DESKTOP", desktop}, {"N2T_TAB_FD", "3"}, {"N2T_TAB_SOCKET", "stale"}};
        REQUIRE(wait_child(configured.spawn()) == 0);
    }
    auto plugins = fs::path(env("N2T_PLUGIN_PATH"));
    for (string id : {"tabs", "commands", "default-picker"}) {
        J d;
        std::ifstream(plugins / (id + ".n2t.json")) >> d;
        d["id"] = "test-" + id;
        std::ofstream(plugins / ("test-" + id + ".n2t.json")) << dump(d);
        auto script = plugins / ("n2t-test-" + id);
        std::ofstream(script) << "#!/bin/sh\necho \"$N2T_LAUNCH_TIMEOUT $N2T_TERM_CELL_W $N2T_TERM_CELL_H "
                              << "$N2T_TABS_SHOW_SINGLE $N2T_TABS_INDICATOR_HEIGHT $N2T_TABS_PADDING\" > \"$HOME/" << id
                              << ".ran\"\nexec \"$N2T_PLUGIN_PATH/n2t-" << id << "\" \"$@\"\n";
        check(chmod(script.c_str(), 0755));
    }
    request("", "shutdown", obj());
    auto bin = box.root / "bin";
    fs::create_directory(bin);
    fs::copy_file(binary, bin / "n2t");
    fs::copy_file(binary.parent_path() / "n2t_config.lua", bin / "n2t_config.lua");
    std::ofstream(bin / "n2t-gui") << "#!/bin/sh\nif test -f \"$5\"; then cat \"$5\"; else echo 10 20; fi\n";
    check(chmod((bin / "n2t-gui").c_str(), 0755));
    Process folders({bin / "n2t", "board", "--name", "taken", "--temporary"});
    folders.vars["TEST_FOLDERS"] = "1";
    REQUIRE(wait_child(folders.spawn()) == 0);
    auto retained = request("", "list", obj())["sessions"];
    REQUIRE(retained.size() == 1 && retained[0]["name"] == "project" && retained[0]["persistent"] == true);
    request("", "stop", obj({{"target", "project"}}));
    for (string id : {"tabs", "commands", "default-picker"}) {
        string timeout;
        std::ifstream ran(box.root / (id + ".ran"));
        REQUIRE(ran && (id == "commands" || ((ran >> timeout) && timeout == "73")));
        fs::remove(plugins / ("n2t-test-" + id));
        fs::remove(plugins / ("test-" + id + ".n2t.json"));
    }
    fs::remove(config_path());
    Process files({binary, "files", box.root, "--temporary"});
    files.vars["TEST_FILES"] = "1";
    REQUIRE(wait_child(files.spawn()) == 0);
    Process titles({binary, "board", "--name", "first", "--temporary"});
    titles.vars["TEST_TITLES"] = "1";
    REQUIRE(wait_child(titles.spawn()) == 0);
    Process separate({binary, "board", "--temporary"});
    separate.vars["TEST_WINDOW"] = "1";
    REQUIRE(wait_child(separate.spawn()) == 0);
    auto deadline = now() + 2;
    while (!(rows = request("", "list", obj())["sessions"]).empty() && now() < deadline)
        usleep(10000);
    for (auto &row : rows)
        std::cerr << "Surviving session " << row["id"].asString() << '\n';
    REQUIRE(rows.empty());
    Process detach({binary, "board", "--temporary"});
    detach.vars["TEST_GROUP"] = "detach";
    REQUIRE(wait_child(detach.spawn()) == 0);
    rows = request("", "list", obj())["sessions"];
    REQUIRE(rows.size() == 2);
    for (auto &row : rows)
        REQUIRE(row["persistent"] == true && row["viewers"] == 0);
    struct stat saved{};
    auto path = directory("manager") + "/groups-" + digest("") + ".bin";
    REQUIRE(!stat(path.c_str(), &saved) && (saved.st_mode & 0777) == 0600);
    for (auto &row : rows)
        if (row["program"] == "term")
            set("TEST_TARGET", row["id"].asString());
    Process redetach({binary, "--continue"});
    redetach.vars["TEST_GROUP"] = "redetach";
    REQUIRE(wait_child(redetach.spawn()) == 0);
    Process restore({binary, "attach", env("TEST_TARGET")});
    restore.vars["TEST_GROUP"] = "close-last";
    REQUIRE(wait_child(restore.spawn()) == 0);
    restore.vars["TEST_GROUP"] = "restore";
    REQUIRE(wait_child(restore.spawn()) == 0);
    unsetenv("TEST_BINARY");
    unsetenv("TEST_TARGET");
}

void favorite_apps(const fs::path &plugins)
{
    Sandbox box;
    fs::create_directory(box.root / "n2t");
    auto config = config_path();
    std::ofstream(config) << R"(return {apps={
        helium={"helium","--flag"}, plain={cmd={"plain"},reuse=true}, badreuse={cmd={"bad"},reuse="true"},
        bogus={cmd={"bad"},backend="bogus"},
        bad={}, hole={[1]="x",[3]="y"}, badenv={cmd={"x"},env={KEY=1}},
        badsize={cmd={"x"},width=1.5}, badpin={cmd={"x"},persistent=1}
    }})";
    {
        Errors errors;
        auto apps = defaults()["apps"];
        REQUIRE(apps.size() == 2 && apps["helium"]["name"] == "Helium");
        REQUIRE(apps["helium"]["cmd"] == arr({"helium", "--flag"}));
        REQUIRE(apps["helium"]["backend"] == "wl" && apps["plain"]["backend"] == "wl");
        REQUIRE(errors.text().find("skipping apps.bogus") != string::npos);
        REQUIRE(apps["plain"]["name"] == "plain");
        REQUIRE(apps["helium"]["reuse"] == false && apps["plain"]["reuse"] == true);
        REQUIRE(errors.text().find("skipping apps.badreuse") != string::npos);
        REQUIRE(errors.text().find("skipping apps.badenv") != string::npos);
    }
    auto data = box.root / "data home";
    auto dir = data / "applications";
    fs::create_directories(dir);
    set("XDG_DATA_HOME", data);
    auto fields = dir / "field-codes.desktop";
    auto icon = (data / "private icon.png").string();
    std::ofstream(fields) << "[Desktop Entry]\nType=Application\nName=Two Words\nIcon=" << icon
                          << "\nExec=demo %i %k --title=%c %%\n";
    auto entry = [&](string id, string exec, string name = "Fixture") {
        std::ofstream(dir / (id + ".desktop")) << "[Desktop Entry]\nType=Application\nName="
                                              << name << "\nExec=" << exec << "\n";
    };
    entry("no-icon", "demo %i end");
    entry("bad-field", "demo %Z");
    entry("bad-percent", "demo trailing%");
    // Exercise the file and expanded command limits independently.
    entry("too-large", "demo\n#" + string(65536, 'a'));
    entry("too-expanded", "demo %k %c%c %c%c", string(17000, 'a'));
    entry("big-description", "demo %c", string(33000, 'a'));
    entry("big-descriptor", "demo", string(33000, '"'));
    for (string id : {"myalias", "fixture", "gpu-fixture", "nodisplay", "terminal", "hidden"}) {
        std::ofstream file(dir / (id + ".desktop"));
        file << "[Desktop Entry]\nType=Application\nName=Fixture\nExec=demo \"two words\" %U %f\n";
        if (id == "gpu-fixture" || id == "myalias") file << "PrefersNonDefaultGPU=true\n";
        if (id == "nodisplay") file << "NoDisplay=true\n";
        if (id == "terminal") file << "Terminal=true\n";
        if (id == "hidden") file << "Hidden=true\n";
    }
    auto bridge = plugins / "n2t-wl";
    if (!fs::exists(plugins / "wl.n2t.json"))
        fs::copy_file(N2T_SOURCE_DIR "/plugins/wl/wl.n2t.json",
                      plugins / "wl.n2t.json");
    std::ofstream(bridge) << R"(#!/bin/sh
url=$2 id=$4
printf '%s %s\n' "$N2T_TERM_CELL_W" "$N2T_TERM_CELL_H" > "$HOME/grid"
shift 4
printf '%s\n' "$APP_TEST" "$@" > "$HOME/received"
printf '%s\n' "$N2T_BACKGROUND_FPS" > "$HOME/fps"
exec "$N2T_PLUGIN_PATH/n2t-board" --connect "$url" --session "$id"
)";
    check(chmod(bridge.c_str(), 0755));
    fs::copy_file(N2T_SOURCE_DIR "/plugins/x11/x11.n2t.json",
                  plugins / "x11.n2t.json", fs::copy_options::overwrite_existing);
    auto x11 = plugins / "n2t-x11";
    std::ofstream(x11) << R"(#!/bin/sh
APP_TEST=x11 exec "$N2T_PLUGIN_PATH/n2t-wl" "$@"
)";
    check(chmod(x11.c_str(), 0755));
    std::ofstream(config) << "return {apps={reload_app={name='Original Reload App',cmd={'fixture'}}}}";
    Process picker({binary, "picker"});
    picker.vars["TEST_RELOAD_PICKER"] = "1";
    REQUIRE(wait_child(picker.spawn()) == 0);
    request("", "shutdown", obj());
    std::ofstream(config) << "return {term={font_size=29}}";
    auto launched = Process({binary, "wl", "--detach", "--background-fps", "7", "--", "xterm",
                             "--cwd", "/nonexistent/application/path"}).capture("", 10);
    REQUIRE(launched.substr(launched.find(' ')) == " xterm\n");
    std::ifstream cells(box.root / "grid");
    REQUIRE(string(std::istreambuf_iterator<char>(cells), {}) ==
            Process({N2T_BUILD_DIR "/n2t-gui", "--measure-font", "--font-size", "29"}).capture());
    request("", "shutdown", obj());
    std::ofstream(config) << R"(return {background_fps=7,discover_desktop_apps=true,apps={
        legacy={cmd={"xterm"},backend="x11",persistent=true,background_fps=false},
        myalias={name="My App",cmd={"editor","--new"},env={APP_TEST="secret=value"},
                 persistent=true,reuse=true,width=1440,height=900},
        privatecmd={cmd={"/n2t-private-fixture/bin/tool","/n2t-private-fixture/argument"}},
        board={"ignored"},list={"ignored"}
    }})";
    {
        auto old_path = env("PATH");
        auto cfg = defaults();
        auto cwd = fs::current_path();
        fs::current_path(box.root);
        fs::create_directories(".local/share/applications");
        fs::copy_file(fields, ".local/share/applications/relative-fixture.desktop");
        unsetenv("XDG_DATA_HOME");
        unsetenv("HOME");
        for (int i = 0; i < 2; ++i) {
            auto rows = discover_apps("", cfg);
            fails([&] { application(rows, "relative-fixture"); });
            set("HOME", ".");
        }
        set("HOME", box.root);
        set("XDG_DATA_HOME", data);
        fs::current_path(cwd);
        cfg["viewer"] = "myalias";
        cfg["desktop.tabs"] = "fixture";
        cfg["plugin_overrides.no-icon"] = "user";
        cfg["persistent.absent-fixture"] = true;
        cfg["persistent.big-descriptor"] = true;
        std::ofstream(plugins / "field-codes.n2t.json") << "{}";
        set("PATH", box.root);
        auto direct = arr({"demo", "two words"});
        auto helper = box.root / "prime-run";
        REQUIRE(application(discover_apps("", cfg), "gpu-fixture")["recipe"]["cmd"] == direct);
        std::ofstream(helper) << "#!/bin/sh\n";
        REQUIRE(application(discover_apps("", cfg), "gpu-fixture")["recipe"]["cmd"] == direct);
        fs::remove(helper);
        fs::create_symlink("/bin/sh", helper);
        std::ofstream(dir / "wrapped.desktop") << "[Desktop Entry]\nType=Application\nName=Wrapped\n"
            "Exec=prime-run demo\nPrefersNonDefaultGPU=true\n";
        auto rows = discover_apps("", cfg);
        REQUIRE(std::is_sorted(rows.begin(), rows.end(), [](const J &a, const J &b) {
            return std::tie(a["id"], a["tier"], a["path"]) < std::tie(b["id"], b["tier"], b["path"]);
        }));
        REQUIRE(application(rows, "wrapped")["recipe"]["cmd"] == arr({"prime-run", "demo"}));
        fs::remove(plugins / "field-codes.n2t.json");
        set("PATH", box.root.string() + ":" + old_path);
        for (auto reason : {"stale setting viewer", "stale setting desktop.tabs",
                            "stale setting persistent.big-descriptor",
                            "stale setting plugin_overrides.no-icon", "orphan manifest"})
            REQUIRE(std::any_of(rows.begin(), rows.end(), [&](const J &row) {
                return row["reason"] == reason;
            }));
        REQUIRE(application(rows, "fixture")["recipe"]["cmd"] == direct);
        REQUIRE(application(rows, "myalias")["recipe"]["cmd"] == arr({"editor", "--new"}));
        Env vars;
        auto wl = application(rows, "wl");
        REQUIRE(launch_arguments(application(rows, "privatecmd"), wl, {}, vars) ==
                arr({"--", "/n2t-private-fixture/bin/tool", "/n2t-private-fixture/argument"}));
        REQUIRE(launch_arguments(application(rows, "field-codes"), wl, {}, vars) ==
                arr({"--", "demo", "--icon", icon, fields.string(), "--title=Two Words", "%"}));
        REQUIRE(launch_arguments(application(rows, "no-icon"), wl, {}, vars) ==
                arr({"--", "demo", "end"}));
        for (auto id : {"bad-field", "bad-percent", "too-large", "too-expanded"})
            fails([&] { application(rows, id); });
        REQUIRE(launch_arguments(application(rows, "big-description"), wl, {}, vars) ==
                arr({"--", "demo", string(33000, 'a')}));
        auto args = launch_arguments(application(rows, "gpu-fixture"), wl, {}, vars);
#ifdef __linux__
        REQUIRE(args == arr({"--", helper.string(), "demo", "two words"}));
#else
        REQUIRE(args == arr({"--", "demo", "two words"}));
#endif
        auto check_preview = [&](const J &published) {
            for (string id : {"privatecmd", "field-codes", "gpu-fixture", "fixture", "big-description"})
                REQUIRE(application(published, id)["descriptor"]["description"] == "Wayland: " + id);
            auto text = dump(published);
            REQUIRE(text.find("two words") == string::npos);
            REQUIRE(text.find("/n2t-private-fixture/") == string::npos);
            for (const auto &path : {fields.string(), icon, helper.string()})
                REQUIRE(text.find(path) == string::npos);
        };
        check_preview(catalog([](string, J kw) { return catalog_page(kw); }));
        check_preview(catalog([](string op, J kw) { return request("", op, kw); }));
        set("PATH", old_path);
    }
    auto call = [](string op, J kw) { return request("", op, kw); };
    auto rows = catalog(call);
    auto legacy = application(rows, "legacy");
    REQUIRE(defaults()["apps"]["legacy"]["backend"] == "x11");
    REQUIRE(legacy["descriptor"]["description"] == "X11: legacy");
    REQUIRE(legacy["path"] == application(rows, "x11")["path"]);
    auto app = application(rows, "myalias");
    auto d = app["descriptor"];
    REQUIRE(d["name"] == "My App" && d["description"] == "Wayland: myalias");
    REQUIRE(d["default_persistent"] == true && d["arguments"] == arr());
    REQUIRE(dump(rows).find("secret=value") == string::npos);
    REQUIRE(application(rows, "board")["tier"] == "standard");
    REQUIRE(snapshot(arr(), "", "all", {}, arr({app}))[0][5].empty());
    for (auto id : {"nodisplay", "terminal", "hidden", "list"})
        fails([&] { application(rows, id); });
    auto run = [&](Args args, string expected) {
        J launched;
        Options opts(args);
        opts.execute(call, "", "", defaults(), [&](Call, J result, string, string, bool) {
            launched = result;
            REQUIRE(result["session"]["persistent"] == true || opts.op == "fixture");
            std::ifstream file(box.root / "received");
            REQUIRE(string(std::istreambuf_iterator<char>(file), {}) == expected);
            return 0;
        });
        return launched;
    };
    string base = "secret=value\n--width\n1440\n--height\n900\n--\neditor\n--new\n";
    REQUIRE(Options({"myalias", "--detach"}, rows).flags["detach"] == true);
    for (const auto &args : {Args{"legacy", "-ls"}, Args{"x11", "legacy", "-ls"}}) {
        fs::remove(box.root / "received");
        fs::remove(box.root / "fps");
        REQUIRE(!run(args, "x11\n--no-throttle\n--\nxterm\n-ls\n").isNull());
        string fps;
        REQUIRE((std::ifstream(box.root / "fps") >> fps) && fps == "7");
    }
    run({"wl", "legacy"}, "\n--\nlegacy\n");
    auto first = run({"myalias"}, base);
    auto again = run({"myalias", "--temporary"}, base);
    auto id = first["session"]["launch_id"];
    REQUIRE(again["session"]["launch_id"] == id && again["session"]["viewers"] == 2);
    REQUIRE(!str(again["token"]).empty() && again["token"] != first["token"]);
    REQUIRE(run({"wl", "myalias"}, base)["session"]["launch_id"] == id);
    REQUIRE(run({"myalias", "--name", "custom"}, base)["session"]["launch_id"] != id);
    REQUIRE(run({"myalias", "a b"}, base + "a b\n")["session"]["launch_id"] != id);
    run({"wl", "myalias", "--flag"}, base + "--flag\n");
    run({"wl", "--width", "800", "myalias"},
        "secret=value\n--width\n800\n--height\n900\n--\neditor\n--new\n");
    run({"wl", "--", "myalias"}, "\n--\nmyalias\n");
    run({"fixture"}, "\n--\ndemo\ntwo words\n");
    std::ofstream(config) << R"(return {apps={
        myalias={name="My App",cmd={"editor","--new"},env={APP_TEST="secret=value"},
                 persistent=true,reuse=false,width=1440,height=900},
        changed={cmd={"new"},backend="x11",reuse=true}
    }})";
    auto end = now() + 3;
    do {
        rows = catalog(call);
        REQUIRE(now() < end);
        if (std::any_of(rows.begin(), rows.end(), [](auto &r) { return r["id"] == "changed"; }))
            break;
        usleep(10000);
    } while (true);
    REQUIRE(application(rows, "changed")["descriptor"]["description"] == "X11: changed");
    REQUIRE(run({"myalias"}, base)["session"]["launch_id"] != id);
    fails([&] { application(rows, "legacy"); });
    fails([&] { application(rows, "fixture"); });
    auto detach = [&] {
        auto launch = [&](bool detached) {
            return call("launch", obj({{"program", "changed"}, {"args", arr()},
                                       {"persistent", detached}, {"detached", detached}}))["session"];
        };
        auto temp = launch(false);
        REQUIRE(temp["persistent"] == false);
        REQUIRE(launch(false)["launch_id"] == temp["launch_id"]);
        auto pinned = launch(true);
        REQUIRE(pinned["persistent"] == true && pinned["launch_id"] != temp["launch_id"]);
        REQUIRE(launch(true)["launch_id"] == pinned["launch_id"]);
    };
    detach();
    call("shutdown", obj());
    unsetenv("XDG_DATA_HOME");

    // A standalone server selects the legacy manager path.
    auto server = Process({binary, "server", "run"}).spawn();
    try {
        for (auto end = now() + 3; call("status", obj())["running"] != true;) {
            REQUIRE(now() < end);
            usleep(10000);
        }
        REQUIRE(call("start", obj())["_managed"] != true);
        string errors;
        fails([&] { Process({binary, "desktop-stdio", "--new"}).capture("", 5, &errors); });
        REQUIRE(errors.find("managed desktop window unavailable") != string::npos);
        REQUIRE(call("list", obj())["sessions"].empty());
        auto favorite = obj({{"program", "changed"}, {"args", arr()}, {"persistent", false}});
        auto original = call("launch", favorite);
        call("release", obj({{"token", original["token"]}, {"reason", "close"},
                             {"context", ""}, {"prefix", "C-b"}}));
        auto replacement = call("launch", favorite);
        auto resumed = call("continue", obj({{"context", ""}}))["session"];
        REQUIRE(resumed["launch_id"] != original["session"]["launch_id"]);
        REQUIRE(resumed["launch_id"] != replacement["session"]["launch_id"]);
        detach();
        call("shutdown", obj());
    } catch (...) {
        kill(server, SIGTERM);
        wait_child(server);
        throw;
    }
    check(kill(server, SIGTERM));
    REQUIRE(!wait_child(server));
}

void plugin_logging_test()
{
    Sandbox box;
    auto plugins = env("N2T_PLUGIN_PATH");
    set("N2T_PLUGIN_PATH", env("REMOTE_PLUGINS"));
    Process daemon({self, "--check-missing-logger"});
    daemon.daemon = true;
    auto missing = box.root / "missing";
    binary.swap(missing);
    auto daemon_pid = daemon.spawn();
    binary.swap(missing);
    REQUIRE(!wait_child(daemon_pid));

    auto path = box.root / "state/n2t/n2t.log";
    for (bool signal : {false, true}) {
        fs::remove(box.root / "finish");
        auto args = arr({"--shell", signal ? "log-signal" : "log-exit"});
        request("", "launch", obj({{"program", "term"}, {"args", args}}));
        auto offset = fs::exists(path) ? fs::file_size(path) : 0;
        std::ofstream(box.root / "finish") << "done";
        for (auto end = now() + 3; !request("", "list", obj())["sessions"].empty();) {
            REQUIRE(now() < end);
            usleep(10000);
        }
        string pid;
        REQUIRE(std::ifstream(box.root / "plugin-pid") >> pid);
        std::ifstream file(path);
        file.seekg(offset);
        string log(std::istreambuf_iterator<char>(file), {});
        string marker = signal ? "signal" : "exit";
        REQUIRE(log.find("plugin[" + pid + "] STDERR " + marker + " diagnostic one") != string::npos);
        REQUIRE(log.find(marker + " diagnostic two") != string::npos);
        string child = "child=" + pid;
        REQUIRE((log.find(child + " exit=" + to_string(128 + SIGKILL)) != string::npos) == !signal);
        REQUIRE((log.find(child + " signal=" + to_string(SIGKILL)) != string::npos) == signal);
    }
    set("N2T_PLUGIN_PATH", plugins);
}

void bridge_signal_test()
{
    Sandbox box;
    auto path = box.root / "bridge";
    auto listener = listen_on(path, SOCK_STREAM);
    for (int sig : {SIGTERM, SIGINT, SIGHUP}) {
        int pair[2];
        check(n2t_socketpair(SOCK_STREAM, pair, false));
        Fd in(pair[0]), out(pair[1]);
        int input = check(fcntl(in, F_GETFL)), output = check(fcntl(out, F_GETFL));
        Process bridge({binary, "bridge", "--socket", path});
        bridge.dup_fds = {{in, 0}, {out, 1}};
        auto pid = bridge.spawn();
        REQUIRE(readable(listener, 2000));
        Fd peer(check(n2t_accept(listener, false)));
        for (auto end = now() + 2; !(check(fcntl(out, F_GETFL)) & O_NONBLOCK);) {
            REQUIRE(now() < end);
            usleep(1000);
        }
        REQUIRE(check(fcntl(in, F_GETFL)) & O_NONBLOCK);
        check(kill(pid, sig));
        REQUIRE(readable(peer, 2000));
        REQUIRE(wait_child(pid) == 128 + sig);
        REQUIRE(fcntl(in, F_GETFL) == input && fcntl(out, F_GETFL) == output);
    }
}

void live_config_test()
{
    Sandbox box;
    fs::create_directory(box.root / "n2t");
    std::ofstream(config_path()) << "return {";
    fails([] { request("", "catalog", obj({{"id", "board"}})); });
    request("", "shutdown", obj());
    std::ofstream(config_path()) << "return {theme={base00='010203'}}";
    auto app = request("", "launch", obj({{"program", "board"}, {"args", arr()}}));
    auto path = directory("manager") + "/live.env";
    struct stat before{}, after{};
    REQUIRE(!stat(path.c_str(), &before) && (before.st_mode & 0777) == 0600);
    REQUIRE(config_text(path).find("N2T_THEME=base00=010203ff\n") != string::npos);
    std::ofstream(config_path()) << "return {timeout=17,theme={base00='abcdef'},term={font_path='/my font',"
                                    "font_size=14,hide_mouse=false,selection='112233/445566',"
                                    "colors={selection_fg='aabbcc'}},gui={colors={bg='112233'}}}";
    auto end = now() + 3;
    do {
        REQUIRE(now() < end);
        usleep(10000);
        REQUIRE(!stat(path.c_str(), &after));
    } while (before.st_ino == after.st_ino);
    auto valid = config_text(path);
    REQUIRE(valid == "N2T_THEME=base00=abcdefff\nN2T_GUI_COLORS=bg=112233ff\n"
                     "N2T_TERM_COLORS=selection_fg=aabbccff\nN2T_TERM_FONT_PATH=/my font\n"
                     "N2T_TERM_FONT_SIZE=14\nN2T_TERM_HIDE_MOUSE=0\nN2T_TERM_SELECTION=112233/445566\n");
    for (auto &[invalid, diagnostic] : Env{
             {"\nreturn {", "cli.lua:2:"},
             {"return {desktop={commands='missing-provider'}}", "unavailable plugin missing-provider"},
             {"return {desktop={overview='tabs'}}", "wrong provider for desktop.overview"}}) {
        expect_auto_rejection(invalid, diagnostic);
        REQUIRE(!stat(path.c_str(), &before) && before.st_ino == after.st_ino && config_text(path) == valid);
    }
    REQUIRE(request("", "list", obj())["sessions"][0]["launch_id"] == app["session"]["launch_id"]);
    auto attempts = box.root / "attempts";
    std::ofstream(config_path()) << R"(local root=os.getenv("HOME")
        local f=assert(io.open(root.."/attempts","a")) f:write("x") f:close()
        assert(io.open(root.."/ready")) return {theme={base00="010203"}})";
    for (auto deadline = now() + 3; !fs::exists(attempts) || config_text(attempts).empty();) {
        REQUIRE(now() < deadline);
        usleep(10000);
    }
    request("", "list", obj());
    auto rows = request("", "catalog", obj({{"id", "board"}}))["rows"];
    REQUIRE(application(rows, "board")["settings"]["timeout"] == 17);
    fails([&] {
        request("", "launch", obj({{"program", "board"}, {"args", arr()}, {"revision", "old"}}));
    }, "plugin changed");
    REQUIRE(config_text(attempts) == "x" && config_text(path) == valid);
    std::ofstream(box.root / "ready") << "yes";
    for (auto deadline = now() + 4; config_text(path) == valid;) {
        REQUIRE(now() < deadline);
        usleep(10000);
    }
    REQUIRE(config_text(attempts) == "xx");
    valid = config_text(path);
    REQUIRE(valid.find("N2T_THEME=base00=010203ff") != string::npos);
    auto loop = box.root / "n2t/loop";
    fs::create_symlink("cli.lua", loop);
    fs::rename(loop, config_path());
    for (int i = 0; i < 3; ++i)
        request("", "list", obj());
    REQUIRE(config_text(path) == valid);
    fs::remove(config_path());
    end = now() + 3;
    while (config_text(path) == valid) {
        REQUIRE(now() < end);
        usleep(10000);
    }
    REQUIRE(config_text(path).find("N2T_THEME=" + color_env(defaults()).at("N2T_THEME") + "\n") !=
            string::npos);
    request("", "shutdown", obj());
    REQUIRE(!fs::exists(path));
    std::ofstream(config_path()) << R"lua(os.execute("sleep 6 >/dev/null &") return {})lua";
    string diagnostics;
    fails([&] { load_defaults(&diagnostics); }, "timed out");
}

void manual_config_reload_test()
{
    Sandbox box;
    const Process reload({binary, "config", "reload"});
    auto reject = [&] {
        string diagnostics;
        fails([&] { reload.capture("", 5, &diagnostics); }, "exited with status 1");
        return diagnostics;
    };
    const string inactive = "n2t: no running managed destination\n";
    auto manager = directory("manager");
    REQUIRE(reject() == inactive);
    REQUIRE(!fs::exists(manager + "/control") && !fs::exists(box.root / "n2t.sock"));

    const fs::path cli = config_path(), module = cli.parent_path() / "settings.lua";
    fs::create_directory(cli.parent_path());
    const string source = "return require('settings')\n";
    std::ofstream(cli) << source;
    const auto modified = fs::last_write_time(cli);
    const auto settings = [](int timeout, string color) {
        return "return {timeout=" + to_string(timeout) + ",theme={base00='" + color + "'}}\n";
    };
    std::ofstream(module) << settings(17, "123456");
    auto catalog_timeout = [] {
        return application(request("", "catalog", obj({{"id", "board"}}))["rows"],
                           "board")["settings"]["timeout"];
    };
    REQUIRE(catalog_timeout() == 17 && fs::is_socket(manager + "/control"));
    REQUIRE(reject() == inactive);
    REQUIRE(request("", "status", obj())["running"] == false && !fs::exists(manager + "/picker"));

    auto app = request("", "launch", obj({{"program", "board"}, {"args", arr()}}))["session"];
    auto live = manager + "/live.env";
    auto check_state = [&](int timeout, string color) {
        REQUIRE(config_text(live).find("N2T_THEME=base00=" + color + "ff\n") != string::npos);
        REQUIRE(catalog_timeout() == timeout);
        const auto sessions = request("", "list", obj())["sessions"];
        REQUIRE(sessions.size() == 1 && sessions[0]["launch_id"] == app["launch_id"]);
    };
    check_state(17, "123456");
    std::ofstream(module) << settings(23, "abcdef");
    auto rpc = Process({binary, "_rpc"}).capture(R"({"op":"config_reload"})", 5);
    REQUIRE(parse(rpc)["error"] == "unknown manager operation: config_reload");
    check_state(17, "123456");
    REQUIRE(reload.capture("", 5) == "reloaded\n");
    REQUIRE(fs::last_write_time(cli) == modified && config_text(cli) == source);
    check_state(23, "abcdef");

    std::ofstream(cli) << "return {\n  timeout = }\n";
    string lua_diagnostics;
    fails([&] { load_defaults(&lua_diagnostics, true); }, "exited with status 1");
    auto parse_error = reject();
    // Lua truncates long paths from the left, so match from the unique sandbox name.
    const auto path_suffix = cli.lexically_relative(box.root.parent_path()).string();
    REQUIRE(parse_error == lua_diagnostics &&
            parse_error.find(path_suffix + ":2: unexpected symbol near '}'") != string::npos);
    check_state(23, "abcdef");
    std::ofstream(cli) << source;
    reload.capture("", 5);
    std::ofstream(module) << R"(local f=assert(io.open(os.getenv('HOME')..'/attempts','a'))
        f:write('x') f:close()
        return {timeout=41,theme={base00='444444'},apps={broken={cmd={}}}})";
    auto app_error = reject();
    REQUIRE(app_error.find("missing command\n") != string::npos);
    auto attempts = box.root / "attempts";
    for (auto end = now() + 4; config_text(attempts).size() < 2;) {
        REQUIRE(now() < end);
        usleep(10000);
    }
    check_state(23, "abcdef");

    std::ofstream(module) << settings(42, "444444");
    reload.capture("", 5);
    check_state(42, "444444");

    request("", "shutdown", obj());
    auto standalone = box.root / "n2t.sock";
    auto pid = Process({binary, "server", "run"}).spawn();
    auto stop = [&] {
        kill(pid, SIGTERM);
        wait_child(pid);
    };
    try {
        for (auto end = now() + 3; !fs::is_socket(standalone);) {
            REQUIRE(now() < end);
            usleep(10000);
        }
        REQUIRE(reject() == inactive && !fs::exists(manager + "/control"));
        request("", "catalog", obj({{"id", "board"}}));
        REQUIRE(fs::is_socket(manager + "/control") && request("", "status", obj())["running"] == true);
        REQUIRE(reject() == inactive && !fs::exists(manager + "/picker"));
        request("", "shutdown", obj());
    } catch (...) {
        stop();
        throw;
    }
    stop();
}

void rejected_ssh_replies()
{
    Sandbox box;
    auto old_path = env("PATH");
    script(box.root / "ssh", R"sh(
        input=$(cat)
        echo "$input" >> "$HOME/requests"
        case "$input" in
            *'"op":"attach"'*|*'"op":"launch"'*) cat "$HOME/reply" ;;
            *'"op":"release"'*) test ! -f "$HOME/offline" || exit 255; echo '{}' ;;
            *) echo '{}' ;;
        esac
    )sh");
    set("PATH", box.root.string() + ":" + old_path);
    auto path = box.root / "requests";
    auto requests = [&] {
        std::ifstream in(path);
        auto calls = arr();
        for (string line; std::getline(in, line);)
            calls.append(parse(line));
        fs::remove(path);
        return calls;
    };
    string key(16, 'b'), token(48, 'c'), uuid = "0123456789ab4def8123456789abcdef";
    auto row = obj({{"id", 7}, {"launch_id", uuid}, {"managed", true}, {"persistent", false},
                    {"program", "board"}, {"name", "work"}});
    auto reply = obj({{"_managed", true}, {"session", row}, {"token", token},
                      {"read_only", false}, {"window", key}});
    auto reject = [&](J q, string op = "attach") {
        std::ofstream(box.root / "reply") << dump(reply);
        fails([&] { request("dev", op, q); });
        return requests();
    };
    auto attach = obj({{"target", "7"}, {"_window", true}});
    std::ofstream(box.root / "offline") << "1";
    auto calls = reject(attach);
    REQUIRE(calls.size() == 2 && calls[1]["op"] == "release" && calls[1]["reason"] == "lost" &&
            calls[1]["token"] == token && calls[1]["session_id"] == 7 && calls[1]["launch_id"] == uuid);
    fs::remove(box.root / "offline");
    request("dev", "list", obj());
    calls = requests();
    REQUIRE(calls.size() == 2 && calls[0]["_deferred"] == true && calls[0]["token"] == token &&
            calls[0]["launch_id"] == uuid && calls[0]["reason"] == "lost");
    leases.emplace(token, Fd());
    reply["_window_lease"] = true;
    calls = reject(attach);
    REQUIRE(calls.size() == 2 && calls[1]["op"] == "present" && calls[1]["close"] == true &&
            calls[1]["window"] == key);
    leases.emplace(key, Fd());
    REQUIRE(reject(attach).size() == 1 && leases.erase(token) && leases.erase(key));
    reply["token"] = "invalid";
    REQUIRE(reject(obj({{"target", "7"}})).size() == 1);
    reply["token"] = token;
    reply.removeMember("_window_lease");
    attach["_source"] = token;
    REQUIRE(reject(attach).size() == 1);
    attach.removeMember("_source");
    REQUIRE(reject(obj({{"target", "8"}, {"_window", true}})).size() == 1);
    attach["launch_id"] = "0123456789ab4def8123456789abcdee";
    REQUIRE(reject(attach).size() == 1);
    attach.removeMember("launch_id");

    // A rejected launch can repeat an inactive viewer's token even without renewals.
    unsetenv("N2T_SSH_LEASES");
    auto call = [](string op, J kw) { return request("dev", op, kw); };
    auto live = reply;
    live.removeMember("window");
    std::ofstream(box.root / "reply") << dump(live);
    Tabs tabs(call, call("attach", obj({{"target", "7"}})), "dev", false);
    live["session"]["id"] = 8;
    live["session"]["launch_id"] = "0123456789ab4def8123456789abcdee";
    live["token"] = string(48, 'd');
    std::ofstream(box.root / "reply") << dump(live);
    tabs.open_selection(call("attach", obj({{"target", "8"}})), "", false);
    calls = requests();
    REQUIRE(tabs.index == 1 && calls.size() == 2 && !calls[0].isMember("_ssh_lease_offer"));
    auto launch = obj({{"program", "board"}, {"_source", tabs.tabs[tabs.index]["token"]}});
    REQUIRE(reject(launch, "launch").size() == 1);
    reply["token"] = string(48, 'e');
    calls = reject(launch, "launch");
    REQUIRE(calls.size() == 2 && calls[1]["op"] == "release" && calls[1]["reason"] == "lost" &&
            calls[1]["token"] == reply["token"]);
    tabs.finish("close");
    calls = requests();
    REQUIRE(calls.size() == 2 && calls[0]["token"] == token && calls[0]["reason"] == "close" &&
            calls[1]["token"] == live["token"] && calls[1]["reason"] == "close");
    REQUIRE(!leases.count(token) && !leases.count(str(live["token"])));

    reply["session"]["launch_id"] = "bad";
    REQUIRE(reject(attach).size() == 1);
    std::ofstream(box.root / "reply") << R"({"error":"session already exists: private name"})";
    try {
        request("dev", "launch", obj({{"program", "board"}}));
        REQUIRE(false);
    } catch (const runtime_error &e) {
        REQUIRE(string(e.what()) == "session already exists");
    }
    set("PATH", old_path);
}

Peer management_observer(Fd fd)
{
    auto t = unix_channel(std::move(fd));
    Peer observer;
    observer.client.reset(n2t_client_from_transport(t.get()));
    REQUIRE(observer.get());
    t.release();
    REQUIRE(!n2t_client_handshake(observer.get(), N2T_CLIENT_ROLE_ADMIN, N2T_MANAGEMENT_CAPS, "test"));
    return observer;
}

void management_handoff_test()
{
    Sandbox box;
    int pair[2];
    check(n2t_socketpair(SOCK_STREAM, pair, false));
    auto control = channel(Fd(pair[0]));
    Fd child(pair[1]);
    Process destination({binary, "_destination", to_string(child.fd)});
    destination.pass = child;
    auto pid = destination.spawn();
    child = Fd();
    try {
        int fd = n2t_transport_get_fd(control.get());
        const string admit = "{\"ro\":true,\"context\":\"\"}\n";
        send_data(fd, admit);
        // Discard the rights, then queue the next request alongside the cancellation.
        REQUIRE(packet_data(fd, 1) == string(1, '\0'));
        send_data(fd, "!" + admit);
        auto peer = receive_fd(control.get());
        send_data(fd, "+{\"start\":true}\n");
        REQUIRE(read_line(fd) == true);
        REQUIRE(management_observer(std::move(peer)).list().empty());
    } catch (...) {
        control.reset();
        wait_child(pid);
        throw;
    }
    control.reset();
    REQUIRE(wait_child(pid) == 0);
}

void management_tests()
{
    {
        fails([] { parse(R"({"_window_lease":false,"_window_lease":true})"); });
        auto q = obj({{"op", "attach"}, {"_window", true}});
        auto session = obj({{"id", 1}, {"launch_id", string(32, 'a')}});
        string key(16, 'b'), token(48, 'c');
        auto result = obj({{"_managed", true}, {"_window_lease", true}, {"window", key},
                           {"token", token}, {"_ssh_lease", 1}, {"read_only", false},
                           {"session", session}});
        validate_lease_reply(q, result, true, true);
        auto incomplete = result;
        incomplete.removeMember("_window_lease");
        fails([&] { validate_lease_reply(q, incomplete, true, true); });
        incomplete.removeMember("window");
        fails([&] { validate_lease_reply(q, incomplete, true, true); });
        validate_lease_reply(q, obj({{"token", "legacy"}}), true, false);
        fails([&] { validate_lease_reply(q, result, true, false); });
        fails([&] { validate_lease_reply(obj({{"op", "attach"}}), result, true, true); });
        for (auto &id : {key, token}) {
            leases.emplace(id, Fd());
            fails([&] { validate_lease_reply(q, result, true, true); });
            REQUIRE(leases.erase(id) == 1);
        }
        result["token"] = key;
        fails([&] { validate_lease_reply(q, result, true, true); });
        result["token"] = string(48, 'z');
        fails([&] { validate_lease_reply(q, result, true, true); });
        result["token"] = token;
        result["window"] = string(16, 'z');
        fails([&] { validate_lease_reply(q, result, true, true); });
        result = obj({{"_window_lease", true}, {"window", key}});
        fails([&] { validate_lease_reply(obj({{"op", "list"}}), result, false, false); });
        validate_lease_reply(obj({{"op", "present"}}), result, false, false);
        auto create = obj({{"op", "present"}, {"window", ""}, {"tokens", arr({token})}});
        fails([&] { validate_lease_reply(create, obj(), false, false); });
        fails([&] { validate_lease_reply(create, obj({{"window", key}}), false, false); });
        fails([&] {
            validate_lease_reply(obj({{"op", "start"}, {"_picker", "tree"}}),
                                 obj({{"_managed", true}}), false, false);
        });
        auto update = obj({{"op", "present"}, {"window", key}});
        fails([&] { validate_lease_reply(update, obj(), false, false); });
        fails([&] { validate_lease_reply(update, obj({{"window", key}}), false, false); });
        fails([&] { validate_lease_reply(update, result, false, false); });
        result["_window_lease"] = false;
        validate_lease_reply(update, result, false, false);
        result["window"] = string(16, 'd');
        fails([&] { validate_lease_reply(update, result, false, false); });
    }
    Sandbox box;
    auto call = [](string op, J q) { return request("", op, q); };
    auto launch = [&](string name) {
        return call(
            "launch",
            obj({{"program", "board"}, {"name", name}, {"args", arr()}, {"persistent", false}}));
    };
    auto first = launch("work");
    auto old = first["session"];
    {
        auto conn = connect_to(directory("manager") + "/control", SOCK_STREAM, 5);
        send_data(conn, "\"automation-v2\"\n");
        REQUIRE(read_line(conn) == true);
        // The manager must be free to serve requests before this client sends HELLO.
        REQUIRE(call("status", obj())["running"] == true);
        auto observer = management_observer(std::move(conn));
        auto caps = n2t_client_get_info(observer.get())->caps;
        REQUIRE(caps & N2T_CAP_TERM_AUTOMATION);
        REQUIRE(!(caps & (N2T_CAP_SESSION_LAUNCH | N2T_CAP_SESSION_MANAGE)));
    }
    {
        auto observer = desktop_observer();
        for (auto mode : {N2T_VIEW_MODE_WRITER, N2T_VIEW_MODE_SPECTATOR}) {
            try {
                observer.apply("attach", old, obj(), mode);
                REQUIRE(false);
            } catch (const Failure &e) {
                REQUIRE(e.code == N2T_MGMT_CODE_DENIED);
            }
        }
        observer.apply("attach", old, obj(), N2T_VIEW_MODE_PREVIEW);
        REQUIRE(observer.mode == N2T_VIEW_MODE_PREVIEW);
    }
    auto overview = call("start", obj({{"_picker", "tree"}}));
    REQUIRE(overview["sessions"].size() == 1 && preview_rows(overview["sessions"]).size() == 1);
    auto key = str(overview["window"]);
    auto root = directory("manager") + "/" + key;
    REQUIRE(fs::is_socket(root + "/n2t.sock"));
    leases.erase(key);
    for (auto end = now() + 2; fs::exists(root) && now() < end;)
        usleep(10000);
    REQUIRE(!fs::exists(root));
    REQUIRE(call("renew", obj({{"window", key}}))["renewed"] == false);
    auto stale = obj({{"target", "work"}, {"launch_id", old["launch_id"]}});
    auto rename = stale;
    rename["name"] = "a.b/c";
    REQUIRE(identity(call("rename", rename)["session"]) == identity(old));
    auto second = launch("work");
    for (auto op : {"attach", "pin", "stop"})
        fails([&] { call(op, stale); }, "replaced");
    Tabs hidden(call, first, "", false);
    hidden.tabs.push_back(second);
    hidden.index = 1;
    REQUIRE(hidden.refresh() && hidden.tabs.size() == 2);
    auto listed = call("list", obj());
    for (auto &row : listed["sessions"])
        REQUIRE(row["viewers"] == 1);
    auto target = obj({{"target", "work"}, {"launch_id", second["session"]["launch_id"]}});
    auto spectator = target;
    spectator["read_only"] = true;
    fails([&] { call("pin", spectator); });
    REQUIRE(call("list", obj())["sessions"].size() == 2);
    spectator["_ssh_lease_supported"] = 1;
    auto reader = request("", "attach", spectator, true);
    target["_source"] = reader["token"];
    for (auto op : {"pin", "attach", "stop"})
        fails([&] { call(op, target); }, "read-only");
    auto lease = obj({{"token", reader["token"]},
                      {"launch_id", reader["session"]["launch_id"]},
                      {"read_only", true}});
    REQUIRE(call("renew", lease)["renewed"] == true);
    int pair[2];
    check(n2t_socketpair(SOCK_STREAM, pair, false));
    Fd worker(pair[0]);
    leases[str(reader["token"])] = Fd(pair[1]);
    Tabs remote(call, reader, "remote", true);
    REQUIRE(remote.command("resume\t" + reader["session"]["id"].asString()) == "resume");
    auto wrong_mode = lease;
    wrong_mode["read_only"] = false;
    REQUIRE(call("renew", wrong_mode)["renewed"] == false);
    auto stale_launch = lease;
    stale_launch["launch_id"] = old["launch_id"];
    REQUIRE(call("renew", stale_launch)["renewed"] == false);
    REQUIRE(call("renew", lease)["renewed"] == true);
    remote.tabs[0]["session"]["launch_id"] = old["launch_id"];
    {
        Errors errors;
        REQUIRE(remote.command("resume\t" + reader["session"]["id"].asString()) == "retry");
        REQUIRE(errors.text().find("inconsistent launch identity") != string::npos);
    }
    remote.tabs[0] = reader;
    remote.host = "";
    remote.finish("close");
    auto continued = call("continue", obj({{"context", ""}}));
    REQUIRE(continued["read_only"] == true &&
            continued["session"]["launch_id"] == target["launch_id"]);
    call("release", obj({{"token", continued["token"]}, {"reason", "close"}}));
    hidden.finish("close");
    REQUIRE(call("list", obj())["sessions"].empty());
    auto last = call(
        "launch",
        obj({{"program", "board"}, {"args", arr()}, {"persistent", false}, {"read_only", true}}));
    Tabs readonly(call, last, "", true);
    readonly.finish("close");
    fails([&] { call("continue", obj({{"context", ""}})); }, "no closed app");
    call("shutdown", obj());
    auto replacement = launch("work");
    REQUIRE(replacement["session"]["id"] == old["id"] &&
            replacement["session"]["launch_id"] != old["launch_id"]);
    stale["target"] = old["id"].asString();
    for (auto op : {"attach", "toggle", "stop"})
        fails([&] { call(op, stale); }, "replaced");
    call("stop", obj({{"target", "work"}}));

    auto shell = box.root / "shell";
    fs::create_directory(box.root / "n2t");
    std::ofstream(config_path()) << "return {theme={base0D='#ABCDEF'},term={colors={fg='101112'}}}";
    std::ofstream(shell) << "#!/bin/sh\necho \"$N2T_THEME $N2T_TERM_COLORS $N2T_LIVE_CONFIG\" > \"$HOME/theme\"\n"
                            "while ! test -f \"$HOME/exit\"; do sleep .02; done\n";
    check(chmod(shell.c_str(), 0755));
    auto term = fs::path(env("N2T_PLUGIN_PATH")) / "n2t-term";
    auto links = fs::hard_link_count(term);
    auto app = call(
        "launch",
        obj({{"program", "term"}, {"name", "exit"}, {"args", arr({"--shell", shell.string()})}}));
    auto other = call("attach", obj({{"target", "exit"}, {"read_only", true}}));
    REQUIRE(call("list", obj())["sessions"][0]["viewers"] == 2);
    auto connect = [&](const J &view) {
        auto window = call("present", obj({{"tokens", arr({view["token"]})}}));
        auto path = directory("manager") + "/" + str(window["window"]) + "/n2t.sock";
        std::unique_ptr<n2t_client, decltype(&n2t_client_destroy)> client(
            n2t_client_connect_unix(path.c_str()), n2t_client_destroy);
        REQUIRE(client && !n2t_client_handshake(client.get(), N2T_CLIENT_ROLE_VIEWER,
                                                N2T_CAP_DRAW_LIST, "test"));
        REQUIRE(!n2t_client_session_attach(client.get(), view["session"]["id"].asUInt(),
                                           view["read_only"].asBool()));
        return client;
    };
    auto wait = [](n2t_client *client, int op) {
        auto end = now() + 4;
        while (now() < end) {
            REQUIRE(n2t_client_step(client, 4000) == 1);
            n2t_header h{};
            const uint8_t *p;
            size_t len;
            int fd;
            REQUIRE(n2t_client_poll_frame(client, &h, &p, &len, &fd) == 1);
            Fd attachment(fd);
            REQUIRE(h.opcode != N2T_OP_ERROR);
            if (h.opcode == op)
                return;
        }
        throw runtime_error("missing viewer event");
    };
    auto a = connect(app), b = connect(other);
    for (auto c : {a.get(), b.get()})
        wait(c, N2T_OP_FRAME_COMMIT);
    std::ofstream(box.root / "exit") << "exit";
    for (auto c : {a.get(), b.get()})
        wait(c, N2T_OP_SURFACE_DESTROY);
    string theme, colors, live;
    REQUIRE(std::ifstream(box.root / "theme") >> theme >> colors >> live &&
            theme == "base0d=abcdefff" && colors == "fg=101112ff" &&
            live == directory("manager") + "/live.env");
    // Producer EOF can destroy both surfaces before waitpid reaps the child.
    auto deadline = now() + 2;
    while (!call("list", obj())["sessions"].empty()) {
        REQUIRE(now() < deadline);
        usleep(10000);
    }
    while (fs::hard_link_count(term) != links) {
        REQUIRE(now() < deadline);
        usleep(10000);
    }
    for (auto &view : {app, other})
        call("release", obj({{"token", view["token"]}, {"reason", "close"}}));
    leases.clear();
}

void folder_tests()
{
    Sandbox box;
    auto home = box.root / "host";
    fs::create_directories(home / "other/my project/deeper");
    std::ofstream(home / "other/file") << "ignored";
    Args roots = {"Documents", "code", ".config", "Downloads", "uni"};
    for (auto &root : roots)
        fs::create_directories(home / root / "child");
    auto discover = [&](J configured) {
        Process rpc({binary, "_rpc"});
        rpc.vars = {{"HOME", home}, {"XDG_CONFIG_HOME", home}, {"XDG_RUNTIME_DIR", home},
                    {"XDG_STATE_HOME", home / "state"}};
        auto query = obj({{"op", "folders"}, {"roots", configured}});
        auto folders = parse(rpc.capture(dump(query), 10))["folders"];
        REQUIRE(folders.isArray());
        std::set<string> labels;
        for (auto &row : folders) {
            auto path = str(row["path"]);
            REQUIRE(path == home.string() || path.find(home.string() + "/") == 0);
            REQUIRE(row["label"] == "~" + path.substr(home.string().size()));
            REQUIRE(labels.insert(str(row["label"])).second);
        }
        return labels;
    };
    auto labels = discover(J());
    REQUIRE(labels.count("~") && labels.count("~/other") && !labels.count("~/other/my project"));
    for (auto &root : roots)
        REQUIRE(labels.count("~/" + root) && labels.count("~/" + root + "/child"));
    REQUIRE(discover(arr({"~/other"})) == std::set<string>({"~/other", "~/other/my project"}));
    REQUIRE(discover(arr({(home / "other").string(), "~/other"})) ==
            std::set<string>({"~/other", "~/other/my project"}));

    auto launch = [](fs::path path, bool persistent, bool folder = true) {
        auto kw = obj({{"program", "term"},
                       {"args", arr({"--cwd", path.string(), "--shell", "/bin/sh"})},
                       {"persistent", persistent}});
        if (folder)
            kw["folder"] = path.string();
        return request("", "launch", kw);
    };
    try {
        auto project = home / "other/my project";
        fs::create_directory_symlink(project, home / "link");
        auto ordinary = launch(home / "link", false, false);
        REQUIRE(ordinary["session"]["persistent"] == false);
        auto reused = request("", "launch", obj({{"program", "term"}, {"folder", project.string()},
                                                  {"args", arr({"--cwd", project.string()})},
                                                  {"persistent", true}}));
        REQUIRE(reused["session"]["launch_id"] == ordinary["session"]["launch_id"]);
        REQUIRE(reused["session"]["persistent"] == false && reused["session"]["viewers"] == 2);
        REQUIRE(!str(reused["token"]).empty() && reused["token"] != ordinary["token"]);
        auto first = home / "code/猫.v1", second = home / "uni/猫.v1";
        fs::create_directory(first);
        fs::create_directory(second);
        REQUIRE(discover(J()).count("~/code/猫.v1"));
        auto a = launch(first, false), b = launch(second, true);
        REQUIRE(a["session"]["name"] == "猫.v1" && b["session"]["name"] == "猫.v1-2");
        REQUIRE(a["session"]["persistent"] == false && b["session"]["persistent"] == true);
        REQUIRE(a["session"]["launch_id"] != b["session"]["launch_id"]);
        auto rename = obj({{"target", "猫.v1"}, {"name", "project/foo.bar"}});
        auto renamed = request("", "rename", rename)["session"];
        REQUIRE(renamed["persistent"] == false && renamed["name"] == "project/foo.bar" &&
                identity(renamed) == identity(a["session"]));
        rename["target"] = renamed["name"];
        rename["name"] = "猫.v1-2";
        fails([&] { request("", "rename", rename); }, "already exists");
        auto pinned = launch(second, false);
        REQUIRE(pinned["session"]["launch_id"] == b["session"]["launch_id"]);
        REQUIRE(pinned["session"]["persistent"] == true);
        REQUIRE(request("", "list", obj())["sessions"].size() == 3);
        auto implicit = request("", "launch",
                                obj({{"program", "term"}, {"args", arr({"--shell", "/bin/sh"})}}));
        auto same = launch(fs::current_path(), true);
        REQUIRE(same["session"]["launch_id"] == implicit["session"]["launch_id"]);
    } catch (...) {
        request("", "shutdown", obj());
        throw;
    }
    request("", "shutdown", obj());
    leases.clear();
}

struct Window {
    Sandbox box;
    std::map<int, J> rows;
    vector<J> releases;
    int serial = 0;
    Call call = [this](string op, J kw) {
        if (op == "catalog")
            return catalog_page(kw);
        if (op == "list") {
            J list = arr();
            for (auto &[id, row] : rows)
                list.append(row);
            return obj({{"sessions", list}, {"leased", kw.isMember("_resume_lease")}});
        }
        if (op == "release") {
            releases.push_back(kw);
            leases.erase(str(kw["token"]));
            return obj();
        }
        int id = std::stoi(str(kw["target"]));
        REQUIRE(kw["launch_id"] == rows.at(id)["launch_id"]);
        if (op == "pin") {
            rows[id]["persistent"] = true;
            return obj({{"session", rows[id]}});
        }
        if (op == "attach")
            return attach(id);
        REQUIRE(op == "stop");
        rows.erase(id);
        return obj();
    };
    J attach(int id)
    {
        if (rows.at(id).get("managed", false) == true)
            return obj({{"session", rows.at(id)}, {"token", digest(to_string(++serial)).substr(0, 48)},
                        {"_managed", true}, {"read_only", false}});
        return obj({{"session", rows.at(id)}, {"token", "lease" + to_string(++serial)}});
    }
    J first()
    {
        int id = 0;
        for (auto name : {"one", "work", "three"}) {
            ++id;
            rows[id] = obj({{"id", id},
                            {"name", name},
                            {"program", "term"},
                            {"persistent", true},
                            {"launch_id", string(31, '0') + to_string(id)}});
        }
        rows[2]["wire_name"] = "two";
        return attach(1);
    }
    Tabs window{call, first(), "dev", false};
    ~Window()
    {
        for (const auto &tab : window.tabs)
            leases.erase(str(tab["token"]));
    }
    string offer(int id, bool accepted = true, string host = "dev")
    {
        int pair[2];
        check(socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
        Fd a(pair[0]), b(pair[1]);
        timeout(a, 2);
        send_data(a, dump(arr({host, attach(id)})) + "\n");
        string reply = window.accept_tab(b);
        REQUIRE(packet_data(a, 8, MSG_WAITALL) == (accepted ? "accepted" : "separate"));
        return reply;
    }
    void save() { group("dev", rows[1], arr({identity(rows[1]), identity(rows[2])})); }
};

void tab_tests()
{
    {
        Window w;
        w.rows[2]["managed"] = true;
        w.rows[2]["launch_id"] = "0123456789ab4def8123456789abcdef";
        w.window.window = string(16, 'b');
        w.window.call = [&](string op, J kw) {
            if (op != "present")
                return w.call(op, kw);
            REQUIRE(kw["tokens"] == arr({w.window.tabs.at(1)["token"]}));
            return obj({{"window", w.window.window}});
        };
        auto first = w.offer(2);
        auto old = w.window.tabs.at(1)["token"];
        REQUIRE(first.find("switch\t2\twork\t") == 0 && leases.at(str(old)) < 0);
        REQUIRE(w.offer(2) == first);
        REQUIRE(w.releases.size() == 1 && w.releases[0]["token"] == old && w.releases[0]["reason"] == "close");
        REQUIRE(w.window.displayed == std::set<string>{str(w.window.tabs[1]["token"])});
    }
    {
        Window w;
        auto &row = w.rows[2];
        row["managed"] = true;
        row["launch_id"] = "0123456789ab4def8123456789abcdef";
        row["name"] = "rejected\nlabel";
        auto tab = w.attach(2);
        validate_lease_reply(obj({{"op", "attach"}}), tab, true, false);
        fails([&] { view(w.call, tab, "dev", "", false, {}, {}); }, "invalid session name");
        REQUIRE(w.releases.size() == 1 &&
                w.releases[0] == obj({{"reason", "lost"}, {"token", tab["token"]},
                                      {"session_id", row["id"]}, {"launch_id", row["launch_id"]}}));
    }
    {
        Window w;
        w.rows[2]["managed"] = true;
        w.rows[2]["launch_id"] = "0123456789ab4def8123456789abcdef";
        w.offer(2);
        auto before = w.window.tabs;
        w.rows.erase(1);
        Errors errors;
        for (string field : {"managed", "program", "id", "version", "variant"}) {
            w.rows[2] = before[1]["session"];
            if (field == "managed")
                w.rows[2].removeMember(field);
            else if (field == "program")
                w.rows[2][field] = "nvim";
            else if (field == "id")
                w.rows[2][field] = 4;
            else {
                auto uuid = str(w.rows[2]["launch_id"]);
                uuid[field == "version" ? 12 : 16] = '0';
                w.rows[2]["launch_id"] = uuid;
            }
            fails([&] { w.window.refresh(); });
            REQUIRE(w.window.command("resume\t2") == "retry");
            REQUIRE(w.window.tabs == before && w.window.index == 1 && w.releases.empty());
        }
    }
    {
        Window w;
        w.rows[1]["managed"] = true;
        w.rows[1]["launch_id"] = "0123456789ab4def8123456789abcdef";
        w.window.tabs[0] = w.attach(1);
        for (int id : {2, 3}) {
            w.rows[id]["program"] = "raw";
            w.rows[id]["name"] = id == 2 ? "" : string(2000, 'r');
            w.rows[id].removeMember("wire_name");
        }
        w.rows[2].removeMember("launch_id");
        REQUIRE(w.window.refresh() && w.window.command("resume\t1") == "resume");
        REQUIRE(!w.window.command("running").empty() && w.window.picker_rows[1][1].find("#2") == 0);
        REQUIRE(w.window.tabs.size() == 1 && w.releases.empty());
        REQUIRE(w.window.command("picker\t" + encode({{"accept", "3", "", "", ""}}))
                    .find("switch\t3\t#3\traw\t") == 0);
        REQUIRE(identity(w.window.current()) == identity(w.rows[3]));
        w.rows[2]["name"] = "tab\tname";
        REQUIRE(!w.window.command("tree").empty());
        REQUIRE(w.window.command("accept 2").find("switch\t2\t#2\traw\t") == 0);
        REQUIRE(identity(w.window.current()) == identity(w.rows[2]) && w.window.refresh());
    }
    {
        Window w;
        w.rows[2]["managed"] = true;
        w.rows[2]["launch_id"] = "0123456789ab4def8123456789abcdef";
        w.save();
        w.rows[2]["name"] = "rejected\nlabel";
        Errors errors;
        w.window.restore();
        REQUIRE(w.serial == 1 && w.window.tabs.size() == 1 && w.releases.empty());
        REQUIRE(errors.text() == "n2t: cannot restore tab 2: invalid session name\n");
    }
    {
        Window w;
        w.rows[2]["managed"] = true;
        w.rows[2]["launch_id"] = "0123456789ab4def8123456789abcdef";
        w.rows[2]["name"] = w.rows[1]["name"];
        w.rows[2].removeMember("wire_name");
        REQUIRE(w.offer(2).find("switch\t2\tone\t") == 0);
        Process viewer({"sh", "-c", R"(test "$N2T_VIEW_SESSION_ID" = 2)"});
        REQUIRE(w.window.run("", viewer) == 0);
        REQUIRE(w.window.command("stop\tone").empty() && w.rows.size() == 3);
        REQUIRE(w.window.command("next").find("switch\t1\tone\t") == 0);
        w.window.window = string(16, 'b');
        auto before = w.window.tabs;
        auto valid = w.attach(2);
        auto query = obj({{"op", "attach"}});
        validate_lease_reply(query, valid, true, false);
        for (string field : {"missing", "false", "mode", "read_only", "version", "variant", "id"}) {
            auto tab = valid;
            if (field == "missing")
                tab.removeMember("_managed");
            else if (field == "false")
                tab["_managed"] = false;
            else if (field == "mode")
                tab.removeMember("read_only");
            else if (field == "read_only")
                tab["read_only"] = 1;
            else if (field == "id")
                tab["session"]["id"] = 4;
            else {
                auto uuid = str(tab["session"]["launch_id"]);
                uuid[field == "version" ? 12 : 16] = '0';
                tab["session"]["launch_id"] = uuid;
            }
            if (field != "id")
                fails([&] { validate_lease_reply(query, tab, true, false); });
            int pair[2];
            check(n2t_socketpair(SOCK_STREAM, pair, false));
            Fd sender(pair[0]), receiver(pair[1]);
            send_data(sender, dump(arr({"dev", tab})) + "\n");
            REQUIRE(w.window.accept_tab(receiver).empty());
            REQUIRE(!readable(sender) || packet_data(sender, 8, MSG_WAITALL) == "separate");
            REQUIRE(w.window.tabs == before && w.window.index == 0 && w.releases.empty());
        }
        w.window.window.clear();
        REQUIRE(w.window.command("stop\t1").find("switch\t2\tone\t") == 0);
        REQUIRE(!w.rows.count(1) && w.rows.count(2));
    }
    {
        Window w;
        auto reject = [&](J tab) {
            int pair[2];
            check(n2t_socketpair(SOCK_STREAM, pair, false));
            Fd sender(pair[0]), receiver(pair[1]);
            send_data(sender, dump(arr({w.window.host, tab})) + "\n");
            REQUIRE(w.window.accept_tab(receiver).empty());
            REQUIRE(w.window.tabs.size() == 1 && w.releases.empty());
        };
        auto tab = w.attach(2);
        for (J marker : {J(1), J(0), J(true), J("1"), J()}) {
            tab["_ssh_lease"] = marker;
            reject(tab);
        }
        for (auto field : {"persistent", "launch_id", "id"}) {
            tab = w.attach(2);
            tab["session"][field] = 0;
            reject(tab);
        }
        w.window.host.clear();
        reject(w.attach(2));
        w.rows[2]["managed"] = true;
        w.rows[2]["launch_id"] = "0123456789ab4def8123456789abcdef";
        reject(w.attach(2));
        w.rows[3]["program"] = "raw";
        w.rows[3].removeMember("launch_id");
        REQUIRE(!w.offer(3, true, "").empty());
    }
    {
        Window w;
        auto viewer = local_viewer("tui");
        fails([&] { view(w.call, w.attach(2), "dev", "", false, {}, viewer, str(w.rows[2]["launch_id"])); },
              "requires a desktop viewer");
        REQUIRE(w.releases.size() == 1 && w.releases[0]["reason"] == "lost");
    }
    {
        Window w;
        w.rows[3]["program"] = "raw";
        w.rows[3].removeMember("launch_id");
        w.offer(2);
        w.window.command("tree");
        w.window.command("left 2");
        REQUIRE(w.window.index == 0 && w.window.current()["id"] == 2);
        REQUIRE(w.window.picker_rows[0][0] == "2" && w.releases.empty());
        w.window.command("right 2");
        w.window.command("down 2");
        REQUIRE(w.window.tabs.size() == 1 && w.window.current()["id"] == 1);
        REQUIRE(w.releases.size() == 1 && w.releases[0]["reason"] == "detach");
        w.window.command("up 2");
        REQUIRE(w.window.tabs.size() == 2 && w.window.current()["id"] == 1);
        w.window.command("detach 2");
        REQUIRE(w.window.tabs.size() == 1 && w.releases.size() == 2);
        w.window.command("tree close");
        REQUIRE(w.window.command("detach\ttwo").empty() && w.window.tabs.size() == 1);
        REQUIRE(w.window.command("detach\tone") == "quit" && w.releases.back()["reason"] == "detach");
    }
    {
        Window w;
        group("dev", w.rows[2], arr({identity(w.rows[2]), identity(w.rows[3])}));
        w.window.command("tree");
        w.window.command("right 2");
        REQUIRE(group("dev", w.rows[2])[0] == identity(w.rows[3]));
        w.window.command("up 3");
        REQUIRE(w.window.tabs.size() == 2 && group("dev", w.rows[3]).empty());
        w.window.readonly = true;
        w.window.command("detach 3");
        w.window.command("right 3");
        REQUIRE(w.window.tabs[0]["session"]["id"] == 3 && w.releases.empty());
        w.window.readonly = false;
        w.rows[3]["launch_id"] = string(32, 'a');
        w.window.command("down 3");
        REQUIRE(w.window.tabs.size() == 1 && w.releases.back()["reason"] == "close");
    }
    {
        Window w;
        auto saved = arr({identity(w.rows[2]), identity(w.rows[3])});
        group("dev", w.rows[2], saved);
        w.rows[4] = w.rows[1];
        w.rows[4]["id"] = 4;
        w.rows[4]["launch_id"] = string(32, '4');
        w.rows[4]["name"] = "temporary";
        w.rows[4]["persistent"] = false;
        w.window.call = [&](string op, J kw) {
            if (op == "pin") return obj({{"session", w.rows[4]}});
            return w.call(op, kw);
        };
        Errors errors;
        w.window.command("tree");
        w.window.command("up 4");
        REQUIRE(group("dev", w.rows[2]) == saved && group("dev", w.rows[4]).empty());
        REQUIRE(w.window.tree_data.find("could not pin session") != string::npos);
    }
    for (string mode : {"all", "tree"}) {
        Window w;
        auto packet = w.window.command(mode);
        REQUIRE(packet.rfind(mode + "\t", 0) == 0);
        w.window.tree_data.clear();
        w.window.call = [](string, J) -> J { throw runtime_error("offline"); };
        Errors errors;
        REQUIRE(w.window.command(mode == "tree" ? "tree close" : "picker close") == packet);
        REQUIRE(!w.window.tree_data.empty());
    }
    {
        Window w;
        w.window.readonly = true;
        REQUIRE(w.window.command("resume\t1") == "resume");
        REQUIRE(w.window.command("resume\t2") == "gone");
        w.rows[1]["launch_id"] = string(32, 'a');
        REQUIRE(w.window.command("resume\t1") == "gone");
        w.window.call = [](string, J) -> J { throw runtime_error("offline"); };
        Errors errors;
        REQUIRE(w.window.command("resume\t1") == "retry");
        REQUIRE(w.window.readonly && w.serial == 1 && w.releases.empty());
    }
    {
        Window w;
        w.offer(2);
        auto before = w.window.tabs;
        auto invalid = w.rows[2], incomplete = w.rows[3];
        invalid["name"] = "bad\nname";
        incomplete.removeMember("launch_id");
        auto duplicate_id = w.rows[3], duplicate_launch = w.rows[3];
        duplicate_id["id"] = w.rows[2]["id"];
        duplicate_launch["launch_id"] = w.rows[2]["launch_id"];
        Errors errors;
        J response;
        w.window.call = [&](string op, J kw) {
            return op == "list" ? response : w.call(op, kw);
        };
        for (auto rows : {J(), obj(), J(""), arr({invalid}), arr({w.rows[2], incomplete}),
                          arr({w.rows[2], duplicate_launch}), arr({w.rows[2], duplicate_id})}) {
            response = obj({{"sessions", rows}});
            fails([&] { w.window.refresh(); });
            REQUIRE(w.window.command("resume\t2") == "retry");
            REQUIRE(w.window.tabs == before && w.window.index == 1 && w.releases.empty());
        }
        response = obj();
        fails([&] { w.window.refresh(); });
        REQUIRE(w.window.command("resume\t2") == "retry");
        REQUIRE(w.window.tabs == before && w.window.index == 1 && w.releases.empty());
        response["sessions"] = arr({w.rows[2]});
        w.window.tabs[1]["_managed"] = true;
        REQUIRE(w.window.command("resume\t2") == "retry");
        response["leased"] = false;
        REQUIRE(w.window.command("resume\t2") == "gone");
        response = obj({{"sessions", arr()}});
        REQUIRE(w.window.command("resume\t2") == "gone");
        REQUIRE(!w.window.refresh() && w.window.tabs.empty() && w.window.index == 0);
        REQUIRE(w.releases.size() == 2 && w.releases[0]["reason"] == "close");
    }
    {
        Window w;
        w.offer(2);
        int checks = 0;
        w.window.call = [&](string op, J kw) -> J {
            if (op == "list" && kw["_resume"] == true)
                ++checks;
            throw runtime_error("offline");
        };
        Errors errors;
        REQUIRE(w.window.command("1").empty() && w.window.command("tree").empty());
        REQUIRE(checks == 2 && w.window.index == 1 && w.releases.empty());
    }
    {
        Window w;
        w.rows[2]["program"] = "nvim";
        REQUIRE(w.offer(2) == "switch\t2\twork\tnvim\t0\tC-Space\t1 one ◆ | \t2 work ◆\t");
        REQUIRE(w.releases.empty());
        REQUIRE(w.offer(2) == "label\t1 one ◆ | \t2 work ◆\t");
        REQUIRE(w.releases.size() == 1);
        REQUIRE(w.window.command("next") == "switch\t1\tone\tterm\t0\tC-Space\t\t1 one ◆\t | 2 work ◆");
        REQUIRE(w.window.command("prev").find("\t2 work ◆\t") != string::npos);
        REQUIRE(w.window.command("1").find("\t1 one ◆\t") != string::npos);
        REQUIRE(w.window.command("stop\n").empty() && w.window.command("stop").empty() && w.window.command("stop\ttwo").empty());
        REQUIRE(w.window.command("stop\tone") == "switch\t2\twork\tnvim\t0\tC-Space\t\t1 work ◆\t");
        REQUIRE(w.rows.size() == 2 && !w.rows.count(1));
        REQUIRE(w.window.command("ended").empty() && w.window.command("ended\t1").empty());
        REQUIRE(w.window.command("ended\t2") == "quit");
        std::set<string> tokens;
        for (auto &r : w.releases)
            tokens.insert(str(r["token"]));
        REQUIRE(tokens.size() == 3);
    }
    {
        Window w;
        REQUIRE(w.window.command("tree") == "tree\t1 one ◆ | \t2 Overview\t");
        REQUIRE(w.window.tree_data.find("app:") == string::npos);
        w.rows[2]["title"] = "new title";
        REQUIRE(w.window.command("accept 2") == "switch\t2\twork\tterm\t0\tC-Space\t1 one ◆ | \t2 work ◆\t");
        REQUIRE(w.serial == 2);
        w.window.command("tree");
        w.rows[1]["viewers"] = 2;
        REQUIRE(w.window.command("accept 1").find("\t1 one ◆\t") != string::npos);
        REQUIRE(w.serial == 2 && w.releases.empty());
        w.window.command("tree");
        w.rows[3]["launch_id"] = string(32, 'a');
        REQUIRE(w.window.command("stop 3").find("\t3 Overview\t") != string::npos && w.rows.count(3));
        REQUIRE(w.window.command("tree close").find("\t1 one ◆\t") != string::npos);
    }
    for (int first : {0, 1, 2}) {
        Window w;
        int pair[2];
        check(n2t_socketpair(SOCK_STREAM, pair, false));
        Fd sender(pair[0]), receiver(pair[1]);
        check(n2t_socketpair(SOCK_STREAM, pair, false));
        Fd manager(pair[0]), watch(pair[1]);
        auto tab = w.attach(2);
        tab["_ssh_lease"] = 1;
        auto data = dump(arr({"dev", tab})) + "\n";
        int fds[] = {watch, watch};
        alignas(cmsghdr) char control[CMSG_SPACE(sizeof fds)]{};
        iovec io{data.data(), data.size()};
        msghdr msg{};
        msg.msg_iov = &io;
        msg.msg_iovlen = 1;
        msg.msg_control = control;
        msg.msg_controllen = sizeof control;
        auto c = CMSG_FIRSTHDR(&msg);
        c->cmsg_level = SOL_SOCKET;
        c->cmsg_type = SCM_RIGHTS;
        memcpy(CMSG_DATA(c), fds, sizeof fds);
        auto send_rights = [&](size_t count) {
            msg.msg_controllen = CMSG_SPACE(count * sizeof(int));
            c->cmsg_len = CMSG_LEN(count * sizeof(int));
            return sendmsg(sender, &msg, N2T_SEND_FLAGS) == ssize_t(io.iov_len);
        };
        pid_t child = 0;
        if (first == 2)
            REQUIRE(send_rights(2));
        else {
            io.iov_len = 1;
            if (first)
                REQUIRE(send_rights(1));
            else
                send_data(sender, data.substr(0, 1));
            child = check(fork());
            if (!child) {
                // Wait for the first read so the stream cannot coalesce the two fragments.
                for (auto end = now() + 1; readable(receiver) && now() < end;)
                    usleep(1000);
                io = {data.data() + 1, data.size() - 1};
                _exit(send_rights(1) ? 0 : 1);
            }
        }
        watch = Fd();
        auto reply = w.window.accept_tab(receiver);
        if (child)
            REQUIRE(wait_child(child) == 0);
        if (!first) {
            REQUIRE(!reply.empty() && w.window.tabs.size() == 2 && !readable(manager));
            REQUIRE(packet_data(sender, 8, MSG_WAITALL) == "accepted" && leases.erase("lease2"));
        } else
            REQUIRE(reply.empty() && w.window.tabs.size() == 1 && !readable(sender));
        REQUIRE(readable(manager, 1000) && packet_data(manager, 1).empty());
    }
    {
        Window w;
        REQUIRE(w.offer(2, false, "elsewhere").empty());
        leases["busy"] = Fd(check(open("/dev/null", O_RDONLY | O_CLOEXEC)));
        for (auto token : {"", "lease1", "busy"}) {
            int pair[2];
            check(n2t_socketpair(SOCK_STREAM, pair, false));
            Fd sender(pair[0]), receiver(pair[1]);
            auto tab = w.attach(2);
            tab["token"] = token;
            send_data(sender, dump(arr({"dev", tab})) + "\n");
            REQUIRE(w.window.accept_tab(receiver).empty());
            REQUIRE(packet_data(sender, 8, MSG_WAITALL) == "separate");
        }
        REQUIRE(leases.erase("busy") == 1 && w.window.tabs.size() == 1 && w.releases.empty());
        w.window.readonly = true;
        REQUIRE(w.offer(2, false).empty() && w.window.command("stop\tone").empty() && w.releases.empty());
        w.window.command("tree");
        REQUIRE(w.window.command("accept 2") == "switch\t2\twork\tterm\t1\tC-Space\t1 one ◆ | \t2 work ◆\t");
        REQUIRE(w.window.command("stop\ttwo").empty());
        w.rows[2]["program"] = "térm";
        fails([&] { validate(w.rows[2]); });
        w.rows[2]["program"] = "term\tbad";
        fails([&] { validate(w.rows[2]); });
    }
    {
        Window w;
        w.offer(2);
        w.offer(3);
        w.rows.erase(1);
        REQUIRE(w.window.command("next") == "switch\t2\twork\tterm\t0\tC-Space\t\t1 work ◆\t | 2 three ◆");
    }
    {
        Window w;
        w.offer(2);
        w.save();
        w.rows[1]["launch_id"] = string(32, 'a');
        REQUIRE(w.offer(1, false).empty() && group("dev", w.rows[1]).empty());
        Tabs restored(w.call, w.attach(2), "dev", false);
        restored.restore();
        REQUIRE(restored.packet(false) == "label\t\t1 work ◆\t" &&
                w.window.command("next") == "label\t\t1 work ◆\t");
        REQUIRE(w.releases.size() == 1 && w.releases[0]["token"] == "lease1" &&
                w.releases[0]["reason"] == "close");
    }
    {
        Window w;
        string path = w.box.root / "tabs";
        auto listener = listen_on(path, SOCK_STREAM);
        set("N2T_TAB_SOCKET", path);
        w.offer(2);
        w.window.publish_window(path);
        struct stat st{};
        check(stat((path + ".json").c_str(), &st));
        REQUIRE((st.st_mode & 0777) == 0600);
        REQUIRE(dump(read_private(path + ".json", limit)).find("lease") == string::npos);
        w.rows[2]["name"] = "renamed";
        auto live = arr({w.rows[3], w.rows[2], w.rows[1]});
        REQUIRE(window_members(live, "dev") == arr({w.rows[1], w.rows[2]}) &&
                window_members(live, "other") == arr());
        live[2]["launch_id"] = "new";
        REQUIRE(window_members(live, "dev") == arr({w.rows[2]}));
        check(chmod((path + ".json").c_str(), 0644));
        REQUIRE(window_members(live, "dev") == arr());
    }
    {
        Window w;
        Tabs detached(w.call, w.attach(1), "dev", false);
        detached.tabs.push_back(w.attach(2));
        detached.tabs.push_back(w.attach(3));
        detached.finish("detach");
        REQUIRE(w.releases.size() == 3);
        for (auto &r : w.releases)
            REQUIRE(r["reason"] == "detach");
        REQUIRE(w.releases[0]["context"] == "dev" && !w.releases[1].isMember("context"));
        w.rows[3]["name"] = "replacement";
        Tabs first(w.call, w.attach(2), "dev", false);
        first.restore();
        w.window.restore();
        REQUIRE(first.packet(false) == "label\t1 one ◆ | \t2 work ◆\t");
        REQUIRE(w.window.packet(false) == "label\t\t1 one ◆\t | 2 work ◆");
        for (auto &a : first.tabs)
            for (auto &b : w.window.tabs)
                REQUIRE(a["token"] != b["token"]);
        REQUIRE(group("elsewhere", w.rows[1]).empty());
    }
    {
        Window w;
        w.rows[2]["name"] = "猫 [a] | [b]";
        w.offer(2);
        REQUIRE(w.window.packet(false) == "label\t1 one ◆ | \t2 猫 [a] | [b] ◆\t");
        w.window.index = 0;
        REQUIRE(w.window.packet(false) == "label\t\t1 one ◆\t | 2 猫 [a] | [b] ◆");
        string full = string(63, 'a') + "e\u0301";
        w.window.tabs[1]["session"]["name"] = full + "猫";
        REQUIRE(w.window.packet(false) == "label\t\t1 one ◆\t | 2 " + full + " ◆");
    }
    {
        Window w;
        string name = "ba";
        for (int i = 0; i < 899; i++)
            name += "\u0301";
        w.rows[3]["name"] = name;
        w.rows[3]["wire_name"] = "three";
        w.rows[3]["program"] = string(1800, 'x');
        auto reply = w.offer(3);
        REQUIRE(reply.size() <= 4096);
        REQUIRE(reply.find("switch\t3\t" + name + "\t") == 0);
        REQUIRE(reply.find("\t2 b ◆\t") != string::npos);
    }
    {
        Window w;
        string name;
        for (int i = 0; i < 100; i++)
            name += "猫";
        for (int i = 2; i < 100; i++) {
            w.rows[i] = w.rows[1];
            w.rows[i]["id"] = i;
            w.rows[i]["name"] = name;
            w.window.tabs.push_back(w.attach(i));
        }
        w.window.index = 50;
        auto packet = w.window.packet(true);
        REQUIRE(packet.size() <= 4096 && packet.find("\t51 ") != string::npos);
        std::replace(packet.begin(), packet.end(), '\t', ' ');
        REQUIRE(printable(packet));
        w.rows[1]["name"] = "bad\tfield";
        fails([&] { validate(w.rows[1]); });
    }
    {
        Window w;
        string path = w.box.root / "tabs";
        auto listener = listen_on(path, SOCK_STREAM);
        set("N2T_TAB_SOCKET", path);
        int pair[2];
        check(socketpair(AF_UNIX, SOCK_STREAM, 0, pair));
        Fd manager(pair[0]), watch(pair[1]);
        auto tab = w.attach(2);
        auto viewer = local_viewer("sdl");
        auto child = check(fork());
        if (!child) {
            leases["lease2"] = std::move(watch);
            int status = view(w.call, tab, "dev", "M-a", false, {}, viewer);
            _exit(status == 0 && w.releases.empty() && leases.empty() ? 0 : 1);
        }
        watch = Fd();
        REQUIRE(readable(listener, 3000));
        Fd peer(check(accept(listener, nullptr, nullptr)));
        REQUIRE(w.window.accept_tab(peer) == "switch\t2\twork\tterm\t0\tM-a\t1 one ◆ | \t2 work ◆\t");
        REQUIRE(wait_child(child) == 0 && leases.count("lease2") && !readable(manager));
        int flags = fcntl(leases.at("lease2"), F_GETFD);
        REQUIRE(flags >= 0 && (flags & FD_CLOEXEC));
        leases.clear();
        REQUIRE(readable(manager, 1000) && packet_data(manager, 1).empty());
        viewer["revision"] = "stale";
        fails([&] { view(w.call, w.attach(2), "dev", "", true, {}, viewer); }, "viewer changed");
        REQUIRE(w.releases.size() == 1 && w.releases[0]["reason"] == "lost" &&
                w.releases[0]["token"] == "lease3");
    }
}

string reply(string action, string key = "", string name = "", string path = "", string extra = "")
{
    return encode({{action, key, name, path, extra}});
}
void tab_policy_test()
{
    Window w;
    w.window.cfg = defaults();
    int launches = 0, toggles = 0;
    w.window.call = [&](string op, J kw) {
        if (op == "launch") {
            ++launches;
            REQUIRE(kw["program"] == "term");
            return w.attach(2);
        }
        if (op == "toggle")
            ++toggles;
        return w.call(op, kw);
    };
    auto select = [&](string action, string key, string options = "") {
        return w.window.command("picker\t" + reply(action, key, "", "", options));
    };
    REQUIRE(w.window.command("all") == "all\t1 one ◆ | \t2 All\t");
    const string work = "switch\t2\twork\tterm\t1\tC-b\t1 one ◆ | \t2 work ◆\t";
    REQUIRE(select("accept", "app:term", "--read-only --prefix=C-b") == work);
    REQUIRE(w.window.tabs.size() == 2 && launches == 1);
    REQUIRE(w.window.command("stop\ttwo").empty() && w.window.command("toggle\ttwo").empty());
    REQUIRE(toggles == 0);
    {
        Errors errors;
        w.window.command("all");
        select("accept", "app:term");
        select("stop", "1");
    }
    REQUIRE(launches == 1 && w.rows.count(1));
    REQUIRE(select("accept", "3") == "switch\t3\tthree\tterm\t1\tC-b\t"
                                     "1 one ◆ | 2 work ◆ | \t3 three ◆\t");
    w.window.command("running");
    w.rows.erase(3);
    REQUIRE(w.window.command("picker close") == work);
    REQUIRE(w.window.command("1") == "switch\t1\tone\tterm\t0\tC-Space\t\t1 one ◆\t | 2 work ◆");
    REQUIRE(w.window.command("2") == work);
    auto releases_before = w.releases.size();
    w.window.finish("detach");
    REQUIRE(w.releases.size() > releases_before);
    const auto &active = w.releases.back();
    REQUIRE(active["reason"] == "close" && active["prefix"] == "C-b" &&
            active["read_only"] == true);
}
void picker_tests()
{
    Sandbox box;
    REQUIRE(request("", "list", obj()) == obj({{"sessions", arr()}}));
    REQUIRE(request("", "status", obj()) == obj({{"running", false}}));
    fails([] { request("", "stop", obj({{"target", "1"}})); }, "no managed session");
    REQUIRE(!fs::exists(directory("manager") + "/control"));
    J rows = arr();
    for (int i = 1; i <= 5; i++)
        rows.append(obj({{"id", i},
                         {"name", "tab" + to_string(i)},
                         {"program", "term"},
                         {"persistent", i != 2},
                         {"launch_id", to_string(i)}}));
    rows[0]["title"] = "café";
    REQUIRE(snapshot(arr(), "", "tree").empty());
    group("", rows[4], arr({identity(rows[4]), identity(rows[2])}));
    set("N2T_TABS", R"(["stale","tab4","tab1","tab4"])");
    auto tree = snapshot(rows, "", "tree");
    Args keys, labels;
    for (auto &row : tree) {
        keys.push_back(row[0]);
        labels.push_back(row[3]);
    }
    REQUIRE(keys == Args({"4", "1", "5", "3", "2"}));
    REQUIRE(labels == Args({"This window", "This window", "Saved  ·  tab5", "Saved  ·  tab5",
                            "Other sessions"}));
    REQUIRE(tree[1][1] == "tab1  ·  café" && tree[4][2].find("Temporary") != string::npos);
    unsetenv("N2T_TABS");
    J params;
    Args calls;
    bool gone = false;
    string prefix, viewer_host;
    bool readonly = true;
    string folder = "/home/dev/my project";
    Call call = [&](string op, J kw) {
        if(op=="catalog")
            return catalog_page(kw);
        calls.push_back(op + kw.get("target", "").asString());
        params = kw;
        if(op=="launch") {
            REQUIRE(params["revision"].isString());
            params.removeMember("revision");
        }
        if (op == "folders") {
            auto row = obj({{"path", folder}, {"label", "~/my project"}});
            return obj({{"folders", arr({row})}});
        }
        if (gone && op == "attach")
            throw runtime_error("gone");
        return obj({{"sessions", rows}});
    };
    Viewer viewer = [&](Call, J, string h, string p, bool ro) {
        prefix = p;
        viewer_host = h;
        readonly = ro;
        return 0;
    };
    string input;
    auto cfg = defaults();
    auto run = [&](Args replies, string host = "", string mode = "all") {
        calls.clear();
        for (auto &response : replies) {
            auto apps = installed();
            auto choices = mode == "folders"
                               ? folder_rows(call, cfg)
                               : snapshot(call("list", obj())["sessions"], host, mode, {}, apps);
            input = encode(choices);
            auto fields = selection(response, choices);
            if (fields.empty())
                return;
            try {
                if (execute_selection(fields, call, host, mode, "C-b", cfg, viewer, apps))
                    return;
            } catch (const exception &e) {
                if (&response == &replies.back())
                    throw runtime_error("picker " + fields[0] + " " + fields[1] + ": " + e.what());
                warn(e.what());
            }
        }
        throw runtime_error("picker ran out of replies");
    };
    run({""}, "dev", "folders");
    REQUIRE(calls == Args({"folders"}) && params == obj({{"roots", cfg["folder_roots"]}}));
    REQUIRE(input == encode({{folder, "~/my project", "", "Folders", "", "", ""}}));
    cfg["folder_roots"] = arr({"~"});
    run({""}, "dev", "folders");
    REQUIRE(params == obj({{"roots", arr({"~"})}}));
    run({reply("accept", folder)}, "", "folders");
    REQUIRE(calls == Args({"folders", "launch"}) && viewer_host.empty() && prefix == "C-b");
    REQUIRE(params["program"] == "term" && params["persistent"] == false &&
            params["folder"] == folder &&
            params["args"] == arr({"--cwd", folder, "--scrollback", "10000"}));
    REQUIRE(params["timeout"] == 30);
    cfg["persistent.term"] = true;
    cfg["timeout"] = 0;
    run({reply("accept", folder)}, "", "folders");
    REQUIRE(params["persistent"] == true && params["timeout"] == 0);
    cfg.removeMember("timeout");
    // A partial destination config inherits remote_persistent from the client.
    fs::create_directory(box.root / "n2t");
    std::ofstream(config_path()) << "return {}";
    cfg["remote_persistent"] = false;
    run({reply("accept", folder)}, "dev", "folders");
    REQUIRE(viewer_host == "dev" && params["persistent"] == false);
    cfg.removeMember("persistent.term");
    cfg["remote_persistent"] = true;
    run({reply("accept", folder)}, "dev", "folders");
    REQUIRE(params["persistent"] == true);
    fs::remove(config_path());
    run({reply("accept", "app:nvim", " work ", "~/a b", "\"$(literal)\" --temporary")}, "dev",
        "running");
    REQUIRE(calls == Args({"list", "launch"}) && viewer_host == "dev");
    REQUIRE(params == obj({{"program", "nvim"},
                           {"grid", grid(cfg)},
                           {"name", "work"},
                           {"args", arr({"~/a b", "$(literal)"})},
                           {"persistent", false},
                           {"timeout", 30},
                           {"detached", false}}));
    std::istringstream in(input);
    Args fields;
    for (string s; std::getline(in, s, '\0');)
        fields.push_back(s);
    REQUIRE(fields.at(1) == "tab1  ·  café  ·  ◆ term" &&
            fields.at(2).find("Pinned term 1 Terminal") != string::npos);
    REQUIRE(
        fields.size() >= 42 && fields[40].rfind("dir\tWorking directory", 0) == 0 &&
        fields[41].empty() &&
        Args(fields.begin() + 35, fields.begin() + 40) ==
            Args({"app:term", "Terminal", "Applications term app:term", "Applications", "term"}));
    cfg["term.scrollback"] = "10000";
    for (string host : {"", "original"}) {
        run({reply("accept", "app:term", "", "--host=dev", "--width 80")}, host);
        REQUIRE(viewer_host == host);
        REQUIRE(params == obj({{"program", "term"},
                               {"grid", grid(cfg)},
                               {"name", J()},
                               {"args", arr({"--cwd", "./--host=dev", "--width", "80",
                                             "--scrollback", "10000"})},
                               {"persistent", !host.empty()},
                               {"timeout", 30},
                               {"detached", false}}));
    }
    run({encode({{"accept", "app:image", "", "", "", "猫/冬 1.png", "800", "", "", "1", ""}})});
    REQUIRE(params["args"] == arr({"--file", "猫/冬 1.png", "--width", "800", "--no-shm"}));
    run({encode(
        {{"accept", "app:nvim", "", "", "'two files'", "first", "", "", "", "", "", "", "", "1"}})});
    REQUIRE(params["args"] == arr({"--no-cwd-sync", "first", "two files"}));
    REQUIRE(launch_args("term", "~/a", "", "work", "") ==
            Args({"term", "--name", "work", "--persistent", box.root / "a"}));
    for (const auto &row : installed()) {
        if (row["descriptor"]["roles"][0] != "app")
            continue;
        auto id = str(row["id"]);
        REQUIRE(launch_args(id, "", "", "", "") == Args({id}));
        if (id == "wl" || id == "x11") {
            fails([&] { Options({id}); }, "missing required command");
            REQUIRE(Options({id, "foot", "-e", "sh"}).plugin_args(obj()) ==
                    arr({"--", "foot", "-e", "sh"}));
            REQUIRE(Options({id, "--", "foot"}).plugin_args(obj()) == arr({"foot"}));
        } else
            REQUIRE(Options({id}).plugin_args(obj()) == arr());
    }
    fails([] { launch_args("term", "", "'", "", ""); });
    REQUIRE(launch_args("pdf", "", "--file \"a b\"", "", "") == Args({"pdf", "--file", "a b"}));
    run({reply("refresh"), reply("toggle", "1"), reply("stop", "2"), reply("accept", "3")});
    REQUIRE(calls == Args({"list", "list", "toggle1", "list", "stop2", "list", "attach3"}));
    REQUIRE(viewer_host.empty() && prefix == "C-b" && !readonly);
    {
        Errors errors;
        gone = true;
        run({reply("accept", "1"), reply("accept", "app:term", "", "", "--bad"),
             reply("accept", "app:term", "", "", "--host=dev"), ""});
        REQUIRE(errors.text().find("gone") != string::npos);
        REQUIRE(calls == Args({"list", "attach1", "list", "list", "list"}));
    }
    for (const auto &[response, diagnostic] : vector<std::pair<string, string>>{
             {reply("stop", "app:term"), "Invalid picker action"},
             {reply("stop", "99"), "Unknown picker selection"},
             {reply("shutdown", "1"), "Invalid picker action"},
             {reply("pair", "1"), "Invalid picker action"},
             {reply("accept", "app:shutdown"), "Unknown picker selection"},
             {encode({{"accept", "app:nvim", "", "", "", "first"}}),
              "picker accept app:nvim: invalid picker form"},
             {string("accept\0", 7), "Invalid picker response"}}) {
        fails([&run, &response = response] { run({response}); }, diagnostic);
        REQUIRE(calls == Args({"list"}));
    }
    auto invalid = rows;
    invalid[0]["id"] = "-1";
    fails([&] { snapshot(invalid, "", "all"); });
    invalid = rows;
    invalid[0]["name"] = string("bad\0field", 9);
    fails([&] { snapshot(invalid, "", "all"); });
    invalid = rows;
    invalid[1]["name"] = "bad\xc3";
    fails([&] { snapshot(invalid, "", "all"); });
    invalid = rows;
    invalid[1]["id"] = 1;
    fails([&] { snapshot(invalid, "", "all"); });
}
} // namespace

static void portable_config(const J &cfg)
{
    REQUIRE(cfg["prefix"] == "C-Space" && cfg["tabs.position"] == "top");
    REQUIRE(cfg.get("tabs.height", "0") == "0");
    REQUIRE(cfg["folder_roots"] == arr({"~/Documents", "~/code", "~/.config", "~/Downloads", "~"}));
    REQUIRE(cfg["timeout"] == 30 && cfg["remote_persistent"] == true);
    REQUIRE(cfg["term.scrollback"] == "10000");
    REQUIRE(!cfg.isMember("window.width") && !cfg.isMember("window.height"));
    REQUIRE(!cfg.isMember("term.cell_w") && !cfg.isMember("term.cell_h"));
    const auto &apps = cfg["apps"];
    REQUIRE(cfg["discover_desktop_apps"] == false &&
            apps.getMemberNames() == Args({"firefox", "gimp", "helium", "kdenlive",
                                          "libreoffice", "mpv", "obsidian", "pavucontrol", "sioyek",
                                          "vlc", "zathura"}));
    auto wl = obj({{"descriptor", parse(config_text(N2T_SOURCE_DIR "/plugins/wl/wl.n2t.json"))}});
    Env vars;
    REQUIRE(apps["kdenlive"]["cmd"] == arr({"kdenlive"}));
    auto kdenlive = launch_arguments(obj({{"recipe", apps["kdenlive"]}}), wl, {}, vars);
    REQUIRE(kdenlive.size() >= 2 && kdenlive[kdenlive.size() - 2] == "--" &&
            kdenlive[kdenlive.size() - 1] == "kdenlive");
}

static void config_subcommand_test()
{
    Sandbox box;
    const auto unconfigured = defaults();
    portable_config(unconfigured);
    auto expected = (box.root / "n2t/cli.lua").string();
    REQUIRE(Process({binary, "config", "path"}).capture() == expected + "\n");
    fails([] { command({"--host", "remote", "config", "path"}); }, "config is local");
    auto tmpl = Process({binary, "config", "default"}).capture();
    REQUIRE(!fs::exists(fs::path(expected).parent_path()));
    REQUIRE(tmpl.find("leader = \"C-Space\"") != string::npos);
    auto commented = [&](const string &example) {
        std::istringstream lines(tmpl);
        for (string line; std::getline(lines, line);) {
            auto first = line.find_first_not_of(" \t");
            if (first != string::npos && line.compare(first, 2, "--") == 0 &&
                line.find(example, first + 2) != string::npos)
                return true;
        }
        return false;
    };
    REQUIRE(commented("cell_w =") && commented("cell_h ="));
    REQUIRE(commented("prime-run") && commented("__EGL_VENDOR_LIBRARY_FILENAMES"));
    REQUIRE(commented("balatro =") && commented("balatro_nvidia =") && commented("balatro_intel ="));
    REQUIRE(commented("window ="));
    REQUIRE(commented("palette = {") && commented("tab_bg = \"#161615\"") &&
            commented("tab_active = \"#262522\"") && commented("cursor = \"#ddc7a1\""));
    REQUIRE(tmpl.find("background_fps") != string::npos);
    REQUIRE(tmpl.find(R"lua(-- local c = require("palette"))lua") != string::npos);
    REQUIRE(tmpl.find("firefox -CreateProfile n2t") != string::npos);
    auto target = box.root / "missing";
    fs::create_directories(box.root / "n2t");
    fs::create_symlink(target, expected);
    fails([] { command({"config", "init"}); }, "config already exists");
    REQUIRE(!fs::exists(target));
    fs::remove(expected);
    fs::create_directory(expected);
    fails([] { command({"config", "init", "--force"}); }, "cannot write");
    REQUIRE(fs::remove(expected));
    REQUIRE(fs::is_empty(box.root / "n2t"));
    REQUIRE(Process({binary, "config", "init"}).capture() == expected + "\n");
    REQUIRE(config_text(expected) == tmpl);
    const auto cfg = defaults();
    REQUIRE(cfg == unconfigured);
    REQUIRE(cfg["term.hide_mouse"] == true);
    REQUIRE(cfg["term.copy_on_select"] == true);
    REQUIRE(cfg["term.font_size"] == to_string(N2T_GUI_DEFAULT_FONT_SIZE));
    REQUIRE(!cfg.isMember("tabs.pin"));
    REQUIRE(cfg["tabs.show_single"] == true && cfg["tabs.indicator_height"] == "2" &&
            cfg["tabs.padding"] == "10");
    REQUIRE(cfg["term.padding"] == "0" && cfg["term.cursor_style"] == "block");
    for (string plugin : {"tabs", "term", "picker", "gui"})
        REQUIRE(cfg[plugin + ".colors"].asString().empty());
    for (char index : string("0123456789abcdef")) {
        auto key = string("theme.base0") + index;
        REQUIRE(cfg[key].asString().size() == 8);
    }
    REQUIRE(cfg["theme.base00"] == "141617ff" && cfg["theme.base05"] == "d4be98ff" &&
            cfg["theme.base06"] == "ddc7a1ff");
    REQUIRE(color_env(cfg) == color_env(unconfigured));
    REQUIRE(grid(cfg) == grid(unconfigured));
    for (string id : {"term", "wl", "x11", "web"}) {
        Env before, after;
        app_env(before, unconfigured, id);
        app_env(after, cfg, id);
        REQUIRE(before == after);
        if (id == "term")
            REQUIRE(before.at("N2T_TERM_COPY_ON_SELECT") == "1");
        else
            REQUIRE(!before.count("N2T_TERM_COPY_ON_SELECT"));
    }
    std::ofstream(expected) << "return { timeout = 42 }";
    fails([] { command({"config", "init"}); }, "config already exists");
    const auto partial = defaults();
    REQUIRE(partial["timeout"] == 42 && partial["prefix"] == "C-Space" && partial["apps"].empty());
    REQUIRE(!partial.isMember("folder_roots") && !partial.isMember("term.scrollback"));
    REQUIRE(partial.get("tabs.position", "bottom") == "bottom" &&
            partial.get("tabs.height", "0") == "0");
    REQUIRE(color_env(partial).at("N2T_THEME").empty() && grid(partial) == grid(unconfigured));
    std::ifstream original(expected);
    REQUIRE(Process({binary, "config", "init", "--force"}).capture() == expected + "\n");
    string line;
    REQUIRE(std::getline(original, line) && line == "return { timeout = 42 }");
    REQUIRE(defaults() == cfg);
    std::ofstream(expected) << R"LUA(return {
  prefix = "C-b", leader = "Ctrl+F1", timeout = 0, background_fps = 7,
  term = { font_path = "DejaVu Sans Mono", font_size = 17, shell = "/my shell",
           cursor_style = "beam", cursor_blink = true, copy_on_select = false, padding = 13 },
  tabs = { show_single = false, indicator_height = 5, padding = 0 },
  apps = {
    game = { cmd = { "game" }, background_fps = 0 },
    music = { cmd = { "music" }, background_fps = false },
  },
}
)LUA";
    auto custom = defaults();
    REQUIRE(custom["prefix"] == "Ctrl+F1" && custom["timeout"] == 0);
    Env vars;
    REQUIRE(custom["term.copy_on_select"] == false);
    REQUIRE(custom["tabs.show_single"] == false && custom["tabs.indicator_height"] == "5" &&
            custom["tabs.padding"] == "0");
    viewer_env(custom);
    REQUIRE(env("N2T_TERM_FONT_PATH") == "DejaVu Sans Mono" && env("N2T_TERM_FONT_SIZE") == "17");
    viewer_env(unconfigured);
    REQUIRE(!getenv("N2T_TERM_FONT_PATH"));
    REQUIRE(env("N2T_TERM_FONT_SIZE", to_string(N2T_GUI_DEFAULT_FONT_SIZE)) ==
            to_string(N2T_GUI_DEFAULT_FONT_SIZE));
    app_env(vars, custom, "term");
    REQUIRE(vars.at("N2T_TERM_FONT_SIZE") == "17");
    REQUIRE(vars.at("N2T_TERM_COPY_ON_SELECT") == "0");
    REQUIRE(vars.at("N2T_TERM_PADDING") == "13");
    REQUIRE(vars["N2T_TERM_SHELL"] == "/my shell" && vars["N2T_TERM_CURSOR_STYLE"] == "beam" &&
            vars["N2T_TERM_CURSOR_BLINK"] == "1");
    app_env(vars, custom, "wl");
    REQUIRE(vars["N2T_BACKGROUND_FPS"] == "7");
    for (auto pin : {"", "*", "•", "é📌"}) {
        std::ofstream(expected) << "return {tabs={pin='" << pin << "'}}";
        REQUIRE(defaults()["tabs.pin"] == pin);
    }
    for (auto style : {"bar", "underline"}) {
        std::ofstream(expected) << "return {term={cursor_style='" << style << "'}}";
        app_env(vars, defaults(), "term");
        REQUIRE(vars.at("N2T_TERM_CURSOR_STYLE") == style);
    }
    for (auto setting : {"term={cursor_blink=1}", "term={shell=''}", "term={cursor_style='circle'}",
                         "term={padding=-1}", "term={padding=0.5}", "tabs={show_single=0}",
                         "tabs={padding=-1}", "tabs={padding=1.5}", "tabs={indicator_height=-1}",
                         "tabs={indicator_height=0.5}",
                         "window={height=0}", "tabs={position='left'}", "tabs={height=-1}",
                         "tabs={pin=false}", "tabs={pin='\\n'}", "tabs={pin='\\255'}",
                         "tabs={pin='\xE0\x80\x80'}", "tabs={pin='\xED\xA0\x80'}",
                         "tabs={pin='\xF4\x90\x80\x80'}", "tabs={pin='\xF0\x9F\x93'}",
                         "tabs={pin=string.rep('x',17)}",
                         "background_fps=61", "timeout=4294967296", "prefix='C-C-x'"}) {
        Errors errors;
        std::ofstream(expected) << "return {" << setting << "}";
        fails(defaults);
    }
    REQUIRE(custom["apps"]["game"]["background_fps"] == "0");
    REQUIRE(custom["apps"]["music"]["background_fps"] == "false");
}

static void config_update_test()
{
    Sandbox box;
    const fs::path path = config_path(), dir = path.parent_path(), backup = path.string() + ".bak";
    const Process update({binary, "config", "update"});
    auto reject = [&](const string &expected = "") {
        string diagnostics;
        try {
            update.capture("", 5, &diagnostics);
        } catch (const ProcessExit &e) {
            REQUIRE(e.status == 1);
            if (diagnostics.empty() || diagnostics.find(expected) == string::npos)
                throw runtime_error("unexpected config update diagnostic: " + diagnostics);
            return;
        }
        throw runtime_error("expected config update failure");
    };
    auto files = [&] {
        std::set<fs::path> result;
        for (auto &entry : fs::directory_iterator(dir))
            result.insert(entry.path());
        return result;
    };
    auto info = [](const fs::path &file) {
        struct stat st{};
        check(lstat(file.c_str(), &st));
        return st;
    };
    auto unchanged = [&](const std::set<fs::path> &expected) {
        const auto before = info(path);
        const auto time = fs::last_write_time(path);
        const auto contents = config_text(path);
        return [&, expected, before, time, contents] {
            const auto st = info(path);
            REQUIRE(st.st_dev == before.st_dev && st.st_ino == before.st_ino &&
                    st.st_mode == before.st_mode && st.st_uid == before.st_uid &&
                    st.st_gid == before.st_gid && fs::last_write_time(path) == time);
            REQUIRE(config_text(path) == contents && files() == expected);
        };
    };
    fs::create_directory(dir);
    reject();
    REQUIRE(fs::is_empty(dir));

    // Probe the same filesystem with scratch files independently of the updater.
    const auto a = dir / "exchange-a", b = dir / "exchange-b";
    std::ofstream(a) << 'a';
    std::ofstream(b) << 'b';
    const int error = -n2t_plat_exchange_files(a.c_str(), b.c_str());
    if (error && error != ENOSYS && error != EINVAL && error != EPERM && error != EOPNOTSUPP)
        throw std::system_error(error, std::generic_category(), "config exchange probe");
    const bool can_exchange = error == 0;
    REQUIRE(config_text(a) == (can_exchange ? "b" : "a"));
    REQUIRE(config_text(b) == (can_exchange ? "a" : "b"));
    REQUIRE(fs::remove(a) && fs::remove(b));
    auto unavailable = [](const fs::path &file) {
        return "atomic config exchange unavailable for " + file.string() +
               ". Merge changes from 'n2t config default' manually.";
    };

    const string original = R"LUA(-- user header
return {
    prefix = 'C-b', -- keep the legacy chord
    timeout = 0, remote_persistent = false, background_fps = false,
    folder_roots = {}, persistent = {}, -- keep these empty
    window = { width = 911 }, -- my width
    tabs = {
        -- keep these tab overrides
        show_single = false, indicator_height = 0, pin = '',
        colors = { fg = '#ABCDEF' }, -- my color
    },
    term = { copy_on_select = false, padding = 0, scrollback = 0 },
    picker = { hosts = {} },
    apps = {
        editor = { cmd = { 'editor', '--new' }, persistent = false, env = { EMPTY = '' } },
    },
}
-- user footer
)LUA";
    std::ofstream(path) << original;
    check(chmod(path.c_str(), 0640));
    {
        Fd lock(check(open(dir.c_str(), O_DIRECTORY | O_CLOEXEC | O_RDONLY)));
        check(flock(lock, LOCK_EX));
        reject("cannot lock " + path.string());
        fails([] { command({"config", "init", "--force"}); }, "cannot lock");
        REQUIRE(config_text(path) == original && files() == std::set<fs::path>{path});
    }
    if (can_exchange) {
        const auto legacy = defaults();
        update.capture("", 5);
        const auto updated = config_text(path);
        const auto cfg = defaults();
        REQUIRE(updated != original && files() == std::set<fs::path>{path, backup});
        REQUIRE(config_text(backup) == original && (info(backup).st_mode & 0777) == 0600);
        REQUIRE((info(path).st_mode & 0777) == 0640);
        for (auto literal : {"-- user header", "-- user footer", "prefix = 'C-b', -- keep the legacy chord",
                             "timeout = 0, remote_persistent = false, background_fps = false,",
                             "folder_roots = {}, persistent = {}, -- keep these empty",
                             "width = 911", "-- my width", "-- keep these tab overrides",
                             "show_single = false, indicator_height = 0, pin = '',",
                             "fg = '#ABCDEF' }, -- my color",
                             "copy_on_select = false, padding = 0, scrollback = 0", "hosts = {}",
                             "cmd = { 'editor', '--new' }", "persistent = false, env = { EMPTY = '' }"})
            REQUIRE(updated.find(literal) != string::npos);
        REQUIRE(cfg["prefix"] == "C-b" && cfg["timeout"] == 0 && cfg["remote_persistent"] == false);
        REQUIRE(cfg["folder_roots"] == arr() && cfg["picker.hosts"] == "");
        REQUIRE(cfg["window.width"] == "911" && !cfg.isMember("window.height"));
        REQUIRE(cfg["tabs.position"] == "bottom" && cfg["tabs.padding"] == "10");
        REQUIRE(cfg["tabs.show_single"] == false && cfg["tabs.indicator_height"] == "0" &&
                cfg["tabs.pin"] == "" && cfg["tabs.colors"] == "fg=abcdefff");
        REQUIRE(cfg["term.copy_on_select"] == false && cfg["term.padding"] == "0" &&
                cfg["term.scrollback"] == "0");
        REQUIRE(cfg["apps"] == legacy["apps"] && cfg["apps"].size() == 1 &&
                cfg["apps"]["editor"]["env"]["EMPTY"] == "");
        REQUIRE(color_env(cfg) == color_env(legacy) && grid(cfg) == grid(legacy));
        for (auto id : {"term", "wl"}) {
            Env before, after;
            app_env(before, legacy, id);
            app_env(after, cfg, id);
            REQUIRE(before == after);
        }
    } else {
        const auto verify = unchanged({path, backup});
        reject(unavailable(path));
        verify();
        REQUIRE(config_text(backup) == original && (info(backup).st_mode & 0777) == 0600);
        std::ofstream(path) << Process({binary, "config", "default"}).capture();
    }

    auto no_write = unchanged({path, backup});
    update.capture("", 5);
    no_write();
    REQUIRE(config_text(backup) == original);

    const string sparse = "return {}\n";
    fs::path next_backup;
    if (can_exchange) {
        std::ofstream(path) << sparse;
        const auto omitted = defaults();
        update.capture("", 5);
        const auto filled = defaults();
        REQUIRE(filled["apps"].empty() && filled["tabs.position"] == "bottom" &&
                filled.get("tabs.height", "0") == "0");
        REQUIRE(filled["folder_roots"] == arr({"~/Documents", "~/code", "~/.config", "~/Downloads", "~/uni", "~"}));
        REQUIRE(!filled.isMember("timeout") && !filled.isMember("remote_persistent"));
        REQUIRE(!filled.isMember("window.width") && !filled.isMember("window.height"));
        REQUIRE(!filled.isMember("term.cell_w") && !filled.isMember("term.cell_h") &&
                !filled.isMember("term.scrollback") && !filled.isMember("term.selection"));
        REQUIRE(color_env(filled) == color_env(omitted) && grid(filled) == grid(omitted));
        REQUIRE(config_text(backup) == original && (info(path).st_mode & 0777) == 0640);
        auto entries = files();
        REQUIRE(entries.erase(path) == 1 && entries.erase(backup) == 1 && entries.size() == 1);
        next_backup = *entries.begin();
        REQUIRE(config_text(next_backup) == sparse && (info(next_backup).st_mode & 0777) == 0600);

        std::ofstream(path) << "return { tabs = { pin = nil } }";
        update.capture("", 5);
        REQUIRE(config_text(path).find("pin = nil") != string::npos);
        REQUIRE(!defaults().isMember("tabs.pin"));
    }

    const auto marker = box.root / "evaluated";
    for (const string &invalid :
         Args{"return { tabs = {", "return { unknown = true }", "return { tabs = { unknown = 1 } }",
              "return { window = { height = 0 } }", "return { apps = { editor = { cmd = {} } } }",
              "return { folder_roots = { 'relative/path' } }",
              "return { timeout = 10 + 20 }", "return require('settings')",
              "local f = assert(io.open(" + dump(marker.string()) + ", 'w')); f:close(); return {}"}) {
        std::ofstream(path) << invalid;
        auto verify = unchanged(files());
        reject();
        verify();
        REQUIRE(!fs::exists(marker));
    }

    fs::remove(path);
    const auto target = dir / "real.lua";
    for (bool dangling : {false, true}) {
        if (!dangling)
            std::ofstream(target) << sparse;
        fs::create_symlink(target, path);
        const auto before = files();
        const auto inode = info(path).st_ino;
        reject();
        REQUIRE(files() == before && info(path).st_ino == inode && fs::read_symlink(path) == target);
        if (dangling)
            REQUIRE(!fs::exists(target));
        else
            REQUIRE(config_text(target) == sparse);
        fs::remove(path);
        if (!dangling)
            fs::remove(target);
    }
    REQUIRE(config_text(backup) == original);
    if (!next_backup.empty())
        REQUIRE(config_text(next_backup) == sparse);
    const auto concurrent = dir / "concurrent.lua";
    std::ofstream(concurrent) << sparse;
    const fs::path concurrent_backup = concurrent.string() + ".bak";
    auto expected = files();
    expected.insert(concurrent_backup);
    string diagnostic;
    try {
        update_config(concurrent, [](const string &current) {
            std::ofstream(current + ".edit") << "return {timeout=42}\n";
            fs::rename(current + ".edit", current);
        });
    } catch (const runtime_error &e) {
        diagnostic = e.what();
    }
    if (can_exchange) {
        const string marker_text = ". Displaced config retained at ";
        auto pos = diagnostic.find(marker_text);
        REQUIRE(pos != string::npos);
        fs::path displaced = diagnostic.substr(pos + marker_text.size());
        REQUIRE(displaced.parent_path() == dir && expected.insert(displaced).second);
        REQUIRE(config_text(displaced) == "return {timeout=42}\n");
    } else {
        REQUIRE(diagnostic == unavailable(concurrent));
        REQUIRE(config_text(concurrent) == "return {timeout=42}\n");
    }
    REQUIRE(files() == expected && config_text(backup) == original);
    REQUIRE(config_text(concurrent_backup) == sparse && (info(concurrent_backup).st_mode & 0777) == 0600);
}

int main(int argc, char **argv)
{
    try {
        init_locale();
        std::error_code ec;
        self = executable_path(argv[0], ec);
        REQUIRE(!ec && self.is_absolute());
        signal(SIGPIPE, SIG_IGN);
        Args args(argv + 1, argv + argc);
        auto name = fs::path(argv[0]).filename();
#ifdef __linux__
        if (args == Args{"capabilities", "--json"}) {
            binary = self;
            return command(args);
        }
        if (args == Args{"--check-video"}) {
            if (!n2t_video_available()) {
                std::cout << "missing\n";
                return 0;
            }
            auto video = n2t_video_start();
            REQUIRE(video);
            unsigned char pixels[128 * 96 * 4];
            memset(pixels, 255, sizeof pixels);
            REQUIRE(!n2t_video_encode(video, 128, 96, N2T_PIXEL_FORMAT_RGBA8, pixels, sizeof pixels));
            const void *packet;
            size_t bytes;
            int rc;
            while (!(rc = n2t_video_finish(video, &packet, &bytes)))
                readable(n2t_video_fd(video), 100);
            REQUIRE(rc == 1 && bytes && n2t_video_is_idr(video));
            n2t_video_stop(video);
            std::cout << "working\n";
            return 0;
        }
#endif
        if (args == Args{"--capture-duplex"}) {
            std::cerr << string(256 * 1024, 'e');
            std::cout << string(512 * 1024, 'o') << std::flush;
            std::cout << std::cin.rdbuf();
            return 0;
        }
        if (args == Args{"--check-missing-logger"}) {
            struct stat err{}, null{};
            REQUIRE(!fstat(STDERR_FILENO, &err) && !stat("/dev/null", &null));
            REQUIRE(err.st_dev == null.st_dev && err.st_ino == null.st_ino);
            REQUIRE(waitpid(-1, nullptr, WNOHANG) == -1 && errno == ECHILD);
            return 0;
        }
        if (name == "check-viewer") {
            // FreeBSD fdescfs can give /dev/fd/N its own inode. Compare the opened script.
            struct stat actual{}, expected{};
            REQUIRE(argc == 2 && !fstat(STDIN_FILENO, &actual) && !stat(argv[1], &expected));
            REQUIRE(actual.st_dev == expected.st_dev && actual.st_ino == expected.st_ino);
            std::cout << argv[1] << '\n';
            return 0;
        }
        if (name == "ssh")
            return ssh(args);
        if (name == "n2t-sdl")
            return gui(args);
        if (name == "n2t-term")
            return failed_term(args);
        bool desktop_stdio_only = argc == 4 && args.back() == "--desktop-stdio-only";
        REQUIRE(argc == 3 || desktop_stdio_only);
        binary = fs::canonical(args.front()) / "n2t";
        if (args.back() == "--config-only") {
            config_subcommand_test();
            std::cout << "Native CLI config default and init tests passed\n";
            config_update_test();
            std::cout << "Native CLI config update tests passed\n";
            return 0;
        }
        if (!desktop_stdio_only) {
            Process child({self, "--capture-duplex"});
            child.capture_limit = limit;
            string input(512 * 1024, 'i'), errors;
            REQUIRE(child.capture(input, 5, &errors) == string(512 * 1024, 'o') + input);
            REQUIRE(errors == string(64 * 1024, 'e'));
        }
        // A build under /tmp cannot itself be a trusted development root.
        string pattern = env("HOME") + "/.n2t-test-XXXXXX";
        REQUIRE(mkdtemp(pattern.data()));
        struct Fixtures {
            fs::path path;
            ~Fixtures()
            {
                std::error_code ec;
                fs::remove_all(path, ec);
            }
        } fixtures{pattern};
        if (!desktop_stdio_only) {
            automation_arguments();
            report(fixtures.path / "report");
        }
        auto plugins = fixtures.path / "plugins", remote_plugins = fixtures.path / "remote";
        fs::copy(binary.parent_path() / "plugins", plugins, fs::copy_options::recursive);
        fs::copy_file(binary.parent_path() / "n2t-commands", plugins / "n2t-commands",
                      fs::copy_options::overwrite_existing);
        fs::copy_file(self, plugins / "n2t-sdl", fs::copy_options::overwrite_existing);
#ifdef __APPLE__
        auto vt = fs::path("ghostty-vt/lib/libghostty-vt.1.dylib");
#else
        auto vt = fs::path("ghostty-vt/lib/libghostty-vt.so.1");
#endif
        fs::create_directories(fixtures.path / vt.parent_path());
        fs::copy_file(args[1], fixtures.path / vt);
        set("N2T_PLUGIN_PATH", plugins);
        unsetenv("XDG_DATA_HOME");
        if (desktop_stdio_only) {
            desktop_stdio_test();
            std::cout << "Native CLI desktop stdio tests passed\n";
            return 0;
        }
        fs::create_directory(remote_plugins);
        for (auto name : {"board.n2t.json", "n2t-board", "term.n2t.json", "tabs.n2t.json", "n2t-tabs",
                          "commands.n2t.json", "n2t-commands", "n2t-term",
                          "default-picker.n2t.json", "n2t-default-picker"})
            fs::copy_file(plugins / name, remote_plugins / name);
        set("REMOTE_PLUGINS", remote_plugins);
        discovery(fixtures.path);
        arguments();
        automation_test();
        management_handoff_test();
        remote(false);
        fs::copy_file(self, remote_plugins / "n2t-term", fs::copy_options::overwrite_existing);
        remote(true);
        plugin_logging_test();
        startup_tests();
        bridge_signal_test();
        live_config_test();
        manual_config_reload_test();
        rejected_ssh_replies();
        management_tests();
        desktop_stdio_test();
        desktop_test();
        folder_tests();
        tab_tests();
        tab_policy_test();
        picker_tests();
        favorite_apps(plugins);
        config_subcommand_test();
        config_update_test();
        std::cout << "Native CLI tests passed\n";
    } catch (const exception &e) {
        std::cerr << argv[0] << ": " << e.what() << "\n";
        return 1;
    }
}
