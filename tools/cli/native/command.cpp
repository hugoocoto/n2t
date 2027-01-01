#include "catalog.hpp"
#include "n2t_desktop_icon.h"
#include "n2t_management.h"
#include <climits>
#include "../../../gui/n2t_gui_defaults.h"
#include <arpa/inet.h>
#include <netinet/in.h>
#include <cerrno>
#include <sstream>
#include <sys/file.h>
#include <tuple>
#include <utility>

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
static J starter_profile()
{
    J cfg = obj({{"leader", "C-Space"}, {"prefix", "C-Space"},
                 {"timeout", 30}, {"remote_persistent", true},
                 {"discover_desktop_apps", false}, {"background_fps", "2"},
                 {"folder_roots", arr({"~/Documents", "~/code", "~/.config", "~/Downloads", "~"})},
                 {"tabs.position", "top"}, {"tabs.show_single", true},
                 {"tabs.indicator_height", "2"}, {"tabs.padding", "10"},
                 {"term.font_size", to_string(N2T_GUI_DEFAULT_FONT_SIZE)}, {"term.padding", "0"},
                 {"term.scrollback", "10000"},
                 {"term.cursor_style", "block"}, {"term.cursor_blink", false},
                 {"term.copy_on_select", true}, {"term.hide_mouse", true},
                 {"tabs.colors", ""}, {"term.colors", ""}, {"picker.colors", ""}, {"gui.colors", ""},
                 {"picker.hosts", ""}});
    size_t i = 0;
    for (string rgb : {"141617", "282828", "1d2021", "928374", "a89984", "d4be98", "ddc7a1", "ffffff",
                       "ea6962", "e78a4e", "d8a657", "a9b665", "89b482", "7daea3", "d3869b", "4b5f9b"})
        cfg[string("theme.base0") + "0123456789abcdef"[i++]] = rgb + "ff";

    auto &apps = cfg["apps"];
    auto add = [&](string id, string name, J cmd, int fps, string backend = "wl") {
        apps[id] = obj({{"name", name}, {"cmd", cmd}, {"background_fps", to_string(fps)},
                        {"backend", backend}, {"reuse", false}});
    };
    add("vlc", "VLC", arr({"vlc"}), 2, "x11");
    add("helium", "Helium", arr({"helium"}), 2);
    add("zathura", "Zathura", arr({"zathura"}), 0);
    add("sioyek", "Sioyek", arr({"sioyek"}), 0);
    add("mpv", "mpv", arr({"mpv", "--player-operation-mode=pseudo-gui"}), 2);
    add("obsidian", "Obsidian", arr({"obsidian"}), 0);
    add("firefox", "Firefox", arr({"firefox", "--no-remote", "-P", "n2t"}), 2);
    add("gimp", "GIMP", arr({"gimp"}), 0);
    add("libreoffice", "LibreOffice", arr({"libreoffice"}), 0);
    add("kdenlive", "Kdenlive", arr({"kdenlive"}), 1);
    add("pavucontrol", "Volume Control", arr({"pavucontrol"}), 2);
    for (auto id : {"helium", "obsidian", "firefox"})
        apps[id]["persistent"] = true;
    return cfg;
}

