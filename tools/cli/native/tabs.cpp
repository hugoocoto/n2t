#include "management.hpp"
#include "n2t_tmp_internal.h"
#include <utf8proc/utf8proc.h>
#include <fstream>

namespace cli
{
static constexpr size_t packet_limit = 4096;
static constexpr size_t action_limit = 16384;
static volatile sig_atomic_t viewer_pid = 0;
static string wire(const J &row)
{
    return str(row.get("wire_name", row["name"]));
}
static bool needs_id(const J &row, const string &name)
{
    return row["program"] == "raw" && row["managed"] != true &&
           (name.empty() || name.size() > 1800 || !printable(name));
}
string session_label(const J &row)
{
    auto name = str(row["name"]);
    return needs_id(row, name) ? "#" + row["id"].asString() : name;
}
static string selector(const J &row)
{
    auto address = wire(row);
    return needs_id(row, address) ? row["id"].asString() : address;
}
J identity(const J &row)
{
    // Use the signed representation also produced by jsoncpp for small positive IDs.
    return arr({Json::Int64(row["id"].asUInt()), row["managed"] == true ? "" : wire(row),
                row["program"], row["launch_id"]});
}
static bool ascii_field(const string &s)
{
    return !s.empty() && std::all_of(s.begin(), s.end(), [](unsigned char c) {
        return c >= 32 && c < 127;
    });
}
string validate_session_identity(const J &row)
{
    const auto &id = row["id"];
    if (!id.isUInt() || id.type() == Json::realValue || !id.asUInt() ||
        !row["persistent"].isBool() || !row.get("managed", false).isBool() ||
        !ascii_field(str(row["program"])))
        throw runtime_error("invalid session identity");
    bool raw = row["program"] == "raw" && row["managed"] != true;
    // Legacy raw sessions have only a wire name and session ID.
    if (raw && (row["launch_id"].isNull() || row["launch_id"] == ""))
        return "";
    auto launch = str(row["launch_id"]);
    // Legacy managers generate arbitrary 16-byte IDs. Managed rooms use UUIDv4.
    if (!hex_id(launch, 32) ||
        (row["managed"] == true && (launch[12] != '4' || !std::strchr("89ab", launch[16]))))
        throw runtime_error("invalid launch identity");
    return launch;
}
static string session_launch(const J &row)
{
    auto launch = validate_session_identity(row);
    auto name = str(row["name"]), address = wire(row);
    bool raw = row["program"] == "raw" && row["managed"] != true;
    if (!raw && (name.empty() || address.empty() || !printable(name) || !printable(address)))
        throw runtime_error("invalid session name");
    return launch;
}
void validate(const J &row)
{
    session_launch(row);
    size_t n = 0;
    for (auto &s : {selector(row), session_label(row), str(row["program"])}) {
        n += s.size();
        if (s.size() > 1800 || n > packet_limit - 288 || !printable(s))
            throw runtime_error("invalid tab fields");
    }
}
static bool same_session(const J &row, const J &old)
{
    return (row["managed"] == true) == (old["managed"] == true) && identity(row) == identity(old);
}
static void validate_tab(const J &tab)
{
    validate(tab["session"]);
    if (tab["session"]["managed"] == true &&
        (tab["_managed"] != true || !hex_id(str(tab["token"]), 48) || !tab["read_only"].isBool()))
        throw runtime_error("invalid managed viewer lease");
}
static bool contains(const J &list, const J &v)
{
    return std::find(list.begin(), list.end(), v) != list.end();
}
static J identities(const J &members)
{
    auto ids = arr();
    for (auto &r : members)
        ids.append(identity(r));
    return ids;
}
J Tabs::members() const
{
    auto rows = arr();
    for (auto &t : tabs)
        rows.append(t["session"]);
    return rows;
}
string Tabs::effective_prefix() const
{
    return tabs.empty() ? prefix : str(tabs[index].get("prefix", prefix));
}
bool Tabs::read_only(size_t pos) const
{
    return readonly || (pos < tabs.size() && tabs[pos].get("read_only", false) == true);
}
bool Tabs::can_modify(const J &row) const
{
    if (read_only(index))
        return false;
    for (size_t i = 0; i < tabs.size(); ++i)
        if (identity(tabs[i]["session"]) == identity(row))
            return !read_only(i);
    return true;
}
J Tabs::history() const
{
    return obj({{"context", host}, {"prefix", effective_prefix()}, {"read_only", read_only(index)}});
}
void Tabs::publish_window(string path)
{
    try {
        publish(path + ".json", arr({host, identities(members())}));
    } catch (const exception &e) {
        warn(string("cannot publish tabs: ") + e.what());
    }
}
J window_members(const J &rows, string host)
{
    auto path = env("N2T_TAB_SOCKET");
    if (path.empty())
        return {};
    try {
        if (!is_private(fs::path(path).parent_path()))
            return arr();
        struct stat st{};
        check(lstat(path.c_str(), &st));
        if (!S_ISSOCK(st.st_mode))
            return arr();
        auto info = read_private(path + ".json", limit);
        if (!info.isArray() || info.size() != 2 || info[0] != host || !info[1].isArray())
            return arr();
        J out = arr();
        std::set<unsigned> used;
        for (auto &id : info[1])
            for (auto &r : rows)
                if (identity(r) == id && used.insert(r["id"].asUInt()).second)
                    out.append(r);
        return out;
    } catch (const std::system_error &e) {
        if (e.code().value() == ENOENT)
            return {};
    } catch (const exception &) {
    }
    return arr();
}
J group(string host, const J &row, J save)
{
    auto path = directory("tabs") + "/" + digest(host);
    auto lock = lock_file(path + ".lock");
    J groups;
    try {
        groups = read_private(path, 16 * limit);
    } catch (const std::system_error &e) {
        if (e.code().value() != ENOENT)
            throw;
    } catch (const runtime_error &) {
    }
    J kept = arr(), valid = arr();
    for (auto &item : save)
        if (item[3].isString() && !item[3].asString().empty())
            valid.append(item);
    J found = arr();
    if (groups.isArray())
        for (auto &g : groups) {
            if (!g.isArray() || !std::all_of(g.begin(), g.end(), [&](auto &i) {
                    return i.isArray() && i.size() == 4 && i[0].isUInt() && i[3].isString() &&
                           !i[3].asString().empty();
                }))
                continue;
            if (save.isNull()) {
                if (contains(g, identity(row))) found = g;
                continue;
            }
            J rest = arr();
            for (auto &item : g)
                if (!contains(valid, item))
                    rest.append(item);
            if (rest.size() > 1)
                kept.append(rest);
        }
    if (save.isNull())
        return found;
    if (valid.size() > 1)
        kept.append(valid);
    J latest = arr();
    for (unsigned i = kept.size() > 128 ? kept.size() - 128 : 0; i < kept.size(); ++i)
        latest.append(kept[i]);
    publish(path, latest);
    return {};
}

static bool lease_lost(const J &tab)
{
    if (tab.get("_ssh_lease", 0) != 1)
        return false;
    auto lease = leases.find(str(tab["token"]));
    return lease == leases.end() || lease->second < 0 || readable(lease->second);
}

// A transferred tab carries its lease descriptor. Keep the sender's copy
// until the recipient acknowledges ownership, even for a duplicate tab.
bool transfer(string path, string host, J result)
{
    try {
        if (!is_private(fs::path(path).parent_path()))
            return false;
        auto peer = connect_to(path, SOCK_STREAM, 5);
        auto data = dump(arr({host, result})) + "\n";
        auto token = str(result["token"]);
        auto it = leases.find(token);
        if (it == leases.end() || it->second < 0)
            send_data(peer, data);
        else {
            alignas(cmsghdr) char control[CMSG_SPACE(sizeof(int))]{};
            iovec io{data.data(), data.size()};
            msghdr msg{};
            msg.msg_iov = &io;
            msg.msg_iovlen = 1;
            msg.msg_control = control;
            msg.msg_controllen = sizeof control;
            auto c = CMSG_FIRSTHDR(&msg);
            c->cmsg_level = SOL_SOCKET;
            c->cmsg_type = SCM_RIGHTS;
            c->cmsg_len = CMSG_LEN(sizeof(int));
            memcpy(CMSG_DATA(c), &it->second.fd, sizeof(int));
            auto n = check(sendmsg(peer, &msg, N2T_SEND_FLAGS));
            if (size_t(n) < data.size())
                send_data(peer, data.substr(n));
        }
        if (packet_data(peer, 8, MSG_WAITALL) != "accepted")
            return false;
        leases.erase(token);
        return true;
    } catch (const exception &) {
        return false;
    }
}
string Tabs::accept_tab(int peer)
{
    J tab;
    Fd lease;
    size_t pos = 0;
    try {
        timeout(peer, 1);
        const double deadline = now() + 1;
        string data(65536, 0);
        size_t used = 0, descriptors = 0;
        int flags = MSG_DONTWAIT;
#ifdef MSG_CMSG_CLOEXEC
        flags |= MSG_CMSG_CLOEXEC;
#endif
        do {
            auto left = deadline - now();
            if (left <= 0 || used == data.size())
                return "";
            if (!readable(peer, int(left * 1000) + 1))
                continue;
            // Ancillary data can accompany any fragment of a stream offer.
#ifdef __APPLE__
            // XNU installs rights before truncating control data. Allow a full control mbuf.
            alignas(cmsghdr) char control[65536];
#else
            alignas(cmsghdr) char control[CMSG_SPACE(sizeof(int))]{};
#endif
            iovec io{data.data() + used, data.size() - used};
            msghdr msg{};
            msg.msg_iov = &io;
            msg.msg_iovlen = 1;
            msg.msg_control = control;
            msg.msg_controllen = sizeof control;
            auto count = recvmsg(peer, &msg, flags);
            if (count < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK))
                continue;
            if (count < 0)
                return "";
            if (msg.msg_controllen > sizeof control) {
                msg.msg_controllen = sizeof control;
                msg.msg_flags |= MSG_CTRUNC;
            }
            for (auto c = CMSG_FIRSTHDR(&msg); c; c = CMSG_NXTHDR(&msg, c)) {
                size_t available = control + msg.msg_controllen - reinterpret_cast<char *>(c);
                size_t length = std::min<size_t>(c->cmsg_len, available);
                if (length < CMSG_LEN(0))
                    return "";
                if (c->cmsg_level == SOL_SOCKET && c->cmsg_type == SCM_RIGHTS) {
                    if ((length - CMSG_LEN(0)) % sizeof(int))
                        msg.msg_flags |= MSG_CTRUNC;
                    for (size_t n = 0; n + sizeof(int) <= length - CMSG_LEN(0); n += sizeof(int)) {
                        int fd;
                        memcpy(&fd, CMSG_DATA(c) + n, sizeof fd);
                        ++descriptors;
                        lease = Fd(fd);
                    }
                }
                if (length != c->cmsg_len)
                    return "";
            }
            if (!count || descriptors > 1 || (msg.msg_flags & (MSG_TRUNC | MSG_CTRUNC)))
                return "";
            used += count;
        } while (!used || data[used - 1] != '\n');
#ifndef MSG_CMSG_CLOEXEC
        if (lease >= 0)
            check(fcntl(lease, F_SETFD, FD_CLOEXEC));
#endif
        if (now() >= deadline)
            return "";
        data.resize(used);
        auto offer = parse(data);
        if (!offer.isArray() || offer.size() != 2)
            return "";
        tab = offer[1];
        const auto &row = tab["session"];
        validate_tab(tab);
        auto keys = tab.get("prefix", prefix);
        while (pos < tabs.size()) {
            const auto &old = tabs[pos]["session"];
            if (old["id"].asUInt() == row["id"].asUInt() ||
                (!row["launch_id"].asString().empty() && old["launch_id"] == row["launch_id"]))
                break;
            ++pos;
        }
        auto token = tab["token"].isString() ? str(tab["token"]) : "";
        bool remote_lease = tab.isMember("_ssh_lease");
        bool legacy_raw = row["program"] == "raw" && row["launch_id"].asString().empty();
        sockaddr_storage address{};
        socklen_t size = sizeof address;
        if (read_only(index) || (pos < tabs.size() && read_only(pos) && tab["read_only"] != true) ||
            offer[0] != host || token.empty() || leases.count(token) ||
            std::any_of(tabs.begin(), tabs.end(), [&](const J &t) { return t["token"] == token; }) ||
            !keys.isString() || keys.asString().size() > 7 || !ascii_field(keys.asString()) ||
            !tab.get("read_only", false).isBool() || tab["_desktop"] == true ||
            (!tab["_managed"].isNull() && !tab["_managed"].isBool()) ||
            (remote_lease && (host.empty() || tab["_ssh_lease"] != 1)) ||
            (legacy_raw && (remote_lease || tab["_managed"] == true)) ||
            ((remote_lease || (host.empty() && !legacy_raw)) && lease < 0) ||
            (lease >= 0 && (getpeername(lease, reinterpret_cast<sockaddr *>(&address), &size) ||
                            address.ss_family != AF_UNIX || readable(lease))) ||
            (pos < tabs.size() && !same_session(row, tabs[pos]["session"]))) {
            send_data(peer, "separate");
            return "";
        }
        if (now() >= deadline)
            return "";
        send_data(peer, "accepted");
        if (lease >= 0 || !host.empty())
            leases[token] = std::move(lease);
    } catch (const exception &) {
        return "";
    }
    bool change = !picker_mode.empty() || index != pos;
    auto old_prefix = effective_prefix();
    bool old_read_only = read_only(index);
    picker_mode.clear();
    index = pos;
    if (index == tabs.size())
        tabs.push_back(tab);
    else {
        auto other = tabs[index];
        if (!tab.isMember("prefix") && other.isMember("prefix"))
            tab["prefix"] = other["prefix"];
        tabs[index] = tab;
        // Withdrawing the old managed lease detaches the viewer even for the same room.
        change = change || other["_managed"] == true;
        release(other, "close");
    }
    return packet(change || old_prefix != effective_prefix() || old_read_only != read_only(index));
}
void Tabs::release(J tab, string reason, J extra)
{
    displayed.erase(str(tab["token"]));
    extra["token"] = tab["token"];
    extra["reason"] = reason;
    if (tab["_managed"] == true) {
        extra["launch_id"] = tab["session"]["launch_id"];
        extra["session_id"] = tab["session"]["id"];
    }
    if (reason == "detach" && tab.get("_ssh_lease", 0) == 1)
        extra["_confirm_detach"] = true;
    try {
        call("release", extra);
    } catch (const exception &e) {
        warn(string("release failed: ") + e.what());
        leases.erase(tab["token"].asString());
    }
}
static J target(const J &row)
{
    auto args = obj({{"target", row["id"].asString()}});
    if (!row["launch_id"].isNull())
        args["launch_id"] = row["launch_id"];
    return args;
}
void Tabs::restore()
{
    if (!current()["persistent"].asBool())
        return;
    auto saved = group(host, current());
    if (saved.empty())
        return;
    auto live = call("list", obj())["sessions"];
    auto anchor = identity(current());
    for (auto &item : saved)
        for (auto &row : live) {
            if (!row["persistent"].asBool() || identity(row) != item ||
                contains(identities(members()), item))
                continue;
            try {
                validate(row);
                auto args = target(row);
                args["read_only"] = read_only(index);
                auto tab = call("attach", args);
                try {
                    validate_tab(tab);
                    auto &r = tab["session"];
                    if (!same_session(r, row) || !r["persistent"].asBool() || r["name"] != row["name"])
                        throw runtime_error("session was replaced");
                    tabs.push_back(tab);
                } catch (...) {
                    release(tab, "lost");
                    throw;
                }
            } catch (const exception &e) {
                warn("cannot restore tab " + to_string(row["id"].asUInt()) + ": " + e.what());
            }
        }
    auto rank = [&](const J &t) {
        return std::distance(saved.begin(),
                             std::find(saved.begin(), saved.end(), identity(t["session"])));
    };
    std::sort(tabs.begin(), tabs.end(), [&](auto &a, auto &b) { return rank(a) < rank(b); });
    for (size_t i = 0; i < tabs.size(); ++i)
        if (identity(tabs[i]["session"]) == anchor)
            index = i;
}
static void validate_sessions(const J &rows, const vector<J> &tabs)
{
    if (!rows.isArray())
        throw runtime_error("invalid session list");
    std::set<unsigned> ids;
    std::map<string, const J *> launches;
    for (const auto &row : rows) {
        auto launch = session_launch(row);
        if (!ids.insert(row["id"].asUInt()).second ||
            (!launch.empty() && !launches.emplace(launch, &row).second))
            throw runtime_error("invalid session identity");
    }
    for (const auto &tab : tabs) {
        const auto &old = tab["session"];
        auto it = launches.find(old["launch_id"].asString());
        if (it == launches.end())
            continue;
        const auto &row = *it->second;
        if (!same_session(row, old))
            throw runtime_error("inconsistent launch identity");
    }
}
bool Tabs::refresh()
{
    return refresh(call("list", host.empty() ? obj() : obj({{"_resume", true}}))["sessions"]);
}
bool Tabs::refresh(const J &rows)
{
    validate_sessions(rows, tabs);
    if (tabs.empty())
        return false;
    auto token = tabs.at(index)["token"];
    vector<J> kept;
    vector<std::pair<size_t, bool>> removed;
    for (size_t i = 0; i < tabs.size(); ++i) {
        const auto &old = tabs[i]["session"];
        auto r = std::find_if(rows.begin(), rows.end(),
                              [&](auto &row) { return identity(row) == identity(old); });
        bool lost = lease_lost(tabs[i]);
        if (r != rows.end() && !lost) {
            validate(*r);
            kept.push_back(tabs[i]);
            kept.back()["session"] = *r;
        } else
            removed.emplace_back(i, lost);
    }
    for (auto [i, lost] : removed) {
        if (lost)
            warn("SSH viewer lease ended for " + session_label(tabs[i]["session"]));
        release(tabs[i], lost ? "lost" : "close");
    }
    tabs.swap(kept);
    for (size_t i = 0; i < tabs.size(); ++i)
        if (tabs[i]["token"] == token) {
            index = i;
            return true;
        }
    index = tabs.empty() ? 0 : std::min(index, tabs.size() - 1);
    return false;
}
static string short_name(string name, size_t byte_limit)
{
    auto bytes = reinterpret_cast<const utf8proc_uint8_t *>(name.data());
    utf8proc_int32_t previous = 0, state = 0;
    size_t cluster = 0;
    int cells = 0, width = 0;
    for (size_t i = 0; i < name.size();) {
        utf8proc_int32_t cp;
        auto n = utf8proc_iterate(bytes + i, name.size() - i, &cp);
        if (n <= 0)
            throw runtime_error("invalid UTF-8 session name");
        if (!i || utf8proc_grapheme_break_stateful(previous, cp, &state)) {
            cells += width;
            cluster = i;
            width = 1;
        }
        // Keep emoji presentation, keycaps and flag pairs together in two cells.
        if (utf8proc_charwidth(cp) == 2 || (i != cluster && (cp == 0xfe0f || cp == 0x20e3 ||
                                                            (cp >= 0x1f1e6 && cp <= 0x1f1ff))))
            width = 2;
        if (cells + width > 64 || i + n > byte_limit)
            return name.substr(0, cluster);
        previous = cp;
        i += n;
    }
    return name;
}
J preview_rows(const J &rows, const J &members)
{
    auto active = identities(members);
    auto pending = arr();
    for (auto &row : rows)
        if (row["managed"] == true && !contains(active, identity(row)))
            pending.append(obj({{"id", row["id"]}, {"launch_id", row["launch_id"]}}));
    return pending;
}
void Tabs::present()
{
    auto tokens = arr();
    for (auto &tab : tabs)
        if (tab["_managed"] == true && !displayed.count(str(tab["token"])))
            tokens.append(tab["token"]);
    auto pending = picker_mode == "tree" ? preview_rows(tree, members()) : arr();
    if (!window.empty() && tokens.empty() && pending == previews)
        return;
    auto reply = call("present", obj({{"window", window}, {"tokens", tokens}, {"previews", pending}}));
    previews = std::move(pending);
    window = reply["window"].asString();
    for (auto &token : tokens)
        displayed.insert(str(token));
}
string Tabs::packet(bool switching)
{
    if (!window.empty())
        present();
    if (tabs.empty() && picker_mode.empty())
        return "quit";
    string out = "label\t";
    if (!picker_mode.empty())
        out = picker_mode + "\t";
    else if (switching) {
        auto &row = current();
        out = "switch\t" + row["id"].asString() + "\t" +
              session_label(row) + "\t" + str(row["program"]) + "\t" +
              (read_only(index) ? "1\t" : "0\t") + effective_prefix() + "\t";
    }
    Args labels;
    size_t active = index;
    for (auto &t : tabs) {
        string number = to_string(labels.size() + 1) + " ";
        string pin = t["session"]["persistent"] == true ? " ◆" : "";
        size_t budget = packet_limit;
        if (labels.size() == active && picker_mode.empty())
            budget -= out.size() + number.size() + pin.size() + 2; // Active label delimiters.
        auto name = session_label(t["session"]);
        labels.push_back(number + short_name(name, budget) + pin);
    }
    if (!picker_mode.empty()) {
        active = labels.size();
        string title = picker_mode == "tree"      ? "Overview"
                       : picker_mode == "running" ? "Running"
                       : picker_mode == "folders" ? "Folders"
                                                   : "All";
        if (labels.empty()) {
            title = host.empty() ? "Local" : "Remote";
            title += picker_mode == "folders" ? " folders" : " sessions";
            if (!host.empty())
                title += " · " + host;
            if (picker_mode == "tree")
                title += " · Overview";
        } else
            title = to_string(active + 1) + " " + title;
        labels.push_back(title);
    }
    labels[active] = "\t" + labels[active] + "\t";
    size_t first = 0, last = labels.size(), total = out.size() + 3 * (last - 1);
    for (auto &label : labels)
        total += label.size();
    while (total > packet_limit && last - first > 1)
        total -= labels[first < active ? first++ : --last].size() + 3;
    for (auto i = first; i < last; i++) {
        if (i > first)
            out += " | ";
        out += labels[i];
    }
    return out;
}
static bool digit(string s)
{
    return s.size() == 1 && s[0] >= '1' && s[0] <= '9';
}
string Tabs::show_picker(string mode, J rows, string focus)
{
    if (mode == "folders") {
        picker_apps = J();
        picker_rows = folder_rows(call, cfg);
    } else {
        if (rows.isNull())
            rows = call("list", obj())["sessions"];
        if (mode == "tree" && !loose_order.empty()) {
            J ordered = arr();
            for (auto &id : loose_order)
                for (auto &row : rows)
                    if (identity(row) == id)
                        ordered.append(row);
            for (auto &row : rows)
                if (!contains(loose_order, identity(row)))
                    ordered.append(row);
            rows = ordered;
        }
        picker_apps = arr();
        if (mode == "all") {
            try {
                picker_apps = catalog(call);
            } catch (const exception &e) {
                warn(string("Applications unavailable: ") + e.what());
            }
        }
        picker_rows = snapshot(rows, host, mode, members(), picker_apps);
    }
    tree = mode == "folders" ? J() : rows;
    if (mode == "tree") {
        // Overview reuses the unused prompt and chooser columns for focus and permissions.
        const auto active = !focus.empty() ? focus : tabs.empty() ? "" : current()["id"].asString();
        for (auto &row : picker_rows)
            if (row[0] == active) row[5] = "focused";
        for (const auto &tab : tabs) {
            if (tab.get("read_only", false) != true) continue;
            const auto key = tab["session"]["id"].asString();
            for (auto &row : picker_rows)
                if (row[0] == key) row[6] = "read-only";
        }
    }
    tree_data = encode(picker_rows);
    picker_mode = mode;
    return packet(false);
}
string Tabs::close_picker()
{
    picker_mode.clear();
    picker_rows.clear();
    tree = J();
    if (tabs.empty())
        return "quit";
    return packet(true);
}
static J pin_session(const Call &call, const J &row)
{
    auto pinned = call("pin", target(row))["session"];
    validate(pinned);
    if (identity(pinned) != identity(row) || pinned["persistent"] != true)
        throw runtime_error("could not pin session");
    return pinned;
}

