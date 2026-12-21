#include "startup_cooling.h"
#include "runtime_error.h"

#include <ctype.h>
#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#include "esp_err.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "connect.h"
#include "factory/factory_settings.h"
#include "http_client/http_client.h"
#include "mqtt/mqtt_client.h"
#include "nvs_config.h"
#include "power/TPS546.h"
#include "power/power.h"

#define TAG "runtime_error"

#define RUNTIME_ERROR_MAX_LATCHES 96
#define RUNTIME_ERROR_TASK_STACK 4096
#define RUNTIME_ERROR_TASK_PERIOD_MS 1000

#define SEC_MS(x) ((uint32_t)((x) * 1000U))
#define MIN_MS(x) ((uint32_t)((x) * 60U * 1000U))

#define FAN_DEBOUNCE_MS SEC_MS(10)
#define FAN_CLEAR_MS SEC_MS(10)
#define TEMP_HIGH_DEBOUNCE_MS SEC_MS(5)
#define TEMP_HIGH_CLEAR_MS SEC_MS(15)
#define ASIC_TEMP_HIGH_DELTA_C 10.0f
#define ASIC_TEMP_HIGH_CLEAR_DELTA_C 5.0f
#define POWER_DEBOUNCE_MS SEC_MS(2)
#define POWER_CLEAR_MS SEC_MS(10)
#define CHIP_NO_RESPONSE_MS SEC_MS(30)
#define CHIP_NONCE_DEBOUNCE_MS MIN_MS(3)
#define POOL_CONNECT_MS SEC_MS(30)
#define POOL_RX_TIMEOUT_MS SEC_MS(60)
#define POOL_REJECTION_MS MIN_MS(3)
#define HASHRATE_DEBOUNCE_MS MIN_MS(3)
#define ASIC_READY_MS SEC_MS(30)
#define WIFI_DEBOUNCE_MS SEC_MS(30)
#define WIFI_SIGNAL_DEBOUNCE_MS MIN_MS(3)
#define HTTP_LOGIN_DEBOUNCE_MS SEC_MS(30)
#define MQTT_OFFLINE_MS SEC_MS(60)
#define RUNTIME_ERROR_BOOT_GRACE_MS SEC_MS(30)
#define RUNTIME_ERROR_CLOCK_VALID_EPOCH ((time_t)1609459200)

#define POOL_REJECTION_MIN_SHARES 20U
#define POOL_REJECTION_THRESHOLD_PERCENT 10.0f
#define HASHRATE_LOW_RATIO 0.70f
#define HASHRATE_LOSS_RATIO 0.50f
#define CHIP_NONCE_ERROR_THRESHOLD_PERCENT 10.0f
#define WIFI_SIGNAL_WEAK_RSSI_DBM (-70)
#define WIFI_SIGNAL_CLEAR_RSSI_DBM (-65)

typedef struct {
    char code[RUNTIME_ERROR_CODE_LEN];
    char reason[RUNTIME_ERROR_REASON_LEN];
    bool condition;
    uint32_t debounce_ms;
    uint32_t clear_ms;
} runtime_error_eval_t;

typedef struct {
    char code[RUNTIME_ERROR_CODE_LEN];
    char reason[RUNTIME_ERROR_REASON_LEN];
    bool active;
    bool pending;
    bool clearing;
    uint64_t candidate_since_ms;
    uint64_t clear_since_ms;
    uint64_t first_seen_ms;
    char first_seen[RUNTIME_ERROR_TIME_LEN];
    bool first_seen_calibrated;
} runtime_error_latch_t;

typedef struct {
    bool http_diag_ok;
    http_client_diagnostics_t http_diag;
    bool wifi_diag_ok;
    wifi_diag_snapshot_t wifi_diag;
    mqtt_status_e mqtt_status;
    uint64_t mqtt_last_rx_ms;
    bool have_tps;
    tps546_status_snapshot_t tps;
} runtime_error_sources_t;

typedef struct {
    GlobalState *state;
    TaskHandle_t task;
    SemaphoreHandle_t lock;
    StaticSemaphore_t lock_buffer;
    runtime_error_latch_t *latches;
    size_t latch_count;
    runtime_error_item_t *cached_items;
    size_t cached_count;
    bool wifi_signal_weak_latched;
    bool asic_temperature_high_latched;
    bool vr_temperature_high_latched;
    bool started;
    bool disabled;
} runtime_error_service_t;

static runtime_error_service_t *s_runtime_error;
static portMUX_TYPE s_runtime_error_start_mux = portMUX_INITIALIZER_UNLOCKED;

static uint64_t runtime_now_ms(void)
{
    return (uint64_t)(esp_timer_get_time() / 1000ULL);
}

static uint64_t elapsed_ms(uint64_t now, uint64_t since)
{
    return (now >= since) ? (now - since) : 0;
}

static bool string_empty(const char *text)
{
    return !text || text[0] == '\0';
}

static bool runtime_error_lock(void)
{
    return s_runtime_error &&
           s_runtime_error->lock &&
           xSemaphoreTake(s_runtime_error->lock, pdMS_TO_TICKS(50)) == pdTRUE;
}

static void runtime_error_unlock(void)
{
    if (s_runtime_error && s_runtime_error->lock) {
        xSemaphoreGive(s_runtime_error->lock);
    }
}

static void copy_string(char *dst, size_t dst_len, const char *src)
{
    if (!dst || dst_len == 0) {
        return;
    }
    if (!src) {
        dst[0] = '\0';
        return;
    }

    size_t copy_len = strnlen(src, dst_len - 1);
    memcpy(dst, src, copy_len);
    dst[copy_len] = '\0';
}

