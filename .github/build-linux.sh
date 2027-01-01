#!/bin/sh
# Run in the release workflow's native Debian or Alpine container.
set -eu
id=$1
export GHOSTTY=/payload/$id
test -s "$GHOSTTY/lib/libghostty-vt.so"
export N2T_LICENSE_DIR=/notices
mkdir -p "$N2T_LICENSE_DIR"

if [ -f /etc/alpine-release ]; then
    # Stable v3.24 package updates are reflected in the runtime archive digest.
    apk add --no-cache build-base pkgconf binutils patchelf bash tar coreutils gzip \
        lua5.4 lua5.4-dev lz4-dev zstd-dev libsodium-dev jsoncpp-dev sdl3-dev sdl3_ttf-dev \
        libpng-dev poppler-dev cairo-dev fontconfig-dev wayland-dev wayland-protocols \
        libxkbcommon-dev pixman-dev mesa-dev libdrm-dev libx11-dev libxdamage-dev \
        libxtst-dev libxrandr-dev libxext-dev xvfb ca-certificates cargo rust
    # Keep the helper dynamically linked for patchelf and the bundled runtime.
    export RUSTFLAGS="-C target-feature=-crt-static"

    mkdir -p "$N2T_LICENSE_DIR/debian-trixie"
    tar -xzf "/assets/n2t-runtime-linux-$(uname -m)-gnu.tar.gz" \
        -C "$N2T_LICENSE_DIR/debian-trixie" --strip-components=1 licenses
    cat > "$N2T_LICENSE_DIR/debian-trixie/README" <<'NOTICE'
Supplementary license texts and notices from the Debian trixie runtime.
Package versions and distribution patches can differ. The Alpine package names,
versions and license identifiers are recorded in the parent directory.
NOTICE
else
    # Update the snapshot and image digest together. Keep signature checks enabled.
    snapshot=20261221T000000Z
    cat > /sources.list <<SOURCES
deb [check-valid-until=no] https://snapshot.debian.org/archive/debian/$snapshot/ trixie main
deb [check-valid-until=no] https://snapshot.debian.org/archive/debian-security/$snapshot/ trixie-security main
SOURCES
    apt_snapshot() {
        apt-get -o Dir::Etc::sourcelist=/sources.list -o Dir::Etc::sourceparts=- \
            -o Acquire::https::CaInfo=/ca.crt -o Acquire::Retries=3 "$@"
    }
    apt_snapshot update --error-on=any
    export DEBIAN_FRONTEND=noninteractive
    apt_snapshot install -y --no-install-recommends \
        build-essential pkg-config binutils patchelf lua5.4 liblua5.4-dev liblz4-dev \
        libzstd-dev libsodium-dev libjsoncpp-dev libsdl3-dev libsdl3-ttf-dev libpng-dev \
        libpoppler-glib-dev libcairo2-dev libfontconfig-dev libwayland-dev wayland-protocols \
        libxkbcommon-dev libpixman-1-dev libegl-dev libgles-dev libgbm-dev libdrm-dev \
        libx11-dev libxdamage-dev libxtst-dev libxrandr-dev libxext-dev xvfb ca-certificates
    export PATH="/opt/rust/bin:$PATH"
fi

# Keep Cargo artifacts on the per-ABI build volume, outside the shared checkout.
export CARGO_TARGET_DIR=/src/build/iroh-target
make -j3 programs IROH=1

# These crates are linked into the helper and won't appear in ldd.
cargo tree --locked --offline --manifest-path iroh/Cargo.toml -p n2t-iroh \
    --edges normal --prefix none --format '{p} {l} {r}' > /tmp/iroh-tree
export LC_ALL=C
sed '/^n2t-iroh /d; / (\*)$/d' /tmp/iroh-tree | sort -u > "$N2T_LICENSE_DIR/iroh-crates.txt"
while read -r name version _; do
    for file in "${CARGO_HOME:-$HOME/.cargo}"/registry/src/*/"$name-${version#v}"/LICENSE* \
                "${CARGO_HOME:-$HOME/.cargo}"/registry/src/*/"$name-${version#v}"/NOTICE*; do
        [ -f "$file" ] || continue
        printf '\n%s %s %s\n' "$name" "$version" "${file##*/}"
        cat "$file"
    done
done < "$N2T_LICENSE_DIR/iroh-crates.txt" > "$N2T_LICENSE_DIR/NOTICE-iroh.txt"
test -s "$N2T_LICENSE_DIR/NOTICE-iroh.txt"
bash tools/package-binaries.sh "$id" /assets
