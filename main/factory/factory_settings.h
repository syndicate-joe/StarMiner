#ifndef FACTORY_SETTINGS_H_
#define FACTORY_SETTINGS_H_

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"
#include "factory/ft2_temperature_judge.h"

#ifdef __cplusplus
extern "C" {
#endif

#define FACTORY_SETTINGS_FAN_CURVE_CSV_MAX_LEN 64
#define FACTORY_FINAL_TEST_ERROR_PERCENTAGE_DELAY_DEFAULT_S 120U
#define FACTORY_FINAL_TEST_ERROR_PERCENTAGE_DELAY_MIN_S 60U
#define FACTORY_FINAL_TEST_POOL_DETECT_TIMEOUT_DEFAULT_S 60U
#define FACTORY_FINAL_TEST_WIFI_DISCONNECT_TIMEOUT_DEFAULT_S 60U
#define FACTORY_FINAL_TEST_TARGET_ERR_COUNT_DEFAULT 15U
#define FACTORY_AGING_DEFAULT_DURATION_MIN 10U
#define FACTORY_AGING_DEFAULT_FREQUENCY_MHZ 525.0f
#define FACTORY_AGING_DEFAULT_VOLTAGE_MV 1150U
#define FACTORY_AGING_DEFAULT_POWER_MIN_W 10.0f
#define FACTORY_AGING_DEFAULT_POWER_MAX_W 30.0f
#define FACTORY_AGING_DEFAULT_FAN_RPM_MIN 0U
#define FACTORY_AGING_DEFAULT_FAN_RPM_MAX 65535U
#define FACTORY_AGING_DEFAULT_GHS_MIN 900.0f
#define FACTORY_AGING_DEFAULT_GHS_MAX 9999.0f
#define FACTORY_AGING_DEFAULT_ERROR_PERCENTAGE_MIN 0.0f
#define FACTORY_AGING_DEFAULT_ERROR_PERCENTAGE_MAX 100.0f
#define FACTORY_FT2_DEFAULT_ERROR_HASHRATE_MIN 1.0f
/* Temporary core voltage limit for the factory test build. */
#define FACTORY_TEST_CORE_VOLTAGE_MAX_MV 1450
#define FACTORY_FT2_STARTUP_PREPARE_MIN_S 60U
#define FACTORY_AGING_STARTUP_COOLING_DEFAULT_S 60U
#define FACTORY_AGING_STARTUP_COOLING_MIN_S 1U
#define FACTORY_AGING_STARTUP_COOLING_MAX_S 600U
#define FACTORY_AGING_STARTUP_COOLING_TIME_ONLY 0U
#define FACTORY_AGING_STARTUP_COOLING_TIME_TEMP 1U
#define FACTORY_AGING_STARTUP_COOLING_TEMP_DEFAULT_C 30.0f
#define FACTORY_AGING_STARTUP_COOLING_TEMP_MIN_C 0.0f
#define FACTORY_AGING_STARTUP_COOLING_TEMP_MAX_C 80.0f
#define FACTORY_PT_DEFAULT_TEMP_MAX_C 75U
#define FACTORY_PT_DEFAULT_HASHRATE_MIN_PERCENT 85U
#define FACTORY_PT_HASHRATE_PERCENT_MIN 1U
#define FACTORY_PT_HASHRATE_PERCENT_MAX 100U
#define FACTORY_PT_LEAKAGE_MAX_VOLTAGE_MV FACTORY_TEST_CORE_VOLTAGE_MAX_MV
#define FACTORY_PT_LEAKAGE_MIN_SETTLE_MS 1000U
#define FACTORY_PT_LEAKAGE_DEFAULT_VOLTAGE_MV 1150U
#define FACTORY_PT_LEAKAGE_DEFAULT_SETTLE_MS 2000U
#define FACTORY_PT_LEAKAGE_DEFAULT (((uint64_t)FACTORY_PT_LEAKAGE_DEFAULT_SETTLE_MS << 48) | \
                                    ((uint64_t)UINT16_MAX << 32) | FACTORY_PT_LEAKAGE_DEFAULT_VOLTAGE_MV)

