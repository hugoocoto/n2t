#!/usr/bin/env bash
# Offline Linux integration test for the self-extracting release launcher.
# N2T_TEST_VIDEO=1 N2T_TEST_SSH=1 adds a private, pipe-connected OpenSSH server.
set -euo pipefail
tmp_root=$(CDPATH= cd -P -- "${TMPDIR:-$HOME}" && pwd -P)
cd "$(dirname "$0")/.."
umask 077
root=$(mktemp -d "$tmp_root/n2t-binary.XXXXXXXX")
trap 'rm -rf -- "$root"' EXIT
trap 'echo "Failed at line $LINENO: $BASH_COMMAND" >&2' ERR
unset N2T_GHOSTTY_BUNDLE TAR_OPTIONS
assets=$root/assets
app=n2t-linux-x86_64-gnu.tar.gz
runtime=n2t-runtime-linux-x86_64-gnu.tar.gz
mkdir -p "$assets" "$root"/{bin,app,runtime/lib}

# Keep the ordinary source build usable without a Rust installation.
unset IROH
make -n programs PKG_CONFIG=false > "$root/plain"
if grep -E '^cargo |^for t in .* cargo rustc;' "$root/plain"; then exit 1; fi
make -n programs IROH=1 PKG_CONFIG=false > "$root/iroh"
grep -q '^cargo build --locked .*--package n2t-iroh' "$root/iroh"
echo 'PASS only IROH=1 adds the locked helper build to programs'

# Exercise the packager's install step with a mixed development build.
required=(sdl tui term tabs default-picker commands board image)
staged=$root/build/plugins
mkdir -p "$staged"
touch "$staged/n2t-video"
for name in "${required[@]}" nvim pdf files web unknown; do
    touch "$staged/$name.n2t.json" "$staged/n2t-$name"
