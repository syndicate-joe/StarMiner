#include "startup_cooling.h"
#include <inttypes.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <sys/time.h>

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "driver/gpio.h"
#include "esp_log.h"
#include "esp_check.h"

#include "driver/gpio.h"
#include "esp_app_desc.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "lwip/inet.h"

#include "system.h"
#include "i2c_bitaxe.h"
#include "INA260.h"
#include "adc.h"
#include "connect.h"
#include "nvs_config.h"
#include "display.h"
#include "input.h"
#include "screen.h"
#include "vcore.h"
#include "voltage_tuning.h"
#include "thermal.h"
#include "utils.h"
#include "asic_reset.h"
#include "stratum_task.h"
#include "work_queue.h"
#include "http_client/http_client.h"
#include "network_monitor.h"
#include "factory/factory_settings.h"

static const char * TAG = "system";
static const uint32_t CLOCK_SYNC_VALID_EPOCH = 1700000000U;
static const int64_t IDENTIFY_DURATION_US = 30000000LL;
static portMUX_TYPE s_identify_mux = portMUX_INITIALIZER_UNLOCKED;
static portMUX_TYPE s_power_restart_mux = portMUX_INITIALIZER_UNLOCKED;

void SYSTEM_set_identify(SystemModule *module, bool enabled)
{
    portENTER_CRITICAL(&s_identify_mux);
    module->identify_deadline_us = enabled ? esp_timer_get_time() + IDENTIFY_DURATION_US : 0;
    portEXIT_CRITICAL(&s_identify_mux);
}

bool SYSTEM_toggle_identify(SystemModule *module)
{
    portENTER_CRITICAL(&s_identify_mux);
    const int64_t now = esp_timer_get_time();
    const bool enabled = module->identify_deadline_us <= now;
    module->identify_deadline_us = enabled ? now + IDENTIFY_DURATION_US : 0;
    portEXIT_CRITICAL(&s_identify_mux);
    return enabled;
}

bool SYSTEM_identify_active(const SystemModule *module)
{
    if (!module) return false;
    portENTER_CRITICAL(&s_identify_mux);
    const int64_t deadline = module->identify_deadline_us;
    portEXIT_CRITICAL(&s_identify_mux);
    return deadline > esp_timer_get_time();
}

LedStatus SYSTEM_get_led_status(const SystemModule *module)
{
    if (!module) return LED_STATUS_NORMAL;
    return SYSTEM_identify_active(module) ? LED_STATUS_FLASH : module->base_led_status;
}

//local function prototypes
static esp_err_t ensure_overheat_mode_config();
static void system_reset_pool_config_to_factory_defaults(void);

