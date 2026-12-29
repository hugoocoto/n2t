#pragma once
#include <iterator>
#include <utility>
#include <json/json.h>
#include <openssl/evp.h>
#include <algorithm>
#include <array>
#include <condition_variable>
#include <iomanip>
#include <cmath>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <iostream>
#include <map>
#include <numeric>
#include <optional>
#include <set>
#include <sstream>
#include <thread>
#include <vector>
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/utsname.h>
#include <sys/wait.h>
#include <unistd.h>
namespace fs = std::filesystem;
using namespace std;
using J = Json::Value;
using Strings = vector<string>;
using Env = map<string, string>;
using Num = Json::Int64;
inline const fs::path root = BENCH_ROOT, here = root / "tools/bench",
                      archive = root / "docs/paper/bench-results";
inline fs::path bin;
inline J obj(initializer_list<pair<string, J>> fields)
{
    J j(Json::objectValue);
    for (auto &p : fields)
        j[p.first] = p.second;
    return j;
}
inline J arr(initializer_list<J> items = {})
{
    J j(Json::arrayValue);
    for (auto &v : items)
        j.append(v);
    return j;
}
inline string json(const J &v)
{
    Json::StreamWriterBuilder b;
    b["indentation"] = "  ";
    b["emitUTF8"] = true;
    return Json::writeString(b, v) + "\n";
}
inline void require(bool ok, string detail)
{
    if (!ok)
        throw runtime_error(detail);
}
inline void valid(bool ok, string detail)
{
    if (!ok)
        throw invalid_argument(detail);
}
inline int checked(int r)
{
    if (r < 0)
        throw system_error(errno, generic_category());
    return r;
}
inline string file(fs::path p)
{
    ifstream in(p);
    require(bool(in), "cannot read " + p.string());
    ostringstream out;
    out << in.rdbuf();
    return out.str();
}
inline void save(fs::path p, const string &s)
{
    ofstream out;
    out.exceptions(ios::badbit | ios::failbit);
    out.open(p);
    out << s;
    out.close();
}
inline J load(fs::path p)
{
    J j;
    ifstream in(p);
    in >> j;
    return j;
}
inline string sha(const string &s)
{
    unsigned char hash[32];
    require(EVP_Digest(s.data(), s.size(), hash, nullptr, EVP_sha256(), nullptr), "SHA256 failed");
    ostringstream out;
    for (auto c : hash)
        out << hex << setw(2) << setfill('0') << int(c);
    return out.str();
}
inline string platform()
{
    utsname u{};
    checked(uname(&u));
    return string(u.sysname) + "-" + u.release + "-" + u.machine;
}
inline Strings split(const string &s)
{
    istringstream i(s);
    return {istream_iterator<string>(i), {}};
}
inline string trim(string s)
{
    auto a = s.find_first_not_of(" \r\n\t");
    return a == string::npos ? "" : s.substr(a, s.find_last_not_of(" \r\n\t") - a + 1);
}
inline double median(vector<double> v)
{
    require(!v.empty(), "empty samples");
    sort(v.begin(), v.end());
    return (v[v.size() / 2] + v[(v.size() - 1) / 2]) / 2;
}
inline double rank(vector<double> v, int pct)
{
    require(!v.empty(), "empty samples");
    sort(v.begin(), v.end());
    return v[(pct * v.size() - 1) / 100];
}
inline double now()
{
    return chrono::duration<double>(chrono::steady_clock::now().time_since_epoch()).count();
}
inline double deadline = 1e100;
inline int remaining(double end)
{
    double ms = (min(end, deadline) - now()) * 1000;
    require(ms > 0, "timed out");
    return int(min(ceil(ms), 1000000.));
}
struct Args {
    Env opts;
    Strings pos;
    Args(int argc, char **argv, string usage, string flags, string params)
    {
        auto f = split(flags), p = split(params);
        bool options = true;
        for (int i = 1; i < argc; i++) {
            string a = argv[i];
            if (options && (a == "-h" || a == "--help")) {
                cout << "Usage: " << argv[0] << " " << usage << "\n";
                for (auto &k : f)
                    cout << "  --" << k << "\n";
                for (auto &k : p)
                    cout << "  --" << k << " VALUE\n";
                exit(0);
            }
            if (options && a == "--") {
                options = false;
                continue;
            }
            if (!options || a[0] != '-') {
                pos.push_back(a);
                continue;
            }
            valid(a.rfind("--", 0) == 0, "unknown option " + a);
            auto eq = a.find('=');
            auto k = a.substr(2, eq - 2);
            if (find(f.begin(), f.end(), k) != f.end()) {
                valid(eq == string::npos, "unexpected value for " + a);
                opts[k] = "1";
            } else {
                valid(find(p.begin(), p.end(), k) != p.end(), "unknown option " + a);
                if (eq == string::npos) {
                    valid(++i < argc && strncmp(argv[i], "--", 2), "missing value for " + a);
                    opts[k] = argv[i];
                } else
                    opts[k] = a.substr(eq + 1);
            }
        }
    }
    bool has(string k) const { return opts.count(k); }
    string get(string k, string d = "") const { return has(k) ? opts.at(k) : d; }
    int integer(string k, int d) const
    {
        if (!has(k))
            return d;
        size_t n;
        int v;
        try {
            v = stoi(get(k), &n);
        } catch (...) {
            throw invalid_argument("invalid integer --" + k);
        }
        valid(n == get(k).size(), "invalid integer --" + k);
        return v;
    }
    double real(string k, double d) const
    {
        if (!has(k))
            return d;
        auto s = get(k);
        char *e;
        double v = strtod(s.c_str(), &e);
        valid(!s.empty() && !*e && isfinite(v), "--" + k + " must be finite");
        return v;
    }
};
struct Temp {
    fs::path path;
    Temp()
    {
        string t = "/tmp/n2t-bench-XXXXXX";
        require(mkdtemp(t.data()), "mkdtemp failed");
        path = t;
    }
    ~Temp()
    {
        error_code ec;
        if (!path.empty())
            fs::remove_all(path, ec);
    }
};
struct FD {
    int fd = -1;
    FD() = default;
    explicit FD(int f) : fd(checked(f)) {}
    FD(FD &&o) noexcept : fd(exchange(o.fd, -1)) {}
    FD &operator=(FD &&o) noexcept
    {
        swap(fd, o.fd);
        return *this;
    }
    operator int() const { return fd; }
    void reset()
    {
        if (fd >= 0)
            close(exchange(fd, -1));
    }
    ~FD() { reset(); }
};
inline FD duplicate(int f)
{
    return FD(fcntl(f, F_DUPFD_CLOEXEC, 3));
}
struct Pipe {
    FD rd, wr;
    Pipe()
    {
        int f[2];
        checked(pipe2(f, O_CLOEXEC));
        rd = FD(f[0]);
        wr = FD(f[1]);
        if (rd <= STDERR_FILENO)
            rd = duplicate(rd);
        if (wr <= STDERR_FILENO)
            wr = duplicate(wr);
    }
};
inline void nonblock(int fd)
{
    checked(fcntl(fd, F_SETFL, checked(fcntl(fd, F_GETFL)) | O_NONBLOCK));
}
inline void wait_io(int fd, short events, double end)
{
    pollfd p{fd, events, 0};
    for (;;) {
        int rc = poll(&p, 1, remaining(end));
        if (rc < 0 && errno == EINTR)
            continue;
        if (checked(rc))
            return;
    }
}
inline ssize_t read_some(int fd, char *b, size_t n, double end = 1e100)
{
    while (true) {
        wait_io(fd, POLLIN, end);
        auto r = read(fd, b, n);
        if (r >= 0)
            return r;
        if (errno != EINTR && errno != EAGAIN)
            checked(-1);
    }
}
inline string exact(int fd, size_t n)
{
    string s(n, 0);
    for (size_t i = 0; i < n;) {
        auto r = read_some(fd, s.data() + i, n - i);
        require(r > 0, "unexpected EOF");
        i += r;
    }
    return s;
}
inline void send_all(int fd, string_view s)
{
    while (!s.empty()) {
        wait_io(fd, POLLOUT, 1e100);
        auto n = write(fd, s.data(), s.size());
        if (n < 0 && (errno == EAGAIN || errno == EINTR))
            continue;
        require(checked(n) > 0, "short write");
        s.remove_prefix(n);
    }
}
struct TrialChildren {
    TrialChildren();
    ~TrialChildren();
};
struct Child {
    TrialChildren trial;
    pid_t pid = -1;
    FD in, out;
    fs::path log;
    Child(Strings args, fs::path cwd = {}, Env env = {}, vector<int> pass = {},
          fs::path errors = {}, bool merge = false)
        : log(errors)
    {
        Pipe a, b;
        vector<char *> av;
        for (auto &s : args)
            av.push_back(s.data());
        av.push_back(nullptr);
        // A WAN relay may already be running. Build the environment before fork
        // so the child does not allocate or call setenv while locks are inherited.
        Strings overrides;
        vector<char *> ep;
        for (auto &kv : env)
            overrides.push_back(kv.first + "=" + kv.second);
        for (auto &s : overrides)
            ep.push_back(s.data());
        for (char **entry = environ; *entry; ++entry) {
            string_view pair(*entry);
            if (!env.count(string(pair.substr(0, pair.find('=')))))
                ep.push_back(*entry);
        }
        ep.push_back(nullptr);
        nonblock(a.wr);
        nonblock(b.rd);
        pid = checked(fork());
        if (pid == 0) {
            signal(SIGPIPE, SIG_DFL);
            setsid();
            if (!cwd.empty() && chdir(cwd.c_str()))
                _exit(126);
            for (int f : pass)
                if (fcntl(f, F_SETFD, 0) < 0)
                    _exit(126);
            if (dup2(a.rd, 0) < 0 || dup2(b.wr, 1) < 0)
                _exit(126);
            if (merge) {
                if (dup2(1, 2) < 0)
                    _exit(126);
            } else if (!errors.empty()) {
                int e = open(errors.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
                if (e < 0 || (e == 2 ? fcntl(e, F_SETFD, 0) : dup2(e, 2)) < 0)
                    _exit(126);
            }
            execvpe(av[0], av.data(), ep.data());
            _exit(127);
        }
        in = move(a.wr);
        out = move(b.rd);
    }
    string line(double seconds = 40)
    {
        string s;
        char c;
        double end = now() + seconds;
        while (read_some(out, &c, 1, end) && c != '\n')
            s += c;
        return s;
    }
    int status = -1;
    pid_t reap(int flags) noexcept;
    bool done()
    {
        if (pid > 0)
            checked(reap(WNOHANG));
        return pid < 0;
    }
    void wait()
    {
        while (!done()) {
            remaining(deadline);
            usleep(1000);
        }
        require(status == 0, "child exited with status " + to_string(status));
    }
    void stop() noexcept;
    ~Child()
    {
        stop();
        if (uncaught_exceptions() && !log.empty())
            try {
                cerr << log << "\n" << file(log);
            } catch (...) {
            }
    }
};
using Tree = map<pair<int, Num>, pair<Num, Num>>;
Tree tree(int pid);
inline string command(Strings args, fs::path cwd = {}, Env env = {}, bool merge = false)
{
    Child c(args, cwd, env, {}, {}, merge);
    c.in.reset();
    string s;
    char b[65536];
    while (auto n = read_some(c.out, b, sizeof b))
        s.append(b, n);
    try {
        c.wait();
    } catch (...) {
        cerr << s;
        throw runtime_error(args.front() + " failed");
    }
    return s;
}
inline int listen_tcp(int &port)
{
    FD f(socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0));
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    checked(::bind(f, (sockaddr *)&a, sizeof a));
    checked(listen(f, 4));
    socklen_t n = sizeof a;
    checked(getsockname(f, (sockaddr *)&a, &n));
    port = ntohs(a.sin_port);
    return exchange(f.fd, -1);
}
inline FD tcp(int port)
{
    FD f(socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0));
    sockaddr_in a{};
    a.sin_family = AF_INET;
    a.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    a.sin_port = htons(port);
    checked(connect(f, (sockaddr *)&a, sizeof a));
    int one = 1;
    checked(setsockopt(f, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one));
    return f;
}
inline FD local(fs::path path, bool server = false)
{
    FD f(socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0));
    sockaddr_un a{};
    a.sun_family = AF_UNIX;
    require(path.string().size() < sizeof a.sun_path, "Unix path too long");
    strcpy(a.sun_path, path.c_str());
    if (server) {
        checked(::bind(f, (sockaddr *)&a, sizeof a));
        checked(listen(f, 4));
    } else
        checked(connect(f, (sockaddr *)&a, sizeof a));
    return f;
}
inline FD accept_one(int f)
{
    wait_io(f, POLLIN, now() + 40);
    FD s(accept4(f, nullptr, nullptr, SOCK_CLOEXEC));
    int one = 1;
    setsockopt(s, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    return s;
}
inline void wait_socket(fs::path p, Child &server)
{
    for (int i = 0; i < 500 && !server.done(); i++) {
        if (fs::exists(p))
            return;
        usleep(10000);
    }
    throw runtime_error("server failed to create socket");
}
inline void expect_error(string part, function<void()> fn)
{
    try {
        fn();
    } catch (const exception &e) {
        require(string(e.what()).find(part) != string::npos, e.what());
        return;
    }
    throw runtime_error("missing failure: " + part);
}
int path_main(int, char **);
int fanout_main(int, char **);
int replay_main(int, char **);
int smoke_main(int, char **);
int sdk_main(int, char **);
int codec_main(int, char **);
int run_main(int, char **);
void test_path();
void test_replay();
void test_p72();
