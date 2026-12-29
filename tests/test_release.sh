#!/usr/bin/env bash
# Run the workflow shell bodies offline with local release and history fixtures.
set -euo pipefail
workflow=$(cd "$(dirname "$0")/.." && pwd)/.github/workflows/release.yml
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
cd "$work"
step() {
    awk -v id="$1" '
        $0 == "        id: " id { found = 1 }
        found && /        run: \|/ { body = 1; next }
        body && /^ *[^ ]/ && !/^          / { exit }
        body { print substr($0, 11) }' "$workflow"
}
step nightly > nightly.sh
step version > version.sh
step complete > complete.sh
GITHUB_SHA=$(printf 'a%.0s' {1..40})
prior=$(printf 'b%.0s' {1..40})
GITHUB_REPOSITORY=fixture/repo GITHUB_RUN_ID=7 GITHUB_API_URL=offline GH_TOKEN=
GITHUB_OUTPUT=$work/output RUNNER_TEMP=$work N2T_BINARY_DIR=$work
archives=(n2t-{,runtime-}linux-{x86_64,aarch64}-{gnu,musl}.tar.gz)
published=(n2t-source.zip{,.sha256} n2t{,.sha256})
expected=()
for file in "${archives[@]}"; do
    echo "$file" > "$file"
    hash=$(sha256sum < "$file")
    expected+=("${file%.tar.gz}-${hash%% *}.tar.gz")
