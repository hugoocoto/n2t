#include "display.hpp"
#include <cerrno>
#include <csignal>
#include <pwd.h>
#ifdef __linux__
#include <sched.h>
#endif

namespace smoke
{
static string quote(const string &value)
{
    string s = "'";
    for (char c : value)
        s += c == '\'' ? "'\\''" : string(1, c);
    return s + "'";
}
struct Remote : Fixture {
    string sshd = access("/usr/sbin/sshd", X_OK) == 0 ? "/usr/sbin/sshd" : "/usr/bin/sshd";
    Path remote = root / "remote", shell = remote / "shell";
    Remote(bool gui = false)
    {
        cwd = root / "client";
        manager_home = remote;
        for (auto home : {cwd, remote})
            fs::create_directory(home);
        env = environment(cwd);
        env["PATH"] = cwd.string() + ":/bin:/usr/bin";
        configure(gui);
        install_cli(!gui);
        cli = cli + Args{"--host", "n2t-smoke"};
        if (gui) {
            for (auto key : {"DISPLAY", "XAUTHORITY"})
                if (getenv(key))
                    env[key] = getenv(key);
            env["SDL_VIDEO_DRIVER"] = "x11";
            env["SDL_RENDER_DRIVER"] = "software";
        } else
            env["EXIT_REASON"] = "close";
    }
    void configure(bool gui)
    {
        // One private, pipe-connected sshd per call. No listening port or user config.
        auto pw = getpwuid(getuid());
        CHECK(pw);
        string user = pw->pw_name;
        string dir = root;
        for (auto key : {"host", "user"})
            run({"ssh-keygen", "-q", "-t", "ed25519", "-N", "", "-f", root / key}, env, cwd);
        write_file(root / "known_hosts", "n2t-smoke " + read_file(root / "host.pub"));
        auto clean = environment(remote);
        clean["SHELL"] = shell;
        clean["PATH"] = build.string() + ":/bin:/usr/bin";
        string exec = "exec env -i";
        for (auto &[key, val] : clean)
            exec += " " + quote(key + "=" + val);
        write_file(root / "remote-command",
                   "#!/bin/sh\ncd " + quote(remote) +
                       " || exit 1\n"
                       "case \"$SSH_ORIGINAL_COMMAND\" in\n"
                       "  'n2t _rpc')\n"
                       "    if [ -f rpc-requests ]; then\n"
                       "      (tee -a rpc-requests; echo >> rpc-requests) | " +
                       exec +
                       " n2t _rpc\n      exit $?\n    fi\n    " +
                       exec +
                       " n2t _rpc ;;\n"
                       "  'n2t _view '*) key=${SSH_ORIGINAL_COMMAND##* }\n"
                       "    if [ -f \"../client/display-$key\" ]; then echo $$ > bridge.pid;\n"
                       "    else echo $$ > events.pid; fi\n    " +
                       exec + " n2t _view \"${SSH_ORIGINAL_COMMAND#n2t _view }\" ;;\n"
                       "  'n2t bridge') " +
                       exec +
                       " n2t bridge ;;\n"
                       "  *) exit 2 ;;\nesac\n",
                   true);
        write_file(root / "sshd.conf",
                   "HostKey " + dir + "/host\nAuthorizedKeysFile " + dir + "/user.pub\nAllowUsers " +
                       user +
                       "\n"
                       "AuthenticationMethods publickey\nUsePAM no\nStrictModes no\nLogLevel ERROR\n"
                       "DisableForwarding yes\nPermitTTY no\nPermitUserRC no\n" +
                       (gui ? "" : "MaxSessions 1\n") + "ForceCommand " +
                       dir + "/remote-command\n");
        write_file(root / "ssh.conf",
                   "User " + user + "\nProxyCommand " + sshd + " -i -e -f " + dir +
                       "/sshd.conf\n"
                       "IdentityFile " +
                       dir + "/user\nUserKnownHostsFile " + dir +
                       "/known_hosts\n"
                       "GlobalKnownHostsFile none\nStrictHostKeyChecking yes\nUpdateHostKeys no\n"
                       "IdentityAgent none\nIdentitiesOnly yes\nBatchMode yes\n");
        write_file(cwd / "ssh",
                   "#!/bin/sh\n"
                   // Only SDL inherits the desktop close fd. Both bridges use _view.
                   "case \"$*\" in *'n2t _view '*)\n"
                   "  if [ -n \"$N2T_DESKTOP_CLOSE_FD\" ]; then\n"
                   "    command=$*; : > \"display-${command##* }\"\n"
                   "    echo $$ >> attempts\n"
                   "  fi\n"
                   "  if [ -e stall ]; then exec sleep 30; fi ;;\n"
                   "esac\n[ ! -e offline ] || exit 255\nexec /usr/bin/ssh -F " + dir +
                       "/ssh.conf \"$@\"\n",
                   true);
    }
    std::pair<Process &, Window> open(const Args &args)
    {
        auto before = windows();
        auto &p = launch(args);
        Window added = 0;
        wait_for(
            [&] {
                p.alive();
                auto current = windows();
                if (current.size() != before.size() + 1)
                    return false;
                for (auto w : before)
                    if (std::find(current.begin(), current.end(), w) == current.end())
                        return false;
                added = new_window(before);
                XWindowAttributes attr{};
                if (!XGetWindowAttributes(display, added, &attr) || attr.map_state != IsViewable)
                    return false;
                auto frame = capture(added, 0, 0, attr.width, attr.height);
                return std::count(frame.begin(), frame.end(), green) > 100;
            },
            "mapped remote window and frame", 10);
        return {p, added};
    }
};

static const char reconnect_shell[] = R"sh(#!/bin/sh
printf '\033[48;2;0;255;0mREADY\033[0m\r\n'
while read line; do
    echo "$line" >> "$HOME/input"
    printf '\033[48;2;255;128;0mUPDATED\033[0m\r\n'
done
)sh";

