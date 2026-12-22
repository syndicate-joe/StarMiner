/*
 * emulator_start.c - starts the firmware in the emulator
 *
 * Part of the StarMiner firmware, a modified version of ESP-Miner
 * (https://github.com/bitaxeorg/ESP-Miner).
 *
 * Copyright (C) 2026 StarMiner, https://github.com/ustarminer
 * Written by SatSmith, https://github.com/satsmith
 *
 * SPDX-License-Identifier: GPL-3.0-only
 * The text of the licence is in the file LICENSE.
 *
 *
 * The emulator (QEMU) has the processor, the memory, the flash and a network card of an ESP32-S3.
 * It has no mining chip, no sensors, no fan, no display and no radio. So the start in this file
 * leaves those out, and brings up the rest in the same order as main.c: the settings, the web
 * server and the service on the local network. All of that is the code of the release build, and so
 * are the web interface and the commands behind it.
 *
 * The firmware itself knows nothing about this. There is no "am I in an emulator?" in it, and no
 * #ifdef: a switch like that would also be inside every miner at home. Instead, the test build puts
 * this component on top of the unchanged sources, and the linker option --wrap (see CMakeLists.txt)
 * makes the system call __wrap_app_main() below where it would call app_main(). A normal build does
 * not even look into this folder.
 */

#include <math.h>
#include <string.h>

#include "cJSON.h"
#include "device_config.h"
#include "esp_eth.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_private/esp_timer_private.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"
#include "global_state.h"
#include "http_client/http_client.h"
#include "http_server.h"
#include "i2c_bitaxe.h"
#include "nvs_config.h"
#include "secret_token.h"
#include "sn_efuse.h"
#include "statistics_task.h"
#include "system.h"
#include "tcp_service/tcp_handler.h"
#include "tcp_service/tcp_service.h"
#include "work_queue.h"

/* Before app_main, ESP-IDF calibrates the converter that measures voltages. The emulator does not
 * have one, and the real function would wait for it for ever. */
uint32_t __wrap_adc_hal_self_calibration(int unit, int attenuation, bool ground)
{
    return 0;
}

static const char *TAG = "emulator";

static GlobalState GLOBAL_STATE;

/* The tasks whose stacks are watched, see the end of the file. */
static const char *const watched[] = {"httpd", "tcp_listen"};

static void *psram_malloc(size_t size)
{
    return heap_caps_malloc_prefer(size, 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT, MALLOC_CAP_8BIT);
}

static void on_network(void *context, esp_event_base_t base, int32_t id, void *data)
{
    SystemModule *module = &GLOBAL_STATE.SYSTEM_MODULE;
    if (base == IP_EVENT && id == IP_EVENT_ETH_GOT_IP) {
        const ip_event_got_ip_t *event = data;
        snprintf(module->ip_addr_str, sizeof(module->ip_addr_str), IPSTR, IP2STR(&event->ip_info.ip));
        module->is_connected = true;
        ESP_LOGI(TAG, "connected as %s", module->ip_addr_str);
    } else if (base == ETH_EVENT && id == ETHERNET_EVENT_DISCONNECTED) {
        module->is_connected = false;
        module->ip_addr_str[0] = '\0';
    }
}

/* The network card of the emulator takes the place of the Wi-Fi. */
static void start_network(void)
{
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    const esp_netif_config_t netif_config = ESP_NETIF_DEFAULT_ETH();
    esp_netif_t *netif = esp_netif_new(&netif_config);
    const eth_mac_config_t mac_config = ETH_MAC_DEFAULT_CONFIG();
    eth_phy_config_t phy_config = ETH_PHY_DEFAULT_CONFIG();
    phy_config.phy_addr = 1;
    phy_config.reset_gpio_num = -1;
    phy_config.autonego_timeout_ms = 100;
    const esp_eth_config_t eth_config = ETH_DEFAULT_CONFIG(esp_eth_mac_new_openeth(&mac_config), esp_eth_phy_new_dp83848(&phy_config));
    esp_eth_handle_t eth = NULL;
    ESP_ERROR_CHECK(esp_eth_driver_install(&eth_config, &eth));
    ESP_ERROR_CHECK(esp_netif_attach(netif, esp_eth_new_netif_glue(eth)));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_ETH_GOT_IP, on_network, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(ETH_EVENT, ESP_EVENT_ANY_ID, on_network, NULL));
    ESP_ERROR_CHECK(esp_eth_start(eth));
}

void __wrap_app_main(void)
{
    // The microseconds since the start begin at zero again when a real chip restarts. In the
    // emulator they go on, so this sets them back.
    esp_timer_private_set(0);
    ESP_LOGI(TAG, "start, reason %d", esp_reset_reason());

    // From here on it is app_main(), without the parts that need the board.
    GLOBAL_STATE.psram_is_available = true;
    GLOBAL_STATE.POWER_MANAGEMENT_MODULE.ambi_temp = NAN;
    GLOBAL_STATE.POWER_MANAGEMENT_MODULE.ambi_temp_init = NAN;
    ESP_ERROR_CHECK(i2c_bitaxe_init()); // nobody answers there, but some commands ask

    ESP_ERROR_CHECK(nvs_config_init());
    sn_efuse_sync_boot();
    cJSON_InitHooks(&(cJSON_Hooks){.malloc_fn = psram_malloc, .free_fn = free});
    ESP_ERROR_CHECK(device_config_init(&GLOBAL_STATE));
    char *key = nvs_config_get_string(NVS_CONFIG_SECRET_KEY);
    if (!key || strlen(key) < 32) {
        char fresh[128] = {0};
        ESP_ERROR_CHECK(create_secret_key(fresh, sizeof(fresh)));
        nvs_config_set_string(NVS_CONFIG_SECRET_KEY, fresh);
    }
    free(key);
    SYSTEM_init_system(&GLOBAL_STATE);
    queue_init(&GLOBAL_STATE.stratum_queue);
    queue_init(&GLOBAL_STATE.ASIC_jobs_queue);

    start_network();
    start_rest_server(&GLOBAL_STATE);
    http_client_init_with_url("http://127.0.0.1", &GLOBAL_STATE);
    tcp_handler_set_global_state(&GLOBAL_STATE);
    tcp_service_init();
    xTaskCreateWithCaps(statistics_task, "statistics", 8192, &GLOBAL_STATE, 3, NULL, MALLOC_CAP_SPIRAM);
    ESP_LOGI(TAG, "ready");

    // How much memory is left, now and at the worst moment. This should not get less from hour to hour.
    for (;;) {
        ESP_LOGI(TAG, "memory: internal %u, at least %u, largest piece %u; external %u",
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                 (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
        for (size_t i = 0; i < sizeof(watched) / sizeof(watched[0]); i++) {
            const TaskHandle_t task = xTaskGetHandle(watched[i]);
            if (task) ESP_LOGI(TAG, "stack: %u bytes of the task \"%s\" were never used", (unsigned)uxTaskGetStackHighWaterMark(task), watched[i]);
        }
        vTaskDelay(pdMS_TO_TICKS(10000));
    }
}