static bool runtime_should_report_mining_errors(const GlobalState *state)
{
    if (!state) {
        return false;
    }
    const SystemModule *system = &state->SYSTEM_MODULE;
    const PowerManagementModule *pm = &state->POWER_MANAGEMENT_MODULE;
    return !startup_cooling_is_starting(state) &&
           !system->sleep_mode_active && !pm->disabled && system->control_enable;
}

static bool runtime_should_report_service_errors(const GlobalState *state)
{
    return state != NULL;
}

static bool parse_timezone_offset_seconds(const char *tz, int *offset_seconds)
{
    if (!offset_seconds) {
        return false;
    }
    *offset_seconds = 0;
    if (!tz || !*tz) {
        return true;
    }

    if (strcasecmp(tz, "Asia/Shanghai") == 0 ||
        strcasecmp(tz, "PRC") == 0 ||
        strcasecmp(tz, "CST") == 0) {
        *offset_seconds = 8 * 3600;
        return true;
    }

    bool all_digit = true;
    for (const char *c = tz; *c; ++c) {
        if (!isdigit((unsigned char)*c)) {
            all_digit = false;
            break;
        }
    }
    if (all_digit) {
        int code = atoi(tz);
        if (code >= 1 && code <= 8) {
            *offset_seconds = code * 3600;
            return true;
        }
        if (code >= 9 && code <= 16) {
            *offset_seconds = -(code - 8) * 3600;
            return true;
        }
    }

    const char *p = tz;
    if (strncasecmp(p, "UTC", 3) == 0 || strncasecmp(p, "GMT", 3) == 0) {
        p += 3;
    }
    while (*p == ' ') {
        p++;
    }
    if (*p == '\0') {
        *offset_seconds = 0;
        return true;
    }

    int sign = 1;
    if (*p == '+') {
        p++;
    } else if (*p == '-') {
        sign = -1;
        p++;
    } else {
        return false;
    }

    char *endptr = NULL;
    long hour = strtol(p, &endptr, 10);
    if (endptr == p || hour < 0 || hour > 14) {
        return false;
    }
    p = endptr;

    long minute = 0;
    if (*p == ':') {
        p++;
        minute = strtol(p, &endptr, 10);
        if (endptr == p || minute < 0 || minute > 59) {
            return false;
        }
        p = endptr;
    } else if (*p != '\0') {
        if (isdigit((unsigned char)p[0]) && isdigit((unsigned char)p[1]) && p[2] == '\0') {
            minute = (p[0] - '0') * 10 + (p[1] - '0');
            if (minute > 59) {
                return false;
            }
            p += 2;
        } else {
            return false;
        }
    }

    if (*p != '\0') {
        return false;
    }

    *offset_seconds = sign * (int)(hour * 3600 + minute * 60);
    return true;
}

static int runtime_error_get_timezone_offset_seconds(void)
{
    int offset_seconds = 0;
    char *tz = nvs_config_get_string(NVS_CONFIG_COMMON_TIMEZONE);
    if (tz && *tz && !parse_timezone_offset_seconds(tz, &offset_seconds)) {
        ESP_LOGW(TAG, "timezone parse failed: %s, fallback UTC", tz);
        offset_seconds = 0;
    }
    if (tz) {
        free(tz);
    }
    return offset_seconds;
}

static bool system_time_valid(void)
{
    return time(NULL) >= RUNTIME_ERROR_CLOCK_VALID_EPOCH;
}

static void format_first_seen(uint64_t first_seen_ms, char out[RUNTIME_ERROR_TIME_LEN])
{
    time_t event_epoch = time(NULL);
    uint64_t now_ms = runtime_now_ms();
    if (now_ms >= first_seen_ms) {
        time_t elapsed_s = (time_t)((now_ms - first_seen_ms) / 1000ULL);
        event_epoch = event_epoch >= elapsed_s ? event_epoch - elapsed_s : 0;
    }

    event_epoch += runtime_error_get_timezone_offset_seconds();

    struct tm tm_event = {0};
    gmtime_r(&event_epoch, &tm_event);
    strftime(out, RUNTIME_ERROR_TIME_LEN, "%Y-%m-%d %H:%M:%S", &tm_event);
}

static runtime_error_latch_t *find_or_create_latch(const char *code)
{
    static uint64_t last_latch_full_log_ms;

    for (size_t i = 0; i < s_runtime_error->latch_count; i++) {
        if (strcmp(s_runtime_error->latches[i].code, code) == 0) {
            return &s_runtime_error->latches[i];
        }
    }

    if (s_runtime_error->latch_count >= RUNTIME_ERROR_MAX_LATCHES) {
        uint64_t now = runtime_now_ms();
        if (last_latch_full_log_ms == 0 || elapsed_ms(now, last_latch_full_log_ms) >= SEC_MS(60)) {
            ESP_LOGW(TAG,
                     "runtime error latch full code=%s max=%u",
                     code ? code : "",
                     (unsigned)RUNTIME_ERROR_MAX_LATCHES);
            last_latch_full_log_ms = now;
        }
        return NULL;
    }

    runtime_error_latch_t *latch = &s_runtime_error->latches[s_runtime_error->latch_count++];
    memset(latch, 0, sizeof(*latch));
    copy_string(latch->code, sizeof(latch->code), code);
    return latch;
}

static size_t runtime_error_active_count_locked(void)
{
    size_t count = 0;
    if (!s_runtime_error || !s_runtime_error->latches) {
        return 0;
    }

    for (size_t i = 0; i < s_runtime_error->latch_count; i++) {
        if (s_runtime_error->latches[i].active) {
            count++;
        }
    }
    return count;
}

