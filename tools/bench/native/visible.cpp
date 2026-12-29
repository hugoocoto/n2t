#include "common.hpp"
#include <X11/Xutil.h>
#include <X11/extensions/XTest.h>
#include <pwd.h>
#include <sys/prctl.h>
#include <sys/random.h>
#include <termios.h>

static int responder()
{
    termios t{};
    checked(tcgetattr(0, &t));
    cfmakeraw(&t);
    checked(tcsetattr(0, TCSAFLUSH, &t));
    save("ready", "");
    for (bool red = false;; red = !red) {
        send_all(1,
                 red ? "\033[?25l\033[48;2;255;0;0m\033[2J" : "\033[?25l\033[48;2;0;255;0m\033[2J");
        char key;
        if (read(0, &key, 1) != 1 || key != (red ? 'g' : 'r'))
            return 1;
    }
}

static pid_t start(Strings args, int output = STDERR_FILENO)
{
    auto pid = checked(fork());
    if (!pid) {
        vector<char *> av;
        for (auto &s : args)
            av.push_back(s.data());
        av.push_back(nullptr);
        if (dup2(output, 1) >= 0)
            execvp(av[0], av.data());
        perror(av[0]);
        _exit(127);
    }
    return pid;
}

static Display *private_display(bool hd)
{
    // FamilyWild, empty address and display number, MIT cookie for this server only.
    string auth("\xff\xff\0\0\0\0\0\x12"
                "MIT-MAGIC-COOKIE-1\0\x10",
                28);
    char cookie[16];
    require(getrandom(cookie, sizeof cookie, 0) == sizeof cookie, "cookie generation failed");
    save(getenv("XAUTHORITY"), auth.append(cookie, sizeof cookie));
    // Pick a free display >= 100 so Xvfb -displayfd never probes :0 and collides with Xwayland.
    string chosen;
    for (int num = 100; num < 1000; num++) {
        string lock = "/tmp/.X" + to_string(num) + "-lock";
        string sock = "/tmp/.X11-unix/X" + to_string(num);
        if (access(lock.c_str(), F_OK) != 0 && access(sock.c_str(), F_OK) != 0) {
            chosen = ":" + to_string(num);
            break;
        }
    }
    require(!chosen.empty(), "no free Xvfb display");
    Pipe pipe;
    auto pid = start({"Xvfb", chosen, "-displayfd", "1", "-nolisten", "tcp", "-auth",
                      getenv("XAUTHORITY"), "-screen", "0", hd ? "1920x1080x24" : "1024x768x24"},
                     pipe.wr);
    pipe.wr.reset();
    string name = ":";
    char c;
    while (read_some(pipe.rd, &c, 1) && c != '\n')
        name += c;
    require(name.size() > 1 && name.find_first_not_of("0123456789", 1) == string::npos,
            "Xvfb failed");
    checked(setenv("DISPLAY", name.c_str(), 1));
    auto d = XOpenDisplay(name.c_str());
    require(d, "cannot open Xvfb");
    ucred peer{};
    socklen_t len = sizeof peer;
    checked(getsockopt(ConnectionNumber(d), SOL_SOCKET, SO_PEERCRED, &peer, &len));
    require(peer.pid == pid && peer.uid == getuid(), "unexpected X11 peer");
    return d;
}

