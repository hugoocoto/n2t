#!/bin/sh
set -eu
gen=${1:-tools/n2t-gen}
dir=$(mktemp -d)
trap 'rm -rf -- "$dir"' EXIT
for lang in c lua zig; do
    "$gen" --lang "$lang" protocol/n2t.json --check
    "$gen" --lang "$lang" protocol/n2t.json --out "$dir"
    "$gen" --lang "$lang" protocol/n2t.json --check --out "$dir"
done
printf 'stale\n' >> "$dir/n2t_proto.h"
if "$gen" --check protocol/n2t.json --out "$dir" 2>"$dir/error"; then exit 1; fi
grep -q 'missing or stale' "$dir/error"
for change in '.header[0][1]="u8"' '.groups.control[0].opcode="0x0002"' \
    '.groups.control[0].opcode="0x10000000000000001"' \
    '.draw_commands[0].opcode="0X00010000"' \
    '.records.header=[]' '.enums.client_role.PLUGIN=256' '.records.cell[0][2]="missing"' \
    '.records.cell[0][0]="row"' '.max_payload_len=12' '.magic="bad"'; do
    jq "$change" protocol/n2t.json > "$dir/bad.json"
    status=0
    "$gen" "$dir/bad.json" 2>"$dir/error" || status=$?
    if [ "$status" -ne 2 ] || ! grep -q '^n2t-gen: ' "$dir/error"; then
        echo "expected schema validation error for $change, got status $status" >&2
        cat "$dir/error" >&2
        exit 1
    fi
done
jq '.records.test_item=[["item_id","u32"]]' protocol/n2t.json > "$dir/custom.json"
"$gen" "$dir/custom.json"
grep -q n2t_encode_test_item "$dir/n2t_proto.c"
jq '.groups.control += [{"name":"END","opcode":"010","target":"global","fields":[["value","u8"]]}]
    | .draw_commands[0].opcode="018"
    | .groups.control[0].opcode="0x00000001"
    | .enums["local"]={"VALUE":1}' protocol/n2t.json > "$dir/opcodes.json"
for lang in c lua zig; do
    "$gen" --lang "$lang" "$dir/opcodes.json"
done
grep -q 'N2T_OP_END = 10,' "$dir/n2t_proto.h"
grep -q 'N2T_DRAW_FILL_RECT = 18,' "$dir/n2t_proto.h"
grep -q 'END = 10,' "$dir/n2t_proto.zig"
grep -q 'FILL_RECT = 18,' "$dir/n2t_proto.zig"
lua - "$dir/n2t_proto.lua" <<'LUA'
local p=dofile(arg[1])
assert(p.opcode.END==10 and p.draw_opcode.FILL_RECT==18)
assert(p["local"].VALUE==1 and p.opcode.HELLO==1)
assert(p.unpack("end",p.pack("end",42)).value==42)
LUA
echo 'Generator output, schema changes and invalid schemas passed'