static void runtime_error_apply(const runtime_error_eval_t *eval, uint64_t now)
{
    runtime_error_latch_t *latch = find_or_create_latch(eval->code);
    if (!latch) {
        return;
    }

    if (latch->active && !latch->first_seen_calibrated && system_time_valid()) {
        format_first_seen(latch->first_seen_ms, latch->first_seen);
        latch->first_seen_calibrated = true;
    }

    if (eval->condition) {
        latch->clearing = false;
        latch->clear_since_ms = 0;
        snprintf(latch->reason, sizeof(latch->reason), "%s", eval->reason);

        if (latch->active) {
            return;
        }
        if (!latch->pending) {
            latch->pending = true;
            latch->candidate_since_ms = now;
        }
        if (elapsed_ms(now, latch->candidate_since_ms) >= eval->debounce_ms) {
            latch->active = true;
            latch->pending = false;
            latch->first_seen_ms = latch->candidate_since_ms;
            bool first_seen_calibrated = system_time_valid();
            format_first_seen(latch->first_seen_ms, latch->first_seen);
            latch->first_seen_calibrated = first_seen_calibrated;
            ESP_LOGW(TAG,
                     "runtime error active code=%s debounce_ms=%u active_count=%u",
                     latch->code,
                     (unsigned)eval->debounce_ms,
                     (unsigned)runtime_error_active_count_locked());
        }
        return;
    }

    latch->pending = false;
    latch->candidate_since_ms = 0;
    if (!latch->active) {
        latch->clearing = false;
        latch->clear_since_ms = 0;
        return;
    }
    if (!latch->clearing) {
        latch->clearing = true;
        latch->clear_since_ms = now;
    }
    if (elapsed_ms(now, latch->clear_since_ms) >= eval->clear_ms) {
        uint64_t active_ms = elapsed_ms(now, latch->first_seen_ms);
        latch->active = false;
        latch->clearing = false;
        latch->clear_since_ms = 0;
        latch->first_seen_ms = 0;
        latch->first_seen[0] = '\0';
        latch->first_seen_calibrated = false;
        latch->reason[0] = '\0';
        ESP_LOGW(TAG,
                 "runtime error cleared code=%s active_ms=%llu clear_ms=%u active_count=%u",
                 latch->code,
                 (unsigned long long)active_ms,
                 (unsigned)eval->clear_ms,
                 (unsigned)runtime_error_active_count_locked());
    }
}

static void emit_eval(const char *code,
                      const char *reason,
                      bool condition,
                      uint32_t debounce_ms,
                      uint32_t clear_ms,
                      uint64_t now)
{
    runtime_error_eval_t eval = {0};
    copy_string(eval.code, sizeof(eval.code), code);
    copy_string(eval.reason, sizeof(eval.reason), reason);
    eval.condition = condition;
    eval.debounce_ms = debounce_ms;
    eval.clear_ms = clear_ms;
    runtime_error_apply(&eval, now);
}

static float expected_hashrate(const GlobalState *state)
{
    float expected = state->POWER_MANAGEMENT_MODULE.expected_hashrate;
    if (expected <= 0.0f) {
        expected = state->POWER_MANAGEMENT_MODULE.frequency_value *
                   state->DEVICE_CONFIG.family.asic.small_core_count *
                   state->DEVICE_CONFIG.family.asic_count / 1000.0f;
    }
    return expected;
}

static void update_fan_errors(const GlobalState *state, bool service_gate, uint64_t now)
{
    const PowerManagementModule *pm = &state->POWER_MANAGEMENT_MODULE;
    bool fan2_present = state->DEVICE_CONFIG.EMC2302 || state->DEVICE_CONFIG.EMC2103 || pm->fan2_rpm > 0;

    emit_eval("32001", "fan1 rpm is zero", service_gate && pm->fan_rpm == 0, FAN_DEBOUNCE_MS, FAN_CLEAR_MS, now);
    emit_eval("32002", "fan2 rpm is zero", service_gate && fan2_present && pm->fan2_rpm == 0, FAN_DEBOUNCE_MS, FAN_CLEAR_MS, now);
}

static bool valid_runtime_temp(float temp)
{
    return temp > 0.0f && temp < 127.0f;
}

static void update_thermal_errors(const GlobalState *state, bool service_gate, uint64_t now)
{
    const PowerManagementModule *pm = &state->POWER_MANAGEMENT_MODULE;
    const SystemModule *system = &state->SYSTEM_MODULE;
    DeviceOperatingConfig device_cfg = {0};
    bool have_device_cfg = factory_settings_load_device_operating(&device_cfg) == ESP_OK;
    if (!have_device_cfg) {
        ESP_LOGW(TAG, "failed to load device operating config for thermal errors");
    }

    bool chip1_valid = valid_runtime_temp(pm->chip_temp_avg);
    bool chip2_valid = valid_runtime_temp(pm->chip_temp2_avg);
    bool has_target = have_device_cfg && device_cfg.temp_target_c > 0;
    float asic_trigger = (float)device_cfg.temp_target_c + ASIC_TEMP_HIGH_DELTA_C;
    float asic_clear = (float)device_cfg.temp_target_c + ASIC_TEMP_HIGH_CLEAR_DELTA_C;
    bool asic_high = service_gate && has_target &&
                     ((chip1_valid && pm->chip_temp_avg >= asic_trigger) ||
                      (chip2_valid && pm->chip_temp2_avg >= asic_trigger));
    bool asic_clear_ready = !service_gate ||
                            !has_target ||
                            ((!chip1_valid || pm->chip_temp_avg <= asic_clear) &&
                             (!chip2_valid || pm->chip_temp2_avg <= asic_clear));
    if (!s_runtime_error->asic_temperature_high_latched && asic_high) {
        s_runtime_error->asic_temperature_high_latched = true;
    } else if (s_runtime_error->asic_temperature_high_latched && asic_clear_ready) {
        s_runtime_error->asic_temperature_high_latched = false;
    }

    bool vr_valid = valid_runtime_temp(pm->vr_temp);
    float vr_warn_limit = Power_get_vreg_temp_warn_limit(state);
    bool vr_high = service_gate && vr_valid && pm->vr_temp > vr_warn_limit;
    bool vr_clear_ready = !service_gate || !vr_valid || pm->vr_temp < vr_warn_limit;
    if (!s_runtime_error->vr_temperature_high_latched && vr_high) {
        s_runtime_error->vr_temperature_high_latched = true;
    } else if (s_runtime_error->vr_temperature_high_latched && vr_clear_ready) {
        s_runtime_error->vr_temperature_high_latched = false;
    }

    char reason[RUNTIME_ERROR_REASON_LEN];
    snprintf(reason,
             sizeof(reason),
             "asic temperature is high temp1 %.1f temp2 %.1f target %u",
             pm->chip_temp_avg,
             pm->chip_temp2_avg,
             (unsigned)device_cfg.temp_target_c);
    emit_eval("32003",
              reason,
              s_runtime_error->asic_temperature_high_latched,
              TEMP_HIGH_DEBOUNCE_MS,
              TEMP_HIGH_CLEAR_MS,
              now);

    snprintf(reason, sizeof(reason), "vr temperature is high temp %.1f", pm->vr_temp);
    emit_eval("32004",
              reason,
              s_runtime_error->vr_temperature_high_latched,
              TEMP_HIGH_DEBOUNCE_MS,
              TEMP_HIGH_CLEAR_MS,
              now);

    snprintf(reason,
             sizeof(reason),
             "overheat protection active vr %.1f asic1 %.1f asic2 %.1f",
             pm->vr_temp,
             pm->chip_temp_avg,
             pm->chip_temp2_avg);
    emit_eval("32005",
              reason,
              system->overheat_mode,
              0,
              SEC_MS(1),
              now);
}

