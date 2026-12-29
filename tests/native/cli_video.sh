#!/usr/bin/env bash
set -euo pipefail
umask 077
root=$(mktemp -d "$HOME/.n2t-video-XXXXXXXX")
trap 'rm -rf -- "$root"' EXIT
trap 'echo "Failed at line $LINENO: $BASH_COMMAND" >&2' ERR
export HOME=$root XDG_CACHE_HOME=$root/cache XDG_DATA_HOME=$root/data
unset N2T_BINARY_DIR N2T_EMBED_BINARIES N2T_GHOSTTY_BUNDLE
unset N2T_VIDEO_DECODER N2T_NVENC_RGB
cache=$XDG_CACHE_HOME/n2t
user=$cache/video-v1/n2t-video
release=$cache/bin/release
export N2T_PLUGIN_PATH=$release/plugins
bash tools/dist.sh package "$root/pkg"
launcher=$root/pkg/n2t
mkdir -p "$release/plugins"
cp "$1" "$release/n2t-server"
cp "$1" "$release/plugins/n2t-sdl"
helper=$(realpath "$2")
cd "$root"

# Discovery starts at /proc/self/exe, independently of the app catalog.
probe() {
    local output
    output=$("$release/n2t-server" --check-video) || return
    [[ $output == "$1" ]] || return
    output=$("$release/plugins/n2t-sdl" --check-video) || return
    [[ $output == "$1" ]] || return
    local expected=false
    if [[ $1 == working ]]; then expected=true; fi
    "$release/n2t-server" capabilities --json | jq -e --argjson ok "$expected" \
        '.runtime | .h264_encode == $ok and .h264_decode == $ok' >/dev/null
}
uninstalled() {
    [[ ! -e $user ]]
    "$launcher" plugins --installable | grep -F $'video\tnot installed\t'"$user"$'\t'
}
probe missing
uninstalled
if PKG_CONFIG=false "$launcher" install video 2>error; then exit 1; fi
grep -F 'install pkg-config' error || { cat error >&2; exit 1; }
uninstalled
probe missing

for dir in "$release" "$release/plugins"; do
    cp "$helper" "$dir/n2t-video"
done
probe working
uninstalled
if CC=false "$launcher" install video; then exit 1; fi
uninstalled
probe working
"$launcher" install video
"$launcher" plugins --installed | grep -F $'video\tinstalled\t'"$user"$'\t'
cp "$user" good
probe working
for dir in "$release" "$release/plugins"; do
    cmp "$helper" "$dir/n2t-video"
done

# Distinguish the two real helpers by temporarily breaking each tier.
mv "$user" saved
cp /bin/false "$user"
probe working
mv saved "$user"
chmod a-x "$release"/{,plugins/}n2t-video
probe missing
rm "$release"/{,plugins/}n2t-video
probe working
if CC=false "$launcher" install video; then exit 1; fi
cmp good "$user"
"$launcher" plugins --installed | grep -F $'video\tinstalled\t'"$user"$'\t'
probe working
echo 'PASS native video discovery and installation'
