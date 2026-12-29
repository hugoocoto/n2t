#include "common.hpp"
int wrapper_main(int, char **);

static void child_fixture()
{
    alarm(10);
    signal(SIGTERM, SIG_DFL);
    close(STDIN_FILENO);
    {
        Child cat({"/bin/cat"});
        send_all(cat.in, "pipe\n");
        cat.in.reset();
        require(cat.line(3) == "pipe", "closed stdin");
        cat.wait();
    }
    thread([] {
        pid_t pid = fork();
        if (pid < 0)
            _exit(1);
        if (!pid) {
            alarm(10);
            if (setsid() < 0 || write(1, "ready\n", 6) != 6)
                _exit(1);
        }
        for (;;)
            pause();
    }).join();
}

static void test_child(const char *program)
{
    FD output;
    {
        Child sibling({"/bin/cat"});
        Child parent({program, "--child-fixture"});
        require(parent.line(5) == "ready" && tree(parent.pid).size() == 2, "worker child missing");
        parent.stop();
        parent.stop();
        output = move(parent.out);
        require(parent.pid < 0 && WIFSIGNALED(parent.status) && WTERMSIG(parent.status) == SIGTERM,
                "child status lost");
        send_all(sibling.in, "alive\n");
        sibling.in.reset();
        require(sibling.line(3) == "alive", "sibling interrupted");
        sibling.wait();
    }
    char byte;
    require(!read_some(output, &byte, 1, now() + 1), "worker child survived cleanup");
    require(waitpid(-1, nullptr, WNOHANG) < 0 && errno == ECHILD, "unreaped trial child");
}

int main(int argc, char **argv)
try {
    signal(SIGPIPE, SIG_IGN);
    bin = fs::canonical("/proc/self/exe").parent_path();
    string name = fs::path(argv[0]).filename();
    if (name == "ssh" || name == "nvim-clean")
        return wrapper_main(argc, argv);
    if (name == "test_bench") {
        if (argc == 2 && string(argv[1]) == "--child-fixture") {
            child_fixture();
            return 0;
        }
        test_child(argv[0]);
        test_path();
        test_replay();
        test_p72();
        cout << "PASS native benchmarks\n";
        return 0;
    }
    map<string, int (*)(int, char **)> programs = {
        {"pathbench", path_main},     {"fanout", fanout_main}, {"zstd_replay", replay_main},
        {"smoke_bridge", smoke_main}, {"run", run_main},       {"sdkbench", sdk_main},
        {"codec_compare", codec_main}};
    return programs.at(name)(argc, argv);
} catch (const invalid_argument &e) {
    cerr << e.what() << "\n";
    return 2;
} catch (const exception &e) {
    cerr << e.what() << "\n";
    return 1;
}
