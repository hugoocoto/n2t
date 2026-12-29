#!/usr/bin/env bash
# Linux, core build dependencies, Python 3 and OpenSSH (including sshd).
set -euo pipefail
cd "$(dirname "$0")/.."
umask 077
D=$(mktemp -d "$HOME/.n2t-m23-test.XXXXXXXX")
export XDG_STATE_HOME=$D/state
server=$D/server
client=$D/client
cleanup() {
    local home
    for home in "$server" "$client"; do
        if [[ -S $home/n2t-manager-$UID/control ]]; then
            HOME=$home XDG_RUNTIME_DIR=$home timeout 10 "$D/core/n2t" shutdown || true
        fi
    done
    for _ in {1..30}; do
        pgrep -u "$UID" -f "$D/" >/dev/null || break
        sleep .1
    done
    rm -rf "$D"
    if pgrep -au "$UID" -f "$D/" || [[ -e $D ]]; then
        echo 'FAIL fixture cleanup' >&2
        exit 1
    fi
    echo 'PASS fixture cleanup'
}
trap cleanup EXIT
trap 'echo "Failed at line $LINENO: $BASH_COMMAND" >&2' ERR
mkdir "$server" "$client" "$D/empty"
export HOME=$client XDG_RUNTIME_DIR=$client TMPDIR=$D N2T_PLUGIN_PATH=$D/empty
unset DISPLAY WAYLAND_DISPLAY XDG_DATA_HOME XDG_CONFIG_HOME XDG_CACHE_HOME N2T_TAB_FD N2T_TAB_SOCKET N2T_TABS
cat >"$D/pkg-config" <<'EOF'
#!/bin/bash
echo "$*" >>"$TMPDIR/queries"
case "${*,,}" in
    # Make probes optional desktop features even for core builds.
    "--exists x11 "*) exit 1 ;;
    *sdl3*|*x11*|*xtst*|*cairo*|*poppler-glib*|*libpng*|*fontconfig*)
        echo "$*" >>"$TMPDIR/denied"
        exit 1 ;;
esac
exec pkg-config "$@"
EOF
chmod +x "$D/pkg-config"
build() {
    make -s -j6 "$@" BUILD_DIR="$D/core" PKG_CONFIG="$D/pkg-config" CEF_LIB=/absent CEF_INCLUDE=/absent
    [[ -s $D/queries && ! -e $D/denied ]]
}
build core
for bin in n2t n2t-server; do
    deps=$(ldd "$D/core/$bin")
    if grep -Ei 'not found|lib(SDL|X11|Xext|Xtst|xcb|wayland|ghostty|cef|cairo|poppler|png|fontconfig|EGL|GLX|GL\.)' <<<"$deps"; then
        exit 1
    fi
    echo "PASS headless linkage $bin"
done
[[ ! -e $D/core/plugins && ! -e $D/core/n2t-gui && ! -e $D/core/n2t-connect ]]
build "$D/core/n2t-demo"

export PATH=$client:$D/core:/usr/bin:/bin
viewer=$client/.local/share/n2t/plugins/n2t-alt-viewer
apps=$server/.local/share/n2t/plugins
reject() {
    local expected=$1 output
    shift
    if output=$("$@" 2>&1); then
        echo "Unexpected success: $*" >&2
        exit 1
    fi
    grep -F -- "$expected" <<<"$output"
}

reject 'No local viewer' timeout 10 n2t gui | grep -E 'Install .*gui --viewer'
install -m755 examples/external-viewer/n2t-alt-viewer "$D/n2t-alt-viewer"
mkdir -p "$(dirname "$viewer")"
cat >"$viewer" <<PY
#!/usr/bin/env python3
import os, subprocess, sys
root = "$D"
viewer = root + "/n2t-alt-viewer"
args = sys.argv[1:]
options = ["--script", root + "/actions", "--dump-frames", root + "/frames"]
if args[:1] != ["--connect"] or not args[1].startswith("ssh://fixture/"):
    os.execv(viewer, [viewer, *args, *options])

# Cross the viewer's stdio with the scoped SSH connection supplied by attach.
command = args[1].removeprefix("ssh://fixture/")
with subprocess.Popen(["ssh", "fixture", command], stdin=subprocess.PIPE, stdout=subprocess.PIPE) as ssh:
    try:
        subprocess.run([viewer, "--stdio", *args[2:], *options], stdin=ssh.stdout,
                       stdout=ssh.stdin, check=True, timeout=10)
        ssh.stdin.close()
        if ssh.wait(timeout=5):
            raise SystemExit("SSH bridge failed")
    finally:
        if ssh.poll() is None:
            ssh.kill()
PY
chmod +x "$viewer"
result=0
if ! timeout 10 n2t plugins --viewers | grep -w alt-viewer; then
    echo 'FAIL n2t plugins --viewers' >&2
    result=1
