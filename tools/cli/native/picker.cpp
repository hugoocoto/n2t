#include "catalog.hpp"
#include <pwd.h>

namespace cli
{
// Parse shell quoting without performing expansion, evaluation or globbing.
Args split_options(string text)
{
    Args out;
    string word;
    char quote = 0;
    bool started = false;
    for (size_t i = 0; i < text.size(); ++i) {
        char c = text[i];
        if (!quote && isspace((unsigned char)c)) {
            if (started)
                out.push_back(word);
            word.clear();
            started = false;
            continue;
        }
        started = true;
        if (c == quote)
            quote = 0;
        else if (!quote && (c == '\'' || c == '"'))
            quote = c;
        else if (c == '\\' && quote != '\'') {
            if (++i == text.size())
                throw runtime_error("No escaped character");
            if (quote && text[i] != quote && text[i] != '\\')
                word += '\\';
            word += text[i];
        } else
            word += c;
    }
    if (quote)
        throw runtime_error("No closing quotation");
    if (started)
        out.push_back(word);
    return out;
}
static string expand_path(string path, const string &host)
{
    if (host.empty() && path[0] == '~') {
        auto slash = path.find('/');
        auto user = path.substr(1, slash - 1);
        string home = user.empty() ? env("HOME") : "";
        if (home.empty()) {
            auto entry = user.empty() ? getpwuid(getuid()) : getpwnam(user.c_str());
            if (entry)
                home = entry->pw_dir;
        }
        if (!home.empty())
            path = home + (slash == string::npos ? "" : path.substr(slash));
    }
    return path;
}
Args launch_args(string key, string path, string extra, string name, string host)
{
    if (!plugin_id(key) || reserved(key))
        throw runtime_error("Unknown picker selection");
    auto options = split_options(extra);
    Args args{key};
    if (!name.empty()) {
        args.insert(args.end(), {"--name", name});
        auto end = std::find(options.begin(), options.end(), "--");
        if (std::none_of(options.begin(), end, [](const string &arg) {
                return has({"--temporary", "--persistent", "-p"}, arg);
            }))
            args.push_back("--persistent");
    }
    if (!path.empty()) {
        path = expand_path(path, host);
        args.push_back(path[0] == '-' ? "./" + path : path);
    }
    args.insert(args.end(), options.begin(), options.end());
    return args;
}
using Groups = vector<std::pair<string, J>>;
string session_label(const J &row);
static Groups grouped(const J &rows, string host, J active)
{
    if (active.isNull())
        active = window_members(rows, host);
    if (active.isNull()) {
        J names;
        try {
            names = parse(env("N2T_TABS", "[]"));
        } catch (const exception &) {
        }
        active = arr();
        std::set<string> used;
        if (names.isArray())
            for (auto &n : names)
                if (n.isString() && used.insert(str(n)).second)
                    for (auto &row : rows)
                        if (row["name"] == n) {
                            active.append(row);
                            break;
                        }
    }
    Groups groups;
    std::set<unsigned> used;
    if (!active.empty()) {
        groups.emplace_back("This window", active);
        for (auto &r : active)
            used.insert(r["id"].asUInt());
    }
    for (auto &row : rows) {
        if (used.count(row["id"].asUInt()) || !row["persistent"].asBool())
            continue;
        J saved;
        try {
            saved = group(host, row);
        } catch (const exception &) {
            break;
        }
        J members = arr();
        for (auto &item : saved)
            for (auto &r : rows)
                if (!used.count(r["id"].asUInt()) && r["persistent"].asBool() &&
                    identity(r) == item)
                    members.append(r);
        if (members.size() > 1) {
            groups.emplace_back("Saved  ·  " + session_label(members[0]), members);
            for (auto &r : members)
                used.insert(r["id"].asUInt());
        }
    }
    J remaining = arr();
    for (auto &r : rows)
        if (!used.count(r["id"].asUInt()))
            remaining.append(r);
    if (!remaining.empty())
        groups.emplace_back(groups.empty() ? "Sessions" : "Other sessions", remaining);
    return groups;
}
Rows snapshot(const J &sessions, string host, string mode, J active, J apps)
{
    try {
        if (!sessions.isArray())
            throw runtime_error("expected sessions");
        std::set<unsigned> ids;
        for (auto &row : sessions) {
            auto id = row["id"];
            if (!id.isIntegral() || !id.isUInt() || !id.asUInt() ||
                !ids.insert(id.asUInt()).second || !row["persistent"].isBool() ||
                !printable(session_label(row)) ||
                !printable(str(row["program"])))
                throw runtime_error("invalid session");
        }
        std::map<string, string> labels;
        for (const auto &row : apps)
            if (row["descriptor"]["roles"][0] == "app")
                labels[str(row["id"])] = str(row["descriptor"]["name"]);
        auto groups =
            mode == "tree" ? grouped(sessions, host, active) : Groups{{"Running", sessions}};
        Rows rows;
        for (auto &[label, members] : groups)
            for (auto &row : members) {
                auto key = row["id"].asString(), name = session_label(row), app = str(row["program"]);
                auto title = row.get("title", "").asString();
                if (!title.empty() && name != title)
                    name += "  ·  " + title;
                bool pinned = row["persistent"].asBool();
                if (mode != "tree")
                    name += (pinned ? "  ·  ◆ " : "  ·  ") + app;
                string aliases = (pinned ? "Pinned " : "Temporary ") + app + " " + key + " " +
                                 labels[app] + " " + label;
                rows.push_back({key, name, aliases, label, app, "", ""});
            }
        auto first = rows.size();
        if (mode != "tree")
            for (const auto &r : apps) {
                auto &d = r["descriptor"];
                if (d["roles"][0] != "app")
                    continue;
                string id = str(r["id"]), prompt, chooser;
                // Labels are printable, so tabs and newlines delimit typed fields unambiguously.
                for (auto &a : d["arguments"]) {
                    string type = str(a["type"]);
                    if (prompt.empty() && host.empty() && has({"file", "dir"}, type))
                        chooser = type == "dir" ? "directory" : "file";
                    if (!prompt.empty())
                        prompt += "\n";
                    if (a["required"] == true)
                        prompt += "!";
                    prompt += type + "\t" + a.get("prompt", a["name"]).asString();
                    if (a["required"] == true)
                        prompt += " *";
                    if (a["repeatable"] == true)
                        prompt += " ...";
                    if (a.isMember("default"))
                        prompt += " (" + dump(a["default"]) + ")";
                }
                rows.push_back({"app:" + id, labels[id], "Applications " + id + " app:" + id,
                                "Applications", id, prompt, chooser});
                if (id == "term")
                    std::rotate(rows.begin() + first, rows.end() - 1, rows.end());
            }
        for (auto &row : rows)
            for (auto &field : row)
                if (field.find('\0') != string::npos)
                    throw runtime_error("invalid field");
        return rows;
    } catch (const exception &) {
        throw runtime_error("Invalid session list");
    }
}
string encode(const Rows &rows)
{
    string data;
    for (auto &row : rows)
        for (auto &field : row)
            data += field + '\0';
    return data;
}
Args selection(string data, const Rows &rows)
{
    if (data.empty())
        return {};
    Args fields;
    for (size_t pos = 0; pos < data.size();) {
        size_t end = data.find('\0', pos);
        if (end == string::npos)
            throw runtime_error("Invalid picker response");
        fields.push_back(data.substr(pos, end - pos));
        pos = end + 1;
    }
    if (fields.size() < 5)
        throw runtime_error("Invalid picker response");
    auto action = fields[0], key = fields[1];
    bool empty = fields.size() == 5 && fields[2].empty() && fields[3].empty() && fields[4].empty();
    bool valid;
    if (action == "refresh")
        valid = key.empty() && empty;
    else if (auto row = std::find_if(rows.begin(), rows.end(), [&](auto &r) { return r[0] == key; });
             row == rows.end())
        throw runtime_error("Unknown picker selection");
    else if (key.rfind("app:", 0) == 0)
        valid = action == "accept" &&
                (fields[3].empty() || std::any_of(row, rows.end(), [&](auto &r) {
                    return r[0] == key && !r[5].empty();
                }));
    else
        valid = has({"accept", "toggle", "stop"}, action) && empty;
    if (!valid)
        throw runtime_error("Invalid picker action");
    return fields;
}
Rows folder_rows(Call call, const J &cfg)
{
    auto result = call("folders", obj({{"roots", cfg["folder_roots"]}}));
    const auto &folders = result["folders"];
    if (!folders.isArray())
        throw runtime_error("Invalid folder list");
    Rows rows;
    std::set<string> paths;
    for (auto &folder : folders) {
        auto path = str(folder["path"]), label = str(folder["label"]);
        if (!fs::path(path).is_absolute() || label.empty() || !paths.insert(path).second ||
            !printable(path) || !printable(label))
            throw runtime_error("Invalid folder entry");
        rows.push_back({path, label, "", "Folders", "", "", ""});
    }
    return rows;
}
bool execute_selection(const Args &fields, Call call, string host, string mode, string prefix,
                       const J &cfg, Viewer view, J apps)
{
    auto action = fields[0], key = fields[1];
    if (action == "refresh")
        return false;
    if (mode == "folders") {
        if (action != "accept")
            throw runtime_error("Invalid folder picker action");
        return Options({"term", "--cwd", key}, apps, call)
                   .execute(
                       [&](string op, J kw) {
                           if (op == "launch")
                               kw["folder"] = key;
                           return call(op, kw);
                       },
                       host, prefix, cfg, view) == 0;
    }
    Args args;
    if (key.rfind("app:", 0) == 0) {
        auto id = key.substr(4);
        auto d = application(apps, id)["descriptor"];
        args = launch_args(id, fields[3], fields[4], trim(fields[2]), host);
        Args values, positionals;
        bool literal = false;
        if (fields.size() > 5) {
            if (fields.size() != 5 + d["arguments"].size() || !fields[3].empty())
                throw runtime_error("invalid picker form");
            size_t i = 5;
            bool gap = false;
            for (auto &a : d["arguments"]) {
                string v = fields[i++], name = str(a["name"]), type = str(a["type"]);
                if (v.empty() && a["option"] != true && a.isMember("default"))
                    v = a["default"].asString();
                if (v.empty()) {
                    if (a["positional"] == true)
                        gap = true;
                    continue;
                }
                if (has({"file", "dir"}, type))
                    v = expand_path(std::move(v), host);
                if (a["option"] == true && a["positional"] != true)
                    values.push_back("--" + name + (type == "boolean" ? "" : "=" + v));
                else {
                    if (gap)
                        throw runtime_error("missing earlier positional field");
                    if (v[0] == '-' && has({"file", "dir"}, type))
                        v = "./" + v;
                    if (v[0] == '-')
                        literal = true;
                    positionals.push_back(v);
                }
            }
        }
        if (literal) {
            if (!has(args, "--"))
                args.push_back("--");
            args.insert(args.end(), positionals.begin(), positionals.end());
        } else
            values.insert(values.end(), positionals.begin(), positionals.end());
        args.insert(args.begin() + 1, values.begin(), values.end());
    } else
        args = {action == "accept" ? "attach" : action, key};
    Options opts(args, apps, call);
    if (opts.flags.isMember("host"))
        throw runtime_error("the picker host cannot be changed by launch options");
    if (opts.execute(call, host, prefix, cfg, view))
        throw runtime_error("Command failed");
    return action == "accept" && !opts.flags.isMember("help");
}
} // namespace cli
