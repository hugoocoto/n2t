#include "n2t_transport.h"
#include "qrcodegen.h"
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

namespace
{
namespace fs = std::filesystem;
using std::string;
using Args = std::vector<string>;

#define REQUIRE(condition)                                                                         \
    do {                                                                                           \
        if (!(condition))                                                                          \
            throw std::runtime_error("line " + std::to_string(__LINE__) + ": " #condition);           \
    } while (0)

// RFC 8032 section 7.1, TEST 3 public key in OpenSSH format. Fingerprint from ssh-keygen -lf.
constexpr char ssh_key[] =
    "ssh-ed25519 AAAAC3NzaC1lZDI1NTE5AAAAIPxRzY5iGKGjjaR+0AIw8FgIFu0TujMDrF3rkRVIkIAl test\n";
constexpr char fingerprint[] = "SHA256:s3Z2A+mldeflHo5TMMEUA7MlkMg96xvtqH9DGLHHZmE";
constexpr char ssh_host[] = "fe80::1%eth0", ssh_user[] = "dev+ops@lab&=#%2B";

// Alice's X25519 key from RFC 7748 section 6.1.
constexpr char scalar[] = "77076d0a7318a57d3c16c17251b26645df4c2f87ebc0992ab177fba51db92c2a";
constexpr char pin[] = "8520f0098930a754748b7ddcb43ef75a0dbf3a0d26381af4eba4a98eaa9b4e6a";
constexpr char psk[] = "b20000112233445566778899aabbccddeeffffeeddccbbaa9988776655443322";

void write_file(const fs::path &path, const string &data)
{
    std::ofstream file(path, std::ios::binary);
    file << data;
    file.close();
    REQUIRE(file.good());
    REQUIRE(chmod(path.c_str(), 0600) == 0);
}

string read_file(const fs::path &path)
{
    std::ifstream file(path, std::ios::binary);
    REQUIRE(file.good());
    return {std::istreambuf_iterator<char>(file), {}};
}

string unhex(const string &hex)
{
    string raw;
    for (size_t i = 0; i < hex.size(); i += 2)
        raw += static_cast<char>(std::stoi(hex.substr(i, 2), nullptr, 16));
    return raw;
}

struct Sandbox {
    fs::path root;
    Sandbox()
    {
        const auto name = "n2t-test-pair-XXXXXX";
        auto pattern = (fs::canonical(fs::temp_directory_path()) / name).string();
        // The Python fixture uses the physical cwd for Iroh's enrollment socket.
        if (pattern.size() + sizeof("/n2t/enroll-4294967295.sock") > N2T_SOCKET_PATH_CAP)
            pattern = (fs::canonical("/tmp") / name).string();
        REQUIRE(mkdtemp(pattern.data()));
        root = pattern;
    }
    ~Sandbox()
    {
        std::error_code ec;
        fs::remove_all(root, ec);
    }
};

struct Result {
    int status;
    string out, err;
};

Result run(const fs::path &binary, const fs::path &root, const Args &args, const string &input = {},
           int executable = -1)
{
    write_file(root / "stdin", input);
    Args command{binary.string(), "pair"};
    command.insert(command.end(), args.begin(), args.end());
    std::vector<char *> argv;
    for (auto &arg : command)
        argv.push_back(arg.data());
    argv.push_back(nullptr);
    Args environment{"TERM=xterm-256color", "COLORTERM=truecolor", "N2T_IROH_AUTO=0"};
    for (string name : {"HOME", "XDG_CONFIG_HOME", "XDG_RUNTIME_DIR", "XDG_STATE_HOME", "PREFIX"})
        environment.push_back(name + "=" + root.string());
    std::vector<char *> envp;
    for (auto &entry : environment)
        envp.push_back(entry.data());
    envp.push_back(nullptr);

    pid_t pid = fork();
    REQUIRE(pid >= 0);
    if (pid == 0) {
        alarm(10);
        if (chdir(root.c_str()) || !freopen("stdin", "rb", stdin) || !freopen("stdout", "wb", stdout) ||
            !freopen("stderr", "wb", stderr))
            _exit(126);
#ifdef __linux__
        if (executable >= 0) {
            fexecve(executable, argv.data(), envp.data());
            _exit(127);
        }
#else
        (void)executable;
#endif
        execve(binary.c_str(), argv.data(), envp.data());
        _exit(127);
    }
    int status;
    pid_t completed;
    do {
        completed = waitpid(pid, &status, 0);
    } while (completed < 0 && errno == EINTR);
    REQUIRE(completed == pid && WIFEXITED(status));
    REQUIRE(WEXITSTATUS(status) != 126 && WEXITSTATUS(status) != 127);
    return {WEXITSTATUS(status), read_file(root / "stdout"), read_file(root / "stderr")};
}

void redacted(const string &text, const Args &secrets)
{
    for (const auto &secret : secrets)
        REQUIRE(!secret.empty() && text.find(secret) == string::npos);
}

void rejected(const Result &result, const Args &secrets = {})
{
    REQUIRE(result.status != 0 && result.out.empty() && !result.err.empty());
    redacted(result.err, secrets);
}

void startup(const fs::path &binary, const fs::path &root)
{
#ifdef __linux__
    // Both /proc/self/exe and argv[0] must fail to resolve at process startup.
    const string marker = "private-executable-path-marker";
    auto deleted = root / marker;
    REQUIRE(fs::copy_file(binary, deleted));
    int fd = open(deleted.c_str(), O_RDONLY | O_CLOEXEC);
    REQUIRE(fd >= 0);
    REQUIRE(fs::remove(deleted));
    auto result = run(deleted, root, {"--uri", "--host", marker}, {}, fd);
    REQUIRE(close(fd) == 0);
    rejected(result, {marker, "n2t://pair?"});
    REQUIRE(result.err.find("cannot locate n2t") != string::npos);
    auto log = root / "n2t/n2t.log";
    if (fs::exists(log))
        redacted(read_file(log), {marker});
#else
    (void)binary;
    (void)root;
#endif
}

string qr_text(const string &uri, int size)
{
    uint8_t scratch[qrcodegen_BUFFER_LEN_MAX], code[qrcodegen_BUFFER_LEN_MAX];
    REQUIRE(qrcodegen_encodeText(uri.c_str(), scratch, code, qrcodegen_Ecc_LOW,
                                 qrcodegen_VERSION_MIN, qrcodegen_VERSION_MAX,
                                 qrcodegen_Mask_AUTO, true));
    REQUIRE(qrcodegen_getSize(code) == size);

    // Check each terminal cell against the two modules it represents.
    constexpr const char *blocks[] = {" ", "▀", "▄", "█"};
    constexpr int quiet = 4;
    string text;
    auto module = [&](int x, int y) {
        return x >= quiet && x < size + quiet && y >= quiet && y < size + quiet &&
               qrcodegen_getModule(code, x - quiet, y - quiet);
    };
    for (int y = 0; y < size + 2 * quiet; y += 2) {
        for (int x = 0; x < size + 2 * quiet; ++x)
            text += blocks[module(x, y) + 2 * module(x, y + 1)];
        text += '\n';
    }
    return text;
}

void qr_matches(const Result &result, const string &qr, const string &summary, const string &uri = {})
{
    REQUIRE(result.status == 0 && result.err.empty());
    REQUIRE(result.out.find(psk) == string::npos);
    const string desktop = "Keep the QR and URI private. On the other desktop, run n2t pair --import -\n"
                           "Then paste this URI at the prompt:\n";
    REQUIRE(result.out == qr + summary + (uri.empty() ? "" : desktop + uri + "\n"));
}

string ssh_tests(const fs::path &binary, const fs::path &root)
{
    const Args base{"--host", ssh_host, "--user", ssh_user, "--hostkey", fingerprint};
    Args args = base;
    args.push_back("--json");
    auto json = run(binary, root, args);
    REQUIRE(json.status == 0 && json.err.empty());
    REQUIRE(json.out == string("{\"host\":\"fe80::1%eth0\",\"hostkey\":\"") + fingerprint +
                            "\",\"port\":22,\"transport\":\"ssh\",\"user\":\"dev+ops@lab&=#%2B\"}\n");

    // Offline SSH URIs have exactly six fields.
    const string expected = "n2t://pair?v=1&transport=ssh&host=fe80%3A%3A1%25eth0&port=22"
                            "&user=dev%2Bops%40lab%26%3D%23%252B"
                            "&hostkey=SHA256%3As3Z2A%2BmldeflHo5TMMEUA7MlkMg96xvtqH9DGLHHZmE";
    args.back() = "--uri";
    auto uri = run(binary, root, args);
    REQUIRE(uri.status == 0 && uri.out == expected + "\n" && uri.err.empty());
    args.back() = "--no-enroll";
    const string qr = qr_text(expected, 49);
    qr_matches(run(binary, root, args), qr,
               string("SSH [fe80::1%eth0]:22\nUser: ") + ssh_user + "\nHost key fingerprint: " + fingerprint + "\n", expected);

    args = {"--host", "192.0.2.1", "--alt", ssh_host, "--user", "alice", "--hostkey", fingerprint,
            "--port", "2222", "--uri"};
    const string dual = "n2t://pair?v=2&transport=ssh&host=192.0.2.1&alt=fe80%3A%3A1%25eth0"
                        "&port=2222&user=alice&hostkey=SHA256%3As3Z2A%2BmldeflHo5TMMEUA7MlkMg96xvtqH9DGLHHZmE";
    uri = run(binary, root, args);
    REQUIRE(uri.status == 0 && uri.out == dual + "\n" && uri.err.empty());
    args.back() = "--no-enroll";
    qr_matches(run(binary, root, args), qr_text(dual, 45),
               string("SSH 192.0.2.1:2222 / [fe80::1%eth0]:2222\nUser: alice\nHost key fingerprint: ") +
                   fingerprint + "\n", dual);
    args.pop_back();
    rejected(run(binary, root, args), {ssh_host, fingerprint});

    const string id = string(51, 'y') + 'o';
    args.insert(args.end(), {"--iroh", id, "--uri"});
    string v3 = dual + "&iroh=" + id;
    v3.replace(v3.find("v=2"), 3, "v=3");
    uri = run(binary, root, args);
    REQUIRE(uri.status == 0 && uri.out == v3 + "\n" && uri.err.empty());
    args.back() = "--no-enroll";
    qr_matches(run(binary, root, args), qr_text(v3, 53),
               string("SSH 192.0.2.1:2222 / [fe80::1%eth0]:2222 + Iroh (v3)\nUser: alice\nHost key fingerprint: ") +
                   fingerprint + "\n", v3);
    for (const string &bad : {id.substr(1), id + "y", "Y" + id.substr(1), "0" + id.substr(1),
                              "&" + id.substr(1), string(52, 'b')})
        rejected(run(binary, root, {"--host", "desk", "--hostkey", fingerprint, "--iroh", bad, "--uri"}),
                 {bad, fingerprint});
    rejected(run(binary, root, {"--host", "desk", "--hostkey", fingerprint, "--iroh", id,
                                "--no-iroh", "--uri"}));
    rejected(run(binary, root, {"--tcp", "--host", "desk", "--pin", pin, "--iroh", id, "--json"}));

    // Match the Termux fallback without consulting or replacing a real system key.
    if (!fs::exists("/etc/ssh/ssh_host_ed25519_key.pub")) {
        fs::create_directories(root / "etc/ssh");
        write_file(root / "etc/ssh/ssh_host_ed25519_key.pub", ssh_key);
        args = {"--host", ssh_host, "--user", ssh_user, "--uri"};
        auto fallback = run(binary, root, args);
        REQUIRE(fallback.status == 0 && fallback.out == expected + "\n" && fallback.err.empty());
    }

    for (auto bad_host : {"256.0.0.1", "127.00.0.1", "a..b", "bad-.lab", "host/path",
                          "1::2::3", "fe80::1%", "fe80::1%bad/zone"}) {
        args = base;
        args[1] = bad_host;
        args.push_back("--no-enroll");
        auto result = run(binary, root, args);
        rejected(result, {bad_host, fingerprint});
        REQUIRE(result.err.find("invalid pairing host") != string::npos);
        rejected(run(binary, root, {"--host", "desk", "--alt", bad_host, "--hostkey", fingerprint,
                                    "--uri"}), {bad_host, fingerprint});
    }
    for (auto invalid : {Args{"--port", "+22"}, Args{"--port", "65536"},
                         Args{"--port", "000022"}, Args{"--uri", "--json"},
                         Args{"--host", "duplicate-host-marker"}, Args{"--psk-stdin"},
                         Args{"--alt", ssh_host, "--uri"}, Args{"--alt=", "--json"},
                         Args{"--alt", "desk", "--alt", "other", "--uri"},
                         Args{"--psk-hex", psk}, Args{"--unknown=unexpected-marker"}}) {
        args = base;
        args.insert(args.end(), invalid.begin(), invalid.end());
        rejected(run(binary, root, args), {fingerprint, psk, "unexpected-marker", "duplicate-host-marker"});
    }
    for (const auto &bad_user : {string("-root"), string("bad\nuser"), string(256, 'x')}) {
        args = base;
        args[3] = bad_user;
        rejected(run(binary, root, args), {bad_user, fingerprint});
    }
    args = base;
    args[5] += "=";
    rejected(run(binary, root, args), {fingerprint});
    rejected(run(binary, root, {"--alt", "desk", "--hostkey", fingerprint, "--uri"}));
    rejected(run(binary, root, {"--host", "Desk", "--alt", "desk", "--hostkey", fingerprint, "--uri"}));
    return qr;
}

void terminal_and_enrollment_tests(const fs::path &binary, const fs::path &root, const string &qr)
{
    // Independent phone implementation. Read the actual QR without a token export or test hook.
    constexpr char script[] = R"python(
import base64, contextlib, errno, fcntl, hashlib, hmac, json, os, pathlib, pty, re, select, shutil
import signal, socket, stat, struct, subprocess, sys, termios, time
from urllib.parse import parse_qsl, quote, urlsplit

binary, fingerprint, public, ssh_host, ssh_user, plain_qr = sys.argv[1:]
home = pathlib.Path.cwd()
keys = home / '.ssh/authorized_keys'
key = public.split(' test')[0].encode() + b' n2t-android'
address = '127.0.0.1'
env = dict.fromkeys(('HOME', 'XDG_CONFIG_HOME', 'XDG_STATE_HOME', 'XDG_RUNTIME_DIR', 'PREFIX'), str(home))
env.update(TERM='xterm-256color', COLORTERM='truecolor', N2T_IROH_AUTO='0')
os.umask(0)
desktop = ('Keep the QR and URI private. On the other desktop, run n2t pair --import -\n'
           'Then paste this URI at the prompt:\n')

def half_blocks(lines):
    rows = []
    for line in lines:
        cells = [' ▀▄█'.index(c) for c in line.rstrip('\n')]
        rows.extend([[c & 1 for c in cells], [c >> 1 for c in cells]])
    return rows

def unpad(rows, size):
    side = size + 8
    assert len(rows) == side and all(len(row) == side for row in rows)
    assert not any(any(row) for row in rows[:4] + rows[-4:])
    assert all(not any(row[:4] + row[-4:]) for row in rows[4:-4])
    return [row[4:-4] for row in rows[4:-4]]

def decode(qr):
    # shortcut: versions 9-L through 11-L in byte mode, extend if the fixtures grow.
    n = len(qr)
    assert n in (53, 57, 61) and all(len(row) == n for row in qr)
    fmt = int(''.join(map(str, qr[8][:5])), 2) ^ (0x5412 >> 10)
    assert fmt >> 3 == 1
    mask = fmt & 7
    bits = ''
    mid, end = n//2, n-7
    alignment = ((6, mid), (mid, 6), (mid, mid), (mid, end), (end, mid), (end, end))
    # Skip finder, format, version, timing and alignment modules.
    for stripe, right in enumerate([*range(n-1, 6, -2), 5, 3, 1]):
        for y in (range(n-1, -1, -1) if stripe % 2 == 0 else range(n)):
            for x in (right, right-1):
                if (y == 6 or (y < 9 and (x < 9 or x >= n-8)) or (x < 9 and y >= n-8)
                        or (x >= n-11 and y < 6) or (x < 6 and y >= n-11)):
                    continue
                if any(abs(x-i) <= 2 and abs(y-j) <= 2 for i, j in alignment):
                    continue
                product = x*y % 2 + x*y % 3
                pattern = [(x+y)%2, y%2, x%3, (x+y)%3, (x//3+y//2)%2,
                           product, product%2, ((x+y)%2+x*y%3)%2][mask]
                bits += str(qr[y][x] ^ (pattern == 0))
    assert len(bits) == {53: 292, 57: 346, 61: 404}[n]*8
    raw = [bits[i:i+8] for i in range(0, len(bits), 8)]
    if n == 53:
        data = ''.join(raw[:232:2] + raw[1:232:2])
        header = 12
    elif n == 57:
        # Version 10-L interleaves 68, 68, 69 and 69 data bytes.
        data = ''.join(raw[:272:4] + raw[1:272:4] + raw[2:272:4] + [raw[272]] +
                       raw[3:272:4] + [raw[273]])
        header = 20
    else:
        # Version 11-L has four blocks of 81 data bytes.
        data = ''.join(byte for block in range(4) for byte in raw[block:324:4])
        header = 20
    assert data[:4] == '0100'
    size = int(data[4:header], 2)
    assert header + 8*size <= len(data)
    return bytes(int(data[i:i+8], 2) for i in range(header, header+8*size, 8)).decode()

@contextlib.contextmanager
def pairing(*args, alt=None):
    command = [binary, 'pair', '--host', address, '--user', 'alice', '--hostkey', fingerprint]
    if alt:
        command.extend(['--alt', alt])
    with subprocess.Popen(command + list(args), stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                          encoding='utf-8', stdin=subprocess.DEVNULL, env=env) as proc:
        try:
            lines = []
            try:
                for line in proc.stdout:
                    if line.startswith('SSH '):
                        break
                    lines.append(line)
                rows = half_blocks(lines)
                size = 57 if alt else 53
                assert rows and rows[-1] == [0]*(size+8)
                uri = decode(unpad(rows[:-1], size))
                port, token = enrollment(uri, address, alt)
            except AssertionError:
                if proc.poll() is not None:
                    print(proc.stderr.read(), file=sys.stderr)
                raise
            if alt:
                # Other local destinations must be dropped before the nonce or failure budget.
                for _ in range(3):
                    with socket.create_connection(('127.0.0.3', port), timeout=2) as sock:
                        assert sock.recv(1) == b''
            proc.uri = uri
            yield proc, phone(port, token)
            proc.wait(timeout=3)
            output, error = proc.stdout.read(), proc.stderr.read()
            instructions = desktop + uri + '\n'
            assert output.count(instructions) == 1
            rest = output.replace(instructions, '') + error
            assert token not in rest and 'n2t://pair?' not in rest
            if proc.returncode == 0:
                assert 'Paired! Key added to ' in output and not error
            else:
                assert 'Paired!' not in output
        finally:
            if proc.poll() is None:
                proc.kill()

def enrollment(text, host, alt=None, iroh=None):
    uri = urlsplit(text)
    pairs = parse_qsl(uri.query, strict_parsing=True)
    fields = dict(pairs)
    assert len(pairs) == len(fields)
    token = fields.pop('enroll_token')
    port = int(fields.pop('enroll_port'))
    assert uri.scheme == 'n2t' and uri.netloc == 'pair'
    expected = dict(v='1', transport='ssh', host=host, port='22', user='alice', hostkey=fingerprint)
    if alt:
        expected.update(v='2', alt=alt)
    if iroh:
        expected.update(v='3', iroh=iroh)
    assert fields == expected
    assert 0 < port <= 65535 and re.fullmatch('[a-f0-9]{64}', token)
    assert len(text) == (221 + len(str(port)) - 5 + len(host) - len(address) +
                         (5+len(alt) if alt else 0) + (58 if iroh else 0))
    return port, token

def phone(port, token):
    nonces = set()

    def attempt(line=key, wrong=False, uppercase=False, host=address, local=None):
        with socket.socket(socket.AF_UNIX if local else socket.AF_INET) as sock:
            sock.settimeout(2)
            sock.connect(str(local) if local else (host, port))
            with sock.makefile('rb') as stream:
                nonce = stream.readline(66)
                assert re.fullmatch(b'[0-9a-f]{64}\n', nonce) and nonce not in nonces
                nonces.add(nonce)
                secret = bytes(32) if wrong else bytes.fromhex(token)
                mac = hmac.digest(secret, b'n2t-enroll-v1\n'+nonce+line, 'sha256')
                signature = mac.hex().encode()
                if uppercase:
                    signature = signature.upper()
                sock.sendall(signature+b' '+line+b'\n')
                return stream.read()

    return attempt

geometry = (30, 80, 640, 480)
graphics = re.compile(rb'\x1b_G([^;\x1b]*)(?:;([A-Za-z0-9+/=]*))?\x1b\\')
da1 = re.compile(rb'\x1b\[(?:0)?c')

class Terminal:
    def __init__(self, master, proc):
        self.master, self.proc = master, proc
        self.out = bytearray()

    def read(self, marker=None, start=0):
        deadline = time.monotonic() + 5
        while marker is None or marker.search(self.out, start) is None:
            wait = deadline - time.monotonic()
            assert wait > 0 and select.select([self.master], [], [], wait)[0], 'PTY output timed out'
            try:
                data = os.read(self.master, 65536)
            except OSError as exc:
                if exc.errno != errno.EIO:
                    raise
                data = b''
            if not data:
                assert marker is None, 'PTY closed before the expected output'
                break
            self.out.extend(data)

    def finish(self, status=0):
        self.read()
        _, error = self.proc.communicate(timeout=5)
        assert self.proc.returncode == status and not error.strip(), (self.proc.returncode, error)
        rest = re.sub(rb'^n2t://pair\?\S+\n', b'', self.out, flags=re.M)
        assert b'n2t://pair?' not in rest and b'enroll_token=' not in rest
        return bytes(self.out)

@contextlib.contextmanager
def terminal(args, size=geometry, executable=binary, settings=env, **overrides):
    master, slave = pty.openpty()
    try:
        fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack('HHHH', *size))
        mode = termios.tcgetattr(slave)
        mode[1] &= ~termios.OPOST
        termios.tcsetattr(slave, termios.TCSANOW, mode)
        with subprocess.Popen([executable, 'pair', *args], env=dict(settings, **overrides),
                              stdin=slave, stdout=slave, stderr=subprocess.PIPE) as proc:
            os.close(slave)
            slave = None
            try:
                yield Terminal(master, proc)
            finally:
                if proc.poll() is None:
                    proc.kill()
    finally:
        os.close(master)
        if slave is not None:
            os.close(slave)

def frames(output):
    result = []
    for match in graphics.finditer(output):
        pairs = [part.split(b'=', 1) for part in match[1].split(b',')]
        fields = dict(pairs)
        assert len(pairs) == len(fields)
        result.append((fields, match[2] or b''))
    assert output.count(b'\x1b_G') == len(result)
    return result

def probe(tty, reply=None):
    tty.read(da1)
    end = da1.search(tty.out).end()
    [(fields, payload)] = frames(tty.out[:end])
    assert all(fields[k] == v for k, v in
               {b'a': b'q', b'f': b'24', b's': b'1', b'v': b'1'}.items())
    assert len(base64.b64decode(payload, validate=True)) == 3
    image = int(fields[b'i'])
    assert 0 < image < 2**32
    if reply is not None:
        response_id = image if reply else image % (2**32 - 1) + 1
        response = f'\x1b_Gi={response_id};OK\x1b\\\x1b[?1;2c'.encode()
        assert os.write(tty.master, response) == len(response)
    return end

def image_raster(commands, modules):
    first, _ = commands[0]
    assert all(first[k] == v for k, v in
               {b'a': b'T', b'f': b'24', b't': b'd', b'q': b'2', b'C': b'1'}.items())
    image = int(first[b'i'])
    assert 0 < image < 2**32
    side, height = int(first[b's']), int(first[b'v'])
    scale, extra = divmod(side, modules + 8)
    assert height == side and 0 < side <= min(geometry[2:]) and scale > 0 and not extra
    assert len(commands) > 1
    payloads = []
    for index, (fields, payload) in enumerate(commands):
        assert 0 < len(payload) <= 4096
        assert fields[b'm'] == (b'1' if index + 1 < len(commands) else b'0')
        if index:
            assert fields.keys() <= {b'm', b'q'} and fields.get(b'q', b'2') == b'2'
        payloads.append(base64.b64decode(payload, validate=True))
    data = b''.join(payloads)
    stride = side * 3
    assert len(data) == side * stride
    rows = []
    for y in range(modules + 8):
        start = y * scale * stride
        line = data[start:start+stride]
        row = [int(line[x:x+3] == b'\0\0\0') for x in range(0, stride, scale*3)]
        expected = b''.join(bytes([0 if dark else 255]) * (3*scale) for dark in row)
        assert data[start:start+scale*stride] == expected * scale
        rows.append(row)
    return image, unpad(rows, modules)

def deleted(frame, image):
    fields, payload = frame
    assert not payload and fields[b'a'] == b'd' and fields[b'd'] == b'I'
    assert int(fields[b'i']) == image

offline = ['--host', ssh_host, '--user', ssh_user, '--hostkey', fingerprint, '--no-enroll']
summary = f'SSH [{ssh_host}]:22\nUser: {ssh_user}\nHost key fingerprint: {fingerprint}\n'.encode()
summary += desktop.encode() + subprocess.check_output([binary, 'pair', *offline, '--uri'], env=env)
truecolor = '\x1b[38;2;0;0;0;48;2;255;255;255m'
color256 = '\x1b[38;5;16;48;5;231m'

def text_qr(color):
    reset = '\x1b[0m' if color else ''
    return ''.join(color + row + reset + '\n' for row in plain_qr.splitlines()).encode() + summary

for mode, color in [(dict(COLORTERM='truecolor'), truecolor), (dict(COLORTERM='24bit'), truecolor),
                    (dict(COLORTERM=''), color256),
                    (dict(TERM='vt100', COLORTERM=''), '\x1b[30;47m')]:
    with terminal(offline, size=(30, 80, 0, 0), **mode) as tty:
        assert tty.finish() == text_qr(color), mode

for mode in (dict(NO_COLOR='1'), dict(TERM='dumb')):
    with terminal(offline, **mode) as tty:
        assert tty.finish() == text_qr(''), mode

for reply in (None, False):
    with terminal(offline) as tty:
        end = probe(tty, reply)
        assert tty.finish()[end:] == text_qr(truecolor)

with terminal(offline) as tty:
    end = probe(tty, True)
    output = tty.finish()[end:]
    assert output.endswith(summary) and text_qr('') not in output
    _, raster = image_raster(frames(output), 49)
    assert raster == unpad(half_blocks(plain_qr.splitlines())[:-1], 49)

live = ['--user', 'alice', '--hostkey', fingerprint]
waiting = re.compile(rb'Ctrl\+C to cancel\.\n')
kitty_keys = home / 'kitty-keys'
with terminal(live + ['--host', address, '--authorized-keys', str(kitty_keys)]) as tty:
    end = probe(tty, True)
    tty.read(waiting, end)
    image, raster = image_raster(frames(tty.out[end:]), 53)
    port, token = enrollment(decode(raster), address)
    assert phone(port, token)() == b'OK\n'
    tail = tty.finish()[waiting.search(tty.out, end).end():]
    assert b'Paired! Key added to ' in tail and token.encode() not in tail
    assert (desktop + decode(raster) + '\n').encode() in tty.out
    [cleanup] = frames(tail)
    deleted(cleanup, image)
    assert kitty_keys.read_bytes() == key+b'\n'

def discovery_tests():
    # Supply discovery addresses to these children only, leaving the
    # listener and PTY on their real OS paths.
    cc = shutil.which('cc')
    if not sys.platform.startswith('linux') or not cc:
        print('Skipping TCP discovery and Kitty LAN/Tailscale replacement (requires Linux and cc)',
              file=sys.stderr)
        return
    fixture = home / 'pair-networks.so'
    subprocess.run([cc, '-shared', '-fPIC', '-x', 'c', '-', '-o', str(fixture), '-ldl'],
                   input=b'''
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <dlfcn.h>
#include <errno.h>
#include <ifaddrs.h>
#include <net/if.h>
#include <string.h>

unsigned if_nametoindex(const char *name)
{
    return !strcmp(name, "eth0") ? 7 : !strcmp(name, "tailscale0") ? 8 : 0;
}

int getifaddrs(struct ifaddrs **list)
{
    static struct sockaddr_in lan = {.sin_family = AF_INET}, tail = {.sin_family = AF_INET};
    static struct sockaddr_in6 link = {.sin6_family = AF_INET6, .sin6_scope_id = 7};
    static struct ifaddrs interfaces[] = {
        {.ifa_next = &interfaces[1], .ifa_name = "eth0", .ifa_flags = IFF_UP,
         .ifa_addr = (struct sockaddr *)&lan},
        {.ifa_next = &interfaces[2], .ifa_name = "tailscale0", .ifa_flags = IFF_UP,
         .ifa_addr = (struct sockaddr *)&tail},
        {.ifa_name = "eth0", .ifa_flags = IFF_UP, .ifa_addr = (struct sockaddr *)&link}
    };
    inet_pton(AF_INET, "192.0.2.1", &lan.sin_addr);
    inet_pton(AF_INET, "100.64.0.1", &tail.sin_addr);
    inet_pton(AF_INET6, "fe80::1", &link.sin6_addr);
    *list = interfaces;
    return 0;
}

void freeifaddrs(struct ifaddrs *list) { (void)list; }

int connect(int fd, const struct sockaddr *addr, socklen_t len)
{
    if (len == sizeof(struct sockaddr_in) && addr->sa_family == AF_INET) {
        const struct sockaddr_in *v4 = (const struct sockaddr_in *)addr;
        if (v4->sin_port == htons(53) && v4->sin_addr.s_addr == htonl(0xc0000201)) {
            errno = ENETUNREACH;
            return -1;
        }
    }
    int (*system_connect)(int, const struct sockaddr *, socklen_t) = dlsym(RTLD_NEXT, "connect");
    return system_connect(fd, addr, len);
}
''', check=True, timeout=15)
    config = home / 'pair-bind.lua'
    for bind, expected in [('0.0.0.0', '192.0.2.1'), ('::ffff:0.0.0.0', '192.0.2.1'),
                           ('::ffff:192.0.2.7', '::ffff:192.0.2.7')]:
        config.write_text("return {Config={server={tcp_bind='%s'}}}\n" % bind)
        result = subprocess.run([binary, 'pair', '--tcp', '--config', str(config), '--json',
                                 '--pin', 'a'*64], env=dict(env, LD_PRELOAD=str(fixture)),
                                stdout=subprocess.PIPE, check=True, timeout=10)
        data = json.loads(result.stdout)
        assert data['host'] == expected and 'alt' not in data, bind

    lan, tail = '192.0.2.1', '100.64.0.1'
    def discover(*args):
        return subprocess.check_output([binary, 'pair', *live, *args], timeout=10,
                                       env=dict(env, LD_PRELOAD=str(fixture)), text=True)
    suffix = '&port=22&user=alice&hostkey=' + quote(fingerprint, safe='') + '\n'
    assert discover('--uri') == f'n2t://pair?v=2&transport=ssh&host={lan}&alt={tail}' + suffix
    assert json.loads(discover('--json')) == dict(transport='ssh', host=lan, alt=tail,
                                                 port=22, user='alice', hostkey=fingerprint)
    for flags, host in [(['--host', lan], lan), (['--tailscale'], tail)]:
        assert discover(*flags, '--uri') == f'n2t://pair?v=1&transport=ssh&host={host}' + suffix
        assert 'alt' not in json.loads(discover(*flags, '--json'))

    with terminal(live, LD_PRELOAD=str(fixture)) as tty:
        end = probe(tty, True)
        image = credentials = None
        for host, alt in [(lan, tail), (lan, None), (tail, None), (lan, tail)]:
            if image:
                assert os.write(tty.master, b'\t') == 1
            tty.read(waiting, end)
            start, end = end, waiting.search(tty.out, end).end()
            output = tty.out[start:end]
            summary = f'SSH {host}:22' + (f' / {alt}:22' if alt else '')
            assert (summary+'\n').encode() in output and b'Tab: next card.' in output
            commands = frames(output)
            if image:
                deleted(commands.pop(0), image)
            image, raster = image_raster(commands, 57 if alt else 53)
            current = enrollment(decode(raster), host, alt)
            assert credentials is None or current == credentials
            credentials = current
        tty.proc.send_signal(signal.SIGINT)
        output = tty.finish(status=130)
        [cleanup] = frames(output[end:])
        deleted(cleanup, image)
        assert output.count(credentials[1].encode()) == 4

discovery_tests()

def iroh_tests(control):
    endpoint = 'ybndrfg8ejkmcpqxot1uwisza345h769' + 'y'*20
    identity = f'{endpoint} 22\n'.encode()
    control.bind(str(home / 'n2t/iroh.sock'))
    os.chmod(control.getsockname(), 0o600)
    control.listen()
    control.settimeout(5)

    def exchange(reply, pattern=b'ID\n'):
        conn, _ = control.accept()
        with conn, conn.makefile('rb') as stream:
            conn.settimeout(2)
            match = re.fullmatch(pattern, stream.readline(256))
            assert match
            conn.sendall(reply)
            return match.groups()

    args = [binary, 'pair', *live, '--host', address]
    automatic = env.copy()
    del automatic['N2T_IROH_AUTO']
    def output(mode, reply=identity, *extra, settings=automatic, host=address):
        with subprocess.Popen([*args[:-1], host, mode, *extra], stdout=subprocess.PIPE,
                              env=settings, text=True) as proc:
            if reply:
                exchange(reply)
            out, _ = proc.communicate(timeout=3)
            assert proc.returncode == 0
            return out

    expected = dict(transport='ssh', host=address, port=22, user='alice', hostkey=fingerprint)
    assert json.loads(output('--json')) == dict(expected, iroh=endpoint)
    assert json.loads(output('--json', None, '--no-iroh')) == expected
    assert json.loads(output('--json', None, settings=env)) == expected
    for host in ('192.0.2.99', 'remote.example', '2001:db8::1', '::1%missing-zone'):
        assert json.loads(output('--json', None, host=host)) == dict(expected, host=host)
    fixture = home / 'pair-networks.so'
    if fixture.exists():
        scoped = dict(automatic, LD_PRELOAD=str(fixture))
        for host in ('fe80::1%eth0', 'fe80::1%7'):
            assert json.loads(output('--json', settings=scoped, host=host)) == dict(expected, host=host, iroh=endpoint)
        for host in ('fe80::1', 'fe80::1%tailscale0', 'fe80::1%8', 'fe80::1%0', 'fe80::1%unknown'):
            assert json.loads(output('--json', None, settings=scoped, host=host)) == dict(expected, host=host)
    assert json.loads(output('--json', None, '--iroh', 'y'*52, settings=env)) == dict(expected, iroh='y'*52)
    for settings, flags in [(env, []), (automatic, ['--no-iroh'])]:
        with terminal(args[2:] + flags, settings=settings, NO_COLOR='1') as tty:
            tty.read(waiting)
            tty.proc.send_signal(signal.SIGINT)
            assert b'&iroh=' not in tty.finish(status=130)
    assert not select.select([control], [], [], 0)[0]
    with terminal([*args[2:], '--port', '2222'], settings=automatic, NO_COLOR='1') as tty:
        exchange(identity)
        tty.read(waiting)
        tty.proc.send_signal(signal.SIGINT)
        assert b'&iroh=' not in tty.finish(status=130)
    assert not select.select([control], [], [], 0)[0]
    for bad in (identity.replace(b'22', b'2222'), identity[:-1], identity.upper(),
                identity.replace(b'y 22', b'b 22'), identity + b'junk'):
        assert json.loads(output('--json', bad)) == expected
    assert output('--uri') == (f'n2t://pair?v=3&transport=ssh&host={address}&port=22&user=alice'
                               f'&hostkey={quote(fingerprint, safe="")}&iroh={endpoint}\n')

    registration = rb'ENROLL ([0-9a-f]{64}) (\S+) 120\n'
    direct = home / 'direct-keys'
    with terminal([*args[2:], '--iroh', endpoint, '--authorized-keys', str(direct)]) as tty:
        exchange(identity)
        _, path = exchange(b'ERR\n', registration)
        end = probe(tty, True)
        tty.read(waiting, end)
        assert not os.path.exists(path)
        _, raster = image_raster(frames(tty.out[end:]), 61)
        port, token = enrollment(decode(raster), address, iroh=endpoint)
        assert phone(port, token)() == b'OK\n'
        tty.read()
        _, error = tty.proc.communicate(timeout=3)
        assert tty.proc.returncode == 0 and b'Iroh enrollment unavailable' in error
        assert direct.read_bytes() == key+b'\n' and token.encode() not in error

    alt = '127.0.0.2'
    target = home / 'iroh-keys'
    for success in (False, True):
        with terminal([*args[2:], '--alt', alt, '--authorized-keys', str(target)], settings=automatic) as tty:
            exchange(identity)
            selector, path = exchange(b'OK\n', registration)
            local = pathlib.Path(os.fsdecode(path))
            assert local.is_socket() and stat.S_IMODE(local.stat().st_mode) == 0o600
            end = probe(tty, True)
            credentials = None
            for modules, second, route in [(61, alt, endpoint), (57, alt, None), (53, None, None)]:
                if credentials:
                    assert os.write(tty.master, b'\t') == 1
                tty.read(waiting, end)
                start, end = end, waiting.search(tty.out, end).end()
                commands = frames(tty.out[start:end])
                if credentials:
                    deleted(commands.pop(0), image)
                image, raster = image_raster(commands, modules)
                current = enrollment(decode(raster), address, second, route)
                assert credentials is None or credentials == current
                credentials = current
            port, token = credentials
            assert selector.decode() == hashlib.sha256(b'n2t-iroh-enroll:' + token.encode()).hexdigest()
            attempt = phone(port, token)
            assert attempt(wrong=True, local=local) == b''
            assert attempt(wrong=True) == b''
            assert not target.exists()
            assert attempt(wrong=not success, local=local) == (b'OK\n' if success else b'')
            exchange(b'OK\n', b'UNENROLL ' + selector + b'\n')
            if success:
                assert b'Paired!' in tty.finish() and target.read_bytes() == key+b'\n'
            else:
                _, error = tty.proc.communicate(timeout=3)
                assert tty.proc.returncode == 1 and b'three failed attempts' in error
                assert not target.exists()
            assert tty.out.count(token.encode()) == 3 and selector not in tty.out
            assert not local.exists()

if sys.platform.startswith('linux'):
    with socket.socket(socket.AF_UNIX) as control:
        iroh_tests(control)
    dual_keys = home / 'dual-keys'
    with pairing('--authorized-keys', str(dual_keys), alt='127.0.0.2') as (proc, attempt):
        assert attempt(wrong=True) == b''
        assert attempt(host='127.0.0.2') == b'OK\n'
    assert proc.returncode == 0 and dual_keys.read_bytes() == key+b'\n'

for invalid in ([b'restrict '+key, key+b'\r', key+b'\n'+key],
                [key.replace(b'AAAA', b'BAAA', 1), key.replace(b'AAAA', b'!!!!', 1),
                 key.replace(b'n2t-android', b'n2t-android\x00')]):
    with pairing() as (proc, attempt):
        for line in invalid:
            assert attempt(line) == b''
    assert proc.returncode == 1 and not keys.exists()

with pairing() as (proc, attempt):
    assert attempt(uppercase=True) == b''
    assert attempt(b'x'*446) == b''  # Maximum sized frame.
    assert attempt(key.replace(b'n2t-android', b'n2t-unknown')) == b''
assert proc.returncode == 1 and not keys.exists()
with pairing() as (proc, attempt):
    for _ in range(3):
        assert attempt(wrong=True) == b''
assert proc.returncode == 1 and not keys.exists()
with pairing() as (proc, attempt):
    assert attempt(wrong=True) == b'' and not keys.exists()
    assert attempt() == b'OK\n'
assert proc.returncode == 0 and keys.read_bytes() == key+b'\n'
assert stat.S_IMODE(keys.parent.stat().st_mode) == 0o700
assert stat.S_IMODE(keys.stat().st_mode) == 0o600

custom = home / 'custom'
os.umask(0o077)
for prefix in (b'', b'from="127.0.0.1",command="echo \\"a b\\""  '):
    original = prefix+key.split(b' n2t-')[0]+b' old name\n'
    custom.write_bytes(original)
    with pairing('--authorized-keys', str(custom)) as (proc, attempt):
        assert attempt() == b'OK\n'
    assert proc.returncode == 0 and custom.read_bytes() == original
original = b'# '+key+b'\n# no trailing newline'
custom.write_bytes(original)
with pairing('--authorized-keys', str(custom)) as (proc, attempt):
    assert attempt() == b'OK\n'
assert proc.returncode == 0 and custom.read_bytes() == original+b'\n'+key+b'\n'
with custom.open() as locked:
    fcntl.flock(locked, fcntl.LOCK_EX)
    with pairing('--authorized-keys', str(custom)) as (proc, attempt):
        assert attempt() == b''
    assert proc.returncode == 1
link = home / 'link'
link.symlink_to(custom)
with pairing('--authorized-keys', str(link)) as (proc, attempt):
    assert attempt() == b''
assert proc.returncode == 1 and custom.read_bytes() == original+b'\n'+key+b'\n'
with pairing() as (proc, attempt):
    proc.send_signal(signal.SIGINT)
assert proc.returncode == 130
def desktop_tests():
    from concurrent.futures import ThreadPoolExecutor
    from urllib.parse import urlencode
    tools = home / 'pair tools'
    tools.mkdir(mode=0o700)
    cli = shutil.copy(binary, tools / 'n2t')
    config = home / 'n2t'
    local = dict(env, PATH=str(tools) + os.pathsep + os.environ['PATH'])
    endpoint = 'y'*52
    def script(name, code):
        path = tools / name
        path.write_text(f'#!{sys.executable}\nimport os, sys, socket\n' + code)
        path.chmod(0o700)
    script('n2t-iroh', '''
if sys.argv[1] == 'serve':
    assert sys.argv[2] == '--ssh-addr'
    assert os.getsid(0) == os.getpid()
    import signal, time
    mode = os.getenv('STARTER')
    if mode == 'manager':
        with open('restored', 'w') as f:
            print(sys.argv[3], file=f)
    else:
        assert sys.argv[3:] == ['127.0.0.1:2222']
    if mode in ('timeout', 'loser', 'late-loser'):
        signal.signal(signal.SIGTERM, signal.SIG_IGN)
        with open('starter.pid', 'w') as f:
            print(os.getpid(), file=f)
        if mode == 'timeout':
            time.sleep(8)
        else:
            with open('starter.ready', 'w') as ready:
                print(os.getpid(), file=ready)
            if mode == 'late-loser':
                signal.alarm(6)
                while os.path.exists('starter.pid'):
                    time.sleep(.01)
        sys.exit(1)
    if mode in ('winner', 'early-winner'):
        signal.alarm(4)
        with open('starter.ready') as ready:
            loser = int(ready.read())
        # Only the early winner publishes before waitpid. A zombie still answers kill(0).
        while mode == 'winner':
            try:
                os.kill(loser, 0)
            except ProcessLookupError:
                break
            time.sleep(.01)
        signal.alarm(0)
    with socket.socket(socket.AF_UNIX) as control:
        control.bind('n2t/iroh.sock')
        control.listen()
        control.settimeout(4)
        peer, _ = control.accept()
        assert peer.recv(64) == b'ID\\n'
        peer.sendall(b'y'*52 + b' ' + sys.argv[3].rsplit(':', 1)[1].encode() + b'\\n')
        peer.close()
        if mode == 'manager':
            sys.exit(0)
        peer, _ = control.accept()
        assert peer.recv(512).startswith(b'ENROLL ')
        peer.sendall(b'OK\\n')
        peer.close()
    sys.exit(0)
assert sys.argv[1:3] == ['dial', 'y'*52]
if len(sys.argv) == 3:
    assert sys.stdin.buffer.readline().startswith(b'SSH-2.0-')
    print('iroh-ssh', flush=True)
else:
    import hmac, hashlib
    assert sys.argv[3:] == ['--enroll-selector', hashlib.sha256(b'n2t-iroh-enroll:' + b'ab'*32).hexdigest()]
    nonce = b'12'*32 + b'\\n'
    os.write(1, nonce)
    proof, line = sys.stdin.buffer.readline().rstrip(b'\\n').split(b' ', 1)
    assert line.endswith(b' n2t-desktop')
    assert proof == hmac.new(bytes.fromhex('ab'*32), b'n2t-enroll-v1\\n' + nonce + line, 'sha256').hexdigest().encode()
    import fcntl
    with open('n2t/pair.lock') as lock:
        try:
            fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
            raise AssertionError('alias unlocked during enrollment')
        except BlockingIOError:
            pass
    with open('enrollments', 'a') as log:
        print('authorized', file=log)
    print('OK', flush=True)
''')
    socket_path = config / 'iroh.sock'
    socket_path.unlink(missing_ok=True)
    auto = [*live, '--host', address, '--port', '2222']
    state = home / 'state'
    default = dict(local, XDG_STATE_HOME=str(state))
    del default['N2T_IROH_AUTO']
    enabled = dict(default, N2T_IROH_AUTO='1')

    def startup(settings=default, *flags, starts=False, route=None):
        with terminal([*auto, *flags], executable=cli, settings=settings, NO_COLOR='1') as tty:
            tty.read(waiting)
            if 'STARTER' in settings:
                # Check before the parent exits so even an unreaped zombie fails.
                pid_file = home / 'starter.pid'
                pid = int(pid_file.read_text())
                # Release the late loser only after the CLI has accepted the winning ID.
                late = settings['STARTER'] == 'late-loser'
                if late:
                    assert b'&iroh=' in tty.out
                    os.kill(pid, 0)
                pid_file.unlink()
                deadline = time.monotonic() + 2
                while True:
                    try:
                        os.kill(pid, 0)
                    except ProcessLookupError:
                        break
                    assert late and time.monotonic() < deadline, settings['STARTER'] + ' still present'
                    time.sleep(.01)
            tty.proc.send_signal(signal.SIGINT)
            out = tty.finish(status=130)
        assert socket_path.exists() == starts
        socket_path.unlink(missing_ok=True)
        expected = endpoint if starts else route
        assert (b'&iroh=' in out) == bool(expected)
        if expected:
            assert f'&iroh={expected}&enroll_port='.encode() in out

    startup(starts=True)
    startup(dict(default, N2T_IROH_AUTO='yes'), starts=True)
    startup(enabled, starts=True)
    startup(dict(enabled, STARTER='timeout'))
    os.mkfifo('starter.ready')
    for winner_mode, loser_mode in [('winner', 'loser'), ('early-winner', 'late-loser')]:
        with subprocess.Popen([tools / 'n2t-iroh', 'serve', '--ssh-addr', '127.0.0.1:2222'],
                              env=dict(local, STARTER=winner_mode), start_new_session=True) as winner:
            startup(dict(enabled, STARTER=loser_mode), starts=True)
            assert winner.wait(timeout=3) == 0
    startup(enabled, '--no-iroh')
    startup(enabled, '--iroh', endpoint, route=endpoint)
    startup(local, '--iroh', endpoint, route=endpoint)
    startup(default, '--alt', '192.0.2.99')
    for invalid in (['--alt', 'example.org'], ['--authorized-keys', 'bad/']):
        result = subprocess.run([cli, 'pair', *auto, *invalid], env=default, capture_output=True, timeout=5)
        assert result.returncode == 1 and not socket_path.exists()
    helper = tools / 'n2t-iroh'
    helper.rename(home / 'n2t-iroh')
    startup(dict(default, PATH=str(home)), starts=True)
    before = time.monotonic()
    startup(dict(default, PATH=str(tools)))
    assert time.monotonic() - before < 2
    (home / 'n2t-iroh').rename(helper)

    def restore(addr=None, settings=default):
        restored = home / 'restored'
        managed = dict(settings, STARTER='manager')
        def server(action):
            # Wait for the CLI itself, without waiting for daemon stdout to close.
            with subprocess.Popen([cli, 'server', action], env=managed,
                                  stdout=subprocess.DEVNULL) as proc:
                try:
                    status = proc.wait(timeout=8)
                except subprocess.TimeoutExpired as exc:
                    proc.kill()
                    raise AssertionError(f'server {action} process still running after 8 seconds') from exc
                assert status == 0, (action, status)
        try:
            server('start')
            assert restored.exists() == (addr is not None)
            if addr is not None:
                assert restored.read_text() == addr + '\n'
        finally:
            server('stop')
            restored.unlink(missing_ok=True)
            socket_path.unlink(missing_ok=True)

    marker = state / 'n2t/iroh.enabled'
    marker.parent.mkdir(mode=0o700, parents=True, exist_ok=True)
    restore()
    marker.touch(mode=0o600)
    restore('127.0.0.1:22')
    for addr in ('127.0.0.2:2222', '127.255.255.255:65535', '[::1]:22', '[::1%3]:2222'):
        marker.write_text(addr + '\n')
        restore(addr)
    for bad in (b'0\n', b'65536\n', b'22x\n', b'-1\n', b'22\n3\n', b'22', b'1'*128,
                b'localhost:22\n', b'192.0.2.1:22\n', b'127.0.0.2:022\n', b'127.0.0.2:22',
                b'127.0.0.2\0x:22\n', b'127.0.0.2:22\n3\n', b'127.0.0.2:65536\n',
                b'[::]:22\n', b'[::2]:22\n', b'::1:22\n', b'[::1%bad]:22\n', b'[::1]:0\n'):
        marker.write_bytes(bad)
        restore()
    marker.write_bytes(b'2222\n')
    restore('127.0.0.1:2222')
    restore('127.0.0.1:2222', enabled)
    restore(settings=dict(default, N2T_IROH_AUTO='0'))
    startup(dict(default, N2T_IROH_AUTO='0'))
    for settings in (default, enabled):
        for mode in ('--uri', '--json', '--no-enroll'):
            out = subprocess.check_output([cli, 'pair', *auto, mode], env=settings, timeout=6)
            assert b'iroh' not in out and not socket_path.exists()
    marker.chmod(0o644)
    restore()
    marker.chmod(0o600)
    marker.parent.chmod(0o755)
    restore()
    marker.parent.chmod(0o700)
    os.link(marker, state / 'link')
    restore()
    (state / 'link').unlink()
    marker.rename(state / 'file')
    marker.symlink_to(state / 'file')
    restore()
    marker.unlink()
    os.mkfifo(marker, 0o600)
    restore()
    marker.unlink()
    fallback = home / '.local/state/n2t'
    fallback.mkdir(mode=0o700, parents=True, exist_ok=True)
    (fallback / 'iroh.enabled').touch(mode=0o600)
    marker.parent.rename(state / 'old')
    marker.parent.symlink_to(fallback)
    restore()
    restore('127.0.0.1:22', dict(default, XDG_STATE_HOME='relative'))
    script('ssh-keyscan', '''
port = int(sys.argv[sys.argv.index('-p')+1])
if port != 22:
    sys.exit(1)
if sys.argv[-1].startswith('wrong-'):
    print('test', open('n2t/id_ed25519.pub').read())
    sys.exit(0)
print('# 127.0.0.1:22 SSH-2.0-OpenSSH_10.6')
print('  # ssh-ed25519 ignored')
print('test', ''' + repr(public.strip()) + ')')
    def pair(*args, ok=True, input=None, settings=local):
        result = subprocess.run([cli, 'pair', *args], env=settings, input=input,
                                capture_output=True, timeout=15, text=True)
        assert (result.returncode == 0) == ok, (result.returncode, result.stderr)
        assert 'n2t://pair?' not in result.stdout+result.stderr
        assert 'ab'*32 not in result.stdout+result.stderr
        return result
    def uri(**fields):
        params = dict(v=1, host=address, user='alice', port=22, transport='ssh', hostkey=fingerprint)
        params.update(fields)
        return 'n2t://pair?' + urlencode({k: v for k, v in params.items() if v is not None})
    for bad in [uri(v=3), uri(iroh=endpoint), uri(alt='other'), uri(v=2, alt=address),
                uri(host=None), uri(host=''), uri(host='.desk'), uri(v=2, host=None, alt=address),
                uri(v=2, host='', alt=address), uri(v=3, host=None, iroh=''),
                uri(v=3, iroh='b'*52), uri(transport='tcp'), uri(user='a\nHost *'), uri(port=0),
                uri(enroll_port=22), uri(enroll_token='ab'*32), uri()+'&%76=1', uri()+'&extra=1',
                uri()+'%', uri()+'#', uri(hostkey='SHA256:'+'A'*43)]:
        pair(bad, ok=False)
    for name in ['.bad', '.', '..', '..desk', 'bad\nHost *']:
        pair(uri(), '--name', name, ok=False)
    for bad in ['', '\n', uri() + '\0', uri(enroll_token='ab'*32), uri() + 'ab'*1024]:
        pair('--import', '-', input=bad, ok=False)
    for args in [[], ['file'], ['-', uri()], ['-', '--import', '-'], ['-', '--json']]:
        pair('--import', *args, input=uri(), ok=False)
    with terminal(['--import', '-']) as tty:
        assert select.select([tty.proc.stderr], [], [], 5)[0]
        assert not termios.tcgetattr(tty.master)[3] & termios.ECHO
        os.write(tty.master, (uri(enroll_token='ab'*32) + '\n').encode())
        tty.read()
        _, error = tty.proc.communicate(timeout=5)
        assert tty.proc.returncode == 1 and not tty.out and error.startswith(b'Pairing URI: ')
        assert b'n2t://pair?' not in error and b'ab'*32 not in error
    for file in ('hosts.json', 'known_hosts', 'ssh_config'):
        assert not (config / file).exists()
    with ThreadPoolExecutor(max_workers=3) as pool:
        list(pool.map(lambda name: pair(uri(), '--name', name), ['desk', 'lab', 'desk2']))
    hosts_file = config / 'hosts.json'
    hosts = json.loads(hosts_file.read_text())
    assert set(hosts) == {'desk', 'lab', 'desk2'}
    # Older versions accepted aliases starting with a dot.
    hosts['.desk'] = hosts['desk'].copy()
    hosts_file.write_text(json.dumps(hosts))
    pair('--import', '-', '--name=studio', input=uri() + '\r\n')
    assert json.loads(hosts_file.read_text()) == {**hosts, 'studio': hosts['desk']}
    script('ssh', r'''
if sys.argv[1:4] != ['-F', '/dev/null', '-T']:
    open('ssh-args', 'w').write('\n'.join(sys.argv[1:]))
    sys.exit(1)
import shlex, subprocess
assert sys.argv[-1] == 'y'*52
assert all(arg == '-o' for arg in sys.argv[4:-1:2])
opts = dict(arg.split('=', 1) for arg in sys.argv[5:-1:2])
assert opts['StrictHostKeyChecking'] == opts['BatchMode'] == 'yes'
assert opts['UserKnownHostsFile'] == opts['GlobalKnownHostsFile'] == 'none'
assert opts['PreferredAuthentications'] == opts['IdentityAgent'] == 'none'
assert opts['HostKeyAlgorithms'] == 'ssh-ed25519' and 0 < int(opts['ConnectTimeout']) <= 12
proxy = shlex.split(opts['ProxyCommand'])
assert subprocess.check_output(proxy, input=b'SSH-2.0-test\r\n', timeout=2) == b'iroh-ssh\n'
command = shlex.split(opts['KnownHostsCommand'])
assert command[-2:] == ['%t', '%K']
print('NONE NONE', file=sys.stderr)
subprocess.run(command[:-2] + ''' + repr(public.split()[:2]) + r''', check=True)
print('Host key verification failed.', file=sys.stderr)
sys.exit(255)
''')
    # Exercise n2t_ssh_config_for_host through the real SSH RPC command.
    for name in ['desk', 'des', 'Desk', 'desk3', '127.0.0.1']:
        log = home / 'ssh-args'
        log.unlink(missing_ok=True)
        subprocess.run([cli, '--host', name, 'server', 'status'], env=local, capture_output=True, timeout=5)
        args = log.read_text().splitlines()
        assert ('-F' in args) == (name == 'desk')
        if '-F' in args:
            assert args[args.index('-F')+1] == str(config / 'ssh_config')
    target = home / 'desktop-authorized'
    with pairing('--authorized-keys', str(target)) as (proc, attempt):
        pair('--name', 'Desk', '--import', '-', input=proc.uri, ok=False)
        assert not target.exists()
        # Only the alternate route reaches this enrollment listener.
        pair('--name', 'alternate', '--import', '-', input=proc.uri.replace('v=1', 'v=3').replace(
            'host=127.0.0.1', 'host=127.0.0.2&alt=127.0.0.1') + '&iroh=' + endpoint)
    assert proc.returncode == 0
    assert target.read_text() == (config / 'id_ed25519.pub').read_text()
    assert target.read_text().endswith(' n2t-desktop\n')
    info = dict(v=3, host='192.0.2.1', alt=ssh_host, port=2222, iroh=endpoint,
                enroll_port=1, enroll_token='ab'*32)
    pair(uri(**info, hostkey='SHA256:'+'A'*43), ok=False)
    assert '192.0.2.1' not in (config / 'hosts.json').read_text()
    def race(name):
        return subprocess.run([cli, 'pair', '--name', name, '--import', '-'], env=local,
                              input=uri(**info), capture_output=True, timeout=15, text=True)
    with ThreadPoolExecutor(max_workers=2) as pool:
        results = sorted(pool.map(race, ['race', 'RACE']), key=lambda r: r.returncode)
    assert results[0].returncode == 0 and results[1].returncode == 1
    assert 'pairing name already used' in results[1].stderr
    assert (home / 'enrollments').read_text() == 'authorized\n'
    pair('--import', '-', input=uri(**info) + '\n')
    pair(uri(**dict(info, host=None, alt=None)))
    pair(uri(v=3, host=address, alt=ssh_host, iroh=endpoint), '--name', 'primary')
    pair(uri(v=3, host='', iroh=endpoint), '--name', 'remote')
    pair(uri(v=3, host='wrong-primary', alt='wrong-alt', iroh=endpoint), '--name', 'verified')
    pair(uri(v=3, host='wrong-primary', alt=address, iroh=endpoint), '--name', 'verified-alt')
    pair(uri(v=3, host=None, alt=ssh_host, iroh=endpoint), '--name', 'scoped')
    hosts = json.loads((config / 'hosts.json').read_text())
    assert hosts[endpoint]['host'] == hosts['remote']['host'] == ''
    assert hosts['verified']['host'] == hosts['verified']['alt'] == ''
    assert hosts['verified-alt']['host'] == address and hosts['verified-alt']['alt'] == ''
    assert hosts['scoped']['host'] == ssh_host and hosts['scoped']['alt'] == ''
    for file in ('hosts.json', 'known_hosts', 'ssh_config', 'id_ed25519', 'id_ed25519.pub'):
        path = config / file
        assert stat.S_IMODE(path.stat().st_mode) == 0o600
        assert 'ab'*32 not in path.read_text()
    ssh = (config / 'ssh_config').read_text()
    known = (config / 'known_hosts').read_text().splitlines()
    assert len(known) == len(hosts)
    for name in hosts:
        block = ssh.split('Host ' + name + '\n')[1].split('\nHost ')[0]
        assert 'StrictHostKeyChecking yes' in block and 'IdentitiesOnly yes' in block
        assert f'UserKnownHostsFile "{config}/known_hosts"' in block
        assert 'GlobalKnownHostsFile none' in block and 'UpdateHostKeys no' in block
        assert f'HostKeyAlias n2t-{name}\n' in block
        assert f'n2t-{name} ' + public.split(' test')[0] in known
        if name in (endpoint, 'remote', 'verified'):
            assert 'dial ' + endpoint in block and '--lan' not in block
        if name == 'alternate':
            assert block.rstrip().endswith(f'dial {endpoint} --lan 127.0.0.1:22 --lan 127.0.0.2:22')
        if name == 'primary':
            assert block.rstrip().endswith(f"dial {endpoint} --lan 127.0.0.1:22 --lan '[fe80::1%%eth0]':22")
        if name == '192.0.2.1':
            assert block.rstrip().endswith(f"dial {endpoint} --lan 192.0.2.1:2222 --lan '[fe80::1%%eth0]':2222")
    assert 'HostName fe80::1%%eth0\n' in ssh
    assert "dial " + endpoint + " --lan '[fe80::1%%eth0]':22" in ssh

    # Importing without the helper must leave direct hosts usable and Iroh-only aliases protected.
    helper.rename(tools / 'disabled')
    (tools / 'ssh-keygen').symlink_to(shutil.which('ssh-keygen'))
    missing = dict(local, PATH=str(tools))
    result = pair(uri(v=3, host='', iroh=endpoint), '--name', 'only', settings=missing, ok=False)
    assert 'n2t-iroh' in result.stderr
    pair(uri(v=3, iroh=endpoint), '--name', 'direct', settings=missing)
    ssh = (config / 'ssh_config').read_text()
    for name in ('direct', 'primary', 'remote'):
        block = ssh.split('Host ' + name + '\n')[1].split('\nHost ')[0]
        assert ('ProxyCommand' in block) == (name == 'remote')
        assert 'StrictHostKeyChecking yes' in block
    assert 'Host only\n' not in ssh

    for char, name in [('%', 'percent'), ("'", 'quote')]:
        directory = home / ('tools' + char)
        directory.mkdir()
        (directory / 'n2t-iroh').symlink_to(tools / 'disabled')
        settings = dict(local, PATH=str(directory) + os.pathsep + str(tools))
        pair(uri(v=3, host=None, iroh=endpoint), '--name', 'only', settings=settings, ok=False)
        authorized = home / (name + '-keys')
        with pairing('--authorized-keys', str(authorized)) as (proc, attempt):
            live_uri = proc.uri.replace('v=1', 'v=3') + '&iroh=' + endpoint
            pair('--import', '-', '--name', name, input=live_uri, settings=settings)
        assert authorized.read_text() == (config / 'id_ed25519.pub').read_text()
        block = (config / 'ssh_config').read_text().split('Host ' + name + '\n')[1].split('\nHost ')[0]
        assert 'ProxyCommand' not in block and 'HostName 127.0.0.1\n' in block

    # Reject unsafe destinations without redirecting output or accepting a new host.
    victim = home / 'victim'
    victim.write_text('untouched')
    known = config / 'known_hosts'
    known.unlink()
    known.symlink_to(victim)
    pair(uri(), '--name', 'unsafe', ok=False)
    assert victim.read_text() == 'untouched' and 'unsafe' not in (config / 'hosts.json').read_text()

desktop_tests()
)python";
    pid_t pid = fork();
    REQUIRE(pid >= 0);
    if (!pid) {
        if (chdir(root.c_str()) || setenv("HOME", root.c_str(), 1) ||
            setenv("XDG_CONFIG_HOME", root.c_str(), 1) || setenv("XDG_STATE_HOME", root.c_str(), 1) ||
            setenv("XDG_RUNTIME_DIR", root.c_str(), 1))
            _exit(126);
        execlp("python3", "python3", "-I", "-c", script, binary.c_str(), fingerprint, ssh_key,
               ssh_host, ssh_user, qr.c_str(), nullptr);
        _exit(127);
    }
    int status;
    REQUIRE(waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

void tcp_tests(const fs::path &binary, const fs::path &root)
{
    const string config_psk(64, 'a');
    auto config = root / "server-config.lua";
    write_file(config, "return {Config={server={tcp_bind='desk.local',tcp_port=7420,"
                       "crypto_key_path='key',psk_hex='" + config_psk + "'}}}\n");
    const Args base{"--tcp", "--config", config.string()};
    rejected(run(binary, root, {"--tcp", "--config", config.string(), "--host", "desk",
                                "--alt", "other", "--json", "--pin", pin}));
    const string expected = string("n2t://pair?v=1&transport=tcp&host=desk.local&port=7420&pin=") +
                            pin + "&psk=" + psk;
    for (const auto &key : {unhex(scalar), unhex(pin) + unhex(scalar)}) {
        write_file(root / "key", key);
        auto json = run(binary, root, {"--tcp", "--config", config.string(), "--json"});
        REQUIRE(json.status == 0 && json.err.empty());
        REQUIRE(json.out == string("{\"host\":\"desk.local\",\"pin\":\"") + pin +
                                "\",\"port\":7420,\"transport\":\"tcp\"}\n");
        redacted(json.out, {"n2t://pair?", psk, config_psk, scalar});
    }

    Args args = base;
    args.push_back("--psk-stdin");
    qr_matches(run(binary, root, args, string(psk) + "\n"), qr_text(expected, 49),
               string("TCP desk.local:7420\nPublic pin: ") + pin +
                   "\nWarning: This QR code contains a reusable secret. Keep it private.\n");
    args.push_back("--uri");
    auto uri = run(binary, root, args, string(psk) + "\r\n");
    REQUIRE(uri.status == 0 && uri.out == expected + "\n");
    REQUIRE(uri.err.find("private") != string::npos && uri.err.find("PSK") != string::npos);
    redacted(uri.err, {"n2t://pair?", psk, config_psk, scalar});

    for (const auto &invalid : {string(), string(psk) + "0\n", string(64, 'z') + "\n"}) {
        auto result = run(binary, root, args, invalid);
        rejected(result, {"n2t://pair?", psk, config_psk, string(64, 'z')});
        REQUIRE(result.err.find("64 hexadecimal digits") != string::npos);
    }
    args = base;
    args.push_back("--json");
    for (const auto &invalid : {string(31, 'x'), string(32, '\0') + unhex(scalar)}) {
        write_file(root / "key", invalid);
        rejected(run(binary, root, args), {"n2t://pair?", psk, config_psk, scalar});
    }

    for (const string bind : {"", "tcp_bind='127.0.0.1'", "tcp_bind='::ffff:127.0.0.1'"}) {
        write_file(config, "return {Config={server={" + bind + "}}}\n");
        auto result = run(binary, root, {"--tcp", "--config", config.string(), "--json", "--pin", pin});
        rejected(result);
        REQUIRE(result.err.find(bind.empty() ? "no Config.server.tcp_bind" : "loopback") != string::npos);
    }

    write_file(config, "print('" + config_psk + "')\nerror('" + config_psk + "')\n");
    auto invalid_config = run(binary, root, args);
    rejected(invalid_config, {config_psk, config.string()});
    REQUIRE(invalid_config.err.find("cannot load server config") != string::npos);

    auto log = root / "n2t/n2t.log";
    if (fs::exists(log))
        redacted(read_file(log), {"n2t://pair?", psk, config_psk, scalar});
}
} // namespace

int main(int argc, char **argv)
{
    try {
        REQUIRE(argc == 1 || (argc == 2 && fs::path(argv[1]).is_absolute()));
        const fs::path binary = argc == 1 ? fs::absolute("build/n2t") : fs::path(argv[1]);
        Sandbox box;
        startup(binary, box.root);
        const string qr = ssh_tests(binary, box.root);
        tcp_tests(binary, box.root);
        terminal_and_enrollment_tests(binary, box.root, qr);
        std::cout << "Pairing CLI tests passed\n";
        return 0;
    } catch (const std::exception &error) {
        std::cerr << "test_pair: " << error.what() << '\n';
        return 1;
    }
}
