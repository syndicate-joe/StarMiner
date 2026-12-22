# NOTICE

This is a modified version of ESP-Miner (https://github.com/bitaxeorg/ESP-Miner),
licensed under the GNU General Public License v3.0 (see LICENSE).
It is not the official Bitaxe firmware.

- Version: `V1.0.1-rc.17-local.2`, the local edition of StarMiner firmware `V1.0.1-rc.17` with corrections
- Based on upstream ESP-Miner commit `cebfd1ae` (2025-12-24, v2.13.0b1 + 10 commits)
- Modified by the StarMiner firmware team between 2026-01-07 and 2026-11-27
- Source commit of `V1.0.1-rc.17` in the development repository: `3611084d`
- Local edition prepared on 2026-12-21
- Test kit and workflow files prepared on 2026-12-22
- Readme, build guide, test kit and workflow files: branch `601a-local` of https://github.com/ustarminer/StarMiner

## Local edition

The local edition is made from the source of StarMiner firmware `V1.0.1-rc.17` and runs without the
StarMiner cloud service. It contains the Bluetooth setup service, the local TCP service on port
10800, AxeOS, voltage tuning, hardware revision detection and the factory test code.
The device does not register with or log in to a cloud service, and it opens no MQTT session.

Compared with the source of `V1.0.1-rc.17`:

- `main/http_client/http_client_stub.c` and `main/mqtt/mqtt_client_stub.c` take the place of the
  cloud session code (`http_client/http_client_core.c`, `http_client/http_client_sm.c`, `mqtt/mqtt_client.c`)
  and keep the same interface (`http_client.h`, `mqtt_client.h`).
- `main/http_client/http_client_payload.c` keeps the device status report, which the local TCP
  service returns. The two request builders used for registration are removed from it, and
  `http_client_internal.h` keeps the log macros and the prototypes this file needs.
- `main/CMakeLists.txt` lists the two placeholder files in place of the removed sources.
- The next section lists the corrections of this version. Every other source file that is
  built into the firmware is unchanged.

## Corrections in `V1.0.1-rc.17-local.2`

`V1.0.1-rc.17-local.2` is `V1.0.1-rc.17-local.1` with the changes below. `git diff V1.0.1-rc.17-local.1 V1.0.1-rc.17-local.2` shows them line by line.

- `main/request_guard.h` is new. It holds the checks that the local TCP service and the Bluetooth
  setup service share.
- `main/tcp_service/tcp_service.c`: the service on port 10800 accepts connections from private
  address ranges. An HTTP request that carries an `Origin` header is accepted when the origin is a
  private address, which follows the rule of the AxeOS web interface. An HTTP request that carries
  a `Host` header is accepted when the header names an IPv4 address or a local name. A request
  must arrive within a time limit.
- `main/tcp_service/tcp_handler.c` and `main/tcp_service/handler/handler.c`: a reply carries `*****`
  in place of a stored Wi-Fi or pool password. A client that sends `*****` back keeps the stored
  value. A GET request reaches the commands that are registered for GET. A schedule is stored when
  each of its times is a clock time.
- `main/ble/gatt_service.c`: the length of a command frame is checked before the frame is read, and
  a long write follows the same pairing rule as a short write. The station setting carries `*****`
  in place of the stored Wi-Fi password. One text field is written with an explicit format, and the
  numeric value of a command is read from its first four bytes.
- `main/upgrade/upgrade_transport.c`: a firmware download over HTTPS verifies the host name of the
  server.

## Files changed relative to upstream `cebfd1ae`

121 added, 115 modified, 10 deleted on the branch `601a-local`. The tag `V1.0.1-rc.17-local.2` counts 103, 114 and 11.

```
M	.github/workflows/build.yml
D	.github/workflows/docker.yml
D	.github/workflows/release-beta.yml
D	.github/workflows/release-factory-beta.yml
D	.github/workflows/release-factory.yml
D	.github/workflows/release.yml
A	.github/workflows/software-tests.yml
D	.github/workflows/unittest-results.yml
D	.github/workflows/unittest.yml
M	.gitignore
A	BUILD.md
M	CMakeLists.txt
M	Makefile
A	NOTICE.md
M	components/asic/CMakeLists.txt
M	components/asic/asic.c
M	components/asic/bm1366.c
M	components/asic/bm1368.c
M	components/asic/bm1370.c
M	components/asic/bm1397.c
M	components/asic/common.c
M	components/asic/frequency_transition_bmXX.c
M	components/asic/include/asic.h
M	components/asic/include/bm1366.h
M	components/asic/include/bm1368.h
M	components/asic/include/bm1370.h
M	components/asic/include/common.h
M	components/asic/include/frequency_transition_bmXX.h
M	components/asic/serial.c
M	components/connect/connect.c
M	components/connect/include/connect.h
M	components/stratum/include/mining.h
M	components/stratum/include/stratum_api.h
M	components/stratum/mining.c
M	components/stratum/stratum_api.c
M	components/stratum/test/test_mining.c
M	config-601.cvs
A	config-601a.cvs
A	config-601x.cvs
M	config-custom.cvs
M	config.cvs.example
D	doc/unit_testing.md
M	flashing.md
M	main/CMakeLists.txt
M	main/Kconfig.projbuild
M	main/adc.c
M	main/adc.h
A	main/app_version.c
A	main/app_version.h
M	main/bap/bap_handlers.c
M	main/bap/bap_readme.md
M	main/bap/bap_subscription.c
A	main/ble/gatt_service.c
A	main/ble/gatt_service.h
A	main/certs/ca.crt.119.45.157.209
A	main/certs/ca.crt.120.79.142.221
A	main/certs/ca.crt.192.168.1.55
A	main/certs/ca.crt.98-80-248-186
A	main/certs/server_root.pem
M	main/device_config.c
M	main/device_config.h
M	main/display.c
M	main/display.h
A	main/duid.c
A	main/duid.h
A	main/factory/aging_temperature_history.c
A	main/factory/aging_temperature_history.h
A	main/factory/factory_command_control.c
A	main/factory/factory_command_control.h
A	main/factory/factory_command_query.c
A	main/factory/factory_command_query.h
A	main/factory/factory_command_utils.c
A	main/factory/factory_command_utils.h
A	main/factory/factory_commands.c
A	main/factory/factory_commands.h
A	main/factory/factory_config_update.h
A	main/factory/factory_self_test_support.c
A	main/factory/factory_self_test_support.h
A	main/factory/factory_session.c
A	main/factory/factory_session.h
A	main/factory/factory_settings.c
A	main/factory/factory_settings.h
A	main/factory/final_test_service.c
A	main/factory/final_test_service.h
A	main/factory/ft2_temperature_judge.c
A	main/factory/ft2_temperature_judge.h
A	main/factory/offline_aging_service.c
A	main/factory/offline_aging_service.h
M	main/global_state.h
A	main/http_client/http_client.h
A	main/http_client/http_client_internal.h
A	main/http_client/http_client_payload.c
A	main/http_client/http_client_stub.c
M	main/http_server/axe-os/api/system/asic_settings.c
M	main/http_server/axe-os/src/app/app-routing.module.ts
M	main/http_server/axe-os/src/app/app.module.ts
A	main/http_server/axe-os/src/app/components/ap-onboarding/ap-onboarding.component.html
A	main/http_server/axe-os/src/app/components/ap-onboarding/ap-onboarding.component.scss
A	main/http_server/axe-os/src/app/components/ap-onboarding/ap-onboarding.component.ts
M	main/http_server/axe-os/src/app/components/edit/edit.component.html
M	main/http_server/axe-os/src/app/components/edit/edit.component.spec.ts
M	main/http_server/axe-os/src/app/components/edit/edit.component.ts
A	main/http_server/axe-os/src/app/components/entry/entry.component.html
A	main/http_server/axe-os/src/app/components/entry/entry.component.ts
M	main/http_server/axe-os/src/app/components/home/home.component.html
M	main/http_server/axe-os/src/app/components/home/home.component.spec.ts
M	main/http_server/axe-os/src/app/components/home/home.component.ts
M	main/http_server/axe-os/src/app/components/network/network.component.html
M	main/http_server/axe-os/src/app/components/network/network.component.scss
M	main/http_server/axe-os/src/app/components/network/network.component.ts
A	main/http_server/axe-os/src/app/components/onboarding-home/onboarding-home.component.html
A	main/http_server/axe-os/src/app/components/onboarding-home/onboarding-home.component.scss
A	main/http_server/axe-os/src/app/components/onboarding-home/onboarding-home.component.ts
M	main/http_server/axe-os/src/app/components/pool/pool.component.html
M	main/http_server/axe-os/src/app/components/pool/pool.component.ts
M	main/http_server/axe-os/src/app/components/swarm/swarm.component.ts
M	main/http_server/axe-os/src/app/components/system/system.component.html
M	main/http_server/axe-os/src/app/components/system/system.component.spec.ts
M	main/http_server/axe-os/src/app/components/system/system.component.ts
M	main/http_server/axe-os/src/app/components/update/update.component.html
M	main/http_server/axe-os/src/app/components/update/update.component.scss
M	main/http_server/axe-os/src/app/components/update/update.component.ts
M	main/http_server/axe-os/src/app/guards/ap-mode.guard.ts
M	main/http_server/axe-os/src/app/layout/app.menu.component.ts
D	main/http_server/axe-os/src/app/services/github-update.service.spec.ts
D	main/http_server/axe-os/src/app/services/github-update.service.ts
M	main/http_server/axe-os/src/app/services/system.service.ts
A	main/http_server/axe-os/src/assets/starminer.apple.app.png
A	main/http_server/axe-os/src/assets/starminer.google.app.png
A	main/http_server/axe-os/src/models/INetworkDiagnostics.ts
M	main/http_server/axe-os/src/models/ISystemASIC.ts
M	main/http_server/axe-os/src/models/ISystemInfo.ts
A	main/http_server/axe-os/src/models/runtime-error-display.ts
M	main/http_server/http_server.c
M	main/http_server/http_server.h
M	main/http_server/openapi.yaml
M	main/http_server/websocket.c
M	main/input.c
M	main/input.h
M	main/logo.c
M	main/lv_conf.h
M	main/main.c
A	main/mqtt/mqtt_client.h
A	main/mqtt/mqtt_client_stub.c
A	main/network_monitor.c
A	main/network_monitor.h
A	main/network_probe.c
A	main/network_probe.h
M	main/nvs_config.c
M	main/nvs_config.h
M	main/power/TPS546.c
M	main/power/TPS546.h
M	main/power/asic_init.c
M	main/power/asic_init.h
M	main/power/asic_reset.c
M	main/power/asic_reset.h
M	main/power/power.c
M	main/power/power.h
A	main/power/startup_cooling.c
A	main/power/startup_cooling.h
M	main/power/vcore.c
M	main/power/vcore.h
A	main/power/voltage_tuning.c
A	main/power/voltage_tuning.h
A	main/power/voltage_tuning_config.c
A	main/power/voltage_tuning_config.h
A	main/power/voltage_tuning_search.h
A	main/power/voltage_tuning_status.h
A	main/power_profile.c
A	main/power_profile.h
A	main/request_guard.h
A	main/runtime_error.c
A	main/runtime_error.h
A	main/runtime_error_display.h
M	main/screen.c
M	main/screen.h
A	main/secret_token.c
A	main/secret_token.h
A	main/self_test/errcode.c
A	main/self_test/errcode.h
A	main/self_test/factory_protocol.c
A	main/self_test/factory_protocol.h
M	main/self_test/self_test.c
M	main/self_test/self_test.h
A	main/sn_efuse.c
A	main/sn_efuse.h
M	main/system.c
M	main/system.h
M	main/tasks/asic_result_task.c
M	main/tasks/asic_task.c
M	main/tasks/asic_task.h
M	main/tasks/create_jobs_task.c
M	main/tasks/hashrate_monitor_task.c
M	main/tasks/hashrate_monitor_task.h
M	main/tasks/power_management_task.c
M	main/tasks/power_management_task.h
M	main/tasks/statistics_task.c
M	main/tasks/statistics_task.h
M	main/tasks/stratum_task.c
M	main/tasks/stratum_task.h
A	main/tcp_service/handler/handler.c
A	main/tcp_service/tcp_handler.c
A	main/tcp_service/tcp_handler.h
A	main/tcp_service/tcp_service.c
A	main/tcp_service/tcp_service.h
M	main/thermal/EMC2101.c
M	main/thermal/EMC2101.h
M	main/thermal/thermal.c
M	main/thermal/thermal.h
A	main/upgrade/upgrade_bundle.c
A	main/upgrade/upgrade_bundle.h
A	main/upgrade/upgrade_config.h
A	main/upgrade/upgrade_manager.c
A	main/upgrade/upgrade_manager.h
A	main/upgrade/upgrade_param.c
A	main/upgrade/upgrade_param.h
A	main/upgrade/upgrade_transfer.c
A	main/upgrade/upgrade_transfer.h
A	main/upgrade/upgrade_transport.c
A	main/upgrade/upgrade_transport.h
A	main/usb_serial_jtag/usb_serial_jtag.c
A	main/usb_serial_jtag/usb_serial_jtag.h
M	merge_bin.sh
A	ota_settings_601.param
A	package_with_config.sh
M	partitions.csv
M	readme.md
A	sdkconfig
M	sdkconfig.defaults
A	test-kit/.gitignore
A	test-kit/README.md
A	test-kit/device/device_client.py
A	test-kit/device/device_test.py
A	test-kit/device/groups_control.py
A	test-kit/device/groups_power.py
A	test-kit/device/groups_read.py
A	test-kit/device/groups_settings.py
A	test-kit/device/groups_update.py
A	test-kit/emulator/firmware.sh
A	test-kit/emulator/firmware/emulator.defaults
A	test-kit/emulator/firmware/start/CMakeLists.txt
A	test-kit/emulator/firmware/start/emulator_start.c
A	test-kit/emulator/run.sh
A	test-kit/host/run.sh
A	test-kit/host/test_request_guard.c
A	tools/flash_esp32s3_firmware.py
```
