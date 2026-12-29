#!/usr/bin/env bash
# Requires the normal native build tools, Python 3.10+, xvfb-run and ImageMagick.
set -euo pipefail
cd "$(dirname "$0")/.."
umask 077
work=$(mktemp -d "$HOME/.n2t-m62-test.XXXXXXXX")
socket_dir=
cleanup() {
    if [[ -n $socket_dir ]]; then rm -r -- "$socket_dir"; fi
    if [[ -L $work/ghostty-vt ]]; then unlink "$work/ghostty-vt"; fi
    rm -r -- "$work"
}
trap cleanup EXIT
core_sources() {
    local inputs=(server libn2t gui tools protocol Makefile)
    # The source ZIP omits the roadmap.
    if [[ -e ROADMAP.md ]]; then inputs+=(ROADMAP.md); fi
    find "${inputs[@]}" -type f -print0 |
        sort -z | xargs -0 sha256sum
}
# M7.3 supplies the extracted host objects and relocated runtime.
[[ $# == 0 || $# == 2 ]]
build=${1:-$work}
runtime=${2:-$work}
if [[ $# == 0 ]]; then
    core_sources > "$work/before"
    make -sj6 BUILD_DIR="$work" TEST_DIR="$work/tests" GHOSTTY="$PWD/build/ghostty-vt" \
        "$work"/n2t{,-server,-commands,-tabs,-gui,-demo} "$work"/plugins/{n2t-sdl,sdl.n2t.json}
fi

# Supply the trusted host side of the published protocol/tests/desktop.c setup.
# Only the host embeds the opaque server API. Plugins get wire channels only.
cc -Iserver -Iprotocol -Ilibn2t -x c - -x none "$build"/obj/server/n2t_*.o \
    "$build/libn2t-core.a" $(pkg-config --libs lua liblz4 libzstd libsodium) -pthread -lm \
    -o "$work/host" <<'C'
#include "n2t_server.h"
#include <assert.h>
#include <poll.h>
#include <stdio.h>
int main(int argc, char **argv) {
    assert(argc == 2);
    n2t_server_config cfg;
    assert(!n2t_server_config_defaults(&cfg));
    n2t_server *s = n2t_server_create(&cfg);
    n2t_server_config_free(&cfg);
    assert(s && !n2t_server_listen_unix(s, argv[1]));
    const char *names[] = {"output", "manager", "ui", "preview", "list"};
    struct pollfd fds[5];
    for (int i = 0; i < 5; i++) {
        fds[i] = (struct pollfd){n2t_transport_unix_listen(names[i], 1), POLLIN, 0};
        assert(fds[i].fd >= 0);
    }
    puts("ready");
    fflush(stdout);
    while (n2t_server_step(s, 10) >= 0) {
        if (poll(fds, 5, 0) <= 0) continue;
        for (int i = 0; i < 5; i++) {
            if (!(fds[i].revents & POLLIN)) continue;
            n2t_grant g = {.view_id=i+1, .raw=true, .writer=i<3, .preview_only=i==3,
                .role=i ? N2T_CLIENT_ROLE_PLUGIN : N2T_CLIENT_ROLE_VIEWER,
                .caps=N2T_CAP_SESSION_LIST | N2T_CAP_SESSION_WATCH | N2T_CAP_SESSION_VIEW,
                .desktop_view_id=(i>=1 && i<=3), .desktop_ui=i==2};
            if (!i) g.caps = N2T_CAP_DESKTOP_OUTPUT;
            if (i==1) g.caps |= N2T_CAP_DESKTOP_LAYOUT;
            assert(!n2t_server_admit(s, n2t_transport_unix_accept(fds[i].fd), &g));
        }
    }
    return 1;
}
C

plugins=$work/.local/share/n2t/plugins
install -d "$plugins"
install -m755 examples/external-{app/n2t-counter,picker/n2t-alt-picker,viewer/n2t-alt-viewer} "$plugins/"
repo=$PWD
[[ $work != "$repo"/* ]]
cd "$work"
# The relocated install nests HOME deeply enough to exceed the AF_UNIX path limit.
socket_dir=$(mktemp -d /tmp/n2t-m62.XXXXXXXX)
env -i HOME="$work" XDG_RUNTIME_DIR="$socket_dir" TMPDIR="$work" LANG=C.UTF-8 \
    N2T_PLUGIN_PATH="$runtime/plugins" PATH="$plugins:$runtime/plugins:$runtime:/usr/bin:/bin" SDL_VIDEO_DRIVER=x11 SDL_RENDER_DRIVER=software \
    xvfb-run -a -s '-screen 0 800x480x24' python3 -u - <<'PY'
import ast, itertools, json, os, runpy, select, shutil, signal, socket, subprocess as sp, sys, time
from contextlib import ExitStack
from io import StringIO
from pathlib import Path
from struct import pack, unpack
from types import SimpleNamespace
from unittest.mock import patch

label = "Café M6.2"
roles = {"counter":"app", "alt-picker":"desktop", "alt-viewer":"viewer"}
for name in roles:
    path = Path(shutil.which("n2t-" + name))
    assert path.is_relative_to(Path.cwd())
    source = path.read_text()
    assert "sdl" not in source.lower() and "#include" not in source
    for node in ast.walk(ast.parse(source)):
        if isinstance(node, (ast.Import, ast.ImportFrom)):
            modules = [node.module] if isinstance(node, ast.ImportFrom) else [a.name for a in node.names]
            assert all(m.split(".")[0] in sys.stdlib_module_names for m in modules)
print("PASS a  standalone Python programs outside the checkout, stdlib only")
try:
    rows = sp.check_output(["n2t", "plugins"], text=True).splitlines()
    for name, role in roles.items():
        assert any(row.split()[1:3] == [name, role] and row.split()[4] == "user" and row.endswith("selected")
                   and shutil.which("n2t-" + name) in row for row in rows), rows
finally:
    sp.run(["n2t", "shutdown"], check=True)
print("PASS b  user plugins selected", roles)

picker = runpy.run_path(shutil.which("n2t-alt-picker"))
Peer, Reader, blob = (picker[k] for k in ("Peer", "Reader", "blob"))
viewer_module = runpy.run_path(shutil.which("n2t-alt-viewer"))
Frame = viewer_module["Frame"]
stack = ExitStack()

def stop(p):
    p.terminate()
    try:
        p.wait(2)
    except sp.TimeoutExpired:
        p.kill()
        p.wait()

def start(*args, **kw):
    p = sp.Popen(args, **kw)
    stack.callback(stop, p)
    return p

def connect(path):
    s = stack.enter_context(socket.socket(socket.AF_UNIX))
    s.settimeout(5)
    s.connect(path)
    return s

def wire(sock):
    peer = object.__new__(Peer)
    peer.sock, peer.limit = sock, 16777216
    return peer

def viewer_checks():
    for endpoint in (["--stdio"], ["--connect", "stdio://"], ["--fd", "1"]):
        result = sp.run(["n2t-alt-viewer", *endpoint, "--dump-frames", "/dev/stdout"],
                        input=b"", capture_output=True, timeout=3)
        assert result.returncode == 2 and not result.stdout and b"protocol traffic" in result.stderr
    reader, writer = os.pipe()
    with os.fdopen(reader, "rb"), os.fdopen(writer, "wb"):
        result = sp.run(["n2t-alt-viewer", "--fd", str(writer), "--dump-frames", "/dev/stdout"],
                        pass_fds=(writer,), stdout=writer, stderr=sp.PIPE, timeout=3)
    assert result.returncode == 2 and b"protocol traffic" in result.stderr

    transport = Path("viewer-transport")
    transport.write_bytes(b"fixture data")
    for channel in ("stdin", "stdout", "fd"):
        with transport.open("r+b") as stream:
            if channel == "fd":
                endpoint = ["--fd", str(stream.fileno())]
                options = {"pass_fds": (stream.fileno(),)}
            else:
                endpoint = ["--stdio"] if channel == "stdin" else ["--connect", "stdio://"]
                options = {channel: stream}
            result = sp.run(["n2t-alt-viewer", *endpoint, "--dump-frames", str(transport)],
                            stderr=sp.PIPE, timeout=3, **options)
        assert result.returncode == 2 and b"protocol traffic" in result.stderr
        assert transport.read_bytes() == b"fixture data"

    def viewer_peer(sock):
        peer = wire(sock)
        peer.send(2, pack("<4sHHQBI", b"N2T0", 1, 0, 24, 3, 1))
        peer.send(6, pack("<QI", 24, peer.limit))
        return peer

    def selection(selector, rows, expected):
        a, b = socket.socketpair()
        with a, b:
            peer = viewer_peer(a)
            if rows:
                peer.send(0x103, blob(b"".join(pack("<I", sid) + blob(name) + pack("<I", 0)
                                               for sid, name in rows)))
            a.shutdown(socket.SHUT_WR)
            args = SimpleNamespace(session=selector, read_only=True)
            try:
                viewer_module["run"](args, b.fileno(), b.fileno(), None, None, [], 1)
            except ValueError as error:
                assert expected is None and "ambiguous session name" in str(error)
            else:
                assert expected is not None and args.session == str(expected)
            peer.expect(1)
            peer.expect(6)
            if rows:
                peer.expect(0x102)
            if expected is not None:
                assert peer.expect(0x104, expected) == b"\1"
            assert not select.select([a], [], [], 0)[0]

    rooms = [(7, b"shared"), (9, b"unique"), (11, b"shared")]
    for rows in (rooms, rooms[::-1]):
        selection("shared", rows, None)
        selection("unique", rows, 9)
        selection(None, rows, rows[0][0])
    selection("11", [], 11)

    def trial(messages, budget):
        a, b = socket.socketpair()
        with a, b:
            peer = viewer_peer(a)
            for op, data, surface in messages:
                peer.send(op, data, surface, 8 if op == 0x204 else 0)
            a.shutdown(socket.SHUT_WR)
            args = SimpleNamespace(session="1", surface=None, read_only=True, width=80, height=60)
            dump = StringIO()
            run = viewer_module["run"]
            with patch.dict(run.__globals__, PENDING_LIMIT=budget, SURFACE_LIMIT=2):
                run(args, b.fileno(), b.fileno(), None, dump, ["wait-text ready"], 1)
            return [json.loads(line)["text"] for line in dump.getvalue().splitlines()]

    config = (0x112, pack("<IIf", 80, 60, 1), 1)
    resized = (0x112, pack("<IIf", 81, 60, 1), 1)
    body = pack("<ffIfI", 0, 0, 0, 12, 0) + blob(b"ready")
    draw = (0x201, blob(pack("<H", 5) + blob(body)), 1)
    commit = (0x204, pack("<Q", 1), 1)
    second = (0x112, config[1], 2)
    other = (0x201, draw[1], 2)
    assert trial([config, draw, resized, commit, second, other, (0x111, b"", 2),
                  draw, resized, (0x204, pack("<Q", 2), 1)], 160) == [[], ["ready"]]
    for messages in ([config, draw, second, other], [config, second, (0x112, config[1], 3)]):
        try:
            trial(messages, 160)
        except ValueError as error:
            assert "budget" in str(error) or "surfaces" in str(error)
        else:
            raise AssertionError("missing viewer limit")

def writable_picker():
    def listener(path):
        sock = stack.enter_context(socket.socket(socket.AF_UNIX))
        sock.bind(path)
        sock.listen()
        sock.settimeout(3)
        return sock

    def grant(listener, caps):
        peer = wire(stack.enter_context(listener.accept()[0]))
        peer.sock.settimeout(3)
        assert unpack("<4sHHQB", peer.expect(1)[:17])[3] & caps == caps
        peer.send(2, pack("<4sHHQBI", b"N2T0", 1, 2, caps, 1, 1))
        peer.send(6, peer.expect(6))
        return peer

    def prompt(expected):
        draw = Frame()
        while True:
            op, target, data = ui.receive()
            assert target == 2
            if op == 0x204:
                if any(expected in value for value in draw.text):
                    return data
                draw = Frame()
            else:
                assert op == 0x201
                draw.draw(data, None)

    display, manager = listener("private-ui"), listener("private-control")
    proc = start("n2t-alt-picker", "--socket", "private-ui", "--control-socket", "private-control")
    ui = grant(display, 8)
    picker["verify_host"](ui.sock)
    with patch("os.geteuid", return_value=-1):
        try:
            picker["verify_host"](ui.sock)
        except ValueError:
            pass
        else:
            raise AssertionError("accepted mismatched peer UID")
    ui.expect(0x101)
    ui.send(0x101, pack("<I", 1) + blob(b"private"))
    ui.expect(0x110, 1)
    ui.send(0x110, pack("<IIIf", 2, 800, 520, 1), 1)
    ui.expect(0x113, 2)
    first = prompt("Need private 1.2 UI ACK")
    assert not select.select([manager], [], [], 0)[0]
    ui.send(0x205, first + pack("<I", 2), 2)
    control = grant(manager, picker["LIST"] | picker["MANAGE"])
    request = control.expect(0x611)
    identity = pack("<I", 7) + blob(bytes(16))
    row = identity + blob(b"fixture") + blob(b"app") + pack("<BIIBIB", 0, 0, 0, 0, 0, 1)
    control.send(0x613, request + blob(row))
    prompt("fixture")
    ui.send(0x301, pack("<IHB", 27, 0, 1), 2)
    confirmation = prompt("Stop #7")
    ui.send(0x301, pack("<IHB", 28, 0, 1), 2)
    prompt("Stop #7")
    assert not select.select([control.sock], [], [], 0)[0]
    ui.send(0x205, confirmation + pack("<I", 2), 2)
    ui.send(0x301, pack("<IHB", 28, 0, 1), 2)
    stop_request = control.expect(0x61c)
    assert stop_request[4:] == identity
    control.send(0x61d, stop_request[:4] + blob(row))
    prompt("Stopped #7")
    ui.send(0x111, target=2)
    assert proc.wait(3) == 0

def until(fn):
    for _ in range(100):
        value = fn()
        if value:
            return value
        time.sleep(.04)
    raise AssertionError(fn)

def sessions():
    rooms.send(0x102)
    r = Reader(Reader(rooms.expect(0x103)).bytes())
    rows = {}
    while r.pos < len(r.data):
        sid, = r.fields("I")
        name = r.text()
        rows[name] = (sid, *r.fields("I"))
    return rows

requests = itertools.count(1)
def snapshot():
    rid = next(requests)
    monitor.send(0x611, pack("<I", rid))
    reply = Reader(monitor.expect(0x613))
    assert reply.fields("I") == (rid,)
    rows = Reader(reply.bytes())
    result = {}
    while rows.pos < len(rows.data):
        sid, = rows.fields("I")
        launch, name, plugin = rows.bytes(), rows.text(), rows.text()
        pin, viewers, writers, expiring, seconds, managed = rows.fields("BIIBIB")
        result[name] = (f"{sid} {launch.hex()}", viewers, writers)
    return result

def viewer(session, actions):
    p = start("n2t-alt-viewer", "--session", session, "--dump-frames", "/dev/stdout",
              "--script", "/dev/stdin", stdin=sp.PIPE, stdout=sp.PIPE, text=True)
    send(p, actions)
    return p

def send(p, actions):
    print(actions, file=p.stdin, flush=True)

def frame(p, expected):
    for line in p.stdout:
        f = json.loads(line)
        if expected in " ".join(f["text"]):
            return f
    raise AssertionError(expected)

def desktop_frames(layer_count):
    active = None
    draw = Frame()
    while True:
        op, target, data = out.receive()
        if op == 0x708:  # DESKTOP_SCENE
            scene = data[:16]  # revision and input epoch
            layers = Reader(data[28:]).bytes()
            active = unpack("<II", layers[:8])[1] if len(layers) == 40 * layer_count else None
        elif op == 0x201 and target == active:
            draw.draw(data, None)
        elif op == 0x204:
            out.send(0x205, data + pack("<I", 2), target)
            if target == active:
                yield scene, draw.text
                draw = Frame()

def desktop_frame(frames, expected):
    for scene, lines in frames:
        if any(expected in line for line in lines):
            return scene

def desktop_key(scene, key):
    for action in (1, 0):
        out.send(0x709, scene + pack("<H", 0x301) + blob(pack("<IHB", key, 0, action)))

def sdl():
    return start("n2t-sdl", "--session", "counter", "--width", "800", "--height", "480")

def pixels():
    return sp.check_output(["magick", "import", "-window", "root", "-crop", "160x140+0+90",
                            "-depth", "8", "rgb:-"])

def digit():
    data = pixels()
    if data.count(bytes.fromhex("101827")) > 10000 and data.count(bytes.fromhex("f5f7ff")) > 100:
        return data

def timeout(*_):
    raise TimeoutError("M6.2 timed out")

signal.signal(signal.SIGALRM, timeout)
signal.alarm(40)
with stack:
    viewer_checks()
    writable_picker()
    public_socket = os.path.join(os.environ["XDG_RUNTIME_DIR"], "n2t.sock")
    host = start("./host", public_socket, stdout=sp.PIPE)
    assert host.stdout.readline() == b"ready\n"
    rooms = Peer(connect(public_socket), 8)
    monitor = Peer(connect("list"), 4096)
    rooms.send(0x101, pack("<I", 0) + blob(b"counter"))
    sid, = unpack("<I", rooms.expect(0x101)[:4])
    start("n2t-counter", "--session", str(sid), label)
    start("n2t-demo")
    until(lambda: "Gogh" in sessions() and sessions()["counter"][1] == 2)
    alt = viewer("counter", "wait-text " + label)
    first = frame(alt, label)
    assert first["text"][:2] == [label, "0"]
    print("PASS c  counter and demo", sessions(), first["text"][:2])

    Path("cli.lua").write_text('return {mappings={["desktop.overview"]="z"}}')
    start("n2t-commands", "--app", "counter", "--config", "cli.lua")
    until(lambda: "n2t-commands" in sessions())
    help_view = viewer("n2t-commands", "wait-frame\nkey 44 1 2\nkey 44 0 2\nkey 56 1 1\nwait-text Show commands")
    help_text = frame(help_view, "Show commands")["text"]
    assert "Ctrl+Space then ?" in help_text and "Ctrl+Space then z" in help_text, help_text
    print("PASS d  Ctrl+Space then ? rendered effective Overview binding z")

    # Protocol 1.2 output shared by the private picker and then tabs.
    out = object.__new__(Peer)
    out.sock, out.limit = connect("output"), 16777216
    caps = 8 | 16 | 32 | 262144
    out.send(1, pack("<4sHHQB", b"N2T0", 1, 2, caps, 2) + blob(b"output"))
    assert unpack("<4sHHQBI", out.expect(2))[3] == caps
    out.send(6, pack("<QI", caps, out.limit))
    out.expect(6)
    # Match the picker so a resize cannot discard its first pending draw.
    out.send(0x701, pack("<IIf", 800, 520, 1))
    out.send(0x709, pack("<QQH", 0, 0, 0x306) + blob(b"\1"))
    out.send(3, bytes(8))
    while out.receive()[0] != 4:
        pass

    before = sessions(), snapshot()
    assert set(before[0]) == set(before[1]) == {"counter", "Gogh", "n2t-commands"}
    layout = Peer(connect("manager"), 524288)
    pv = start("n2t-alt-picker", "--socket", "ui", "--control-socket", "preview", "--preview")
    # The sole desktop source is the private picker. Place and focus its root.
    while True:
        event = Reader(layout.expect(0x707))
        _, revision, _, width, height, _ = event.fields("QQQIIf")
        focused, readonly, _, _, _, _ = event.fields("BBBIIQ")
        placements = event.bytes()
        source = Reader(event.bytes())
        if source.data:
            break
    assert focused and not readonly and not placements
    room, = source.fields("I")
    launch = source.bytes()
    surface, generation, parent = source.fields("IQI")
    source.end()
    assert not parent
    bounds = pack("<iiII", 0, 0, width, height)
    placement = (pack("<II", 1, room) + blob(launch) + pack("<IQ", surface, generation)
                 + bounds * 2 + pack("<HBBB", 1, 0, 1, 1))
    layout.send(0x702, pack("<IQBIIQ", 1, revision, 0, 1, surface, generation) + blob(placement))
    layout.expect(0x706)
    frames = desktop_frames(1)
    _, initial = next(frames)
    assert any("Need private 1.2 UI ACK" in line for line in initial), initial
    assert not any("  (raw)" in line for line in initial), initial
    scene = desktop_frame(frames, "counter  (raw)")
    desktop_key(scene, 56)
    out.send(0x709, scene + pack("<H", 0x302) + blob(blob(b"counter")))
    desktop_key(scene, 40)
    desktop_frame(frames, "Preview 800×480: " + label + " 0")
    assert before == (sessions(), snapshot())
    print("PASS e  private picker preview after forwarded ACK, unchanged public rooms and leases")

    gui = sdl()
    until(lambda: sessions()["counter"][1] == 4)
    zero = until(digit)
    send(alt, "key 44\nkey 44 0\nwait-text 1")
    updated = frame(alt, label + " 1")
    assert updated["text"][:2] == [label, "1"], updated
    one = until(lambda: (d := digit()) and d != zero and d)
    assert sum(a != b for a,b in zip(zero, one)) > 500
    scene = desktop_frame(frames, "Preview 800×480: " + label + " 1")
    print("PASS f  both viewers and live picker saw 0 -> 1")

    desktop_key(scene, 41)  # Clear search, then dismiss the picker.
    desktop_key(scene, 41)
    assert pv.wait(3) == 0
    layout.sock.close()
    # The tabs plugin now owns layout and focus.
    out.send(0x701, pack("<IIf", 800, 512, 1))
    manager, ui = connect("manager"), connect("ui")
    fds = (manager.fileno(), ui.fileno())
    tabs = start("bash", "-c", 'exec n2t-tabs 3<&"$1" 4<&"$2" 5<>checkpoint', "tabs",
                 *map(str, fds), pass_fds=fds, stdin=sp.PIPE, stdout=sp.PIPE, text=True)
    manager.close()
    ui.close()
    assert tabs.stdout.readline().strip() == "ready"
    ids = snapshot()
    frames = desktop_frames(2)
    for command, expected in [("open " + ids["counter"][0], label),
                              ("open " + ids["Gogh"][0], "Gogh   /   0"),
                              ("desktop.tab.1", label), ("desktop.tab.2", "Gogh   /   0"),
                              ("desktop.tab.1", label)]:
        send(tabs, command)
        assert tabs.stdout.readline().strip() == "ok", command
        desktop_frame(frames, expected)
    print("PASS g  n2t-tabs placed counter -> demo -> counter -> demo -> counter")
    stop(tabs)
    out.sock.close()
    stop(gui)
    until(lambda: pixels() != one)
    send(alt, "quit")
    assert alt.wait(3) == 0
    until(lambda: sessions()["counter"][1] == 2 and snapshot()["counter"][1] == 0)
    alt = viewer("counter", "wait-text " + label)
    recovered = frame(alt, label)
    assert recovered["text"][:2] == [label, "1"] and recovered["surface"] == first["surface"]
    gui = sdl()
    until(lambda: sessions()["counter"][1] == 4 and pixels() == one)
    assert gui.poll() is None
    send(alt, "key 45\nkey 45 0\nwait-text 0")
    frame(alt, label + " 0")
    until(lambda: pixels() == zero)
    print("PASS h  both viewers reconnected, same surface, value 1 and identical SDL digit, then 1 -> 0")
PY
if [[ $# != 0 ]]; then
    echo 'PASS packaged external demonstrations'
    exit 0
fi
cd "$repo"
core_sources > "$work/after"
cmp "$work/before" "$work/after"
echo 'M6.2 PASS 8/8, core sources unchanged'