done
check_bundle() {
    local system=$1 dest name
    shift
    local expected=("${required[@]}" "$@") files
    dest=$(mktemp -d "$root/bundle-$system.XXXXXXXX")
    make install-release-plugins SYSTEM="$system" BUILD_DIR="$root/build" DESTDIR="$dest"
    for name in "${expected[@]}"; do
        [[ -f $dest/$name.n2t.json && -x $dest/n2t-$name ]]
    done
    files=("$dest"/*)
    (( ${#files[@]} == 2 * ${#expected[@]} ))
}
check_bundle Linux
for name in wl x11; do
    touch "$staged/$name.n2t.json" "$staged/n2t-$name"
    check_bundle Linux "$name"
    rm "$staged/$name.n2t.json" "$staged/n2t-$name"
done
touch "$staged"/n2t-{wl,x11}
check_bundle Linux  # Optional executables without manifests stay out.
touch "$staged"/{wl,x11}.n2t.json
check_bundle Linux wl x11
check_bundle Darwin
check_bundle FreeBSD

mkdir "$root/incomplete"
for missing in n2t-term term.n2t.json n2t-wl n2t-x11; do
    mv "$staged/$missing" "$root/"
    if make install-release-plugins SYSTEM=Linux BUILD_DIR="$root/build" DESTDIR="$root/incomplete" 2>"$root/error"; then
        echo "Packaged incomplete pair without $missing" >&2
        exit 1
    fi
    grep -Fq "$missing" "$root/error"
    mv "$root/$missing" "$staged/"
done
echo 'PASS release plugin pairs and platform exclusions'

# Run the release packager with stub ELF tools and a local Lua payload.
mkdir -p "$root/tools" "$root/ghostty/lib" "$root/licenses"
touch "$root/build"/{n2t,n2t-server,n2t-term,n2t-connect,n2t-gui,n2t-picker,n2t-demo,n2t-layout,n2t_config.lua}
touch "$root/NOTICE-ghostty.txt" "$root/ghostty/lib/libghostty-vt.so.1"
for tool in strip lua; do
    ln -s /bin/true "$root/tools/$tool"
done
cat > "$root/tools/ldd" <<'EOF'
#!/bin/sh
if [ "${1##*/}" = n2t-iroh ]; then
    echo "libgcc_s.so.1 => $BUILD_DIR/libgcc_s.so.1 (0x1234)"
fi
EOF
printf '%s\n' '#!/bin/sh' 'if [ "$1" = --print-interpreter ]; then echo /lib/ld-musl-test.so.1; fi' > "$root/tools/patchelf"
printf '%s\n' '#!/bin/sh' 'echo /usr/local/bin/lua' > "$root/tools/realpath"
chmod +x "$root/tools"/{ldd,patchelf,realpath}
target=linux-$(uname -m)-musl
package_binaries() {
    PATH="$root/tools:$PATH" BUILD_DIR="$root/build" GHOSTTY="$root/ghostty" \
        N2T_VIDEO=0 N2T_LICENSE_DIR="$root/licenses" tools/package-binaries.sh "$target" "$root/release"
}
if package_binaries 2>"$root/error"; then
    echo 'Packaged a release without n2t-iroh' >&2
    exit 1
fi
grep -Fq n2t-iroh "$root/error"
cp /bin/true "$root/build/n2t-iroh"
touch "$root/build/libgcc_s.so.1"
package_binaries
tar -xzf "$root/release/n2t-$target.tar.gz" -C "$root/release" n2t-iroh
[[ -x $root/release/n2t-iroh ]]
tar -tzf "$root/release/n2t-runtime-$target.tar.gz" lib/libgcc_s.so.1
echo 'PASS release requires the Iroh helper and bundles its runtime dependencies'
tar -tzf "$root/release/n2t-$target.tar.gz" | grep '^plugins/.' | sort > "$root/archive-plugins"
for name in "${required[@]}" wl x11; do
    printf 'plugins/%s.n2t.json\nplugins/n2t-%s\n' "$name" "$name"
done | sort | diff -u - "$root/archive-plugins"
echo 'PASS release archive excludes development plugins and prebuilt video'

# No compiler, make, package manager, sudo or network access on the launcher PATH.
for tool in stat id readlink mkdir mktemp rm ln sha256sum tar gzip mv cp chmod; do
    ln -s "$(command -v "$tool")" "$root/bin/$tool"
done
cat > "$root/bin/uname" <<'EOF'
#!/bin/sh
case "$1" in -m) echo x86_64 ;; *) echo Linux ;; esac
EOF
cat > "$root/bin/getconf" <<'EOF'
#!/bin/sh
echo "glibc ${GLIBC:-2.41}"
EOF
cat > "$root/bin/curl" <<'EOF'
#!/bin/sh
set -eu
while [ "$#" -gt 0 ]; do
    case "$1" in
        -o) shift; out=$1 ;;
        https://*) url=$1 ;;
    esac
    shift
done
echo "$url" >> "$HOME/requests"
[ -z "${OFFLINE:-}" ] || exit 7
cp "$HOME/assets/${url##*/}" "$out"
EOF
cat > "$root/app/n2t" <<'EOF'
#!/bin/sh
set -eu
dir=${0%/*}
case "${1:-}" in
    viewer) exec "$dir/plugins/n2t-sdl" "${2:-}" ;;
    bridge) exec "$dir/n2t-server" "${2:-}" ;;
esac
[ -L "$dir/runtime" ] && [ -f "$dir/runtime/lib/stub" ] || exit 1
[ "$N2T_PLUGIN_PATH" = custom ] && [ -z "${LD_LIBRARY_PATH+x}" ] || exit 1
read -r version < "$dir/version"
echo "$version ${0##*/} $# $*"
EOF
chmod +x "$root"/bin/{curl,uname,getconf} "$root/app/n2t"
cp "$root/app/n2t" "$root/app/n2t-server"
cp "$root/app/n2t" "$root/app/n2t-term"
archive() {
    (cd "$root/$2" && tar --sort=name --mtime=@0 --owner=0 --group=0 -czf "$assets/$1" *)
}
touch "$root/runtime/lib/stub"
archive "$runtime" runtime
launcher=$root/pkg/n2t
host=(env -i HOME="$root" PATH="$root/bin" N2T_PLUGIN_PATH=custom)
url=https://github.com/hugoocoto/n2t/releases/download
cache=$root/.cache/n2t/bin
runtime_sha=$(sha256sum < "$assets/$runtime" | cut -d' ' -f1)
if [[ ${N2T_TEST_SSH:-} == 1 ]]; then
    N2T_TEST_VIDEO=1
    # The SSH config embeds this path in ProxyCommand and remote shell commands.
    [[ $root =~ ^/[a-zA-Z0-9_./-]+$ ]] || { echo 'Use a shell-safe absolute TMPDIR for SSH' >&2; exit 1; }
    mkdir "$root/remote"
    for key in host user; do
        ssh-keygen -q -t ed25519 -N '' -f "$root/$key"
    done
    printf 'fixture %s\n' "$(cat "$root/host.pub")" > "$root/known_hosts"
    cat > "$root/sshd.conf" <<EOF
