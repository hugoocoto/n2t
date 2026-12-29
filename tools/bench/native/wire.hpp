#pragma once
#include "relay.hpp"
#include "n2t_proto.h"
#include <sstream>
#include <zstd.h>
using Id = uint32_t;
constexpr Id W = 256, H = 192, LW = 1024, LH = 768;
constexpr auto viewer = N2T_CLIENT_ROLE_VIEWER, plugin = N2T_CLIENT_ROLE_PLUGIN;
constexpr uint64_t caps = N2T_CAP_RASTER_TILE | N2T_CAP_DRAW_LIST;
inline n2t_string str(const string &s)
{
    return {s.data(), Id(s.size())};
}
inline n2t_bytes bytes(const string &s)
{
    return {(const uint8_t *)s.data(), Id(s.size())};
}
inline uint8_t *buf(string &s)
{
    return (uint8_t *)s.data();
}
template <class T> struct Codec;
#define CODEC(t, op)                                                                               \
    template <> struct Codec<n2t_##t> {                                                            \
        static constexpr auto encode = n2t_encode_##t;                                             \
        static constexpr auto decode = n2t_decode_##t;                                             \
        static constexpr auto code = N2T_OP_##op;                                                  \
    }
CODEC(hello, HELLO);
CODEC(hello_ack, HELLO_ACK);
CODEC(capabilities, CAPABILITIES);
CODEC(ping, PING);
CODEC(pong, PONG);
CODEC(error, ERROR);
CODEC(session_create, SESSION_CREATE);
CODEC(session_attach, SESSION_ATTACH);
CODEC(surface_create, SURFACE_CREATE);
CODEC(surface_configure, SURFACE_CONFIGURE);
CODEC(surface_attach, SURFACE_ATTACH);
CODEC(surface_title, SURFACE_TITLE);
CODEC(raster_tile, RASTER_TILE);
CODEC(frame_ack, FRAME_ACK);
CODEC(frame_commit, FRAME_COMMIT);
CODEC(key_event, KEY_EVENT);
CODEC(text_input, TEXT_INPUT);
CODEC(draw_list, DRAW_LIST);
#undef CODEC
template <class T> string encode(T msg, Id target = 0, int flags = 0)
{
    size_t len = 128;
    if constexpr (is_same_v<T, n2t_raster_tile>)
        len += msg.pixels.len;
    string s(len, 0);
    int n = Codec<T>::encode(buf(s) + 12, len - 12, &msg);
    require(n >= 0, "encode failed");
    if constexpr (is_same_v<T, n2t_frame_commit>)
        flags = N2T_FLAG_END_OF_FRAME;
    n2t_header h{Id(n), Codec<T>::code, uint16_t(flags), target};
    require(n2t_encode_header(buf(s), 12, &h) == 12, "encode header failed");
    s.resize(12 + n);
    return s;
}
struct Packet {
    n2t_header h{};
    string data;
    template <class T> T as() const
    {
        T v{};
        require(h.opcode == Codec<T>::code &&
                    Codec<T>::decode(&v, bytes(data).data, data.size()) == int(data.size()),
                "expected " + string(n2t_opcode_name(Codec<T>::code)) + ", got opcode " +
                    to_string(h.opcode));
        return v;
    }
};
inline n2t_key_event key(Id k)
{
    return {k, 0, N2T_KEY_ACTION_PRESS};
}
struct Peer {
    FD rd, wr;
    Num wire = 0;
    Peer() = default;
    Peer(FD r, FD w) : rd(move(r)), wr(move(w))
    {
        nonblock(rd);
        nonblock(wr);
    }
    explicit Peer(FD s) : rd(move(s)), wr(duplicate(rd)) { nonblock(rd); }
    template <class T> void send(T msg, Id target = 0) { send_all(wr, encode(msg, target)); }
    Packet receive()
    {
        Packet p;
        auto s = exact(rd, 12);
        require(n2t_decode_header(&p.h, buf(s), 12) == 12, "invalid header");
        p.data = exact(rd, p.h.payload_len);
        wire += 12 + p.data.size();
        if (p.h.opcode == N2T_OP_ERROR) {
            auto e = p.as<n2t_error>();
            throw runtime_error("server error: " + string(e.message.data, e.message.len));
        }
        return p;
    }
    template <class T> T expect(Id id = 0)
    {
        auto p = receive();
        require(p.h.target_id == id, "unexpected target");
        return p.as<T>();
    }
    void barrier(bool metadata = false)
    {
        send(n2t_ping{1234});
        while (true) {
            auto p = receive();
            if (metadata)
                switch (p.h.opcode) {
                case N2T_OP_SURFACE_CREATE:
                    p.as<n2t_surface_create>();
                    continue;
                case N2T_OP_SURFACE_CONFIGURE:
                    p.as<n2t_surface_configure>();
                    continue;
                case N2T_OP_SURFACE_ATTACH:
                    p.as<n2t_surface_attach>();
                    continue;
                case N2T_OP_SURFACE_TITLE:
                    p.as<n2t_surface_title>();
                    continue;
                }
            require(!p.h.target_id && p.as<n2t_pong>().nonce == 1234, "bad readiness probe");
            return;
        }
    }
    void ready(uint8_t role, Id w = W, Id h = H, uint64_t features = caps,
               string name = "pathbench")
    {
        send(n2t_hello{N2T_MAGIC_U32, N2T_VERSION_MAJOR, N2T_VERSION_MINOR, features, role,
                       str(name)});
        auto a = expect<n2t_hello_ack>();
        require(a.magic == N2T_MAGIC_U32 && a.major == N2T_VERSION_MAJOR &&
                    a.minor <= N2T_VERSION_MINOR && a.caps == features && a.role == role &&
                    a.client_id,
                "bad HELLO_ACK");
        send(n2t_capabilities{features, N2T_MAX_PAYLOAD_LEN});
        auto l = expect<n2t_capabilities>();
        require(l.caps == features && (!w || l.max_payload_len >= 4 * w * h + 26),
                "insufficient capabilities");
        barrier();
    }
    Id session(string name)
    {
        send(n2t_session_create{0, str(name)});
        auto id = expect<n2t_session_create>().session_id;
        require(id, "invalid session");
        return id;
    }
    Id surface(Id id, Id w, Id h)
    {
        send(n2t_surface_create{0, w, h, 1}, id);
        auto s = expect<n2t_surface_create>(id).surface_id;
        require(s, "invalid surface");
        return s;
    }
    void expect_key(Id k, Id id)
    {
        auto e = expect<n2t_key_event>(id);
        require(e.hid_usage == k && !e.modifiers && e.action == N2T_KEY_ACTION_PRESS,
                "expected key " + to_string(k));
    }
};
inline pair<double, Num> key_progress(Direction &downstream, const function<double()> &clock)
{
    lock_guard g(downstream.lock);
    downstream.check();
    return {clock(), downstream.total};
}
inline Id setup(Peer &v, Peer &p, string name, Id w, Id h)
{
    Id id = v.session(name);
    p.send(n2t_session_attach{0}, id);
    Id s = p.surface(id, w, h);
    v.barrier(true);
    return s;
}
struct Rect {
    int x, y;
    Id w, h;
};
constexpr Rect patch{91, 63, 32, 24};
struct Tile {
    Rect rect;
    string pixels;
    Tile(Rect r, int shade) : rect(r), pixels(4 * r.w * r.h, 0)
    {
        for (size_t i = 0; i < pixels.size(); i += 4) {
            pixels[i] = shade;
            pixels[i + 1] = shade ^ 85;
            pixels[i + 2] = shade ^ 170;
            pixels[i + 3] = char(255);
        }
    }
    n2t_raster_tile msg() const
    {
        return {rect.x, rect.y, rect.w, rect.h, N2T_PIXEL_FORMAT_RGBA8, rect.w * 4, bytes(pixels)};
    }
    string request(Id id, uint64_t seq) const
    {
        return encode(msg(), id) + encode(n2t_frame_commit{seq}, id);
    }
};
struct Image {
    Id w, h;
    string pixels;
    Image(Id width = W, Id height = H) : w(width), h(height), pixels(4 * w * h, 0) {}
    void validate(n2t_raster_tile t) const
    {
        require(t.format == N2T_PIXEL_FORMAT_RGBA8 && t.w && t.w <= w && t.h && t.h <= h &&
                    t.x >= 0 && Id(t.x) <= w - t.w && t.y >= 0 && Id(t.y) <= h - t.h &&
                    t.stride == 4 * t.w,
                "invalid output tile");
    }
    void render(n2t_raster_tile t, bool compressed = false)
    {
        validate(t);
        auto n = t.h * t.stride;
        string decoded;
        if (compressed) {
            decoded.resize(n);
            require(ZSTD_decompress(decoded.data(), n, t.pixels.data, t.pixels.len) == n,
                    "bad ZSTD tile");
            t.pixels = bytes(decoded);
        }
        require(n == t.pixels.len, "wrong decoded size");
        for (Id i = 0; i < t.h; i++)
            memcpy(pixels.data() + 4 * ((t.y + i) * w + t.x), t.pixels.data + i * t.stride,
                   t.stride);
    }
};
struct Frame {
    double end = 0;
    int tiles = 0, compressed = 0;
    string commands;
    vector<Packet> deferred;
    void render(Image &img)
    {
        for (auto &p : deferred)
            img.render(p.as<n2t_raster_tile>(), p.h.flags);
        deferred.clear();
    }
};
enum class Mode { raw, snapshot, draw, compressed };
inline Frame receive(Peer &v, Id id, uint64_t seq, Image &img, Mode mode = Mode::raw,
                     bool defer = false)
{
    Frame f;
    while (true) {
        auto p = v.receive();
        auto h = p.h;
        require(h.target_id == id, "unexpected frame target");
        if (h.opcode == N2T_OP_FRAME_COMMIT) {
            require(f.tiles && h.flags == N2T_FLAG_END_OF_FRAME &&
                        p.as<n2t_frame_commit>().sequence == seq,
                    "invalid commit " + to_string(seq));
            f.end = now();
            return f;
        }
        require(!h.flags || (mode == Mode::compressed && h.flags == N2T_FLAG_COMPRESSED_ZSTD),
                "unexpected flags");
        if (mode == Mode::snapshot && !f.tiles && h.opcode == N2T_OP_SURFACE_CONFIGURE) {
            auto c = p.as<n2t_surface_configure>();
            require(c.width == img.w && c.height == img.h && c.scale == 1,
                    "unexpected snapshot geometry");
            auto title = v.receive();
            require(title.h.target_id == id && !title.h.flags &&
                        title.as<n2t_surface_title>().title.len == 0,
                    "unexpected snapshot title");
            mode = Mode::raw;
            continue;
        }
        if (mode == Mode::draw) {
            require(!f.tiles, "second draw list");
            auto d = p.as<n2t_draw_list>().commands;
            f.commands.assign((const char *)d.data, d.len);
        } else {
            require(h.opcode == N2T_OP_RASTER_TILE, "unexpected frame");
            auto t = p.as<n2t_raster_tile>();
            img.validate(t);
            if (h.flags)
                f.compressed++;
            if (defer)
                f.deferred.push_back(move(p));
            else
                img.render(t, h.flags);
        }
        ++f.tiles;
    }
}
struct CPU {
    clockid_t clock{};
    Num previous = -1;
    void attach(pid_t pid) { require(!clock_getcpuclockid(pid, &clock), "cannot get CPU clock"); }
    Num boundary()
    {
        timespec ts{};
        checked(clock_gettime(clock, &ts));
        Num n = ts.tv_sec * 1000000000LL + ts.tv_nsec;
        auto prev = exchange(previous, n);
        require(n >= prev, "CPU clock moved backwards");
        return prev < 0 ? -1 : n - prev;
    }
};
struct Rig {
    Temp tmp;
    unique_ptr<Child> server;
    CPU cpu;
    array<Peer, 4> peers;
    array<Direction, 8> legs;
    int port = 0;
    fs::path listener_fd, listener_socket;
    bool find_listener(pid_t pid)
    {
        auto proc = fs::path("/proc") / to_string(pid);
        ifstream table(proc / "net/tcp");
        require(bool(table), "TCP benchmarks need readable Linux procfs");
        ostringstream address;
        address << uppercase << hex << setfill('0') << setw(8) << htonl(INADDR_LOOPBACK)
                << ':' << setw(4) << port;
        string line, field, local_address, state, inode;
        while (getline(table, line)) {
            istringstream row(line);
            if (!(row >> field >> local_address >> field >> state) || state != "0A" ||
                local_address != address.str())
                continue;
            // /proc/PID/net/tcp covers the namespace. Require a matching open child FD.
            require(bool(row >> field >> field >> field >> field >> field >> inode),
                    "invalid TCP listener record");
            auto link = "socket:[" + inode + "]";
            for (auto &entry : fs::directory_iterator(proc / "fd")) {
                error_code ec;
                if (fs::read_symlink(entry.path(), ec) == link) {
                    listener_fd = entry.path();
                    listener_socket = link;
                    return true;
                }
            }
        }
        return false;
    }
    FD connect_server()
    {
        auto connection = tcp(port);
        require(fs::read_symlink(listener_fd) == listener_socket && !server->done(),
                "server TCP listener changed");
        return connection;
    }
    double rtt, rate;
    Rig(string binary, bool pipes, double ms, double mbps, bool costs = false, int count = 2,
        bool local_plugin = false)
        : rtt(ms), rate(mbps)
    {
        if (pipes) {
            vector<int> pass;
            Strings args{binary};
            vector<Pipe> links(count * 4);
            for (int i = 0; i < count; i++) {
                auto f = &links[4 * i];
                pass.push_back(f[0].rd);
                pass.push_back(f[1].wr);
            }
            for (int f : pass)
                args.push_back(to_string(f));
            server = make_unique<Child>(args, fs::path{}, Env{}, pass);
            require(server->line() == "ready", "pipe-server startup failed");
            for (int i = 0; i < count; i++) {
                auto f = &links[4 * i];
                peers[i] = Peer(move(f[3].rd), move(f[2].wr));
                bool direct = local_plugin && i == 1;
                legs[2 * i].start(move(f[2].rd), move(f[0].wr), direct ? 0 : rtt,
                                  direct ? 0 : rate);
                legs[2 * i + 1].start(move(f[1].rd), move(f[3].wr), direct ? 0 : rtt,
                                      direct ? 0 : rate);
            }
        } else {
            FD reservation(listen_tcp(port));
            require(find_listener(getpid()), "cannot verify reserved TCP listener");
            auto cfg = tmp.path / "config.lua";
            save(cfg, "Config = {}\n");
            reservation.reset();
            server = make_unique<Child>(Strings{binary, "--config", cfg, "--socket",
                                                tmp.path / "server.sock", "--tcp-bind", "127.0.0.1",
                                                "--tcp-port", to_string(port)});
            while (!server->done() && !find_listener(server->pid)) {
                remaining(deadline);
                usleep(10000);
            }
            require(!server->done(), "server startup failed");
        }
        if (costs)
            cpu.attach(server->pid);
    }
    double connected = 0;
    double connect_peer(int i, bool direct = false)
    {
        if (!port) {
            connected = now();
            return 0;
        }
        if (direct) {
            peers[i] = Peer(connect_server());
            return 0;
        }
        int front;
        FD listener(listen_tcp(front));
        double t = now();
        peers[i] = Peer(tcp(front));
        connected = now();
        double ms = (connected - t) * 1000;
        auto client = accept_one(listener);
        auto back = connect_server();
        legs[2 * i].start(duplicate(client), duplicate(back), rtt, rate);
        legs[2 * i + 1].start(move(back), move(client), rtt, rate);
        return ms;
    }
    void finish()
    {
        for (auto &d : legs) {
            d.stop();
            d.check();
        }
        server->stop();
        require(server->status == 0, "server exited with status " + to_string(server->status));
    }
};
inline int frame_bytes(int w, int h, int tiles = 1)
{
    return w * h * 4 + tiles * (encode(Tile({0, 0, 1, 1}, 1).msg()).size() - 4) +
           encode(n2t_frame_commit{1}).size();
}
inline int metadata_size()
{
    return encode(n2t_surface_configure{W, H, 1}).size() +
           encode(n2t_surface_title{str("")}).size();
}
