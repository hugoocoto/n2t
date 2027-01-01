#include "catalog.hpp"
#include "n2t_tmp_internal.h"
#include "n2t_transport.h"
#include <fstream>
#include <sstream>
#include <termios.h>

namespace cli
{
namespace
{
volatile sig_atomic_t cancelled;
void cancel(int) { cancelled = 1; }

// Keep the leader waitable until its whole group (including askpass) is stopped.
struct Child {
    pid_t pid;
    bool group;
    explicit Child(Process p, int io = -1, bool foreground = false) : group(!foreground)
    {
        p.supervised = group;
        pid = p.spawn(io);
    }
    ~Child()
    {
        kill(group ? -pid : pid, SIGTERM);
        double end = now() + 1;
        while (!exited(pid) && now() < end)
            usleep(10000);
        kill(group ? -pid : pid, SIGKILL);
        while (waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {
        }
    }
    int status()
    {
        siginfo_t info{};
        check(waitid(P_PID, pid, &info, WEXITED | WNOWAIT));
        return info.si_code == CLD_EXITED ? info.si_status : 128 + info.si_status;
    }
};

void check_time(double deadline)
{
    if (cancelled)
        throw runtime_error("connection cancelled");
    if (now() >= deadline)
        throw runtime_error("connection timed out");
}

string output(Args args, int seconds, size_t max)
{
    int pair[2];
    check(n2t_socketpair(SOCK_STREAM, pair, false));
    Fd reader(pair[0]), writer(pair[1]);
    Child child(Process(args), writer);
    writer = Fd();
    shutdown(reader, SHUT_WR);
    double end = now() + seconds;
    string data;
    for (;;) {
        check_time(end);
        if (!readable(reader, 100))
            continue;
        auto chunk = packet_data(reader, 16384);
        if (chunk.empty())
            break;
        data += chunk;
        if (data.size() > max)
            throw runtime_error("unexpected connection helper output");
    }
    while (!exited(child.pid)) {
        check_time(end);
        usleep(10000);
    }
    if (child.status())
        throw runtime_error("connection helper failed");
    return data;
}

bool interactive()
{
    return env("N2T_SSH_CONTROL_PATH").empty() && env("N2T_SSH_BATCH") != "1" &&
           env("N2T_SSH_AUTO") != "0" && tcgetpgrp(STDIN_FILENO) == getpgrp();
}

struct Policy {
    const string &host;
    char config[PATH_MAX];
    n2t_ssh_policy ssh;
    explicit Policy(const string &host) : host(host)
    {
        int saved = n2t_ssh_policy_for_destination(host.c_str(), config, sizeof config, &ssh);
        if (saved < 0)
            throw std::system_error(-saved, std::generic_category(), "saved SSH policy");
    }

    void verify() const
    {
        if (strcmp(Policy(host).ssh.digest, ssh.digest))
            throw runtime_error("saved SSH policy changed");
    }

    Process rpc() const
    {
        Args cmd{"ssh", "-T", "-o", "BatchMode=yes"};
        if (*ssh.digest)
            cmd.insert(cmd.end(), {"-F", config});
        if (*ssh.digest || ssh.supplied)
            cmd.push_back("-oStrictHostKeyChecking=yes");
        if (ssh.supplied)
            cmd.insert(cmd.end(), {"-S", ssh.supplied, "-oControlMaster=no", "-oUpdateHostKeys=no"});
        else if (*ssh.digest)
            cmd.insert(cmd.end(), {"-S", ssh.control});
        cmd.insert(cmd.end(), {"--", host, remote_binary(host) + " _rpc"});
        Process process(std::move(cmd));
        process.capture_limit = limit;
        process.unset = {"N2T_PLUGIN_PATH"};
        return process;
    }
};

struct Settings {
    string files;
    bool strict = false, batch = false;

    explicit Settings(const string &host)
    {
        std::istringstream config(output({"ssh", "-G", "-T", "--", host}, 10, limit));
        for (string line; std::getline(config, line);) {
            auto sep = line.find(' ');
            if (sep == string::npos)
                continue;
            auto key = line.substr(0, sep), value = line.substr(sep + 1);
            if (key == "userknownhostsfile")
                files = value;
            if (key == "stricthostkeychecking")
                strict = value == "true" || value == "yes";
            if (key == "batchmode")
                batch = value == "true" || value == "yes";
        }
    }