typedef struct {
    bool skip_screen;
    bool skip_fan;
} FactorySkipConfig;

typedef struct {
    float freq_mhz;
    uint16_t voltage_mv;
    uint16_t fan_min_rpm;
    uint16_t fan_max_rpm;
    uint16_t power_min_w;
    uint16_t power_max_w;
    uint16_t temp_max_c;
    uint16_t hashrate_min_percent;
    uint16_t leakage_voltage_mv;
    uint16_t leakage_settle_ms;
    int32_t leakage_min_ma;
    int32_t leakage_max_ma;
    char fan_curve_csv[FACTORY_SETTINGS_FAN_CURVE_CSV_MAX_LEN];
    char fan_curve_min_csv[FACTORY_SETTINGS_FAN_CURVE_CSV_MAX_LEN];
    char fan_curve_max_csv[FACTORY_SETTINGS_FAN_CURVE_CSV_MAX_LEN];
    char fan_curve_duty_csv[FACTORY_SETTINGS_FAN_CURVE_CSV_MAX_LEN];
    bool multi_fan;
} FactoryPtConfig;

enum {
    PT_CHECK_RESET_MV = 1U << 0,
    PT_CHECK_RESET_MIN = 1U << 1,
    PT_CHECK_RESET_MAX = 1U << 2,
    PT_CHECK_RESET_SETTLE = 1U << 3,
    PT_CHECK_HASHRATE_MIN = 1U << 4,
    PT_CHECK_ALL = (1U << 5) - 1,
};

typedef struct {
    bool enabled;
    bool auto_clear;
    bool voltage_tuning_enabled;
    uint16_t duration_min;
    uint16_t startup_cooling_s;
    uint16_t startup_cooling_mode;
    float startup_cooling_temp_c;
    float freq_mhz;
    uint16_t voltage_mv;
    float power_min_w;
    float power_max_w;
    uint16_t fan_rpm_min;
    uint16_t fan_rpm_max;
    uint16_t fan_target_err_count;
    float ghs_min;
    float ghs_max;
    float error_percentage_min;
    float error_percentage_max;
    uint16_t error_percentage_delay_s;
    uint16_t error_percentage_target_err_count;
    float error_percentage_hashrate_min;
    uint16_t power_target_err_count;
    uint16_t pool_detect_timeout_s;
    uint16_t wifi_disconnect_timeout_s;
    uint16_t target_temp_c;
    uint16_t temp_target_err_count;
    bool temp_history_enabled;
    uint16_t temp_history_interval_s;
} FinalTestConfig;

typedef enum {
    FINAL_TEST_FAN_MODE_UNKNOWN = 0,
    FINAL_TEST_FAN_MODE_MANUAL,
    FINAL_TEST_FAN_MODE_AUTO,
} FinalTestFanMode;

typedef struct {
    bool finished;
    bool success;
    float last_power_w;
    float last_ghs;
    float ambi_temp_init;
    bool ambi_temp_init_valid;
    uint32_t voltage_tuning_status;
    FinalTestFanMode fan_mode;
} FinalTestResult;

typedef enum {
    FACTORY_FT2_START_MANUAL = 0,
    FACTORY_FT2_START_AUTO = 1,
} FactoryFt2StartMode;


typedef struct {
    FactoryFt2StartMode start_mode;
    bool voltage_tuning_enabled;
    uint16_t duration_min;
    uint16_t startup_prepare_s;
    uint16_t startup_cooling_s;
    uint16_t startup_cooling_mode;
    float startup_cooling_temp_c;
    float freq_mhz;
    uint16_t voltage_mv;
    float power_min_w;
    float power_max_w;
    uint16_t fan_rpm_min;
    uint16_t fan_rpm_max;
    uint16_t fan_target_err_count;
    float ghs_min;
    float ghs_max;
    float error_percentage_min;
    float error_percentage_max;
    uint16_t error_percentage_delay_s;
    uint16_t error_percentage_target_err_count;
    float error_percentage_hashrate_min;
    uint16_t power_target_err_count;
    uint16_t target_temp_c;
    uint16_t temp_target_err_count;
    bool temp_history_enabled;
    uint16_t temp_history_interval_s;
    bool pwr_temp_history_enabled;
    bool retry_on_failure;
    Ft2RiseConfig rise;
} FactoryFt2Config;