void Tabs::detach_tab(size_t pos, J saved)
{
    auto &row = tabs.at(pos)["session"];
    if (read_only(pos) || read_only(index) || row["launch_id"].asString().empty())
        throw runtime_error("cannot detach this tab");
    // Confirm persistence before relinquishing the only viewer, including over SSH.
    row = pin_session(call, row);
    group(host, row, saved.isNull() ? arr({identity(row)}) : saved);
    release(tabs[pos], "detach", pos == index ? history() : obj());
    tabs.erase(tabs.begin() + pos);
    if (index && (index > pos || index == tabs.size())) --index;
}

// Use the displayed row order, but check every affected launch against the live list.
void Tabs::move_tab(const J &rows, const string &action, const string &key)
{
    vector<Args> groups;
    string label;
    size_t from = picker_rows.size(), col = 0;
    for (auto &item : picker_rows) {
        if (item[3] != label) {
            label = item[3];
            groups.emplace_back();
        }
        if (item[0] == key) {
            from = groups.size() - 1;
            col = groups.back().size();
        }
        groups.back().push_back(item[0]);
    }
    auto live = [&](const string &id, bool loose = false) -> const J & {
        for (auto &old : tree)
            if (old["id"].asString() == id)
                for (auto &row : rows)
                    if (identity(old) == identity(row) &&
                        (loose || (!row["launch_id"].asString().empty() && can_modify(row))))
                        return row;
        throw runtime_error("session unavailable");
    };
    auto &row = live(key);
    if (from >= groups.size()) return;
    bool window = picker_rows.front()[3] == "This window";
    bool attached = window && from == 0;
    if (window) {
        if (groups[0].size() != tabs.size()) return;
        for (size_t i = 0; i < tabs.size(); ++i)
            if (tabs[i]["session"]["id"].asString() != groups[0][i]) return;
    }
    if (action == "detach" || (attached && action == "down" && groups.size() == 1)) {
        if (attached && (action == "detach" || tabs.size() > 1)) detach_tab(col);
        return;
    }
    size_t to = from + (action == "up" ? -1 : action == "down" ? 1 : 0);
    if (to >= groups.size()) return;
    auto &dest = groups[to];
    size_t pos = std::min(col, dest.size());
    if (action == "left" || action == "right") {
        pos = col + (action == "left" ? -1 : 1);
        if (pos >= dest.size()) return;
        std::swap(dest[pos], dest[col]);
    } else {
        dest.insert(dest.begin() + pos, key);
    }
    if (window && to == 0) {
        if (attached) {
            std::swap(tabs[pos], tabs[col]);
            if (index == col) index = pos;
            else if (index == pos) index = col;
        } else {
            auto args = target(row);
            args["read_only"] = read_only(index);
            auto tab = call("attach", args);
            try {
                validate_tab(tab);
                if (identity(tab["session"]) != identity(row) || lease_lost(tab))
                    throw runtime_error("session was replaced");
                group(host, row, arr({identity(row)}));
                tabs.insert(tabs.begin() + pos, tab);
                if (index >= pos) ++index;
            } catch (...) {
                release(tab, "lost");
                throw;
            }
        }
        return;
    }
    J order = arr();
    bool loose = to + 1 == groups.size() && (label == "Sessions" || label == "Other sessions");
    for (auto &id : dest)
        order.append(identity(live(id, loose)));
    if (attached)
        detach_tab(col, loose ? J() : order);
    else if (!loose) {
        if (!row["persistent"].asBool()) pin_session(call, row);
        group(host, row, order);
    } else if (from != to)
        group(host, row, arr({identity(row)}));
    if (loose) loose_order = order;
}

