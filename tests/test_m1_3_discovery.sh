#!/usr/bin/env bash
# Run from a checkout with build/ghostty-vt, Python 3 and OpenSSH installed.
set -euo pipefail
cd "$(dirname "$0")/.."
work=$(mktemp -d /tmp/n2t-m13-test.XXXXXXXX)
build=${BUILD_DIR:-$work/build}
export XDG_STATE_HOME=$work/state
trusted=
cleanup() {
    if [[ -n $trusted ]]; then
        for runtime in server client duplicate desktop; do
            if [[ -d $work/$runtime ]]; then
                HOME=$trusted/server XDG_RUNTIME_DIR=$work/$runtime "$build/n2t" shutdown >/dev/null || true
            fi
        done
        rm -r "$trusted"
    fi
    rm -r "$work"
}
trap cleanup EXIT
trap 'echo "Failed at line $LINENO: $BASH_COMMAND" >&2' ERR
make -s -j6 BUILD_DIR="$build" TEST_DIR="${TEST_DIR:-$work/tests}" GHOSTTY="$PWD/build/ghostty-vt" \
    programs
build=$(cd "$build" && pwd)

# Discovery checks every ancestor. /tmp is world-writable even with its sticky bit.
trusted=$(mktemp -d "$HOME/.n2t-m13.XXXXXX")
server=$trusted/server
client=$trusted/client
plugins=$server/.local/share/n2t/plugins
mkdir "$server" "$client" "$work"/{server,client,duplicate}
mkdir "$trusted/plugins"
cp -RP "$build/plugins/." "$trusted/plugins/"
rm -f -- "$trusted/plugins/n2t-alt-viewer" "$trusted/plugins/n2t-sdl"
install -Dm755 examples/external-app/n2t-counter "$plugins/n2t-counter"
export PATH="$build:/usr/bin:/bin" N2T_PLUGIN_PATH=$trusted/plugins
export HOME=$server XDG_RUNTIME_DIR=$work/server
unset XDG_CONFIG_HOME XDG_DATA_HOME N2T_TAB_SOCKET N2T_TAB_FD N2T_TABS N2T_PICKER_PREFIX

reject() {
    local reason=$1 output
    shift
    if output=$("$@" 2>&1); then
        echo "Unexpected success: $*" >&2
        exit 1
    fi
    echo "$output"
    grep -Fq -- "$reason" <<<"$output"
}

live() {
    n2t list | awk -v id="$1" -v app="$2" '$1==id && $3==app && $4=="persistent" {print; found=1} END {exit !found}'
}

cat >"$trusted/plugins/n2t-alt-viewer" <<EOF
#!/bin/sh
exec "$PWD/examples/external-viewer/n2t-alt-viewer" "\$@" --script "$work/actions" --dump-frames "$work/frames"
EOF
chmod +x "$trusted/plugins/n2t-alt-viewer"

increment() {
    local id=$1 label=$2 value=$3
    printf 'wait-text %s\nkey 44\nwait-text %d\n' "$label" "$((value+1))" >"$work/actions"
    timeout 8 n2t attach "$id" --viewer alt-viewer
    python3 - "$work/frames" "$label" "$value" <<'PY'
import json, sys
_, path, label, value = sys.argv
with open(path) as log:
    frames = [json.loads(line)["text"] for line in log]
assert frames[0][:2] == [label, value], frames
assert frames[-1][:2] == [label, str(int(value)+1)], frames
print(label, value, "->", frames[-1][1])
PY
}

# Capture the real picker snapshot on the GUI socket without opening a display.
cat >"$trusted/plugins/n2t-sdl" <<'PY'
#!/usr/bin/env python3
import os, socket, struct
channel = socket.socket(fileno=int(os.environ["N2T_TAB_FD"]))
assert channel.type == socket.SOCK_STREAM
reader = channel.makefile("rb")
def frame():
    size, = struct.unpack("<I", reader.read(4))
    assert 0 < size <= 4096
    packet = reader.read(size)
    assert len(packet) == size
    return packet

data = bytearray()
while (packet := frame()).startswith(b"\0"):
    data.extend(packet[1:])
