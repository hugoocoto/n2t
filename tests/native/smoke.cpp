#include "smoke.hpp"
#include <cerrno>
#include <fstream>
#include <sstream>
#include <sys/stat.h>
#include <sys/wait.h>
#include <fcntl.h>

namespace smoke
{
Path build;
bool wayland;
static int failures;

string read_file(const Path &path)
{
    std::ifstream in(path);
    if (!in)
        fail("cannot read " + path.string());
    return {std::istreambuf_iterator<char>(in), {}};
}
void write_file(const Path &path, const string &data, bool executable)
{
    std::ofstream out(path);
    out << data;
    out.close();
    CHECK(out);
    if (executable)
        CHECK(chmod(path.c_str(), 0700) == 0);
}
string trim(string s)
{
    s.erase(s.find_last_not_of(" \t\r\n") + 1);
    return s.substr(std::min(s.size(), s.find_first_not_of(" \t\r\n")));
}
Args lines(const string &s)
{
    std::istringstream input(s);
    Args result;
    for (string line; std::getline(input, line);)
        result.push_back(line);
    return result;
}
Row json(const string &s)
{
    std::istringstream input(s);
    Row r;
    input >> r;
    return r;
}
Env environment(const Path &home)
{
    const char *path = getenv("PATH");
    return {{"PATH", path ? path : "/bin:/usr/bin"},  {"HOME", home},
            {"SHELL", "/bin/sh"},      {"TMPDIR", home},
            {"XDG_RUNTIME_DIR", home}, {"XDG_CONFIG_HOME", home / ".config"}};
}
void test(const string &name, const std::function<void()> &body)
{
    std::cerr << "Running " << name << "\n";
    try {
        body();
    } catch (const std::exception &e) {
        ++failures;
        std::cerr << name << " failed: " << e.what() << "\n";
    }
}
void wait_for(const std::function<bool()> &condition, string message, int seconds)
{
    auto end = Clock::now() + std::chrono::seconds(seconds);
    while (Clock::now() < end) {
        if (condition())
            return;
        sleep_for(50ms);
    }
    fail("timeout: " + message);
}

Process::Process(const Args &args, const Env &env, const Path &cwd, int out, int err) : name(args.at(0))
{
    vector<char *> argv;
    for (auto &a : args)
        argv.push_back(const_cast<char *>(a.c_str()));
    argv.push_back(nullptr);
    pid = fork();
    CHECK(pid >= 0);
    if (pid == 0) {
        if (setsid() < 0 || chdir(cwd.c_str()) < 0 || clearenv() != 0)
            _exit(126);
        for (auto &[key, value] : env)
            if (setenv(key.c_str(), value.c_str(), 1))
                _exit(126);
        int input = open("/dev/null", O_RDONLY | O_CLOEXEC);
        if (dup2(input, 0) < 0 || (out >= 0 && dup2(out, 1) < 0) || (err >= 0 && dup2(err, 2) < 0))
            _exit(126);
        execvp(argv[0], argv.data());
        perror(argv[0]);
        _exit(127);
    }
}
bool Process::running()
{
    if (status != -1)
        return false;
    siginfo_t info{};
    int rc;
    do {
        rc = waitid(P_PID, pid, &info, WEXITED | WNOHANG | WNOWAIT);
    } while (rc < 0 && errno == EINTR);
    CHECK(rc == 0);
    if (!info.si_pid)
        return true;
    // Keep the leader PID reserved until the last signal to its process group.
    kill(-pid, SIGKILL);
    int result;
    pid_t p;
    do {
        p = waitpid(pid, &result, 0);
    } while (p < 0 && errno == EINTR);
    CHECK(p == pid);
    status = WIFEXITED(result) ? WEXITSTATUS(result) : 128 + WTERMSIG(result);
    return false;
}
void Process::alive()
{
    if (!running())
        fail(name + " exited early (" + to_string(status) + ")");
}
int Process::wait(int seconds)
{
    auto end = Clock::now() + std::chrono::seconds(seconds);
    while (running()) {
        if (Clock::now() > end)
            fail(name + " timed out");
        sleep_for(10ms);
    }
    return status;
}
void Process::stop()
{
    if (!running())
        return;
    if (kill(-pid, SIGTERM) < 0)
        kill(pid, SIGTERM);
    try {
        wait(2);
    } catch (...) {
        if (kill(-pid, SIGKILL) < 0)
            kill(pid, SIGKILL);
        wait(2);
    }
}
Process::~Process()
{
    try {
        stop();
    } catch (const std::exception &e) {
        std::cerr << e.what() << "\n";
    }
}

// Files avoid waiting on capture pipes inherited by a detached manager.
struct Capture {
    std::unique_ptr<FILE, int (*)(FILE *)> file{tmpfile(), fclose};
    int fd()
    {
        CHECK(file);
        return fileno(file.get());
    }
    string read() { return read_file("/proc/self/fd/" + to_string(fd())); }
};
Result run(const Args &args, const Env &env, const Path &cwd, int seconds, bool success)
{
    Capture out, err;
    Process p(args, env, cwd, out.fd(), err.fd());
    Result result{p.wait(seconds), out.read(), err.read()};
    if (success && result.status)
        fail(args.front() + " exited " + to_string(result.status) + " " + result.err);
    return result;
}
Fixture::Fixture()
{
    char dir[] = "/tmp/n2t-smoke-XXXXXX";
    CHECK(mkdtemp(dir));
    manager_home = root = cwd = dir;
    env = environment(root);
    for (auto key : {"DISPLAY", "XAUTHORITY", "LANG"})
        if (getenv(key))
            env[key] = getenv(key);
    env["SDL_VIDEO_DRIVER"] = wayland ? "wayland" : "x11";
    env["SDL_RENDER_DRIVER"] = "software";
}
Fixture::~Fixture()
{
    while (!children.empty())
        children.pop_back();
    try {
        if (!cli.empty()) {
            auto program = manager_home == root ? cli.front() : (build / "n2t").string();
            run({program, "shutdown"}, environment(manager_home), manager_home);
        }
    } catch (const std::exception &e) {
        ++failures;
        std::cerr << "shutdown: " << e.what() << "\n";
    }
    auto cleanup = [](const Path &dir) {
        std::error_code ec;
        fs::remove_all(dir, ec);
        if (ec) {
            ++failures;
            std::cerr << ec.message() << "\n";
        }
    };
    auto plugins = build / root.filename();
    if (env.count("N2T_PLUGIN_PATH") && env.at("N2T_PLUGIN_PATH") == plugins)
        cleanup(plugins);
    cleanup(root);
}
Process &Fixture::start(const Args &args, int err)
{
    children.push_back(std::make_unique<Process>(args, env, cwd, -1, err));
    return *children.back();
}
string Fixture::command(const Args &args)
{
    return trim(run(cli + args, env, cwd, 20).out);
}
Rows Fixture::sessions()
{
    Row rows = json(command({"list", "--json"}))["sessions"];
    CHECK(rows.isArray());
    return {rows.begin(), rows.end()};
}
Row Fixture::single()
{
    auto rows = sessions();
    CHECK(rows.size() == 1);
    return rows.front();
}
Row Fixture::term(int count, bool persistent, string name)
{
    auto r = single();
    CHECK(r["program"] == "term" && r["viewers"] == count && r["persistent"] == persistent);
    if (!name.empty())
        CHECK(r["name"] == name);
    return r;
}
void Fixture::install_cli(bool fake_gui)
{
    for (auto name : {"n2t", "n2t_config.lua"})
        fs::copy_file(build / name, cwd / name);
    auto staged = build / "plugins";
    env["N2T_PLUGIN_PATH"] = staged;
    if (fake_gui) {
        env["N2T_DESKTOP"] = "0"; // The fake viewer exercises the legacy --session contract.
        // Only standard-tier sdl gets tab controls. Discovery rejects symlinks and /tmp.
        auto plugins = build / root.filename();
        CHECK(fs::create_directory(plugins));
        env["N2T_PLUGIN_PATH"] = plugins;
        fs::copy(staged, plugins);
        fs::copy_file("/proc/self/exe", plugins / "n2t-sdl", fs::copy_options::overwrite_existing);
        // The SSH bridge test also invokes the fake viewer directly.
        fs::create_symlink(plugins / "n2t-sdl", cwd / "n2t-gui");
    }
    cli = {cwd / "n2t"};
}
void Fixture::compositor()
{
    env["WAYLAND_DISPLAY"] = "wayland-test";
    auto qt = env;
    qt["QT_QPA_PLATFORM"] = "xcb";
    qt["WAYLAND_DEBUG"] = "server";
    int fd = open((root / "wayland.log").c_str(), O_WRONLY | O_CREAT | O_CLOEXEC, 0600);
    CHECK(fd >= 0);
    children.push_back(std::make_unique<Process>(
        Args{"qml6", fs::absolute("tests/terminal_compositor.qml")}, qt, root, -1, fd));
    close(fd);
    wait_for(
        [&] {
            children.back()->alive();
            return fs::is_socket(root / "wayland-test");
        },
        "Wayland compositor");
}
Row changed(Row r, int count, bool persistent)
{
    r["viewers"] = count;
    r["persistent"] = persistent;
    return r;
}
vector<int> viewers(const Rows &rows)
{
    vector<int> v;
    for (auto &r : rows)
        v.push_back(r["viewers"].asInt());
    std::sort(v.begin(), v.end());
    return v;
}
bool same(Rows a, Rows b)
{
    return std::is_permutation(a.begin(), a.end(), b.begin(), b.end());
}
} // namespace smoke