static string default_cli_config()
{
    const auto cfg = starter_profile();
    std::ostringstream out;
    out << R"LUA(-- n2t CLI and desktop configuration
-- Location: $XDG_CONFIG_HOME/n2t/cli.lua (default: ~/.config/n2t/cli.lua)
-- local c = require("palette") -- optional, then use e.g. colors = { cursor = c.base05 }

return {
    -- Command leader chord (set leader = false to disable).
    leader = "C-Space",
    -- prefix = "C-Space", -- compatibility alias, leader wins
    -- Seconds to wait for a lost viewer to reconnect before stopping temporary sessions.
    timeout = )LUA" << dump(cfg["timeout"]) << R"LUA(,
    -- Persist sessions started over SSH by default.
    remote_persistent = )LUA" << dump(cfg["remote_persistent"]) << R"LUA(,
    -- persistent = { term = true, web = false }, -- override local program defaults
    -- viewer = "sdl", -- select a viewer when several are installed
    -- plugin_overrides = { term = "standard" }, -- "standard" or "user"
    -- desktop = {
    --     picker = "default-picker", overview = "default-picker",
    --     tabs = "tabs", commands = "commands",
    -- },
    -- window = { width = 1280, height = 800 },
    background_fps = 2, -- 1 to 60, 0 to pause, false for no throttling
    -- Show installed .desktop applications in the picker.
    discover_desktop_apps = false,

    -- Root directories shown in `n2t picker --folders`.
    folder_roots = {
)LUA";
    for (auto &root : cfg["folder_roots"])
        out << "        " << dump(root) << ",\n";
    out << R"LUA(    },

    -- Colors accept #RRGGBB or #RRGGBBAA. Omitted colors inherit the theme.
    tabs = {
        position = "top", -- "top" or "bottom"
        -- height = 32, -- omit to fit the font
        show_single = true,
        indicator_height = 2, -- 0 hides the line
        padding = 10,
        -- pin = "◆", -- "" hides the marker
        colors = {
            -- bg = "#161615", active_bg = "#262522", inactive_bg = "#161615",
            -- fg = "#f5eedb", inactive_fg = "#928374", indicator = "#df91ac",
            -- border = "#2c2a26", pin = "#a9b665", readonly_badge = "#a33b32",
        },
    },
    term = {
        -- font_path = "Iosevka NFM", -- file path or Fontconfig family name
        font_size = )LUA" << N2T_GUI_DEFAULT_FONT_SIZE << R"LUA(,
        -- cell_w = 15, -- omit both dimensions to measure the font
        -- cell_h = 37,
        -- shell = "/usr/bin/fish", -- defaults to $SHELL or /bin/sh
        padding = )LUA" << str(cfg["term.padding"]) << R"LUA(,
        cursor_style = )LUA" << dump(cfg["term.cursor_style"]) << R"LUA(, -- block, beam (alias bar) or underline
        cursor_blink = )LUA" << dump(cfg["term.cursor_blink"]) << R"LUA(,
        copy_on_select = )LUA" << dump(cfg["term.copy_on_select"]) << R"LUA(,
        scrollback = )LUA" << str(cfg["term.scrollback"]) << R"LUA(,
        -- selection = "d4be98/3c3836", -- foreground/background, omit for translucent selection
        hide_mouse = true,
        colors = {
            -- bg = "#141617", fg = "#d4be98", cursor = "#ddc7a1",
            -- selection_bg = "#1d2021", selection_fg = "#d4be98",
            -- palette = {
            --     "#928374", "#ea6962", "#a9b665", "#d8a657", "#7daea3", "#d3869b", "#89b482", "#ddc7a1",
            --     "#928374", "#ea6962", "#a9b665", "#d8a657", "#7daea3", "#d3869b", "#89b482", "#ddc7a1",
            -- },
        },
    },
    picker = {
        hosts = {}, -- opt into SSH session search with { "dev", "me@prod" }
        colors = {
            -- bg = "#141617", fg = "#d4be98", muted = "#a89984",
            -- selected_bg = "#1d2021", selected_fg = "#df91ac", accent = "#df91ac",
            -- cursor = "#ddc7a1", pin = "#a9b665", status_bg = "#282828",
        },
    },
    gui = {
        colors = {
            -- bg = "#141617", fg = "#d4be98", accent = "#df91ac",
            -- status_bg = "#282828", status_fg = "#d4be98", readonly_badge = "#a33b32",
        },
    },

    -- Shared Gogh Base16 palette. Semantic colors override the palette.
    theme = {
)LUA";
    for (auto &key : cfg.getMemberNames())
        if (key.rfind("theme.", 0) == 0)
            out << "        " << key.substr(6) << " = \"#" << str(cfg[key]).substr(0, 6) << "\",\n";
    out << R"LUA(        -- bg = "#141617", fg = "#d4be98", cursor = "#ddc7a1",
        -- border = "#2c2a26", accent = "#df91ac", selection = "#1d2021",
        -- status_bg = "#282828", status_fg = "#d4be98",
        -- tab_bg = "#161615", tab_active = "#262522", tab_inactive = "#161615",
        -- tab_fg = "#f5eedb", tab_pin = "#a9b665",
    },

    apps = {
        -- For Firefox, first create a dedicated profile with `firefox -CreateProfile n2t`.
)LUA";
    for (auto &id : cfg["apps"].getMemberNames()) {
        auto &app = cfg["apps"][id];
        auto &cmd = app["cmd"];
        out << "        " << id << " = { name = " << dump(app["name"]) << ", cmd = { ";
        for (Json::ArrayIndex i = 0; i < cmd.size(); ++i)
            out << (i ? ", " : "") << dump(cmd[i]);
        out << " }, background_fps = " << str(app["background_fps"]);
        if (app["backend"] != "wl")
            out << ", backend = " << dump(app["backend"]);
        if (app.isMember("persistent"))
            out << ", persistent = true";
        out << " },\n";
    }
    out << R"LUA(
        -- Full recipe. The short form is editor = { "gedit" }.
        -- editor = {
        --     name = "Editor", backend = "wl", cmd = { "gedit" },
        --     env = { GDK_BACKEND = "wayland" },
        --     persistent = false, reuse = false,
        --     width = 1280, height = 720, background_fps = 2,
        -- },
        -- Replace /path/to/Balatro with the directory containing main.lua.
        -- balatro = {
        --     name = "Balatro", backend = "wl", background_fps = 1,
        --     cmd = { "love", "/path/to/Balatro" },
        -- },
        -- balatro_nvidia = {
        --     name = "Balatro (NVIDIA)", backend = "wl", background_fps = 1,
        --     cmd = { "prime-run", "love", "/path/to/Balatro" },
        -- },
        -- balatro_intel = {
        --     name = "Balatro (Intel)", backend = "wl", background_fps = 1,
        --     cmd = { "love", "/path/to/Balatro" },
        --     env = { __EGL_VENDOR_LIBRARY_FILENAMES = "/usr/share/glvnd/egl_vendor.d/50_mesa.json" },
        -- },
        -- kdenlive_appimage = {
        --     name = "Kdenlive (AppImage)", backend = "wl", background_fps = 1,
        --     cmd = { "/path/to/kdenlive.AppImage" },
        -- },
    },

    mappings = {
        -- ["desktop.tab.new"] = "t",
        -- ["desktop.help"] = { "?", "Ctrl+=" },
        -- ["desktop.tab.detach"] = false, -- disable a binding
    },
}
)LUA";
    return out.str();
}

