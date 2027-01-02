#include "pair.hpp"
extern "C" {
#include "n2t_server.h"
#include "n2t_io_internal.h"
#include <qrcodegen/qrcodegen.h>
}
#include <arpa/inet.h>
#include <charconv>
#include <fstream>
#include <ifaddrs.h>
#include <memory>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <pwd.h>
#include <sodium.h>
#include <sstream>
#include <strings.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <termios.h>

namespace cli
{
namespace
{
constexpr char usage[] = R"(usage: n2t pair [--host HOST [--alt HOST] | --tailscale] [--port PORT] [--gui | --uri | --json]
                [--iroh Z32 | --no-iroh]
                [--user USER] [--hostkey SHA256:FINGERPRINT] [--no-enroll] [--authorized-keys PATH]
       n2t pair --import - [--name NAME]
       n2t pair 'n2t://pair?...' [--name NAME]
       n2t pair --tcp [--config FILE] [--pin HEX] [--psk-stdin] [--host HOST | --tailscale]
                [--port PORT] [--gui | --uri | --json]

Show a pairing QR in the terminal or use --gui to open a window.
SSH defaults to LAN, port 22, current user and local Ed25519 host key.
When both networks are detected, the default SSH QR includes LAN and Tailscale.
Live local SSH pairing reuses n2t-iroh on the same SSH port or starts it
when installed. It needs an absolute XDG_RUNTIME_DIR and may contact
discovery and relay services. The manager restores the saved loopback address and port.
Use --no-iroh or set N2T_IROH_AUTO=0 to skip automatic startup and omit
the ID even when the daemon is running. For remote hosts, supply their
own 52-character z-base-32 endpoint ID with --iroh, even when offline.
Without n2t-iroh, desktop import uses a direct SSH address when available.
Press Tab during enrollment or in the GUI for older cards, or use --no-iroh
for one address (v1) or two (v2).
--alt adds a second SSH host to --host. Dual enrollment requires two specific IPv4 addresses.
SSH pairing allows 120 seconds to add one device's key. Keep the QR and URI private.
On a second desktop, run n2t pair --import - and paste the URI at the hidden
prompt to keep it out of shell history and process arguments.
--authorized-keys sets the local key file (default $HOME/.ssh/authorized_keys).
--no-enroll, --uri and --json disable key enrollment and never start Iroh.
--tailscale selects the local Tailscale address. Use --host for a fixed address.
TCP uses Config.server from the server Lua config. --pin overrides the public
key and --psk-stdin reads one 64-digit hex PSK privately from standard input.
Without tcp_bind, use --host or --tailscale. Loopback binds require --host.
Wildcard binds use the detected LAN address by default.
--json prints public metadata only. --uri prints the full pairing URI.
Keep TCP QR codes and URIs private. They contain the PSK.
)";

Env options(const Args &args)
{
    Env flags;
    for (size_t i = 0; i < args.size(); ++i) {
        const auto &arg = args[i];
        auto eq = arg.find('=');
        auto key = arg.substr(0, eq);
        string value;
        if (has({"--host", "--alt", "--port", "--user", "--hostkey", "--pin", "--config",
                 "--authorized-keys", "--iroh"}, key)) {
            if (eq == string::npos) {
                if (++i == args.size() || args[i].rfind("--", 0) == 0)
                    throw runtime_error(key + " requires a value");
                value = args[i];
            } else
                value = arg.substr(eq + 1);
            if (value.empty())
                throw runtime_error(key + " requires a value");
        } else if (!has({"--tcp", "--tailscale", "--psk-stdin", "--gui", "--uri", "--json",
                         "--no-enroll", "--no-iroh"}, arg))
            throw runtime_error("invalid pairing argument (see n2t pair --help)");
        if (!flags.emplace(key, value).second)
            throw runtime_error("duplicate " + key);
    }
    if (flags.count("--gui") + flags.count("--uri") + flags.count("--json") > 1)
        throw runtime_error("choose only one of --gui, --uri and --json");
    if (flags.count("--host") && flags.count("--tailscale"))
        throw runtime_error("choose either --host or --tailscale");
    if (flags.count("--alt") && (!flags.count("--host") || flags.count("--tcp")))
        throw runtime_error("--alt requires --host with SSH");
    if (flags.count("--iroh") && flags.count("--no-iroh"))
        throw runtime_error("choose either --iroh or --no-iroh");
    if (flags.count("--tcp")) {
        if (flags.count("--user") || flags.count("--hostkey") || flags.count("--authorized-keys") ||
            flags.count("--iroh") || flags.count("--no-iroh"))
            throw runtime_error("--user, --hostkey, --authorized-keys and Iroh options are for SSH only");
    } else if (flags.count("--pin") || flags.count("--config") || flags.count("--psk-stdin"))
        throw runtime_error("--pin, --config and --psk-stdin require --tcp");
    return flags;
}

constexpr char alnum[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789";
constexpr char hex[] = "0123456789abcdefABCDEF";

bool valid_iroh(const string &id)
{
    // Only one bit remains in the final z-base-32 digit of a 32-byte ID.
    return id.size() == 52 && (id.back() == 'y' || id.back() == 'o') &&
           id.find_first_not_of("ybndrfg8ejkmcpqxot1uwisza345h769") == string::npos;
}

bool same_user(int fd)
{
    uint64_t uid;
    return !n2t_plat_peer_uid(fd, &uid) && uid == geteuid();
}

string iroh_request(const string &dir, const string &request, double end = 0)
{
    try {
        auto fd = connect_to(dir + "/iroh.sock", SOCK_STREAM, 1);
        if (!same_user(fd))
            return {};
        send_data(fd, request + "\n");
        const double deadline = end ? std::min(end, now() + 0.5) : now() + 0.5;
        string reply;
        while (reply.size() < 60) {
            int ms = int((deadline - now()) * 1000);
            if (ms <= 0 || !readable(fd, ms))
                break;
            auto block = packet_data(fd, 60 - reply.size());
            if (block.empty())
                break;
            reply += block;
            if (reply.find('\n') != string::npos)
                return reply;
        }
    } catch (const runtime_error &) {
        // The helper is optional, including when its control socket is stale.
    }
    return {};
}

string find_iroh_program()
{
    auto available = [](const fs::path &path) {
        std::error_code ec;
        return path.is_absolute() && fs::is_regular_file(path, ec) && !access(path.c_str(), X_OK);
    };
    auto sibling = binary.parent_path() / "n2t-iroh";
    if (available(sibling))
        return sibling.string();
    std::istringstream paths(env("PATH"));
    for (string dir; std::getline(paths, dir, ':');) {
        auto path = fs::path(dir) / "n2t-iroh";
        if (available(path))
            return path.string();
    }
    return {};
}

const string &iroh_program()
{
    static const string program = find_iroh_program();
    return program;
}

string local_id(const string &reply, int port)
{
    auto id = reply.substr(0, 52);
    return valid_iroh(id) && reply == id + " " + to_string(port) + "\n" ? id : "";
}

uint32_t positive_decimal(std::string_view value)
{
    if (value.empty() || value.front() == '0')
        return 0;
    uint32_t number{};
    const auto end = value.data() + value.size();
    auto result = std::from_chars(value.data(), end, number);
    return result.ec == std::errc{} && result.ptr == end ? number : 0;
}

std::pair<string, uint16_t> saved_iroh_address()
{
    fs::path state = env("XDG_STATE_HOME");
    if (!state.is_absolute())
        state = fs::path(env("HOME")) / ".local/state";
    if (!state.is_absolute())
        return {};
    Fd dir(open((state / "n2t").c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC));
    struct stat st{};
    if (dir < 0 || fstat(dir, &st) || st.st_uid != getuid() || (st.st_mode & 077))
        return {};
    Fd marker(openat(dir, "iroh.enabled", O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK | O_NOCTTY));
    char buf[sizeof "[::1%4294967295]:65535\n"];
    if (marker < 0 || fstat(marker, &st) || !S_ISREG(st.st_mode) || st.st_uid != getuid() ||
        st.st_nlink != 1 || (st.st_mode & 07777) != 0600 || st.st_size >= off_t(sizeof buf))
        return {};
    auto n = read(marker, buf, sizeof buf);
    if (n < 0 || n != st.st_size)
        return {};
    if (!n)
        return {"127.0.0.1", 22}; // Legacy markers were empty.
    if (buf[n - 1] != '\n')
        return {};
    std::string_view line(buf, n - 1);
    string host = "127.0.0.1";
    if (auto colon = line.rfind(':'); colon != string::npos) {
        host = line.substr(0, colon);
        line.remove_prefix(colon + 1);
        if (host.rfind("[::1%", 0) == 0 && host.back() == ']') {
            if (!positive_decimal(std::string_view(host).substr(5, host.size() - 6)))
                return {};
        } else if (host != "[::1]") {
            in_addr ip;
            char text[INET_ADDRSTRLEN];
            if (inet_pton(AF_INET, host.c_str(), &ip) != 1 || (ntohl(ip.s_addr) >> 24) != 127 ||
                !inet_ntop(AF_INET, &ip, text, sizeof text) || host != text)
                return {};
        }
    }
    auto port = positive_decimal(line);
    if (!port || port > UINT16_MAX)
        return {};
    return {host, port};
}

void reap_iroh_starter(pid_t &pid)
{
    if (!pid)
        return;
    auto result = waitpid(pid, nullptr, WNOHANG);
    if (result > 0 || (result < 0 && errno == ECHILD))
        pid = 0;
}

string ensure_iroh_daemon(const string &dir, int ssh_port, const string &host, pid_t *live_starter = nullptr)
{
    const double end = now() + 3;
    auto reply = iroh_request(dir, "ID", end);
    if (!reply.empty())
        return local_id(reply, ssh_port);
    auto program = iroh_program();
    if (program.empty())
        return {};
    try {
        Fd sink(check(open("/dev/null", O_WRONLY | O_CLOEXEC)));
        Process daemon({program, "serve", "--ssh-addr", host + ":" + to_string(ssh_port)});
        daemon.daemon = true;
        daemon.dup_fds.emplace_back(sink, STDERR_FILENO);
        PendingViewer starter;
        starter.pid = daemon.spawn();
        while (now() < end) {
            usleep(50000);
            reply = iroh_request(dir, "ID", end);
            // A competing starter may hold the runtime lock before its socket is ready.
            reap_iroh_starter(starter.pid);
            if (!reply.empty()) {
                auto id = local_id(reply, ssh_port);
                if (!id.empty()) {
                    // A competitor may serve ID before our starter exits.
                    if (live_starter)
                        *live_starter = starter.pid;
                    starter.pid = 0;
                }
                return id;
            }
        }
    } catch (const runtime_error &) {
        // Direct SSH pairing also works without the optional executable.
    }
    return {};
}
} // namespace

void restore_iroh_daemon()
{
    const string runtime = env("XDG_RUNTIME_DIR");
    if (env("N2T_IROH_AUTO") == "0" || !fs::path(runtime).is_absolute())
        return;
    auto [host, port] = saved_iroh_address();
    if (port)
        ensure_iroh_daemon(runtime + "/n2t", port, host);
}

namespace
{
bool valid_host(const string &host)
{
    if (host.empty() || host.size() > 255)
        return false;
    if (host.find(':') != string::npos) {
        auto zone = host.find('%');
        if (zone != string::npos && (zone + 1 == host.size() ||
            host.find_first_not_of(string(alnum) + "_.-", zone + 1) != string::npos))
            return false;
        in6_addr ip;
        return inet_pton(AF_INET6, host.substr(0, zone).c_str(), &ip) == 1;
    }
    if (host.back() != '.' && std::count(host.begin(), host.end(), '.') == 3 &&
        host.find_first_not_of("0123456789.") == string::npos) {
        in_addr ip;
        // Some inet_pton implementations accept leading zeros in IPv4 octets.
        char text[INET_ADDRSTRLEN];
        return inet_pton(AF_INET, host.c_str(), &ip) == 1 &&
               inet_ntop(AF_INET, &ip, text, sizeof text) && host == text;
    }
    if (host.find_first_not_of(string(alnum) + "_.-") != string::npos)
        return false;
    for (size_t start = 0; start < host.size();) {
        auto end = std::min(host.find('.', start), host.size());
        if (end == start || end - start > 63 || host[start] == '-' || host[end - 1] == '-')
            return false;
        start = end + 1;
    }
    return true;
}

uint16_t port_number(const string &value)
{
    if (value.size() <= 5 && value.find_first_not_of("0123456789") == string::npos) {
        int n = std::stoi(value);
        if (n > 0 && n <= UINT16_MAX)
            return n;
    }
    throw runtime_error("expected a port from 1 to 65535");
}

// UDP connect selects a source address without sending a packet.
uint32_t route_source(const char *target)
{
    Fd fd(n2t_socket(AF_INET, SOCK_DGRAM, 0));
    sockaddr_in peer{}, local{};
    peer.sin_family = AF_INET;
    peer.sin_port = htons(53);
    inet_pton(AF_INET, target, &peer.sin_addr);
    socklen_t len = sizeof local;
    if (fd < 0 || connect(fd, reinterpret_cast<sockaddr *>(&peer), sizeof peer) ||
        getsockname(fd, reinterpret_cast<sockaddr *>(&local), &len))
        return 0;
    return ntohl(local.sin_addr.s_addr);
}

bool shared_address(uint32_t ip)
{
    return (ip & 0xffc00000) == 0x64400000; // 100.64.0.0/10
}

bool lan_address(uint32_t ip)
{
    return (ip >> 24) && (ip >> 24) != 127 && (ip >> 24) < 224 &&
           (ip >> 16) != 0xa9fe && !shared_address(ip);
}

string address(uint32_t ip)
{
    if (!ip)
        return {};
    in_addr addr{htonl(ip)};
    char text[INET_ADDRSTRLEN];
    return inet_ntop(AF_INET, &addr, text, sizeof text) ? text : "";
}

struct Networks {
    string lan, tailscale;
};

Networks networks()
{
    uint32_t lan = route_source("192.0.2.1"), tail = 0;
    if (!lan_address(lan))
        lan = 0;
    ifaddrs *list = nullptr;
    if (!getifaddrs(&list)) {
        std::unique_ptr<ifaddrs, decltype(&freeifaddrs)> guard(list, freeifaddrs);
        for (auto *it = list; it; it = it->ifa_next) {
            if (!it->ifa_addr || it->ifa_addr->sa_family != AF_INET ||
                !(it->ifa_flags & IFF_UP) || (it->ifa_flags & IFF_LOOPBACK))
                continue;
            auto ip = ntohl(reinterpret_cast<sockaddr_in *>(it->ifa_addr)->sin_addr.s_addr);
            if (!lan && lan_address(ip))
                lan = ip;
            // A carrier can also assign 100.64/10. Require a Tailscale interface
            // or a tunnel that routes Tailscale's DNS address through this IP.
            if (shared_address(ip) && (!strncmp(it->ifa_name, "tailscale", 9) ||
                ((it->ifa_flags & IFF_POINTOPOINT) && route_source("100.100.100.100") == ip)))
                tail = ip;
        }
    }
    return {address(lan), address(tail)};
}

// OpenSSH hashes the wire-format string pair, including both length words.
constexpr char ed25519_prefix[] = "\0\0\0\x0b" "ssh-ed25519" "\0\0\0\x20";
using Ed25519Blob = unsigned char[sizeof ed25519_prefix - 1 + 32];

bool decode_key(std::string_view encoded, Ed25519Blob &blob)
{
    size_t size = 0;
    return encoded.size() == 68 &&
           !sodium_base642bin(blob, sizeof blob, encoded.data(), encoded.size(), nullptr, &size,
                              nullptr, sodium_base64_VARIANT_ORIGINAL) &&
           size == sizeof blob && !memcmp(blob, ed25519_prefix, sizeof ed25519_prefix - 1);
}

string fingerprint_of(const Ed25519Blob &blob)
{
    unsigned char digest[crypto_hash_sha256_BYTES];
    crypto_hash_sha256(digest, blob, sizeof blob);
    char text[sodium_base64_ENCODED_LEN(sizeof digest, sodium_base64_VARIANT_ORIGINAL_NO_PADDING)];
    return string("SHA256:") + sodium_bin2base64(text, sizeof text, digest, sizeof digest,
                                                sodium_base64_VARIANT_ORIGINAL_NO_PADDING);
}

string ssh_fingerprint()
{
    const string path = "/etc/ssh/ssh_host_ed25519_key.pub";
    std::ifstream input(path);
    if (!input)
        input.open(env("PREFIX", "/data/data/com.termux/files/usr") + path);
    string type, encoded;
    input.width(12);
    input >> type;
    input.width(69);
    input >> encoded;
    Ed25519Blob blob;
    if (type != "ssh-ed25519" || !decode_key(encoded, blob))
        throw runtime_error("cannot read the SSH Ed25519 host public key (use --hostkey)");
    return fingerprint_of(blob);
}

void ssh_defaults(PairCard &card, const Env &flags)
{
    card.transport = "ssh";
    card.port = 22;
    if (flags.count("--user"))
        card.user = flags.at("--user");
    else if (auto *user = getpwuid(getuid()))
        card.user = user->pw_name;
    if (card.user.empty() || card.user.size() > 255 || card.user.front() == '-' ||
        !std::all_of(card.user.begin(), card.user.end(), [](char c) { return c >= '!' && c <= '~'; }))
        throw runtime_error("invalid SSH user (use --user)");
    card.fingerprint = flags.count("--hostkey") ? flags.at("--hostkey") : ssh_fingerprint();
    if (card.fingerprint.size() != 50 || card.fingerprint.compare(0, 7, "SHA256:") ||
        card.fingerprint.find_first_not_of(string(alnum) + "+/", 7) != string::npos)
        throw runtime_error("expected an OpenSSH SHA256 fingerprint");
    if (flags.count("--iroh") && !valid_iroh(flags.at("--iroh")))
        throw runtime_error("expected a canonical 52-character z-base-32 Iroh endpoint ID");
}

volatile sig_atomic_t interrupted;

struct Prompt {
    termios saved{};
    static constexpr int signals[] = {SIGINT, SIGTERM, SIGHUP, SIGQUIT, SIGTSTP};
    struct sigaction previous[std::size(signals)]{};
    size_t installed = 0;
    bool hidden = false, prompted = false;
    uint32_t image = 0;

