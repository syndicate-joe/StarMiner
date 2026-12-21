#include <stdlib.h>
#include <string.h>
#include <limits.h>
#include <math.h>

#include "voltage_tuning_config.h"
#include "cJSON.h"

#include "esp_log.h"
#include "driver/gpio.h"

#include "nvs_config.h"
#include "self_test/errcode.h"
#include "self_test/factory_protocol.h"
#include "self_test/self_test.h"
#include "factory/factory_command_control.h"
#include "factory/factory_config_update.h"
#include "factory/factory_command_query.h"
#include "factory/factory_command_utils.h"
#include "factory/factory_self_test_support.h"
#include "factory/factory_session.h"
#include "factory/factory_settings.h"
#include "factory/aging_temperature_history.h"
#include "sn_efuse.h"
#include "thermal.h"
#include "vcore.h"
#include "asic_reset.h"

static const char *TAG = "factory_control";
static TaskHandle_t s_factory_fan_calibration_task = NULL;

typedef struct {
    uint32_t initial_settle_delay_ms;
    uint32_t settle_delay_ms;
    uint32_t sample_interval_ms;
    uint32_t sample_count;
    size_t duty_point_count;
    uint8_t duty_points[FACTORY_FAN_CALIBRATION_POINT_COUNT];
} factory_fan_calibration_task_args_t;

static bool factory_is_sn_input_button_pressed(void)
{
    gpio_config_t io_conf = {
        .pin_bit_mask = (1ULL << CONFIG_GPIO_BUTTON_BOOT),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .pull_down_en = GPIO_PULLDOWN_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    gpio_config(&io_conf);
    return gpio_get_level(CONFIG_GPIO_BUTTON_BOOT) == 0;
}

static bool factory_json_number_in_range(cJSON *item, double min, double max)
{
    return item == NULL || (cJSON_IsNumber(item) && isfinite(item->valuedouble) &&
                            item->valuedouble >= min && item->valuedouble <= max);
}

static bool factory_json_integer_in_range(cJSON *item, double min, double max)
{
    return factory_json_number_in_range(item, min, max) &&
           (item == NULL || trunc(item->valuedouble) == item->valuedouble);
}

typedef enum {
    FACTORY_CONFIG_FIELD_ABSENT,
    FACTORY_CONFIG_FIELD_VALID,
    FACTORY_CONFIG_FIELD_INVALID,
} factory_config_field_state_t;

static factory_config_field_state_t factory_parse_config_number(cJSON *param,
                                                                 const char *name,
                                                                 double min,
                                                                 double max,
                                                                 bool integer,
                                                                 double *value)
{
    cJSON *item = cJSON_GetObjectItem(param, name);
    if (item == NULL) {
        return FACTORY_CONFIG_FIELD_ABSENT;
    }

    bool valid = integer ? factory_json_integer_in_range(item, min, max)
                         : factory_json_number_in_range(item, min, max);
    if (!valid) {
        ESP_LOGW(TAG, "Ignoring invalid config field: %s", name);
        return FACTORY_CONFIG_FIELD_INVALID;
    }

    *value = item->valuedouble;
    return FACTORY_CONFIG_FIELD_VALID;
}

static size_t factory_update_pid_config(cJSON *param)
{
    size_t accepted = 0;
    double value = 0.0;
    cJSON *item = cJSON_GetObjectItem(param, "pid_autofanspeed");

    if (item != NULL) {
        if (cJSON_IsBool(item)) {
            nvs_config_set_bool(NVS_CONFIG_AUTO_FAN_SPEED, cJSON_IsTrue(item));
            accepted++;
        } else {
            ESP_LOGW(TAG, "Ignoring invalid config field: pid_autofanspeed");
        }
    }

    if (factory_parse_config_number(param, "pid_temptarget", 35, 66, true, &value) ==
        FACTORY_CONFIG_FIELD_VALID) {
        nvs_config_set_u16(NVS_CONFIG_TEMP_TARGET, (uint16_t)value);
        accepted++;
    }
    if (factory_parse_config_number(param, "pid_manualFanSpeed", 0, 100, true, &value) ==
        FACTORY_CONFIG_FIELD_VALID) {
        nvs_config_set_u16(NVS_CONFIG_MANUAL_FAN_SPEED, (uint16_t)value);
        accepted++;
    }

    return accepted;
}

static size_t factory_update_float_pair(cJSON *param,
                                        const char *min_name,
                                        NvsConfigKey min_key,
                                        double field_min,
                                        double field_max,
                                        const char *max_name,
                                        NvsConfigKey max_key,
                                        bool allow_equal)
{
    double min_value = nvs_config_get_float(min_key);
    double max_value = nvs_config_get_float(max_key);
    double parsed_min = 0.0;
    double parsed_max = 0.0;
    factory_config_field_state_t min_state =
        factory_parse_config_number(param, min_name, field_min, field_max, false, &parsed_min);
    factory_config_field_state_t max_state =
        factory_parse_config_number(param, max_name, field_min, field_max, false, &parsed_max);

    if (min_state == FACTORY_CONFIG_FIELD_VALID) {
        min_value = parsed_min;
    }
    if (max_state == FACTORY_CONFIG_FIELD_VALID) {
        max_value = parsed_max;
    }

    bool pair_valid = allow_equal ? max_value >= min_value : max_value > min_value;
    if (!pair_valid) {
        if (min_state == FACTORY_CONFIG_FIELD_VALID || max_state == FACTORY_CONFIG_FIELD_VALID) {
            ESP_LOGW(TAG,
                     "Ignoring invalid config range: %s=%.2f %s=%.2f",
                     min_name,
                     min_value,
                     max_name,
                     max_value);
        }
        return 0;
    }

    size_t accepted = 0;
    if (min_state == FACTORY_CONFIG_FIELD_VALID) {
        nvs_config_set_float(min_key, (float)min_value);
        accepted++;
    }
    if (max_state == FACTORY_CONFIG_FIELD_VALID) {
        nvs_config_set_float(max_key, (float)max_value);
        accepted++;
    }
    return accepted;
}

static size_t factory_update_u16_pair(cJSON *param,
                                      const char *min_name,
                                      NvsConfigKey min_key,
                                      const char *max_name,
                                      NvsConfigKey max_key)
{
    uint16_t min_value = nvs_config_get_u16(min_key);
    uint16_t max_value = nvs_config_get_u16(max_key);
    double parsed_min = 0.0;
    double parsed_max = 0.0;
    factory_config_field_state_t min_state =
        factory_parse_config_number(param, min_name, 0, UINT16_MAX, true, &parsed_min);
    factory_config_field_state_t max_state =
        factory_parse_config_number(param, max_name, 0, UINT16_MAX, true, &parsed_max);

    if (min_state == FACTORY_CONFIG_FIELD_VALID) {
        min_value = (uint16_t)parsed_min;
    }
    if (max_state == FACTORY_CONFIG_FIELD_VALID) {
        max_value = (uint16_t)parsed_max;
    }

    if (max_value < min_value) {
        if (min_state == FACTORY_CONFIG_FIELD_VALID || max_state == FACTORY_CONFIG_FIELD_VALID) {
            ESP_LOGW(TAG,
                     "Ignoring invalid config range: %s=%u %s=%u",
                     min_name,
                     (unsigned)min_value,
                     max_name,
                     (unsigned)max_value);
        }
        return 0;
    }

    size_t accepted = 0;
    if (min_state == FACTORY_CONFIG_FIELD_VALID) {
        nvs_config_set_u16(min_key, min_value);
        accepted++;
    }
    if (max_state == FACTORY_CONFIG_FIELD_VALID) {
        nvs_config_set_u16(max_key, max_value);
        accepted++;
    }
    return accepted;
}

static void factory_cmd_config_ft2_set(uint32_t tick, const char *cmd, cJSON *root)
{
    cJSON *param = cJSON_GetObjectItem(root, "param");

    if (!cJSON_IsObject(param)) {
        factory_send_cmd_response(tick, cmd, false, ERR_INVALID_PARAM, NULL);
        return;
    }

    size_t accepted = factory_apply_ft2_config_json(param, NULL, NULL);

    ESP_LOGI(TAG, "FT2 config accepted fields=%u", (unsigned)accepted);
    vTaskDelay(20 / portTICK_PERIOD_MS);

    factory_send_cmd_response(tick, cmd, true, ERR_OK, NULL);
}

static void factory_cmd_config_ft_set(uint32_t tick, const char *cmd, cJSON *root)
{
    cJSON *param = cJSON_GetObjectItem(root, "param");
    cJSON *item;
    double value = 0.0;
    size_t accepted = 0;

    if (!cJSON_IsObject(param)) {
        factory_send_cmd_response(tick, cmd, false, ERR_INVALID_PARAM, NULL);
        return;
    }

#define FT_SET_FLOAT(name, key, min_value, max_value) do { \
        factory_config_field_state_t field_state = \
            factory_parse_config_number(param, (name), (min_value), (max_value), false, &value); \
        if (field_state == FACTORY_CONFIG_FIELD_VALID) { \
            nvs_config_set_float((key), (float)value); \
            accepted++; \
        } \
    } while (0)

#define FT_SET_U16(name, key, min_value, max_value) do { \
        factory_config_field_state_t field_state = \
            factory_parse_config_number(param, (name), (min_value), (max_value), true, &value); \
        if (field_state == FACTORY_CONFIG_FIELD_VALID) { \
            nvs_config_set_u16((key), (uint16_t)value); \
            accepted++; \
        } \
    } while (0)

    FT_SET_U16("time", NVS_CONFIG_FACTORY_FINAL_TEST_TIME_MIN, 1, UINT16_MAX);
    FT_SET_U16("vtEvalSec", NVS_CONFIG_FACTORY_FINAL_TEST_VOLTAGE_TUNING_EVAL_S,
               VOLTAGE_TUNING_EVAL_AGING_MIN_S, VOLTAGE_TUNING_EVAL_MAX_S);
    FT_SET_U16("startup_cooling_s", NVS_CONFIG_FACTORY_FINAL_TEST_STARTUP_COOLING_S,
               FACTORY_AGING_STARTUP_COOLING_MIN_S, FACTORY_AGING_STARTUP_COOLING_MAX_S);
    FT_SET_U16("startup_cooling_mode", NVS_CONFIG_FACTORY_FINAL_TEST_STARTUP_COOLING_MODE,
               FACTORY_AGING_STARTUP_COOLING_TIME_ONLY, FACTORY_AGING_STARTUP_COOLING_TIME_TEMP);
    FT_SET_FLOAT("startup_cooling_temp_c", NVS_CONFIG_FACTORY_FINAL_TEST_STARTUP_COOLING_TEMP,
                 FACTORY_AGING_STARTUP_COOLING_TEMP_MIN_C, FACTORY_AGING_STARTUP_COOLING_TEMP_MAX_C);
    FT_SET_U16("errorPercentage_delay", NVS_CONFIG_FACTORY_FINAL_TEST_ERROR_PERCENTAGE_DELAY,
               FACTORY_FINAL_TEST_ERROR_PERCENTAGE_DELAY_MIN_S, UINT16_MAX);
    FT_SET_U16("error_percentage_target_err_count",
               NVS_CONFIG_FACTORY_FINAL_TEST_ERROR_PERCENTAGE_TARGET_ERR_COUNT,
               1,
               UINT16_MAX);
    FT_SET_FLOAT("error_percentage_hashrate_min",
                 NVS_CONFIG_FACTORY_FINAL_TEST_ERROR_PERCENTAGE_HASHRATE_MIN,
                 0,
                 100000);
    FT_SET_U16("power_target_err_count", NVS_CONFIG_FACTORY_FINAL_TEST_POWER_TARGET_ERR_COUNT,
               1, UINT16_MAX);
    FT_SET_U16("fan_target_err_count", NVS_CONFIG_FACTORY_FINAL_TEST_FAN_TARGET_ERR_COUNT,
               1, UINT16_MAX);
    FT_SET_U16("pool_detect_timeout", NVS_CONFIG_FACTORY_FINAL_TEST_POOL_DETECT_TIMEOUT,
               1, UINT16_MAX);
    FT_SET_U16("wifi_disconnect_timeout", NVS_CONFIG_FACTORY_FINAL_TEST_WIFI_DISCONNECT_TIMEOUT,
               1, UINT16_MAX);
    FT_SET_U16("target_temp", NVS_CONFIG_FACTORY_FINAL_TEST_TARGET_TEMP, 0, 80);
    FT_SET_U16("temp_target_err_count", NVS_CONFIG_FACTORY_FINAL_TEST_TEMP_TARGET_ERR_COUNT,
               5, UINT16_MAX);
    FT_SET_U16("temp_history_interval_s", NVS_CONFIG_FACTORY_FINAL_TEST_TEMP_HISTORY_INTERVAL,
               AGING_TEMP_HISTORY_INTERVAL_MIN_S, AGING_TEMP_HISTORY_INTERVAL_MAX_S);

    VoltageTuningConfig tuning;
    accepted += voltage_tuning_config_apply_aging(factory_session_get_global_state(), VT_CONFIG_FT, param,
                                                  &tuning, NULL, NULL);

    item = cJSON_GetObjectItem(param, "temp_history_enabled");
    if (item != NULL && cJSON_IsBool(item)) {
        nvs_config_set_bool(NVS_CONFIG_FACTORY_FINAL_TEST_TEMP_HISTORY_ENABLED, cJSON_IsTrue(item));
        accepted++;
    }