J load_defaults(string *diagnostics, bool strict)
{
    auto path = config_path();
    if (!fs::exists(path))
        return starter_profile();
    J cfg = obj({{"prefix", "C-Space"}, {"apps", obj()}, {"discover_desktop_apps", false}});
    auto dir = binary.parent_path();
    auto lua = cached_release() ? dir / "runtime/bin/lua" : fs::path("lua");
    Process loader({lua, dir / "n2t_config.lua", path});
    if (strict)
        loader.args.push_back("strict");
    std::istringstream input(loader.capture("", diagnostics ? 3 : 0, diagnostics));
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
        } else if (key == "picker.colors" || key == "picker.hosts" || key == "gui.colors" || key == "viewer" ||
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
    bool literal = false, plugin = false;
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
            op = a == "ls" && flags.isMember("host") ? "list" : a;
            if (!has(targeted, op) && !has(automated, op) &&
                !has({"list", "server", "shutdown", "picker", "gui", "connect", "plugins", "config",
                      "version", "capabilities"}, op)) {
                if (!plugin_id(op) || reserved(op))
                    throw runtime_error("unknown command: " + op);
                plugin = true;
                if (literal)
                    tokens.push_back("--");
                tokens.insert(tokens.end(), args.begin() + i + 1, args.end());
                break;
            }
        } else
            paths.push_back(a);
    }
    if (plugin) {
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
    if (flags.isMember("viewer") && !plugin && !has({"gui", "picker", "attach", "continue"}, op))
        throw runtime_error(op + " does not accept --viewer");
    if (op == "config" && flags.isMember("host"))
        throw runtime_error("config is local and does not accept --host");
    if (flags.isMember("overview") && flags.isMember("running"))
        throw runtime_error("--overview cannot be combined with --running");
    if (flags.isMember("folders") && (flags.isMember("overview") || flags.isMember("running")))
        throw runtime_error("--folders cannot be combined with --overview or --running");
    if (flags.isMember("temporary") && flags.isMember("persistent"))
        throw runtime_error("--temporary cannot be combined with --persistent");
    if (has(automated, op)) {
        if (flags.isMember("host") || flags.isMember("prefix"))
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
        if (paths.size() != 1 || !has({"init", "update", "default", "path", "reload"}, paths[0]))
            throw runtime_error("expected config init [--force], update, default, path or reload");
        if (flags.isMember("force") && paths[0] != "init")
            throw runtime_error("--force is only valid with config init");
        if (has({"update", "reload"}, paths[0]) && !flags.empty())
            throw runtime_error("config " + paths[0] + " takes no flags");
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
            std::cout << "config {init [--force],update,default,path,reload}\n"
                         "Show the path, print defaults, or initialize cli.lua.\n"
                         "Update adds missing settings to a literal Lua table and backs up changes.\n"
                         "Reload re-reads cli.lua and its modules on the running local managed destination.\n";
        else
            std::cout << R"HELP([-c | --continue] [COMMAND]

Open the picker, launch an app or manage sessions by name or ID.

  gui [--viewer ID] [ARGS...]     Open the local viewer
  picker [--viewer ID] [--overview | --running | --folders]  Open picker (default)
  connect                         Sign in with SSH and open the remote picker
  pair [--tcp] [--gui]            Show a phone pairing QR code (see n2t pair --help)
  --connect HOST|URI term [--session NAME]  Display a local shell on the server
  --connect HOST|URI wl -- COMMAND          Display a local Wayland app there
  capabilities [check HOST] [--json]  Inspect wire and runtime support locally or over SSH
  config {init,update,default,path,reload}  Manage or reload ~/.config/n2t/cli.lua
  plugins [--viewers]             Show plugin selection and diagnostics
  plugins --installable           List optional installs (release launcher)
  plugins --installed             List installed extras (release launcher)
  install desktop                 Add n2t to your application menu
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
static unsigned session_number(const J &row, const string &key)
{
    const auto &v = row[key];
    if (!v.isUInt() || v.type() == Json::realValue || (key == "id" && !v.asUInt()))
        throw runtime_error("invalid session " + key);
    return v.asUInt();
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
            std::cout << session_number(row, "id") << " " << safe(str(row["name"])) << "\n";
            return 0;
        }
    }
    viewer_env(cfg);
    return view(call, result, host, prefix, ro);
}
struct SshLogin;
std::shared_ptr<SshLogin> ssh_login(const Args &);
int connect_ssh_app(const string &, const Args &);