    void apply(Process &ssh, const string &dir) const
    {
        // OpenSSH adds approved keys to the first file. Keep its configured trust sources.
        if (files.empty())
            throw runtime_error("cannot determine SSH known hosts files");
        // ssh -G drops quoting. Never reinterpret part of a path as a relative trust file.
        if (files.find_first_of("\t\r\\\"'") != string::npos)
            throw runtime_error("unsupported SSH known hosts path");
        for (auto i = files.find(' '); i != string::npos; i = files.find(' ', i + 1))
            if (files.front() != '/' || files[i + 1] != '/')
                throw runtime_error("ambiguous SSH known hosts paths");
        ssh.args.insert(
            ssh.args.end(),
            {"-o", strict ? "StrictHostKeyChecking=yes" : "StrictHostKeyChecking=ask", "-o",
             "UserKnownHostsFile=\"" + dir + "/known_hosts\"" + (files == "none" ? "" : " " + files)});
    }
};

bool can_prompt(int status, const string &log, bool saved)
{
    if (status != 255 || !interactive() || log.find("REVOKED HOST KEY") != string::npos ||
        log.find("REMOTE HOST IDENTIFICATION HAS CHANGED") != string::npos)
        return false;
    auto line = trim(log);
    if (!saved && line == "Host key verification failed.")
        return true;
    return line.find(": Permission denied (", line.rfind('\n') + 1) != string::npos &&
           line.compare(line.size() - 2, 2, ").") == 0;
}

string diagnostics(const string &path)
{
    std::ifstream file(path);
    string text;
    if (!file)
        return text;
    text.resize(64 * 1024);
    file.read(text.data(), text.size());
    text.resize(file.gcount());
    return text;
}

struct Connection {
    string dir, path;
    int signals[3] = {SIGINT, SIGHUP, SIGTERM};
    struct sigaction previous[3];
    std::unique_ptr<Child> master;

    Connection()
    {
        cancelled = 0;
        struct sigaction action{};
        action.sa_handler = cancel;
        for (int i = 0; i < 3; ++i)
            sigaction(signals[i], &action, &previous[i]);
    }
    ~Connection()
    {
        master.reset();
        std::error_code ec;
        if (!path.empty())
            fs::remove_all(dir, ec);
        for (int i = 0; i < 3; ++i)
            sigaction(signals[i], &previous[i], nullptr);
    }

    bool prepare()
    {
        char prefix_tmp[PATH_MAX];
        dir = string(n2t_tmp_dir(prefix_tmp)) + "/n2t-connect-XXXXXX";
        // OpenSSH expands tokens and environment variables even in quoted paths.
        // OpenSSH binds a temporary socket with a dot and 16 random characters.
        if (dir.find_first_of("%$\\\"'\t\r\n\v\f") != string::npos ||
            dir.size() + sizeof("/control") + 17 > N2T_SOCKET_PATH_CAP || !mkdtemp(dir.data()))
            return false;
        path = dir + "/control";
        return true;
    }

    string prepare_log()
    {
        if (!prepare())
            return {};
        auto log = dir + "/log";
        Fd file(open(log.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600));
        return file < 0 ? string() : log;
    }

    Env start(const Policy &policy, const string &helper = {})
    {
        auto &host = policy.host;
        auto &saved = policy.ssh;
        Process ssh({"ssh", "-M", "-N", "-T", "-n", "-S", path, "-o", "ControlPersist=no", "-o",
                     "ForkAfterAuthentication=no", "-o", "UpdateHostKeys=no"});
        bool tty = helper.empty(), batch_only = false;
        if (*saved.digest) {
            ssh.args.insert(ssh.args.end(), {"-oStrictHostKeyChecking=yes", "-F", policy.config});
        } else {
            Settings settings(host);
            batch_only = settings.batch;
            settings.apply(ssh, dir);
        }
        if (tty)
            ssh.vars = {{"SSH_ASKPASS_REQUIRE", "never"}};
        else {
            ssh.vars = {{"SSH_ASKPASS", helper}, {"SSH_ASKPASS_REQUIRE", "force"}};
            ssh.unset = {"SSH_ASKPASS_PROMPT"};
        }
        struct Restore {
            termios state;
            bool active;
            ~Restore()
            {
                if (active)
                    while (tcsetattr(STDIN_FILENO, TCSANOW, &state) < 0 && errno == EINTR) {}
            }
        } restore{};
        if (tty) {
            check(tcgetattr(STDIN_FILENO, &restore.state));
            restore.active = true;
        }
        double end = now() + 180;
        check_time(end);
        if (tty && (!interactive() || batch_only))
            throw runtime_error("interactive SSH disabled");
        policy.verify();
        ssh.args.insert(ssh.args.end(), {"-o", "BatchMode=no", "--", host});
        auto child = std::make_unique<Child>(ssh, -1, tty);
        while (!fs::is_socket(path) && !exited(child->pid)) {
            check_time(end);
            usleep(20000);
        }
        check_time(end);
        if (exited(child->pid))
            throw runtime_error("SSH connection failed");
        master = std::move(child);
        policy.verify();
        return {{"N2T_SSH_CONTROL_HOST", host}, {"N2T_SSH_CONTROL_PATH", path},
                {"N2T_SSH_CONTROL_POLICY", saved.digest}};
    }

