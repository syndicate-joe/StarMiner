#include <limits.h>
#include <stdlib.h>
#include <string.h>

#include "esp_log.h"
#include "esp_timer.h"

#include "factory/factory_self_test_support.h"
#include "factory/factory_command_utils.h"
#include "factory/factory_settings.h"
#include "asic.h"
#include "nvs_config.h"
#include "power.h"
#include "thermal.h"
#include "utils.h"
#include "vcore.h"

#define CORE_VOLTAGE_TARGET_MIN 1000
#define FACTORY_SELF_TEST_MERKLE_COUNT 13
static const char *TAG = "factory_self_test";

static const uint8_t FAN_DUTY_CURVE[] = {10, 20, 30, 40, 50, 60, 70, 80, 90, 100};
static const uint16_t FAN_CURVE_TARGET_RPM_DEFAULT[] = {
    629, 1699, 2780, 4178, 5336, 6390, 7577, 8028, 8139, 8219
};
static const uint16_t FAN_CURVE_MIN_RPM_DEFAULT[] = {
    100, 100, 100, 100, 100, 100, 100, 100, 100, 100
};
static const uint16_t FAN_CURVE_MAX_RPM_DEFAULT[] = {
    9000, 9000, 9000, 9000, 9000, 9000, 9000, 9000, 9000, 9000
};

static bool parse_fan_curve_csv(const char *curve_csv, uint16_t *out_curve, size_t out_size)
{
    size_t count = 0;
    const char *cursor = curve_csv;

    if (curve_csv == NULL || out_curve == NULL || out_size == 0) {
        return false;
    }

    while (*cursor != '\0' && count < out_size) {
        while (*cursor == ' ' || *cursor == '\t' || *cursor == ',') {
            cursor++;
        }

        if (*cursor == '\0') {
            break;
        }

        char *end_ptr = NULL;
        unsigned long rpm = strtoul(cursor, &end_ptr, 10);
        if (end_ptr == cursor || *cursor == '-' || rpm > UINT16_MAX) {
            return false;
        }

        out_curve[count++] = (uint16_t)rpm;
        cursor = end_ptr;

        while (*cursor == ' ' || *cursor == '\t') {
            cursor++;
        }

        if (*cursor == ',') {
            cursor++;
        } else if (*cursor != '\0') {
            return false;
        }
    }

    while (*cursor == ' ' || *cursor == '\t' || *cursor == ',') {
        cursor++;
    }

    return count == out_size && *cursor == '\0';
}

void factory_self_test_load_fan_curve_target_rpm(const GlobalState *state, uint16_t *out_curve, size_t out_size)
{
    const char *board_version = state != NULL ? state->DEVICE_CONFIG.board_version : NULL;
    FactoryPtConfig pt_cfg;

    memcpy(out_curve, FAN_CURVE_TARGET_RPM_DEFAULT, out_size * sizeof(uint16_t));

    memset(&pt_cfg, 0, sizeof(pt_cfg));
    if (factory_settings_load_pt(&pt_cfg) != ESP_OK || pt_cfg.fan_curve_csv[0] == '\0') {
        return;
    }

    if (!parse_fan_curve_csv(pt_cfg.fan_curve_csv, out_curve, out_size)) {
        ESP_LOGW(TAG,
                 "Invalid fan curve config for board=%s, fallback to default",
                 board_version != NULL ? board_version : "unknown");
        memcpy(out_curve, FAN_CURVE_TARGET_RPM_DEFAULT, out_size * sizeof(uint16_t));
    }
}

