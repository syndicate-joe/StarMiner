#!/bin/bash
# Builds the whole firmware, starts it in the ESP32-S3 emulator (QEMU) and runs the device tests on it.
#
# The parts that need the board are left out: mining chip, sensors, fan, display and radio. The rest is
# the code of the release build. How this works is explained in firmware/start/emulator_start.c.
#
# Needs an activated ESP-IDF v5.5.2 environment with its emulator (see run.sh), and two things that
# BUILD.md also needs: LVGL 9.3.0 in components/lvgl__lvgl/, and the web interface, built with
#     (cd main/http_server/axe-os && npm ci && npm run build)
# usage: firmware.sh [--stay] [output folder]      the default folder is build/emulator/ in the repository
#     --stay   only starts the firmware, so that you can use its web interface until you press Ctrl+C
#
# Copyright (C) 2026 StarMiner, https://github.com/ustarminer
# Written by SatSmith, https://github.com/satsmith
# SPDX-License-Identifier: GPL-3.0-only
set -euo pipefail
stay=no
if [ "${1:-}" = --stay ]; then stay=yes; shift; fi
here=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
root=$(cd "$here/../.." && pwd)
out=${1:-$root/build/emulator}
mkdir -p "$out"
out=$(cd "$out" && pwd)
web_port=${WEB_PORT:-8080}           # the ports of this computer that lead to the firmware
service_port=${SERVICE_PORT:-10800}

for tool in idf.py esptool.py qemu-system-xtensa; do
    command -v "$tool" >/dev/null || { echo "$tool was not found: activate ESP-IDF first" >&2; exit 2; }
done
[ -f "$root/main/http_server/axe-os/dist/axe-os/version.txt" ] || { echo "The web interface is not built, see the top of this file." >&2; exit 2; }

# ---- build ----------------------------------------------------------------------------------------
# the configuration that package_with_config.sh --debug makes for the board, and the lines for the emulator
cat "$root/sdkconfig" - "$here/firmware/emulator.defaults" > "$out/new.defaults" <<'CONFIG'

CONFIG_BOARD_POWER_INPUT_ADC_DETECT_ENABLED=y
CONFIG
if cmp -s "$out/new.defaults" "$out/sdkconfig.defaults"; then
    rm "$out/new.defaults"
else
    mv "$out/new.defaults" "$out/sdkconfig.defaults"
    rm -f "$out/sdkconfig"
fi
# GITHUB_ACTIONS=true: the web interface is already there, take it as it is
GITHUB_ACTIONS=true idf.py -C "$root" -B "$out/build" -D IDF_TARGET=esp32s3 -D SDKCONFIG="$out/sdkconfig" \
    -D SDKCONFIG_DEFAULTS="$out/sdkconfig.defaults" -D EXTRA_COMPONENT_DIRS="$here/firmware/start" build

# the settings of the board from config-601a.cvs, without the factory self-test, and with an invented network and pool
sed -E -e 's/^(selftest,.*),[^,]*$/\1,0/' -e 's/^(wifissid,.*),[^,]*$/\1,test-network/' -e 's/^(wifipass,.*),[^,]*$/\1,test-password/' \
    -e 's/^(stratumurl,.*),[^,]*$/\1,pool.example.org/' -e 's/^(fbstratumurl,.*),[^,]*$/\1,backup.example.org/' \
    -e 's/^((fb)?stratumpass,.*),[^,]*$/\1,test-pool-password/' "$root/config-601a.cvs" > "$out/settings.csv"
read -r nvs_offset nvs_size < <(sed -nE 's/^nvs,[^,]*,[^,]*, *(0x[0-9a-f]+), *(0x[0-9a-f]+).*/\1 \2/p' "$root/partitions.csv")
python "$IDF_PATH/components/nvs_flash/nvs_partition_generator/nvs_partition_gen.py" generate "$out/settings.csv" "$out/settings.bin" "$nvs_size"