    void watch_signals()
    {
        interrupted = 0;
        struct sigaction action{};
        action.sa_handler = [](int sig) { interrupted = sig; };
        sigemptyset(&action.sa_mask);
        for (; installed < std::size(signals); ++installed)
            check(sigaction(signals[installed], &action, &previous[installed]));
    }

    void hide_if_terminal(const char *label = nullptr)
    {
        watch_signals();
        if (tcgetattr(STDIN_FILENO, &saved)) {
            if (errno == ENOTTY)
                return;
            throw runtime_error("cannot read terminal settings");
        }
        auto mode = saved;
        mode.c_lflag &= ~(ECHO | ECHONL);
        if (!label) {
            mode.c_lflag &= ~ICANON;
            mode.c_cc[VMIN] = 0;
            mode.c_cc[VTIME] = 0;
        }
        check(tcsetattr(STDIN_FILENO, label ? TCSAFLUSH : TCSANOW, &mode), "cannot hide terminal input");
        hidden = true;
        if (!label)
            return;
        if (tcgetattr(STDIN_FILENO, &mode) || (mode.c_lflag & (ECHO | ECHONL)))
            throw runtime_error("cannot hide terminal input");
        prompted = true;
        std::cerr << label << ": " << std::flush;
    }

    void restore(int action)
    {
        while (tcsetattr(STDIN_FILENO, action, &saved)) {
            if (errno != EINTR) {
                std::cerr << "\nn2t: cannot restore terminal settings";
                return;
            }
        }
        hidden = false;
    }

