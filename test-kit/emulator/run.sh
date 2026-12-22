#!/bin/bash
# Builds the unit test application test-ci and runs it in the ESP32-S3 emulator (QEMU).
#
# Needs an activated ESP-IDF v5.5.2 environment and its emulator:
#     python "$IDF_PATH/tools/idf_tools.py" install qemu-xtensa && . "$IDF_PATH/export.sh"
# usage: run.sh [output folder]      the default is build/test-ci/ in the repository
#
# Copyright (C) 2026 StarMiner, https://github.com/ustarminer
# Written by SatSmith, https://github.com/satsmith
# SPDX-License-Identifier: GPL-3.0-only
set -euo pipefail
root=$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)
out=${1:-$root/build/test-ci}
mkdir -p "$out"
out=$(cd "$out" && pwd)
limit=300   # seconds for the emulator

for tool in idf.py esptool.py qemu-system-xtensa; do
    command -v "$tool" >/dev/null || { echo "$tool was not found: activate ESP-IDF first" >&2; exit 2; }
done

GITHUB_ACTIONS=true idf.py -C "$root/test-ci" -B "$out/build" \
    -D IDF_TARGET=esp32s3 -D SDKCONFIG="$out/sdkconfig" build

# one flash image, and the eFuse contents of an ESP32-S3 that the ESP-IDF emulator support uses
size=$(python -c 'import json, sys; print(json.load(open(sys.argv[1]))["flash_settings"]["flash_size"])' "$out/build/flasher_args.json")
(cd "$out/build" && esptool.py --chip esp32s3 merge_bin -o "$out/flash.bin" --fill-flash-size "$size" @flash_args)
python - "$out/efuse.bin" <<'PY'
import os, sys
sys.path.insert(0, os.path.join(os.environ['IDF_PATH'], 'tools'))
from idf_py_actions.qemu_ext import QEMU_TARGETS
open(sys.argv[1], 'wb').write(QEMU_TARGETS['esp32s3'].default_efuse)
PY

log="$out/unit-tests.log"
: > "$log"
qemu-system-xtensa -M esp32s3 -nographic \
    -drive "file=$out/flash.bin,if=mtd,format=raw" \
    -drive "file=$out/efuse.bin,if=none,format=raw,id=efuse" \
    -global driver=nvram.esp32s3.efuse,property=drive,value=efuse \
    -global driver=timer.esp32s3.timg,property=wdt_disable,value=true \
    -serial mon:stdio < /dev/null > "$log" 2>&1 &
emulator=$!
trap 'kill "$emulator" 2>/dev/null || true' EXIT

# the application prints one line per test and a summary, then starts again
summary=''
for ((second = 0; second < limit; second++)); do
    summary=$(tr -d '\r' < "$log" | grep -m 1 -E '^[0-9]+ Tests [0-9]+ Failures [0-9]+ Ignored' || true)
    if [[ -n "$summary" ]] || ! kill -0 "$emulator" 2>/dev/null; then break; fi
    sleep 1
done
tr -d '\r' < "$log" | sed '/^[0-9]* Tests [0-9]* Failures/q' | grep -E ':(PASS|FAIL|IGNORE)' || true
if [[ -z "$summary" ]]; then
    echo "The emulator printed no summary; its output is in $log" >&2
    exit 1
fi
echo "$summary"
[[ "$summary" =~ ^[1-9][0-9]*\ Tests\ 0\ Failures ]]
