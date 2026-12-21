#include <stdlib.h>
#include <string.h>
#include <limits.h>

#include "cJSON.h"

#include "esp_log.h"
#include "driver/gpio.h"

#include "nvs_config.h"
#include "self_test/errcode.h"
#include "self_test/factory_protocol.h"
#include "self_test/self_test.h"
#include "factory/factory_command_control.h"
#include "factory/factory_command_query.h"
#include "factory/factory_command_utils.h"
#include "factory/factory_self_test_support.h"
#include "factory/factory_session.h"
#include "factory/factory_settings.h"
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

static void factory_set_fan_detail_from_points(const factory_fan_calibration_point_t *points, size_t point_count, int err_index)
{
    char detail[FACTORY_TEST_DETAIL_JSON_LEN];
    size_t offset = 0;

    if (points == NULL || point_count == 0) {
        factory_session_clear_detail(TEST_FAN);
        return;
    }

    offset += snprintf(detail + offset, sizeof(detail) - offset, "{\"rpm\":[");
    for (size_t i = 0; i < point_count && offset < sizeof(detail); i++) {
        offset += snprintf(detail + offset,
                           sizeof(detail) - offset,
                           "%s%u",
                           i == 0 ? "" : ",",
                           points[i].avg_rpm);
    }
    snprintf(detail + offset, sizeof(detail) - offset, "],\"err_i\":%d}", err_index);
    factory_session_set_detail(TEST_FAN, detail);
}

static int factory_find_first_invalid_fan_point(const factory_fan_calibration_point_t *points, size_t point_count)
{
    if (points == NULL) {
        return -1;
    }

    for (size_t i = 0; i < point_count; i++) {
        if (points[i].valid_samples == 0) {
            return (int)i;
        }
    }

    return -1;
}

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
    double value;

    if (point == NULL) {
        return;
    }

    factory_session_update_fan_calibration_point(index, total, point);

    if (index + 1 < total && task_args != NULL) {
        value = task_args->duty_points[index + 1];
        snprintf(message,
                 sizeof(message),
                 "FAN CAL %u%% (%d/%d)",
                 task_args->duty_points[index + 1],
                 (int)(index + 2),
                 (int)total);
    } else {
        value = point->avg_rpm;
        snprintf(message,
                 sizeof(message),
                 "FAN CAL DONE %uRPM",
                 point->avg_rpm);
    }
    factory_session_set_result(TEST_FAN, TEST_PROGRESS_START, TEST_NODE, value);
    factory_session_set_screen_message(message);
}