static void update_chip_errors(const GlobalState *state, bool work, uint64_t now)
{
    const HashrateMonitorModule *monitor = &state->HASHRATE_MONITOR_MODULE;
    if (!work ||
        !state->ASIC_initalized ||
        !monitor->is_initialized ||
        !monitor->primary_measurement ||
        !monitor->error_measurement) {
        for (uint8_t i = 0; i < state->DEVICE_CONFIG.family.asic_count && i < 8; i++) {
            char code[8];
            snprintf(code, sizeof(code), "3610%u", (unsigned)(i + 1));
            emit_eval(code, "", false, CHIP_NONCE_DEBOUNCE_MS, CHIP_NONCE_DEBOUNCE_MS, now);
        }
        return;
    }

    uint8_t asic_count = state->DEVICE_CONFIG.family.asic_count;
    if (asic_count > 8) {
        asic_count = 8;
    }

    for (uint8_t i = 0; i < asic_count; i++) {
        const measurement_t *primary = &monitor->primary_measurement[i];
        const measurement_t *error = &monitor->error_measurement[i];
        char code[8];
        char reason[RUNTIME_ERROR_REASON_LEN];

        const uint32_t poll_ms = primary->fast_poll ? HASHRATE_MONITOR_QUICK_POLL_MS : HASHRATE_MONITOR_POLL_RATE_MS;
        bool valid_hashrate = isfinite(primary->hashrate) &&
            (primary->hashrate > 0.0f ||
             (primary->hashrate == 0.0f && monitor->has_8c_diagnostics &&
              (uint32_t)((uint32_t)now - primary->time_ms) <= 2U * poll_ms &&
              hashrate_monitor_counter_pair_valid(primary, error)));
        bool nonce_abnormal = valid_hashrate &&
            hashrate_monitor_error_percentage(primary->hashrate, error->hashrate) >= CHIP_NONCE_ERROR_THRESHOLD_PERCENT;
        snprintf(code, sizeof(code), "3610%u", (unsigned)(i + 1));
        snprintf(reason, sizeof(reason), "chip %u nonce abnormal", (unsigned)(i + 1));
        emit_eval(code, reason, nonce_abnormal, CHIP_NONCE_DEBOUNCE_MS, CHIP_NONCE_DEBOUNCE_MS, now);
    }
}

static void update_pool_errors(const GlobalState *state, bool work, uint64_t now)
{
    const SystemModule *system = &state->SYSTEM_MODULE;
    bool pool_not_configured = work && (string_empty(system->pool_url) || string_empty(system->pool_user));
    bool pool_connect_failed = work && !system->pool_connected && system->last_pool_error_ms > 0 && system->pool_error_count > 0;
    bool pool_rx_timeout = work && system->pool_connected && system->last_pool_rx_ms > 0 &&
                           elapsed_ms(now, system->last_pool_rx_ms) >= POOL_RX_TIMEOUT_MS;
    uint64_t shares_total = system->shares_accepted + system->shares_rejected;
    float rejected_percent = shares_total > 0 ? ((float)system->shares_rejected / (float)shares_total) * 100.0f : 0.0f;
    bool rejection_high = work && shares_total >= POOL_REJECTION_MIN_SHARES &&
                          rejected_percent >= POOL_REJECTION_THRESHOLD_PERCENT;

    emit_eval("35001", "pool is not configured", pool_not_configured, SEC_MS(1), SEC_MS(1), now);
    emit_eval("35002", "pool connect failed", pool_connect_failed, POOL_CONNECT_MS, SEC_MS(30), now);
    emit_eval("35003", "pool receive timeout", pool_rx_timeout, SEC_MS(1), SEC_MS(1), now);
    emit_eval("35004", "pool rejection rate is high", rejection_high, POOL_REJECTION_MS, POOL_REJECTION_MS, now);
}

