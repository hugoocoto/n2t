#!/usr/bin/env bash
# Publish a signed org.n2t.android bundle to internal testing only.
set +x
set -euo pipefail
export -n PLAY_ACCESS_TOKEN

fail() { echo "$*" >&2; exit 1; }
[[ $# == 2 ]] || fail "Usage: $0 PATH_TO_SIGNED_AAB VERSION_CODE"
bundle=$1 code=$2
[[ -f $bundle && -s $bundle && -r $bundle && $bundle != - ]] || fail "Missing or empty bundle"
[[ $code =~ ^[1-9][0-9]{0,9}$ && $code -le 2100000000 ]] || fail "Invalid version code"
[[ ${PLAY_ACCESS_TOKEN:-} =~ ^[a-zA-Z0-9._~+/-]+=*$ ]] || fail "Missing or invalid PLAY_ACCESS_TOKEN"
track=${PLAY_INTERNAL_TRACK-}
[[ -z $track || $track == internal || $track == qa ]] || fail "Invalid PLAY_INTERNAL_TRACK"
digest=$(sha256sum < "$bundle")
digest=${digest%% *}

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
    [[ $status == 2[0-9][0-9] ]] || { echo "Play $name returned HTTP $status" >&2; return 1; }
    if [[ $method != DELETE ]]; then
        jq -es 'length == 1 and (.[0] | type == "object" and (has("error") | not))' \
            "$work/$name" >/dev/null 2>&1 || fail "Invalid Play $name response"
    fi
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
# A custom closed track can also be named qa. Only the operator can verify the pin.
if [[ -z $track ]]; then
    jq -r '.tracks | arrays | .[] | select(.track == "internal" or .track == "qa") |
        [.track, (.releases | arrays | .[] | .versionCodes | arrays | .[] | tostring |
            select(test("\\A[1-9][0-9]{0,9}\\z")))] | join(" ")' "$work/tracks" 2>/dev/null ||
        fail "Invalid Play tracks"
    fail "Verify the internal release in Play Console and set PLAY_INTERNAL_TRACK"
fi
jq -e --arg track "$track" '.tracks | arrays | map(.track) |
    all(.[]; type == "string" and length > 0) and (map(select(. == $track)) | length == 1)' \
    "$work/tracks" >/dev/null 2>&1 || fail "Missing or duplicate configured track"
request bundles GET "$edit/bundles"
request apks GET "$edit/apks"

state=$(jq -ser --argjson code "$code" --arg track "$track" --arg digest "$digest" '
    def items: if . == null then empty elif type == "array" then .[] else error("Invalid list") end;
    def version: tostring | if test("\\A[1-9][0-9]{0,9}\\z") then tonumber else error("Invalid version") end;
    [.[0].tracks[] | .track as $name | .releases | items |
        {track:$name, status, codes:[.versionCodes | items | version]}] as $releases |
    [.[1].bundles | items | {code:(.versionCode | version), sha256}] as $bundles |
    [.[2].apks | items | .versionCode | version] as $apks |
    [$releases[].codes[], $bundles[].code, $apks[]] | max as $latest |
    if $latest < $code then "new"
    elif $latest > $code then "stale"
    elif ([$releases[] | select(.codes | index($code))] == [{track:$track,status:"completed",codes:[$code]}])
        and ([$bundles[] | select(.code == $code) | .sha256] == [$digest])
        and ($apks | index($code) == null) then "current"
    else "duplicate" end' "$work/tracks" "$work/bundles" "$work/apks" 2>/dev/null) || fail "Invalid Play inventory"
case $state in
    current) echo "Version $code already published to internal testing"; exit 0 ;;
    new) ;;
    *) fail "Refusing $state version code $code" ;;
esac

request upload POST "$host/upload$path/$id/bundles?uploadType=media" \
    --header 'Content-Type: application/octet-stream' --upload-file "$bundle"
jq -e --arg code "$code" --arg digest "$digest" \
    '(.versionCode | tostring) == $code and .sha256 == $digest' "$work/upload" >/dev/null ||
    fail "Uploaded version code or SHA-256 mismatch"

release=$(jq -n --arg track "$track" --arg code "$code" \
    '{track:$track, releases:[{status:"completed", versionCodes:[$code]}]}')
request update PUT "$edit/tracks/$track" --json "$release"
jq -e --argjson expected "$release" \
    '{track, releases:[.releases[] | {status,versionCodes}]} == $expected' "$work/update" >/dev/null 2>&1 ||
    fail "Unexpected Play track or release"
request validate POST "$edit:validate"
jq -e --arg id "$id" '.id == $id' "$work/validate" >/dev/null || fail "Unexpected validated edit"
request commit POST "$edit:commit?changesInReviewBehavior=ERROR_IF_IN_REVIEW"
jq -e --arg id "$id" '.id == $id' "$work/commit" >/dev/null || fail "Unconfirmed commit"
edit=
echo "Published version $code to internal testing"
