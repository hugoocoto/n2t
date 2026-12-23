# Included in the POSIX launcher only when dist.sh embeds binary digests.
check_asset() {
    [ ! -L "$1" ] && [ "$(stat -c '%u:%a' "$1")" = "$uid:700" ] ||
        binary_error "unsafe binary cache: $1"
    if [ "$2" = n2t ]; then
        for exe in n2t n2t-server n2t-term; do
            [ -f "$1/$exe" ] && [ -x "$1/$exe" ] && [ ! -L "$1/$exe" ] ||
                binary_error "invalid binary: $1/$exe"
        done
        [ "$(readlink "$1/runtime")" = "../$runtime_sha" ] || binary_error "invalid runtime link"
    else
        [ -d "$1/lib" ] && [ ! -L "$1/lib" ] || binary_error "invalid runtime: $1"
    fi
}

install_asset() {
    dest=$bin/$3
    if [ ! -e "$dest" ] && [ ! -L "$dest" ]; then
        file=$1-$id.tar.gz
        remote=$file
        case $binary_url in
            */nightly) remote=$1-$id-$2.tar.gz ;;
        esac
        stage=$(mktemp -d "$bin/.stage.XXXXXXXX")
        trap 'rm -rf "$stage"' EXIT
        trap 'exit 1' HUP INT TERM
        adjacent=${0%/*}/$file
        if [ "$binary_url" = embedded ]; then
            unzip -p "$0" "$file" > "$stage/archive" || binary_error "cannot extract $file"
        elif [ -f "$adjacent" ]; then
            cp -- "$adjacent" "$stage/archive"
        elif ! curl -q -fsSL --proto =https --proto-redir =https --connect-timeout 10 \
            -o "$stage/archive" "$binary_url/$remote"; then
            echo "n2t: $file unavailable, trying source build" >&2
            rm -rf "$stage"
            trap - EXIT HUP INT TERM
            available=0
            return
        fi
        digest=$(sha256sum < "$stage/archive")
        [ "${digest%% *}" = "$2" ] ||
            binary_error "SHA-256 mismatch for $file. Refresh the launcher and any adjacent archives from the same release."
        mkdir "$stage/tree"
        TAR_OPTIONS= tar --no-same-owner --no-same-permissions -xzf "$stage/archive" -C "$stage/tree"
        chmod g-s "$stage/tree"
        chmod 700 "$stage/tree"
        if [ "$1" = n2t ]; then
            ln -sT "../$runtime_sha" "$stage/tree/runtime"
        fi
        check_asset "$stage/tree" "$1"
        # Another launcher may have published the same complete tree first.
        mv -T "$stage/tree" "$dest" 2>/dev/null || [ -d "$dest" ]
        rm -rf "$stage"
        trap - EXIT HUP INT TERM
    fi
    check_asset "$dest" "$1"
}

compatible_libc() {
    case "$libc" in
        "glibc "*) version=${libc#glibc } ;;
        "musl libc "*)
            version=${libc#*Version }
            version=${version%%[[:space:]]*} ;;
        *) return 1 ;;
    esac
    [ "${version%.*}" = "${min_libc%.*}" ] && [ "${version##*.}" -ge "${min_libc##*.}" ] 2>/dev/null
}

if [ -n "$app_sha" ] && [ -z "$override" ] && [ "${N2T_FROM_SOURCE:-}" != 1 ] && compatible_libc; then
    bin=$CACHE_ROOT/bin
    caller_umask=$(umask)
    umask 077
    uid=$(id -u)
    cache_directory "$bin"
    available=1
    install_asset n2t-runtime "$runtime_sha" "$runtime_sha"
    if [ "$available" = 1 ]; then
        install_asset n2t "$app_sha" "$app_sha-$runtime_sha"
    fi
    umask "$caller_umask"
    if [ "$available" = 1 ]; then
        exec "$bin/$app_sha-$runtime_sha/$app" "$@"
    fi
fi