static void update_hashrate_errors(const GlobalState *state, bool work, uint64_t now)
{
    const SystemModule *system = &state->SYSTEM_MODULE;
    float expected = expected_hashrate(state);
    bool has_expected = expected > 0.0f;
    bool low = work && has_expected &&
               system->hashrate_1m < (expected * HASHRATE_LOW_RATIO);
    bool loss = work && has_expected &&
                system->hashrate_1m < (expected * HASHRATE_LOSS_RATIO);
    bool asic_not_ready = work && (!state->ASIC_initalized || !state->HASHRATE_MONITOR_MODULE.is_initialized);

    emit_eval("37001", "hashrate is low", low, HASHRATE_DEBOUNCE_MS, HASHRATE_DEBOUNCE_MS, now);
    emit_eval("37002", "hashrate loss is high", loss, HASHRATE_DEBOUNCE_MS, HASHRATE_DEBOUNCE_MS, now);
    emit_eval("37003", "asic runtime is not ready", asic_not_ready, ASIC_READY_MS, ASIC_READY_MS, now);
}

static void update_network_errors_from_sources(const GlobalState *state,
                                               const runtime_error_sources_t *sources,
                                               bool service_gate,
                                               uint64_t now)
{
    const SystemModule *system = &state->SYSTEM_MODULE;
    const wifi_diag_snapshot_t *wifi_diag = &sources->wifi_diag;
    bool wifi_has_diag = sources->wifi_diag_ok;
    bool wifi_has_valid_ip = system->is_connected &&
                             system->ip_addr_str[0] != '\0' &&
                             strcmp(system->ip_addr_str, "0.0.0.0") != 0;
    bool wifi_not_configured = service_gate && wifi_has_diag && wifi_diag->state == WIFI_DIAG_NOT_CONFIGURED;
    bool wifi_auth_failed = service_gate && wifi_has_diag && wifi_diag->state == WIFI_DIAG_AUTH_FAILED;
    bool wifi_ap_not_found = service_gate && wifi_has_diag && wifi_diag->state == WIFI_DIAG_AP_NOT_FOUND;
    bool wifi_link_lost = service_gate && wifi_has_diag && wifi_diag->state == WIFI_DIAG_LINK_LOST;
    bool wifi_ip_lost = service_gate &&
                        ((wifi_has_diag && wifi_diag->state == WIFI_DIAG_IP_LOST) ||
                         (system->is_connected && !wifi_has_valid_ip));
    bool wifi_disconnected_other = service_gate && wifi_has_diag && wifi_diag->state == WIFI_DIAG_DISCONNECTED_OTHER;
    bool wifi_signal_sample_valid = wifi_has_diag && wifi_diag->rssi > -128;
    bool wifi_signal_weak = service_gate &&
                            wifi_has_valid_ip &&
                            wifi_signal_sample_valid &&
                            (wifi_diag->rssi <= WIFI_SIGNAL_WEAK_RSSI_DBM);
    bool wifi_signal_clear = !service_gate ||
                             !wifi_has_valid_ip ||
                             !wifi_signal_sample_valid ||
                             (wifi_diag->rssi >= WIFI_SIGNAL_CLEAR_RSSI_DBM);
    if (!s_runtime_error->wifi_signal_weak_latched && wifi_signal_weak) {
        s_runtime_error->wifi_signal_weak_latched = true;
    } else if (s_runtime_error->wifi_signal_weak_latched && wifi_signal_clear) {
        s_runtime_error->wifi_signal_weak_latched = false;
    }

    const http_client_diagnostics_t *http_diag = &sources->http_diag;
    bool login_failed = service_gate &&
                        sources->http_diag_ok &&
                        !http_diag->login_valid &&
                        (strcmp(http_diag->last_operation, "login") == 0 ||
                         strcmp(http_diag->last_operation, "register") == 0) &&
                        http_diag->consecutive_failures > 0;

    bool mqtt_offline = service_gate &&
                        sources->http_diag_ok &&
                        http_diag->login_valid &&
                        sources->mqtt_status != MQTT_STATUS_ONLINE;
    char reason[RUNTIME_ERROR_REASON_LEN];
    emit_eval("33001", "wifi is not configured", wifi_not_configured, WIFI_DEBOUNCE_MS, WIFI_DEBOUNCE_MS, now);
    snprintf(reason, sizeof(reason), "wifi auth failed reason %d", wifi_diag->reason_code);
    emit_eval("33002", reason, wifi_auth_failed, WIFI_DEBOUNCE_MS, WIFI_DEBOUNCE_MS, now);
    snprintf(reason, sizeof(reason), "wifi ap not found reason %d", wifi_diag->reason_code);
    emit_eval("33003", reason, wifi_ap_not_found, WIFI_DEBOUNCE_MS, WIFI_DEBOUNCE_MS, now);
    snprintf(reason, sizeof(reason), "wifi link lost reason %d", wifi_diag->reason_code);
    emit_eval("33004", reason, wifi_link_lost, WIFI_DEBOUNCE_MS, WIFI_DEBOUNCE_MS, now);
    emit_eval("33005", "wifi ip is lost", wifi_ip_lost, WIFI_DEBOUNCE_MS, WIFI_DEBOUNCE_MS, now);
    snprintf(reason, sizeof(reason), "wifi disconnected reason %d", wifi_diag->reason_code);
    emit_eval("33006", reason, wifi_disconnected_other, WIFI_DEBOUNCE_MS, WIFI_DEBOUNCE_MS, now);
    snprintf(reason, sizeof(reason), "wifi signal is weak rssi %d", wifi_diag->rssi);
    emit_eval("33007",
              reason,
              s_runtime_error->wifi_signal_weak_latched && wifi_has_valid_ip,
              WIFI_SIGNAL_DEBOUNCE_MS,
              SEC_MS(1),
              now);
    emit_eval("34001", "cloud http login failed", login_failed, HTTP_LOGIN_DEBOUNCE_MS, SEC_MS(1), now);
    emit_eval("34101", "mqtt broker disconnected", mqtt_offline, MQTT_OFFLINE_MS, SEC_MS(30), now);
}

