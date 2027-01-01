#!/usr/bin/env bash
# Exercise the publisher against a local curl replacement only.
set -euo pipefail
unset PLAY_ACCESS_TOKEN PLAY_INTERNAL_TRACK
publisher=$(cd "$(dirname "$0")/.." && pwd)/.github/publish-android.sh
work=$(mktemp -d)
trap 'rm -rf -- "$work"' EXIT
cd "$work"
echo fixture > 'signed bundle.aab'
digest=$(sha256sum < 'signed bundle.aab')
export digest=${digest%% *} scenario
cat > curl <<'MOCK'
#!/usr/bin/env bash
set -euo pipefail
trap 'echo unexpected >> events' ERR
: "${scenario:?}" "${digest:?}"
[[ $* != *mock-secret* && ! -v PLAY_ACCESS_TOKEN ]]
[[ $(cat) == 'Authorization: Bearer mock-secret' ]]
[[ ${*:1:6} == '--disable --globoff --silent --max-time 300 --request' ]]
method=$7 file=${11} url=${!#}
[[ ${*:8:6} == "--header @- --output $file --write-out %{http_code}" ]]
shift 13
host=https://androidpublisher.googleapis.com
path=/androidpublisher/v3/applications/org.n2t.android/edits
edit=$host$path/123
track=internal
if [[ $scenario == qa ]]; then track=qa; fi
reply() {
    echo "$1" >> events
    echo "$2" > "$file"
    echo "${3:-200}"
}
case "$method $url" in
    "POST $host$path")
        [[ $* == "--json {} $url" ]]
        case $scenario in
            auth) reply insert '{"error":"mock-secret"}' 401 ;;
            bad-id) reply insert '{"id":"../production"}' ;;
            *) reply insert '{"id":"123"}' ;;
        esac ;;
    "GET $edit/tracks")
        case $scenario in
            unknown) reply tracks '{"tracks":[{"track":"production"},{"track":"wear:qa"}]}' ;;
            bootstrap) reply tracks '{"tracks":[{"track":"mock-secret","releases":[{"versionCodes":["99"]}]},{"track":"qa","releases":[{"name":"mock-secret","versionCodes":["12","mock-secret","34\\n"]}]},{"track":"internal","releases":[{"versionCodes":[40,"41"]}]}]}' ;;
            both|qa) reply tracks '{"tracks":[{"track":"qa"},{"track":"internal"}]}' ;;
            duplicate-track) reply tracks '{"tracks":[{"track":"internal"},{"track":"internal"},{"track":"qa"}]}' ;;
            bad-list) reply tracks '{"tracks":{"wrong":{"track":"internal"}}}' ;;
            qa-only) reply tracks '{"tracks":[{"track":"qa"}]}' ;;
            stale-track) reply tracks '{"tracks":[{"track":"internal"},{"track":"beta","releases":[{"status":"draft","versionCodes":["1","100"]}]}]}' ;;
            current|conflict|superseded) reply tracks '{"tracks":[{"track":"internal","releases":[{"status":"completed","versionCodes":["42"]}]}]}' ;;
            *) reply tracks '{"tracks":[{"track":"production","releases":[{"versionCodes":["9"]}]},{"track":"internal"}]}' ;;
        esac ;;
    "GET $edit/bundles")
        case $scenario in
            stale-bundle) reply bundles '{"bundles":[{"versionCode":43}]}' ;;
            current|duplicate|superseded) reply bundles '{"bundles":[{"versionCode":42,"sha256":"'"$digest"'"}]}' ;;
            conflict) reply bundles '{"bundles":[{"versionCode":42,"sha256":"wrong"}]}' ;;
            *) reply bundles '{}' ;;
        esac ;;
    "GET $edit/apks")
        case $scenario in
            stale-apk|superseded) reply apks '{"apks":[{"versionCode":99}]}' ;;
            duplicate-apk) reply apks '{"apks":[{"versionCode":42}]}' ;;
            malformed) reply apks '{"apks":[{"versionCode":"bad"}]}' ;;
            denied) reply apks '{}' 403 ;;
            *) reply apks '{"apks":[]}' ;;
        esac ;;
    "POST $host/upload$path/123/bundles?uploadType=media")
        [[ $1 == --header && $2 == 'Content-Type: application/octet-stream' &&
           $3 == --upload-file && $4 == 'signed bundle.aab' && $# == 5 ]]
        case $scenario in
            upload-error) reply upload '{}' 409 ;;
            wrong-code) reply upload '{"versionCode":41,"sha256":"'"$digest"'"}' ;;
            wrong-hash) reply upload '{"versionCode":42,"sha256":"bad"}' ;;
            *) reply upload '{"versionCode":42,"sha256":"'"$digest"'"}' ;;
        esac ;;
    "PUT $edit/tracks/$track")
        [[ $1 == --json && $# == 3 ]]
        jq -e --arg track "$track" '. == {track:$track,releases:[{status:"completed",versionCodes:["42"]}]}' <<< "$2" >/dev/null
        if [[ $scenario == wrong-track ]]; then
            reply update "$(jq '.track="production"' <<< "$2")"
        else
            reply update "$2"
        fi ;;
    "POST $edit:validate")
        if [[ $scenario == invalid ]]; then reply validate '{}' 400; else reply validate '{"id":"123"}'; fi ;;
    "POST $edit:commit?changesInReviewBehavior=ERROR_IF_IN_REVIEW")
        case $scenario in
            commit-error) reply commit '{"error":"mock-secret"}' 500 ;;
            lost) echo commit >> events; exit 28 ;;
            unconfirmed) reply commit '{"id":"456"}' ;;
            *) reply commit '{"id":"123"}' ;;
        esac ;;
    "DELETE $edit") reply discard '' 204 ;;
    *) echo unexpected >> events; exit 1 ;;
