#include "managed.hpp"
#include "n2t_client.h"
#include "pair.hpp"
#include <climits>
#include <cmath>
#include <regex.h>
#include <cstdio>
#include <sodium.h>

namespace cli
{
// The native CLI test programs link the manager without the pairing module.
__attribute__((weak, noinline)) string ensure_iroh_daemon(int) { return {}; }

namespace
{
const Args operations = {"start",   "status", "list",   "shutdown", "launch", "attach",
                         "release", "pin",    "unpin",  "toggle",   "stop",   "continue",
                         "folders", "renew",  "rename", "catalog",  "present", "config_reload"};
const Args acquisitions = {"launch", "attach", "continue"};
// Four GUI retries can each spend two seconds verifying identity and five connecting.
constexpr int ssh_lease_seconds = 45;
constexpr int ssh_renew_seconds = 10;
constexpr int ssh_retry_seconds = 5;

J folders(J roots)
{
    if (roots.isNull())
        roots = arr({"~/Documents", "~/code", "~/.config", "~/Downloads", "~/uni", "~"});
    if (!roots.isArray())
        throw runtime_error("folder_roots must be an array of paths");
    fs::path home = env("HOME");
    if (!home.is_absolute())
        throw runtime_error("expected an absolute HOME");
    home = fs::canonical(home);
    std::set<fs::path> paths;
    auto add = [&](const fs::path &path) {
        std::error_code ec;
        if (!fs::is_directory(path, ec))
            return;
        auto dir = fs::canonical(path, ec);
        if (!ec && printable(dir.string()))
            paths.insert(dir);
    };
    for (auto &value : roots) {
        auto root = str(value);
        if (root == "~" || root.rfind("~/", 0) == 0)
            root.replace(0, 1, home.string());
        if (!fs::path(root).is_absolute() || !printable(root))
            throw runtime_error("expected an absolute or ~/ path in folder_roots");
        add(root);
        std::error_code ec;
        for (fs::directory_iterator it(root, ec), end; !ec && it != end; it.increment(ec))
            add(it->path());
    }
    J rows = arr();
    for (auto &path : paths) {
        auto relative = path.lexically_relative(home);
        auto label = path.string();
        if (relative == ".")
            label = "~";
        else if (*relative.begin() != "..")
            label = "~/" + relative.string();
        rows.append(obj({{"path", path.string()}, {"label", label}}));
    }
    return obj({{"folders", rows}});
}

fs::path term_folder(J &args, const string &cwd, const J &folder)
{
    string path;
    Json::ArrayIndex option = 0;
    for (Json::ArrayIndex i = 0; i < args.size(); ++i) {
        auto arg = str(args[i]);
        if (arg == "--")
            break;
        if (arg != "--cwd" && arg.rfind("--cwd=", 0) != 0)
            continue;
        if (!path.empty() || (arg == "--cwd" && i + 1 == args.size()))
            throw runtime_error("invalid terminal --cwd");
        option = i;
        path = arg == "--cwd" ? str(args[++i]) : arg.substr(6);
        if (path.empty())
            throw runtime_error("empty terminal --cwd");
    }
    if (!folder.isNull() &&
        (str(folder) != path || !fs::path(path).is_absolute() || !printable(path)))
        throw runtime_error("folder must match an absolute terminal --cwd");
    auto dir = fs::canonical(fs::path(cwd) / path);
    if (!fs::is_directory(dir))
        throw runtime_error("invalid terminal directory");
    if (!path.empty()) {
        if (args[option] != "--cwd")
            args.insert(option, "--cwd");
        args[option + 1] = dir.string();
    }
    return dir;
}

string history(string context)
{
    return directory("manager") + "/continue-" + digest(context);
}
J previous(string context)
{
    J record;
    try {
        record = read_private(history(context), limit * 2);
    } catch (const std::system_error &e) {
        if (e.code().value() == ENOENT)
            throw runtime_error("no closed app viewer for this host");
        throw;
    }
    if (!record.isObject() || !record["launch_id"].isString() || !record["prefix"].isString() ||
        !record["read_only"].isBool())
        throw runtime_error("invalid continuation history");
    return record;
}
void validate_queued_history(const J &metadata)
{
    if (!metadata.isObject() || !metadata.get("read_only", false).isBool())
        throw runtime_error("invalid pending release");
    str(metadata["context"]);
    str(metadata["prefix"]);
}
string random_id(size_t size)
{
    unsigned char bytes[24];
    char hex[49];
    randombytes_buf(bytes, size);
    return sodium_bin2hex(hex, sizeof hex, bytes, size);
}
bool absent(int err)
{
    return err == ENOENT || err == ECONNREFUSED;
}
int protocol(int rc)
{
    if (rc < 0)
        throw std::system_error(-rc, std::generic_category(), "n2t-server");
    return rc;
}
using Client = std::unique_ptr<n2t_client, decltype(&n2t_client_destroy)>;
Client connect_server(n2t_client_role role = N2T_CLIENT_ROLE_ADMIN)
{
    Client c(n2t_client_connect_unix(nullptr), n2t_client_destroy);
    if (!c) {
        if (absent(errno) && role == N2T_CLIENT_ROLE_ADMIN)
            return c;
        check(-1, "n2t-server");
    }
    protocol(n2t_client_handshake(c.get(), role, N2T_CAP_DRAW_LIST | N2T_CAP_RASTER_TILE,
                                  "n2t-manager"));
    return c;
}
n2t_bytes poll_frame(n2t_client *c, n2t_header &h)
{
    const uint8_t *p = nullptr;
    size_t len = 0;
    int fd = -1;
    if (protocol(n2t_client_poll_frame(c, &h, &p, &len, &fd)) != 1)
        throw runtime_error("missing n2t-server response");
    Fd attachment(fd);
    if (h.opcode == N2T_OP_ERROR) {
        n2t_error e{};
        protocol(n2t_decode_error(&e, p, len));
        if (!e.message.len)
            throw runtime_error("n2t-server error " + to_string(e.code));
        throw runtime_error(string(e.message.data, e.message.len));
    }
    return {p, uint32_t(len)};
}
n2t_bytes receive(n2t_client *c, int op)
{
    if (protocol(n2t_client_step(c, 2000)) != 1)
        throw runtime_error("missing n2t-server response");
    n2t_header h{};
    auto data = poll_frame(c, h);
    if (h.opcode != op)
        throw runtime_error("unexpected n2t-server response");
    return data;
}
struct Room {
    unsigned id;
    string name;
    unsigned clients;
    J raw() const
    {
        return obj({{"id", id},
                    {"name", name},
                    {"program", "raw"},
                    {"persistent", true},
                    {"viewers", clients ? clients - 1 : 0}});
    }
};
using Rooms = vector<Room>;
Rooms sessions(n2t_client *c)
{
    if (!c)
        return {};
    protocol(n2t_client_session_list(c));
    auto b = receive(c, N2T_OP_SESSION_LIST_REPLY);
    n2t_session_list_reply reply{};
    protocol(n2t_decode_session_list_reply(&reply, b.data, b.len));
    Rooms out;
    for (auto data = reply.sessions; data.len;) {
        n2t_session_info i{};
        int n = protocol(n2t_decode_session_info(&i, data.data, data.len));
        out.push_back({i.session_id, string(i.name.data, i.name.len), i.clients});
        data.data += n;
        data.len -= n;
    }
    return out;
}
J unmanaged(string op)
{
    auto c = connect_server();
    if (op != "list")
        return obj({{"running", bool(c)}});
    J rows = arr();
    for (auto &room : sessions(c.get()))
        if (room.clients)
            rows.append(room.raw());
    return obj({{"sessions", rows}});
}
Fd start_manager(string path, int lock)
{
    Process proc({binary, "_manager", to_string(lock)});
    proc.daemon = true;
    proc.pass = lock;
    proc.unset = {"N2T_TAB_SOCKET",
                  "N2T_TAB_FD",
                  "N2T_TABS",
                  "N2T_CLOSE_FILE",
                  "N2T_CLI",
                  "N2T_HOST",
                  "N2T_TARGET",
                  "N2T_PROGRAM",
                  "N2T_PREFIX",
                  "N2T_TERM_CELL_W",
                  "N2T_TERM_CELL_H",
                  "N2T_TERM_FONT_PATH",
                  "N2T_TERM_FONT_SIZE",
                  "N2T_TERM_HIDE_MOUSE",
                  "N2T_TERM_SHELL",
                  "N2T_TERM_PADDING",
                  "N2T_TERM_CURSOR_STYLE",
                  "N2T_TERM_CURSOR_BLINK",
                  "N2T_TERM_COPY_ON_SELECT",
                  "N2T_BACKGROUND_FPS"};
    auto pid = proc.spawn();
    double end = now() + 5;
    while (!exited(pid) && now() < end) {
        try {
            return connect_to(path, SOCK_STREAM, 2);
        } catch (const std::system_error &e) {
            if (!absent(e.code().value()))
                break;
        }
        usleep(20000);
    }
    kill(pid, SIGKILL);
    wait_child(pid);
    throw runtime_error("could not start n2t manager at " + path);
}
pid_t spawn(string path, Args args, string cwd = "", J grid = {}, int report = -1,
            const Executable *executable = nullptr, const Env &vars = {})
{
    args.insert(args.begin(), path);
    Process p(args);
    p.executable = executable;
    p.daemon = true;
    p.dup_fds.emplace_back(STDERR_FILENO, STDERR_FILENO);
    p.cwd = cwd;
    p.unset = {"N2T_TERM_CELL_W", "N2T_TERM_CELL_H"};
    if (!grid.isNull())
        p.vars = {{p.unset[0], grid[0].asString()}, {p.unset[1], grid[1].asString()}};
    if (report >= 0) {
        p.pass = report;
        p.vars["N2T_TERM_SURFACE_FD"] = to_string(report);
    }
    p.vars.insert(vars.begin(), vars.end());
    return p.spawn();
}
// Keep each group leader waitable until the last signal, preventing PID reuse.
void terminate(vector<pid_t> pids)
{
    if (pids.empty())
        return;
    for (auto pid : pids)
        kill(-pid, SIGTERM);
    auto deadline = now() + .6;
    while (now() < deadline && !std::all_of(pids.begin(), pids.end(), exited))
        usleep(10000);
    for (auto pid : pids) {
        kill(-pid, SIGKILL);
        while (waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {
        }
    }
}
void ready(n2t_client *c, pid_t pid, string program, int report)
{
    protocol(n2t_client_flush(c, 2000));
    auto end = now() + 8;
    Fd child(n2t_plat_watch_child(pid));
    pollfd fds[] = {{n2t_client_fd(c), POLLIN, 0}, {child, POLLIN, 0}};
    uint32_t surface = 0;
    while (now() < end && !exited(pid)) {
        if (!protocol(n2t_client_step(c, 0))) {
            int rc = poll(fds, 2, 50);
            if (rc < 0 && errno != EINTR)
                check(rc, "poll");
            continue;
        }
        n2t_header h{};
        poll_frame(c, h);
        if (!surface) {
            if (h.opcode != N2T_OP_SURFACE_CONFIGURE)
                throw runtime_error("unexpected n2t-server response");
            surface = h.target_id;
            // Term configures before PTY exec but commits its first frame only after exec.
            if (program == "term")
                continue;
        } else if (h.target_id != surface || h.opcode != N2T_OP_FRAME_COMMIT)
            continue;
        // Term reports its ID before PTY exec, so its commit cannot outrun the report.
        if (report >= 0) {
            uint32_t own;
            if (recv(report, &own, sizeof own, MSG_DONTWAIT) != sizeof own || own != surface)
                throw runtime_error("term encountered a competing surface");
        }
        // Even a committed frame can precede a quick exit.
        auto deadline = now() + .080;
        for (auto left = deadline - now(); left > 0; left = deadline - now())
            if (readable(child, int(left * 1000) + 1))
                break;
        if (!exited(pid))
            return;
        break;
    }
    if (exited(pid))
        throw runtime_error(program + " exited during startup");
    throw runtime_error(program + (surface ? " did not commit a frame" : " did not create a surface"));
}
void check_name(const J &value)
{
    if (!value.isString() || trim(value.asString()).empty() || !printable(value.asString()))
        throw runtime_error("invalid session name");
    if (value.asString().find_first_not_of("0123456789") == string::npos)
        throw runtime_error("numeric session names are reserved for IDs");
}
struct App {
    struct Lease {
        uint64_t revision;
        double ssh_deadline = 0;
    };
    pid_t pid;
    string name;
    bool persistent;
    J recipe;
    fs::path folder;
    string launch_id = random_id(16);
    std::map<string, Lease> tokens{};
    double expires = 0;
    ExecStage stage{};
    void pin(bool value)
    {
        persistent = value;
        expires = persistent || !tokens.empty() ? 0 : now() + recipe["timeout"].asDouble();
    }
    J row(const Room &info) const
    {
        auto r = obj({{"id", info.id},
                      {"name", name},
                      {"program", recipe["program"]},
                      {"launch_id", launch_id},
                      {"viewers", Json::UInt64(tokens.size())},
                      {"persistent", persistent}});
        if (expires)
            r["expires_in"] = Json::UInt64(std::ceil(std::max(0.0, expires - now())));
        if (info.name != name)
            r["wire_name"] = info.name;
        return r;
    }
};
volatile sig_atomic_t stopping = 0;
void stop_signal(int)
{
    stopping = 1;
}

void start_iroh()
try {
    ensure_iroh_daemon(22);
} catch (const exception &) {
    // The local server is ready even if the optional daemon failed.
}

// Compatibility only for a separately running 1.0 server.
struct Legacy {
    std::map<unsigned, App> apps;
    std::map<string, Fd> watchers;
    std::map<string, uint64_t> history_revisions;
    uint64_t history_revision = 0;
    pid_t server = 0;
    Client control{nullptr, n2t_client_destroy};
    ~Legacy() { cleanup(); }
    void reap()
    {
        siginfo_t info{};
        while (waitid(P_ALL, 0, &info, WEXITED | WNOHANG | WNOWAIT) == 0 && info.si_pid) {
            if (info.si_pid == server)
                return;
            for (auto &[id, app] : apps)
                if (info.si_pid == app.pid)
                    return;
            waitpid(info.si_pid, nullptr, 0);
        }
    }
    void remove(const vector<unsigned> &ids)
    {
        vector<pid_t> pids;
        for (auto id : ids) {
            auto &app = apps.at(id);
            for (auto &[token, lease] : app.tokens)
                watchers.erase(token);
            pids.push_back(app.pid);
        }
        terminate(pids);
        for (auto id : ids)
            apps.erase(id);
    }
    void cleanup()
    {
        control.reset();
        vector<unsigned> ids;
        for (auto &[id, app] : apps)
            ids.push_back(id);
        remove(ids);
        watchers.clear();
        if (server) {
            terminate({server});
            server = 0;
        }
        reap();
    }
    void tick()
    {
        if (server && exited(server)) {
            terminate({server});
            server = 0;
        }
        if (control && readable(n2t_client_fd(control.get())))
            cleanup();
        Args lost;
        for (auto &[token, fd] : watchers)
            if (readable(fd))
                lost.push_back(token);
        const auto time = now();
        for (auto &[id, app] : apps)
            for (auto &[token, lease] : app.tokens)
                if (lease.ssh_deadline && lease.ssh_deadline <= time)
                    lost.push_back(token);
        for (auto &token : lost)
            release(token, "lost");
        vector<unsigned> dead;
        for (auto &[id, a] : apps)
            if (exited(a.pid) || (a.expires && a.expires <= now()))
                dead.push_back(id);
        remove(dead);
        reap();
    }
    void ensure(bool start)
    {
        if (control)
            return;
        control = connect_server();
        if (control || !start)
            return;
        char path[N2T_SOCKET_PATH_CAP];
        protocol(n2t_default_socket_path(path, sizeof path));
        server = spawn(binary, {"server", "run", "--socket", path});
        try {
            double end = now() + 5;
            while (now() < end) {
                control = connect_server();
                if (control) {
                    start_iroh();
                    return;
                }
                if (exited(server))
                    break;
                usleep(25000);
            }
            throw runtime_error("n2t-server failed to start");
        } catch (...) {
            cleanup();
            throw;
        }
    }
    J view(const Room &info, bool detached = false)
    {
        auto token = detached ? "" : random_id(24);
        auto it = apps.find(info.id);
        if (it == apps.end())
            return obj({{"session", info.raw()}, {"token", token}});
        auto &app = it->second;
        if (!detached) {
            app.tokens.emplace(token, App::Lease{history_revision});
            app.expires = 0;
        }
        return obj({{"session", app.row(info)}, {"token", token}});
    }
    J launch(const Rooms &rooms, J kw, bool allow_reuse = true)
    {
        auto grid = checked_grid(kw["grid"]);
        string program = str(kw["program"]);
        Executable executable;
        auto cfg = defaults();
        J row;
        if (cfg["apps"].isMember(program) || cfg["discover_desktop_apps"] == true)
            row = application(discover_apps(program, cfg), program);
        auto selected = checked_plugin(row.get("backend", program).asString(), "app", executable, cfg);
        if (row.isMember("recipe"))
            selected["descriptor"]["default_persistent"] = row["descriptor"]["default_persistent"];
        if (kw.isMember("revision") && kw["revision"] != selected["revision"])
            throw runtime_error("plugin changed, refresh catalog");
        if (!kw["args"].isArray())
            throw runtime_error("invalid program arguments");
        Args tokens;
        for (auto &arg : kw["args"])
            tokens.push_back(str(arg));
        Env vars = color_env(cfg);
        if (grid.isNull())
            grid = cli::grid(cfg);
        app_env(vars, cfg, str(selected["descriptor"]["id"]));
        auto rendered = launch_arguments(row, selected, tokens, vars);
        if (!row.isMember("recipe"))
            kw["args"] = rendered;
        string cwd = str(kw["cwd"]);
        auto grace = kw.get("timeout", selected["settings"].get("timeout", 30));
        if (!grace.isIntegral() || !grace.isInt64() || grace.asInt64() < 0)
            throw runtime_error("invalid grace timeout");
        auto [persistent, detached] = launch_flags(kw, program, cfg,
                                                   selected["descriptor"]["default_persistent"]);
        bool picking = kw.isMember("folder");
        if (picking && (program != "term" || !kw["folder"].isString() || !kw["name"].isNull()))
            throw runtime_error("expected an unnamed terminal for folder launch");
        fs::path folder;
        if (program == "term")
            folder = term_folder(kw["args"], cwd, kw["folder"]);
        bool reuse = allow_reuse && row["reuse"] == true && kw["name"].isNull() && tokens.empty();
        std::set<string> used;
        for (auto &r : rooms)
            if (r.clients) {
                auto it = apps.find(r.id);
                if (it != apps.end() && (!detached || it->second.persistent) &&
                    ((picking && it->second.folder == folder) ||
                     (reuse && it->second.recipe["program"] == program)))
                    return view(r, detached);
                used.insert(r.name);
            }
        for (auto &[id, a] : apps)
            used.insert(a.name);
        string name;
        if (picking) {
            auto base = folder.filename().string();
            if (trim(base).empty())
                base = "root";
            name = base;
            for (int n = 2;
                 used.count(name) || name.find_first_not_of("0123456789") == string::npos; ++n)
                name = base + "-" + to_string(n);
            check_name(name);
            kw["name"] = name;
        } else if (kw["name"].isNull()) {
            int n = 1;
            do {
                name = program + "-" + to_string(n++);
            } while (used.count(name));
        } else {
            check_name(kw["name"]);
            name = str(kw["name"]);
        }
        if (used.count(name))
            throw runtime_error("session already exists: " + name);
        auto c = connect_server(N2T_CLIENT_ROLE_SPECTATOR);
        Room room{0, name, 0};
        for (auto &r : rooms)
            if (r.name == name) {
                room = r;
                break;
            }
        const bool created = !room.id;
        if (!created)
            protocol(n2t_client_session_attach(c.get(), room.id, true));
        else {
            protocol(n2t_client_session_create(c.get(), name.c_str()));
            auto b = receive(c.get(), N2T_OP_SESSION_CREATE);
            n2t_session_create reply{};
            protocol(n2t_decode_session_create(&reply, b.data, b.len));
            room.id = reply.session_id;
        }
        Args args = {"--connect", "unix://", "--session", to_string(room.id)};
        for (const auto &a : row.isMember("recipe") ? rendered : kw["args"])
            args.push_back(str(a));
        auto recipe = obj({{"program", program},
                           {"args", kw["args"]},
                           {"name", kw["name"]},
                           {"cwd", cwd},
                           {"timeout", grace},
                           {"grid", grid}});
        pid_t pid = -1;
        try {
            Fd report, writer;
            if (program == "term") {
                int pair[2];
                check(n2t_socketpair(SOCK_DGRAM, pair, false));
                report = Fd(pair[0]);
                writer = Fd(pair[1]);
            }
            pid = spawn(str(selected["path"]), args, cwd, grid, writer, &executable, vars);
            ready(c.get(), pid, program, report);
            auto app = apps.emplace(room.id, App{pid, name, persistent || detached, recipe, folder});
            app.first->second.stage = std::move(executable.stage);
            return view(room, detached);
        } catch (...) {
            if (pid > 0)
                terminate({pid});
            apps.erase(room.id);
            // Explicit creator detach cancels a new room. Preserve the startup error.
            if (created && !n2t_client_session_detach(c.get(), room.id))
                n2t_client_flush(c.get(), 2000);
            throw;
        }
    }
    void save_history(const string &context, const J &record)
    {
        publish(history(context), record);
        history_revisions[context] = ++history_revision;
    }
    J release(string token, string reason, const J &kw = obj())
    {
        if (!has({"close", "detach", "lost"}, reason))
            throw runtime_error("invalid release reason");
        const auto &queued = kw["queued_history"];
        if (!queued.isNull())
            validate_queued_history(queued);
        const auto &metadata = queued.isNull() ? kw : queued;
        const bool confirm_detach = reason == "detach" && kw.get("_confirm_detach", false) == true;
        watchers.erase(token);
        for (auto &[id, app] : apps) {
            auto lease = app.tokens.find(token);
            if (lease == app.tokens.end())
                continue;
            auto revision = lease->second.revision;
            app.tokens.erase(lease);
            bool last = reason == "close" && !app.persistent && app.tokens.empty();
            auto record = obj({{"launch_id", app.launch_id},
                               {"prefix", metadata["prefix"]},
                               {"read_only", metadata.get("read_only", false)}});
            if (last) {
                record["relaunch"] = app.recipe;
                remove({id});
            } else
                app.pin(reason == "detach" || app.persistent);
            if (!metadata["context"].isNull() && reason != "lost") {
                auto context = str(metadata["context"]);
                auto saved = history_revisions.find(context);
                // A replay cannot establish its order relative to writes since the lease opened.
                if (queued.isNull() || saved == history_revisions.end() ||
                    saved->second <= revision)
                    save_history(context, record);
            }
            return confirm_detach ? obj({{"detached", true}}) : obj();
        }
        return confirm_detach ? obj({{"detached", false}}) : obj();
    }
    J resume(const Rooms &rooms, string context, J record)
    {
        J result;
        for (auto &r : rooms)
            if (apps.count(r.id) && apps.at(r.id).launch_id == str(record["launch_id"])) {
                result = view(r);
                break;
            }
        if (result.isNull()) {
            auto recipe = record["relaunch"];
            if (recipe.isNull())
                throw runtime_error("last closed app is no longer running");
            if (!recipe.isObject() || !fs::path(str(recipe["cwd"])).is_absolute())
                throw runtime_error("invalid continuation history");
            recipe["persistent"] = false;
            recipe["detached"] = false;
            result = launch(rooms, recipe, false);
            record.removeMember("relaunch");
            record["launch_id"] = result["session"]["launch_id"];
            try {
                save_history(context, record);
                auto &app = apps.at(result["session"]["id"].asUInt());
                app.tokens.at(str(result["token"])).revision = history_revision;
            } catch (...) {
                release(str(result["token"]), "close");
                throw;
            }
        }
        result["prefix"] = record["prefix"];
        result["read_only"] = record["read_only"];
        return result;
    }
    App::Lease *ssh_lease(const J &kw)
    {
        const auto token = str(kw["token"]), launch = str(kw["launch_id"]);
        for (auto &[id, app] : apps) {
            if (app.launch_id != launch)
                continue;
            auto lease = app.tokens.find(token);
            if (lease != app.tokens.end() && lease->second.ssh_deadline)
                return &lease->second;
            break;
        }
        return nullptr;
    }
    J dispatch(string op, J kw)
    {
        tick();
        if (op == "folders")
            return folders(kw["roots"]);
        if (op == "shutdown") {
            stopping = 1;
            cleanup();
            return unmanaged("status");
        }
        if (op == "release")
            return release(str(kw["token"]), str(kw["reason"]), kw);
        if (op == "renew") {
            auto lease = ssh_lease(kw);
            if (lease)
                lease->ssh_deadline = now() + ssh_lease_seconds;
            return obj({{"renewed", bool(lease)}});
        }
        J record;
        if (op == "continue") {
            record = previous(str(kw["context"]));
            ensure(record.isMember("relaunch"));
        } else
            ensure(!has({"status", "list", "stop"}, op));
        if (op == "status" || op == "start")
            return obj({{"running", bool(control)}});
        auto rooms = sessions(control.get());
        vector<unsigned> stale;
        for (auto &[id, a] : apps)
            if (std::none_of(rooms.begin(), rooms.end(),
                             [id = id](auto &r) { return r.id == id && r.clients; }))
                stale.push_back(id);
        remove(stale);
        if (op == "continue")
            return resume(rooms, str(kw["context"]), record);
        if (op == "launch")
            return launch(rooms, kw);
        auto target = kw["target"].asString();
        J rows = arr();
        const Room *match = nullptr;
        for (auto &r : rooms)
            if (r.clients) {
                auto row = apps.count(r.id) ? apps.at(r.id).row(r) : r.raw();
                if (to_string(r.id) == target || (!match && row["name"] == target))
                    match = &r;
                rows.append(row);
            }
        if (op == "list") {
            auto result = obj({{"sessions", rows}});
            if (kw.isMember("_resume_lease"))
                result["leased"] = bool(ssh_lease(kw["_resume_lease"]));
            return result;
        }
        if (!match)
            throw runtime_error("session not found: " + target);
        unsigned id = match->id;
        if (kw.isMember("launch_id") &&
            (!apps.count(id) || apps.at(id).launch_id != str(kw["launch_id"])))
            throw runtime_error("session was replaced: " + target);
        if (op == "attach")
            return view(*match);
        if (!apps.count(id))
            throw runtime_error("session is not managed: " + target);
        if (op == "stop") {
            remove({id});
            return obj();
        }
        auto &app = apps.at(id);
        if (op == "rename" || (op == "pin" && !kw["name"].isNull())) {
            check_name(kw["name"]);
            string name = str(kw["name"]);
            for (auto &r : rooms)
                if (r.clients && r.id != id &&
                    (r.name == name || (apps.count(r.id) && apps.at(r.id).name == name)))
                    throw runtime_error("session already exists: " + name);
            auto renamed = app.row(*match);
            renamed["wire_name"] = match->name;
            renamed["name"] = name;
            validate(renamed);
            app.name = name;
            app.recipe["name"] = name;
        }
        if (op != "rename")
            app.pin(op == "toggle" ? !app.persistent : op == "pin");
        return obj({{"session", app.row(*match)}});
    }
};
Fd automation_connection()
{
    auto path = directory("manager") + "/control";
    auto conn = connect_to(path, SOCK_STREAM, 2);
    timeout(conn, 15);
    send_data(conn, "\"automation-v2\"\n");
    auto reply = read_line(conn);
    if (reply == true)
        return conn;
    if (reply != obj({{"error", "invalid manager request"}}))
        throw runtime_error("management admission failed");

    // Only an explicit rejection by an older manager permits a second request.
    auto legacy = channel(connect_to(path, SOCK_STREAM, 2));
    send_data(n2t_transport_get_fd(legacy.get()), "\"automation\"\n");
    return receive_fd(legacy.get());
}
Peer management_peer(Fd fd, uint64_t caps)
{
    auto t = unix_channel(std::move(fd));
    Peer p;
    p.client.reset(n2t_client_from_transport(t.get()));
    if (!p.client)
        check(-1);
    t.release();
    protocol(n2t_client_handshake(p.get(), N2T_CLIENT_ROLE_ADMIN, caps, "n2t"));
    return p;
}

struct Manager : Legacy {
    Transport pipe{nullptr, n2t_transport_destroy};
    struct Window {
        Peer preview, bootstrap;
        bool desktop = false;
        Fd owner;
        double deadline = 0;
    };
    std::map<string, Window> windows;
    std::map<string, Peer> views;
    std::map<string, fs::path> folders_by_launch;
    Peer titles;
    void update_titles()
    try {
        if (std::none_of(windows.begin(), windows.end(), [](const auto &w) { return w.second.desktop; })) {
            titles = Peer{};
            return;
        }
        J names = obj();
        bool snapshot = !titles.get();
        if (snapshot) {
            titles = open(true, false, "", false);
            n2t_session_watch q{++titles.seq, 1};
            auto rows = titles.reply(n2t_client_session_watch(titles.get(), &q)).session_snapshot.sessions;
            while (rows.len) {
                auto row = decode_row(rows);
                names[str(row["launch_id"])] = row["name"];
            }
        }
        while (protocol(n2t_client_step(titles.get(), 0))) {
            auto event = titles.reply(0).session_event;
            auto row = decode_row(event.row);
            names[str(row["launch_id"])] = event.change >= N2T_SESSION_CHANGE_EXITED ? J() : row["name"];
        }
        if (snapshot || !names.empty())
            instruction(obj({{"titles", names}, {"snapshot", snapshot}}));
    } catch (const exception &e) {
        titles = Peer{};
        warn(e.what());
    }
    bool started = false;
    Manager()
    {
        control = connect_server();
        if (control)
            return;
        int pair[2];
        check(n2t_socketpair(SOCK_STREAM, pair, false));
        pipe = channel(Fd(pair[0]));
        Fd child(pair[1]);
        Process p({binary, "_destination", to_string(child.fd)});
        p.pass = child;
        server = p.spawn();
    }
    ~Manager() { shutdown_destination(); }
    void shutdown_destination()
    {
        if (pipe) {
            windows.clear();
            views.clear();
            pipe.reset();
            while (waitpid(server, nullptr, 0) < 0 && errno == EINTR) {
            }
            server = 0;
        }
    }
    int fd() { return n2t_transport_get_fd(pipe.get()); }
    void instruction(const J &q)
    {
        send_data(fd(), dump(q) + "\n");
        if (read_line(fd()) != true)
            throw runtime_error("destination unavailable");
    }
    Fd admit(bool ro, bool timed, const string &context, bool spectator, bool preview = false)
    {
        send_data(
            fd(),
            dump(obj(
                {{"ro", ro}, {"spectator", spectator}, {"timed", timed}, {"context", context},
                 {"preview", preview}})) +
                "\n");
        Fd peer;
        int rc = n2t_transport_recv_fd(pipe.get(), &peer.fd);
        if (rc == 1 && n2t_transport_write(pipe.get(), "+", 1) == 1)
            return peer;
        // A bare '!' rejects admission. Truncated rights consumed the marker and need cancellation.
        if (rc == -EPROTO || (rc == -EMSGSIZE && n2t_transport_write(pipe.get(), "!", 1) == 1))
            throw runtime_error("management admission failed");
        stopping = 1; // A lost reply or acknowledgement leaves the control stream out of sync.
        throw runtime_error("destination unavailable");
    }
    Peer open(bool ro, bool timed, string context, bool spectator, bool preview = false)
    {
        auto p = management_peer(admit(ro, timed, context, spectator, preview), N2T_MANAGEMENT_CAPS);
        p.context = context;
        return p;
    }
    void close_window(const string &key, bool normal = false, const string &prefix = {})
    {
        if (windows.count(key)) {
            auto q = obj({{"window", key}, {"close", true}, {"normal", normal}});
            if (normal && windows.at(key).desktop)
                q["prefix"] = prefix;
            instruction(q);
            windows.erase(key);
        }
    }
    void tick()
    {
        if (!pipe)
            return Legacy::tick();
        if (exited(server)) {
            stopping = 1;
            return;
        }
        reap();
        update_titles();
        if (stopping)
            return;
        for (auto i = windows.begin(); i != windows.end();) {
            auto &w = i->second;
            if (w.bootstrap.get() && readable(n2t_client_fd(w.bootstrap.get())))
                w.bootstrap = Peer{};
            if (w.owner >= 0 ? !readable(w.owner) : w.deadline > now()) {
                ++i;
                continue;
            }
            auto key = i++->first;
            try {
                close_window(key);
            } catch (const exception &e) {
                warn(e.what());
            }
        }
        for (auto i = views.begin(); i != views.end();) {
            auto w = watchers.find(i->first);
            if ((i->second.timed && i->second.deadline <= now()) ||
                (w != watchers.end() && readable(w->second)) ||
                readable(n2t_client_fd(i->second.get()))) {
                watchers.erase(i->first);
                i = views.erase(i);
            } else
                ++i;
        }
    }
    J release(string token, string reason, const J &kw = obj())
    {
        if (!pipe)
            return Legacy::release(token, reason, kw);
        auto it = views.find(token);
        bool pinned = false;
        if (it != views.end()) {
            auto &peer = it->second;
            if (kw.isMember("launch_id") &&
                (kw["launch_id"] != peer.uuid || kw["session_id"].asUInt() != peer.session))
                throw runtime_error("session was replaced");
            try {
                auto reply = peer.release(token, reason, kw);
                pinned = reply.persistent;
                if (reply.history == N2T_HISTORY_RESULT_SAVED)
                    publish(history(peer.context),
                            obj({{"spectator", peer.mode == N2T_VIEW_MODE_SPECTATOR},
                                 {"live", !reply.ended}}));
            } catch (const Failure &e) {
                if (e.code != N2T_MGMT_CODE_NOT_FOUND && e.code != N2T_MGMT_CODE_STALE_LAUNCH &&
                    e.code != N2T_MGMT_CODE_LEASE_GONE)
                    throw;
            }
            watchers.erase(token);
            views.erase(it);
        }
        return kw["_confirm_detach"] == true ? obj({{"detached", pinned}}) : obj();
    }
    J list(Peer &p)
    {
        auto rows = p.list();
        auto gone = [&](const string &uuid) {
            return std::none_of(rows.begin(), rows.end(),
                                [&](const auto &row) { return row["launch_id"] == uuid; });
        };
        for (auto i = folders_by_launch.begin(); i != folders_by_launch.end();)
            if (gone(i->first))
                i = folders_by_launch.erase(i);
            else
                ++i;
        return rows;
    }
    J dispatch(string op, J kw, bool timed)
    {
        if (op == "config_reload") {
            if (!pipe || !started)
                throw runtime_error("no running managed destination");
            send_data(fd(), dump(obj({{"config_reload", true}})) + "\n");
            return read_line(fd());
        }
        if (!pipe) {
            if (kw["_touch_workspace"] == true)
                throw runtime_error("managed desktop window unavailable");
            if (op == "catalog")
                return catalog_page(kw);
            if (op == "present")
                return obj();
            return Legacy::dispatch(op, kw);
        }
        if (op == "shutdown") {
            stopping = 1;
            shutdown_destination();
            return obj({{"running", false}});
        }
        if (op == "status")
            return obj({{"running", started}});
        if (op == "release")
            return release(str(kw["token"]), str(kw["reason"]), kw);
        if (op == "renew" && kw.isMember("window")) {
            auto it = windows.find(str(kw["window"]));
            if (it != windows.end())
                it->second.deadline = now() + ssh_lease_seconds;
            return obj({{"renewed", it != windows.end()}});
        }
        if (op == "renew") {
            auto token = str(kw["token"]);
            auto it = views.find(token);
            if (it != views.end()) {
                try {
                    return it->second.renew(token, kw);
                } catch (const Failure &e) {
                    if (e.code != N2T_MGMT_CODE_LEASE_GONE && e.code != N2T_MGMT_CODE_NOT_FOUND &&
                        e.code != N2T_MGMT_CODE_STALE_LAUNCH)
                        throw;
                }
            }
            return obj({{"renewed", false}});
        }
        if (op == "present") {
            string key = kw.get("window", "").asString();
            bool create = key.empty();
            if (create)
                key = random_id(8);
            if (!hex_id(key, 16))
                throw runtime_error("invalid window");
            if (kw["close"] == true) {
                close_window(key, kw["normal"] == true, kw["prefix"].asString());
                return obj();
            }
            if (!create && !windows.count(key))
                throw runtime_error("window expired");
            J ids = arr();
            for (auto &t : kw["tokens"]) {
                auto i = views.find(str(t));
                if (i == views.end())
                    throw runtime_error("viewer lease ended");
                ids.append(n2t_client_get_info(i->second.get())->client_id);
            }
            // One read-only control channel owns all preview leases for this overview.
            Peer preview;
            if (!kw["previews"].empty()) {
                preview = open(true, false, "", false, true);
                for (auto &row : kw["previews"]) {
                    try {
                        preview.apply("attach", row, obj(), N2T_VIEW_MODE_PREVIEW);
                    } catch (const Failure &e) {
                        if (e.code != N2T_MGMT_CODE_NOT_FOUND &&
                            e.code != N2T_MGMT_CODE_STALE_LAUNCH && e.code != N2T_MGMT_CODE_BUSY)
                            throw;
                    }
                }
                ids.append(n2t_client_get_info(preview.get())->client_id);
            }
            auto &window = windows[key];
            window.deadline = now() + ssh_lease_seconds;
            auto q = obj({{"window", key}, {"clients", ids}});
            if (create && kw["desktop"] == true) {
                q["desktop"] = true;
                q["_lifetime"] = kw["_lifetime"];
                q["prefix"] = kw["prefix"];
                if (kw["tokens"].size() == 1) {
                    const auto &peer = views.at(str(kw["tokens"][0]));
                    q["bootstrap"] = ids[0];
                    q["context"] = peer.context;
                    q["session_id"] = peer.session;
                    q["launch_id"] = peer.uuid;
                    q["readonly"] = peer.mode == N2T_VIEW_MODE_SPECTATOR;
                } else {
                    q["context"] = kw["context"];
                    q["picker_mode"] = kw["picker_mode"];
                    q["readonly"] = kw["readonly"] == true;
                }
                bool local_writer = q["context"].asString().empty() && q["readonly"] == false;
                q["local_sdl"] = local_writer && kw["_local_sdl"] == true;
                q["touch_workspace"] = q["context"].asString().empty() && kw["_local_sdl"] != true &&
                                       kw["_touch_workspace"] == true;
                if (q["picker_mode"] == "headless") {
                    if (q["touch_workspace"] != true || !local_writer || !ids.empty())
                        throw runtime_error("invalid headless window");
                    q["headless"] = true;
                }
            }
            instruction(q);
            if (create)
                window.desktop = q["desktop"] == true;
            if (q.isMember("bootstrap")) {
                auto token = str(kw["tokens"][0]);
                window.bootstrap = std::move(views.at(token));
                views.erase(token);
                watchers.erase(token);
            }
            window.preview = std::move(preview);
            auto result = obj({{"window", key}, {"_window_lease", create}});
            if (window.desktop)
                result["_desktop"] = true;
            return result;
        }
        auto context = kw.get("context", kw.get("_context", "")).asString();
        J record;
        if (op == "continue") {
            try {
                record = read_private(history(context), limit);
            } catch (const std::system_error &e) {
                if (e.code().value() == ENOENT)
                    throw runtime_error("no closed app viewer for this host");
                throw;
            }
        }
        if (!started && op != "catalog" && op != "list") {
            instruction(obj({{"start", true}}));
            started = true;
            start_iroh();
        }
        if (op == "start")
            return obj({{"running", true}, {"_managed", true}});
        bool ro = op == "continue" ? record["spectator"] == true : kw["read_only"] == true;
        if (kw.isMember("_source")) {
            auto source = views.find(str(kw["_source"]));
            if (source == views.end())
                throw runtime_error("viewer lease ended");
            if (source->second.mode == N2T_VIEW_MODE_SPECTATOR) {
                if (op != "attach" || !ro)
                    throw runtime_error("session is read-only");
            }
        }
        auto p = open(ro && op != "launch", timed, context, ro && op == "launch");
        if (op == "catalog")
            return catalog_page(
                kw, kw.get("page", 0).asUInt() ? J() : p.catalog_rows(kw["id"].asString(), fd()));
        auto rows = op == "continue" ? J() : list(p);
        if (op == "list") {
            auto result = obj({{"sessions", rows}});
            if (kw.isMember("_resume_lease")) {
                auto &q = kw["_resume_lease"];
                auto it = views.find(str(q["token"]));
                result["leased"] = it != views.end() && q["launch_id"] == it->second.uuid &&
                                   (!q.isMember("read_only") ||
                                    q["read_only"] == (it->second.mode == N2T_VIEW_MODE_SPECTATOR));
            }
            return result;
        }
        uint16_t access = ro ? N2T_VIEW_MODE_SPECTATOR : N2T_VIEW_MODE_WRITER;
        J result;
        if (op == "continue") {
            result = p.resume(record["live"] == true);
            if (record.isMember("prefix"))
                result["prefix"] = record["prefix"];
        } else if (op == "launch") {
            auto program = str(kw["program"]);
            fs::path folder;
            bool picking = kw.isMember("folder");
            if (picking && (program != "term" || !kw["name"].isNull() || !kw["folder"].isString()))
                throw runtime_error("expected an unnamed terminal for folder launch");
            if (program == "term") {
                folder = term_folder(kw["args"], str(kw["cwd"]), kw["folder"]);
                kw["cwd"] = folder.string();
            }
            std::set<string> used;
            for (auto &r : rows) {
                used.insert(str(r["name"]));
                auto f = folders_by_launch.find(str(r["launch_id"]));
                if (picking && r["program"] == program && f != folders_by_launch.end() &&
                    f->second == folder) {
                    result = p.apply("attach", r, kw, access);
                    break;
                }
            }
            if (result.isNull()) {
                string name = kw["name"].asString();
                bool destination_names = kw["name"].isNull() && !picking &&
                                         (program == "term" || (kw["args"].empty() &&
                                                                !has({"wl", "x11"}, program)));
                if (kw["name"].isNull() && !destination_names) {
                    auto base = picking ? folder.filename().string() : program;
                    bool bridged = !picking && (program == "wl" || program == "x11");
                    if (bridged) {
                        bool after_sep = false;
                        for (Json::ArrayIndex ai = 0; ai < kw["args"].size(); ++ai) {
                            auto a = kw["args"][ai].asString();
                            if (!after_sep && a == "--") {
                                after_sep = true;
                                continue;
                            }
                            if (!after_sep &&
                                has({"--width", "--height", "--compress", "--background-fps"}, a)) {
                                ++ai;
                                continue;
                            }
                            if (!after_sep && !a.empty() && a[0] == '-')
                                continue;
                            auto leaf = fs::path(a).filename().string();
                            if (!trim(leaf).empty()) {
                                base = leaf;
                                break;
                            }
                        }
                    }
                    if (trim(base).empty())
                        base = "root";
                    name = (picking || bridged) ? base : base + "-1";
                    for (int i = 2;
                         used.count(name) || name.find_first_not_of("0123456789") == string::npos;
                         ++i)
                        name = base + "-" + to_string(i);
                }
                if (!destination_names)
                    check_name(name);
                result = p.launch(kw, name, access, fd());
                if (!folder.empty())
                    folders_by_launch[p.uuid] = folder;
            }
        } else {
            auto target = str(kw["target"]);
            bool workspace = kw["_touch_workspace"] == true;
            const auto &row = resolve_session(rows, target, workspace);
            if ((workspace || kw.isMember("launch_id")) && kw["launch_id"] != row["launch_id"])
                throw runtime_error("session was replaced: " + target);
            if (op == "rename" || (op == "pin" && !kw["name"].isNull()))
                check_name(kw["name"]);
            result = p.apply(op, row, kw, access);
        }
        if (op != "continue")
            result.removeMember("prefix");
        if (p.mode) {
            views.emplace(str(result["token"]), std::move(p));
        }
        return result;
    }
};
} // namespace

int automation(const Options &opts)
{
    const auto &flags = opts.flags;
    bool json = flags.isMember("json"), run = opts.op == "run", events = opts.op == "events";
    bool watch = events || run || flags.isMember("exit");
    regex_t regex{};
    std::unique_ptr<regex_t, decltype(&regfree)> pattern(nullptr, regfree);
    if (flags.isMember("regex")) {
        if (regcomp(&regex, flags["regex"].asCString(), REG_EXTENDED | REG_NOSUB | REG_NEWLINE))
            throw runtime_error("invalid regular expression");
        pattern.reset(&regex);
    }

    if (request("", "start", obj())["_managed"] != true)
        throw runtime_error("terminal automation requires a managed server");
    auto peer = management_peer(automation_connection(),
                                N2T_CAP_SESSION_LIST | N2T_CAP_SESSION_WATCH |
                                    N2T_CAP_SESSION_VIEW | N2T_CAP_TERM_AUTOMATION);
    auto c = peer.get();
    if (!(n2t_client_get_info(c)->caps & N2T_CAP_TERM_AUTOMATION))
        throw runtime_error("terminal automation unavailable");
    J rows = arr();
    if (watch) {
        n2t_session_watch q{++peer.seq, 1};
        auto data = peer.reply(n2t_client_session_watch(c, &q)).session_snapshot.sessions;
        while (data.len)
            rows.append(decode_row(data));
    } else
        rows = peer.list();

    J target;
    if (events) {
        std::cout << dump(obj({{"event", "snapshot"}, {"sessions", rows}})) << std::endl;
    } else if (run) {
        // Subscribe first so even a command that exits before launch returns is observed.
        J args = arr({"--"});
        for (auto &token : opts.tokens)
            args.append(token);
        target = request("", "launch", obj({{"program", "term"}, {"args", args},
                                             {"detached", true}}))["session"];
    } else {
        target = resolve_session(rows, opts.paths.front());
    }

    const double end = flags.isMember("timeout") ? now() + flags["timeout"].asInt() / 1000.0 : -1;
    auto remaining = [&] {
        if (end < 0)
            return -1;
        double ms = (end - now()) * 1000;
        if (ms <= 0)
            throw runtime_error("timeout");
        return int(std::ceil(ms));
    };
    J result = obj();
    if (!events)
        result["session_id"] = target["id"].asString();
    if (!watch) {
        Key key(str(target["launch_id"]), 16);
        auto lines = flags.get("lines", 0).asUInt();
        for (;;) {
            n2t_session_capture q{++peer.seq, target["id"].asUInt(), key.value, lines,
                                  uint8_t(flags.isMember("scrollback"))};
            protocol(n2t_client_session_capture(c, &q));
            if (!protocol(n2t_client_step(c, end < 0 ? 15000 : remaining())))
                throw runtime_error("timeout");
            auto text = unpack(peer.reply(0).session_capture_reply.text);
            if (opts.op == "capture") {
                result["text"] = text;
                std::cout << (json ? dump(result) : text) << "\n";
                return 0;
            }
            if (pattern ? !regexec(pattern.get(), text.c_str(), 0, nullptr, 0)
                        : text.find(str(flags["contains"])) != string::npos) {
                result["matched"] = true;
                if (json)
                    std::cout << dump(result) << "\n";
                return 0;
            }
            poll(nullptr, 0, end < 0 ? 50 : std::min(50, remaining()));
        }
    }

    while (std::cout) {
        if (!protocol(n2t_client_step(c, remaining())))
            throw runtime_error("timeout");
        auto event = peer.reply(0).session_event;
        auto row = decode_row(event.row);
        if (!events && row["launch_id"] != target["launch_id"])
            continue;
        if (event.row.len) {
            n2t_term_exit status{};
            protocol(n2t_decode_term_exit(&status, event.row.data, event.row.len));
            if (status.signal)
                result["signal"] = status.signal;
            else
                result["exit_code"] = status.exit_code;
        }
        if (events) {
            static const char *names[] = {"created", "updated", "renamed", "pinned", "exited", "expired"};
            result["event"] = names[event.change];
            result["sequence"] = Json::UInt64(event.sequence);
            result["session_id"] = row["id"].asString();
            result["session"] = row;
            result["reason"] = event.reason;
            std::cout << dump(result) << std::endl;
            result = obj();
        } else if (event.change >= N2T_SESSION_CHANGE_EXITED) {
            if (run && !result.isMember("signal") && !result.isMember("exit_code"))
                throw runtime_error("terminal ended without child status");
            if (json)
                std::cout << dump(result) << "\n";
            if (!run)
                return 0;
            return result.isMember("signal") ? 128 + result["signal"].asInt()
                                             : result["exit_code"].asInt();
        }
    }
    return 1;
}

int serve(int lock)
{
    signal(SIGCHLD, SIG_DFL);
    signal(SIGTERM, stop_signal);
    signal(SIGINT, stop_signal);
    n2t_plat_adopt_descendants();
    Manager manager;
    auto path = directory("manager") + "/control";
    unlink(path.c_str());
    auto listener = listen_on(path, SOCK_STREAM);
    close(lock);
    double idle = now();
    while (!stopping) {
        if (manager.pipe && !manager.started && now() - idle > 30)
            break;
        bool ready = readable(listener, 100);
        manager.tick();
        if (!ready || stopping)
            continue;
        Fd conn(n2t_accept(listener, false));
        if (conn < 0)
            continue;
        idle=now();
        J reply;
        string token;
        auto release_lost = [&] {
            if (token.empty())
                return;
            try {
                manager.release(token, "lost");
            } catch (...) {
                // Drop only the undelivered view so EOF or lease expiry can reclaim it.
                manager.watchers.erase(token);
                manager.views.erase(token);
            }
            token.clear();
        };
        try {
            timeout(conn, 2);
            auto data = read_line(conn);
            if (data == "automation-v2" && manager.pipe) {
                // Wait for read_line to finish before sending the SCM_RIGHTS marker.
                manager.instruction(obj({{"automation", true}}));
                if (n2t_transport_send_fd(manager.pipe.get(), conn) != 1)
                    send_data(manager.fd(), "!"); // Cancel the pending receive.
                // Keep conn open through admission so the FD is never only in flight.
                if (read_line(manager.fd()) != true)
                    throw runtime_error("management admission failed");
                send_data(conn, "true\n");
                continue;
            }
            if (data == "automation" && manager.pipe) {
                auto transport = channel(Fd(check(fcntl(conn, F_DUPFD_CLOEXEC, 3))));
                auto peer = manager.admit(true, false, "", false);
                if (n2t_transport_send_fd(transport.get(), peer) != 1)
                    throw runtime_error("cannot send management channel");
                continue;
            }
            if (!data.isArray() || data.size() != 2 || !data[1].isObject() ||
                !has(operations, str(data[0])))
                throw runtime_error("invalid manager request");
            auto op = str(data[0]);
            auto kw = data[1];
            bool watch = kw["_watch"].asBool();
            bool ssh_lease = kw.get("_ssh_lease_supported", 0) == 1 && has(acquisitions, op);
            kw.removeMember("_watch");
            kw.removeMember("_ssh_lease_supported");
            // A desktop window owns the bootstrap channel until tabs takes its lease.
            if (manager.pipe && kw.get("desktop", false) == true && kw["_window"] == true)
                ssh_lease = false;
            auto result = manager.dispatch(op, kw, ssh_lease);
            token = result.get("token", "").asString();
            if (result.get("_managed", false) == true &&
                ((op == "start" && kw.isMember("_picker")) ||
                 (!token.empty() && kw["_window"] == true))) {
                J presentation = obj();
                if (kw["desktop"] == true) {
                    presentation["desktop"] = true;
                    presentation["_local_sdl"] = watch && kw["_local_sdl"] == true;
                    presentation["_touch_workspace"] = watch && kw["_touch_workspace"] == true;
                    presentation["_lifetime"] = kw["_lifetime"];
                    presentation["prefix"] = kw.get("_prefix", result.get("prefix", ""));
                    presentation["context"] = kw["_context"];
                    presentation["picker_mode"] = kw["_picker"];
                    presentation["readonly"] = kw["readonly"];
                } else if (op == "start" && kw["_picker"] != "folders") {
                    result["sessions"] = manager.dispatch("list", obj(), false)["sessions"];
                    if (kw["_picker"] == "tree")
                        presentation["previews"] = preview_rows(result["sessions"]);
                }
                if (!token.empty())
                    presentation["tokens"] = arr({token});
                auto window = manager.dispatch("present", presentation, false);
                result["window"] = window["window"];
                if (window["_desktop"] == true)
                    result["_desktop"] = true;
                result["_window_lease"] = true;
            }
            if (watch && result.get("_window_lease", false) == true)
                manager.windows.at(str(result["window"])).owner =
                    Fd(check(fcntl(conn, F_DUPFD_CLOEXEC, 3)));
            if (!token.empty() && result.get("_desktop", false) != true &&
                (result["_managed"] == true || result["session"]["program"] != "raw")) {
                if (watch)
                    manager.watchers[token] = Fd(check(fcntl(conn, F_DUPFD_CLOEXEC, 3)));
                else if (ssh_lease) {
                    if (!manager.pipe) {
                        auto &app = manager.apps.at(result["session"]["id"].asUInt());
                        app.tokens.at(token).ssh_deadline = now() + ssh_lease_seconds;
                    }
                    result["_ssh_lease"] = 1;
                }
            }
            reply = obj({{"result", result}});
        } catch (const exception &e) {
            release_lost();
            reply = obj({{"error", e.what()}});
        }
        if (stopping)
            unlink(path.c_str());
        try {
            send_data(conn, dump(reply) + "\n");
        } catch (const exception &) {
            release_lost();
        }
        if (stopping)
            return 0;
    }
    unlink(path.c_str());
    return 0;
}

// SSH viewers without a renewal worker still own their token, with an empty Fd.
std::map<string, Fd> leases;
static std::set<pid_t> lease_workers;

void reap_ssh_leases()
{
    for (auto i = lease_workers.begin(); i != lease_workers.end();) {
        if (exited(*i)) {
            wait_child(*i);
            i = lease_workers.erase(i);
        } else
            ++i;
    }
}

static Env remote_paths;

string remote_binary(const string &host)
{
    auto it = remote_paths.find(host);
    if (it == remote_paths.end())
        return "n2t";
    string quoted = "'";
    for (char c : it->second)
        quoted += c == '\'' ? "'\\''" : string(1, c);
    return quoted + "'";
}

static Process ssh_rpc(const string &host)
{
    Args cmd{"ssh", "-T", "-o", "BatchMode=yes"};
    char config[PATH_MAX];
    n2t_ssh_policy policy;
    int saved = n2t_ssh_policy_for_destination(host.c_str(), config, sizeof config, &policy);
    if (saved < 0)
        throw std::system_error(-saved, std::generic_category(), "saved SSH policy");
    if (saved)
        cmd.insert(cmd.end(), {"-F", config});
    if (policy.supplied)
        cmd.insert(cmd.end(), {"-S", policy.supplied, "-oControlMaster=no", "-oStrictHostKeyChecking=yes",
                               "-oUpdateHostKeys=no"});
    else if (saved)
        cmd.insert(cmd.end(), {"-S", policy.control});
    cmd.insert(cmd.end(), {"--", host, remote_binary(host) + " _rpc"});
    Process ssh(std::move(cmd));
    ssh.capture_limit = limit;
    ssh.unset = {"N2T_PLUGIN_PATH"};
    return ssh;
}

static J remote_request(const string &host, const J &args, int seconds)
{
    auto ssh = ssh_rpc(host);
    bool launching = args["op"] == "launch" || args["op"] == "continue";
    struct Diagnostics {
        string text;
        bool show;
        ~Diagnostics()
        {
            if (!show || text.empty())
                return;
            try {
                auto message = safe(text, 64 * 1024);
                fwrite(message.data(), 1, message.size(), stderr);
            } catch (...) {
            }
        }
    } errors{{}, !launching};
    auto input = dump(args);
    string reply;
    size_t initial_errors = 0;
    try {
        reply = ssh.capture(input, seconds, &errors.text);
    } catch (const ProcessExit &e) {
        if (e.status != 127)
            throw;
        initial_errors = errors.text.size();
        ssh = ssh_rpc(host);
        // Keep the first command literal for ForceCommand installations.
        ssh.args.back() = R"sh(
p="$HOME/.local/bin/n2t"
if [ ! -f "$p" ] || [ ! -x "$p" ]; then
    file="${XDG_STATE_HOME:-$HOME/.local/state}/n2t/bin-path"
    [ -f "$file" ] && IFS= read -r p < "$file" || exit 127
fi
case "$p" in /*) [ -f "$p" ] && [ -x "$p" ] && printf '%s' "$p" || exit 127 ;;
    *) exit 127 ;;
esac)sh";
        auto path = ssh.capture("", seconds, &errors.text);
        if (path.empty() || path.front() != '/' || path.find_first_of("\n\r\0", 0, 3) != string::npos)
            throw runtime_error("invalid remote n2t path");
        remote_paths[host] = path;
        reply = ssh_rpc(host).capture(input, seconds, &errors.text);
    }
    J data;
    try {
        data = parse(reply);
    } catch (const exception &) {
        throw runtime_error("invalid remote reply");
    }
    errors.text.erase(0, initial_errors);
    if (data.isMember("error")) {
        auto message = str(data["error"]);
        if (launching) {
            auto program = args["program"].asString();
            if (message.rfind("session already exists: ", 0) == 0)
                throw runtime_error("session already exists");
            if (!has({"session already exists", "plugin changed, refresh catalog",
                      "no closed app viewer for this host", "last closed app is no longer running",
                      program + " failed to start", program + " exited during startup"}, message))
                throw runtime_error("remote application launch failed");
        }
        throw runtime_error(safe(message, 64 * 1024));
    }
    return data;
}

int ssh_lease_worker(const string &host)
{
    auto renewal = read_line(STDIN_FILENO);
    J path;
    if (renewal.removeMember("binary", &path))
        remote_paths[host] = str(path);
    int interval = ssh_renew_seconds;
    while (!readable(STDIN_FILENO, interval * 1000)) {
        try {
            string diagnostics;
            auto result = parse(ssh_rpc(host).capture(dump(renewal), 3, &diagnostics));
            if (result["renewed"] == false ||
                result["error"] == "unknown manager operation: renew" ||
                result["error"] == "invalid manager request")
                break;
            interval = result["renewed"] == true ? ssh_renew_seconds : ssh_retry_seconds;
        } catch (const exception &) {
            interval = ssh_retry_seconds;
        }
    }
    return 0;
}

static Fd start_renewal(const string &host, J renewal)
{
    int pair[2];
    check(n2t_socketpair(SOCK_STREAM, pair, false));
    Fd owner(pair[0]), worker(pair[1]);
    Process lease({binary, "_ssh_lease", host});
    lease.daemon = true;
    lease.dup_fds = {{worker, STDIN_FILENO}, {worker, STDOUT_FILENO}};
    lease_workers.insert(lease.spawn());
    worker = Fd();
    timeout(owner, 5);
    if (remote_paths.count(host))
        renewal["binary"] = remote_paths.at(host);
    send_data(owner, dump(renewal) + "\n");
    return owner;
}

static void stage_ssh_lease(const string &host, const J &result, std::map<string, Fd> &acquired)
{
    const auto token = str(result["token"]);
    auto renewal = obj(
        {{"op", "renew"}, {"token", token}, {"launch_id", str(result["session"]["launch_id"])}});
    if (result["_managed"] == true) {
        renewal["session_id"] = result["session"]["id"];
        renewal["read_only"] = result["read_only"];
    }
    // The acquisition reply can arrive after the manager's provisional deadline.
    if (remote_request(host, renewal, 3)["renewed"] != true)
        throw runtime_error("SSH viewer lease expired before it could be confirmed");
    acquired.emplace(token, start_renewal(host, std::move(renewal)));
}

static void discard_acquisition(const string &host, const J &kw, const J &result, bool acquiring)
{
    // Validate each grant independently. A failed cleanup RPC queues its own retry.
    auto fresh = [&](const J &key, size_t length) {
        return key.isString() && hex_id(key.asString(), length) && !leases.count(key.asString()) &&
               key != kw["_source"] && key != kw["window"] && result["window"] != result["token"];
    };
    bool creating = (kw["op"] == "present" && kw["close"] != true && kw.get("window", "") == "") ||
                    (result["_managed"] == true && ((acquiring && kw["_window"] == true) ||
                                                   (kw["op"] == "start" && kw.isMember("_picker"))));
    if (creating && result["_window_lease"] == true && fresh(result["window"], 16)) {
        try {
            request(host, "present", obj({{"window", result["window"]}, {"close", true}}));
        } catch (const exception &e) {
            warn(string("window cleanup failed: ") + e.what());
        }
    }
    // A desktop's bootstrap lease belongs to its window.
    if (!acquiring || result["_desktop"] == true || !fresh(result["token"], 48))
        return;
    try {
        const auto &row = result["session"];
        auto launch = validate_session_identity(row);
        if (launch.empty() || (row["managed"] == true && result["_managed"] != true) ||
            (kw.isMember("launch_id") && kw["launch_id"] != launch))
            return;
        if (kw["op"] == "attach") {
            auto target = str(kw["target"]);
            if (target != row["id"].asString() && row["name"] != target)
                return;
        }
        request(host, "release", obj({{"token", result["token"]}, {"reason", "lost"},
                                      {"session_id", row["id"]}, {"launch_id", launch}}));
    } catch (const exception &e) {
        warn(string("viewer cleanup failed: ") + e.what());
    }
}

J request(string host, string op, J kw, bool rpc)
{
    if (op == "capabilities")
        return host.empty() ? capabilities() : remote_request(host, obj({{"op", op}}), 20);
    if (op == "version") {
        bool all = kw["all"] == true;
        return host.empty() ? versions(all)
                            : remote_request(host, obj({{"op", op}, {"all", all}}), 15);
    }
    if (!has(operations, op) || (op == "config_reload" && (rpc || !host.empty())))
        throw runtime_error("unknown manager operation: " + op);
    // Native SDL and desktop-stdio both start locally with an empty context.
    if (rpc || !host.empty() || op != "start")
        kw.removeMember("_local_sdl");
    if (rpc || !host.empty() || !has({"start", "launch", "attach"}, op))
        kw.removeMember("_touch_workspace");
    // For acquisitions command() sets both flags only for the bundled desktop viewer.
    if (!rpc && host.empty() && has(acquisitions, op) && kw.get("_window", false) == true &&
        kw.get("desktop", false) == true && kw["_touch_workspace"] != true)
        kw["_local_sdl"] = true;
    bool closing = op == "present" && kw["close"] == true;
    // Keep the owner alive until a normal desktop close reaches the destination.
    Fd owner;
    if (closing) {
        auto key = str(kw["window"]);
        if (kw["normal"] == true && leases.count(key))
            owner = std::move(leases.at(key));
        leases.erase(key);
    }
    if (!host.empty()) {
        reap_ssh_leases();
        auto send = [&](const J &args, int seconds) { return remote_request(host, args, seconds); };
        auto send_release = [&](const J &args, int seconds) {
            auto result = send(args, seconds);
            if (args.get("_confirm_detach", false) == true && result["detached"] != true)
                warn("detach could not be confirmed for the SSH viewer lease");
            return result;
        };
        // Tab navigation can run during reconnect. Keep detach responsive even then.
        if (op == "list" && kw.get("_resume", false).asBool()) {
            kw.removeMember("_resume");
            kw["op"] = op;
            return send(kw, 2);
        }
        // A bridge outage can also drop the release RPC. Release is idempotent by token.
        auto dir = directory("manager");
        auto prefix = dir + "/lost-" + digest(host) + "-";
        if (op != "release") {
            for (auto &entry : fs::directory_iterator(dir)) {
                auto path = entry.path().string();
                if (path.rfind(prefix, 0) != 0 || entry.path().extension() != ".json")
                    continue;
                auto release = obj({{"op", "release"}, {"reason", "lost"}});
                try {
                    const auto pending = read_private(path, limit);
                    if (pending.isObject() && pending.isMember("window")) {
                        release = obj({{"op", "present"}, {"window", str(pending["window"])},
                                       {"close", true}});
                    } else if (pending.isObject()) {
                        auto reason = str(pending["reason"]);
                        if (!has({"close", "detach", "lost"}, reason))
                            throw runtime_error("invalid pending release");
                        release["reason"] = reason;
                        if (pending.get("_confirm_detach", false) == true)
                            release["_confirm_detach"] = true;
                        const auto &metadata = pending["queued_history"];
                        if (!metadata.isNull()) {
                            validate_queued_history(metadata);
                            release["queued_history"] = metadata;
                        }
                    }
                    if (pending.isObject() && pending.isMember("launch_id")) {
                        release["session_id"] = pending["session_id"];
                        release["launch_id"] = pending["launch_id"];
                    }
                    if (release["op"] == "release")
                        release["token"] = str(pending.isObject() ? pending["token"] : pending);
                } catch (const exception &e) {
                    std::error_code ec;
                    if (fs::exists(entry.symlink_status(ec)))
                        warn(string("lost viewer cleanup failed: ") + e.what());
                    continue;
                }
                try {
                    release["_deferred"] = true;
                    send_release(release, 15);
                } catch (const exception &e) {
                    warn(string("lost viewer cleanup failed: ") + e.what());
                    break;
                }
                std::error_code ec;
                if (!fs::remove(path, ec) && ec)
                    warn("lost viewer cleanup failed: " + ec.message());
            }
        }
        if (has(acquisitions, op) || (op == "start" && kw.get("desktop", false) == true))
            kw["_context"] = host;
        kw["op"] = op;
        bool acquiring = has(acquisitions, op) && !kw.get("detached", false).asBool();
        bool offer_lease = acquiring && env("N2T_SSH_LEASES") == "1";
        if (offer_lease)
            kw["_ssh_lease_offer"] = 1;
        J result;
        try {
            result =
                op == "release"
                    ? send_release(kw, 2)
                    : send(kw, op == "present" ? 3
                               : has({"list", "toggle", "rename", "stop", "folders", "catalog"}, op)
                                   ? 15
                                   : 0);
            validate_lease_reply(kw, result, acquiring, offer_lease);
            std::map<string, Fd> acquired;
            if (result.get("_window_lease", false) == true) {
                auto key = str(result["window"]);
                acquired.emplace(key, start_renewal(host, obj({{"op", "renew"}, {"window", key}})));
            }
            if (offer_lease && result.get("_ssh_lease", 0) == 1)
                stage_ssh_lease(host, result, acquired);
            else if (acquiring && result.get("_desktop", false) != true)
                acquired.try_emplace(str(result["token"]));
            leases.merge(acquired);
            if (op == "release")
                leases.erase(str(kw["token"]));
            return result;
        } catch (...) {
            if (result.isObject() && (acquiring || op == "start" || (op == "present" && !closing)))
                discard_acquisition(host, kw, result, acquiring);
            if (closing)
                publish(prefix + digest(str(kw["window"])) + ".json",
                        obj({{"window", kw["window"]}}));
            if (op == "release") {
                leases.erase(str(kw["token"]));
                auto pending = kw["reason"] == "lost" && !kw.isMember("launch_id")
                                   ? kw["token"]
                                   : obj({{"token", kw["token"]}, {"reason", kw["reason"]}});
                if (kw.isMember("launch_id")) {
                    pending["session_id"] = kw["session_id"];
                    pending["launch_id"] = kw["launch_id"];
                }
                if (kw.get("_confirm_detach", false) == true)
                    pending["_confirm_detach"] = true;
                if (pending.isObject() && kw["reason"] != "lost" && !kw["context"].isNull()) {
                    pending["queued_history"] = obj({{"context", kw["context"]},
                                                     {"prefix", kw["prefix"]},
                                                     {"read_only", kw.get("read_only", false)}});
                }
                publish(prefix + digest(str(kw["token"])) + ".json", pending);
            }
            throw;
        }
    }
    if (op == "folders")
        return folders(kw["roots"]);
    if (op == "launch") {
        kw["cwd"] = fs::current_path().string();
    }
    auto dir = directory("manager"), path = dir + "/control";
    Fd lock;
    if (op != "renew" && op != "config_reload")
        lock = lock_file(dir + "/lock");
    // Keep the connection alive as the lease. A local CLI crash signals EOF.
    for (auto i = leases.begin(); i != leases.end();)
        if (i->second >= 0 && readable(i->second))
            i = leases.erase(i);
        else
            ++i;
    Fd conn;
    try {
        conn = connect_to(path, SOCK_STREAM, 2);
    } catch (const std::system_error &e) {
        if (!absent(e.code().value()))
            throw;
        if (op == "config_reload")
            throw runtime_error("no running managed destination");
        if (has({"status", "list", "shutdown"}, op))
            return unmanaged(op);
        if (op == "stop")
            throw runtime_error("no managed session");
        if (op == "release" || closing)
            return obj();
        if (op == "renew")
            return obj({{"renewed", false}});
        conn = start_manager(path, lock);
    }
    timeout(conn, 25);
    bool watch = has(acquisitions, op) && !kw.get("detached", false).asBool() && !rpc;
    bool watch_window = !rpc && ((op == "start" && kw.isMember("_picker")) ||
                                 (op == "present" && !closing && kw["window"].asString().empty()));
    if (watch || watch_window)
        kw["_watch"] = true;
    // Never replay an operation once the request could have reached the manager.
    send_data(conn, dump(arr({op, kw})) + "\n");
    auto reply = read_line(conn);
    if (op == "config_reload" && (reply["error"] == "invalid manager request" ||
                                  reply["error"] == "unknown manager operation: config_reload"))
        throw runtime_error("running manager does not support config reload. Restart it to upgrade.");
    if (op == "catalog" && reply["error"] == "invalid manager request")
        return catalog_page(kw);
    if (!reply["error"].isNull())
        throw runtime_error(str(reply["error"]));
    auto result = reply["result"];
    if ((watch || watch_window) && result.get("_window_lease", false) == true)
        leases[str(result["window"])] = Fd(check(fcntl(conn, F_DUPFD_CLOEXEC, 3)));
    if (watch && result.get("_desktop", false) != true &&
        (result["_managed"] == true || result["session"]["program"] != "raw"))
        leases[str(result["token"])] = std::move(conn);
    if (op == "release")
        leases.erase(str(kw["token"]));
    return result;
}
} // namespace cli