int main(int argc, char **argv)
try {
    using namespace smoke;
    auto program = Path(argv[0]).filename();
    if (program == "n2t-sdl" || program == "n2t-gui") {
        viewer(Args(argv + 1, argv + argc));
        return 0;
    }
    CHECK(argc == 3);
    string suite = argv[1];
    build = fs::canonical(argv[2]);
    wayland = has(suite, "-wayland");
    if (suite == "smoke-cli")
        cli_tests();
    else if (suite == "smoke-continue")
        continue_tests();
    else {
        if (suite != "smoke-ssh-cli" || getenv("N2T_TEST_DISPLAY"))
            open_display();
        if (suite == "smoke-ssh-cli")
            ssh_tests();
        else if (suite == "smoke-ssh-loss")
            ssh_loss_test();
        else if (suite == "smoke-terminal" || suite == "smoke-terminal-wayland")
            terminal_tests();
        else if (suite == "smoke-readonly")
            readonly_tests();
        else if (suite == "smoke-multiview")
            multiview_tests();
        else if (suite == "smoke-picker")
            picker_tests();
        else if (suite == "smoke-tabs" || suite == "smoke-tabs-wayland")
            tabs_tests();
        else
            fail("unknown suite " + suite);
    }
    return failures ? 1 : 0;
} catch (const std::exception &e) {
    std::cerr << e.what() << "\n";
    return 1;
}
