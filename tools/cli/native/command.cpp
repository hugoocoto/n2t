#include "catalog.hpp"
#include "n2t_management.h"
#include <climits>
#include "../../../gui/n2t_gui_defaults.h"
#include <arpa/inet.h>
#include <netinet/in.h>
#include <cerrno>
#include <sstream>
#include <tuple>

namespace cli
{
static Json::Int64 integer(string s)
{
    size_t n;
    auto v = std::stoll(s, &n);
    if (n != s.size())
        throw runtime_error("invalid integer: " + s);
    return v;
}
string config_path()
{
    fs::path home = env("XDG_CONFIG_HOME");
    if (!home.is_absolute())
        home = fs::path(env("HOME")) / ".config";
    return home.is_absolute() ? (home / "n2t/cli.lua").string() : "";
}
static string default_cli_config()
{
    return R"LUA(-- n2t CLI and desktop configuration
-- Location: $XDG_CONFIG_HOME/n2t/cli.lua (default: ~/.config/n2t/cli.lua)
-- local c = require("palette") -- optional, then use e.g. colors = { cursor = c.base05 }

return {
    -- Command leader chord (set leader = false to disable).
    leader = "C-Space", -- prefix is an alias, leader wins
    -- Seconds to wait for a lost viewer to reconnect before stopping temporary sessions.
    timeout = 30,
    -- Persist sessions started over SSH by default.
    remote_persistent = true,
    window = { width = 1280, height = 800 },
    background_fps = 2,
    -- Show installed .desktop applications in the picker.
    discover_desktop_apps = false,

    -- Root directories shown in `n2t picker --folders`.
    folder_roots = {
        "~/Documents",
        "~/code",
        "~/.config",
        "~/Downloads",
        "~/uni",
        "~",
    },

    tabs = {
        position = "bottom",
        height = 32,
        show_single = true,
        indicator_height = 2, -- 0 hides the line
        padding = 10,
        colors = {},
    },
    term = {
        -- font_path = "Iosevka NFM", -- file path or Fontconfig family name (e.g. "monospace")
        font_size = )LUA" + to_string(N2T_GUI_DEFAULT_FONT_SIZE) + R"LUA(, -- matches Foot's Iosevka NFM at 22 pt (96 DPI)
        -- shell = "/usr/bin/fish", -- defaults to $SHELL or /bin/sh
        padding = 0,
        cursor_style = "block", -- block, beam or underline
        cursor_blink = false,
        copy_on_select = true,
        scrollback = 10000,
        -- selection = "d4be98/3c3836",
        hide_mouse = true,
        colors = {},
    },
    picker = { colors = {} },
    gui = { colors = {} },

    -- Shared Base16 colors. Override individual colors in each plugin above.
    theme = {
        base00 = "#141617",
        base01 = "#282828",
        base02 = "#1d2021",
        base03 = "#928374",
        base04 = "#a89984",
        base05 = "#d4be98",
        base06 = "#ddc7a1",
        base07 = "#ffffff",
        base08 = "#ea6962",
        base09 = "#e78a4e",
        base0a = "#d8a657",
        base0b = "#a9b665",
        base0c = "#89b482",
        base0d = "#7daea3",
        base0e = "#d3869b",
        base0f = "#4b5f9b",
    },

    apps = {
        -- helium = { cmd = { "helium" }, reuse = true },
        -- Create a dedicated profile with `firefox -CreateProfile n2t` first.
        -- firefox = { cmd = { "firefox", "--no-remote", "-P", "n2t" } },
    },

    -- Optional overrides:
    -- viewer = "sdl",
    -- desktop = { picker = "default-picker", tabs = "tabs", commands = "commands" },
    -- persistent = { term = true, web = false },
    -- plugin_overrides = { term = "standard" },
    -- mappings = {
    --     ["desktop.tab.next"] = "Tab",
    --     ["desktop.tab.prev"] = "Shift+Tab",
    --     ["desktop.persist"] = "p",
    -- },
}
)LUA";
}