#undef FT_SET_U16
#undef FT_SET_FLOAT

    accepted += factory_update_float_pair(param,
                                           "power_min",
                                           NVS_CONFIG_FACTORY_FINAL_TEST_POWER_MIN,
                                           0,
                                           1000,
                                           "power_max",
                                           NVS_CONFIG_FACTORY_FINAL_TEST_POWER_MAX,
                                           false);
    accepted += factory_update_float_pair(param,
                                           "ghs_min",
                                           NVS_CONFIG_FACTORY_FINAL_TEST_GHS_MIN,
                                           0,
                                           100000,
                                           "ghs_max",
                                           NVS_CONFIG_FACTORY_FINAL_TEST_GHS_MAX,
                                           false);
    accepted += factory_update_float_pair(param,
                                           "errorPercentage_min",
                                           NVS_CONFIG_FACTORY_FINAL_TEST_ERROR_PERCENTAGE_MIN,
                                           0,
                                           1000,
                                           "errorPercentage_max",
                                           NVS_CONFIG_FACTORY_FINAL_TEST_ERROR_PERCENTAGE_MAX,
                                           true);
    accepted += factory_update_u16_pair(param,
                                        "fan_rpm_min",
                                        NVS_CONFIG_FACTORY_FINAL_TEST_FAN_RPM_MIN,
                                        "fan_rpm_max",
                                        NVS_CONFIG_FACTORY_FINAL_TEST_FAN_RPM_MAX);
    accepted += factory_update_pid_config(param);

    item = cJSON_GetObjectItem(param, "is_auto_clear");
    if (item != NULL) {
        if (cJSON_IsBool(item)) {
            nvs_config_set_bool(NVS_CONFIG_FACTORY_FINAL_TEST_AUTO_CLEAR, cJSON_IsTrue(item));
            accepted++;
        } else {
            ESP_LOGW(TAG, "Ignoring invalid FT field: is_auto_clear");
        }
    }

    item = cJSON_GetObjectItem(param, "clear");
    if (cJSON_IsTrue(item)) {
        if (factory_settings_clear_aging_result(false) != ESP_OK) {
            factory_send_cmd_response(tick, cmd, false, ERR_INVALID_STATE, NULL);
            return;
        }
        accepted++;
    }

    ESP_LOGI(TAG, "FT config accepted fields=%u", (unsigned)accepted);
    vTaskDelay(20 / portTICK_PERIOD_MS);
    factory_send_cmd_response(tick, cmd, true, ERR_OK, NULL);
}

