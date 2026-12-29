#pragma once
#include "n2t_fd_internal.h"
#include <json/json.h>
#ifdef __APPLE__
#include <libkern/OSByteOrder.h>
#define htole32(x) OSSwapHostToLittleInt32(x)
#define le32toh(x) OSSwapLittleToHostInt32(x)
#elif defined(__linux__)
#include <endian.h>
#else
#include <sys/endian.h>
#endif
#include <algorithm>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <functional>
#include <iostream>
#include <map>
#include <set>
#include <string>
#include <vector>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include "n2t_stat_internal.h"
#include <sys/wait.h>
#include <unistd.h>

namespace cli
{
namespace fs = std::filesystem;
using std::exception;
using std::runtime_error;
using std::string;
using std::to_string;
using std::vector;
using J = Json::Value;
using Args = vector<string>;
using Env = std::map<string, string>;
using Call = std::function<J(string, J)>;
using Viewer = std::function<int(Call, J, string, string, bool)>;
inline fs::path binary;
constexpr size_t limit = 1024 * 1024;
inline J obj(std::initializer_list<std::pair<string, J>> fields = {})
{
    J out(Json::objectValue);
    for (auto &p : fields)
        out[p.first] = p.second;
    return out;
}
inline J arr(std::initializer_list<J> fields = {})
{
    J out(Json::arrayValue);
    for (auto &v : fields)
        out.append(v);
    return out;
}
inline bool has(std::initializer_list<std::string_view> a, const string &key)
{
    return std::find(a.begin(), a.end(), key) != a.end();
}
inline bool has(const Args &a, const string &key)
{
    return std::find(a.begin(), a.end(), key) != a.end();
}
inline bool hex_id(const string &value, size_t length)
{
    return value.size() == length && value.find_first_not_of("0123456789abcdef") == string::npos;
}
inline string env(const string &key, string fallback = "")
{
    auto p = getenv(key.c_str());
    return p && *p ? p : fallback;
}
inline string uri(string host)
{
    return host.empty() ? "unix://" : "ssh://" + host;
}
inline double now()
{
    return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}
inline void warn(string s)
{
    std::cerr << "n2t: " << s << "\n";
}
inline int check(int rc, string what = "system call")
{
    if (rc < 0)
        throw std::system_error(errno, std::generic_category(), what);
    return rc;
}
struct Fd {
    int fd;
    explicit Fd(int n = -1) : fd(n) {}
    Fd(const Fd &) = delete;
    Fd(Fd &&o) noexcept : fd(o.fd) { o.fd = -1; }
    Fd &operator=(Fd o) noexcept
    {
        std::swap(fd, o.fd);
        return *this;
    }
    operator int() const { return fd; }
    ~Fd()
    {
        if (fd >= 0)
            close(fd);
    }
};
string str(const J &);
string dump(const J &);
J parse(const string &);
string trim(string);
bool printable(string);
string digest(string);
string directory(string);
bool is_private(const fs::path &);
Fd lock_file(string);
J read_private(string, size_t);
void publish(string, const J &);
fs::path executable_path(const char *argv0, std::error_code &ec);
bool cached_release();
void init_locale();
void record_binary() noexcept;
string remote_binary(const string &host);
Fd listen_on(string, int);
Fd connect_to(string, int, int);
void timeout(int, int);
bool readable(int, int = 0);
void send_data(int, const string &);
string packet_data(int, size_t, int flags = 0);
J read_line(int);
struct ProcessExit : runtime_error {
    int status;
    ProcessExit(const string &name, int rc)
        : runtime_error(name + " exited with status " + to_string(rc)), status(rc) {}
};
struct Process {
    Args args;
    Env vars;
    string cwd;
    bool daemon = false;
    bool supervised = false;
    size_t capture_limit = SIZE_MAX;
    int pass = -1;
    vector<std::pair<int, int>> dup_fds;
    Args unset;
    explicit Process(Args a) : args(std::move(a)) {}
    int executable = -1;
    pid_t spawn(int io = -1) const;
    string capture(string input = "", int seconds = 0, string *diagnostics = nullptr) const;
};
bool cloexec_from_three();
void exec_checked(int, char **, char **);
int wait_child(pid_t);
bool exited(pid_t);
struct PendingViewer {
    Fd confirmation;
    pid_t pid = 0;
    double deadline = 0;