esac
MOCK
chmod +x curl
export PATH="$work:$PATH"
check() {
    scenario=$1
    local expected=$2 events=$3 result=ok
    shift 3
    : > events
    bash -x "$publisher" "$@" > output 2>&1 || result=fail
    if [[ $result != "$expected" || $(paste -sd' ' events) != "$events" ]] || grep -q mock-secret output; then
        echo "Failed $scenario ($result, $(paste -sd' ' events))" >&2
        exit 1
    fi
}
args=('signed bundle.aab' 42)
check missing-token fail '' "${args[@]}"
export PLAY_ACCESS_TOKEN=mock-secret
check bootstrap fail 'insert tracks discard' "${args[@]}"
grep -Fxq 'qa 12' output
grep -Fxq 'internal 40 41' output
[[ $(<output) != *99* ]]
PLAY_INTERNAL_TRACK='' check qa-only fail 'insert tracks discard' "${args[@]}"
for track in production QA 'internal ' $'qa\n' 'wear:qa'; do
    PLAY_INTERNAL_TRACK=$track check bad-track fail '' "${args[@]}"
done
export PLAY_INTERNAL_TRACK=internal
check missing-file fail '' missing.aab 42
check extra-track fail '' "${args[@]}" production
for code in 0 01 -1 1.5 invalid 2100000001 18446744073709551617; do
    check bad-version fail '' "${args[0]}" "$code"
done
inventory='insert tracks bundles apks'
publish="$inventory upload update validate commit"
for name in happy both; do check "$name" ok "$publish" "${args[@]}"; done
PLAY_INTERNAL_TRACK=qa check qa ok "$publish" "${args[@]}"
PLAY_INTERNAL_TRACK=qa check internal-only fail 'insert tracks discard' "${args[@]}"
check current ok "$inventory discard" "${args[@]}"
for name in auth bad-id; do check "$name" fail insert "${args[@]}"; done
for name in unknown qa-only duplicate-track bad-list; do check "$name" fail 'insert tracks discard' "${args[@]}"; done
for name in stale-track stale-bundle stale-apk superseded duplicate duplicate-apk conflict malformed denied; do
    check "$name" fail "$inventory discard" "${args[@]}"
done
for name in upload-error wrong-code wrong-hash; do
    check "$name" fail "$inventory upload discard" "${args[@]}"
done
check wrong-track fail "$inventory upload update discard" "${args[@]}"
check invalid fail "$inventory upload update validate discard" "${args[@]}"
for name in commit-error lost unconfirmed; do check "$name" fail "$publish discard" "${args[@]}"; done
echo "Android Play publisher tests passed"