string Tabs::tree_command(string data)
{
    if (data == "tree close" && tabs.empty()) return close_picker();
    if (tabs.empty() && (digit(data) || data == "next" || data == "prev")) return "";
    string key;
    try {
        auto kw = !host.empty() && picker_mode != "tree" ? obj({{"_resume", true}}) : obj();
        auto rows = call("list", kw)["sessions"];
        refresh(rows);
        if (data == "tree")
            return show_picker("tree", rows);
        if (digit(data) && size_t(data[0] - '1') < tabs.size())
            index = data[0] - '1';
        else if (!tabs.empty() && (data == "next" || data == "prev"))
            index = data == "next" ? 0 : tabs.size() - 1;
        else if (data != "tree close") {
            auto space = data.find(' ');
            string op = data.substr(0, space);
            key = space == string::npos ? "" : data.substr(space + 1);
            string name;
            if (op == "rename" && key.find(' ') != string::npos) {
                name = key.substr(key.find(' ') + 1);
                key.resize(key.find(' '));
            }
            auto old = std::find_if(tree.begin(), tree.end(),
                                    [&](auto &row) { return row["id"].asString() == key; });
            auto r = std::find_if(rows.begin(), rows.end(),
                                  [&](auto &row) {
                                      return old != tree.end() && identity(row) == identity(*old);
                                  });
            if (r != rows.end() && op == "accept") {
                auto selected = identity(*r);
                size_t i = 0;
                while (i < tabs.size() && identity(tabs[i]["session"]) != selected)
                    ++i;
                if (i == tabs.size()) {
                    validate(*r);
                    auto args = target(*r);
                    args["read_only"] = read_only(index);
                    auto tab = call("attach", args);
                    if (identity(tab["session"]) != selected ||
                        tab["session"]["name"] != (*r)["name"]) {
                        release(tab, "lost");
                        throw runtime_error("session was replaced");
                    }
                    open_selection(tab, effective_prefix(), read_only(index));
                } else {
                    index = i;
                }
            } else {
                if (r != rows.end() && !(*r)["launch_id"].asString().empty() && can_modify(*r) &&
                    has({"toggle", "stop", "rename", "left", "right", "up", "down", "detach"}, op)) {
                    if (op == "rename") {
                        auto args = target(*r);
                        args["name"] = name;
                        call(op, args);
                    } else if (op == "toggle" || op == "stop")
                        call(op, target(*r));
                    else
                        move_tab(rows, op, key);
                    rows = call("list", obj())["sessions"];
                    // A closing preview can briefly keep a stopped room listed as raw.
                    if (op == "stop")
                        for (Json::ArrayIndex i = 0; i < rows.size(); ++i)
                            if (rows[i]["id"].asString() == key && rows[i]["program"] == "raw") {
                                rows.removeIndex(i, nullptr);
                                break;
                            }
                    refresh(rows);
                }
                return show_picker("tree", rows, op == "stop" ? "" : key);
            }
        }
    } catch (const exception &e) {
        warn(string("overview: ") + e.what());
        if (picker_mode == "tree") {
            auto reply = show_picker("tree", tree, key);
            for (auto &row : picker_rows)
                if (row[0] == key) {
                    row[5] = printable(e.what()) ? e.what() : "Action failed. Press F5 to refresh.";
                    tree_data = encode(picker_rows);
                    break;
                }
            return reply;
        }
        if (!host.empty())
            return "";
    }
    return close_picker();
}
int Tabs::open_selection(J tab, string keys, bool spectator)
{
    bool first = tabs.empty();
    try {
        validate_tab(tab);
        if (lease_lost(tab))
            throw runtime_error("SSH viewer lease ended before opening the tab");
        tab["prefix"] = keys.empty() ? prefix : keys;
        tab["read_only"] = spectator || read_only(index) || tab["read_only"]==true;
        auto &row = tab["session"];
        size_t pos = 0;
        while (pos < tabs.size() && identity(tabs[pos]["session"]) != identity(row))
            ++pos;
        if (pos == tabs.size())
            tabs.push_back(tab);
        else
            release(tab, "close");
        index = pos;
    } catch (...) {
        release(tab, "lost");
        throw;
    }
    if (first) {
        try {
            restore();
        } catch (const exception &e) {
            warn(string("cannot restore tabs: ") + e.what());
        }
    }
    return 0;
}
string Tabs::picker_command(string data)
{
    auto mode = picker_mode;
    if (data == "picker close") {
        try {
            if (!tabs.empty())
                refresh();
        } catch (const exception &e) {
            warn(mode + ": " + e.what());
            // The picker stops accepting input once it submits an action.
            tree_data = encode(picker_rows);
            return packet(false);
        }
        return close_picker();
    }
    constexpr std::string_view header = "picker\t";
    if (data.compare(0, header.size(), header) != 0 || data.size() > action_limit)
        return "";
    try {
        auto fields = selection(data.substr(header.size()), picker_rows);
        if (fields.empty())
            throw runtime_error("Invalid picker response");
        auto action = fields[0], key = fields[1];
        auto row = std::find_if(tree.begin(), tree.end(),
                                [&](auto &r) { return r["id"].asString() == key; });
        if (row != tree.end() && action == "accept" &&
            std::any_of(tabs.begin(), tabs.end(), [&](const J &tab) {
                return identity(tab["session"]) == identity(*row);
            })) {
            refresh();
            for (size_t i = 0; i < tabs.size(); ++i)
                if (identity(tabs[i]["session"]) == identity(*row)) {
                    index = i;
                    return close_picker();
                }
        }
        Call selected = [&](string op, J kw) {
            if (row != tree.end() && has({"attach", "toggle", "stop"}, op))
                kw = target(*row);
            if ((op == "launch" && read_only(index)) ||
                (has({"toggle", "stop"}, op) && (row == tree.end() || !can_modify(*row))))
                throw runtime_error("session is read-only");
            if (op == "attach" && read_only(index))
                kw["read_only"] = true;
            auto result = call(op, kw);
            if (op == "attach" && row != tree.end()) {
                try {
                    validate(result["session"]);
                    if (identity(result["session"]) != identity(*row))
                        throw runtime_error("session was replaced");
                } catch (...) {
                    release(result, "lost");
                    throw;
                }
            }
            return result;
        };
        if (execute_selection(fields, selected, host, mode, effective_prefix(), cfg,
                              [&](Call, J tab, string, string keys, bool spectator) {
                                  return open_selection(tab, keys, spectator);
                              }, picker_apps))
            return close_picker();
    } catch (const exception &e) {
        warn(mode + ": " + e.what());
    }
    try {
        if (mode == "folders")
            return show_picker(mode);
        auto rows = call("list", obj())["sessions"];
        refresh(rows);
        return show_picker(mode, rows);
    } catch (const exception &e) {
        warn(mode + ": " + e.what());
        return close_picker();
    }
}
string Tabs::command(string data)
{
    // A surface can disappear after the coordinator has switched to the next tab.
    if (data.rfind("ended\t", 0) == 0) {
        if (!picker_mode.empty() || tabs.empty() || data.substr(6) != current()["id"].asString())
            return "";
        data = "ended";
    } else if (data == "ended")
        return "";
    if (data.rfind("resume\t", 0) == 0) {
        // Check the existing lease's launch without acquiring another viewer.
        if (!picker_mode.empty() || tabs.empty())
            return "gone";
        const auto &row = current();
        if (host.empty() || lease_lost(tabs[index]) ||
            data.substr(7) != row["id"].asString() ||
            row["launch_id"].asString().empty())
            return "gone";
        try {
            auto args = obj({{"_resume", true}});
            bool tracked = tabs[index].get("_ssh_lease", 0) == 1 ||
                           tabs[index].get("_managed", false) == true;
            if (tracked)
                args["_resume_lease"] = obj({{"token", tabs[index]["token"]},
                                             {"launch_id", row["launch_id"]},
                                             {"read_only", read_only(index)}});
            auto result = call("list", args);
            validate_sessions(result["sessions"], tabs);
            if (!contains(identities(result["sessions"]), identity(row)))
                return "gone";
            if (tracked && !result["leased"].isBool())
                throw runtime_error("invalid session lease status");
            return !tracked || result["leased"] == true ? "resume" : "gone";
        } catch (const exception &e) {
            warn(e.what());
            return "retry";
        }
    }
    if (data == "tree")
        return tree_command(data);
    if (has({"all", "running", "folders"}, data)) {
        try {
            auto kw = host.empty() || !picker_mode.empty() ? obj() : obj({{"_resume", true}});
            auto rows = data == "folders" ? J() : call("list", kw)["sessions"];
            if (data != "folders")
                refresh(rows);
            return show_picker(data, rows);
        } catch (const exception &e) {
            warn(data + ": " + e.what());
            return "";
        }
    }
    if (picker_mode == "tree")
        return tree_command(data);
    if (data == "picker close" || data.rfind("picker\t", 0) == 0)
        return !picker_mode.empty() ? picker_command(data) : "";
    if (!picker_mode.empty()) {
        if ((!digit(data) && data != "next" && data != "prev") || tabs.empty())
            return "";
        try {
            refresh();
        } catch (const exception &e) {
            warn(e.what());
            return "";
        }
        if (digit(data) && size_t(data[0] - '1') < tabs.size())
            index = data[0] - '1';
        else if (!tabs.empty() && (data == "next" || data == "prev"))
            index = data == "next" ? 0 : tabs.size() - 1;
        return close_picker();
    }
    if (tabs.empty())
        return "";
    auto active = [&](const string &key) {
        if (key == current()["id"].asString())
            return true;
        // Older viewers echo the wire name.
        return key == wire(current()) && std::count_if(tabs.begin(), tabs.end(), [&](const J &tab) {
            const auto &row = tab["session"];
            return key == row["id"].asString() || key == wire(row);
        }) == 1;
    };
    if (data.rfind("detach\t", 0) == 0) {
        auto row = current();
        if (read_only(index) || !active(data.substr(7)) || row["launch_id"].asString().empty())
            return "";
        try {
            detach_tab(index);
            return packet(true);
        } catch (const exception &e) {
            warn(e.what());
            return "";
        }
    }
    if (data.rfind("toggle\t", 0) == 0) {
        const auto &row = current();
        if (read_only(index) || !active(data.substr(7)) || row["launch_id"].asString().empty())
            return "";
        try {
            auto updated = call("toggle", target(row))["session"];
            validate(updated);
            current() = updated;
            return packet(false);
        } catch (const exception &e) {
            warn(e.what());
            return "";
        }
    }
    if (data.rfind("stop\t", 0) == 0) {
        if (read_only(index) || !active(data.substr(5)))
            return "";
        data = "stop";
    } else if (!has({"next", "prev", "ended"}, data) && !digit(data))
        return "";
    auto before = current();
    try {
        if ((tabs.size() > 1 || data == "stop") && !refresh())
            return packet(true);
        if (data == "stop") {
            auto kw = target(current());
            kw["launch_id"] = current()["launch_id"];
            call("stop", kw);
        }
    } catch (const exception &e) {
        warn(e.what());
        // A cached selection would bypass reconnect's launch check.
        if (data == "stop" || (!host.empty() && data != "ended"))
            return "";
    }
    if (data == "ended" || data == "stop") {
        release(tabs[index], "close");
        tabs.erase(tabs.begin() + index);
        index %= std::max(size_t(1), tabs.size());
    } else if (digit(data)) {
        if (size_t(data[0] - '1') < tabs.size())
            index = data[0] - '1';
    } else
        index = (index + (data == "next" ? 1 : tabs.size() - 1)) % tabs.size();
    return packet(tabs.empty() || before["id"] != current()["id"] ||
                   before["name"] != current()["name"]);
}

