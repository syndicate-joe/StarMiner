# Test kit

This folder contains the software tests of the branch `601a-local`; the [readme](../readme.md) describes the firmware. The tests run on a computer and need no device.

| Folder | What it checks | What it needs | Time |
|---|---|---|---|
| `host/` | the request rules in `main/request_guard.h`, 215 cases | GCC or Clang | seconds |
| `emulator/` | the unit tests of `test-ci/` (Stratum and ASIC components) in the ESP32-S3 emulator | ESP-IDF v5.5.2 with QEMU | about 2 minutes |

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

The workflow file `.github/workflows/software-tests.yml` runs both programs on GitHub.
