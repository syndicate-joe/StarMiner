#ifndef FACTORY_SETTINGS_H_
#define FACTORY_SETTINGS_H_

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define FACTORY_SETTINGS_FAN_CURVE_CSV_MAX_LEN 64
#define FACTORY_FINAL_TEST_ERROR_PERCENTAGE_DELAY_DEFAULT_S 120U
#define FACTORY_FINAL_TEST_ERROR_PERCENTAGE_DELAY_MIN_S 60U
#define FACTORY_FINAL_TEST_POOL_DETECT_TIMEOUT_DEFAULT_S 60U
#define FACTORY_FINAL_TEST_TARGET_ERR_COUNT_DEFAULT 15U

typedef struct {
    bool skip_screen;
    bool skip_fan;
} FactorySkipConfig;

typedef struct {
    uint16_t fan_min_rpm;
    uint16_t fan_max_rpm;
    uint16_t power_min_w;
    uint16_t power_max_w;
    char fan_curve_csv[FACTORY_SETTINGS_FAN_CURVE_CSV_MAX_LEN];
    char fan_curve_min_csv[FACTORY_SETTINGS_FAN_CURVE_CSV_MAX_LEN];
    char fan_curve_max_csv[FACTORY_SETTINGS_FAN_CURVE_CSV_MAX_LEN];
    char fan_curve_duty_csv[FACTORY_SETTINGS_FAN_CURVE_CSV_MAX_LEN];
    bool multi_fan;
} FactoryPtConfig;

typedef struct {
    bool enabled;
    bool auto_clear;
    uint16_t duration_min;
    float freq_mhz;
    uint16_t voltage_mv;
    float power_min_w;
    float power_max_w;
    float ghs_min;
    float ghs_max;
    float error_percentage_min;
    float error_percentage_max;
    uint16_t error_percentage_delay_s;
    uint16_t error_percentage_target_err_count;
    float error_percentage_hashrate_min;
    uint16_t power_target_err_count;
    uint16_t pool_detect_timeout_s;
    uint16_t target_temp_c;
    uint16_t temp_target_err_count;
} FinalTestConfig;

typedef struct {
    float last_power_w;
    float last_ghs;
} FinalTestResult;

typedef struct {
    float asic_frequency_mhz;
    uint16_t asic_voltage_mv;
    uint16_t temp_target_c;
} DeviceOperatingConfig;

esp_err_t factory_settings_load_skip(FactorySkipConfig *cfg);
esp_err_t factory_settings_save_skip(const FactorySkipConfig *cfg);

esp_err_t factory_settings_load_pt(FactoryPtConfig *cfg);
esp_err_t factory_settings_save_pt(const FactoryPtConfig *cfg);
bool factory_settings_validate_pt(const FactoryPtConfig *cfg);

esp_err_t factory_settings_load_final(FinalTestConfig *cfg);
esp_err_t factory_settings_save_final(const FinalTestConfig *cfg);
bool factory_settings_validate_final(const FinalTestConfig *cfg);

esp_err_t factory_settings_load_final_result(FinalTestResult *result);
esp_err_t factory_settings_save_final_result(const FinalTestResult *result);

esp_err_t factory_settings_load_device_operating(DeviceOperatingConfig *cfg);
esp_err_t factory_settings_save_device_frequency_voltage(const DeviceOperatingConfig *cfg);

#ifdef __cplusplus
}
#endif

#endif