void SYSTEM_init_system(GlobalState * GLOBAL_STATE)
{
    SystemModule * module = &GLOBAL_STATE->SYSTEM_MODULE;

    module->screen_page = 0;
    module->shares_accepted = 0;
    module->shares_rejected = 0;
    module->current_hashrate = 0.0f;
    module->hashrate_average = 0.0f;
    module->hashrate_1m = 0.0f;
    module->hashrate_10m = 0.0f;
    module->hashrate_1h = 0.0f;
    module->hashrate_8c = 0.0f;
    module->hashrate_8c_average = 0.0f;
    module->error_percentage = 0.0f;
    module->error_percentage_average = 0.0f;
    module->error_percentage_1m = 0.0f;
    module->error_percentage_10m = 0.0f;
    module->best_nonce_diff = nvs_config_get_u64(NVS_CONFIG_BEST_DIFF);
    module->best_session_nonce_diff = 0;
    module->start_time = esp_timer_get_time();
    time_t now = time(NULL);
    module->lastClockSync = (now >= CLOCK_SYNC_VALID_EPOCH) ? (uint32_t)now : 0;
    module->boot_time_valid = false;
    module->block_found = false;
    module->identify_deadline_us = 0;
    module->sleep_fan_fullspeed_time_ms = 0;
    module->base_led_status = LED_STATUS_NORMAL;
    module->is_firmware_update = false;
    module->upgrade_report_to_server = false;
    module->firmware_update_filename[0] = '\0';
    module->firmware_update_status[0] = '\0';
    module->upgrade_status[0] = '\0';
    module->upgrade_errcode = 0;
    module->upgrade_progress = 0;
    module->upgrade_current_bytes = 0;
    module->upgrade_total_bytes = 0;
    module->upgrade_hw_version[0] = '\0';
    module->upgrade_sdk_version[0] = '\0';
    module->upgrade_app_version[0] = '\0';
    module->upgrade_model[0] = '\0';

    SelfTestUiModule *self_test_ui = &GLOBAL_STATE->SELF_TEST_UI_MODULE;
    self_test_ui->error_msg = NULL;
    self_test_ui->message = NULL;
    self_test_ui->result = NULL;
    self_test_ui->finished = NULL;
    self_test_ui->text_mutex = xSemaphoreCreateMutexStatic(&self_test_ui->text_mutex_storage);
    if (self_test_ui->text_mutex == NULL) {
        ESP_LOGE(TAG, "Failed to create self-test UI text mutex");
    }
    
    // Initialize network address strings
    strcpy(module->ip_addr_str, "");
    strcpy(module->ipv6_addr_str, "");
    strcpy(module->wifi_status, "Initializing...");
    module->wifi_rssi_dbm = -128;
    module->control_enable = true;
    module->sleep_mode_active = false;
    module->manual_power_restart_pending = false;
    
    // set the pool url
    module->pool_url = nvs_config_get_string(NVS_CONFIG_STRATUM_URL);
    module->fallback_pool_url = nvs_config_get_string(NVS_CONFIG_FALLBACK_STRATUM_URL);

    // set the pool port
    module->pool_port = nvs_config_get_u16(NVS_CONFIG_STRATUM_PORT);
    module->fallback_pool_port = nvs_config_get_u16(NVS_CONFIG_FALLBACK_STRATUM_PORT);

    // set the pool tls
    module->pool_tls = nvs_config_get_u16(NVS_CONFIG_STRATUM_TLS);
    module->fallback_pool_tls = nvs_config_get_u16(NVS_CONFIG_FALLBACK_STRATUM_TLS);

    // set the pool cert
    module->pool_cert = nvs_config_get_string(NVS_CONFIG_STRATUM_CERT);
    module->fallback_pool_cert = nvs_config_get_string(NVS_CONFIG_FALLBACK_STRATUM_CERT);
    module->pool_is_other_coin = strcmp(nvs_config_get_pool_coin_type(false), "BTC") != 0;
    module->fallback_pool_is_other_coin = strcmp(nvs_config_get_pool_coin_type(true), "BTC") != 0;

    // set the pool user
    module->pool_user = nvs_config_get_string(NVS_CONFIG_STRATUM_USER);
    module->fallback_pool_user = nvs_config_get_string(NVS_CONFIG_FALLBACK_STRATUM_USER);

    // set the pool password
    module->pool_pass = nvs_config_get_string(NVS_CONFIG_STRATUM_PASS);
    module->fallback_pool_pass = nvs_config_get_string(NVS_CONFIG_FALLBACK_STRATUM_PASS);

    // set the pool difficulty
    module->pool_difficulty = nvs_config_get_u16(NVS_CONFIG_STRATUM_DIFFICULTY);
    module->fallback_pool_difficulty = nvs_config_get_u16(NVS_CONFIG_FALLBACK_STRATUM_DIFFICULTY);

    // set the pool extranonce subscribe
    module->pool_extranonce_subscribe = nvs_config_get_bool(NVS_CONFIG_STRATUM_EXTRANONCE_SUBSCRIBE);
    module->fallback_pool_extranonce_subscribe = nvs_config_get_bool(NVS_CONFIG_FALLBACK_STRATUM_EXTRANONCE_SUBSCRIBE);

    // use fallback stratum
    module->use_fallback_stratum = nvs_config_get_bool(NVS_CONFIG_USE_FALLBACK_STRATUM);

    // set based on config
    module->is_using_fallback = module->use_fallback_stratum;

    // Initialize pool connection info
    strcpy(module->pool_connection_info, "Not Connected");

    // Initialize overheat_mode
    module->overheat_mode = nvs_config_get_bool(NVS_CONFIG_OVERHEAT_MODE);
    ESP_LOGI(TAG, "Initial overheat_mode value: %d", module->overheat_mode);

    //Initialize power_fault fault mode
    module->power_fault = 0;

    // set the best diff string
    suffixString(module->best_nonce_diff, module->best_diff_string, DIFF_STRING_SIZE, 0);
    suffixString(module->best_session_nonce_diff, module->best_session_diff_string, DIFF_STRING_SIZE, 0);

    // Initialize mutexes
    pthread_mutex_init(&GLOBAL_STATE->valid_jobs_lock, NULL);
    pthread_mutex_init(&GLOBAL_STATE->transport_lock, NULL);
}