static int connect_app(Args args)
{
    if (args.front() != "--connect")
        args.insert(args.begin() + 1, args.front().substr(10));
    if (args.size() < 3 || !has({"term", "wl"}, args[2]))
        throw runtime_error("usage: n2t --connect HOST|URI {term [OPTIONS],wl -- COMMAND}");
    string host;
    auto &uri = args[1];
    auto separator = uri.find("://");
    if (separator == string::npos || uri.rfind("ssh://", 0) == 0) {
        host = separator == string::npos ? uri : uri.substr(6, uri.find('/', 6) - 6);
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
            else if (has({"--json", "--help", "-h"}, args[i]))
                host.clear();
            else if (has({"--connect", "--host"}, args[i].substr(0, args[i].find('='))))
                throw runtime_error("conflicting destination: " + args[i]);
        }
    }
    args[2] = uri;
    args[1] = "--connect";
    args[0] = path;
    if (!host.empty()) {
        int status = connect_ssh_app(host, args);
        if (status >= 0)
            return status;
    }
    vector<char *> argv;
    for (auto &arg : args)
        argv.push_back(arg.data());
    argv.push_back(nullptr);
    execv(path.c_str(), argv.data());
    throw std::system_error(errno, std::generic_category(), path);
}

struct StagedConfig {
    string tmp;
    Fd fd;

