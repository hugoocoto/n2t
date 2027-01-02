#!/usr/bin/env bash
# Only the full snapshot includes the pinned Ghostty source.
set -euo pipefail
export LC_ALL=C
unset TAR_OPTIONS
umask 022
cd "$(dirname "$0")/.."
# Select inputs without recursing into local state.
inputs=(
    .gitignore .release-please-manifest.json LICENSE LICENSE.LGPL LICENSING.md Makefile README.md CONTRIBUTING.md docs/{expected-behavior,guide,pipelines,product,remote-game-benchmark,remote-game-streaming,research}.md
    examples/{demo,layout}/*.[ch] examples/{demo,layout}/*.n2t.json examples/demo/demo_lua.lua
    examples/external-{app,picker,viewer}/README.md
    examples/external-{app/n2t-counter,picker/n2t-alt-picker,viewer/n2t-alt-viewer}
    plugins/keymap.h plugins/picker/picker_ui.inc
    protocol/tests/*.{c,lua,zig,sh} docs/rfc/{LICENSE,*.typ}
    contrib/{foot,nvim-yank,tmux}.lua contrib/n2t-iroh.service
    iroh/{.gitignore,Cargo.toml,Cargo.lock,transport.rs}
    iroh/daemon/{Cargo.toml,src/main.rs,src/tests.rs} iroh/android/{Cargo.toml,src/lib.rs}
    site/assets/favicon.svg site/assets/app-icon.svg
    video/{main.c,README.md}
    {gui,gui/wasm,libn2t,server}/*.{c,h}
    plugins/{board,commands,files,image,imgui,nvim,pdf,picker,tabs,term,tui,web,wl}/*.[ch]
    plugins/connect/*.[ch] plugins/connect/connect.mk
    plugins/x11/*.[ch] plugins/x11/x11.mk
    plugins/*/*.n2t.json plugins/tui/plugin.json gui/*.n2t.json
    gui/wasm/{README.md,index.html} plugins/{web,x11}/README.md
    protocol/n2t.json protocol/n2t_proto.{c,h,lua,zig}
    tests/*.{c,h,lua,qml,sh} tests/native/*.{cpp,hpp,mk,sh}
    tools/{dist.sh,binary-launch.sh,check-platform-ifdefs.sh,n2t-gen,n2t_bridge.c} tools/gen/*.{in,lua}
    tools/{fetch-ghostty-zig.sh,build-ghostty.sh,ghostty-notices.py,package-binaries.sh}
    tools/cli/n2t_config.lua tools/bench/*.{c,h,lua,md,mk,patch,sh}
    tools/bench/{playback.html,endurance-monitor.py,test-endurance-monitor.py}
    tools/bench/{calibrate-video,test-calibrate-video,game-codecs,game-transport,remote-game,video-pairs,test-game-video,test-production,test-video-pairs}.py
    tools/{bench,cli}/native/*.{c,cpp,hpp,mk} tools/cli/native/*.h
    thirdparty/qrcodegen/{qrcodegen.c,qrcodegen.h,LICENSE}
    thirdparty/utf8proc/{utf8proc.c,utf8proc.h,utf8proc_data.c,LICENSE.md}
    thirdparty/{README.md,conf.h,cum.h,flag.h,fstr.h,fstr.LICENSE}
)
shopt -s nullglob
inputs+=(platform/*.[ch] platform/{posix,linux,darwin,bsd}/*.[ch])
shopt -u nullglob
ghostty=thirdparty/ghostty
if [[ ${1:-} == package && ! -e .git ]]; then
    if [[ ! -f $ghostty.revision || -L $ghostty.revision ]]; then
        echo "Missing or linked archive input: $ghostty.revision" >&2
        exit 1
    fi
    revision=$(<"$ghostty.revision")
else
    entry=$(git ls-tree HEAD -- "$ghostty")
    read -r mode type revision path <<< "$entry"
    if [[ $mode != 160000 || $type != commit || $path != "$ghostty" ]]; then
        echo "Expected a Ghostty submodule at HEAD:$ghostty" >&2
        exit 1
    fi
fi
if [[ ! $revision =~ ^[0-9a-f]{40}$ ]]; then
    echo "Invalid Ghostty commit SHA" >&2
    exit 1
fi
if [[ ${1:-} == package ]]; then
    name=n2t-source
    out=${2:?Missing build directory}
    if [[ $(realpath -ms -- "$out") != "$(realpath -m -- "$out")" ]]; then
        echo "Refusing linked package directory: $out" >&2
        exit 1
    fi
else
    name=n2t-snapshot
    out=${DIST_DIR:-build/dist}
    inputs+=(
        .gitmodules ROADMAP.md docs/rfc/n2t-protocol.pdf
        docs/{code-size,endurance,gpu-coverage,recovery-audit,recovery-review,stabilization}.md
        docs/paper/{*.typ,refs.bib,n2t-paper.pdf}
        docs/paper/bench-results/{*.json,*.typ,p7.2-benchmark.pdf,p7.2-ssh-benchmark.pdf}
    )
    if [[ ! -e "$ghostty/.git" ]] ||
        ! head=$(git -C "$ghostty" rev-parse --verify HEAD) ||
        [[ "$head" != "$revision" ]] ||
        ! changes=$(git --no-optional-locks -C "$ghostty" status --porcelain -unormal) ||
        [[ -n "$changes" ]]; then
        printf 'Packaging requires a clean Ghostty checkout at %s in %s.\n' \
            "$revision" "$ghostty" >&2
        exit 1
    fi
    for target in "$out/$name.tar.gz"{,.sha256}; do
        if [[ -e "$target" || -L "$target" ]]; then
            echo "Snapshot archive or checksum already exists. Set DIST_DIR to a fresh directory." >&2
            exit 1
        fi
    done
fi
for file in "${inputs[@]}"; do
    if [[ ! -f "$file" || "$file" == *$'\n'* || $(realpath --relative-to=. "$file") != "$file" ]]; then
        printf 'Missing or linked snapshot input: %s\n' "$file" >&2
        exit 1
    fi
done
mkdir -p -- "$out"
tmp=$(mktemp -d -- "$out/.stage.XXXXXXXX")
trap 'rm -rf -- "$tmp"' EXIT
root="$tmp/$name"
mkdir -- "$root"
tar --no-recursion --hard-dereference -cf - "${inputs[@]}" | tar -xf - -C "$root"
printf '%s\n' "$revision" > "$root/$ghostty.revision"
if [[ ${1:-} == package ]]; then
    (
        cd -- "$tmp"
        export TZ=UTC
        unset ZIP ZIPOPT
        chmod -R u=rwX,go=rX "$name"
        find "$name" -exec touch -t 198001010000 {} +
        find "$name" -print | sort | zip -qX -MM -@ "$name.zip"
        sha256sum "$name.zip" > "$name.zip.sha256"
        sha256sum -c "$name.zip.sha256"
        archive="$name.zip"
        bundle=${N2T_GHOSTTY_BUNDLE:-}
        ids=
        if [[ -n $bundle ]]; then
            [[ $bundle == /* && -d $bundle ]] || { echo "Invalid Ghostty bundle: $bundle" >&2; exit 1; }
            mkdir ghostty
            shopt -s nullglob
            for item in "$bundle"/*; do
                id=${item##*/}
                case $id in
                    licenses|*LICENSE*|*NOTICE*|*COPYING*) cp -a "$item" ghostty/; continue ;;
                esac
                [[ $id =~ ^[a-z0-9_]+(-[a-z0-9_]+)+$ && -f $item/include/ghostty/vt.h ]] ||
                    { echo "Invalid Ghostty prefix: $item" >&2; exit 1; }
                ext=so
                [[ $id != darwin-* ]] || ext=dylib
                [[ -f $item/lib/libghostty-vt.$ext ]] || { echo "Missing libghostty-vt in $item" >&2; exit 1; }
                mkdir -p "ghostty/$id/lib"
                cp -a "$item/include" "ghostty/$id/"
                cp -a "$item"/lib/libghostty-vt{.so*,*.dylib} "ghostty/$id/lib/"
                ids+=" $id"
            done
            if [[ -n $ids ]]; then
                while IFS= read -r -d '' link; do
                    if [[ $(readlink "$link") == */* || ! -f $link ]]; then
                        echo "Unsafe Ghostty link: $link" >&2
                        exit 1
                    fi
                done < <(find ghostty -type l -print0)
                chmod -R u=rwX,go=rX ghostty
                find ghostty -exec touch -h -t 198001010000 {} +
                cp "$archive" payload.zip
                archive=payload.zip
                find ghostty -print | sort | zip -qyX -MM -@ "$archive"
            fi
        fi
        hash=$(sha256sum "$archive" | cut -d' ' -f1)
        cat > n2t <<EOF
#!/bin/sh
set -eu
HASH="$hash"
BUNDLES="$ids"
GHOSTTY_REV="$revision"
EOF
        cat >> n2t <<'EOF'
GHOSTTY_URL="https://github.com/ghostty-org/ghostty.git"
CACHE_ROOT="${XDG_CACHE_HOME:-$HOME/.cache}/n2t"
CACHE="$CACHE_ROOT/$HASH"
target=programs
app=n2t
os=$(uname -s 2>/dev/null || :)
case "${PREFIX:-${prefix:-}}" in
    /data/data/com.termux/*) os=Android ;;
esac
if [ -n "${TERMUX_VERSION:-}${__ANDROID__:-}" ] || [ "$(uname -o 2>/dev/null || :)" = Android ]; then
    os=Android
fi
binary_error() {
    echo "n2t: $*" >&2
    exit 1
}

cache_metadata() {
    entry=$1
    case $os in
        Darwin|FreeBSD|OpenBSD) set -- ${2:+"$2"} -f '%u:%Lp' "$entry" ;;
        *) set -- ${2:+"$2"} -c '%u:%a' "$entry" ;;
    esac
    info=$(PATH=$PATH:/usr/bin:/bin stat "$@") || binary_error "cannot inspect $entry"
    case $info in
        "$uid":*|0:*) ;;
        *) binary_error "unsafe cache owner: $entry" ;;
    esac
    mode=${info#*:}
    case $mode in
        ''|*[!0-7]*|?????*) binary_error "invalid cache permissions: $entry" ;;
    esac
}

# Check each parent before creating anything below it, including on warm starts.
cache_directory() {
    case "$1/" in
        */../*|[!/]*) binary_error "unsafe cache path: $1" ;;
    esac
    if [ "$os" = Android ] && [ "$1" = /data/data/com.termux/files ]; then
        # Termux can traverse but cannot inspect the Android app sandbox parents.
        [ ! -L "$1" ] && [ -d "$1" ] || binary_error "unsafe Termux directory: $1"
        cache_metadata "$1"
        gid=$(id -g) || binary_error "cannot determine group"
        [ "${info%:*}" = "$uid" ] && [ "$((0$mode & 002))" = 0 ] &&
            [ "$(stat -c %g "$1")" = "$gid" ] || binary_error "unsafe Termux directory: $1"
        return
    fi
    if [ "${1%/*}" ]; then cache_directory "${1%/*}" "${2:-$1}"; fi
    [ ! -L "$1" ] || binary_error "linked cache directory: $1"
    [ -d "$1" ] || mkdir -p "$1" || binary_error "invalid cache directory: $1"
    cache_directory_mode "$1" "${2:-$1}"
}

cache_directory_mode() {
    cache_metadata "$1"
    if [ "$((0$mode & 022))" != 0 ]; then
        [ -k "$1" ] && [ "$1" != "$CACHE_ROOT" ] && [ "$1" != "${2:-$1}" ] &&
            [ "${1#"$CACHE_ROOT"/}" = "$1" ] ||
            binary_error "writable cache directory: $1"
        echo "n2t: bundled plugins reject writable ancestor $1. Set XDG_CACHE_HOME to a path where no directory is writable by group or others." >&2
    fi
}

build_video() {
    unzip -q "$0" n2t-source/.release-please-manifest.json n2t-source/video/main.c n2t-source/libn2t/n2t_video.h \
        n2t-source/libn2t/n2t_video_internal.h n2t-source/protocol/n2t_proto.h -d "$stage"
    src=$stage/n2t-source
    flags=$("${PKG_CONFIG:-pkg-config}" --cflags --libs libavcodec libavutil libswscale) ||
        binary_error "install pkg-config and libavcodec, libavutil and libswscale development files"
    release=$(awk -F'"' '$2 == "." {print $4}' "$src/.release-please-manifest.json")
    test -n "$release" || binary_error "missing video release version"
    "${CC:-cc}" -O2 -DN2T_CLI_VERSION=\""$release"\" -I"$src/libn2t" -I"$src/protocol" "$src/video/main.c" -o "$stage/output" $flags
}

optional_installed() {
    [ -f "$path" ] && [ -x "$path" ] || return 1
    for item in "$CACHE_ROOT" "$dir" "$path"; do
        [ ! -L "$item" ] || return 1
        info=$(stat -c '%u:%a' "$item") || return 1
        case ${info%:*} in "$uid"|0) ;; *) return 1 ;; esac
        [ "$((0${info#*:} & 022))" = 0 ] || return 1
    done
}

optional_entry() {
    name=$1
    dir=$CACHE_ROOT/$3
    path=$dir/$4
    if [ "$action" = install ]; then
        [ "$requested" = "$name" ] || return 0
        [ "$os" = "$2" ] || binary_error "$name requires $2"
        umask 077
        uid=$(id -u)
        cache_directory "$dir"
        stage=$(mktemp -d "$dir/.build.XXXXXXXX")
        trap 'rm -rf "$stage"' EXIT
        trap 'exit 1' HUP INT TERM
        "$5"
        [ -f "$stage/output" ] && [ -x "$stage/output" ] && [ ! -L "$stage/output" ] ||
            binary_error "invalid build output for $name"
        mv -fT "$stage/output" "$path"
        printf 'n2t: installed %s in %s\n' "$name" "$dir"
        exit 0
    fi

    [ "$os" = "$2" ] || return 0
    uid=$(id -u)
    status='not installed'
    if optional_installed; then
        status=installed
    elif [ "$action" = --installed ]; then
        return 0
    fi
    printf '%s\t%s\t%s\tn2t install %s\tno\n' "$name" "$status" "$path" "$name"
}

optional_catalog() {
    # Bump the directory version for incompatible helper protocol changes.
    optional_entry video Linux video-v1 n2t-video build_video
}

if [ "${1:-}" = --headless ]; then
    target=term
    shift
fi
if [ "${N2T_HEADLESS:-}" = 1 ] || [ "$os" = Android ]; then
    target=term
fi
case "${1:-}" in
    --connect=*) destination=${1#*=}; shift; set -- --connect "$destination" "$@" ;;
esac
if [ "${1:-}" = --connect ]; then
    if [ "${3:-}" = term ]; then
        target=term
    elif [ "$target" = term ]; then
        # Older headless launchers accepted terminal flags without the app name.
        case "${3:-}" in
            ''|-*) destination=${2:-}; shift; [ "$#" -eq 0 ] || shift
                   set -- --connect "$destination" term "$@" ;;
            *) echo 'n2t: headless --connect requires term' >&2; exit 2 ;;
        esac
    fi
fi
if [ "$target" = term ]; then
    CACHE=$CACHE-term
    [ "$#" -eq 0 ] && set -- --help
fi
install_help() {
    echo 'usage: n2t install NAME
Use n2t install desktop to add n2t to your application menu.
Install, reinstall or update a local plugin.
List available names with n2t plugins --installable.
To run an app named install, use n2t -- install [ARGS...].'
}

install_error() {
    printf 'n2t: %s\n' "$1" >&2
    install_help >&2
    exit 2
}

if [ "$#" = 2 ] && [ "$1" = install ] && [ "$2" = desktop ]; then
    # Keep the desktop entry pointing at the launcher across cache changes.
    set -- _install_desktop "$0"
elif [ "${1:-}" = install ]; then
    [ "$#" -gt 1 ] || install_error "missing install name"
    [ "$#" = 2 ] || install_error "expected exactly one install name"
    requested=$2
    case "$requested" in
        -h|--help) install_help; exit 0 ;;
        ''|[!a-z]*|*[!a-z0-9_-]*) install_error "invalid install name" ;;
    esac
    [ "${#requested}" -le 63 ] || install_error "invalid install name"
    action=install
    optional_catalog
    install_error "unknown install name: $requested"
fi
if [ "$#" = 2 ] && [ "$1" = plugins ]; then
    case "$2" in
        --installable|--installed)
            action=$2
            printf 'ID\tSTATUS\tPATH\tINSTALL/REINSTALL/UPDATE\tAUTO-UPDATE ON UPGRADE\n'
            optional_catalog
            exit 0 ;;
    esac
fi
override=${GHOSTTY:-}
detect_platform() {
    arch=$(uname -m 2>/dev/null || :)
    case "$arch" in
        amd64|x86_64) arch=x86_64 ;;
        arm64|aarch64) arch=aarch64 ;;
    esac
    id=
    case "$os" in
        Linux)
            libc=$(getconf GNU_LIBC_VERSION 2>/dev/null || ldd --version 2>&1 || :)
            case "$libc" in
                *glibc*|*GLIBC*) id=linux-$arch-gnu ;;
                *musl*) id=linux-$arch-musl ;;
            esac ;;
        Darwin) id=darwin-$arch ;;
        FreeBSD) id=freebsd-$arch ;;
        OpenBSD) id=openbsd-$arch ;;
        Android) id=android-$arch ;;
    esac
}
unset id
EOF
        binaries=${N2T_BINARY_DIR:-}
        embed=${N2T_EMBED_BINARIES:-0}
        if [[ $embed == 1 ]]; then
            : "${binaries:?N2T_EMBED_BINARIES requires N2T_BINARY_DIR}"
            if [[ $archive == "$name.zip" ]]; then
                cp "$archive" payload.zip
                archive=payload.zip
            fi
        fi
        if [[ -n $binaries ]]; then
            tag=${N2T_BINARY_TAG:-nightly}
            [[ $binaries == /* && -d $binaries && $tag =~ ^[A-Za-z0-9][A-Za-z0-9._-]*$ ]] ||
                { echo "Invalid binary directory or release tag" >&2; exit 1; }
            if [[ $embed == 1 ]]; then
                echo 'binary_url=embedded' >> n2t
            else
                echo "binary_url=https://github.com/hugoocoto/n2t/releases/download/$tag" >> n2t
            fi
            echo 'detect_platform
app_sha=
case "$id" in' >> n2t
            found=
            for id in linux-{x86_64,aarch64}-{gnu,musl}; do
                app="$binaries/n2t-$id.tar.gz"
                runtime="$binaries/n2t-runtime-$id.tar.gz"
                [[ -e $app || -e $runtime ]] || continue
                [[ -f $app && -s $app && -f $runtime && -s $runtime ]] ||
                    { echo "Incomplete binary pair for $id" >&2; exit 1; }
                if [[ $embed == 1 ]]; then
                    install -m 644 "$app" "$runtime" .
                    app=${app##*/}
                    runtime=${runtime##*/}
                    touch -t 198001010000 "$app" "$runtime"
                    zip -qX0j -MM "$archive" "$app" "$runtime"
                fi
                app_sha=$(sha256sum < "$app")
                runtime_sha=$(sha256sum < "$runtime")
                min_libc=2.41
                [[ $id != linux-x86_64-gnu ]] || min_libc=2.39
                [[ $id != *-musl ]] || min_libc=1.2.6
                app_files=$(tar -tzf "$app")
                runtime_files=$(tar -tzf "$runtime")
                video=0
                if grep -Eq '(^|/)n2t-video(/|$)' <<< "$app_files" ||
                   grep -Eq '^video(/|$)' <<< "$runtime_files"; then
                    video=1
                    helpers=$(tar --numeric-owner -tvzf "$app" | awk '
                        $6 ~ /(^|\/)n2t-video(\/|$)/ {
                            if (NF != 6 || $1 !~ /^-..x/ || !$3) exit 1
                            print $6
                        }' | sort) || { echo "Invalid video helper for $id" >&2; exit 1; }
                    [[ $helpers == $'n2t-video\nplugins/n2t-video' ]] ||
                        { echo "Incomplete video helpers for $id" >&2; exit 1; }
                    libraries=$(tar --numeric-owner -tvzf "$runtime" | awk '
                        NF == 6 && $1 ~ /^-/ && $3 > 0 {print $6}')
                    for lib in libavcodec libavutil libswscale; do
                        grep -Eq "^video/$lib[.]so[.][0-9]+([.][0-9]+)*$" <<< "$libraries" ||
                            { echo "Missing video library $lib for $id" >&2; exit 1; }
                    done
                fi
                if (( video )) || grep -qx min-glibc <<< "$app_files" || grep -qx min-glibc <<< "$runtime_files"; then
                    floor=$(tar -xOzf "$app" min-glibc)
                    [[ $id == *-gnu && $floor =~ ^2\.[1-9][0-9]{0,2}$ &&
                       $floor == "$(tar -xOzf "$runtime" min-glibc)" ]] ||
                        { echo "Invalid glibc ABI metadata for $id" >&2; exit 1; }
                    if (( ${floor#2.} > ${min_libc#2.} )); then min_libc=$floor; fi
                fi
                printf '    %s) app_sha=%s; runtime_sha=%s; min_libc=%s ;;\n' \
                    "$id" "${app_sha%% *}" "${runtime_sha%% *}" "$min_libc" >> n2t
                found=1
            done
            [[ $found ]] || { echo "Missing binary archives in $binaries" >&2; exit 1; }
            echo 'esac' >> n2t
            cat "$name/tools/binary-launch.sh" >> n2t
        fi
        cat >> n2t <<'EOF'
HAVE_GHOSTTY=0
ext=so
[ "$os" = Darwin ] && ext=dylib
if [ -n "$override" ] && [ -d "$override" ]; then
    HAVE_GHOSTTY=1
    override=$(CDPATH= cd -P -- "$override" && pwd -P)
    GHOSTTY=$override
    if command -v sha256sum >/dev/null 2>&1; then
        digest=$(printf %s "$override" | sha256sum)
    elif command -v shasum >/dev/null 2>&1; then
        digest=$(printf %s "$override" | shasum -a 256)
    else
        digest=$(printf %s "$override" | sha256 -q)
    fi
    CACHE=$CACHE-${digest%% *}
fi
dest=$CACHE
uid=$(PATH=$PATH:/usr/bin:/bin id -u)
caller_umask=$(umask)
umask 077
cache_entry() {
    [ ! -L "$1" ] || binary_error "linked cache entry: $1"
    [ -e "$1" ] || return 1
    cache_metadata "$1"
    [ "$((0$mode & 022))" = 0 ] || binary_error "writable cache entry: $1"
}

# Follow installed links one component at a time, checking even parents left by "..".
ghostty_path() {
    case $1 in
        ''|/) resolved=; return 0 ;;
        /*) ;;
        *) return 1 ;;
    esac
    if [ "$os" = Android ] && [ "$1" = /data/data/com.termux/files ]; then
        cache_directory "$1"
        resolved=$1
        return
    fi
    ghostty_path "${1%/*}" "$2" || return 1
    case ${1##*/} in
        ''|.) return 0 ;;
        ..) resolved=${resolved%/*}; return 0 ;;
    esac
    part=$resolved/${1##*/}
    if [ -f "$part" ] && [ -k "$resolved" ]; then cache_directory_mode "$resolved" "$resolved"; fi
    if [ -L "$part" ]; then
        cache_metadata "$part"
        links=$((links + 1))
        [ "$links" -le 40 ] || return 1
        to=$(PATH=$PATH:/usr/bin:/bin readlink -n "$part" && printf .) || return 1
        to=${to%.}
        case $to in /*) ;; *) to=$resolved/$to ;; esac
        ghostty_path "$to" "$2" || return 1
    else
        resolved=$part
        if [ -d "$part" ]; then
            cache_directory_mode "$part" "$2"
        else
            cache_entry "$part" && [ -f "$part" ] || return 1
        fi
    fi
}
ghostty_directory() {
    links=0
    ghostty_path "$1" "$1" && [ -d "$1" ] && [ -r "$1" ] || return 1
    # A linked directory may have resolved to a sticky ancestor such as /tmp.
    if [ -k "$1" ]; then cache_directory_mode "$resolved" "$resolved"; fi
}
ghostty_file() {
    if [ -L "$1" ]; then
        links=0
        ghostty_path "$1" "$1" || return 1
    else
        cache_entry "$1" || return 1
    fi
    [ -f "$1" ]
}
ghostty_libraries() {
    ghostty_directory "$1" && [ -f "$1/libghostty-vt.$ext" ] || return 1
    for library in "$1"/libghostty-vt.*; do
        ghostty_file "$library" || return 1
        if [ -n "${2:-}" ]; then ln -s "$library" "$2/" || return 1; fi
    done
}
ghostty_headers() {
    [ "$2" -lt 16 ] || return 1
    ghostty_directory "$1" && mkdir "$3" || return 1
    for header in "$1"/*; do
        if [ -d "$header" ]; then
            ghostty_headers "$header" "$(($2 + 1))" "$3/${header##*/}" || return 1
        elif [ -e "$header" ] || [ -L "$header" ]; then
            ghostty_file "$header" && ln -s "$header" "$3/" || return 1
        fi
    done
}
ghostty_candidate() {
    # Keep unrelated prefix headers and libraries off the compiler and loader paths.
    rm -rf "$deps" && mkdir -p "$deps/include" "$deps/lib" &&
        [ -f "$1/ghostty/vt.h" ] && ghostty_directory "$1" &&
        ghostty_headers "$1/ghostty" 0 "$deps/include/ghostty" &&
        ghostty_libraries "$2" "$deps/lib"
}
cache_ready() {
    [ -L "$dest" ] || [ -e "$dest" ] || return 1
    [ -L "$dest" ] || binary_error "invalid source cache: $dest"
    cache_metadata "$dest"
    # Keep trailing newlines in the link target visible to the exact key check.
    relative=$(PATH=$PATH:/usr/bin:/bin readlink -n "$dest" && printf .) || binary_error "cannot read $dest"
    relative=${relative%.}
    case "$relative" in
        .source.????????/"${dest##*/}") ;;
        *) binary_error "invalid source cache link: $dest" ;;
    esac
    parent=${relative%/*}
    case ${parent#.source.} in *[!a-zA-Z0-9]*) binary_error "invalid source cache link: $dest" ;; esac
    build_ready "$CACHE_ROOT/$relative"
}
build_ready() {
    physical=$1
    for item in "${physical%/*}" "$physical" "$physical/build"; do
        cache_entry "$item" && [ -d "$item" ] || return 1
    done
    for item in "$physical/.built" "$physical/build/n2t_config.lua"; do
        cache_entry "$item" && [ -f "$item" ] || return 1
    done
    IFS= read -r previous < "$physical/.built" && [ "$previous" = "$override" ] || return 1
    set -- "$app" n2t-term
    for helper in n2t-gui n2t-connect; do
        if [ "$target" = programs ] || [ -e "$physical/build/$helper" ] || [ -L "$physical/build/$helper" ]; then
            set -- "$@" "$helper"
        fi
    done
    plugins=$physical/build/plugins
    if [ "$target" = programs ] || [ -e "$plugins" ] || [ -L "$plugins" ]; then
        cache_entry "$plugins" && [ -d "$plugins" ] || return 1
    fi
    for item in "$physical/build/n2t-wl" "$plugins/n2t-wl" "$plugins/wl.n2t.json"; do
        if [ -e "$item" ] || [ -L "$item" ]; then
            cache_entry "$plugins/wl.n2t.json" && [ -f "$plugins/wl.n2t.json" ] || return 1
            set -- "$@" n2t-wl plugins/n2t-wl
            break
        fi
    done
    for helper do
        item=$physical/build/$helper
        cache_entry "$item" && [ -f "$item" ] && [ -x "$item" ] || return 1
    done
    for item in "$physical/build/ghostty-vt" "$physical/build/ghostty-vt/lib"; do
        cache_entry "$item" && [ -d "$item" ] || return 1
    done
    ghostty_libraries "$physical/build/ghostty-vt/lib"
}
if [ -n "$override" ] && [ "$HAVE_GHOSTTY" -eq 0 ]; then
    : # Report missing build tools before rejecting an absent override.
elif [ -e "$CACHE_ROOT" ] || [ -L "$CACHE_ROOT" ]; then
    cache_directory "$CACHE_ROOT"
    if cache_ready; then
        umask "$caller_umask"
        exec "$physical/build/$app" "$@"
    fi
fi
case "$os" in
    Darwin|FreeBSD|OpenBSD) make_bin=gmake ;;
    *) make_bin=make ;;
esac
CC_BIN="${CC:-cc}"
CXX_BIN="${CXX:-c++}"
PC_BIN="${PKG_CONFIG:-pkg-config}"
rejected_install=0
missing_tools=""
for t in unzip "$make_bin" "$CC_BIN" "$CXX_BIN" "$PC_BIN"; do
    command -v "$t" >/dev/null 2>&1 || missing_tools="$missing_tools $t"
done
missing_pkgs=""
if command -v "$PC_BIN" >/dev/null 2>&1; then
    check_lua() {
        if [ -n "${LUA_PKG:-}" ]; then
            "$PC_BIN" --exists "$LUA_PKG"
            return
        fi
        for p in lua lua5.4 lua-5.4 lua5.3 luajit; do
            "$PC_BIN" --exists "$p" && return 0
        done
        return 1
    }
    check_lua 2>/dev/null || missing_pkgs="$missing_pkgs lua"
    check_packages() {
        for p in "$@"; do
            "$PC_BIN" --exists "$p" 2>/dev/null || missing_pkgs="$missing_pkgs $p"
        done
    }
    check_packages liblz4 libzstd libsodium jsoncpp libpng
    if [ "$target" = programs ]; then
        check_packages sdl3 sdl3-ttf poppler-glib cairo
    fi
fi
if [ "$os" = Android ] && command -v "$CC_BIN" >/dev/null 2>&1; then
    printf '%s\n' '#include <spawn.h>' \
        'int main(void) { posix_spawn_file_actions_t a; return posix_spawn_file_actions_init(&a); }' |
        "$CC_BIN" -x c - -landroid-spawn -o /dev/null 2>/dev/null || missing_pkgs="$missing_pkgs libandroid-spawn"
fi
if [ -z "$missing_tools$missing_pkgs" ]; then
    cache_directory "$CACHE_ROOT"
    stage=$(mktemp -d "$CACHE_ROOT/.source.XXXXXXXX")
    trap 'rm -rf "$stage"' EXIT
    trap 'exit 1' HUP INT TERM
    CACHE=$stage/${dest##*/}
    mkdir "$CACHE"
    deps=$CACHE/build/ghostty-vt
    if [ -n "$override" ]; then
        [ "$HAVE_GHOSTTY" -eq 1 ] && ghostty_candidate "$override/include" "$override/lib" ||
            binary_error "invalid Ghostty prefix: $override"
    fi
fi
if [ "$HAVE_GHOSTTY" -eq 0 ] && [ -z "$missing_tools$missing_pkgs" ]; then
    [ "${id+x}" ] || detect_platform
    bundled=
    case "$BUNDLES " in
        *" $id "*)
            bundled="$CACHE/ghostty/$id"
            unzip -q "$0" "ghostty/$id/*" -d "$CACHE" ;;
    esac
    # Link and load on the host to catch incompatible libc and library versions.
    probe_ghostty() {
        "$CC_BIN" -I"$deps/include" -x c - -x none "$deps/lib/libghostty-vt.$ext" \
            -Wl,-rpath,"$deps/lib" -o "$CACHE/probe" <<'C' || return 1
#include <ghostty/vt.h>
#include <stdio.h>
int main(void) {
    bool kitty = false;
    unsigned major, minor, patch;
    const char *version = ghostty_version();
    puts(version);
    return ghostty_build_info(GHOSTTY_BUILD_INFO_KITTY_GRAPHICS, &kitty) || !kitty ||
           sscanf(version, "%u.%u.%u", &major, &minor, &patch) != 3 ||
           GHOSTTY_VT_VERSION_MAJOR != 1 || GHOSTTY_VT_VERSION_MINOR < 1 ||
           major != GHOSTTY_VT_VERSION_MAJOR || minor < GHOSTTY_VT_VERSION_MINOR ||
           (minor == GHOSTTY_VT_VERSION_MINOR && patch < GHOSTTY_VT_VERSION_PATCH);
}
C
        "$CACHE/probe"
    }
    for source in bundle env libghostty-vt ghostty-vt /usr/local /usr /opt/homebrew; do
        includedir= libdir=
        case "$source" in
            bundle) candidate=$bundled ;;
            env) candidate=${PREFIX:-${prefix:-}} ;;
            libghostty-vt|ghostty-vt)
                candidate=$("$PC_BIN" --variable=prefix "$source" 2>/dev/null || :)
                includedir=$("$PC_BIN" --variable=includedir "$source" 2>/dev/null || :)
                libdir=$("$PC_BIN" --variable=libdir "$source" 2>/dev/null || :) ;;
            *) candidate=$source ;;
        esac
        [ -n "$candidate" ] || continue
        includedir=${includedir:-$candidate/include}
        libdir=${libdir:-$candidate/lib}
        [ -f "$includedir/ghostty/vt.h" ] && [ -f "$libdir/libghostty-vt.$ext" ] || continue
        if ! (ghostty_candidate "$includedir" "$libdir") || ! version=$(probe_ghostty 2>/dev/null); then
            [ "$candidate" = "$bundled" ] || rejected_install=1
            printf 'n2t: incompatible libghostty-vt in %s, skipping\n' "$candidate" >&2
            continue
        fi
        if [ "$candidate" = "$bundled" ]; then
            commit=${version##*+}
            case "$GHOSTTY_REV" in
                "$commit"*) [ "${#commit}" -ge 7 ] || continue ;;
                *) echo "n2t: skipping unpinned bundled libghostty-vt $version" >&2; continue ;;
            esac
        fi
        printf 'n2t: using libghostty-vt %s from %s\n' "$version" "$candidate" >&2
        GHOSTTY=$candidate
        HAVE_GHOSTTY=1
        break
    done
    rm -f "$CACHE/probe"