static void ssh_fixture(string dir)
{
    auto pw = getpwuid(getuid());
    require(pw, "unknown user");
    for (auto key : {"host", "user"}) {
        auto pid = start({"ssh-keygen", "-q", "-t", "ed25519", "-N", "", "-f", key});
        int status;
        checked(waitpid(pid, &status, 0));
        require(!status, "ssh-keygen failed");
    }
    fs::create_symlink(bin / "n2t", "n2t");
    fs::create_symlink(fs::canonical("/proc/self/exe"), "ssh");
    save("known_hosts", "visible " + file("host.pub"));
    save("sshd.conf",
         "HostKey " + dir + "/host\nAuthorizedKeysFile " + dir + "/user.pub\nAllowUsers " +
             pw->pw_name +
             "\nAuthenticationMethods publickey\nUsePAM no\nStrictModes no\nLogLevel "
             "ERROR\nDisableForwarding yes\nPermitTTY no\nPermitUserRC no\nForceCommand " +
             dir + "/n2t bridge --socket " + dir + "/sock\n");
    string sshd = access("/usr/sbin/sshd", X_OK) == 0 ? "/usr/sbin/sshd" : "/usr/bin/sshd";
    save("ssh.conf", "User " + string(pw->pw_name) + "\nProxyCommand " + sshd + " -i -e -f " + dir +
                         "/sshd.conf\nIdentityFile " + dir + "/user\nUserKnownHostsFile " + dir +
                         "/known_hosts\nGlobalKnownHostsFile none\nStrictHostKeyChecking "
                         "yes\nIdentityAgent none\nIdentitiesOnly yes\nBatchMode yes\n");
    checked(setenv("PATH", (dir + ":/usr/bin:/bin").c_str(), 1));
}

static J idle_viewer(pid_t gui)
{
    struct Counters {
        Num ns, switches;
    };
    auto snapshot = [gui] {
        map<fs::path, Counters> tasks;
        for (auto &entry : fs::directory_iterator("/proc/" + to_string(gui) + "/task")) {
            auto path = entry.path();
            auto &c = tasks[path];
            require(bool(ifstream(path / "schedstat") >> c.ns), "missing GUI schedstat");
            ifstream status(path / "status");
            string key;
            while (status >> key && key != "voluntary_ctxt_switches:")
                status.ignore(65536, '\n');
            require(bool(status >> c.switches), "missing GUI voluntary switches");
        }
        return tasks;
    };
    this_thread::sleep_for(chrono::seconds(3));
    auto before = snapshot();
    double start = now();
    this_thread::sleep_for(chrono::seconds(10));
    auto after = snapshot();
    double seconds = now() - start;
    Num ns = 0, switches = 0;
    require(before.size() == after.size(), "GUI thread count changed");
    for (auto &[path, c] : after) {
        auto it = before.find(path);
        require(it != before.end() && c.ns >= it->second.ns && c.switches >= it->second.switches,
                "GUI thread or counters changed unexpectedly");
        ns += c.ns - it->second.ns;
        switches += c.switches - it->second.switches;
    }
    return obj({{"seconds", seconds},
                {"cpu_ms", ns / 1e6},
                {"cpu_pct_one_core", ns / 1e7 / seconds},
                {"voluntary_switches", switches},
                {"voluntary_switches_per_s", switches / seconds}});
}