    void delete_image()
    {
        if (image) {
            std::cout << "\033_Ga=d,d=I,i=" << image << ",q=2\033\\" << std::flush;
            image = 0;
        }
    }

    ~Prompt()
    {
        delete_image();
        if (hidden)
            restore(TCSAFLUSH);
        if (prompted)
            std::cerr << "\n";
        while (installed) {
            --installed;
            sigaction(signals[installed], &previous[installed], nullptr);
        }
    }
};

template<size_t limit> struct PrivateLine {
    char value[limit + 2]{};
    ~PrivateLine() { sodium_memzero(value, sizeof value); }

    std::string_view read_line(const char *label)
    {
        Prompt prompt;
        prompt.hide_if_terminal(label);
        size_t n = 0;
        while (n < sizeof value && !interrupted) {
            if (prompt.hidden && !readable(STDIN_FILENO, 100))
                continue;
            auto count = read(STDIN_FILENO, value + n, 1);
            if (count < 0 && errno == EINTR)
                continue;
            if (count < 0)
                throw runtime_error(string("cannot read ") + label);
            if (!count || value[n] == '\n')
                break;
            ++n;
        }
        if (interrupted)
            throw runtime_error(string(label) + " input interrupted");
        if (n && value[n - 1] == '\r')
            --n;
        return {value, n};
    }
};

struct Psk : PrivateLine<64> {
    void read_line()
    {
        auto line = PrivateLine::read_line("TCP PSK");
        if (line.size() != 64 || line.find_first_not_of(hex) != string::npos)
            throw runtime_error("PSK must contain 64 hexadecimal digits");
        value[64] = '\0';
    }
};

struct ServerConfig {
    n2t_server_config cfg{};
    ~ServerConfig()
    {
        if (cfg.psk_hex)
            sodium_memzero(cfg.psk_hex, strlen(cfg.psk_hex));
        n2t_server_config_free(&cfg);
    }
};

string server_pin(const char *path)
{
    if (!path)
        throw runtime_error("set Config.server.crypto_key_path or supply --pin");
    n2t_keypair key{};
    int rc = n2t_server_load_key(path, &key);
    if (rc)
        throw std::system_error(-rc, std::generic_category(), "cannot load server key");
    char pin[65];
    sodium_bin2hex(pin, sizeof pin, key.pub, sizeof key.pub);
    sodium_memzero(&key, sizeof key);
    return pin;
}

bool wildcard_bind(const string &host)
{
    in_addr v4;
    in6_addr v6;
    bool loopback;
    if (inet_aton(host.c_str(), &v4)) {
        if (v4.s_addr == INADDR_ANY)
            return true;
        loopback = (ntohl(v4.s_addr) >> 24) == 127;
    } else if (inet_pton(AF_INET6, host.substr(0, host.find('%')).c_str(), &v6) == 1) {
        if (IN6_IS_ADDR_UNSPECIFIED(&v6) ||
            (IN6_IS_ADDR_V4MAPPED(&v6) && !v6.s6_addr[12] && !v6.s6_addr[13] &&
             !v6.s6_addr[14] && !v6.s6_addr[15]))
            return true;
        loopback = IN6_IS_ADDR_LOOPBACK(&v6) ||
                   (IN6_IS_ADDR_V4MAPPED(&v6) && v6.s6_addr[12] == 127);
    } else
        loopback = !strcasecmp(host.c_str(), "localhost") || !strcasecmp(host.c_str(), "localhost.");
    if (loopback)
        throw runtime_error("TCP listener is bound to loopback (use --host)");
    return false;
}

void tcp_defaults(PairCard &card, const Env &flags, Psk &psk)
{
    ServerConfig config;
    auto &cfg = config.cfg;
    if (n2t_server_config_defaults(&cfg))
        throw runtime_error("cannot initialize server config");
    const char *path = flags.count("--config") ? flags.at("--config").c_str() : cfg.config_path;
    if (path) {
        // Lua prints and parse errors can include the PSK or corrupt machine-readable output.
        Fd out(check(fcntl(STDOUT_FILENO, F_DUPFD_CLOEXEC, 3)));
        Fd err(check(fcntl(STDERR_FILENO, F_DUPFD_CLOEXEC, 3)));
        Fd sink(check(open("/dev/null", O_WRONLY | O_CLOEXEC)));
        bool failed = dup2(sink, STDOUT_FILENO) < 0 || dup2(sink, STDERR_FILENO) < 0 ||
                      n2t_server_config_load_lua(&cfg, path);
        fflush(stdout);
        fflush(stderr);
        int restored = dup2(out, STDOUT_FILENO);
        check(dup2(err, STDERR_FILENO));
        check(restored);
        if (failed)
            throw runtime_error("cannot load server config");
    }

    card.transport = "tcp";
    card.port = cfg.tcp_port;
    if (cfg.tcp_bind)
        card.host = cfg.tcp_bind;
    else if (!flags.count("--host") && !flags.count("--tailscale"))
        throw runtime_error("no Config.server.tcp_bind set (use --host or --tailscale)");
    card.fingerprint = flags.count("--pin") ? flags.at("--pin") : server_pin(cfg.crypto_key_path);
    if (card.fingerprint.size() != 64 || card.fingerprint.find_first_not_of(hex) != string::npos)
        throw runtime_error("PIN must contain 64 hexadecimal digits");
    if (!flags.count("--psk-stdin") && !flags.count("--json")) {
        if (!cfg.psk_hex)
            throw runtime_error("set Config.server.psk_hex or supply --psk-stdin");
        memcpy(psk.value, cfg.psk_hex, 64);
    }
}

size_t select_hosts(vector<PairCard> &cards, PairCard card, const Env &flags, bool toggle)
{
    const bool explicit_host = flags.count("--host");
    if (explicit_host)
        card.host = flags.at("--host");
    if (!card.host.empty() && !valid_host(card.host))
        throw runtime_error("invalid pairing host");
    if (flags.count("--alt")) {
        card.alt = flags.at("--alt");
        bool same = card.host.find('%') == string::npos
                        ? !strcasecmp(card.host.c_str(), card.alt.c_str()) : card.host == card.alt;
        if (!valid_host(card.alt) || same)
            throw runtime_error("expected a valid alternate host distinct from --host");
    }
    if (!explicit_host && !card.host.empty() && wildcard_bind(card.host))
        card.host.clear();
    if (!card.host.empty()) {
        if (flags.count("--tailscale") && networks().tailscale != card.host)
            throw runtime_error("TCP listener is not bound to the Tailscale address");
        cards.push_back(card);
        return 0;
    }

    auto hosts = networks();
    bool tail = flags.count("--tailscale");
    if (tail && hosts.tailscale.empty())
        throw runtime_error("no Tailscale address found (use --host)");
    if (!tail && hosts.lan.empty())
        throw runtime_error("no LAN address found (use --host or --tailscale)");
    if (card.transport == "ssh" && !tail && !hosts.tailscale.empty()) {
        card.network = "LAN + Tailscale";
        card.host = hosts.lan;
        card.alt = hosts.tailscale;
        cards.push_back(card);
        if (!toggle)
            return 0;
        card.alt.clear();
    }
    if (!hosts.lan.empty() && (!tail || (toggle && card.transport == "tcp"))) {
        card.network = "LAN";
        card.host = hosts.lan;
        cards.push_back(card);
    }
    if (!hosts.tailscale.empty() && (tail || toggle)) {
        card.network = "Tailscale";
        card.host = hosts.tailscale;
        cards.push_back(card);
    }
    return tail ? cards.size() - 1 : 0;
}

// Never infer ownership of a remote address from DNS or a wildcard dual listener.
bool local_host(const string &host)
{
    if (!strcasecmp(host.c_str(), "localhost"))
        return true;
    in_addr v4{};
    in6_addr v6{};
    unsigned scope = 0;
    bool ipv4 = inet_pton(AF_INET, host.c_str(), &v4) == 1;
    if (ipv4) {
        if ((ntohl(v4.s_addr) >> 24) == 127)
            return true;
    } else {
        auto pos = host.find('%');
        if (inet_pton(AF_INET6, host.substr(0, pos).c_str(), &v6) != 1)
            return false;
        if (pos != string::npos) {
            auto zone = host.substr(pos + 1);
            scope = zone.find_first_not_of("0123456789") == string::npos
                        ? positive_decimal(zone) : if_nametoindex(zone.c_str());
            if (!scope)
                return false;
        } else if (IN6_IS_ADDR_LINKLOCAL(&v6))
            return false;
        else if (IN6_IS_ADDR_LOOPBACK(&v6))
            return true;
    }
    ifaddrs *list = nullptr;
    if (getifaddrs(&list))
        return false;
    std::unique_ptr<ifaddrs, decltype(&freeifaddrs)> guard(list, freeifaddrs);
    for (auto *it = list; it; it = it->ifa_next) {
        auto *addr = it->ifa_addr;
        if (!addr || !(it->ifa_flags & IFF_UP))
            continue;
        if (ipv4 && addr->sa_family == AF_INET &&
            reinterpret_cast<sockaddr_in *>(addr)->sin_addr.s_addr == v4.s_addr)
            return true;
        if (!ipv4 && addr->sa_family == AF_INET6 &&
            IN6_ARE_ADDR_EQUAL(&reinterpret_cast<sockaddr_in6 *>(addr)->sin6_addr, &v6) &&
            (!scope || (it->ifa_name && if_nametoindex(it->ifa_name) == scope)))
            return true;
    }
    return false;
}

// Only register enrollment with a daemon serving the advertised ID and SSH port.
string add_iroh(vector<PairCard> &cards, const Env &flags, bool toggle, pid_t *live_starter)
{
    if (flags.count("--no-iroh"))
        return {};
    const auto &card = cards.front();
    string id, dir;
    if (flags.count("--iroh"))
        id = flags.at("--iroh");
    else {
        if (env("N2T_IROH_AUTO") == "0")
            return {};
        if (flags.count("--host") && (!local_host(card.host) || (!card.alt.empty() && !local_host(card.alt))))
            return {};
    }
    const string runtime = env("XDG_RUNTIME_DIR");
    const int port = card.port;
    if (fs::path(runtime).is_absolute() && (live_starter || id.empty())) {
        dir = runtime + "/n2t";
        auto local = live_starter && id.empty() ? ensure_iroh_daemon(dir, port, "127.0.0.1", live_starter)
                                                : local_id(iroh_request(dir, "ID"), port);
        if (id.empty())
            id = local;
        if (local != id)
            dir.clear();
    }
    if (id.empty())
        return {};
    if (toggle) {
        PairCard legacy = cards.front();
        cards.insert(cards.begin() + 1, legacy);
        if (flags.count("--alt")) {
            legacy.alt.clear();
            cards.push_back(legacy);
        }
    }
    cards.front().iroh = id;
    return dir;
}

string escape(const string &value)
{
    static const string unreserved = string(alnum) + "._~-";
    constexpr char digits[] = "0123456789ABCDEF";
    string encoded;
    for (unsigned char c : value) {
        if (unreserved.find(c) != string::npos)
            encoded += c;
        else
            encoded.append({'%', digits[c >> 4], digits[c & 15]});
    }
    return encoded;
}

// An options field can contain quoted spaces, escaped quotes and even key-like text.
bool same_key(std::string_view line, std::string_view blob)
{
    auto field = [&]() {
        line.remove_prefix(std::min(line.find_first_not_of(" \t"), line.size()));
        bool quoted = false;
        size_t i = 0;
        for (; i < line.size(); ++i) {
            if (line[i] == '\\' && i + 1 < line.size() && line[i + 1] == '"')
                ++i;
            else if (line[i] == '"')
                quoted = !quoted;
            else if (!quoted && isspace(static_cast<unsigned char>(line[i])))
                break;
        }
        auto value = line.substr(0, i);
        line.remove_prefix(i);
        return value;
    };
    auto type = field();
    if (type.empty() || type.front() == '#')
        return false;
    if (type != "ssh-ed25519")
        type = field();
    return type == "ssh-ed25519" && field() == blob;
}

void authorize(const fs::path &path, const string &key, std::string_view blob)
{
    auto parent = path.has_parent_path() ? path.parent_path() : fs::path(".");
    if (mkdir(parent.c_str(), 0700) && errno != EEXIST)
        check(-1, "create SSH directory");
    Fd dir(check(open(parent.c_str(), O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOFOLLOW),
                 "open SSH directory"));
    struct stat st{};
    check(fstat(dir, &st));
    if (st.st_uid != getuid() || (st.st_mode & 0022))
        throw runtime_error("unsafe SSH directory");
    Fd fd(check(openat(dir, path.filename().c_str(), O_RDWR | O_APPEND | O_CREAT | O_NOFOLLOW |
                       O_CLOEXEC | O_NONBLOCK | O_NOCTTY, 0600), "open authorized_keys"));
    check(fstat(fd, &st));
    if (!S_ISREG(st.st_mode) || st.st_uid != getuid() || st.st_nlink != 1 || (st.st_mode & 0022))
        throw runtime_error("unsafe authorized_keys");
    check(flock(fd, LOCK_EX | LOCK_NB), "lock authorized_keys");

    std::unique_ptr<FILE, int (*)(FILE *)> file(fdopen(fd, "r"), fclose);
    if (!file)
        check(-1, "read authorized_keys");
    fd.fd = -1; // The stream owns the locked descriptor.
    char *line = nullptr;
    size_t capacity = 0;
    bool duplicate = false, newline = true;
    ssize_t n;
    while ((n = getline(&line, &capacity, file.get())) >= 0) {
        newline = line[n - 1] == '\n';
        duplicate = same_key({line, size_t(n)}, blob);
        if (duplicate)
            break;
    }
    free(line);
    if (duplicate)
        return;
    if (ferror(file.get()) || !feof(file.get()))
        throw runtime_error("cannot read authorized_keys");
    int out = fileno(file.get());
    string entry = (newline ? "" : "\n") + key + "\n";
    for (size_t pos = 0; pos < entry.size();) {
        int written = check(write(out, entry.data() + pos, entry.size() - pos), "append authorized_keys");
        if (!written)
            throw runtime_error("incomplete authorized_keys append");
        pos += written;
    }
    check(fsync(out), "sync authorized_keys");
    check(fclose(file.release()), "close authorized_keys");
}

string enroll_selector(const unsigned char *token)
{
    // Hash the lowercase token text from the QR, never send the token to the daemon.
    constexpr char prefix[] = "n2t-iroh-enroll:";
    char message[sizeof prefix + 64];
    memcpy(message, prefix, sizeof prefix - 1);
    sodium_bin2hex(message + sizeof prefix - 1, 65, token, crypto_auth_hmacsha256_KEYBYTES);
    unsigned char hash[crypto_hash_sha256_BYTES];
    crypto_hash_sha256(hash, reinterpret_cast<const unsigned char *>(message), sizeof message - 1);
    sodium_memzero(message, sizeof message);
    char selector[65];
    sodium_bin2hex(selector, sizeof selector, hash, sizeof hash);
    return selector;
}

struct PairEnrollServer {
    Fd listener, unix_listener, client;
    pid_t iroh_starter = 0;
    string socket_path, iroh_dir, selector;
    in_addr primary{}, alternate{};
    fs::path path;
    unsigned char token[crypto_auth_hmacsha256_KEYBYTES]{};
    uint16_t port = 0;
    double deadline = 0, expires = 0;
    int failures = 0;
    string nonce, input, output;
    ~PairEnrollServer()
    {
        sodium_memzero(token, sizeof token);
        close_local();
        if (!iroh_dir.empty())
            iroh_request(iroh_dir, "UNENROLL " + selector);
    }