static esp_err_t system_clear_tuning_memory_on_worker(void *context)
{
    (void)context;
    return voltage_tuning_clear_memory();
}

void SYSTEM_factory_reset_with_restart(bool restart_after_reset)
{
    // Stop stale tuning writes and erase Flash on the existing internal-stack NVS worker.
    esp_err_t err = nvs_config_run_sync(system_clear_tuning_memory_on_worker, NULL);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to clear voltage tuning memory during factory reset: %s", esp_err_to_name(err));
    }
    nvs_config_set_string(NVS_CONFIG_WIFI_SSID, "");
    nvs_config_set_string(NVS_CONFIG_WIFI_PASS, "");
    system_reset_pool_config_to_factory_defaults();
    nvs_config_set_string(NVS_CONFIG_SECRET_KEY, "");
    nvs_config_set_string(NVS_CONFIG_HTTP_SERVER_URL, "https://warranty.ustarminer.com");
    nvs_config_set_bool(NVS_CONFIG_HTTP_SERVER_REGISTER, false);
    nvs_config_set_bool(NVS_CONFIG_HTTP_SERVER_BIND_USER, false);
    nvs_config_set_bool(NVS_CONFIG_OVERHEAT_MODE, false);
    nvs_config_set_u16(NVS_CONFIG_VOLTAGE_TUNING_EVAL_S, VOLTAGE_TUNING_EVAL_NORMAL_MIN_S);
    nvs_config_set_bool(NVS_CONFIG_AUTO_FAN_SPEED, true);
    nvs_config_set_u16(NVS_CONFIG_TEMP_TARGET, 60);
    nvs_config_set_u16(NVS_CONFIG_MANUAL_FAN_SPEED, 100);
    nvs_config_set_u16(NVS_CONFIG_COMMON_WORK_MODE, 0);
    nvs_config_set_u16(NVS_CONFIG_COMMON_SCHEDULED_ON_HOUR, 0);
    nvs_config_set_u16(NVS_CONFIG_COMMON_SCHEDULED_ON_MIN, 0);
    nvs_config_set_u16(NVS_CONFIG_COMMON_SCHEDULED_ON_SEC, 0);
    nvs_config_set_u16(NVS_CONFIG_COMMON_SCHEDULED_OFF_HOUR, 0);
    nvs_config_set_u16(NVS_CONFIG_COMMON_SCHEDULED_OFF_MIN, 0);
    nvs_config_set_u16(NVS_CONFIG_COMMON_SCHEDULED_OFF_SEC, 0);
    nvs_config_set_u16(NVS_CONFIG_COMMON_SCHEDULED1_ON_HOUR, 0);
    nvs_config_set_u16(NVS_CONFIG_COMMON_SCHEDULED1_ON_MIN, 0);
    nvs_config_set_u16(NVS_CONFIG_COMMON_SCHEDULED1_ON_SEC, 0);
    nvs_config_set_u16(NVS_CONFIG_COMMON_SCHEDULED1_OFF_HOUR, 0);
    nvs_config_set_u16(NVS_CONFIG_COMMON_SCHEDULED1_OFF_MIN, 0);
    nvs_config_set_u16(NVS_CONFIG_COMMON_SCHEDULED1_OFF_SEC, 0);
    nvs_config_set_u16(NVS_CONFIG_COMMON_SCHEDULED2_ON_HOUR, 0);
    nvs_config_set_u16(NVS_CONFIG_COMMON_SCHEDULED2_ON_MIN, 0);
    nvs_config_set_u16(NVS_CONFIG_COMMON_SCHEDULED2_ON_SEC, 0);
    nvs_config_set_u16(NVS_CONFIG_COMMON_SCHEDULED2_OFF_HOUR, 0);
    nvs_config_set_u16(NVS_CONFIG_COMMON_SCHEDULED2_OFF_MIN, 0);
    nvs_config_set_u16(NVS_CONFIG_COMMON_SCHEDULED2_OFF_SEC, 0);
    nvs_config_set_u16(NVS_CONFIG_COMMON_SCHEDULED3_ON_HOUR, 0);
    nvs_config_set_u16(NVS_CONFIG_COMMON_SCHEDULED3_ON_MIN, 0);
    nvs_config_set_u16(NVS_CONFIG_COMMON_SCHEDULED3_ON_SEC, 0);
    nvs_config_set_u16(NVS_CONFIG_COMMON_SCHEDULED3_OFF_HOUR, 0);
    nvs_config_set_u16(NVS_CONFIG_COMMON_SCHEDULED3_OFF_MIN, 0);
    nvs_config_set_u16(NVS_CONFIG_COMMON_SCHEDULED3_OFF_SEC, 0);
    nvs_config_set_u16(NVS_CONFIG_COMMON_SCHEDULED4_ON_HOUR, 0);
    nvs_config_set_u16(NVS_CONFIG_COMMON_SCHEDULED4_ON_MIN, 0);
    nvs_config_set_u16(NVS_CONFIG_COMMON_SCHEDULED4_ON_SEC, 0);
    nvs_config_set_u16(NVS_CONFIG_COMMON_SCHEDULED4_OFF_HOUR, 0);
    nvs_config_set_u16(NVS_CONFIG_COMMON_SCHEDULED4_OFF_MIN, 0);
    nvs_config_set_u16(NVS_CONFIG_COMMON_SCHEDULED4_OFF_SEC, 0);
    nvs_config_set_u16(NVS_CONFIG_COMMON_SCHEDULED5_ON_HOUR, 0);
    nvs_config_set_u16(NVS_CONFIG_COMMON_SCHEDULED5_ON_MIN, 0);
    nvs_config_set_u16(NVS_CONFIG_COMMON_SCHEDULED5_ON_SEC, 0);
    nvs_config_set_u16(NVS_CONFIG_COMMON_SCHEDULED5_OFF_HOUR, 0);
    nvs_config_set_u16(NVS_CONFIG_COMMON_SCHEDULED5_OFF_MIN, 0);
    nvs_config_set_u16(NVS_CONFIG_COMMON_SCHEDULED5_OFF_SEC, 0);
    nvs_config_set_float(NVS_CONFIG_FACTORY_PT_FREQ, FACTORY_AGING_DEFAULT_FREQUENCY_MHZ);
    nvs_config_set_u16(NVS_CONFIG_FACTORY_PT_VOLTAGE, FACTORY_AGING_DEFAULT_VOLTAGE_MV);
    nvs_config_set_bool(NVS_CONFIG_FACTORY_FINAL_TEST_TEMP_HISTORY_ENABLED, false);
    nvs_config_set_u16(NVS_CONFIG_FACTORY_FINAL_TEST_TEMP_HISTORY_INTERVAL, 1);
    if (restart_after_reset) {
        ESP_LOGI(TAG, "Factory reset complete. Restarting...");
        vTaskDelay(2000 / portTICK_PERIOD_MS);
        esp_restart();
    } else {
        ESP_LOGI(TAG, "Factory reset complete without restart");
    }
}