static void terminate_viewer(int)
{
    if (viewer_pid > 0)
        kill(viewer_pid, SIGTERM);
}
static void send_frame(int channel, const string &data)
{
    if (data.size() > packet_limit)
        throw runtime_error("oversized tab reply");
    uint32_t len = htole32(data.size());
    send_data(channel, string(reinterpret_cast<const char *>(&len), sizeof len) + data);
}
static void send_reply(Tabs &tabs, int channel, const string &reply)
{
    for (size_t i = 0; i < tabs.tree_data.size(); i += packet_limit - 1)
        send_frame(channel, string(1, '\0') + tabs.tree_data.substr(i, packet_limit - 1));
    tabs.tree_data.clear();
    send_frame(channel, reply);
}
static void dispatch(Tabs &tabs, int channel, int listener, string path, const string &initial)
{
    timeout(channel, 2);
    send_reply(tabs, channel, initial);
    while (!exited(viewer_pid)) {
        reap_ssh_leases();
        pollfd events[] = {{channel, POLLIN, 0}, {listener, POLLIN, 0}};
        int rc = poll(events, 2, 2000);
        if (rc < 0 && errno == EINTR)
            continue;
        check(rc);
        for (auto &event : events) {
            if (!event.revents)
                continue;
            string reply;
            if (event.fd == channel) {
                uint32_t len;
                auto header = packet_data(channel, sizeof len, MSG_WAITALL);
                if (header.size() != sizeof len)
                    return;
                memcpy(&len, header.data(), sizeof len);
                len = le32toh(len);
                if (!len || len > action_limit)
                    return;
                auto data = packet_data(channel, len, MSG_WAITALL);
                if (data.size() != len)
                    return;
                reply = tabs.command(data);
            } else {
                Fd peer(n2t_accept(listener, false));
                if (peer >= 0)
                    reply = tabs.accept_tab(peer);
            }
            if (reply.empty())
                continue;
            tabs.publish_window(path);
            send_reply(tabs, channel, reply);
            if (reply == "quit")
                return;
        }
    }
}
static Process popout_process(const string &payload, bool spectator)
{
    // The destination sends a little-endian session ID followed by its hex launch ID.
    uint32_t id;
    if (payload.size() != sizeof id + 32)
        throw runtime_error("invalid pop-out request");
    memcpy(&id, payload.data(), sizeof id);
    auto uuid = payload.substr(sizeof id);
    if (!id || uuid.find_first_not_of("0123456789abcdef") != string::npos)
        throw runtime_error("invalid pop-out session");
    Process launch({binary, "attach", to_string(le32toh(id)), "--viewer", "sdl"});
    if (spectator)
        launch.args.push_back("--read-only");
    launch.vars["N2T_POPOUT_LAUNCH"] = uuid;
    return launch;
}

