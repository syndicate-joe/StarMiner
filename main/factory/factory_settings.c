#include <stdio.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "factory/factory_settings.h"
#include "factory/aging_temperature_history.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "nvs.h"
#include "nvs_config.h"
#include "voltage_tuning.h"
#include "voltage_tuning_config.h"

#define FACTORY_SKIP_ITEM_SCREEN "SCREEN"
#define FACTORY_SKIP_ITEM_FAN    "FAN"
#define PT_LEAKAGE_NAMESPACE "pt_leakage"
#define PT_LEAKAGE_CONFIG_V2_KEY "config_v2"
#define PT_CHECKS_CONFIG_KEY "config_v3"
// Existing readers use the low 32 bits. An old firmware writing a new result clears the fan mode.
#define FT_RESULT_FAN_MODE_SHIFT 32U

typedef struct {
    int32_t min_ma;
    int32_t max_ma;
    uint16_t voltage_mv;
    uint16_t settle_ms;
    uint16_t hashrate_min_percent;
    uint16_t reserved;
} PtChecksStorage;

_Static_assert(sizeof(PtChecksStorage) == 16, "PT checks storage layout changed");
// The first 12 bytes are the complete v2 RESET current config.
_Static_assert(offsetof(PtChecksStorage, hashrate_min_percent) == 12, "PT leakage v2 layout changed");

static const NvsConfigKey s_pt_check_keys[] = {
    NVS_CONFIG_PT_RESET_MV, NVS_CONFIG_PT_RESET_MIN_MA, NVS_CONFIG_PT_RESET_MAX_MA,
    NVS_CONFIG_PT_RESET_SETTLE_MS, NVS_CONFIG_FACTORY_PT_HASHRATE_MIN_PERCENT,
};
static bool pt_checks_valid(const PtChecksStorage *checks)
{
    return checks->voltage_mv > 0 && checks->voltage_mv <= FACTORY_PT_LEAKAGE_MAX_VOLTAGE_MV &&
           checks->settle_ms >= FACTORY_PT_LEAKAGE_MIN_SETTLE_MS && checks->min_ma <= checks->max_ma &&
           checks->hashrate_min_percent >= FACTORY_PT_HASHRATE_PERCENT_MIN &&
           checks->hashrate_min_percent <= FACTORY_PT_HASHRATE_PERCENT_MAX;
}

static void pt_check_writes(const PtChecksStorage *checks, NvsSettingWrite *writes)
{
    const ConfigValue values[] = {
        {.u16 = checks->voltage_mv}, {.i32 = checks->min_ma}, {.i32 = checks->max_ma},
        {.u16 = checks->settle_ms}, {.u16 = checks->hashrate_min_percent},
    };
    for (size_t i = 0; i < sizeof(values) / sizeof(values[0]); ++i) {
        writes[i] = (NvsSettingWrite){s_pt_check_keys[i], values[i]};
    }
}

static PtChecksStorage load_pt_checks(void)
{
    return (PtChecksStorage){
        .voltage_mv = nvs_config_get_u16(NVS_CONFIG_PT_RESET_MV),
        .min_ma = nvs_config_get_i32(NVS_CONFIG_PT_RESET_MIN_MA),
        .max_ma = nvs_config_get_i32(NVS_CONFIG_PT_RESET_MAX_MA),
        .settle_ms = nvs_config_get_u16(NVS_CONFIG_PT_RESET_SETTLE_MS),
        .hashrate_min_percent = nvs_config_get_u16(NVS_CONFIG_FACTORY_PT_HASHRATE_MIN_PERCENT),
    };
}

static void factory_settings_build_skip_csv(const FactorySkipConfig *cfg, char *buf, size_t buf_len)
{
    if (buf == NULL || buf_len == 0) {
        return;
    }

    buf[0] = '\0';
    if (cfg == NULL) {
        return;
    }

    if (cfg->skip_screen && cfg->skip_fan) {
        snprintf(buf, buf_len, "%s,%s", FACTORY_SKIP_ITEM_SCREEN, FACTORY_SKIP_ITEM_FAN);
        return;
    }

    if (cfg->skip_screen) {
        snprintf(buf, buf_len, "%s", FACTORY_SKIP_ITEM_SCREEN);
        return;
    }

    if (cfg->skip_fan) {
        snprintf(buf, buf_len, "%s", FACTORY_SKIP_ITEM_FAN);
    }
}

