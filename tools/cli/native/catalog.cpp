#include "catalog.hpp"
#include "version.h"
#if __has_include(<ghostty/vt/version.h>)
#include <ghostty/vt/version.h>
#endif
extern "C" {
#include "n2t_video.h"
}
#include "../../../gui/n2t_gui_defaults.h"
#include <dirent.h>
#include <fstream>
#include <sstream>
#include <utf8proc/utf8proc.h>

namespace cli
{
namespace
{
constexpr size_t metadata_limit = 65536;
string safe(string s)
{
    if (printable(s))
        return s;
    string out;
    for (unsigned char c : s) {
        char hex[5];
        snprintf(hex, sizeof hex, "\\x%02x", c);
        out += c >= 32 && c < 127 ? string(1, c) : hex;
    }
    return out;
}
struct Root {
    string path, tier;
    uid_t owner;
    Fd fd;
    bool bundled;
    struct stat st{};
};
string stamp(const struct stat &s)
{
    return to_string(s.st_dev) + ":" + to_string(s.st_ino) + ":" + to_string(s.st_ctim.tv_sec) +
           ":" + to_string(s.st_ctim.tv_nsec);
}
enum class Location { target, ancestor, termux_files };
struct stat inspect(int fd, uid_t owner, Location location = Location::target)
{
    struct stat st{};
    check(fstat(fd, &st));
    mode_t forbidden = 0022;
#ifdef __ANDROID__
    if (location == Location::termux_files && st.st_uid == geteuid() && st.st_gid == getegid())
        forbidden = 0002;
#endif
    if ((st.st_uid != owner && !(location == Location::ancestor && st.st_uid == 0)) ||
        (st.st_mode & forbidden))
        throw runtime_error("unsafe ownership or writable permissions");
    return st;
}
void open_root(Root &root)
{
    fs::path path = root.path;
    if (!path.is_absolute())
        throw runtime_error("expected absolute plugin directory");
    fs::path base = "/";
    auto location = Location::target;
#ifdef __ANDROID__
    // Termux can traverse /data but cannot open it for reading.
    const string files = "/data/data/com.termux/files";
    if (root.path == files || root.path.rfind(files + "/", 0) == 0) {
        base = files;
        location = Location::termux_files;
    }
#endif
    Fd dir(check(open(base.c_str(), O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC | O_RDONLY)));
    inspect(dir, base == "/" ? 0 : root.owner, location);
    for (const auto &part : path.lexically_relative(base)) {
        if (part.empty() || part == ".")
            continue;
        if (part == "..")
            throw runtime_error("unsafe directory traversal");
        dir = Fd(check(openat(dir, part.c_str(), O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC | O_RDONLY),
                       part));
        location = Location::target;
        inspect(dir, root.owner, Location::ancestor);
    }
    root.st = inspect(dir, root.owner, location);
    root.fd = std::move(dir);
}
Fd checked_file(const Root &root, string name, bool executable, string &identity)
{
#ifdef __linux__
    constexpr int mode = O_PATH;
#else
    constexpr int mode = O_RDONLY | O_NONBLOCK;
#endif
    Fd fd(check(openat(root.fd, name.c_str(), O_NOFOLLOW | O_CLOEXEC | mode), name));
    auto st = inspect(fd, root.owner);
    if (!S_ISREG(st.st_mode) || (st.st_mode & (S_ISUID | S_ISGID)))
        throw runtime_error("unsafe file type or set-ID bits");
    identity += "/" + stamp(st);
#ifdef __linux__
    if (executable) {
#ifdef __ANDROID__
        check(access(("/proc/self/fd/" + to_string(fd)).c_str(), X_OK), "not executable");
#else
        check(faccessat(fd, "", X_OK, AT_EMPTY_PATH | AT_EACCESS), "not executable");
#endif
        return fd;
    }
    return Fd(check(open(("/proc/self/fd/" + to_string(fd)).c_str(), O_RDONLY | O_CLOEXEC)));
#else
    if (executable)
        check(faccessat(root.fd, name.c_str(), X_OK, 0), "not executable");
    return fd;
#endif
}
string manifest(int fd)
{
    string data(metadata_limit + 1, 0);
    size_t n = 0;
    while (n < data.size()) {
        auto count = check(read(fd, data.data() + n, data.size() - n));
        if (!count)
            break;
        n += count;
    }
    if (n > metadata_limit)
        throw runtime_error("oversized manifest");
    data.resize(n);
    return data;
}

string probe(int fd, const string &path, double deadline)
{
    deadline = std::min(deadline, now() + .750);
    Fd readers[2], writers[2];
    for (int i : {0, 1}) {
        int fds[2];
        check(n2t_pipe(fds, false));
        readers[i] = Fd(fds[0]);
        writers[i] = Fd(fds[1]);
    }
    auto pid = check(fork());
    if (!pid) {
        char *args[] = {const_cast<char *>(path.c_str()), (char *)"--n2t-describe", nullptr};
        char *vars[] = {(char *)"N2T_DESCRIBE=1", (char *)"PATH=/usr/bin:/bin", (char *)"LC_ALL=C",
                        nullptr};
        signal(SIGPIPE, SIG_DFL);
        if (setpgid(0, 0) < 0 || chdir("/") < 0 || dup2(open("/dev/null", O_RDONLY), 0) < 0 ||
            dup2(writers[0], 1) < 0 || dup2(writers[1], 2) < 0 ||
            !cloexec_from_three())
            _exit(126);
        exec_checked(fd, args, vars);
        _exit(127);
    }
    setpgid(pid, pid);
    writers[0] = Fd();
    writers[1] = Fd();
    pollfd pipes[] = {{readers[0], POLLIN, 0}, {readers[1], POLLIN, 0}};
    string data[2];
    try {
        while (pipes[0].fd >= 0 || pipes[1].fd >= 0 || !exited(pid)) {
            if (now() >= deadline)
                throw runtime_error("probe timeout; install the matching .n2t.json sidecar");
            if (poll(pipes, 2, 5) < 0) {
                if (errno == EINTR)
                    continue;
                check(-1);
            }
            for (int i : {0, 1})
                if (pipes[i].revents) {
                    char buf[8192];
                    int n = check(read(pipes[i].fd, buf, sizeof buf));
                    if (!n)
                        pipes[i].fd = -1;
                    data[i].append(buf, n);
                    if (data[i].size() > (i ? 4096 : metadata_limit))
                        throw runtime_error(i ? "probe stderr overflow" : "probe stdout overflow");
                }
        }
    } catch (...) {
        kill(-pid, SIGKILL);
        kill(pid, SIGKILL);
        wait_child(pid);
        throw;
    }
    if (wait_child(pid))
        throw runtime_error("describe failed");
    return data[0];
}
J descriptor(const string &data, string id)
{
    auto bytes = reinterpret_cast<const utf8proc_uint8_t *>(data.data());
    if (utf8proc_decompose(bytes, data.size(), nullptr, 0, 0) < 0 || data.find('\0') != string::npos)
        throw runtime_error("invalid UTF-8");
    Json::CharReaderBuilder b;
    Json::CharReaderBuilder::strictMode(&b.settings_);
    b["stackLimit"] = 16;
    b["rejectDupKeys"] = true;
    b["allowTrailingCommas"] = false;
    b["skipBom"] = false;
    std::istringstream input(data);
    J d;
    string errors;
    if (!Json::parseFromStream(b, input, &d, &errors))
        throw runtime_error("invalid descriptor JSON");
    validate_descriptor(d, id);
    return d;
}
using Claims = std::map<string, std::map<string, vector<Root *>>>;
void enumerate(Root &r, Claims &claims, J &rows, double deadline)
{
    auto stream = fdopendir(check(dup(r.fd)));
    if (!stream)
        check(-1);
    std::unique_ptr<DIR, int (*)(DIR *)> dir(stream, closedir);
    std::set<string> files;
    for (;;) {
        errno = 0;
        auto e = readdir(stream);
        if (!e) {
            if (errno)
                check(-1);
            break;
        }
        string name = e->d_name;
        if (name == "." || name == "..")
            continue;
        files.insert(name);
        if (files.size() > 4096)
            throw runtime_error("too many directory entries");
        if (now() >= deadline)
            throw runtime_error("incomplete scan");
    }
    for (auto &name : files) {
        string id, reason;
        if (name.size() >= 9 && name.compare(name.size() - 9, 9, ".n2t.json") == 0) {
            id = name.substr(0, name.size() - 9);
            if (files.count("n2t-" + id))
                continue;
            reason = "orphan manifest";
        } else if (name.rfind("n2t-", 0) == 0) {
            if (r.bundled && name == "n2t-video")
                continue;
            id = name.substr(4);
            if (!plugin_id(id))
                reason = "invalid ID";
            else if (reserved(id))
                reason = "reserved ID";
            else {
                claims[id][r.tier].push_back(&r);
                continue;
            }
        } else
            continue;
        rows.append(obj({{"id", safe(id)},
                         {"tier", r.tier},
                         {"path", safe(r.path + "/" + name)},
                         {"reason", reason}}));
    }
}
vector<Root> roots(J &rows)
{
    vector<Root> result;
    auto add = [&](string path, string tier, bool configured, bool standard = false) {
        Root r{path, tier, standard ? 0 : geteuid(), Fd(), tier == "standard" && !configured};
        try {
            open_root(r);
            result.push_back(std::move(r));
        } catch (const std::system_error &e) {
            if (configured || e.code().value() != ENOENT)
                rows.append(
                    obj({{"path", safe(path)}, {"tier", tier}, {"reason", safe(e.what())}}));
        } catch (const exception &e) {
            rows.append(obj({{"path", safe(path)}, {"tier", tier}, {"reason", safe(e.what())}}));
        }
    };
    if (auto paths = getenv("N2T_PLUGIN_PATH")) {
        std::istringstream input(string(paths) + ":");
        int count = 0;
        for (string path; std::getline(input, path, ':');) {
            if (++count > 16) {
                rows.append(obj({{"reason", "too many development roots"}}));
                break;
            }
            add(path, "standard", true);
        }
    } else if (binary.parent_path() == N2T_BUILD_DIR || cached_release())
        add(binary.parent_path() / "plugins", "standard", false);
    else
        add("/usr/lib/n2t/plugins", "standard", false, true);
    fs::path data = env("XDG_DATA_HOME");
    if (!data.is_absolute())
        data = fs::path(env("HOME")) / ".local/share";
    if (data.is_absolute())
        add(data / "n2t/plugins", "user", false);
    std::sort(result.begin(), result.end(), [](auto &a, auto &b) { return a.path < b.path; });
    std::map<std::pair<dev_t, ino_t>, Root *> seen;
    for (auto &r : result) {
        auto &other = seen[{r.st.st_dev, r.st.st_ino}];
        if (!other)
            other = &r;
        else {
            if (other->tier != r.tier) {
                rows.append(
                    obj({{"path", safe(r.path)}, {"reason", "directory claimed by both tiers"}}));
                other->fd = Fd();
            }
            r.fd = Fd();
        }
    }
    return result;
}
J discover(string wanted, Fd *launch = nullptr, string priority = "", const J &cfg = defaults(),
           bool manifests_only = false)
{
    double deadline = now() + 5;
    J rows = arr();
    auto dirs = roots(rows);
    Claims claims;
    for (auto &r : dirs)
        if (r.fd >= 0) {
            try {
                enumerate(r, claims, rows, deadline);
            } catch (const exception &e) {
                if (manifests_only)
                    throw;
                rows.append(
                    obj({{"tier", r.tier}, {"path", safe(r.path)}, {"reason", safe(e.what())}}));
            }
        }
    if (now() >= deadline)
        throw runtime_error("incomplete plugin scan");
    for (auto &k : cfg.getMemberNames()) {
        if (k == "viewer" || k.rfind("desktop.", 0) == 0) {
            auto id = str(cfg[k]);
            if (!claims.count(id))
                rows.append(obj({{"id", id}, {"reason", "stale setting " + k}}));
        } else if (k.rfind("plugin_overrides.", 0) == 0 || k.rfind("persistent.", 0) == 0) {
            auto id = k.substr(k.find('.') + 1);
            if (!claims.count(id) && !(k.rfind("persistent.", 0) == 0 && cfg["apps"].isMember(id)))
                rows.append(obj({{"id", id}, {"reason", "stale setting " + k}}));
        }
    }
    Args ids;
    for (auto &[id, tiers] : claims)
        if (wanted.empty() || id == wanted)
            ids.push_back(id);
    auto dir = manifests_only ? "" : directory("catalog");
    auto cursor = dir + "/cursor";
    if (!manifests_only && wanted.empty()) {
        try {
            auto next = str(read_private(cursor, 128));
            std::rotate(ids.begin(), std::lower_bound(ids.begin(), ids.end(), next), ids.end());
        } catch (const std::system_error &e) {
            if (e.code().value() != ENOENT)
                throw;
        }
    }
    auto first = std::find(ids.begin(), ids.end(), priority);
    if (first != ids.end())
        std::rotate(ids.begin(), first, first + 1);
    string deferred;
    int reads = 0;
    for (auto &id : ids) {
        auto &tiers = claims[id];
        string pin = cfg.get("plugin_overrides." + id, "").asString();
        string tier = pin.empty() ? (tiers.count("standard") ? "standard" : "user") : pin;
        if (!tiers.count(tier))
            rows.append(obj({{"id", id}, {"tier", tier}, {"reason", "missing pinned tier"}}));
        for (auto &[t, copies] : tiers)
            for (auto root : copies) {
                string path = root->path + "/n2t-" + id;
                auto &row = rows.append(obj({{"id", id}, {"tier", t}, {"path", safe(path)}}));
                if (copies.size() != 1) {
                    row["reason"] = "conflict";
                    continue;
                }
                if (t != tier) {
                    row["reason"] =
                        "shadowed; select with plugin_overrides[\"" + id + "\"] = \"" + t + "\"";
                    continue;
                }
                string identity = to_string(root->st.st_dev) + ":" +
                                  to_string(root->st.st_ino) + "/" + t + "/" + pin;
                Fd executable, sidecar;
                try {
                    executable = checked_file(*root, "n2t-" + id, true, identity);
                    row["source"] = "manifest";
                    try {
                        sidecar = checked_file(*root, id + ".n2t.json", false, identity);
                    } catch (const std::system_error &e) {
                        if (e.code().value() != ENOENT)
                            throw;
                        if (manifests_only)
                            continue;
                        row["source"] = "probe";
                    }
                } catch (const exception &e) {
                    row["reason"] = safe(e.what());
                    continue;
                }
                if (manifests_only && (++reads > 256 || now() >= deadline))
                    throw runtime_error("incomplete plugin scan");
                try {
                    if (manifests_only) {
                        row["descriptor"] = descriptor(manifest(sidecar), id);
                        continue;
                    }
                    auto key = digest(path + identity);
                    string cache = dir + "/" + digest(path);
                    J d;
                    try {
                        auto saved = read_private(cache, limit);
                        if (saved["key"] == key) {
                            validate_descriptor(saved["descriptor"], id);
                            d = saved["descriptor"];
                        }
                    } catch (const exception &) {
                        // A missing or unreadable cache entry never authorizes a launch.
                    }
                    if (d.isNull()) {
                        if (reads >= 256 || now() >= deadline) {
                            if (deferred.empty())
                                deferred = id;
                            row["reason"] = "deferred";
                            continue;
                        }
                        ++reads;
                        if (launch && sidecar < 0)
                            throw runtime_error("plugin changed, refresh catalog");
                        d = descriptor(sidecar >= 0 ? manifest(sidecar)
                                                    : probe(executable, path, deadline),
                                       id);
                        publish(cache, obj({{"key", key}, {"descriptor", d}}));
                    }
                    if (d["roles"][0] == "app")
                        launch_settings(row["settings"], cfg, id);
                    row["descriptor"] = d;
                    row["revision"] = digest(key + dump(d));
                    if (launch) {
                        for (auto &v : d["required_env"])
                            if (env(str(v)).empty())
                                throw runtime_error("missing environment variable " + str(v));
                        row["path"] = path;
                        *launch = std::move(executable);
                    }
                } catch (const exception &e) {
                    row["reason"] = safe(e.what());
                }
            }
    }
    if (manifests_only && now() >= deadline)
        throw runtime_error("incomplete plugin scan");
    if (manifests_only)
        return rows;
    if (wanted.empty()) {
        publish(cursor, deferred);
        for (auto &k : cfg.getMemberNames()) {
            if (k != "viewer" && k.rfind("desktop.", 0) != 0)
                continue;
            auto id = str(cfg[k]);
            for (const auto &row : rows) {
                if (row["id"] != id || !row.isMember("descriptor"))
                    continue;
                auto &d = row["descriptor"];
                bool valid = k == "viewer"
                                 ? d["roles"][0] == "viewer"
                                 : d["roles"][0] == "desktop" &&
                                       std::find(d["provides"].begin(), d["provides"].end(),
                                                 J(k.substr(8))) != d["provides"].end();
                if (!valid)
                    rows.append(obj({{"id", id}, {"reason", "wrong provider for " + k}}));
                break;
            }
        }
    }
    vector<J> sorted(rows.begin(), rows.end());
    std::sort(sorted.begin(), sorted.end(), [](const J &a, const J &b) {
        for (auto k : {"id", "tier", "path"})
            if (a[k] != b[k])
                return a[k] < b[k];
        return false;
    });
    rows = arr();
    for (auto &r : sorted)
        rows.append(r);
    return rows;
}
string problem(const J &rows, string id)
{
    string result = "unavailable plugin " + id;
    for (auto &r : rows)
        if ((r["id"] == id || !r.isMember("id")) && r.isMember("reason"))
            result += "; " + safe(r["path"].asString()) + " " + safe(str(r["reason"]));
    return result;
}
} // namespace

static J helper_version(string name, int fd)
{
    Process p({name, "--version"});
    p.executable = fd;
    try {
        auto output = trim(p.capture("", 2));
        auto prefix = fs::path(name).filename().string() + " ";
        if (output.rfind(prefix, 0) == 0 && printable(output))
            return output.substr(prefix.size());
    } catch (const exception &) {
        // Older helpers may not support --version.
    }
    return {};
}

J versions(bool all)
{
    J result = obj({{"cli", N2T_CLI_VERSION},
                    {"protocol", to_string(N2T_VERSION_MAJOR) + "." + to_string(N2T_VERSION_MINOR)},
                    {"gui", J()}, {"video", J()}, {"server", J()}});
    try {
        struct stat st{};
        check(stat(binary.c_str(), &st));
        Root root{binary.parent_path(), "standard", st.st_uid, Fd(), true};
        open_root(root);
        string identity;
        auto server = checked_file(root, "n2t-server", true, identity);
        result["server"] = helper_version("n2t-server", server);
    } catch (const exception &) {
        // The standalone server is optional.
    }
#ifdef __linux__
    char path[PATH_MAX];
    Fd video(n2t_video_open_helper(path, sizeof path));
    if (video >= 0)
        result["video"] = helper_version(path, video);
#endif
    if (all) {
        result["plugins"] = obj();
#ifdef GHOSTTY_VT_VERSION
        result["ghostty_vt"] = GHOSTTY_VT_VERSION;
#endif
    }
    for (const auto &row : discover(all ? "" : "sdl", nullptr, "", defaults(), true)) {
        if (!row.isMember("descriptor"))
            continue;
        auto id = str(row["id"]);
        auto &d = row["descriptor"];
        if (id == "sdl" && d["roles"][0] == "viewer")
            result["gui"] = d["version"];
        if (all)
            result["plugins"][id] = d["version"];
    }
    return result;
}

bool desktop_viewer(const J &viewer)
{
    return viewer["id"] == "sdl" && viewer["tier"] == "standard" && env("N2T_DESKTOP") != "0";
}

J local_viewer(string id)
{
    if (!id.empty() && (!plugin_id(id) || reserved(id)))
        throw runtime_error("invalid viewer ID, see n2t plugins");
    auto rows = discover(id);
    auto eligible = [](const J &r) {
        return !r.isMember("reason") && r["descriptor"]["roles"][0] == "viewer";
    };
    auto first = std::find_if(rows.begin(), rows.end(), eligible);
    if (first != rows.end() && std::none_of(std::next(first), rows.end(), eligible)) {
        for (auto &v : (*first)["descriptor"]["required_env"])
            if (env(str(v)).empty())
                throw runtime_error("missing environment variable " + str(v));
        return *first;
    }
    string error = first == rows.end() ? "No local viewer" : "Multiple local viewers";
    if (!id.empty()) {
        error = "Cannot select local viewer " + id + " (" + problem(rows, id) + ")";
        for (const auto &row : rows)
            if (row.isMember("descriptor") && row["id"] == id)
                error = "Cannot select local viewer " + id + " (wrong role)";
        rows = discover("");
    }
    string ids;
    for (const auto &row : rows)
        if (eligible(row))
            ids += " " + str(row["id"]);
    if (ids.empty())
        error += ". Install n2t-sdl or a viewer plugin in ~/.local/share/n2t/plugins";
    else
        error += ". Available viewers:" + ids;
    throw runtime_error(error + ". Check n2t plugins and select with n2t gui --viewer ID "
                                "or return { viewer = 'ID' } in ~/.config/n2t/cli.lua");
}

J checked_plugin(string id, string role, Fd &executable, const J &cfg)
{
    if (!plugin_id(id) || reserved(id))
        throw runtime_error("invalid program");
    auto rows = discover(id, &executable, "", cfg);
    for (const auto &r : rows)
        if (!r.isMember("reason") && r["descriptor"]["roles"][0] == role && executable >= 0)
            return r;
    throw runtime_error(problem(rows, id));
}

string catalog_stamp()
{
    J errors = arr();
    string key;
    for (auto &root : roots(errors))
        key += stamp(root.st) + ";";
    return key + dump(errors);
}
static string prime_run_path()
{
#ifdef __linux__
    std::istringstream paths(env("PATH"));
    for (string dir; std::getline(paths, dir, ':');) {
        auto path = fs::path(dir) / "prime-run";
        std::error_code ec;
        if (path.is_absolute() && fs::is_regular_file(path, ec) && !access(path.c_str(), X_OK))
            return path.string();
    }
#endif
    return {};
}

static J desktop_app(const fs::path &path, const string &prime_run)
{
    std::ifstream file(path);
    string name, exec, type;
    bool entry = false, prefers_gpu = false;
    for (string line; std::getline(file, line);) {
        line = trim(line);
        if (line.empty() || line[0] == '#')
            continue;
        if (line[0] == '[') {
            if (entry)
                break;
            entry = line == "[Desktop Entry]";
            continue;
        }
        auto eq = line.find('=');
        if (!entry || eq == string::npos)
            continue;
        auto key = line.substr(0, eq), value = line.substr(eq + 1);
        if (key == "Name") name = value;
        if (key == "Exec") exec = value;
        if (key == "Type") type = value;
        if (key == "PrefersNonDefaultGPU") prefers_gpu = value == "true";
        if (value == "true" && has({"NoDisplay", "Hidden", "Terminal"}, key))
            return {};
    }
    if (type != "Application" || name.empty() || !printable(name) || exec.empty() ||
        exec.find('\0') != string::npos)
        return {};
    J cmd = arr();
    try {
        for (auto arg : split_options(exec)) {
            for (size_t i = 0; (i = arg.find('%', i)) != string::npos && i + 1 < arg.size();) {
                if (arg[i + 1] == '%')
                    arg.erase(i++, 1);
                else
                    arg.erase(i, 2);
            }
            if (arg.empty())
                continue;
            if (cmd.empty() && prefers_gpu && !prime_run.empty() && fs::path(arg).filename() != "prime-run")
                cmd.append(prime_run);
            cmd.append(arg);
        }
    } catch (const runtime_error &) {
        return {};
    }
    return cmd.empty() ? J() : obj({{"name", name}, {"cmd", cmd}});
}

void launch_settings(J &settings, const J &cfg, const string &id)
{
    for (auto &key : Args{"timeout", "remote_persistent", "term.scrollback", "term.selection",
                          "term.cell_w", "term.cell_h", "persistent." + id})
        if (cfg.isMember(key))
            settings[key] = cfg[key];
}

void app_env(Env &vars, const J &cfg, const string &program)
{
    vars["N2T_TERM_FONT_SIZE"] = cfg.get("term.font_size", N2T_GUI_DEFAULT_FONT_SIZE).asString();
    if (program == "term") {
        if (cfg.isMember("term.shell"))
            vars["N2T_TERM_SHELL"] = str(cfg["term.shell"]);
        vars["N2T_TERM_CURSOR_STYLE"] = cfg.get("term.cursor_style", "block").asString();
        vars["N2T_TERM_CURSOR_BLINK"] = to_string(cfg.get("term.cursor_blink", false).asBool());
        vars["N2T_TERM_COPY_ON_SELECT"] = to_string(cfg.get("term.copy_on_select", true).asBool());
    } else if (has({"wl", "x11", "web"}, program))
        vars["N2T_BACKGROUND_FPS"] = cfg.get("background_fps", "2").asString();
}

J discover_apps(string priority, const J &cfg)
{
    auto rows = discover("", nullptr, priority, cfg);
    if (cfg["apps"].empty() && cfg["discover_desktop_apps"] != true)
        return rows;
    J wl, x11;
    std::set<string> used;
    for (const auto &row : rows) {
        used.insert(row["id"].asString());
        if (row.isMember("reason") || row["descriptor"]["roles"][0] != "app")
            continue;
        if (row["id"] == "wl")
            wl = row;
        if (row["id"] == "x11")
            x11 = row;
    }
    if (wl.isNull() && x11.isNull())
        return rows;
    auto add = [&](string id, const J &app, string tier) {
        if (app.isNull() || reserved(id) || !plugin_id(id) || !used.insert(id).second)
            return;
        auto backend = app.get("backend", "wl");
        auto row = backend == "x11" ? x11 : wl;
        if (row.isNull())
            return;
        row["backend"] = backend;
        row.removeMember("settings");
        launch_settings(row["settings"], cfg, id);
        row["tier"] = tier;
        row["recipe"] = app;
        row["reuse"] = app.get("reuse", false);
        auto &d = row["descriptor"];
        row["id"] = d["id"] = id;
        d["name"] = app["name"];
        string preview = backend == "x11" ? "X11:" : "Wayland:";
        for (auto &arg : app["cmd"])
            preview += " " + str(arg);
        d["description"] = safe(preview);
        d["arguments"] = arr();
        d["default_persistent"] = app.get("persistent", false);
        rows.append(row);
    };
    for (auto &id : cfg["apps"].getMemberNames())
        add(id, cfg["apps"][id], "apps");
    if (!wl.isNull() && cfg["discover_desktop_apps"] == true) {
        fs::path home = env("XDG_DATA_HOME");
        if (!home.is_absolute())
            home = fs::path(env("HOME")) / ".local/share";
        std::map<string, fs::path> files;
        for (auto dir : {home / "applications", fs::path("/usr/share/applications")}) {
            std::error_code ec;
            for (fs::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
                if (it->path().extension() == ".desktop" && it->is_regular_file(ec))
                    files.emplace(it->path().stem(), it->path());
                ec.clear();
            }
        }
        auto prime_run = prime_run_path();
        for (auto &[stem, path] : files) {
            string id = stem;
            for (char &c : id)
                c = c == '.' ? '-' : tolower((unsigned char)c);
            add(id, desktop_app(path, prime_run), "desktop");
        }
    }
    return rows;
}

J launch_arguments(const J &row, const J &plugin, const Args &tokens, Env &vars)
{
    const auto &app = row["recipe"];
    if (app.isNull())
        return arguments(plugin["descriptor"], tokens, plugin["settings"]);
    for (auto &key : app["env"].getMemberNames())
        vars[key] = str(app["env"][key]);
    auto sep = std::find(tokens.begin(), tokens.end(), "--");
    Args args(tokens.begin(), sep);
    for (string key : {"width", "height"})
        if (app.isMember(key) && !has(args, "--" + key))
            args.insert(args.end(), {"--" + key, str(app[key])});
    if (app.isMember("background_fps") && !has(args, "--background-fps") && !has(args, "--no-throttle")) {
        auto fps = str(app["background_fps"]);
        if (fps == "false")
            args.push_back("--no-throttle");
        else
            args.insert(args.end(), {"--background-fps", fps});
    }
    args.push_back("--");
    for (auto &arg : app["cmd"])
        args.push_back(str(arg));
    if (sep != tokens.end())
        args.insert(args.end(), sep + 1, tokens.end());
    return arguments(plugin["descriptor"], args, plugin["settings"]);
}

J catalog_page(const J &kw, J rows)
{
    auto id = kw.get("id", "").asString();
    if (!id.empty() && (!plugin_id(id) || reserved(id)))
        throw runtime_error("invalid plugin ID");
    auto page = kw.get("page", 0).asUInt();
    auto file = directory("catalog") + "/pages-" + digest(id);
    if (page) {
        auto pages = read_private(file, 128 * limit);
        if (page >= pages.size() || kw["snapshot"] != pages[0]["snapshot"])
            throw runtime_error("catalog changed, refresh");
        return pages[page];
    }
    if (rows.isNull()) {
        auto cfg = defaults();
        if (cfg["apps"].empty() && !cfg["discover_desktop_apps"].asBool())
            rows = discover(id, nullptr, "", cfg);
        else {
            rows = arr();
            for (const auto &row : discover_apps(id, cfg))
                if (id.empty() || row["id"] == id)
                    rows.append(row);
        }
    }
    J pages = arr();
    size_t bytes = limit;
    for (auto &r : rows) {
        r.removeMember("recipe");
        auto n = dump(r).size() + 1;
        if (bytes + n >= limit - 1024) {
            pages.append(obj({{"rows", arr()}}));
            bytes = 0;
        }
        pages[pages.size() - 1]["rows"].append(r);
        bytes += n;
    }
    if (pages.empty())
        return obj({{"rows", arr()}});
    if (pages.size() > 1) {
        auto snapshot = digest(dump(rows));
        for (unsigned i = 0; i + 1 < pages.size(); ++i) {
            pages[i]["snapshot"] = snapshot;
            pages[i]["page"] = i + 1;
        }
        publish(file, pages);
    }
    return pages[0];
}

J catalog(Call call, string id)
{
    J rows = arr(), kw = obj({{"id", id}});
    for (unsigned page = 0;; ++page) {
        auto reply = call("catalog", kw);
        if (!reply["rows"].isArray())
            throw runtime_error("invalid catalog");
        for (const auto &row : reply["rows"]) {
            if (row.isMember("descriptor")) {
                validate_descriptor(row["descriptor"], str(row["id"]));
                str(row["revision"]);
            }
            rows.append(row);
        }
        if (!reply.isMember("page"))
            return rows;
        if (page >= 512 || reply["page"].asUInt() != page + 1)
            throw runtime_error("invalid catalog page");
        kw["page"] = page + 1;
        kw["snapshot"] = str(reply["snapshot"]);
    }
}
J application(const J &rows, const string &id)
{
    for (auto &r : rows)
        if (r["id"] == id && !r.isMember("reason") && r["descriptor"]["roles"][0] == "app")
            return r;
    throw runtime_error(problem(rows, id));
}
void show_plugins(const J &rows, string host, bool viewers)
{
    for (auto &r : rows) {
        auto &d = r["descriptor"];
        auto role = d["roles"][0].asString();
        if (viewers != (role == "viewer"))
            continue;
        std::cout << (host.empty() ? "local" : host);
        for (auto &field : {r["id"], J(role), d["version"], r["tier"], r["path"], r["source"],
                            r.get("reason", "selected")})
            std::cout << "\t" << (field.isNull() ? "-" : safe(str(field)));
        std::cout << "\n";
    }
}
} // namespace cli