void ssh_loss_test()
{
#ifdef __linux__
    test("managed SSH reconnect after silent TCP loss", [] {
        CHECK(unshare(CLONE_NEWNET) == 0);
        Remote f(true);
        run({"ip", "link", "set", "lo", "up"}, f.env, f.cwd);
        auto server = f.root / "sshd.conf", client = f.root / "ssh.conf";
        auto pid = f.root / "sshd.pid";
        write_file(server, "ListenAddress 127.0.0.1:2222\nPidFile " + pid.string() + "\n" +
                               read_file(server));
        write_file(client, "ProxyCommand none\nHostName 127.0.0.1\nPort 2222\nHostKeyAlias n2t-smoke\n"
                           "ServerAliveInterval 1\nServerAliveCountMax 1\nConnectTimeout 2\n" +
                               read_file(client));
        auto &sshd = f.start({f.sshd, "-D", "-e", "-f", server});
        wait_for([&] {
            sshd.alive();
            return fs::exists(pid);
        }, "loopback sshd");

        write_file(f.shell, reconnect_shell, true);
        auto [writer, w] = f.open({"term", "--shell", f.shell});
        auto row = f.term(1, true);
        focus(w);
        run({"tc", "qdisc", "add", "dev", "lo", "root", "netem", "loss", "100%"}, f.env, f.cwd);
        wait_for([&] {
            writer.alive();
            return lines(read_file(f.cwd / "attempts")).size() > 1 && !pixels(green) &&
                   pixels(0xd4be98) > 100; // GUI status text
        }, "reconnect screen during packet loss");
        CHECK(only_window() == w);
        type("old");
        tap(XK_Return);
        run({"tc", "qdisc", "del", "dev", "lo", "root"}, f.env, f.cwd);
        wait_for([] { return pixels(green) > 100; }, "restored SSH frame", 15);
        CHECK(only_window() == w && f.single() == row);
        type("new");
        tap(XK_Return);
        wait_for([] { return pixels(orange) > 100; }, "new SSH input");
        wm_request(w);
        CHECK(writer.wait() == 0 && read_file(f.remote / "input") == "new\n");
    });
#else
    fail("smoke-ssh-loss requires Linux network namespaces");
#endif
}