    int run(Process app, bool foreground)
    {
        Child session(std::move(app), -1, foreground);
        while (!cancelled && !exited(session.pid))
            usleep(100000);
        return cancelled ? 1 : session.status();
    }
};
} // namespace

int connect_picker(string prefix)
{
    Connection connection;
    string helper = binary.parent_path() / "n2t-connect";
    if (access(helper.c_str(), X_OK))
        throw runtime_error("Install n2t-connect beside n2t or use n2t --host HOST with configured SSH");
    auto answer = output({helper, "--login"}, 300, 512);
    if (answer.empty())
        return 0;
    auto login = login_destination(answer);

    Process picker({binary, "--host", login, "picker"});
    picker.vars["N2T_PICKER_PREFIX"] = prefix;
    if (!connection.prepare())
        throw runtime_error("cannot create private SSH control directory");
    picker.vars.merge(connection.start(Policy(login), helper));
    return connection.run(std::move(picker), false);
}

int connect_ssh_app(const string &host, const Args &args)
{
    if (!interactive())
        return -1;
    Connection connection;
    Policy policy(host);
    auto log = connection.prepare_log();
    auto request = string(policy.ssh.digest) + "\n" + log;
    int pair[2];
    Fd reader, writer;
    if (!log.empty() && !n2t_socketpair(SOCK_DGRAM, pair, false)) {
        reader = Fd(pair[0]);
        writer = Fd(pair[1]);
    }
    if (reader < 0 ||
        send(reader, request.data(), request.size(), N2T_SEND_FLAGS) != ssize_t(request.size())) {
        // Still run the batch command directly, without the legacy master probes.
        check(setenv("N2T_SSH_ATTEMPT_FD", "", 1));
        return -1;
    }
    Process first(args);
    first.dup_fds.emplace_back(writer, 3);
    first.vars["N2T_SSH_ATTEMPT_FD"] = "3";
    int status = connection.run(std::move(first), true);
    auto text = diagnostics(log);
    unsigned char code;
    if (status && !cancelled && recv(reader, &code, 1, MSG_DONTWAIT) == 1 &&
        can_prompt(code, text, *policy.ssh.digest)) {
        Process retry(args);
        try {
            retry.vars = connection.start(policy);
        } catch (...) {
            std::cerr << safe(text, 64 * 1024) << "\n";
            throw;
        }
        return connection.run(std::move(retry), true);
    }
    if (!text.empty())
        std::cerr << safe(text, 64 * 1024) << "\n";
    return status;
}

struct SshLogin {
    std::unique_ptr<Connection> connection;
    ~SshLogin()
    {
        if (connection)
            for (auto key : {"N2T_SSH_CONTROL_PATH", "N2T_SSH_CONTROL_HOST", "N2T_SSH_CONTROL_POLICY"})
                unsetenv(key);
    }
};
static std::weak_ptr<SshLogin> first_rpc;

std::shared_ptr<SshLogin> ssh_login(const Args &args)
{
    if (!interactive())
        return {};
    auto end = std::find(args.begin(), args.end(), "--");
    if (std::find(args.begin(), end, "--json") != end ||
        std::none_of(args.begin(), end, [](const string &a) {
            return a == "--host" || a.rfind("--host=", 0) == 0;
        }))
        return {};
    auto login = std::make_shared<SshLogin>();
    first_rpc = login;
    return login;
}

Process ssh_rpc(const string &host)
{
    return Policy(host).rpc();
}

string capture_rpc(const string &host, const string &input, int seconds, string &errors)
{
    auto login = first_rpc.lock();
    first_rpc.reset();
    Policy policy(host);
    auto ssh = policy.rpc();
    if (!login)
        return ssh.capture(input, seconds, &errors);

    auto connection = std::make_unique<Connection>();
    auto log = connection->prepare_log();
    if (log.empty())
        return ssh.capture(input, seconds, &errors);
    // Only OpenSSH writes -E. Remote stderr, even an identical error followed by exit 255,
    // must never cause us to send a second copy of a request.
    ssh.args.insert(ssh.args.begin() + 1, {"-E", log});
    try {
        auto reply = ssh.capture(input, seconds, &errors);
        errors += diagnostics(log);
        return reply;
    } catch (const ProcessExit &e) {
        auto text = diagnostics(log);
        if (!can_prompt(e.status, text, *policy.ssh.digest)) {
            errors += text;
            throw;
        }
    }
    auto vars = connection->start(policy);
    login->connection = std::move(connection);
    for (auto &[key, value] : vars)
        check(setenv(key.c_str(), value.c_str(), 1));
    return ssh_rpc(host).capture(input, seconds, &errors);
}
} // namespace cli
