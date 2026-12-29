#!/usr/bin/env bash
# Offline launcher regression with a stub build and real cache directories.
set -euo pipefail
umask 077
tmp_root=$(CDPATH= cd -P -- "${TMPDIR:-$HOME}" && pwd -P)
cd "$(dirname "$0")/.."
root=$(mktemp -d "$tmp_root/n2t-source.XXXXXXXX")
trap 'rm -rf -- "$root"' EXIT
trap 'echo "Failed at line $LINENO: $BASH_COMMAND" >&2' ERR
unset N2T_BINARY_DIR N2T_GHOSTTY_BUNDLE N2T_HEADLESS
tools/dist.sh package "$root/pkg"
mkdir -p "$root"/{a,b}/vt/{lib,include/ghostty} "$root/bin" "$root/b/versions"
touch "$root"/{a,b}/vt/include/ghostty/vt.h "$root/a/vt/lib/libghostty-vt.so"
touch "$root/b/versions/libghostty-vt.so.1"
ln -s ../../versions/libghostty-vt.so.1 "$root/b/vt/lib/libghostty-vt.so"
cat > "$root/bin/make" <<'EOF'
#!/bin/sh
set -eu
[ -z "${FAIL:-}" ] || exit 42
if [ -n "${RACE:-}" ]; then
    touch "$HOME/$RACE.ready"
    for i in $(seq 100); do
        [ -f "$HOME/1.ready" ] && [ -f "$HOME/2.ready" ] && break
        sleep .05
    done
    [ -f "$HOME/1.ready" ] && [ -f "$HOME/2.ready" ] || exit 1
fi
[ ! -e ../build/ghostty-vt/include/stdio.h ]
[ ! -e ../build/ghostty-vt/lib/libpng.so ]
# Source builds use adjacent plugins when the canonical and compiled paths match.
(cd ../build && pwd -P) > ../build/compiled-path
printf '#!/bin/sh\nif [ "${1:-}" = mask ]; then umask; exit; fi\nreadlink "${0%%/*}/ghostty-vt/include/ghostty/vt.h" | sed "s:/include/ghostty/vt.h$::"\n' > ../build/n2t
chmod +x ../build/n2t
echo "$2" > ../build/target
touch ../build/n2t-term
chmod +x ../build/n2t-term
if [ "$2" = programs ]; then
    mkdir ../build/plugins
    touch ../build/plugins/wl.n2t.json
    for helper in n2t-gui n2t-connect n2t-wl plugins/n2t-wl; do
        [ "$helper" = "${OMIT:-}" ] || cp ../build/n2t "../build/$helper"
    done
fi
if [ -z "${INCOMPLETE:-}" ]; then touch ../build/n2t_config.lua; fi
EOF
chmod +x "$root/bin/make"
ln -s make "$root/bin/gmake"
printf '#!/bin/sh\nexit 1\n' > "$root/bin/git"
chmod +x "$root/bin/git"
export HOME=$root PATH="$root/bin:$PATH" PKG_CONFIG=true XDG_CACHE_HOME="$root/cache"
launcher=$root/pkg/n2t
cd "$root/a"
export GHOSTTY=vt
[[ $("$launcher") == "$root/a/vt" ]]
GHOSTTY=../b/vt FAIL=1 "$launcher" && exit 1
[[ $? == 42 ]]
[[ $(FAIL=1 "$launcher") == "$root/a/vt" ]]
cd "$root/b"
[[ $("$launcher") == "$root/b/vt" ]]
[[ $(FAIL=1 GHOSTTY="$root/b/vt" "$launcher") == "$root/b/vt" ]]
echo 'PASS failed replacement and relative Ghostty prefixes'