static bool factory_parse_fan_duty_points(cJSON *param, uint8_t *out_duty_points, size_t duty_point_capacity, size_t *out_count)
{
    static const uint8_t default_duty_points[FACTORY_FAN_CALIBRATION_POINT_COUNT] = {10, 20, 30, 40, 50, 60, 70, 80, 90, 100};
    cJSON *fan_duty_points = cJSON_GetObjectItem(param, "fan_duty_points");

    if (out_duty_points == NULL || duty_point_capacity == 0 || out_count == NULL) {
        return false;
    }

    if (fan_duty_points == NULL) {
        if (duty_point_capacity < FACTORY_FAN_CALIBRATION_POINT_COUNT) {
            return false;
        }
        memcpy(out_duty_points, default_duty_points, sizeof(default_duty_points));
        *out_count = FACTORY_FAN_CALIBRATION_POINT_COUNT;
        return true;
    }

    if (!cJSON_IsString(fan_duty_points) || fan_duty_points->valuestring == NULL) {
        return false;
    }

    return factory_parse_fan_duty_points_csv(fan_duty_points->valuestring, out_duty_points, duty_point_capacity, out_count);
}

static bool factory_parse_config_fan_duty_points(cJSON *value,
                                                 uint8_t *out_duty_points,
                                                 size_t duty_point_capacity,
                                                 size_t *out_count,
                                                 char *out_csv,
                                                 size_t out_csv_size)
{
    if (value == NULL || out_duty_points == NULL || out_count == NULL || out_csv == NULL || out_csv_size == 0) {
        return false;
    }

    if (!cJSON_IsString(value) || value->valuestring == NULL) {
        return false;
    }

    if (!factory_parse_fan_duty_points_csv(value->valuestring, out_duty_points, duty_point_capacity, out_count)) {
        return false;
    }

    snprintf(out_csv, out_csv_size, "%s", value->valuestring);
    return out_csv[0] != '\0';
}

static void factory_fan_calibration_point_callback(size_t index,
                                                   size_t total,
                                                   const factory_fan_calibration_point_t *point,
                                                   void *user_ctx)
{
    factory_fan_calibration_task_args_t *task_args = (factory_fan_calibration_task_args_t *)user_ctx;
    char message[128];

    if (point == NULL) {
        return;
    }

    factory_session_update_fan_calibration_point(index, total, point);

    if (index + 1 < total && task_args != NULL) {
        snprintf(message,
                 sizeof(message),
                 "FAN CAL %u%% (%d/%d)",
                 task_args->duty_points[index + 1],
                 (int)(index + 2),
                 (int)total);
    } else {
        snprintf(message,
                 sizeof(message),
                 "FAN CAL DONE %uRPM",
                 point->avg_rpm);
    }
    factory_session_set_screen_message(message);
}

static void factory_fan_calibration_task(void *arg)
{
    factory_fan_calibration_task_args_t *task_args = (factory_fan_calibration_task_args_t *)arg;
    GlobalState *global_state = factory_session_get_global_state();
    factory_fan_calibration_point_t measured_points[FACTORY_FAN_CALIBRATION_POINT_COUNT] = {0};
    bool all_points_valid = false;
    esp_err_t ret;

    if (task_args == NULL || global_state == NULL) {
        if (task_args != NULL) {
            free(task_args);
        }
        s_factory_fan_calibration_task = NULL;
        vTaskDelete(NULL);
        return;
    }

    if (task_args->duty_point_count > 0) {
        char message[128];
        snprintf(message,
                 sizeof(message),
                 "FAN CAL %u%% (1/%d)",
                 task_args->duty_points[0],
                 (int)task_args->duty_point_count);
        factory_session_set_screen_message(message);
    }

    ret = factory_self_test_measure_fan_curve(global_state,
                                              task_args->duty_points,
                                              task_args->duty_point_count,
                                              task_args->initial_settle_delay_ms,
                                              task_args->settle_delay_ms,
                                              task_args->sample_interval_ms,
                                              task_args->sample_count,
                                              measured_points,
                                              &all_points_valid,
                                              factory_fan_calibration_point_callback,
                                              task_args);
    if (ret != ESP_OK) {
        factory_session_finish_fan_calibration_result(false, ERR_FAIL, false);
        factory_session_set_screen_message("FAN CAL FAILED");
    } else {
        /* PASS means acquisition completed. Zero-RPM points remain invalid data,
         * and must not change the separate production FAN test result. */
        factory_session_finish_fan_calibration_result(true, ERR_OK, all_points_valid);
        factory_session_set_screen_message("FAN CAL DONE");
    }

    free(task_args);
    s_factory_fan_calibration_task = NULL;
    vTaskDelete(NULL);
}

static void factory_cmd_fan_calibrate(uint32_t tick, const char *cmd, cJSON *root)
{
    GlobalState *global_state = factory_session_get_global_state();
    uint8_t duty_points[FACTORY_FAN_CALIBRATION_POINT_COUNT] = {0};
    factory_fan_calibration_task_args_t *task_args = NULL;
    size_t duty_point_count = 0;
    FactoryFanSampleConfig sample_cfg;
    cJSON *param = cJSON_GetObjectItem(root, "param");

    if (global_state == NULL || !cJSON_IsObject(param)) {
        factory_send_cmd_response(tick, cmd, false, ERR_INVALID_PARAM, NULL);
        return;
    }

    if (s_factory_fan_calibration_task != NULL) {
        factory_send_cmd_response(tick, cmd, false, ERR_BUSY, NULL);
        return;
    }

    factory_get_fan_sample_config(&sample_cfg);
    if (!factory_parse_fan_duty_points(param, duty_points, FACTORY_FAN_CALIBRATION_POINT_COUNT, &duty_point_count) ||
        !factory_apply_fan_sample_config_json(param, &sample_cfg)) {
        factory_send_cmd_response(tick, cmd, false, ERR_INVALID_PARAM, NULL);
        return;
    }

    task_args = calloc(1, sizeof(*task_args));
    if (task_args == NULL) {
        factory_send_cmd_response(tick, cmd, false, ERR_NO_MEMORY, NULL);
        return;
    }

    task_args->initial_settle_delay_ms = sample_cfg.initial_settle_delay_ms;
    task_args->settle_delay_ms = sample_cfg.settle_delay_ms;
    task_args->sample_interval_ms = sample_cfg.sample_interval_ms;
    task_args->sample_count = sample_cfg.sample_count;
    task_args->duty_point_count = duty_point_count;
    memcpy(task_args->duty_points, duty_points, duty_point_count);

    factory_session_reset_fan_calibration_result(sample_cfg.initial_settle_delay_ms,
                                                 sample_cfg.settle_delay_ms,
                                                 sample_cfg.sample_interval_ms,
                                                 sample_cfg.sample_count,
                                                 duty_point_count);
    if (xTaskCreate(factory_fan_calibration_task,
                    "factory_fan_cal",
                    4096,
                    task_args,
                    tskIDLE_PRIORITY + 1,
                    &s_factory_fan_calibration_task) != pdPASS) {
        factory_session_abort_fan_calibration_result(ERR_THREAD_CREATE_FAIL);
        free(task_args);
        factory_send_cmd_response(tick, cmd, false, ERR_THREAD_CREATE_FAIL, NULL);
        return;
    }

    factory_set_fan_sample_config(&sample_cfg);

    factory_send_cmd_response(tick, cmd, true, ERR_OK, NULL);
}