static void trial(const Args &args, int n, string dir)
{
    string mode = args.pos[0], browser = args.get("browser");
    bool hd = args.has("hd");
    if (args.has("video")) {
        fs::copy_file(args.get("video"), dir + "/clip.webm");
        fs::copy_file(here / "playback.html", dir + "/playback.html");
    }
    checked(clearenv());
    require(freopen("/dev/null", "r", stdin), "cannot detach stdin");
    for (auto key : {"HOME", "TMPDIR", "XDG_RUNTIME_DIR", "XDG_CONFIG_HOME"})
        checked(setenv(key, dir.c_str(), 1));
    checked(setenv("PATH", "/usr/bin:/bin", 1));
    checked(setenv("XAUTHORITY", (dir + "/auth").c_str(), 1));
    checked(setenv("SDL_VIDEO_DRIVER", "x11", 1));
    checked(setenv("SDL_RENDER_DRIVER", "software", 1));
    fs::current_path(dir);
    auto d = private_display(hd);
    int cx = DisplayWidth(d, 0) / 2, cy = DisplayHeight(d, 0) / 2;
    string width = hd ? "1920" : "960", height = hd ? "1080" : "640";
    Window rootwin = DefaultRootWindow(d), target = rootwin;
    bool direct = mode == "baseline", animate = !browser.empty();
    pid_t gui = -1;
    Display *spectator = nullptr;
    auto paint = [&](unsigned color) {
        auto gc = DefaultGC(d, 0);
        XSetForeground(d, gc, color);
        XFillRectangle(d, rootwin, gc, 510, 382, 4, 4);
    };
    if (direct) {
        XSelectInput(d, rootwin, KeyPressMask);
        paint(0xff00);
    } else {
        string uri = "unix://" + dir + "/sock";
        start({bin / "n2t-server", "--socket", dir + "/sock"});
        while (!fs::is_socket("sock")) {
            remaining(deadline);
            usleep(10000);
        }
        string session = "visible";
        if (animate) {
            string url = "file://" + dir + "/playback.html";
            if (!args.has("video")) {
                auto server = start({"lua", here / "animation.lua"});
                while (!fs::exists("port")) {
                    require(!checked(waitpid(server, nullptr, WNOHANG)), "animation server exited");
                    remaining(deadline);
                    usleep(10000);
                }
                url = "http://127.0.0.1:" + file("port") + "/";
            }
            if (browser == "web") {
                checked(setenv("CHROME_DEVEL_SANDBOX", BENCH_CEF_DIR "/chrome-sandbox", 1));
                session = "n2t-web";
                start({bin / "n2t-web", "--connect", uri, url});
            } else {
                bool wl = browser == "wl";
                session = wl ? "Wayland" : "X11";
                start({bin / ("n2t-" + browser), "--connect", uri, "--width", width, "--height", height,
                       "--", args.get("chromium", "chromium"),
                       wl ? "--ozone-platform=wayland" : "--ozone-platform=x11",
                       "--no-first-run", "--disable-background-networking",
                       "--user-data-dir=" + dir + "/profile",
                       "--app=" + url, "--start-maximized"});
            }
        } else {
            fs::create_symlink(fs::canonical("/proc/self/exe"), "responder");
            start({bin / "n2t-term", "--connect", uri, "--session", "visible", "--shell",
                   dir + "/responder"});
            while (!fs::exists("ready")) {
                remaining(deadline);
                usleep(10000);
            }
        }
        if (mode == "ssh") {
            ssh_fixture(dir);
            uri = "ssh://visible";
        }
        gui = start({bin / "n2t-gui", "--connect", uri, "--session", session,
                     "--width", animate ? width : "800", "--height", animate ? height : "480"});
        if (args.has("spectator")) {
            ssh_fixture(dir);
            checked(setenv("XAUTHORITY", (dir + "/spectator.auth").c_str(), 1));
            spectator = private_display(hd);
            start({bin / "n2t-gui", "--connect", "ssh://visible", "--session", session,
                   "--read-only", "--width", width, "--height", height});
        }
    }
    vector<double> gaps;
    int previous = -1;
    bool measuring = false;
    double first = 0, last = 0;
    auto center = [&](Display *display) {
        auto img = XGetImage(display, DefaultRootWindow(display), cx, cy, 1, 1, AllPlanes, ZPixmap);
        require(img, "XGetImage failed");
        auto rgb = XGetPixel(img, 0, 0);
        XDestroyImage(img);
        return rgb;
    };
    int remote_frame = -1;
    double remote_check = 0, remote_last = 0;
    vector<double> remote_gaps;
    auto pixel = [&]() {
        if (spectator && measuring && now() >= remote_check) {
            auto rgb = center(spectator);
            require((rgb >> 8) == 0xff00 || (rgb >> 8) == 0xff, "lost spectator marker");
            int frame = rgb & 255;
            double current = now();
            remote_check = current + 0.004;
            if (remote_frame != frame) {
                if (remote_last) remote_gaps.push_back((current - remote_last) * 1000);
                remote_last = current;
                remote_frame = frame;
            }
        }
        auto rgb = center(d);
        if (animate) {
            require(!measuring || (rgb >> 8) == 0xff00 || (rgb >> 8) == 0xff, "lost animation marker");
            int frame = rgb & 255;
            if (frame != previous) {
                double current = now();
                if (last) gaps.push_back((current - last) * 1000);
                last = current;
                previous = frame;
            }
            rgb &= 0xffff00;
        }
        return rgb;
    };
    double end = now() + (animate ? 20 : 8);
    while (pixel() != 0xff00 || (spectator && (center(spectator) >> 8) != 0xff)) {
        remaining(end);
        usleep(10000);
    }
    if (!direct) {
        int x, y;
        XTranslateCoordinates(d, rootwin, rootwin, cx, cy, &x, &y, &target);
        require(target, "no viewer");
    }
    XSetInputFocus(d, target, RevertToParent, CurrentTime);
    XSync(d, False);
    if (args.has("video"))
        usleep(3000000);
    J result = obj({{"mode", mode}, {"warmup", 6}});
    if (mode == "idle")
        result["gui_idle"] = idle_viewer(gui);
    vector<double> samples;
    J raw(Json::arrayValue);
    for (int i = 0; i < n + 6; i++) {
        if (animate && i == 6) {
            measuring = true;
            gaps.clear();
            first = now();
            last = 0;
        }
        unsigned color = i % 2 ? 0xff00 : 0xff0000;
        auto code = XKeysymToKeycode(d, i % 2 ? XK_g : XK_r);
        require(code && pixel() == (color ^ 0xffff00), "unexpected pre-key pixel");
        if (mode == "idle")
            usleep(300000 + (i * 7919) % 30000);
        double t = now();
        require(XTestFakeKeyEvent(d, code, True, 0) && XTestFakeKeyEvent(d, code, False, 0),
                "XTest failed");
        XFlush(d);
        if (direct) {
            XEvent e;
            XMaskEvent(d, KeyPressMask, &e);
            require(e.type == KeyPress && e.xkey.keycode == code, "wrong key");
            paint(color);
        }
        while (pixel() != color) {
            remaining(t + 2);
            usleep(100);
        }
        double ms = (now() - t) * 1000;
        if (i == 0 && mode == "idle")
            result["first_key_ms"] = ms;
        if (i >= 6) {
            samples.push_back(ms);
            raw.append(ms);
        }
        // Sweep the phase relative to periodic redraws.
        if (animate) {
            double until = now() + 0.05 + (i * 7919) % 20000 / 1e6;
            while (now() < until) {
                usleep(1000);
                pixel();
            }
        } else if (mode != "idle")
            usleep(10000 + (i * 7919) % 20000);
    }
    double finished = now();
    if (gui > 0) {
        kill(gui, SIGTERM);
        checked(waitpid(gui, nullptr, 0));
    }
    if (spectator) {
        XCloseDisplay(spectator);
        require(!remote_gaps.empty() && finished - remote_last < 1, "spectator stalled");
        result["spectator_fps"] = remote_gaps.size() / (finished - first);
        result["spectator_gap_p95_ms"] = ::rank(remote_gaps, 95);
        for (auto gap : remote_gaps)
            result["spectator_gaps_ms"].append(gap);
    }
    XCloseDisplay(d);
    if (animate) {
        require(!gaps.empty(), "no animation frames");
        require(finished - last < 1, "animation stalled");
        result["browser"] = browser;
        result["workload"] = args.has("video") ? "playback" : "canvas";
        result["viewport"] = width + "x" + height;
        result["visible_fps"] = (gaps.size() + 1) / (finished - first);
        result["gap_p95_ms"] = ::rank(gaps, 95);
        for (auto gap : gaps)
            result["gaps_ms"].append(gap);
    }
    result["samples_ms"] = raw;
    result["median_ms"] = median(samples);
    result["p95_ms"] = ::rank(samples, 95);
    result["p99_ms"] = ::rank(samples, 99);
    result["max_ms"] = ::rank(samples, 100);
    cout << json(result) << flush;
}