# one image of the whole flash, and the eFuse contents of an ESP32-S3 that the ESP-IDF emulator support uses
size=$(python -c 'import json, sys; print(json.load(open(sys.argv[1]))["flash_settings"]["flash_size"])' "$out/build/flasher_args.json")
(cd "$out/build" && esptool.py --chip esp32s3 merge_bin -o "$out/flash.bin" --fill-flash-size "$size" @flash_args "$nvs_offset" "$out/settings.bin")
python - "$out/efuse.bin" <<'PY'
import os, sys
sys.path.insert(0, os.path.join(os.environ['IDF_PATH'], 'tools'))
from idf_py_actions.qemu_ext import QEMU_TARGETS
open(sys.argv[1], 'wb').write(QEMU_TARGETS['esp32s3'].default_efuse)
PY

# ---- start ----------------------------------------------------------------------------------------
log="$out/serial.log"
: > "$log"
emulator=
stop_firmware() {
    if [ -n "$emulator" ]; then
        kill "$emulator" 2>/dev/null || true
        wait "$emulator" 2>/dev/null || true
        emulator=
    fi
}
trap stop_firmware EXIT

# start_firmware [OPTION...]: starts the emulator, again if it runs already, and waits until the firmware answers.
# restrict=on: the firmware can be reached through the two ports, and has no way out of the emulator.
start_firmware() {
    stop_firmware
    local before second
    before=$(wc -c < "$log")
    qemu-system-xtensa -M esp32s3 -m 8M -nographic "$@" \
        -drive "file=$out/flash.bin,if=mtd,format=raw" \
        -drive "file=$out/efuse.bin,if=none,format=raw,id=efuse" \
        -global driver=nvram.esp32s3.efuse,property=drive,value=efuse \
        -global driver=timer.esp32s3.timg,property=wdt_disable,value=true \
        -global driver=ssi_psram,property=is_octal,value=true \
        -nic "user,model=open_eth,restrict=on,hostfwd=tcp:127.0.0.1:$web_port-:80,hostfwd=tcp:127.0.0.1:$service_port-:10800" \
        -serial mon:stdio < /dev/null >> "$log" 2>&1 &
    emulator=$!
    for ((second = 0; second < 90; second++)); do
        if [ "$(tail -c +$((before + 1)) "$log" | grep -a -c 'emulator: \(connected as\|ready\)')" -ge 2 ]; then return; fi
        kill -0 "$emulator" 2>/dev/null || break
        sleep 1
    done
    tail -n 40 "$log"
    echo "The firmware did not start, see $log" >&2
    exit 1
}

if [ "$stay" = yes ]; then
    start_firmware
    echo "The firmware is running. Its web interface: http://127.0.0.1:$web_port    Stop it with Ctrl+C."
    wait "$emulator"
    exit
fi

# ---- test -----------------------------------------------------------------------------------------
result=0
device_test() { # RESULTS LEVEL...: the device tests, see test-kit/device/
    python "$root/test-kit/device/device_test.py" 127.0.0.1 "${@:2}" --emulator --web-port "$web_port" --service-port "$service_port" \
        --firmware "$out/build/esp-miner.bin" --www "$out/build/www.bin" --output "$out/$1" || result=1
}
start_firmware
device_test results.txt read settings control

# An update changes which parts of the flash are visible in the memory. With a thread for each core, the emulator
# itself can fall over at that moment. So one thread runs both cores in turns here. The price is a less exact clock.
start_firmware -icount auto
device_test results-update.txt update

# a crash is a failure, even when the firmware was back before the next request
if grep -a -E 'Guru Meditation|abort\(\) was called|assert failed|CORRUPT HEAP|stack overflow' "$log"; then
    echo "The firmware crashed, see $log" >&2
    result=1
fi
grep -a 'emulator: \(memory\|stack\)' "$log" | tail -n 3
exit $result