action = b"resume\t1"
request = struct.pack("<I", len(action)) + action
channel.sendall(request[:2])
channel.sendall(request[2:] + request)
assert frame() == frame() == b"gone"
if os.environ["N2T_HOST"]:
    channel.sendall(struct.pack("<I", 16385))
else:
    channel.sendall(struct.pack("<I", len(action) + 1) + action)
    channel.shutdown(socket.SHUT_WR)
assert reader.read(1) == b""
fields = data.decode().split("\0")[:-1]
assert len(fields) % 7 == 0
for i in range(0, len(fields), 7):
    if fields[i+3] == "Applications":
        print(fields[i], fields[i+1], repr(fields[i+5]))
PY
chmod +x "$trusted/plugins/n2t-sdl"
picker() {
    N2T_DESKTOP=0 timeout 25 n2t "$@" picker --viewer sdl >"$work/rows"
    grep -q '^app:board ' "$work/rows"
}

n2t plugins | grep -E '^local[[:space:]]+counter[[:space:]]+app.*user.*probe.*selected$'
help=$(n2t counter --help)
grep -F 'counter LABEL [--start START]' <<<"$help"
for cmd in counter gui picker attach; do
    [[ $(n2t "$cmd" --help) == *'[--viewer ID]'* ]]
done
for cmd in plugins list config server shutdown pin unpin toggle stop; do
    usage=$(n2t --prefix C-b "$cmd" --help)
    [[ $usage != *'--prefix'* ]]
done
grep -F 'Count up or down' <<<"$help"
echo 'PASS (a) discovery and descriptor help'

session=$(n2t counter --detach --persistent "Local Café" --start 5)
local_id=${session%% *}
live "$local_id" counter
increment "$local_id" "Local Café" 5
echo 'PASS (b) local session'

picker
grep -E '^app:counter Counter .*Label.*start' "$work/rows"
echo 'PASS (c) picker form'

before=$(n2t list)
reject 'missing required label' n2t counter
[[ $(n2t list) == "$before" ]]
echo 'PASS (d) required argument'

# Two standard roots can claim the same basename. Use a separate manager.
install -Dm755 "$plugins/n2t-counter" "$trusted/second/n2t-counter"
(
    export N2T_PLUGIN_PATH=$plugins:$trusted/second XDG_RUNTIME_DIR=$work/duplicate HOME=$client
    rows=$(n2t plugins)
    for root in "$plugins" "$trusted/second"; do
        grep -F "$root/n2t-counter" <<<"$rows" | grep 'conflict$'
    done
    reject conflict n2t counter --detach ambiguous
    n2t shutdown
)
rm "$trusted/second/n2t-counter"
echo 'PASS (e) both claims rejected'

# A local Wayland stand-in records the private argv without running the desktop command.
(
    export HOME=$trusted/desktop XDG_RUNTIME_DIR=$work/desktop N2T_PLUGIN_PATH=$trusted/second
    mkdir -p "$XDG_RUNTIME_DIR" "$HOME/.config/n2t" "$HOME/.local/share/applications"
    echo 'return {discover_desktop_apps=true}' >"$HOME/.config/n2t/cli.lua"
    cp plugins/wl/wl.n2t.json "$N2T_PLUGIN_PATH/"
    cat >"$N2T_PLUGIN_PATH/n2t-wl" <<'EOF'
#!/bin/sh
url=$2 id=$4
shift 4
printf '%s\n' "$@" >"$HOME/received"
exec "$HOME/../plugins/n2t-board" --connect "$url" --session "$id"
EOF
    chmod +x "$N2T_PLUGIN_PATH/n2t-wl"
    entries=$HOME/.local/share/applications
    for app in plain expanded; do
        command='/private/fixture "private argument"'
        if [[ $app == expanded ]]; then command+=' %k'; fi
        printf '[Desktop Entry]\nType=Application\nName=Fixture\nExec=%s\n' "$command" >"$entries/fixture-$app.desktop"
    done
    help=$(n2t --help)
    for app in plain expanded; do
        grep -Fq "Wayland: fixture-$app" <<<"$help"
    done
    [[ $help != *'/private/fixture'* && $help != *'private argument'* ]]
    n2t fixture-expanded --detach >/dev/null
    [[ $(cat "$HOME/received") == $'--\n/private/fixture\nprivate argument\n'"$entries/fixture-expanded.desktop" ]]
    n2t shutdown
)
echo 'PASS desktop previews use IDs and private launch arguments stay intact'

