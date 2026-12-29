#include "cli.hpp"
#include "n2t_tmp_internal.h"
#include <climits>
#include <sodium.h>
#include <sys/file.h>
#include <sys/un.h>
#ifdef __linux__
#include <sys/prctl.h>
#include <sys/syscall.h>
#elif defined(__APPLE__)
#include <mach-o/dyld.h>
#elif defined(__FreeBSD__)
#include <sys/sysctl.h>
#endif
#include <cwctype>
#include <sstream>

extern char **environ;

namespace cli
{
fs::path executable_path(const char *argv0, std::error_code &ec)
{
    fs::path path;
#ifdef __linux__
    path = "/proc/self/exe";
#elif defined(__APPLE__)
    uint32_t size = 0;
    _NSGetExecutablePath(nullptr, &size);
    vector<char> buf(size);
    if (size && !_NSGetExecutablePath(buf.data(), &size))
        path = buf.data();
#elif defined(__FreeBSD__)
    int mib[] = {CTL_KERN, KERN_PROC, KERN_PROC_PATHNAME, -1};
    char buf[PATH_MAX];
    size_t size = sizeof buf;
    if (!sysctl(mib, 4, buf, &size, nullptr, 0) && size)
        path = buf;
#endif
    if (!path.empty()) {
        auto resolved = fs::canonical(path, ec);
        if (!ec)
            return resolved;
    }
    return fs::canonical(argv0, ec);
}

bool cached_release()
{
    // SSH can run the recorded binary without the launcher's XDG_CACHE_HOME.
    auto dir = binary.parent_path(), bin = dir.parent_path();
    auto key = dir.filename().string();
    if (binary.filename() != "n2t" || bin.filename() != "bin" ||
        bin.parent_path().filename() != "n2t" || key.size() != 129 || key[64] != '-')
        return false;
    key.erase(64, 1);
    return key.find_first_not_of("0123456789abcdef") == string::npos;
}

void init_locale()
{
    if (!setlocale(LC_CTYPE, "C.UTF-8") && !setlocale(LC_CTYPE, "UTF-8"))
        setlocale(LC_CTYPE, "C");
}

string str(const J &v)
{
    if (!v.isString() || v.asString().find('\0') != string::npos)
        throw runtime_error("invalid string");
    return v.asString();
}
string dump(const J &v)
{
    Json::StreamWriterBuilder b;
    b["indentation"] = "";
    b["emitUTF8"] = true;
    return Json::writeString(b, v);
}
J parse(const string &s)
{
    Json::CharReaderBuilder b;
    b["failIfExtra"] = true;
    b["allowComments"] = false;
    b["rejectDupKeys"] = true;
    b["stackLimit"] = 100;
    std::istringstream input(s);
    J v;
    string error;
    if (!Json::parseFromStream(b, input, &v, &error))
        throw runtime_error("invalid JSON: " + error);
    return v;
}
string trim(string s)
{
    const char *spaces = " \r\n\t\v\f";
    s.erase(0, s.find_first_not_of(spaces));
    s.erase(s.find_last_not_of(spaces) + 1);
    return s;
}
bool printable(string s)
{
    std::mbstate_t state{};
    for (size_t i = 0; i < s.size();) {
        wchar_t c;
        size_t n = std::mbrtowc(&c, s.data() + i, s.size() - i, &state);
        if (!n || n > s.size() - i || c > 0x10ffff || !std::iswprint(c))
            return false;
        i += n;
    }
    return true;
}
string digest(string input)
{
    unsigned char bytes[crypto_hash_sha256_BYTES];
    char hex[sizeof(bytes) * 2 + 1];
    crypto_hash_sha256(bytes, reinterpret_cast<const unsigned char *>(input.data()), input.size());
    return sodium_bin2hex(hex, sizeof(hex), bytes, sizeof(bytes));
}
bool is_private(const fs::path &path)
{
    struct stat st{};
    check(lstat(path.c_str(), &st), path);
    return S_ISDIR(st.st_mode) && st.st_uid == getuid() && !(st.st_mode & 077);
}
string directory(string type)
{
    char prefix_tmp[PATH_MAX];
    string base = env("XDG_RUNTIME_DIR");
    if (base.empty())
        base = n2t_tmp_dir(prefix_tmp);
    string path = base + "/n2t-" + type + "-" + to_string(getuid());
    if (mkdir(path.c_str(), 0700) < 0 && errno != EEXIST)
        check(-1, path);
    if (!is_private(path))
        throw runtime_error("unsafe " + type + " directory: " + path);
    return path;
}
Fd lock_file(string path)
{
    Fd fd(check(open(path.c_str(), O_CREAT | O_WRONLY | O_NOFOLLOW | O_CLOEXEC, 0600), path));
    check(flock(fd, LOCK_EX));
    return fd;
}
J read_private(string path, size_t max)
{
    Fd fd(check(open(path.c_str(), O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC), path));
    struct stat st{};
    check(fstat(fd, &st));
    if (!S_ISREG(st.st_mode) || st.st_uid != getuid() || (st.st_mode & 077) ||
        size_t(st.st_size) > max)
        throw runtime_error("unsafe private file: " + path);
    string s(st.st_size, 0);
    size_t n = 0;
    while (n < s.size()) {
        auto count = check(read(fd, s.data() + n, s.size() - n));
        if (!count)
            break;
        n += count;
    }
    return parse(s);
}
static void publish_bytes(string path, const string &s)
{
    string tmp = path + ".XXXXXX";
    Fd fd(check(mkstemp(tmp.data()), path));
    try {
        for (size_t n = 0; n < s.size();)
            n += check(write(fd, s.data() + n, s.size() - n));
        check(rename(tmp.c_str(), path.c_str()), path);
    } catch (...) {
        unlink(tmp.c_str());
        throw;
    }
}
void publish(string path, const J &data)
{
    publish_bytes(path, dump(data));
}
void record_binary() noexcept
{
    try {
        fs::path state = env("XDG_STATE_HOME");
        if (!state.is_absolute())
            state = fs::path(env("HOME")) / ".local/state";
        if (!state.is_absolute() || binary.string().find('\n') != string::npos)
            return;
        fs::create_directories(state);
        auto dir = state / "n2t";
        if (mkdir(dir.c_str(), 0700) && errno != EEXIST)
            return;
        struct stat st{};
        if (lstat(dir.c_str(), &st) || !S_ISDIR(st.st_mode) || st.st_uid != getuid() ||
            (st.st_mode & 022))
            return;
        publish_bytes(dir / "bin-path", binary.string() + "\n");
    } catch (const exception &) {
        // SSH discovery is optional even on a read-only home.
    }
}
static sockaddr_un address(string path)
{
    sockaddr_un a{};
    a.sun_family = AF_UNIX;
    if (path.size() >= sizeof a.sun_path)
        throw runtime_error("socket path too long: " + path);
    strcpy(a.sun_path, path.c_str());
    return a;
}
Fd listen_on(string path, int type)
{
    auto a = address(path);
    Fd fd(check(n2t_socket(AF_UNIX, type, false)));
    check(bind(fd, reinterpret_cast<sockaddr *>(&a), sizeof a), path);
    check(chmod(path.c_str(), 0600));
    check(listen(fd, SOMAXCONN));
    return fd;
}
void timeout(int fd, int seconds)
{
    timeval t{seconds, 0};
    for (int option : {SO_SNDTIMEO, SO_RCVTIMEO})
        check(setsockopt(fd, SOL_SOCKET, option, &t, sizeof t));
}
Fd connect_to(string path, int type, int seconds)
{
    auto a = address(path);
    Fd fd(check(n2t_socket(AF_UNIX, type, false)));
    timeout(fd, seconds);
    check(connect(fd, reinterpret_cast<sockaddr *>(&a), sizeof a), path);
    return fd;
}
bool readable(int fd, int ms)
{
    pollfd p{fd, POLLIN, 0};
    int n = poll(&p, 1, ms);
    if (n < 0 && errno == EINTR)
        return false;
    return check(n) > 0;
}
void send_data(int fd, const string &data)
{
    for (size_t n = 0; n < data.size();) {
        int sent = check(send(fd, data.data() + n, data.size() - n, N2T_SEND_FLAGS), "send");
        if (!sent)
            throw runtime_error("socket closed");
        n += sent;
    }
}
string packet_data(int fd, size_t max, int flags)
{
    string data(max, 0);
    auto n = recv(fd, data.data(), max, flags);
    if (n < 0 && (flags & MSG_DONTWAIT) && errno == EAGAIN)
        return "";
    data.resize(check(n, "recv"));
    return data;
}
J read_line(int fd)
{
    string data;
    while (data.size() <= limit) {
        auto block = packet_data(fd, 8192);
        if (block.empty())
            break;
        data += block;
        auto end = data.find('\n');
        if (end < limit)
            return parse(data.substr(0, end));
    }
    throw runtime_error("incomplete or oversized manager message");
}
bool exited(pid_t pid)
{
    siginfo_t info{};
    return waitid(P_PID, pid, &info, WEXITED | WNOHANG | WNOWAIT) == 0 && info.si_pid;
}
int wait_child(pid_t pid)
{
    int status;
    while (waitpid(pid, &status, 0) < 0)
        if (errno != EINTR)
            check(-1, "waitpid");
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}
bool cloexec_from_three()
{
#if defined(SYS_close_range) && defined(CLOSE_RANGE_CLOEXEC)
    if (!syscall(SYS_close_range, 3u, ~0u, CLOSE_RANGE_CLOEXEC))
        return true;
#endif
    long max = sysconf(_SC_OPEN_MAX);
    for (int fd = 3; fd < max; ++fd)
        if (fcntl(fd, F_SETFD, FD_CLOEXEC) < 0 && errno != EBADF)
            return false;
    return max >= 0;
}

void exec_checked(int fd, char **argv, char **vars)
{
#if defined(__APPLE__) || defined(__ANDROID__)
    auto exec_fd = [&](int descriptor) {
        char path[32];
#ifdef __ANDROID__
        snprintf(path, sizeof path, "/proc/self/fd/%d", descriptor);
#else
        snprintf(path, sizeof path, "/dev/fd/%d", descriptor);
#endif
        execve(path, argv, vars);
    };
#if defined(__ANDROID__) && defined(SYS_execveat) && defined(AT_EMPTY_PATH)
    syscall(SYS_execveat, fd, "", argv, vars, AT_EMPTY_PATH);
    if (errno != ENOSYS && errno != ENOENT && errno != ENOEXEC)
        return;
#endif
    // Keep the verified descriptor open for shebang interpreters.
    int script = fcntl(fd, F_DUPFD, 3);
    if (script >= 0)
        exec_fd(script);
#else
    fexecve(fd, argv, vars);
    // A shebang interpreter must inherit the verified fd to read the script.
    if (errno != ENOENT && errno != ENOEXEC)
        return;
    int script = fcntl(fd, F_DUPFD, 3);
    if (script >= 0)
        fexecve(script, argv, vars);
#endif
}
// Run after detaching stdio and before passing any sockets or locks to the daemon.
static void capture_daemon_stderr()
{
    int pipe[2];
    if (n2t_pipe(pipe, false) < 0)
        return;
    Fd reader(pipe[0]), writer(pipe[1]);
    if (n2t_pipe(pipe, false) < 0)
        return;
    Fd result(pipe[0]), failure(pipe[1]);
    pid_t pid = fork();
    if (pid < 0)
        return;
    if (!pid) {
        if (setsid() < 0 || dup2(reader, STDIN_FILENO) < 0)
            _exit(127);
        pid_t logger = fork();
        if (logger)
            _exit(logger < 0 ? 127 : 0);
        execl(binary.c_str(), "n2t", "_log_stderr", nullptr);
        while (write(failure, "!", 1) < 0 && errno == EINTR) {
        }
        _exit(127);
    }
    failure = Fd();
    int status;
    while (waitpid(pid, &status, 0) < 0)
        if (errno != EINTR)
            return;
    if (!WIFEXITED(status) || WEXITSTATUS(status))
        return;
    // Successful exec closes the status pipe. Otherwise keep stderr on /dev/null.
    char error;
    ssize_t n;
    do {
        n = read(result, &error, 1);
    } while (n < 0 && errno == EINTR);
    if (!n)
        dup2(writer, STDERR_FILENO);
}

pid_t Process::spawn(int io) const
{
    vector<char *> argv;
    for (auto &a : args)
        argv.push_back(const_cast<char *>(a.c_str()));
    argv.push_back(nullptr);
    // Snapshot sources above every target so cycles and identity mappings work.
    bool capture_stderr = daemon;
    int first = 3, program = executable;
    for (auto [src, dst] : dup_fds) {
        if (dst < 0 || dst == INT_MAX || dst == pass || fcntl(src, F_GETFD) < 0)
            throw runtime_error("invalid child descriptor mapping");
        if (dst == STDERR_FILENO)
            capture_stderr = false;
        first = std::max(first, dst + 1);
    }
    vector<Fd> sources;
    sources.reserve(dup_fds.size());
    for (auto &mapping : dup_fds)
        sources.emplace_back(check(fcntl(mapping.first, F_DUPFD_CLOEXEC, first)));
    Fd saved;
    if (program >= 0 && program < first && !dup_fds.empty()) {
        saved = Fd(check(fcntl(program, F_DUPFD_CLOEXEC, first)));
        program = saved;
    }
    int pair[2];
    check(n2t_pipe(pair, false));
    Fd reader(pair[0]), writer(pair[1]);
    if (writer < first)
        writer = Fd(check(fcntl(writer, F_DUPFD_CLOEXEC, first)));
#ifdef PR_SET_PDEATHSIG
    auto parent = getpid();
#endif
    pid_t pid = check(fork(), "fork");
    if (!pid) {
        auto fail = [&]() {
            int err = errno;
            auto ignored = write(writer, &err, sizeof err);
            (void)ignored;
            _exit(127);
        };
        signal(SIGPIPE, SIG_DFL);
#ifdef PR_SET_PDEATHSIG
        // A private SSH master must not outlive a crashed connect supervisor.
        if (supervised && (prctl(PR_SET_PDEATHSIG, SIGKILL) < 0 || getppid() != parent))
            fail();
#endif
        // Only explicitly inherited descriptors survive exec beyond standard I/O.
        if (!cloexec_from_three())
            fail();
        if ((daemon || supervised) && setsid() < 0)
            fail();
        if (daemon) {
            io = open("/dev/null", O_RDWR | O_CLOEXEC);
            if (io < 0 || dup2(io, 2) < 0)
                fail();
        }
        if (io >= 0 && (dup2(io, 0) < 0 || dup2(io, 1) < 0))
            fail();
        if (capture_stderr)
            capture_daemon_stderr();
        for (size_t i = 0; i < sources.size(); ++i)
            if (dup2(sources[i], dup_fds[i].second) < 0)
                fail();
        if (pass >= 0 && fcntl(pass, F_SETFD, 0) < 0)
            fail();
        if (!cwd.empty() && chdir(cwd.c_str()) < 0)
            fail();
        for (auto &key : unset)
            unsetenv(key.c_str());
        for (auto &[key, v] : vars)
            if (setenv(key.c_str(), v.c_str(), 1) < 0)
                fail();
        if (program >= 0)
            exec_checked(program, argv.data(), environ);
        else
            execvp(argv[0], argv.data());
        fail();
    }
    writer = Fd();
    int err = 0;
    ssize_t n;
    do {
        n = read(reader, &err, sizeof err);
    } while (n < 0 && errno == EINTR);
    if (check(n)) {
        wait_child(pid);
        throw std::system_error(err, std::generic_category(), args.front());
    }
    return pid;
}
string Process::capture(string input, int seconds, string *diagnostics) const
{
    int pair[2];
    check(n2t_socketpair(SOCK_STREAM, pair, false));
    Fd parent(pair[0]), child(pair[1]);
    check(n2t_configure_fd(parent, true));
    Fd errors;
    pid_t pid;
    if (diagnostics) {
        check(n2t_pipe(pair, false));
        errors = Fd(pair[0]);
        Fd writer(pair[1]);
        check(n2t_configure_fd(errors, true));
        Process command = *this;
        command.dup_fds.emplace_back(writer, STDERR_FILENO);
        pid = command.spawn(child);
    } else
        pid = spawn(child);
    child = Fd();
    double deadline = now() + seconds;
    string out;
    int socket_error = 0;
    try {
        size_t sent = 0;
        pollfd streams[] = {{parent, POLLIN, 0}, {errors, POLLIN, 0}};
        if (input.empty())
            shutdown(parent, SHUT_WR);
        else
            streams[0].events |= POLLOUT;
        while (streams[0].fd >= 0 || streams[1].fd >= 0) {
            int ms = seconds ? std::max(0, int((deadline - now()) * 1000)) : -1;
            int rc = poll(streams, 2, ms);
            if (rc < 0 && errno == EINTR)
                continue;
            if (!check(rc) || (seconds && now() > deadline))
                throw runtime_error("Session command timed out");
            for (auto &stream : streams) {
                if (!stream.revents)
                    continue;
                // SSH may fill either output before it starts reading the request.
                if ((stream.events & POLLOUT) && (stream.revents & (POLLOUT | POLLERR | POLLHUP))) {
                    // Drain diagnostics and prefer the child's exit status on peer closure.
                    if (stream.revents & (POLLHUP | POLLERR))
                        socket_error = EPIPE;
                    else {
                        auto n = send(parent, input.data() + sent, input.size() - sent, N2T_SEND_FLAGS);
                        if (n > 0)
                            sent += n;
                        else if (!n || errno == EPIPE || errno == ECONNRESET || errno == ENOTCONN)
                            socket_error = n ? errno : EPIPE;
                        else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)
                            check(-1, "send");
                    }
                    if (socket_error || sent == input.size()) {
                        shutdown(parent, SHUT_WR);
                        stream.events &= ~POLLOUT;
                        if (!stream.events)
                            stream.fd = -1;
                    }
                }
                if (!(stream.events & POLLIN) || !(stream.revents & ~POLLOUT))
                    continue;
                char buf[16384];
                auto count = read(stream.fd, buf, sizeof buf);
                if (count < 0 && stream.fd == parent && errno == ECONNRESET) {
                    socket_error = errno;
                    stream.fd = -1;
                    continue;
                }
                if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR))
                    continue;
                size_t n = check(count);
                if (!n) {
                    stream.events &= ~POLLIN;
                    if (!stream.events)
                        stream.fd = -1;
                } else if (stream.fd == errors) {
                    // Keep draining after truncation so stderr cannot block the reply.
                    constexpr size_t cap = 64 * 1024;
                    if (diagnostics->size() < cap)
                        diagnostics->append(buf, std::min(n, cap - diagnostics->size()));
                } else {
                    if (n > capture_limit - out.size())
                        throw runtime_error("Session command output too large");
                    out.append(buf, n);
                }
            }
        }
        while (seconds && !exited(pid)) {
            if (now() > deadline)
                throw runtime_error("Session command timed out");
            usleep(1000);
        }
    } catch (...) {
        kill(pid, SIGKILL);
        wait_child(pid);
        throw;
    }
    int rc = wait_child(pid);
    if (rc)
        throw ProcessExit(args.front(), rc);
    if (socket_error)
        throw std::system_error(socket_error, std::generic_category(), args.front());
    return out;
}
} // namespace cli
