#include <stdlib.h>
#include <stdarg.h>
#include <string.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "factory/factory_session.h"
#include "factory/factory_settings.h"
#include "factory/final_test_service.h"
#include "connect.h"
#include "network_probe.h"
#include "nvs_config.h"
#include "power/TPS546.h"
#include "system.h"
#include "thermal.h"
#include "vcore.h"

static const char *TAG = "final_test_service";

static GlobalState *s_global_state;
static bool s_force_result_pending;
static bool s_force_result_success;
static uint16_t s_force_result_errcode;
static char s_force_result_reason[256];
static bool s_last_force_result_active;
static bool s_last_force_result_success;
static uint64_t s_last_tick_ms;
static uint64_t s_wifi_connected_ms;
static uint64_t s_pool_disconnected_since_ms;
static uint64_t s_jobs_zero_since_ms;
static bool s_last_using_fallback;
static uint32_t s_pool_switch_count;
static network_probe_state_t s_dns_probe;
static TaskHandle_t s_dns_probe_task;
static portMUX_TYPE s_power_status_mux = portMUX_INITIALIZER_UNLOCKED;
static bool s_power_status_frozen;
static FinalTestPowerStatus s_power_status;

#define FINAL_TEST_ERROR_OVER_ERRPERCENTAGE       950
#define FINAL_TEST_ERROR_POOL_CONNECTION_TIMEOUT  951
#define FINAL_TEST_ERROR_POOL_JOB_TIMEOUT         952
#define FINAL_TEST_ERROR_POWER_FAULT              953
#define FINAL_TEST_POWER_STATUS_MSG_SIZE          256
#define FINAL_TEST_DNS_PROBE_TASK_STACK           4096
#define FINAL_TEST_DIAG_BUFFER_SIZE               384

static bool final_test_service_take_forced_result(bool *success, uint16_t *errcode, const char **reason);
static bool final_test_service_has_forced_result(void);
static bool final_test_service_last_forced_success(void);
static const char *final_test_service_last_forced_reason(void);
static uint32_t final_test_service_current_elapsed_seconds(uint64_t now_ms);
static uint32_t final_test_service_elapsed_seconds(const SystemModule *module, uint64_t now_ms);
static bool final_test_error_percentage_check_enabled(uint32_t uptime_seconds, uint16_t delay_seconds);
static bool final_test_error_percentage_out_of_range(float value, float min, float max);
static esp_err_t final_test_service_poll(GlobalState *state, uint32_t aging_elapsed_seconds, size_t message_len);
static esp_err_t final_test_service_finalize(GlobalState *state, uint32_t aging_elapsed_seconds, size_t message_len);
static void final_test_format_dns_probe(char *out, size_t out_size, uint64_t now_ms);
static void final_test_format_pool_status(char *out, size_t out_size, const SystemModule *module);
static void final_test_capture_runtime_snapshot(GlobalState *state, uint32_t aging_elapsed_seconds);
static void final_test_begin_stop(GlobalState *state, uint32_t aging_elapsed_seconds);
static void final_test_format_diagnostics(const FinalTestRuntimeSnapshot *snapshot, char *out, size_t out_size);
static void final_test_set_error_msg(GlobalState *state, char *out, size_t out_size, const char *reason_fmt, ...);
static void final_test_dns_probe_task(void *arg);
static void final_test_start_dns_probe_task(GlobalState *state);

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
    s_force_result_pending = false;
    s_force_result_success = false;
    s_force_result_errcode = 0;
    s_last_force_result_active = false;
    s_last_force_result_success = false;
    memset(s_force_result_reason, 0, sizeof(s_force_result_reason));
}

