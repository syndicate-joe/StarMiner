#include "startup_cooling.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_psram.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <inttypes.h>
#include <stdlib.h>
#include <math.h>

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
#include "input.h"
#include "screen.h"
#include "factory/final_test_service.h"
#include "factory/factory_settings.h"
#include "voltage_tuning.h"
#include "voltage_tuning_config.h"
#include "factory/aging_temperature_history.h"
#include "self_test/factory_protocol.h"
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

static void runtime_start(GlobalState *state, bool judge_task_failed);

void app_main(void)
{
    GLOBAL_STATE.POWER_MANAGEMENT_MODULE.ambi_temp = NAN;
    GLOBAL_STATE.POWER_MANAGEMENT_MODULE.ambi_temp_init = NAN;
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

    // Load persisted history on main's internal stack, before protocol tasks start.
    esp_err_t history_err = aging_temp_history_load_boot_cache();
    if (history_err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to cache aging history: %s", esp_err_to_name(history_err));
    }

    sn_efuse_sync_boot();

    /* cJSON hooks: prefer PSRAM and fall back to internal heap when needed. */
    init_cjson_psram_hooks();

    if (device_config_init(&GLOBAL_STATE) != ESP_OK) {
        ESP_LOGE(TAG, "Failed to init device config");
        return;
    }
    if (device_config_is_hw_version_v5()) {
        esp_err_t fan_err = nvs_config_init_min_fan_speed(FAN_DEFAULT_MIN_PERCENT_V5);
        if (fan_err != ESP_OK) ESP_LOGE(TAG, "Failed to initialize minimum fan speed: %s", esp_err_to_name(fan_err));
    }
    voltage_tuning_config_load_aging_boot();

    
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

    SYSTEM_init_system(&GLOBAL_STATE);
    if (final_test_service_init(&GLOBAL_STATE) != ESP_OK) {
        // A test with history enabled reports 904 during preparation; do not reboot here.
        ESP_LOGE(TAG, "Aging service/history initialization incomplete");
    }
    bool boot_peripherals_ready = SYSTEM_init_boot_peripherals(&GLOBAL_STATE) == ESP_OK;
    if (!boot_peripherals_ready) {
        ESP_LOGE(TAG, "Boot display/input unavailable; continue without boot mode menu");
    }

    self_test_boot_request_t boot_request = SELF_TEST_BOOT_REQUEST_NONE;
#if !CONFIG_EFUSE_BACKFILL_ONLY
    if (boot_peripherals_ready && !nvs_config_get_bool(NVS_CONFIG_SELF_TEST) && input_is_pressed()) {
        vTaskDelay(pdMS_TO_TICKS(50));
        if (input_is_pressed()) {
            screen_boot_mode_t selected_mode = screen_select_boot_mode(&GLOBAL_STATE);
            if (selected_mode == SCREEN_BOOT_MODE_PT) {
                boot_request = SELF_TEST_BOOT_REQUEST_FACTORY;
            } else if (selected_mode == SCREEN_BOOT_MODE_FT2) {
                boot_request = SELF_TEST_BOOT_REQUEST_OFFLINE_AGING;
            }
        }
    }
#endif

    factory_protocol_init(&GLOBAL_STATE);
    usb_serial_jtag_init();
    ESP_LOGI(TAG, "Factory USB protocol initialized for this boot");

    if (self_test(&GLOBAL_STATE, boot_request)) return;
    if (GLOBAL_STATE.SELF_TEST_MODULE.is_active && !GLOBAL_STATE.SELF_TEST_MODULE.is_pt) {
        esp_err_t err = final_test_service_start_task(&GLOBAL_STATE, runtime_start, false);
        if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
            // Main has an internal stack: publish the failure without starting mining.
            runtime_start(&GLOBAL_STATE, true);
        }
        return;
    }
    // Only this branch is ordinary operation. PT/FT/FT2 retain the default deny policy.
    wifi_allow_softap_in_normal_mode();
    runtime_start(&GLOBAL_STATE, false);
}