static volatile sig_atomic_t interrupted;
static void cancel(int)
{
    interrupted = 1;
}

int main(int argc, char **argv)
try {
    auto name = fs::path(argv[0]).filename();
    if (name == "responder")
        return responder();
    if (name == "ssh") {
        execl("/usr/bin/ssh", "ssh", "-F", "ssh.conf", "-T", "visible", "n2t bridge", nullptr);
        return 127;
    }
    Args args(argc, argv, "baseline|local|idle|ssh [--samples N] [--browser web|wl|x11] [--hd] [--spectator] "
                          "[--chromium PATH] [--video CLIP.webm]", "hd spectator", "samples browser chromium video");
    int n = args.integer("samples", 100);
    valid(args.pos.size() == 1 &&
              (args.pos[0] == "local" || args.pos[0] == "baseline" || args.pos[0] == "idle" ||
               args.pos[0] == "ssh") &&
              n >= 1 && n <= 500,
          "expected baseline|local|idle|ssh and 1..500 samples");
    string browser = args.get("browser");
    valid(!args.has("browser") || ((browser == "web" || browser == "wl" || browser == "x11") &&
          (args.pos[0] == "local" || args.pos[0] == "ssh")), "browser requires web|wl|x11 and local|ssh");
    valid(!args.has("spectator") || (args.pos[0] == "local" && !browser.empty() && n >= 2),
          "--spectator requires a local browser and at least two samples");
    valid(!args.has("hd") || !browser.empty(), "--hd requires --browser");
    valid(!(args.has("video") || args.has("chromium")) || browser == "wl" || browser == "x11",
          "--video and --chromium require --browser wl or x11");
    valid(!args.has("video") || fs::is_regular_file(args.get("video")), "expected a video file");
    valid(!args.has("chromium") || fs::path(args.get("chromium")).is_absolute(),
          "expected an absolute browser path");
    bin = fs::canonical("/proc/self/exe").parent_path().parent_path();
    require(access("/proc/thread-self/children", R_OK) == 0, "Linux procfs required");
    signal(SIGCHLD, SIG_DFL);
    checked(prctl(PR_SET_CHILD_SUBREAPER, 1));
    for (int sig : {SIGINT, SIGTERM, SIGHUP})
        signal(sig, cancel);
    Temp tmp;
    deadline = now() + 45;
    if (args.pos[0] == "idle")
        deadline += 13 + (n + 6) * 0.330;
    if (!browser.empty()) deadline += 20 + (n + 6) * 0.4;
    auto worker = checked(fork());
    if (!worker) {
        for (int sig : {SIGINT, SIGTERM, SIGHUP})
            signal(sig, SIG_DFL);
        auto dir = exchange(tmp.path, {}); // Only the supervisor removes the directory.
        trial(args, n, dir);
        return 0;
    }
    int status = 1;
    double end = deadline + 5;
    while (!interrupted && now() < end && !checked(waitpid(worker, &status, WNOHANG)))
        usleep(10000);
    // PTY and sshd children can leave their process group. Only signal our own unreaped children.
    double stop = now();
    for (;;) {
        int child;
        ifstream children("/proc/thread-self/children");
        while (children >> child)
            kill(child, now() - stop < 1 ? SIGTERM : SIGKILL);
        pid_t result;
        while ((result = waitpid(-1, nullptr, WNOHANG)) > 0) {
        }
        if (result < 0 && errno == ECHILD)
            break;
        require(now() - stop < 3, "cleanup timed out");
        usleep(10000);
    }
    require(!status && !interrupted, "trial failed, interrupted or timed out");
    return 0;
} catch (const exception &e) {
    cerr << e.what() << "\n";
    return 1;
}
