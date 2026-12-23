#!/usr/bin/env bash
# Run after make programs, with GHOSTTY pointing at the matching release payload.
set -euo pipefail
export LC_ALL=C
unset TAR_OPTIONS
umask 022
id=${1:?usage: package-binaries.sh PLATFORM OUTPUT_DIR}
out=${2:?missing output directory}
build=${BUILD_DIR:-build}
ghostty=${GHOSTTY:?missing Ghostty payload directory}
case $(patchelf --print-interpreter "$build/n2t") in
    */ld-linux-*) abi=gnu ;;
    */ld-musl-*) abi=musl ;;
    *) echo "Unsupported ELF interpreter" >&2; exit 1 ;;
esac
if [[ $id != linux-"$(uname -m)"-"$abi" ]]; then
    echo "Expected native linux-$(uname -m)-$abi build, got $id" >&2
    exit 1
fi

mkdir -p "$out"
stage=$(mktemp -d "$out/.package.XXXXXXXX")
trap 'rm -rf "$stage"' EXIT
app=$stage/app
runtime=$stage/runtime
licenses=$runtime/licenses
mkdir -p "$app"/{plugins,licenses} "$runtime"/{bin,lib,licenses}
install -m644 LICENSE LICENSE.LGPL LICENSING.md "$app/"
install -m644 thirdparty/{README.md,flag.h,conf.h,cum.h,fstr.h,fstr.LICENSE,utf8proc/LICENSE.md} "$app/licenses/"
install -m644 "$build/n2t_config.lua" "$app/"
install -m755 "$build"/{n2t,n2t-server,n2t-term,n2t-connect,n2t-gui,n2t-picker,n2t-demo,n2t-layout} "$app/"
for manifest in "$build"/plugins/*.n2t.json; do
    name=${manifest##*/}
    name=${name%.n2t.json}
    [[ $name != web ]] || continue # CEF needs its own resources and sandbox.
    install -m644 "$manifest" "$app/plugins/"
    install -m755 "$build/plugins/n2t-$name" "$app/plugins/"
done
strip --strip-debug "$app"/n2t "$app"/n2t-* "$app"/plugins/n2t-*
for exe in "$app"/n2t "$app"/n2t-*; do
    patchelf --set-rpath '$ORIGIN/runtime/lib' "$exe"
done
for exe in "$app"/plugins/n2t-*; do
    patchelf --set-rpath '$ORIGIN/../runtime/lib' "$exe"
done

notice() {
    local path owner
    path=$(realpath "$1")
    if [[ $path == /usr/local/* && -n ${N2T_LICENSE_DIR:-} ]]; then
        return
    elif command -v dpkg-query >/dev/null; then
        owner=$(dpkg-query -S "$path")
        owner=${owner%%:*}
        install -m644 "/usr/share/doc/$owner/copyright" "$licenses/$owner.txt"
    elif command -v pacman >/dev/null; then
        owner=$(pacman -Qqo "$path")
        pacman -Qi "$owner" | grep -E '^(Name|Version|Licenses) ' > "$licenses/$owner.txt"
        if [[ -d /usr/share/licenses/$owner ]]; then
            cp -rL "/usr/share/licenses/$owner" "$licenses/"
        fi
    elif [[ -r /lib/apk/db/installed ]]; then
        awk -v file="$path" '
            /^P:/ {pkg = substr($0, 3)}
            /^V:/ {ver = substr($0, 3)}
            /^L:/ {license = substr($0, 3)}
            /^F:/ {dir = "/" substr($0, 3)}
            /^R:/ && dir "/" substr($0, 3) == file {
                print pkg, ver, license
                found = 1
                exit
            }
            END {if (!found || !license) exit 1}
        ' /lib/apk/db/installed > "$licenses/${path##*/}.txt"
    else
        : "${N2T_LICENSE_DIR:?stage runtime license notices for this distribution}"
    fi
}

lua=$(command -v lua || command -v lua5.4)
install -m755 "$lua" "$runtime/bin/lua"
notice "$lua"
patchelf --set-rpath '$ORIGIN/../lib' "$runtime/bin/lua"
install -m644 "$ghostty/../NOTICE-ghostty.txt" "$licenses/"
install -m755 "$ghostty/lib/libghostty-vt.so.1" "$runtime/lib/"
ln -s ../runtime "$app/runtime"

# Collect the font stack and language runtimes. Display, GPU and audio backends
# and the optional PDF/X11/Wayland plugins still use the host's system services.
for exe in "$app"/{n2t,n2t-gui,n2t-term} "$runtime/bin/lua"; do
    ldd "$exe"
done > "$stage/deps"
awk '$2 == "=>" {print $1, $3}' "$stage/deps" | sort -u |
while read -r name path; do
    case $name in
        liblua*.so*|libjsoncpp.so*|liblz4.so*|libzstd.so*|libsodium.so*|libpng*.so*|\
        libSDL3*.so*|libfreetype.so*|libharfbuzz.so*|libgraphite2.so*|libfontconfig.so*|\
        libglib-2.0.so*|libpcre2-8.so*|libexpat.so*|libz.so*|libbz2.so*|libbrotli*.so*|\
        libstdc++.so*|libgcc_s.so*|libatomic.so*|libreadline.so*|libtinfo.so*|libncursesw.so*|\
        libintl.so*|libxxhash.so*|libsndio.so*|libbsd.so*|libmd.so*|libdecor-0.so*) ;;
        *) continue ;;
    esac
    install -m755 "$path" "$runtime/lib/$name"
    notice "$path"
    patchelf --set-rpath '$ORIGIN' "$runtime/lib/$name"
