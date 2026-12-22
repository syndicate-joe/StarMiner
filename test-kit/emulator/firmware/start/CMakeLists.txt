# Starts the firmware in the emulator. A normal build does not know about this component: it is only
# there with `-D EXTRA_COMPONENT_DIRS=...`, see firmware.sh.
#
# Copyright (C) 2026 StarMiner, https://github.com/ustarminer
# Written by SatSmith, https://github.com/satsmith
# SPDX-License-Identifier: GPL-3.0-only
idf_component_register(SRCS "emulator_start.c"
    PRIV_REQUIRES main esp_eth # and what the header files of main need:
                  app_update bt driver efuse esp_adc esp_app_format esp_driver_i2c esp_event esp_http_client esp_http_server
                  esp_netif esp_psram esp_timer esp_wifi json mbedtls mqtt nvs_flash spi_flash spiffs tcp_transport vfs)

# --wrap=X: whoever calls X() gets __wrap_X() of this component.
target_link_libraries(${COMPONENT_LIB} INTERFACE "-u __wrap_app_main" "-Wl,--wrap=app_main" "-Wl,--wrap=adc_hal_self_calibration")