static void factory_cmd_resetlow(uint32_t tick, const char *cmd, cJSON *root)
{
    cJSON *param = cJSON_GetObjectItem(root, "param");
    if (!cJSON_IsObject(param)) {
        factory_send_cmd_response(tick, cmd, false, ERR_INVALID_PARAM, NULL);
        return;
    }

    cJSON *hold_reset = cJSON_GetObjectItem(param, "hold_reset");
    if (hold_reset && cJSON_IsNumber(hold_reset)) {
        if (hold_reset->valueint != 0) {
            if (asic_hold_reset_low() != ESP_OK) {
                factory_send_cmd_response(tick, cmd, false, ERR_FAIL, NULL);
                return;
            }
        } else {
            if (asic_reset() != ESP_OK) {
                factory_send_cmd_response(tick, cmd, false, ERR_FAIL, NULL);
                return;
            }
        }
    }

    factory_send_cmd_response(tick, cmd, true, ERR_OK, NULL);
}

static void factory_cmd_fan(uint32_t tick, const char *cmd, cJSON *root)
{
    GlobalState *global_state = factory_session_get_global_state();
    cJSON *param = cJSON_GetObjectItem(root, "param");
    if (global_state == NULL || !cJSON_IsObject(param)) {
        factory_send_cmd_response(tick, cmd, false, ERR_INVALID_PARAM, NULL);
        return;
    }

    cJSON *fan_duty = cJSON_GetObjectItem(param, "fan_duty");
    if (fan_duty && cJSON_IsNumber(fan_duty)) {
        if (Thermal_set_factory_fan_percent(&global_state->DEVICE_CONFIG, fan_duty->valuedouble) != ESP_OK) {
            factory_send_cmd_response(tick, cmd, false, ERR_FAIL, NULL);
            return;
        }
    }

    factory_send_cmd_response(tick, cmd, true, ERR_OK, NULL);
}

static void factory_cmd_power(uint32_t tick, const char *cmd, cJSON *root)
{
    GlobalState *global_state = factory_session_get_global_state();
    cJSON *param = cJSON_GetObjectItem(root, "param");
    if (global_state == NULL || !cJSON_IsObject(param)) {
        factory_send_cmd_response(tick, cmd, false, ERR_INVALID_PARAM, NULL);
        return;
    }

    double voltage_mv = 0.0;
    if (factory_parse_config_number(param, "voltage", 0, FACTORY_TEST_CORE_VOLTAGE_MAX_MV, true, &voltage_mv) !=
        FACTORY_CONFIG_FIELD_VALID) {
        factory_send_cmd_response(tick, cmd, false, ERR_INVALID_PARAM, NULL);
        return;
    }

    if ((voltage_mv == 0 && !global_state->DEVICE_CONFIG.TPS546) ||
        VCORE_set_voltage(global_state, voltage_mv / 1000.0f) != ESP_OK) {
        factory_send_cmd_response(tick, cmd, false, ERR_FAIL, NULL);
        return;
    }

    factory_send_cmd_response(tick, cmd, true, ERR_OK, NULL);
}