    void close_local()
    {
        unix_listener = Fd();
        if (!socket_path.empty()) {
            unlink(socket_path.c_str());
            socket_path.clear();
        }
    }

    void register_iroh(const string &dir)
    {
        try {
            if (!is_private(dir) || dir.find_first_of(" \t\r\n\v\f") != string::npos)
                throw runtime_error("invalid Iroh runtime directory");
            string name = dir + "/enroll-" + to_string(randombytes_random()) + ".sock";
            unix_listener = listen_on(name, SOCK_STREAM);
            socket_path = std::move(name);
            check(n2t_configure_fd(unix_listener, true));

            selector = enroll_selector(token);
            auto reply = iroh_request(dir, "ENROLL " + selector + " " + socket_path + " 120");
            if (reply == "OK\n") {
                iroh_dir = dir;
                return;
            }
            if (reply.empty()) // Registration may have succeeded before the reply was lost.
                iroh_request(dir, "UNENROLL " + selector);
        } catch (const runtime_error &) {
            // Keep direct enrollment available if the optional helper fails.
        }
        close_local();
        warn("Iroh enrollment unavailable, use a direct address to enroll");
    }

    void listen_direct(const Env &flags, const PairCard &card)
    {
        if (flags.count("--authorized-keys"))
            path = flags.at("--authorized-keys");
        else {
            string home = env("HOME");
            if (home.empty())
                throw runtime_error("set HOME or use --authorized-keys");
            path = fs::path(home) / ".ssh/authorized_keys";
        }
        if (!path.has_filename() || !printable(path.string()))
            throw runtime_error("invalid authorized_keys path");

        // Two advertised IPv4 addresses share a port. Filter accepted sockets below.
        const bool dual = !card.alt.empty();
        if (dual && (inet_pton(AF_INET, card.host.c_str(), &primary) != 1 || !primary.s_addr ||
                     inet_pton(AF_INET, card.alt.c_str(), &alternate) != 1 || !alternate.s_addr))
            throw runtime_error("dual enrollment requires two specific IPv4 addresses (use --no-enroll)");
        addrinfo hints{}, *list = nullptr;
        hints.ai_family = dual ? AF_INET : AF_UNSPEC;
        hints.ai_socktype = SOCK_STREAM;
        hints.ai_flags = AI_PASSIVE;
        if (getaddrinfo(dual ? nullptr : card.host.c_str(), "0", &hints, &list))
            throw runtime_error("cannot resolve enrollment address (use --host or --no-enroll)");
        std::unique_ptr<addrinfo, decltype(&freeaddrinfo)> guard(list, freeaddrinfo);
        for (auto *a = list; a; a = a->ai_next) {
            auto *v4 = reinterpret_cast<sockaddr_in *>(a->ai_addr);
            auto *v6 = reinterpret_cast<sockaddr_in6 *>(a->ai_addr);
            bool ipv4 = a->ai_family == AF_INET;
            if (!dual && (ipv4 ? v4->sin_addr.s_addr == INADDR_ANY
                               : IN6_IS_ADDR_UNSPECIFIED(&v6->sin6_addr)))
                throw runtime_error("use a specific address for enrollment");
            Fd sock(n2t_socket(a->ai_family, SOCK_STREAM, 1));
            if (sock < 0 || bind(sock, a->ai_addr, a->ai_addrlen))
                continue;
            check(listen(sock, 3), "listen for enrollment");
            check(getsockname(sock, a->ai_addr, &a->ai_addrlen));
            port = ntohs(ipv4 ? v4->sin_port : v6->sin6_port);
            listener = std::move(sock);
            break;
        }
        if (listener < 0)
            check(-1, "cannot bind enrollment address (use --host or --no-enroll)");
    }