HostKey $root/host
AuthorizedKeysFile $root/user.pub
AllowUsers $(id -un)
AuthenticationMethods publickey
UsePAM no
DisableForwarding yes
PermitTTY no
PermitUserRC no
LogLevel FATAL
EOF
    cat > "$root/ssh.conf" <<EOF
User $(id -un)
ProxyCommand $(command -v sshd || echo /usr/sbin/sshd) -i -e -f $root/sshd.conf
IdentityFile $root/user
UserKnownHostsFile $root/known_hosts
GlobalKnownHostsFile none
StrictHostKeyChecking yes
IdentityAgent none
IdentitiesOnly yes
BatchMode yes
EOF
fi
if [[ ${N2T_TEST_VIDEO:-} == 1 ]]; then
    mkdir "$root/app/plugins"
    cc -Ilibn2t -Iprotocol -Iplatform libn2t/n2t_video.c \
        platform/posix/{transport,system}.c platform/linux/{exec,child_watch}.c \
        -pthread -x c - -o "$root/app/n2t-server" <<'EOF'
#include "n2t_video.h"
#include <stdio.h>
#include <poll.h>
#include <string.h>
int main(int argc, char **argv) {
    int decode = argc > 1 && !strcmp(argv[1], "decode");
    int encode = argc > 1 && !strcmp(argv[1], "encode");
    if (!n2t_video_available()) {
        if (decode || encode) return 1;
        return puts("plain") < 0;
    }
    n2t_video *v = n2t_video_start();
    unsigned char pixels[128 * 96 * 4];
    memset(pixels, 255, sizeof pixels);
    if (!v) return 1;
    if (decode) {
        size_t n = fread(pixels, 1, sizeof pixels, stdin);
        if (!feof(stdin) || n2t_video_decode(v, 128, 96, N2T_PIXEL_FORMAT_RGBA8, pixels, n)) return 1;
    } else if (n2t_video_encode(v, 128, 96, N2T_PIXEL_FORMAT_RGBA8, pixels, sizeof pixels)) return 1;
    struct pollfd fd = {n2t_video_fd(v), POLLIN, 0};
    const void *packet;
    size_t bytes;
    int rc;
    while (!(rc = n2t_video_finish(v, &packet, &bytes)))
        if (poll(&fd, 1, 50) < 0) return 1;
    if (rc < 0 || !bytes) return 1;
    if (encode && fwrite(packet, 1, bytes, stdout) != bytes) return 1;
    if (decode && (bytes != sizeof pixels || *(const unsigned char *)packet < 240)) return 1;
    n2t_video_stop(v);
    if (encode) return 0;
    puts("video");
}
EOF
    cp "$root/app/n2t-server" "$root/app/plugins/n2t-sdl"
