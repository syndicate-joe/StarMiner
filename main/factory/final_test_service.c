#include "startup_cooling.h"
#include <math.h>
#include <stdlib.h>
#include <stdarg.h>
#include <string.h>

#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "factory/factory_session.h"
#include "factory/factory_settings.h"
#include "factory/aging_temperature_history.h"
#include "factory/final_test_service.h"
#include "connect.h"
#include "network_probe.h"
#include "nvs_config.h"
#include "power/TPS546.h"
#include "system.h"
#include "thermal.h"
#include "vcore.h"
#include "voltage_tuning.h"
#include "voltage_tuning_config.h"

static const char *TAG = "final_test_service";

static GlobalState *s_global_state;
// Early failures may happen before the UI allocates a diagnostic buffer.
static _Atomic(const char *) s_aging_initialization_reason;
static Ft2TemperatureJudge s_ft2_temperature;

Ft2RiseResult final_test_service_get_ft2_rise_result(void)
{
    return s_ft2_temperature.result;
}

static void final_test_release_ft2_average_samples(void)
{
    for (unsigned i = FT2_RISE_INIT_AVG; i <= FT2_RISE_LOCAL_AVG; ++i) {
        free(s_ft2_temperature.average_samples[i]);
        s_ft2_temperature.average_samples[i] = NULL;
    }
}

static bool final_test_prepare_ft2_temperature(const FactoryFt2Config *cfg)
{
    final_test_release_ft2_average_samples();
    s_ft2_temperature = (Ft2TemperatureJudge){.config = cfg->rise, .result.self = cfg->rise.self};
    if (!cfg->rise.self) return true;

    if (!ft2_rise_config_valid(&cfg->rise, (uint32_t)cfg->duration_min * 60U,
                              cfg->temp_history_interval_s)) return false;
    const Ft2RiseWindow window = ft2_rise_average_window(&cfg->rise, cfg->temp_history_interval_s);
    s_ft2_temperature.window = window;
    for (unsigned i = FT2_RISE_INIT_AVG; i <= FT2_RISE_LOCAL_AVG; ++i) {
        if (!(cfg->rise.enabled & (1U << i))) continue;
        s_ft2_temperature.average_samples[i] = heap_caps_malloc(
            (window.last - window.first + 1) * sizeof(float), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_ft2_temperature.average_samples[i]) {
            final_test_release_ft2_average_samples();
            return false;
        }
    }
    return true;
}

static bool s_force_result_pending;
static bool s_force_result_success;
static uint32_t s_force_result_errcode;
static char s_force_result_reason[256];
static char s_last_force_result_reason[256];
static portMUX_TYPE s_force_mux = portMUX_INITIALIZER_UNLOCKED;
static portMUX_TYPE s_task_mux = portMUX_INITIALIZER_UNLOCKED;
static portMUX_TYPE s_config_mux = portMUX_INITIALIZER_UNLOCKED;
static bool s_task_running;
static struct {
    GlobalState *state;
    FinalTestTaskEntry entry;
    bool manual_request;
} s_task_context;
static bool s_last_force_result_active;
static bool s_last_force_result_success;
static uint32_t s_history_sample_cycles;
static uint64_t s_history_next_sample_ms;
static uint64_t s_aging_started_ms;
static uint64_t s_offline_aging_due_ms;
static uint64_t s_wifi_connected_ms;
static uint64_t s_wifi_disconnected_since_ms;
static uint64_t s_wifi_offline_accumulated_ms;
static uint32_t s_wifi_retries_baseline;
static uint64_t s_pool_disconnected_since_ms;
static uint64_t s_jobs_zero_since_ms;
static bool s_last_using_fallback;
static uint32_t s_pool_switch_count;
static network_probe_state_t s_dns_probe;
static TaskHandle_t s_dns_probe_task;
static bool s_asic_initialization_in_progress;
static portMUX_TYPE s_timing_mux = portMUX_INITIALIZER_UNLOCKED;
static portMUX_TYPE s_power_status_mux = portMUX_INITIALIZER_UNLOCKED;
static bool s_power_status_frozen;
static FinalTestPowerStatus s_power_status;

#define FINAL_TEST_ERROR_OVER_ERRPERCENTAGE       950
#define FINAL_TEST_ERROR_POOL_CONNECTION_TIMEOUT  951
#define FINAL_TEST_ERROR_POOL_JOB_TIMEOUT         952
#define FINAL_TEST_ERROR_POWER_FAULT              953
#define FINAL_TEST_ERROR_FAN_RPM_RANGE            954
#define FINAL_TEST_ERROR_WIFI_DISCONNECT_TIMEOUT  955
#define FINAL_TEST_ERROR_MANUAL_FAN_TEMP           956
#define FINAL_TEST_POWER_STATUS_MSG_SIZE          256
#define FINAL_TEST_DNS_PROBE_TASK_STACK           4096
#define FINAL_TEST_DIAG_BUFFER_SIZE               384
#define SELF_TEST_UI_LOCK_WARN_INTERVAL_MS         5000
#define FINAL_TEST_TASK_STACK_BYTES 12288U
#define FINAL_TEST_JUDGE_PERIOD_MS 1000U

static uint64_t s_ui_lock_last_warn_ms;
static uint32_t s_ui_lock_timeout_count;

static bool final_test_service_take_forced_result(bool *success, uint32_t *errcode, const char **reason);
static bool final_test_service_has_forced_result(void);
static bool final_test_service_last_forced_success(void);
static const char *final_test_service_last_forced_reason(void);
static uint32_t final_test_service_current_elapsed_seconds(uint64_t now_ms);
static uint32_t final_test_service_elapsed_seconds(GlobalState *state, uint64_t now_ms);
static bool final_test_error_percentage_check_enabled(uint32_t uptime_seconds, uint16_t delay_seconds);
static bool final_test_error_percentage_out_of_range(float value, float min, float max);
static bool final_test_timeout_update(uint64_t *since_ms, uint64_t now_ms, uint16_t timeout_s, bool fault);
static bool final_test_wifi_offline_update(bool offline,
                                           bool aging_started,
                                           bool wifi_connected,
                                           uint64_t now_ms,
                                           uint16_t timeout_s,
                                           uint32_t reconnect_attempts,
                                           uint32_t *wifi_offline,
                                           uint32_t *wifi_retries);
static void final_test_network_timeout_update(bool offline,
                                              bool aging_started,
                                              bool wifi_connected,
                                              bool pool_connected,
                                              uint32_t online_job_count,
                                              uint16_t timeout_s,
                                              uint64_t now_ms,
                                              bool *connection_timeout,
                                              bool *job_timeout);
static esp_err_t final_test_service_poll(GlobalState *state, uint32_t aging_elapsed_seconds, size_t message_len);
static esp_err_t final_test_service_finalize(GlobalState *state, uint32_t aging_elapsed_seconds, size_t message_len);
static void final_test_format_dns_probe(char *out, size_t out_size, uint64_t now_ms);
static void final_test_format_pool_status(char *out, size_t out_size, const SystemModule *module);
static void final_test_capture_runtime_snapshot(GlobalState *state, uint32_t aging_elapsed_seconds);
static void final_test_begin_stop(GlobalState *state, uint32_t aging_elapsed_seconds);
static void final_test_format_domains(const FinalTestRuntimeSnapshot *snapshot, char *out, size_t out_size);
static void final_test_format_diagnostics(const FinalTestRuntimeSnapshot *snapshot, char *out, size_t out_size);
static void final_test_set_error_msg(GlobalState *state, char *out, size_t out_size, const char *reason_fmt, ...);
static void final_test_dns_probe_task(void *arg);
static void final_test_start_dns_probe_task(GlobalState *state);
static esp_err_t final_test_service_tick(GlobalState *state, size_t message_len);

void final_test_service_config_lock(void)
{
    portENTER_CRITICAL(&s_config_mux);
}

void final_test_service_config_unlock(void)
{
    portEXIT_CRITICAL(&s_config_mux);
}

static void final_test_config_snapshot(const SelfTestModule *source, SelfTestModule *snapshot)
{
    final_test_service_config_lock();
    *snapshot = *source;
    final_test_service_config_unlock();
}

