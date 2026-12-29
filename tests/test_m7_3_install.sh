#!/usr/bin/env bash
# Linux, program and M6.2 dependencies, Info-ZIP, binutils and Typst.
set -euo pipefail
cd "$(dirname "$0")/.."
umask 077
root=$(mktemp -d "$HOME/.n2t-m73-pkg.XXXXXXXX")
export XDG_STATE_HOME=$root/state
ghostty=$PWD/build/ghostty-vt
ghostty_license=$PWD/thirdparty/ghostty/LICENSE
core=$root/reloc-core
desktop=$root/reloc-desktop
cleanup() {
    if [[ -S $root/n2t-manager-$UID/control ]]; then
        timeout 10 "$cli" shutdown || true
    fi
    find "$root" -type l -name '*ghostty*' -delete
    rm -rf -- "$root"
}
trap cleanup EXIT
trap 'echo "Failed at line $LINENO: $BASH_COMMAND" >&2' ERR
export HOME=$root TMPDIR=$root XDG_RUNTIME_DIR=$root
unset XDG_DATA_HOME XDG_CONFIG_HOME XDG_CACHE_HOME LD_LIBRARY_PATH N2T_TAB_FD N2T_TAB_SOCKET N2T_TABS
unset N2T_BINARY_DIR N2T_GHOSTTY_BUNDLE GHOSTTY N2T_HEADLESS
make -s package BUILD_DIR="$root/pkg"
# Simulate a Termux host with all pkg-config dependencies but no spawn library.
if TERMUX_VERSION=test CC=false PKG_CONFIG=true GHOSTTY="$ghostty" XDG_CACHE_HOME="$root/cache" \
    "$root/pkg/n2t" --headless 2>"$root/missing-spawn"; then exit 1; fi