J defaults()
{
    J cfg = obj({{"prefix", "C-Space"}, {"apps", obj()}, {"discover_desktop_apps", false}});
    auto path = config_path();
    if (!fs::exists(path))
        return cfg;
    auto dir = binary.parent_path();
    auto lua = cached_release() ? dir / "runtime/bin/lua" : fs::path("lua");
    std::istringstream input(Process({lua, dir / "n2t_config.lua", path}).capture());
    for (string line; std::getline(input, line);) {
        auto eq = line.find('=');
        if (eq == string::npos)
            throw runtime_error("invalid configuration output");
        auto key = line.substr(0, eq), value = line.substr(eq + 1);
        if (key.rfind("apps.", 0) == 0) {
            auto dot = key.find('.', 5);
            auto &app = cfg["apps"][key.substr(5, dot - 5)];
            auto field = key.substr(dot + 1);
            if (field == "cmd")
                app[field].append(value);
            else if (field.rfind("env.", 0) == 0)
                app["env"][field.substr(4)] = value;
            else if (field == "persistent" || field == "reuse")
                app[field] = value == "true";
            else
                app[field] = value;
        } else if (key == "picker.colors" || key == "gui.colors" || key == "viewer" ||
                   key.rfind("theme.", 0) == 0 || key.rfind("desktop.", 0) == 0 ||
                   key.rfind("plugin_overrides.", 0) == 0 || key == "prefix" || key == "leader" ||
                   key == "background_fps" || key.rfind("window.", 0) == 0 ||
                   (key.rfind("tabs.", 0) == 0 && key != "tabs.show_single") ||
                   (key.rfind("term.", 0) == 0 && key != "term.hide_mouse" && key != "term.cursor_blink" &&
                    key != "term.copy_on_select"))
            cfg[key] = value;
        else if (key.rfind("mappings.", 0) == 0) {
            if (value.empty())
                cfg[key] = false;
            else
                cfg[key].append(value);
        } else if (key == "folder_roots")
            cfg[key] = arr();
        else if (key == "folder_root")
            cfg["folder_roots"].append(value);
        else if (key == "timeout")
            cfg[key] = integer(value);
        else
            cfg[key] = value == "true";
    }
    if (cfg.isMember("leader"))
        cfg["prefix"] = cfg["leader"];
    return cfg;
}
J grid(const J &cfg)
{
    if (cfg.isMember("term.cell_w") || cfg.isMember("term.cell_h"))
        return arr({std::stoi(cfg.get("term.cell_w", "10").asString()),
                    std::stoi(cfg.get("term.cell_h", "20").asString())});

    auto path = cfg["term.font_path"].asString();
    auto size = cfg.get("term.font_size", N2T_GUI_DEFAULT_FONT_SIZE).asString();
    struct stat st{};
    if (!path.empty() && stat(path.c_str(), &st))
        st = {};
    auto key = std::make_tuple(path, size, st.st_dev, st.st_ino, st.st_size,
                               st.st_mtim.tv_sec, st.st_mtim.tv_nsec);
    static decltype(key) previous;
    static J measured;
    if (key == previous && !measured.isNull())
        return measured;
    Process gui({binary.parent_path() / "n2t-gui", "--measure-font", "--font-size", size});
    if (!path.empty())
        gui.args.insert(gui.args.end(), {"--font-path", path});
    try {
        std::istringstream output(gui.capture("", 3));
        int w, h;
        char extra;
        if (output >> w >> h && !(output >> extra) && w > 0 && w <= UINT16_MAX &&
            h > 0 && h <= UINT16_MAX) {
            previous = key;
            measured = arr({w, h});
            return measured;
        }
    } catch (const exception &) {
        // Headless installations can lack n2t-gui.
    }
    return {};
}
Env color_env(const J &cfg)
{
    string result;
    for (auto &key : cfg.getMemberNames())
        if (key.rfind("theme.", 0) == 0) {
            if (!result.empty())
                result += ',';
            result += key.substr(6) + "=" + cfg[key].asString();
        }
    return {{"N2T_THEME", result},
            {"N2T_GUI_COLORS", cfg["gui.colors"].asString()},
            {"N2T_PICKER_COLORS", cfg["picker.colors"].asString()},
            {"N2T_TABS_COLORS", cfg["tabs.colors"].asString()},
            {"N2T_TERM_COLORS", cfg["term.colors"].asString()}};
}
void viewer_env(const J &cfg)
{
    for (auto &[key, value] : color_env(cfg)) {
        if (value.empty())
            unsetenv(key.c_str());
        else
            check(setenv(key.c_str(), value.c_str(), 1));
    }
    auto g = grid(cfg);
    auto put = [](string key, J v) {
        key = "N2T_TERM_" + key;
        if (v.isNull())
            unsetenv(key.c_str());
        else
            check(setenv(key.c_str(), v.isBool() ? (v.asBool() ? "1" : "0") : v.asCString(), 1));
    };
    put("CELL_W", g.isNull() ? J() : J(g[0].asString()));
    put("CELL_H", g.isNull() ? J() : J(g[1].asString()));
    put("FONT_PATH", cfg["term.font_path"]);
    put("FONT_SIZE", cfg["term.font_size"]);
    put("HIDE_MOUSE", cfg["term.hide_mouse"]);
}
static bool valid_host(const string &host)
{
    constexpr std::string_view word =
        "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_";
    if (host.rfind("::", 0) == 0) {
        in6_addr address;
        return host.find('\0') == string::npos && inet_pton(AF_INET6, host.c_str(), &address) == 1;
    }
    if (host.empty() || word.find(host.front()) == word.npos)
        return false;
    for (char c : host)
        if (word.find(c) == word.npos && std::string_view(".@:-").find(c) == word.npos)
            return false;
    return true;
}