static void factory_cmd_config_set(uint32_t tick, const char *cmd, cJSON *root)
{
    cJSON *param = cJSON_GetObjectItem(root, "param");
    FactoryPtConfig pt_cfg;
    FactoryPtConfig original_pt_cfg;
    uint16_t effective_target_curve[FACTORY_FAN_CURVE_POINT_COUNT] = {0};
    uint16_t effective_min_curve[FACTORY_FAN_CURVE_POINT_COUNT] = {0};
    uint16_t effective_max_curve[FACTORY_FAN_CURVE_POINT_COUNT] = {0};
    uint16_t parsed_curve[FACTORY_FAN_CURVE_POINT_COUNT] = {0};
    uint8_t parsed_duty_points[FACTORY_FAN_CURVE_POINT_COUNT] = {0};
    size_t parsed_duty_point_count = 0;
    char parsed_duty_csv[FACTORY_SETTINGS_FAN_CURVE_CSV_MAX_LEN] = {0};
    FactoryFanSampleConfig fan_sample_cfg;
    FactoryFanSampleConfig original_fan_sample_cfg;
    double value = 0.0;
    size_t accepted = 0;
    bool fan_group_changed = false;

    if (!cJSON_IsObject(param)) {
        factory_send_cmd_response(tick, cmd, false, ERR_INVALID_PARAM, NULL);
        return;
    }

    cJSON *pt_start_action = cJSON_GetObjectItem(param, "start_flag");
    cJSON *pt_restart_action = cJSON_GetObjectItem(param, "restart_auto_flag");
    bool requests_pt_action =
        (cJSON_IsNumber(pt_start_action) && pt_start_action->valueint != 0) ||
        (cJSON_IsNumber(pt_restart_action) && pt_restart_action->valueint != 0);
    if (requests_pt_action && factory_session_get_active_mode() != FACTORY_TEST_MODE_PT) {
        factory_send_cmd_response(tick, cmd, false, ERR_INVALID_STATE, NULL);
        return;
    }

    if (factory_settings_load_pt(&pt_cfg) != ESP_OK) {
        factory_send_cmd_response(tick, cmd, false, ERR_FAIL, NULL);
        return;
    }
    original_pt_cfg = pt_cfg;
    unsigned check_fields = 0;
    if (cJSON_GetObjectItem(param, "leakage_voltage_mv")) check_fields |= PT_CHECK_RESET_MV;
    if (cJSON_GetObjectItem(param, "leakage_min_ma")) check_fields |= PT_CHECK_RESET_MIN;
    if (cJSON_GetObjectItem(param, "leakage_max_ma")) check_fields |= PT_CHECK_RESET_MAX;
    if (cJSON_GetObjectItem(param, "leakage_settle_ms")) check_fields |= PT_CHECK_RESET_SETTLE;
    double leakage_voltage = pt_cfg.leakage_voltage_mv;
    double leakage_min = pt_cfg.leakage_min_ma;
    double leakage_max = pt_cfg.leakage_max_ma;
    double leakage_settle_ms = pt_cfg.leakage_settle_ms;
    if (factory_parse_config_number(param, "leakage_voltage_mv", 1, FACTORY_PT_LEAKAGE_MAX_VOLTAGE_MV,
                                    true, &leakage_voltage) == FACTORY_CONFIG_FIELD_INVALID ||
        factory_parse_config_number(param, "leakage_min_ma", INT32_MIN, INT32_MAX,
                                    true, &leakage_min) == FACTORY_CONFIG_FIELD_INVALID ||
        factory_parse_config_number(param, "leakage_max_ma", INT32_MIN, INT32_MAX,
                                    true, &leakage_max) == FACTORY_CONFIG_FIELD_INVALID ||
        factory_parse_config_number(param, "leakage_settle_ms", FACTORY_PT_LEAKAGE_MIN_SETTLE_MS, UINT16_MAX,
                                    true, &leakage_settle_ms) == FACTORY_CONFIG_FIELD_INVALID ||
        leakage_min > leakage_max) {
        factory_send_cmd_response(tick, cmd, false, ERR_INVALID_PARAM, NULL);
        return;
    }
    pt_cfg.leakage_voltage_mv = (uint16_t)leakage_voltage;
    pt_cfg.leakage_min_ma = (int32_t)leakage_min;
    pt_cfg.leakage_max_ma = (int32_t)leakage_max;
    pt_cfg.leakage_settle_ms = (uint16_t)leakage_settle_ms;

    factory_config_field_state_t hashrate_percent_state =
        factory_parse_config_number(param, "hashrate_min_percent",
                                    FACTORY_PT_HASHRATE_PERCENT_MIN, FACTORY_PT_HASHRATE_PERCENT_MAX,
                                    true, &value);
    if (hashrate_percent_state == FACTORY_CONFIG_FIELD_INVALID) {
        factory_send_cmd_response(tick, cmd, false, ERR_INVALID_PARAM, NULL);
        return;
    }
    if (hashrate_percent_state == FACTORY_CONFIG_FIELD_VALID) {
        check_fields |= PT_CHECK_HASHRATE_MIN;
        pt_cfg.hashrate_min_percent = (uint16_t)value;
        accepted++;
    }

    factory_get_fan_sample_config(&fan_sample_cfg);
    original_fan_sample_cfg = fan_sample_cfg;
    if (!factory_apply_fan_sample_config_json(param, &fan_sample_cfg)) {
        ESP_LOGW(TAG, "Ignoring invalid PT fan sample configuration");
        fan_sample_cfg = original_fan_sample_cfg;
    } else if (memcmp(&fan_sample_cfg, &original_fan_sample_cfg, sizeof(fan_sample_cfg)) != 0) {
        accepted++;
    }

    factory_config_field_state_t field_state =
        factory_parse_config_number(param, "freq", 1, UINT16_MAX, false, &value);
    if (field_state == FACTORY_CONFIG_FIELD_VALID) {
        pt_cfg.freq_mhz = (float)value;
        accepted++;
    }

    field_state = factory_parse_config_number(param, "voltage", 1, FACTORY_TEST_CORE_VOLTAGE_MAX_MV, true, &value);
    if (field_state == FACTORY_CONFIG_FIELD_VALID) {
        pt_cfg.voltage_mv = (uint16_t)value;
        accepted++;
    }

    field_state = factory_parse_config_number(param, "fan_min", 101, UINT16_MAX, true, &value);
    if (field_state == FACTORY_CONFIG_FIELD_VALID) {
        pt_cfg.fan_min_rpm = (uint16_t)value;
        fan_group_changed = true;
        accepted++;
    }

    field_state = factory_parse_config_number(param, "fan_max", 102, UINT16_MAX, true, &value);
    if (field_state == FACTORY_CONFIG_FIELD_VALID) {
        pt_cfg.fan_max_rpm = (uint16_t)value;
        fan_group_changed = true;
        accepted++;
    }

    double parsed_power_min = pt_cfg.power_min_w;
    double parsed_power_max = pt_cfg.power_max_w;
    factory_config_field_state_t power_min_state =
        factory_parse_config_number(param, "power_min", 0, UINT16_MAX, true, &parsed_power_min);
    factory_config_field_state_t power_max_state =
        factory_parse_config_number(param, "power_max", 0, UINT16_MAX, true, &parsed_power_max);
    if ((power_min_state == FACTORY_CONFIG_FIELD_VALID || power_max_state == FACTORY_CONFIG_FIELD_VALID) &&
        parsed_power_max >= parsed_power_min) {
        if (power_min_state == FACTORY_CONFIG_FIELD_VALID) {
            pt_cfg.power_min_w = (uint16_t)parsed_power_min;
            accepted++;
        }
        if (power_max_state == FACTORY_CONFIG_FIELD_VALID) {
            pt_cfg.power_max_w = (uint16_t)parsed_power_max;
            accepted++;
        }
    } else if (power_min_state == FACTORY_CONFIG_FIELD_VALID || power_max_state == FACTORY_CONFIG_FIELD_VALID) {
        ESP_LOGW(TAG, "Ignoring invalid PT power range: min=%.0f max=%.0f", parsed_power_min, parsed_power_max);
    }

    field_state = factory_parse_config_number(param, "temp_max", 1, 126, true, &value);
    if (field_state == FACTORY_CONFIG_FIELD_VALID) {
        pt_cfg.temp_max_c = (uint16_t)value;
        accepted++;
    }

    cJSON *fan_curve_target_rpm = cJSON_GetObjectItem(param, "fan_curve_target_rpm");
    cJSON *fan_curve_min_rpm = cJSON_GetObjectItem(param, "fan_curve_min_rpm");
    cJSON *fan_curve_max_rpm = cJSON_GetObjectItem(param, "fan_curve_max_rpm");
    cJSON *fan_curve_duty_points = cJSON_GetObjectItem(param, "fan_curve_duty_points");
    cJSON *multi_fan = cJSON_GetObjectItem(param, "multi_fan");
    if (multi_fan != NULL) {
        if (cJSON_IsBool(multi_fan)) {
            pt_cfg.multi_fan = cJSON_IsTrue(multi_fan);
            accepted++;
        } else {
            ESP_LOGW(TAG, "Ignoring invalid PT field: multi_fan");
        }
    }

    factory_load_fan_curve_for_validation(effective_target_curve, FACTORY_FAN_CURVE_POINT_COUNT);
    factory_load_fan_curve_min_for_validation(effective_min_curve, FACTORY_FAN_CURVE_POINT_COUNT);
    factory_load_fan_curve_max_for_validation(effective_max_curve, FACTORY_FAN_CURVE_POINT_COUNT);
    if (fan_curve_target_rpm && cJSON_IsString(fan_curve_target_rpm)) {
        if (!factory_parse_fan_curve_csv(fan_curve_target_rpm->valuestring, parsed_curve, FACTORY_FAN_CURVE_POINT_COUNT) ||
            !factory_validate_fan_curve_monotonic(parsed_curve, FACTORY_FAN_CURVE_POINT_COUNT)) {
            ESP_LOGW(TAG, "Ignoring invalid PT field: fan_curve_target_rpm");
        } else {
            memcpy(effective_target_curve, parsed_curve, sizeof(parsed_curve));
            snprintf(pt_cfg.fan_curve_csv, sizeof(pt_cfg.fan_curve_csv), "%s", fan_curve_target_rpm->valuestring);
            fan_group_changed = true;
            accepted++;
        }
    } else if (fan_curve_target_rpm != NULL) {
        ESP_LOGW(TAG, "Ignoring invalid PT field: fan_curve_target_rpm");
    }

    if (fan_curve_min_rpm && cJSON_IsString(fan_curve_min_rpm)) {
        if (!factory_parse_fan_curve_csv(fan_curve_min_rpm->valuestring, parsed_curve, FACTORY_FAN_CURVE_POINT_COUNT)) {
            ESP_LOGW(TAG, "Ignoring invalid PT field: fan_curve_min_rpm");
        } else {
            memcpy(effective_min_curve, parsed_curve, sizeof(parsed_curve));
            snprintf(pt_cfg.fan_curve_min_csv, sizeof(pt_cfg.fan_curve_min_csv), "%s", fan_curve_min_rpm->valuestring);
            fan_group_changed = true;
            accepted++;
        }
    } else if (fan_curve_min_rpm != NULL) {
        ESP_LOGW(TAG, "Ignoring invalid PT field: fan_curve_min_rpm");
    }

    if (fan_curve_max_rpm && cJSON_IsString(fan_curve_max_rpm)) {
        if (!factory_parse_fan_curve_csv(fan_curve_max_rpm->valuestring, parsed_curve, FACTORY_FAN_CURVE_POINT_COUNT)) {
            ESP_LOGW(TAG, "Ignoring invalid PT field: fan_curve_max_rpm");
        } else {
            memcpy(effective_max_curve, parsed_curve, sizeof(parsed_curve));
            snprintf(pt_cfg.fan_curve_max_csv, sizeof(pt_cfg.fan_curve_max_csv), "%s", fan_curve_max_rpm->valuestring);
            fan_group_changed = true;
            accepted++;
        }
    } else if (fan_curve_max_rpm != NULL) {
        ESP_LOGW(TAG, "Ignoring invalid PT field: fan_curve_max_rpm");
    }

    if (fan_curve_duty_points != NULL) {
        if (!factory_parse_config_fan_duty_points(fan_curve_duty_points,
                                                  parsed_duty_points,
                                                  FACTORY_FAN_CURVE_POINT_COUNT,
                                                  &parsed_duty_point_count,
                                                  parsed_duty_csv,
                                                  sizeof(parsed_duty_csv))) {
            ESP_LOGW(TAG, "Ignoring invalid PT field: fan_curve_duty_points");
        } else {
            snprintf(pt_cfg.fan_curve_duty_csv, sizeof(pt_cfg.fan_curve_duty_csv), "%s", parsed_duty_csv);
            accepted++;
        }
    }

    if (fan_group_changed &&
        (pt_cfg.fan_max_rpm <= pt_cfg.fan_min_rpm ||
         !factory_validate_fan_limits(effective_target_curve,
                                      FACTORY_FAN_CURVE_POINT_COUNT,
                                      pt_cfg.fan_min_rpm,
                                      pt_cfg.fan_max_rpm) ||
         !factory_validate_fan_curve_bounds(effective_target_curve,
                                            effective_min_curve,
                                            effective_max_curve,
                                            FACTORY_FAN_CURVE_POINT_COUNT))) {
        ESP_LOGW(TAG, "Ignoring incompatible PT fan range/curve fields");
        pt_cfg.fan_min_rpm = original_pt_cfg.fan_min_rpm;
        pt_cfg.fan_max_rpm = original_pt_cfg.fan_max_rpm;
        snprintf(pt_cfg.fan_curve_csv, sizeof(pt_cfg.fan_curve_csv), "%s", original_pt_cfg.fan_curve_csv);
        snprintf(pt_cfg.fan_curve_min_csv, sizeof(pt_cfg.fan_curve_min_csv), "%s", original_pt_cfg.fan_curve_min_csv);
        snprintf(pt_cfg.fan_curve_max_csv, sizeof(pt_cfg.fan_curve_max_csv), "%s", original_pt_cfg.fan_curve_max_csv);
    }

    if (!factory_settings_validate_pt(&pt_cfg)) {
        ESP_LOGW(TAG, "PT candidate configuration invalid; keeping previous PT settings");
        pt_cfg = original_pt_cfg;
        check_fields = 0;
    }
    if (factory_settings_save_pt_checks(&pt_cfg, check_fields) != ESP_OK) {
        factory_send_cmd_response(tick, cmd, false, ERR_FAIL, NULL);
        return;
    }

    if (pt_cfg.freq_mhz != original_pt_cfg.freq_mhz) {
        nvs_config_set_float(NVS_CONFIG_FACTORY_PT_FREQ, pt_cfg.freq_mhz);
    }
    if (pt_cfg.voltage_mv != original_pt_cfg.voltage_mv) {
        nvs_config_set_u16(NVS_CONFIG_FACTORY_PT_VOLTAGE, pt_cfg.voltage_mv);
    }
    if (pt_cfg.fan_min_rpm != original_pt_cfg.fan_min_rpm) {
        nvs_config_set_u16(NVS_CONFIG_FACTORY_PT_FAN_SPEED_MIN, pt_cfg.fan_min_rpm);
    }
    if (pt_cfg.fan_max_rpm != original_pt_cfg.fan_max_rpm) {
        nvs_config_set_u16(NVS_CONFIG_FACTORY_PT_FAN_SPEED_MAX, pt_cfg.fan_max_rpm);
    }
    if (pt_cfg.power_min_w != original_pt_cfg.power_min_w) {
        nvs_config_set_u16(NVS_CONFIG_FACTORY_PT_POWER_MIN, pt_cfg.power_min_w);
    }
    if (pt_cfg.power_max_w != original_pt_cfg.power_max_w) {
        nvs_config_set_u16(NVS_CONFIG_FACTORY_PT_POWER_MAX, pt_cfg.power_max_w);
    }
    if (pt_cfg.temp_max_c != original_pt_cfg.temp_max_c) {
        nvs_config_set_u16(NVS_CONFIG_FACTORY_PT_TEMP_MAX, pt_cfg.temp_max_c);
    }
    if (strcmp(pt_cfg.fan_curve_csv, original_pt_cfg.fan_curve_csv) != 0) {
        nvs_config_set_string(NVS_CONFIG_FACTORY_FAN_CURVE_TARGET_RPM, pt_cfg.fan_curve_csv);
    }
    if (strcmp(pt_cfg.fan_curve_min_csv, original_pt_cfg.fan_curve_min_csv) != 0) {
        nvs_config_set_string(NVS_CONFIG_FACTORY_FAN_CURVE_MIN_RPM, pt_cfg.fan_curve_min_csv);
    }
    if (strcmp(pt_cfg.fan_curve_max_csv, original_pt_cfg.fan_curve_max_csv) != 0) {
        nvs_config_set_string(NVS_CONFIG_FACTORY_FAN_CURVE_MAX_RPM, pt_cfg.fan_curve_max_csv);
    }
    if (strcmp(pt_cfg.fan_curve_duty_csv, original_pt_cfg.fan_curve_duty_csv) != 0) {
        nvs_config_set_string(NVS_CONFIG_FACTORY_FAN_CURVE_DUTY_POINTS, pt_cfg.fan_curve_duty_csv);
    }
    if (pt_cfg.multi_fan != original_pt_cfg.multi_fan) {
        nvs_config_set_bool(NVS_CONFIG_FACTORY_MULTI_FAN, pt_cfg.multi_fan);
    }
    if (memcmp(&fan_sample_cfg, &original_fan_sample_cfg, sizeof(fan_sample_cfg)) != 0) {
        factory_set_fan_sample_config(&fan_sample_cfg);
    }
    vTaskDelay(20 / portTICK_PERIOD_MS);

    cJSON *ssid = cJSON_GetObjectItem(param, "ssid");
    if (ssid && cJSON_IsString(ssid)) {
        nvs_config_set_string(NVS_CONFIG_WIFI_SSID, ssid->valuestring);
        accepted++;
        vTaskDelay(20 / portTICK_PERIOD_MS);
    } else if (ssid != NULL) {
        ESP_LOGW(TAG, "Ignoring invalid PT field: ssid");
    }

    cJSON *password = cJSON_GetObjectItem(param, "password");
    if (password && cJSON_IsString(password)) {
        nvs_config_set_string(NVS_CONFIG_WIFI_PASS, password->valuestring);
        accepted++;
        vTaskDelay(20 / portTICK_PERIOD_MS);
    } else if (password != NULL) {
        ESP_LOGW(TAG, "Ignoring invalid PT field: password");
    }

    cJSON *skip_items = cJSON_GetObjectItem(param, "skip_items");
    if (skip_items != NULL) {
        char *skip_items_csv = factory_build_skip_items_csv_from_array(skip_items);
        if (skip_items_csv == (char *)-1) {
            ESP_LOGW(TAG, "Ignoring invalid PT field: skip_items");
        } else {
            factory_apply_skip_items_csv(skip_items_csv ? skip_items_csv : "");
            accepted++;
            if (skip_items_csv) {
                free(skip_items_csv);
            }
        }
    }

    if (cJSON_IsNumber(pt_restart_action) && pt_restart_action->valueint != 0) {
        nvs_config_set_bool(NVS_CONFIG_SELF_TEST, true);
        nvs_config_set_bool(NVS_CONFIG_MANUAL_FACTORY_AUTO_START, true);
        (void)nvs_config_wait_pending(NVS_CONFIG_ACTION_WAIT_MS);
        factory_command_query_execute(tick, "/factory/info", root);
        vTaskDelay(pdMS_TO_TICKS(200));
        esp_restart();
        return;
    }

    factory_test_result_t wait_result;
    if (cJSON_IsNumber(pt_start_action) && pt_start_action->valueint != 0 &&
        factory_session_get_result(TEST_WAIT_SIGNAL, &wait_result) &&
        wait_result.progress == TEST_PROGRESS_START) {
        (void)nvs_config_wait_pending(NVS_CONFIG_ACTION_WAIT_MS);
        give_self_test_start_signal();
    }

    ESP_LOGI(TAG, "PT config accepted fields=%u", (unsigned)accepted);
    factory_command_query_execute(tick, "/factory/info", root);
}