// Normal mode stays on main; FT startup and judging share one internal-stack task.
static void runtime_start(GlobalState *state, bool judge_task_failed)
{
    (void)state; // This runtime is tied to the application's single GLOBAL_STATE.
    bool final_test_active = GLOBAL_STATE.SELF_TEST_MODULE.is_active && !GLOBAL_STATE.SELF_TEST_MODULE.is_pt;
    // Early failures/forced stop may clear queues before ASIC initialization.
    queue_init(&GLOBAL_STATE.stratum_queue);
    queue_init(&GLOBAL_STATE.ASIC_jobs_queue);

    uint32_t boot_epoch = (uint32_t)time(NULL);
    GLOBAL_STATE.SYSTEM_MODULE.boot_time_valid = boot_epoch >= 1609459200U;
    ESP_LOGI(TAG, "boot_time_valid %s now %lu",
             GLOBAL_STATE.SYSTEM_MODULE.boot_time_valid ? "true" : "false",
             (unsigned long)boot_epoch);

    // init AP and connect to wifi
    wifi_init(&GLOBAL_STATE);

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

    esp_err_t runtime_peripherals_err = SYSTEM_init_runtime_peripherals(&GLOBAL_STATE);
    if (runtime_peripherals_err != ESP_OK) {
        ESP_LOGE(TAG, "Runtime peripheral initialization incomplete; continue for mode-specific diagnosis");
    }

    input_set_callbacks(GLOBAL_STATE.SYSTEM_MODULE.is_screen_active ? screen_button_press : NULL,
                        SYSTEM_factory_reset);

    if (final_test_active) {
        if (final_test_service_prepare_session(&GLOBAL_STATE,
                                               GLOBAL_STATE.SYSTEM_MODULE.is_screen_active,
                                               512) != ESP_OK) {
            ESP_LOGE(TAG, "Failed to prepare online final-test session");
            factory_settings_set_final_status(true, false, voltage_tuning_get_aging_status(),
                                              FINAL_TEST_FAN_MODE_UNKNOWN);
            return;
        }
        GLOBAL_STATE.SELF_TEST_MODULE.aging_ready = true;
        if (judge_task_failed && !GLOBAL_STATE.SELF_TEST_MODULE.is_all_finished) {
            final_test_service_force_finish(FINAL_TEST_ERROR_INITIALIZATION, "judge_task_create=no_memory");
            final_test_service_run_judge(&GLOBAL_STATE, NULL, NULL);
        }
    }

    if (!(final_test_active && GLOBAL_STATE.SELF_TEST_MODULE.is_all_finished) &&
        xTaskCreate(POWER_MANAGEMENT_task, "power management", 8192, (void *) &GLOBAL_STATE, 10, NULL) != pdPASS) {
        ESP_LOGE(TAG, "Error creating power management task");
        __atomic_store_n(&GLOBAL_STATE.POWER_MANAGEMENT_MODULE.power_task_failed, true, __ATOMIC_RELEASE);
    }

    if (!GLOBAL_STATE.SELF_TEST_MODULE.is_active && !runtime_error_start(&GLOBAL_STATE)) {
        ESP_LOGE(TAG, "Error creating runtime error task");
    }

    //start the API for AxeOS
    start_rest_server((void *) &GLOBAL_STATE);

    // Start cloud login after the Web server has attempted to mount WWW.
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

    if (final_test_active && GLOBAL_STATE.SELF_TEST_MODULE.is_all_finished) {
        return;
    }

    GLOBAL_STATE.POWER_MANAGEMENT_MODULE.disabled = false;

    if (final_test_active) {
        if (!final_test_service_wait_for_network(&GLOBAL_STATE)) {
            final_test_service_run_judge(&GLOBAL_STATE, NULL, NULL);
            return;
        }
    } else {
        while (!GLOBAL_STATE.SYSTEM_MODULE.is_connected) {
            vTaskDelay(100 / portTICK_PERIOD_MS);
        }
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

    if (!final_test_active && nvs_config_get_u16(NVS_CONFIG_COMMON_WORK_MODE) == 1 &&
        POWER_MANAGEMENT_should_sleep_now()) {
        ESP_LOGI(TAG, "Startup reconcile: scheduled mode currently in sleep window, entering sleep state");
        SYSTEM_prepare_for_sleep(&GLOBAL_STATE, false);
    }

    if (final_test_active && final_test_service_stop_requested()) {
        final_test_service_run_judge(&GLOBAL_STATE, NULL, NULL);
        return;
    }
    if (!startup_cooling_wait(&GLOBAL_STATE) || GLOBAL_STATE.POWER_MANAGEMENT_MODULE.power_task_failed) {
        GLOBAL_STATE.POWER_MANAGEMENT_MODULE.disabled = true;
        if (final_test_active) {
            startup_cooling_report_failure(&GLOBAL_STATE);
            final_test_service_run_judge(&GLOBAL_STATE, NULL, NULL);
        }
        return;
    }
    if (final_test_active) {
        final_test_service_asic_initialization_started(&GLOBAL_STATE, 512);
    }
    bool asic_initialization_success;
    do {
        while (!final_test_active && GLOBAL_STATE.SYSTEM_MODULE.sleep_mode_active) {
            ESP_LOGI(TAG, "Sleep active, waiting for wake-up before ASIC initialization");
            vTaskDelay(pdMS_TO_TICKS(1000));
        }
        asic_initialization_success = asic_initialize(&GLOBAL_STATE, ASIC_INIT_COLD_BOOT, 0) != 0;
        // Sleep at the handoff leaves the captured temperature and startup pending.
    } while (!final_test_active && !asic_initialization_success &&
             !startup_cooling_blocks_power(&GLOBAL_STATE) && startup_cooling_is_starting(&GLOBAL_STATE));
    if (final_test_active) {
        final_test_service_asic_initialization_completed(&GLOBAL_STATE, asic_initialization_success);
    }
    if (!asic_initialization_success) {
        if (!final_test_active) {
            return;
        }
        ESP_LOGE(TAG, "Online aging ASIC initialization failed; publish 904 without starting mining tasks");
        final_test_service_run_judge(&GLOBAL_STATE, NULL, NULL);
        return;
    }
    if (final_test_active && final_test_service_stop_requested()) {
        final_test_service_run_judge(&GLOBAL_STATE, NULL, NULL);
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
    if (final_test_active) {
        final_test_service_run_judge(&GLOBAL_STATE, NULL, NULL);
    }
}
