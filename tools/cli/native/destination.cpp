#include "management.hpp"
extern "C" {
#include "n2t_server.h"
#include "n2t_log.h"
#include "n2t_commands.h"
}
#include <array>
#include <memory>
#include <sodium.h>
#include <sstream>
#include <utility>

namespace cli
{
namespace
{
struct Pending {
    uint32_t session;
    pid_t pid;
    Fd listener, producer;
    double expires;
    bool gpu;
};
// Match plugins/tabs/tabs_core.h, whose C UI dependencies are private to the plugins.
using TabId = std::array<uint32_t, 5>; // Session ID followed by the 16-byte launch ID.
// Saved tabs have no lease. Use those bytes for a group generation (zero in old files).
using Generation = std::array<uint8_t, 24>;
struct Group {
    vector<TabId> ids;
    Generation generation;
    bool operator==(const Group &other) const
    {
        return generation == other.generation && ids == other.ids;
    }
};
using Groups = vector<Group>;
struct Checkpoint {
    uint64_t desktop;
    TabId active;
    uint32_t count;
    struct {
        TabId id;
        uint16_t group, mode;
        Generation lease;
    } members[512];
};

Groups saved_groups(int fd, std::set<TabId> *active = nullptr)
{
    Checkpoint data;
    auto n = check(pread(fd, &data, sizeof data, 0));
    if (!n)
        return {};
    if (n != sizeof data || data.count > std::size(data.members))
        throw runtime_error("invalid tabs checkpoint");
    Groups groups;
    uint16_t previous = 0;
    for (size_t i = 0; i < data.count; ++i) {
        auto &m = data.members[i];
        if (!m.group && active)
            active->insert(m.id);
        if (!m.group || m.group == UINT16_MAX)
            continue;
        if (!m.id[0] || m.mode || m.group < previous)
            throw runtime_error("invalid saved tab");
        if (m.group != previous)
            groups.push_back({{}, m.lease});
        groups.back().ids.push_back(m.id);
        previous = m.group;
    }
    return groups;
}

Groups load_groups(const string &path)
{
    Fd fd(open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
    if (fd < 0 && errno == ENOENT)
        return {};
    struct stat st{};
    check(fd, path);
    check(fstat(fd, &st));
    if (!S_ISREG(st.st_mode) || st.st_uid != geteuid() || (st.st_mode & 077))
        throw runtime_error("unsafe saved groups file");
    return saved_groups(fd);
}

void write_groups(int fd, const Groups &groups)
{
    Checkpoint data{};
    uint16_t group = 0;
    for (auto &[members, generation] : groups) {
        if (members.empty())
            continue;
        ++group;
        for (auto &id : members) {
            if (data.count == std::size(data.members))
                throw runtime_error("too many saved tabs");
            data.members[data.count++] = {id, group, 0, generation};
        }
    }
    if (check(pwrite(fd, &data, sizeof data, 0)) != sizeof data)
        throw runtime_error("short tabs checkpoint write");
}

struct Host {
    n2t_server *server = nullptr;
    string dir = directory("manager");
    string picker = dir + "/picker";
    string live_env = dir + "/live.env";
    string config = config_path();
    struct stat last{}, failed{};
    bool loaded = false, exists = false, failed_exists = false;
    double retry_config = 0, config_delay = 1;
    int config_errno = 0;
    string config_error;
    J cfg = obj(), names = obj(), applied_grid;

    ~Host() { unlink(live_env.c_str()); }

    void plugin_env(Process &p, const string &program = "", int w = 0, int h = 0)
    {
        p.vars["N2T_LIVE_CONFIG"] = live_env;
        p.unset = {"N2T_TERM_CELL_W", "N2T_TERM_CELL_H"};
        for (auto &[key, value] : color_env(cfg)) {
            p.unset.push_back(key);
            if (!value.empty())
                p.vars[key] = value;
        }
        app_env(p.vars, cfg, program);
        if (!w) {
            auto g = grid(cfg);
            if (program.empty() && applied_grid.isNull())
                applied_grid = g;
            if (g.isNull())
                return;
            w = g[0].asInt();
            h = g[1].asInt();
        }
        p.vars["N2T_TERM_CELL_W"] = to_string(w);
        p.vars["N2T_TERM_CELL_H"] = to_string(h);
    }

    void write_live(const J &next) const
    {
        auto colors = color_env(next);
        string data = "N2T_THEME=" + colors["N2T_THEME"] + "\n";
        for (auto key : {"N2T_GUI_COLORS", "N2T_TERM_COLORS"})
            if (!colors[key].empty())
                data += string(key) + "=" + colors[key] + "\n";
        data += "N2T_TERM_FONT_PATH=" + next["term.font_path"].asString() + "\n";
        data += "N2T_TERM_FONT_SIZE=" + next["term.font_size"].asString() + "\n";
        if (next.isMember("term.hide_mouse"))
            data += "N2T_TERM_HIDE_MOUSE=" + to_string(next["term.hide_mouse"].asBool()) + "\n";
        data += "N2T_TERM_SELECTION=" + next["term.selection"].asString() + "\n";
        if (data.size() > 8192)
            throw runtime_error("live configuration exceeds 8 KiB");
        auto tmp = live_env + ".tmp";
        unlink(tmp.c_str());
        Fd fd(check(open(tmp.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600), tmp));
        try {
            if (size_t(check(write(fd, data.data(), data.size()), tmp)) != data.size())
                throw runtime_error("short live configuration write");
            check(close(std::exchange(fd.fd, -1)), tmp);
            check(rename(tmp.c_str(), live_env.c_str()), live_env);
        } catch (...) {
            unlink(tmp.c_str());
            throw;
        }
    }

    Fd listener;
    J rows;
    string stamp;
    double expires = 0;
    uint64_t generation = 0;
    Args strings;
    vector<n2t_catalog_item> items;
    std::map<string, Pending> pending;
    struct Window {
        Fd listener, io, checkpoint, router, event_listener, events;
        std::unique_ptr<PendingViewer> remote;
        bool desktop_mode = false, readonly = false, restoring = false, switching = false;
        uint64_t output_view_id = 0, manager = 0, ui = 0, commands_ui = 0;
        uint32_t session_id = 0, bootstrap = 0;
        unsigned new_windows = 0;
        bool popping_out = false;
        string popout;
        double popout_deadline = 0;
        uint32_t window_seq = 1;
        char ack[5]{};
        size_t sent = 0, received = 0;
        string launch_id, picker_mode, status, context, prefix;
        string command_context, next_picker;
        uint32_t timeout = 30;
        bool remote_persistent = true;
        std::set<uint32_t> app_keys;
        bool pass_text = false, new_tab = false;
        struct Overview {
            Transport ui{nullptr, n2t_transport_destroy};
            Fd picker;
            string incoming, to_ui, to_picker;
        } overview;
        Groups initial_groups;
        std::set<TabId> restored;
        pid_t pid = 0, commands = 0;

        bool overview_mode() const { return picker_mode == "overview" || picker_mode == "tree"; }

        string slot() const { return picker_mode.empty() ? "tabs" : overview_mode() ? "overview" : "picker"; }
        bool needs_commands() const { return picker_mode.empty() || (overview_mode() && !readonly); }

        string last_title, pending_title;
        size_t title_sent = 0;

        bool prepare_popout(const string &target)
        {
            std::istringstream input(target);
            string uuid, mode, extra;
            int64_t id;
            if (!(input >> id >> uuid >> mode) || id <= 0 || id > UINT32_MAX || input >> extra ||
                uuid.size() != 32 || uuid.find_first_not_of("0123456789abcdef") != string::npos ||
                (mode != "ro" && (mode != "rw" || readonly)))
                return false;
            auto seq = htole32(window_seq);
            auto session = htole32(static_cast<uint32_t>(id));
            popout = mode == "ro" ? "R" : "P";
            popout.append(reinterpret_cast<char *>(&seq), sizeof seq);
            popout.append(reinterpret_cast<char *>(&session), sizeof session).append(uuid);
            popout_deadline = now() + 35; // Allow the coordinator its 30-second startup timeout.
            return true;
        }

        void finish_popout(bool attached)
        {
            if (io >= 0)
                send_data(io, attached ? "popout.ok\n" : "popout.failed\n");
            popout.clear();
            popping_out = false;
            ++window_seq;
            sent = received = 0;
        }

        void drop_events()
        {
            events = Fd();
            sent = received = 0;
            // Only ordinary new-window requests can be replayed across reconnects.
            if (!popout.empty())
                finish_popout(false);
        }

        bool single_tab()
        {
            if (!bootstrap || output_view_id || checkpoint >= 0)
                return false;
            // A fresh checkpoint skips saved groups on the initial attach only.
            checkpoint = Fd(check(n2t_tmpfd("n2t-tabs")));
            return true;
        }

        void acknowledge()
        {
            received = 0;
            auto seq = htole32(window_seq);
            if ((ack[0] != 'A' && ack[0] != 'F') || memcmp(ack + 1, &seq, sizeof seq))
                drop_events();
            else if (!popout.empty())
                finish_popout(ack[0] == 'A');
            else {
                --new_windows;
                ++window_seq;
                sent = 0;
            }
        }

        void step_events(const J &names)
        {
            if (!popout.empty() && (events < 0 || now() >= popout_deadline))
                drop_events();
            if (event_listener >= 0 && readable(event_listener)) {
                drop_events();
                events = Fd(check(n2t_accept(event_listener, false)));
                title_sent = 0;
                last_title.clear();
                pending_title.clear();
            }
            if (events < 0)
                return;
            size_t event_size = popout.empty() ? 5 : popout.size();
            if (readable(events)) {
                auto n = recv(events, ack + received, sizeof ack - received, MSG_DONTWAIT);
                if (n < 0 && (errno == EAGAIN || errno == EINTR))
                    return;
                if (!received && !sent && n == 1 && ack[0] == 'S' && single_tab()) {
                    send_data(events, "S");
                    return;
                }
                if (n <= 0 || sent != event_size) {
                    drop_events();
                    return;
                }
                received += n;
                if (received == sizeof ack)
                    acknowledge();
                return;
            }
            // The checkpoint tracks focus, while the session watch tracks renames.
            if (!sent && !title_sent && checkpoint >= 0 && picker_mode.empty()) {
                TabId active{};
                if (pread(checkpoint, &active, sizeof active, offsetof(Checkpoint, active)) == sizeof active &&
                    active[0]) {
                    char uuid[33];
                    sodium_bin2hex(uuid, sizeof uuid, reinterpret_cast<const uint8_t *>(&active[1]), 16);
                    if (names.isMember(uuid)) {
                        auto title = str(names[uuid]);
                        if (!context.empty())
                            title += " @ " + context;
                        if (title == last_title)
                            pending_title.clear();
                        else if (title.size() < 4096 && printable(title)) {
                            auto len = htole32(title.size());
                            pending_title = "T" + string(reinterpret_cast<char *>(&len), 4) + title;
                        }
                    }
                }
            }
            if (!pending_title.empty()) {
                auto n = send(events, pending_title.data() + title_sent, pending_title.size() - title_sent,
                              MSG_DONTWAIT | N2T_SEND_FLAGS);
                if (n > 0) {
                    title_sent += n;
                    if (title_sent == pending_title.size()) {
                        last_title = pending_title.substr(5);
                        pending_title.clear();
                        title_sent = 0;
                    }
                } else if (!n || (errno != EAGAIN && errno != EINTR))
                    drop_events();
                return;
            }
            if ((!popout.empty() || (new_windows && !popping_out)) && sent < event_size) {
                char window[5] = {'W'};
                auto seq = htole32(window_seq);
                memcpy(window + 1, &seq, sizeof seq);
                auto event = popout.empty() ? window : popout.data();
                auto n = send(events, event + sent, event_size - sent, MSG_DONTWAIT | N2T_SEND_FLAGS);
                if (n > 0)
                    sent += n;
                else if (!n || (errno != EAGAIN && errno != EINTR))
                    drop_events();
            }
        }
    };
    std::map<string, Window> windows;
    vector<pid_t> remote_viewers;
    uint64_t serial = 0;
    n2t_string keep(string value)
    {
        strings.push_back(std::move(value));
        return wire_text(strings.back());
    }
    void rebuild(string priority)
    {
        expires = 0;
        rows = discover_apps(priority, cfg);
        strings.clear();
        strings.reserve(rows.size() * 6);
        items.clear();
        for (const auto &r : rows) {
            auto reason = r["reason"].asString();
            uint16_t state = !r.isMember("reason")               ? N2T_CATALOG_STATE_SELECTED
                             : reason == "conflict"              ? N2T_CATALOG_STATE_CONFLICT
                             : reason == "reserved ID"           ? N2T_CATALOG_STATE_RESERVED
                             : reason == "incompatible protocol" ? N2T_CATALOG_STATE_INCOMPATIBLE
                             : reason == "deferred"              ? N2T_CATALOG_STATE_DEFERRED
                             : reason.rfind("shadowed", 0) == 0  ? N2T_CATALOG_STATE_OVERRIDDEN
                                                                 : N2T_CATALOG_STATE_BROKEN;
            items.push_back({keep(r["id"].asString()), keep(r["tier"].asString()),
                             keep(r["path"].asString()),
                             keep(r["source"] == "manifest" ? "sidecar"
                                  : r["source"] == "probe"  ? "executable"
                                                            : ""),
                             state, keep(reason),
                             keep(r.isMember("descriptor") ? dump(r["descriptor"]) : "")});
        }
        generation = number(dump(rows));
        expires = now() + 1;
    }
    static int catalog(void *ctx, bool refresh, n2t_string priority, uint64_t *generation,
                       const n2t_catalog_item **items, uint32_t *count)
    try {
        auto &h = *static_cast<Host *>(ctx);
        if (!h.loaded)
            return N2T_MGMT_CODE_INTERNAL;
        auto stamp = catalog_stamp();
        auto id = unpack(priority);
        if (refresh || now() >= h.expires || stamp != h.stamp ||
            (!id.empty() && std::any_of(h.rows.begin(), h.rows.end(), [&](const J &row) {
                return row["id"] == id && row["reason"] == "deferred";
            }))) {
            h.rebuild(id);
            h.stamp = std::move(stamp);
        }
        *generation = h.generation;
        *items = h.items.data();
        *count = h.items.size();
        return 0;
    } catch (...) {
        return N2T_MGMT_CODE_INTERNAL;
    }

    static bool reuse(void *ctx, uint32_t index)
    {
        const auto &h = *static_cast<Host *>(ctx);
        return h.rows[index]["reuse"] == true;
    }

    static int spawn(void *ctx, const n2t_session_launch *m, uint32_t id, int producer,
                     pid_t *child, int *stderr_fd)
    try {
        auto &h = *static_cast<Host *>(ctx);
        auto program = unpack(m->plugin_id);
        Fd executable;
        auto row = application(h.rows, program);
        auto selected = checked_plugin(row.get("backend", program).asString(), "app", executable, h.cfg);
        if (m->generation != h.generation || row["revision"] != selected["revision"])
            return N2T_MGMT_CODE_CATALOG_CHANGED;
        Args tokens;
        for (auto bytes = m->argv; bytes.len;) {
            n2t_text_item arg{};
            int n = n2t_decode_text_item(&arg, bytes.data, bytes.len);
            if (n <= 0)
                return N2T_MGMT_CODE_INVALID_ARGUMENT;
            tokens.push_back(unpack(arg.value));
            bytes.data += n;
            bytes.len -= n;
        }
        auto cwd = unpack(m->cwd);
        if (!fs::is_directory(cwd))
            return N2T_MGMT_CODE_INVALID_ARGUMENT;
        // URI-only producers connect once. Keep the assigned endpoint live until then.
        auto path = h.dir + "/p" + to_string(++h.serial);
        Process p(
            {str(selected["path"]), "--connect", "unix://" + path, "--session", to_string(id)});
        p.executable = executable;
        p.daemon = true;
        p.cwd = cwd;
        h.plugin_env(p, str(selected["descriptor"]["id"]), m->cols, m->rows);
        for (auto &arg : launch_arguments(row, selected, tokens, p.vars))
            p.args.push_back(str(arg));
        const char *link = getenv("N2T_GPU_LINK");
        bool gpu = link ? string(link) == "1" :
                          selected["tier"] == "standard" && selected["id"] == "wl";
        if (!link && gpu) p.vars.emplace("N2T_GPU_LINK", "auto");
        unlink(path.c_str());
        auto &entry = h.pending[path];
        try {
            entry = {id, 0, listen_on(path, SOCK_STREAM),
                     Fd(check(fcntl(producer, F_DUPFD_CLOEXEC, 3))), now() + 8, gpu};
            check(n2t_configure_fd(entry.listener, true));
            int pipe[2];
            check(n2t_pipe(pipe, true));
            Fd reader(pipe[0]), writer(pipe[1]);
            p.dup_fds.emplace_back(writer, STDERR_FILENO);
            *child = entry.pid = p.spawn();
            *stderr_fd = reader.fd;
            reader.fd = -1;
        } catch (...) {
            h.pending.erase(path);
            unlink(path.c_str());
            return N2T_MGMT_CODE_SPAWN_FAILED;
        }
        return 0;
    } catch (...) {
        return N2T_MGMT_CODE_INVALID_ARGUMENT;
    }

    n2t_grant grant(bool plugin, bool ro, bool timed, string context)
    {
        n2t_grant g{};
        g.role = plugin ? N2T_CLIENT_ROLE_PLUGIN : N2T_CLIENT_ROLE_ADMIN;
        g.view_id = ++serial;
        g.history_id = plugin ? 0 : number(context);
        g.caps = N2T_MANAGEMENT_CAPS;
        g.writer = g.rename = g.persist = g.stop = g.pin_on_launch = !ro;
        g.detach = g.refresh = !plugin && !ro;
        g.control_only = !plugin;
        g.timed = timed;
        g.raw = !plugin;
        return g;
    }
    n2t_grant preview_grant(bool plugin)
    {
        auto g = grant(plugin, true, false, "");
        g.preview_only = true;
        g.caps = N2T_CAP_SESSION_LIST | N2T_CAP_SESSION_WATCH | N2T_CAP_SESSION_VIEW;
        return g;
    }
    static pid_t start_child(Process &p, Fd &io)
    {
        int pair[2];
        check(n2t_socketpair(SOCK_STREAM, pair, false));
        io = Fd(pair[0]);
        Fd child(pair[1]);
        return p.spawn(child);
    }
    static void reap(pid_t &pid)
    {
        if (!pid)
            return;
        if (!exited(pid))
            kill(pid, SIGKILL);
        while (waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {
        }
        pid = 0;
    }
    static void stop_commands(Window &w)
    {
        if (!w.commands)
            return;
        send(w.router, "quit\n", 5, N2T_SEND_FLAGS | MSG_DONTWAIT);
        for (double end = now() + 0.1; !exited(w.commands) && now() < end;)
            usleep(1000);
        w.router = Fd();
        reap(w.commands);
        w.command_context.clear();
        w.app_keys.clear();
    }
    static string provider_id(const J &cfg, const string &slot)
    {
        return cfg.get("desktop." + slot, slot == "picker" ? "default-picker" : slot).asString();
    }
    static J provider(const J &cfg, string slot, Fd &exe)
    {
        if (slot == "overview" && !cfg.isMember("desktop.overview"))
            slot = "picker";
        auto selected = checked_plugin(provider_id(cfg, slot), "desktop", exe, cfg);
        auto &roles = selected["descriptor"]["provides"];
        if (std::find(roles.begin(), roles.end(), J(slot)) == roles.end())
            throw runtime_error("wrong provider for desktop." + slot);
        return selected;
    }
    void start_commands(n2t_server *s, Window &w)
    try {
        Fd exe;
        auto selected = provider(cfg, "commands", exe);
        auto ui = plugin_channel(s, w, &w.commands_ui);
        Process p({str(selected["path"]), "--route", "--fd", "3"});
        p.dup_fds.emplace_back(n2t_transport_get_fd(ui.get()), 3);
        p.executable = exe;
        plugin_env(p);
        if (w.readonly)
            p.args.push_back("--read-only");
        if (!w.prefix.empty())
            p.args.insert(p.args.end(), {"--prefix", w.prefix});
        auto child = start_child(p, w.router);
        // Routing waits synchronously, so finish the UI handshake before accepting input.
        try {
            route(w.router, "focus 0", s);
            w.commands = child;
        } catch (...) {
            reap(child);
            throw;
        }
    } catch (const exception &e) {
        warn(e.what());
    }
    static string route(int fd, const string &line, n2t_server *startup = nullptr)
    {
        send_data(fd, line + "\n");
        string reply;
        // A stalled plugin must not block other windows indefinitely.
        double end = now() + 0.5;
        while (startup && now() < end && !readable(fd))
            if (n2t_server_step(startup, 5) < 0)
                throw runtime_error("commands UI startup failed");
        while (reply.size() < 256 && now() < end && readable(fd, 500)) {
            auto part = packet_data(fd, 256);
            if (part.empty())
                break;
            reply += part;
            if (reply.size() > 256)
                break;
            if (reply.find('\n') == reply.size() - 1) {
                reply.pop_back();
                return reply;
            }
        }
        throw runtime_error("invalid or missing commands reply");
    }
    static bool input(void *ctx, uint64_t id, uint16_t op, const uint8_t *data, size_t len,
                      n2t_string program, bool readonly)
    {
        auto &host = *static_cast<Host *>(ctx);
        for (auto &[key, w] : host.windows) {
            if (w.output_view_id != id || !w.commands)
                continue;
            if (!w.next_picker.empty() || w.new_tab)
                return op != N2T_OP_FOCUS_EVENT;
            try {
                bool overview = w.overview_mode();
                auto context = overview ? "context - overview 0"
                                        : "context " + unpack(program) + " app " + (readonly ? "1" : "0");
                if (context != w.command_context) {
                    if (route(w.router, context) == "help 0")
                        n2t_server_desktop_overlay(host.server, w.commands_ui, false);
                    w.command_context = context;
                    w.pass_text = false;
                }
                bool pass = w.pass_text && op == N2T_OP_TEXT_INPUT;
                w.pass_text = false;
                string line;
                n2t_key_event k{};
                if (op == N2T_OP_KEY_EVENT) {
                    n2t_decode_key_event(&k, data, len);
                    // The server ignores a second press until it sees the matching release.
                    if (k.action == N2T_KEY_ACTION_RELEASE)
                        pass = w.app_keys.erase(k.hid_usage);
                    unsigned mods = 0;
                    if (k.modifiers & N2T_MODIFIER_CTRL) mods |= N2T_CHORD_CTRL;
                    if (k.modifiers & N2T_MODIFIER_ALT) mods |= N2T_CHORD_ALT;
                    if (k.modifiers & N2T_MODIFIER_SHIFT) mods |= N2T_CHORD_SHIFT;
                    if (k.modifiers & N2T_MODIFIER_SUPER) mods |= N2T_CHORD_SUPER;
                    line = "key " + to_string(k.hid_usage) + " " + to_string(mods) + " " +
                           to_string(k.action != N2T_KEY_ACTION_RELEASE) + " " +
                           to_string(k.action == N2T_KEY_ACTION_REPEAT);
                } else if (op == N2T_OP_TEXT_INPUT) {
                    n2t_text_input t{};
                    n2t_decode_text_input(&t, data, len);
                    // Keep the paired commit in the router without copying clipboard data.
                    line = pass ? "text " : "text " + unpack(t.text);
                    std::replace(line.begin(), line.end(), '\n', ' ');
                    line.resize(std::min<size_t>(line.size(), 4096));
                } else {
                    n2t_focus_event f{};
                    n2t_decode_focus_event(&f, data, len);
                    if (!f.focused)
                        w.app_keys.clear();
                    line = "focus " + to_string(f.focused);
                }
                auto reply = route(w.router, line);
                if (reply == "help 1" || reply == "help 0") {
                    n2t_server_desktop_overlay(host.server, w.commands_ui, reply == "help 1");
                    return true;
                }
                if (reply.rfind("invoke ", 0) == 0) {
                    auto cmd = reply.substr(7);
                    if (w.readonly && has({"desktop.tab.new", "desktop.all", "desktop.picker.all",
                                           "desktop.folders", "desktop.picker.folders"}, cmd))
                        return true;
                    if (cmd == "desktop.picker.all" || cmd == "desktop.all") {
                        w.next_picker = "all";
                        return true;
                    }
                    if (cmd == "desktop.picker.folders" || cmd == "desktop.folders") {
                        w.next_picker = "folders";
                        return true;
                    }
                    if (cmd == "desktop.window.new") {
                        if (!w.readonly && w.new_windows < 64)
                            ++w.new_windows;
                        return true;
                    }
                    if (overview && cmd.rfind("desktop.", 0) == 0 &&
                        cmd != "desktop.tree" && cmd != "desktop.overview") {
                        w.new_tab = cmd == "desktop.tab.new";
                        return true;
                    }
                    // Remember which saved tabs actually entered this window before a detach.
                    if (!w.initial_groups.empty() &&
                        has({"desktop.detach", "desktop.tab.detach", "desktop.tab.popout",
                             "desktop.overview", "desktop.tree"}, cmd))
                        saved_groups(w.checkpoint, &w.restored);
                    if (cmd == "desktop.tab.popout") {
                        if (w.popping_out || w.new_windows || w.events < 0)
                            return true;
                        w.popping_out = true;
                    }
                    if (cmd == "desktop.overview")
                        w.next_picker = "overview";
                    else if (cmd == "desktop.tree")
                        w.next_picker = "tree";
                    else if (cmd == "desktop.picker.running" || cmd == "desktop.running")
                        w.next_picker = "running";
                    else if (cmd.rfind("desktop.", 0) == 0 || (!overview && cmd.rfind("modal.", 0) == 0)) {
                        send_data(w.io, cmd + "\n");
                        // Tabs handles confirmation privately, so the router never sees dismissal.
                        if (cmd == "desktop.stop")
                            w.command_context.clear();
                    } else {
                        // Only the picker owns the confirmation and sees its dismissal.
                        if (overview && cmd == "overview.stop")
                            route(w.router, context);
                        if (op == N2T_OP_KEY_EVENT && k.action == N2T_KEY_ACTION_PRESS)
                            w.app_keys.insert(k.hid_usage);
                        // Pickers interpret printable shortcuts and search edits as text.
                        w.pass_text = overview || cmd == "term.paste" || cmd.rfind("files.", 0) == 0;
                        return false;
                    }
                }
                return !pass && reply != "pass";
            } catch (const exception &e) {
                warn(e.what());
                stop_commands(w);
                return false;
            }
        }
        return false;
    }
    static void stop_plugin(n2t_server *s, Window &w, bool normal)
    {
        stop_commands(w);
        if (w.pid && normal && w.picker_mode.empty() &&
            send(w.io, "close\n", 6, N2T_SEND_FLAGS | MSG_DONTWAIT) == 6) {
            // Tabs needs server replies to release its leases before exiting.
            for (double end = now() + 1; !exited(w.pid) && now() < end;)
                if (n2t_server_step(s, 5) < 0)
                    break;
        }
        if (w.manager) {
            auto status = n2t_server_desktop_status(s, w.manager);
            w.bootstrap = status.bootstrap;
            if (status.saved) {
                try {
                    publish(directory("manager") + "/continue-" + digest(w.context),
                            obj({{"spectator", false}, {"live", status.live}, {"prefix", w.prefix}}));
                } catch (const exception &e) {
                    warn(e.what());
                }
            }
        }
        if (!w.picker_mode.empty())
            n2t_server_desktop_clear_previews(s, w.output_view_id);
        w.overview = Window::Overview();
        w.remote.reset();
        w.io = Fd();
        w.status.clear();
        if (w.popping_out) {
            w.finish_popout(false);
            w.events = Fd();
        }
        // A picker can replace tabs after its first layout but before its ready reply.
        w.restoring = false;
        n2t_server_revoke(s, w.manager);
        n2t_server_revoke(s, w.ui);
        n2t_server_revoke(s, w.commands_ui);
        w.manager = w.ui = w.commands_ui = 0;
        reap(w.pid);
    }
    void disconnect(n2t_server *s, Window &w, bool normal)
    {
        if (normal && !w.picker_mode.empty() && w.checkpoint >= 0 && w.pid) {
            stop_plugin(s, w, false);
            w.picker_mode.clear();
            try {
                start_plugin(s, w, true);
            } catch (const exception &e) {
                warn(e.what());
            }
        }
        stop_plugin(s, w, normal);
        w.next_picker.clear();
        w.new_tab = false;
        n2t_server_revoke(s, w.output_view_id);
        w.output_view_id = 0;
    }
    Transport plugin_channel(n2t_server *s, Window &w, uint64_t *ui = nullptr)
    {
        auto g = grant(true, w.readonly, false, "");
        g.desktop_view_id = w.output_view_id;
        g.desktop_ui = ui != nullptr;
        if (ui) {
            *ui = g.view_id;
            g.caps = N2T_CAP_DRAW_LIST;
        } else {
            w.manager = g.view_id;
            g.caps |= N2T_CAP_DESKTOP_LAYOUT;
            g.raw = true;
            g.detach = !w.readonly;
            if (!w.readonly && w.picker_mode.empty())
                g.history_id = number(w.context);
        }
        n2t_transport *a = nullptr, *b = nullptr;
        if (n2t_transport_socketpair(&a, &b))
            throw runtime_error("cannot create desktop channel");
        Transport peer(b, n2t_transport_destroy);
        if (n2t_server_admit(s, a, &g)) {
            n2t_transport_destroy(a);
            throw runtime_error("desktop admission failed");
        }
        return peer;
    }
    static Env launch_env(const J &cfg, const Window &w)
    {
        Env vars;
        if (w.context.empty() && has({"all", "running"}, w.picker_mode)) {
            vars["N2T_PICKER_HOSTS"] = cfg.get("picker.hosts", "").asString();
            vars["N2T_CLI"] = binary;
        }
        vars["N2T_LAUNCH_TIMEOUT"] = cfg.get("timeout", w.timeout).asString();
        vars["N2T_REMOTE_PERSISTENT"] = w.context.empty() ? "" :
            to_string(cfg.get("remote_persistent", w.remote_persistent).asBool());
        for (auto &key : cfg.getMemberNames())
            if (key.rfind("persistent.", 0) == 0)
                vars["N2T_PERSISTENT_" + key.substr(11)] = to_string(cfg[key].asBool());
        return vars;
    }
    void start_plugin(n2t_server *s, Window &w, bool closing = false)
    {
        bool tabs = w.picker_mode.empty();
        Fd exe;
        auto selected = provider(cfg, w.slot(), exe);
        Process p({str(selected["path"])});
        p.executable = exe;
        plugin_env(p);
        p.unset.push_back("N2T_PICKER_HOSTS");
        p.vars["N2T_DESKTOP_ORIGIN"] = w.context.find("://") == string::npos ? uri(w.context) : w.context;
        p.vars.merge(launch_env(cfg, w));
        if (w.picker_mode == "folders") {
            p.unset.push_back("N2T_FOLDER_ROOTS");
            if (cfg.isMember("folder_roots")) {
                auto &roots = p.vars["N2T_FOLDER_ROOTS"];
                for (auto &root : cfg["folder_roots"])
                    roots += str(root) + "\n";
            }
        }
        auto manager = plugin_channel(s, w);
        if (w.bootstrap) {
            uint8_t launch[16];
            if (sodium_hex2bin(launch, sizeof launch, w.launch_id.data(), w.launch_id.size(),
                               nullptr, nullptr, nullptr) ||
                !n2t_server_desktop_bootstrap(s, w.output_view_id, w.manager, w.bootstrap,
                                              w.session_id, launch))
                throw runtime_error("invalid desktop bootstrap lease");
        }
        auto ui = plugin_channel(s, w, &w.ui);
        p.dup_fds = {{n2t_transport_get_fd(manager.get()), 3}, {n2t_transport_get_fd(ui.get()), 4}};
        if (w.checkpoint < 0 && (tabs || w.overview_mode())) {
            try {
                w.initial_groups = load_groups(groups_path(w));
            } catch (const exception &e) {
                warn(e.what());
            }
            if (tabs || !w.initial_groups.empty()) {
                w.checkpoint = Fd(check(n2t_tmpfd("n2t-tabs")));
                if (!w.initial_groups.empty())
                    write_groups(w.checkpoint, w.initial_groups);
            }
        }
        if (tabs) {
            p.vars["N2T_TABS_POSITION"] = cfg.get("tabs.position", "bottom").asString();
            p.vars["N2T_TABS_HEIGHT"] = cfg.get("tabs.height", "0").asString();
            p.vars["N2T_TABS_SHOW_SINGLE"] = to_string(cfg.get("tabs.show_single", true).asBool());
            p.vars["N2T_TABS_INDICATOR_HEIGHT"] = cfg.get("tabs.indicator_height", "2").asString();
            p.vars["N2T_TABS_PADDING"] = cfg.get("tabs.padding", "10").asString();
            if (cfg.isMember("tabs.pin"))
                p.vars["N2T_TABS_PIN"] = cfg["tabs.pin"].asString();
            else
                p.unset.push_back("N2T_TABS_PIN");
            p.vars["N2T_TABS_EXIT_ON_EMPTY"] = "1";
            if (w.restoring)
                p.vars["N2T_TABS_RESTORING"] = "1";
            else
                p.unset.push_back("N2T_TABS_RESTORING");
        } else
            p.args.insert(p.args.end(), {w.picker_mode, w.checkpoint >= 0 ? "fd:3,4,5" : "fd:3,4"});
        if (w.checkpoint >= 0)
            p.dup_fds.emplace_back(w.checkpoint, 5);
        if (!closing && w.needs_commands())
            start_commands(s, w);
        Fd child;
        if (!tabs && w.commands) {
            // Private picker input bypasses the app input callback.
            int pair[2];
            check(n2t_socketpair(SOCK_STREAM, pair, true));
            w.overview.picker = Fd(pair[0]);
            child = Fd(pair[1]);
            w.overview.ui = std::move(ui);
            p.dup_fds[1].first = child;
        }
        w.pid = start_child(p, w.io);
    }
    void reload(n2t_server *s, bool startup = false)
    try {
        if (config_errno && now() < retry_config)
            return;
        struct stat st{};
        bool found = !stat(config.c_str(), &st);
        int error = !found && errno != ENOENT ? errno : 0;
        auto matches = [&](const struct stat &other, bool present) {
            return present == found && other.st_dev == st.st_dev && other.st_ino == st.st_ino &&
                   other.st_size == st.st_size && other.st_mtim.tv_sec == st.st_mtim.tv_sec &&
                   other.st_mtim.tv_nsec == st.st_mtim.tv_nsec;
        };
        if (retry_config && error == config_errno && (error || matches(failed, failed_exists))) {
            if (now() < retry_config)
                return;
        } else {
            retry_config = 0;
            config_delay = 1;
            config_error.clear();
            config_errno = error;
            if (!error && loaded && matches(last, exists))
                return;
        }
        J next, next_grid;
        string diagnostics;
        std::set<Window *> restart;
        try {
            if (error)
                throw std::system_error(error, std::generic_category(), config);
            next = load_defaults(&diagnostics);
            if (!windows.empty())
                next_grid = grid(next);
            auto before = color_env(cfg), after = color_env(next);
            bool refresh = applied_grid != next_grid || before["N2T_THEME"] != after["N2T_THEME"] ||
                           before["N2T_PICKER_COLORS"] != after["N2T_PICKER_COLORS"];
            bool roots = cfg.get("folder_roots", J()) != next.get("folder_roots", J());
            std::set<string> validate;
            for (string slot : {"tabs", "commands", "picker", "overview"}) {
                auto key = "desktop." + slot;
                auto pin = "plugin_overrides." + provider_id(next, slot);
                if (cfg.get(key, "") == next.get(key, "") && cfg.get(pin, "") == next.get(pin, ""))
                    continue;
                validate.insert(slot);
                if (slot == "picker" || slot == "overview")
                    refresh = true;
            }
            for (auto &[key, w] : windows) {
                if (!w.pid)
                    continue;
                if (refresh || w.picker_mode.empty() || (roots && w.picker_mode == "folders") ||
                    launch_env(cfg, w) != launch_env(next, w)) {
                    restart.insert(&w);
                    validate.insert(w.slot());
                    if (w.needs_commands())
                        validate.insert("commands");
                } else if (w.commands)
                    validate.insert("commands");
            }
            for (auto &slot : validate) {
                Fd exe;
                provider(next, slot, exe);
            }
            write_live(next);
        } catch (const exception &e) {
            failed = st;
            failed_exists = found;
            retry_config = now() + config_delay;
            config_delay = std::min(30.0, config_delay * 2);
            diagnostics += e.what();
            if (diagnostics != config_error) {
                warn(diagnostics);
                config_error = std::move(diagnostics);
            }
            if (startup)
                write_live(cfg);
            return;
        }
        std::cerr << diagnostics;
        retry_config = 0;
        config_error.clear();
        applied_grid.swap(next_grid);
        cfg.swap(next);
        last = st;
        exists = found;
        loaded = true;
        expires = 0;
        for (auto &[key, w] : windows) {
            if (!w.pid)
                continue;
            try {
                if (restart.count(&w)) {
                    stop_plugin(s, w, false);
                    w.restoring = w.picker_mode.empty() && !w.bootstrap; // A pending first tab still needs its open command.
                    start_plugin(s, w);
                } else if (w.commands) {
                    stop_commands(w);
                    n2t_server_revoke(s, w.commands_ui);
                    start_commands(s, w);
                }
            } catch (const exception &e) {
                warn(e.what());
            }
        }
    } catch (const exception &e) {
        warn(e.what());
    }

    void overview_input(Window &w)
    try {
        auto &o = w.overview;
        int ui = n2t_transport_get_fd(o.ui.get());
        if (o.to_ui.empty() && readable(o.picker))
            o.to_ui = packet_data(o.picker, 65536);
        if (o.to_picker.empty() && readable(ui)) {
            o.incoming += packet_data(ui, 65536);
            size_t pos = 0;
            while (o.incoming.size() - pos >= N2T_HEADER_SIZE) {
                n2t_header h{};
                auto data = reinterpret_cast<const uint8_t *>(o.incoming.data() + pos);
                if (n2t_decode_header(&h, data, N2T_HEADER_SIZE) < 0 || h.payload_len > N2T_MAX_PAYLOAD_LEN)
                    throw runtime_error("invalid overview frame");
                size_t size = N2T_HEADER_SIZE + h.payload_len;
                if (o.incoming.size() - pos < size)
                    break;
                bool routed = h.opcode == N2T_OP_KEY_EVENT || h.opcode == N2T_OP_TEXT_INPUT ||
                              h.opcode == N2T_OP_FOCUS_EVENT;
                if (!routed || !input(this, w.output_view_id, h.opcode, data + N2T_HEADER_SIZE,
                                      h.payload_len, {}, w.readonly))
                    o.to_picker.append(o.incoming, pos, size);
                pos += size;
            }
            o.incoming.erase(0, pos);
        }
        auto flush = [](int fd, string &data) {
            if (!data.empty()) {
                auto n = send(fd, data.data(), data.size(), N2T_SEND_FLAGS);
                if (n >= 0 || errno != EAGAIN)
                    data.erase(0, check(n));
            }
        };
        flush(ui, o.to_ui);
        flush(o.picker, o.to_picker);
    } catch (const std::system_error &e) {
        // The picker closes its UI before reporting cancel or selection on w.io.
        if (e.code().value() != EPIPE && e.code().value() != ECONNRESET)
            throw;
        w.overview = Window::Overview();
    }
    bool desktop_step(n2t_server *s, Window &w)
    {
        if (!n2t_server_desktop_ready(s, w.output_view_id)) {
            if (w.pid)
                disconnect(s, w, false);
            return true;
        }
        if (w.overview.ui)
            overview_input(w);
        if (!w.next_picker.empty() || (w.new_tab && !w.picker_mode.empty())) {
            stop_plugin(s, w, false);
            w.picker_mode = std::exchange(w.next_picker, {});
        }
        if (!w.pid)
            start_plugin(s, w);
        if (!readable(w.io)) {
            if (w.remote && w.remote->confirmation >= 0 && w.status.empty()) {
                // Keep the viewer cancellable until the picker accepts readiness.
                if (w.remote->confirmed(false, readable(w.remote->confirmation)))
                    send_data(w.io, "A");
                else if (!w.remote->pid) {
                    w.remote.reset();
                    send_data(w.io, "F");
                }
            }
            return true;
        }
        auto data = packet_data(w.io, 1024);
        if (data.empty() || w.status.size() + data.size() > 4096)
            return false;
        w.status += data;
        for (auto end = w.status.find('\n'); end != string::npos; end = w.status.find('\n')) {
            auto line = w.status.substr(0, end);
            w.status.erase(0, end + 1);
            if (!w.picker_mode.empty()) {
                if (line == "remote-cancel") {
                    w.remote.reset();
                    continue;
                }
                if (line == "remote-attached") {
                    if (!w.remote || w.remote->confirmation >= 0)
                        return false;
                    remote_viewers.push_back(std::exchange(w.remote->pid, 0));
                    w.remote.reset();
                    continue;
                }
                if (line.rfind("remote ", 0) == 0) {
                    std::istringstream input(line.substr(7));
                    string host, uuid, extra;
                    int64_t id;
                    auto hosts = "," + cfg.get("picker.hosts", "").asString() + ",";
                    if (w.remote || !w.context.empty() || !has({"all", "running"}, w.picker_mode) ||
                        !(input >> host >> id >> uuid) || input >> extra || id <= 0 || id > UINT32_MAX ||
                        host.find(',') != string::npos || hosts.find("," + host + ",") == string::npos ||
                        uuid.size() != 32 || uuid.find_first_not_of("0123456789abcdef") != string::npos)
                        return false;
                    // This desktop picker runs in SDL even when the configured default differs.
                    Process viewer({binary, "--host", host, "attach", to_string(id), "--viewer", "sdl"});
                    viewer.vars["N2T_PICKER_LAUNCH"] = uuid;
                    if (w.readonly)
                        viewer.args.push_back("--read-only");
                    if (!w.prefix.empty())
                        viewer.args.insert(viewer.args.end(), {"--prefix", w.prefix});
                    viewer.daemon = true;
                    try {
                        w.remote = std::make_unique<PendingViewer>();
                        w.remote->start(viewer);
                    } catch (const exception &e) {
                        warn(e.what());
                        w.remote.reset();
                        send_data(w.io, "F");
                    }
                    continue;
                }
                if (line == "cancel") {
                    if (w.checkpoint < 0)
                        return false;
                    stop_plugin(s, w, false);
                    w.picker_mode.clear();
                    w.restoring = true;
                    start_plugin(s, w);
                    break;
                }
                std::istringstream input(line);
                string op, extra;
                int64_t id;
                if (!(input >> op >> id) || id <= 0 || id > UINT32_MAX)
                    return false;
                w.switching = op == "switch" && w.overview_mode() && !w.readonly;
                if (!w.switching && op != "selected")
                    return false;
                w.session_id = id;
                if (!(input >> w.launch_id)) {
                    if (w.switching)
                        return false;
                    w.launch_id.assign(32, '0');
                }
                if (input >> extra || w.launch_id.size() != 32 ||
                    w.launch_id.find_first_not_of("0123456789abcdefABCDEF") != string::npos)
                    return false;
                stop_plugin(s, w, false);
                w.picker_mode.clear();
                start_plugin(s, w);
                n2t_server_desktop_handoff(s, w.output_view_id, w.session_id, w.manager);
                break;
            }
            if (w.popping_out && w.popout.empty() && line.rfind("popout", 0) == 0) {
                if (line == "popout.denied")
                    w.popping_out = false;
                else if (line.rfind("popout ", 0) || !w.prepare_popout(line.substr(7)))
                    return false;
                continue;
            }
            if (line == "ready" && w.new_tab) {
                w.new_tab = false;
                send_data(w.io, "desktop.tab.new\n");
                continue;
            }
            if (line == "ready" && w.restoring) {
                w.restoring = false;
                continue;
            }
            if (line == "ready") {
                string command = w.switching ? "switch " : w.readonly ? "spectate " : "open ";
                send_data(w.io, command + to_string(w.session_id) + " " + w.launch_id + "\n");
                w.switching = false;
            } else if (line != "ok" && line != "denied")
                return false;
        }
        return true;
    }
    void accept_window(n2t_server *s, Window &w, const string &key)
    {
        auto t = n2t_transport_unix_accept(w.listener);
        if (!t)
            return;
        if (!w.desktop_mode) {
            if (n2t_server_add_viewer(s, t, number(key)))
                n2t_transport_destroy(t);
            return;
        }
        disconnect(s, w, false);
        n2t_grant g{};
        g.role = w.readonly ? N2T_CLIENT_ROLE_SPECTATOR : N2T_CLIENT_ROLE_VIEWER;
        g.raw = true;
        g.writer = !w.readonly;
        g.view_id = ++serial;
        g.caps = N2T_CAP_DESKTOP_OUTPUT | N2T_CAP_DRAW_LIST | N2T_CAP_RASTER_TILE |
                 N2T_CAP_COMPOSE | N2T_CAP_ZSTD | N2T_CAP_LZ4 | N2T_CAP_SHM | N2T_CAP_SHM_REPLAY;
        if (!w.readonly && (!getenv("N2T_GPU_LINK") || env("N2T_GPU_LINK") == "1"))
            g.caps |= N2T_CAP_GPU_LINK;
        if (n2t_server_admit(s, t, &g))
            n2t_transport_destroy(t);
        else
            w.output_view_id = g.view_id;
    }
    string groups_path(const Window &w) const
    {
        return dir + "/groups-" + digest(w.context) + ".bin";
    }
    void save_groups(const Window &w)
    try {
        if (w.readonly || w.checkpoint < 0)
            return;
        auto groups = saved_groups(w.checkpoint);
        if (groups == w.initial_groups && w.restored.empty())
            return;
        auto path = groups_path(w);
        auto current = load_groups(path);
        // Keep groups detached by other windows since this window opened.
        for (auto &old : w.initial_groups) {
            auto it = std::find_if(groups.begin(), groups.end(), [&](const auto &group) {
                return group.ids == old.ids;
            });
            if (it != groups.end()) {
                // A re-detached group can match the original even after another window removed it.
                auto restored = [&](const TabId &id) { return w.restored.count(id); };
                if (std::none_of(old.ids.begin(), old.ids.end(), restored))
                    groups.erase(it);
            } else
                current.erase(std::remove(current.begin(), current.end(), old), current.end());
        }
        for (auto &group : groups) {
            randombytes_buf(group.generation.data(), group.generation.size());
            for (auto &id : group.ids)
                for (auto &other : current)
                    other.ids.erase(std::remove(other.ids.begin(), other.ids.end(), id), other.ids.end());
            current.push_back(group);
        }
        auto tmp = path + ".XXXXXX";
        Fd fd(check(mkstemp(tmp.data()), path));
        try {
            write_groups(fd, current);
            check(rename(tmp.c_str(), path.c_str()), path);
        } catch (...) {
            unlink(tmp.c_str());
            throw;
        }
    } catch (const exception &e) {
        warn(e.what());
    }
    void close_window(n2t_server *s, const string &key, bool normal)
    {
        auto it = windows.find(key);
        if (it == windows.end())
            return;
        disconnect(s, it->second, normal);
        save_groups(it->second);
        auto root = dir + "/" + key;
        if (it->second.event_listener >= 0) {
            auto events = dir + "/" + digest(key).substr(0, 16);
            unlink((events + "/n2t.sock").c_str());
            rmdir(events.c_str());
        }
        windows.erase(it);
        unlink((root + "/n2t.sock").c_str());
        rmdir(root.c_str());
    }
    void command(n2t_server *s, n2t_transport *control, J q)
    {
        int fd = n2t_transport_get_fd(control);
        if (q.isMember("catalog_settings")) {
            // Return only the launch defaults captured in this exact catalog snapshot.
            J settings = obj();
            if (!loaded || q["catalog_settings"] != to_string(generation)) {
                send_data(fd, "false\n");
                return;
            }
            for (const auto &row : rows)
                if (row["settings"].isObject())
                    launch_settings(settings, row["settings"], str(row["id"]));
            auto data = dump(settings);
            send_data(fd, data.size() < limit ? data + "\n" : "false\n");
            return;
        }
        if (q["start"] == true) {
            // Catalog-only discovery has no service lifetime for external launches.
            unlink(picker.c_str());
            auto socket = listen_on(picker, SOCK_STREAM);
            if (n2t_server_listen(s)) {
                unlink(picker.c_str());
                send_data(fd, "false\n");
            } else {
                listener = std::move(socket);
                send_data(fd, "true\n");
            }
            return;
        }
        if (q.isMember("titles")) {
            if (q["snapshot"] == true)
                names.clear();
            for (auto i = q["titles"].begin(); i != q["titles"].end(); ++i) {
                if (i->isNull())
                    names.removeMember(i.name());
                else
                    names[i.name()] = *i;
            }
            send_data(fd, "true\n");
            return;
        }
        if (q.isMember("window")) {
            string key = str(q["window"]);
            auto root = dir + "/" + key;
            auto path = root + "/n2t.sock";
            if (q["close"] == true) {
                if (windows.count(key))
                    windows.at(key).prefix = q["prefix"].asString();
                close_window(s, key, q["normal"] == true);
            } else {
                if (!windows.count(key)) {
                    check(mkdir(root.c_str(), 0700));
                    string events;
                    try {
                        Window w;
                        w.desktop_mode = q["desktop"] == true;
                        if (w.desktop_mode) {
                            w.readonly = q["readonly"] == true;
                            w.prefix = q["prefix"].asString();
                            w.context = q["context"].asString();
                            if (!w.context.empty() && !q["_lifetime"].isNull()) {
                                const auto &defaults = q["_lifetime"];
                                if (!defaults["timeout"].isUInt() || !defaults["remote_persistent"].isBool())
                                    throw runtime_error("invalid SSH session defaults");
                                w.timeout = defaults["timeout"].asUInt();
                                w.remote_persistent = defaults["remote_persistent"].asBool();
                            }
                            w.bootstrap = q["bootstrap"].asUInt();
                            w.session_id = q["session_id"].asUInt();
                            w.launch_id = q["launch_id"].asString();
                            w.picker_mode = q["picker_mode"].asString();
                            if (w.session_id) {
                                if (!w.bootstrap || !w.picker_mode.empty() || w.launch_id.size() != 32 ||
                                    w.launch_id.find_first_not_of("0123456789abcdef") != string::npos)
                                    throw runtime_error("invalid desktop session");
                            } else if (!has({"all", "running", "folders", "overview", "tree"}, w.picker_mode))
                                throw runtime_error("invalid desktop picker");
                            // A second _view bridge carries coordinator events independently of SDL.
                            auto event_root = dir + "/" + digest(key).substr(0, 16);
                            check(mkdir(event_root.c_str(), 0700));
                            events = event_root;
                            w.event_listener = listen_on(events + "/n2t.sock", SOCK_STREAM);
                        }
                        w.listener = listen_on(path, SOCK_STREAM);
                        windows.emplace(key, std::move(w));
                    } catch (...) {
                        if (!events.empty()) {
                            unlink((events + "/n2t.sock").c_str());
                            rmdir(events.c_str());
                        }
                        unlink(path.c_str());
                        rmdir(root.c_str());
                        throw;
                    }
                }
                if (windows.at(key).desktop_mode) {
                    send_data(fd, "true\n");
                    return;
                }
                for (auto &id : q["clients"])
                    if (n2t_server_present(s, id.asUInt(), number(key))) {
                        send_data(fd, "false\n");
                        return;
                    }
            }
            send_data(fd, "true\n");
            return;
        }
        auto g = q["preview"] == true
                     ? preview_grant(false)
                     : grant(false, q["ro"].asBool(), q["timed"].asBool(), q["context"].asString());
        g.spectator_history = q["spectator"].asBool();
        n2t_transport *a = nullptr, *b = nullptr;
        if (n2t_transport_socketpair(&a, &b))
            throw runtime_error("cannot create management channel");
        Transport peer(b, n2t_transport_destroy);
        if (n2t_server_admit(s, a, &g)) {
            n2t_transport_destroy(a);
            send_data(fd, "!");
        } else if (n2t_transport_send_fd(control, n2t_transport_get_fd(b)) != 1)
            throw runtime_error("cannot deliver management channel");
    }
};
} // namespace
int destination(int fd)
{
    auto control = channel(fd);
    Host h;
    n2t_server_config cfg{};
    char arg[] = "n2t-server";
    char *args[] = {arg, nullptr};
    if (n2t_server_config_defaults(&cfg) || n2t_server_config_parse_args(&cfg, 1, args))
        throw runtime_error("invalid server configuration");
    std::unique_ptr<n2t_server, decltype(&n2t_server_destroy)> server(n2t_server_create(&cfg),
                                                                      n2t_server_destroy);
    n2t_server_config_free(&cfg);
    auto s = server.get();
    n2t_supervisor supervisor{&h, Host::catalog, Host::spawn, h.dir.c_str(), Host::input, Host::reuse};
    if (!s)
        throw runtime_error("cannot start destination server");
    h.server = s;
    n2t_server_set_supervisor(s, &supervisor);
    h.reload(s, true);
    double poll_config = now() + 0.5;
    int rc;
    while ((rc = n2t_server_step(s, 10)) >= 0) {
        bool request_ready = readable(fd);
        if (request_ready) {
            if (packet_data(fd, 1, MSG_PEEK).empty())
                break;
            auto request = read_line(fd);
            try {
                h.command(s, control.get(), request);
            } catch (const exception &) {
                // A failed viewer socket must not tear down unrelated applications.
                bool json = request.isMember("window") || request.isMember("start") ||
                            request.isMember("catalog_settings");
                send_data(fd, json ? "false\n" : "!");
            }
        }
        if (request_ready || now() >= poll_config) {
            poll_config = now() + 0.5;
            h.reload(s);
            auto &children = h.remote_viewers;
            children.erase(std::remove_if(children.begin(), children.end(), [](pid_t pid) {
                return waitpid(pid, nullptr, WNOHANG) == pid;
            }), children.end());
        }
        if (h.listener >= 0 && readable(h.listener)) {
            auto t = n2t_transport_unix_accept(h.listener);
            auto g = h.preview_grant(true);
            if (t && n2t_server_admit(s, t, &g))
                n2t_transport_destroy(t);
        }
        for (auto it = h.pending.begin(); it != h.pending.end();) {
            auto &p = it->second;
            Transport t(nullptr, n2t_transport_destroy);
            if (now() < p.expires && readable(p.listener)) {
                t.reset(n2t_transport_unix_accept(p.listener));
#if defined(SO_PEERCRED) && (defined(__linux__) || defined(__OpenBSD__))
#ifdef __OpenBSD__
                struct sockpeercred peer{};
#else
                struct ucred peer{};
#endif
                socklen_t len = sizeof peer;
                if (t && (getsockopt(n2t_transport_get_fd(t.get()), SOL_SOCKET, SO_PEERCRED, &peer, &len) ||
                          len != sizeof peer || peer.pid != p.pid || peer.uid != getuid()))
                    t.reset();
#endif
            }
            if (!readable(p.producer) && now() < p.expires) {
                if (!t) {
                    ++it;
                    continue;
                }
                if (!n2t_server_bind_producer(s, p.session, p.pid, t.get(), p.gpu))
                    t.release();
            }
            unlink(it->first.c_str());
            it = h.pending.erase(it);
        }
        for (auto it = h.windows.begin(); it != h.windows.end();) {
            auto &[key, w] = *it++;
            try {
                w.step_events(h.names);
                if (readable(w.listener))
                    h.accept_window(s, w, key);
                if (!w.desktop_mode || h.desktop_step(s, w))
                    continue;
            } catch (const exception &e) {
                warn(e.what());
            }
            h.close_window(s, key, false);
        }
    }
    if (rc < 0)
        n2t_log_msg(N2T_LOG_ERROR, "destination server: %s", strerror(-rc));
    if (h.listener >= 0)
        unlink(h.picker.c_str());
    for (auto &[path, p] : h.pending)
        unlink(path.c_str());
    while (!h.windows.empty())
        h.close_window(s, h.windows.begin()->first, false);
    return rc < 0 ? 1 : 0;
}
} // namespace cli