(
    umask 0002
    shopt -s nullglob
    headless=("$root"/cache/n2t/*-term-*)
    [[ ${#headless[@]} == 0 ]]
    [[ $("$launcher" --headless mask) == 0002 ]]
    headless=("$root"/cache/n2t/*-term-*/build/target)
    [[ ${#headless[@]} == 1 && $(<"${headless[0]}") == term ]]
    [[ $(FAIL=1 "$launcher" --headless mask) == 0002 ]]
    for helper in "${headless[0]%/*}"/{n2t-gui,n2t-connect}; do
        ln -s n2t-term "$helper"
        if FAIL=1 "$launcher" --headless mask 2>"$root/error"; then exit 1; fi
        grep -Fq 'linked cache entry' "$root/error"
        unlink "$helper"
    done
)
echo 'PASS separate headless key and restored umask on cold and warm starts'

export XDG_CACHE_HOME=$root/cold
for helper in n2t-connect plugins/n2t-wl; do
    if OMIT="$helper" "$launcher" 2>"$root/error"; then exit 1; fi
    grep -q 'incomplete source build' "$root/error"
done
if INCOMPLETE=1 "$launcher" 2>"$root/error"; then exit 1; fi
grep -q 'incomplete source build' "$root/error"
[[ -z $(find "$root/cold/n2t" -mindepth 1 -print -quit) ]]
echo 'PASS incomplete builds are discarded before publication'
RACE=1 "$launcher" > "$root/out1" &
first=$!
RACE=2 "$launcher" > "$root/out2" &
second=$!
wait "$first"
wait "$second"
[[ $(<"$root/out1") == "$root/b/vt" && $(<"$root/out2") == "$root/b/vt" ]]
[[ $(find "$root/cold" -name .built | wc -l) == 1 ]]
echo 'PASS concurrent source builds'

builds=("$root"/cold/n2t/*/build)
build=${builds[0]}
[[ $(<"$build/compiled-path") == "$(cd "$build" && pwd -P)" ]]
echo 'PASS published CLI retains its compiled plugin root'

reject_cache() {
    if FAIL=1 "$launcher" 2>"$root/error"; then exit 1; fi
    grep -Fq "$1" "$root/error"
}
published=${build%/build}
physical=$(cd "$published" && pwd -P)
[[ -L $published && $physical == "$root/cold/n2t/.source."*/"${published##*/}" ]]
for path in "$root/cold" "$root/cold/n2t" "${physical%/*}" "$physical" "$build" \
            "$physical/.built" "$build"/{n2t,n2t_config.lua,n2t-term,n2t-gui,n2t-connect,n2t-wl,plugins,plugins/n2t-wl,plugins/wl.n2t.json} \
            "$root/b/versions" "$root/b/vt/lib/libghostty-vt.so"; do
    chmod g+w "$path"
    reject_cache 'writable cache'
    chmod g-w "$path"
done
chmod 1720 "$root/b/vt/lib"
reject_cache 'writable cache directory'
chmod 700 "$root/b/vt/lib"
for path in "$build"/{n2t_config.lua,n2t-term,n2t-gui,n2t-connect,n2t-wl,plugins,plugins/n2t-wl,plugins/wl.n2t.json}; do
    mv "$path" "$path.saved"
    if FAIL=1 "$launcher"; then exit 1; fi
    ln -s missing "$path"
    reject_cache 'linked cache entry'
    unlink "$path"
    ln -s "$path.saved" "$path"
    reject_cache 'linked cache entry'
    unlink "$path"
    mv "$path.saved" "$path"
done
for path in "$build"/{n2t-connect,plugins/n2t-wl}; do
    chmod -x "$path"
    if FAIL=1 "$launcher"; then exit 1; fi
    chmod +x "$path"
done
[[ $(FAIL=1 "$launcher") == "$root/b/vt" ]]
echo 'PASS source cache rejects writable ancestors, build files and libraries'

export REAL_STAT=$(command -v stat)
unset GNU_STAT
if "$REAL_STAT" -c '%u:%a' "$root" >/dev/null 2>&1; then export GNU_STAT=1; fi
cat > "$root/bin/stat" <<'EOF'
#!/bin/sh
case ${METADATA:-} in
    owner) echo 9999999999:700 ;;
    mode) echo 0:invalid ;;
    error) exit 1 ;;
    bsd)
        if [ "$1" = -L ]; then follow=-L; shift; fi
        [ "$1" = -f ] && [ "$2" = '%u:%Lp' ] || exit 1
        if [ -z "${GNU_STAT:-}" ]; then exec "$REAL_STAT" ${follow:-} "$@"; fi
        exec "$REAL_STAT" ${follow:-} -c '%u:%a' "$3" ;;
    *) exec "$REAL_STAT" "$@" ;;
