# StarMiner 601a firmware, local edition

This branch contains the source code of the StarMiner 601a firmware in its local edition. The local edition is made from the source of StarMiner firmware `V1.0.1-rc.17` and `V1.0.1-rc.10` and runs without the StarMiner cloud service: the device does not register with or log in to a cloud service, and it opens no MQTT session. It is set up and controlled locally: over Bluetooth, the local TCP service on port 10800 and the AxeOS web interface. The source also contains hardware revision detection, the handling of 5 V and 12 V boards, the factory test code and, from `V1.0.1-rc.17`, voltage tuning. The newest tag, `V1.0.1-rc.17-local.2`, adds a set of corrections to the local TCP service, the Bluetooth setup service and the firmware download.

The firmware is a modified version of [ESP-Miner](https://github.com/bitaxeorg/ESP-Miner) by bitaxeorg and is licensed under the GNU General Public License v3.0. StarMiner develops it for the 601a boards. [`NOTICE.md`](./NOTICE.md) gives the upstream commit, the dates of the changes and the list of every changed file. The design files of the boards are in [ustarminer/StarMiner-hardware](https://github.com/ustarminer/StarMiner-hardware).

## You decide what the miner does

The whole source of this firmware is in this repository, and [`BUILD.md`](./BUILD.md) names the libraries that it takes from other projects. So you can check each line of this table.

| | |
|---|---|
| **Your hash power** | The chip works for the pool in the settings. The source holds no fee and no hidden pool: [`main/tasks/stratum_task.c`](./main/tasks/stratum_task.c). The settings start with the default pools of ESP-Miner, so enter your own address before you start. |
| **Your data** | [Network connections](#network-connections) lists every outside connection and what it is for. A saved password shows as `*****`, also to your own programs. |
| **Your control** | No account and no login. Orders come from your own network or from Bluetooth range: [Local TCP service](#local-tcp-service-on-port-10800), [Bluetooth setup service](#bluetooth-setup-service). |
| **Check it yourself** | [`BUILD.md`](./BUILD.md) shows how to build the firmware and install your own build. [Testing](#testing) shows how to repeat the tests. |

## Contents

- [You decide what the miner does](#you-decide-what-the-miner-does)
- [At a glance](#at-a-glance)
- [Versions](#versions)
- [Corrections in V1.0.1-rc.17-local.2](#corrections-in-v101-rc17-local2)
- [Repository layout](#repository-layout)
- [Changes relative to ESP-Miner](#changes-relative-to-esp-miner)
- [Firmware map](#firmware-map)
- [How the parts work together](#how-the-parts-work-together)
- [Start-up sequence](#start-up-sequence)
- [Bluetooth setup service](#bluetooth-setup-service)
- [Local TCP service on port 10800](#local-tcp-service-on-port-10800)
- [Hardware revision detection](#hardware-revision-detection)
- [5 V and 12 V input in one firmware](#5-v-and-12-v-input-in-one-firmware)
- [Voltage tuning and start-up cooling](#voltage-tuning-and-start-up-cooling)
- [Firmware upgrade](#firmware-upgrade)
- [Factory test and device identity](#factory-test-and-device-identity)
- [Network connections](#network-connections)
- [Building and installing](#building-and-installing)
- [Testing](#testing)
- [Checks on the published source](#checks-on-the-published-source)
- [Licence](#licence)

## At a glance

| | |
|---|---|
| Boards | StarMiner 601 (5 V input) and 601a (12 V input): ESP32-S3 module, BM1370 ASIC, TPS546D24A power stage |
| Upstream base | ESP-Miner commit `cebfd1ae` of 2025-12-24 (v2.13.0b1 + 10 commits) |
| Changes relative to upstream | 103 new files, 114 changed files, 11 removed files; more than 49,000 lines added |
| Period of the changes | 2026-01-07 to 2026-11-27 |
| Tool chain | ESP-IDF v5.5.2, LVGL 9.3.0, Node.js 22 for the web interface |
| Flash layout | 16 MB: settings, factory application, web interface, two OTA slots (`partitions.csv`) |
| Interfaces | Bluetooth LE, TCP port 10800, AxeOS and REST API over HTTP, USB serial for the factory protocol |
| Licence | GPL-3.0 |

## Versions

| Tag | Made from firmware | Date of that source | Source commit | Test build |
|---|---|---|---|---|
| `V1.0.1-rc.17-local.2` | `V1.0.1-rc.17`, with corrections | 2026-11-27 | `3611084d` | 2026-12-21, target `601a` |
| `V1.0.1-rc.17-local.1` | `V1.0.1-rc.17` | 2026-11-27 | `3611084d` | 2026-12-21, target `601a` |
| `V1.0.1-rc.10-local.1` | `V1.0.1-rc.10` | 2026-09-14 | `ee00d48f` | 2026-12-21, target `601a` |

Each tag is one commit. `V1.0.1-rc.10-local.1` is a child of the upstream commit `cebfd1ae`, `V1.0.1-rc.17-local.1` is a child of `V1.0.1-rc.10-local.1`, and `V1.0.1-rc.17-local.2` is a child of `V1.0.1-rc.17-local.1`. The two `-local.1` tags hold the source of the firmware versions `V1.0.1-rc.17` and `V1.0.1-rc.10` with the placeholder files in place of the cloud session code. `V1.0.1-rc.17-local.2` adds the corrections of the next section, and the build guide uses this tag. Three commands show all changes:

```sh
git diff cebfd1ae V1.0.1-rc.17-local.2                      # every change relative to ESP-Miner
git diff V1.0.1-rc.10-local.1 V1.0.1-rc.17-local.1          # the development between the two versions
git diff V1.0.1-rc.17-local.1 V1.0.1-rc.17-local.2          # the corrections
```

The second command lists 131 files. The main additions between the two versions are voltage tuning, start-up cooling, the offline ageing service and the batch flashing tool. The third command lists 7 files. The descriptions in this readme follow the newest tag.

## Corrections in V1.0.1-rc.17-local.2

`V1.0.1-rc.17-local.2` changes five source files of `V1.0.1-rc.17-local.1` and adds one: 424 lines added and 22 removed. `NOTICE.md` of the tag lists the same changes.

| Area | File | Change |
|---|---|---|
| Shared checks | `main/request_guard.h` (new) | functions for the private address ranges, the `Origin` and `Host` headers of a request, the time of day, the length of a command frame and the placeholder `*****` |
| Local TCP service | `main/tcp_service/tcp_service.c` | accepts connections from the private address ranges 10.0.0.0/8, 172.16.0.0/12 and 192.168.0.0/16; accepts an HTTP request with an `Origin` header when the origin is a private address, the rule that `is_network_allowed()` in `main/http_server/http_server.c` applies to the AxeOS web interface; accepts an HTTP request with a `Host` header when the header names an IPv4 address or a local name; a request must start within 5 seconds and be complete within 10 seconds |
| Local TCP service | `main/tcp_service/tcp_handler.c`, `main/tcp_service/handler/handler.c` | a reply carries `*****` in place of a stored Wi-Fi or pool password; a client that sends `*****` back keeps the stored value; a GET request reaches the commands that the table `s_handlerList` registers for GET; a schedule is stored when each of its times is a clock time |
| Bluetooth setup service | `main/ble/gatt_service.c` | the length of a command frame is checked before the frame is read; a long write follows the pairing rule of a short write; the station setting carries `*****` in place of the stored Wi-Fi password; the numeric value of a command is read from its first four bytes |
| Firmware upgrade | `main/upgrade/upgrade_transport.c` | a download over HTTPS verifies the host name of the server |

Four points matter for a program that talks to the local TCP service:

1. A password field in a reply holds `*****` when a password is stored, and it is empty when none is stored. To keep the stored password, send `*****` or leave the field out. To change it, send the new value.
2. A request from a web page carries an `Origin` header. The service answers `401 Unauthorized` unless the origin is `http://` followed by a private IPv4 address. A request without this header, such as the request of a native app or a script, is not affected.
3. A `Host` header names the device by an IPv4 address or by a local name. A local name is a name without a dot, or a name that ends in `.local`, `.lan`, `.home`, `.internal`, `.localdomain`, `.localhost` or `.home.arpa`. A request with another name in this header is answered with `401 Unauthorized`; a client that knows the device under such a name uses the IPv4 address. A request without this header is not affected.
4. The read commands that `s_handlerList` in `main/tcp_service/tcp_handler.c` registers for GET accept a GET request. Every other command is sent with POST, and a GET request for it is answered with `405 Method Not Allowed`.

## Repository layout

```
readme.md                  this file
BUILD.md                   how to build and install the firmware
NOTICE.md                  upstream commit, dates of the changes, list of changed files
LICENSE                    text of the GNU General Public License v3.0
.github/workflows/         build and software tests on GitHub
package_with_config.sh     build script: firmware, settings partition, complete image, upgrade package
config-601a.cvs            board settings of the 601a, source of the settings partition
partitions.csv             flash layout
flashing.md                flashing instructions, including the batch flashing tool
main/
    main.c                 start-up sequence
    ble/                   Bluetooth setup service
    tcp_service/           local TCP service on port 10800
    http_server/           REST API server and the AxeOS web interface (axe-os/)
    power/                 power stage control, voltage tuning, start-up cooling
    thermal/               fan and temperature control
    tasks/                 mining, power management and statistics tasks
    upgrade/               firmware upgrade
    factory/               factory test and ageing services
    self_test/             self-test and the factory protocol
    usb_serial_jtag/       USB serial link for the factory protocol
    http_client/           device status report; placeholder for the cloud session
    mqtt/                  placeholder for the MQTT session
    certs/                 certificate files
components/
    asic/                  ASIC drivers
    stratum/               Stratum client
    connect/               Wi-Fi and time
    dns_server/            DNS server for the access point mode
test-kit/                  test programs: request rules, unit tests and firmware in the emulator, device tests
tools/                     batch flashing tool and upstream helper scripts
```

## Changes relative to ESP-Miner

The table counts the files of `V1.0.1-rc.17-local.2` against the upstream commit `cebfd1ae`. The line counts come from `git diff --numstat`.

| Area | Folder | New files | Lines in new files | Changed upstream files | Lines added / removed there |
|---|---|---:|---:|---:|---:|
| Bluetooth setup service | `main/ble/` | 2 | 1,727 | 0 | – |
| Local TCP service (port 10800) | `main/tcp_service/` | 5 | 2,534 | 0 | – |
| Voltage tuning, start-up cooling, power control | `main/power/` | 8 | 2,540 | 10 | +1,339 / −122 |
| Factory test and ageing services | `main/factory/` | 23 | 10,414 | 0 | – |
| Self-test and factory protocol | `main/self_test/` | 4 | 749 | 2 | +857 / −254 |
| USB serial link for the factory protocol | `main/usb_serial_jtag/` | 2 | 218 | 0 | – |
| Firmware upgrade | `main/upgrade/` | 11 | 4,082 | 0 | – |
| AxeOS web interface | `main/http_server/axe-os/` | 12 | 822 | 26 | +1,875 / −209 |
| REST API server | `main/http_server/` | 0 | – | 4 | +3,246 / −142 |
| Device status report, placeholder for the cloud session | `main/http_client/` | 4 | 941 | 0 | – |
| Placeholder for the MQTT session | `main/mqtt/` | 2 | 157 | 0 | – |
| Certificate files | `main/certs/` | 5 | 182 | 0 | – |
| Mining and system tasks | `main/tasks/` | 0 | – | 12 | +1,679 / −155 |
| Fan and temperature control | `main/thermal/` | 0 | – | 4 | +353 / −20 |
| BAP accessory port | `main/bap/` | 0 | – | 3 | +47 / −37 |
| Start-up, settings, screen, network monitor, device identity | `main/` | 18 | 4,169 | 20 | +4,399 / −259 |
| ASIC drivers | `components/asic/` | 0 | – | 15 | +461 / −53 |
| Stratum client | `components/stratum/` | 0 | – | 5 | +193 / −36 |
| Wi-Fi and time | `components/connect/` | 0 | – | 2 | +763 / −38 |
| Tools | `tools/` | 1 | 1,005 | 0 | – |
| Top folder: build scripts, board settings, notices | top folder | 6 | 4,963 | 11 | +107 / −14 |
| **Total** | | **103** | **34,503** | **114** | **+15,319 / −1,339** |

Ten upstream files are not in this branch: seven CI workflow files in `.github/workflows/`, `doc/unit_testing.md`, and the GitHub update service of AxeOS with its test file.

## Firmware map

| Question | Where to look | What is there |
|---|---|---|
| How is the device set up over Bluetooth? | `main/ble/gatt_service.c` | GATT server with three services; a command characteristic for Wi-Fi settings, time, reboot and restore |
| What listens on TCP port 10800? | `main/tcp_service/tcp_service.c`, `tcp_handler.c`, `handler/handler.c` | listener, request parser with the command table, command handlers |
| How does the firmware identify the board revision? | `main/device_config.c`, `main/adc.c` | reads a resistor divider on GPIO6 and reports an ID such as `601a-2` |
| How does one firmware serve 5 V and 12 V boards? | `main/device_config.c`, `main/power/vcore.c` | the detected revision selects the board family and the input limits of the power stage |
| In which order does the firmware start? | `main/main.c` | `app_main()` and `runtime_start()` |
| How is the core voltage tuned? | `main/power/voltage_tuning.c`, `voltage_tuning_search.h`, `voltage_tuning_config.c` | tuning task, search steps, settings |
| What happens before the ASIC starts? | `main/power/startup_cooling.c` | cooling phase and start-up status |
| How does an upgrade work? | `main/upgrade/` | upgrade manager, bundle format, download with MD5 check |
| How is the board tested in production? | `main/self_test/`, `main/factory/`, `main/usb_serial_jtag/` | self-test, factory protocol over USB serial, final test and ageing |
| Where do the serial number and the device ID come from? | `main/sn_efuse.c`, `main/duid.c` | serial number in eFuse, device ID built from it |
| Which servers does the device contact? | `main/network_monitor.c`, `main/network_probe.c`, `components/connect/connect.c` | see [Network connections](#network-connections) |
| Which error codes does the device show? | `main/runtime_error.c`, `main/runtime_error_display.h` | runtime error task and the display table |
| How is the firmware built and packed? | `package_with_config.sh`, `merge_bin.sh`, `BUILD.md` | build options, settings partition, complete image |

## How the parts work together

```mermaid
flowchart TD
    APP["Phone app"] -->|"Bluetooth LE"| BLE["Bluetooth setup service<br/>main/ble"]
    APP -->|"TCP port 10800"| TCP["Local TCP service<br/>main/tcp_service"]
    WEB["Web browser"] -->|"HTTP"| AXE["AxeOS and REST API<br/>main/http_server"]
    TOOL["Factory test tool"] -->|"USB serial"| FAC["Factory protocol<br/>main/self_test, main/factory"]
    BLE --> CFG["Settings and state<br/>main/nvs_config.c, main/global_state.h"]
    TCP --> CFG
    AXE --> CFG
    FAC --> CFG
    CFG --> TASKS["Mining and power management tasks<br/>main/tasks"]
    TASKS -->|"Stratum"| POOL["Mining pool"]
    TASKS -->|"jobs and results"| DRV["ASIC driver<br/>components/asic"]
    TASKS --> PWR["Power stage, voltage tuning, fan<br/>main/power, main/thermal"]
    DRV --> CHIP["BM1370 ASIC"]
    PWR -->|"core voltage"| CHIP
```

## Start-up sequence

The order is taken from `app_main()` and `runtime_start()` in `main/main.c`. The diagram shows normal operation.

```mermaid
flowchart TD
    S1["app_main: I2C, ADC, settings in NVS, serial number check"] --> S2["device_config_init: board settings, hardware revision, board family"]
    S2 --> S3["Screen, boot peripherals, factory protocol on USB serial"]
    S3 --> S4["self_test: production test, final test or normal operation"]
    S4 --> S5["runtime_start: Wi-Fi (access point and station), Bluetooth setup service"]
    S5 --> S6["Power management task, runtime error task"]
    S6 --> S7["REST server for AxeOS, network monitor, local TCP service on port 10800"]
    S7 --> S8["Wait for the network connection"]
    S8 --> S9["Start-up cooling"]
    S9 --> S10["ASIC initialization"]
    S10 --> S11["Mining tasks: stratum admin, stratum miner, asic, asic result, hashrate monitor, statistics"]
```

When the button is held at power-on, the screen offers a choice of boot modes: the production test, the offline ageing test or normal operation. In the final test, `runtime_start()` runs in a separate task and skips the Bluetooth service.

## Bluetooth setup service

`main/ble/gatt_service.c` is a GATT server on the Bluedroid stack. `runtime_start()` starts it with `gatt_service_init()`. The device advertises a name that starts with `STAR-MINER-`.

| Service | Characteristics | Access | Content |
|---|---|---|---|
| `0x180A` Device Information | `0x2A29`, `0x2A24`, `0x2A25`, `0x2A26`, `0x2A27` | read | manufacturer name (`0x2A29`), model number (`0x2A24` and `0x2A27`), serial number (`0x2A25`, an empty text), firmware revision (`0x2A26`) |
| `0x181A` (user information in the source) | `0x3001` to `0x300A` | read, encrypted link | name, model number, firmware, hardware and software revision, manufacturer name, product name, product ID, build time, device ID |
| `0x181B` (user data in the source) | `0x3101` to `0x3105` | read, encrypted link | Wi-Fi setting text of the access point and of the station (`ud_softap_url`, `ud_station_url`; the station text carries `*****` in place of the password), server address setting, user parameters (status, time, time zone, Wi-Fi mode, IP addresses, six on/off schedules), device binding data |
| | `0x3106` | write, encrypted link | command |
| | `0x3107` | notify | status |

A command written to `0x3106` is a frame of bytes: the head byte `0xBB`, the command, the length of the value, the value, and a check byte (the XOR of the command, the length and the value bytes). The commands set the Wi-Fi station and access point parameters, the time zone, the UTC time and the server address, bind a user, reboot the device and restore the default settings. Before the service reads a frame, it checks the length of the frame against the number of bytes received.

The same file registers a second profile with service `0x180D` and characteristic `0x2A37`.

## Local TCP service on port 10800

| File | Role |
|---|---|
| `main/tcp_service/tcp_service.c` | listener on TCP port 10800; one request per connection |
| `main/tcp_service/tcp_handler.c` | request parser and command table |
| `main/tcp_service/handler/handler.c` | command handlers |

A request is an HTTP request (a method `GET`, `POST` or `OPTIONS`, a path and, for `POST`, a JSON body) or a JSON object with the fields `cmd` and `param`. The reply to an HTTP request is an HTTP response with a JSON body. The service closes the connection after the reply. The handlers are registered in `tcp_handlers_register_all()` in `handler/handler.c`.

The service accepts connections from the private IPv4 address ranges. It applies the rule of the AxeOS web interface to the `Origin` header of a request, it accepts a `Host` header that names an IPv4 address or a local name, and its replies carry `*****` in place of a stored password; see [Corrections in V1.0.1-rc.17-local.2](#corrections-in-v101-rc17-local2).

| Command group | Examples of paths |
|---|---|
| Device status | `/api/v1/heart`, `/api/v1/support` |
| Wi-Fi | `/api/v1/wifi_start`, `/api/v1/wifi_stop` |
| Pools | `/api/v1/pools_get` |
| Power and schedule | `/api/v1/power_mode`, `/api/v1/power_on`, `/api/v1/power_off`, `/api/v1/power_restart`, `/api/v1/scheduled_get`, `/api/v1/sleep` |
| Time | `/api/v1/time_get`, `/api/v1/time_set` |
| Indicator | `/api/v1/led_start`, `/api/v1/led_stop` |
| Maintenance | `/api/v1/upgrade`, `/api/v1/reset` |

The complete list is the default table in `tcp_handler.c` together with the registrations in `handler/handler.c`. The status report of `/api/v1/heart` is built by `http_payload_build_heart()` in `main/http_client/http_client_payload.c`.

## Hardware revision detection

The firmware reads the voltage of a resistor divider on GPIO6 (ADC1 channel 5) of the ESP32-S3 module. `main/device_config.c` takes 8 samples, drops the 2 highest and the 2 lowest, and averages the rest. The reading counts as stable when all samples lie within 150 mV. Up to 250 mV, or without a stable reading, the revision number is 0. Above 250 mV, each band of 100 mV is one revision number: 251–350 mV is 1, 351–450 mV is 2, 451–550 mV is 3 and 551–650 mV is 4.

The number is added to the reported hardware version, for example `601a-2`. It appears as `boardVersion` in `/api/system/info`. The detection is a build option, `CONFIG_BOARD_POWER_INPUT_ADC_DETECT_ENABLED` in `main/Kconfig.projbuild`; the build script turns it on for the target `601a`. The table of IDs, voltages and resistor values for each board is in the [hardware repository](https://github.com/ustarminer/StarMiner-hardware#hardware-revision-detection).

## 5 V and 12 V input in one firmware

The board version `601a` belongs to the board family `GammaV2` in `main/device_config.h`: one BM1370, nominal input voltage 12 V. The detected revision then adjusts this choice at start-up, in `apply_board_runtime_overrides()` in `main/device_config.c`:

| Detected revision | Board family | Input limits of the TPS546 power stage (`main/power/vcore.c`) |
|---|---|---|
| 0 (no divider, ID `601a-0`) | `Gamma`, nominal 5 V | turn-on 4.8 V, turn-off 4.5 V, over-voltage fault 6.5 V (`TPS546_CONFIG_DEFAULT`) |
| 1 or higher | `GammaV2`, nominal 12 V | turn-on 11.0 V, turn-off 10.5 V, over-voltage fault 14.0 V (`TPS546_CONFIG_GAMMA_V2`) |

From revision 2, the firmware also sets the enable line of the power stage (`GPIO_ASIC_ENABLE`; see `device_config_supports_asic_enable_gpio()`). On the 601a V1.2 board (IDs `601a-2` and `601a-4`), this line is `PWR_EN`. The hardware side of the 12 V input is described in the [hardware repository](https://github.com/ustarminer/StarMiner-hardware#power-architecture).

## Voltage tuning and start-up cooling

Voltage tuning adjusts the core voltage of the ASIC automatically. It is part of the two `V1.0.1-rc.17` tags.

| File | Role |
|---|---|
| `main/power/voltage_tuning.c` | the tuning task with its stages: screening, evaluation and monitoring; the timing and limit values are defined at the top of the file |
| `main/power/voltage_tuning_search.h` | the search between a floor and a ceiling voltage (phases `VT_BASE`, `VT_DOWN60`, `VT_UP30`, `VT_DOWN15`, `VT_UP5`) |
| `main/power/voltage_tuning_config.c`, `voltage_tuning_config.h` | the settings and their names: `voltageTuningEnabled`, `vtSearchDirection`, `vtMinVoltageMv`, `vtMaxVoltageMv`, `vtWarmupSec`, `vtTargetTemp`, `vtUseDefaultFanControl`, `vtForceScreening` |
| `main/power/voltage_tuning.h` | the interface; the tuning memory holds up to 32 entries |
| `main/power/startup_cooling.c` | the cooling phase before the ASIC starts, and the start-up status (`STARTUP_STATUS_COOLING`, `STARTUP_STATUS_VOLTAGE_SCREENING`, `STARTUP_STATUS_STARTING`) that the screen and AxeOS show |

## Firmware upgrade

`main/upgrade/` contains the upgrade manager (`upgrade_manager.c`), the bundle format (`upgrade_bundle.h`: the sizes and MD5 checksums of the web interface image and the application image, followed by the two images), the download (`upgrade_transport.c`, `upgrade_transfer.c`) and the upgrade parameters (`upgrade_param.c`). The manager starts when the local TCP service receives the `/api/v1/upgrade` command. A download over HTTPS verifies the host name of the server. The build script makes a bundle in this format with the option `--lt-upgrade`.

The update page of AxeOS takes two files, `www.bin` and `esp-miner.bin`, through the REST routes `/api/system/OTAWWW` and `/api/system/OTA`.

## Factory test and device identity

| Folder or file | Role |
|---|---|
| `main/self_test/` | self-test, the factory protocol and its error codes |
| `main/usb_serial_jtag/` | USB serial link that carries the factory protocol |
| `main/factory/factory_commands.c`, `factory_command_*.c`, `factory_settings.c` | factory commands: queries, control, settings |
| `main/factory/final_test_service.c` | final test: timed run with limits for power, hashrate, fan speed and temperature |
| `main/factory/offline_aging_service.c` | ageing test without a network connection |
| `main/factory/aging_temperature_history.c` | temperature history of the ageing test, kept in the `aging_nvs` partition |
| `main/sn_efuse.c` | serial number of 19 characters, stored in eFuse |
| `main/duid.c` | device ID, built from the serial number, the MAC address and the chip ID |

The test limits are settings. Their default values for the 601a are in `config-601a.cvs` (keys that start with `pt_` and `ft2_`).

## Network connections

The table lists the outside connections of the local edition, as found in the source.

| Destination | Purpose | Source |
|---|---|---|
| The mining pool that the user sets. The board settings contain the upstream defaults `public-pool.io` port 21496 and, as fallback, `solo.ckpool.org` port 3333. | Stratum | `components/stratum/`, `main/tasks/stratum_task.c` |
| Time servers. The default list is `time1.aliyun.com`, `time.google.com`, `0.pool.ntp.org`, `1.pool.ntp.org`; it is the setting `ntp_server`. | clock (SNTP) | `components/connect/connect.c` |
| DNS servers. Name resolution uses the server from DHCP, with 8.8.8.8 and 1.1.1.1 as backup. | name resolution | `components/connect/connect.c` |
| 223.5.5.5, 114.114.114.114, 1.1.1.1, 8.8.8.8 | connectivity check: one DNS query every 30 seconds, to one of the four servers in turn | `main/network_probe.c` |
| `mempool.space`, `blockstream.info` | check of the newest block (height and hash): about every 10 minutes, and more often after the device finds a block candidate | `main/network_monitor.c` |
| The download address of a firmware upgrade | firmware upgrade, when one is started over the local TCP service | `main/upgrade/upgrade_transport.c` |

The setting `http_server` keeps its default value `https://warranty.ustarminer.com` in the board settings (`config-601a.cvs`). The local edition does not connect to this address. The pages of AxeOS contain links to the app stores and to `www.ustarminer.com`; these links open in the user's browser.

## Building and installing

[`BUILD.md`](./BUILD.md) gives the requirements, the commands, a Docker recipe, the output files and the ways to install a build. In short:

```sh
git clone -b 601a-local https://github.com/ustarminer/StarMiner.git
cd StarMiner
git checkout V1.0.1-rc.17-local.2
# put LVGL 9.3.0 into components/lvgl__lvgl/ (see BUILD.md), then:
./package_with_config.sh --release --non-factory --lt-upgrade 601a
```

## Testing

Firmware built from `V1.0.1-rc.17-local.2` was tested on real 601a hardware on 2026-12-21. It was installed over USB and connected to Wi-Fi through the hotspot page of the device. An unattended functional pass followed: 372 checks in about three hours. The pass covered:

- mining on a public pool, and the change to the fallback pool and back;
- the web interface and the local TCP service on port 10800, with their request rules, time limits and the placeholder `*****`;
- settings, restart, sleep, schedules and time zones;
- voltage tuning, fan control and the fixed core voltage;
- the installation of firmware and web files through the web interface, the refusal of damaged files, and the recovery page.

The folder [`test-kit/`](./test-kit/README.md) contains test programs that run on your own computer. The device test covers 253 checks selected from that pass:

| Program | What it checks | What it needs |
|---|---|---|
| `test-kit/host/run.sh` | the request rules in `main/request_guard.h`, 215 cases | GCC or Clang |
| `test-kit/emulator/run.sh` | the 23 unit tests of `test-ci/`, in the ESP32-S3 emulator | ESP-IDF v5.5.2 |
| `test-kit/emulator/firmware.sh` | the whole firmware in the ESP32-S3 emulator, with 178 checks of the device test | ESP-IDF v5.5.2, Node.js 22 |
| `test-kit/device/device_test.py` | a running 601a in your own network, 253 checks | Python 3 |

```sh
test-kit/host/run.sh
test-kit/emulator/run.sh
test-kit/emulator/firmware.sh
python3 test-kit/device/device_test.py 192.168.1.50
```

`firmware.sh` needs no board. It builds this source, starts it in the emulator of Espressif, and uses it the way a browser and an app do: it changes settings, restarts the firmware, puts it to sleep and installs an update. The source stays as it is for this; one extra component of the test build leaves out the parts that belong to the board.

Without further arguments, the device test only reads. The other levels change settings and put them back; the readme of the folder describes each level.

On 2026-12-22 the device received its Wi-Fi settings over Bluetooth, and all levels of the device test ran on it. The result: 251 passed, 0 failed, 2 skipped.

The workflow files `build.yml` and `software-tests.yml` in `.github/workflows/` run the build of [`BUILD.md`](./BUILD.md), the 215 cases, the unit tests and the whole firmware in the emulator for each push to this branch and for each pull request to it.

## Checks on the published source

- The three tags were cloned and built on 2026-12-21 in a clean container (`espressif/idf:v5.5.2` with Node.js 22), with the commands in `BUILD.md`. All three builds complete. The application images report the versions `V1.0.1-rc.17-local.2`, `V1.0.1-rc.17-local.1` and `V1.0.1-rc.10-local.1`, the project name `esp-miner` and ESP-IDF `v5.5.2`.
- The build changes no tracked file. After a build, `git status` lists only the LVGL folder that the build guide adds.
- A complete image of `V1.0.1-rc.17-local.2` with the `--debug` log level was started in the ESP32-S3 emulator of Espressif (QEMU). The boot loader loads the application, and the application finds the PSRAM and reports its version.
- Every source file that is built into the firmware was compared with the source of the firmware version. The only differences are the ones that `NOTICE.md` lists.
- The functions of `main/request_guard.h` were run in a host test with 215 cases, compiled with the address and undefined-behaviour checks of GCC. Each correction was reviewed line by line together with the code that calls it.
- The linked application contains no function of the ESP-IDF MQTT client.
- The file paths, function names and constants in this readme were checked against the tree of `V1.0.1-rc.17-local.2`, and those of the test kit against this branch, with a script.

## Licence

The firmware is licensed under the GNU General Public License v3.0, the licence of ESP-Miner. The full text is in `LICENSE`. The software is provided as is, without any warranty; see sections 15 and 16 of the licence. Bitaxe, ESP-Miner, AxeOS and other third-party names remain the property of their respective owners; they are named here for attribution and compatibility context only.

Source location: https://github.com/ustarminer/StarMiner/tree/601a-local

## Maintainer

<img src="https://github.com/satsmith.png?size=40" width="20" height="20" alt=""> Maintained by [SatSmith](https://github.com/satsmith) ([satsmith.github.io](https://satsmith.github.io)) for [StarMiner](https://github.com/ustarminer) ([ustarminer.github.io](https://ustarminer.github.io))
