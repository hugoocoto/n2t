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
        auto pattern = (fs::temp_directory_path() / "n2t-test-pair-XXXXXX").string();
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
    Args environment{"TERM=xterm-256color", "COLORTERM=truecolor"};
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

void qr_matches(const Result &result, const string &qr, const string &summary)
{
    REQUIRE(result.status == 0 && result.err.empty());
    redacted(result.out, {"n2t://pair?", psk});
    REQUIRE(result.out == qr + summary);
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
               string("SSH [fe80::1%eth0]:22\nUser: ") + ssh_user + "\nHost key fingerprint: " + fingerprint + "\n");

    args = {"--host", "192.0.2.1", "--alt", ssh_host, "--user", "alice", "--hostkey", fingerprint,
            "--port", "2222", "--uri"};
    const string dual = "n2t://pair?v=2&transport=ssh&host=192.0.2.1&alt=fe80%3A%3A1%25eth0"
                        "&port=2222&user=alice&hostkey=SHA256%3As3Z2A%2BmldeflHo5TMMEUA7MlkMg96xvtqH9DGLHHZmE";
    uri = run(binary, root, args);
    REQUIRE(uri.status == 0 && uri.out == dual + "\n" && uri.err.empty());
    args.back() = "--no-enroll";
    qr_matches(run(binary, root, args), qr_text(dual, 45),
               string("SSH 192.0.2.1:2222 / [fe80::1%eth0]:2222\nUser: alice\nHost key fingerprint: ") +
                   fingerprint + "\n");
    args.pop_back();
    rejected(run(binary, root, args), {ssh_host, fingerprint});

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
import base64, contextlib, errno, fcntl, hmac, json, os, pathlib, pty, re, select, shutil
import signal, socket, stat, struct, subprocess, sys, termios, time
from urllib.parse import parse_qsl, quote, urlsplit

binary, fingerprint, public, ssh_host, ssh_user, plain_qr = sys.argv[1:]
home = pathlib.Path.cwd()
keys = home / '.ssh/authorized_keys'
key = public.split(' test')[0].encode() + b' n2t-android'
address = '127.0.0.1'
env = dict.fromkeys(('HOME', 'XDG_CONFIG_HOME', 'XDG_STATE_HOME', 'XDG_RUNTIME_DIR', 'PREFIX'), str(home))
env.update(TERM='xterm-256color', COLORTERM='truecolor')
os.umask(0)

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
    # shortcut: versions 9-L and 10-L in byte mode, extend if the fixtures grow.
    n = len(qr)
    assert n in (53, 57) and all(len(row) == n for row in qr)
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
    assert len(bits) == (292 if n == 53 else 346)*8
    raw = [bits[i:i+8] for i in range(0, len(bits), 8)]
    if n == 53:
        data = ''.join(raw[:232:2] + raw[1:232:2])
        header = 12
    else:
        # Version 10-L interleaves 68, 68, 69 and 69 data bytes.
        data = ''.join(raw[:272:4] + raw[1:272:4] + raw[2:272:4] + [raw[272]] +
                       raw[3:272:4] + [raw[273]])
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
            yield proc, phone(port, token)
            proc.wait(timeout=3)
            output, error = proc.stdout.read(), proc.stderr.read()
            assert token not in output+error and 'n2t://pair?' not in output+error
            if proc.returncode == 0:
                assert 'Paired! Key added to ' in output and not error
            else:
                assert 'Paired!' not in output
        finally:
            if proc.poll() is None:
                proc.kill()

def enrollment(text, host, alt=None):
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
    assert fields == expected
    assert 0 < port <= 65535 and re.fullmatch('[a-f0-9]{64}', token)
    assert len(text) == 221 + len(str(port)) - 5 + len(host) - len(address) + (5+len(alt) if alt else 0)
    return port, token

def phone(port, token):
    nonces = set()

    def attempt(line=key, wrong=False, uppercase=False, host=address):
        with socket.create_connection((host, port), timeout=2) as sock:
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
        assert b'n2t://pair?' not in self.out
        return bytes(self.out)

@contextlib.contextmanager
def terminal(args, size=geometry, **overrides):
    master, slave = pty.openpty()
    try:
        fcntl.ioctl(slave, termios.TIOCSWINSZ, struct.pack('HHHH', *size))
        mode = termios.tcgetattr(slave)
        mode[1] &= ~termios.OPOST
        termios.tcsetattr(slave, termios.TCSANOW, mode)
        with subprocess.Popen([binary, 'pair', *args], env=dict(env, **overrides),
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
    assert b'Paired! Key added to ' in tail and token.encode() not in tty.out
    [cleanup] = frames(tail)
    deleted(cleanup, image)
    assert kitty_keys.read_bytes() == key+b'\n'

def discovery_tests():
    # Supply two discovery addresses to these children only, leaving the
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

int getifaddrs(struct ifaddrs **list)
{
    static struct sockaddr_in lan = {.sin_family = AF_INET}, tail = {.sin_family = AF_INET};
    static struct ifaddrs interfaces[] = {
        {.ifa_next = &interfaces[1], .ifa_name = "eth0", .ifa_flags = IFF_UP,
         .ifa_addr = (struct sockaddr *)&lan},
        {.ifa_name = "tailscale0", .ifa_flags = IFF_UP, .ifa_addr = (struct sockaddr *)&tail}
    };
    inet_pton(AF_INET, "192.0.2.1", &lan.sin_addr);
    inet_pton(AF_INET, "100.64.0.1", &tail.sin_addr);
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
        assert credentials[1].encode() not in output

discovery_tests()

if sys.platform.startswith('linux'):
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
    assert attempt(key.replace(b'n2t-android', b'n2t-desktop')) == b''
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
        REQUIRE(argc == 2 && fs::path(argv[1]).is_absolute());
        const fs::path binary = argv[1];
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