static void refresh_runtime_ui_texts(GlobalState *state, size_t message_len)
{
    SelfTestUiModule *self_test_ui;
    SystemModule *module;
    PowerManagementModule *power_management;
    int8_t rssi_value = -128;
    char dns_status[64];
    char pool_status[16];
    const char *ip_addr;
    const char *conn_status;
    uint64_t now_ms;

    self_test_ui = &state->SELF_TEST_UI_MODULE;
    module = &state->SYSTEM_MODULE;
    power_management = &state->POWER_MANAGEMENT_MODULE;
    ip_addr = module->ip_addr_str[0] != '\0' ? module->ip_addr_str : "-";
    conn_status = module->is_connected ? "Connected" : "Not connected";
    now_ms = esp_timer_get_time() / 1000ULL;
    final_test_format_dns_probe(dns_status, sizeof(dns_status), now_ms);
    final_test_format_pool_status(pool_status, sizeof(pool_status), module);

    if (self_test_ui->message) {
        memset(self_test_ui->message, 0, message_len);
        if (module->is_connected) {
            get_wifi_current_rssi(&rssi_value);
            snprintf(self_test_ui->message,
                     message_len,
                     "%d dBm %s | IP %s | %s | %s | %s | Jobs:%llu",
                     rssi_value,
                     module->ssid,
                     ip_addr,
                     conn_status,
                     dns_status,
                     pool_status,
                     (unsigned long long)module->work_received);
        } else if (module->ssid[0] != '\0') {
            snprintf(self_test_ui->message,
                     message_len,
                     "%d dBm %s | IP %s | %s | %s | %s | Jobs:%llu",
                     rssi_value,
                     module->ssid,
                     ip_addr,
                     conn_status,
                     dns_status,
                     pool_status,
                     (unsigned long long)module->work_received);
        } else {
            snprintf(self_test_ui->message,
                     message_len,
                     "IP %s | %s | %s | %s | Jobs:%llu",
                     ip_addr,
                     conn_status,
                     dns_status,
                     pool_status,
                     (unsigned long long)module->work_received);
        }
    }

    if (self_test_ui->result) {
        uint16_t fan_speed = Thermal_get_fan_speed(&state->DEVICE_CONFIG);
        float efficiency = 0.0f;
        if (module->current_hashrate > 0.0f) {
            efficiency = power_management->power / (module->current_hashrate / 1000.0f);
        }

        memset(self_test_ui->result, 0, message_len);
        snprintf(self_test_ui->result,
                 message_len,
                 "Temp: %.1f°C, Power: %.1fW, Hashrate: %.2fGh/s, Err: %.2f%%, J/Th: %.2f, rpm: %d",
                 power_management->chip_temp_avg,
                 power_management->power,
                 module->current_hashrate,
                 module->error_percentage,
                 efficiency,
                 fan_speed);
    }
}