static void factory_cmd_sn_set(uint32_t tick, const char *cmd, cJSON *root)
{
    cJSON *param = cJSON_GetObjectItem(root, "param");
    char normalized[SN_EFUSE_SN_BUFFER_SIZE] = {0};
    esp_err_t ret;
    if (!cJSON_IsObject(param)) {
        factory_session_set_detail(TEST_SN, "{\"stage\":\"param\"}");
        factory_test_update(TEST_SN, TEST_PROGRESS_FAILED, ERR_INVALID_PARAM, 0);
        factory_send_cmd_response(tick, cmd, false, ERR_INVALID_PARAM, NULL);
        return;
    }

#if !CONFIG_EFUSE_BACKFILL_ONLY
    if (!factory_is_sn_input_button_pressed()) {
        ESP_LOGW(TAG, "sn_set rejected: input button is not pressed");
        factory_session_set_detail(TEST_SN, "{\"stage\":\"wait\"}");
        factory_test_update(TEST_SN, TEST_PROGRESS_FAILED, ERR_INVALID_STATE, 0);
        factory_send_cmd_response(tick, cmd, false, ERR_INVALID_STATE, NULL);
        return;
    }
#endif

    cJSON *sn = cJSON_GetObjectItem(param, "sn");
    if (!cJSON_IsString(sn) || strlen(sn->valuestring) == 0) {
        factory_session_set_detail(TEST_SN, "{\"stage\":\"param\"}");
        factory_test_update(TEST_SN, TEST_PROGRESS_FAILED, ERR_INVALID_PARAM, 0);
        factory_send_cmd_response(tick, cmd, false, ERR_INVALID_PARAM, NULL);
        return;
    }

    ret = sn_efuse_program_once(sn->valuestring);
    if (ret == ESP_ERR_INVALID_ARG) {
        factory_session_set_detail(TEST_SN, "{\"stage\":\"param\"}");
        factory_test_update(TEST_SN, TEST_PROGRESS_FAILED, ERR_INVALID_PARAM, 0);
        factory_send_cmd_response(tick, cmd, false, ERR_INVALID_PARAM, NULL);
        return;
    }
    if (ret != ESP_OK) {
        factory_session_set_detail(TEST_SN, "{\"stage\":\"efuse\"}");
        factory_test_update(TEST_SN, TEST_PROGRESS_FAILED, ERR_INVALID_STATE, 0);
        factory_send_cmd_response(tick, cmd, false, ERR_INVALID_STATE, NULL);
        return;
    }

    ret = sn_efuse_normalize(sn->valuestring, normalized);
    if (ret != ESP_OK) {
        factory_session_set_detail(TEST_SN, "{\"stage\":\"param\"}");
        factory_test_update(TEST_SN, TEST_PROGRESS_FAILED, ERR_FAIL, 0);
        factory_send_cmd_response(tick, cmd, false, ERR_FAIL, NULL);
        return;
    }

    nvs_config_set_string(NVS_CONFIG_SN, normalized);
    vTaskDelay(20 / portTICK_PERIOD_MS);

    factory_session_set_detail(TEST_SN, "{\"stage\":\"ok\"}");
    factory_test_update(TEST_SN, TEST_PROGRESS_PASS, TEST_OK, 0);
    factory_send_cmd_response(tick, cmd, true, ERR_OK, NULL);
#if !CONFIG_EFUSE_BACKFILL_ONLY
    give_self_test_sn_signal();
#endif
}