done
if [[ ${N2T_VIDEO:-0} == 1 ]]; then
    [[ $abi == gnu ]] || { echo "Video packaging requires glibc" >&2; exit 1; }
    # The server and staged SDL viewer each require a regular sibling executable.
    mkdir "$runtime/video"
    install -m755 "$build/n2t-video" "$app/"
    strip --strip-debug "$app/n2t-video"
    cp "$app/n2t-video" "$app/plugins/"
    patchelf --set-rpath '$ORIGIN/runtime/video' "$app/n2t-video"
    patchelf --set-rpath '$ORIGIN/../runtime/video' "$app/plugins/n2t-video"

    ldd "$build/n2t-video" > "$stage/video-deps"
    if grep 'not found' "$stage/video-deps" >&2; then exit 1; fi
    awk '$2 == "=>" {print $1, $3}' "$stage/video-deps" | sort -u |
    while read -r name path; do
        case $name in
            */ld-linux*|*/ld-musl*|ld-linux*|ld-musl*|libc.so.*|libc.musl-*|libm.so.*|libmvec.so.*|libdl.so.*|libpthread.so.*|\
            librt.so.*|libresolv.so.*|libutil.so.*|libanl.so.*|libBrokenLocale.so.*) continue ;;
            libcuda.so*|libnvcuvid*|libnvidia-*|*_drv_video.so*|*_dri.so*|libvulkan_*.so*|libGLX_*.so*|libEGL_*.so*)
                echo "Unexpected linked GPU driver: $name" >&2; exit 1 ;;
        esac
        install -m755 "$path" "$runtime/video/$name"
        notice "$path"
        patchelf --set-rpath '$ORIGIN' "$runtime/video/$name"
    done
    for lib in libavcodec libavutil libswscale; do
        compgen -G "$runtime/video/$lib.so.*" >/dev/null || { echo "Missing shared $lib" >&2; exit 1; }
    done
    install -m644 video/README.md "$licenses/NOTICE-video.md"
    if [[ -d /usr/share/licenses/spdx ]]; then
        cp /usr/share/licenses/spdx/{GPL,LGPL}-*-only.txt "$licenses/"
    elif [[ -d /usr/share/common-licenses ]]; then
        cp /usr/share/common-licenses/GPL-2 "$licenses/"
    fi
fi
if [[ -n ${N2T_LICENSE_DIR:-} ]]; then
    cp -rL "$N2T_LICENSE_DIR/." "$licenses/"
fi
if [[ -d /usr/share/common-licenses ]]; then
    cp -L /usr/share/common-licenses/{GPL-3,LGPL-2.1,LGPL-3} "$licenses/"
fi

for exe in "$app"/n2t "$app"/n2t-* "$app"/plugins/n2t-* "$runtime/bin/lua"; do
    ldd "$exe"
done > "$stage/check"
if grep 'not found' "$stage/check" >&2; then exit 1; fi
rm "$app/runtime"
if [[ $abi == gnu ]]; then
    libraries=("$runtime"/lib/*)
    if [[ -d $runtime/video ]]; then libraries+=("$runtime"/video/*); fi
    readelf -W --version-info "$app"/n2t "$app"/n2t-* "$app"/plugins/n2t-* \
        "$runtime"/bin/* "${libraries[@]}" |
    awk '
        /^Version needs section/ { needs = 1; next }
        /^(File:|Version )/ { needs = 0 }
        needs && /Name: GLIBC_/ {
            sub(/^.*Name: GLIBC_/, "")
            if ($1 == "ABI_DT_RELR") minor = 36
            else if ($1 ~ /^2[.][0-9]+([.][0-9]+)?$/) {
                split($1, v, "[.]")
                minor = v[2] + 0
            } else exit 1
            if (minor > max) max = minor
        }
        END { if (!max) exit 1; print "2." max }
    ' > "$app/min-glibc"
    cp "$app/min-glibc" "$runtime/"
fi
archive() {
    (cd "$1" && tar --sort=name --mtime=@0 --owner=0 --group=0 --numeric-owner -cf - *) |
        gzip -n > "$stage/$2"
    mv -T "$stage/$2" "$out/$2"
}
archive "$runtime" "n2t-runtime-$id.tar.gz"
archive "$app" "n2t-$id.tar.gz"