grep -x 'n2t: missing required packages: libandroid-spawn' "$root/missing-spawn"
grep '^pkg install .*libandroid-spawn' "$root/missing-spawn"
[[ ! -e $root/cache ]]
# Use the local Ghostty prefix for both the offline override and the bundle.
payload=$root/payload
bundle_prefix=$payload/linux-x86_64-gnu
mkdir -p "$bundle_prefix/lib" "$root/stub"
cp -R "$ghostty/include" "$bundle_prefix/"
cp -P "$ghostty"/lib/libghostty-vt.so* "$bundle_prefix/lib/"
# Exercise first-run permissions without compiling or fetching Ghostty.
(
    cat > "$root/stub/make" <<'EOF'
#!/bin/sh
set -eu
mkdir -p ../build/plugins
cp tools/cli/n2t_config.lua ../build/
printf '#!/bin/sh\numask\n' > ../build/n2t
chmod +x ../build/n2t
cp ../build/n2t ../build/n2t-term
cp ../build/n2t-term plugins/term/term.n2t.json ../build/plugins/
if [ "$2" = programs ]; then
    cp ../build/n2t ../build/n2t-gui
    cp ../build/n2t ../build/n2t-connect
    cp ../build/n2t ../build/n2t-wl
    cp ../build/n2t-wl plugins/wl/wl.n2t.json ../build/plugins/
fi
EOF
    chmod +x "$root/stub/make"
    export PATH="$root/stub:$PATH" GHOSTTY="$bundle_prefix" PKG_CONFIG=true XDG_CACHE_HOME="$root/cache"
    umask 0002
    for headless in 0 1; do
        [[ $(N2T_HEADLESS=$headless "$root/pkg/n2t") == 0002 ]]
    done
    plugins=("$root"/cache/n2t/*/build/plugins/n2t-term)
    [[ ${#plugins[@]} == 2 ]]
    [[ -z $(find "$root/cache" \( -type d -o -type f \) -perm /022 -print -quit) ]]
)
echo 'PASS launcher cache permissions and umask restoration'
unzip -q "$root/pkg/n2t-source.zip" -d "$root"
src=$root/n2t-source
for file in LICENSE LICENSE.LGPL LICENSING.md thirdparty/{README.md,fstr.LICENSE,utf8proc/LICENSE.md} \
    contrib/nvim-yank.lua tools/{build-ghostty.sh,ghostty-notices.py,package-binaries.sh} \
    docs/{expected-behavior,guide,pipelines,product,remote-game-benchmark,remote-game-streaming,research}.md \
    tools/bench/{game-codecs,game-transport}.py examples/{demo,layout}/* \
    gui/n2t_origin.h plugins/x11/README.md tools/bench/README.md tools/{bench,cli}/native/*.c \
    docs/rfc/{LICENSE,*.typ} protocol/n2t* protocol/tests/*.{c,lua,zig,sh} libn2t/*.h \
    examples/external-*/{README.md,n2t-*} plugins/{commands,tabs}/*.[ch] plugins/*/*.n2t.json gui/*.n2t.json; do
    cmp "$file" "$src/$file"
done
[[ -x $src/tools/build-ghostty.sh && -x $src/tools/package-binaries.sh ]]
if grep -nF '](../.github/' "$src/docs/guide.md"; then
    echo 'Packaged guide links to omitted .github files' >&2
    exit 1
fi
[[ ! -e $src/build && ! -e $src/.git && ! -e $src/thirdparty/ghostty && ! -e $src/ghostty && ! -e $src/tests/bin ]]
echo 'PASS source ZIP, developer materials and notices'
(
    # Simulate both architectures with the host library so the real API probe runs.
    mkdir "$payload/licenses"
    cp "$ghostty_license" "$payload/licenses/LICENSE"
    cp -a "$bundle_prefix" "$payload/linux-aarch64-musl"
    # Keep Git and Zig off PATH and ignore system-wide Ghostty installations.
    for tool in unzip mkdir cp chmod rm ln nproc as ld mktemp mv sha256sum; do
        ln -s "$(command -v "$tool")" "$root/stub/$tool"
    done
    cat > "$root/stub/uname" <<'EOF'
#!/bin/sh
case "$1" in -m) echo "$ARCH" ;; *) exec /usr/bin/uname "$@" ;; esac
EOF
    cat > "$root/stub/cc" <<'EOF'
#!/bin/sh
case $(/usr/bin/readlink "${1#-I}/ghostty/vt.h") in
    *"/ghostty/linux-"*|*"/ghostty/headers/"*) exec /usr/bin/cc "$@" ;;
    *) exit 1 ;;
esac
EOF
    printf '#!/bin/sh\n[ "$PLATFORM" != aarch64-musl ] || exit 1\necho "glibc 2.28"\n' > "$root/stub/getconf"
    printf '#!/bin/sh\necho "musl libc" >&2\nexit 1\n' > "$root/stub/ldd"
    chmod +x "$root/stub/"{uname,getconf,ldd,cc}
    launch() {
        PATH="$root/stub" CC=cc CXX=/usr/bin/c++ PKG_CONFIG="${3:-true}" \
            PLATFORM="$1" ARCH="${1%-*}" XDG_CACHE_HOME="$root/${2:-$1}" "$root/bundled/n2t" >/dev/null
    }
    package_bundle() {
        N2T_GHOSTTY_BUNDLE="$payload" make -s package BUILD_DIR="$root/bundled"
        cmp "$root"/{pkg,bundled}/n2t-source.zip
    }
    package_bundle
    unzip -p "$root/bundled/n2t" ghostty/licenses/LICENSE | cmp "$ghostty_license" -
    for platform in x86_64-gnu aarch64-musl; do
        launch "$platform"
        link=$(realpath "$root/$platform"/n2t/*/build/ghostty-vt/lib/libghostty-vt.so)
        [[ $link == */ghostty/linux-"$platform"/lib/* ]]
    done
    GHOSTTY="$bundle_prefix" launch x86_64 override
    [[ $(realpath "$root"/override/n2t/*/build/ghostty-vt/include/ghostty/vt.h) == "$bundle_prefix/include/ghostty/vt.h" ]]
    if launch aarch64-gnu fallback 2>"$root/missing-tools"; then exit 1; fi
    grep -x 'n2t: missing required tools: zig git' "$root/missing-tools"
    # Upstream installs libghostty-vt.pc with Name: ghostty-vt.
    mkdir "$root/ghostty"
    ln -s "$ghostty/lib" "$root/ghostty/lib64"
    ln -s "$ghostty/include" "$root/ghostty/headers"
    cat > "$root/stub/pkg-config" <<'EOF'
#!/bin/sh
[ "$1" = --exists ] && exit 0
exec /usr/bin/pkg-config "$@"
EOF
    chmod +x "$root/stub/pkg-config"
    for module in libghostty-vt ghostty-vt; do
        cat > "$root/$module.pc" <<EOF
