#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_psram.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <inttypes.h>
#include <stdlib.h>

#include "cJSON.h"
#include "asic_result_task.h"
#include "asic_task.h"
#include "create_jobs_task.h"
#include "hashrate_monitor_task.h"
#include "statistics_task.h"
#include "system.h"
#include "network_monitor.h"
#include "http_server.h"
#include "serial.h"
#include "stratum_task.h"
#include "i2c_bitaxe.h"
#include "adc.h"
#include "nvs_config.h"
#include "self_test.h"
#include "asic.h"
#include "bap/bap.h"
#include "device_config.h"
#include "connect.h"
#include "asic_reset.h"
#include "asic_init.h"
#include "esp_netif.h"
#include "ble/gatt_service.h"
#include "http_client/http_client.h"
#include "tcp_service/tcp_service.h"
#include "tcp_service/tcp_handler.h"
#include "runtime_error.h"
#include "secret_token.h"
#include "sn_efuse.h"
#include "power_profile.h"
#include "usb_serial_jtag/usb_serial_jtag.h"
#include <time.h>

static GlobalState GLOBAL_STATE;

static const char * TAG = "bitaxe";

static void *cjson_psram_malloc(size_t size)
{
    void *ptr = heap_caps_malloc(size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (ptr == NULL) {
        ptr = heap_caps_malloc(size, MALLOC_CAP_8BIT);
    }
    return ptr;
}

static void cjson_psram_free(void *ptr)
{
    free(ptr);
}

static void init_cjson_psram_hooks(void)
{
    cJSON_Hooks hooks = {
        .malloc_fn = cjson_psram_malloc,
        .free_fn = cjson_psram_free,
    };

    cJSON_InitHooks(&hooks);
}

void app_main(void)
{
    ESP_LOGI(TAG, "Welcome to the bitaxe - FOSS || GTFO!");

    if (!esp_psram_is_initialized()) {
        ESP_LOGE(TAG, "No PSRAM available on ESP32 device!");
        GLOBAL_STATE.psram_is_available = false;
    } else {
        GLOBAL_STATE.psram_is_available = true;
    }

#if CONFIG_EFUSE_BACKFILL_ONLY
    ESP_ERROR_CHECK(asic_hold_reset_low());
    ESP_LOGI(TAG, "RST pin initialized to low");
    ESP_ERROR_CHECK(power_profile_detect());
#endif

    // Init I2C
    ESP_ERROR_CHECK(i2c_bitaxe_init());
    ESP_LOGI(TAG, "I2C initialized successfully");

    // Initialize RST pin to low early to minimize ASIC power consumption
    ESP_ERROR_CHECK(asic_hold_reset_low());
    ESP_LOGI(TAG, "RST pin initialized to low");

    //wait for I2C to init
    vTaskDelay(100 / portTICK_PERIOD_MS);

    //Init ADC
    ADC_init();

    //initialize the ESP32 NVS
    if (nvs_config_init() != ESP_OK){
        ESP_LOGE(TAG, "Failed to init NVS");
        return;
    }

    sn_efuse_sync_boot();

    /* cJSON hooks: prefer PSRAM and fall back to internal heap when needed. */
    init_cjson_psram_hooks();

    if (device_config_init(&GLOBAL_STATE) != ESP_OK) {
        ESP_LOGE(TAG, "Failed to init device config");
        return;
    }

    
    char *secret_key = nvs_config_get_string(NVS_CONFIG_SECRET_KEY);
    if(!secret_key || strlen(secret_key) < 32)
    {
        ESP_LOGI(TAG, "No secret key found in NVS, generating a new one");
        char new_secret_key[128] = {0};
        if (create_secret_key(new_secret_key, sizeof(new_secret_key)) == 0) {
            nvs_config_set_string(NVS_CONFIG_SECRET_KEY, new_secret_key);
            ESP_LOGI(TAG, "Generated and stored new secret key");
        } else {
            ESP_LOGE(TAG, "Failed to generate secret key");
        }
    }
    if (secret_key) {
        free(secret_key);
    }

#if CONFIG_FACTORY_USB_SERIAL_ENABLED
    usb_serial_jtag_init();
#else
    ESP_LOGI(TAG, "Factory USB serial disabled on normal boot by config");
#endif

    if (self_test(&GLOBAL_STATE)) return;
    bool final_test_active = GLOBAL_STATE.SELF_TEST_MODULE.is_active && !GLOBAL_STATE.SELF_TEST_MODULE.is_pt;

    SYSTEM_init_system(&GLOBAL_STATE);

    uint32_t boot_epoch = (uint32_t)time(NULL);
    GLOBAL_STATE.SYSTEM_MODULE.boot_time_valid = boot_epoch >= 1609459200U;
    ESP_LOGI(TAG, "boot_time_valid %s now %lu",
             GLOBAL_STATE.SYSTEM_MODULE.boot_time_valid ? "true" : "false",
             (unsigned long)boot_epoch);

    // init AP and connect to wifi
    wifi_init(&GLOBAL_STATE);

    if (final_test_active) {
        ESP_LOGI(TAG, "Factory final/aging test active, skipping http_client initialization");
    } else {
        // Start HTTP client demo (register/login/heart/update)
        char *base_url = nvs_config_get_string(NVS_CONFIG_HTTP_SERVER_URL);
        if(base_url && strlen(base_url) > 0){
            http_client_init_with_url(base_url, &GLOBAL_STATE);
            ESP_LOGI(TAG, "server loaded");
        } else {
            http_client_init_with_url("http://127.0.0.1", &GLOBAL_STATE);
            ESP_LOGI(TAG, "server loading default");
        }

        if(base_url){
            free(base_url);
            base_url = NULL;
        }

        network_monitor_start(&GLOBAL_STATE);
    }

    if (final_test_active) {
        ESP_LOGI(TAG, "Factory final/aging test active, skipping BLE GATT service initialization");
    } else {
        bool ble_pair_mode = !nvs_config_get_bool(NVS_CONFIG_HTTP_SERVER_BIND_USER);
        ESP_LOGI(TAG, "Initializing GATT service (pair_mode=%d)", ble_pair_mode ? 1 : 0);
        if(ble_pair_mode){
            gatt_service_init(&GLOBAL_STATE, true);
        }else{
            gatt_service_init(&GLOBAL_STATE, false);
        }
        ESP_LOGI(TAG, "GATT service initialization finished");
    }

    SYSTEM_init_peripherals(&GLOBAL_STATE);


    if (xTaskCreate(POWER_MANAGEMENT_task, "power management", 8192, (void *) &GLOBAL_STATE, 10, NULL) != pdPASS) {
        ESP_LOGE(TAG, "Error creating power management task");
    }

    if (!GLOBAL_STATE.SELF_TEST_MODULE.is_active && !runtime_error_start(&GLOBAL_STATE)) {
        ESP_LOGE(TAG, "Error creating runtime error task");
    }

    //start the API for AxeOS
    start_rest_server((void *) &GLOBAL_STATE);

    // start local TCP service (mock handlers) on port 10800
    tcp_handler_set_global_state(&GLOBAL_STATE);
    tcp_service_init();

    if (!nvs_config_get_bool(NVS_CONFIG_HTTP_SERVER_REGISTER)) {
        ESP_LOGI(TAG, "HTTP server register pending, continuing initialization without blocking");
    } else {
        ESP_LOGI(TAG, "HTTP server registered, continuing with initialization");
    }

    // Initialize BAP interface
    esp_err_t bap_ret = BAP_init(&GLOBAL_STATE);
    if (bap_ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to initialize BAP interface: %d", bap_ret);
        // Continue anyway, as BAP is not critical for core functionality
    }

    while (GLOBAL_STATE.SELF_TEST_MODULE.is_active && !GLOBAL_STATE.SELF_TEST_MODULE.is_pt && GLOBAL_STATE.SELF_TEST_MODULE.is_all_finished && !GLOBAL_STATE.SELF_TEST_MODULE.is_breaked) {
        vTaskDelay(100 / portTICK_PERIOD_MS);
    }

    GLOBAL_STATE.POWER_MANAGEMENT_MODULE.disabled = false;

    while (!GLOBAL_STATE.SYSTEM_MODULE.is_connected) {
        vTaskDelay(100 / portTICK_PERIOD_MS);
    }

    if (final_test_active) {
        ESP_LOGI(TAG, "Final test active, skipping SNTP clock sync wait before mining startup");
    } else {
        if (GLOBAL_STATE.SYSTEM_MODULE.lastClockSync == 0) {
            ESP_LOGI(TAG, "Clock sync not ready, continuing startup without blocking");
        } else {
            ESP_LOGI(TAG, "Clock sync ready at startup (epoch=%" PRIu32 ")", GLOBAL_STATE.SYSTEM_MODULE.lastClockSync);
        }
    }

    if (nvs_config_get_u16(NVS_CONFIG_COMMON_WORK_MODE) == 1) {
        if (POWER_MANAGEMENT_should_sleep_now()) {
            ESP_LOGI(TAG, "Startup reconcile: scheduled mode currently in sleep window, entering sleep state");
            SYSTEM_prepare_for_sleep(&GLOBAL_STATE, false);
        }

        while (GLOBAL_STATE.SYSTEM_MODULE.sleep_mode_active) {
            ESP_LOGI(TAG, "Scheduled mode is in sleep window, waiting wake-up before mining startup");
            vTaskDelay(pdMS_TO_TICKS(1000));
        }
    }

    queue_init(&GLOBAL_STATE.stratum_queue);
    queue_init(&GLOBAL_STATE.ASIC_jobs_queue);

    if (asic_initialize(&GLOBAL_STATE, ASIC_INIT_COLD_BOOT, 0) == 0) {
        return;
    }

    if (xTaskCreateWithCaps(stratum_task, "stratum admin", 8192, (void *) &GLOBAL_STATE, 5, NULL, MALLOC_CAP_SPIRAM) != pdPASS &&
        xTaskCreate(stratum_task, "stratum admin", 8192, (void *) &GLOBAL_STATE, 5, NULL) != pdPASS) {
        ESP_LOGE(TAG, "Error creating stratum admin task (PSRAM+internal failed)");
    }
    if (xTaskCreateWithCaps(create_jobs_task, "stratum miner", 8192, (void *) &GLOBAL_STATE, 10, NULL, MALLOC_CAP_SPIRAM) != pdPASS &&
        xTaskCreate(create_jobs_task, "stratum miner", 8192, (void *) &GLOBAL_STATE, 10, NULL) != pdPASS) {
        ESP_LOGE(TAG, "Error creating stratum miner task (PSRAM+internal failed)");
    }
    if (xTaskCreate(ASIC_task, "asic", 8192, (void *) &GLOBAL_STATE, 10, NULL) != pdPASS) {
        ESP_LOGE(TAG, "Error creating asic task");
    }
    if (xTaskCreate(ASIC_result_task, "asic result", 8192, (void *) &GLOBAL_STATE, 15, NULL) != pdPASS) {
        ESP_LOGE(TAG, "Error creating asic result task");
    }
    if (xTaskCreateWithCaps(hashrate_monitor_task, "hashrate monitor", 8192, (void *) &GLOBAL_STATE, 5, NULL, MALLOC_CAP_SPIRAM) != pdPASS &&
        xTaskCreate(hashrate_monitor_task, "hashrate monitor", 8192, (void *) &GLOBAL_STATE, 5, NULL) != pdPASS) {
        ESP_LOGE(TAG, "Error creating hashrate monitor task (PSRAM+internal failed)");
    }
    if (xTaskCreateWithCaps(statistics_task, "statistics", 8192, (void *) &GLOBAL_STATE, 3, NULL, MALLOC_CAP_SPIRAM) != pdPASS &&
        xTaskCreate(statistics_task, "statistics", 8192, (void *) &GLOBAL_STATE, 3, NULL) != pdPASS) {
        ESP_LOGE(TAG, "Error creating statistics task (PSRAM+internal failed)");
    }
}