fi
# Defer fallback dependencies until the host can probe the bundled library.
extra=
if [ "$HAVE_GHOSTTY" -eq 0 ] && { [ -z "$BUNDLES" ] || [ -z "$missing_tools$missing_pkgs" ]; }; then
    extra=" git zig"
    for t in zig git; do
        command -v "$t" >/dev/null 2>&1 || missing_tools="$missing_tools $t"
    done
fi
if [ -n "$missing_tools$missing_pkgs" ]; then
    [ -n "$missing_tools" ] && printf 'n2t: missing required tools:%s\n' "$missing_tools" >&2
    [ -n "$missing_pkgs" ] && printf 'n2t: missing required packages:%s\n' "$missing_pkgs" >&2
    case "$os" in
        Android) manager=termux ;;
        Darwin) manager=brew ;;
        FreeBSD) manager=pkg ;;
        OpenBSD) manager=pkg_add ;;
        *)
            manager=
            for m in pacman apt-get dnf zypper apk brew pkg_add; do
                if command -v "$m" >/dev/null 2>&1; then
                    manager=$m
                    break
                fi
            done ;;
    esac
    desktop=
    case "$manager" in
        termux)
            if [ "$HAVE_GHOSTTY" -eq 0 ] && [ "$rejected_install" -eq 0 ]; then
                extra=" libghostty-vt"
            fi
            install="pkg install unzip make clang pkg-config lua54 liblz4 zstd libsodium jsoncpp libpng libandroid-spawn" ;;
        pacman)
            install="sudo pacman -S base-devel unzip pkgconf lua lz4 zstd libsodium jsoncpp libpng"
            desktop=" sdl3 sdl3_ttf poppler-glib cairo fontconfig" ;;
        apt-get)
            install="sudo apt-get update && sudo apt-get install -y unzip build-essential pkg-config liblua5.4-dev liblz4-dev libzstd-dev libsodium-dev libjsoncpp-dev libpng-dev"
            desktop=" libsdl3-dev libsdl3-ttf-dev libpoppler-glib-dev libcairo2-dev libfontconfig-dev"
            if [ -n "$extra" ] && ! apt-cache show zig >/dev/null 2>&1; then
                extra=" git"
                command -v zig >/dev/null 2>&1 || echo "n2t: install Zig separately or set GHOSTTY to a libghostty-vt prefix." >&2
            fi ;;
        dnf)
            install="sudo dnf install unzip make gcc gcc-c++ pkgconf-pkg-config lua-devel lz4-devel libzstd-devel libsodium-devel jsoncpp-devel libpng-devel"
            desktop=" SDL3-devel SDL3_ttf-devel poppler-glib-devel cairo-devel fontconfig-devel" ;;
        zypper)
            install="sudo zypper install unzip make gcc gcc-c++ pkg-config lua54-devel liblz4-devel libzstd-devel libsodium-devel jsoncpp-devel libpng16-devel"
            desktop=" SDL3-devel SDL3_ttf-devel libpoppler-glib-devel cairo-devel fontconfig-devel" ;;
        apk)
            install="sudo apk add unzip build-base pkgconf lua5.4-dev lz4-dev zstd-dev libsodium-dev jsoncpp-dev libpng-dev"
            desktop=" sdl3-dev sdl3_ttf-dev poppler-dev cairo-dev fontconfig-dev" ;;
        brew)
            install="brew install unzip make pkgconf lua lz4 zstd libsodium jsoncpp libpng"
            desktop=" sdl3 sdl3_ttf poppler cairo fontconfig" ;;
        pkg)
            install="sudo pkg install unzip gmake pkgconf lua54 liblz4 zstd libsodium jsoncpp png"
            desktop=" sdl3 sdl3_ttf poppler-glib cairo fontconfig" ;;
        pkg_add)
            install="doas pkg_add unzip gmake lua%5.4 lz4 zstd libsodium jsoncpp png"
            desktop=" sdl3 poppler cairo"
            if [ "$target" = programs ]; then
                echo "n2t: install SDL3_ttf separately if missing, or use --headless." >&2
            fi ;;
        *) install= ;;
    esac
    [ "$target" = programs ] || desktop=
    if [ -n "$install" ]; then
        printf 'n2t: install build dependencies with:\n%s%s%s\n' "$install" "$extra" "$desktop" >&2
    else
        printf 'n2t: install build dependencies first (or run "unzip %s" to inspect the source).\n' "$0" >&2
    fi
    exit 1