    void start(const string &dir)
    {
        randombytes_buf(token, sizeof token);
        deadline = now() + 120;
        if (!dir.empty())
            register_iroh(dir);
    }

    bool authenticated(const string &key) const
    {
        unsigned char mac[crypto_auth_hmacsha256_BYTES];
        if (input[64] != ' ' || !hex_id(input.substr(0, 64), 64) ||
            sodium_hex2bin(mac, sizeof mac, input.data(), 64, nullptr, nullptr, nullptr))
            return false;
        string message = "n2t-enroll-v1\n" + nonce + "\n" + key;
        return !crypto_auth_hmacsha256_verify(mac,
            reinterpret_cast<const unsigned char *>(message.data()), message.size(), token);
    }

    bool failed()
    {
        client = Fd();
        output.clear();
        if (++failures == 3)
            throw runtime_error("pairing stopped after three failed attempts");
        return false;
    }

    bool step()
    {
        reap_iroh_starter(iroh_starter);
        if (now() >= deadline)
            throw runtime_error("pairing timed out");
        if (client < 0) {
            const bool via_iroh = unix_listener >= 0 && readable(unix_listener);
            client = Fd(n2t_accept(via_iroh ? unix_listener : listener, 1));
            if (client < 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR || errno == ECONNABORTED)
                    return false;
                check(-1, "accept enrollment");
            }
            if (via_iroh && !same_user(client)) {
                client = Fd();
                return false;
            }
            if (!via_iroh && alternate.s_addr) {
                sockaddr_in local{};
                socklen_t len = sizeof local;
                check(getsockname(client, reinterpret_cast<sockaddr *>(&local), &len));
                auto host = local.sin_addr.s_addr;
                if (host != primary.s_addr && host != alternate.s_addr) {
                    client = Fd();
                    return false;
                }
            }
            expires = now() + 5;
            unsigned char random[32];
            char text[65];
            randombytes_buf(random, sizeof random);
            nonce = sodium_bin2hex(text, sizeof text, random, sizeof random);
            output = nonce + "\n";
            input.clear();
        }
        if (now() >= expires)
            return failed();
        if (!output.empty()) {
            auto n = send(client, output.data(), output.size(), N2T_SEND_FLAGS);
            if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR))
                return false;
            if (n <= 0)
                return failed();
            output.erase(0, n);
            return false;
        }
        char buffer[512];
        auto n = recv(client, buffer, sizeof buffer - input.size(), 0);
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR))
            return false;
        if (n <= 0)
            return failed();
        input.append(buffer, n);
        auto lf = input.find('\n');
        if (lf == string::npos)
            return input.size() == sizeof buffer ? failed() : false;
        if (lf < 65 || lf + 1 != input.size())
            return failed();
        const string key = input.substr(65, lf - 65);
        constexpr std::string_view type = "ssh-ed25519 ", comment = " n2t-android";
        constexpr std::string_view desktop = " n2t-desktop";
        static_assert(comment.size() == desktop.size());
        if (key.size() != type.size() + 68 + comment.size() ||
            key.compare(0, type.size(), type) ||
            (key.compare(type.size() + 68, comment.size(), comment) &&
             key.compare(type.size() + 68, desktop.size(), desktop)))
            return failed();
        auto encoded = std::string_view(key).substr(type.size(), 68);
        Ed25519Blob blob;
        if (!decode_key(encoded, blob) || !authenticated(key))
            return failed();

        listener = Fd();
        close_local();
        sodium_memzero(token, sizeof token);
        authorize(path, key, encoded);
        try {
            send_data(client, "OK\n");
        } catch (const std::exception &) {
            warn("key authorized but device did not receive confirmation");
        }
        client = Fd();
        return true;
    }
};

string decode_field(std::string_view field)
{
    static const string safe = string(alnum) + "._~-";
    string out;
    while (!field.empty()) {
        char c = field.front();
        if (c == '%' && field.size() >= 3) {
            unsigned char byte;
            if (sodium_hex2bin(&byte, 1, field.data() + 1, 2, nullptr, nullptr, nullptr) ||
                byte < '!' || byte > '~')
                throw runtime_error("invalid pairing escape");
            c = char(byte);
            field.remove_prefix(2);
        } else if (safe.find(c) == string::npos)
            throw runtime_error("invalid pairing character");
        out += c;
        field.remove_prefix(1);
    }
    return out;
}

struct Import {
    static constexpr size_t max_uri = 2048;
    PairCard card;
    string name;
    uint16_t port = 0;
    unsigned char token[crypto_auth_hmacsha256_KEYBYTES]{};
    ~Import() { sodium_memzero(token, sizeof token); }

    void parse_uri(std::string_view uri)
    {
        constexpr std::string_view prefix = "n2t://pair?";
        if (uri.size() > max_uri || uri.substr(0, prefix.size()) != prefix)
            throw runtime_error("invalid pairing URI");
        uri.remove_prefix(prefix.size());
        Env fields;
        for (;;) {
            auto end = uri.find('&');
            auto item = uri.substr(0, end);
            auto eq = item.find('=');
            if (eq == string::npos || fields.size() >= 10 ||
                !fields.emplace(decode_field(item.substr(0, eq)), decode_field(item.substr(eq + 1))).second)
                throw runtime_error("invalid or duplicate pairing field");
            if (end == string::npos)
                break;
            uri.remove_prefix(end + 1);
        }
        auto take = [&](const char *key, bool optional = false) -> string {
            auto field = fields.extract(key);
            if (!field || field.mapped().empty()) {
                if (optional)
                    return {};
                throw runtime_error("missing pairing field");
            }
            return std::move(field.mapped());
        };
        auto version = take("v");
        if (take("transport") != "ssh" || !has({"1", "2", "3"}, version))
            throw runtime_error("expected a v1, v2 or v3 SSH pairing URI");
        card.host = take("host", version == "3");
        card.port = port_number(take("port"));
        card.user = take("user");
        card.fingerprint = take("hostkey");
        if (version != "1" && fields.count("alt"))
            card.alt = take("alt");
        if (version == "3")
            card.iroh = take("iroh");
        if (card.host.empty())
            std::swap(card.host, card.alt);
        if (fields.count("enroll_port")) {
            port = port_number(take("enroll_port"));
            auto value = take("enroll_token");
            if (value.size() != 64 || sodium_hex2bin(token, sizeof token, value.data(), value.size(),
                                                    nullptr, nullptr, nullptr))
                throw runtime_error("invalid pairing token");
            sodium_memzero(value.data(), value.size());
        }
        if (!fields.empty())
            throw runtime_error("unexpected pairing field");
        if (name.empty()) {
            name = card.host.empty() ? card.iroh : card.host;
            if (name.find(':') != string::npos)
                name = "n2t-" + digest(name).substr(0, 12);
        }
        // Older hosts.json files may already contain leading-dot aliases.
        if (!name.empty() && name.front() == '.')
            throw runtime_error("invalid SSH pairing name");
        validate();
    }