static void factory_fan_calibration_task(void *arg)
{
    factory_fan_calibration_task_args_t *task_args = (factory_fan_calibration_task_args_t *)arg;
    GlobalState *global_state = factory_session_get_global_state();
    factory_fan_calibration_point_t measured_points[FACTORY_FAN_CALIBRATION_POINT_COUNT] = {0};
    bool all_points_valid = false;
    esp_err_t ret;
    uint16_t last_avg_rpm = 0;

    if (task_args == NULL || global_state == NULL) {
        if (task_args != NULL) {
            free(task_args);
        }
        s_factory_fan_calibration_task = NULL;
        vTaskDelete(NULL);
        return;
    }

    if (task_args->duty_point_count > 0) {
        factory_test_update(TEST_FAN, TEST_PROGRESS_START, TEST_NODE, task_args->duty_points[0]);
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
    if (task_args->duty_point_count > 0) {
        last_avg_rpm = measured_points[task_args->duty_point_count - 1].avg_rpm;
    }
    if (ret != ESP_OK || !all_points_valid) {
        factory_session_finish_fan_calibration_result(false, ERR_FAN_CURVE_RANGE, false);
        factory_set_fan_detail_from_points(measured_points,
                                           task_args->duty_point_count,
                                           factory_find_first_invalid_fan_point(measured_points, task_args->duty_point_count));
        factory_test_update(TEST_FAN, TEST_PROGRESS_FAILED, ERR_FAN_CURVE_RANGE, last_avg_rpm);
        factory_session_set_screen_message("FAN CAL FAILED");
    } else {
        factory_session_finish_fan_calibration_result(true, ERR_OK, all_points_valid);
        factory_set_fan_detail_from_points(measured_points, task_args->duty_point_count, -1);
        factory_test_update(TEST_FAN, TEST_PROGRESS_PASS, TEST_OK, last_avg_rpm);
        factory_session_set_screen_message(all_points_valid ? "FAN CAL PASS" : "FAN CAL PARTIAL");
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
    factory_session_reset_fan_calibration_result(sample_cfg.initial_settle_delay_ms,
                                                 sample_cfg.settle_delay_ms,
                                                 sample_cfg.sample_interval_ms,
                                                 sample_cfg.sample_count,
                                                 duty_point_count);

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

    cJSON *voltage = cJSON_GetObjectItem(param, "voltage");
    if (voltage && cJSON_IsNumber(voltage)) {
        FinalTestConfig final_cfg;
        memset(&final_cfg, 0, sizeof(final_cfg));
        factory_settings_load_final(&final_cfg);
        final_cfg.voltage_mv = (uint16_t)voltage->valueint;
        factory_settings_save_final(&final_cfg);
        vTaskDelay(20 / portTICK_PERIOD_MS);
        if (VCORE_set_voltage(global_state, final_cfg.voltage_mv / 1000.0f) != ESP_OK) {
            factory_send_cmd_response(tick, cmd, false, ERR_FAIL, NULL);
            return;
        }
    }

    factory_send_cmd_response(tick, cmd, true, ERR_OK, NULL);
}

static void factory_cmd_config_set(uint32_t tick, const char *cmd, cJSON *root)
{
    cJSON *param = cJSON_GetObjectItem(root, "param");
    FactoryPtConfig pt_cfg;
    FinalTestConfig final_cfg;
    uint16_t effective_target_curve[FACTORY_FAN_CURVE_POINT_COUNT] = {0};
    uint16_t effective_min_curve[FACTORY_FAN_CURVE_POINT_COUNT] = {0};
    uint16_t effective_max_curve[FACTORY_FAN_CURVE_POINT_COUNT] = {0};
    uint16_t parsed_curve[FACTORY_FAN_CURVE_POINT_COUNT] = {0};
    uint8_t parsed_duty_points[FACTORY_FAN_CURVE_POINT_COUNT] = {0};
    size_t parsed_duty_point_count = 0;
    char parsed_duty_csv[FACTORY_SETTINGS_FAN_CURVE_CSV_MAX_LEN] = {0};
    FactoryFanSampleConfig fan_sample_cfg;

    if (!cJSON_IsObject(param)) {
        factory_send_cmd_response(tick, cmd, false, ERR_INVALID_PARAM, NULL);
        return;
    }

    memset(&pt_cfg, 0, sizeof(pt_cfg));
    memset(&final_cfg, 0, sizeof(final_cfg));
    factory_settings_load_pt(&pt_cfg);
    factory_settings_load_final(&final_cfg);
    factory_get_fan_sample_config(&fan_sample_cfg);
    if (!factory_apply_fan_sample_config_json(param, &fan_sample_cfg)) {
        factory_send_cmd_response(tick, cmd, false, ERR_INVALID_PARAM, NULL);
        return;
    }

    cJSON *fan_min = cJSON_GetObjectItem(param, "fan_min");
    if (fan_min != NULL && !cJSON_IsNumber(fan_min)) {
        factory_send_cmd_response(tick, cmd, false, ERR_INVALID_PARAM, NULL);
        return;
    }
    if (fan_min && cJSON_IsNumber(fan_min)) {
        pt_cfg.fan_min_rpm = (uint16_t)fan_min->valueint;
    }

    cJSON *fan_max = cJSON_GetObjectItem(param, "fan_max");
    if (fan_max != NULL && !cJSON_IsNumber(fan_max)) {
        factory_send_cmd_response(tick, cmd, false, ERR_INVALID_PARAM, NULL);
        return;
    }
    if (fan_max && cJSON_IsNumber(fan_max)) {
        pt_cfg.fan_max_rpm = (uint16_t)fan_max->valueint;
    }

    cJSON *fan_curve_target_rpm = cJSON_GetObjectItem(param, "fan_curve_target_rpm");
    cJSON *fan_curve_min_rpm = cJSON_GetObjectItem(param, "fan_curve_min_rpm");
    cJSON *fan_curve_max_rpm = cJSON_GetObjectItem(param, "fan_curve_max_rpm");
    cJSON *fan_curve_duty_points = cJSON_GetObjectItem(param, "fan_curve_duty_points");
    cJSON *multi_fan = cJSON_GetObjectItem(param, "multi_fan");
    if (multi_fan != NULL) {
        if (!cJSON_IsBool(multi_fan)) {
            factory_send_cmd_response(tick, cmd, false, ERR_INVALID_PARAM, NULL);
            return;
        }
        pt_cfg.multi_fan = cJSON_IsTrue(multi_fan);
    }

    factory_load_fan_curve_for_validation(effective_target_curve, FACTORY_FAN_CURVE_POINT_COUNT);
    factory_load_fan_curve_min_for_validation(effective_min_curve, FACTORY_FAN_CURVE_POINT_COUNT);
    factory_load_fan_curve_max_for_validation(effective_max_curve, FACTORY_FAN_CURVE_POINT_COUNT);
    if (fan_curve_target_rpm && cJSON_IsString(fan_curve_target_rpm)) {
        if (!factory_parse_fan_curve_csv(fan_curve_target_rpm->valuestring, parsed_curve, FACTORY_FAN_CURVE_POINT_COUNT) ||
            !factory_validate_fan_curve_monotonic(parsed_curve, FACTORY_FAN_CURVE_POINT_COUNT)) {
            factory_send_cmd_response(tick, cmd, false, ERR_INVALID_PARAM, NULL);
            return;
        }
        memcpy(effective_target_curve, parsed_curve, sizeof(parsed_curve));
    } else if (fan_curve_target_rpm != NULL) {
        factory_send_cmd_response(tick, cmd, false, ERR_INVALID_PARAM, NULL);
        return;
    }

    if (fan_curve_min_rpm && cJSON_IsString(fan_curve_min_rpm)) {
        if (!factory_parse_fan_curve_csv(fan_curve_min_rpm->valuestring, parsed_curve, FACTORY_FAN_CURVE_POINT_COUNT)) {
            factory_send_cmd_response(tick, cmd, false, ERR_INVALID_PARAM, NULL);
            return;
        }
        memcpy(effective_min_curve, parsed_curve, sizeof(parsed_curve));
    } else if (fan_curve_min_rpm != NULL) {
        factory_send_cmd_response(tick, cmd, false, ERR_INVALID_PARAM, NULL);
        return;
    }

    if (fan_curve_max_rpm && cJSON_IsString(fan_curve_max_rpm)) {
        if (!factory_parse_fan_curve_csv(fan_curve_max_rpm->valuestring, parsed_curve, FACTORY_FAN_CURVE_POINT_COUNT)) {
            factory_send_cmd_response(tick, cmd, false, ERR_INVALID_PARAM, NULL);
            return;
        }
        memcpy(effective_max_curve, parsed_curve, sizeof(parsed_curve));
    } else if (fan_curve_max_rpm != NULL) {
        factory_send_cmd_response(tick, cmd, false, ERR_INVALID_PARAM, NULL);
        return;
    }

    if (fan_curve_duty_points != NULL) {
        if (!factory_parse_config_fan_duty_points(fan_curve_duty_points,
                                                  parsed_duty_points,
                                                  FACTORY_FAN_CURVE_POINT_COUNT,
                                                  &parsed_duty_point_count,
                                                  parsed_duty_csv,
                                                  sizeof(parsed_duty_csv))) {
            factory_send_cmd_response(tick, cmd, false, ERR_INVALID_PARAM, NULL);
            return;
        }
    }

    if (!factory_validate_fan_limits(effective_target_curve, FACTORY_FAN_CURVE_POINT_COUNT, pt_cfg.fan_min_rpm, pt_cfg.fan_max_rpm) ||
        !factory_validate_fan_curve_bounds(effective_target_curve,
                                           effective_min_curve,
                                           effective_max_curve,
                                           FACTORY_FAN_CURVE_POINT_COUNT)) {
        factory_send_cmd_response(tick, cmd, false, ERR_INVALID_PARAM, NULL);
        return;
    }

    cJSON *freq = cJSON_GetObjectItem(param, "freq");
    if (freq && cJSON_IsNumber(freq)) {
        final_cfg.freq_mhz = (float)freq->valuedouble;
    }

    cJSON *voltage = cJSON_GetObjectItem(param, "voltage");
    if (voltage && cJSON_IsNumber(voltage)) {
        final_cfg.voltage_mv = (uint16_t)voltage->valueint;
    }

    cJSON *power_min = cJSON_GetObjectItem(param, "power_min");
    if (power_min && cJSON_IsNumber(power_min)) {
        pt_cfg.power_min_w = (uint16_t)power_min->valueint;
    }

    cJSON *power_max = cJSON_GetObjectItem(param, "power_max");
    if (power_max && cJSON_IsNumber(power_max)) {
        pt_cfg.power_max_w = (uint16_t)power_max->valueint;
    }

    if (fan_curve_target_rpm && cJSON_IsString(fan_curve_target_rpm)) {
        snprintf(pt_cfg.fan_curve_csv, sizeof(pt_cfg.fan_curve_csv), "%s", fan_curve_target_rpm->valuestring);
    } else if (fan_curve_target_rpm != NULL) {
        factory_send_cmd_response(tick, cmd, false, ERR_INVALID_PARAM, NULL);
        return;
    }
    if (fan_curve_min_rpm && cJSON_IsString(fan_curve_min_rpm)) {
        snprintf(pt_cfg.fan_curve_min_csv, sizeof(pt_cfg.fan_curve_min_csv), "%s", fan_curve_min_rpm->valuestring);
    } else if (fan_curve_min_rpm != NULL) {
        factory_send_cmd_response(tick, cmd, false, ERR_INVALID_PARAM, NULL);
        return;
    }
    if (fan_curve_max_rpm && cJSON_IsString(fan_curve_max_rpm)) {
        snprintf(pt_cfg.fan_curve_max_csv, sizeof(pt_cfg.fan_curve_max_csv), "%s", fan_curve_max_rpm->valuestring);
    } else if (fan_curve_max_rpm != NULL) {
        factory_send_cmd_response(tick, cmd, false, ERR_INVALID_PARAM, NULL);
        return;
    }
    if (fan_curve_duty_points != NULL) {
        snprintf(pt_cfg.fan_curve_duty_csv, sizeof(pt_cfg.fan_curve_duty_csv), "%s", parsed_duty_csv);
    }

    if (!factory_settings_validate_pt(&pt_cfg) || !factory_settings_validate_final(&final_cfg)) {
        factory_send_cmd_response(tick, cmd, false, ERR_INVALID_PARAM, NULL);
        return;
    }

    factory_settings_save_pt(&pt_cfg);
    factory_settings_save_final(&final_cfg);
    factory_set_fan_sample_config(&fan_sample_cfg);
    vTaskDelay(20 / portTICK_PERIOD_MS);

    cJSON *ssid = cJSON_GetObjectItem(param, "ssid");
    if (ssid && cJSON_IsString(ssid)) {
        nvs_config_set_string(NVS_CONFIG_WIFI_SSID, ssid->valuestring);
        vTaskDelay(20 / portTICK_PERIOD_MS);
    }

    cJSON *password = cJSON_GetObjectItem(param, "password");
    if (password && cJSON_IsString(password)) {
        nvs_config_set_string(NVS_CONFIG_WIFI_PASS, password->valuestring);
        vTaskDelay(20 / portTICK_PERIOD_MS);
    }

    cJSON *skip_items = cJSON_GetObjectItem(param, "skip_items");
    if (skip_items != NULL) {
        char *skip_items_csv = factory_build_skip_items_csv_from_array(skip_items);
        if (skip_items_csv == (char *)-1) {
            factory_send_cmd_response(tick, cmd, false, ERR_INVALID_PARAM, NULL);
            return;
        }
        factory_apply_skip_items_csv(skip_items_csv ? skip_items_csv : "");
        if (skip_items_csv) {
            free(skip_items_csv);
        }
    }

    cJSON *start_flag = cJSON_GetObjectItem(param, "start_flag");
    if (start_flag && cJSON_IsNumber(start_flag)) {
        factory_test_result_t wait_result;
        if (start_flag->valueint != 0 &&
            factory_session_get_result(TEST_WAIT_SIGNAL, &wait_result) &&
            wait_result.progress == TEST_PROGRESS_START) {
            give_self_test_start_signal();
        }
    }

    cJSON *restart_auto_flag = cJSON_GetObjectItem(param, "restart_auto_flag");
    if (restart_auto_flag && cJSON_IsNumber(restart_auto_flag) && restart_auto_flag->valueint != 0) {
        nvs_config_set_bool(NVS_CONFIG_SELF_TEST, true);
        nvs_config_set_bool(NVS_CONFIG_MANUAL_FACTORY_AUTO_START, true);
        factory_command_query_execute(tick, "/factory/info", root);
        vTaskDelay(1000 / portTICK_PERIOD_MS);
        esp_restart();
    }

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

    if (strcmp(cmd, "/factory/disable_log") == 0) {
        esp_log_level_set("*", ESP_LOG_NONE);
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
        factory_send_cmd_response(tick, cmd, true, ERR_OK, NULL);
        vTaskDelay(1000 / portTICK_PERIOD_MS);
        esp_restart();
        return true;
    }

    if (strcmp(cmd, "/factory/reboot") == 0) {
        factory_send_cmd_response(tick, cmd, true, ERR_OK, NULL);
        vTaskDelay(200 / portTICK_PERIOD_MS);
        esp_restart();
        return true;
    }

    return false;
}