static void factory_self_test_load_fan_curve_bounds(const GlobalState *state,
                                                    uint16_t *out_min_curve,
                                                    uint16_t *out_max_curve,
                                                    size_t out_size)
{
    const char *board_version = state != NULL ? state->DEVICE_CONFIG.board_version : NULL;
    FactoryPtConfig pt_cfg;

    memcpy(out_min_curve, FAN_CURVE_MIN_RPM_DEFAULT, out_size * sizeof(uint16_t));
    memcpy(out_max_curve, FAN_CURVE_MAX_RPM_DEFAULT, out_size * sizeof(uint16_t));

    memset(&pt_cfg, 0, sizeof(pt_cfg));
    if (factory_settings_load_pt(&pt_cfg) != ESP_OK) {
        return;
    }

    if (pt_cfg.fan_curve_min_csv[0] != '\0' &&
        !parse_fan_curve_csv(pt_cfg.fan_curve_min_csv, out_min_curve, out_size)) {
        ESP_LOGW(TAG,
                 "Invalid fan min curve config for board=%s, fallback to default",
                 board_version != NULL ? board_version : "unknown");
        memcpy(out_min_curve, FAN_CURVE_MIN_RPM_DEFAULT, out_size * sizeof(uint16_t));
    }

    if (pt_cfg.fan_curve_max_csv[0] != '\0' &&
        !parse_fan_curve_csv(pt_cfg.fan_curve_max_csv, out_max_curve, out_size)) {
        ESP_LOGW(TAG,
                 "Invalid fan max curve config for board=%s, fallback to default",
                 board_version != NULL ? board_version : "unknown");
        memcpy(out_max_curve, FAN_CURVE_MAX_RPM_DEFAULT, out_size * sizeof(uint16_t));
    }
}