static void system_reset_pool_config_to_factory_defaults(void)
{
    const char *default_pool_user = "bc1qnp980s5fpp8l94p5cvttmtdqy8rvrq74qly2yrfmzkdsntqzlc5qkc4rkq.bitaxe";

    nvs_config_set_string(NVS_CONFIG_STRATUM_URL, "public-pool.io");
    nvs_config_set_u16(NVS_CONFIG_STRATUM_PORT, 21496);
    nvs_config_set_u16(NVS_CONFIG_STRATUM_TLS, 0);
    nvs_config_set_string(NVS_CONFIG_STRATUM_CERT, "x");
    nvs_config_set_string(NVS_CONFIG_STRATUM_COIN_TYPE, "BTC");
    nvs_config_set_string(NVS_CONFIG_STRATUM_USER, default_pool_user);
    nvs_config_set_string(NVS_CONFIG_STRATUM_PASS, "x");
    nvs_config_set_u16(NVS_CONFIG_STRATUM_DIFFICULTY, 1000);
    nvs_config_set_bool(NVS_CONFIG_STRATUM_EXTRANONCE_SUBSCRIBE, false);

    nvs_config_set_string(NVS_CONFIG_FALLBACK_STRATUM_URL, "solo.ckpool.org");
    nvs_config_set_u16(NVS_CONFIG_FALLBACK_STRATUM_PORT, 3333);
    nvs_config_set_u16(NVS_CONFIG_FALLBACK_STRATUM_TLS, 0);
    nvs_config_set_string(NVS_CONFIG_FALLBACK_STRATUM_CERT, "x");
    nvs_config_set_string(NVS_CONFIG_FALLBACK_STRATUM_COIN_TYPE, "BTC");
    nvs_config_set_string(NVS_CONFIG_FALLBACK_STRATUM_USER, default_pool_user);
    nvs_config_set_string(NVS_CONFIG_FALLBACK_STRATUM_PASS, "x");
    nvs_config_set_u16(NVS_CONFIG_FALLBACK_STRATUM_DIFFICULTY, 1000);
    nvs_config_set_bool(NVS_CONFIG_FALLBACK_STRATUM_EXTRANONCE_SUBSCRIBE, false);
    nvs_config_set_bool(NVS_CONFIG_USE_FALLBACK_STRATUM, false);
}