    void validate() const
    {
        auto &c = card;
        if (name.empty() || name.size() > 255 || name.front() == '-' ||
            name.find_first_not_of(string(alnum) + "_.-") != string::npos)
            throw runtime_error("invalid SSH pairing name");
        if (!c.port || (c.host.empty() ? c.iroh.empty() : !valid_host(c.host)) ||
            (!c.alt.empty() && (!valid_host(c.alt) || !strcasecmp(c.host.c_str(), c.alt.c_str()))) ||
            (!c.iroh.empty() && !valid_iroh(c.iroh)) || c.user.empty() || c.user.size() > 255 ||
            c.user.front() == '-' || c.user.find_first_not_of(string(alnum) + "_.-+@$") != string::npos)
            throw runtime_error("invalid SSH pairing details");
        unsigned char hash[crypto_hash_sha256_BYTES];
        if (c.fingerprint.size() != 50 || c.fingerprint.compare(0, 7, "SHA256:") ||
            sodium_base642bin(hash, sizeof hash, c.fingerprint.data() + 7, 43, nullptr, nullptr,
                              nullptr, sodium_base64_VARIANT_ORIGINAL_NO_PADDING))
            throw runtime_error("invalid SSH host fingerprint");
    }

    bool handshake(int fd, const string &key, int seconds) const
    {
        const double end = now() + seconds;
        auto receive = [&](size_t size) {
            string out;
            while (out.size() < size) {
                int ms = int((end - now()) * 1000);
                if (ms <= 0 || !readable(fd, ms))
                    break;
                auto part = packet_data(fd, size - out.size());
                if (part.empty())
                    break;
                out += part;
            }
            return out;
        };
        auto challenge = receive(65);
        if (challenge.size() != 65 || challenge.back() != '\n' || !hex_id(challenge.substr(0, 64), 64))
            return false;
        string message = "n2t-enroll-v1\n" + challenge + key;
        unsigned char mac[crypto_auth_hmacsha256_BYTES];
        crypto_auth_hmacsha256(mac, reinterpret_cast<const unsigned char *>(message.data()),
                               message.size(), token);
        char proof[65];
        sodium_bin2hex(proof, sizeof proof, mac, sizeof mac);
        send_data(fd, string(proof) + " " + key + "\n");
        return receive(3) == "OK\n";
    }

    bool enroll(const string &host, const string &key) const
    {
        if (!port)
            return true;
        if (!host.empty()) {
            // Include blocking DNS in the per-route deadline.
            auto pid = check(fork(), "start enrollment");
            if (!pid) {
                signal(SIGALRM, SIG_DFL);
                alarm(5);
                auto tcp = n2t_transport_tcp_dial(host.c_str(), port, 2000);
                try {
                    _exit(tcp && handshake(n2t_transport_get_fd(tcp), key, 3) ? 0 : 1);
                } catch (...) {
                    _exit(1);
                }
            }
            return wait_child(pid) == 0;
        }
        int pair[2];
        check(n2t_socketpair(SOCK_STREAM, pair, false));
        Fd client(pair[0]), remote(pair[1]);
        check(n2t_configure_fd(client, true));
        Process dial({iroh_program(), "dial", card.iroh, "--enroll-selector", enroll_selector(token)});
        dial.supervised = true;
        PendingViewer helper;
        helper.pid = dial.spawn(remote);
        remote = Fd();
        return handshake(client, key, 12);
    }
};

string proxy_program()
{
    const auto &program = iroh_program();
    return printable(program) && program.find_first_of("%'") == string::npos ? program : "";
}

string iroh_proxy(const string &id)
{
    auto program = proxy_program();
    // Keep previously saved Iroh-only aliases behind a proxy even if uninstalled.
    if (program.empty())
        program = "n2t-iroh";
    return "'" + program + "' dial " + id;
}

string scan_key(const string &host, int port, const string &iroh)
{
    if (host.empty()) {
        // Iroh exposes the stream only after the client writes its SSH identification.
        Process probe({"ssh", "-F", "/dev/null", "-T", "-o", "ProxyCommand=" + iroh_proxy(iroh),
                       "-o", "ConnectTimeout=12", "-o", "HostKeyAlgorithms=ssh-ed25519",
                       "-o", "StrictHostKeyChecking=yes", "-o", "UserKnownHostsFile=none",
                       "-o", "GlobalKnownHostsFile=none", "-o", "BatchMode=yes",
                       "-o", "PreferredAuthentications=none", "-o", "IdentityAgent=none",
                       "-o", R"(KnownHostsCommand=/bin/sh -c 'echo "$1 $2" >&2' sh %t %K)", iroh});
        probe.capture_limit = 0;
        string diagnostics;
        try {
            probe.capture("", 13, &diagnostics);
        } catch (const ProcessExit &e) {
            // The command reports the key on stderr and leaves the host unknown.
            if (e.status != 255)
                throw;
            std::istringstream lines(diagnostics);
            constexpr std::string_view prefix = "ssh-ed25519 ";
            for (string line; std::getline(lines, line);)
                if (line.rfind(prefix, 0) == 0)
                    return line.substr(prefix.size());
        }
        throw runtime_error("missing SSH host key");
    }
    Fd sink(check(open("/dev/null", O_WRONLY | O_CLOEXEC)));
    Process scan({"ssh-keyscan", "-T", "3", "-t", "ed25519", "-p", to_string(port), host});
    scan.capture_limit = 16384;
    scan.dup_fds.emplace_back(sink, STDERR_FILENO);
    std::istringstream lines(scan.capture("", 4));
    for (string line; std::getline(lines, line);) {
        // OpenSSH may write the server identification banner to stdout.
        std::istringstream input(line);
        string target, type, encoded;
        if (!(input >> target) || target.front() == '#')
            continue;
        if (input >> type >> encoded && type == "ssh-ed25519")
            return encoded;
    }
    throw runtime_error("missing SSH host key");
}

bool private_file(const fs::path &path)
{
    struct stat st{};
    if (lstat(path.c_str(), &st)) {
        if (errno == ENOENT)
            return false;
        check(-1, path);
    }
    if (!S_ISREG(st.st_mode) || st.st_uid != getuid() || (st.st_mode & 077) || st.st_nlink != 1)
        throw runtime_error("unsafe pairing file: " + path.string());
    return true;
}

string desktop_key(const fs::path &dir)
{
    string path = dir / "id_ed25519";
    bool has_public = private_file(path + ".pub");
    if (!private_file(path)) {
        if (has_public)
            throw runtime_error("existing pairing public key without a private key");
        Process create({"ssh-keygen", "-q", "-t", "ed25519", "-N", "", "-C", "n2t-desktop", "-f", path});
        create.capture("", 5);
        check(chmod((path + ".pub").c_str(), 0600));
    }
    Process derive({"ssh-keygen", "-y", "-P", "", "-f", path});
    derive.capture_limit = 4096;
    std::istringstream input(derive.capture("", 5));
    string type, encoded;
    Ed25519Blob blob;
    if (!(input >> type >> encoded) || type != "ssh-ed25519" || !decode_key(encoded, blob))
        throw runtime_error("invalid desktop SSH key");
    return "ssh-ed25519 " + encoded + " n2t-desktop";
}

void write_private(const fs::path &path, const string &data)
{
    string temp = path.string() + ".XXXXXX";
    Fd fd(check(mkstemp(temp.data()), path));
    try {
        for (size_t pos = 0; pos < data.size();) {
            int n = check(write(fd, data.data() + pos, data.size() - pos), path);
            if (!n)
                throw runtime_error("short write to pairing file");
            pos += n;
        }
        check(fsync(fd), path);
        check(rename(temp.c_str(), path.c_str()), path);
    } catch (...) {
        unlink(temp.c_str());
        throw;
    }
}

J preflight_host(const fs::path &dir, const Import &pair)
{
    auto file = dir / "hosts.json";
    bool existing = private_file(file);
    bool known_exists = private_file(dir / "known_hosts");
    bool config_exists = private_file(dir / "ssh_config");
    if (!existing && (known_exists || config_exists))
        throw runtime_error("missing hosts.json for existing SSH pairing files");
    J hosts = existing ? read_private(file, limit) : obj();
    if (!hosts.isObject())
        throw runtime_error("invalid pairing file");
    for (auto &name : hosts.getMemberNames())
        if (!strcasecmp(name.c_str(), pair.name.c_str()) &&
            (name != pair.name || hosts[name]["hostkey"] != pair.card.fingerprint))
            throw runtime_error("pairing name already used, choose another --name");
    return hosts;
}

