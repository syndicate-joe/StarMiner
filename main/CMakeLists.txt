idf_component_register(
SRCS
    "adc.c"
    "i2c_bitaxe.c"
    "main.c"
    "power_profile.c"
    "app_version.c"
    "duid.c"
    "nvs_config.c"
    "display.c"
    "screen.c"
    "input.c"
    "system.c"
    "secret_token.c"
    "sn_efuse.c"
    "network_probe.c"
    "runtime_error.c"
    "network_monitor.c"
    "work_queue.c"
    "lv_font_portfolio-6x8.c"
    "logo.c"
    "./bap/bap.c"
    "./bap/bap_protocol.c"
    "./bap/bap_uart.c"
    "./bap/bap_handlers.c"
    "./bap/bap_subscription.c"
    "device_config.c"
    "./http_server/http_server.c"
    "./http_server/websocket.c"
    "./http_server/theme_api.c"
    "./http_server/axe-os/api/system/asic_settings.c"
    "./self_test/self_test.c"
    "./self_test/errcode.c"
    "./self_test/factory_protocol.c"
    "./tasks/stratum_task.c"
    "./tasks/create_jobs_task.c"
    "./tasks/asic_task.c"
    "./tasks/asic_result_task.c"
    "./tasks/power_management_task.c"
    "./tasks/statistics_task.c"
    "./tasks/hashrate_monitor_task.c"
    "./thermal/EMC2101.c"
    "./thermal/EMC2103.c"
    "./thermal/EMC2302.c"
    "./thermal/TMP1075.c"
    "./thermal/thermal.c"
    "./thermal/PID.c"
    "./power/TPS546.c"
    "./power/DS4432U.c"
    "./power/INA260.c"
    "./power/power.c"
    "./power/startup_cooling.c"
    "./power/vcore.c"
    "./power/voltage_tuning.c"
    "./power/voltage_tuning_config.c"
    "./power/asic_reset.c"
    "./power/asic_init.c"
    "./usb_serial_jtag/usb_serial_jtag.c"
    "./http_client/http_client_stub.c"
    "./http_client/http_client_payload.c"
    "./upgrade/upgrade_bundle.c"
    "./upgrade/upgrade_manager.c"
    "./upgrade/upgrade_param.c"
    "./upgrade/upgrade_transfer.c"
    "./upgrade/upgrade_transport.c"
    "./mqtt/mqtt_client_stub.c"
    "./tcp_service/tcp_service.c"
    "./tcp_service/tcp_handler.c"
    "./tcp_service/handler/handler.c"
    "./ble/gatt_service.c"
    "./factory/factory_commands.c"
    "./factory/factory_command_utils.c"
    "./factory/factory_command_query.c"
    "./factory/factory_command_control.c"
    "./factory/factory_settings.c"
    "./factory/factory_session.c"
    "./factory/aging_temperature_history.c"
    "./factory/final_test_service.c"
    "./factory/ft2_temperature_judge.c"
    "./factory/offline_aging_service.c"
    "./factory/factory_self_test_support.c"

INCLUDE_DIRS
    "."
    "tasks"
    "http_server"
    "http_server/axe-os/api/system"
    "self_test"
    "tcp_service"
    "bap"
    "factory"
    "../components/asic/include"
    "../components/connect/include"
    "../components/dns_server/include"
    "../components/stratum/include"
    "thermal"
    "power"

PRIV_REQUIRES
    "app_update"
    "driver"
    "esp_adc"
    "esp_app_format"
    "esp_event"
    "efuse"
    "esp_http_server"
    "esp_http_client"
    "mqtt"
    "esp_netif"
    "esp_psram"
    "esp_timer"
    "esp_wifi"
    "json"
    "bt"
    "nvs_flash"
    "spi_flash"
    "spiffs"
    "vfs"
    "esp_driver_i2c"
    "tcp_transport"

EMBED_FILES "http_server/recovery_page.html"
)

idf_build_set_property(COMPILE_OPTIONS "-DLV_CONF_INCLUDE_SIMPLE=1" APPEND)
idf_build_set_property(COMPILE_OPTIONS "-DLV_CONF_PATH=\"${CMAKE_SOURCE_DIR}/main/lv_conf.h\"" APPEND)

set(WEB_SRC_DIR "${CMAKE_CURRENT_SOURCE_DIR}/http_server/axe-os")

if("$ENV{GITHUB_ACTIONS}" STREQUAL "true")
    message(STATUS "Running on GitHub Actions. Web ui will be prebuilt.")

    spiffs_create_partition_image(www ${WEB_SRC_DIR}/dist/axe-os FLASH_IN_PROJECT)
else()
    find_program(NPM_EXECUTABLE npm)
    if(NOT NPM_EXECUTABLE AND NOT EXISTS ${WEB_SRC_DIR}/dist)
        message(FATAL_ERROR "npm is not found! Please install it to proceed.")
    endif()

    # Collect all frontend source files to track dependencies
    file(GLOB_RECURSE WEB_UI_SOURCES
        "${WEB_SRC_DIR}/src/*.*"
    )

    # Also track build configuration files
    list(APPEND WEB_UI_SOURCES
        "${WEB_SRC_DIR}/package.json"
        "${WEB_SRC_DIR}/package-lock.json"
        "${WEB_SRC_DIR}/angular.json"
        "${WEB_SRC_DIR}/tsconfig.json"
        "${WEB_SRC_DIR}/tsconfig.app.json"
    )

    # Use a stamp file to track when the build was last done
    set(WEB_UI_STAMP "${CMAKE_BINARY_DIR}/web_ui_build.stamp")
    # Track version.txt which is generated last and doesn't get deleted
    set(WEB_UI_OUTPUT "${WEB_SRC_DIR}/dist/axe-os/version.txt")

    # Custom command that only runs when source files change
    add_custom_command(
        OUTPUT ${WEB_UI_STAMP} ${WEB_UI_OUTPUT}
        COMMAND ${NPM_EXECUTABLE} i --no-audit --no-fund
        COMMAND ${NPM_EXECUTABLE} run build
        COMMAND ${CMAKE_COMMAND} -E touch ${WEB_UI_STAMP}
        WORKING_DIRECTORY ${WEB_SRC_DIR}
        DEPENDS ${WEB_UI_SOURCES}
        COMMENT "Building Web UI (source files changed)"
        VERBATIM
        USES_TERMINAL
    )

    # Create a target for the web UI build
    add_custom_target(web_ui_dist ALL
        DEPENDS ${WEB_UI_STAMP}
    )

    add_dependencies(${COMPONENT_LIB} web_ui_dist)

    spiffs_create_partition_image(www ${WEB_SRC_DIR}/dist/axe-os FLASH_IN_PROJECT DEPENDS web_ui_dist)
endif()