void SYSTEM_factory_reset(void)
{
    SYSTEM_factory_reset_with_restart(true);
}

static void system_clear_valid_jobs(GlobalState *GLOBAL_STATE)
{
    if (!GLOBAL_STATE || !GLOBAL_STATE->valid_jobs) {
        return;
    }
    pthread_mutex_lock(&GLOBAL_STATE->valid_jobs_lock);
    for (int i = 0; i < 128; i += 4) {
        GLOBAL_STATE->valid_jobs[i] = 0;
    }
    pthread_mutex_unlock(&GLOBAL_STATE->valid_jobs_lock);
}

static void system_reset_runtime_state_for_sleep(GlobalState *GLOBAL_STATE)
{
    if (!GLOBAL_STATE) {
        return;
    }

    SystemModule *module = &GLOBAL_STATE->SYSTEM_MODULE;
    module->start_time = esp_timer_get_time();
    module->current_hashrate = 0.0f;
    module->hashrate_average = 0.0f;
    module->hashrate_1m = 0.0f;
    module->hashrate_10m = 0.0f;
    module->hashrate_1h = 0.0f;
    module->hashrate_8c = 0.0f;
    module->hashrate_8c_average = 0.0f;
    module->error_percentage = 0.0f;
    module->error_percentage_average = 0.0f;
    module->error_percentage_1m = 0.0f;
    module->error_percentage_10m = 0.0f;
    module->shares_accepted = 0;
    module->shares_rejected = 0;
    module->work_received = 0;
    module->rejected_reason_stats_count = 0;
    memset(module->rejected_reason_stats, 0, sizeof(module->rejected_reason_stats));
    module->best_session_nonce_diff = 0;
    suffixString(module->best_session_nonce_diff, module->best_session_diff_string, DIFF_STRING_SIZE, 0);
    module->block_found = false;
    network_monitor_reset_block_confirm();
    module->response_time = 0.0;
    module->is_using_fallback = false;
    snprintf(module->pool_connection_info, sizeof(module->pool_connection_info), "%s", "Sleep");

    GLOBAL_STATE->pool_difficulty = 0;
    GLOBAL_STATE->new_set_mining_difficulty_msg = false;
    GLOBAL_STATE->new_stratum_version_rolling_msg = false;
}