    explicit StagedConfig(const string &path)
        : tmp((fs::path(path).parent_path() / ".n2t.XXXXXX").string()),
          fd(check(mkstemp(tmp.data()), "cannot write " + path)) {}

    ~StagedConfig()
    {
        if (!tmp.empty())
            unlink(tmp.c_str());
    }

    void store(const string &data, mode_t mode, const struct stat *owner = nullptr)
    {
        for (size_t offset = 0; offset < data.size();) {
            auto n = write(fd, data.data() + offset, data.size() - offset);
            if (n < 0 && errno == EINTR)
                continue;
            if (n <= 0)
                throw std::system_error(n < 0 ? errno : EIO, std::generic_category(),
                                        "cannot write " + tmp);
            offset += n;
        }
        if (owner) {
            struct stat staged{};
            check(fstat(fd, &staged), tmp);
            if (staged.st_uid != owner->st_uid || staged.st_gid != owner->st_gid)
                check(fchown(fd, owner->st_uid, owner->st_gid), tmp);
        }
        check(fchmod(fd, mode), tmp);
        check(fsync(fd), tmp);
        check(close(std::exchange(fd.fd, -1)), tmp);
    }

    string exchange(const string &path)
    {
        // Never unlink the displaced file on an error after the exchange.
        const int error = -n2t_plat_exchange_files(tmp.c_str(), path.c_str());
        if (!error)
            return std::exchange(tmp, {});
        // Plain rename would discard an editor's save between verification and exchange.
        if (error == ENOSYS || error == EINVAL || error == EPERM || error == EOPNOTSUPP)
            throw runtime_error("atomic config exchange unavailable for " + path +
                                ". Merge changes from 'n2t config default' manually.");
        throw std::system_error(error, std::generic_category(), "cannot exchange " + path);
    }
};

static void install_desktop(const string &launcher)
{
    fs::path data = env("XDG_DATA_HOME");
    if (!data.is_absolute())
        data = fs::path(env("HOME")) / ".local/share";
    if (!data.is_absolute())
        throw runtime_error("HOME or XDG_DATA_HOME must be absolute");
    if (!printable(launcher) || launcher.find('=') != string::npos)
        throw runtime_error("unsupported desktop executable path");

    // GLib checks the executable before expanding %% field codes.
    string exec = launcher.find('%') == string::npos ? "\"" : "env \"";
    // Exec is unescaped twice, first as a desktop string, then as a quoted argument.
    for (char c : launcher) {
        if (c == '%')
            exec += '%';
        else if (c == '\\')
            exec += R"(\\\)";
        else if (c == '"' || c == '$' || c == '`')
            exec += R"(\\)";
        exec += c;
    }
    auto install = [&](const fs::path &path, const string &contents) {
        fs::create_directories(path.parent_path());
        StagedConfig file(path);
        file.store(contents, 0644);
        fs::rename(file.tmp, path);
        file.tmp.clear();
        std::cout << path.string() << '\n';
    };
    install(data / "icons/hicolor/scalable/apps/n2t.svg", desktop_icon);
    install(data / "applications/n2t.desktop",
            "[Desktop Entry]\nType=Application\nName=n2t\nExec=" + exec +
            "\"\nIcon=n2t\nTerminal=false\nStartupWMClass=n2t\nCategories=System;TerminalEmulator;\n");
}

static Fd lock_config_directory(const string &path)
{
    // The parent stays locked across replacements of cli.lua, including init --force.
    auto parent = fs::path(path).parent_path();
    Fd fd(check(open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC), parent.string()));
    check(flock(fd, LOCK_EX | LOCK_NB), "cannot lock " + path);
    return fd;
}