typedef enum {
    POWER_STATUS_REG_VOUT,
    POWER_STATUS_REG_IOUT,
    POWER_STATUS_REG_INPUT,
    POWER_STATUS_REG_TEMPERATURE,
    POWER_STATUS_REG_CML,
    POWER_STATUS_REG_MFR_SPECIFIC,
} power_status_reg_t;

typedef struct {
    const char *code;
    const char *name;
    power_status_reg_t status_reg;
    uint8_t mask;
    const char *reg_name;
    bool output_related;
} power_bit_desc_t;

static bool power_status_reg_value(const tps546_status_snapshot_t *tps,
                                   power_status_reg_t status_reg,
                                   uint8_t *value)
{
    switch (status_reg) {
    case POWER_STATUS_REG_VOUT:
        *value = tps->status_vout;
        return tps->status_vout_valid;
    case POWER_STATUS_REG_IOUT:
        *value = tps->status_iout;
        return tps->status_iout_valid;
    case POWER_STATUS_REG_INPUT:
        *value = tps->status_input;
        return tps->status_input_valid;
    case POWER_STATUS_REG_TEMPERATURE:
        *value = tps->status_temperature;
        return tps->status_temperature_valid;
    case POWER_STATUS_REG_CML:
        *value = tps->status_cml;
        return tps->status_cml_valid;
    case POWER_STATUS_REG_MFR_SPECIFIC:
        *value = tps->status_mfr_specific;
        return tps->status_mfr_specific_valid;
    default:
        *value = 0;
        return false;
    }
}

static void update_power_errors_from_sources(const runtime_error_sources_t *sources,
                                             bool tps_expected,
                                             bool summary_gate,
                                             bool output_gate,
                                             bool detail_gate,
                                             bool status_read_gate,
                                             uint64_t now)
{
    const tps546_status_snapshot_t *tps = &sources->tps;

    bool tps_read_failed = status_read_gate && tps_expected && !sources->have_tps;
    uint32_t tps_clear_ms = tps_read_failed ? 0 : POWER_CLEAR_MS;
    uint32_t status_read_clear_ms = status_read_gate
                                        ? (sources->have_tps ? 0 : POWER_CLEAR_MS)
                                        : 0;
    bool status_off = summary_gate && sources->have_tps && tps->status_byte_valid && ((tps->status_byte & TPS546_STATUS_OFF) != 0);
    bool pgood_bad = summary_gate && sources->have_tps && tps->status_word_valid && ((tps->status_word & TPS546_STATUS_PGOOD) != 0);
    bool summary_fault = summary_gate && sources->have_tps && tps->status_word_valid &&
                         ((tps->status_word & (TPS546_STATUS_VOUT | TPS546_STATUS_IOUT |
                                               TPS546_STATUS_INPUT | TPS546_STATUS_MFR |
                                               TPS546_STATUS_OTHER | TPS546_STATUS_TEMP |
                                               TPS546_STATUS_CML | TPS546_STATUS_NONE)) != 0);
    bool detail_read_failed = summary_fault &&
                              ((!tps->status_vout_valid && (tps->status_word & TPS546_STATUS_VOUT)) ||
                               (!tps->status_iout_valid && (tps->status_word & TPS546_STATUS_IOUT)) ||
                               (!tps->status_input_valid && (tps->status_word & TPS546_STATUS_INPUT)) ||
                               (!tps->status_temperature_valid && (tps->status_word & TPS546_STATUS_TEMP)) ||
                               (!tps->status_cml_valid && (tps->status_word & TPS546_STATUS_CML)) ||
                               (!tps->status_mfr_specific_valid && (tps->status_word & TPS546_STATUS_MFR)) ||
                               (!tps->status_other_valid && (tps->status_word & TPS546_STATUS_OTHER)));

    emit_eval("31001", "TPS546D24A STATUS_BYTE OFF", status_off, POWER_DEBOUNCE_MS, tps_clear_ms, now);
    emit_eval("31002", "TPS546D24A STATUS_WORD PGOOD asserted", pgood_bad, POWER_DEBOUNCE_MS, tps_clear_ms, now);
    emit_eval("31003", "TPS546D24A STATUS_WORD detail read failed", detail_read_failed, POWER_DEBOUNCE_MS, tps_clear_ms, now);
    emit_eval("31004", "TPS546D24A STATUS_WORD read failed", tps_read_failed, POWER_DEBOUNCE_MS, status_read_clear_ms, now);

    static const power_bit_desc_t bits[] = {
        {"31101", "VOUT_OVF", POWER_STATUS_REG_VOUT, TPS546_STATUS_VOUT_OVF, "STATUS_VOUT", true},
        {"31102", "VOUT_OVW", POWER_STATUS_REG_VOUT, TPS546_STATUS_VOUT_OVW, "STATUS_VOUT", true},
        {"31103", "VOUT_UVW", POWER_STATUS_REG_VOUT, TPS546_STATUS_VOUT_UVW, "STATUS_VOUT", true},
        {"31104", "VOUT_UVF", POWER_STATUS_REG_VOUT, TPS546_STATUS_VOUT_UVF, "STATUS_VOUT", true},
        {"31105", "VOUT_MIN_MAX", POWER_STATUS_REG_VOUT, TPS546_STATUS_VOUT_MIN_MAX, "STATUS_VOUT", true},
        {"31106", "TON_MAX", POWER_STATUS_REG_VOUT, TPS546_STATUS_VOUT_TON_MAX, "STATUS_VOUT", true},
        {"31201", "IOUT_OCF", POWER_STATUS_REG_IOUT, TPS546_STATUS_IOUT_OCF, "STATUS_IOUT", true},
        {"31202", "IOUT_OCW", POWER_STATUS_REG_IOUT, TPS546_STATUS_IOUT_OCW, "STATUS_IOUT", true},
        {"31301", "VIN_OVF", POWER_STATUS_REG_INPUT, TPS546_STATUS_VIN_OVF, "STATUS_INPUT", false},
        {"31302", "VIN_UVW", POWER_STATUS_REG_INPUT, TPS546_STATUS_VIN_UVW, "STATUS_INPUT", false},
        {"31303", "LOW_VIN", POWER_STATUS_REG_INPUT, TPS546_STATUS_VIN_LOW_VIN, "STATUS_INPUT", false},
        {"31401", "OTF", POWER_STATUS_REG_TEMPERATURE, TPS546_STATUS_TEMP_OTF, "STATUS_TEMPERATURE", false},
        {"31402", "OTW", POWER_STATUS_REG_TEMPERATURE, TPS546_STATUS_TEMP_OTW, "STATUS_TEMPERATURE", false},
        {"31501", "IVC", POWER_STATUS_REG_CML, TPS546_STATUS_CML_IVC, "STATUS_CML", false},
        {"31502", "IVD", POWER_STATUS_REG_CML, TPS546_STATUS_CML_IVD, "STATUS_CML", false},
        {"31503", "PEC", POWER_STATUS_REG_CML, TPS546_STATUS_CML_PEC, "STATUS_CML", false},
        {"31504", "MEM", POWER_STATUS_REG_CML, TPS546_STATUS_CML_MEM, "STATUS_CML", false},
        {"31505", "PROC_FLT", POWER_STATUS_REG_CML, TPS546_STATUS_CML_PROC, "STATUS_CML", false},
        {"31506", "COMM", POWER_STATUS_REG_CML, TPS546_STATUS_CML_COMM, "STATUS_CML", false},
        {"31601", "POR", POWER_STATUS_REG_MFR_SPECIFIC, TPS546_STATUS_MFR_POR, "STATUS_MFR_SPECIFIC", false},
        {"31602", "SELF", POWER_STATUS_REG_MFR_SPECIFIC, TPS546_STATUS_MFR_SELF, "STATUS_MFR_SPECIFIC", false},
        {"31603", "RESET", POWER_STATUS_REG_MFR_SPECIFIC, TPS546_STATUS_MFR_RESET, "STATUS_MFR_SPECIFIC", false},
        {"31604", "BCX", POWER_STATUS_REG_MFR_SPECIFIC, TPS546_STATUS_MFR_BCX, "STATUS_MFR_SPECIFIC", false},
        {"31605", "SYNC", POWER_STATUS_REG_MFR_SPECIFIC, TPS546_STATUS_MFR_SYNC, "STATUS_MFR_SPECIFIC", false},
    };

    for (size_t i = 0; i < sizeof(bits) / sizeof(bits[0]); i++) {
        bool bit_gate = bits[i].output_related ? output_gate : detail_gate;
        uint8_t value = 0;
        bool valid = power_status_reg_value(tps, bits[i].status_reg, &value);
        bool condition = bit_gate && valid && ((value & bits[i].mask) != 0);
        char reason[RUNTIME_ERROR_REASON_LEN];
        snprintf(reason, sizeof(reason), "TPS546D24A %s=0x%02X %s", bits[i].reg_name, value, bits[i].name);
        emit_eval(bits[i].code, reason, condition, POWER_DEBOUNCE_MS, tps_clear_ms, now);
    }
}