static void factory_cmd_sn_set_config(uint32_t tick, const char *cmd, cJSON *root)
{
    cJSON *param = cJSON_GetObjectItem(root, "param");
    char normalized[SN_EFUSE_SN_BUFFER_SIZE] = {0};
    esp_err_t ret;

    if (!cJSON_IsObject(param)) {
        factory_send_cmd_response(tick, cmd, false, ERR_INVALID_PARAM, NULL);
        return;
    }

    cJSON *sn = cJSON_GetObjectItem(param, "sn");
    if (!cJSON_IsString(sn) || strlen(sn->valuestring) == 0) {
        factory_send_cmd_response(tick, cmd, false, ERR_INVALID_PARAM, NULL);
        return;
    }

    ret = sn_efuse_normalize(sn->valuestring, normalized);
    if (ret != ESP_OK || !sn_efuse_is_valid(normalized)) {
        factory_send_cmd_response(tick, cmd, false, ERR_INVALID_PARAM, NULL);
        return;
    }

    nvs_config_set_string(NVS_CONFIG_SN, normalized);
    factory_send_cmd_response(tick, cmd, true, ERR_OK, NULL);
}

static cJSON *factory_get_confirm_sn_item(cJSON *root)
{
    cJSON *param = cJSON_GetObjectItem(root, "param");
    cJSON *sn = NULL;

    if (cJSON_IsObject(param)) {
        sn = cJSON_GetObjectItem(param, "sn");
    }
    if (!cJSON_IsString(sn)) {
        sn = cJSON_GetObjectItem(root, "sn");
    }
    return sn;
}

static bool factory_confirm_normalize_request_sn(cJSON *root, char out[SN_EFUSE_SN_BUFFER_SIZE])
{
    cJSON *sn = factory_get_confirm_sn_item(root);
    esp_err_t ret;

    if (!cJSON_IsString(sn) || strlen(sn->valuestring) == 0) {
        ESP_LOGW(TAG, "factory confirm rejected: missing sn parameter");
        factory_session_set_detail(TEST_CONFIRM, "{\"stage\":\"param\"}");
        return false;
    }

    ret = sn_efuse_normalize(sn->valuestring, out);
    if (ret != ESP_OK || !sn_efuse_is_valid(out)) {
        ESP_LOGW(TAG, "factory confirm rejected: invalid sn parameter");
        factory_session_set_detail(TEST_CONFIRM, "{\"stage\":\"param\"}");
        return false;
    }

    return true;
}

static bool factory_confirm_verify_nvs_sn(const char request_sn[SN_EFUSE_SN_BUFFER_SIZE])
{
    char normalized_nvs_sn[SN_EFUSE_SN_BUFFER_SIZE] = {0};
    char *nvs_sn = nvs_config_get_string(NVS_CONFIG_SN);
    esp_err_t ret;
    bool matched = false;

    if (!nvs_sn || strlen(nvs_sn) == 0) {
        ESP_LOGW(TAG, "factory confirm rejected: NVS sn is empty");
        factory_session_set_detail(TEST_CONFIRM, "{\"stage\":\"nvs\"}");
        goto cleanup;
    }

    ret = sn_efuse_normalize(nvs_sn, normalized_nvs_sn);
    if (ret != ESP_OK || !sn_efuse_is_valid(normalized_nvs_sn)) {
        ESP_LOGW(TAG, "factory confirm rejected: invalid NVS sn=%s", nvs_sn);
        factory_session_set_detail(TEST_CONFIRM, "{\"stage\":\"nvs\"}");
        goto cleanup;
    }

    matched = (strcmp(normalized_nvs_sn, request_sn) == 0);
    if (!matched) {
        ESP_LOGW(TAG,
                 "factory confirm rejected: NVS sn mismatch request=%s nvs=%s",
                 request_sn,
                 normalized_nvs_sn);
        factory_session_set_detail(TEST_CONFIRM, "{\"stage\":\"nvs\"}");
    }

cleanup:
    if (nvs_sn) {
        free(nvs_sn);
    }
    return matched;
}

static bool factory_confirm_verify_efuse_sn(const char request_sn[SN_EFUSE_SN_BUFFER_SIZE])
{
    char efuse_sn[SN_EFUSE_SN_BUFFER_SIZE] = {0};
    esp_err_t ret = sn_efuse_read(efuse_sn);

    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "factory confirm rejected: failed to read eFuse sn ret=%s", esp_err_to_name(ret));
        factory_session_set_detail(TEST_CONFIRM, "{\"stage\":\"efuse\"}");
        return false;
    }

    if (strcmp(efuse_sn, request_sn) != 0) {
        ESP_LOGW(TAG,
                 "factory confirm rejected: eFuse sn mismatch request=%s efuse=%s",
                 request_sn,
                 efuse_sn);
        factory_session_set_detail(TEST_CONFIRM, "{\"stage\":\"efuse\"}");
        return false;
    }

    return true;
}