static void init_config(const string &path, bool force)
{
    fs::create_directories(fs::path(path).parent_path());
    auto parent = lock_config_directory(path);
    StagedConfig file(path);
    mode_t mask = umask(077);
    umask(mask);
    file.store(default_cli_config(), (force ? 0600 : 0644) & ~mask);
    if (force) {
        check(rename(file.tmp.c_str(), path.c_str()), "cannot write " + path);
        file.tmp.clear();
    } else if (link(file.tmp.c_str(), path.c_str()) < 0) {
        if (errno == EEXIST)
            throw runtime_error("config already exists: " + path + " (use --force to overwrite)");
        check(-1, "cannot write " + path);
    }
    check(fsync(parent), "cannot sync " + path);
}

void update_config(const string &path, void (*before_exchange)(const string &) = nullptr)
{
    auto parent = lock_config_directory(path);
    Fd fd(check(open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK), path));
    struct stat before{};
    check(fstat(fd, &before), path);
    if (!S_ISREG(before.st_mode))
        throw runtime_error("expected a regular config file: " + path);
    check(flock(fd, LOCK_EX | LOCK_NB), "cannot lock " + path);
    auto read_source = [&] {
        string source;
        char buf[16384];
        for (;;) {
            auto n = pread(fd, buf, sizeof buf, source.size());
            if (n < 0 && errno == EINTR)
                continue;
            if (!check(n, path))
                return source;
            source.append(buf, n);
        }
    };
    // Editors can ignore the lock or save by replacing the file.
    auto verify = [&](const string &location) {
        struct stat st{};
        check(lstat(location.c_str(), &st), location);
        if (st.st_dev != before.st_dev || st.st_ino != before.st_ino || st.st_mode != before.st_mode ||
            st.st_uid != before.st_uid || st.st_gid != before.st_gid ||
            st.st_size != before.st_size || st.st_mtim.tv_sec != before.st_mtim.tv_sec ||
            st.st_mtim.tv_nsec != before.st_mtim.tv_nsec ||
            (location == path && (st.st_ctim.tv_sec != before.st_ctim.tv_sec ||
                                  st.st_ctim.tv_nsec != before.st_ctim.tv_nsec)))
            throw runtime_error("config changed during update: " + location);
    };
    auto source = read_source();
    auto data = default_cli_config();
    auto dir = binary.parent_path();
    auto lua = cached_release() ? dir / "runtime/bin/lua" : fs::path("lua");
    auto candidate = Process({lua, dir / "n2t_config.lua", path, "update"})
                         .capture(to_string(data.size()) + "\n" + data + source);
    verify(path);
    if (candidate == source)
        return;
    if (candidate.empty())
        throw runtime_error("empty config update");

    StagedConfig file(path), backup(path);
    file.store(candidate, before.st_mode & 07777, &before);
    backup.store(source, 0600);
    if (read_source() != source)
        throw runtime_error("config changed during update: " + path);
    verify(path);
    string name = path + ".bak";
    for (size_t i = 1; link(backup.tmp.c_str(), name.c_str()) < 0; ++i) {
        if (errno != EEXIST)
            check(-1, "cannot back up " + path);
        name = path + ".bak." + to_string(i);
    }
    check(fsync(parent), "cannot sync backup " + name);
    verify(path);
    if (before_exchange)
        before_exchange(path);
    auto displaced = file.exchange(path);
    try {
        check(fsync(parent), "cannot sync " + path);
        verify(displaced);
        if (read_source() != source)
            throw runtime_error("config changed during update");
    } catch (const exception &e) {
        throw runtime_error(string(e.what()) + ". Displaced config retained at " + displaced);
    }
    check(unlink(displaced.c_str()), displaced);
}

