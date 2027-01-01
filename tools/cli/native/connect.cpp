#include "cli.hpp"
#include "n2t_tmp_internal.h"
#include "n2t_transport.h"
#include <sstream>

namespace cli
{
namespace
{
volatile sig_atomic_t cancelled;
void cancel(int) { cancelled = 1; }

// Keep the leader waitable until its whole group (including askpass) is stopped.
struct Child {
    pid_t pid;
    explicit Child(Process p, int io = -1)
    {
        p.supervised = true;
        pid = p.spawn(io);
    }
    ~Child()
    {
        kill(-pid, SIGTERM);
        double end = now() + 1;
        while (!exited(pid) && now() < end)
            usleep(10000);
        kill(-pid, SIGKILL);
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

string host_policy(Process &ssh, string host, string dir)
{
    char path[PATH_MAX];
    n2t_ssh_policy policy;
    int saved = n2t_ssh_policy_for_destination(host.c_str(), path, sizeof path, &policy);
    if (saved < 0)
        throw std::system_error(-saved, std::generic_category(), "saved SSH policy");
    if (saved) {
        ssh.args.insert(ssh.args.end(), {"-F", path, "--", host});
        return policy.digest;
    }
    // OpenSSH adds approved keys to the first file. Keep its configured trust sources.
    std::istringstream config(output({"ssh", "-G", "-T", "--", host}, 10, limit));
    string key = "userknownhostsfile ";
    string files;
    bool strict = false;
    for (string line; std::getline(config, line);) {
        if (line.rfind(key, 0) == 0)
            files = line.substr(key.size());
        if (line == "stricthostkeychecking true" || line == "stricthostkeychecking yes")
            strict = true;
    }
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
         "UserKnownHostsFile=\"" + dir + "/known_hosts\"" + (files == "none" ? "" : " " + files),
         "--", host});
    return {};
}
} // namespace

int connect_picker(string prefix)
{
    cancelled = 0;
    struct sigaction action{}, previous[3];
    action.sa_handler = cancel;
    int signals[] = {SIGINT, SIGHUP, SIGTERM};
    for (int i = 0; i < 3; ++i)
        sigaction(signals[i], &action, &previous[i]);
    string dir;
    struct Cleanup {
        char *path;
        int *signals;
        struct sigaction *previous;
        ~Cleanup()
        {
            std::error_code ec;
            if (path)
                fs::remove_all(path, ec);
            for (int i = 0; i < 3; ++i)
                sigaction(signals[i], &previous[i], nullptr);
        }
    } cleanup{nullptr, signals, previous};

    string helper = binary.parent_path() / "n2t-connect";
    if (access(helper.c_str(), X_OK))
        throw runtime_error("Install n2t-connect beside n2t or use n2t --host HOST with configured SSH");
    auto answer = output({helper, "--login"}, 300, 512);
    if (answer.empty())
        return 0;
    auto login = login_destination(answer);

    char prefix_tmp[PATH_MAX];
    dir = string(n2t_tmp_dir(prefix_tmp)) + "/n2t-connect-XXXXXX";
    // OpenSSH expands tokens and environment variables even in quoted paths.
    if (dir.find_first_of("%$\\\"'\t\r\n\v\f") != string::npos)
        throw runtime_error("unsupported SSH temporary directory");
    // OpenSSH binds a temporary socket with a dot and 16 random characters.
    if (dir.size() + sizeof("/control") + 17 > N2T_SOCKET_PATH_CAP)
        throw runtime_error("SSH control socket path too long");
    if (!(cleanup.path = mkdtemp(dir.data())))
        check(-1, "mkdtemp");
    string path = dir + "/control";
    Process ssh({"ssh", "-M", "-N", "-T", "-n", "-S", path, "-o", "ControlPersist=no", "-o",
                 "ForkAfterAuthentication=no", "-o", "BatchMode=no", "-o", "UpdateHostKeys=no"});
    auto policy = host_policy(ssh, login, dir);
    ssh.vars = {{"SSH_ASKPASS", helper}, {"SSH_ASKPASS_REQUIRE", "force"}};
    ssh.unset = {"SSH_ASKPASS_PROMPT"};
    Child master(ssh);
    double end = now() + 180;
    while (!fs::is_socket(path)) {
        check_time(end);
        if (exited(master.pid))
            throw runtime_error("SSH connection failed");
        usleep(20000);
    }

    Process picker({binary, "--host", login, "picker"});
    picker.vars = {{"N2T_SSH_CONTROL_HOST", login},
                   {"N2T_SSH_CONTROL_PATH", path},
                   {"N2T_SSH_CONTROL_POLICY", policy},
                   {"N2T_PICKER_PREFIX", prefix}};
    Child session(picker);
    while (!cancelled && !exited(session.pid))
        usleep(100000);
    return cancelled ? 1 : session.status();
}
} // namespace cli