static void final_test_task(void *arg)
{
    (void)arg;
    ESP_LOGI(TAG, "Aging task started stack=%u internal_heap=%u largest=%u",
             FINAL_TEST_TASK_STACK_BYTES,
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
    s_task_context.entry(s_task_context.state, s_task_context.manual_request);
    final_test_release_ft2_average_samples();
    s_ft2_temperature = (Ft2TemperatureJudge){0};
    ESP_LOGI(TAG, "Aging task exit stack_free_min=%u", (unsigned)uxTaskGetStackHighWaterMark(NULL));
    portENTER_CRITICAL(&s_task_mux);
    s_task_running = false;
    portEXIT_CRITICAL(&s_task_mux);
    vTaskDeleteWithCaps(NULL);
}

esp_err_t final_test_service_start_task(GlobalState *state, FinalTestTaskEntry entry, bool manual_request)
{
    if (state == NULL || entry == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    portENTER_CRITICAL(&s_task_mux);
    bool busy = s_task_running;
    if (!busy) {
        s_task_running = true;
    }
    portEXIT_CRITICAL(&s_task_mux);
    if (busy) {
        return ESP_ERR_INVALID_STATE;
    }
    s_task_context.state = state;
    s_task_context.entry = entry;
    s_task_context.manual_request = manual_request;
    if (xTaskCreateWithCaps(final_test_task, "aging_judge", FINAL_TEST_TASK_STACK_BYTES,
                           NULL, 5, NULL, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT) != pdPASS) {
        portENTER_CRITICAL(&s_task_mux);
        s_task_running = false;
        portEXIT_CRITICAL(&s_task_mux);
        ESP_LOGE(TAG, "judge_task_create=failed internal_heap=%u largest=%u",
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT));
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

void final_test_service_run_judge(GlobalState *state, FinalTestStopHook stop_hook, void *context)
{
    if (state == NULL) {
        return;
    }
    TickType_t wake = xTaskGetTickCount();
    uint32_t cycles = 0;
    bool stopped = false;
    ESP_LOGI(TAG, "Aging judge mode=%s period_ms=%u", state->SELF_TEST_MODULE.is_offline ? "FT2" : "FT",
             FINAL_TEST_JUDGE_PERIOD_MS);
    while (!state->SELF_TEST_MODULE.is_all_finished) {
        (void)final_test_service_tick(state, 512);
        if (state->SELF_TEST_MODULE.is_finished && !stopped) {
            if (stop_hook != NULL) {
                stop_hook(state, context);
            }
            stopped = true;
        }
        if (++cycles % 30U == 0) {
            ESP_LOGI(TAG, "Aging judge stack_free_min=%u", (unsigned)uxTaskGetStackHighWaterMark(NULL));
        }
        if (!state->SELF_TEST_MODULE.is_all_finished) {
            // Keep the planned cadence; after an overrun wait a full period, never catch up.
            TickType_t now = xTaskGetTickCount();
            if ((TickType_t)(now - wake) >= pdMS_TO_TICKS(FINAL_TEST_JUDGE_PERIOD_MS)) {
                wake = now;
            }
            vTaskDelayUntil(&wake, pdMS_TO_TICKS(FINAL_TEST_JUDGE_PERIOD_MS));
        }
    }
}

static bool final_test_ui_try_lock(SelfTestUiModule *self_test_ui, uint32_t timeout_ms)
{
    if (self_test_ui_text_lock(self_test_ui, pdMS_TO_TICKS(timeout_ms))) {
        return true;
    }

    s_ui_lock_timeout_count++;
    uint64_t now_ms = esp_timer_get_time() / 1000ULL;
    if (now_ms - s_ui_lock_last_warn_ms >= SELF_TEST_UI_LOCK_WARN_INTERVAL_MS) {
        ESP_LOGW(TAG,
                 "Self-test UI text lock timeout count=%lu; skip cosmetic text update",
                 (unsigned long)s_ui_lock_timeout_count);
        s_ui_lock_last_warn_ms = now_ms;
    }
    return false;
}

static void final_test_power_status_read(bool tps546, FinalTestPowerStatus *out)
{
    *out = (FinalTestPowerStatus){-1, -1, -1, -1, -1, -1, -1, -1};
    tps546_status_snapshot_t snapshot = {0};
    if (!tps546 || !TPS546_get_status_snapshot(&snapshot)) {
        return;
    }

    out->status = snapshot.status_word_valid ? snapshot.status_word : -1;
    out->status_vout = snapshot.status_vout_valid ? snapshot.status_vout : -1;
    out->status_iout = snapshot.status_iout_valid ? snapshot.status_iout : -1;
    out->status_input = snapshot.status_input_valid ? snapshot.status_input : -1;
    out->status_temperature = snapshot.status_temperature_valid ? snapshot.status_temperature : -1;
    out->status_cml = snapshot.status_cml_valid ? snapshot.status_cml : -1;
    out->status_other = snapshot.status_other_valid ? snapshot.status_other : -1;
    out->status_mfr_specific = snapshot.status_mfr_specific_valid ? snapshot.status_mfr_specific : -1;
}

static bool final_test_power_status_has_bits(int value, unsigned mask)
{
    return value >= 0 && ((unsigned)value & mask) != 0;
}

static bool final_test_power_status_has_fault(const FinalTestPowerStatus *status)
{
    // Match the approved TPS546 fault classification; CML, PGOOD and TON_MAX are warnings.
    return status->status >= 0 &&
           (final_test_power_status_has_bits(status->status, TPS546_STATUS_OFF | TPS546_STATUS_VOUT_OV | TPS546_STATUS_IOUT_OC) ||
            final_test_power_status_has_bits(status->status_vout, TPS546_STATUS_VOUT_OVF | TPS546_STATUS_VOUT_UVF) ||
            final_test_power_status_has_bits(status->status_iout, TPS546_STATUS_IOUT_OCF) ||
            final_test_power_status_has_bits(status->status_input, TPS546_STATUS_VIN_OVF | TPS546_STATUS_VIN_LOW_VIN) ||
            final_test_power_status_has_bits(status->status_temperature, TPS546_STATUS_TEMP_OTF) ||
            final_test_power_status_has_bits(status->status_mfr_specific, TPS546_STATUS_MFR_POR | TPS546_STATUS_MFR_SELF));
}

static void final_test_power_status_format(const FinalTestPowerStatus *status, char *out, size_t size)
{
    snprintf(out, size,
             "status=%d,status_vout=%d,status_iout=%d,status_input=%d,status_temperature=%d,"
             "status_cml=%d,status_other=%d,status_mfr_specific=%d",
             status->status, status->status_vout, status->status_iout, status->status_input,
             status->status_temperature, status->status_cml, status->status_other, status->status_mfr_specific);
}

void final_test_service_get_power_status(const GlobalState *state, FinalTestPowerStatus *out)
{
    portENTER_CRITICAL(&s_power_status_mux);
    bool frozen = s_power_status_frozen;
    if (frozen) {
        *out = s_power_status;
    }
    portEXIT_CRITICAL(&s_power_status_mux);
    if (!frozen) {
        final_test_power_status_read(state != NULL && state->DEVICE_CONFIG.TPS546, out);
    }
}

static void final_test_freeze_power_status(const FinalTestPowerStatus *status)
{
    portENTER_CRITICAL(&s_power_status_mux);
    if (!s_power_status_frozen) {
        s_power_status = *status;
        s_power_status_frozen = true;
    }
    portEXIT_CRITICAL(&s_power_status_mux);
}

static void reset_forced_result_state(void)
{
    portENTER_CRITICAL(&s_force_mux);
    s_force_result_pending = false;
    s_force_result_success = false;
    s_force_result_errcode = 0;
    s_last_force_result_active = false;
    s_last_force_result_success = false;
    memset(s_force_result_reason, 0, sizeof(s_force_result_reason));
    memset(s_last_force_result_reason, 0, sizeof(s_last_force_result_reason));
    portEXIT_CRITICAL(&s_force_mux);
}

static void refresh_runtime_ui_texts(GlobalState *state, size_t message_len)
{
    SelfTestUiModule *self_test_ui;
    SelfTestModule *self_test;
    SystemModule *module;
    PowerManagementModule *power_management;
    int8_t rssi_value = -128;
    char dns_status[64];
    char pool_status[16];
    const char *ip_addr;
    const char *conn_status;
    uint64_t now_ms;
    int core_voltage_mv;
    uint16_t fan_speed;
    float efficiency = 0.0f;

    self_test_ui = &state->SELF_TEST_UI_MODULE;
    self_test = &state->SELF_TEST_MODULE;
    module = &state->SYSTEM_MODULE;
    power_management = &state->POWER_MANAGEMENT_MODULE;
    ip_addr = module->ip_addr_str[0] != '\0' ? module->ip_addr_str : "-";
    conn_status = module->is_connected ? "Connected" : "Not connected";
    now_ms = esp_timer_get_time() / 1000ULL;
    final_test_format_dns_probe(dns_status, sizeof(dns_status), now_ms);
    final_test_format_pool_status(pool_status, sizeof(pool_status), module);
    core_voltage_mv = self_test->is_offline ? (int)VCORE_get_voltage_mv(state) : 0;
    fan_speed = Thermal_get_fan_speed(&state->DEVICE_CONFIG);
    if (module->current_hashrate > 0.0f) {
        efficiency = power_management->power / (module->current_hashrate / 1000.0f);
    }
    if (!self_test->is_offline && module->is_connected) {
        get_wifi_current_rssi(&rssi_value);
    }

    if (!final_test_ui_try_lock(self_test_ui, SELF_TEST_UI_LOCK_TIMEOUT_MS)) {
        return;
    }

    if (self_test_ui->message) {
        memset(self_test_ui->message, 0, message_len);
        if (self_test->is_offline) {
            snprintf(self_test_ui->message,
                     message_len,
                     "F: %.2fMHz | V: %dmV | H: %.2fGh/s",
                     power_management->frequency_value,
                     core_voltage_mv,
                     module->hashrate_1m);
        } else if (module->is_connected) {
            snprintf(self_test_ui->message,
                     message_len,
                     "%d dBm %s | IP %s | %s | %s | %s | Jobs:%llu | WiFiOff:%lus | WiFiRetry:%lu",
                     rssi_value,
                     module->ssid,
                     ip_addr,
                     conn_status,
                     dns_status,
                     pool_status,
                     (unsigned long long)module->work_received,
                     (unsigned long)self_test->wifi_offline,
                     (unsigned long)self_test->wifi_retries);
        } else if (module->ssid != NULL && module->ssid[0] != '\0') {
            snprintf(self_test_ui->message,
                     message_len,
                     "%d dBm %s | IP %s | %s | %s | %s | Jobs:%llu | WiFiOff:%lus | WiFiRetry:%lu",
                     rssi_value,
                     module->ssid,
                     ip_addr,
                     conn_status,
                     dns_status,
                     pool_status,
                     (unsigned long long)module->work_received,
                     (unsigned long)self_test->wifi_offline,
                     (unsigned long)self_test->wifi_retries);
        } else {
            snprintf(self_test_ui->message,
                     message_len,
                     "IP %s | %s | %s | %s | Jobs:%llu | WiFiOff:%lus | WiFiRetry:%lu",
                     ip_addr,
                     conn_status,
                     dns_status,
                     pool_status,
                     (unsigned long long)module->work_received,
                     (unsigned long)self_test->wifi_offline,
                     (unsigned long)self_test->wifi_retries);
        }
    }

    if (self_test_ui->result) {
        memset(self_test_ui->result, 0, message_len);
        if (self_test->is_offline) {
            snprintf(self_test_ui->result,
                     message_len,
                     "T: %.1f°C, P: %.1fW, R: %d",
                     power_management->chip_temp_avg,
                     power_management->power,
                     fan_speed);
        } else {
            snprintf(self_test_ui->result,
                     message_len,
                     "Temp: %.1f°C, Power: %.1fW, Hashrate: %.2fGh/s, Err: %.2f%%, J/Th: %.2f, rpm: %d",
                     power_management->chip_temp_avg,
                     power_management->power,
                     module->hashrate_1m,
                     module->error_percentage,
                     efficiency,
                     fan_speed);
        }
    }

    self_test_ui_text_unlock(self_test_ui);
}

esp_err_t final_test_service_init(GlobalState *state)
{
    if (state == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    s_global_state = state;
    reset_forced_result_state();
    portENTER_CRITICAL(&s_timing_mux);
    s_aging_started_ms = 0;
    s_offline_aging_due_ms = 0;
    s_asic_initialization_in_progress = false;
    portEXIT_CRITICAL(&s_timing_mux);
    s_wifi_connected_ms = 0;
    s_wifi_disconnected_since_ms = 0;
    s_wifi_offline_accumulated_ms = 0;
    s_wifi_retries_baseline = wifi_get_reconnect_attempt_count();
    s_pool_disconnected_since_ms = 0;
    s_jobs_zero_since_ms = 0;
    s_last_using_fallback = false;
    s_pool_switch_count = 0;
    network_probe_init(&s_dns_probe);
    s_dns_probe_task = NULL;
    return aging_temp_history_init();
}

const char *final_test_service_error_message(const GlobalState *state)
{
    const char *reason = s_aging_initialization_reason;
    return reason ? reason : state->SELF_TEST_UI_MODULE.error_msg;
}

static esp_err_t final_test_prepare_failed(SelfTestModule *test, esp_err_t error, const char *reason)
{
    s_aging_initialization_reason = reason;
    test->error_code = final_test_service_error_code_for_mode(test->is_offline, FINAL_TEST_ERROR_INITIALIZATION);
    test->is_active = false;
    test->is_breaked = false;
    return error;
}

static FinalTestFanMode snapshot_fan_mode(const FinalTestRuntimeSnapshot *snapshot)
{
    if (!snapshot->valid) return FINAL_TEST_FAN_MODE_UNKNOWN;
    return snapshot->fan_auto ? FINAL_TEST_FAN_MODE_AUTO : FINAL_TEST_FAN_MODE_MANUAL;
}

esp_err_t final_test_service_prepare_session(GlobalState *state, bool screen_active, size_t message_len)
{
    FinalTestConfig cfg;
    FactoryFt2Config ft2_cfg;
    SelfTestModule *self_test;
    SelfTestUiModule *self_test_ui;
    char *new_error_msg = NULL;
    char *new_message = NULL;
    char *new_result = NULL;
    char *new_finished = NULL;
    bool replace_message = false;
    const char *session_message = factory_session_screen_message_buffer();

    if (state == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    s_aging_initialization_reason = NULL;
    self_test = &state->SELF_TEST_MODULE;
    self_test_ui = &state->SELF_TEST_UI_MODULE;
    memset(&cfg, 0, sizeof(cfg));
    memset(&ft2_cfg, 0, sizeof(ft2_cfg));
    if (self_test->is_offline) {
        esp_err_t err = factory_settings_load_ft2(&ft2_cfg);
        if (err != ESP_OK) return err;
        cfg.enabled = true;
        cfg.auto_clear = false;
        cfg.duration_min = ft2_cfg.duration_min;
        cfg.power_min_w = ft2_cfg.power_min_w;
        cfg.power_max_w = ft2_cfg.power_max_w;
        cfg.ghs_min = ft2_cfg.ghs_min;
        cfg.ghs_max = ft2_cfg.ghs_max;
        cfg.error_percentage_min = ft2_cfg.error_percentage_min;
        cfg.error_percentage_max = ft2_cfg.error_percentage_max;
        cfg.error_percentage_delay_s = ft2_cfg.error_percentage_delay_s;
        cfg.error_percentage_target_err_count = ft2_cfg.error_percentage_target_err_count;
        cfg.error_percentage_hashrate_min = ft2_cfg.error_percentage_hashrate_min;
        cfg.power_target_err_count = ft2_cfg.power_target_err_count;
        cfg.fan_rpm_min = ft2_cfg.fan_rpm_min;
        cfg.fan_rpm_max = ft2_cfg.fan_rpm_max;
        cfg.fan_target_err_count = ft2_cfg.fan_target_err_count;
        cfg.target_temp_c = ft2_cfg.target_temp_c;
        cfg.temp_target_err_count = ft2_cfg.temp_target_err_count;
        cfg.temp_history_enabled = ft2_cfg.temp_history_enabled;
        cfg.temp_history_interval_s = ft2_cfg.temp_history_interval_s;
    } else {
        factory_settings_load_final(&cfg);
    }
    const VoltageTuningMode tuning_mode = self_test->is_offline ? VT_CONFIG_FT2 : VT_CONFIG_FT;
    const VoltageTuningConfig *tuning = voltage_tuning_config_aging_boot(tuning_mode);
    voltage_tuning_reset_aging_status(tuning->enabled);
    const esp_err_t memory_err = voltage_tuning_config_prepare_aging(tuning_mode);
    if (memory_err != ESP_OK) {
        ESP_LOGW(TAG, "Could not clear saved aging tuning point: %s", esp_err_to_name(memory_err));
    }
    reset_forced_result_state();
    portENTER_CRITICAL(&s_timing_mux);
    s_aging_started_ms = 0;
    s_offline_aging_due_ms = 0;
    s_asic_initialization_in_progress = false;
    portEXIT_CRITICAL(&s_timing_mux);
    s_wifi_connected_ms = 0;
    s_wifi_disconnected_since_ms = 0;
    s_wifi_offline_accumulated_ms = 0;
    s_wifi_retries_baseline = wifi_get_reconnect_attempt_count();
    s_pool_disconnected_since_ms = 0;
    s_jobs_zero_since_ms = 0;
    s_last_using_fallback = state->SYSTEM_MODULE.is_using_fallback;
    s_pool_switch_count = 0;
    network_probe_init(&s_dns_probe);
    if (!self_test->is_offline) {
        final_test_start_dns_probe_task(state);
    }

    nvs_config_set_bool(NVS_CONFIG_OVERHEAT_MODE, false);

    self_test->online_job_count = 0;
    self_test->is_active = true;
    self_test->is_finished = false;
    self_test->is_all_finished = false;
    self_test->is_success = false;
    self_test->is_confirm = false;
    self_test->is_auto_clear = cfg.auto_clear;
    self_test->time_min = cfg.duration_min;
    self_test->freq = tuning->frequency;
    self_test->voltage = tuning->fixed_voltage;
    self_test->power_min = cfg.power_min_w;
    self_test->power_max = cfg.power_max_w;
    self_test->ghs_min = cfg.ghs_min;
    self_test->ghs_max = cfg.ghs_max;
    self_test->error_percentage_min = cfg.error_percentage_min;
    self_test->error_percentage_max = cfg.error_percentage_max;
    self_test->error_percentage_delay_s = cfg.error_percentage_delay_s;
    self_test->error_percentage_target_err_count = cfg.error_percentage_target_err_count;
    self_test->error_percentage_hashrate_min = cfg.error_percentage_hashrate_min;
    self_test->power_target_err_count = cfg.power_target_err_count;
    self_test->fan_rpm_min = cfg.fan_rpm_min;
    self_test->fan_rpm_max = cfg.fan_rpm_max;
    self_test->fan_target_err_count = cfg.fan_target_err_count;
    self_test->pool_detect_timeout_s = cfg.pool_detect_timeout_s;
    self_test->wifi_disconnect_timeout_s = cfg.wifi_disconnect_timeout_s;
    self_test->target_temp_c = cfg.target_temp_c;
    self_test->temp_target_err_count = cfg.temp_target_err_count < 5 ? 5 : cfg.temp_target_err_count;
    self_test->temp_history_enabled = cfg.temp_history_enabled;
    self_test->ft2_self_judgment = ft2_cfg.rise.self;
    self_test->temp_history_interval_s = cfg.temp_history_interval_s;
    self_test->startup_prepare_s = ft2_cfg.startup_prepare_s;
    self_test->error_code = 0;
    self_test->pending_error_code = 0;
    self_test->overheat_error_count = 0;
    self_test->temp_error_count = 0;
    self_test->error_percentage_error_count = 0;
    self_test->power_error_count = 0;
    self_test->fan_error_count = 0;
    self_test->aging_elapsed_seconds = 0;
    s_history_sample_cycles = 0;
    s_history_next_sample_ms = 0;
    const bool rise_ready = final_test_prepare_ft2_temperature(&ft2_cfg);
    self_test->wifi_offline = 0;
    self_test->wifi_retries = 0;
    self_test->last_power = 0.0f;
    self_test->last_ghs = 0.0f;
    self_test->stop_prepared = false;
    memset(&self_test->runtime_snapshot, 0, sizeof(self_test->runtime_snapshot));
    portENTER_CRITICAL(&s_power_status_mux);
    s_power_status_frozen = false;
    portEXIT_CRITICAL(&s_power_status_mux);

    esp_err_t history_err = aging_temp_history_begin(cfg.temp_history_enabled,
                                                      self_test->is_offline && ft2_cfg.pwr_temp_history_enabled,
                                                      cfg.temp_history_interval_s,
                                                      cfg.duration_min,
                                                      self_test->is_offline
                                                          ? AGING_TEMP_HISTORY_MODE_FT2
                                                          : AGING_TEMP_HISTORY_MODE_FT);
    if (history_err != ESP_OK) {
        ESP_LOGE(TAG,
                 "Temperature history initialization failed; final result will fail: %s",
                 esp_err_to_name(history_err));
    }

    if (screen_active) {
        if (!final_test_ui_try_lock(self_test_ui, SELF_TEST_UI_LOCK_TIMEOUT_MS)) {
            return final_test_prepare_failed(self_test, ESP_ERR_TIMEOUT, "aging_prepare=ESP_ERR_TIMEOUT");
        }

        replace_message = (self_test_ui->message == NULL || self_test_ui->message == session_message);

        if (self_test_ui->error_msg == NULL) {
            new_error_msg = (char *)malloc(message_len);
        }
        if (replace_message) {
            new_message = (char *)malloc(message_len);
        }
        if (self_test_ui->result == NULL) {
            new_result = (char *)malloc(message_len);
        }
        if (self_test_ui->finished == NULL) {
            new_finished = (char *)malloc(message_len);
        }

        if ((self_test_ui->error_msg == NULL && new_error_msg == NULL)
            || (replace_message && new_message == NULL)
            || (self_test_ui->result == NULL && new_result == NULL)
            || (self_test_ui->finished == NULL && new_finished == NULL)) {
            free(new_error_msg);
            free(new_message);
            free(new_result);
            free(new_finished);
            self_test_ui_text_unlock(self_test_ui);
            return final_test_prepare_failed(self_test, ESP_ERR_NO_MEM, "aging_prepare=ESP_ERR_NO_MEM");
        }

        if (new_error_msg != NULL) {
            self_test_ui->error_msg = new_error_msg;
        }
        if (new_message != NULL) {
            self_test_ui->message = new_message;
        }
        if (new_result != NULL) {
            self_test_ui->result = new_result;
        }
        if (new_finished != NULL) {
            self_test_ui->finished = new_finished;
        }

        memset(self_test_ui->error_msg, 0, message_len);
        memset(self_test_ui->message, 0, message_len);
        memset(self_test_ui->result, 0, message_len);
        memset(self_test_ui->finished, 0, message_len);
        snprintf(self_test_ui->error_msg, message_len, "%s", "Starting final test...");
        self_test_ui_text_unlock(self_test_ui);
        self_test->is_breaked = true;

        ESP_LOGI(TAG,
                 "Starting test: time=%d min, freq=%.2f MHz, vol=%d mV, power_min=%.2f W, power_max=%.2f W, fan_rpm_min=%u, fan_rpm_max=%u, fan_target_err_count=%u, ghs_min=%.2f GHS, ghs_max=%.2f GHS, errorPercentage_min=%.2f%%, errorPercentage_max=%.2f%%, errorPercentage_delay=%us, error_percentage_target_err_count=%u, error_percentage_hashrate_min=%.2fGh/s, power_target_err_count=%u, target_temp=%uC, is_auto_clear: %s, temp_target_err_count: %d",
                 self_test->time_min,
                 self_test->freq,
                 self_test->voltage,
                 self_test->power_min,
                 self_test->power_max,
                 (unsigned)self_test->fan_rpm_min,
                 (unsigned)self_test->fan_rpm_max,
                 (unsigned)self_test->fan_target_err_count,
                 self_test->ghs_min,
                 self_test->ghs_max,
                 self_test->error_percentage_min,
                 self_test->error_percentage_max,
                 (unsigned)self_test->error_percentage_delay_s,
                 (unsigned)self_test->error_percentage_target_err_count,
                 self_test->error_percentage_hashrate_min,
                 (unsigned)self_test->power_target_err_count,
                 (unsigned)self_test->target_temp_c,
                 self_test->is_auto_clear ? "true" : "false",
                 self_test->temp_target_err_count);
    } else {
        final_test_begin_stop(state, 0);
        self_test->last_ghs = self_test->runtime_snapshot.hashrate_1m;
        self_test->last_power = self_test->runtime_snapshot.power_w;
        self_test->error_code = final_test_service_error_code_for_mode(
            self_test->is_offline, FINAL_TEST_ERROR_INITIALIZATION);
        if (self_test_ui->error_msg != NULL) {
            final_test_set_error_msg(state,
                                     self_test_ui->error_msg,
                                     message_len,
                                     "%s",
                                     "screen=0");
        } else {
            s_aging_initialization_reason = "screen=0";
        }
        self_test->is_success = false;
        self_test->is_finished = true;
        self_test->is_all_finished = true;
        self_test->is_breaked = false;
        if (!self_test->is_offline) {
            factory_settings_set_final_status(true, false, self_test->runtime_snapshot.voltage_tuning_status,
                                              snapshot_fan_mode(&self_test->runtime_snapshot));
        }
        ESP_LOGI(TAG, "Screen inactive: final result published after stop");
    }

    if (cfg.temp_history_enabled && history_err != ESP_OK) {
        self_test->is_finished = true;
        self_test->is_breaked = false;
        return final_test_service_finalize(state, 0, message_len);
    }
    if (!rise_ready && !self_test->is_finished) {
        (void)final_test_service_force_finish(FINAL_TEST_ERROR_INITIALIZATION, "temp_rise=setup_failed");
    }
    return ESP_OK;
}

esp_err_t final_test_service_prepare_offline_session(GlobalState *state, size_t message_len)
{
    if (state == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    state->SELF_TEST_MODULE.is_pt = false;
    state->SELF_TEST_MODULE.is_offline = true;
    return final_test_service_prepare_session(state,
                                              state->SYSTEM_MODULE.is_screen_active,
                                              message_len);
}

void final_test_service_asic_initialization_started(GlobalState *state, size_t message_len)
{
    if (state == NULL || !state->SELF_TEST_MODULE.is_active || state->SELF_TEST_MODULE.is_pt) {
        return;
    }

    portENTER_CRITICAL(&s_timing_mux);
    s_asic_initialization_in_progress = true;
    s_aging_started_ms = 0;
    s_offline_aging_due_ms = 0;
    portEXIT_CRITICAL(&s_timing_mux);
    state->SELF_TEST_MODULE.aging_elapsed_seconds = 0;

    SelfTestUiModule *self_test_ui = &state->SELF_TEST_UI_MODULE;
    if (message_len > 0 && final_test_ui_try_lock(self_test_ui, SELF_TEST_UI_LOCK_TIMEOUT_MS)) {
        if (self_test_ui->message != NULL) {
            snprintf(self_test_ui->message, message_len, "%s", "ASIC_initalized");
        }
        if (self_test_ui->finished != NULL) {
            snprintf(self_test_ui->finished, message_len, "%s", "Aging: 0s");
        }
        self_test_ui_text_unlock(self_test_ui);
    }

    ESP_LOGI(TAG, "ASIC initialization display active; aging timer is waiting");
}

void final_test_service_asic_initialization_completed(GlobalState *state, bool success)
{
    if (state == NULL || !state->SELF_TEST_MODULE.is_active || state->SELF_TEST_MODULE.is_pt) {
        return;
    }


    if (success && state->ASIC_initalized) {
        uint64_t now_ms = esp_timer_get_time() / 1000ULL;
        portENTER_CRITICAL(&s_timing_mux);
        s_asic_initialization_in_progress = false;
        bool first_completion = state->SELF_TEST_MODULE.is_offline && s_offline_aging_due_ms == 0;
        const uint16_t prepare_s = state->SELF_TEST_MODULE.startup_prepare_s;
        if (first_completion) s_offline_aging_due_ms = now_ms + prepare_s * 1000ULL;
        uint64_t offline_due_ms = s_offline_aging_due_ms;
        bool already_started = s_aging_started_ms != 0;
        portEXIT_CRITICAL(&s_timing_mux);
        if (already_started || state->SELF_TEST_MODULE.is_finished) return;
        uint64_t started_ms = now_ms;
        if (state->SELF_TEST_MODULE.is_offline) {
            started_ms = offline_due_ms;
            if (first_completion)
                ESP_LOGI(TAG, "FT2 ASIC initialized; aging starts in %us (origin_ms=%llu)",
                         (unsigned)prepare_s, (unsigned long long)started_ms);
            if (now_ms < started_ms) return;
        } else if (!voltage_tuning_ready(state)) {
            return;
        }
        s_history_sample_cycles = 0;
        s_history_next_sample_ms = started_ms +
            (uint64_t)state->SELF_TEST_MODULE.temp_history_interval_s * 1000ULL;
        s_wifi_disconnected_since_ms = 0;
        s_wifi_offline_accumulated_ms = 0;
        s_wifi_retries_baseline = wifi_get_reconnect_attempt_count();
        s_pool_disconnected_since_ms = 0;
        s_jobs_zero_since_ms = 0;
        state->SELF_TEST_MODULE.aging_elapsed_seconds = (uint32_t)((now_ms - started_ms) / 1000ULL);
        state->SELF_TEST_MODULE.wifi_offline = 0;
        state->SELF_TEST_MODULE.wifi_retries = 0;
        portENTER_CRITICAL(&s_timing_mux);
        s_aging_started_ms = started_ms;
        s_asic_initialization_in_progress = false;
        portEXIT_CRITICAL(&s_timing_mux);
        aging_temp_history_start_sampling();
        if (state->SELF_TEST_MODULE.is_offline)
            ESP_LOGI(TAG, "FT2 aging timer started at ASIC initialization + %us; tuning continues independently",
                     (unsigned)prepare_s);
        else
            ESP_LOGI(TAG, "Final test aging timer started after ASIC initialization and voltage tuning");
        return;
    }

    portENTER_CRITICAL(&s_timing_mux);
    s_aging_started_ms = 0;
    s_offline_aging_due_ms = 0;
    s_asic_initialization_in_progress = false;
    portEXIT_CRITICAL(&s_timing_mux);
    ESP_LOGE(TAG, "ASIC initialization failed before aging timer start");
    (void)final_test_service_force_finish(FINAL_TEST_ERROR_INITIALIZATION, "asic_init=failed");
}

esp_err_t final_test_service_force_finish(uint32_t errcode, const char *errmsg)
{
    SelfTestModule *self_test;

    if (s_global_state == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    self_test = &s_global_state->SELF_TEST_MODULE;
    if (!self_test->is_active || self_test->is_pt || self_test->is_finished || self_test->is_all_finished) {
        return ESP_ERR_INVALID_STATE;
    }

    char reason[sizeof(s_force_result_reason)] = {0};
    if (errmsg && errmsg[0] != '\0') {
        snprintf(reason, sizeof(reason), "%s", errmsg);
    } else if (errcode == 0) {
        snprintf(reason, sizeof(reason), "%s", "result=forced_pass");
    } else {
        snprintf(reason,
                 sizeof(reason),
                 "result=forced_fail,errcode=%lu",
                 (unsigned long)errcode);
    }

    portENTER_CRITICAL(&s_force_mux);
    if (s_force_result_pending || s_last_force_result_active || self_test->is_finished) {
        portEXIT_CRITICAL(&s_force_mux);
        return ESP_ERR_INVALID_STATE;
    }
    memcpy(s_force_result_reason, reason, sizeof(reason));
    s_force_result_success = (errcode == 0);
    s_force_result_errcode = errcode;
    s_force_result_pending = true;
    portEXIT_CRITICAL(&s_force_mux);

    return ESP_OK;
}

esp_err_t final_test_service_confirm_result(void)
{
    SelfTestModule *self_test;
    FinalTestResult result;

    if (s_global_state == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    self_test = &s_global_state->SELF_TEST_MODULE;
    if (!self_test->is_active || self_test->is_pt || !self_test->is_all_finished || !self_test->is_success) {
        return ESP_ERR_INVALID_STATE;
    }

    self_test->is_confirm = true;

    memset(&result, 0, sizeof(result));
    factory_settings_load_final_result(&result);
    if (!self_test->is_offline) {
        result.finished = true;
        result.success = true;
    }
    result.last_power_w = self_test->last_power;
    result.last_ghs = self_test->last_ghs;
    if (!self_test->is_offline) {
        float initial = startup_cooling_get_initial(s_global_state);
        result.ambi_temp_init_valid = isfinite(initial);
        result.ambi_temp_init = isfinite(initial) ? initial : 0.0f;
    }
    factory_settings_save_final_result(&result);

    if (self_test->is_auto_clear) {
        ESP_LOGI(TAG, "Auto clear enabled, applying factory reset after confirmed final-test success");
        SYSTEM_factory_reset_with_restart(false);
    }

    return ESP_OK;
}

static bool final_test_service_take_forced_result(bool *success, uint32_t *errcode, const char **reason)
{
    portENTER_CRITICAL(&s_force_mux);
    if (!s_force_result_pending) {
        portEXIT_CRITICAL(&s_force_mux);
        return false;
    }

    s_force_result_pending = false;
    s_last_force_result_active = true;
    s_last_force_result_success = s_force_result_success;
    memcpy(s_last_force_result_reason, s_force_result_reason, sizeof(s_last_force_result_reason));

    if (success) {
        *success = s_force_result_success;
    }
    if (errcode) {
        *errcode = s_force_result_errcode;
    }
    if (reason) {
        *reason = s_last_force_result_reason;
    }
    portEXIT_CRITICAL(&s_force_mux);
    return true;
}

bool final_test_service_stop_requested(void)
{
    portENTER_CRITICAL(&s_force_mux);
    bool pending = s_force_result_pending || s_last_force_result_active;
    portEXIT_CRITICAL(&s_force_mux);
    return pending;
}

static bool final_test_service_has_forced_result(void)
{
    return s_last_force_result_active;
}

static bool final_test_service_last_forced_success(void)
{
    return s_last_force_result_success;
}

static const char *final_test_service_last_forced_reason(void)
{
    return s_last_force_result_reason;
}

static uint32_t final_test_service_current_elapsed_seconds(uint64_t now_ms)
{
    uint64_t aging_started_ms;
    portENTER_CRITICAL(&s_timing_mux);
    aging_started_ms = s_aging_started_ms;
    portEXIT_CRITICAL(&s_timing_mux);

    if (aging_started_ms == 0 || now_ms <= aging_started_ms) {
        return 0;
    }

    return (uint32_t)((now_ms - aging_started_ms) / 1000ULL);
}

static void final_test_record_connected(uint64_t now_ms)
{
    if (s_wifi_connected_ms == 0) {
        s_wifi_connected_ms = now_ms;
        s_wifi_retries_baseline = wifi_get_reconnect_attempt_count();
        ESP_LOGI(TAG, "Final test recorded first successful Wi-Fi connection");
    }
}

bool final_test_service_wait_for_network(GlobalState *state)
{
    if (state == NULL) return false;
    TickType_t last_refresh = xTaskGetTickCount();
    bool first_refresh = true;
    for (;;) {
        if (final_test_service_stop_requested()) return false;
        if (state->SYSTEM_MODULE.is_connected) {
            // Preserve this observation even if the link drops during ASIC startup.
            final_test_record_connected(esp_timer_get_time() / 1000ULL);
            return true;
        }
        TickType_t now = xTaskGetTickCount();
        if (first_refresh || (TickType_t)(now - last_refresh) >= pdMS_TO_TICKS(1000)) {
            refresh_runtime_ui_texts(state, 512);
            first_refresh = false;
            last_refresh = now;
        }
        vTaskDelay(pdMS_TO_TICKS(100));
    }
}

static uint32_t final_test_service_elapsed_seconds(GlobalState *state, uint64_t now_ms)
{
    if (state == NULL) {
        return 0;
    }

    SystemModule *module = &state->SYSTEM_MODULE;
    SelfTestModule *self_test = &state->SELF_TEST_MODULE;

    if (!self_test->is_offline && s_wifi_connected_ms == 0 && module->is_connected) {
        final_test_record_connected(now_ms);
    }

    return final_test_service_current_elapsed_seconds(now_ms);
}

uint32_t final_test_service_error_code_for_mode(bool offline, uint32_t base_error_code)
{
    if (!offline || base_error_code == 0) {
        return base_error_code;
    }

    uint64_t decimal_place = 10;
    while (decimal_place <= base_error_code) {
        decimal_place *= 10;
    }

    const uint64_t prefixed_code = 9ULL * decimal_place + base_error_code;
    return prefixed_code <= UINT32_MAX ? (uint32_t)prefixed_code : base_error_code;
}

static bool final_test_consecutive_fault_update(uint16_t *count, uint16_t target_count, bool fault)
{
    if (count == NULL || target_count == 0) {
        return false;
    }

    if (!fault) {
        *count = 0;
        return false;
    }

    if (*count < target_count) {
        (*count)++;
    }
    if (*count < target_count) {
        return false;
    }

    *count = 0;
    return true;
}

static uint32_t final_test_temperature_fault_code(bool auto_ctrl,
                                                  double temperature_c,
                                                  uint16_t target_temp_c,
                                                  float fan_percent)
{
    if (temperature_c <= (double)target_temp_c) {
        return 0;
    }

    if (auto_ctrl) {
        return fan_percent >= 99.0f ? 903 : 0;
    }

    return FINAL_TEST_ERROR_MANUAL_FAN_TEMP;
}

static bool final_test_error_percentage_check_enabled(uint32_t uptime_seconds, uint16_t delay_seconds)
{
    return uptime_seconds >= delay_seconds;
}

static bool final_test_error_percentage_out_of_range(float value, float min, float max)
{
    return value < min || value > max;
}

static bool final_test_timeout_update(uint64_t *since_ms, uint64_t now_ms, uint16_t timeout_s, bool fault)
{
    if (since_ms == NULL || timeout_s == 0) {
        return false;
    }

    if (!fault) {
        *since_ms = 0;
        return false;
    }

    if (*since_ms == 0) {
        *since_ms = now_ms;
        return false;
    }

    return now_ms - *since_ms >= timeout_s * 1000ULL;
}

static bool final_test_wifi_offline_update(bool offline,
                                           bool aging_started,
                                           bool wifi_connected,
                                           uint64_t now_ms,
                                           uint16_t timeout_s,
                                           uint32_t reconnect_attempts,
                                           uint32_t *wifi_offline,
                                           uint32_t *wifi_retries)
{
    if (offline || !aging_started) {
        s_wifi_disconnected_since_ms = 0;
        s_wifi_offline_accumulated_ms = 0;
        if (wifi_offline != NULL) {
            *wifi_offline = 0;
        }
        if (wifi_retries != NULL) {
            *wifi_retries = 0;
        }
        return false;
    }

    if (!wifi_connected) {
        if (s_wifi_disconnected_since_ms == 0) {
            s_wifi_disconnected_since_ms = now_ms;
        }
    } else if (s_wifi_disconnected_since_ms != 0) {
        uint64_t disconnected_ms = now_ms - s_wifi_disconnected_since_ms;
        if (UINT64_MAX - s_wifi_offline_accumulated_ms < disconnected_ms) {
            s_wifi_offline_accumulated_ms = UINT64_MAX;
        } else {
            s_wifi_offline_accumulated_ms += disconnected_ms;
        }
        s_wifi_disconnected_since_ms = 0;
    }

    uint64_t total_offline_ms = s_wifi_offline_accumulated_ms;
    if (!wifi_connected && s_wifi_disconnected_since_ms != 0) {
        uint64_t current_disconnected_ms = now_ms - s_wifi_disconnected_since_ms;
        if (UINT64_MAX - total_offline_ms < current_disconnected_ms) {
            total_offline_ms = UINT64_MAX;
        } else {
            total_offline_ms += current_disconnected_ms;
        }
    }

    uint64_t total_offline_s = total_offline_ms / 1000ULL;
    if (wifi_offline != NULL) {
        *wifi_offline = total_offline_s > UINT32_MAX ? UINT32_MAX : (uint32_t)total_offline_s;
    }
    if (wifi_retries != NULL) {
        *wifi_retries = reconnect_attempts >= s_wifi_retries_baseline
                            ? reconnect_attempts - s_wifi_retries_baseline
                            : 0;
    }

    return !wifi_connected && timeout_s != 0 && total_offline_ms >= timeout_s * 1000ULL;
}

static void final_test_network_timeout_update(bool offline,
                                              bool aging_started,
                                              bool wifi_connected,
                                              bool pool_connected,
                                              uint32_t online_job_count,
                                              uint16_t timeout_s,
                                              uint64_t now_ms,
                                              bool *connection_timeout,
                                              bool *job_timeout)
{
    if (connection_timeout != NULL) {
        *connection_timeout = false;
    }
    if (job_timeout != NULL) {
        *job_timeout = false;
    }

    if (offline || !aging_started) {
        s_pool_disconnected_since_ms = 0;
        s_jobs_zero_since_ms = 0;
        return;
    }

    if (!wifi_connected) {
        s_pool_disconnected_since_ms = 0;
        s_jobs_zero_since_ms = 0;
        return;
    }

    // No-job timeout belongs to this aging session, not to a pool connection.
    bool jobs_timed_out = final_test_timeout_update(&s_jobs_zero_since_ms,
                                                    now_ms,
                                                    timeout_s,
                                                    online_job_count == 0);
    if (job_timeout != NULL) {
        *job_timeout = jobs_timed_out;
    }

    if (!pool_connected) {
        bool timed_out = final_test_timeout_update(&s_pool_disconnected_since_ms,
                                                   now_ms,
                                                   timeout_s,
                                                   true);
        if (connection_timeout != NULL) {
            *connection_timeout = timed_out;
        }
        return;
    }

    s_pool_disconnected_since_ms = 0;
}

static void final_test_format_dns_probe(char *out, size_t out_size, uint64_t now_ms)
{
    if (out == NULL || out_size == 0) {
        return;
    }

    (void)now_ms;
    snprintf(out,
             out_size,
             "DNS:%lu/%lu",
             (unsigned long)s_dns_probe.ok_count,
             (unsigned long)s_dns_probe.fail_count);
}

static void final_test_format_pool_status(char *out, size_t out_size, const SystemModule *module)
{
    if (out == NULL || out_size == 0) {
        return;
    }

    snprintf(out, out_size, "Pool:%d", (module != NULL && module->pool_connected) ? 1 : 0);
}

static void final_test_capture_runtime_snapshot(GlobalState *state, uint32_t aging_elapsed_seconds)
{
    SelfTestModule *self_test;
    SystemModule *module;
    PowerManagementModule *power_management;
    HashrateMonitorModule *hashrate_monitor;
    FinalTestRuntimeSnapshot snapshot = {0};
    const char *pool_url;

    if (state == NULL) {
        return;
    }

    self_test = &state->SELF_TEST_MODULE;
    if (self_test->runtime_snapshot.valid) {
        return;
    }

    module = &state->SYSTEM_MODULE;
    power_management = &state->POWER_MANAGEMENT_MODULE;
    hashrate_monitor = &state->HASHRATE_MONITOR_MODULE;
    if (module->is_using_fallback != s_last_using_fallback) {
        s_last_using_fallback = module->is_using_fallback;
        s_pool_switch_count++;
    }
    snapshot.aging_elapsed_seconds = aging_elapsed_seconds;
    snapshot.voltage_tuning_status = voltage_tuning_get_aging_status();
    snapshot.is_offline = self_test->is_offline;
    snapshot.current_hashrate = module->current_hashrate;
    snapshot.hashrate_1m = module->hashrate_1m;
    snapshot.hashrate_average = module->hashrate_average;
    if (hashrate_monitor->is_initialized && hashrate_monitor->domain_measurements != NULL) {
        int asic_count = state->DEVICE_CONFIG.family.asic_count;
        int hash_domains = state->DEVICE_CONFIG.family.asic.hash_domains;
        if (hash_domains > FINAL_TEST_MAX_HASH_DOMAINS) {
            hash_domains = FINAL_TEST_MAX_HASH_DOMAINS;
        }
        snapshot.hash_domain_count = (uint8_t)hash_domains;
        for (int domain_nr = 0; domain_nr < hash_domains; domain_nr++) {
            for (int asic_nr = 0; asic_nr < asic_count; asic_nr++) {
                if (hashrate_monitor->domain_measurements[asic_nr] != NULL) {
                    snapshot.domain_hashrates[domain_nr] +=
                        hashrate_monitor->domain_measurements[asic_nr][domain_nr].hashrate;
                }
            }
        }
    }
    snapshot.frequency_mhz = power_management->frequency_value;
    snapshot.core_voltage_mv = VCORE_get_voltage_mv(state);
    snapshot.power_w = power_management->power;
    snapshot.error_percentage = module->error_percentage;
    snapshot.error_percentage_average = module->error_percentage_average;
    snapshot.overheat_mode = nvs_config_get_bool(NVS_CONFIG_OVERHEAT_MODE);
    snapshot.wifi_rssi_dbm = -128;
    if (module->is_connected) {
        get_wifi_current_rssi(&snapshot.wifi_rssi_dbm);
    }
    snapshot.dns_ok_count = s_dns_probe.ok_count;
    snapshot.dns_fail_count = s_dns_probe.fail_count;
    snapshot.pool_connected = module->pool_connected;
    snapshot.pool_error_count = module->pool_error_count;
    snapshot.work_count = module->work_received;
    snapshot.using_fallback = module->is_using_fallback;
    pool_url = snapshot.using_fallback ? module->fallback_pool_url : module->pool_url;
    snprintf(snapshot.pool_url, sizeof(snapshot.pool_url), "%s", pool_url ? pool_url : "-");
    snapshot.pool_port = snapshot.using_fallback ? module->fallback_pool_port : module->pool_port;
    snapshot.pool_switch_count = s_pool_switch_count;
    snapshot.wifi_offline = self_test->wifi_offline;
    snapshot.wifi_retries = self_test->wifi_retries;
    snapshot.chip_temp_c = power_management->chip_temp2_avg > power_management->chip_temp_avg
                               ? power_management->chip_temp2_avg
                               : power_management->chip_temp_avg;
    snapshot.vr_temp_c = power_management->vr_temp;
    snapshot.fan_auto = power_management->auto_ctrl;
    snapshot.pid_temp_target_c = power_management->target_temp;
    snapshot.manual_fan_percent = nvs_config_get_u16(NVS_CONFIG_MANUAL_FAN_SPEED);
    snapshot.fan_percent = power_management->fan_perc;
    snapshot.fan_rpm = power_management->fan_rpm;
    final_test_service_get_power_status(state, &snapshot.power_status);
    final_test_freeze_power_status(&snapshot.power_status);

    self_test->runtime_snapshot = snapshot;
    self_test->runtime_snapshot.valid = true;
    self_test->aging_elapsed_seconds = snapshot.aging_elapsed_seconds;

    ESP_LOGI(TAG,
             "Final-test snapshot captured: elapsed=%us frequency=%.2fMHz voltage=%dmV power=%.2fW current_hashrate=%.2fGh/s hashrate_1m=%.2fGh/s average_hashrate=%.2fGh/s temp=%.2fC vrtemp=%.2fC %s=%llu",
             (unsigned)snapshot.aging_elapsed_seconds,
             snapshot.frequency_mhz,
             (int)snapshot.core_voltage_mv,
             snapshot.power_w,
             snapshot.current_hashrate,
             snapshot.hashrate_1m,
             snapshot.hashrate_average,
             snapshot.chip_temp_c,
             snapshot.vr_temp_c,
             snapshot.is_offline ? "work" : "jobs",
             (unsigned long long)snapshot.work_count);
}

static void final_test_begin_stop(GlobalState *state, uint32_t aging_elapsed_seconds)
{
    SelfTestModule *self_test;

    if (state == NULL) {
        return;
    }

    self_test = &state->SELF_TEST_MODULE;
    final_test_capture_runtime_snapshot(state, aging_elapsed_seconds);
    if (self_test->stop_prepared) {
        return;
    }

    self_test->stop_prepared = true;
    if (self_test->is_offline) {
        ESP_LOGI(TAG, "Offline final-test runtime stop deferred until work sender exits");
        return;
    }

    SYSTEM_prepare_for_sleep(state, false);
    ESP_LOGI(TAG, "Final-test runtime stopped after snapshot capture");
}

static void final_test_format_diagnostics(const FinalTestRuntimeSnapshot *snapshot, char *out, size_t out_size)
{
    char domains[96];

    if (out == NULL || out_size == 0) {
        return;
    }

    out[0] = '\0';
    if (snapshot == NULL || !snapshot->valid) {
        return;
    }

    final_test_format_domains(snapshot, domains, sizeof(domains));

    if (snapshot->is_offline) {
        snprintf(out,
                 out_size,
                 "elapsed=%u,freq=%.2f,vol=%d,power=%.2f,ghs_avg=%.2f,domains=%s,err=%.2f,err_avg=%.2f,work=%llu,temp=%.2f,vrtemp=%.2f,fan_mode=%s,fan=%.2f,rpm=%d",
                 (unsigned)snapshot->aging_elapsed_seconds,
                 snapshot->frequency_mhz,
                 (int)snapshot->core_voltage_mv,
                 snapshot->power_w,
                 snapshot->hashrate_average,
                 domains,
                 snapshot->error_percentage,
                 snapshot->error_percentage_average,
                 (unsigned long long)snapshot->work_count,
                 snapshot->chip_temp_c,
                 snapshot->vr_temp_c,
                 snapshot->fan_auto ? "auto" : "manual",
                 snapshot->fan_percent,
                 snapshot->fan_rpm);
        return;
    }

    snprintf(out,
             out_size,
             "elapsed=%u,freq=%.2f,vol=%d,power=%.2f,ghs_avg=%.2f,domains=%s,err=%.2f,err_avg=%.2f,rssi=%d,dns=%lu/%lu,pool_conn=%d,pool_err=%lu,jobs=%llu,wifi_offline=%lu,wifi_retries=%lu,temp=%.2f,vrtemp=%.2f,fan_mode=%s,fan=%.2f,rpm=%d",
             (unsigned)snapshot->aging_elapsed_seconds,
             snapshot->frequency_mhz,
             (int)snapshot->core_voltage_mv,
             snapshot->power_w,
             snapshot->hashrate_average,
             domains,
             snapshot->error_percentage,
             snapshot->error_percentage_average,
             snapshot->wifi_rssi_dbm,
             (unsigned long)snapshot->dns_ok_count,
             (unsigned long)snapshot->dns_fail_count,
             snapshot->pool_connected ? 1 : 0,
             (unsigned long)snapshot->pool_error_count,
             (unsigned long long)snapshot->work_count,
             (unsigned long)snapshot->wifi_offline,
             (unsigned long)snapshot->wifi_retries,
             snapshot->chip_temp_c,
             snapshot->vr_temp_c,
             snapshot->fan_auto ? "auto" : "manual",
             snapshot->fan_percent,
             snapshot->fan_rpm);
}

static void final_test_format_domains(const FinalTestRuntimeSnapshot *snapshot, char *out, size_t out_size)
{
    size_t used = 0;

    if (out == NULL || out_size == 0) {
        return;
    }

    out[0] = '\0';
    if (snapshot == NULL || snapshot->hash_domain_count == 0) {
        snprintf(out, out_size, "-");
        return;
    }

    for (uint8_t domain_nr = 0; domain_nr < snapshot->hash_domain_count; domain_nr++) {
        int written = snprintf(out + used,
                               out_size - used,
                               "%s%.2f",
                               domain_nr == 0 ? "" : "|",
                               snapshot->domain_hashrates[domain_nr]);
        if (written < 0 || (size_t)written >= out_size - used) {
            out[out_size - 1] = '\0';
            return;
        }
        used += (size_t)written;
    }
}

static void final_test_set_error_msg(GlobalState *state, char *out, size_t out_size, const char *reason_fmt, ...)
{
    char reason[FINAL_TEST_POWER_STATUS_MSG_SIZE];
    char diagnostics[FINAL_TEST_DIAG_BUFFER_SIZE];
    va_list args;

    if (out == NULL || out_size == 0) {
        return;
    }

    reason[0] = '\0';
    diagnostics[0] = '\0';

    if (reason_fmt != NULL) {
        va_start(args, reason_fmt);
        vsnprintf(reason, sizeof(reason), reason_fmt, args);
        va_end(args);
    }
    const FinalTestRuntimeSnapshot *snapshot = state ? &state->SELF_TEST_MODULE.runtime_snapshot : NULL;
    final_test_format_diagnostics(snapshot, diagnostics, sizeof(diagnostics));
    if (snapshot && snapshot->valid && !strstr(reason, ",pid_target=")) {
        size_t used = strlen(diagnostics);
        snprintf(diagnostics + used, sizeof(diagnostics) - used,
                 ",pid_target=%.2f", snapshot->pid_temp_target_c);
    }

    memset(out, 0, out_size);
    if (reason[0] != '\0' && diagnostics[0] != '\0') {
        snprintf(out, out_size, "%s,%s", reason, diagnostics);
    } else if (reason[0] != '\0') {
        snprintf(out, out_size, "%s", reason);
    } else {
        snprintf(out, out_size, "%s", diagnostics);
    }
}

static void final_test_dns_probe_task(void *arg)
{
    GlobalState *state = (GlobalState *)arg;

    while (state != NULL &&
           state->SELF_TEST_MODULE.is_active &&
           !state->SELF_TEST_MODULE.is_pt &&
           !state->SELF_TEST_MODULE.is_all_finished) {
        uint64_t now_ms = esp_timer_get_time() / 1000ULL;

        (void)network_probe_poll_dns(&s_dns_probe,
                                     now_ms,
                                     state->SYSTEM_MODULE.is_connected);
        vTaskDelay(pdMS_TO_TICKS(1000));
    }

    s_dns_probe_task = NULL;
    vTaskDelete(NULL);
}

static void final_test_start_dns_probe_task(GlobalState *state)
{
    if (state == NULL || s_dns_probe_task != NULL) {
        return;
    }

    if (xTaskCreate(final_test_dns_probe_task,
                    "final_dns_probe",
                    FINAL_TEST_DNS_PROBE_TASK_STACK,
                    state,
                    tskIDLE_PRIORITY + 1,
                    &s_dns_probe_task) != pdPASS) {
        ESP_LOGW(TAG, "Failed to create final test DNS probe task");
        s_dns_probe_task = NULL;
    }
}

static esp_err_t final_test_service_tick(GlobalState *state, size_t message_len)
{
    SelfTestModule *self_test;
    bool forced_success = false;
    uint32_t forced_errcode = 0;
    const char *forced_reason = NULL;
    uint64_t now_ms;
    uint64_t aging_started_ms;
    uint32_t aging_elapsed_seconds;
    bool asic_initialization_in_progress;
    bool asic_initialized;

    if (state == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    self_test = &state->SELF_TEST_MODULE;
    if (!self_test->is_finished && state->ASIC_initalized && !s_asic_initialization_in_progress &&
        s_aging_started_ms == 0)
        final_test_service_asic_initialization_completed(state, true);
    now_ms = esp_timer_get_time() / 1000ULL;
    aging_elapsed_seconds = final_test_service_elapsed_seconds(state, now_ms);
    if (!self_test->is_all_finished) {
        self_test->aging_elapsed_seconds = aging_elapsed_seconds;
    }

    if (!self_test->is_finished && final_test_service_take_forced_result(&forced_success, &forced_errcode, &forced_reason)) {
        final_test_begin_stop(state, aging_elapsed_seconds);
        self_test->is_finished = true;
        self_test->pending_error_code = forced_success ? 0 : forced_errcode;

        ESP_LOGW(TAG,
                 "Final test forced via HTTP: success=%d errcode=%lu reason=%s",
                 forced_success ? 1 : 0,
                 (unsigned long)self_test->pending_error_code,
                 forced_reason ? forced_reason : "");
        // Allow the offline stop hook to join hardware tasks before persistence.
        return ESP_OK;
    }

    if (!self_test->is_finished) {
        refresh_runtime_ui_texts(state, message_len);
        portENTER_CRITICAL(&s_timing_mux);
        aging_started_ms = s_aging_started_ms;
        asic_initialization_in_progress = s_asic_initialization_in_progress;
        asic_initialized = state->ASIC_initalized;
        portEXIT_CRITICAL(&s_timing_mux);
        if (!asic_initialized || asic_initialization_in_progress || aging_started_ms == 0) {
            SelfTestUiModule *self_test_ui = &state->SELF_TEST_UI_MODULE;
            if (asic_initialization_in_progress &&
                final_test_ui_try_lock(self_test_ui, SELF_TEST_UI_LOCK_TIMEOUT_MS)) {
                if (self_test_ui->message != NULL) {
                    snprintf(self_test_ui->message,
                             message_len,
                             "%s",
                             "ASIC_initalized");
                }
                self_test_ui_text_unlock(self_test_ui);
            }
            return ESP_OK;
        }
        if ((self_test->temp_history_enabled || s_ft2_temperature.config.self) &&
            now_ms >= s_history_next_sample_ms &&
            (uint64_t)s_history_sample_cycles * self_test->temp_history_interval_s <
                (uint64_t)self_test->time_min * 60ULL) {
            // Count triggers independently of storage capacity or write success.
            // Delayed cycles are not backfilled with duplicate readings.
            ++s_history_sample_cycles;
            s_history_next_sample_ms = now_ms +
                (uint64_t)self_test->temp_history_interval_s * 1000ULL;
            const PowerManagementModule *power = &state->POWER_MANAGEMENT_MODULE;
            const float asic = power->chip_temp_avg;
            const float local = power->ambi_temp;
            if (s_ft2_temperature.config.self) {
                ft2_temperature_judge_sample(&s_ft2_temperature, s_history_sample_cycles, asic,
                                             startup_cooling_get_initial(state), local);
            }
            if (self_test->temp_history_enabled) {
                (void)aging_temp_history_sample(asic, local,
                    state->DEVICE_CONFIG.TPS546 ? power->vr_temp : NAN,
                    power->fan_rpm, power->core_voltage_mv, power->current, aging_elapsed_seconds);
            }
        }
        return final_test_service_poll(state, aging_elapsed_seconds, message_len);
    }

    if (!self_test->is_all_finished) {
        return final_test_service_finalize(state, aging_elapsed_seconds, message_len);
    }

    return ESP_OK;
}

void final_test_service_format_elapsed(uint32_t elapsed_s, char *out, size_t out_size)
{
    const unsigned days = (unsigned)(elapsed_s / 86400U);
    const unsigned hours = (unsigned)(elapsed_s / 3600U % 24U);
    const unsigned minutes = (unsigned)(elapsed_s / 60U % 60U);
    const unsigned seconds = (unsigned)(elapsed_s % 60U);

    if (days > 0) {
        snprintf(out, out_size, "Aging: %ud %uh %um %us", days, hours, minutes, seconds);
    } else if (hours > 0) {
        snprintf(out, out_size, "Aging: %uh %um %us", hours, minutes, seconds);
    } else if (minutes > 0) {
        snprintf(out, out_size, "Aging: %um %us", minutes, seconds);
    } else {
        snprintf(out, out_size, "Aging: %us", seconds);
    }
}

static esp_err_t final_test_service_poll(GlobalState *state, uint32_t aging_elapsed_seconds, size_t message_len)
{
    SelfTestModule *self_test;
    SelfTestUiModule *self_test_ui;
    SystemModule *module;
    PowerManagementModule *power_management;
    double temp_input;
    float target_power_min;
    float target_power_max;
    bool overheat_fault;
    bool temp_fault;
    bool error_percentage_fault;
    bool power_fault;
    bool fan_fault;
    uint32_t temperature_fault_code;
    bool duration_elapsed = false;
    bool wifi_timeout_triggered = false;
    bool pool_timeout_triggered = false;
    bool pool_job_timeout_triggered = false;
    bool overheat_triggered = false;
    bool temp_triggered = false;
    bool error_percentage_triggered = false;
    bool power_triggered = false;
    bool fan_triggered = false;

    if (state == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    self_test = &state->SELF_TEST_MODULE;
    SelfTestModule limits;
    final_test_config_snapshot(self_test, &limits);
    self_test_ui = &state->SELF_TEST_UI_MODULE;
    module = &state->SYSTEM_MODULE;
    power_management = &state->POWER_MANAGEMENT_MODULE;

    // Fail on the first valid fault sample, before timeout/network gates and before power-off.
    FinalTestPowerStatus power_status;
    final_test_power_status_read(state->DEVICE_CONFIG.TPS546, &power_status);
    bool snapshot_fault = final_test_power_status_has_fault(&power_status);
    bool power_fault_active = self_test->is_active && !self_test->is_pt && state->DEVICE_CONFIG.TPS546 &&
                              !power_management->disabled && !module->sleep_mode_active &&
                              (module->control_enable || self_test->is_offline) &&
                              snapshot_fault;
    if (power_fault_active) {
        char registers[FINAL_TEST_POWER_STATUS_MSG_SIZE];
        final_test_power_status_format(&power_status, registers, sizeof(registers));
        ESP_LOGI(TAG, "[AGING_POWER_FAULT] elapsed=%lu trigger=immediate freeze=first_fault_sample before_stop %s",
                 (unsigned long)aging_elapsed_seconds, registers);
        final_test_freeze_power_status(&power_status);
        self_test->pending_error_code = FINAL_TEST_ERROR_POWER_FAULT;
        final_test_begin_stop(state, aging_elapsed_seconds);
        self_test->is_finished = true;
        ESP_LOGE(TAG, "Final test power fault code=%d %s", FINAL_TEST_ERROR_POWER_FAULT, registers);
        return ESP_OK;
    }

    if (final_test_ui_try_lock(self_test_ui, SELF_TEST_UI_LOCK_TIMEOUT_MS)) {
        if (self_test_ui->finished != NULL) {
            final_test_service_format_elapsed(aging_elapsed_seconds, self_test_ui->finished, message_len);
        }
        self_test_ui_text_unlock(self_test_ui);
    }
    duration_elapsed = (self_test->temp_history_enabled || s_ft2_temperature.config.self)
        ? (uint64_t)s_history_sample_cycles * self_test->temp_history_interval_s >=
              (uint64_t)limits.time_min * 60ULL
        : aging_elapsed_seconds >= (limits.time_min * 60);

    temp_input = power_management->chip_temp2_avg > power_management->chip_temp_avg
                     ? power_management->chip_temp2_avg
                     : power_management->chip_temp_avg;
    target_power_min = limits.power_min;
    target_power_max = limits.power_max;
    if (!duration_elapsed && !module->is_connected && !self_test->is_offline && s_wifi_connected_ms == 0) {
        s_wifi_disconnected_since_ms = 0;
        s_wifi_offline_accumulated_ms = 0;
        s_pool_disconnected_since_ms = 0;
        s_jobs_zero_since_ms = 0;
        self_test->wifi_offline = 0;
        self_test->wifi_retries = 0;
        self_test->overheat_error_count = 0;
        self_test->temp_error_count = 0;
        self_test->error_percentage_error_count = 0;
        self_test->power_error_count = 0;
        self_test->fan_error_count = 0;
        return ESP_OK;
    }

    uint64_t now_ms = esp_timer_get_time() / 1000ULL;
    if (!self_test->is_offline && module->is_connected && module->is_using_fallback != s_last_using_fallback) {
        s_last_using_fallback = module->is_using_fallback;
        s_pool_switch_count++;
    }

    wifi_timeout_triggered = final_test_wifi_offline_update(self_test->is_offline,
                                                            self_test->is_offline || s_wifi_connected_ms != 0,
                                                            module->is_connected,
                                                            now_ms,
                                                            limits.wifi_disconnect_timeout_s,
                                                            wifi_get_reconnect_attempt_count(),
                                                            &self_test->wifi_offline,
                                                            &self_test->wifi_retries);

    final_test_network_timeout_update(self_test->is_offline,
                                      self_test->is_offline || s_wifi_connected_ms != 0,
                                      module->is_connected,
                                      module->pool_connected,
                                      self_test->online_job_count,
                                      limits.pool_detect_timeout_s,
                                      now_ms,
                                      &pool_timeout_triggered,
                                      &pool_job_timeout_triggered);

    overheat_fault = nvs_config_get_bool(NVS_CONFIG_OVERHEAT_MODE);
    temperature_fault_code = final_test_temperature_fault_code(power_management->auto_ctrl,
                                                               temp_input,
                                                               limits.target_temp_c,
                                                               power_management->fan_perc);
    temp_fault = temperature_fault_code != 0;
    error_percentage_fault = final_test_error_percentage_check_enabled(aging_elapsed_seconds, limits.error_percentage_delay_s) &&
                             final_test_error_percentage_out_of_range(module->error_percentage_average,
                                                                      limits.error_percentage_min,
                                                                      limits.error_percentage_max) &&
                             module->hashrate_average < limits.error_percentage_hashrate_min;
    power_fault = power_management->power < target_power_min || power_management->power > target_power_max;
    fan_fault = power_management->fan_rpm < limits.fan_rpm_min ||
                power_management->fan_rpm > limits.fan_rpm_max;

    if (overheat_fault) {
        ESP_LOGI(TAG, "detected: overheat_mode=%s", overheat_fault ? "true" : "false");
        if (self_test->overheat_error_count < 3) {
            self_test->overheat_error_count++;
        } else {
            overheat_triggered = true;
            self_test->overheat_error_count = 0;
        }
    } else {
        self_test->overheat_error_count = 0;
    }

    if (temp_fault) {
        ESP_LOGI(TAG,
                 "detected: chip_temp=%.2f°C, target_temp=%u°C, fan_mode=%s, fan_perc=%.2f%%",
                 temp_input,
                 (unsigned)limits.target_temp_c,
                 power_management->auto_ctrl ? "auto" : "manual",
                 power_management->fan_perc);
    }
    temp_triggered = final_test_consecutive_fault_update(&self_test->temp_error_count,
                                                         limits.temp_target_err_count,
                                                         temp_fault);

    if (error_percentage_fault) {
        ESP_LOGI(TAG,
                 "detected: errorPercentageAvg=%.2f%%, target_errorPercentage_min=%.2f%%, target_errorPercentage_max=%.2f%%, hashrateAvg=%.2fGh/s, error_percentage_hashrate_min=%.2fGh/s",
                 module->error_percentage_average,
                 limits.error_percentage_min,
                 limits.error_percentage_max,
                 module->hashrate_average,
                 limits.error_percentage_hashrate_min);
        self_test->error_percentage_error_count++;
        if (self_test->error_percentage_error_count >= limits.error_percentage_target_err_count) {
            error_percentage_triggered = true;
            self_test->error_percentage_error_count = 0;
        }
    } else {
        self_test->error_percentage_error_count = 0;
    }

    if (power_fault) {
        ESP_LOGI(TAG,
                 "detected: power=%.2fW, target_power_min=%.2fW, target_power_max=%.2fW",
                 power_management->power,
                 target_power_min,
                 target_power_max);
        self_test->power_error_count++;
        if (self_test->power_error_count >= limits.power_target_err_count) {
            power_triggered = true;
            self_test->power_error_count = 0;
        }
    } else {
        self_test->power_error_count = 0;
    }

    if (fan_fault) {
        ESP_LOGI(TAG,
                 "detected: fan_rpm=%u, target_fan_rpm_min=%u, target_fan_rpm_max=%u",
                 (unsigned)power_management->fan_rpm,
                 (unsigned)limits.fan_rpm_min,
                 (unsigned)limits.fan_rpm_max);
    }
    fan_triggered = final_test_consecutive_fault_update(&self_test->fan_error_count,
                                                        limits.fan_target_err_count,
                                                        fan_fault);

    if (wifi_timeout_triggered) {
        final_test_begin_stop(state, aging_elapsed_seconds);
        self_test->pending_error_code = FINAL_TEST_ERROR_WIFI_DISCONNECT_TIMEOUT;
        self_test->is_finished = true;
    } else if (pool_timeout_triggered) {
        final_test_begin_stop(state, aging_elapsed_seconds);
        self_test->pending_error_code = FINAL_TEST_ERROR_POOL_CONNECTION_TIMEOUT;
        self_test->is_finished = true;
    } else if (pool_job_timeout_triggered) {
        final_test_begin_stop(state, aging_elapsed_seconds);
        self_test->pending_error_code = FINAL_TEST_ERROR_POOL_JOB_TIMEOUT;
        self_test->is_finished = true;
    } else if (overheat_triggered) {
        final_test_begin_stop(state, aging_elapsed_seconds);
        self_test->pending_error_code = 902;
        self_test->is_finished = true;
    } else if (temp_triggered) {
        final_test_begin_stop(state, aging_elapsed_seconds);
        self_test->pending_error_code = temperature_fault_code;
        self_test->is_finished = true;
    } else if (error_percentage_triggered) {
        final_test_begin_stop(state, aging_elapsed_seconds);
        self_test->pending_error_code = FINAL_TEST_ERROR_OVER_ERRPERCENTAGE;
        self_test->is_finished = true;
    } else if (power_triggered) {
        final_test_begin_stop(state, aging_elapsed_seconds);
        self_test->pending_error_code = 901;
        self_test->is_finished = true;
    } else if (fan_triggered) {
        final_test_begin_stop(state, aging_elapsed_seconds);
        self_test->pending_error_code = FINAL_TEST_ERROR_FAN_RPM_RANGE;
        self_test->is_finished = true;
    } else if (duration_elapsed) {
        final_test_begin_stop(state, aging_elapsed_seconds);
        self_test->is_finished = true;
    }

    return ESP_OK;
}

static void final_test_check_ft2_temperature(GlobalState *state, size_t message_len)
{
    SelfTestModule *test = &state->SELF_TEST_MODULE;
    Ft2TemperatureJudge *judge = &s_ft2_temperature;
    if (!test->is_offline || !judge->config.self) return;

    ft2_temperature_judge_finish(judge);
    final_test_release_ft2_average_samples();
    if (!test->is_success) return; // Preserve the original hardware or aging failure.

    char *message = state->SELF_TEST_UI_MODULE.error_msg;
    for (unsigned i = 0; i < FT2_RISE_COUNT; ++i) {
        const unsigned bit = 1U << i;
        if (!(judge->config.enabled & bit)) continue;
        const bool valid = (judge->result.valid & bit) != 0;
        if (valid && judge->result.values[i] <= judge->config.limits[i]) continue;

        test->is_success = false;
        test->error_code = final_test_service_error_code_for_mode(
            true, valid ? FINAL_TEST_ERROR_TEMPERATURE_RISE_LIMIT
                        : FINAL_TEST_ERROR_TEMPERATURE_RISE_NO_SAMPLE);
        if (valid) {
            final_test_set_error_msg(state, message, message_len,
                "temp_rise=above_limit,metric=%s,value=%.2f,limit=%.2f",
                ft2_rise_value_field(i), judge->result.values[i], judge->config.limits[i]);
        } else {
            final_test_set_error_msg(state, message, message_len,
                "temp_rise=unavailable,metric=%s", ft2_rise_value_field(i));
        }
        return;
    }
}

static esp_err_t final_test_service_finalize(GlobalState *state, uint32_t aging_elapsed_seconds, size_t message_len)
{
    SelfTestModule *self_test;
    SelfTestUiModule *self_test_ui;
    const FinalTestRuntimeSnapshot *snapshot;
    FinalTestConfig cfg;
    float target_power_min;
    float target_power_max;
    uint16_t target_fan_rpm_min;
    uint16_t target_fan_rpm_max;
    float target_ghs_min;
    float target_ghs_max;
    float target_error_percentage_min;
    float target_error_percentage_max;
    float target_error_percentage_hashrate_min;
    uint16_t target_error_percentage_delay_s;
    uint32_t pending_error_code;

    if (state == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    self_test = &state->SELF_TEST_MODULE;
    SelfTestModule limits;
    final_test_config_snapshot(self_test, &limits);
    self_test_ui = &state->SELF_TEST_UI_MODULE;
    final_test_begin_stop(state, aging_elapsed_seconds);
    snapshot = &self_test->runtime_snapshot;
    self_test->last_ghs = snapshot->hashrate_1m;
    self_test->last_power = snapshot->power_w;
    pending_error_code = self_test->pending_error_code;

    esp_err_t history_finish_err = aging_temp_history_finish(snapshot->aging_elapsed_seconds);
    AgingTempHistoryFault history_fault = history_finish_err == ESP_OK
                                               ? aging_temp_history_fault()
                                               : AGING_TEMP_HISTORY_FAULT_PERSIST;
    if (history_finish_err != ESP_OK) {
        ESP_LOGE(TAG,
                 "Temperature history final persistence failed: %s",
                 esp_err_to_name(history_finish_err));
    }

    memset(&cfg, 0, sizeof(cfg));
    factory_settings_load_final(&cfg);

    target_power_min = limits.power_min;
    target_power_max = limits.power_max;
    target_fan_rpm_min = limits.fan_rpm_min;
    target_fan_rpm_max = limits.fan_rpm_max;
    target_ghs_min = limits.ghs_min;
    target_ghs_max = limits.ghs_max;
    target_error_percentage_min = limits.error_percentage_min;
    target_error_percentage_max = limits.error_percentage_max;
    target_error_percentage_hashrate_min = limits.error_percentage_hashrate_min;
    target_error_percentage_delay_s = limits.error_percentage_delay_s;

    if (history_fault != AGING_TEMP_HISTORY_FAULT_NONE) {
        const char *reason = history_finish_err != ESP_OK ? "history_save=failed"
                                                           : aging_temp_history_fault_reason();
        if (self_test_ui->error_msg) {
            final_test_set_error_msg(state, self_test_ui->error_msg, message_len, "%s", reason);
        } else {
            s_aging_initialization_reason = reason;
        }
        self_test->is_success = false;
        self_test->error_code = final_test_service_error_code_for_mode(
            self_test->is_offline, FINAL_TEST_ERROR_INITIALIZATION);
        ESP_LOGI(TAG,
                 "Final test failed with temperature history error code %lu",
                 (unsigned long)self_test->error_code);
    } else if (final_test_service_has_forced_result() && !final_test_service_last_forced_success()) {
        if (self_test_ui->error_msg) {
            final_test_set_error_msg(state,
                                     self_test_ui->error_msg,
                                     message_len,
                                     "%s",
                                     final_test_service_last_forced_reason());
        }
        self_test->is_success = false;
        self_test->error_code = final_test_service_error_code_for_mode(self_test->is_offline,
                                                                      pending_error_code);
        ESP_LOGI(TAG, "Final test forced to fail via HTTP, errcode=%lu", (unsigned long)self_test->error_code);
    } else if (final_test_service_has_forced_result() && final_test_service_last_forced_success()) {
        if (self_test_ui->error_msg) {
            final_test_set_error_msg(state,
                                     self_test_ui->error_msg,
                                     message_len,
                                     "%s",
                                     final_test_service_last_forced_reason());
        }
        self_test->is_success = true;
        ESP_LOGI(TAG,
                 "Final test forced to pass via HTTP, using snapshot power=%.2fW hashrate=%.2fGh/s",
                 self_test->last_power,
                 self_test->last_ghs);
    } else if (pending_error_code) {
        if (self_test_ui->error_msg) {
            switch (pending_error_code) {
                case FINAL_TEST_ERROR_POWER_FAULT: {
                    char registers[FINAL_TEST_POWER_STATUS_MSG_SIZE];
                    final_test_power_status_format(&snapshot->power_status, registers, sizeof(registers));
                    final_test_set_error_msg(state, self_test_ui->error_msg, message_len,
                                             "%s", registers);
                    break;
                }
                case 901: {
                    char registers[FINAL_TEST_POWER_STATUS_MSG_SIZE];
                    final_test_power_status_format(&snapshot->power_status, registers, sizeof(registers));
                    final_test_set_error_msg(state,
                                             self_test_ui->error_msg,
                                             message_len,
                                             "%s,power_range=%.2f-%.2f",
                                             registers,
                                             target_power_min,
                                             target_power_max);
                    break;
                }
                case 902:
                    final_test_set_error_msg(state,
                                             self_test_ui->error_msg,
                                             message_len,
                                             "overheat=%d",
                                             snapshot->overheat_mode ? 1 : 0);
                    break;
                case 903:
                    final_test_set_error_msg(state,
                                             self_test_ui->error_msg,
                                             message_len,
                                             "temp_target=%u,pid_target=%.2f",
                                             (unsigned)limits.target_temp_c,
                                             snapshot->pid_temp_target_c);
                    break;
                case FINAL_TEST_ERROR_MANUAL_FAN_TEMP:
                    final_test_set_error_msg(state,
                                             self_test_ui->error_msg,
                                             message_len,
                                             "temp_target=%u,manual_fan=%u",
                                             (unsigned)limits.target_temp_c,
                                             (unsigned)snapshot->manual_fan_percent);
                    break;
                case FINAL_TEST_ERROR_FAN_RPM_RANGE:
                    final_test_set_error_msg(state,
                                             self_test_ui->error_msg,
                                             message_len,
                                             "fan_rpm=%u,fan_rpm_range=%u-%u",
                                             (unsigned)snapshot->fan_rpm,
                                             (unsigned)target_fan_rpm_min,
                                             (unsigned)target_fan_rpm_max);
                    break;
                case FINAL_TEST_ERROR_OVER_ERRPERCENTAGE:
                    final_test_set_error_msg(state,
                                             self_test_ui->error_msg,
                                             message_len,
                                             "err_range=%.2f-%.2f,ghs_avg_min=%.2f",
                                             target_error_percentage_min,
                                             target_error_percentage_max,
                                             target_error_percentage_hashrate_min);
                    break;
                case FINAL_TEST_ERROR_POOL_CONNECTION_TIMEOUT:
                    final_test_set_error_msg(state,
                                             self_test_ui->error_msg,
                                             message_len,
                                             "pool=%s:%u,timeout=%u,switches=%lu",
                                             snapshot->pool_url,
                                             (unsigned)snapshot->pool_port,
                                             (unsigned)limits.pool_detect_timeout_s,
                                             (unsigned long)snapshot->pool_switch_count);
                    break;
                case FINAL_TEST_ERROR_POOL_JOB_TIMEOUT:
                    final_test_set_error_msg(state,
                                             self_test_ui->error_msg,
                                             message_len,
                                             "pool=%s:%u,timeout=%u,switches=%lu,jobs=0",
                                             snapshot->pool_url,
                                             (unsigned)snapshot->pool_port,
                                             (unsigned)limits.pool_detect_timeout_s,
                                             (unsigned long)snapshot->pool_switch_count);
                    break;
                case FINAL_TEST_ERROR_WIFI_DISCONNECT_TIMEOUT:
                    final_test_set_error_msg(state,
                                             self_test_ui->error_msg,
                                             message_len,
                                             "wifi_limit=%u",
                                             (unsigned)limits.wifi_disconnect_timeout_s);
                    break;
                default:
                    final_test_set_error_msg(state,
                                             self_test_ui->error_msg,
                                             message_len,
                                             "%s",
                                             "result=fail");
                    break;
            }
        }
        self_test->error_code = final_test_service_error_code_for_mode(self_test->is_offline,
                                                                      pending_error_code);
        self_test->is_success = false;
        ESP_LOGI(TAG, "Final test failed with error code %lu", (unsigned long)self_test->error_code);
    } else if (snapshot->hashrate_1m < target_ghs_min ||
               (target_ghs_max > 0.0f && snapshot->hashrate_1m > target_ghs_max)) {
        if (self_test_ui->error_msg) {
            final_test_set_error_msg(state,
                                     self_test_ui->error_msg,
                                     message_len,
                                     "ghs_range=%.2f-%.2f,ghs_1m=%.2f",
                                     target_ghs_min,
                                     target_ghs_max,
                                     snapshot->hashrate_1m);
        }
        self_test->error_code = final_test_service_error_code_for_mode(self_test->is_offline, 900);
        self_test->is_success = false;
        ESP_LOGI(TAG,
                 "Hashrate test failed: measured hashrate_1m=%.2fGh/s, target hashrate min=%.2fGh/s, target hashrate max=%.2fGh/s",
                 snapshot->hashrate_1m,
                 target_ghs_min,
                 target_ghs_max);
    } else if (snapshot->power_w < target_power_min || snapshot->power_w > target_power_max) {
        if (self_test_ui->error_msg) {
            char registers[FINAL_TEST_POWER_STATUS_MSG_SIZE];
            final_test_power_status_format(&snapshot->power_status, registers, sizeof(registers));
            final_test_set_error_msg(state,
                                     self_test_ui->error_msg,
                                     message_len,
                                     "%s,power_range=%.2f-%.2f",
                                     registers,
                                     target_power_min,
                                     target_power_max);
        }
        self_test->error_code = final_test_service_error_code_for_mode(self_test->is_offline, 901);
        self_test->is_success = false;
        ESP_LOGI(TAG,
                 "Power test failed: measured power=%.2fW, target power min=%.2fW, target power max=%.2fW",
                 snapshot->power_w,
                 target_power_min,
                 target_power_max);
    } else if (final_test_error_percentage_check_enabled(snapshot->aging_elapsed_seconds, target_error_percentage_delay_s) &&
               final_test_error_percentage_out_of_range(snapshot->error_percentage_average,
                                                        target_error_percentage_min,
                                                        target_error_percentage_max) &&
               snapshot->hashrate_average < target_error_percentage_hashrate_min) {
        if (self_test_ui->error_msg) {
            final_test_set_error_msg(state,
                                     self_test_ui->error_msg,
                                     message_len,
                                     "err_range=%.2f-%.2f,ghs_avg_min=%.2f",
                                     target_error_percentage_min,
                                     target_error_percentage_max,
                                     target_error_percentage_hashrate_min);
        }
        self_test->error_code = final_test_service_error_code_for_mode(
            self_test->is_offline,
            FINAL_TEST_ERROR_OVER_ERRPERCENTAGE);
        self_test->is_success = false;
        ESP_LOGI(TAG,
                 "Error percentage test failed: measured errorPercentageAvg=%.2f%%, target errorPercentage min=%.2f%%, target errorPercentage max=%.2f%%, measured hashrateAvg=%.2fGh/s, target hashrate avg min=%.2fGh/s",
                 snapshot->error_percentage_average,
                 target_error_percentage_min,
                 target_error_percentage_max,
                 snapshot->hashrate_average,
                 target_error_percentage_hashrate_min);
    } else {
        if (self_test_ui->error_msg) {
            final_test_set_error_msg(state,
                                     self_test_ui->error_msg,
                                     message_len,
                                     "%s",
                                     "result=pass");
        }

        self_test->is_success = true;

    }

    final_test_check_ft2_temperature(state, message_len);

    ESP_LOGI(TAG,
             "Test finished: success=%s, power=%.2fW, hashrate=%.2fGh/s, errorPercentageAvg=%.2f%%, target_power_min=%.2fW, target_power_max=%.2fW, target_ghs_min=%.2fGh/s, target_ghs_max=%.2fGh/s, target_errorPercentage_min=%.2f%%, target_errorPercentage_max=%.2f%%",
             self_test->is_success ? "true" : "false",
             snapshot->power_w,
             snapshot->current_hashrate,
             snapshot->error_percentage_average,
             target_power_min,
             target_power_max,
             target_ghs_min,
             target_ghs_max,
             target_error_percentage_min,
             target_error_percentage_max);

    self_test->pending_error_code = 0;
    if (!self_test->is_offline) {
        float initial = startup_cooling_get_initial(state);
        FinalTestResult result = {
            .finished = true, .success = self_test->is_success,
            .last_power_w = self_test->last_power, .last_ghs = self_test->last_ghs,
            .ambi_temp_init = isfinite(initial) ? initial : 0.0f,
            .ambi_temp_init_valid = isfinite(initial),
            .voltage_tuning_status = snapshot->voltage_tuning_status,
            .fan_mode = snapshot_fan_mode(snapshot),
        };
        esp_err_t save_err = factory_settings_save_final_result(&result);
        if (save_err != ESP_OK) return save_err;
    }
    self_test->is_all_finished = true;
    ESP_LOGI(TAG, "Final-test result published after runtime stop");

    return ESP_OK;
}
