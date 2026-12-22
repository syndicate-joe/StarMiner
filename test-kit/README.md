# Test kit

This folder checks that firmware built from the branch `601a-local` behaves as the [readme](../readme.md) describes. It has a software half, which needs no device, and a device half for a 601a board in your own network. The device tests are used in both halves: they also run on the whole firmware in the emulator.

| Folder | What it checks | What it needs | Time |
|---|---|---|---|
| `host/` | the request rules in `main/request_guard.h`, 215 cases | GCC or Clang | seconds |
| `emulator/run.sh` | the unit tests of `test-ci/` (Stratum and ASIC components) in the ESP32-S3 emulator | ESP-IDF v5.5.2 with QEMU | about 2 minutes |
| `emulator/firmware.sh` | the whole firmware in the ESP32-S3 emulator, with 178 checks of the device tests | the same, and the web interface | about 20 minutes |
| `device/` | the running firmware, through its two network services | Python 3.8 or newer, a 601a that is mining | from 2 minutes to about an hour |

## Software tests

```sh
test-kit/host/run.sh
```

This compiles the cases with the address and undefined-behaviour checks of the compiler and runs them. The last line is `checks: 215, failures: 0`.

```sh
python "$IDF_PATH/tools/idf_tools.py" install qemu-xtensa
. "$IDF_PATH/export.sh"
test-kit/emulator/run.sh
```

This builds `test-ci/`, starts it in the emulator and prints one line per test. The last line is `23 Tests 0 Failures 0 Ignored`. The build and the log are in `build/test-ci/`.

### The whole firmware in the emulator

```sh
(cd main/http_server/axe-os && npm ci && npm run build)
test-kit/emulator/firmware.sh
```

This needs LVGL in `components/lvgl__lvgl/`, as in step 3 of [BUILD.md](../BUILD.md). It builds the firmware for the emulator, starts it with invented settings and runs the levels `read`, `settings`, `control` and `update` of the device tests on it. The settings, the web interface, the service on port 10800, restarts, sleep and the installation of an update are all exercised this way, without a board. The tables of results are in `build/emulator/results*.txt`, and `build/emulator/serial.log` has everything that the firmware wrote.

The emulator has the processor, the memory, the flash and a network card of an ESP32-S3. The mining chip, the sensors, the fan, the display and the radio are parts of the board. A check that needs one of them shows `skip` here and belongs to the device tests below.

The firmware does not know that it runs in an emulator. No line of it is changed, and there is no switch in it: the test build adds one component, `emulator/firmware/start/`, which starts the parts of the firmware that work without the board. The top of `emulator_start.c` explains how.

`test-kit/emulator/firmware.sh --stay` only starts the firmware. Its web interface is then at `http://127.0.0.1:8080` on your computer until you press Ctrl+C, which is handy for work on AxeOS.

The workflow file `.github/workflows/software-tests.yml` runs all three programs on GitHub.

## Device tests

The device is set up, connected to your Wi-Fi and mining on its main pool. Its display shows the address.

```sh
python3 test-kit/device/device_test.py 192.168.1.50
```

This runs the level `read`. The other levels are named after the address:

| Level | Groups | What happens on the device | Time |
|---|---|---|---|
| `read` | `web`, `access`, `service`, `limits` | Nothing changes. | 2 minutes |
| `settings` | `settings`, `service-settings`, `access-write`, `identify`, `tuning-rules` | Settings are stored, read back and taken back one by one. Refused values are sent. The display and the LED show the identify signal. | 3 minutes |
| `control` | `restart`, `sleep`, `schedule`, `edges`, `zone`, `fallback`, `codes`, `load` | The device restarts, sleeps, follows a short schedule, and mines on its fallback pool. Mining pauses for a few minutes each time. | 20 minutes |
| `power` | `tuning`, `fan`, `minfan`, `voltage` | The fan runs between 40 % and 100 %, the target temperature moves by 3 or 4 degrees Celsius, the fixed core voltage goes 50 mV down and back. | 20 minutes |
| `update` | `update`, `recovery` | Damaged files are uploaded and refused. Then the firmware and the web files of your build are installed through the web interface. | 10 minutes |

```sh
# several levels, with the table of results in a file
python3 test-kit/device/device_test.py 192.168.1.50 read settings control --output results.txt

# single groups
python3 test-kit/device/device_test.py 192.168.1.50 --group restart --group sleep

# your own build (see BUILD.md for the two files)
python3 test-kit/device/device_test.py 192.168.1.50 update \
    --firmware firmware/release/nofactory/ota/esp-miner.bin --www firmware/release/nofactory/ota/www.bin

# all levels and groups, no device needed
python3 test-kit/device/device_test.py --list
```

Every line starts with `PASS`, `FAIL` or `skip`. `skip` stands for a check whose starting condition the device does not have, for example a schedule group on a device that already has a schedule. The exit code is 0 when no check failed.

### How the settings are put back

- Every level except `read` asks for `yes` before it starts. `--yes` answers this question.
- Before the first change, the kit stores the settings, the time zone and the schedule of the device in `test-kit/device/device-test-settings.json`, readable only by you. Git ignores this file. The file holds the pool addresses and pool users; it holds no password.
- After each group the kit compares all of them and puts back what differs. When the pools or the minimum fan speed were put back, it restarts the device, because the firmware reads them when it starts. A device that is asleep is switched on. The last check of a group shows the result of the group itself, before this comparison.
- When a run is interrupted, the file stays. This command does the same comparison and puts everything back:

  ```sh
  python3 test-kit/device/device_test.py 192.168.1.50 --restore
  ```

- An interrupted `recovery` group can leave the web partition without files. Every page of the device then shows the recovery page, where `www.bin` of your build is uploaded.
- The level `update` leaves your build on the device, in the other firmware slot. A backup of the whole flash, made beforehand with the command in [BUILD.md](../BUILD.md), brings back the earlier firmware.

### What leaves your computer

The kit accepts only an IPv4 address of a private range, or of this computer for a forwarded port, and talks to this address alone. It masks addresses, server names and pool accounts in its table, so that a table can be attached to an issue.

### Requirements of single groups

- `fallback` and `codes` use the main pool and the fallback pool that are set on the device.
- `tuning`, `fan`, `minfan` and `voltage` start from a device with voltage tuning switched on.
- `sleep`, `minfan`, `schedule`, `edges` and `zone` start from a device without a stored schedule.
- `restart` after `service-settings` shows that the stored Wi-Fi password is still the right one.

## Licence

The test kit is part of the firmware and has the same licence, the GNU General Public License v3.0. Copyright (C) 2026 [StarMiner](https://github.com/ustarminer), written by [SatSmith](https://github.com/satsmith).