esp_err_t final_test_service_init(GlobalState *state)
{
    if (state == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    s_global_state = state;
    reset_forced_result_state();
    s_last_tick_ms = 0;
    s_wifi_connected_ms = 0;
    s_pool_disconnected_since_ms = 0;
    s_jobs_zero_since_ms = 0;
    s_last_using_fallback = false;
    s_pool_switch_count = 0;
    network_probe_init(&s_dns_probe);
    s_dns_probe_task = NULL;

    return ESP_OK;
}

esp_err_t final_test_service_prepare_session(GlobalState *state, bool screen_active, size_t message_len)
{
    FinalTestConfig cfg;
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

    self_test = &state->SELF_TEST_MODULE;
    self_test_ui = &state->SELF_TEST_UI_MODULE;
    memset(&cfg, 0, sizeof(cfg));
    factory_settings_load_final(&cfg);
    reset_forced_result_state();
    s_last_tick_ms = 0;
    s_wifi_connected_ms = 0;
    s_pool_disconnected_since_ms = 0;
    s_jobs_zero_since_ms = 0;
    s_last_using_fallback = state->SYSTEM_MODULE.is_using_fallback;
    s_pool_switch_count = 0;
    network_probe_init(&s_dns_probe);
    final_test_start_dns_probe_task(state);

    nvs_config_set_bool(NVS_CONFIG_OVERHEAT_MODE, false);

    self_test->is_active = true;
    self_test->is_finished = false;
    self_test->is_all_finished = false;
    self_test->is_success = false;
    self_test->is_confirm = false;
    self_test->is_auto_clear = cfg.auto_clear;
    self_test->time_min = cfg.duration_min;
    self_test->freq = cfg.freq_mhz;
    self_test->voltage = cfg.voltage_mv;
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
    self_test->pool_detect_timeout_s = cfg.pool_detect_timeout_s;
    self_test->target_temp_c = cfg.target_temp_c;
    self_test->temp_target_err_count = cfg.temp_target_err_count < 5 ? 5 : cfg.temp_target_err_count;
    self_test->error_code = 0;
    self_test->pending_error_code = 0;
    self_test->overheat_error_count = 0;
    self_test->temp_error_count = 0;
    self_test->error_percentage_error_count = 0;
    self_test->power_error_count = 0;
    self_test->aging_elapsed_seconds = 0;
    self_test->last_power = 0.0f;
    self_test->last_ghs = 0.0f;
    self_test->stop_prepared = false;
    memset(&self_test->runtime_snapshot, 0, sizeof(self_test->runtime_snapshot));
    portENTER_CRITICAL(&s_power_status_mux);
    s_power_status_frozen = false;
    portEXIT_CRITICAL(&s_power_status_mux);

    if (screen_active) {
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
            self_test->is_active = false;
            self_test->is_breaked = false;
            return ESP_ERR_NO_MEM;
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
        self_test->is_breaked = true;

        ESP_LOGI(TAG,
                 "Starting test: time=%d min, freq=%.2f MHz, vol=%d mV, power_min=%.2f W, power_max=%.2f W, ghs_min=%.2f GHS, ghs_max=%.2f GHS, errorPercentage_min=%.2f%%, errorPercentage_max=%.2f%%, errorPercentage_delay=%us, error_percentage_target_err_count=%u, error_percentage_hashrate_min=%.2fGh/s, power_target_err_count=%u, target_temp=%uC, is_auto_clear: %s, temp_target_err_count: %d",
                 self_test->time_min,
                 self_test->freq,
                 self_test->voltage,
                 self_test->power_min,
                 self_test->power_max,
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
        self_test->last_ghs = self_test->runtime_snapshot.current_hashrate;
        self_test->last_power = self_test->runtime_snapshot.power_w;
        self_test->error_code = 904;
        if (self_test_ui->error_msg != NULL) {
            final_test_set_error_msg(state,
                                     self_test_ui->error_msg,
                                     message_len,
                                     "%s",
                                     "screen=0");
        }
        self_test->is_success = false;
        self_test->is_finished = true;
        self_test->is_all_finished = true;
        self_test->is_breaked = false;
        ESP_LOGI(TAG, "Screen inactive: final result published after stop");
    }

    return ESP_OK;
}

esp_err_t final_test_service_force_finish(uint16_t errcode, const char *errmsg)
{
    SelfTestModule *self_test;

    if (s_global_state == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    self_test = &s_global_state->SELF_TEST_MODULE;
    if (!self_test->is_active || self_test->is_pt || self_test->is_finished || self_test->is_all_finished) {
        return ESP_ERR_INVALID_STATE;
    }

    s_force_result_success = (errcode == 0);
    s_force_result_errcode = errcode;
    s_force_result_pending = true;

    memset(s_force_result_reason, 0, sizeof(s_force_result_reason));
    if (errmsg && errmsg[0] != '\0') {
        snprintf(s_force_result_reason, sizeof(s_force_result_reason), "%s", errmsg);
    } else if (errcode == 0) {
        snprintf(s_force_result_reason, sizeof(s_force_result_reason), "%s", "result=forced_pass");
    } else {
        snprintf(s_force_result_reason,
                 sizeof(s_force_result_reason),
                 "result=forced_fail,errcode=%u",
                 (unsigned)errcode);
    }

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
    result.last_power_w = self_test->last_power;
    result.last_ghs = self_test->last_ghs;
    factory_settings_save_final_result(&result);

    if (self_test->is_auto_clear) {
        ESP_LOGI(TAG, "Auto clear enabled, applying factory reset after confirmed final-test success");
        SYSTEM_factory_reset_with_restart(false);
    }

    return ESP_OK;
}

static bool final_test_service_take_forced_result(bool *success, uint16_t *errcode, const char **reason)
{
    if (!s_force_result_pending) {
        return false;
    }

    s_force_result_pending = false;
    s_last_force_result_active = true;
    s_last_force_result_success = s_force_result_success;

    if (success) {
        *success = s_force_result_success;
    }
    if (errcode) {
        *errcode = s_force_result_errcode;
    }
    if (reason) {
        *reason = s_force_result_reason;
    }

    return true;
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
    return s_force_result_reason;
}

static uint32_t final_test_service_current_elapsed_seconds(uint64_t now_ms)
{
    if (s_wifi_connected_ms == 0 || now_ms <= s_wifi_connected_ms) {
        return 0;
    }

    return (uint32_t)((now_ms - s_wifi_connected_ms) / 1000ULL);
}

static uint32_t final_test_service_elapsed_seconds(const SystemModule *module, uint64_t now_ms)
{
    if (module == NULL) {
        return 0;
    }

    if (s_wifi_connected_ms == 0) {
        if (!module->is_connected) {
            return 0;
        }

        s_wifi_connected_ms = now_ms;
        ESP_LOGI(TAG, "Final test aging timer started after Wi-Fi connection");
    }

    return final_test_service_current_elapsed_seconds(now_ms);
}

static bool final_test_error_percentage_check_enabled(uint32_t uptime_seconds, uint16_t delay_seconds)
{
    return uptime_seconds >= delay_seconds;
}

static bool final_test_error_percentage_out_of_range(float value, float min, float max)
{
    return value < min || value > max;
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
    if (module->is_using_fallback != s_last_using_fallback) {
        s_last_using_fallback = module->is_using_fallback;
        s_pool_switch_count++;
    }
    snapshot.aging_elapsed_seconds = aging_elapsed_seconds;
    snapshot.current_hashrate = module->current_hashrate;
    snapshot.hashrate_average = module->hashrate_average;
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
    snapshot.jobs = module->work_received;
    snapshot.using_fallback = module->is_using_fallback;
    pool_url = snapshot.using_fallback ? module->fallback_pool_url : module->pool_url;
    snprintf(snapshot.pool_url, sizeof(snapshot.pool_url), "%s", pool_url ? pool_url : "-");
    snapshot.pool_port = snapshot.using_fallback ? module->fallback_pool_port : module->pool_port;
    snapshot.pool_switch_count = s_pool_switch_count;
    snapshot.chip_temp_c = power_management->chip_temp2_avg > power_management->chip_temp_avg
                               ? power_management->chip_temp2_avg
                               : power_management->chip_temp_avg;
    snapshot.vr_temp_c = power_management->vr_temp;
    snapshot.fan_percent = power_management->fan_perc;
    snapshot.fan_rpm = power_management->fan_rpm;
    final_test_service_get_power_status(state, &snapshot.power_status);
    final_test_freeze_power_status(&snapshot.power_status);

    self_test->runtime_snapshot = snapshot;
    self_test->runtime_snapshot.valid = true;
    self_test->aging_elapsed_seconds = snapshot.aging_elapsed_seconds;

    ESP_LOGI(TAG,
             "Final-test snapshot captured: elapsed=%us frequency=%.2fMHz voltage=%dmV power=%.2fW current_hashrate=%.2fGh/s average_hashrate=%.2fGh/s temp=%.2fC vrtemp=%.2fC jobs=%llu",
             (unsigned)snapshot.aging_elapsed_seconds,
             snapshot.frequency_mhz,
             (int)snapshot.core_voltage_mv,
             snapshot.power_w,
             snapshot.current_hashrate,
             snapshot.hashrate_average,
             snapshot.chip_temp_c,
             snapshot.vr_temp_c,
             (unsigned long long)snapshot.jobs);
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
    SYSTEM_prepare_for_sleep(state, false);
    ESP_LOGI(TAG, "Final-test runtime stopped after snapshot capture");
}

static void final_test_format_diagnostics(const FinalTestRuntimeSnapshot *snapshot, char *out, size_t out_size)
{
    if (out == NULL || out_size == 0) {
        return;
    }

    out[0] = '\0';
    if (snapshot == NULL || !snapshot->valid) {
        return;
    }

    snprintf(out,
             out_size,
             "elapsed=%u,freq=%.2f,vol=%d,power=%.2f,ghs_avg=%.2f,err=%.2f,err_avg=%.2f,rssi=%d,dns=%lu/%lu,pool_conn=%d,pool_err=%lu,jobs=%llu,temp=%.2f,vrtemp=%.2f,fan=%.2f,rpm=%d",
             (unsigned)snapshot->aging_elapsed_seconds,
             snapshot->frequency_mhz,
             (int)snapshot->core_voltage_mv,
             snapshot->power_w,
             snapshot->hashrate_average,
             snapshot->error_percentage,
             snapshot->error_percentage_average,
             snapshot->wifi_rssi_dbm,
             (unsigned long)snapshot->dns_ok_count,
             (unsigned long)snapshot->dns_fail_count,
             snapshot->pool_connected ? 1 : 0,
             (unsigned long)snapshot->pool_error_count,
             (unsigned long long)snapshot->jobs,
             snapshot->chip_temp_c,
             snapshot->vr_temp_c,
             snapshot->fan_percent,
             snapshot->fan_rpm);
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
    final_test_format_diagnostics(state != NULL ? &state->SELF_TEST_MODULE.runtime_snapshot : NULL,
                                  diagnostics,
                                  sizeof(diagnostics));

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

esp_err_t final_test_service_tick(GlobalState *state, size_t message_len)
{
    SelfTestModule *self_test;
    bool forced_success = false;
    uint16_t forced_errcode = 0;
    const char *forced_reason = NULL;
    uint64_t now_ms;
    uint32_t aging_elapsed_seconds;

    if (state == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    self_test = &state->SELF_TEST_MODULE;
    now_ms = esp_timer_get_time() / 1000ULL;
    aging_elapsed_seconds = final_test_service_elapsed_seconds(&state->SYSTEM_MODULE, now_ms);
    if (!self_test->is_all_finished) {
        self_test->aging_elapsed_seconds = aging_elapsed_seconds;
    }

    if (final_test_service_take_forced_result(&forced_success, &forced_errcode, &forced_reason) && !self_test->is_finished) {
        final_test_begin_stop(state, aging_elapsed_seconds);
        self_test->is_finished = true;
        self_test->pending_error_code = forced_success ? 0 : forced_errcode;

        ESP_LOGW(TAG,
                 "Final test forced via HTTP: success=%d errcode=%u reason=%s",
                 forced_success ? 1 : 0,
                 (unsigned)self_test->pending_error_code,
                 forced_reason ? forced_reason : "");
    }

    if (!self_test->is_finished) {
        if (s_last_tick_ms == 0 || (now_ms - s_last_tick_ms) >= 1000ULL) {
            s_last_tick_ms = now_ms;
            refresh_runtime_ui_texts(state, message_len);
            return final_test_service_poll(state, aging_elapsed_seconds, message_len);
        }
        return ESP_OK;
    }

    if (!self_test->is_all_finished) {
        return final_test_service_finalize(state, aging_elapsed_seconds, message_len);
    }

    return ESP_OK;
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
    bool pool_timeout_triggered = false;
    bool pool_job_timeout_triggered = false;
    bool overheat_triggered = false;
    bool temp_triggered = false;
    bool error_percentage_triggered = false;
    bool power_triggered = false;

    if (state == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    self_test = &state->SELF_TEST_MODULE;
    self_test_ui = &state->SELF_TEST_UI_MODULE;
    module = &state->SYSTEM_MODULE;
    power_management = &state->POWER_MANAGEMENT_MODULE;

    // Fail on the first valid fault sample, before timeout/network gates and before power-off.
    FinalTestPowerStatus power_status;
    final_test_power_status_read(state->DEVICE_CONFIG.TPS546, &power_status);
    bool snapshot_fault = final_test_power_status_has_fault(&power_status);
    bool power_fault_active = self_test->is_active && !self_test->is_pt && state->DEVICE_CONFIG.TPS546 &&
                              !power_management->disabled && !module->sleep_mode_active && module->control_enable &&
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

    if (self_test_ui->finished != NULL) {
        uint32_t remain = aging_elapsed_seconds;
        uint32_t test_duration_seconds = aging_elapsed_seconds;
        uint32_t days = remain / (24 * 3600);
        remain %= (24 * 3600);
        uint32_t hours = remain / 3600;
        remain %= 3600;
        uint32_t minutes = remain / 60;
        remain %= 60;

        memset(self_test_ui->finished, 0, message_len);
        if (days > 0) {
            snprintf(self_test_ui->finished, message_len, "Aging: %ldd %ldh %ldm %lds", days, hours, minutes, remain);
        } else if (hours > 0) {
            snprintf(self_test_ui->finished, message_len, "Aging: %ldh %ldm %lds", hours, minutes, remain);
        } else if (minutes > 0) {
            snprintf(self_test_ui->finished, message_len, "Aging: %ldm %lds", minutes, remain);
        } else {
            snprintf(self_test_ui->finished, message_len, "Aging: %lds", remain);
        }

        if (test_duration_seconds > (self_test->time_min * 60)) {
            final_test_begin_stop(state, aging_elapsed_seconds);
            self_test->is_finished = true;
            return ESP_OK;
        }
    }

    temp_input = power_management->chip_temp2_avg > power_management->chip_temp_avg
                     ? power_management->chip_temp2_avg
                     : power_management->chip_temp_avg;
    target_power_min = self_test->power_min;
    target_power_max = self_test->power_max;
    if (!module->is_connected) {
        s_pool_disconnected_since_ms = 0;
        s_jobs_zero_since_ms = 0;
        self_test->overheat_error_count = 0;
        self_test->temp_error_count = 0;
        self_test->error_percentage_error_count = 0;
        self_test->power_error_count = 0;
        return ESP_OK;
    }

    uint64_t now_ms = esp_timer_get_time() / 1000ULL;
    if (module->is_using_fallback != s_last_using_fallback) {
        s_last_using_fallback = module->is_using_fallback;
        s_pool_switch_count++;
    }

    if (!module->pool_connected) {
        s_jobs_zero_since_ms = 0;
        if (s_pool_disconnected_since_ms == 0) {
            s_pool_disconnected_since_ms = now_ms;
        }
    } else {
        s_pool_disconnected_since_ms = 0;
        if (module->work_received == 0) {
            if (s_jobs_zero_since_ms == 0) {
                s_jobs_zero_since_ms = now_ms;
            }
        } else {
            s_jobs_zero_since_ms = 0;
        }
    }

    pool_timeout_triggered = s_pool_disconnected_since_ms != 0 &&
                             now_ms - s_pool_disconnected_since_ms >=
                                 self_test->pool_detect_timeout_s * 1000ULL;
    pool_job_timeout_triggered = s_jobs_zero_since_ms != 0 &&
                                 now_ms - s_jobs_zero_since_ms >=
                                     self_test->pool_detect_timeout_s * 1000ULL;

    overheat_fault = nvs_config_get_bool(NVS_CONFIG_OVERHEAT_MODE);
    temp_fault = temp_input > (double)self_test->target_temp_c && power_management->fan_perc == 100;
    error_percentage_fault = final_test_error_percentage_check_enabled(aging_elapsed_seconds, self_test->error_percentage_delay_s) &&
                             final_test_error_percentage_out_of_range(module->error_percentage_average,
                                                                      self_test->error_percentage_min,
                                                                      self_test->error_percentage_max) &&
                             module->hashrate_average < self_test->error_percentage_hashrate_min;
    power_fault = power_management->power < target_power_min || power_management->power > target_power_max;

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
                 "detected: chip_temp=%.2f°C, target_temp=%u°C, fan_perc=%.2f%%",
                 temp_input,
                 (unsigned)self_test->target_temp_c,
                 power_management->fan_perc);
        if (self_test->temp_error_count < self_test->temp_target_err_count) {
            self_test->temp_error_count++;
        } else {
            self_test->temp_error_count = 0;
            temp_triggered = true;
        }
    } else {
        self_test->temp_error_count = 0;
    }

    if (error_percentage_fault) {
        ESP_LOGI(TAG,
                 "detected: errorPercentageAvg=%.2f%%, target_errorPercentage_min=%.2f%%, target_errorPercentage_max=%.2f%%, hashrateAvg=%.2fGh/s, error_percentage_hashrate_min=%.2fGh/s",
                 module->error_percentage_average,
                 self_test->error_percentage_min,
                 self_test->error_percentage_max,
                 module->hashrate_average,
                 self_test->error_percentage_hashrate_min);
        self_test->error_percentage_error_count++;
        if (self_test->error_percentage_error_count >= self_test->error_percentage_target_err_count) {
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
        if (self_test->power_error_count >= self_test->power_target_err_count) {
            power_triggered = true;
            self_test->power_error_count = 0;
        }
    } else {
        self_test->power_error_count = 0;
    }

    if (pool_timeout_triggered) {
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
        self_test->pending_error_code = 903;
        self_test->is_finished = true;
    } else if (error_percentage_triggered) {
        final_test_begin_stop(state, aging_elapsed_seconds);
        self_test->pending_error_code = FINAL_TEST_ERROR_OVER_ERRPERCENTAGE;
        self_test->is_finished = true;
    } else if (power_triggered) {
        final_test_begin_stop(state, aging_elapsed_seconds);
        self_test->pending_error_code = 901;
        self_test->is_finished = true;
    }

    return ESP_OK;
}

static esp_err_t final_test_service_finalize(GlobalState *state, uint32_t aging_elapsed_seconds, size_t message_len)
{
    SelfTestModule *self_test;
    SelfTestUiModule *self_test_ui;
    const FinalTestRuntimeSnapshot *snapshot;
    FinalTestConfig cfg;
    float target_power_min;
    float target_power_max;
    float target_ghs_min;
    float target_ghs_max;
    float target_error_percentage_min;
    float target_error_percentage_max;
    float target_error_percentage_hashrate_min;
    uint16_t target_error_percentage_delay_s;
    uint16_t pending_error_code;

    if (state == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    self_test = &state->SELF_TEST_MODULE;
    self_test_ui = &state->SELF_TEST_UI_MODULE;
    final_test_begin_stop(state, aging_elapsed_seconds);
    snapshot = &self_test->runtime_snapshot;
    self_test->last_ghs = snapshot->current_hashrate;
    self_test->last_power = snapshot->power_w;
    pending_error_code = self_test->pending_error_code;

    memset(&cfg, 0, sizeof(cfg));
    factory_settings_load_final(&cfg);

    target_power_min = self_test->power_min;
    target_power_max = self_test->power_max;
    target_ghs_min = self_test->ghs_min;
    target_ghs_max = self_test->ghs_max;
    target_error_percentage_min = self_test->error_percentage_min;
    target_error_percentage_max = self_test->error_percentage_max;
    target_error_percentage_hashrate_min = self_test->error_percentage_hashrate_min;
    target_error_percentage_delay_s = self_test->error_percentage_delay_s;

    if (final_test_service_has_forced_result() && !final_test_service_last_forced_success()) {
        if (self_test_ui->error_msg) {
            final_test_set_error_msg(state,
                                     self_test_ui->error_msg,
                                     message_len,
                                     "%s",
                                     final_test_service_last_forced_reason());
        }
        self_test->is_success = false;
        self_test->error_code = pending_error_code;
        ESP_LOGI(TAG, "Final test forced to fail via HTTP, errcode=%u", (unsigned)self_test->error_code);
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
                                             "temp_target=%u",
                                             (unsigned)self_test->target_temp_c);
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
                                             (unsigned)self_test->pool_detect_timeout_s,
                                             (unsigned long)snapshot->pool_switch_count);
                    break;
                case FINAL_TEST_ERROR_POOL_JOB_TIMEOUT:
                    final_test_set_error_msg(state,
                                             self_test_ui->error_msg,
                                             message_len,
                                             "pool=%s:%u,timeout=%u,switches=%lu,jobs=0",
                                             snapshot->pool_url,
                                             (unsigned)snapshot->pool_port,
                                             (unsigned)self_test->pool_detect_timeout_s,
                                             (unsigned long)snapshot->pool_switch_count);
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
        self_test->error_code = pending_error_code;
        self_test->is_success = false;
        ESP_LOGI(TAG, "Final test failed with error code %d", self_test->error_code);
    } else if (snapshot->current_hashrate < target_ghs_min) {
        if (self_test_ui->error_msg) {
            final_test_set_error_msg(state,
                                     self_test_ui->error_msg,
                                     message_len,
                                     "ghs_range=%.2f-%.2f",
                                     target_ghs_min,
                                     target_ghs_max);
        }
        self_test->error_code = 900;
        self_test->is_success = false;
        ESP_LOGI(TAG,
                 "Hashrate test failed: measured hashrate=%.2fGh/s, target hashrate min=%.2fGh/s, target hashrate max=%.2fGh/s",
                 snapshot->current_hashrate,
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
        self_test->error_code = 901;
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
        self_test->error_code = FINAL_TEST_ERROR_OVER_ERRPERCENTAGE;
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
    self_test->is_all_finished = true;
    ESP_LOGI(TAG, "Final-test result published after runtime stop");

    return ESP_OK;
}