#define FACTORY_FT2_ERROR_MSG_MAX_LEN 384

typedef struct {
    bool finished;
    bool success;
    uint32_t error_code;
    char error_msg[FACTORY_FT2_ERROR_MSG_MAX_LEN];
    float last_power_w;
    float last_ghs;
    float ambi_temp_init;
    bool ambi_temp_init_valid;
    uint32_t elapsed_s;
    uint32_t voltage_tuning_status;
    Ft2RiseResult rise;
} FactoryFt2Result;

typedef struct {
    float asic_frequency_mhz;
    uint16_t asic_voltage_mv;
    uint16_t temp_target_c;
} DeviceOperatingConfig;

esp_err_t factory_settings_load_skip(FactorySkipConfig *cfg);
esp_err_t factory_settings_save_skip(const FactorySkipConfig *cfg);

esp_err_t factory_settings_load_pt(FactoryPtConfig *cfg);
esp_err_t factory_settings_save_pt(const FactoryPtConfig *cfg);
esp_err_t factory_settings_save_pt_checks(const FactoryPtConfig *cfg, unsigned fields);
bool factory_settings_validate_pt(const FactoryPtConfig *cfg);

esp_err_t factory_settings_load_final(FinalTestConfig *cfg);
esp_err_t factory_settings_save_final(const FinalTestConfig *cfg);
bool factory_settings_validate_final(const FinalTestConfig *cfg);

esp_err_t factory_settings_load_final_result(FinalTestResult *result);
esp_err_t factory_settings_save_final_result(const FinalTestResult *result);
esp_err_t factory_settings_reset_final_result(void);
// Explicit FT/FT2 clear also forgets their shared voltage tuning memory.
esp_err_t factory_settings_clear_aging_result(bool offline);
esp_err_t factory_settings_set_final_status(bool finished, bool success, uint32_t voltage_tuning_status,
                                           FinalTestFanMode fan_mode);
esp_err_t factory_settings_reset_pt_result(void);
esp_err_t factory_settings_set_pt_result(bool finished, bool success);

esp_err_t factory_settings_migrate_config(void);
void factory_settings_load_ft2_judge(Ft2RiseConfig *cfg, uint16_t *duration_min, uint16_t *interval_s);
enum {
    FT2_JUDGE_MODE, FT2_RISE_START, FT2_RISE_END, FT2_FIRST_LIMIT,
    FT2_JUDGE_FIELD_COUNT = FT2_FIRST_LIMIT + FT2_RISE_COUNT,
    FT2_JUDGE_ALL = (1U << FT2_JUDGE_FIELD_COUNT) - 1,
};
void factory_settings_save_ft2_judge(const Ft2RiseConfig *cfg, unsigned fields);
esp_err_t factory_settings_load_ft2(FactoryFt2Config *cfg);
esp_err_t factory_settings_save_ft2(const FactoryFt2Config *cfg);
bool factory_settings_validate_ft2(const FactoryFt2Config *cfg);
esp_err_t factory_settings_load_ft2_result(FactoryFt2Result *result);
esp_err_t factory_settings_save_ft2_result(const FactoryFt2Result *result);
esp_err_t factory_settings_reset_ft2_result(void);
esp_err_t factory_settings_reset_ft2_result_async(void);

esp_err_t factory_settings_load_device_operating(DeviceOperatingConfig *cfg);
esp_err_t factory_settings_save_device_frequency_voltage(const DeviceOperatingConfig *cfg);

#ifdef __cplusplus
}
#endif

#endif
