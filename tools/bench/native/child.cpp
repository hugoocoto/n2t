#include "common.hpp"
#include <sys/prctl.h>

Tree tree(int pid)
{
    Tree result;
    vector<int> todo{pid};
    while (!todo.empty()) {
        int id = todo.back();
        todo.pop_back();
        string p = "/proc/" + to_string(id);
        ifstream stat(p + "/stat");
        string line;
        if (!getline(stat, line) && !fs::exists(p))
            continue;
        require(!stat.fail() && line.rfind(')') != string::npos, "cannot read " + p + "/stat");
        auto f = split(line.substr(line.rfind(')') + 1));
        require(f.size() >= 22, "incomplete " + p + "/stat");
        Tree::key_type key{id, stoll(f[19])};
        if (result.count(key))
            continue;
        error_code error;
        fs::directory_iterator tasks(p + "/task", error);
        bool enumerated = false;
        for (auto &task : tasks) {
            ifstream kids(task.path() / "children");
            int child;
            while (kids >> child)
                todo.push_back(child);
            if (!kids.eof() || kids.bad()) {
                if (!fs::exists(task.path()))
                    continue;
                throw runtime_error("cannot read " + task.path().string() + "/children");
            }
            enumerated = true;
        }
        if (!enumerated && !fs::exists(p))
            continue;
        require(!error && enumerated, "cannot enumerate " + p + "/task");
        result[key] = {stoll(f[11]) + stoll(f[12]), max(0LL, stoll(f[21])) * sysconf(_SC_PAGESIZE)};
    }
    return result;
}

static pid_t wait_child(pid_t pid, int *status, int flags) noexcept
{
    pid_t rc;
    do {
        rc = waitpid(pid, status, flags);
    } while (rc < 0 && errno == EINTR);
    return rc;
}

pid_t Child::reap(int flags) noexcept
{
    auto rc = wait_child(pid, &status, flags);
    if (rc == pid || (rc < 0 && errno == ECHILD))
        pid = -1;
    return rc;
}

void Child::stop() noexcept
{
    if (pid <= 0 || reap(WNOHANG))
        return;
    kill(pid, SIGTERM);
    for (int i = 0; i < 200; i++) {
        if (reap(WNOHANG))
            return;
        usleep(10000);
    }
    if (!reap(WNOHANG)) {
        kill(pid, SIGKILL);
        if (reap(0) < 0 && errno != ECHILD)
            perror("waitpid");
    }
}

// Only the benchmark main thread launches and reaps children. Overlapping launches share a trial.
static unsigned active;
static int previous_subreaper;
static FILE *adopted;

static bool no_children() noexcept
{
    siginfo_t info{};
    int rc;
    do {
        rc = waitid(P_ALL, 0, &info, WEXITED | WNOHANG | WNOWAIT);
    } while (rc < 0 && errno == EINTR);
    return rc < 0 && errno == ECHILD;
}

TrialChildren::TrialChildren()
{
    if (!active) {
        require(no_children(), "benchmark requires exclusive child ownership");
        require(tree(getpid()).size() == 1, "cannot inspect benchmark process");
        require(signal(SIGCHLD, SIG_DFL) != SIG_ERR, "cannot reset SIGCHLD");
        checked(prctl(PR_GET_CHILD_SUBREAPER, &previous_subreaper));
        adopted = fopen("/proc/thread-self/children", "re");
        require(adopted, "cannot open adopted child list");
        if (fgetc(adopted) != EOF || ferror(adopted) || prctl(PR_SET_CHILD_SUBREAPER, 1) < 0) {
            fclose(adopted);
            throw runtime_error("cannot prepare adopted child cleanup");
        }
    }
    ++active;
}

TrialChildren::~TrialChildren()
{
    if (--active)
        return;
    // All launchers have finished. Only adopted children remain, including detached PTYs.
    double start = now();
    while (!no_children()) {
        rewind(adopted);
        int id;
        while (fscanf(adopted, "%d", &id) == 1)
            if (id > 0 && wait_child(id, nullptr, WNOHANG) == 0)
                kill(id, now() - start < 1 ? SIGTERM : SIGKILL);
        if (now() - start > 3) {
            fputs(ferror(adopted) || !feof(adopted) ? "cannot enumerate adopted children\n"
                                                   : "adopted child cleanup timed out\n", stderr);
            // The noexcept destructor cannot propagate a failed trial by throwing.
            exit(EXIT_FAILURE);
        }
        usleep(10000);
    }
    fclose(adopted);
    if (prctl(PR_SET_CHILD_SUBREAPER, previous_subreaper) < 0) {
        perror("restore child subreaper");
        exit(EXIT_FAILURE);
    }
}
