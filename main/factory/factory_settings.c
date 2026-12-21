#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "factory/factory_settings.h"
#include "nvs_config.h"

#define FACTORY_SKIP_ITEM_SCREEN "SCREEN"
#define FACTORY_SKIP_ITEM_FAN    "FAN"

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

    cfg->fan_min_rpm = nvs_config_get_u16(NVS_CONFIG_FACTORY_PT_FAN_SPEED_MIN);
    cfg->fan_max_rpm = nvs_config_get_u16(NVS_CONFIG_FACTORY_PT_FAN_SPEED_MAX);
    cfg->power_min_w = nvs_config_get_u16(NVS_CONFIG_FACTORY_PT_POWER_MIN);
    cfg->power_max_w = nvs_config_get_u16(NVS_CONFIG_FACTORY_PT_POWER_MAX);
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

esp_err_t factory_settings_save_pt(const FactoryPtConfig *cfg)
{
    if (cfg == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    nvs_config_set_u16(NVS_CONFIG_FACTORY_PT_FAN_SPEED_MIN, cfg->fan_min_rpm);
    nvs_config_set_u16(NVS_CONFIG_FACTORY_PT_FAN_SPEED_MAX, cfg->fan_max_rpm);
    nvs_config_set_u16(NVS_CONFIG_FACTORY_PT_POWER_MIN, cfg->power_min_w);
    nvs_config_set_u16(NVS_CONFIG_FACTORY_PT_POWER_MAX, cfg->power_max_w);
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

    if (cfg->fan_min_rpm <= 100) {
        return false;
    }

    if (cfg->fan_max_rpm <= cfg->fan_min_rpm) {
        return false;
    }

    if (cfg->power_max_w < cfg->power_min_w) {
        return false;
    }

    return true;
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
    cfg->freq_mhz = nvs_config_get_float(NVS_CONFIG_FACTORY_FINAL_TEST_FREQ);
    cfg->voltage_mv = nvs_config_get_u16(NVS_CONFIG_FACTORY_FINAL_TEST_VOLTAGE);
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
    cfg->pool_detect_timeout_s = nvs_config_get_u16(NVS_CONFIG_FACTORY_FINAL_TEST_POOL_DETECT_TIMEOUT);
    if (cfg->pool_detect_timeout_s == 0) {
        cfg->pool_detect_timeout_s = FACTORY_FINAL_TEST_POOL_DETECT_TIMEOUT_DEFAULT_S;
    }
    cfg->target_temp_c = nvs_config_get_u16(NVS_CONFIG_FACTORY_FINAL_TEST_TARGET_TEMP);
    cfg->temp_target_err_count = nvs_config_get_u16(NVS_CONFIG_FACTORY_FINAL_TEST_TEMP_TARGET_ERR_COUNT);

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
    nvs_config_set_float(NVS_CONFIG_FACTORY_FINAL_TEST_FREQ, cfg->freq_mhz);
    nvs_config_set_u16(NVS_CONFIG_FACTORY_FINAL_TEST_VOLTAGE, cfg->voltage_mv);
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
    nvs_config_set_u16(NVS_CONFIG_FACTORY_FINAL_TEST_POOL_DETECT_TIMEOUT, cfg->pool_detect_timeout_s);
    nvs_config_set_u16(NVS_CONFIG_FACTORY_FINAL_TEST_TARGET_TEMP, cfg->target_temp_c);
    nvs_config_set_u16(NVS_CONFIG_FACTORY_FINAL_TEST_TEMP_TARGET_ERR_COUNT, cfg->temp_target_err_count);

    return ESP_OK;
}

bool factory_settings_validate_final(const FinalTestConfig *cfg)
{
    if (cfg == NULL) {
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

    if (cfg->error_percentage_target_err_count == 0 || cfg->power_target_err_count == 0) {
        return false;
    }

    if (!isfinite(cfg->error_percentage_hashrate_min) || cfg->error_percentage_hashrate_min < 0.0f) {
        return false;
    }

    if (cfg->pool_detect_timeout_s == 0) {
        return false;
    }

    if (cfg->target_temp_c == 0 || cfg->target_temp_c >= 75) {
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
    result->last_power_w = nvs_config_get_float(NVS_CONFIG_FACTORY_FINAL_TEST_POWER);
    result->last_ghs = nvs_config_get_float(NVS_CONFIG_FACTORY_FINAL_TEST_GHS);

    return ESP_OK;
}

esp_err_t factory_settings_save_final_result(const FinalTestResult *result)
{
    if (result == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    nvs_config_set_float(NVS_CONFIG_FACTORY_FINAL_TEST_POWER, result->last_power_w);
    nvs_config_set_float(NVS_CONFIG_FACTORY_FINAL_TEST_GHS, result->last_ghs);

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

esp_err_t factory_settings_save_device_frequency_voltage(const DeviceOperatingConfig *cfg)
{
    if (cfg == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    nvs_config_set_float(NVS_CONFIG_ASIC_FREQUENCY, cfg->asic_frequency_mhz);
    nvs_config_set_u16(NVS_CONFIG_ASIC_VOLTAGE, cfg->asic_voltage_mv);

    return ESP_OK;
}