fi
printf 'n2t: first run: extracting and building in %s...\n' "$CACHE" >&2
unzip -q "$0" 'n2t-source/*' -d "$CACHE"
SRC="$CACHE/n2t-source"
if [ "$HAVE_GHOSTTY" -eq 0 ]; then
    rm -rf "$deps"
    mkdir -p "$SRC/thirdparty/ghostty"
    git -C "$SRC/thirdparty/ghostty" init -q
    git -C "$SRC/thirdparty/ghostty" fetch --depth 1 "$GHOSTTY_URL" "$GHOSTTY_REV"
    git -C "$SRC/thirdparty/ghostty" checkout -q FETCH_HEAD
fi
JOBS=$(nproc 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 4)
(cd "$SRC" && "$make_bin" -j"$JOBS" "$target" BUILD_DIR=../build GHOSTTY=../build/ghostty-vt) >&2
printf '%s\n' "$override" > "$CACHE/.built"
build_ready "$CACHE" || binary_error "incomplete source build: $CACHE"
# The CLI embeds its physical build directory. Publish a link without moving it.
link=${stage##*/}/${dest##*/}
trap 'if [ "$(PATH=$PATH:/usr/bin:/bin readlink "$dest" 2>/dev/null || :)" != "$link" ]; then rm -rf "$stage"; fi' EXIT
if ! ln -s "$link" "$CACHE_ROOT/" 2>/dev/null; then
    if cache_ready; then
        rm -rf "$stage"
    else
        # Replace a broken cache link atomically, retaining any in-use files.
        mkdir "$stage/publish"
        ln -s "$link" "$stage/publish/"
        mv -f "$stage/publish/${dest##*/}" "$CACHE_ROOT/"
    fi
fi
trap - EXIT HUP INT TERM
cache_ready || binary_error "incomplete source cache: $dest"
umask "$caller_umask"
exec "$physical/build/$app" "$@"
exit $?
EOF
        cat "$archive" >> n2t
        zip -qA n2t
        chmod 755 n2t
        sha256sum n2t > n2t.sha256
        sha256sum -c n2t.sha256
    )
    mv -fT -- "$tmp/$name.zip" "$out/$name.zip"
    mv -fT -- "$tmp/$name.zip.sha256" "$out/$name.zip.sha256"
    mv -fT -- "$tmp/n2t" "$out/n2t"
    mv -fT -- "$tmp/n2t.sha256" "$out/n2t.sha256"
    exit 0
fi
mkdir -p "$root/$ghostty"
git -C "$ghostty" archive "$revision" | tar -xf - -C "$root/$ghostty"
tar --format=gnu --sort=name --mtime=@0 --owner=0 --group=0 --numeric-owner \
    --mode='u+rw,go+r,go-w,a+X' \
    -C "$tmp" -cf - "$name" | gzip -n > "$tmp/$name.tar.gz"
(
    cd "$tmp"
    sha256sum "$name.tar.gz" > "$name.tar.gz.sha256"
    sha256sum -c "$name.tar.gz.sha256"
)
ln -T "$tmp/$name.tar.gz" "$out/$name.tar.gz"
ln -T "$tmp/$name.tar.gz.sha256" "$out/$name.tar.gz.sha256"
