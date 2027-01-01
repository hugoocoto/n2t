#include "pair.hpp"
extern "C" {
#include "n2t_server.h"
#include <qrcodegen/qrcodegen.h>
}
#include <arpa/inet.h>
#include <fstream>
#include <ifaddrs.h>
#include <memory>
#include <net/if.h>
#include <netdb.h>
#include <netinet/in.h>
#include <pwd.h>
#include <sodium.h>
#include <strings.h>
#include <sys/file.h>
#include <sys/ioctl.h>
#include <termios.h>

namespace cli
{
namespace
{
constexpr char usage[] = R"(usage: n2t pair [--host HOST [--alt HOST] | --tailscale] [--port PORT] [--gui | --uri | --json]
                [--user USER] [--hostkey SHA256:FINGERPRINT] [--no-enroll] [--authorized-keys PATH]
       n2t pair --tcp [--config FILE] [--pin HEX] [--psk-stdin] [--host HOST | --tailscale]
                [--port PORT] [--gui | --uri | --json]

Show a pairing QR in the terminal or use --gui to open a window.
SSH defaults to LAN, port 22, current user and local Ed25519 host key.
When both networks are detected, the default SSH QR includes LAN and Tailscale (v2).
Press Tab to cycle through cards. Use --host or --tailscale for a single address (v1).
--alt adds a second SSH host to --host. Dual enrollment requires two specific IPv4 addresses.
SSH QR codes allow 120 seconds to add one phone's key. Keep the QR private.
--authorized-keys sets the local key file (default $HOME/.ssh/authorized_keys).
--no-enroll, --uri and --json disable key enrollment.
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
                 "--authorized-keys"}, key)) {
            if (eq == string::npos) {
                if (++i == args.size() || args[i].rfind("--", 0) == 0)
                    throw runtime_error(key + " requires a value");
                value = args[i];
            } else
                value = arg.substr(eq + 1);
            if (value.empty())
                throw runtime_error(key + " requires a value");
        } else if (!has({"--tcp", "--tailscale", "--psk-stdin", "--gui", "--uri", "--json",
                         "--no-enroll"}, arg))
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
    if (flags.count("--tcp")) {
        if (flags.count("--user") || flags.count("--hostkey") || flags.count("--authorized-keys"))
            throw runtime_error("--user, --hostkey and --authorized-keys are for SSH only");
    } else if (flags.count("--pin") || flags.count("--config") || flags.count("--psk-stdin"))
        throw runtime_error("--pin, --config and --psk-stdin require --tcp");
    return flags;
}

constexpr char alnum[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789";
constexpr char hex[] = "0123456789abcdefABCDEF";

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
    unsigned char digest[crypto_hash_sha256_BYTES];
    if (type != "ssh-ed25519" || !decode_key(encoded, blob))
        throw runtime_error("cannot read the SSH Ed25519 host public key (use --hostkey)");
    crypto_hash_sha256(digest, blob, sizeof blob);
    char text[sodium_base64_ENCODED_LEN(sizeof digest, sodium_base64_VARIANT_ORIGINAL_NO_PADDING)];
    return string("SHA256:") + sodium_bin2base64(text, sizeof text, digest, sizeof digest,
                                                sodium_base64_VARIANT_ORIGINAL_NO_PADDING);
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
}

volatile sig_atomic_t interrupted;

struct Prompt {
    termios saved{};
    static constexpr int signals[] = {SIGINT, SIGTERM, SIGHUP, SIGQUIT, SIGTSTP};
    struct sigaction previous[std::size(signals)]{};
    size_t installed = 0;
    bool hidden = false, psk_prompt = false;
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

    void hide_if_terminal(bool tabs = false)
    {
        watch_signals();
        if (tcgetattr(STDIN_FILENO, &saved)) {
            if (errno == ENOTTY)
                return;
            throw runtime_error("cannot read terminal settings");
        }
        auto mode = saved;
        mode.c_lflag &= ~(ECHO | ECHONL);
        if (tabs) {
            mode.c_lflag &= ~ICANON;
            mode.c_cc[VMIN] = 0;
            mode.c_cc[VTIME] = 0;
        }
        check(tcsetattr(STDIN_FILENO, tabs ? TCSANOW : TCSAFLUSH, &mode), "cannot hide terminal input");
        hidden = true;
        if (tabs)
            return;
        if (tcgetattr(STDIN_FILENO, &mode) || (mode.c_lflag & (ECHO | ECHONL)))
            throw runtime_error("cannot hide PSK input");
        psk_prompt = true;
        std::cerr << "TCP PSK: " << std::flush;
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
        if (psk_prompt)
            std::cerr << "\n";
        while (installed) {
            --installed;
            sigaction(signals[installed], &previous[installed], nullptr);
        }
    }
};

