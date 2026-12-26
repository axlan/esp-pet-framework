#!/usr/bin/env bash
# Fails if a built project uses more than 85% of a 4 MB board's app slot.
set -euo pipefail
slot=$((0x1e0000))
app=$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))["app"]["file"])' "$1/build/flasher_args.json")
size=$(stat -c %s "$1/build/$app")
echo "$app: $size bytes, $((size * 100 / slot))% of the slot"
[ $((size * 100)) -le $((slot * 85)) ]