static void runtime_error_update_locked(GlobalState *state, const runtime_error_sources_t *sources, uint64_t now)
{
    if (!state || !sources) {
        return;
    }
    if (now < RUNTIME_ERROR_BOOT_GRACE_MS) {
        return;
    }

    bool mining_gate = runtime_should_report_mining_errors(state);
    bool service_gate = runtime_should_report_service_errors(state);

    update_fan_errors(state, service_gate, now);
    update_thermal_errors(state, service_gate, now);
    update_chip_errors(state, mining_gate, now);
    update_pool_errors(state, mining_gate, now);
    update_hashrate_errors(state, mining_gate, now);
    update_network_errors_from_sources(state, sources, service_gate, now);
    update_power_errors_from_sources(sources,
                                     state->DEVICE_CONFIG.TPS546,
                                     mining_gate,
                                     mining_gate,
                                     service_gate,
                                     !state->SYSTEM_MODULE.sleep_mode_active,
                                     now);
}

static size_t runtime_error_snapshot_locked(runtime_error_snapshot_t *snapshot)
{
    if (!snapshot || !snapshot->items || snapshot->capacity == 0) {
        return 0;
    }

    size_t count = 0;
    for (size_t i = 0; i < s_runtime_error->latch_count && count < snapshot->capacity; i++) {
        runtime_error_latch_t *latch = &s_runtime_error->latches[i];
        if (!latch->active) {
            continue;
        }
        copy_string(snapshot->items[count].code, sizeof(snapshot->items[count].code), latch->code);
        copy_string(snapshot->items[count].first_seen,
                    sizeof(snapshot->items[count].first_seen),
                    latch->first_seen);
        copy_string(snapshot->items[count].reason, sizeof(snapshot->items[count].reason), latch->reason);
        count++;
    }
    snapshot->count = count;
    return count;
}

static void runtime_error_refresh_cache_locked(void)
{
    if (!s_runtime_error || !s_runtime_error->cached_items) {
        if (s_runtime_error) {
            s_runtime_error->cached_count = 0;
        }
        return;
    }

    runtime_error_snapshot_t snapshot = {
        .count = 0,
        .capacity = RUNTIME_ERROR_SNAPSHOT_MAX,
        .items = s_runtime_error->cached_items,
    };
    s_runtime_error->cached_count = runtime_error_snapshot_locked(&snapshot);
}