void SYSTEM_prepare_for_sleep(GlobalState *GLOBAL_STATE, bool reset_runtime_state)
{
    if (!GLOBAL_STATE) {
        return;
    }

    SystemModule *module = &GLOBAL_STATE->SYSTEM_MODULE;
    module->control_enable = false;
    module->sleep_mode_active = true;
    module->sleep_fan_fullspeed_time_ms = 30000;

    GLOBAL_STATE->abandon_work = 1;
    GLOBAL_STATE->ASIC_initalized = false;
    GLOBAL_STATE->POWER_MANAGEMENT_MODULE.disabled = true;

    if (reset_runtime_state) {
        system_reset_runtime_state_for_sleep(GLOBAL_STATE);
    }

    if (VCORE_set_voltage(GLOBAL_STATE, 0.0f) != ESP_OK) {
        ESP_LOGW(TAG, "VCORE_set_voltage(0) failed when preparing sleep");
    }

    (void)stratum_close_connection_for_upgrade(GLOBAL_STATE, 3000);
    queue_clear(&GLOBAL_STATE->stratum_queue);
    ASIC_jobs_queue_clear(&GLOBAL_STATE->ASIC_jobs_queue);
    system_clear_valid_jobs(GLOBAL_STATE);

    if (asic_hold_reset_low() != ESP_OK) {
        ESP_LOGW(TAG, "asic_hold_reset_low failed when preparing sleep");
    }
}

void SYSTEM_prepare_for_power_restart(GlobalState *GLOBAL_STATE)
{
    if (!GLOBAL_STATE) {
        return;
    }

    SystemModule *module = &GLOBAL_STATE->SYSTEM_MODULE;
    module->control_enable = false;
    module->sleep_mode_active = false;
    module->sleep_fan_fullspeed_time_ms = 0;

    GLOBAL_STATE->abandon_work = 0;
    // This path reboots shortly afterwards. Startup power belongs to ASIC initialization.
    GLOBAL_STATE->ASIC_initalized = false;
    GLOBAL_STATE->POWER_MANAGEMENT_MODULE.disabled = false;
    voltage_tuning_invalidate();
}

void SYSTEM_prepare_for_power_on_restart(GlobalState *GLOBAL_STATE)
{
    if (!GLOBAL_STATE) {
        return;
    }

    SystemModule *module = &GLOBAL_STATE->SYSTEM_MODULE;
    module->control_enable = false;
    module->sleep_mode_active = false;
    module->sleep_fan_fullspeed_time_ms = 0;

    GLOBAL_STATE->abandon_work = 0;
    GLOBAL_STATE->ASIC_initalized = false;
    GLOBAL_STATE->POWER_MANAGEMENT_MODULE.disabled = false;
}