esac
EOF
chmod +x "$root/bin/stat"
METADATA=owner reject_cache 'unsafe cache owner'
METADATA=mode reject_cache 'invalid cache permissions'
METADATA=error reject_cache 'cannot inspect'
printf '#!/bin/sh\necho FreeBSD\n' > "$root/bin/uname"
chmod +x "$root/bin/uname"
[[ $(METADATA=bsd FAIL=1 "$launcher") == "$root/b/vt" ]]
rm "$root/bin/stat" "$root/bin/uname"
echo 'PASS source cache metadata errors and BSD stat arguments'

mv "$published" "$root/saved"
ln -s "$physical" "$published"
reject_cache 'invalid source cache link'
unlink "$published"
mv "$root/saved" "$published"
mv "$physical" "$physical.old"
[[ $("$launcher") == "$root/b/vt" ]]
[[ -d $physical.old ]]
echo 'PASS invalid publication rejected and broken link repaired'

rm "$build/n2t"
[[ $("$launcher") == "$root/b/vt" ]]
[[ $(FAIL=1 "$launcher") == "$root/b/vt" ]]
echo 'PASS repair of missing cached executable'

chmod g+w "$root/a/vt/include/ghostty/vt.h"
GHOSTTY="$root/a/vt" reject_cache 'writable cache'
unset GHOSTTY
cat > "$root/bin/cc" <<'EOF'
#!/bin/sh
include=${1#-I}
[ ! -e "$include/stdio.h" ] && [ ! -e "$include/../lib/libpng.so" ] || exit 1
readlink "$include/ghostty/vt.h" >> "$HOME/probes"
while [ "$1" != -o ]; do shift; done
printf '#!/bin/sh\necho 1.1.1\n' > "$2"
chmod +x "$2"
EOF
chmod +x "$root/bin/cc"
export CC=cc
touch "$root/b/vt/include/stdio.h" "$root/b/vt/lib/libpng.so"
chmod g+w "$root/b/vt/include/stdio.h" "$root/b/vt/lib/libpng.so"
cat > "$root/bin/pkg-config" <<'EOF'
#!/bin/sh
case "$1" in --variable=prefix) echo "$HOME/${FALLBACK:-b}/vt" ;; esac
EOF
chmod +x "$root/bin/pkg-config"
[[ $(PKG_CONFIG=pkg-config PREFIX="$root/a/vt" "$launcher") == "$root/b/vt" ]]
[[ $(<"$root/probes") == "$root/b/vt/include/ghostty/vt.h" ]]
chmod g-w "$root/a/vt/include/ghostty/vt.h"
echo 'PASS unsafe headers rejected before probing or building'
: > "$root/probes"
chmod g+w "$root/b/versions"
[[ $(XDG_CACHE_HOME="$root/skip-lib" PKG_CONFIG=pkg-config FALLBACK=a PREFIX="$root/b/vt" "$launcher") == "$root/a/vt" ]]
[[ $(<"$root/probes") == "$root/a/vt/include/ghostty/vt.h" ]]
chmod g-w "$root/b/versions"
echo 'PASS unsafe library targets skipped before probing'
export XDG_CACHE_HOME=$root/auto
[[ $(PREFIX="$root/a/vt" "$launcher") == "$root/a/vt" ]]
rm "$root/a/vt/lib/libghostty-vt.so"
[[ $(PREFIX="$root/b/vt" "$launcher") == "$root/b/vt" ]]
echo 'PASS replacement of missing auto-detected Ghostty library'
