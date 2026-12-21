# NOTICE

This is a modified version of ESP-Miner (https://github.com/bitaxeorg/ESP-Miner),
licensed under the GNU General Public License v3.0 (see LICENSE).

- Version: `V1.0.1-rc.10-local.1`, the local edition of StarMiner firmware `V1.0.1-rc.10`
- Based on upstream ESP-Miner commit `cebfd1ae` (2025-12-24, v2.13.0b1 + 10 commits)
- Modified by the StarMiner firmware team between 2026-01-07 and 2026-09-14
- Source commit of `V1.0.1-rc.10` in the development repository: `ee00d48f`
- Local edition prepared on 2026-12-21
- Readme and build guide: branch `601a-local` of https://github.com/ustarminer/StarMiner

## Local edition

The local edition is made from the source of StarMiner firmware `V1.0.1-rc.10` and runs without the
StarMiner cloud service. It contains the Bluetooth setup service, the local TCP service on port
10800, AxeOS, hardware revision detection and the factory test code.
The device does not register with or log in to a cloud service, and it opens no MQTT session.

Compared with the source of `V1.0.1-rc.10`:

- `main/http_client/http_client_stub.c` and `main/mqtt/mqtt_client_stub.c` take the place of the
  cloud session code (`http_client/http_client_core.c`, `http_client/http_client_sm.c`, `mqtt/mqtt_client.c`)
  and keep the same interface (`http_client.h`, `mqtt_client.h`).
- `main/http_client/http_client_payload.c` keeps the device status report, which the local TCP
  service returns. The two request builders used for registration are removed from it, and
  `http_client_internal.h` keeps the log macros and the prototypes this file needs.
- `main/CMakeLists.txt` lists the two placeholder files in place of the removed sources.
- Every other source file that is built into the firmware is unchanged.

## Files changed relative to upstream `cebfd1ae`

84 added, 81 modified, 11 deleted.

```
D	.github/workflows/build.yml
D	.github/workflows/docker.yml
D	.github/workflows/release-beta.yml
D	.github/workflows/release-factory-beta.yml
D	.github/workflows/release-factory.yml
D	.github/workflows/release.yml
D	.github/workflows/unittest-results.yml
D	.github/workflows/unittest.yml
M	.gitignore
M	CMakeLists.txt
M	Makefile
A	NOTICE.md
M	components/asic/bm1366.c
M	components/asic/bm1368.c
M	components/asic/bm1370.c
M	components/asic/include/common.h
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
M	main/CMakeLists.txt
M	main/Kconfig.projbuild
M	main/adc.c
M	main/adc.h
A	main/app_version.c
A	main/app_version.h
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
A	main/factory/factory_command_control.c
A	main/factory/factory_command_control.h
A	main/factory/factory_command_query.c
A	main/factory/factory_command_query.h
A	main/factory/factory_command_utils.c
A	main/factory/factory_command_utils.h
A	main/factory/factory_commands.c
A	main/factory/factory_commands.h
A	main/factory/factory_self_test_support.c
A	main/factory/factory_self_test_support.h
A	main/factory/factory_session.c
A	main/factory/factory_session.h
A	main/factory/factory_settings.c
A	main/factory/factory_settings.h
A	main/factory/final_test_service.c
A	main/factory/final_test_service.h
M	main/global_state.h
A	main/http_client/http_client.h
A	main/http_client/http_client_internal.h
A	main/http_client/http_client_payload.c
A	main/http_client/http_client_stub.c
M	main/http_server/axe-os/src/app/app-routing.module.ts
M	main/http_server/axe-os/src/app/app.module.ts
A	main/http_server/axe-os/src/app/components/ap-onboarding/ap-onboarding.component.html
A	main/http_server/axe-os/src/app/components/ap-onboarding/ap-onboarding.component.scss
A	main/http_server/axe-os/src/app/components/ap-onboarding/ap-onboarding.component.ts
A	main/http_server/axe-os/src/app/components/entry/entry.component.html
A	main/http_server/axe-os/src/app/components/entry/entry.component.ts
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
M	main/http_server/axe-os/src/models/ISystemInfo.ts
M	main/http_server/http_server.c
M	main/http_server/http_server.h
M	main/http_server/openapi.yaml
M	main/http_server/websocket.c
M	main/input.c
M	main/input.h
M	main/logo.c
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
M	main/power/vcore.c
M	main/power/vcore.h
A	main/power_profile.c
A	main/power_profile.h
A	main/runtime_error.c
A	main/runtime_error.h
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
M	readme.md
A	sdkconfig
M	sdkconfig.defaults
```
