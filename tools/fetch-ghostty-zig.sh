#!/usr/bin/env bash
set -euo pipefail

if [[ $# != 1 || $1 != /* ]]; then
    echo "usage: $0 /absolute/path/to/zig" >&2
    exit 2
fi

manifest=thirdparty/ghostty/flatpak/dependencies.yml
# Keep the URL and checksum together within one Zig archive entry.
if ! read -r url sha256 < <(awk '
    function finish() {
        if (archive && arch == "[x86_64]") {
            matches++
            result = url " " sha
        }
    }
    $1 == "-" {
        finish()
        if ($2 == "name:") zig = ($3 == "zig")
        archive = zig && $2 == "type:" && $3 == "archive"
        url = sha = arch = ""
    }
    archive && $1 == "url:"         { url = $2 }
    archive && $1 == "sha256:"      { sha = $2 }
    archive && $1 == "only-arches:" { arch = $2 }
    END { finish(); if (matches == 1) print result }
' "$manifest") ||
    [[ ! $url =~ ^https://ziglang\.org/([a-zA-Z0-9._+-]+/)*zig-x86_64-linux-[a-zA-Z0-9._+-]+\.tar\.xz$ ||
       ! $sha256 =~ ^[[:xdigit:]]{64}$ ]]; then
    echo "Expected one valid x86_64 Linux Zig archive in $manifest" >&2
    exit 1
fi

tmp=$(mktemp -d)
trap 'rm -rf -- "$tmp"' EXIT
cd "$tmp"
# Ignore curlrc so it cannot enable redirects away from ziglang.org.
curl -q -fsS --retry 3 "$url" -o zig.tar.xz
printf '%s  zig.tar.xz\n' "$sha256" | sha256sum -c
mkdir -- "$1"
tar -xJf zig.tar.xz --strip-components=1 -C "$1"