#ifndef N2T_SMOKE_CONNECT
void ssh_tests()
{
    test("remote CLI", [] {
        Remote f;
        auto folder = f.remote / "remote café";
        fs::create_directory(folder);
        write_file(f.shell, "#!/bin/sh\npwd > \"$HOME/started\"\necho READY\nexec cat\n", true);
        Args args = {"term", folder.filename(), "--shell", f.shell, "--name", "猫 café 🚀"};
        auto result = f.command(args);
        auto row = f.term(0, true, "猫 café 🚀");
        string id = row["id"].asString(), name = row["name"].asString();
        CHECK(result == id + " False close");
        CHECK(trim(read_file(f.remote / "started")) == folder);
        CHECK(fs::is_socket(f.remote / "n2t.sock") && !fs::exists(f.cwd / "n2t.sock"));
        CHECK(f.command({"attach", id, "--read-only"}) == id + " True close");
        f.command({"unpin", name});
        CHECK(f.single()["persistent"] == false);
        f.env["EXIT_REASON"] = "detach";
        CHECK(f.command({"attach", name}) == id + " False detach");
        f.env["EXIT_REASON"] = "close";
        CHECK(f.single() == row);
        f.command({"stop", id});
        CHECK(f.sessions().empty());
        auto launched = f.command(args + Args{"--detach"});
        auto detached = f.term(0, true);
        CHECK(launched == detached["id"].asString() + " " + detached["name"].asString());
    });
    test("remote CLI and bridge over ControlPersist", [] {
        Remote f;
        auto requests = f.remote / "rpc-requests";
        write_file(requests);
        auto config = f.root / "ssh.conf";
        write_file(config, "ControlMaster auto\nControlPath " + f.root.string() +
                               "/n2t-%C\nControlPersist 30s\n" + read_file(config));
        CHECK(f.sessions().empty());
        // Only the authenticated master can open channels once the private key is gone.
        CHECK(fs::remove(f.root / "user"));
        write_file(f.shell, "#!/bin/sh\nexec cat\n", true);
        f.command({"term", "--shell", f.shell, "--name", "control-persist", "--detach"});
        auto row = f.term(0, true, "control-persist");
        auto id = row["id"].asString();
        CHECK(f.command({"attach", id}) == id + " False close");
        CHECK(f.command({"attach", id, "--read-only"}) == id + " True close");
        // The bridge occupies the only session slot, so the default must omit lease offers.
        int attaches = 0;
        for (const auto &line : lines(read_file(requests))) {
            auto request = json(line);
            CHECK(!request.isMember("_ssh_lease_offer") && request["op"] != "renew");
            if (request["op"] == "attach")
                ++attaches;
        }
        CHECK(attaches == 2);
        CHECK(f.single() == row);
        f.command({"stop", id});
        CHECK(f.sessions().empty());
        run({"ssh", "-O", "exit", "n2t-smoke"}, f.env, f.cwd);

        // Invoke the viewer directly so a failed list RPC cannot mask a working bridge.
        Args viewer = {f.cwd / "n2t-gui", "--connect", "ssh://n2t-smoke", "--session", id};
        for (const auto &args : {f.cli + Args{"list"}, viewer}) {
            auto result = run(args, f.env, f.cwd, 5, false);
            CHECK(result.status != 0 && has(result.err, "Permission denied"));
        }
    });
    test("remote CLI reconnects after ControlPersist idle expiry", [] {
        Remote f;
        auto config = f.root / "ssh.conf";
        auto socket = f.root / "master";
        write_file(config, "ControlMaster auto\nControlPath " + socket.string() +
                               "\nControlPersist 2s\n" + read_file(config));
        CHECK(f.sessions().empty() && fs::is_socket(socket));
        wait_for([&] { return !fs::exists(socket); }, "idle master expiry", 10);
        CHECK(f.sessions().empty() && fs::is_socket(socket));
        run({"ssh", "-O", "exit", "n2t-smoke"}, f.env, f.cwd);
    });
    if (!getenv("N2T_TEST_DISPLAY"))
        return;
    test("remote coordinator loss expires active and hidden leases", [] {
        Remote f(true);
        f.env["N2T_SSH_LEASES"] = "1";
        fs::create_directories(f.cwd / ".config/n2t");
        write_file(f.cwd / ".config/n2t/cli.lua", "return {remote_persistent=false}");
        auto shell_pid = f.remote / "shell.pid";
        write_file(f.shell, R"sh(#!/bin/sh
echo $$ > "$HOME/shell.pid"
printf '\033[48;2;0;255;0mREADY\033[0m\r\n'
exec cat
)sh", true);
        Args term = {"term", "--temporary", "--shell", f.shell};
        // Leave time for an in-flight renewal and keep the active app available after the hidden one exits.
        auto [coordinator, w] = f.open(term + Args{"--name", "hidden", "--timeout", "15"});
        auto hidden_pid = std::stoi(read_file(shell_pid));
        CHECK(hidden_pid > 1 && kill(hidden_pid, 0) == 0);
        auto hidden = f.term(1, false, "hidden");
        focus(w);
        shortcut('c');
        Rows rows;
        wait_for([&] {
            coordinator.alive();
            rows = f.sessions();
            return rows.size() == 2 && viewers(rows) == vector<int>{1, 1};
        }, "both remote tabs");
        CHECK(only_window() == w);
        CHECK(rows[0] == hidden || rows[1] == hidden);
        const auto &active = rows[rows[0] == hidden ? 1 : 0];
        CHECK(active["program"] == "term" && active["persistent"] == false &&
              !active["launch_id"].asString().empty() && active["launch_id"] != hidden["launch_id"]);

        CHECK(kill(coordinator.pid, SIGKILL) == 0 && coordinator.wait() == 128 + SIGKILL);
        // The destination owns the desktop until its 45-second window lease expires.
        wait_for([] { return windows().empty(); }, "window after coordinator death", 60);
        // Observe the short-grace shell exit before making any more management requests.
        wait_for([&] { return kill(hidden_pid, 0) < 0 && errno == ESRCH; }, "hidden lease expiry", 75);
        // An unnamed tab follows its foreground process. Track the launch across title changes.
        auto grace = f.term(0, false);
        CHECK(grace["launch_id"] == active["launch_id"] && grace["expires_in"].asUInt() > 0);
        auto [reattached, restored] = f.open({"attach", active["id"].asString()});
        auto restored_row = f.term(1, false);
        CHECK(restored_row["id"] == active["id"] && restored_row["launch_id"] == active["launch_id"]);
        wm_request(restored);
        CHECK(reattached.wait() == 0 && f.sessions().empty());
    });
    test("remote lifetime precedence for direct, new-tab and folder terminals", [] {
        Remote f(true);
        auto folder = f.remote / "code/orchid.猫";
        fs::create_directories(folder);
        for (auto home : {f.cwd, f.remote})
            fs::create_directories(home / ".config/n2t");
        write_file(f.cwd / ".config/n2t/cli.lua", "return {timeout=7,remote_persistent=false}");
        auto config = f.remote / ".config/n2t/cli.lua";
        write_file(config, "return {timeout=0,remote_persistent=true}");
        write_file(f.shell, R"sh(#!/bin/sh
pwd > "$HOME/started"
printf '\033[48;2;0;255;0mREADY\033[0m\r\n'
exec cat
)sh", true);
        for (bool overridden : {true, false}) {
            if (!overridden)
                CHECK(fs::remove(config));
            auto close_and_check = [&](Process &viewer, Window w, const Rows &rows) {
                for (auto &row : rows) {
                    CHECK(row["program"] == "term" && row["viewers"] == 1 &&
                          row["persistent"] == overridden);
                    if (!overridden)
                        f.command({"pin", row["id"].asString()});
                }
                wm_request(w);
                CHECK(viewer.wait(10) == 0);
                CHECK(f.sessions().size() == rows.size());
                // Unpin without viewers to observe the launch grace period.
                for (auto &row : rows)
                    f.command({"unpin", row["id"].asString()});
                if (!overridden) {
                    auto expiring = f.sessions();
                    CHECK(expiring.size() == rows.size());
                    for (auto &row : expiring) {
                        CHECK(row["expires_in"].asUInt() >= 6 && row["expires_in"].asUInt() <= 7);
                        f.command({"stop", row["id"].asString()});
                    }
                }
                CHECK(f.sessions().empty());
            };
            auto [direct, window] = f.open({"term"});
            f.term(1, overridden);
            focus(window);
            shortcut('c');
            Rows tabs;
            wait_for([&] {
                tabs = f.sessions();
                return tabs.size() == 2 && viewers(tabs) == vector<int>{1, 1};
            }, "remote new tab");
            close_and_check(direct, window, tabs);
            fs::remove(f.remote / "started");
            auto &viewer = f.launch({"picker", "--folders"});
            wait_for([&] {
                viewer.alive();
                return windows().size() == 1 && picker_selected();
            }, "remote folder selection", 10);
            auto w = only_window();
            XSync(display, True); // X11 may reuse a previous window ID.
            XSelectInput(display, w, StructureNotifyMask);
            focus(w);
            type("orchid");
            tap(XK_Return);
            wait_for([&] {
                return windows() == Windows{w} && !picker_selected() &&
                       fs::exists(f.remote / "started") && !read_file(f.remote / "started").empty();
            }, "remote folder tab", 10);
            CHECK(trim(read_file(f.remote / "started")) == folder);
            XEvent event{};
            CHECK(!XCheckTypedWindowEvent(display, w, UnmapNotify, &event));
            auto terminal = f.single();
            CHECK(terminal["name"] != folder.filename().string());
            close_and_check(viewer, w, {terminal});
        }
    });
    test("remote Files search and preview", [] {
        Remote f(true);
        auto folder = f.remote / "pictures";
        fs::create_directory(folder);
        string ppm = "P6\n1 1\n255\n";
        write_file(folder / "A.ppm", ppm + string("\0\xff\0", 3));
        write_file(folder / "ZEBRA.ppm", ppm + string("\xff\x80\0", 3));
        auto [viewer, w] = f.open({"files", "pictures", "--temporary"});
        focus(w);
        type("/zbr");
        wait_for([] { return pixels(orange) > 100 && pixels(green) == 0; }, "filtered remote image");
        wm_request(w);
        CHECK(viewer.wait(10) == 0 && f.sessions().empty());
    });
    test("remote automatic reconnect", [] {
        Remote f(true);
        write_file(f.shell, reconnect_shell, true);
        auto [writer, w] = f.open({"term", "--shell", f.shell});
        auto row = f.term(1, true);
        auto attempts = [&] { return lines(read_file(f.cwd / "attempts")).size(); };
        auto drop = [&] {
            auto before = attempts();
            int bridge = std::stoi(read_file(f.remote / "bridge.pid"));
            CHECK(bridge > 1 && kill(bridge, SIGTERM) == 0);
            wait_for([&] { return attempts() > before; }, "display reconnect");
        };
        focus(w);
        write_file(f.cwd / "offline");
        drop();
        type("old");
        tap(XK_Return);
        wait_for([&] { return attempts() >= 3; }, "backoff");
        fs::remove(f.cwd / "offline");
        wait_for([&] { return f.sessions() == Rows{row} && pixels(green) > 100; }, "writer replay");
        CHECK(only_window() == w && f.single() == row);
        type("new");
        tap(XK_Return);
        wait_for([] { return pixels(orange) > 100; }, "writer input");
        wm_request(w);
        CHECK(writer.wait() == 0);
        auto [reader, other] = f.open({"attach", row["id"].asString(), "--read-only"});
        wait_for([] { return pixels(orange) > 100; }, "initial reader frame");
        write_file(f.cwd / "offline");
        drop();
        wait_for([] { return pixels(orange) == 0 && pixels(0xd4be98) > 100; },
                 "reader reconnect screen");
        fs::remove(f.cwd / "offline");
        wait_for([&] { return f.sessions() == Rows{row} && pixels(orange) > 100; }, "reader replay");
        CHECK(only_window() == other && f.single() == row);
        focus(other);
        type("bad");
        tap(XK_Return);
        shortcut('p');
        shortcut('x');
        tap('y');
        shortcut('d');
        CHECK(reader.running() && only_window() == other);
        CHECK(f.single() == row);
        write_file(f.cwd / "stall");
        drop();
        write_file(f.cwd / "offline");
        shortcut('d');
        CHECK(reader.running() && only_window() == other);
        wm_request(other);
        CHECK(reader.wait(3) == 0 && windows().empty());
        fs::remove(f.cwd / "offline");
        CHECK(f.single() == changed(row, 0) && read_file(f.remote / "input") == "new\n");
    });
    auto replacement = [](bool restart) {
        Remote f(true);
        write_file(f.shell, "#!/bin/sh\nprintf '\\033[48;2;0;255;0mREADY\\033[0m\\n'\nexec cat\n", true);
        Args args = {"term", "--name", "same", "--shell", f.shell};
        auto [viewer, w] = f.open(args);
        auto before = f.term(1, true);
        write_file(f.cwd / "offline");
        int bridge = std::stoi(read_file(f.remote / "bridge.pid"));
        CHECK(bridge > 1 && kill(bridge, SIGTERM) == 0);
        wait_for([&] { return lines(read_file(f.cwd / "attempts")).size() > 1; }, "display retry");
        auto local = [&](Args command) {
            run(Args{build / "n2t"} + command, environment(f.remote), f.remote);
        };
        // Only a new destination reuses the numeric ID. Stop keeps the window socket live.
        local(restart ? Args{"shutdown"} : Args{"stop", "same"});
        local(args + Args{"--detach"});
        fs::remove(f.cwd / "offline");
        // An explicit stop may close the empty desktop before the reconnect fails.
        int status = viewer.wait();
        CHECK((status == 1 || (!restart && status == 0)) && windows().empty());
        auto after = f.term(0, true);
        CHECK(before["name"] == after["name"] && before["launch_id"] != after["launch_id"]);
        CHECK((before["id"] == after["id"]) == restart);
    };
    test("remote reconnect rejects a replacement launch", [&] { replacement(false); });
    test("remote reconnect rejects a reused ID after restart", [&] { replacement(true); });
    test("remote reconnect exhaustion and manual attach", [] {
        Remote f(true);
        write_file(f.shell, R"sh(#!/bin/sh
printf '\033[48;2;0;255;0mREADY\033[0m\r\n'
read line
printf '\033[48;2;255;128;0mUPDATED\033[0m\r\n'
exec cat
)sh",
                   true);
        auto [writer, w] = f.open({"term", "--name", "reconnect", "--shell", f.shell});
        auto row = f.term(1, true, "reconnect");
        auto id = row["id"].asString();
        auto bridge = [&] { return std::stoi(read_file(f.remote / "bridge.pid")); };
        auto first = bridge();
        auto [reader, other] = f.open({"attach", id, "--read-only"});
        CHECK(f.single() == changed(row, 2));
        auto second = bridge();
        CHECK(first > 1 && second > 1 && first != second);
        // The outage also prevents the coordinator's separate release RPC.
        write_file(f.cwd / "offline");
        CHECK(kill(second, SIGTERM) == 0 && reader.wait(10) != 0);
        CHECK(lines(read_file(f.cwd / "attempts")).size() == 6);
        auto local = run({build / "n2t", "list", "--json"}, environment(f.remote), f.remote);
        CHECK(json(local.out)["sessions"][0] == row);
        fs::remove(f.cwd / "offline");
        CHECK(only_window() == w && f.single() == row);
        focus(w);
        tap(XK_Return);
        wait_for([] { return pixels(orange) > 100; }, "surviving viewer update");
        write_file(f.cwd / "offline");
        CHECK(kill(first, SIGTERM) == 0);
        wait_for([&] { return lines(read_file(f.cwd / "attempts")).size() > 6; }, "writer retry");
        writer.alive();
        wm_request(w);
        CHECK(writer.wait(3) == 0);
        fs::remove(f.cwd / "offline");
        CHECK(windows().empty() && f.single() == changed(row, 0));
        auto [recovered, restored] = f.open({"attach", id});
        wait_for([] { return pixels(orange) > 100; }, "restored terminal update");
        CHECK(f.single() == row);
        wm_request(restored);
        CHECK(recovered.wait(10) == 0 && f.single() == changed(row, 0));
    });
    test("remote viewer and live overview preview", [] {
        Remote f(true);
        fs::create_directories(f.remote / ".config/n2t");
        write_file(f.remote / ".config/n2t/cli.lua", "return {theme={accent='7daea3'}}");
        write_file(f.shell, R"sh(#!/bin/sh
printf '\033[48;2;0;255;0mREADY\033[0m\r\n'
while [ ! -e "$HOME/change" ]; do sleep .05; done
printf '\r\033[48;2;255;128;0mREADY\033[0m\r\n'
exec cat
)sh",
                   true);
        auto [initial, w] = f.open({"term", "--name", "preview", "--temporary", "--shell", f.shell});
        auto row = f.term(1, false, "preview");
        focus(w);
        shortcut('d');
        CHECK(initial.wait(10) == 0 && windows().empty());
        CHECK(f.single() == changed(row, 0));
        constexpr unsigned remote_accent = 0x7daea3;
        auto &picker = f.launch({"picker", "--tree"});
        wait_for([&] {
            picker.alive();
            return pixels(remote_accent) > 20;
        }, "remote session list");
        auto preview_window = only_window();
        focus(preview_window);
        shortcut('o');
        auto preview = [&](int color) {
            wait_for(
                [&] {
                    picker.alive();
                    auto image = capture();
                    return std::count(image.begin(), image.end(), remote_accent) > 20 &&
                           std::count(image.begin(), image.end(), color) > 20;
                },
                "remote preview", 10);
        };
        preview(green);
        CHECK(only_window() == preview_window && f.single() == changed(row, 0));
        CHECK(pixels(orange) == 0);
        write_file(f.remote / "change");
        preview(orange);
        CHECK(only_window() == preview_window);
        focus(preview_window);
        tap(XK_Escape);
        CHECK(picker.wait(10) == 0 && windows().empty());
        CHECK(f.single() == changed(row, 0));
        CHECK(!fs::exists(f.cwd / "n2t.sock"));
        auto id = row["id"].asString();
        auto [viewer, wid] = f.open({"attach", id});
        focus(wid);
        // The active tab also has a two-pixel accent stripe.
        auto in_overview = [] {
            return pixels(remote_accent) > 2 * DisplayWidth(display, DefaultScreen(display));
        };
        for (auto key : {XK_Escape, XK_Return}) {
            shortcut('o');
            wait_for([&] {
                return in_overview() && pixels(orange) > 20;
            }, "overview in attached SSH window", 10);
            CHECK(only_window() == wid && f.single() == changed(row, 1));
            tap(key);
            wait_for([&] { return !in_overview() && pixels(orange) > 100; },
                     "return to attached SSH window", 10);
            CHECK(only_window() == wid && f.single() == changed(row, 1));
        }
        auto [reader, other] = f.open({"attach", id, "--read-only"});
        CHECK(windows().size() == 2 && other != wid);
        CHECK(f.single() == changed(row, 2));
        wm_request(other);
        CHECK(reader.wait(10) == 0 && only_window() == wid);
        wm_request(wid);
        CHECK(viewer.wait(10) == 0 && f.single() == changed(row, 0));
    });
}
#endif
} // namespace smoke
