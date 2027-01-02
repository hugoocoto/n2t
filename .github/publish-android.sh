#!/usr/bin/env bash
# Publish a signed org.n2t.android bundle to internal and closed testing.
set +x
set -euo pipefail
export -n PLAY_ACCESS_TOKEN

fail() { echo "$*" >&2; exit 1; }
[[ ${PLAY_ACCESS_TOKEN:-} =~ ^[a-zA-Z0-9._~+/-]+=*$ ]] || fail "Missing or invalid PLAY_ACCESS_TOKEN"
if [[ $# == 1 && $1 == --discover ]]; then
    discover=true
else
    [[ $# == 2 ]] || fail "Usage: $0 --discover | PATH_TO_SIGNED_AAB VERSION_CODE"
    discover=false
    bundle=$1 code=$2
    [[ -f $bundle && -s $bundle && -r $bundle && $bundle != - ]] || fail "Missing or empty bundle"
    [[ $code =~ ^[1-9][0-9]{0,9}$ && $code -le 2100000000 ]] || fail "Invalid version code"
    internal=${PLAY_INTERNAL_TRACK-} closed=${PLAY_CLOSED_TRACK-}
    [[ -z $internal || $internal == internal || $internal == qa ]] || fail "Invalid PLAY_INTERNAL_TRACK"
    [[ -z $closed || $closed =~ ^[a-zA-Z0-9][a-zA-Z0-9._-]*$ ]] || fail "Invalid PLAY_CLOSED_TRACK"
    case ${closed,,} in
        production|beta|internal) fail "Invalid PLAY_CLOSED_TRACK" ;;
    esac
    [[ -z $closed || ${closed,,} != "$internal" ]] || fail "Play tracks must be distinct"
    digest=$(sha256sum < "$bundle")
    digest=${digest%% *}
fi

host=https://androidpublisher.googleapis.com
path=/androidpublisher/v3/applications/org.n2t.android/edits
work=$(mktemp -d)
edit=
request() {
    local name=$1 method=$2 url=$3 status
    shift 3
    # Keep credentials off argv and ignore curlrc (including redirects and retries).
    status=$(curl --disable --globoff --silent --max-time 300 --request "$method" --header @- \
        --output "$work/$name" --write-out '%{http_code}' "$@" "$url" \
        <<< "Authorization: Bearer $PLAY_ACCESS_TOKEN") || { echo "Play $name failed" >&2; return 1; }
    if [[ $status != 2[0-9][0-9] ]]; then
        echo "Play $name returned HTTP $status" >&2
        if [[ $name == commit ]] && jq -e 'any(.error.details[]?; .reason == "CHANGES_ALREADY_IN_REVIEW")' \
            "$work/$name" >/dev/null 2>&1; then
            echo 'Play already has changes in review. Wait for review to finish before publishing again.' >&2
        fi
        return 1
    fi
    if [[ $method != DELETE ]]; then
        jq -es 'length == 1 and (.[0] | type == "object" and (has("error") | not))' \
            "$work/$name" >/dev/null 2>&1 || fail "Invalid Play $name response"
    fi
}
list_tracks() {
    jq -r '.tracks[] | select(.track | test("\\A[A-Za-z0-9][A-Za-z0-9._:-]*\\z")) |
        .track as $track |
        $track, (.releases | arrays | .[] |
            (.status | select(. == "draft" or . == "inProgress" or . == "halted" or . == "completed")) as $status |
            .versionCodes | arrays | .[] | tostring | select(test("\\A[1-9][0-9]{0,9}\\z")) |
            "  \($status) \(.)")' "$work/tracks" 2>/dev/null || fail "Invalid Play track inventory"
}
cleanup() {
    if [[ -n $edit ]]; then request discard DELETE "$edit" || true; fi
    rm -rf -- "$work"
}
trap cleanup EXIT

request insert POST "$host$path" --json '{}'
id=$(jq -er '.id | strings | select(test("\\A[A-Za-z0-9_-]+\\z"))' "$work/insert") || fail "Invalid edit ID"
edit=$host$path/$id
request tracks GET "$edit/tracks"
jq -e '.tracks | arrays | all(.[]; .track | type == "string" and length > 0)' \
    "$work/tracks" >/dev/null 2>&1 || fail "Invalid Play track inventory"
if $discover; then
    list_tracks
    request discard DELETE "$edit"
    edit=
    exit 0
fi
# An existing identifier does not prove which tester audience it belongs to.
if ! jq -e --arg internal "$internal" --arg closed "$closed" '
    .tracks | map(.track) |
    (map(select(. == $internal)) | length == 1) and (map(select(. == $closed)) | length == 1)' \
    "$work/tracks" >/dev/null 2>&1; then
    echo "Available Play tracks:" >&2
    list_tracks >&2
    fail "Missing or duplicate configured track. Verify PLAY_INTERNAL_TRACK and PLAY_CLOSED_TRACK in Play Console."
fi
request bundles GET "$edit/bundles"
request apks GET "$edit/apks"

state=$(jq -ser --argjson code "$code" --arg internal "$internal" --arg closed "$closed" --arg digest "$digest" '
    def items: if . == null then empty elif type == "array" then .[] else error("Invalid list") end;
    def version: tostring | if test("\\A[1-9][0-9]{0,9}\\z") then tonumber else error("Invalid version") end;
    [.[0].tracks[] | .track as $name | .releases | items |
        {track:$name, status, codes:[.versionCodes | items | version]}] as $releases |
    [.[1].bundles | items | {code:(.versionCode | version), sha256}] as $bundles |
    [.[2].apks | items | .versionCode | version] as $apks |
    [$releases[].codes[], $bundles[].code, $apks[]] | max as $latest |
    if $latest < $code then "new"
    elif $latest > $code then "stale"
    elif ([$releases[] | select(.codes | index($code))] | sort_by(.track)) ==
        ([$internal, $closed] | sort | map({track:.,status:"completed",codes:[$code]}))
        and ([$bundles[] | select(.code == $code) | .sha256] == [$digest])
        and ($apks | index($code) == null) then "current"
    else "duplicate" end' "$work/tracks" "$work/bundles" "$work/apks" 2>/dev/null) || fail "Invalid Play inventory"
case $state in
    current) echo "Version $code already committed to $internal and $closed"; exit 0 ;;
    new) ;;
    *) fail "Refusing $state version code $code" ;;
esac

request upload POST "$host/upload$path/$id/bundles?uploadType=media" \
    --header 'Content-Type: application/octet-stream' --upload-file "$bundle"
jq -e --arg code "$code" --arg digest "$digest" \
    '(.versionCode | tostring) == $code and .sha256 == $digest' "$work/upload" >/dev/null ||
    fail "Uploaded version code or SHA-256 mismatch"

for track in "$internal" "$closed"; do
    release=$(jq -n --arg track "$track" --arg code "$code" \
        '{track:$track, releases:[{status:"completed", versionCodes:[$code]}]}')
    request update PUT "$edit/tracks/$track" --json "$release" ||
        fail "Could not update Play track $track"
    jq -e --argjson expected "$release" \
        '{track, releases:[.releases[] | {status,versionCodes}]} == $expected' "$work/update" >/dev/null 2>&1 ||
        fail "Unexpected Play track or release"
done
request validate POST "$edit:validate"
jq -e --arg id "$id" '.id == $id' "$work/validate" >/dev/null || fail "Unexpected validated edit"
request commit POST "$edit:commit?changesInReviewBehavior=ERROR_IF_IN_REVIEW" ||
    fail "Check Play Console Publishing overview for review, managed publishing, or an uncertain commit before retrying."
jq -e --arg id "$id" '.id == $id' "$work/commit" >/dev/null || fail "Unconfirmed commit"
edit=
echo "Committed version $code to $internal and $closed. Check Play for tester availability."