done
[[ ${#expected[@]} == 8 ]]
for file in "${published[@]}"; do echo "$file" > "$file"; done
mkdir remote
listing() {
    local f hash
    for f in "$@"; do
        hash=$(sha256sum < "$f")
        printf '%s\tsha256:%s\n' "${f##*/}" "${hash%% *}"
    done | jq -Rn '[inputs | split("\t") | {name:.[0], state:"uploaded", digest:.[1]}]'
}
nightly() {
    listing remote/* | jq '{tag_name:"nightly", assets:.}'
}
curl() {
    if [[ -f stable ]]; then
        nightly > "$RUNNER_TEMP/nightly.json"
        echo 200
    else
        echo 404
    fi
}
gh() {
    case "$*" in
        *git/ref/heads/main*) if [[ -f created && ! -f stable ]]; then echo "$prior"; else echo "$GITHUB_SHA"; fi ;;
        *git/matching-refs*) echo '[]' ;;
        "release create nightly "*)
            printf '%s\n' "$@" > created
            for f in "${expected[@]}"; do
                grep -Fxq "$work/nightly/$f" created
                cp "nightly/$f" remote/
            done ;;
        "release download nightly --pattern n2t --output "*) cp remote/n2t "${!#}" ;;
        "release delete-asset nightly "*)
            [[ $4 == "$stale" ]] || exit 1
            rm "remote/$4" ;;
        "release upload nightly --clobber "*)
            shift 4
            for f in "$@"; do
                if [[ $f != *.tar.gz ]]; then
                    [[ -f verified ]] || exit 1
                    echo "$f" >> promoted
                fi
                cp "$f" remote/
            done ;;
        *releases/tags/nightly)
            if [[ -f stable ]]; then
                for i in "${!archives[@]}"; do cmp "${archives[i]}" "remote/${expected[i]}" || exit 1; done
                touch verified
            fi
            if [[ -f corrupt ]]; then
                nightly | jq --arg name "${expected[0]}" '(.assets[] | select(.name == $name)).digest = "wrong"'
            else
                nightly
            fi ;;
        "api --method PATCH "*git/refs/tags/nightly*) touch patched ;;
        "release edit nightly "*) test -f patched ;;
        *releases/tags/v1.0.0)
            jq -n --arg date "$publication" '{id:42, tag_name:"v1.0.0", draft:false, published_at:$date, assets:[]}' ;;
        *actions/runs/7/jobs*)
            echo '{"jobs":[{"steps":[{"name":"Run Release Please","started_at":"2026-01-02T00:00:00Z",
                "completed_at":"2026-01-02T00:01:00Z","conclusion":"failure"}]}]}' ;;
        *) exit 1 ;;
    esac
}
(source nightly.sh)
for file in "${published[@]}"; do grep -Fxq "$file" created; done
[[ ! -s $GITHUB_OUTPUT ]]

# Keep the previous launcher usable until the staged archives verify.
touch stable
mv nightly initial
old_hash=$(printf 'b%.0s' {1..64})
referenced=n2t-linux-x86_64-gnu-$old_hash.tar.gz
stale=n2t-runtime-linux-aarch64-musl-$(printf 'c%.0s' {1..64}).tar.gz
echo "$old_hash" > remote/n2t
touch "remote/$referenced" "remote/$stale"
for f in "${expected[@]:1}"; do rm "remote/$f"; done
touch corrupt
set +e
(set -e; source nightly.sh)
status=$?
set -e
[[ $status != 0 && -f verified && ! -e promoted && ! -e patched ]]
mv nightly interrupted
rm verified corrupt
touch "remote/$stale"
rm "remote/${expected[1]}"
(source nightly.sh)
[[ -f remote/$referenced && ! -e remote/$stale && -f patched ]]
for file in "${published[@]}"; do
    grep -Fxq "$file" promoted
    cmp "$file" "remote/$file"
done
grep -Fxq 'current=true' "$GITHUB_OUTPUT"
: > "$GITHUB_OUTPUT"

echo '{".":"1.0.0"}' > .release-please-manifest.json
git() {
    case "$*" in
        *ls-remote*) printf '%s\trefs/tags/v1.0.0\n' "$prior" ;;
        rev-list*) echo "$merge" ;;
        show*) cat .release-please-manifest.json ;;
        *) exit 1 ;;
    esac
}
CREATED=false merge=$prior publication=2026-01-01T00:00:30Z
(source version.sh)
[[ ! -s $GITHUB_OUTPUT ]]
publication=2026-01-02T00:00:30Z merge=$GITHUB_SHA
(source version.sh)
[[ ! -s $GITHUB_OUTPUT ]]
merge=$prior
(source version.sh)
grep -Fxq "commit=$prior" "$GITHUB_OUTPUT"
grep -Fxq 'release_id=42' "$GITHUB_OUTPUT"

BUILD_SHA=$prior VERSION_TAG=v1.0.0 RELEASE_ID=42 TAG_OBJECT=$prior
git() { [[ $* == 'rev-parse HEAD' ]] && echo "$BUILD_SHA"; }
listing "${archives[@]}" "${published[@]}" |
    jq '{id:42, tag_name:"v1.0.0", draft:false, assets:.}' > complete.json
jq '(.assets[] | select(.name == "n2t")) |= {name, state:"starter", size:0, id:73}' complete.json > starter
gh() {
    case "$*" in
        *releases/tags/v1.0.0) cat release.json ;;
        *git/ref/tags/v1.0.0*)
            if [[ -f moved && -f checked ]]; then echo "$GITHUB_SHA"; else echo "$prior"; fi
            touch checked ;;
        "api --method DELETE repos/fixture/repo/releases/assets/73") echo delete >> actions ;;
        *) exit 1 ;;
    esac
}
curl() {
    [[ $* == *"--request POST --upload-file n2t https://uploads.github.com/repos/fixture/repo/releases/42/assets?name=n2t" ]]
    echo upload >> actions
    cp complete.json release.json
}
for change in '(.assets[] | select(.id == 73)).size = 1' \
              '.assets += [.assets[] | select(.id == 73)]' \
              '(.assets[] | select(.id == 73)).state = "uploaded"' '.'; do
    jq "$change" starter > release.json
    if [[ $change == . ]]; then touch moved; fi
    rm -f checked
    set +e
    (set -e; source complete.sh) 2> rejected
    status=$?
    set -e
    [[ $status != 0 && ! -e actions ]]
done
rm moved
(source complete.sh)
[[ $(<actions) == $'delete\nupload' ]]