void SYSTEM_mark_manual_power_restart(GlobalState *state)
{
    if (!state) return;

    portENTER_CRITICAL(&s_power_restart_mux);
    state->SYSTEM_MODULE.manual_power_restart_pending = true;
    portEXIT_CRITICAL(&s_power_restart_mux);
}

bool SYSTEM_resume_scheduled_power_on(GlobalState *state)
{
    portENTER_CRITICAL(&s_power_restart_mux);
    const bool resume = state->SYSTEM_MODULE.sleep_mode_active && !state->SYSTEM_MODULE.manual_power_restart_pending;
    if (resume) {
        SYSTEM_prepare_for_power_on_restart(state);
    }
    portEXIT_CRITICAL(&s_power_restart_mux);
    return resume;
}

void SYSTEM_restart_now(void)
{
    esp_restart();
}

void SYSTEM_restart(GlobalState *GLOBAL_STATE)
{
    SYSTEM_prepare_for_power_on_restart(GLOBAL_STATE);
    (void)http_set_task_short_heart();
    ESP_LOGW(TAG, "System restart requested, rebooting in 200 ms");
    vTaskDelay(pdMS_TO_TICKS(200));
    esp_restart();
}

void SYSTEM_restart_after_delay_ms(uint32_t delay_ms)
{
    ESP_LOGW(TAG, "System restart requested, rebooting in %" PRIu32 " ms", delay_ms);
    http_set_task_short_heart();
    vTaskDelay(pdMS_TO_TICKS(delay_ms));
    esp_restart();
}

esp_err_t SYSTEM_init_boot_peripherals(GlobalState *GLOBAL_STATE)
{
    ESP_RETURN_ON_ERROR(gpio_install_isr_service(0), TAG, "Error installing ISR service");
    ESP_RETURN_ON_ERROR(display_init(GLOBAL_STATE), TAG, "Display init failed!");
    ESP_RETURN_ON_ERROR(input_init(NULL, NULL), TAG, "Input init failed!");
    ESP_LOGI(TAG, "Boot display/input initialized");
    return ESP_OK;
}

esp_err_t SYSTEM_init_runtime_peripherals(GlobalState *GLOBAL_STATE)
{
    esp_err_t first_error = ESP_OK;
    esp_err_t err;

    err = VCORE_init(GLOBAL_STATE);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "VCORE init failed: %s", esp_err_to_name(err));
        first_error = err;
    }

    err = Thermal_init(&GLOBAL_STATE->DEVICE_CONFIG);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Thermal init failed: %s", esp_err_to_name(err));
        if (first_error == ESP_OK) first_error = err;
    }

    err = startup_cooling_begin(GLOBAL_STATE, first_error);
    if (err != ESP_OK && first_error == ESP_OK) first_error = err;

    vTaskDelay(pdMS_TO_TICKS(500));

    err = ensure_overheat_mode_config();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to ensure overheat_mode config: %s", esp_err_to_name(err));
        if (first_error == ESP_OK) first_error = err;
    }

    err = screen_start(GLOBAL_STATE);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Screen start failed: %s", esp_err_to_name(err));
        if (first_error == ESP_OK) first_error = err;
    }

    ESP_LOGI(TAG, "Runtime power/thermal/screen initialization complete (result=%s)",
             esp_err_to_name(first_error));
    return first_error;
}

void SYSTEM_notify_accepted_share(GlobalState * GLOBAL_STATE)
{
    SystemModule * module = &GLOBAL_STATE->SYSTEM_MODULE;

    module->shares_accepted++;
}

static int compare_rejected_reason_stats(const void *a, const void *b) {
    const RejectedReasonStat *ea = a;
    const RejectedReasonStat *eb = b;
    return (eb->count > ea->count) - (ea->count > eb->count);
}