printf '#!/bin/sh\nexit 1\n' >"$plugins/n2t-broken"
chmod +x "$plugins/n2t-broken"
rows=$(n2t plugins)
grep -E 'n2t-broken.*describe failed' <<<"$rows"
for app in counter board; do
    grep -E "n2t-$app[[:space:]].*selected$" <<<"$rows"
    args=()
    if [[ $app == counter ]]; then args=(neighbor); fi
    session=$(n2t "$app" --detach "${args[@]}")
    live "${session%% *}" "$app"
    n2t stop "${session%% *}"
done
rm "$plugins/n2t-broken"
echo 'PASS (f) broken neighbor isolated'

# Use the pipe-connected OpenSSH fixture pattern from tests/native/ssh_cli.cpp.
for key in host user; do
    ssh-keygen -q -t ed25519 -N '' -f "$work/$key"
done
printf 'fixture %s\n' "$(cat "$work/host.pub")" >"$work/known_hosts"
cat >"$work/remote" <<EOF
#!/bin/sh
cd "$server" || exit 1
case "\$SSH_ORIGINAL_COMMAND" in
    'n2t _rpc') set -- n2t _rpc ;;
    'n2t bridge') set -- n2t bridge ;;
    *) exit 2 ;;
esac
exec env -i HOME="$server" XDG_RUNTIME_DIR="$work/server" PATH="$PATH" N2T_PLUGIN_PATH="$N2T_PLUGIN_PATH" "\$@"
EOF
cat >"$work/sshd.conf" <<EOF
HostKey $work/host
AuthorizedKeysFile $work/user.pub
AllowUsers $(id -un)
AuthenticationMethods publickey
UsePAM no
StrictModes no
DisableForwarding yes
PermitTTY no
PermitUserRC no
ForceCommand $work/remote
LogLevel FATAL
EOF
cat >"$work/ssh.conf" <<EOF
User $(id -un)
ProxyCommand $(command -v sshd || echo /usr/sbin/sshd) -i -e -f $work/sshd.conf
IdentityFile $work/user
UserKnownHostsFile $work/known_hosts
GlobalKnownHostsFile none
StrictHostKeyChecking yes
IdentityAgent none
IdentitiesOnly yes
BatchMode yes
EOF
printf '#!/bin/sh\nexec /usr/bin/ssh -F %s/ssh.conf "$@"\n' "$work" >"$client/ssh"
chmod +x "$client/ssh" "$work/remote"

remote() {
    HOME=$client XDG_RUNTIME_DIR=$work/client PATH=$client:$PATH timeout 25 n2t --host fixture "$@"
}
client_rows=$(HOME=$client XDG_RUNTIME_DIR=$work/client n2t plugins)
[[ $client_rows != *counter* ]]
remote plugins | grep -E '^fixture[[:space:]]+counter[[:space:]]+app.*user.*selected$'
HOME=$client XDG_RUNTIME_DIR=$work/client PATH=$client:$PATH picker --host fixture
grep -E '^app:counter Counter .*Label.*start' "$work/rows"
remote_help=$(remote counter --help)
[[ $remote_help == "$help" ]]
session=$(remote counter --detach "Remote Café" --start 7)
remote_id=${session%% *}
remote list | grep -E "^$remote_id[[:space:]].*counter.*persistent"
increment "$remote_id" "Remote Café" 7
echo 'PASS (g) server-only discovery, help and launch over SSH'

rm "$plugins/n2t-counter"
rows=$(n2t plugins)
remote_rows=$(remote plugins)
[[ $rows != *counter* && $remote_rows != *counter* ]]
picker
if grep -q '^app:counter ' "$work/rows"; then exit 1; fi
HOME=$client XDG_RUNTIME_DIR=$work/client PATH=$client:$PATH picker --host fixture
if grep -q '^app:counter ' "$work/rows"; then exit 1; fi
reject 'unavailable plugin counter' n2t counter --detach removed
reject 'unavailable plugin counter' remote counter --detach removed
live "$local_id" counter
live "$remote_id" counter
increment "$local_id" "Local Café" 6
increment "$remote_id" "Remote Café" 8
echo 'PASS (h) new choices gone, both sessions still interactive'