static void factory_confirm_fail(uint32_t tick, const char *cmd, int32_t code)
{
    factory_test_update(TEST_CONFIRM, TEST_PROGRESS_FAILED, (int16_t)code, 0);
    factory_send_cmd_response(tick, cmd, false, code, NULL);
}

static void factory_cmd_confirm(uint32_t tick, const char *cmd, cJSON *root)
{
    factory_test_result_t confirm_result;
    bool has_confirm_result = factory_session_get_result(TEST_CONFIRM, &confirm_result);
    char request_sn[SN_EFUSE_SN_BUFFER_SIZE] = {0};

    if (!has_confirm_result || confirm_result.progress != TEST_PROGRESS_START) {
        ESP_LOGW(TAG,
                 "factory confirm rejected: invalid confirm state progress=%d code=%d",
                 has_confirm_result ? confirm_result.progress : -1,
                 has_confirm_result ? confirm_result.code : -1);
        factory_session_set_detail(TEST_CONFIRM, "{\"stage\":\"state\"}");
        factory_send_cmd_response(tick, cmd, false, ERR_INVALID_STATE, NULL);
        return;
    }

    if (!factory_confirm_normalize_request_sn(root, request_sn)) {
        factory_confirm_fail(tick, cmd, ERR_INVALID_PARAM);
        return;
    }

    if (!factory_confirm_verify_nvs_sn(request_sn) ||
        !factory_confirm_verify_efuse_sn(request_sn)) {
        factory_confirm_fail(tick, cmd, ERR_INVALID_STATE);
        return;
    }

    factory_session_set_detail(TEST_CONFIRM, "{\"stage\":\"ok\"}");
    factory_test_update(TEST_CONFIRM, TEST_PROGRESS_PASS, TEST_OK, 0);
    factory_send_cmd_response(tick, cmd, true, ERR_OK, NULL);
    vTaskDelay(100 / portTICK_PERIOD_MS);
    give_self_test_confirm_signal();
}

bool factory_command_control_execute(uint32_t tick, const char *cmd, void *root_ptr)
{
    cJSON *root = (cJSON *)root_ptr;
    factory_test_mode_t active_mode = factory_session_get_active_mode();
    bool pt_only_command =
        strcmp(cmd, "/factory/sn_set") == 0 ||
        strcmp(cmd, "/factory/confirm") == 0 ||
        strcmp(cmd, "/factory/resetlow") == 0 ||
        strcmp(cmd, "/factory/fan") == 0 ||
        strcmp(cmd, "/factory/fan_calibrate") == 0 ||
        strcmp(cmd, "/factory/power") == 0 ||
        strcmp(cmd, "/factory/start") == 0;

    if (pt_only_command && active_mode != FACTORY_TEST_MODE_PT) {
        factory_send_cmd_response(tick, cmd, false, ERR_INVALID_STATE, NULL);
        return true;
    }

    if (strcmp(cmd, "/factory/sn_set") == 0) {
        factory_test_result_t sn_result;
#if CONFIG_EFUSE_BACKFILL_ONLY
        if (true) {
#else
        if (factory_session_get_result(TEST_SN, &sn_result) &&
            (sn_result.progress == TEST_PROGRESS_START || sn_result.progress == TEST_PROGRESS_FAILED)) {
#endif
            factory_cmd_sn_set(tick, cmd, root);
        } else {
            factory_send_cmd_response(tick, cmd, false, ERR_INVALID_STATE, NULL);
        }
        return true;
    }

    if (strcmp(cmd, "/factory/sn_set_config") == 0) {
        factory_cmd_sn_set_config(tick, cmd, root);
        return true;
    }

    if (strcmp(cmd, "/factory/confirm") == 0) {
        factory_cmd_confirm(tick, cmd, root);
        return true;
    }

    if (strcmp(cmd, "/factory/resetlow") == 0) {
        factory_cmd_resetlow(tick, cmd, root);
        return true;
    }

    if (strcmp(cmd, "/factory/fan") == 0) {
        factory_cmd_fan(tick, cmd, root);
        return true;
    }

    if (strcmp(cmd, "/factory/fan_calibrate") == 0) {
        factory_cmd_fan_calibrate(tick, cmd, root);
        return true;
    }

    if (strcmp(cmd, "/factory/power") == 0) {
        factory_cmd_power(tick, cmd, root);
        return true;
    }

    if (strcmp(cmd, "/factory/config_set") == 0) {
        factory_cmd_config_set(tick, cmd, root);
        return true;
    }

    if (strcmp(cmd, "/factory/config_ft2_set") == 0) {
        factory_cmd_config_ft2_set(tick, cmd, root);
        return true;
    }

    if (strcmp(cmd, "/factory/config_ft_set") == 0) {
        factory_cmd_config_ft_set(tick, cmd, root);
        return true;
    }

    if (strcmp(cmd, "/factory/disable_log") == 0) {
        factory_protocol_disable_logs();
        factory_send_cmd_response(tick, cmd, true, ERR_OK, NULL);
        return true;
    }

    if (strcmp(cmd, "/factory/enable_log") == 0) {
        factory_protocol_enable_logs();
        factory_send_cmd_response(tick, cmd, true, ERR_OK, NULL);
        return true;
    }

    if (strcmp(cmd, "/factory/start") == 0) {
        factory_test_result_t wait_result;
        if (factory_session_get_result(TEST_WAIT_SIGNAL, &wait_result) &&
            wait_result.progress == TEST_PROGRESS_START) {
            factory_send_cmd_response(tick, cmd, true, ERR_OK, NULL);
            vTaskDelay(600 / portTICK_PERIOD_MS);
            give_self_test_start_signal();
        } else {
            factory_send_cmd_response(tick, cmd, false, ERR_INVALID_STATE, NULL);
        }
        return true;
    }

    if (strcmp(cmd, "/factory/restart") == 0) {
        if (active_mode == FACTORY_TEST_MODE_FT ||
            active_mode == FACTORY_TEST_MODE_FT2 ||
            (active_mode == FACTORY_TEST_MODE_NONE &&
             (!nvs_config_get_bool(NVS_CONFIG_FACTORY_FINAL_TEST_FINISHED) ||
              !nvs_config_get_bool(NVS_CONFIG_FACTORY_FT2_FINISHED)))) {
            factory_send_cmd_response(tick, cmd, false, ERR_INVALID_STATE, NULL);
            return true;
        }
        cJSON *param = cJSON_GetObjectItem(root, "param");
        if (param != NULL && !cJSON_IsObject(param)) {
            factory_send_cmd_response(tick, cmd, false, ERR_INVALID_PARAM, NULL);
            return true;
        }
        if (param != NULL) {
            cJSON *skip_items = cJSON_GetObjectItem(param, "skip_items");
            if (skip_items != NULL) {
                char *skip_items_csv = factory_build_skip_items_csv_from_array(skip_items);
                if (skip_items_csv == (char *)-1) {
                    factory_send_cmd_response(tick, cmd, false, ERR_INVALID_PARAM, NULL);
                    return true;
                }
                factory_apply_skip_items_csv(skip_items_csv ? skip_items_csv : "");
                if (skip_items_csv) {
                    free(skip_items_csv);
                }
            }
        }
        nvs_config_set_bool(NVS_CONFIG_SELF_TEST, true);
        (void)nvs_config_wait_pending(NVS_CONFIG_ACTION_WAIT_MS);
        factory_send_cmd_response(tick, cmd, true, ERR_OK, NULL);
        vTaskDelay(1000 / portTICK_PERIOD_MS);
        esp_restart();
        return true;
    }

    if (strcmp(cmd, "/factory/reboot") == 0) {
        (void)nvs_config_wait_pending(NVS_CONFIG_ACTION_WAIT_MS);
        factory_send_cmd_response(tick, cmd, true, ERR_OK, NULL);
        vTaskDelay(200 / portTICK_PERIOD_MS);
        esp_restart();
        return true;
    }

    return false;
}
