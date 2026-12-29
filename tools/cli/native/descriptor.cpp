#include "catalog.hpp"
#include "n2t_proto.h"
#include <charconv>

namespace cli
{
bool plugin_id(const string &s)
{
    return !s.empty() && s.size() <= 63 && s[0] >= 'a' && s[0] <= 'z' &&
           s.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789_-") == string::npos;
}
bool reserved(const string &id)
{
    return has({"server", "gui", "list", "attach", "detach", "stop", "pin", "unpin", "toggle",
                "rename", "connect", "picker", "help", "version", "plugins", "shutdown", "continue",
                "bridge", "raw", "config", "capabilities", "capture", "wait", "run", "events"},
               id);
}

static void require(bool ok, string error = "invalid descriptor")
{
    if (!ok)
        throw runtime_error(error);
}
static void fields(const J &v, const Args &keys)
{
    require(v.isObject());
    for (auto &k : v.getMemberNames())
        require(has(keys, k) && !v[k].isNull(), "invalid field " + (printable(k) ? k : "?"));
}
static string label(const J &v)
{
    auto s = str(v);
    require(!s.empty() && printable(s), "invalid label");
    return s;
}
static Args names(const J &values)
{
    require(values.isArray());
    std::set<string> seen;
    Args result;
    for (auto &v : values) {
        auto s = label(v);
        require(seen.insert(s).second, "duplicate name");
        result.push_back(s);
    }
    return result;
}
static unsigned minor_version(const J &v)
{
    auto s = str(v);
    unsigned short major, minor;
    auto end = s.data() + s.size();
    auto a = std::from_chars(s.data(), end, major);
    require(a.ec == std::errc{} && a.ptr != end && *a.ptr == '.' && major == N2T_VERSION_MAJOR,
            "incompatible protocol");
    auto b = std::from_chars(a.ptr + 1, end, minor);
    require(b.ec == std::errc{} && b.ptr == end, "invalid protocol");
    return minor;
}
static bool flag(const J &v, const char *key)
{
    auto value = v.get(key, false);
    require(value.isBool());
    return value.asBool();
}
static const Args options = {"host",       "prefix",    "help",        "name",      "timeout",
                             "persistent", "temporary", "detach",      "read-only", "continue",
                             "connect",    "session",   "n2t-describe"};
void validate_descriptor(const J &d, const string &id)
{
    fields(d, {"schema_version", "id", "name", "description", "version", "roles", "provides",
               "protocol_version", "min_protocol", "capabilities", "arguments",
               "default_persistent", "commands", "required_env"});
    require(d["schema_version"] == 1 && d["id"] == id && plugin_id(id) && !reserved(id),
            "invalid schema or ID");
    for (auto k : {"name", "description", "version"})
        label(d[k]);
    auto roles = names(d["roles"]);
    require(roles.size() == 1 && has({"app", "desktop", "viewer"}, roles.front()), "invalid role");
    bool app = roles[0] == "app", desktop = roles[0] == "desktop";
    require(desktop == d.isMember("provides"));
    if (desktop) {
        auto slots = names(d["provides"]);
        require(!slots.empty());
        for (auto &s : slots)
            require(has({"picker", "overview", "tabs", "layout", "commands"}, s));
    }
    require(app ? d["default_persistent"].isBool() : !d.isMember("default_persistent"));
    require(minor_version(d["min_protocol"]) <=
                std::min<unsigned>(minor_version(d["protocol_version"]), N2T_VERSION_MINOR),
            "incompatible protocol");
    const auto &caps = d["capabilities"];
    fields(caps, {"required", "optional"});
    auto optional = names(caps["optional"]);
    for (auto &cap : names(caps["required"])) {
        require(!has(optional, cap));
        require(has({"DRAW_LIST", "RASTER_TILE", "LZ4", "ZSTD", "SHM", "COMPOSE", "SHARING",
                     "PUBSUB", "POINTER_SOURCE"},
                    cap) ||
                    (roles[0] == "viewer" && has({"REMOTE_REPLAY", "DRAW_ZSTD"}, cap)),
                "unsupported required capability " + cap);
    }
    for (auto &key : names(d.get("required_env", arr())))
        require(!isdigit((unsigned char)key[0]) &&
                    key.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZ_0123456789") == string::npos,
                "invalid environment name");
    std::set<string> ids;
    auto commands = d.get("commands", arr());
    require(commands.isArray());
    for (auto &cmd : commands) {
        fields(cmd, {"id", "description", "context", "shortcuts"});
        auto key = str(cmd["id"]);
        require(plugin_id(key) && ids.insert(key).second);
        label(cmd["description"]);
        label(cmd["context"]);
        names(cmd["shortcuts"]);
    }
    ids.clear();
    require(d["arguments"].isArray() && (app || d["arguments"].empty()));
    bool optional_pos = false, repeated = false;
    for (auto &arg : d["arguments"]) {
        fields(arg, {"name", "type", "required", "option", "positional", "repeatable", "prompt",
                     "default"});
        string key = str(arg["name"]), type = str(arg["type"]);
        require(plugin_id(key) && !has(options, key) && ids.insert(key).second,
                "invalid argument name");
        require(has({"file", "dir", "url", "integer", "string", "boolean"}, type) &&
                arg["required"].isBool());
        bool pos = flag(arg, "positional"), opt = flag(arg, "option"),
             repeat = flag(arg, "repeatable"), required = arg["required"].asBool();
        require(pos || opt);
        if (pos) {
            require(!repeated && !(opt && repeat) && !(optional_pos && required));
            repeated = repeat;
            optional_pos = !required;
        }
        if (type == "boolean")
            require(!pos && !required && !repeat);
        if (arg.isMember("prompt"))
            label(arg["prompt"]);
        if (arg.isMember("default")) {
            auto &v = arg["default"];
            require(!required && !repeat && type != "boolean");
            if (type == "integer")
                require(v.type() != Json::realValue && v.isInt64());
            else
                require(!str(v).empty() || type == "string");
        }
    }
}

string usage(const J &d)
{
    string result = str(d["id"]);
    for (auto &a : d["arguments"]) {
        auto name = str(a["name"]), upper = name;
        for (char &c : upper)
            c = toupper((unsigned char)c);
        string syntax;
        if (flag(a, "positional"))
            syntax = upper;
        if (flag(a, "option")) {
            if (!syntax.empty())
                syntax += " | ";
            syntax += "--" + name;
            if (a["type"] != "boolean")
                syntax += " " + upper;
        }
        if (flag(a, "repeatable"))
            syntax += " ...";
        result += flag(a, "required") ? " " + syntax : " [" + syntax + "]";
    }
    return result;
}

// Both CLI input and manager recipes go through this binder. Only the CLI accepts core options.
J arguments(const J &d, const Args &tokens, const J &cfg, J *core, size_t *command)
{
    std::map<string, const J *> opts;
    std::map<string, Args> values;
    Args positional;
    for (auto &a : d["arguments"])
        if (flag(a, "option"))
            opts[str(a["name"])] = &a;
    bool literal = false;
    auto id = str(d["id"]);
    bool bridge = has({"wl", "x11"}, id);
    // A run recipe carries literal argv after the separator, including empty arguments.
    if (!core && id == "term" && tokens.size() > 1 && tokens.front() == "--") {
        J out = arguments(d, {}, cfg);
        for (auto &token : tokens)
            out.append(token);
        return out;
    }
    bool shortcut = command && !bridge;
    for (size_t i = 0; i < tokens.size(); ++i) {
        auto token = tokens[i];
        if (shortcut && !has({"-p", "--persistent", "--temporary", "--detach", "--read-only",
                              "--name", "--prefix", "--timeout"}, token.substr(0, token.find('=')))) {
            *command = i;
            break;
        }
        if (literal || token.size() < 2 || token[0] != '-') {
            positional.push_back(token);
            if (bridge) {
                if (!literal && command)
                    *command = i;
                literal = true;
            }
            continue;
        }
        if (token == "--") {
            literal = true;
            continue;
        }
        if (bridge && token == "--command") {
            literal = true;
            continue;
        }
        if (core && token == "-p")
            token = "--persistent";
        if (core && (token == "--help" || token == "-h")) {
            (*core)["help"] = true;
            return arr();
        }
        require(token.rfind("--", 0) == 0, "unknown option " + token);
        auto eq = token.find('=');
        string key = token.substr(2, eq - 2);
        auto a = opts[key];
        bool toggle = a ? (*a)["type"] == "boolean"
                        : has({"persistent", "temporary", "detach", "read-only"}, key);
        require(a || (core && (toggle || has({"prefix", "name", "timeout"}, key))),
                "unknown option --" + key);
        string v;
        if (toggle)
            require(eq == string::npos, "unexpected value for --" + key);
        else if (eq != string::npos)
            v = token.substr(eq + 1);
        else {
            require(++i < tokens.size() && (tokens[i].size() < 2 || tokens[i][0] != '-' ||
                                            isdigit((unsigned char)tokens[i][1])),
                    "--" + key + " requires a value");
            v = tokens[i];
        }
        if (a) {
            require(values[key].empty() || flag(*a, "repeatable"), "duplicate --" + key);
            values[key].push_back(v);
        } else {
            require(!core->isMember(key), "duplicate --" + key);
            (*core)[key] = toggle ? J(true) : J(v);
        }
    }
    size_t index = 0;
    J out = arr();
    Args tail;
    bool terminate = false, gap = false;
    for (auto &a : d["arguments"]) {
        auto key = str(a["name"]), type = str(a["type"]);
        auto &vs = values[key];
        bool opt = flag(a, "option");
        // Rendered aliases already occupy an option slot in a manager recipe.
        if (flag(a, "positional") && index < positional.size() && (core || !opt || vs.empty())) {
            require(vs.empty(), "use either positional " + key + " or --" + key);
            do
                vs.push_back(positional[index++]);
            while (flag(a, "repeatable") && index < positional.size());
        }
        if (vs.empty() && opt &&
            ((id == "term" && key != "shell") || (id == "nvim" && has({"cell-w", "cell-h"}, key)))) {
            auto setting = "term." + key;
            std::replace(setting.begin(), setting.end(), '-', '_');
            if (cfg.isMember(setting))
                vs.push_back(str(cfg[setting]));
        }
        if (vs.empty() && a.isMember("default"))
            vs.push_back(a["default"].asString());
        require(!vs.empty() || !flag(a, "required"), "missing required " + key);
        if (!opt) {
            require(!gap || vs.empty(), "missing earlier positional field");
            gap = vs.empty();
        }
        for (auto v : vs) {
            if (type == "integer") {
                int64_t n;
                auto end = v.data() + v.size();
                auto start =
                    v.data() + (v[0] == '+' && v.size() > 1 && isdigit((unsigned char)v[1]));
                auto r = std::from_chars(start, end, n);
                require(r.ec == std::errc{} && r.ptr == end, "invalid integer for " + key);
            }
            if (has({"dir", "file", "url"}, type))
                require(!v.empty(), "empty " + key);
            if (opt) {
                if (v[0] == '-')
                    out.append("--" + key + "=" + v);
                else {
                    out.append("--" + key);
                    if (type != "boolean")
                        out.append(v);
                }
            } else {
                if (v[0] == '-') {
                    if (has({"file", "dir"}, type))
                        v = "./" + v;
                    else
                        terminate = true;
                }
                tail.push_back(v);
            }
        }
    }
    require(index == positional.size(), "unexpected positional argument");
    if (terminate || (bridge && (!core || command)))
        out.append("--");
    for (auto &s : tail)
        out.append(s);
    return out;
}
} // namespace cli