int command(Args argv)
try {
    if (argv == Args{"install", "desktop"} || (argv.size() == 2 && argv[0] == "_install_desktop")) {
        install_desktop(argv[0] == "install" ? binary : fs::absolute(argv[1]));
        return 0;
    }
    if (argv.size() == 2 && argv[0] == "_picker_list") {
        const auto &host = argv[1];
        if (!valid_host(host))
            throw runtime_error("invalid SSH destination");
        // Use the short, list-only RPC path. Never replay pending releases during search.
        auto sessions = request(host, "list", obj({{"_resume", true}}))["sessions"];
        if (!sessions.isArray())
            throw runtime_error("Invalid session list");
        Rows rows;
        std::set<unsigned> ids;
        for (const auto &session : sessions) {
            if (!session.isObject() || session["id"].type() == Json::realValue ||
                session.get("managed", true) != true ||
                session["program"] == "raw" || !session["launch_id"].isString())
                continue;
            auto uuid = session["launch_id"].asString();
            if (uuid.size() != 32 || uuid.find_first_not_of("0123456789abcdef") != string::npos)
                continue;
            Rows entry;
            try {
                entry = snapshot(arr({session}), host, "running");
            } catch (const runtime_error &) {
                continue;
            }
            auto &row = entry.front();
            if (!printable(row[1]) || !ids.insert(session["id"].asUInt()).second)
                continue;
            row[0] = host + " " + row[0] + " " + uuid;
            row[1] = "[" + (host == "local" ? "ssh:local" : host) + "] " + row[1];
            row[6] = "remote";
            rows.push_back(std::move(row));
        }
        auto data = encode(rows);
        return data.size() <= limit && (std::cout << data << std::flush) ? 0 : 1;
    }
    if (!argv.empty() && (argv[0] == "--connect" || argv[0].rfind("--connect=", 0) == 0))
        return connect_app(std::move(argv));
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
    auto login = ssh_login(argv);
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
        if (action == "reload") {
            auto result = request("", "config_reload", obj());
            if (!result["reloaded"].isBool())
                throw runtime_error("invalid config reload reply");
            if (!result["reloaded"].asBool()) {
                std::cerr << result["diagnostics"].asString();
                return 1;
            }
            std::cout << "reloaded\n";
            return 0;
        }
        if (action == "default") {
            std::cout << default_cli_config();
            return 0;
        }
        auto path = config_path();
        if (path.empty())
            throw runtime_error("HOME or XDG_CONFIG_HOME is not set");
        if (action == "update")
            update_config(path);
        else if (action == "init")
            init_config(path, opts.flags.isMember("force"));
        std::cout << path << "\n";
        return 0;
    }
    if (opts.op == "connect") {
        viewer_env(defaults());
        return connect_picker(opts.flags.get("prefix", env("N2T_PICKER_PREFIX")).asString());
    }
    auto host = opts.flags.get("host", "").asString(), prefix = env("N2T_PICKER_PREFIX");
    auto picker_launch = env("N2T_PICKER_LAUNCH");
    unsetenv("N2T_PICKER_LAUNCH");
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
            for (const auto &r : data["sessions"]) {
                auto id = session_number(r, "id"), viewers = session_number(r, "viewers");
                if (!r["persistent"].isBool())
                    throw runtime_error("invalid session persistence");
                string lifetime = r["persistent"].asBool() ? "persistent" : "temporary";
                if (r.isMember("expires_in"))
                    lifetime += " (" + to_string(session_number(r, "expires_in")) + "s left)";
                std::cout << id << "\t" << safe(str(r["name"])) << "\t"
                          << safe(str(r["program"])) << "\t" << lifetime << "\t" << viewers << "\n";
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
        acquire = [call, desktop, live_prefix, &opts, &prefix, &cfg, &picker_launch](string op, J kw) {
            if (op == "attach" && !picker_launch.empty())
                kw["launch_id"] = picker_launch;
            kw["_window"] = true;
            if (desktop) {
                kw["desktop"] = true;
                if (!live_prefix && (op != "continue" || opts.flags.isMember("prefix")))
                    kw["_prefix"] = opts.prefix(prefix, cfg);
            }
            return call(op, kw);
        };
    return opts.execute(acquire, host, prefix, cfg,
                        [&](Call, J result, string host, string prefix, bool readonly) {
                            if (live_prefix && op != "continue")
                                prefix.clear();
                            return view(std::move(call), std::move(result), std::move(host),
                                        std::move(prefix), readonly, cfg, viewer, picker_launch);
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