string login_destination(string line)
{
    if (line.empty() || line.size() > 512 || line.back() != '\n')
        throw runtime_error("invalid SSH login");
    line.pop_back();
    auto at = line.find('@');
    if (at == string::npos || at != line.rfind('@') || line.find(':') < at || !valid_host(line) ||
        !valid_host(line.substr(at + 1)))
        throw runtime_error("invalid SSH login");
    return line;
}

static bool valid_prefix(string prefix)
{
    for (char &c : prefix)
        if (c >= 'A' && c <= 'Z')
            c += 'a' - 'A';
    if (prefix.rfind("c-", 0) == 0 || prefix.rfind("m-", 0) == 0)
        prefix.erase(0, 2);
    return prefix == "space" || (prefix.size() == 1 && prefix[0] >= 'a' && prefix[0] <= 'z');
}

static const Args automated = {"capture", "wait", "run", "events"};
static const Args targeted = {"attach", "pin", "unpin", "toggle", "stop"};
Options::Options(Args args, J catalog_rows, Call lookup) : rows(std::move(catalog_rows))
{
    for (size_t i = 0; i < args.size() && args[i] != "--";) {
        auto &a = args[i];
        if (a != "--host" && a.rfind("--host=", 0) != 0) {
            ++i;
            continue;
        }
        size_t end = i + 1 + (a == "--host");
        if (end > args.size() || flags.isMember("host"))
            throw runtime_error("invalid --host");
        auto host = a == "--host" ? args[i + 1] : a.substr(7);
        if (!valid_host(host))
            throw runtime_error("invalid SSH destination");
        flags["host"] = host;
        args.erase(args.begin() + i, args.begin() + end);
    }
    auto load = [&](string id) {
        if (!rows.isNull())
            return;
        auto host = flags.get("host", "").asString();
        if (!lookup)
            lookup = [host](string op, J kw) { return request(host, op, kw); };
        rows = catalog(lookup, id);
    };
    bool literal = false;
    for (size_t i = 0; i < args.size(); i++) {
        auto a = args[i];
        if (op == "run" && a == "--") {
            tokens.assign(args.begin() + i + 1, args.end());
            break;
        }
        if (!literal && a == "--") {
            literal = true;
            continue;
        }
        if (op == "gui" && (literal || !has({"--viewer", "--prefix", "--help", "-h"},
                                            a.substr(0, a.find('='))))) {
            tokens.push_back(a);
            continue;
        }
        if (op == "server" && a == "run" && flags.isMember("host"))
            throw runtime_error("server run is local only");
        if (!literal && a.size() > 1 && a[0] == '-') {
            if (a == "-h" || a == "--help") {
                if (op.empty())
                    load("");
                flags["help"] = true;
                return;
            }
            if (a == "-p")
                a = "--persistent";
            if (a == "-c")
                a = "--continue";
            if (a.rfind("--", 0) != 0)
                throw runtime_error("unrecognized argument: " + a);
            size_t eq = a.find('=');
            string key = a.substr(2, eq - 2);
            bool viewer = key == "viewer" && has({"", "gui", "picker", "attach"}, op);
            if ((viewer || has(automated, op)) && flags.isMember(key))
                throw runtime_error("duplicate --" + key);
            bool value = viewer || key == "prefix" || (key == "name" && op == "pin") ||
                         (op == "capture" && key == "lines") ||
                         (op == "wait" && has({"contains", "regex", "timeout"}, key));
            if (op == "picker" && key == "tree")
                key = "overview";
            bool toggle = (key == "continue" && op.empty()) ||
                          (op == "plugins" && key == "viewers") ||
                          (has(automated, op) && key == "json") ||
                          (op == "capture" && key == "scrollback") ||
                          (op == "run" && key == "wait") ||
                          (op == "wait" && key == "exit") ||
                          (op == "capabilities" && key == "json") ||
                          (op == "version" && has({"all", "json"}, key)) ||
                          (op == "config" && key == "force") ||
                          (op == "picker" && has({"overview", "running", "folders"}, key)) ||
                          (op == "list" && key == "json") || (op == "attach" && key == "read-only");
            if (value) {
                if (eq == string::npos &&
                    (++i == args.size() || (args[i].size() > 1 && args[i][0] == '-' &&
                                            !isdigit((unsigned char)args[i][1]))))
                    throw runtime_error("--" + key + " requires a value");
                flags[key] = eq == string::npos ? args[i] : a.substr(eq + 1);
                if (viewer && !plugin_id(str(flags[key])))
                    throw runtime_error("invalid viewer ID");
            } else if (toggle && eq == string::npos)
                flags[key] = true;
            else
                throw runtime_error("unrecognized argument: " + a);
        } else if (op.empty()) {
            op = a;
            if (!has(targeted, op) && !has(automated, op) &&
                !has({"list", "server", "shutdown", "picker", "gui", "connect", "plugins", "config",
                      "version", "capabilities"}, op)) {
                if (!plugin_id(op) || reserved(op))
                    throw runtime_error("unknown command: " + op);
                if (literal)
                    tokens.push_back("--");
                tokens.insert(tokens.end(), args.begin() + i + 1, args.end());
                break;
            }
        } else
            paths.push_back(a);
    }
    if (!op.empty() && !reserved(op)) {
        bool bridge = has({"wl", "x11"}, op);
        load(bridge ? "" : op);
        app = application(rows, op);
        try {
            bool shortcut = app["tier"] == "apps" || app["tier"] == "desktop";
            size_t command = tokens.size();
            auto args = arguments(app["descriptor"], tokens, obj(), &flags,
                                  shortcut || bridge ? &command : nullptr);
            if (shortcut) {
                tokens.erase(tokens.begin(), tokens.begin() + command);
                if (!tokens.empty() && tokens.front() != "--")
                    tokens.insert(tokens.begin(), "--");
            } else if (command < tokens.size()) {
                for (auto &row : rows) {
                    if (row["tier"] != "apps" || row["id"] != tokens[command] ||
                        row["path"] != app["path"])
                        continue;
                    app = row;
                    op = tokens[command];
                    Args extra(tokens.begin() + command + 1, tokens.end());
                    tokens.clear();
                    for (auto &arg : args) {
                        tokens.push_back(str(arg));
                        if (arg == "--")
                            break;
                    }
                    tokens.insert(tokens.end(), extra.begin(), extra.end());
                    break;
                }
            }
        } catch (const exception &e) {
            throw runtime_error(string(e.what()) + "\nusage: n2t " + usage(app["descriptor"]));
        }
        if (flags.isMember("help"))
            return;
    }
    if (flags.isMember("continue")) {
        if (!op.empty())
            throw runtime_error("--continue cannot be combined with a command");
        op = "continue";
    }
    if (op.empty())
        op = "picker";
    if (op == "connect" && (flags.isMember("host") || !paths.empty()))
        throw runtime_error("connect takes no destination or --host");
    if (op == "config" && flags.isMember("host"))
        throw runtime_error("config is local and does not accept --host");
    if (flags.isMember("overview") && flags.isMember("running"))
        throw runtime_error("--overview cannot be combined with --running");
    if (flags.isMember("folders") && (flags.isMember("overview") || flags.isMember("running")))
        throw runtime_error("--folders cannot be combined with --overview or --running");
    if (flags.isMember("temporary") && flags.isMember("persistent"))
        throw runtime_error("--temporary cannot be combined with --persistent");
    if (has(automated, op)) {
        if (flags.isMember("host") || flags.isMember("prefix") || flags.isMember("viewer"))
            throw runtime_error(op + " requires a local management connection");
        if (op == "run" && (!flags.isMember("wait") || tokens.empty() || tokens.front().empty()))
            throw runtime_error("expected run --wait [--json] -- COMMAND [ARGS...]");
        if (op == "events" && !flags.isMember("json"))
            throw runtime_error("expected events --json");
        if (op == "wait") {
            int conditions = flags.isMember("contains") + flags.isMember("regex") + flags.isMember("exit");
            if (conditions != 1 || (flags.isMember("contains") && flags["contains"] == "") ||
                (flags.isMember("regex") && flags["regex"] == ""))
                throw runtime_error("wait requires one of --contains TEXT, --regex RE or --exit");
        }
        for (string key : {"lines", "timeout"}) {
            if (!flags.isMember(key))
                continue;
            auto n = integer(str(flags[key]));
            if (key == "lines" ? n < 1 || n > N2T_CAPTURE_LINES : n < 0 || n > INT_MAX)
                throw runtime_error("invalid --" + key);
            flags[key] = int(n);
        }
    }
    if (op == "server") {
        if (paths.size() != 1 || !has({"start", "stop", "status"}, paths[0]))
            throw runtime_error("expected server start, stop or status, or local n2t server run");
    } else if (op == "capabilities") {
        if (flags.isMember("host") || flags.isMember("prefix") ||
            (!paths.empty() && (paths.size() != 2 || paths[0] != "check" || !valid_host(paths[1]))))
            throw runtime_error("expected capabilities [check HOST] [--json]");
    } else if (op == "config") {
        if (paths.size() != 1 || !has({"init", "default", "path"}, paths[0]))
            throw runtime_error("expected config init [--force], default or path");
        if (flags.isMember("force") && paths[0] != "init")
            throw runtime_error("--force is only valid with config init");
    } else if (has(targeted, op) || op == "wait" || op == "capture") {
        if (paths.size() != 1)
            throw runtime_error(op + " requires ID_OR_NAME");
    } else if (!paths.empty())
        throw runtime_error("unexpected argument: " + paths.back());
}
J Options::plugin_args(const J &cfg) const
{
    if (app["tier"] == "apps" || app["tier"] == "desktop") {
        J args = arr();
        if (tokens == Args{"--"})
            return args;
        for (auto &token : tokens)
            args.append(token);
        return args;
    }
    J ignored = obj();
    return arguments(app["descriptor"], tokens, cfg, &ignored);
}
static void help(const J &app, string op, const J &rows)
{
    if (op == "connect") {
        std::cout << "usage: n2t [--prefix PREFIX] connect\n"
                     "Sign in with SSH and open the remote picker.\n";
        return;
    }
    std::cout << "usage: n2t ";
    if (op != "config" && op != "capabilities" && !has(automated, op))
        std::cout << "[--host HOST] ";
    if (!app.isNull() || has({"", "gui", "picker", "attach"}, op))
        std::cout << "[--prefix PREFIX] [--viewer ID] ";
    if (app.isNull()) {
        if (op == "plugins")
            std::cout << "plugins [--viewers]\n"
                         "Use --viewers to show only local viewer plugins.\n"
                         "Release launcher: n2t plugins --installable or n2t plugins --installed\n"
                         "Run n2t install NAME to install, reinstall or update locally.\n";
        else if (op == "attach")
            std::cout << "attach ID_OR_NAME [--read-only]\n";
        else if (op == "pin")
            std::cout << "pin ID_OR_NAME [--name NAME]\n";
        else if (has(targeted, op))
            std::cout << op << " ID_OR_NAME\n";
        else if (op == "server")
            std::cout << "server {start,stop,status}\n       n2t server run [OPTIONS]\n";
        else if (op == "gui")
            std::cout << "gui [VIEWER_ARGS...]\n"
                         "Select a local viewer with --viewer or return { viewer = \"ID\" } "
                         "in ~/.config/n2t/cli.lua. See n2t plugins.\n";
        else if (op == "capabilities")
            std::cout << "capabilities [check HOST] [--json]\n";
        else if (op == "version")
            std::cout << "version [--all] [--json]\n";
        else if (op == "capture")
            std::cout << "capture ID_OR_NAME [--lines N] [--scrollback] [--json]\n"
                         "Up to 10000 lines and 65536 bytes. Alternate screens have no history.\n";
        else if (op == "wait")
            std::cout << "wait ID_OR_NAME (--contains TEXT | --regex RE | --exit) [--timeout MS] [--json]\n";
        else if (op == "run")
            std::cout << "run --wait [--json] -- COMMAND [ARGS...]\n";
        else if (op == "events")
            std::cout << "events --json\n";
        else if (op == "list")
            std::cout << "list [--json]\n";
        else if (op == "picker")
            std::cout << "picker [--overview | --running | --folders]\n";
        else if (op == "shutdown")
            std::cout << "shutdown\n";
        else if (op == "config")
            std::cout << "config {init [--force],default,path}\n"
                         "Show the config path, print default cli.lua, or write it.\n";
        else
            std::cout << R"HELP([-c | --continue] [COMMAND]

Open the picker, launch an app or manage sessions by name or ID.

  gui [--viewer ID] [ARGS...]     Open the local viewer
  picker [--viewer ID] [--overview | --running | --folders]  Open picker (default)
  connect                         Sign in with SSH and open the remote picker
  --connect HOST|URI term [--session NAME]  Display a local shell on the server
  --connect HOST|URI wl -- COMMAND          Display a local Wayland app there
  capabilities [check HOST] [--json]  Inspect wire and runtime support locally or over SSH
  config {init,default,path}      Generate or locate ~/.config/n2t/cli.lua
  plugins [--viewers]             Show plugin selection and diagnostics
  plugins --installable           List optional installs (release launcher)
  plugins --installed             List installed extras (release launcher)
  install NAME                    Install, reinstall or update locally (release launcher)
  list [--json]                   List sessions
  capture ID_OR_NAME [--lines N] [--scrollback] [--json]  Read terminal text
  wait ID_OR_NAME (--contains TEXT | --regex RE | --exit) [--timeout MS] [--json]
  run --wait [--json] -- COMMAND [ARGS...]  Return the terminal child's status
  events --json                   Stream session changes as NDJSON
  server {start,stop,status}      Start, stop or inspect server
  server run [OPTIONS]            Run the local server in the foreground
  bridge [--socket PATH]          Relay standard input and output to the server
  shutdown                        Stop apps and server
  attach ID_OR_NAME [--viewer ID] [--read-only]  Open viewer
  pin ID_OR_NAME [--name NAME]    Make persistent and optionally rename
  unpin ID_OR_NAME                Make temporary
  toggle ID_OR_NAME               Toggle persistence
  stop ID_OR_NAME                 Stop session
  version [--all] [--json]        Show component versions, including plugins with --all
  --version                       Print the release version and Git revision when available
  --report                        Print a local bug report and optionally open GitHub
  -c, --continue                  Reopen the last closed or detached app viewer

Use --viewer ID before an app name or --continue to select the local viewer.
Launch with PROGRAM [ARGS] [--name NAME] [-p | --temporary] [--detach].
Named and remote sessions persist by default. Local defaults vary by app. Closing the last
viewer stops a temporary session. A lost viewer has 30 seconds to reconnect by default.

)HELP";
    }
    if (!app.isNull()) {
        auto &d = app["descriptor"];
        std::cout << usage(d)
                  << " [--name NAME] [-p | --persistent | --temporary] [--detach]"
                     " [--timeout SECONDS] [--read-only]\n"
                  << str(d["description"]) << "\n";
        for (auto &a : d["arguments"]) {
            std::cout << "  " << a.get("prompt", a["name"]).asString() << " (" << str(a["type"]);
            if (a["required"] == true)
                std::cout << ", required";
            if (a.isMember("default"))
                std::cout << ", default " << dump(a["default"]);
            std::cout << ")\n";
        }
    } else if (op.empty()) {
        for (auto &r : rows) {
            auto &d = r["descriptor"];
            if (d["roles"][0] == "app")
                std::cout << "  " << usage(d) << "  " << str(d["description"]) << "\n";
        }
        std::cout << "\nOptional trusted Lua file ~/.config/n2t/cli.lua (or "
                     "$XDG_CONFIG_HOME/n2t/cli.lua)\n";
    }
}
string Options::prefix(string inherited, const J &cfg) const
{
    auto key = flags.get("prefix", inherited.empty() ? cfg["prefix"] : J(inherited)).asString();
    if ((flags.isMember("prefix") || !inherited.empty()) && !valid_prefix(key))
        throw runtime_error("invalid prefix (try C-Space, C-b or M-a)");
    return key;
}
int Options::execute(Call call, string host, string inherited, const J &cfg, Viewer view) const
{
    if (flags.isMember("help")) {
        help(app, op, rows);
        return 0;
    }
    if (has({"pin", "unpin", "toggle", "stop"}, op)) {
        auto kw = obj({{"target", paths.front()}});
        if (flags.isMember("name"))
            kw["name"] = flags["name"];
        call(op, kw);
        return 0;
    }
    auto prefix = this->prefix(inherited, cfg);
    bool ro = flags.isMember("read-only");
    J result;
    if (op == "continue") {
        result = call(op, obj({{"context", host}}));
        if (!flags.isMember("prefix"))
            prefix = str(result["prefix"]);
        ro = result["read_only"].asBool();
        result.removeMember("prefix");
        result.removeMember("read_only");
    } else if (op == "attach")
        result = call(op, obj({{"target", paths.front()},{"read_only",ro}}));
    else {
        if (app.isNull())
            throw runtime_error("invalid launch command");
        // Destination settings can affect the launch, never the local viewer.
        auto launch = cfg;
        // Boolean options are enabled by presence. Only app_env supplies this default.
        launch.removeMember("term.copy_on_select");
        if (!host.empty())
            launch_settings(launch, app["settings"], op);
        auto timeout = flags.isMember("timeout") ? integer(str(flags["timeout"]))
                                                 : launch.get("timeout", 30).asInt64();
        if (timeout < 0 || timeout > UINT32_MAX)
            throw runtime_error("--timeout must be between 0 and 4294967295");
        bool detach = flags.isMember("detach");
        if (detach && (ro || flags.isMember("temporary")))
            throw runtime_error("--detach cannot be combined with --temporary or --read-only");
        bool persistent =
            !flags.isMember("temporary") &&
            (flags.isMember("persistent") || detach || !flags["name"].asString().empty() ||
             launch
                 .get(host.empty() ? "persistent." + op : "remote_persistent",
                      host.empty() ? app["descriptor"]["default_persistent"] : J(true))
                 .asBool());
        auto kw = obj({{"program", op},
                       {"revision", app["revision"]},
                       {"name", flags["name"]},
                       {"args", plugin_args(launch)},
                       {"persistent", persistent},
                       {"timeout", timeout},
                       {"detached", detach}});
        if (ro)
            kw["read_only"] = true;
        auto g = grid(launch);
        if (!g.isNull())
            kw["grid"] = g;
        result = call("launch", kw);
        if (detach) {
            auto row = result["session"];
            std::cout << row["id"].asString() << " " << str(row["name"]) << "\n";
            return 0;
        }
    }
    viewer_env(cfg);
    return view(call, result, host, prefix, ro);
}
static void connect_app(Args args)
{
    if (args.front() != "--connect")
        args.insert(args.begin() + 1, args.front().substr(10));
    if (args.size() < 3 || !has({"term", "wl"}, args[2]))
        throw runtime_error("usage: n2t --connect HOST|URI {term [OPTIONS],wl -- COMMAND}");
    auto &uri = args[1];
    auto separator = uri.find("://");
    if (separator == string::npos || uri.rfind("ssh://", 0) == 0) {
        auto host = separator == string::npos ? uri : uri.substr(6, uri.find('/', 6) - 6);
        if (host.find('@') != string::npos)
            login_destination(host + "\n");
        else if (!valid_host(host))
            throw runtime_error("invalid SSH destination");
        if (separator == string::npos)
            uri = "ssh://" + host;
    } else if (uri.rfind("unix://", 0) != 0 &&
               (!has({"tcp", "ws"}, uri.substr(0, separator)) || uri.size() == separator + 3))
        throw runtime_error("invalid --connect URI");
    auto path = binary.parent_path() / "n2t-term";
    if (args[2] == "wl") {
        if (args.size() < 5 || args[3] != "--" || args[4].empty())
            throw runtime_error("expected wl -- COMMAND");
        path = binary.parent_path() / "plugins/n2t-wl";
        if (!fs::exists(path))
            path = binary.parent_path() / "n2t-wl";
    } else {
        for (size_t i = 3; i < args.size(); ++i) {
            if (args[i] == "--")
                break;
            if (args[i] == "--session")
                ++i;
            else if (has({"--connect", "--host"}, args[i].substr(0, args[i].find('='))))
                throw runtime_error("conflicting destination: " + args[i]);
        }
    }
    args[2] = uri;
    args[1] = "--connect";
    args[0] = path;
    vector<char *> argv;
    for (auto &arg : args)
        argv.push_back(arg.data());
    argv.push_back(nullptr);
    execv(path.c_str(), argv.data());
    throw std::system_error(errno, std::generic_category(), path);
}
int command(Args argv)
try {
    if (!argv.empty() && (argv[0] == "--connect" || argv[0].rfind("--connect=", 0) == 0))
        connect_app(std::move(argv));
    if (argv == Args{"_rpc"}) {
        J result;
        try {
            std::ostringstream data;
            data << std::cin.rdbuf();
            auto kw = parse(data.str());
            auto op = str(kw["op"]);
            kw.removeMember("op");
            // Legacy helpers forward unknown fields but cannot serve renewals.
            kw.removeMember("_ssh_lease_supported");
            if (kw.get("_ssh_lease_offer", 0) == 1)
                kw["_ssh_lease_supported"] = 1;
            kw.removeMember("_ssh_lease");
            kw.removeMember("_ssh_lease_offer");
            result = request("", op, kw, true);
        } catch (const exception &e) {
            result = obj({{"error", e.what()}});
        }
        if (std::cout << dump(result) << '\n' << std::flush)
            return 0;
        auto token = result.get("token", "").asString();
        if (!token.empty()) {
            try {
                request("", "release", obj({{"token", token}, {"reason", "lost"}}), true);
            } catch (const exception &e) {
                warn(string("RPC lost viewer cleanup failed: ") + e.what());
            }
        }
        throw runtime_error("failed to write RPC reply");
    }
    Options opts(argv);
    if (opts.flags.isMember("help")) {
        help(opts.app, opts.op, opts.rows);
        return 0;
    }
    if (has(automated, opts.op))
        return automation(opts);
    if (opts.op == "capabilities")
        return show_capabilities(opts.paths.empty() ? "" : opts.paths[1], opts.flags.isMember("json"));
    if (opts.op == "config") {
        auto action = opts.paths[0];
        if (action == "default") {
            std::cout << default_cli_config();
            return 0;
        }
        auto path = config_path();
        if (path.empty())
            throw runtime_error("HOME or XDG_CONFIG_HOME is not set");
        if (action == "path") {
            std::cout << path << "\n";
            return 0;
        }
        auto parent = fs::path(path).parent_path();
        fs::create_directories(parent);
        auto data = default_cli_config();
        bool force = opts.flags.isMember("force");
        auto tmp = (parent / ".cli.lua.XXXXXX").string();
        int fd = force ? mkstemp(tmp.data())
                       : open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0644);
        if (fd < 0 && !force && errno == EEXIST)
            throw runtime_error("config already exists: " + path + " (use --force to overwrite)");
        if (fd < 0)
            throw std::system_error(errno, std::generic_category(), path);
        int error = 0;
        for (size_t offset = 0; offset < data.size();) {
            auto n = write(fd, data.data() + offset, data.size() - offset);
            if (n < 0 && errno == EINTR)
                continue;
            if (n <= 0) {
                error = n < 0 ? errno : EIO;
                break;
            }
            offset += n;
        }
        if (close(fd) < 0 && !error)
            error = errno;
        if (!error && force && rename(tmp.c_str(), path.c_str()) < 0)
            error = errno;
        if (error) {
            if (force)
                unlink(tmp.c_str());
            throw std::system_error(error, std::generic_category(), "cannot write " + path);
        }
        std::cout << path << "\n";
        return 0;
    }
    if (opts.op == "connect") {
        viewer_env(defaults());
        return connect_picker(opts.flags.get("prefix", env("N2T_PICKER_PREFIX")).asString());
    }
    auto host = opts.flags.get("host", "").asString(), prefix = env("N2T_PICKER_PREFIX");
    unsetenv("N2T_PICKER_PREFIX");
    Call call = [host](string op, J kw) { return request(host, op, kw); };
    auto op = opts.op;
    if (op == "version") {
        auto data = call(op, obj({{"all", opts.flags.isMember("all")}}));
        if (opts.flags.isMember("json"))
            std::cout << dump(data) << "\n";
        else {
            auto print = [](string name, const J &value) {
                auto version = value.isNull() ? "unavailable" : str(value);
                if (!printable(name) || !printable(version))
                    throw runtime_error("invalid version response");
                std::cout << name << " " << version << "\n";
            };
            print("n2t", data["cli"]);
            for (auto key : {"protocol", "server", "gui", "video", "ghostty_vt"})
                if (data.isMember(key))
                    print(key, data[key]);
            for (auto &id : data["plugins"].getMemberNames())
                print("plugin " + id, data["plugins"][id]);
        }
        return 0;
    }
    if (op == "plugins") {
        bool viewers_only = opts.flags.isMember("viewers");
        J rows;
        if (!viewers_only)
            rows = catalog(call);
        std::cout << "HOST\tID\tROLE\tVERSION\tTIER\tPATH\tSOURCE\tSTATUS\n";
        if (!viewers_only)
            show_plugins(rows, host, false);
        if (viewers_only || !host.empty())
            rows = catalog([](string op, J kw) { return request("", op, kw); });
        show_plugins(rows, "", true);
        return 0;
    }
    if (op == "list") {
        auto data = call(op, obj());
        if (opts.flags.isMember("json"))
            std::cout << dump(data) << "\n";
        else {
            std::cout << "ID\tNAME\tPROGRAM\tLIFETIME\tVIEWERS\n";
            for (auto &r : data["sessions"]) {
                string lifetime = r["persistent"].asBool() ? "persistent" : "temporary";
                if (r.isMember("expires_in"))
                    lifetime += " (" + r["expires_in"].asString() + "s left)";
                std::cout << r["id"].asString() << "\t" << str(r["name"]) << "\t"
                          << str(r["program"]) << "\t" << lifetime << "\t"
                          << r["viewers"].asString() << "\n";
            }
        }
        return 0;
    }
    if (op == "server" || op == "shutdown") {
        auto action =
            op == "shutdown" || opts.paths.front() == "stop" ? "shutdown" : opts.paths.front();
        std::cout << (call(action, obj())["running"].asBool() ? "running" : "stopped") << "\n";
        return 0;
    }
    if (has({"pin", "unpin", "toggle", "stop"}, op))
        return opts.execute(call, host, prefix, obj(), {});
    auto cfg = defaults();
    J viewer;
    if (!opts.flags.isMember("detach"))
        viewer = local_viewer(opts.flags.get("viewer", cfg["viewer"]).asString());
    // Only explicit overrides should mask the desktop router's live Lua bindings.
    bool desktop = desktop_viewer(viewer);
    bool live_prefix = desktop && prefix.empty() && !opts.flags.isMember("prefix");
    if (desktop && !host.empty()) {
        // Later desktop launches inherit the same SSH fallbacks, never one-shot CLI flags.
        auto lifetime = obj({{"timeout", cfg.get("timeout", 30)},
                             {"remote_persistent", cfg.get("remote_persistent", true)}});
        call = [call, lifetime](string op, J kw) {
            if (kw.get("desktop", false) == true)
                kw["_lifetime"] = lifetime;
            return call(op, kw);
        };
    }
    if (op == "picker" || op == "gui") {
        viewer_env(cfg);
        string mode = opts.flags.isMember("overview") ? (desktop ? "overview" : "tree")
                      : opts.flags.isMember("running") ? "running"
                      : opts.flags.isMember("folders") ? "folders"
                                                       : "all";
        auto keys = live_prefix ? "" : opts.prefix(prefix, cfg);
        return view_picker(call, host, mode, keys, cfg, viewer, opts.tokens);
    }
    auto acquire = call;
    if (!viewer.isNull() && (desktop || env("N2T_TAB_SOCKET").empty()))
        acquire = [call, desktop, live_prefix, &opts, &prefix, &cfg](string op, J kw) {
            if (has({"launch", "attach", "continue"}, op)) {
                kw["_window"] = true;
                if (desktop) {
                    kw["desktop"] = true;
                    if (!live_prefix && (op != "continue" || opts.flags.isMember("prefix")))
                        kw["_prefix"] = opts.prefix(prefix, cfg);
                }
            }
            return call(op, kw);
        };
    return opts.execute(acquire, host, prefix, cfg,
                        [&](Call, J result, string host, string prefix, bool readonly) {
                            if (live_prefix && op != "continue")
                                prefix.clear();
                            return view(std::move(call), std::move(result), std::move(host),
                                        std::move(prefix), readonly, cfg, viewer);
                        });
}
catch (const exception &e) {
    auto end = std::find(argv.begin(), argv.end(), "--");
    if (std::find(argv.begin(), end, "--json") == end)
        throw;
    std::cerr << dump(obj({{"error", e.what()}})) << "\n";
    return 1;
}
} // namespace cli
