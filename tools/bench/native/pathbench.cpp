#include "wire.hpp"
namespace
{
const Strings directions = {"viewer_to_server", "server_to_viewer", "plugin_to_server",
                            "server_to_plugin"};
J summarize(const J &rows)
{
    vector<double> times;
    J totals;
    for (auto &r : rows) {
        times.push_back(r["ms"].asDouble());
        for (auto &k : directions)
            totals[k] = totals[k].asInt64() + r["bytes"][k].asInt64();
    }
    return obj({{"samples", int(times.size())},
                {"p50_ms", median(times)},
                {"p95_ms", ::rank(times, 95)},
                {"total_bytes", totals},
                {"per_interaction", rows}});
}
J costs(const J &results, string profile)
{
    J out;
    for (string role : {"baseline", "new"}) {
        auto &r = results[role]["profiles"][profile]["raster"];
        double n = r["samples"].asDouble(), cpu = 0, total = 0;
        for (auto &row : r["per_interaction"])
            cpu += row["server_cpu_ns"].asDouble();
        require(cpu > 0, "no measured server CPU time");
        out[role]["server_cpu_us"] = cpu / (1000 * n);
        for (auto &k : directions) {
            double value = r["total_bytes"][k].asDouble();
            total += value;
            out[role][k] = value / n;
        }
        out[role]["stream_bytes"] = total / n;
    }
    for (auto &k : out["baseline"].getMemberNames())
        out["new_minus_baseline"][k] = out["new"][k].asDouble() - out["baseline"][k].asDouble();
    return out;
}
J damage(const J &report)
{
    auto &profile = report["profiles"]["shaped"];
    double rtt = profile["per_leg_rtt_ms"].asDouble(),
           ms = 8 / (1000 * profile["per_direction_mbps"].asDouble());
    int delta = frame_bytes(32, 24), full = frame_bytes(W, H), snapshot = full + metadata_size(),
        input = encode(key(4)).size();
    map<string, int> fixed = {{directions[0], input + int(encode(n2t_frame_ack{1, 1}).size())},
                              {directions[3], input},
                              {directions[2], delta}};
    J failures = arr();
    auto &results = report["results"];
    for (auto &role : results.getMemberNames())
        for (auto &name : results[role]["profiles"].getMemberNames()) {
            auto &c = results[role]["profiles"][name];
            auto label = role + "/" + name;
            if (c.isMember("burst_echo")) {
                auto &echoes = c["burst_echo"]["per_interaction"];
                unsigned overlap = 0, i = 0;
                for (auto &e : echoes) {
                    i++;
                    if (e["echo_bytes"].asInt64() > snapshot)
                        failures.append(label + " burst " + to_string(i) +
                                        ": echo exceeds one snapshot");
                    overlap += e["seed_bytes_remaining_at_last_key"].asInt64() > 0;
                }
                if (name == "shaped" && 2 * overlap <= i)
                    failures.append(label + ": only " + to_string(overlap) + "/" + to_string(i) +
                                    " bursts reached the plugin before seed delivery finished");
            }
            int i = 0;
            for (auto &r : c["raster"]["per_interaction"]) {
                auto &b = r["bytes"];
                auto prefix = label + " sample " + to_string(++i) + ": ";
                for (auto &kv : fixed)
                    if (b[kv.first].asInt64() != kv.second)
                        failures.append(prefix + "expected " + to_string(kv.second) + " bytes on " +
                                        kv.first);
                auto response = b[directions[1]].asInt64();
                if (role == "baseline" && response != full)
                    failures.append(prefix + "expected " + to_string(full) +
                                    " bytes for full replay");
                if (role == "new" && response > delta)
                    failures.append(prefix + "viewer response exceeds " + to_string(delta) +
                                    " bytes");
                if (name == "shaped") {
                    double arrival = r["plugin_arrival_ms"].asDouble();
                    if (arrival < rtt + b[directions[3]].asDouble() * ms)
                        failures.append(prefix + "key arrived before shaped input minimum");
                    if (r["ms"].asDouble() - arrival <
                        rtt + max(response, b[directions[2]].asInt64()) * ms)
                        failures.append(prefix + "commit arrived before shaped response minimum");
                }
            }
        }
    auto p50 = [&](string role) {
        return results[role]["profiles"]["shaped"]["raster"]["p50_ms"].asDouble();
    };
    double saved = p50("baseline") - p50("new");
    if (saved <= 0)
        failures.append("shaped median did not improve over the full-frame reference");
    return obj({{"max_viewer_bytes", delta}, {"median_saved_ms", saved}, {"failures", failures}});
}
struct Settings {
    int samples, warmup, echo;
    bool pipes, burst, cpu, defer_ack;
};
J measure(string binary, double ms, double rate, Settings a)
{
    double serialization = rate ? (W * H * 4 + 4096) * 8 / (rate * 1e6) : 0;
    double action = (a.defer_ack ? .003 : .0025) * ms + serialization;
    deadline = now() + 15 + (a.samples + double(a.warmup) + 6) * action +
               a.echo * (.005 * ms + 3 * serialization);
    Rig rig(binary, a.pipes, ms, rate, a.cpu);
    auto &legs = rig.legs;
    auto &v = rig.peers[0];
    auto &p = rig.peers[1];
    J out;
    auto counts = [&](J before = J()) {
        J r;
        for (int i = 0; i < 4; i++) {
            auto k = directions[i];
            r[k] = legs[i].count() - before[k].asInt64();
        }
        return r;
    };
    for (int i : {0, 1}) {
        auto connect = rig.connect_peer(i);
        rig.peers[i].ready(i ? plugin : viewer);
        double elapsed = (now() - rig.connected) * 1000;
        auto &r = out["readiness"][i ? "plugin" : "viewer"];
        r["connected_to_confirmed_ready_ms"] = elapsed;
        r["bytes"] = obj({{"client_to_server", legs[2 * i].count()},
                          {"server_to_client", legs[2 * i + 1].count()}});
        if (!a.pipes) {
            r["connect_ms"] = connect;
            r["connect_to_confirmed_ready_ms"] = connect + elapsed;
        }
    }
    Id id = setup(v, p, "pathbench", W, H);
    auto ack = [&](uint64_t seq) {
        auto s = encode(n2t_frame_ack{seq, 1}, id);
        auto end = legs[0].count() + s.size();
        send_all(v.wr, s);
        legs[0].wait_for(end);
    };
    Image frame, expected;
    uint64_t seq = 1;
    auto verify = [&] {
        require(frame.pixels == expected.pixels, "RGBA mismatch at commit " + to_string(seq));
    };
    auto seed = [&](int shade, bool burst, bool echo) {
        Tile t({0, 0, W, H}, shade);
        expected.render(t.msg());
        auto before = counts();
        send_all(p.wr, t.request(id, seq));
        J row;
        if (!burst) {
            receive(v, id, seq, frame);
            verify();
            return row;
        }
        legs[1].wait_for(before[directions[1]].asInt64() + 1);
        Tile update(patch, 11);
        auto sent = legs[1].count();
        double start = now();
        for (Id k = 4; k < 12; k++)
            v.send(key(k), id);
        auto drain = async(launch::async, [&] {
            auto f = receive(v, id, seq, frame);
            verify();
            auto end = legs[1].count();
            if (echo)
                ack(seq);
            return make_pair(f.end, end);
        });
        for (Id k = 4; k < 11; k++) {
            p.expect_key(k, id);
            row["plugin_arrival_ms"].append((now() - start) * 1000);
        }
        p.expect_key(11, id);
        auto [arrived, delivered] = key_progress(legs[1], now);
        row["plugin_arrival_ms"].append((arrived - start) * 1000);
        if (echo)
            send_all(p.wr, update.request(id, seq + 1));
        auto [done, end] = drain.get();
        row["seed_bytes_remaining_at_send"] = end - sent;
        row["seed_bytes_remaining_at_last_key"] = end - delivered;
        if (echo) {
            expected.render(update.msg());
            auto f = receive(v, id, ++seq, frame, Mode::snapshot);
            verify();
            ack(seq);
            row["ms"] = (f.end - start) * 1000;
            row["seed_commit_ms"] = (done - start) * 1000;
            row["echo_bytes"] = legs[1].count() - end;
            row["tiles"] = f.tiles;
            row["sha256"] = sha(frame.pixels);
            row["bytes"] = counts(before);
        }
        return row;
    };
    auto burst = seed(0, a.burst, false);
    if (a.burst)
        out["burst"] = burst;
    if (a.cpu)
        rig.cpu.boundary();
    if (!a.defer_ack)
        ack(seq);
    out["initial_sha256"] = sha(frame.pixels);
    J rows = arr();
    for (Num i = 0; i < Num(a.samples) + a.warmup; i++) {
        Id k = 4 + i % 26;
        Tile t(patch, i % 255 + 1);
        expected.render(t.msg());
        auto before = counts();
        double start = now();
        v.send(key(k), id);
        p.expect_key(k, id);
        auto arrived = now();
        send_all(p.wr, t.request(id, ++seq));
        if (a.defer_ack) {
            // The plugin pong orders the commit before the viewer returns credit.
            p.barrier();
            ack(seq - 1);
        }
        auto f = receive(v, id, seq, frame, a.defer_ack ? Mode::snapshot : Mode::raw);
        verify();
        auto elapsed = a.cpu ? rig.cpu.boundary() : 0;
        if (!a.defer_ack)
            ack(seq);
        if (i >= a.warmup) {
            auto row = obj({{"ms", (f.end - start) * 1000},
                            {"plugin_arrival_ms", (arrived - start) * 1000},
                            {"bytes", counts(before)},
                            {"tiles", f.tiles},
                            {"sha256", sha(frame.pixels)}});
            if (a.cpu)
                row["server_cpu_ns"] = elapsed;
            rows.append(row);
        }
    }
    if (a.defer_ack)
        ack(seq);
    out["raster"] = summarize(rows);
    if (a.echo) {
        J echoes = arr();
        for (int i = 0; i < a.echo; i++) {
            seq++;
            echoes.append(seed(128 + i % 128, true, true));
        }
        out["burst_echo"] = summarize(echoes);
    }
    string text = "n2t café";
    n2t_draw_text_run run{8, 16, 0, 14, 0xffffffff, str(text)};
    string command(128, 0);
    command.resize(checked(n2t_encode_draw_text_run(buf(command), 128, &run)));
    auto before = counts();
    double start = now();
    v.send(n2t_text_input{str(text)}, id);
    auto event = p.receive();
    auto input = event.as<n2t_text_input>().text;
    require(event.h.target_id == id && string(input.data, input.len) == text,
            "text input mismatch");
    p.send(n2t_draw_list{bytes(command)}, id);
    p.send(n2t_frame_commit{++seq}, id);
    auto f = receive(v, id, seq, frame, Mode::draw);
    require(f.commands == command, "incorrect text draw response");
    ack(seq);
    out["text"] = obj({{"ms", (f.end - start) * 1000},
                       {"bytes", counts(before)},
                       {"draw_command_sha256", sha(f.commands)}});
    out["total_stream_bytes"] = counts();
    v.barrier();
    if (a.cpu) {
        ifstream status("/proc/" + to_string(rig.server->pid) + "/status");
        string key, unit;
        Num kib = 0;
        while (status >> key && key != "VmHWM:")
            status.ignore(numeric_limits<streamsize>::max(), '\n');
        require((status >> kib >> unit) && unit == "kB" && kib > 0, "missing server peak RSS");
        out["server_peak_rss_kib"] = kib;
    }
    rig.finish();
    return out;
}
} // namespace
int path_main(int argc, char **argv)
{
    Args args(argc, argv, "--baseline SERVER --new SERVER [options]",
              "pipes burst costs check-damage defer-ack",
              "baseline new samples warmup rtt-ms mbps burst-echo");
    valid(args.pos.empty() && args.has("baseline") && args.has("new"),
          "require --baseline and --new");
    Settings a{
        args.integer("samples", 30), args.integer("warmup", 3), args.integer("burst-echo", 0),
        args.has("pipes"), args.has("burst"), args.has("costs"), args.has("defer-ack")};
    double rtt = args.real("rtt-ms", 10), rate = args.real("mbps", 10);
    valid(a.echo >= 0 && a.samples >= 1 && a.warmup >= 0 && rtt > 0 && rate > 0,
          "samples, RTT and Mbps must be positive, warmup and burst echo nonnegative");
    valid(!a.defer_ack || !(a.burst || a.echo || args.has("check-damage")),
          "--defer-ack is incompatible with --burst, --burst-echo and --check-damage");
    if (!a.pipes)
        try {
            int port;
            FD test(listen_tcp(port));
        } catch (system_error &e) {
            if (e.code().value() != EPERM && e.code().value() != EACCES)
                throw;
            throw invalid_argument("Loopback TCP is restricted. See tools/bench/README.md");
        }
    J report = obj({{"transport", a.pipes ? "stdio_pipes" : "tcp"},
                    {"platform", platform()},
                    {"compiler", __VERSION__},
                    {"width", W},
                    {"height", H},
                    {"patch_xywh", arr({patch.x, patch.y, patch.w, patch.h})},
                    {"warmup", a.warmup},
                    {"correctness", "all raster frames and text response matched"}});
    if (a.defer_ack)
        report["defer_ack"] = true;
    J reference;
    for (string role : {"baseline", "new"}) {
        string binary = fs::canonical(args.get(role));
        auto &result = report["results"][role];
        result["binary"] = binary;
        result["binary_sha256"] = sha(file(binary));
        for (string name : {"local", "shaped"}) {
            bool shaped = name == "shaped";
            report["profiles"][name] = obj({{"per_leg_rtt_ms", shaped ? rtt : 0},
                                            {"per_direction_mbps", shaped ? J(rate) : J()}});
            auto r = measure(binary, shaped ? rtt : 0, shaped ? rate : 0, a);
            J hashes = arr({r["initial_sha256"], r["text"]["draw_command_sha256"]});
            for (auto &row : r["raster"]["per_interaction"])
                hashes.append(row["sha256"]);
            if (reference.isNull())
                reference = hashes;
            require(reference == hashes, "cross-run output mismatch in " + role + "/" + name);
            result["profiles"][name] = r;
        }
    }
    if (a.cpu)
        for (string name : {"local", "shaped"})
            report["mean_raster_action_costs"][name] = costs(report["results"], name);
    if (args.has("check-damage"))
        report["damage_check"] = damage(report);
    cout << json(report);
    auto &fail = report["damage_check"]["failures"];
    if (fail.size()) {
        cerr << fail.size() << " damage check failures, first: " << fail[0] << "\n";
        return 1;
    }
    return 0;
}
void test_path()
{
    char name[] = "pathbench", baseline[] = "--baseline", candidate[] = "--new",
         defer[] = "--defer-ack", check_damage[] = "--check-damage";
    char *args[] = {name, baseline, name, candidate, name, defer, check_damage};
    expect_error("--defer-ack is incompatible", [&] { path_main(7, args); });
    auto data = load(archive / "pathbench.json");
    require(data["width"].asUInt() == W && data["height"].asUInt() == H &&
                data["patch_xywh"] == arr({91, 63, 32, 24}),
            "archive geometry");
    Image img;
    img.render(Tile({0, 0, W, H}, 0).msg());
    string initial = sha(img.pixels);
    J hashes = arr();
    int warm = data["warmup"].asInt();
    for (int i = 0; i < 30 + warm; i++) {
        img.render(Tile(patch, i % 255 + 1).msg());
        if (i >= warm)
            hashes.append(sha(img.pixels));
    }
    for (string role : {"baseline", "new"})
        for (string profile : {"local", "shaped"}) {
            auto &c = data["results"][role]["profiles"][profile];
            auto &rows = c["raster"]["per_interaction"];
            J expected = arr();
            for (auto &row : rows)
                expected.append(row["sha256"]);
            require(c["initial_sha256"].asString() == initial && hashes == expected &&
                        summarize(rows) == c["raster"],
                    "archive " + role + "/" + profile);
        }
    CPU cpu;
    cpu.attach(getpid());
    auto clock = []() {
        timespec ts{};
        checked(clock_gettime(CLOCK_PROCESS_CPUTIME_ID, &ts));
        return ts.tv_sec * 1000000000LL + ts.tv_nsec;
    };
    auto before = clock();
    require(cpu.boundary() == -1, "initial CPU");
    auto start = clock();
    volatile Num sum = 0;
    for (int i = 0; i < 100000; i++)
        sum += i;
    auto end = clock();
    auto elapsed = cpu.boundary();
    require(sum == 4999950000LL && end - start <= elapsed && elapsed <= clock() - before,
            "CPU bounds");
    auto sample = [](int size, int ns = 0) {
        return obj({{"ms", 205. + size / 250.},
                    {"plugin_arrival_ms", 101},
                    {"server_cpu_ns", ns},
                    {"bytes", obj({{directions[0], 43},
                                   {directions[1], size},
                                   {directions[2], 3130},
                                   {directions[3], 19}})}});
    };
    J result;
    result["baseline"]["profiles"]["local"]["raster"] =
        summarize(arr({sample(3130, 1000), sample(3130, 2000)}));
    result["new"]["profiles"]["local"]["raster"] =
        summarize(arr({sample(3130, 3000), sample(196666, 5000)}));
    auto cost = costs(result, "local");
    require(cost["baseline"]["stream_bytes"].asDouble() == 6322 &&
                cost["new_minus_baseline"] == obj({{"server_cpu_us", 2.5},
                                                   {"stream_bytes", 96768.},
                                                   {directions[1], 96768.},
                                                   {directions[0], 0.},
                                                   {directions[2], 0.},
                                                   {directions[3], 0.}}),
            "signed costs");
    J report;
    report["profiles"]["shaped"] = obj({{"per_leg_rtt_ms", 100}, {"per_direction_mbps", 2}});
    report["results"]["baseline"]["profiles"]["shaped"]["raster"] =
        summarize(arr({sample(196666)}));
    auto &c = report["results"]["new"]["profiles"]["shaped"];
    auto normal = arr({sample(3130), sample(3130), sample(3130)});
    auto rows = normal;
    auto check = [&](string error = "") {
        c["raster"] = summarize(rows);
        auto f = damage(report)["failures"];
        require(error.empty() ? f.empty() : f.size() && f[0].asString().find(error) != string::npos,
                "damage " + error + json(f));
        rows = normal;
    };
    rows[0]["ms"] = 2217.52;
    check();
    rows[0] = sample(196666);
    check("viewer response");
    rows[0]["bytes"][directions[3]] = 38;
    check("server_to_plugin");
    rows[0]["plugin_arrival_ms"] = 50;
    check("input minimum");
    rows[0]["ms"] = 202;
    check("response minimum");
    for (auto &r : rows)
        r["ms"] = 1217.52;
    check("median");
    auto &e = c["burst_echo"]["per_interaction"];
    for (int n : {0, 163898, 163898})
        e.append(obj({{"seed_bytes_remaining_at_last_key", n}, {"echo_bytes", 196706}}));
    check();
    e[1]["seed_bytes_remaining_at_last_key"] = 0;
    check("only 1/3 bursts");
    e = arr({obj({{"seed_bytes_remaining_at_last_key", 1}, {"echo_bytes", 196707}})});
    check("echo exceeds");
    require(frame_bytes(LW, LH) == 3145786 && frame_bytes(LW, LH, 4) == 3145900, "frame sizes");
    auto snapshot = [](Id w, Id h, Id width, string title, Mode mode) {
        Pipe pipe;
        Peer peer(move(pipe.rd), move(pipe.wr));
        peer.send(n2t_surface_configure{width, h, 1}, 1);
        peer.send(n2t_surface_title{str(title)}, 1);
        if (w == LW) {
            peer.send(Tile({0, 0, 1, 1}, 2).msg(), 1);
            peer.send(Tile({int(w) - 1, int(h) - 1, 1, 1}, 3).msg(), 1);
        } else
            peer.send(Tile(patch, 11).msg(), 1);
        peer.send(n2t_frame_commit{7}, 1);
        Image image(w, h);
        auto f = receive(peer, 1, 7, image, mode);
        if (w == LW)
            require(f.tiles == 2 && image.pixels[0] == 2 &&
                        image.pixels[image.pixels.size() - 4] == 3 &&
                        image.pixels.find_first_not_of(char(0), 4) == image.pixels.size() - 4,
                    "large replay tail");
        else
            require(f.tiles == 1, "snapshot count");
    };
    snapshot(LW, LH, LW, "", Mode::snapshot);
    snapshot(W, H, W, "", Mode::snapshot);
    expect_error("geometry", [&] { snapshot(W, H, 1, "", Mode::snapshot); });
    expect_error("title", [&] { snapshot(W, H, W, "changed", Mode::snapshot); });
    expect_error("unexpected frame", [&] { snapshot(W, H, W, "", Mode::raw); });
}
