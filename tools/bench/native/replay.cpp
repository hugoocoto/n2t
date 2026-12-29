#include "wire.hpp"
namespace
{
const Strings labels = {"tiny", "noise", "large"};
Tile fixture(string name, int i)
{
    if (name == "tiny") {
        Tile t({41, 61, 1, 1}, i);
        t.pixels[1] = t.pixels[2] = 0;
        return t;
    }
    if (name == "noise") {
        Tile t({100, 100, 128, 128}, 0);
        auto s = to_string(i);
        unique_ptr<EVP_MD_CTX, decltype(&EVP_MD_CTX_free)> ctx(EVP_MD_CTX_new(), EVP_MD_CTX_free);
        require(ctx && EVP_DigestInit_ex(ctx.get(), EVP_shake256(), nullptr) &&
                    EVP_DigestUpdate(ctx.get(), s.data(), s.size()) &&
                    EVP_DigestFinalXOF(ctx.get(), buf(t.pixels), t.pixels.size()),
                "SHAKE256 failed");
        return t;
    }
    Tile t({0, 0, LW, LH}, 0);
    for (Id y = 0; y < LH; y++)
        for (Id x = 0; x < LW; x++) {
            auto p = buf(t.pixels) + 4 * (y * LW + x);
            bool band = y % 32 == 31;
            p[0] = band ? i : x / 8;
            p[1] = band ? 200 : 80;
            p[2] = band ? 80 : 160;
        }
    return t;
}
struct Sample {
    Num size = 0, tiles = 0, compressed = 0;
    double ms = 0;
};
struct Probe {
    double cpu, ms, pending, total, up, path, down;
};
struct Results {
    map<string, vector<Sample>> rows;
    vector<Probe> keys;
};
using Pair = array<Results, 2>;
Pair reference(int rounds)
{
    Pair ref;
    size_t limit = 1 << 20;
    string scratch(ZSTD_compressBound(limit), 0);
    for (int i = 1; i <= rounds; i++)
        for (auto &name : labels) {
            auto t = fixture(name, i);
            auto stride = t.rect.w * 4;
            size_t chunk = (limit - 26) / stride * stride;
            Num saved = 0, z = 0, count = 0;
            for (size_t pos = 0; pos < t.pixels.size(); pos += chunk) {
                size_t len = min(chunk, t.pixels.size() - pos);
                count++;
                if (len >= 4096) {
                    auto n = ZSTD_compress(scratch.data(), scratch.size(), t.pixels.data() + pos,
                                           len, 1);
                    require(n && n <= scratch.size(), "reference compression failed");
                    if (8 * n <= 7 * len) {
                        saved += len - n;
                        z++;
                    }
                }
            }
            Num raw = t.pixels.size() + 38 * count + 20;
            ref[0].rows[name].push_back({raw, count, 0});
            ref[1].rows[name].push_back({raw - saved, count, z});
        }
    return ref;
}
void check_wire(int rounds, const Pair &data)
{
    auto ref = reference(rounds);
    for (int m : {0, 1})
        for (auto &name : labels)
            for (int i = 0; i < rounds; i++) {
                auto a = data[m].rows.at(name).at(i), b = ref[m].rows.at(name)[i];
                require(a.size == b.size && a.tiles == b.tiles && a.compressed == b.compressed,
                        string(m ? "Zstd " : "raw ") + name + " round " + to_string(i + 1) +
                            " unexpected bytes, tiles or compressed count");
            }
}
template <class T> double med(const vector<T> &v, double T::*field)
{
    vector<double> vals;
    for (auto &r : v)
        vals.push_back(r.*field);
    return median(vals);
}
double large_ms(const Results &r)
{
    return med(r.rows.at("large"), &Sample::ms);
}
void check_latency(double rtt, double rate, const Pair &data)
{
    auto check = [&](string label, double ms, Num n) {
        require(ms >= rtt / 2 + n * 8 / (1000 * rate), label + " below link minimum");
    };
    for (int m : {0, 1}) {
        string mode = m ? "Zstd " : "raw ";
        auto &r = data[m];
        for (auto &kv : r.rows) {
            int i = 0;
            for (auto &s : kv.second)
                check(mode + kv.first + " round " + to_string(++i), s.ms, s.size);
        }
        if (!r.keys.empty()) {
            require(r.keys.size() == r.rows.at("large").size(), "missing key samples");
            int i = 0;
            for (auto &k : r.keys)
                check(mode + "key round " + to_string(++i) + " upstream", k.up,
                      encode(key(4)).size());
        }
    }
    auto &keys = data[0].keys;
    if (!keys.empty())
        require(2 * count_if(keys.begin(), keys.end(), [](auto &p) { return p.pending > 0; }) >
                    int(keys.size()),
                "most keys must arrive before raw replay ends");
    require(large_ms(data[1]) < large_ms(data[0]), "large Zstd median did not improve on raw");
}
using Counts = array<Num, 4>;
pair<Num, Num> probe_counts(Counts d, Num request, Num key_size, Num position)
{
    require(d[0] == key_size && d[3] == key_size && d[2] == request, "unexpected traffic");
    require(position >= 0 && position <= d[1], "invalid replay progress");
    return {d[1] - position, accumulate(d.begin(), d.end(), Num{})};
}
struct Delivery {
    Num position;
    double ms, up, path, down;
};
Delivery probe(Peer &v, Peer &p, Id id, Id k, Direction *legs, Num end,
               function<double()> clock = now)
{
    legs[2].wait_for(end);
    auto start = clock();
    v.send(key(k), id);
    p.expect_key(k, id);
    auto [done, position] = key_progress(legs[1], clock);
    auto sent = legs[0].stamp(false), returned = legs[3].stamp(true);
    require(start <= sent && start <= returned && returned <= done, "invalid key relay timestamps");
    // The writer can be descheduled after write(). The reply bounds when delivery occurred.
    sent = min(sent, returned);
    return {position, (done - start) * 1000, (sent - start) * 1000, (returned - sent) * 1000,
            (done - returned) * 1000};
}
Results run(const Args &a, bool enabled, int rounds, double rtt, double rate)
{
    Results result;
    bool pipes = a.has("pipes"), input = a.has("probe-input"), defer = a.has("defer-decode");
    Rig rig(fs::canonical(a.pos[0]), pipes, rtt, rate, input, 2, true);
    auto &v = rig.peers[0];
    auto &p = rig.peers[1];
    auto &legs = rig.legs;
    rig.connect_peer(0);
    v.ready(viewer, 0, 0, N2T_CAP_RASTER_TILE | (enabled ? N2T_CAP_ZSTD : 0), "replay");
    rig.connect_peer(1, true);
    p.ready(plugin, LW, LH);
    auto id = setup(v, p, "replay", LW, LH);
    Image expected(LW, LH), actual(LW, LH);
    uint64_t seq = 0;
    for (int i = 0; i <= rounds; i++)
        for (auto &name : i ? labels : Strings{"warmup"}) {
            auto t = fixture(name, i);
            expected.render(t.msg());
            auto request = t.request(id, ++seq);
            Counts before{};
            for (int j = 0; j < 4; j++)
                before[j] = legs[j].count();
            bool probing = input && name == "large";
            future<Delivery> key_task;
            if (probing)
                rig.cpu.boundary();
            auto start = now();
            send_all(p.wr, request);
            if (probing)
                key_task = async(launch::async, [&] {
                    return probe(v, p, id, 4 + seq % 26, legs.data(), before[2] + request.size());
                });
            auto f = receive(v, id, seq, actual, enabled ? Mode::compressed : Mode::raw, defer);
            double ms = (f.end - start) * 1000;
            if (probing) {
                auto k = key_task.get();
                double cpu = rig.cpu.boundary();
                Counts traffic{};
                for (int j = 0; j < 4; j++)
                    traffic[j] = legs[j].count() - before[j];
                auto counts = probe_counts(traffic, request.size(), encode(key(4)).size(),
                                           k.position - before[1]);
                result.keys.push_back(
                    {cpu, k.ms, double(counts.first), double(counts.second), k.up, k.path, k.down});
                p.barrier();
            }
            f.render(actual);
            require(actual.pixels == expected.pixels,
                    name + " RGBA mismatch at commit " + to_string(seq));
            if (i)
                result.rows[name].push_back(
                    {legs[1].count() - before[1], f.tiles, f.compressed, ms});
            v.send(n2t_frame_ack{seq, 1}, id);
            v.barrier();
        }
    rig.finish();
    return result;
}
Sample sum_rows(const vector<Sample> &v)
{
    Sample s;
    for (auto &r : v) {
        s.size += r.size;
        s.tiles += r.tiles;
        s.compressed += r.compressed;
    }
    return s;
}
} // namespace
int replay_main(int argc, char **argv)
{
    Args a(argc, argv, "SERVER [options]",
           "pipes probe-input defer-decode check-latency check-wire latency",
           "rounds rtt-ms mbps timeout");
    valid(a.pos.size() == 1, "expected SERVER");
    int rounds = a.integer("rounds", 5);
    double rtt = a.real("rtt-ms", 0), rate = a.real("mbps", 0), timeout = a.real("timeout", 120);
    valid(!a.has("probe-input") || a.has("pipes"), "--probe-input requires --pipes on Linux");
    valid(!a.has("defer-decode") || a.has("probe-input"), "--defer-decode requires --probe-input");
    valid(!a.has("check-latency") || (rate > 0 && rounds >= 3),
          "--check-latency requires positive bandwidth and at least three rounds");
    valid(rounds > 0 && rtt >= 0 && rate >= 0 && timeout > 0,
          "use positive rounds and timeout, nonnegative RTT and bandwidth");
    deadline = now() + timeout;
    Pair data{run(a, false, rounds, rtt, rate), run(a, true, rounds, rtt, rate)};
    if (a.has("check-wire"))
        check_wire(rounds, data);
    if (a.has("check-latency"))
        check_latency(rtt, rate, data);
    if (a.has("defer-decode"))
        puts("Deferred pixel work: frame times end at commit receipt");
    printf("case     raw_bytes  zstd_bytes   saved  zstd/tiles%s\n",
           a.has("latency") ? "   raw_p50_ms  zstd_p50_ms" : "");
    for (auto &name : labels) {
        auto &raw = data[0].rows.at(name);
        auto &packed = data[1].rows.at(name);
        auto x = sum_rows(raw), y = sum_rows(packed);
        printf("%-6s %11lld %11lld %6.1f%% %11s", name.c_str(), (long long)x.size,
               (long long)y.size, 100 * (1. - double(y.size) / x.size),
               (to_string(y.compressed) + "/" + to_string(y.tiles)).c_str());
        if (a.has("latency"))
            printf("%13.2f%13.2f", med(raw, &Sample::ms), med(packed, &Sample::ms));
        puts("");
        for (int i = 0; i < rounds; i++)
            if (name == "large")
                require(packed[i].compressed && packed[i].size < raw[i].size,
                        "expected smaller ZSTD replay");
            else
                require(!packed[i].compressed, name + " did not fall back to raw");
    }
    printf("RGBA verified for both viewers, %d rounds each\n", rounds);
    if (a.has("probe-input")) {
        puts("large   cpu_p50_ms  key_p50_ms  key_before_end  pending_p50_bytes  path_bytes_mean  "
             "upstream_p50_ms  server_path_p50_ms  downstream_p50_ms");
        for (int m : {0, 1}) {
            auto &k = data[m].keys;
            double total = 0;
            int count = 0;
            for (auto &s : k) {
                total += s.total;
                count += s.pending > 0;
            }
            printf("%-6s %11.3f %11.3f %9d/%-5zu %18.1f %16.1f %16.3f %19.3f %18.3f\n",
                   m ? "zstd" : "raw", med(k, &Probe::cpu) / 1e6, med(k, &Probe::ms), count,
                   k.size(), med(k, &Probe::pending), total / k.size(), med(k, &Probe::up),
                   med(k, &Probe::path), med(k, &Probe::down));
        }
    }
    return 0;
}
int smoke_main(int argc, char **argv)
{
    Args args(argc, argv, "[BUILD_DIR]", "", "");
    valid(args.pos.size() <= 1, "expected [BUILD_DIR]");
    fs::path build = args.pos.empty() ? root / "build" : fs::absolute(args.pos[0]);
    require(N2T_CAP_REMOTE_REPLAY == 0x0200, "wrong REMOTE_REPLAY bit");
    deadline = now() + 20;
    Temp tmp;
    auto sock = tmp.path / "server.sock";
    Child server({build / "n2t-server", "--socket", sock}, {}, {{"XDG_CONFIG_HOME", tmp.path}});
    wait_socket(sock, server);
    vector<Num> sizes;
    for (string name : {"default", "hinted", "no-zstd"}) {
        Child bridge({build / "n2t", "bridge", "--socket", sock});
        Peer v(move(bridge.out), move(bridge.in)), p(local(sock));
        p.ready(plugin);
        v.ready(viewer, 0, 0,
                N2T_CAP_RASTER_TILE | (name == "default" ? 0 : N2T_CAP_REMOTE_REPLAY) |
                    (name == "no-zstd" ? 0 : N2T_CAP_ZSTD),
                "bridge");
        auto id = setup(v, p, name, LW, LH);
        Image expected(LW, LH), actual(LW, LH);
        for (uint64_t seq : {1, 2}) {
            auto t = fixture(seq == 1 ? "warmup" : "tiny", seq - 1);
            expected.render(t.msg());
            auto before = v.wire;
            auto request = t.request(id, seq);
            send_all(p.wr, request);
            bool compressed = name == "hinted" && seq == 1;
            auto f = receive(v, id, seq, actual, compressed ? Mode::compressed : Mode::raw);
            auto n = v.wire - before;
            require(f.compressed == (compressed ? f.tiles : 0) && actual.pixels == expected.pixels,
                    name + " compression or RGBA mismatch");
            if (seq == 1)
                sizes.push_back(n);
            else {
                require(n == Num(request.size()), "expected one raw pixel and commit");
                cout << name << ": large=" << sizes.back() << " bytes tiny=" << n << " bytes\n";
            }
            v.send(n2t_frame_ack{seq, 1}, id);
            v.barrier();
        }
        v.wr.reset();
        bridge.wait();
    }
    require(sizes[1] < sizes[0] && sizes[0] == sizes[2], "unexpected bridge sizes");
    cout << "PASS bridge replay: identical RGBA\n";
    return 0;
}
void test_replay()
{
    auto data = load(archive / "zstd-replay.json");
    if (data["libzstd"].asString() == ZSTD_versionString()) {
        int rounds = data["method"]["rounds_per_viewer"].asInt();
        auto ref = reference(rounds);
        for (auto &name : labels) {
            auto a = sum_rows(ref[0].rows[name]), b = sum_rows(ref[1].rows[name]);
            auto c = data["cases"][name];
            require(int(ref[0].rows[name].size()) == rounds && a.size == c["raw_bytes"].asInt64() &&
                        b.size == c["zstd_viewer_bytes"].asInt64() &&
                        a.size - b.size == c["saved_bytes"].asInt64() &&
                        abs(100. * (a.size - b.size) / a.size - c["saved_percent"].asDouble()) <
                            1e-7 &&
                        b.tiles == c["total_tiles"].asInt() &&
                        b.compressed == c["compressed_tiles"].asInt(),
                    "archive " + name);
        }
    } else
        cerr << "SKIP compression archive requires libzstd " << data["libzstd"] << "\n";
    auto r = reference(2);
    auto check = [&] { check_wire(2, r); };
    check();
    r[0].rows["tiny"][0] = {104, 2, 0};
    expect_error("raw tiny round 1", check);
    r[0].rows["tiny"][0] = {62, 1, 0};
    r[1].rows["large"][0].size++;
    r[1].rows["large"][1].size--;
    expect_error("Zstd large round 1", check);
    Pair good;
    good[0].rows["large"].assign(3, {25000, 1, 0, 150});
    good[1].rows["large"].assign(3, {250, 1, 1, 51});
    for (int i : {0, 1})
        good[i].keys.assign(3, {0, 52, double(!i), 0, 50.1, 1, .9});
    auto bad = good;
    auto latency = [&] { check_latency(100, 2, bad); };
    bad[0].keys[0] = {0, 200, 0, 0, 50.1, 149, .9};
    latency();
    bad[0].keys[1] = bad[0].keys[0];
    expect_error("before raw replay ends", latency);
    bad = good;
    bad[1].rows["large"][0].ms = 1000;
    latency();
    bad[1].rows["large"][1].ms = 150;
    expect_error("median", latency);
    bad = good;
    bad[0].rows["large"][1].ms = 149;
    expect_error("raw large round 2", latency);
    bad = good;
    bad[1].rows["tiny"] = {{62, 1, 0, 1}};
    expect_error("Zstd tiny", latency);
    bad = good;
    bad[0].keys[2].up = 50;
    expect_error("raw key round 3", latency);
    for (string option : {"--mbps", "--rtt-ms", "--timeout"}) {
        Child c({bin / "zstd_replay", "unused", option, option == "--rtt-ms" ? "inf" : "nan"}, {},
                {}, {}, {}, true);
        auto line = c.line();
        while (!c.done())
            usleep(1000);
        require(c.status == 512 && line.find("must be finite") != string::npos,
                "nonfinite " + option);
    }
    Counts d{19, 24707, 3145786, 19};
    for (int pos : {0, 15447, 24707})
        require(probe_counts(d, 3145786, 19, pos) == pair<Num, Num>{24707 - pos, 3170531},
                "probe counts");
    for (int i : {0, 2, 3}) {
        auto extra = d;
        extra[i]++;
        expect_error("traffic", [&] { probe_counts(extra, 3145786, 19, 0); });
    }
    Pipe a, b;
    Peer v(move(a.rd), move(b.wr)), p(move(b.rd), move(a.wr));
    string z(64, 0);
    z.resize(ZSTD_compress(z.data(), 64, "rgba", 4, 1));
    send_all(p.wr,
             encode(n2t_raster_tile{0, 0, 1, 1, 1, 4, bytes(z)}, 7, N2T_FLAG_COMPRESSED_ZSTD));
    p.send(n2t_frame_commit{1}, 7);
    Image img(1, 1);
    auto frame = receive(v, 7, 1, img, Mode::compressed, true);
    require(frame.tiles == 1 && frame.compressed == 1 && img.pixels == string(4, 0),
            "deferred pixels");
    frame.render(img);
    require(img.pixels == "rgba", "decode");
    Direction legs[4];
    legs[2].total = 999;
    legs[1].total = 111;
    legs[0].last_write = 1.125;
    legs[3].last_read = 1.375;
    auto run_probe = [&] {
        double t = .5;
        return probe(v, v, 7, 4, legs, 1000, [&] { return t += .5; });
    };
    p.send(key(4), 7);
    auto result = async(launch::async, run_probe);
    pollfd fd{p.rd, POLLIN, 0};
    require(!poll(&fd, 1, 10), "early key");
    {
        lock_guard g(legs[2].lock);
        legs[2].total++;
        legs[2].changed.notify_all();
    }
    auto s = result.get();
    p.expect_key(4, 7);
    require(s.position == 111 && s.ms == 500 && s.up == 125 && s.path == 250 && s.down == 125,
            "probe timing");
    p.send(key(4), 7);
    legs[0].last_write = 1.625;
    s = run_probe();
    p.expect_key(4, 7);
    require(s.ms == 500 && s.up == 375 && s.path == 0 && s.down == 125, "late write timestamp");
    p.send(key(5), 7);
    expect_error("expected key", run_probe);
    p.send(key(4), 7);
    legs[0].last_write = 0;
    expect_error("relay timestamps", run_probe);
    Pipe from, to;
    Direction leg;
    leg.start(move(from.rd), move(to.wr), 0, 0);
    send_all(from.wr, "a");
    leg.wait_for(1);
    auto first = leg.stamp(false);
    send_all(from.wr, "bc");
    leg.wait_for(3);
    require(exact(to.rd, 3) == "abc" && leg.count() == 3 && leg.stamp(false) > first &&
                leg.stamp(false) >= leg.stamp(true) && leg.stamp(true) > first,
            "split key");
}
