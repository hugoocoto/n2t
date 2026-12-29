#!/usr/bin/env bash
# Run from the candidate root. Only the result directory goes to stdout.
set -euo pipefail
export LC_ALL=C
if (( $# > 1 )); then
    echo "usage: bash tools/bench/build-pair.sh [PATCH_INPUT_ROOT]" >&2
    exit 2
fi
bench=$(mktemp -d /tmp/n2t-baseline.XXXXXX)
echo "Benchmark workspace: $bench" >&2

with_sources() (
    cd -- "$1"
    shift
    "$@" server/*.[ch] libn2t/*.[ch] protocol/*.[ch] thirdparty/{conf,flag}.h
)

snapshot() {
    mkdir "$2"
    with_sources "$1" cp --parents -t "$2"
}

here=$(dirname -- "$0")
base=$bench/baseline-src
new=$bench/new-src
snapshot "${1:-.}" "$base"
if ! patch --batch --forward --fuzz=0 -p1 -d "$base" < "$here/baseline.patch" >&2; then
    echo "Cannot reconstruct baseline. Pass a clean source tree matching baseline.patch." >&2
    exit 1
fi

# A clean patch can still carry through unrelated edits or new compilation units.
with_sources "$base" sha256sum > "$bench/base.sha256"
expected=1d3fef69f8ffdb639b8b986700b6d3de7ddd26d30edfdeb03988329420df7626
actual=$(sha256sum "$bench/base.sha256")
if [[ ${actual%% *} != "$expected" ]]; then
    echo "Baseline sources differ after patching. Check $bench/base.sha256 and use a clean tree matching baseline.patch." >&2
    exit 1
fi

snapshot . "$new"
with_sources "$new" sha256sum > "$bench/new.sha256"
cp "$here"/pipe-server.{c,mk} "$bench/"
cp Makefile "$new/"
cp "$new/Makefile" "$base/"
build_server() {
    make -j4 N2T_SERVER_ONLY=1 -C "$1" -f Makefile -f ../pipe-server.mk BUILD_DIR="$2" \
        CFLAGS="-O2 -g -fdebug-prefix-map=$1=." "$2/n2t-server" "$2/pipe-server" >&2
}
build_server "$base" "$bench/base"
build_server "$new" "$bench/new"
printf '%s\n' "$bench"