void SYSTEM_notify_rejected_share(GlobalState * GLOBAL_STATE, char * error_msg)
{
    SystemModule * module = &GLOBAL_STATE->SYSTEM_MODULE;

    module->shares_rejected++;

    for (int i = 0; i < module->rejected_reason_stats_count; i++) {
        if (strncmp(module->rejected_reason_stats[i].message, error_msg, sizeof(module->rejected_reason_stats[i].message) - 1) == 0) {
            module->rejected_reason_stats[i].count++;
            return;
        }
    }

    if (module->rejected_reason_stats_count < sizeof(module->rejected_reason_stats)) {
        strncpy(module->rejected_reason_stats[module->rejected_reason_stats_count].message, 
                error_msg, 
                sizeof(module->rejected_reason_stats[module->rejected_reason_stats_count].message) - 1);
        module->rejected_reason_stats[module->rejected_reason_stats_count].message[sizeof(module->rejected_reason_stats[module->rejected_reason_stats_count].message) - 1] = '\0'; // Ensure null termination
        module->rejected_reason_stats[module->rejected_reason_stats_count].count = 1;
        module->rejected_reason_stats_count++;
    }

    if (module->rejected_reason_stats_count > 1) {
        qsort(module->rejected_reason_stats, module->rejected_reason_stats_count, 
            sizeof(module->rejected_reason_stats[0]), compare_rejected_reason_stats);
    }    
}

void SYSTEM_notify_new_ntime(GlobalState * GLOBAL_STATE, uint32_t ntime)
{
    SystemModule * module = &GLOBAL_STATE->SYSTEM_MODULE;

    // Hourly clock sync
    if (module->lastClockSync + (60 * 60) > ntime) {
        return;
    }
    ESP_LOGI(TAG, "Syncing clock");
    module->lastClockSync = ntime;
    struct timeval tv;
    tv.tv_sec = ntime;
    tv.tv_usec = 0;
    settimeofday(&tv, NULL);
}

void SYSTEM_notify_found_nonce(GlobalState * GLOBAL_STATE,
                               double diff,
                               uint8_t job_id,
                               uint32_t nonce,
                               uint32_t rolled_version)
{
    SystemModule * module = &GLOBAL_STATE->SYSTEM_MODULE;

    if ((uint64_t) diff > module->best_session_nonce_diff) {
        module->best_session_nonce_diff = (uint64_t) diff;
        suffixString((uint64_t) diff, module->best_session_diff_string, DIFF_STRING_SIZE, 0);
    }

    bm_job *active_job = GLOBAL_STATE->ASIC_TASK_MODULE.active_jobs[job_id];
    if (!active_job) {
        return;
    }

    double network_diff = networkDifficulty(active_job->target);
    if (!active_job->is_other_coin && diff >= network_diff) {
        module->block_found = true;
        uint32_t candidate_height = active_job->block_height > 0
                                        ? active_job->block_height
                                        : ((GLOBAL_STATE->block_height > 0) ? (uint32_t)GLOBAL_STATE->block_height : 0);
        network_monitor_record_block_candidate(active_job, nonce, rolled_version, diff, network_diff, candidate_height);
        ESP_LOGI(TAG, "FOUND BLOCK!!!!!!!!!!!!!!!!!!!!!! %f >= %f", diff, network_diff);
    }

    if ((uint64_t) diff <= module->best_nonce_diff) {
        return;
    }
    module->best_nonce_diff = (uint64_t) diff;

    nvs_config_set_u64(NVS_CONFIG_BEST_DIFF, module->best_nonce_diff);

    // make the best_nonce_diff into a string
    suffixString((uint64_t) diff, module->best_diff_string, DIFF_STRING_SIZE, 0);

    ESP_LOGI(TAG, "Network diff: %f", network_diff);
}

static esp_err_t ensure_overheat_mode_config() {
    bool overheat_mode = nvs_config_get_bool(NVS_CONFIG_OVERHEAT_MODE);

    ESP_LOGI(TAG, "Existing overheat_mode value: %d", overheat_mode);

    return ESP_OK;
}