void save_host(const fs::path &dir, J &hosts, const Import &pair, const string &encoded)
{
    const auto &c = pair.card;
    hosts[pair.name] = obj({{"host", c.host}, {"alt", c.alt}, {"user", c.user}, {"port", c.port},
                            {"iroh", c.iroh}, {"hostkey", c.fingerprint}, {"key", encoded}});
    string config, known;
    for (const auto &name : hosts.getMemberNames()) {
        auto &record = hosts[name];
        Import saved;
        saved.name = name;
        auto &card = saved.card;
        card.host = str(record["host"]);
        card.alt = str(record["alt"]);
        card.user = str(record["user"]);
        card.port = port_number(record["port"].asString());
        card.iroh = str(record["iroh"]);
        card.fingerprint = str(record["hostkey"]);
        saved.validate();
        string key = str(record["key"]);
        Ed25519Blob blob;
        if (!decode_key(key, blob) || fingerprint_of(blob) != card.fingerprint)
            throw runtime_error("invalid saved SSH host key");
        const string key_alias = "n2t-" + name;
        known += key_alias + " ssh-ed25519 " + key + "\n";
        for (auto *host : {&card.host, &card.alt})
            if (auto pos = host->find('%'); pos != string::npos)
                host->insert(pos, "%");
        config += "Host " + name + "\n    HostName " + (card.host.empty() ? card.iroh : card.host) +
                  "\n    Port " + to_string(card.port) + "\n    User " + card.user +
                  "\n    HostKeyAlias " + key_alias +
                  "\n    IdentityFile \"" + dir.string() + "/id_ed25519\"\n    IdentitiesOnly yes"
                  "\n    UserKnownHostsFile \"" + dir.string() + "/known_hosts\""
                  "\n    GlobalKnownHostsFile none\n    StrictHostKeyChecking yes\n    UpdateHostKeys no\n";
        if (!card.iroh.empty() && (card.host.empty() || !proxy_program().empty())) {
            config += "    ProxyCommand " + iroh_proxy(card.iroh);
            for (const auto &host : {card.host, card.alt})
                if (!host.empty())
                    config += " --lan " + (host.find(':') == string::npos ? host : "'[" + host + "]'") +
                              ":" + to_string(card.port);
            config += "\n";
        }
    }
    string json = dump(hosts) + "\n";
    if (json.size() > limit)
        throw runtime_error("pairing file too large");
    write_private(dir / "hosts.json", json);
    write_private(dir / "known_hosts", known);
    write_private(dir / "ssh_config", config);
}

int import_pair(const Args &args)
{
    Import pair;
    std::string_view uri;
    for (size_t i = 0; i < args.size(); ++i) {
        auto &arg = args[i];
        if (arg.rfind("n2t://", 0) == 0 && uri.empty())
            uri = arg;
        else if (arg == "--import" && uri.empty() && i + 1 < args.size() && args[i + 1] == "-")
            uri = args[++i];
        else if (pair.name.empty() && arg == "--name" && i + 1 < args.size())
            pair.name = args[++i];
        else if (pair.name.empty() && arg.rfind("--name=", 0) == 0)
            pair.name = arg.substr(7);
        else
            throw runtime_error("expected --import - or a pairing URI and optional --name NAME");
        if (arg.rfind("--name", 0) == 0 && pair.name.empty())
            throw runtime_error("missing pairing name");
    }
    if (uri == "-")
        pair.parse_uri(PrivateLine<Import::max_uri>{}.read_line("Pairing URI"));
    else
        pair.parse_uri(uri);
    auto &c = pair.card;
    const bool can_dial = !c.iroh.empty() && !proxy_program().empty();
    if (c.host.empty() && !can_dial)
        throw runtime_error("this pairing URI requires n2t-iroh or a direct SSH address");
    auto dir = fs::path(config_path()).parent_path();
    if (!dir.is_absolute() || !printable(dir) || dir.string().find_first_of("%$\\\"'") != string::npos)
        throw runtime_error("unsupported SSH pairing directory");
    fs::create_directories(dir.parent_path());
    if (mkdir(dir.c_str(), 0700) && errno != EEXIST)
        check(-1, "create pairing directory");
    struct stat st{};
    check(lstat(dir.c_str(), &st));
    if (!S_ISDIR(st.st_mode) || st.st_uid != getuid() || (st.st_mode & 022))
        throw runtime_error("unsafe pairing directory");
    // The daemon locks its runtime directory, which may coincide with the config directory.
    private_file(dir / "pair.lock");
    // Keep the alias reserved through remote authorization and the local save.
    auto lock = lock_file(dir / "pair.lock");
    auto hosts = preflight_host(dir, pair);
    string key = desktop_key(dir);

    Args routes;
    if (!c.host.empty())
        routes.push_back(c.host);
    if (!c.alt.empty())
        routes.push_back(c.alt);
    if (can_dial)
        routes.emplace_back();
    bool matched = false;
    for (const auto &host : routes) {
        string encoded;
        try {
            encoded = scan_key(host, c.port, c.iroh);
        } catch (const runtime_error &) {
            continue;
        }
        Ed25519Blob blob;
        if (!decode_key(encoded, blob) || fingerprint_of(blob) != c.fingerprint) {
            // A reachable host with the wrong key would preempt Iroh on every dial.
            if (host == c.host)
                c.host.clear();
            if (host == c.alt)
                c.alt.clear();
            continue;
        }
        matched = true;
        if (!pair.enroll(host, key))
            continue;
        if (c.host.empty() || (!host.empty() && host == c.alt))
            std::swap(c.host, c.alt);
        save_host(dir, hosts, pair, encoded);
        std::cout << "Paired! Connect with n2t --host " << pair.name << "\n";
        return 0;
    }
    throw runtime_error(matched ? "SSH key enrollment failed" : "cannot verify SSH host fingerprint");
}

struct PairUri {
    string text;
    explicit PairUri(const PairCard &card, const Psk &psk, const PairEnrollServer *enroll = nullptr)
    {
        text = "n2t://pair?v=" + to_string(card.version());
        text += "&transport=" + card.transport + "&host=" + escape(card.host);
        if (!card.alt.empty())
            text += "&alt=" + escape(card.alt);
        text += "&port=" + to_string(card.port);
        if (card.transport == "tcp") {
            text += "&pin=" + card.fingerprint + "&psk=";
            text.append(psk.value, 64);
        } else
            text += "&user=" + escape(card.user) + "&hostkey=" + escape(card.fingerprint);
        if (!card.iroh.empty())
            text += "&iroh=" + card.iroh;
        if (enroll) {
            text += "&enroll_port=" + to_string(enroll->port) + "&enroll_token=";
            size_t pos = text.size();
            text.resize(pos + 64);
            sodium_bin2hex(text.data() + pos, 65, enroll->token, sizeof enroll->token);
        }
    }
    ~PairUri() { sodium_memzero(text.data(), text.size()); }
};

void make_qr(PairCard &card, const PairUri &uri)
{
    struct Buffers {
        uint8_t tmp[qrcodegen_BUFFER_LEN_MAX], code[qrcodegen_BUFFER_LEN_MAX];
        ~Buffers() { sodium_memzero(this, sizeof *this); }
    } buf;
    if (!qrcodegen_encodeText(uri.text.c_str(), buf.tmp, buf.code, qrcodegen_Ecc_LOW,
                              qrcodegen_VERSION_MIN, qrcodegen_VERSION_MAX,
                              qrcodegen_Mask_AUTO, true))
        throw runtime_error("cannot encode pairing QR");
    card.qr_size = qrcodegen_getSize(buf.code);
    card.qr.resize(card.qr_size * card.qr_size);
    for (int y = 0; y < card.qr_size; ++y)
        for (int x = 0; x < card.qr_size; ++x)
            card.qr[y * card.qr_size + x] = qrcodegen_getModule(buf.code, x, y);
}

constexpr int border = 4;

bool dark(const PairCard &card, int x, int y)
{
    return x >= 0 && y >= 0 && x < card.qr_size && y < card.qr_size &&
           card.qr[y * card.qr_size + x];
}

const char *qr_color()
{
    auto term = env("TERM");
    if (!isatty(STDOUT_FILENO) || !env("NO_COLOR").empty() || term == "dumb")
        return "";
    if (has({"truecolor", "24bit"}, env("COLORTERM")))
        return "\033[38;2;0;0;0;48;2;255;255;255m";
    if (term.find("256color") != string::npos)
        return "\033[38;5;16;48;5;231m";
    return "\033[30;47m";
}

void print_text_qr(const PairCard &card, const char *color)
{
    for (int y = -border; y < card.qr_size + border; y += 2) {
        std::cout << color;
        for (int x = -border; x < card.qr_size + border; ++x) {
            bool top = dark(card, x, y), bottom = dark(card, x, y + 1);
            std::cout << (top ? (bottom ? "█" : "▀") : (bottom ? "▄" : " "));
        }
        std::cout << (*color ? "\033[0m\n" : "\n");
    }
}

struct KittySize {
    int scale = 0, rows = 0;
};