fi
n2t plugins | grep -E '^local[[:space:]]+alt-viewer[[:space:]]+viewer.*user.*selected$'
cp "$D/core/n2t-demo" examples/demo/demo.n2t.json "$(dirname "$viewer")/"
session=$(timeout 10 n2t demo --detach --persistent)
echo 'wait-text Gogh   /   0' >"$D/actions"
timeout 10 n2t attach "${session%% *}" --viewer alt-viewer
grep -F 'Gogh   /   0' "$D/frames"
n2t shutdown
echo 'PASS missing viewer guidance and local viewer launch'

# Like tests/native/ssh_cli.cpp, run a private sshd per connection, without a listener.
mkdir "$server/bin"
cp "$D/core/"{n2t,n2t_config.lua} "$server/bin/"
install -Dm755 examples/external-app/n2t-counter "$apps/n2t-counter"
cp "$D/core/n2t-demo" examples/demo/demo.n2t.json "$apps/"
for key in host user; do
    ssh-keygen -q -t ed25519 -N '' -f "$D/$key"
done
printf 'fixture %s\n' "$(cat "$D/host.pub")" >"$D/known_hosts"
cat >"$D/remote" <<EOF
#!/bin/sh
cd "$server" || exit 1
case "\$SSH_ORIGINAL_COMMAND" in
    'n2t _rpc') set -- n2t _rpc ;;
    'n2t _view '*) set -- n2t _view "\${SSH_ORIGINAL_COMMAND#n2t _view }" ;;
    'n2t bridge') set -- n2t bridge ;;
    *) exit 2 ;;
esac
exec env -i HOME="$server" XDG_RUNTIME_DIR="$server" TMPDIR="$D" PATH="$server/bin:/usr/bin:/bin" N2T_PLUGIN_PATH="$D/empty" "\$@"
EOF
cat >"$D/sshd.conf" <<EOF
HostKey $D/host
AuthorizedKeysFile $D/user.pub
AllowUsers $(id -un)
AuthenticationMethods publickey
UsePAM no
DisableForwarding yes
PermitTTY no
PermitUserRC no
ForceCommand $D/remote
LogLevel FATAL
EOF
cat >"$D/ssh.conf" <<EOF
User $(id -un)
ProxyCommand $(command -v sshd || echo /usr/sbin/sshd) -i -e -f $D/sshd.conf
IdentityFile $D/user
UserKnownHostsFile $D/known_hosts
GlobalKnownHostsFile none
StrictHostKeyChecking yes
IdentityAgent none
IdentitiesOnly yes
BatchMode yes
EOF
printf '#!/bin/sh\nexec /usr/bin/ssh -F "%s/ssh.conf" "$@"\n' "$D" >"$client/ssh"
chmod +x "$client/ssh" "$D/remote"

remote() {
    timeout 20 n2t --host fixture "$@"
}

view() {
    remote attach "$1" --viewer alt-viewer
}

increment() {
    printf 'wait-text Split Café\nkey 44\nkey 44 0\nwait-text %d\nquit\n' "$(($1+1))" >"$D/actions"
    view "$id"
    python3 - "$D/frames" "$id" "$1" <<'PY'
import json, sys
_, path, session, value = sys.argv
with open(path) as log:
    frames = [json.loads(line) for line in log]
assert all(f["session"] == int(session) for f in frames)
assert frames[0]["text"][:2] == ["Split Café", value], frames
assert frames[-1]["text"][:2] == ["Split Café", str(int(value)+1)], frames
print("PASS session", session, "Split Café", value, "->", frames[-1]["text"][1])
PY
}

remote server status | grep -x stopped
remote server start | grep -x running
session=$(remote counter --detach --persistent "Split Café" --start 10)
id=${session%% *}
before=$(remote list --json)
echo "$before"
increment 10
remote server status | grep -x running
[[ $(remote list --json) == "$before" ]]
increment 11
echo 'PASS viewer exit, service status and reconnect over SSH'

for app in web pdf; do
    reject "unavailable plugin $app" remote "$app"
done
remote server status | grep -x running
[[ $(remote list --json) == "$before" ]]
rows=$(remote plugins)
for app in counter demo; do
    grep -E "^fixture[[:space:]]+$app[[:space:]]+app.*selected$" <<<"$rows"
done
increment 12
remote counter --detach --persistent "After omissions" --start 20
session=$(remote demo --detach --persistent)
printf 'wait-text Gogh   /   0\nkey 44\nwait-text Gogh   /   1\n' >"$D/actions"
view "${session%% *}"
grep -F 'Gogh   /   1' "$D/frames"
remote server stop | grep -x stopped
echo 'PASS missing web and pdf leave server, plugins, counter and demo usable'
exit "$result"