esp_err_t factory_settings_load_skip(FactorySkipConfig *cfg)
{
    if (cfg == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    memset(cfg, 0, sizeof(*cfg));

    char *skip_items = nvs_config_get_string(NVS_CONFIG_FACTORY_SKIP_ITEMS);
    if (skip_items == NULL || skip_items[0] == '\0') {
        if (skip_items) {
            free(skip_items);
        }
        return ESP_OK;
    }

    if (strstr(skip_items, FACTORY_SKIP_ITEM_SCREEN) != NULL) {
        cfg->skip_screen = true;
    }
    if (strstr(skip_items, FACTORY_SKIP_ITEM_FAN) != NULL) {
        cfg->skip_fan = true;
    }

    free(skip_items);
    return ESP_OK;
}

esp_err_t factory_settings_save_skip(const FactorySkipConfig *cfg)
{
    if (cfg == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    char skip_csv[32];
    factory_settings_build_skip_csv(cfg, skip_csv, sizeof(skip_csv));
    nvs_config_set_string(NVS_CONFIG_FACTORY_SKIP_ITEMS, skip_csv);
    return ESP_OK;
}

esp_err_t factory_settings_load_pt(FactoryPtConfig *cfg)
{
    if (cfg == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    memset(cfg, 0, sizeof(*cfg));

    cfg->freq_mhz = nvs_config_get_float(NVS_CONFIG_FACTORY_PT_FREQ);
    cfg->voltage_mv = nvs_config_get_u16(NVS_CONFIG_FACTORY_PT_VOLTAGE);
    cfg->fan_min_rpm = nvs_config_get_u16(NVS_CONFIG_FACTORY_PT_FAN_SPEED_MIN);
    cfg->fan_max_rpm = nvs_config_get_u16(NVS_CONFIG_FACTORY_PT_FAN_SPEED_MAX);
    cfg->power_min_w = nvs_config_get_u16(NVS_CONFIG_FACTORY_PT_POWER_MIN);
    cfg->power_max_w = nvs_config_get_u16(NVS_CONFIG_FACTORY_PT_POWER_MAX);
    cfg->temp_max_c = nvs_config_get_u16(NVS_CONFIG_FACTORY_PT_TEMP_MAX);
    const PtChecksStorage checks = load_pt_checks();
    cfg->leakage_voltage_mv = checks.voltage_mv;
    cfg->leakage_min_ma = checks.min_ma;
    cfg->leakage_max_ma = checks.max_ma;
    cfg->leakage_settle_ms = checks.settle_ms;
    cfg->hashrate_min_percent = checks.hashrate_min_percent;
    if (cfg->hashrate_min_percent < FACTORY_PT_HASHRATE_PERCENT_MIN ||
        cfg->hashrate_min_percent > FACTORY_PT_HASHRATE_PERCENT_MAX) {
        cfg->hashrate_min_percent = FACTORY_PT_DEFAULT_HASHRATE_MIN_PERCENT;
    }
    cfg->multi_fan = nvs_config_get_bool(NVS_CONFIG_FACTORY_MULTI_FAN);

    char *curve_csv = nvs_config_get_string(NVS_CONFIG_FACTORY_FAN_CURVE_TARGET_RPM);
    if (curve_csv && curve_csv[0] != '\0') {
        snprintf(cfg->fan_curve_csv, sizeof(cfg->fan_curve_csv), "%s", curve_csv);
    } else {
        cfg->fan_curve_csv[0] = '\0';
    }

    if (curve_csv) {
        free(curve_csv);
    }

    char *curve_min_csv = nvs_config_get_string(NVS_CONFIG_FACTORY_FAN_CURVE_MIN_RPM);
    if (curve_min_csv && curve_min_csv[0] != '\0') {
        snprintf(cfg->fan_curve_min_csv, sizeof(cfg->fan_curve_min_csv), "%s", curve_min_csv);
    } else {
        cfg->fan_curve_min_csv[0] = '\0';
    }

    if (curve_min_csv) {
        free(curve_min_csv);
    }

    char *curve_max_csv = nvs_config_get_string(NVS_CONFIG_FACTORY_FAN_CURVE_MAX_RPM);
    if (curve_max_csv && curve_max_csv[0] != '\0') {
        snprintf(cfg->fan_curve_max_csv, sizeof(cfg->fan_curve_max_csv), "%s", curve_max_csv);
    } else {
        cfg->fan_curve_max_csv[0] = '\0';
    }

    if (curve_max_csv) {
        free(curve_max_csv);
    }

    char *curve_duty_csv = nvs_config_get_string(NVS_CONFIG_FACTORY_FAN_CURVE_DUTY_POINTS);
    if (curve_duty_csv && curve_duty_csv[0] != '\0') {
        snprintf(cfg->fan_curve_duty_csv, sizeof(cfg->fan_curve_duty_csv), "%s", curve_duty_csv);
    } else {
        cfg->fan_curve_duty_csv[0] = '\0';
    }

    if (curve_duty_csv) {
        free(curve_duty_csv);
    }

    return ESP_OK;
}

esp_err_t factory_settings_save_pt_checks(const FactoryPtConfig *cfg, unsigned fields)
{
    if (fields == 0) return ESP_OK;
    if (!cfg || (fields & ~PT_CHECK_ALL)) return ESP_ERR_INVALID_ARG;
    const PtChecksStorage checks = {
        .voltage_mv = cfg->leakage_voltage_mv,
        .min_ma = cfg->leakage_min_ma,
        .max_ma = cfg->leakage_max_ma,
        .settle_ms = cfg->leakage_settle_ms,
        .hashrate_min_percent = cfg->hashrate_min_percent,
    };
    if (!pt_checks_valid(&checks)) return ESP_ERR_INVALID_ARG;

    if (fields & PT_CHECK_RESET_MV) {
        nvs_config_set_u16(NVS_CONFIG_PT_RESET_MV, checks.voltage_mv);
    }
    if (fields & PT_CHECK_RESET_MIN) {
        nvs_config_set_i32(NVS_CONFIG_PT_RESET_MIN_MA, checks.min_ma);
    }
    if (fields & PT_CHECK_RESET_MAX) {
        nvs_config_set_i32(NVS_CONFIG_PT_RESET_MAX_MA, checks.max_ma);
    }
    if (fields & PT_CHECK_RESET_SETTLE) {
        nvs_config_set_u16(NVS_CONFIG_PT_RESET_SETTLE_MS, checks.settle_ms);
    }
    if (fields & PT_CHECK_HASHRATE_MIN) {
        nvs_config_set_u16(NVS_CONFIG_FACTORY_PT_HASHRATE_MIN_PERCENT, checks.hashrate_min_percent);
    }
    return ESP_OK;
}

esp_err_t factory_settings_save_pt(const FactoryPtConfig *cfg)
{
    if (cfg == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    esp_err_t err = factory_settings_save_pt_checks(cfg, PT_CHECK_ALL);
    if (err != ESP_OK) return err;

    nvs_config_set_float(NVS_CONFIG_FACTORY_PT_FREQ, cfg->freq_mhz);
    nvs_config_set_u16(NVS_CONFIG_FACTORY_PT_VOLTAGE, cfg->voltage_mv);
    nvs_config_set_u16(NVS_CONFIG_FACTORY_PT_FAN_SPEED_MIN, cfg->fan_min_rpm);
    nvs_config_set_u16(NVS_CONFIG_FACTORY_PT_FAN_SPEED_MAX, cfg->fan_max_rpm);
    nvs_config_set_u16(NVS_CONFIG_FACTORY_PT_POWER_MIN, cfg->power_min_w);
    nvs_config_set_u16(NVS_CONFIG_FACTORY_PT_POWER_MAX, cfg->power_max_w);
    nvs_config_set_u16(NVS_CONFIG_FACTORY_PT_TEMP_MAX, cfg->temp_max_c);
    nvs_config_set_string(NVS_CONFIG_FACTORY_FAN_CURVE_TARGET_RPM, cfg->fan_curve_csv);
    nvs_config_set_string(NVS_CONFIG_FACTORY_FAN_CURVE_MIN_RPM, cfg->fan_curve_min_csv);
    nvs_config_set_string(NVS_CONFIG_FACTORY_FAN_CURVE_MAX_RPM, cfg->fan_curve_max_csv);
    nvs_config_set_string(NVS_CONFIG_FACTORY_FAN_CURVE_DUTY_POINTS, cfg->fan_curve_duty_csv);
    nvs_config_set_bool(NVS_CONFIG_FACTORY_MULTI_FAN, cfg->multi_fan);

    return ESP_OK;
}

bool factory_settings_validate_pt(const FactoryPtConfig *cfg)
{
    if (cfg == NULL) {
        return false;
    }

    if (!isfinite(cfg->freq_mhz) || cfg->freq_mhz <= 0.0f || cfg->freq_mhz > UINT16_MAX) {
        return false;
    }

    if (cfg->voltage_mv == 0 || cfg->voltage_mv > FACTORY_TEST_CORE_VOLTAGE_MAX_MV) {
        return false;
    }

    if (cfg->fan_min_rpm <= 100) {
        return false;
    }

    if (cfg->fan_max_rpm <= cfg->fan_min_rpm) {
        return false;
    }

    if (cfg->power_max_w < cfg->power_min_w) {
        return false;
    }

    if (cfg->temp_max_c == 0 || cfg->temp_max_c > 126) {
        return false;
    }

    return cfg->leakage_voltage_mv <= FACTORY_PT_LEAKAGE_MAX_VOLTAGE_MV &&
           cfg->leakage_min_ma <= cfg->leakage_max_ma &&
           cfg->leakage_settle_ms >= FACTORY_PT_LEAKAGE_MIN_SETTLE_MS &&
           cfg->hashrate_min_percent >= FACTORY_PT_HASHRATE_PERCENT_MIN &&
           cfg->hashrate_min_percent <= FACTORY_PT_HASHRATE_PERCENT_MAX;
}

esp_err_t factory_settings_load_final(FinalTestConfig *cfg)
{
    if (cfg == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    memset(cfg, 0, sizeof(*cfg));

    cfg->enabled = nvs_config_get_bool(NVS_CONFIG_FACTORY_FINAL_TEST);
    cfg->auto_clear = nvs_config_get_bool(NVS_CONFIG_FACTORY_FINAL_TEST_AUTO_CLEAR);
    cfg->duration_min = nvs_config_get_u16(NVS_CONFIG_FACTORY_FINAL_TEST_TIME_MIN);
    cfg->startup_cooling_s = nvs_config_get_u16(NVS_CONFIG_FACTORY_FINAL_TEST_STARTUP_COOLING_S);
    cfg->startup_cooling_mode = nvs_config_get_u16(NVS_CONFIG_FACTORY_FINAL_TEST_STARTUP_COOLING_MODE);
    cfg->startup_cooling_temp_c = nvs_config_get_float(NVS_CONFIG_FACTORY_FINAL_TEST_STARTUP_COOLING_TEMP);
    cfg->freq_mhz = nvs_config_get_float(NVS_CONFIG_FACTORY_FINAL_TEST_FREQ);
    cfg->voltage_mv = nvs_config_get_u16(NVS_CONFIG_FACTORY_FINAL_TEST_VOLTAGE);
    cfg->voltage_tuning_enabled = nvs_config_get_bool(NVS_CONFIG_FACTORY_FINAL_TEST_VOLTAGE_TUNING_ENABLED);
    cfg->power_min_w = nvs_config_get_float(NVS_CONFIG_FACTORY_FINAL_TEST_POWER_MIN);
    cfg->power_max_w = nvs_config_get_float(NVS_CONFIG_FACTORY_FINAL_TEST_POWER_MAX);
    cfg->ghs_min = nvs_config_get_float(NVS_CONFIG_FACTORY_FINAL_TEST_GHS_MIN);
    cfg->ghs_max = nvs_config_get_float(NVS_CONFIG_FACTORY_FINAL_TEST_GHS_MAX);
    cfg->error_percentage_min = nvs_config_get_float(NVS_CONFIG_FACTORY_FINAL_TEST_ERROR_PERCENTAGE_MIN);
    cfg->error_percentage_max = nvs_config_get_float(NVS_CONFIG_FACTORY_FINAL_TEST_ERROR_PERCENTAGE_MAX);
    cfg->error_percentage_delay_s = nvs_config_get_u16(NVS_CONFIG_FACTORY_FINAL_TEST_ERROR_PERCENTAGE_DELAY);
    if (cfg->error_percentage_delay_s < FACTORY_FINAL_TEST_ERROR_PERCENTAGE_DELAY_MIN_S) {
        cfg->error_percentage_delay_s = FACTORY_FINAL_TEST_ERROR_PERCENTAGE_DELAY_DEFAULT_S;
    }
    cfg->error_percentage_target_err_count = nvs_config_get_u16(NVS_CONFIG_FACTORY_FINAL_TEST_ERROR_PERCENTAGE_TARGET_ERR_COUNT);
    if (cfg->error_percentage_target_err_count == 0) {
        cfg->error_percentage_target_err_count = FACTORY_FINAL_TEST_TARGET_ERR_COUNT_DEFAULT;
    }
    cfg->error_percentage_hashrate_min = nvs_config_get_float(NVS_CONFIG_FACTORY_FINAL_TEST_ERROR_PERCENTAGE_HASHRATE_MIN);
    if (!isfinite(cfg->error_percentage_hashrate_min) || cfg->error_percentage_hashrate_min < 0.0f) {
        cfg->error_percentage_hashrate_min = cfg->ghs_min;
    }
    cfg->power_target_err_count = nvs_config_get_u16(NVS_CONFIG_FACTORY_FINAL_TEST_POWER_TARGET_ERR_COUNT);
    if (cfg->power_target_err_count == 0) {
        cfg->power_target_err_count = FACTORY_FINAL_TEST_TARGET_ERR_COUNT_DEFAULT;
    }
    cfg->fan_rpm_min = nvs_config_get_u16(NVS_CONFIG_FACTORY_FINAL_TEST_FAN_RPM_MIN);
    cfg->fan_rpm_max = nvs_config_get_u16(NVS_CONFIG_FACTORY_FINAL_TEST_FAN_RPM_MAX);
    cfg->fan_target_err_count = nvs_config_get_u16(NVS_CONFIG_FACTORY_FINAL_TEST_FAN_TARGET_ERR_COUNT);
    if (cfg->fan_target_err_count == 0) {
        cfg->fan_target_err_count = FACTORY_FINAL_TEST_TARGET_ERR_COUNT_DEFAULT;
    }
    cfg->pool_detect_timeout_s = nvs_config_get_u16(NVS_CONFIG_FACTORY_FINAL_TEST_POOL_DETECT_TIMEOUT);
    if (cfg->pool_detect_timeout_s == 0) {
        cfg->pool_detect_timeout_s = FACTORY_FINAL_TEST_POOL_DETECT_TIMEOUT_DEFAULT_S;
    }
    cfg->wifi_disconnect_timeout_s = nvs_config_get_u16(NVS_CONFIG_FACTORY_FINAL_TEST_WIFI_DISCONNECT_TIMEOUT);
    if (cfg->wifi_disconnect_timeout_s == 0) {
        cfg->wifi_disconnect_timeout_s = FACTORY_FINAL_TEST_WIFI_DISCONNECT_TIMEOUT_DEFAULT_S;
    }
    cfg->target_temp_c = nvs_config_get_u16(NVS_CONFIG_FACTORY_FINAL_TEST_TARGET_TEMP);
    cfg->temp_target_err_count = nvs_config_get_u16(NVS_CONFIG_FACTORY_FINAL_TEST_TEMP_TARGET_ERR_COUNT);
    cfg->temp_history_enabled = nvs_config_get_bool(NVS_CONFIG_FACTORY_FINAL_TEST_TEMP_HISTORY_ENABLED);
    cfg->temp_history_interval_s = nvs_config_get_u16(NVS_CONFIG_FACTORY_FINAL_TEST_TEMP_HISTORY_INTERVAL);
    if (cfg->temp_history_interval_s < AGING_TEMP_HISTORY_INTERVAL_MIN_S) {
        cfg->temp_history_interval_s = AGING_TEMP_HISTORY_INTERVAL_MIN_S;
    }

    return ESP_OK;
}

esp_err_t factory_settings_save_final(const FinalTestConfig *cfg)
{
    if (cfg == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    nvs_config_set_bool(NVS_CONFIG_FACTORY_FINAL_TEST, cfg->enabled);
    nvs_config_set_bool(NVS_CONFIG_FACTORY_FINAL_TEST_AUTO_CLEAR, cfg->auto_clear);
    nvs_config_set_u16(NVS_CONFIG_FACTORY_FINAL_TEST_TIME_MIN, cfg->duration_min);
    nvs_config_set_u16(NVS_CONFIG_FACTORY_FINAL_TEST_STARTUP_COOLING_S, cfg->startup_cooling_s);
    nvs_config_set_u16(NVS_CONFIG_FACTORY_FINAL_TEST_STARTUP_COOLING_MODE, cfg->startup_cooling_mode);
    nvs_config_set_float(NVS_CONFIG_FACTORY_FINAL_TEST_STARTUP_COOLING_TEMP, cfg->startup_cooling_temp_c);
    // The start handler saves the operating point and tuning options before enabling FT.
    nvs_config_set_float(NVS_CONFIG_FACTORY_FINAL_TEST_POWER_MIN, cfg->power_min_w);
    nvs_config_set_float(NVS_CONFIG_FACTORY_FINAL_TEST_POWER_MAX, cfg->power_max_w);
    nvs_config_set_float(NVS_CONFIG_FACTORY_FINAL_TEST_GHS_MIN, cfg->ghs_min);
    nvs_config_set_float(NVS_CONFIG_FACTORY_FINAL_TEST_GHS_MAX, cfg->ghs_max);
    nvs_config_set_float(NVS_CONFIG_FACTORY_FINAL_TEST_ERROR_PERCENTAGE_MIN, cfg->error_percentage_min);
    nvs_config_set_float(NVS_CONFIG_FACTORY_FINAL_TEST_ERROR_PERCENTAGE_MAX, cfg->error_percentage_max);
    nvs_config_set_u16(NVS_CONFIG_FACTORY_FINAL_TEST_ERROR_PERCENTAGE_DELAY, cfg->error_percentage_delay_s);
    nvs_config_set_u16(NVS_CONFIG_FACTORY_FINAL_TEST_ERROR_PERCENTAGE_TARGET_ERR_COUNT, cfg->error_percentage_target_err_count);
    nvs_config_set_float(NVS_CONFIG_FACTORY_FINAL_TEST_ERROR_PERCENTAGE_HASHRATE_MIN, cfg->error_percentage_hashrate_min);
    nvs_config_set_u16(NVS_CONFIG_FACTORY_FINAL_TEST_POWER_TARGET_ERR_COUNT, cfg->power_target_err_count);
    nvs_config_set_u16(NVS_CONFIG_FACTORY_FINAL_TEST_FAN_RPM_MIN, cfg->fan_rpm_min);
    nvs_config_set_u16(NVS_CONFIG_FACTORY_FINAL_TEST_FAN_RPM_MAX, cfg->fan_rpm_max);
    nvs_config_set_u16(NVS_CONFIG_FACTORY_FINAL_TEST_FAN_TARGET_ERR_COUNT, cfg->fan_target_err_count);
    nvs_config_set_u16(NVS_CONFIG_FACTORY_FINAL_TEST_POOL_DETECT_TIMEOUT, cfg->pool_detect_timeout_s);
    nvs_config_set_u16(NVS_CONFIG_FACTORY_FINAL_TEST_WIFI_DISCONNECT_TIMEOUT, cfg->wifi_disconnect_timeout_s);
    nvs_config_set_u16(NVS_CONFIG_FACTORY_FINAL_TEST_TARGET_TEMP, cfg->target_temp_c);
    nvs_config_set_u16(NVS_CONFIG_FACTORY_FINAL_TEST_TEMP_TARGET_ERR_COUNT, cfg->temp_target_err_count);
    nvs_config_set_bool(NVS_CONFIG_FACTORY_FINAL_TEST_TEMP_HISTORY_ENABLED, cfg->temp_history_enabled);
    nvs_config_set_u16(NVS_CONFIG_FACTORY_FINAL_TEST_TEMP_HISTORY_INTERVAL, cfg->temp_history_interval_s);

    return ESP_OK;
}

bool factory_settings_validate_final(const FinalTestConfig *cfg)
{
    if (cfg == NULL ||
        cfg->startup_cooling_s < FACTORY_AGING_STARTUP_COOLING_MIN_S ||
        cfg->startup_cooling_s > FACTORY_AGING_STARTUP_COOLING_MAX_S ||
        cfg->startup_cooling_mode > FACTORY_AGING_STARTUP_COOLING_TIME_TEMP ||
        !isfinite(cfg->startup_cooling_temp_c) ||
        cfg->startup_cooling_temp_c < FACTORY_AGING_STARTUP_COOLING_TEMP_MIN_C ||
        cfg->startup_cooling_temp_c > FACTORY_AGING_STARTUP_COOLING_TEMP_MAX_C) {
        return false;
    }

    if (cfg->power_max_w < cfg->power_min_w) {
        return false;
    }

    if (cfg->ghs_max < cfg->ghs_min) {
        return false;
    }

    if (cfg->error_percentage_min < 0.0f ||
        cfg->error_percentage_max < cfg->error_percentage_min ||
        cfg->error_percentage_max > 1000.0f) {
        return false;
    }

    if (cfg->error_percentage_delay_s < FACTORY_FINAL_TEST_ERROR_PERCENTAGE_DELAY_MIN_S) {
        return false;
    }

    if (cfg->error_percentage_target_err_count == 0 || cfg->power_target_err_count == 0 ||
        cfg->fan_target_err_count == 0) {
        return false;
    }

    if (cfg->fan_rpm_max < cfg->fan_rpm_min) {
        return false;
    }

    if (!isfinite(cfg->error_percentage_hashrate_min) || cfg->error_percentage_hashrate_min < 0.0f) {
        return false;
    }

    if (cfg->pool_detect_timeout_s == 0 || cfg->wifi_disconnect_timeout_s == 0) {
        return false;
    }

    if (cfg->target_temp_c > 80 ||
        cfg->temp_target_err_count < 5) {
        return false;
    }

    if (cfg->temp_history_interval_s < AGING_TEMP_HISTORY_INTERVAL_MIN_S ||
        cfg->temp_history_interval_s > AGING_TEMP_HISTORY_INTERVAL_MAX_S) {
        return false;
    }

    return true;
}

esp_err_t factory_settings_load_final_result(FinalTestResult *result)
{
    if (result == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    memset(result, 0, sizeof(*result));
    result->finished = nvs_config_get_bool(NVS_CONFIG_FACTORY_FINAL_TEST_FINISHED);
    result->success = result->finished &&
                      nvs_config_get_bool(NVS_CONFIG_FACTORY_FINAL_TEST_SUCCESS);
    result->last_power_w = nvs_config_get_float(NVS_CONFIG_FACTORY_FINAL_TEST_POWER);
    result->last_ghs = nvs_config_get_float(NVS_CONFIG_FACTORY_FINAL_TEST_GHS);
    result->ambi_temp_init = nvs_config_get_float(NVS_CONFIG_FACTORY_FINAL_TEST_AMBI_TEMP_INIT);
    result->ambi_temp_init_valid = nvs_config_get_bool(NVS_CONFIG_FACTORY_FINAL_TEST_AMBI_TEMP_INIT_VALID);
    const uint64_t status = nvs_config_get_u64(NVS_CONFIG_FACTORY_FINAL_TEST_VT_STATUS);
    result->voltage_tuning_status = (uint32_t)status;
    result->fan_mode = (FinalTestFanMode)(status >> FT_RESULT_FAN_MODE_SHIFT);

    return ESP_OK;
}

esp_err_t factory_settings_save_final_result(const FinalTestResult *result)
{
    if (result == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

#define FT_RESULT_SAVE(call) do { esp_err_t err = (call); if (err != ESP_OK) return err; } while (0)
    FT_RESULT_SAVE(nvs_config_set_bool_sync(NVS_CONFIG_FACTORY_FINAL_TEST_FINISHED, false));
    FT_RESULT_SAVE(nvs_config_set_bool_sync(NVS_CONFIG_FACTORY_FINAL_TEST_SUCCESS, result->success));
    FT_RESULT_SAVE(nvs_config_set_float_sync(NVS_CONFIG_FACTORY_FINAL_TEST_POWER, result->last_power_w));
    FT_RESULT_SAVE(nvs_config_set_float_sync(NVS_CONFIG_FACTORY_FINAL_TEST_GHS, result->last_ghs));
    const uint64_t status = result->voltage_tuning_status |
                            ((uint64_t)result->fan_mode << FT_RESULT_FAN_MODE_SHIFT);
    FT_RESULT_SAVE(nvs_config_set_u64_sync(NVS_CONFIG_FACTORY_FINAL_TEST_VT_STATUS, status));
    FT_RESULT_SAVE(nvs_config_set_bool_sync(NVS_CONFIG_FACTORY_FINAL_TEST_AMBI_TEMP_INIT_VALID, false));
    FT_RESULT_SAVE(nvs_config_set_float_sync(NVS_CONFIG_FACTORY_FINAL_TEST_AMBI_TEMP_INIT, result->ambi_temp_init));
    FT_RESULT_SAVE(nvs_config_set_bool_sync(NVS_CONFIG_FACTORY_FINAL_TEST_AMBI_TEMP_INIT_VALID,
                       result->ambi_temp_init_valid && isfinite(result->ambi_temp_init)));
    FT_RESULT_SAVE(nvs_config_set_bool_sync(NVS_CONFIG_FACTORY_FINAL_TEST_FINISHED, result->finished));
#undef FT_RESULT_SAVE
    return ESP_OK;
}

esp_err_t factory_settings_reset_final_result(void)
{
    FinalTestResult result = {0};
    return factory_settings_save_final_result(&result);
}

static esp_err_t factory_settings_clear_aging_on_worker(void *context)
{
    bool offline = *(const bool *)context;
    esp_err_t err = voltage_tuning_forget_memory();
    if (err != ESP_OK) return err;
    return offline ? factory_settings_reset_ft2_result() : factory_settings_reset_final_result();
}

esp_err_t factory_settings_clear_aging_result(bool offline)
{
    return nvs_config_run_sync(factory_settings_clear_aging_on_worker, &offline);
}

esp_err_t factory_settings_set_final_status(bool finished, bool success, uint32_t voltage_tuning_status,
                                           FinalTestFanMode fan_mode)
{
    FinalTestResult result;
    esp_err_t err = factory_settings_load_final_result(&result);
    if (err != ESP_OK) {
        return err;
    }
    result.finished = finished;
    result.success = success;
    result.voltage_tuning_status = voltage_tuning_status;
    result.fan_mode = fan_mode;
    return factory_settings_save_final_result(&result);
}

esp_err_t factory_settings_set_pt_result(bool finished, bool success)
{
#define PT_RESULT_SAVE(call) do { esp_err_t err = (call); if (err != ESP_OK) return err; } while (0)
    PT_RESULT_SAVE(nvs_config_set_bool_sync(NVS_CONFIG_FACTORY_PT_FINISHED, false));
    PT_RESULT_SAVE(nvs_config_set_bool_sync(NVS_CONFIG_FACTORY_PT_SUCCESS, success));
    PT_RESULT_SAVE(nvs_config_set_bool_sync(NVS_CONFIG_FACTORY_PT_FINISHED, finished));
#undef PT_RESULT_SAVE
    return ESP_OK;
}

esp_err_t factory_settings_reset_pt_result(void)
{
    return factory_settings_set_pt_result(false, false);
}

static const NvsConfigKey s_ft2_judge_keys[] = {
    NVS_CONFIG_FT2_JUDGE_SELF, NVS_CONFIG_FT2_RISE_START_S, NVS_CONFIG_FT2_RISE_END_S,
    NVS_CONFIG_FT2_RISE_INIT_AVG, NVS_CONFIG_FT2_RISE_LOCAL_AVG,
    NVS_CONFIG_FT2_RISE_INIT_PEAK, NVS_CONFIG_FT2_RISE_LOCAL_PEAK,
};

static void ft2_rise_writes(const Ft2RiseConfig *cfg, NvsSettingWrite *writes)
{
    writes[0] = (NvsSettingWrite){s_ft2_judge_keys[0], {.b = cfg->self}};
    writes[1] = (NvsSettingWrite){s_ft2_judge_keys[1], {.i32 = (int32_t)cfg->start_s}};
    writes[2] = (NvsSettingWrite){s_ft2_judge_keys[2], {.i32 = (int32_t)cfg->end_s}};
    for (size_t i = 0; i < FT2_RISE_COUNT; ++i) {
        float limit = (cfg->enabled & (1U << i)) ? cfg->limits[i] : -1.0f;
        writes[3 + i] = (NvsSettingWrite){s_ft2_judge_keys[3 + i], {.f = limit}};
    }
}

void factory_settings_load_ft2_judge(Ft2RiseConfig *cfg, uint16_t *duration_min, uint16_t *interval_s)
{
    *cfg = (Ft2RiseConfig){
        .self = nvs_config_get_bool(NVS_CONFIG_FT2_JUDGE_SELF),
        .start_s = (uint32_t)nvs_config_get_i32(NVS_CONFIG_FT2_RISE_START_S),
        .end_s = (uint32_t)nvs_config_get_i32(NVS_CONFIG_FT2_RISE_END_S),
    };
    for (size_t i = 0; i < FT2_RISE_COUNT; ++i) {
        const float limit = nvs_config_get_float(s_ft2_judge_keys[FT2_FIRST_LIMIT + i]);
        if (limit >= 0.0f) {
            cfg->enabled |= 1U << i;
            cfg->limits[i] = limit;
        }
    }
    if (duration_min) *duration_min = nvs_config_get_u16(NVS_CONFIG_FACTORY_FT2_TIME_MIN);
    if (interval_s) *interval_s = nvs_config_get_u16(NVS_CONFIG_FACTORY_FT2_TEMP_HISTORY_INTERVAL);
}

void factory_settings_save_ft2_judge(const Ft2RiseConfig *cfg, unsigned fields)
{
    if (fields & (1U << FT2_JUDGE_MODE)) {
        nvs_config_set_bool(NVS_CONFIG_FT2_JUDGE_SELF, cfg->self);
    }
    if (fields & (1U << FT2_RISE_START)) {
        nvs_config_set_i32(NVS_CONFIG_FT2_RISE_START_S, (int32_t)cfg->start_s);
    }
    if (fields & (1U << FT2_RISE_END)) {
        nvs_config_set_i32(NVS_CONFIG_FT2_RISE_END_S, (int32_t)cfg->end_s);
    }
    for (size_t i = 0; i < FT2_RISE_COUNT; ++i) {
        if (fields & (1U << (FT2_FIRST_LIMIT + i))) {
            const float limit = (cfg->enabled & (1U << i)) ? cfg->limits[i] : -1.0f;
            nvs_config_set_float(s_ft2_judge_keys[FT2_FIRST_LIMIT + i], limit);
        }
    }
}

static esp_err_t read_legacy_blob(nvs_handle_t handle, const char *key, void *data, size_t size)
{
    size_t length = size;
    esp_err_t err = nvs_get_blob(handle, key, data, &length);
    return err == ESP_OK && length != size ? ESP_ERR_INVALID_SIZE : err;
}

static esp_err_t erase_legacy_keys(const char *name, const char *const *keys, size_t count)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open(name, NVS_READONLY, &handle);
    if (err == ESP_ERR_NVS_NOT_FOUND) return ESP_OK;
    if (err != ESP_OK) return err;
    nvs_close(handle);
    err = nvs_open(name, NVS_READWRITE, &handle);
    if (err != ESP_OK) return err;
    for (size_t i = 0; err == ESP_OK && i < count; ++i) {
        err = nvs_erase_key(handle, keys[i]);
        if (err == ESP_ERR_NVS_NOT_FOUND) err = ESP_OK;
    }
    if (err == ESP_OK) err = nvs_commit(handle);
    nvs_close(handle);
    return err;
}

// Legacy namespaces are used here to migrate and remove old configuration records.
// Register ordinary settings in nvs/main and access them through nvs_config.
enum { FACTORY_CONFIG_MIGRATED_PT = 1U, FACTORY_CONFIG_MIGRATED_FT2 = 2U };

static esp_err_t save_factory_config_migration(uint16_t flag, const NvsConfigKey *keys,
    const NvsSettingWrite *writes, size_t count, esp_err_t err)
{
    if (err == ESP_OK) err = nvs_config_migrate_group_on_init(writes, count);
    if (err != ESP_OK) {
        ESP_LOGW("factory_settings", "Config migration %u failed, applying defaults: %s",
                 (unsigned)flag, esp_err_to_name(err));
        err = nvs_config_reset_group_on_init(keys, count);
        if (err != ESP_OK) return err;
    }

    // Mark migration complete before cleanup so retrying cleanup preserves new settings.
    const NvsSettingWrite finished = {
        NVS_CONFIG_FACTORY_CONFIG_MIGRATED,
        {.u16 = nvs_config_get_u16(NVS_CONFIG_FACTORY_CONFIG_MIGRATED) | flag},
    };
    return nvs_config_set_group_on_init(&finished, 1);
}

static esp_err_t clear_old_pt_checks(void)
{
    const NvsConfigKey packed_key = NVS_CONFIG_FACTORY_PT_LEAKAGE;
    esp_err_t err = nvs_config_reset_group_on_init(&packed_key, 1);
    if (err != ESP_OK) return err;
    const char *const keys[] = {PT_LEAKAGE_CONFIG_V2_KEY, PT_CHECKS_CONFIG_KEY};
    return erase_legacy_keys(PT_LEAKAGE_NAMESPACE, keys, sizeof(keys) / sizeof(keys[0]));
}

static esp_err_t migrate_pt_checks(void)
{
    if (nvs_config_get_u16(NVS_CONFIG_FACTORY_CONFIG_MIGRATED) & FACTORY_CONFIG_MIGRATED_PT) {
        return clear_old_pt_checks();
    }

    nvs_handle_t handle;
    PtChecksStorage checks = {
        .hashrate_min_percent = nvs_config_get_u16(NVS_CONFIG_FACTORY_PT_HASHRATE_MIN_PERCENT),
    };
    esp_err_t err = nvs_open(PT_LEAKAGE_NAMESPACE, NVS_READONLY, &handle);
    if (err == ESP_OK) {
        err = read_legacy_blob(handle, PT_CHECKS_CONFIG_KEY, &checks, sizeof(checks));
        if (err == ESP_ERR_NVS_NOT_FOUND) {
            err = read_legacy_blob(handle, PT_LEAKAGE_CONFIG_V2_KEY, &checks,
                                   offsetof(PtChecksStorage, hashrate_min_percent));
        }
        nvs_close(handle);
    }
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        uint64_t legacy;
        err = nvs_config_get_stored_u64_on_init(NVS_CONFIG_FACTORY_PT_LEAKAGE, &legacy);
        if (err == ESP_ERR_NVS_NOT_FOUND) return ESP_OK;
        if (err == ESP_OK) {
            checks.voltage_mv = (uint16_t)legacy;
            checks.min_ma = (uint16_t)(legacy >> 16);
            checks.max_ma = (uint16_t)(legacy >> 32);
            checks.settle_ms = (uint16_t)(legacy >> 48);
            if (!checks.voltage_mv) checks.voltage_mv = FACTORY_PT_LEAKAGE_DEFAULT_VOLTAGE_MV;
            if (!checks.settle_ms) checks.settle_ms = FACTORY_PT_LEAKAGE_DEFAULT_SETTLE_MS;
        }
    }
    if (err == ESP_OK && !pt_checks_valid(&checks)) err = ESP_ERR_INVALID_ARG;
    NvsSettingWrite writes[sizeof(s_pt_check_keys) / sizeof(s_pt_check_keys[0])];
    if (err == ESP_OK) pt_check_writes(&checks, writes);
    err = save_factory_config_migration(FACTORY_CONFIG_MIGRATED_PT, s_pt_check_keys, writes,
                                        sizeof(writes) / sizeof(writes[0]), err);
    return err == ESP_OK ? clear_old_pt_checks() : err;
}

static esp_err_t migrate_ft2_judge(void)
{
    const char *const keys[] = {"config_v1"};
    if (nvs_config_get_u16(NVS_CONFIG_FACTORY_CONFIG_MIGRATED) & FACTORY_CONFIG_MIGRATED_FT2) {
        return erase_legacy_keys("ft2_judge", keys, 1);
    }

    nvs_handle_t handle;
    esp_err_t err = nvs_open("ft2_judge", NVS_READONLY, &handle);
    Ft2RiseConfig cfg;
    if (err == ESP_OK) {
        err = read_legacy_blob(handle, keys[0], &cfg, sizeof(cfg));
        nvs_close(handle);
    }
    if (err == ESP_ERR_NVS_NOT_FOUND) return ESP_OK;

    NvsSettingWrite writes[FT2_JUDGE_FIELD_COUNT];
    if (err == ESP_OK) {
        uint32_t duration = (uint32_t)nvs_config_get_u16(NVS_CONFIG_FACTORY_FT2_TIME_MIN) * 60U;
        uint16_t interval = nvs_config_get_u16(NVS_CONFIG_FACTORY_FT2_TEMP_HISTORY_INTERVAL);
        if (interval < AGING_TEMP_HISTORY_INTERVAL_MIN_S) interval = AGING_TEMP_HISTORY_INTERVAL_MIN_S;
        if (ft2_rise_config_valid(&cfg, duration, interval)) ft2_rise_writes(&cfg, writes);
        else err = ESP_ERR_INVALID_ARG;
    }
    err = save_factory_config_migration(FACTORY_CONFIG_MIGRATED_FT2, s_ft2_judge_keys, writes,
                                        FT2_JUDGE_FIELD_COUNT, err);
    return err == ESP_OK ? erase_legacy_keys("ft2_judge", keys, 1) : err;
}

static const NvsConfigKey s_ft2_rise_result_keys[] = {
    NVS_CONFIG_FACTORY_FT2_RISE_RESULT_INIT_AVG, NVS_CONFIG_FACTORY_FT2_RISE_RESULT_LOCAL_AVG,
    NVS_CONFIG_FACTORY_FT2_RISE_RESULT_INIT_PEAK, NVS_CONFIG_FACTORY_FT2_RISE_RESULT_LOCAL_PEAK,
    NVS_CONFIG_FACTORY_FT2_RISE_RESULT_FLAGS,
};
#define FT2_RISE_RESULT_VALID_MASK ((1U << FT2_RISE_COUNT) - 1)
#define FT2_RISE_RESULT_SELF (1U << FT2_RISE_COUNT)

static void ft2_rise_result_writes(const Ft2RiseResult *result, NvsSettingWrite *writes)
{
    const uint16_t valid = result->self ? result->valid & FT2_RISE_RESULT_VALID_MASK : 0;
    for (size_t i = 0; i < FT2_RISE_COUNT; ++i) {
        const float value = (valid & (1U << i)) ? result->values[i] : 0.0f;
        writes[i] = (NvsSettingWrite){s_ft2_rise_result_keys[i], {.f = value}};
    }
    const uint16_t flags = result->self ? FT2_RISE_RESULT_SELF | valid : 0;
    writes[FT2_RISE_COUNT] = (NvsSettingWrite){NVS_CONFIG_FACTORY_FT2_RISE_RESULT_FLAGS, {.u16 = flags}};
}

static esp_err_t migrate_ft2_rise_result(void)
{
    const char *const legacy_keys[] = {"result_v1"};
    const uint16_t flags = nvs_config_get_u16(NVS_CONFIG_FACTORY_FT2_RISE_RESULT_FLAGS);
    // Zero flags mark a saved result with no thermal metrics, including a cleared result.
    if (flags != UINT16_MAX || !nvs_config_get_bool(NVS_CONFIG_FACTORY_FT2_FINISHED)) {
        return erase_legacy_keys("ft2_judge", legacy_keys, 1);
    }

    nvs_handle_t handle;
    esp_err_t err = nvs_open("ft2_judge", NVS_READONLY, &handle);
    Ft2RiseResult result;
    if (err == ESP_OK) {
        err = read_legacy_blob(handle, legacy_keys[0], &result, sizeof(result));
        nvs_close(handle);
    }
    if (err == ESP_ERR_NVS_NOT_FOUND) return ESP_OK;
    if (err != ESP_OK) return err;

    NvsSettingWrite writes[FT2_RISE_COUNT + 1];
    ft2_rise_result_writes(&result, writes);
    // Publish the result flags only after the migrated metrics pass readback.
    err = nvs_config_migrate_group_on_init(writes, FT2_RISE_COUNT);
    if (err != ESP_OK) return err;
    err = nvs_config_set_group_on_init(&writes[FT2_RISE_COUNT], 1);
    return err == ESP_OK ? erase_legacy_keys("ft2_judge", legacy_keys, 1) : err;
}

esp_err_t factory_settings_migrate_config(void)
{
    esp_err_t pt_err = migrate_pt_checks();
    esp_err_t ft2_err = migrate_ft2_judge();
    esp_err_t result_err = migrate_ft2_rise_result();
    if (pt_err != ESP_OK) return pt_err;
    return ft2_err != ESP_OK ? ft2_err : result_err;
}

static esp_err_t factory_ft2_write_rise_result(void *arg)
{
    const Ft2RiseResult *result = arg;
    NvsSettingWrite writes[FT2_RISE_COUNT + 1];
    ft2_rise_result_writes(result, writes);
    return nvs_config_set_group_on_worker(writes, FT2_RISE_COUNT + 1, NULL);
}

static esp_err_t factory_settings_store_ft2_rise_result(const Ft2RiseResult *result)
{
    Ft2RiseResult copy = *result;
    return nvs_config_run_sync(factory_ft2_write_rise_result, &copy);
}

static Ft2RiseResult factory_settings_get_ft2_rise_result(void)
{
    ConfigValue values[FT2_RISE_COUNT + 1];
    nvs_config_get_group(s_ft2_rise_result_keys, values, FT2_RISE_COUNT + 1, NULL);
    const uint16_t flags = values[FT2_RISE_COUNT].u16;
    if (flags == UINT16_MAX || !(flags & FT2_RISE_RESULT_SELF)) return (Ft2RiseResult){0};

    Ft2RiseResult result = {.self = true, .valid = flags & FT2_RISE_RESULT_VALID_MASK};
    for (size_t i = 0; i < FT2_RISE_COUNT; ++i) {
        if (result.valid & (1U << i)) result.values[i] = values[i].f;
    }
    return result;
}

esp_err_t factory_settings_load_ft2(FactoryFt2Config *cfg)
{
    if (cfg == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    memset(cfg, 0, sizeof(*cfg));
    cfg->start_mode = (FactoryFt2StartMode)nvs_config_get_u16(NVS_CONFIG_FACTORY_FT2_START_MODE);
    cfg->startup_prepare_s = nvs_config_get_u16(NVS_CONFIG_FACTORY_FT2_STARTUP_PREPARE_S);
    cfg->startup_cooling_s = nvs_config_get_u16(NVS_CONFIG_FACTORY_FT2_STARTUP_COOLING_S);
    cfg->startup_cooling_mode = nvs_config_get_u16(NVS_CONFIG_FACTORY_FT2_STARTUP_COOLING_MODE);
    cfg->startup_cooling_temp_c = nvs_config_get_float(NVS_CONFIG_FACTORY_FT2_STARTUP_COOLING_TEMP);
    cfg->freq_mhz = nvs_config_get_float(NVS_CONFIG_FACTORY_FT2_FREQ);
    cfg->voltage_mv = nvs_config_get_u16(NVS_CONFIG_FACTORY_FT2_VOLTAGE);
    cfg->voltage_tuning_enabled = nvs_config_get_bool(NVS_CONFIG_FACTORY_FT2_VOLTAGE_TUNING_ENABLED);
    cfg->power_min_w = nvs_config_get_float(NVS_CONFIG_FACTORY_FT2_POWER_MIN);
    cfg->power_max_w = nvs_config_get_float(NVS_CONFIG_FACTORY_FT2_POWER_MAX);
    cfg->ghs_min = nvs_config_get_float(NVS_CONFIG_FACTORY_FT2_GHS_MIN);
    cfg->ghs_max = nvs_config_get_float(NVS_CONFIG_FACTORY_FT2_GHS_MAX);
    cfg->error_percentage_min = nvs_config_get_float(NVS_CONFIG_FACTORY_FT2_ERROR_PERCENTAGE_MIN);
    cfg->error_percentage_max = nvs_config_get_float(NVS_CONFIG_FACTORY_FT2_ERROR_PERCENTAGE_MAX);
    cfg->error_percentage_delay_s = nvs_config_get_u16(NVS_CONFIG_FACTORY_FT2_ERROR_PERCENTAGE_DELAY);
    cfg->error_percentage_target_err_count = nvs_config_get_u16(NVS_CONFIG_FACTORY_FT2_ERROR_TARGET_COUNT);
    cfg->error_percentage_hashrate_min = nvs_config_get_float(NVS_CONFIG_FACTORY_FT2_ERROR_HASHRATE_MIN);
    cfg->power_target_err_count = nvs_config_get_u16(NVS_CONFIG_FACTORY_FT2_POWER_TARGET_COUNT);
    cfg->fan_rpm_min = nvs_config_get_u16(NVS_CONFIG_FACTORY_FT2_FAN_RPM_MIN);
    cfg->fan_rpm_max = nvs_config_get_u16(NVS_CONFIG_FACTORY_FT2_FAN_RPM_MAX);
    cfg->fan_target_err_count = nvs_config_get_u16(NVS_CONFIG_FACTORY_FT2_FAN_TARGET_COUNT);
    cfg->target_temp_c = nvs_config_get_u16(NVS_CONFIG_FACTORY_FT2_TARGET_TEMP);
    cfg->temp_target_err_count = nvs_config_get_u16(NVS_CONFIG_FACTORY_FT2_TEMP_TARGET_COUNT);
    cfg->temp_history_enabled = nvs_config_get_bool(NVS_CONFIG_FACTORY_FT2_TEMP_HISTORY_ENABLED);
    factory_settings_load_ft2_judge(&cfg->rise, &cfg->duration_min, &cfg->temp_history_interval_s);
    cfg->pwr_temp_history_enabled = nvs_config_get_bool(NVS_CONFIG_FACTORY_FT2_PWR_TEMP_HISTORY_ENABLED);
    cfg->retry_on_failure = nvs_config_get_bool(NVS_CONFIG_FACTORY_FT2_RETRY_ON_FAILURE);
    if (cfg->temp_history_interval_s < AGING_TEMP_HISTORY_INTERVAL_MIN_S) {
        cfg->temp_history_interval_s = AGING_TEMP_HISTORY_INTERVAL_MIN_S;
    }

    return ESP_OK;
}

bool factory_settings_validate_ft2(const FactoryFt2Config *cfg)
{
    if (cfg == NULL || (cfg->start_mode != FACTORY_FT2_START_MANUAL && cfg->start_mode != FACTORY_FT2_START_AUTO)) {
        return false;
    }
    if (cfg->duration_min == 0 || !isfinite(cfg->freq_mhz) || cfg->freq_mhz <= 0.0f || cfg->freq_mhz > UINT16_MAX ||
        cfg->startup_prepare_s < FACTORY_FT2_STARTUP_PREPARE_MIN_S ||
        cfg->startup_cooling_s < FACTORY_AGING_STARTUP_COOLING_MIN_S ||
        cfg->startup_cooling_s > FACTORY_AGING_STARTUP_COOLING_MAX_S ||
        cfg->startup_cooling_mode > FACTORY_AGING_STARTUP_COOLING_TIME_TEMP ||
        !isfinite(cfg->startup_cooling_temp_c) ||
        cfg->startup_cooling_temp_c < FACTORY_AGING_STARTUP_COOLING_TEMP_MIN_C ||
        cfg->startup_cooling_temp_c > FACTORY_AGING_STARTUP_COOLING_TEMP_MAX_C ||
        cfg->voltage_mv == 0 || cfg->voltage_mv > FACTORY_TEST_CORE_VOLTAGE_MAX_MV || !isfinite(cfg->power_min_w) ||
        !isfinite(cfg->power_max_w) || cfg->power_min_w < 0.0f || cfg->power_max_w <= cfg->power_min_w ||
        !isfinite(cfg->ghs_min) || !isfinite(cfg->ghs_max) || cfg->ghs_min < 0.0f ||
        cfg->ghs_max <= cfg->ghs_min || !isfinite(cfg->error_percentage_min) ||
        !isfinite(cfg->error_percentage_max) || cfg->error_percentage_min < 0.0f ||
        cfg->error_percentage_max < cfg->error_percentage_min || cfg->error_percentage_max > 1000.0f ||
        cfg->error_percentage_delay_s < FACTORY_FINAL_TEST_ERROR_PERCENTAGE_DELAY_MIN_S ||
        cfg->error_percentage_target_err_count == 0 || !isfinite(cfg->error_percentage_hashrate_min) ||
        cfg->error_percentage_hashrate_min < 0.0f || cfg->power_target_err_count == 0 ||
        cfg->fan_rpm_max < cfg->fan_rpm_min || cfg->fan_target_err_count == 0 ||
        cfg->target_temp_c > 80 || cfg->temp_target_err_count < 5 ||
        cfg->temp_history_interval_s < AGING_TEMP_HISTORY_INTERVAL_MIN_S ||
        cfg->temp_history_interval_s > AGING_TEMP_HISTORY_INTERVAL_MAX_S ||
        !ft2_rise_config_valid(&cfg->rise, (uint32_t)cfg->duration_min * 60U, cfg->temp_history_interval_s)) {
        return false;
    }
    return true;
}

esp_err_t factory_settings_save_ft2(const FactoryFt2Config *cfg)
{
    if (!factory_settings_validate_ft2(cfg)) {
        return ESP_ERR_INVALID_ARG;
    }
    nvs_config_set_u16(NVS_CONFIG_FACTORY_FT2_START_MODE, (uint16_t)cfg->start_mode);
    nvs_config_set_u16(NVS_CONFIG_FACTORY_FT2_STARTUP_PREPARE_S, cfg->startup_prepare_s);
    nvs_config_set_u16(NVS_CONFIG_FACTORY_FT2_STARTUP_COOLING_S, cfg->startup_cooling_s);
    nvs_config_set_u16(NVS_CONFIG_FACTORY_FT2_STARTUP_COOLING_MODE, cfg->startup_cooling_mode);
    nvs_config_set_float(NVS_CONFIG_FACTORY_FT2_STARTUP_COOLING_TEMP, cfg->startup_cooling_temp_c);
    nvs_config_set_float(NVS_CONFIG_FACTORY_FT2_FREQ, cfg->freq_mhz);
    nvs_config_set_u16(NVS_CONFIG_FACTORY_FT2_VOLTAGE, cfg->voltage_mv);
    nvs_config_set_bool(NVS_CONFIG_FACTORY_FT2_VOLTAGE_TUNING_ENABLED, cfg->voltage_tuning_enabled);
    nvs_config_set_float(NVS_CONFIG_FACTORY_FT2_POWER_MIN, cfg->power_min_w);
    nvs_config_set_float(NVS_CONFIG_FACTORY_FT2_POWER_MAX, cfg->power_max_w);
    nvs_config_set_float(NVS_CONFIG_FACTORY_FT2_GHS_MIN, cfg->ghs_min);
    nvs_config_set_float(NVS_CONFIG_FACTORY_FT2_GHS_MAX, cfg->ghs_max);
    nvs_config_set_float(NVS_CONFIG_FACTORY_FT2_ERROR_PERCENTAGE_MIN, cfg->error_percentage_min);
    nvs_config_set_float(NVS_CONFIG_FACTORY_FT2_ERROR_PERCENTAGE_MAX, cfg->error_percentage_max);
    nvs_config_set_u16(NVS_CONFIG_FACTORY_FT2_ERROR_PERCENTAGE_DELAY, cfg->error_percentage_delay_s);
    nvs_config_set_u16(NVS_CONFIG_FACTORY_FT2_ERROR_TARGET_COUNT, cfg->error_percentage_target_err_count);
    nvs_config_set_float(NVS_CONFIG_FACTORY_FT2_ERROR_HASHRATE_MIN, cfg->error_percentage_hashrate_min);
    nvs_config_set_u16(NVS_CONFIG_FACTORY_FT2_POWER_TARGET_COUNT, cfg->power_target_err_count);
    nvs_config_set_u16(NVS_CONFIG_FACTORY_FT2_FAN_RPM_MIN, cfg->fan_rpm_min);
    nvs_config_set_u16(NVS_CONFIG_FACTORY_FT2_FAN_RPM_MAX, cfg->fan_rpm_max);
    nvs_config_set_u16(NVS_CONFIG_FACTORY_FT2_FAN_TARGET_COUNT, cfg->fan_target_err_count);
    nvs_config_set_u16(NVS_CONFIG_FACTORY_FT2_TARGET_TEMP, cfg->target_temp_c);
    nvs_config_set_u16(NVS_CONFIG_FACTORY_FT2_TEMP_TARGET_COUNT, cfg->temp_target_err_count);
    nvs_config_set_bool(NVS_CONFIG_FACTORY_FT2_TEMP_HISTORY_ENABLED, cfg->temp_history_enabled);
    nvs_config_set_bool(NVS_CONFIG_FACTORY_FT2_PWR_TEMP_HISTORY_ENABLED, cfg->pwr_temp_history_enabled);
    nvs_config_set_bool(NVS_CONFIG_FACTORY_FT2_RETRY_ON_FAILURE, cfg->retry_on_failure);
    nvs_config_set_u16(NVS_CONFIG_FACTORY_FT2_TIME_MIN, cfg->duration_min);
    nvs_config_set_u16(NVS_CONFIG_FACTORY_FT2_TEMP_HISTORY_INTERVAL, cfg->temp_history_interval_s);
    factory_settings_save_ft2_judge(&cfg->rise, FT2_JUDGE_ALL);
    return ESP_OK;
}

esp_err_t factory_settings_load_ft2_result(FactoryFt2Result *result)
{
    char *message;
    if (result == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(result, 0, sizeof(*result));
    result->finished = nvs_config_get_bool(NVS_CONFIG_FACTORY_FT2_FINISHED);
    result->success = result->finished &&
                      nvs_config_get_bool(NVS_CONFIG_FACTORY_FT2_SUCCESS);
    uint64_t stored_error_code = nvs_config_get_u64(NVS_CONFIG_FACTORY_FT2_ERROR_CODE);
    result->error_code = stored_error_code <= UINT32_MAX ? (uint32_t)stored_error_code : 0;
    result->last_power_w = nvs_config_get_float(NVS_CONFIG_FACTORY_FT2_POWER);
    result->last_ghs = nvs_config_get_float(NVS_CONFIG_FACTORY_FT2_GHS);
    result->ambi_temp_init = nvs_config_get_float(NVS_CONFIG_FACTORY_FT2_AMBI_TEMP_INIT);
    result->ambi_temp_init_valid = nvs_config_get_bool(NVS_CONFIG_FACTORY_FT2_AMBI_TEMP_INIT_VALID);
    result->elapsed_s = (uint32_t)nvs_config_get_u64(NVS_CONFIG_FACTORY_FT2_ELAPSED);
    result->voltage_tuning_status = (uint32_t)nvs_config_get_u64(NVS_CONFIG_FACTORY_FT2_VT_STATUS);
    message = nvs_config_get_string(NVS_CONFIG_FACTORY_FT2_ERROR_MSG);
    if (message != NULL) {
        snprintf(result->error_msg, sizeof(result->error_msg), "%s", message);
        free(message);
    }
    if (result->finished) result->rise = factory_settings_get_ft2_rise_result();
    return ESP_OK;
}

esp_err_t factory_settings_save_ft2_result(const FactoryFt2Result *result)
{
    if (result == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
#define FT2_RESULT_SAVE(call) do { esp_err_t err = (call); if (err != ESP_OK) return err; } while (0)
    // Keep the persisted result incomplete until every payload field is durable.
    // Readers and AUTO startup must never consume a partially updated result.
    FT2_RESULT_SAVE(nvs_config_set_bool_sync(NVS_CONFIG_FACTORY_FT2_FINISHED, false));
    FT2_RESULT_SAVE(nvs_config_set_bool_sync(NVS_CONFIG_FACTORY_FT2_SUCCESS, result->success));
    FT2_RESULT_SAVE(nvs_config_set_u64_sync(NVS_CONFIG_FACTORY_FT2_ERROR_CODE, result->error_code));
    FT2_RESULT_SAVE(nvs_config_set_string_sync(NVS_CONFIG_FACTORY_FT2_ERROR_MSG, result->error_msg));
    FT2_RESULT_SAVE(nvs_config_set_float_sync(NVS_CONFIG_FACTORY_FT2_POWER, result->last_power_w));
    FT2_RESULT_SAVE(nvs_config_set_float_sync(NVS_CONFIG_FACTORY_FT2_GHS, result->last_ghs));
    FT2_RESULT_SAVE(nvs_config_set_bool_sync(NVS_CONFIG_FACTORY_FT2_AMBI_TEMP_INIT_VALID, false));
    FT2_RESULT_SAVE(nvs_config_set_float_sync(NVS_CONFIG_FACTORY_FT2_AMBI_TEMP_INIT, result->ambi_temp_init));
    FT2_RESULT_SAVE(nvs_config_set_bool_sync(NVS_CONFIG_FACTORY_FT2_AMBI_TEMP_INIT_VALID,
                       result->ambi_temp_init_valid && isfinite(result->ambi_temp_init)));
    FT2_RESULT_SAVE(nvs_config_set_u64_sync(NVS_CONFIG_FACTORY_FT2_ELAPSED, result->elapsed_s));
    FT2_RESULT_SAVE(nvs_config_set_u64_sync(NVS_CONFIG_FACTORY_FT2_VT_STATUS, result->voltage_tuning_status));
    FT2_RESULT_SAVE(factory_settings_store_ft2_rise_result(&result->rise));
    FT2_RESULT_SAVE(nvs_config_set_bool_sync(NVS_CONFIG_FACTORY_FT2_FINISHED, result->finished));
#undef FT2_RESULT_SAVE
    return ESP_OK;
}

esp_err_t factory_settings_reset_ft2_result(void)
{
    FactoryFt2Result result = {0};
    return factory_settings_save_ft2_result(&result);
}

esp_err_t factory_settings_reset_ft2_result_async(void)
{
    nvs_config_set_bool(NVS_CONFIG_FACTORY_FT2_FINISHED, false);
    nvs_config_set_bool(NVS_CONFIG_FACTORY_FT2_SUCCESS, false);
    nvs_config_set_u64(NVS_CONFIG_FACTORY_FT2_ERROR_CODE, 0);
    nvs_config_set_string(NVS_CONFIG_FACTORY_FT2_ERROR_MSG, "");
    nvs_config_set_float(NVS_CONFIG_FACTORY_FT2_POWER, 0.0f);
    nvs_config_set_float(NVS_CONFIG_FACTORY_FT2_GHS, 0.0f);
    nvs_config_set_u64(NVS_CONFIG_FACTORY_FT2_ELAPSED, 0);
    nvs_config_set_u64(NVS_CONFIG_FACTORY_FT2_VT_STATUS, 0);
    nvs_config_set_bool(NVS_CONFIG_FACTORY_FT2_AMBI_TEMP_INIT_VALID, false);
    nvs_config_set_float(NVS_CONFIG_FACTORY_FT2_AMBI_TEMP_INIT, 0);
    return ESP_OK;
}

esp_err_t factory_settings_load_device_operating(DeviceOperatingConfig *cfg)
{
    if (cfg == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    memset(cfg, 0, sizeof(*cfg));
    cfg->asic_frequency_mhz = nvs_config_get_float(NVS_CONFIG_ASIC_FREQUENCY);
    cfg->asic_voltage_mv = nvs_config_get_u16(NVS_CONFIG_ASIC_VOLTAGE);
    cfg->temp_target_c = nvs_config_get_u16(NVS_CONFIG_TEMP_TARGET);

    return ESP_OK;
}

static esp_err_t save_device_operating_point_on_worker(void *context)
{
    const DeviceOperatingConfig *cfg = context;
    const NvsSettingWrite writes[] = {
        {NVS_CONFIG_ASIC_FREQUENCY, {.f = cfg->asic_frequency_mhz}},
        {NVS_CONFIG_ASIC_VOLTAGE, {.u16 = cfg->asic_voltage_mv}},
    };
    const bool changed = voltage_tuning_config_get(VT_CONFIG_NORMAL).frequency != cfg->asic_frequency_mhz;
    return voltage_tuning_config_write_group(VT_CONFIG_NORMAL, writes, sizeof(writes) / sizeof(writes[0]),
                                             changed ? cfg->asic_frequency_mhz : 0);
}

esp_err_t factory_settings_save_device_frequency_voltage(const DeviceOperatingConfig *cfg)
{
    if (cfg == NULL) return ESP_ERR_INVALID_ARG;
    DeviceOperatingConfig copy = *cfg;
    return nvs_config_run_sync(save_device_operating_point_on_worker, &copy);
}