static void runtime_error_read_sources(runtime_error_sources_t *sources)
{
    memset(sources, 0, sizeof(*sources));
    sources->http_diag_ok = http_client_get_diagnostics(&sources->http_diag);
    sources->wifi_diag_ok = wifi_get_diag_snapshot(&sources->wifi_diag);
    int8_t rssi = -128;
    if (get_wifi_current_rssi(&rssi) == ESP_OK) {
        sources->wifi_diag.rssi = rssi;
        if (sources->wifi_diag_ok && sources->wifi_diag.state == WIFI_DIAG_OK) {
            snprintf(sources->wifi_diag.reason, sizeof(sources->wifi_diag.reason), "connected");
        }
    }
    sources->mqtt_status = mqtt_client_get_status();
    sources->mqtt_last_rx_ms = mqtt_client_get_last_rx_ms();
    sources->have_tps = TPS546_get_status_snapshot(&sources->tps);
}

bool runtime_error_snapshot_init(runtime_error_snapshot_t *snapshot)
{
    if (!snapshot) {
        return false;
    }
    if (snapshot->items) {
        snapshot->count = 0;
        return true;
    }

    memset(snapshot, 0, sizeof(*snapshot));
    snapshot->items = (runtime_error_item_t *)heap_caps_calloc(RUNTIME_ERROR_SNAPSHOT_MAX,
                                                               sizeof(runtime_error_item_t),
                                                               MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!snapshot->items) {
        return false;
    }
    snapshot->capacity = RUNTIME_ERROR_SNAPSHOT_MAX;
    return true;
}

void runtime_error_snapshot_deinit(runtime_error_snapshot_t *snapshot)
{
    if (!snapshot) {
        return;
    }
    if (snapshot->items) {
        heap_caps_free(snapshot->items);
    }
    memset(snapshot, 0, sizeof(*snapshot));
}

size_t runtime_error_snapshot_copy(runtime_error_snapshot_t *snapshot)
{
    if (!snapshot || !snapshot->items || snapshot->capacity == 0) {
        return 0;
    }
    snapshot->count = 0;

    if (!s_runtime_error ||
        !s_runtime_error->started ||
        s_runtime_error->disabled ||
        !s_runtime_error->cached_items) {
        return 0;
    }

    if (!runtime_error_lock()) {
        return 0;
    }
    size_t count = s_runtime_error->cached_count;
    if (count > snapshot->capacity) {
        count = snapshot->capacity;
    }
    if (count > 0) {
        memcpy(snapshot->items, s_runtime_error->cached_items, count * sizeof(runtime_error_item_t));
    }
    snapshot->count = count;
    runtime_error_unlock();
    return count;
}

bool runtime_error_is_started(void)
{
    return s_runtime_error && s_runtime_error->started && !s_runtime_error->disabled;
}

static void runtime_error_task(void *arg)
{
    GlobalState *state = (GlobalState *)arg;

    while (true) {
        runtime_error_sources_t sources = {0};
        runtime_error_read_sources(&sources);
        uint64_t now = runtime_now_ms();

        if (runtime_error_lock()) {
            runtime_error_update_locked(state, &sources, now);
            runtime_error_refresh_cache_locked();
            runtime_error_unlock();
        }

        vTaskDelay(pdMS_TO_TICKS(RUNTIME_ERROR_TASK_PERIOD_MS));
    }
}

static bool runtime_error_alloc_service_storage(void)
{
    if (!s_runtime_error) {
        s_runtime_error = (runtime_error_service_t *)heap_caps_calloc(1,
                                                                      sizeof(runtime_error_service_t),
                                                                      MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_runtime_error) {
            ESP_LOGE(TAG, "alloc service context in PSRAM failed");
            return false;
        }
    }

    if (!s_runtime_error->latches) {
        s_runtime_error->latches = (runtime_error_latch_t *)heap_caps_calloc(RUNTIME_ERROR_MAX_LATCHES,
                                                                             sizeof(runtime_error_latch_t),
                                                                             MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_runtime_error->latches) {
            ESP_LOGE(TAG, "alloc latches in PSRAM failed");
            return false;
        }
    }

    if (!s_runtime_error->cached_items) {
        s_runtime_error->cached_items = (runtime_error_item_t *)heap_caps_calloc(RUNTIME_ERROR_SNAPSHOT_MAX,
                                                                                 sizeof(runtime_error_item_t),
                                                                                 MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!s_runtime_error->cached_items) {
            ESP_LOGE(TAG, "alloc cached snapshot in PSRAM failed");
            return false;
        }
    }

    if (!s_runtime_error->lock) {
        s_runtime_error->lock = xSemaphoreCreateMutexStatic(&s_runtime_error->lock_buffer);
        if (!s_runtime_error->lock) {
            ESP_LOGE(TAG, "create lock failed");
            return false;
        }
    }

    return true;
}

bool runtime_error_start(GlobalState *state)
{
    if (!state) {
        ESP_LOGE(TAG, "start failed: null state");
        return false;
    }

    bool already_started = false;
    portENTER_CRITICAL(&s_runtime_error_start_mux);
    already_started = s_runtime_error && (s_runtime_error->started || s_runtime_error->disabled);
    portEXIT_CRITICAL(&s_runtime_error_start_mux);
    if (already_started) {
        return s_runtime_error && s_runtime_error->started && !s_runtime_error->disabled;
    }

    if (!runtime_error_alloc_service_storage()) {
        if (s_runtime_error) {
            s_runtime_error->disabled = true;
        }
        return false;
    }

    s_runtime_error->state = state;
    BaseType_t rc = xTaskCreateWithCaps(runtime_error_task,
                                        "runtime_error",
                                        RUNTIME_ERROR_TASK_STACK,
                                        state,
                                        tskIDLE_PRIORITY + 1,
                                        &s_runtime_error->task,
                                        MALLOC_CAP_SPIRAM);
    if (rc != pdPASS) {
        ESP_LOGE(TAG, "create runtime_error task in PSRAM failed");
        s_runtime_error->disabled = true;
        s_runtime_error->task = NULL;
        return false;
    }

    s_runtime_error->started = true;
    ESP_LOGI(TAG, "runtime error task started");
    return true;
}