static bool accept_title(const string &payload, string &pending_title, Fd &notify)
{
    if (!printable(payload))
        return false;
    pending_title = payload + '\n';
    // The destination publishes a title only after tabs has attached.
    if (notify >= 0) {
        if (send(notify, "A", 1, N2T_SEND_FLAGS) != 1)
            throw runtime_error("pop-out was cancelled");
        notify = Fd();
    }
    return true;
}

int Tabs::run(string dir, Process &gui)
{
    // Delegate desktop actions through the current lease, including mixed-access windows.
    if (!desktop && !window.empty())
        call = [this, request = call](string op, J kw) {
            if (index < tabs.size() && tabs[index]["_managed"] == true &&
                has({"attach", "launch", "pin", "unpin", "toggle", "rename", "stop"}, op))
                kw["_source"] = tabs[index]["token"];
            return request(op, kw);
        };
    Fd parent, child, socket, title_reader, title_writer;
    string initial, path = dir + "/tabs";
    if (desktop) {
        int pair[2];
        check(n2t_socketpair(SOCK_STREAM, pair, false));
        parent = Fd(pair[0]);
        child = Fd(pair[1]);
        gui.pass = child;
        gui.vars["N2T_DESKTOP_CLOSE_FD"] = to_string(child);
        check(n2t_socketpair(SOCK_DGRAM, pair, true));
        title_reader = Fd(pair[0]);
        title_writer = Fd(pair[1]);
        gui.dup_fds.emplace_back(title_reader, title_reader);
        gui.vars["N2T_DESKTOP_TITLE_FD"] = to_string(title_reader);
    } else if (!dir.empty()) {
        initial = picker_mode.empty() ? packet(false) : show_picker(picker_mode, tree);
        auto row = tabs.empty() ? obj({{"name", "n2t"}, {"program", "raw"}}) : current();
        int pair[2];
        check(n2t_socketpair(SOCK_STREAM, pair, false));
        parent = Fd(pair[0]);
        child = Fd(pair[1]);
        socket = listen_on(path, SOCK_STREAM);
        publish_window(path);
        J names = arr();
        for (auto &t : tabs)
            names.append(session_label(t["session"]));
        gui.pass = child;
        gui.vars = {{"N2T_CLI", binary},
                    {"N2T_HOST", host},
                    {"N2T_TARGET", session_label(row)},
                    {"N2T_PROGRAM", str(row["program"])},
                    {"N2T_PREFIX", effective_prefix()},
                    {"N2T_CLOSE_FILE", dir + "/exit"},
                    {"N2T_TAB_FD", to_string(child)},
                    {"N2T_TAB_SOCKET", path},
                    {"N2T_TABS", dump(names)}};
    }
    // Keep --session NAME for providers that only understand names.
    if (!desktop && !tabs.empty())
        gui.vars["N2T_VIEW_SESSION_ID"] = current()["id"].asString();
    else
        gui.unset.push_back("N2T_VIEW_SESSION_ID");
    if (host.empty()) {
        gui.vars["N2T_LIVE_CONFIG"] = directory("manager") + "/live.env";
        // Let the SDL viewer remeasure on live font changes.
        if (desktop && !cfg.isMember("term.cell_w") && !cfg.isMember("term.cell_h"))
            gui.unset.insert(gui.unset.end(), {"N2T_TERM_CELL_W", "N2T_TERM_CELL_H"});
    } else
        gui.unset.push_back("N2T_LIVE_CONFIG");
    if (!window.empty()) {
        if (!host.empty()) {
            if (!hex_id(window, 16))
                throw runtime_error("invalid remote window");
            gui.args[2] += "/" + remote_binary(host) + " _view " + window;
        } else {
            gui.args[2] = "unix://" + directory("manager") + "/" + window + "/n2t.sock";
        }
    }
    string event_target;
    Fd notify;
    auto expected = env("N2T_POPOUT_LAUNCH");
    if (!expected.empty()) {
        unsetenv("N2T_POPOUT_LAUNCH");
        if (!desktop || tabs.empty() || current()["launch_id"] != expected)
            throw runtime_error("pop-out session was replaced");
        notify = Fd(3);
        check(n2t_configure_fd(notify, false));
    }
    bool writable = !read_only(index) && !has(gui.args, "--read-only");
    Transport events(nullptr, n2t_transport_destroy);
    auto connect_events = [&] {
        events.reset(host.empty() ? n2t_transport_unix_connect(event_target.c_str())
                                  : n2t_transport_ssh_spawn(host.c_str(), event_target.c_str()));
    };
    if (desktop) {
        auto key = digest(window).substr(0, 16);
        event_target = host.empty() ? directory("manager") + "/" + key + "/n2t.sock"
                                    : remote_binary(host) + " _view " + key;
        if (notify >= 0) {
            // Reserve a single-tab checkpoint before SDL can trigger group restoration.
            connect_events();
            char response;
            if (!events || n2t_transport_write(events.get(), "S", 1) != 1 ||
                !readable(n2t_transport_get_fd(events.get()), 30000) ||
                n2t_transport_read(events.get(), &response, 1) != 1 || response != 'S')
                throw runtime_error("cannot open a single-tab window");
        }
    }
    viewer_pid = gui.spawn();
    title_reader = Fd();
    child = Fd();
    auto term = signal(SIGTERM, terminate_viewer), hup = signal(SIGHUP, terminate_viewer),
         intr = signal(SIGINT, terminate_viewer);
    std::exception_ptr failure;
    try {
        if (desktop) {
            // SDL keeps the output alive until we acknowledge by closing the socket.
            vector<pid_t> launched;
            PendingViewer pending;
            uint32_t last_window_seq = 0;
            char event[5], last_ack = 'A';
            string payload, pending_title;
            size_t offset = 0;
            bool acknowledging = false, retrying_window = false;
            // The display must own the first SSH session before we try a second one.
            bool ready = host.empty();
            double retry = 0, backoff = 1;
            auto retry_events = [&] {
                retry = now() + backoff;
                backoff = std::min(30.0, backoff * 2);
            };
            auto read_viewer_signal = [&] {
                auto message = packet_data(parent, 1, MSG_DONTWAIT);
                if (message == "C")
                    finish("close");
                return message;
            };
            for (;;) {
                if (exited(viewer_pid)) {
                    // Bound the drain past SSH readiness bytes in case a descendant kept the socket.
                    for (size_t i = 0; i < packet_limit && read_viewer_signal() == "R"; ++i) {}
                    break;
                }
                if (ready && !events && now() >= retry) {
                    connect_events();
                    if (!events) {
                        if (!retry)
                            warn("cannot connect desktop window events");
                        retry_events();
                    }
                }
                pollfd io = acknowledging && pending.confirmation < 0
                    ? pollfd{n2t_transport_get_write_fd(events.get()), POLLOUT, 0}
                    : pollfd{n2t_transport_get_fd(events.get()), POLLIN, 0};
                pollfd fds[] = {{parent, POLLIN, 0}, io,
                                {pending_title.empty() ? -1 : title_writer.fd, POLLOUT, 0},
                                {pending.confirmation, POLLIN, 0}};
                int rc = poll(fds, 4, 200);
                if (rc < 0 && errno == EINTR)
                    continue;
                check(rc);
                if (fds[0].revents) {
                    if (read_viewer_signal() != "R")
                        break;
                    ready = true;
                    if (picker_notify >= 0) {
                        if (send(picker_notify, "A", 1, N2T_SEND_FLAGS) != 1)
                            throw runtime_error("picker attach cancelled");
                        picker_notify = Fd();
                    }
                }
                if (fds[2].revents) {
                    auto n = send(title_writer, pending_title.data(), pending_title.size(), N2T_SEND_FLAGS);
                    if (n >= 0 || (errno != EAGAIN && errno != EINTR))
                        pending_title.clear();
                }
                if (pending.confirmation >= 0) {
                    if (pending.confirmed(fds[1].revents, fds[3].revents))
                        event[0] = last_ack = 'A';
                    if (fds[1].revents) {
                        // The source closed its event stream, e.g. on plugin restart.
                        events.reset();
                        acknowledging = false;
                        retry_events();
                    }
                } else if (fds[1].revents) {
                    auto data = (payload.empty() ? event : payload.data()) + offset;
                    auto left = (payload.empty() ? sizeof event : payload.size()) - offset;
                    auto n = acknowledging ? n2t_transport_write(events.get(), data, left)
                                           : n2t_transport_read(events.get(), data, left);
                    if (n == -EAGAIN || n == -EINTR)
                        continue;
                    if (n <= 0 || (!acknowledging && event[0] != 'T' && event[0] != 'R' &&
                                   !(writable && (event[0] == 'W' || event[0] == 'P')))) {
                        pending.cancel();
                        payload.clear();
                        events.reset();
                        acknowledging = false;
                        offset = 0;
                        retry_events();
                        continue;
                    }
                    offset += n;
                    if (size_t(n) < left)
                        continue;
                    offset = 0;
                    if (event[0] == 'T') {
                        if (payload.empty()) {
                            uint32_t len;
                            memcpy(&len, event + 1, sizeof len);
                            len = le32toh(len);
                            if (!len || len >= packet_limit) {
                                events.reset();
                                retry_events();
                            } else
                                payload.resize(len);
                        } else {
                            if (accept_title(payload, pending_title, notify) && !retrying_window)
                                backoff = 1;
                            payload.clear();
                        }
                        continue;
                    }
                    bool popout = event[0] == 'P' || event[0] == 'R';
                    if (popout && payload.empty()) {
                        payload.resize(4 + 32);
                        continue;
                    }
                    acknowledging = !acknowledging;
                    if (!acknowledging) {
                        if (pending.pid) {
                            launched.push_back(pending.pid);
                            pending.pid = 0;
                        }
                        continue;
                    }
                    bool spectator = event[0] == 'R';
                    uint32_t seq;
                    memcpy(&seq, event + 1, sizeof seq);
                    seq = le32toh(seq);
                    if (seq <= last_window_seq) {
                        if (!retrying_window)
                            backoff = 1;
                        event[0] = last_ack;
                        payload.clear();
                        continue;
                    }
                    try {
                        auto launch = popout ? popout_process(payload, spectator) : Process({binary, "term"});
                        if (!effective_prefix().empty())
                            launch.args.insert(launch.args.end(), {"--prefix", effective_prefix()});
                        if (!host.empty())
                            launch.args.insert(launch.args.end(), {"--host", host});
                        launch.unset = {"N2T_TAB_SOCKET"};
                        launch.daemon = true;
                        if (popout)
                            pending.start(launch);
                        else {
                            // Allocate before spawn so bookkeeping cannot trigger a duplicate launch.
                            launched.reserve(launched.size() + 1);
                            launched.push_back(launch.spawn());
                        }
                    } catch (const exception &e) {
                        pending.cancel();
                        warn(e.what());
                        if (!popout) {
                            // Either acknowledgment retires W. Reconnect to retry this sequence.
                            retrying_window = true;
                            events.reset();
                            acknowledging = false;
                            retry_events();
                            continue;
                        }
                    }
                    retrying_window = false;
                    backoff = 1;
                    last_window_seq = seq;
                    event[0] = last_ack = popout ? 'F' : 'A';
                    payload.clear();
                }
                launched.erase(std::remove_if(launched.begin(), launched.end(), [](pid_t pid) {
                    return waitpid(pid, nullptr, WNOHANG) == pid;
                }), launched.end());
            }
            parent = Fd();
        } else if (parent >= 0) {
            dispatch(*this, parent, socket, path, initial);
            parent = Fd();
        }
    } catch (const std::system_error &e) {
        if (e.code().value() != EPIPE && e.code().value() != ECONNRESET)
            failure = std::current_exception();
    } catch (...) {
        failure = std::current_exception();
    }
    socket = Fd();
    if (failure)
        terminate_viewer(0);
    auto result = wait_child(viewer_pid);
    viewer_pid = 0;
    signal(SIGTERM, term);
    signal(SIGHUP, hup);
    signal(SIGINT, intr);
    if (failure)
        std::rethrow_exception(failure);
    return result;
}
void Tabs::finish(string reason)
{
    if (!window.empty()) {
        try {
            auto q = obj({{"window", window}, {"close", true}});
            if (desktop && reason == "close") {
                q["normal"] = true;
                q["prefix"] = effective_prefix();
            }
            call("present", q);
        } catch (const exception &e) {
            warn(e.what());
        }
        window.clear();
    }
    if (desktop) {
        tabs.clear();
        return;
    }
    if (reason == "detach" && read_only(index))
        reason = "close";
    if (reason == "detach" && tabs.size() > 1) {
        try {
            // Restore checks launch IDs again. Avoid waiting on SSH during an outage.
            if (host.empty())
                refresh();
            if (!tabs.empty() && !read_only(index)) {
                auto saved = arr();
                for (size_t i = 0; i < tabs.size(); ++i)
                    if (!read_only(i))
                        saved.append(identity(tabs[i]["session"]));
                group(host, current(), saved);
            }
        } catch (const exception &e) {
            warn(string("cannot save tabs: ") + e.what());
        }
    }
    for (size_t i = 0; i < tabs.size(); ++i)
        release(tabs[i], reason == "detach" && read_only(i) ? "close" : reason,
                i == index && reason != "lost" ? history() : obj());
    tabs.clear();
}
static bool bundled(const J &viewer)
{
    return viewer["id"] == "sdl" && viewer["tier"] == "standard";
}
static int run_window(Tabs &tabs, const J &viewer, const Args &args = {})
{
    string dir;
    try {
        Fd executable;
        auto selected = checked_plugin(str(viewer["id"]), "viewer", executable);
        if (selected["revision"] != viewer["revision"])
            throw runtime_error("viewer changed, refresh catalog");
        if (!tabs.desktop && !tabs.tabs.empty() && tabs.tabs[tabs.index]["_managed"] == true)
            tabs.present();
        auto option = [&](const string &flag) {
            return std::any_of(args.begin(), args.end(), [&](const string &arg) {
                return arg == flag || arg.rfind(flag + "=", 0) == 0;
            });
        };
        bool direct = option("--connect") || option("--surface") || option("--session");
        if (tabs.tabs.empty()) {
            auto request = bundled(viewer) ? obj({{"_picker", tabs.picker_mode}}) : obj();
            if (desktop_viewer(viewer) && !direct) {
                request["desktop"] = true;
                request["_prefix"] = tabs.prefix;
                request["readonly"] = has(args, "--read-only");
            }
            auto start = tabs.call("start", request);
            tabs.desktop = start["_desktop"] == true;
            if (bundled(viewer) && start["_managed"] == true) {
                tabs.window = start["window"].asString();
                tabs.tree = start["sessions"];
                if (!tabs.desktop && tabs.tree.isNull() && tabs.picker_mode != "folders")
                    tabs.tree = tabs.call("list", obj())["sessions"];
                if (!tabs.desktop && tabs.picker_mode == "tree" && !tabs.window.empty())
                    tabs.previews = preview_rows(tabs.tree);
                if (tabs.window.empty())
                    tabs.present();
            }
        }
        Process gui({str(selected["path"]), "--connect", uri(tabs.host)});
        gui.executable = executable;
        if (!tabs.desktop && !tabs.tabs.empty()) {
            auto &row = tabs.current();
            auto target = viewer["id"] == "alt-viewer" ? row["id"].asString() : selector(row);
            gui.args.insert(gui.args.end(), {"--session", target});
        }
        if (tabs.read_only(tabs.index))
            gui.args.push_back("--read-only");
        if (bundled(viewer)) {
            for (string field : {"width", "height"}) {
                auto flag = "--" + field;
                auto value = tabs.cfg.get("window." + field, J());
                if (!value.isNull() && !option(flag))
                    gui.args.insert(gui.args.end(), {flag, str(value)});
            }
        }
        gui.args.insert(gui.args.end(), args.begin(), args.end());
        // Only SDL resolves Config.gui.surface_id, so a legacy config may pin the viewer.
        if (tabs.desktop || !bundled(viewer) || direct || option("--config")) {
            gui.unset = {"N2T_TAB_FD", "N2T_TAB_SOCKET", "N2T_TABS", "N2T_CLOSE_FILE"};
            auto status = tabs.run("", gui);
            tabs.finish(!tabs.desktop && status == 0 ? "close" : "lost");
            return status;
        }
        char prefix_tmp[PATH_MAX];
        auto tmp = string(n2t_tmp_dir(prefix_tmp)) + "/n2t-view-XXXXXX";
        if (!mkdtemp(tmp.data()))
            check(-1, "mkdtemp");
        dir = tmp;
        auto status = tabs.run(dir, gui);
        std::ifstream marker(dir + "/exit");
        string action;
        std::getline(marker, action, '\0');
        action = trim(action);
        fs::remove_all(dir);
        tabs.finish(status == 0 && (action == "detach" || action == "close") ? action : "lost");
        return status;
    } catch (...) {
        std::error_code ec;
        if (!dir.empty())
            fs::remove_all(dir, ec);
        tabs.finish("lost");
        throw;
    }
}
int view(Call call, J result, string host, string prefix, bool readonly, const J &cfg,
         const J &viewer, const string &picker_launch)
{
    Tabs tabs(call, result, host, readonly, cfg, prefix);
    try {
        tabs.window = result["window"].asString();
        tabs.desktop = result["_desktop"] == true;
        if (!tabs.desktop && !tabs.window.empty())
            tabs.displayed.insert(str(result["token"]));
        validate_tab(result);
        if (!picker_launch.empty()) {
            if (tabs.current()["launch_id"] != picker_launch)
                throw runtime_error("picker session was replaced");
            if (!tabs.desktop || !desktop_viewer(viewer))
                throw runtime_error("remote picker requires a desktop viewer");
            tabs.picker_notify = Fd(3);
            check(n2t_configure_fd(tabs.picker_notify, false));
        }
        if (lease_lost(result))
            throw runtime_error("SSH viewer lease ended before opening the tab");
        if (tabs.desktop || !bundled(viewer))
            return run_window(tabs, viewer);
        auto path = env("N2T_TAB_SOCKET");
        if (!path.empty() && !readonly) {
            result["prefix"] = tabs.effective_prefix();
            if (transfer(path, host, result))
                return 0;
        }
        try {
            tabs.restore();
        } catch (const exception &e) {
            warn(string("cannot restore tabs: ") + e.what());
        }
        if (lease_lost(tabs.tabs[tabs.index]))
            throw runtime_error("SSH viewer lease ended before opening the window");
        return run_window(tabs, viewer);
    } catch (...) {
        tabs.finish("lost");
        throw;
    }
}
int view_picker(Call call, string host, string mode, string prefix, const J &cfg,
                const J &viewer, const Args &args)
{
    if (!bundled(viewer) && mode != "all")
        throw runtime_error("This viewer has no embedded picker. Use n2t list and n2t attach ID.");
    Tabs tabs(call, J(), host, false, cfg, prefix);
    tabs.picker_mode = mode;
    auto status = run_window(tabs, viewer, args);
    if (status && !bundled(viewer))
        warn("No embedded picker for this viewer. Use n2t list and n2t attach ID.");
    return status;
}
} // namespace cli