prefix=$root/ghostty
libdir=\${prefix}/lib64
includedir=\${prefix}/headers
Name: ghostty-vt
Description: Ghostty VT library
Version: 1.1.1
EOF
        PKG_CONFIG_LIBDIR="$root" PKG_CONFIG_PATH= launch aarch64-gnu "$module" pkg-config
        links=("$root/$module"/n2t/*/build/ghostty-vt)
        for file in lib/libghostty-vt.so include/ghostty/vt.h; do
            [[ ${links[0]}/$file -ef $ghostty/$file ]]
        done
        rm "$root/$module.pc"
    done
    echo 'PASS installed Ghostty with pkg-config libdir and includedir'
    printf '\n' >> "$bundle_prefix/include/ghostty/vt.h"
    package_bundle
    launch x86_64-gnu
    builds=("$root"/x86_64-gnu/n2t/*/.built)
    [[ ${#builds[@]} == 2 ]]
)
echo 'PASS bundled Ghostty selection, override, cache invalidation and source fallback'
make -s docs BUILD_DIR="$root"
for pdf in n2t-paper n2t-protocol; do
    test -s "$root/docs/$pdf.pdf"
done
echo 'PASS paper and protocol PDFs'
cd "$src"
notices=(LICENSE LICENSE.LGPL LICENSING.md thirdparty/{README.md,conf.h,cum.h,flag.h,fstr.h,fstr.LICENSE,utf8proc/LICENSE.md})
install_notices() {
    mkdir "$1/notices"
    cp --parents "${notices[@]}" "$1/notices/"
    for file in "${notices[@]}"; do
        cmp "$file" "$1/notices/$file"
    done
}
cat >"$root/pkg-config" <<'EOF'
#!/usr/bin/env bash
case "${*,,}" in
    # Make probes optional desktop features even for core builds.
    "--exists wayland-server "*|"--exists x11 "*|"--atleast-version=1.22 wayland-client") exit 1 ;;
    *sdl*|*x11*|*xtst*|*wayland*|*cairo*|*poppler*|*libpng*|*fontconfig*|*ghostty*|*cef*)
        echo "$*" >>"$TMPDIR/denied"
        exit 1 ;;
esac
exec pkg-config "$@"
EOF
chmod +x "$root/pkg-config"
build=$root/build
make -sj6 core BUILD_DIR="$build" PKG_CONFIG="$root/pkg-config" CEF_LIB=/absent CEF_INCLUDE=/absent
if [[ -e $root/denied ]]; then
    cat "$root/denied" >&2
    exit 1
fi
[[ ! -e $build/plugins ]]
mkdir "$core"
install_notices "$core"
cp "$build"/{n2t,n2t-server,n2t_config.lua} "$core/"
for bin in "$core"/{n2t,n2t-server}; do
    deps=$(ldd "$bin")
    if grep -Ei 'not found|lib(SDL|X11|Xext|Xtst|xcb|wayland|ghostty|cef|cairo|poppler|png|fontconfig|EGL|GLX|GL\.)' <<<"$deps"; then
        exit 1
    fi
done
cli=$core/n2t
mkdir "$root/empty"
export N2T_PLUGIN_PATH=$root/empty
timeout 10 "$cli" server start | grep -x running
timeout 10 "$cli" server status | grep -x running
timeout 10 "$cli" server stop | grep -x stopped
echo 'PASS relocated headless core, linkage and service lifecycle'

make -sj6 programs BUILD_DIR="$build" GHOSTTY="$ghostty"
stage=$root/stage
mkdir -p "$stage/ghostty-vt/lib"
cp -a "$build"/{n2t,n2t-*,n2t_config.lua,plugins} "$stage/"
install_notices "$stage"
install -Dm644 "$ghostty_license" "$stage/notices/thirdparty/ghostty/LICENSE"
cp -a "$ghostty"/lib/libghostty-vt.so* "$stage/ghostty-vt/lib/"
mv "$stage" "$desktop"
cmp "$ghostty_license" "$desktop/notices/thirdparty/ghostty/LICENSE"
mv "$build" "$root/objects"
cd "$root"
for bin in n2t-term plugins/n2t-term; do
    readelf -d "$desktop/$bin" | grep RUNPATH | grep -F '$ORIGIN'
    deps=$(ldd "$desktop/$bin")
    ghostty_dep=$(sed -nE 's/^[[:space:]]*libghostty-vt[^[:space:]]*[[:space:]]+=>[[:space:]]+(.*) \(0x[[:xdigit:]]+\)$/\1/p' <<<"$deps")
    [[ $ghostty_dep == "$desktop/"* ]]
    [[ $(realpath -- "$ghostty_dep") == "$desktop"/ghostty-vt/lib/* ]]
done
cli=$desktop/n2t
export N2T_PLUGIN_PATH=$desktop/plugins
rows=$(timeout 15 "$cli" plugins)
for manifest in "$desktop"/plugins/*.n2t.json; do
    id=$(basename "$manifest" .n2t.json)
    grep -F "$desktop/plugins/n2t-$id"$'\t'  <<<"$rows" | grep 'selected$'
done
"$cli" shutdown
echo 'PASS relocated standard plugins and Ghostty'
for id in web pdf; do
    rm -f "$desktop/n2t-$id" "$desktop/plugins/"{n2t-$id,$id.n2t.json}
    if timeout 10 "$cli" "$id" >error 2>&1; then exit 1; else [[ $? == 1 ]]; fi
    grep -F "unavailable plugin $id" error
done
"$cli" shutdown
for bin in "$desktop"/{n2t,n2t-*,plugins/n2t-*}; do
    deps=$(ldd "$bin")
    if grep -Ei 'not found|lib(cef|poppler)' <<<"$deps"; then exit 1; fi
done
echo 'PASS optional apps omitted'
"$src/tests/test_m6_2_external.sh" "$root/objects" "$desktop"