struct Psk {
    char value[66]{};
    ~Psk() { sodium_memzero(value, sizeof value); }

    void read_line()
    {
        Prompt prompt;
        prompt.hide_if_terminal();
        size_t n = 0;
        while (n < sizeof value && !interrupted) {
            if (prompt.hidden && !readable(STDIN_FILENO, 100))
                continue;
            auto count = read(STDIN_FILENO, value + n, 1);
            if (count < 0 && errno == EINTR)
                continue;
            if (count < 0)
                throw runtime_error("cannot read PSK");
            if (!count || value[n] == '\n')
                break;
            ++n;
        }
        if (interrupted)
            throw runtime_error("PSK input interrupted");
        if (n && value[n - 1] == '\r')
            --n;
        if (n != 64 || std::string_view(value, n).find_first_not_of(hex) != string::npos)
            throw runtime_error("PSK must contain 64 hexadecimal digits");
        value[n] = '\0';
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

struct PairEnrollServer {
    Fd listener, client;
    in_addr primary{}, alternate{};
    fs::path path;
    unsigned char token[crypto_auth_hmacsha256_KEYBYTES]{};
    uint16_t port = 0;
    double deadline = 0, expires = 0;
    int failures = 0;
    string nonce, input, output;
    ~PairEnrollServer() { sodium_memzero(token, sizeof token); }

    void start(const Env &flags, const PairCard &card)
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
        randombytes_buf(token, sizeof token);
        deadline = now() + 120;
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
        if (now() >= deadline)
            throw runtime_error("pairing timed out");
        if (client < 0) {
            client = Fd(n2t_accept(listener, 1));
            if (client < 0) {
                if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR || errno == ECONNABORTED)
                    return false;
                check(-1, "accept enrollment");
            }
            if (alternate.s_addr) {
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
        if (key.size() != type.size() + 68 + comment.size() ||
            key.compare(0, type.size(), type) || key.compare(type.size() + 68, comment.size(), comment))
            return failed();
        auto encoded = std::string_view(key).substr(type.size(), 68);
        Ed25519Blob blob;
        if (!decode_key(encoded, blob) || !authenticated(key))
            return failed();

        listener = Fd();
        sodium_memzero(token, sizeof token);
        authorize(path, key, encoded);
        try {
            send_data(client, "OK\n");
        } catch (const std::exception &) {
            warn("key authorized but phone did not receive confirmation");
        }
        client = Fd();
        return true;
    }
};

struct PairUri {
    string text;
    explicit PairUri(const PairCard &card, const Psk &psk, const PairEnrollServer *enroll = nullptr)
    {
        text = card.alt.empty() ? "n2t://pair?v=1" : "n2t://pair?v=2";
        text += "&transport=" + card.transport + "&host=" + escape(card.host);
        if (!card.alt.empty())
            text += "&alt=" + escape(card.alt);
        text += "&port=" + to_string(card.port);
        if (card.transport == "tcp") {
            text += "&pin=" + card.fingerprint + "&psk=";
            text.append(psk.value, 64);
        } else
            text += "&user=" + escape(card.user) + "&hostkey=" + escape(card.fingerprint);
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
    constexpr int footer = 6;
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
    std::cout << (tcp ? "TCP " : "SSH ") << card.address() << "\n";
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
        prompt.hide_if_terminal(true);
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
            if (!enroll)
                return (std::cout << std::flush) ? 0 : 1;
            std::cout << "Private QR. One phone within 120s. "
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
                        {toggle ? STDIN_FILENO : -1, POLLIN, 0}};
        if (!tab && poll(fds, 2, 100) < 0 && errno != EINTR)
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
    if (args == Args{"--help"} || args == Args{"-h"}) {
        std::cout << usage;
        return 0;
    }
    auto flags = options(args);
    if (sodium_init() < 0)
        throw runtime_error("cannot initialize libsodium");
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
    const auto &card = cards.items[selected];
    if (flags.count("--psk-stdin"))
        psk.read_line();
    if (flags.count("--json")) {
        J data = obj({{"transport", card.transport}, {"host", card.host}, {"port", card.port}});
        if (card.transport == "ssh") {
            if (!card.alt.empty())
                data["alt"] = card.alt;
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
        PairEnrollServer enrollment;
        std::function<bool()> step;
        if (live) {
            enrollment.start(flags, card);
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