KittySize kitty_size(const PairCard &card)
{
    // Leave room for the connection details, prompt and cursor.
    constexpr int footer = 10;
    winsize ws{};
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &ws) || !ws.ws_col || ws.ws_row <= footer ||
        ws.ws_xpixel < ws.ws_col || ws.ws_ypixel < ws.ws_row)
        return {};
    int height = ws.ws_ypixel / ws.ws_row;
    int modules = card.qr_size + 2 * border;
    int scale = std::min({8, ws.ws_xpixel / modules, (ws.ws_row - footer) * height / modules});
    return {scale, (modules * scale + height - 1) / height};
}

uint32_t probe_kitty(bool &tab)
{
    uint32_t id = 1 + randombytes_uniform(UINT32_MAX);
    std::cout << "\033_Ga=q,i=" << id << ",s=1,v=1,f=24,t=d;AAAA\033\\\033[c" << std::flush;
    const double deadline = now() + 0.15;
    string reply;
    while (!interrupted && reply.size() < 1024) {
        int ms = int((deadline - now()) * 1000);
        if (ms <= 0 || !readable(STDIN_FILENO, ms))
            break;
        char c;
        if (read(STDIN_FILENO, &c, 1) != 1)
            break;
        if (c == '\t') {
            tab = !tab;
            continue;
        }
        reply += c;
        // Consume the DA1 response even if the graphics reply arrived earlier.
        if (c == 'c') {
            auto da = reply.rfind("\033[?");
            if (da != string::npos && reply.find_first_not_of("0123456789;", da + 3) == reply.size() - 1)
                break;
        }
    }
    return reply.find("\033_Gi=" + to_string(id) + ";OK\033\\") != string::npos ? id : 0;
}

void print_kitty_qr(const PairCard &card, KittySize size, uint32_t id)
{
    int side = (card.qr_size + 2 * border) * size.scale;
    // Scroll first so a placement at the bottom of the terminal isn't clipped.
    std::cout << '\r' << string(size.rows, '\n') << "\033[" << size.rows << 'A';
    constexpr int chunk_pixels = 1024;
    unsigned char rgb[3 * chunk_pixels];
    char encoded[sodium_base64_ENCODED_LEN(sizeof rgb, sodium_base64_VARIANT_ORIGINAL)];
    static_assert(sizeof encoded == 4096 + 1);
    for (int pos = 0; pos < side * side;) {
        std::cout << "\033_G";
        if (!pos)
            std::cout << "a=T,f=24,t=d,q=2,C=1,i=" << id << ",s=" << side << ",v=" << side << ',';
        int pixels = std::min(chunk_pixels, side * side - pos);
        for (int i = 0; i < pixels; ++i, ++pos) {
            int x = pos % side / size.scale, y = pos / side / size.scale;
            memset(rgb + 3 * i, dark(card, x - border, y - border) ? 0 : 255, 3);
        }
        sodium_bin2base64(encoded, sizeof encoded, rgb, 3 * pixels, sodium_base64_VARIANT_ORIGINAL);
        std::cout << "m=" << (pos < side * side) << ';' << encoded << "\033\\";
    }
    sodium_memzero(rgb, sizeof rgb);
    sodium_memzero(encoded, sizeof encoded);
    std::cout << "\033[" << size.rows << 'B';
}

void print_summary(const PairCard &card)
{
    const bool tcp = card.transport == "tcp";
    std::cout << (tcp ? "TCP " : "SSH ") << card.address()
              << (card.iroh.empty() ? "" : " + Iroh (v3)") << "\n";
    if (tcp)
        std::cout << "Public pin: " << card.fingerprint << "\n"
                  << "Warning: This QR code contains a reusable secret. Keep it private.\n";
    else
        std::cout << "User: " << card.user << "\nHost key fingerprint: " << card.fingerprint << "\n";
}

struct Cards {
    vector<PairCard> items;
    ~Cards()
    {
        for (auto &card : items)
            if (!card.qr.empty())
                sodium_memzero(card.qr.data(), card.qr.size());
    }
};

int pair_terminal(const vector<PairCard> &cards, size_t selected, PairEnrollServer *enroll)
{
    Prompt prompt;
    const char *color = qr_color();
    bool toggle = cards.size() > 1, tab = false;
    KittySize size;
    if (*color && isatty(STDIN_FILENO))
        size = kitty_size(cards[selected]);
    if (toggle || size.scale)
        prompt.hide_if_terminal();
    else if (enroll)
        prompt.watch_signals();
    uint32_t image = size.scale && prompt.hidden && !interrupted ? probe_kitty(tab) : 0;
    if (prompt.hidden && !toggle) {
        prompt.restore(TCSANOW);
        tab = false;
    }
    bool redraw = true;
    while (!interrupted) {
        if (redraw) {
            const auto &card = cards[selected];
            if (image && size.scale) {
                if (enroll)
                    prompt.image = image;
                print_kitty_qr(card, size, image);
            } else
                print_text_qr(card, color);
            print_summary(card);
            if (card.transport == "ssh")
                std::cout << "Keep the QR and URI private. On the other desktop, run n2t pair --import -\n"
                          << "Then paste this URI at the prompt:\n" << PairUri(card, Psk{}, enroll).text << "\n";
            if (!enroll)
                return (std::cout << std::flush) ? 0 : 1;
            std::cout << "One device within 120s. "
                      << (toggle ? "Tab: next card. " : "") << "Ctrl+C to cancel.\n" << std::flush;
            if (!std::cout)
                return 1;
            redraw = false;
        }
        if (enroll->step()) {
            std::cout << "Paired! Key added to " << enroll->path.string() << "\n" << std::flush;
            return std::cout ? 0 : 1;
        }
        pollfd fds[] = {{enroll->client < 0 ? enroll->listener.fd : enroll->client.fd,
                         short(enroll->output.empty() ? POLLIN : POLLOUT), 0},
                        {toggle ? STDIN_FILENO : -1, POLLIN, 0},
                        {enroll->client < 0 ? enroll->unix_listener.fd : -1, POLLIN, 0}};
        if (!tab && poll(fds, std::size(fds), 100) < 0 && errno != EINTR)
            check(-1, "poll enrollment");
        if (fds[1].revents) {
            char key;
            if (read(STDIN_FILENO, &key, 1) != 1)
                toggle = false;
            else
                tab = key == '\t';
        }
        if (tab) {
            tab = false;
            selected = (selected + 1) % cards.size();
            prompt.delete_image();
            if (*color)
                std::cout << "\033[2J\033[H";
            if (image)
                size = kitty_size(cards[selected]);
            redraw = true;
        }
    }
    return 128 + interrupted;
}
} // namespace

int pair_command(const Args &args)
{
    if (args.size() == 1 && has({"--help", "-h"}, args.front())) {
        std::cout << usage;
        return 0;
    }
    if (sodium_init() < 0)
        throw runtime_error("cannot initialize libsodium");
    if (std::any_of(args.begin(), args.end(), [](const string &s) {
            return s == "--import" || s.rfind("n2t://", 0) == 0;
        }))
        return import_pair(args);
    auto flags = options(args);
    Cards cards;
    PairCard base;
    Psk psk;
    if (flags.count("--tcp"))
        tcp_defaults(base, flags, psk);
    else
        ssh_defaults(base, flags);
    if (flags.count("--port"))
        base.port = port_number(flags.at("--port"));
    bool live = base.transport == "ssh" && !flags.count("--no-enroll") &&
                !flags.count("--uri") && !flags.count("--json");
    bool toggle = flags.count("--gui") || (live && isatty(STDIN_FILENO) && isatty(STDOUT_FILENO));
    auto selected = select_hosts(cards.items, base, flags, toggle);
    PairEnrollServer enrollment;
    // Validate the listener before starting a persistent helper. Give enrollment
    // its full time window even if the helper takes a while to become ready.
    if (live)
        enrollment.listen_direct(flags, cards.items[selected]);
    string iroh_dir;
    if (base.transport == "ssh")
        iroh_dir = add_iroh(cards.items, flags, toggle, live ? &enrollment.iroh_starter : nullptr);
    const auto &card = cards.items[selected];
    if (flags.count("--psk-stdin"))
        psk.read_line();
    if (flags.count("--json")) {
        J data = obj({{"transport", card.transport}, {"host", card.host}, {"port", card.port}});
        if (card.transport == "ssh") {
            if (!card.alt.empty())
                data["alt"] = card.alt;
            if (!card.iroh.empty())
                data["iroh"] = card.iroh;
            data["user"] = card.user;
            data["hostkey"] = card.fingerprint;
        } else
            data["pin"] = card.fingerprint;
        std::cout << dump(data) << "\n";
    } else if (flags.count("--uri")) {
        if (card.transport == "tcp")
            warn("keep this URI private, it contains the TCP PSK");
        std::cout << PairUri(card, psk).text << "\n";
    } else {
        std::function<bool()> step;
        if (live) {
            enrollment.start(iroh_dir);
            step = [&] { return enrollment.step(); };
        }
        for (auto &item : cards.items)
            make_qr(item, PairUri(item, psk, live ? &enrollment : nullptr));
        sodium_memzero(psk.value, sizeof psk.value);
        if (flags.count("--gui"))
            return pair_gui(cards.items, selected, step);
        return pair_terminal(cards.items, selected, live ? &enrollment : nullptr);
    }
    return (std::cout << std::flush) ? 0 : 1;
}
} // namespace cli