fi
remote() {
    ssh -n -F "$root/ssh.conf" fixture \
        "cd '$root/remote' && exec env -i HOME='$root/remote' PATH='$root/bin:/usr/bin:/bin' '$launcher' $*"
}
check_ssh_video() {
    local home helper=$root/remote/.cache/n2t/video-v1/n2t-video
    if [[ $version == v2 ]]; then
        [[ $(remote bridge) == plain ]]
        remote install video
        cp "$helper" "$root/remote-video"
    fi
    remote bridge encode | "${client[@]}" "$launcher" viewer decode > "$root/decoded"
    grep -qx video "$root/decoded"
    cmp "$helper" "$root/remote-video"
    cmp "$base/video-v1/n2t-video" "$root/good-video"
    for home in viewer remote; do
        [[ $(cat "$root/$home/.cache/n2t/bin/$app_sha-$runtime_sha/version") == "$version" ]]
    done
    echo "PASS SSH server encode and local viewer decode ($version)"
}
header=$'ID\tSTATUS\tPATH\tINSTALL/REINSTALL/UPDATE\tAUTO-UPDATE ON UPGRADE'
check_catalog() {
    local row="$header"$'\nvideo\t'"$1"$'\t'"$base/video-v1/n2t-video"$'\tn2t install video\tno'
    [[ $("${client[@]}" "$launcher" plugins --installable) == "$row" ]]
    [[ $1 == installed ]] || row=$header
    [[ $("${client[@]}" "$launcher" plugins --installed) == "$row" ]]
}
: > "$root/expected"
for tag in "" v2 v3; do
    version=${tag:-nightly}
    echo "$version" > "$root/app/version"
    archive "$app" app
    N2T_BINARY_DIR="$assets" N2T_BINARY_TAG="$tag" tools/dist.sh package "$root/pkg"
    app_sha=$(sha256sum < "$assets/$app" | cut -d' ' -f1)
    if [[ $version == nightly ]]; then
        for file in LICENSE LICENSE.LGPL LICENSING.md site/assets/favicon.svg site/assets/app-icon.svg \
            contrib/n2t-iroh.service iroh/{Cargo.lock,Cargo.toml,transport.rs} \
            iroh/{android,daemon}/Cargo.toml iroh/{android,daemon}/src/*.rs; do
            unzip -p "$root/pkg/n2t-source.zip" "n2t-source/$file" | cmp - "$file"
        done
        if unzip -Z1 "$root/pkg/n2t-source.zip" 'n2t-source/iroh/target/*' 2>/dev/null; then exit 1; fi
        echo 'PASS source package Iroh workspace, license texts, favicon and desktop icon'
        # A partial next upload must leave the published launcher usable on a cold cache.
        cp "$assets/$app" "$assets/${app%.tar.gz}-$app_sha.tar.gz"
        cp "$assets/$runtime" "$assets/${runtime%.tar.gz}-$runtime_sha.tar.gz"
        echo next > "$assets/$app"
        echo "$url/nightly/${runtime%.tar.gz}-$runtime_sha.tar.gz" >> "$root/expected"
        echo "$url/nightly/${app%.tar.gz}-$app_sha.tar.gz" >> "$root/expected"
    else
        echo "$url/$version/$app" >> "$root/expected"
    fi
    [[ $("${host[@]}" "$launcher" "two words") == "$version n2t 1 two words" ]]
    [[ $("${host[@]}" "$launcher" install desktop) == "$version n2t 2 _install_desktop $launcher" ]]
    [[ "$cache/$app_sha-$runtime_sha/runtime" -ef "$cache/$runtime_sha" ]]
    [[ $("${host[@]}" OFFLINE=1 "$launcher" --headless --connect demo) == "$version n2t 3 --connect demo term" ]]
    [[ $("${host[@]}" "$launcher" --headless --connect=ssh://dev --session phone) == "$version n2t 5 --connect ssh://dev term --session phone" ]]
    [[ $("${host[@]}" OFFLINE=1 "$launcher" --connect me@dev term --session phone) == "$version n2t 5 --connect me@dev term --session phone" ]]
    [[ $("${host[@]}" "$launcher" --connect dev wl -- app) == "$version n2t 5 --connect dev wl -- app" ]]
    if "${host[@]}" "$launcher" --headless --connect dev wl -- app 2>/dev/null; then exit 1; fi
    [[ $("${host[@]}" N2T_HEADLESS=1 "$launcher") == "$version n2t 1 --help" ]]
    client=("${host[@]}")
    base=$root/.cache/n2t
    check_catalog 'not installed'
    [[ ! -e $base/video-v1 ]]
    [[ $("${host[@]}" TERMUX_VERSION=1 "$launcher" plugins --installable) == "$header" ]]
    [[ $("${host[@]}" "$launcher" --headless plugins --installable) == $("${host[@]}" N2T_HEADLESS=1 "$launcher" plugins --installable) ]]
    for args in 'plugins' 'plugins --viewers' 'list' '-- install video'; do
        read -ra argv <<< "$args"
        [[ $("${host[@]}" "$launcher" "${argv[@]}") == "$version n2t ${#argv[@]} $args" ]]
    done
    for flag in -h --help; do
        [[ $("${host[@]}" "$launcher" install "$flag") == 'usage: n2t install NAME'* ]]
    done
    for args in '' '../video' 'other' 'video extra'; do
        read -ra argv <<< "$args"
        if "${host[@]}" "$launcher" install "${argv[@]}" 2>"$root/error"; then exit 1; else [[ $? == 2 ]]; fi
        grep -q 'plugins --installable' "$root/error"
    done
    diff -u <(sort "$root/expected") <(sort "$root/requests")
    if [[ ${N2T_TEST_VIDEO:-} == 1 && $version != nightly ]]; then
        for role in viewer bridge; do
            client=(env -i HOME="$root/$role" PATH="$root/bin" N2T_PLUGIN_PATH=custom)
            cp "$assets/$app" "$assets/$runtime" "$root/pkg/"
            base=$root/$role/.cache/n2t
            if [[ $version == v2 ]]; then
                check_catalog 'not installed'
                if "${client[@]}" PATH="$PATH" PKG_CONFIG=false "$launcher" install video; then exit 1; fi
                check_catalog 'not installed'
                [[ $("${client[@]}" "$launcher" "$role") == plain ]]
                (cd "$root" && "${client[@]}" PATH="$PATH" "$launcher" --headless install video)
                check_catalog installed
                cp "$base/video-v1/n2t-video" "$root/good-video"
                if "${client[@]}" PATH="$PATH" CC=false "$launcher" install video; then exit 1; fi
            fi
            check_catalog installed
            cmp "$root/good-video" "$base/video-v1/n2t-video"
            [[ $("${client[@]}" "$launcher" "$role") == video ]]
            if [[ ${N2T_TEST_SSH:-} == 1 && $role == viewer ]]; then
                check_ssh_video
            fi
            if [[ $version == v3 ]]; then
                tree=$base/bin/$app_sha-$runtime_sha
                [[ $role == bridge ]] || tree=$tree/plugins
                source=$base/.source.test/hash/build
                mkdir -p "$source"
                cp "$root/app/n2t-server" "$source/"
                [[ $("$source/n2t-server") == video ]]
                mv "$base/video-v1" "$base/real"
                ln -s real "$base/video-v1"
                check_catalog 'not installed'
                [[ $("${client[@]}" "$launcher" "$role") == plain ]]
                if "${client[@]}" "$launcher" install video 2>"$root/error"; then exit 1; fi
                grep -q 'linked cache directory' "$root/error"
                unlink "$base/video-v1"
                mv "$base/real" "$base/video-v1"
                chmod 777 "$base/video-v1"
                [[ $("${client[@]}" "$launcher" "$role") == plain ]]
                chmod 700 "$base/video-v1"
                cp /bin/false "$tree/n2t-video"
                cp /bin/false "$base/video-v1/n2t-video"
                "${client[@]}" PATH="$PATH" N2T_HEADLESS=1 "$launcher" install video
                check_catalog installed
                if cmp -s /bin/false "$base/video-v1/n2t-video"; then exit 1; fi
                if "${client[@]}" "$launcher" "$role"; then exit 1; fi
                cmp /bin/false "$tree/n2t-video"
                rm "$tree/n2t-video" "$base/video-v1/n2t-video"
                [[ $("${client[@]}" "$launcher" "$role") == plain ]]
                [[ $("$source/n2t-server") == plain ]]
            fi
        done
        rm "$root/pkg/$app" "$root/pkg/$runtime"
        echo "PASS local video discovery in viewer and server layouts ($version)"
    fi
done
echo 'PASS binary updates, shared runtime, warm cache and headless dispatch'

: > "$root/requests"
fallback() {
    if "${host[@]}" PKG_CONFIG=false "$@" "$launcher" 2>"$root/error"; then exit 1; fi
    grep -q '^n2t: missing required tools: .*make .*cc' "$root/error"
    grep -q '^n2t: missing required packages: .*sdl3' "$root/error"
}
[[ $("${host[@]}" GLIBC=2.39 "$launcher" --help) == "v3 n2t 1 --help" ]]
fallback GLIBC=2.38
fallback N2T_FROM_SOURCE=1
fallback GHOSTTY="$root/custom"
[[ ! -s $root/requests ]]
fallback XDG_CACHE_HOME="$root/offline" OFFLINE=1
[[ -s $root/requests ]]
echo 'PASS source fallback on incompatible ABI, overrides and unavailable downloads'

for file in "$app" "$runtime"; do
    cp "$assets/$file" "$root/good"
    echo corrupt >> "$assets/$file"
    bad=$root/bad-$file
    if "${host[@]}" XDG_CACHE_HOME="$bad" "$launcher" 2>"$root/error"; then exit 1; fi
    grep -Fq "SHA-256 mismatch for $file. Refresh the launcher and any adjacent archives from the same release." "$root/error"
    if grep -q 'missing required tools' "$root/error"; then exit 1; fi
    [[ ! -e "$bad/n2t/bin/$app_sha-$runtime_sha" ]]
    mv "$root/good" "$assets/$file"
done
echo 'PASS corrupt app and runtime fail closed'

: > "$root/requests"
cp "$assets"/*.tar.gz "$root/pkg/"
pids=()
for i in 1 2 3; do
    "${host[@]}" XDG_CACHE_HOME="$root/cold" "$launcher" --help > "$root/out$i" &
    pids+=("$!")
done
for pid in "${pids[@]}"; do wait "$pid"; done
for i in 1 2 3; do grep -qx 'v3 n2t 1 --help' "$root/out$i"; done
[[ ! -s $root/requests ]]
echo 'PASS concurrent cold launches with adjacent archives'

mkdir -m 1777 "$root/shared"
shared=$root/shared/private
[[ $("${host[@]}" XDG_CACHE_HOME="$shared" "$launcher" --help 2>"$root/error") == "v3 n2t 1 --help" ]]
grep -Fq "bundled plugins reject writable ancestor $root/shared. Set XDG_CACHE_HOME" "$root/error"
chmod -t "$root/shared"
for source in 0 1; do
    if "${host[@]}" XDG_CACHE_HOME="$shared" N2T_FROM_SOURCE="$source" "$launcher" --help 2>"$root/error"; then exit 1; fi
    grep -Fq "writable cache directory: $root/shared" "$root/error"
done
echo 'PASS sticky cache warning and unsafe cache rejection'

mkdir "$root/private"
chmod g+s "$root/private"
[[ $("${host[@]}" XDG_CACHE_HOME="$root/private" "$launcher" --help) == "v3 n2t 1 --help" ]]
echo 'PASS install under a private setgid cache directory'

ln -s "$(command -v unzip)" "$root/bin/unzip"
for timestamp in 200101010000 202001010000; do
    touch -t "$timestamp" "$assets/$app" "$assets/$runtime"
    before=$(stat -c %y "$assets/$app" "$assets/$runtime")
    N2T_EMBED_BINARIES=1 N2T_BINARY_DIR="$assets" tools/dist.sh package "$root/$timestamp"
    [[ $(stat -c %y "$assets/$app" "$assets/$runtime") == "$before" ]]
done
(cd "$root/202001010000" && sha256sum -c ../200101010000/{n2t,n2t-source.zip}.sha256)
for file in game-scene.h game-source.h remote-game.py test-production.py video-pairs.py debian-video.sh calibrate-video.py; do
    unzip -p "$root/202001010000/n2t-source.zip" "n2t-source/tools/bench/$file" | cmp - "tools/bench/$file"
done
echo 'PASS reproducible embedded package and unchanged archive timestamps'
: > "$root/requests"
[[ $("${host[@]}" XDG_CACHE_HOME="$root/embedded" OFFLINE=1 "$root/202001010000/n2t" --help) == "v3 n2t 1 --help" ]]
[[ ! -s $root/requests ]]
echo 'PASS embedded app and runtime on a cold offline cache'

# Plain GNU packages also inherit newer requirements from bundled libraries.
for floor in 2.35 2.43; do
    echo "$floor" > "$root/app/min-glibc"
    cp "$root/app/min-glibc" "$root/runtime/"
    archive "$app" app
    archive "$runtime" runtime
    N2T_EMBED_BINARIES=1 N2T_BINARY_DIR="$assets" tools/dist.sh package "$root/$floor"
    launcher=$root/$floor/n2t
    if [[ $floor == 2.35 ]]; then
        fallback GLIBC=2.38
        floor=2.39
    else
        fallback GLIBC=2.42
    fi
    [[ $("${host[@]}" GLIBC="$floor" "$launcher" --help) == "v3 n2t 1 --help" ]]
done
echo 'PASS plain glibc selection and target baseline'

# A private video build can require newer glibc even on the same target.
reject_video() {
    archive "$app" app
    archive "$runtime" runtime
    if N2T_BINARY_DIR="$assets" tools/dist.sh package "$root/crossed" 2>"$root/error"; then exit 1; fi
    grep -q "$1" "$root/error"
}
mkdir -p "$root/app/plugins" "$root/runtime/video"
for lib in libavcodec libavutil libswscale; do
    echo stub > "$root/runtime/video/$lib.so.1"
done
reject_video 'Incomplete video helpers'
cp "$root/app/n2t" "$root/app/plugins/n2t-video"
reject_video 'Incomplete video helpers'
mv "$root/app/plugins/n2t-video" "$root/app/n2t-video"
reject_video 'Incomplete video helpers'
ln -s ../n2t-video "$root/app/plugins/n2t-video"
reject_video 'Invalid video helper'
unlink "$root/app/plugins/n2t-video"
cp "$root/app/n2t" "$root/app/plugins/n2t-video"
chmod -x "$root/app/n2t-video"
reject_video 'Invalid video helper'
chmod +x "$root/app/n2t-video"
mv "$root/runtime/video" "$root/libs"
reject_video 'Missing video library'
mkdir "$root/runtime/video"
reject_video 'Missing video library'
for lib in libavcodec libavutil libswscale; do
    reject_video "Missing video library $lib"
    mv "$root/libs/$lib.so.1" "$root/runtime/video/"
done
echo 2.44 > "$root/app/min-glibc"
cp "$root/app/min-glibc" "$root/runtime/"
archive "$app" app
archive "$runtime" runtime
N2T_BINARY_TAG=v4 N2T_BINARY_DIR="$assets" tools/dist.sh package "$root/video"
launcher=$root/video/n2t
fallback GLIBC=2.39
fallback GLIBC=2.43
[[ ! -s $root/requests ]]
[[ $("${host[@]}" GLIBC=2.44 "$launcher" --help) == "v3 n2t 1 --help" ]]
echo 2.39 > "$root/runtime/min-glibc"
archive "$runtime" runtime
if N2T_BINARY_DIR="$assets" tools/dist.sh package "$root/mixed" 2>"$root/error"; then exit 1; fi
grep -q 'Invalid glibc ABI metadata' "$root/error"
echo 'PASS video ABI selection and mismatched archive rejection'