    void start(Process &launch)
    {
        int pair[2];
        check(n2t_socketpair(SOCK_STREAM, pair, false));
        confirmation = Fd(pair[0]);
        Fd report(pair[1]);
        launch.dup_fds.emplace_back(report, 3);
        deadline = now() + 30;
        pid = launch.spawn();
    }

    void cancel()
    {
        confirmation = Fd();
        if (!pid)
            return;
        // The daemon starts a new process group containing both the CLI and its viewer.
        kill(-pid, SIGTERM);
        for (double end = now() + 0.1; !exited(pid) && now() < end;)
            usleep(1000);
        kill(-pid, SIGKILL);
        while (waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {}
        pid = 0;
    }

    bool confirmed(bool disconnected, bool readable)
    {
        if (!disconnected && now() < deadline) {
            if (!readable)
                return false;
            char result;
            if (recv(confirmation, &result, 1, MSG_DONTWAIT) == 1 && result == 'A') {
                confirmation = Fd();
                return true;
            }
        }
        cancel();
        return false;
    }

    ~PendingViewer() { cancel(); }
};

extern std::map<string, Fd> leases;
void reap_ssh_leases();
int ssh_lease_worker(const string &host);
J request(string host, string op, J kw, bool rpc = false);
J capabilities();
int show_capabilities(const string &host, bool json);
int serve(int);
int destination(int);
string config_path();
J load_defaults(string *diagnostics);
inline J defaults() { return load_defaults(nullptr); }
Env color_env(const J &);
J grid(const J &);
void viewer_env(const J &);
struct Options {
    string op;
    Args paths;
    J flags = obj();
    J app, rows;
    Args tokens;
    explicit Options(Args, J catalog_rows = {}, Call lookup = {});
    J plugin_args(const J &) const;
    string prefix(string, const J &) const;
    int execute(Call, string, string, const J &, Viewer) const;
};
int automation(const Options &);
int command(Args);
string login_destination(string);
int connect_picker(string);
using Rows = vector<Args>;
Rows snapshot(const J &, string, string, J active = {}, J apps = {});
Rows folder_rows(Call, const J &);
string encode(const Rows &);
Args selection(string, const Rows &);
bool execute_selection(const Args &, Call, string, string, string, const J &, Viewer, J apps = {});
Args launch_args(string, string, string, string, string);
J identity(const J &);
J preview_rows(const J &, const J &members = {});
string validate_session_identity(const J &);
void validate(const J &);
J group(string, const J &, J save = {});
J window_members(const J &, string);
bool transfer(string, string, J);
struct Tabs {
    Call call;
    string host;
    bool readonly, desktop = false;
    J cfg;
    string prefix;
    vector<J> tabs;
    size_t index = 0;
    string window;
    std::set<string> displayed;
    J previews = arr();
    void present();
    string picker_mode;
    Fd picker_notify;
    Rows picker_rows;
    J picker_apps;
    J tree, loose_order;
    string tree_data;
    Tabs(Call c, J tab, string h, bool ro, J config = {}, string keys = "")
        : call(c), host(h), readonly(ro), cfg(config), prefix(keys.empty() ? "C-Space" : keys)
    {
        if (!tab.isNull())
            tabs.push_back(tab);
    }
    J &current() { return tabs.at(index)["session"]; }
    string effective_prefix() const;
    bool read_only(size_t) const;
    bool can_modify(const J &) const;
    J history() const;
    J members() const;
    void publish_window(string);
    void release(J, string, J extra = obj());
    void restore();
    bool refresh();
    bool refresh(const J &rows);
    string packet(bool);
    string accept_tab(int);
    string show_picker(string, J rows = {}, string focus = {});
    void detach_tab(size_t, J saved = {});
    void move_tab(const J &, const string &, const string &);
    string close_picker();
    string picker_command(string);
    int open_selection(J, string, bool);
    string tree_command(string);
    string command(string);
    int run(string, Process &);
    void finish(string);
};
int view(Call, J, string, string, bool, const J &cfg, const J &viewer, const string &picker_launch = {});
int view_picker(Call, string, string, string, const J &, const J &viewer, const Args &);
} // namespace cli