static esp_err_t factory_self_test_measure_fan_avg_rpm(GlobalState *state,
                                                       uint8_t duty_percent,
                                                       uint32_t settle_delay_ms,
                                                       uint32_t sample_interval_ms,
                                                       uint32_t sample_count,
                                                       uint16_t *out_avg_rpm,
                                                       uint16_t *out_valid_samples)
{
    uint32_t rpm_sum = 0;
    uint16_t valid_samples = 0;

    if (state == NULL || duty_percent > 100 || sample_count == 0 || out_avg_rpm == NULL || out_valid_samples == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    *out_avg_rpm = 0;
    *out_valid_samples = 0;

    if (sample_interval_ms == 0) {
        sample_interval_ms = 100;
    }

    if (Thermal_set_factory_fan_percent(&state->DEVICE_CONFIG, duty_percent / 100.0f) != ESP_OK) {
        return ESP_FAIL;
    }

    if (settle_delay_ms > 0) {
        vTaskDelay(settle_delay_ms / portTICK_PERIOD_MS);
    }

    for (uint32_t sample = 0; sample < sample_count; sample++) {
        uint16_t fan_speed = Thermal_get_fan_speed(&state->DEVICE_CONFIG);
        if (fan_speed > 0) {
            rpm_sum += fan_speed;
            valid_samples++;
        }

        if (sample + 1 < sample_count) {
            vTaskDelay(sample_interval_ms / portTICK_PERIOD_MS);
        }
    }

    *out_valid_samples = valid_samples;
    if (valid_samples > 0) {
        *out_avg_rpm = (uint16_t)(rpm_sum / valid_samples);
    }

    return ESP_OK;
}

esp_err_t factory_self_test_run_fan_control_test(GlobalState *state,
                                                 uint8_t low_duty_percent,
                                                 uint8_t high_duty_percent,
                                                 uint16_t min_delta_rpm,
                                                 uint32_t settle_delay_ms,
                                                 uint32_t sample_interval_ms,
                                                 uint32_t sample_count,
                                                 factory_fan_control_test_result_t *out_result)
{
    factory_fan_control_test_result_t result = {
        .low_duty_percent = low_duty_percent,
        .high_duty_percent = high_duty_percent,
        .min_delta_rpm = min_delta_rpm,
    };

    if (state == NULL ||
        out_result == NULL ||
        low_duty_percent == 0 ||
        high_duty_percent == 0 ||
        low_duty_percent >= high_duty_percent ||
        high_duty_percent > 100 ||
        sample_count == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    if (factory_self_test_measure_fan_avg_rpm(state,
                                              low_duty_percent,
                                              settle_delay_ms,
                                              sample_interval_ms,
                                              sample_count,
                                              &result.low_avg_rpm,
                                              &result.low_valid_samples) != ESP_OK) {
        *out_result = result;
        return ESP_FAIL;
    }

    if (factory_self_test_measure_fan_avg_rpm(state,
                                              high_duty_percent,
                                              settle_delay_ms,
                                              sample_interval_ms,
                                              sample_count,
                                              &result.high_avg_rpm,
                                              &result.high_valid_samples) != ESP_OK) {
        *out_result = result;
        return ESP_FAIL;
    }

    if (Thermal_set_factory_fan_percent(&state->DEVICE_CONFIG, 1.0f) != ESP_OK) {
        *out_result = result;
        return ESP_FAIL;
    }

    if (result.high_avg_rpm > result.low_avg_rpm) {
        result.delta_rpm = result.high_avg_rpm - result.low_avg_rpm;
    }

    *out_result = result;

    if (result.low_valid_samples != sample_count ||
        result.high_valid_samples != sample_count ||
        result.delta_rpm < min_delta_rpm) {
        return ESP_FAIL;
    }

    return ESP_OK;
}

esp_err_t factory_self_test_measure_fan_curve(GlobalState *state,
                                              const uint8_t *duty_curve,
                                              size_t duty_curve_size,
                                              uint32_t initial_settle_delay_ms,
                                              uint32_t settle_delay_ms,
                                              uint32_t sample_interval_ms,
                                              uint32_t sample_count,
                                              factory_fan_calibration_point_t *out_points,
                                              bool *out_all_points_valid,
                                              factory_fan_calibration_point_callback_t point_callback,
                                              void *point_callback_ctx)
{
    bool all_points_valid = true;

    if (state == NULL || duty_curve == NULL || out_points == NULL || duty_curve_size == 0 || sample_count == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    if (sample_interval_ms == 0) {
        sample_interval_ms = 100;
    }

    for (size_t i = 0; i < duty_curve_size; i++) {
        uint8_t duty = duty_curve[i];
        uint32_t rpm_sum = 0;
        uint16_t rpm_min = UINT16_MAX;
        uint16_t rpm_max = 0;
        uint16_t last_rpm = 0;
        uint16_t valid_samples = 0;

        memset(&out_points[i], 0, sizeof(out_points[i]));
        out_points[i].duty_percent = duty;

        if (duty > 100) {
            return ESP_ERR_INVALID_ARG;
        }

        if (Thermal_set_factory_fan_percent(&state->DEVICE_CONFIG, duty / 100.0f) != ESP_OK) {
            return ESP_FAIL;
        }

        uint32_t current_settle_delay_ms = (i == 0) ? initial_settle_delay_ms : settle_delay_ms;
        if (current_settle_delay_ms > 0) {
            vTaskDelay(current_settle_delay_ms / portTICK_PERIOD_MS);
        }

        for (uint32_t sample = 0; sample < sample_count; sample++) {
            uint16_t fan_speed = Thermal_get_fan_speed(&state->DEVICE_CONFIG);
            if (fan_speed > 0) {
                rpm_sum += fan_speed;
                if (fan_speed < rpm_min) {
                    rpm_min = fan_speed;
                }
                if (fan_speed > rpm_max) {
                    rpm_max = fan_speed;
                }
                last_rpm = fan_speed;
                valid_samples++;
            }

            if (sample + 1 < sample_count) {
                vTaskDelay(sample_interval_ms / portTICK_PERIOD_MS);
            }
        }

        out_points[i].valid_samples = valid_samples;
        out_points[i].last_rpm = last_rpm;
        if (valid_samples > 0) {
            out_points[i].min_rpm = rpm_min;
            out_points[i].max_rpm = rpm_max;
            out_points[i].avg_rpm = (uint16_t)(rpm_sum / valid_samples);
        } else {
            all_points_valid = false;
        }

        if (point_callback != NULL) {
            point_callback(i, duty_curve_size, &out_points[i], point_callback_ctx);
        }
    }

    if (Thermal_set_factory_fan_percent(&state->DEVICE_CONFIG, 1.0f) != ESP_OK) {
        return ESP_FAIL;
    }

    if (out_all_points_valid != NULL) {
        *out_all_points_valid = all_points_valid;
    }

    return ESP_OK;
}

esp_err_t factory_self_test_run_fan_sense_detail(GlobalState *state,
                                                 uint16_t *rpm,
                                                 factory_fan_calibration_point_t *out_points,
                                                 size_t out_points_capacity,
                                                 size_t *out_point_count,
                                                 int *out_err_index)
{
    uint16_t fan_curve_target_rpm[sizeof(FAN_DUTY_CURVE) / sizeof(FAN_DUTY_CURVE[0])] = {0};
    uint16_t fan_curve_min_rpm[sizeof(FAN_DUTY_CURVE) / sizeof(FAN_DUTY_CURVE[0])] = {0};
    uint16_t fan_curve_max_rpm[sizeof(FAN_DUTY_CURVE) / sizeof(FAN_DUTY_CURVE[0])] = {0};
    uint8_t fan_duty_points[sizeof(FAN_DUTY_CURVE) / sizeof(FAN_DUTY_CURVE[0])] = {0};
    factory_fan_calibration_point_t measured_points[sizeof(FAN_DUTY_CURVE) / sizeof(FAN_DUTY_CURVE[0])] = {0};
    FactoryFanSampleConfig fan_sample_cfg;
    bool all_points_have_samples = false;
    bool has_failure = false;
    uint16_t final_rpm = 0;
    size_t fan_curve_size = sizeof(FAN_DUTY_CURVE) / sizeof(FAN_DUTY_CURVE[0]);
    size_t fan_duty_point_count = 0;
    int err_index = -1;

    if (state == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    factory_self_test_load_fan_curve_target_rpm(state, fan_curve_target_rpm, fan_curve_size);
    factory_self_test_load_fan_curve_bounds(state, fan_curve_min_rpm, fan_curve_max_rpm, fan_curve_size);
    factory_load_fan_duty_points_for_validation(fan_duty_points, fan_curve_size, &fan_duty_point_count);
    factory_get_fan_sample_config(&fan_sample_cfg);
    if (fan_duty_point_count == 0) {
        ESP_LOGE(TAG, "FAN curve test failed! invalid duty point config");
        return ESP_FAIL;
    }

    /* Zero in either bound disables the point before PWM changes or sampling. */
    size_t active_count = 0;
    for (size_t i = 0; i < fan_duty_point_count; i++) {
        size_t curve_index = (size_t)(fan_duty_points[i] / 10U - 1U);
        if (curve_index < fan_curve_size &&
            (fan_curve_min_rpm[curve_index] == 0 || fan_curve_max_rpm[curve_index] == 0)) {
            ESP_LOGI(TAG, "FAN curve point skipped: duty=%u%%, zero min/max", fan_duty_points[i]);
            continue;
        }
        fan_duty_points[active_count++] = fan_duty_points[i];
    }
    fan_duty_point_count = active_count;
    if (fan_duty_point_count == 0) {
        ESP_LOGI(TAG, "FAN duty curve test skipped: all selected points disabled");
        if (rpm != NULL) {
            *rpm = 0;
        }
        if (out_point_count != NULL) {
            *out_point_count = 0;
        }
        if (out_err_index != NULL) {
            *out_err_index = -1;
        }
        return ESP_OK;
    }

    ESP_LOGI(TAG, "FAN duty curve test start");
    ESP_LOGI(TAG,
             "FAN curve target selected: board=%s, points=%u",
             state->DEVICE_CONFIG.board_version != NULL ? state->DEVICE_CONFIG.board_version : "unknown",
             (unsigned)fan_duty_point_count);

    if (factory_self_test_measure_fan_curve(state,
                                            fan_duty_points,
                                            fan_duty_point_count,
                                            fan_sample_cfg.initial_settle_delay_ms,
                                            fan_sample_cfg.settle_delay_ms,
                                            fan_sample_cfg.sample_interval_ms,
                                            fan_sample_cfg.sample_count,
                                            measured_points,
                                            &all_points_have_samples,
                                            NULL,
                                            NULL) != ESP_OK) {
        ESP_LOGE(TAG, "FAN curve test failed! fan measurement failed");
        return ESP_FAIL;
    }

    for (size_t i = 0; i < fan_duty_point_count; i++) {
        uint8_t duty = fan_duty_points[i];
        size_t curve_index = (size_t)(duty / 10U - 1U);
        uint16_t avg_rpm = measured_points[i].avg_rpm;

        if (curve_index >= fan_curve_size) {
            ESP_LOGE(TAG, "FAN curve test invalid duty point: duty=%u%%", duty);
            if (err_index < 0) {
                err_index = (int)i;
            }
            has_failure = true;
            continue;
        }

        uint16_t lower_bound = fan_curve_min_rpm[curve_index];
        uint16_t upper_bound = fan_curve_max_rpm[curve_index];
        if (lower_bound >= upper_bound ||
            lower_bound >= fan_curve_target_rpm[curve_index] ||
            fan_curve_target_rpm[curve_index] >= upper_bound) {
            ESP_LOGE(TAG,
                     "FAN curve test invalid range at duty=%u%%: min=%u target=%u max=%u",
                     duty,
                     lower_bound,
                     fan_curve_target_rpm[curve_index],
                     upper_bound);
            if (err_index < 0) {
                err_index = (int)i;
            }
            has_failure = true;
            continue;
        }

        if (measured_points[i].valid_samples != fan_sample_cfg.sample_count) {
            ESP_LOGE(TAG,
                     "FAN curve test failed! duty=%u%% valid_samples=%u expected=%u",
                     duty,
                     measured_points[i].valid_samples,
                     (unsigned)fan_sample_cfg.sample_count);
            if (err_index < 0) {
                err_index = (int)i;
            }
            has_failure = true;
            continue;
        }

        ESP_LOGI(TAG,
                 "FAN curve point: duty=%u%%, avg=%u, measured=[%u, %u], pass_range=[%u, %u], samples=%u",
                 duty,
                 avg_rpm,
                 measured_points[i].min_rpm,
                 measured_points[i].max_rpm,
                 lower_bound,
                 upper_bound,
                 measured_points[i].valid_samples);

        if (avg_rpm < lower_bound || avg_rpm > upper_bound) {
            ESP_LOGE(TAG,
                     "FAN curve test failed! duty=%u%% avg=%u out of range [%u, %u]",
                     duty,
                     avg_rpm,
                     lower_bound,
                     upper_bound);
            if (err_index < 0) {
                err_index = (int)i;
            }
            has_failure = true;
        }

        final_rpm = avg_rpm;
    }

    ESP_LOGI(TAG, "FAN curve summary:");
    for (size_t i = 0; i < fan_duty_point_count; i++) {
        ESP_LOGI(TAG,
                 "  duty=%u%%, avg=%u, measured_min=%u, measured_max=%u, samples=%u",
                 fan_duty_points[i],
                 measured_points[i].avg_rpm,
                 measured_points[i].min_rpm,
                 measured_points[i].max_rpm,
                 measured_points[i].valid_samples);
    }

    if (has_failure || !all_points_have_samples) {
        if (!all_points_have_samples && err_index < 0) {
            err_index = 0;
        }
    }

    if (rpm != NULL) {
        *rpm = final_rpm;
    }
    if (out_points != NULL && out_points_capacity > 0) {
        size_t copy_count = fan_duty_point_count < out_points_capacity ? fan_duty_point_count : out_points_capacity;
        memcpy(out_points, measured_points, copy_count * sizeof(measured_points[0]));
    }
    if (out_point_count != NULL) {
        *out_point_count = fan_duty_point_count;
    }
    if (out_err_index != NULL) {
        *out_err_index = err_index;
    }

    if (has_failure || !all_points_have_samples) {
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "FAN duty curve test passed! final RPM: %u", final_rpm);
    return ESP_OK;
}

esp_err_t factory_self_test_run_fan_sense(GlobalState *state, uint16_t *rpm)
{
    return factory_self_test_run_fan_sense_detail(state, rpm, NULL, 0, NULL, NULL);
}

esp_err_t factory_self_test_run_power_consumption(GlobalState *state, float *power)
{
    FactoryPtConfig pt_cfg;
    uint16_t pt_power_min = 0;
    uint16_t pt_power_max = 0;
    float measured_power;

    memset(&pt_cfg, 0, sizeof(pt_cfg));
    if (factory_settings_load_pt(&pt_cfg) == ESP_OK) {
        pt_power_min = pt_cfg.power_min_w;
        pt_power_max = pt_cfg.power_max_w;
    }

    if (pt_power_min == 0 || pt_power_max == 0 || pt_power_min >= pt_power_max) {
        uint16_t fallback_target = state->DEVICE_CONFIG.power_consumption_target;
        pt_power_min = (uint16_t)(fallback_target * 0.8f);
        pt_power_max = (uint16_t)(fallback_target * 1.2f);
    }

    measured_power = Power_get_power(state);
    ESP_LOGI(TAG, "Power: %.2f W", measured_power);
    if (power != NULL) {
        *power = measured_power;
    }

    if (measured_power == 0.0f) {
        ESP_LOGE(TAG, "POWER test failed! Measured power is 0.0 W");
        return ESP_FAIL;
    }

    if (measured_power < pt_power_min || measured_power > pt_power_max) {
        ESP_LOGE(TAG, "POWER test failed! Measured %.2f W, Factory PT power range: %.2f - %.2f W",
                 measured_power, (float)pt_power_min, (float)pt_power_max);
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "POWER test passed! Measured %.2f W, Factory PT power range: %.2f - %.2f W",
             measured_power, (float)pt_power_min, (float)pt_power_max);
    return ESP_OK;
}

esp_err_t factory_self_test_run_core_voltage(GlobalState *state)
{
    uint16_t core_voltage = VCORE_get_voltage_mv(state);

    ESP_LOGI(TAG, "Voltage: %u mV", core_voltage);
    if (core_voltage > CORE_VOLTAGE_TARGET_MIN && core_voltage <= FACTORY_TEST_CORE_VOLTAGE_MAX_MV) {
        return ESP_OK;
    }

    ESP_LOGE(TAG, "Core Voltage TEST FAIL, INCORRECT CORE VOLTAGE");
    return ESP_FAIL;
}

uint16_t factory_self_test_get_initial_voltage_mv(GlobalState *state)
{
    FactoryPtConfig pt_cfg;
    uint16_t initial_voltage = 0;

    (void)state;
    memset(&pt_cfg, 0, sizeof(pt_cfg));
    if (factory_settings_load_pt(&pt_cfg) == ESP_OK) {
        initial_voltage = pt_cfg.voltage_mv;
    }

    return initial_voltage;
}

void factory_self_test_log_pt_config(void)
{
    FactoryPtConfig pt_cfg;

    memset(&pt_cfg, 0, sizeof(pt_cfg));
    factory_settings_load_pt(&pt_cfg);
    ESP_LOGI(TAG, "Factory PT frequency/voltage: %.2f MHz / %u mV", pt_cfg.freq_mhz, pt_cfg.voltage_mv);
    ESP_LOGI(TAG, "Factory PT fan range: %u - %u RPM", pt_cfg.fan_min_rpm, pt_cfg.fan_max_rpm);
    ESP_LOGI(TAG, "Factory PT power range: %u - %u W", pt_cfg.power_min_w, pt_cfg.power_max_w);
    ESP_LOGI(TAG, "Factory PT ASIC temperature max: %u C", pt_cfg.temp_max_c);
}

void factory_self_test_prepare_asic_job(bm_job *job)
{
    static const char *coinbase_1 =
        "01000000010000000000000000000000000000000000000000000000000000000000000000ffffffff4b0389130cfab"
        "e6d6d5cbab26a2599e92916edec5657a94a0708ddb970f5c45b5d";
    static const char *coinbase_2 =
        "31650707758de07b010000000000001cfd7038212f736c7573682f000000000379ad0c2a000000001976a9147c154ed"
        "1dc59609e3d26abb2df2ea3d587cd8c4188ac00000000000000002c6a4c2952534b424c4f434b3ae725d3994b811572"
        "c1f345deb98b56b465ef8e153ecbbd27fa37bf1b005161380000000000000000266a24aa21a9ed63b06a7946b190a3f"
        "da1d76165b25c9b883bcc6621b040773050ee2a1bb18f1800000000";
    static const char *extranonce = "12905085617eff8e";
    static const char *merkle_hex[FACTORY_SELF_TEST_MERKLE_COUNT] = {
        "2b77d9e413e8121cd7a17ff46029591051d0922bd90b2b2a38811af1cb57a2b2",
        "5c8874cef00f3a233939516950e160949ef327891c9090467cead995441d22c5",
        "2d91ff8e19ac5fa69a40081f26c5852d366d608b04d2efe0d5b65d111d0d8074",
        "0ae96f609ad2264112a0b2dfb65624bedbcea3b036a59c0173394bba3a74e887",
        "e62172e63973d69574a82828aeb5711fc5ff97946db10fc7ec32830b24df7bde",
        "adb49456453aab49549a9eb46bb26787fb538e0a5f656992275194c04651ec97",
        "a7bc56d04d2672a8683892d6c8d376c73d250a4871fdf6f57019bcc737d6d2c2",
        "d94eceb8182b4f418cd071e93ec2a8993a0898d4c93bc33d9302f60dbbd0ed10",
        "5ad7788b8c66f8f50d332b88a80077ce10e54281ca472b4ed9bbbbcb6cf99083",
        "9f9d784b33df1b3ed3edb4211afc0dc1909af9758c6f8267e469f5148ed04809",
        "48fd17affa76b23e6fb2257df30374da839d6cb264656a82e34b350722b05123",
        "c4f5ab01913fc186d550c1a28f3f3e9ffaca2016b961a6a751f8cca0089df924",
        "cff737e1d00176dd6bbfa73071adbb370f227cfb5fba186562e4060fcec877e1",
    };
    mining_notify notify_message = {
        .job_id = 0,
        .prev_block_hash = "0c859545a3498373a57452fac22eb7113df2a465000543520000000000000000",
        .coinbase_1 = (char *)coinbase_1,
        .coinbase_2 = (char *)coinbase_2,
        .version = 0x20000004,
        .target = 0x1705ae3a,
        .ntime = 0x647025b5,
    };
    char extranonce_2_str[17];
    uint8_t coinbase_tx_hash[32];
    uint8_t merkles[FACTORY_SELF_TEST_MERKLE_COUNT][32];
    uint8_t merkle_root[32];

    if (job == NULL) {
        return;
    }

    memset(job, 0, sizeof(*job));
    extranonce_2_generate(1, 8, extranonce_2_str);
    calculate_coinbase_tx_hash(coinbase_1, coinbase_2, extranonce, extranonce_2_str, coinbase_tx_hash);

    for (int i = 0; i < FACTORY_SELF_TEST_MERKLE_COUNT; ++i) {
        hex2bin(merkle_hex[i], merkles[i], 32);
    }

    calculate_merkle_root_hash(coinbase_tx_hash, merkles, FACTORY_SELF_TEST_MERKLE_COUNT, merkle_root);
    construct_bm_job(&notify_message, merkle_root, 0x1fffe000, 1000000, job);
}

esp_err_t factory_self_test_alloc_asic_buffers(GlobalState *state, size_t job_capacity)
{
    if (state == NULL || job_capacity == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    state->ASIC_TASK_MODULE.active_jobs = malloc(sizeof(bm_job *) * job_capacity);
    state->valid_jobs = malloc(sizeof(uint8_t) * job_capacity);
    if (state->ASIC_TASK_MODULE.active_jobs == NULL || state->valid_jobs == NULL) {
        factory_self_test_free_asic_buffers(state);
        return ESP_ERR_NO_MEM;
    }

    for (size_t i = 0; i < job_capacity; i++) {
        state->ASIC_TASK_MODULE.active_jobs[i] = NULL;
        state->valid_jobs[i] = 0;
    }

    return ESP_OK;
}

void factory_self_test_free_asic_buffers(GlobalState *state)
{
    if (state == NULL) {
        return;
    }

    if (state->ASIC_TASK_MODULE.active_jobs != NULL) {
        free(state->ASIC_TASK_MODULE.active_jobs);
        state->ASIC_TASK_MODULE.active_jobs = NULL;
    }
    if (state->valid_jobs != NULL) {
        free(state->valid_jobs);
        state->valid_jobs = NULL;
    }
}

float factory_self_test_expected_hashrate_ghs(const GlobalState *state, uint16_t min_percent)
{
    if (state == NULL) {
        return 0.0f;
    }

    return state->POWER_MANAGEMENT_MODULE.frequency_value
           * state->DEVICE_CONFIG.family.asic.small_core_count
           * state->DEVICE_CONFIG.family.asic_count
           * (min_percent / 100.0f)
           / 1000.0f;
}

float factory_self_test_measure_hashrate_ghs(GlobalState *state, uint32_t duration_ms, uint32_t difficulty_step)
{
    uint32_t start_ms;
    uint32_t elapsed_ms = 0;
    uint32_t counter = 0;
    float hashrate = 0.0f;

    if (state == NULL || duration_ms == 0 || difficulty_step == 0) {
        return 0.0f;
    }

    start_ms = esp_timer_get_time() / 1000;
    while (elapsed_ms < duration_ms) {
        if (ASIC_process_work(state) != NULL) {
            counter += difficulty_step;
            hashrate = hashCounterToGhs(elapsed_ms, counter);
        }
        elapsed_ms = (esp_timer_get_time() / 1000) - start_ms;
    }

    ESP_LOGI(TAG, "PT hashrate sample: %lu responses in %lu ms, %.2f Gh/s",
             (unsigned long)(counter / difficulty_step), (unsigned long)elapsed_ms, hashrate);
    return hashrate;
}

void factory_self_test_apply_pass_settings(bool clear_self_test_flag)
{
    if (clear_self_test_flag) {
        nvs_config_set_bool(NVS_CONFIG_SELF_TEST, false);
    }

    ESP_LOGI(TAG, "self-test pass settings applied: clear_self_test_flag=%s",
             clear_self_test_flag ? "true" : "false");
}

void factory_self_test_prepare_fail_ui(GlobalState *state, bool is_factory_test)
{
    if (state == NULL) {
        return;
    }

    SelfTestUiModule *self_test_ui = &state->SELF_TEST_UI_MODULE;
    bool ui_locked = self_test_ui_text_lock(self_test_ui, pdMS_TO_TICKS(SELF_TEST_UI_LOCK_TIMEOUT_MS));
    if (ui_locked) {
        self_test_ui->result = "SELF-TEST FAIL";
    } else {
        ESP_LOGW(TAG, "Self-test UI text lock timeout; FAIL text unchanged");
    }

    if (is_factory_test) {
        ESP_LOGI(TAG, "SELF-TEST FAIL! -- Hold BOOT button for 2 seconds to cancel self-test, or press RESET to run self-test again.");
        if (ui_locked) {
            self_test_ui->finished = "Hold BOOT button for 2 seconds to cancel self-test, or press RESET to run self-test again.";
        }
        state->SELF_TEST_MODULE.is_finished = true;
    } else {
        ESP_LOGI(TAG, "SELF-TEST FAIL -- Press RESET button to restart.");
        if (ui_locked) {
            self_test_ui->finished = "Press RESET button to restart.";
        }
    }

    if (ui_locked) {
        self_test_ui_text_unlock(self_test_ui);
    }
}

void factory_self_test_wait_for_failure_restart(SemaphoreHandle_t restart_semaphore)
{
    while (1) {
        if (xSemaphoreTake(restart_semaphore, portMAX_DELAY) == pdTRUE) {
            ESP_LOGI(TAG, "Self-test flag cleared");
            nvs_config_set_bool(NVS_CONFIG_SELF_TEST, false);
            vTaskDelay(100 / portTICK_PERIOD_MS);
            esp_restart();
        }
    }
}

void factory_self_test_wait_for_start_signal(SemaphoreHandle_t start_semaphore, bool allow_auto_start)
{
    while (1) {
        if (allow_auto_start && nvs_config_get_bool(NVS_CONFIG_MANUAL_FACTORY_AUTO_START)) {
            ESP_LOGI(TAG, "Manual factory auto-start detected...");
            nvs_config_set_bool(NVS_CONFIG_MANUAL_FACTORY_AUTO_START, false);
            break;
        }

        if (xSemaphoreTake(start_semaphore, portMAX_DELAY) == pdTRUE) {
            break;
        }
    }
}

void factory_self_test_wait_for_press_continue(SemaphoreHandle_t wait_semaphore)
{
    while (1) {
        if (xSemaphoreTake(wait_semaphore, portMAX_DELAY) == pdTRUE) {
            break;
        }
    }
}
