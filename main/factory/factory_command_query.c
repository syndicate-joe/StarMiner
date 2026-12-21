#include "startup_cooling.h"
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "cJSON.h"

#include "esp_log.h"

#include "nvs_config.h"
#include "self_test/errcode.h"
#include "self_test/factory_protocol.h"
#include "self_test/self_test.h"
#include "factory/factory_command_query.h"
#include "factory/factory_command_utils.h"
#include "factory/factory_session.h"
#include "factory/factory_settings.h"
#include "factory/aging_temperature_history.h"
#include "factory/final_test_service.h"
#include "device_config.h"
#include "duid.h"
#include "sn_efuse.h"
#include "power_profile.h"
#include "voltage_tuning.h"
#include "voltage_tuning_config.h"

extern cJSON *cJSON_AddFloatToObject(cJSON * const object, const char * const name, const float number);
extern cJSON *cJSON_CreateFloat(float number);

static const char *factory_fan_cal_result_state_to_str(factory_fan_cal_result_state_t state)
{
    switch (state) {
        case FACTORY_FAN_CAL_RESULT_IDLE:
            return "IDLE";
        case FACTORY_FAN_CAL_RESULT_RUNNING:
            return "RUNNING";
        case FACTORY_FAN_CAL_RESULT_PASS:
            return "PASS";
        case FACTORY_FAN_CAL_RESULT_FAILED:
            return "FAILED";
        default:
            return "UNKNOWN";
    }
}

static cJSON *factory_build_fan_calibrate_result_param(void)
{
    FactoryFanCalibrationResult result;
    cJSON *param = NULL;
    cJSON *points = NULL;

    if (!factory_session_get_fan_calibration_result(&result)) {
        return NULL;
    }

    param = cJSON_CreateObject();
    points = cJSON_CreateArray();
    if (param == NULL || points == NULL) {
        cJSON_Delete(param);
        cJSON_Delete(points);
        return NULL;
    }

    cJSON_AddStringToObject(param, "status", factory_fan_cal_result_state_to_str(result.state));
    cJSON_AddNumberToObject(param, "code", result.code);
    cJSON_AddBoolToObject(param, "all_points_valid", result.all_points_valid);
    cJSON_AddNumberToObject(param, "initial_settle_delay_ms", result.initial_settle_delay_ms);
    cJSON_AddNumberToObject(param, "settle_delay_ms", result.settle_delay_ms);
    cJSON_AddNumberToObject(param, "sample_interval_ms", result.sample_interval_ms);
    cJSON_AddNumberToObject(param, "sample_count", result.sample_count);
    cJSON_AddNumberToObject(param, "total_points", result.total_points);
    cJSON_AddNumberToObject(param, "completed_points", result.completed_points);

    for (size_t i = 0; i < result.completed_points && i < FACTORY_FAN_CALIBRATION_POINT_COUNT; i++) {
        cJSON *point = cJSON_CreateObject();
        if (point == NULL) {
            cJSON_Delete(param);
            cJSON_Delete(points);
            return NULL;
        }

        cJSON_AddNumberToObject(point, "duty_percent", result.points[i].duty_percent);
        cJSON_AddNumberToObject(point, "avg_rpm", result.points[i].avg_rpm);
        cJSON_AddNumberToObject(point, "min_rpm", result.points[i].min_rpm);
        cJSON_AddNumberToObject(point, "max_rpm", result.points[i].max_rpm);
        cJSON_AddNumberToObject(point, "last_rpm", result.points[i].last_rpm);
        cJSON_AddNumberToObject(point, "valid_samples", result.points[i].valid_samples);
        cJSON_AddBoolToObject(point, "valid", result.points[i].valid_samples > 0);
        cJSON_AddItemToArray(points, point);
    }

    cJSON_AddItemToObject(param, "points", points);
    return param;
}

static cJSON *factory_build_info_param(void)
{
    factory_test_result_t all_result;
    if (!factory_session_get_result(TEST_ALL, &all_result)) {
        ESP_LOGE("FACTORY_COMMAND_QUERY", "factory session not ready");
        return NULL;
    }

    cJSON *param = cJSON_CreateObject();
    if (!param) {
        return NULL;
    }

    bool is_self_test_flag_set = nvs_config_get_bool(NVS_CONFIG_SELF_TEST);
    FactoryPtConfig pt_cfg;
    FactorySkipConfig skip_cfg;
    FactoryFanSampleConfig fan_sample_cfg;
    char sn[32];
    char duid[DUID_RAW_LEN + 1];
    char mac[32];
    char model[32];
    char hw_version[48];
    char app_version[32];
    char ssid[64];
    char password[64];

    if (factory_settings_load_pt(&pt_cfg) != ESP_OK) {
        cJSON_Delete(param);
        return NULL;
    }
    factory_get_fan_sample_config(&fan_sample_cfg);
    skip_cfg = factory_get_skip_config();
    factory_get_sn(sn, sizeof(sn));
    factory_get_duid(duid, sizeof(duid));
    factory_get_mac(mac, sizeof(mac));
    factory_get_model(model, sizeof(model));
    GlobalState *global_state = factory_session_get_global_state();
    device_config_format_hardware_version(global_state ? &global_state->DEVICE_CONFIG : NULL, hw_version, sizeof(hw_version));
    factory_get_app_version(app_version, sizeof(app_version));
    factory_get_wifi_ssid(ssid, sizeof(ssid));
    factory_get_wifi_password(password, sizeof(password));

    cJSON_AddStringToObject(param, "sn", sn);
    cJSON_AddStringToObject(param, "duid", duid);
    cJSON_AddStringToObject(param, "mac", mac);
    cJSON_AddStringToObject(param, "model", model);
    cJSON_AddStringToObject(param, "hw_version", hw_version);
    cJSON_AddStringToObject(param, "appVersion", app_version);
    cJSON_AddBoolToObject(param, "voltageTuningForcesAutoFan", true);
    float ambi_temp = global_state ? global_state->POWER_MANAGEMENT_MODULE.ambi_temp : NAN;
    if (isfinite(ambi_temp)) {
        cJSON_AddFloatToObject(param, "ambi_temp", ambi_temp);
    } else {
        cJSON_AddNullToObject(param, "ambi_temp");
    }
#if CONFIG_EFUSE_BACKFILL_ONLY
    cJSON_AddStringToObject(param, "power_profile", power_profile_get());
#endif
    cJSON_AddNumberToObject(param, "vol", pt_cfg.voltage_mv);
    cJSON_AddFloatToObject(param, "freq", pt_cfg.freq_mhz);
    cJSON_AddNumberToObject(param, "fan_min", pt_cfg.fan_min_rpm);
    cJSON_AddNumberToObject(param, "fan_max", pt_cfg.fan_max_rpm);
    cJSON_AddNumberToObject(param, "power_min", pt_cfg.power_min_w);
    cJSON_AddNumberToObject(param, "power_max", pt_cfg.power_max_w);
    cJSON_AddNumberToObject(param, "temp_max", pt_cfg.temp_max_c);
    cJSON_AddNumberToObject(param, "hashrate_min_percent", pt_cfg.hashrate_min_percent);
    cJSON_AddNumberToObject(param, "leakage_voltage_mv", pt_cfg.leakage_voltage_mv);
    cJSON_AddNumberToObject(param, "leakage_min_ma", pt_cfg.leakage_min_ma);
    cJSON_AddNumberToObject(param, "leakage_max_ma", pt_cfg.leakage_max_ma);
    cJSON_AddNumberToObject(param, "leakage_settle_ms", pt_cfg.leakage_settle_ms);
    cJSON_AddStringToObject(param, "ssid", ssid);
    cJSON_AddStringToObject(param, "password", password);
    cJSON_AddStringToObject(param, "fan_curve_target_rpm", pt_cfg.fan_curve_csv);
    cJSON_AddStringToObject(param, "fan_curve_min_rpm", pt_cfg.fan_curve_min_csv);
    cJSON_AddStringToObject(param, "fan_curve_max_rpm", pt_cfg.fan_curve_max_csv);
    cJSON_AddStringToObject(param, "fan_curve_duty_points", pt_cfg.fan_curve_duty_csv);
    cJSON_AddBoolToObject(param, "multi_fan", pt_cfg.multi_fan);
    cJSON_AddNumberToObject(param, "initial_settle_delay_ms", fan_sample_cfg.initial_settle_delay_ms);
    cJSON_AddNumberToObject(param, "settle_delay_ms", fan_sample_cfg.settle_delay_ms);
    cJSON_AddNumberToObject(param, "sample_interval_ms", fan_sample_cfg.sample_interval_ms);
    cJSON_AddNumberToObject(param, "sample_count", fan_sample_cfg.sample_count);

    factory_test_mode_t active_mode = factory_session_get_active_mode();
    bool test_active = all_result.progress == TEST_PROGRESS_START;
    bool test_finished = all_result.progress == TEST_PROGRESS_PASS ||
                         all_result.progress == TEST_PROGRESS_FAILED;
    if (active_mode == FACTORY_TEST_MODE_FT || active_mode == FACTORY_TEST_MODE_FT2) {
        SelfTestModule *test = global_state != NULL ? &global_state->SELF_TEST_MODULE : NULL;
        test_active = test != NULL && test->is_active && !test->is_all_finished;
        test_finished = test != NULL && test->is_active && test->is_all_finished;
    }

    cJSON_AddBoolToObject(param, "factory", is_self_test_flag_set);
    cJSON_AddBoolToObject(param, "test_active", test_active);
    cJSON_AddBoolToObject(param, "test_finish", test_finished);
    cJSON_AddStringToObject(param, "test_mode", factory_test_mode_to_str(active_mode));

    cJSON *skip_items = cJSON_CreateArray();
    if (skip_items == NULL) {
        cJSON_Delete(param);
        return NULL;
    }
    if (skip_cfg.skip_screen) {
        cJSON_AddItemToArray(skip_items, cJSON_CreateString("SCREEN"));
    }
    if (skip_cfg.skip_fan) {
        cJSON_AddItemToArray(skip_items, cJSON_CreateString("FAN"));
    }
    cJSON_AddItemToObject(param, "skip_items", skip_items);

    return param;
}

static cJSON *factory_build_test_status_param(void)
{
    cJSON *param = cJSON_CreateObject();
    cJSON *arr = cJSON_CreateArray();
    factory_test_mode_t active_mode = factory_session_get_active_mode();
    if (param == NULL || arr == NULL || factory_session_results() == NULL) {
        cJSON_Delete(param);
        cJSON_Delete(arr);
        return NULL;
    }

    for (int i = 0; i < TEST_ITEM_MAX; i++) {
        factory_test_result_t result;
        char detail_json[FACTORY_TEST_DETAIL_JSON_LEN];
        cJSON *obj = cJSON_CreateObject();
        if (obj == NULL || !factory_session_get_result((factory_test_item_t)i, &result)) {
            cJSON_Delete(obj);
            cJSON_Delete(param);
            cJSON_Delete(arr);
            return NULL;
        }

        cJSON_AddStringToObject(obj, "item", factory_test_item_to_str(result.item));
        cJSON_AddStringToObject(obj, "progress", factory_progress_to_str(result.progress));
        cJSON_AddNumberToObject(obj, "code", result.code);
        cJSON_AddNumberToObject(obj, "c_value", result.value);
        if (factory_session_copy_detail(result.item, detail_json, sizeof(detail_json))) {
            cJSON *detail = cJSON_Parse(detail_json);
            if (detail != NULL && cJSON_IsObject(detail)) {
                cJSON_AddItemToObject(obj, "detail", detail);
            } else {
                cJSON_Delete(detail);
            }
        }
        cJSON_AddItemToArray(arr, obj);
    }

    cJSON_AddStringToObject(param, "mode", factory_test_mode_to_str(active_mode));
    cJSON_AddItemToObject(param, "test_result", arr);
    float ambi_temp = factory_session_get_telemetry().ambi_temp;
    if (isfinite(ambi_temp)) {
        cJSON_AddFloatToObject(param, "ambi_temp", ambi_temp);
    } else {
        cJSON_AddNullToObject(param, "ambi_temp");
    }
    return param;
}

static cJSON *factory_build_protocol_status_param(void)
{
    FactoryFt2Result ft2_result;
    FinalTestResult ft_result;
    bool pt_finished;
    bool pt_success;
    cJSON *param = cJSON_CreateObject();

    if (param == NULL ||
        factory_settings_load_final_result(&ft_result) != ESP_OK ||
        factory_settings_load_ft2_result(&ft2_result) != ESP_OK) {
        cJSON_Delete(param);
        return NULL;
    }

    cJSON_AddStringToObject(param,
                            "active_mode",
                            factory_test_mode_to_str(factory_session_get_active_mode()));
    cJSON_AddBoolToObject(param, "gate_open", factory_protocol_gate_open());
    pt_finished = nvs_config_get_bool(NVS_CONFIG_FACTORY_PT_FINISHED);
    pt_success = pt_finished && nvs_config_get_bool(NVS_CONFIG_FACTORY_PT_SUCCESS);
    cJSON_AddBoolToObject(param, "pt_finished", pt_finished);
    cJSON_AddBoolToObject(param, "pt_success", pt_success);
    cJSON_AddBoolToObject(param, "ft_finished", ft_result.finished);
    cJSON_AddBoolToObject(param, "ft_success", ft_result.success);
    cJSON_AddBoolToObject(param, "ft2_finished", ft2_result.finished);
    cJSON_AddBoolToObject(param, "ft2_success", ft2_result.success);
    return param;
}

static cJSON *factory_build_pt_config_param(void)
{
    FactoryPtConfig cfg;
    FactoryFanSampleConfig fan_sample_cfg;
    FactorySkipConfig skip_cfg;
    char ssid[64];
    cJSON *param = cJSON_CreateObject();
    cJSON *skip_items = cJSON_CreateArray();

    if (param == NULL || skip_items == NULL || factory_settings_load_pt(&cfg) != ESP_OK) {
        cJSON_Delete(param);
        cJSON_Delete(skip_items);
        return NULL;
    }

    factory_get_fan_sample_config(&fan_sample_cfg);
    skip_cfg = factory_get_skip_config();
    factory_get_wifi_ssid(ssid, sizeof(ssid));

    cJSON_AddFloatToObject(param, "freq", cfg.freq_mhz);
    cJSON_AddNumberToObject(param, "voltage", cfg.voltage_mv);
    cJSON_AddNumberToObject(param, "fan_min", cfg.fan_min_rpm);
    cJSON_AddNumberToObject(param, "fan_max", cfg.fan_max_rpm);
    cJSON_AddNumberToObject(param, "power_min", cfg.power_min_w);
    cJSON_AddNumberToObject(param, "power_max", cfg.power_max_w);
    cJSON_AddNumberToObject(param, "temp_max", cfg.temp_max_c);
    cJSON_AddNumberToObject(param, "hashrate_min_percent", cfg.hashrate_min_percent);
    cJSON_AddNumberToObject(param, "leakage_voltage_mv", cfg.leakage_voltage_mv);
    cJSON_AddNumberToObject(param, "leakage_min_ma", cfg.leakage_min_ma);
    cJSON_AddNumberToObject(param, "leakage_max_ma", cfg.leakage_max_ma);
    cJSON_AddNumberToObject(param, "leakage_settle_ms", cfg.leakage_settle_ms);
    cJSON_AddStringToObject(param, "fan_curve_target_rpm", cfg.fan_curve_csv);
    cJSON_AddStringToObject(param, "fan_curve_min_rpm", cfg.fan_curve_min_csv);
    cJSON_AddStringToObject(param, "fan_curve_max_rpm", cfg.fan_curve_max_csv);
    cJSON_AddStringToObject(param, "fan_curve_duty_points", cfg.fan_curve_duty_csv);
    cJSON_AddBoolToObject(param, "multi_fan", cfg.multi_fan);
    cJSON_AddNumberToObject(param, "initial_settle_delay_ms", fan_sample_cfg.initial_settle_delay_ms);
    cJSON_AddNumberToObject(param, "settle_delay_ms", fan_sample_cfg.settle_delay_ms);
    cJSON_AddNumberToObject(param, "sample_interval_ms", fan_sample_cfg.sample_interval_ms);
    cJSON_AddNumberToObject(param, "sample_count", fan_sample_cfg.sample_count);
    cJSON_AddStringToObject(param, "ssid", ssid);

    if (skip_cfg.skip_screen) {
        cJSON_AddItemToArray(skip_items, cJSON_CreateString("SCREEN"));
    }
    if (skip_cfg.skip_fan) {
        cJSON_AddItemToArray(skip_items, cJSON_CreateString("FAN"));
    }
    cJSON_AddItemToObject(param, "skip_items", skip_items);
    return param;
}

static void factory_add_aging_diagnostics(cJSON *param, const char *reason,
                                          float initial, bool include_initial_field,
                                          uint32_t tuning_status)
{
    // Both transports use the same formatter, including results read after reboot.
    char message[512 + 48 + 96];
    char ambient[48];
    char tuning[96] = "";
    if (isfinite(initial)) {
        snprintf(ambient, sizeof(ambient), "ambi_init=%.2f", (double)initial);
        if (include_initial_field) cJSON_AddFloatToObject(param, "ambi_temp_init", initial);
    } else {
        snprintf(ambient, sizeof(ambient), "ambi_init=unavailable");
        if (include_initial_field) cJSON_AddNullToObject(param, "ambi_temp_init");
    }

    if (include_initial_field) {
        if (!(tuning_status & VOLTAGE_TUNING_STATUS_VALID)) {
            snprintf(tuning, sizeof(tuning),
                     "vt_screen=unavailable,vt_set=unavailable,vt_stage=unavailable,vt_en=unavailable,");
        } else {
            unsigned screen_mv = tuning_status & VOLTAGE_TUNING_STATUS_MV_MASK;
            unsigned set_mv = (tuning_status >> VOLTAGE_TUNING_STATUS_SET_SHIFT) & VOLTAGE_TUNING_STATUS_MV_MASK;
            unsigned stage = (tuning_status >> VOLTAGE_TUNING_STATUS_STAGE_SHIFT) & VOLTAGE_TUNING_STATUS_STAGE_MASK;
            char screen[12] = "unavailable";
            char set[12] = "unavailable";
            if (screen_mv) snprintf(screen, sizeof(screen), "%u", screen_mv);
            if (set_mv) snprintf(set, sizeof(set), "%u", set_mv);
            snprintf(tuning, sizeof(tuning), "vt_screen=%s,vt_set=%s,vt_stage=%u,vt_en=%u,",
                     screen, set, stage, (unsigned)!!(tuning_status & VOLTAGE_TUNING_STATUS_ENABLED));
        }
    }
    snprintf(message, sizeof(message), "%s%s%s%s", reason ? reason : "",
             reason && reason[0] ? "," : "", tuning, ambient);
    cJSON_AddStringToObject(param, "error_msg", message);
}

static void factory_add_ft2_rise_config(cJSON *param, const Ft2RiseConfig *cfg)
{
    cJSON_AddStringToObject(param, "judge_mode", cfg->self ? "self" : "external");
    cJSON_AddNumberToObject(param, "rise_start_s", cfg->start_s);
    cJSON_AddNumberToObject(param, "rise_end_s", cfg->end_s);
    for (unsigned i = 0; i < FT2_RISE_COUNT; ++i) {
        const char *field = ft2_rise_limit_field(i);
        if (cfg->enabled & (1U << i)) cJSON_AddNumberToObject(param, field, cfg->limits[i]);
        else cJSON_AddNullToObject(param, field);
    }
}

static void factory_add_ft2_rise_result(cJSON *param, const Ft2RiseResult *result)
{
    if (!result->self) {
        cJSON_AddNullToObject(param, "rise_result");
        return;
    }
    cJSON *metrics = cJSON_AddObjectToObject(param, "rise_result");
    if (!metrics) return;
    for (unsigned i = 0; i < FT2_RISE_COUNT; ++i) {
        const char *field = ft2_rise_value_field(i);
        if (result->valid & (1U << i)) cJSON_AddNumberToObject(metrics, field, result->values[i]);
        else cJSON_AddNullToObject(metrics, field);
    }
}

static uint32_t factory_aging_tuning_status(const GlobalState *state, bool offline,
                                           uint32_t saved, bool configured)
{
    if (state == NULL) return saved;
    const SelfTestModule *test = &state->SELF_TEST_MODULE;
    if (!test->is_active || test->is_pt || test->is_offline != offline) return saved;
    if (test->runtime_snapshot.valid) return test->runtime_snapshot.voltage_tuning_status;
    if (test->is_all_finished) return saved;
    uint32_t live = voltage_tuning_get_aging_status();
    return live ? live : voltage_tuning_status_pack(0, 0, 0, configured);
}

static bool factory_aging_fan_auto(const GlobalState *state, bool offline, FinalTestFanMode saved_mode,
                                  const char *diagnostics, bool configured)
{
    if (state) {
        const SelfTestModule *test = &state->SELF_TEST_MODULE;
        if (test->is_active && !test->is_pt && test->is_offline == offline) {
            if (test->runtime_snapshot.valid) return test->runtime_snapshot.fan_auto;
            if (!test->is_all_finished) return voltage_tuning_forces_auto_fan(state) || configured;
        }
    }
    if (saved_mode == FINAL_TEST_FAN_MODE_AUTO) return true;
    if (saved_mode == FINAL_TEST_FAN_MODE_MANUAL) return false;
    if (diagnostics) {
        if (strstr(diagnostics, ",fan_mode=auto,fan=")) return true;
        if (strstr(diagnostics, ",fan_mode=manual,fan=")) return false;
    }
    return configured;
}

cJSON *factory_build_ft_result_param(GlobalState *state, bool *out_active)
{
    DeviceOperatingConfig device_cfg;
    FinalTestConfig cfg;
    FinalTestResult result;
    SelfTestModule *test;
    cJSON *param;
    cJSON *power_status_json;
    FinalTestPowerStatus power_status;
    const bool pid_autofanspeed = nvs_config_get_bool(NVS_CONFIG_AUTO_FAN_SPEED);
    const uint16_t pid_temptarget = nvs_config_get_u16(NVS_CONFIG_TEMP_TARGET);
    const uint16_t pid_manual_fan_speed = nvs_config_get_u16(NVS_CONFIG_MANUAL_FAN_SPEED);

    if (state == NULL) {
        return NULL;
    }

    memset(&device_cfg, 0, sizeof(device_cfg));
    memset(&cfg, 0, sizeof(cfg));
    memset(&result, 0, sizeof(result));
    if (factory_settings_load_device_operating(&device_cfg) != ESP_OK ||
        factory_settings_load_final(&cfg) != ESP_OK ||
        factory_settings_load_final_result(&result) != ESP_OK) {
        return NULL;
    }

    test = &state->SELF_TEST_MODULE;
    if (out_active != NULL) {
        *out_active = test->is_active;
    }

    param = cJSON_CreateObject();
    if (param == NULL) {
        return NULL;
    }

    if (test->is_active) {
        cJSON_AddNumberToObject(param, "time", test->time_min * 60U);
        cJSON_AddFloatToObject(param, "freq", test->freq);
        cJSON_AddNumberToObject(param, "vol", test->voltage);
        cJSON_AddFloatToObject(param, "power_min", test->power_min);
        cJSON_AddFloatToObject(param, "power_max", test->power_max);
        cJSON_AddFloatToObject(param, "ghs_min", test->ghs_min);
        cJSON_AddFloatToObject(param, "ghs_max", test->ghs_max);
        cJSON_AddFloatToObject(param, "errorPercentage_min", test->error_percentage_min);
        cJSON_AddFloatToObject(param, "errorPercentage_max", test->error_percentage_max);
        cJSON_AddNumberToObject(param, "errorPercentage_delay", test->error_percentage_delay_s);
        cJSON_AddNumberToObject(param, "error_percentage_target_err_count",
                                test->error_percentage_target_err_count);
        cJSON_AddFloatToObject(param, "error_percentage_hashrate_min",
                               test->error_percentage_hashrate_min);
        cJSON_AddNumberToObject(param, "power_target_err_count", test->power_target_err_count);
        cJSON_AddNumberToObject(param, "fan_rpm_min", test->fan_rpm_min);
        cJSON_AddNumberToObject(param, "fan_rpm_max", test->fan_rpm_max);
        cJSON_AddNumberToObject(param, "fan_target_err_count", test->fan_target_err_count);
        cJSON_AddNumberToObject(param, "pool_detect_timeout", test->pool_detect_timeout_s);
        cJSON_AddNumberToObject(param, "wifi_disconnect_timeout", test->wifi_disconnect_timeout_s);
        cJSON_AddNumberToObject(param, "target_temp", test->target_temp_c);
        cJSON_AddNumberToObject(param, "temp_target_err_count", test->temp_target_err_count);
        cJSON_AddBoolToObject(param, "temp_history_enabled", test->temp_history_enabled);
        cJSON_AddNumberToObject(param, "temp_history_interval_s", test->temp_history_interval_s);
        cJSON_AddFloatToObject(param, "asicFrequency", device_cfg.asic_frequency_mhz);
        cJSON_AddNumberToObject(param, "asicVoltage", device_cfg.asic_voltage_mv);
        cJSON_AddNumberToObject(param, "is_auto_clear", test->is_auto_clear ? 1 : 0);
        cJSON_AddNumberToObject(param, "error_code", test->error_code);
        cJSON_AddNumberToObject(param, "is_finished", test->is_all_finished ? 1 : 0);
        cJSON_AddNumberToObject(param, "is_success", test->is_success ? 1 : 0);
        cJSON_AddNumberToObject(param, "is_confirm", test->is_confirm ? 1 : 0);
        cJSON_AddFloatToObject(param, "last_ghs", test->last_ghs);
        cJSON_AddFloatToObject(param, "last_power", test->last_power);
        cJSON_AddNumberToObject(param, "aging_elapsed", test->aging_elapsed_seconds);
    } else {
        cJSON_AddNumberToObject(param, "time", cfg.duration_min * 60U);
        cJSON_AddFloatToObject(param, "freq", cfg.freq_mhz);
        cJSON_AddNumberToObject(param, "vol", cfg.voltage_mv);
        cJSON_AddFloatToObject(param, "power_min", cfg.power_min_w);
        cJSON_AddFloatToObject(param, "power_max", cfg.power_max_w);
        cJSON_AddFloatToObject(param, "ghs_min", cfg.ghs_min);
        cJSON_AddFloatToObject(param, "ghs_max", cfg.ghs_max);
        cJSON_AddFloatToObject(param, "errorPercentage_min", cfg.error_percentage_min);
        cJSON_AddFloatToObject(param, "errorPercentage_max", cfg.error_percentage_max);
        cJSON_AddNumberToObject(param, "errorPercentage_delay", cfg.error_percentage_delay_s);
        cJSON_AddNumberToObject(param, "error_percentage_target_err_count",
                                cfg.error_percentage_target_err_count);
        cJSON_AddFloatToObject(param, "error_percentage_hashrate_min",
                               cfg.error_percentage_hashrate_min);
        cJSON_AddNumberToObject(param, "power_target_err_count", cfg.power_target_err_count);
        cJSON_AddNumberToObject(param, "fan_rpm_min", cfg.fan_rpm_min);
        cJSON_AddNumberToObject(param, "fan_rpm_max", cfg.fan_rpm_max);
        cJSON_AddNumberToObject(param, "fan_target_err_count", cfg.fan_target_err_count);
        cJSON_AddNumberToObject(param, "pool_detect_timeout", cfg.pool_detect_timeout_s);
        cJSON_AddNumberToObject(param, "wifi_disconnect_timeout", cfg.wifi_disconnect_timeout_s);
        cJSON_AddNumberToObject(param, "target_temp", cfg.target_temp_c);
        cJSON_AddNumberToObject(param, "temp_target_err_count", cfg.temp_target_err_count);
        cJSON_AddBoolToObject(param, "temp_history_enabled", cfg.temp_history_enabled);
        cJSON_AddNumberToObject(param, "temp_history_interval_s", cfg.temp_history_interval_s);
        cJSON_AddFloatToObject(param, "asicFrequency", device_cfg.asic_frequency_mhz);
        cJSON_AddNumberToObject(param, "asicVoltage", device_cfg.asic_voltage_mv);
        cJSON_AddNumberToObject(param, "is_auto_clear", cfg.auto_clear ? 1 : 0);
        cJSON_AddNumberToObject(param, "error_code", test->error_code);
        cJSON_AddNumberToObject(param, "is_finished", result.finished ? 1 : 0);
        cJSON_AddNumberToObject(param, "is_success", result.success ? 1 : 0);
        cJSON_AddNumberToObject(param, "is_confirm", 0);
        cJSON_AddFloatToObject(param, "last_ghs", result.last_ghs);
        cJSON_AddFloatToObject(param, "last_power", result.last_power_w);
        cJSON_AddNumberToObject(param, "aging_elapsed", 0);
    }

    float initial = test->is_active && !test->is_pt && !test->is_offline && !test->is_all_finished
        ? startup_cooling_get_initial(state)
        : (result.ambi_temp_init_valid ? result.ambi_temp_init : NAN);
    const char *reason = test->is_offline || test->is_pt ? NULL : final_test_service_error_message(state);
    const VoltageTuningConfig tuning = voltage_tuning_config_aging_result(state, VT_CONFIG_FT);
    uint32_t tuning_status = factory_aging_tuning_status(state, false,
        result.voltage_tuning_status, tuning.enabled);
    factory_add_aging_diagnostics(param, reason, initial, true, tuning_status);
    cJSON_AddNumberToObject(param, "startup_cooling_s", cfg.startup_cooling_s);
    cJSON_AddNumberToObject(param, "startup_cooling_mode", cfg.startup_cooling_mode);
    cJSON_AddNumberToObject(param, "startup_cooling_temp_c", cfg.startup_cooling_temp_c);
    cJSON_AddBoolToObject(param, "voltageTuningEnabled", tuning.enabled);
    cJSON_AddBoolToObject(param, VT_DEFAULT_FAN_FIELD, tuning.use_default_fan);
    cJSON_AddBoolToObject(param, VT_FORCE_SCREENING_FIELD, tuning.force_screening);
    cJSON_AddBoolToObject(param, "pid_autofanspeed", pid_autofanspeed);
    cJSON_AddNumberToObject(param, "pid_temptarget", pid_temptarget);
    cJSON_AddNumberToObject(param, "pid_manualFanSpeed", pid_manual_fan_speed);
    const FinalTestFanMode saved_mode = result.finished ? result.fan_mode : FINAL_TEST_FAN_MODE_UNKNOWN;
    const bool fan_auto = factory_aging_fan_auto(state, false, saved_mode, reason, pid_autofanspeed);
    cJSON_AddStringToObject(param, "fan_mode", fan_auto ? "auto" : "manual");

    final_test_service_get_power_status(state, &power_status);
    power_status_json = cJSON_AddObjectToObject(param, "power_status");
    if (power_status_json == NULL) {
        cJSON_Delete(param);
        return NULL;
    }
    cJSON_AddNumberToObject(power_status_json, "status", power_status.status);
    cJSON_AddNumberToObject(power_status_json, "status_vout", power_status.status_vout);
    cJSON_AddNumberToObject(power_status_json, "status_iout", power_status.status_iout);
    cJSON_AddNumberToObject(power_status_json, "status_input", power_status.status_input);
    cJSON_AddNumberToObject(power_status_json, "status_temperature", power_status.status_temperature);
    cJSON_AddNumberToObject(power_status_json, "status_cml", power_status.status_cml);
    cJSON_AddNumberToObject(power_status_json, "status_other", power_status.status_other);
    cJSON_AddNumberToObject(power_status_json, "status_mfr_specific", power_status.status_mfr_specific);
    return param;
}

cJSON *factory_build_ft2_result_param(void)
{
    GlobalState *state = factory_session_get_global_state();
    FactoryFt2Config cfg;
    FactoryFt2Result result;
    cJSON *param;
    const bool pid_autofanspeed = nvs_config_get_bool(NVS_CONFIG_AUTO_FAN_SPEED);
    const uint16_t pid_temptarget = nvs_config_get_u16(NVS_CONFIG_TEMP_TARGET);
    const uint16_t pid_manual_fan_speed = nvs_config_get_u16(NVS_CONFIG_MANUAL_FAN_SPEED);

    memset(&cfg, 0, sizeof(cfg));
    memset(&result, 0, sizeof(result));
    if (factory_settings_load_ft2(&cfg) != ESP_OK ||
        factory_settings_load_ft2_result(&result) != ESP_OK) {
        return NULL;
    }

    param = cJSON_CreateObject();
    if (param == NULL) {
        return NULL;
    }

    cJSON_AddStringToObject(param, "start_mode",
                            cfg.start_mode == FACTORY_FT2_START_AUTO ? "AUTO" : "MANUAL");
    cJSON_AddNumberToObject(param, "time", cfg.duration_min * 60U);
    const VoltageTuningConfig tuning = voltage_tuning_config_aging_result(state, VT_CONFIG_FT2);
    cJSON_AddFloatToObject(param, "freq", tuning.frequency);
    cJSON_AddNumberToObject(param, "vol", tuning.fixed_voltage);
    cJSON_AddNumberToObject(param, "startup_prepare_s", cfg.startup_prepare_s);
    cJSON_AddNumberToObject(param, "startup_cooling_s", cfg.startup_cooling_s);
    cJSON_AddNumberToObject(param, "startup_cooling_mode", cfg.startup_cooling_mode);
    cJSON_AddNumberToObject(param, "startup_cooling_temp_c", cfg.startup_cooling_temp_c);
    cJSON_AddFloatToObject(param, "power_min", cfg.power_min_w);
    cJSON_AddFloatToObject(param, "power_max", cfg.power_max_w);
    cJSON_AddFloatToObject(param, "ghs_min", cfg.ghs_min);
    cJSON_AddFloatToObject(param, "ghs_max", cfg.ghs_max);
    cJSON_AddFloatToObject(param, "errorPercentage_min", cfg.error_percentage_min);
    cJSON_AddFloatToObject(param, "errorPercentage_max", cfg.error_percentage_max);
    cJSON_AddNumberToObject(param, "errorPercentage_delay", cfg.error_percentage_delay_s);
    cJSON_AddNumberToObject(param, "error_percentage_target_err_count",
                            cfg.error_percentage_target_err_count);
    cJSON_AddFloatToObject(param, "error_percentage_hashrate_min",
                           cfg.error_percentage_hashrate_min);
    cJSON_AddNumberToObject(param, "power_target_err_count", cfg.power_target_err_count);
    cJSON_AddNumberToObject(param, "fan_rpm_min", cfg.fan_rpm_min);
    cJSON_AddNumberToObject(param, "fan_rpm_max", cfg.fan_rpm_max);
    cJSON_AddNumberToObject(param, "fan_target_err_count", cfg.fan_target_err_count);
    cJSON_AddNumberToObject(param, "target_temp", cfg.target_temp_c);
    cJSON_AddNumberToObject(param, "temp_target_err_count", cfg.temp_target_err_count);
    cJSON_AddBoolToObject(param, "temp_history_enabled", cfg.temp_history_enabled);
    cJSON_AddNumberToObject(param, "temp_history_interval_s", cfg.temp_history_interval_s);
    cJSON_AddBoolToObject(param, "pwr_temp_history_enabled", cfg.pwr_temp_history_enabled);
    cJSON_AddBoolToObject(param, "retry_on_failure", cfg.retry_on_failure);
    cJSON_AddBoolToObject(param, "voltageTuningEnabled", tuning.enabled);
    cJSON_AddBoolToObject(param, VT_DEFAULT_FAN_FIELD, tuning.use_default_fan);
    cJSON_AddBoolToObject(param, "pid_autofanspeed", pid_autofanspeed);
    cJSON_AddNumberToObject(param, "pid_temptarget", pid_temptarget);
    cJSON_AddNumberToObject(param, "pid_manualFanSpeed", pid_manual_fan_speed);
    const bool fan_auto = factory_aging_fan_auto(state, true, FINAL_TEST_FAN_MODE_UNKNOWN,
                                                result.error_msg, pid_autofanspeed);
    cJSON_AddStringToObject(param, "fan_mode", fan_auto ? "auto" : "manual");
    cJSON_AddNumberToObject(param, "is_finished", result.finished ? 1 : 0);
    cJSON_AddNumberToObject(param, "is_success", result.success ? 1 : 0);
    cJSON_AddNumberToObject(param, "error_code", result.error_code);

    cJSON_AddFloatToObject(param, "last_power", result.last_power_w);
    cJSON_AddFloatToObject(param, "last_ghs", result.last_ghs);
    cJSON_AddNumberToObject(param, "aging_elapsed", result.elapsed_s);
    const bool running = state && state->SELF_TEST_MODULE.is_active && state->SELF_TEST_MODULE.is_offline &&
                         !state->SELF_TEST_MODULE.is_all_finished;
    float initial = running ? startup_cooling_get_initial(state)
                            : (result.ambi_temp_init_valid ? result.ambi_temp_init : NAN);
    uint32_t tuning_status = factory_aging_tuning_status(state, true,
        result.voltage_tuning_status, tuning.enabled);
    factory_add_aging_diagnostics(param, result.error_msg, initial, true, tuning_status);
    factory_add_ft2_rise_config(param, &cfg.rise);
    factory_add_ft2_rise_result(param, running ? &(Ft2RiseResult){0} : &result.rise);
    return param;
}

esp_err_t factory_build_temperature_history_param(uint32_t offset,
                                                  uint32_t limit,
                                                  cJSON **out_param)
{
    AgingTempHistoryPage page;
    cJSON *param = NULL;
    cJSON *temp_samples = NULL;
    cJSON *ambi_temp_samples = NULL;
    cJSON *pwr_temp_samples = NULL;
    cJSON *fan_samples = NULL;
    cJSON *voltage_samples = NULL;
    cJSON *current_samples = NULL;
    esp_err_t err;

    if (out_param == NULL || limit == 0 || limit > AGING_TEMP_HISTORY_PAGE_MAX_SAMPLES) {
        return ESP_ERR_INVALID_ARG;
    }
    *out_param = NULL;

    err = aging_temp_history_get_page(offset, limit, &page);
    if (err != ESP_OK) {
        return err;
    }

    param = cJSON_CreateObject();
    pwr_temp_samples = page.pwr_temp_history_enabled ? cJSON_CreateArray() : NULL;
    temp_samples = cJSON_CreateArray();
    ambi_temp_samples = cJSON_CreateArray();
    fan_samples = cJSON_CreateArray();
    voltage_samples = cJSON_CreateArray();
    current_samples = cJSON_CreateArray();
    if (param == NULL || temp_samples == NULL || ambi_temp_samples == NULL || fan_samples == NULL ||
        voltage_samples == NULL || current_samples == NULL ||
        (page.pwr_temp_history_enabled && pwr_temp_samples == NULL)) {
        cJSON_Delete(param);
        cJSON_Delete(temp_samples);
        cJSON_Delete(ambi_temp_samples);
        cJSON_Delete(pwr_temp_samples);
        cJSON_Delete(fan_samples);
        cJSON_Delete(voltage_samples);
        cJSON_Delete(current_samples);
        aging_temp_history_free_page(&page);
        return ESP_ERR_NO_MEM;
    }

    cJSON_AddBoolToObject(param, "available", page.available);
    cJSON_AddStringToObject(param, "storage",
                            page.source_psram ? "psram" :
                            (page.available || page.fault == AGING_TEMP_HISTORY_FAULT_CORRUPT)
                                ? "nvs"
                                : "none");
    cJSON_AddStringToObject(param, "mode",
                            page.mode == AGING_TEMP_HISTORY_MODE_FT2 ? "FT2" :
                            page.mode == AGING_TEMP_HISTORY_MODE_FT ? "FT" : "NONE");
    cJSON_AddBoolToObject(param, "running", page.running);
    cJSON_AddBoolToObject(param, "complete", page.complete);
    cJSON_AddBoolToObject(param, "capacity_limited", page.capacity_limited);
    cJSON_AddBoolToObject(param, "wrapped", page.wrapped);
    cJSON_AddStringToObject(param, "fault", aging_temp_history_fault_name(page.fault));
    cJSON_AddNumberToObject(param, "interval_s", page.interval_s);
    cJSON_AddNumberToObject(param, "requested_samples", page.requested_samples);
    cJSON_AddNumberToObject(param, "capacity_samples", page.capacity_samples);
    cJSON_AddNumberToObject(param, "total_samples", page.total_samples);
    cJSON_AddNumberToObject(param, "stored_samples", page.stored_samples);
    cJSON_AddNumberToObject(param, "first_sequence", page.first_sequence);
    cJSON_AddNumberToObject(param, "first_elapsed_s", page.first_elapsed_s);
    cJSON_AddNumberToObject(param, "last_elapsed_s", page.last_elapsed_s);
    cJSON_AddNumberToObject(param, "offset", page.offset);
    cJSON_AddNumberToObject(param, "count", page.count);
    for (uint32_t i = 0; i < page.count; ++i) {
        const AgingTempHistorySample *sample = &page.samples[i];
        cJSON *temp_value = cJSON_CreateNumber(aging_temp_history_decode_signed(sample->temp_x100));
        cJSON *ambi_temp_value = cJSON_CreateNumber(aging_temp_history_decode_signed(sample->ambi_temp_x100));
        cJSON *pwr_temp_value = page.pwr_temp_history_enabled
            ? cJSON_CreateNumber(aging_temp_history_decode_signed(sample->pwr_temp_x100)) : NULL;
        cJSON *fan_value = cJSON_CreateNumber(sample->fan_rpm);
        cJSON *voltage_value = cJSON_CreateNumber(sample->core_voltage_actual_mv);
        cJSON *current_value = cJSON_CreateNumber(aging_temp_history_decode_signed(sample->current_ma));
        if (temp_value == NULL || ambi_temp_value == NULL || fan_value == NULL ||
            voltage_value == NULL || current_value == NULL ||
            (page.pwr_temp_history_enabled && pwr_temp_value == NULL)) {
            cJSON_Delete(temp_value);
            cJSON_Delete(ambi_temp_value);
            cJSON_Delete(pwr_temp_value);
            cJSON_Delete(fan_value);
            cJSON_Delete(voltage_value);
            cJSON_Delete(current_value);
            cJSON_Delete(param);
            cJSON_Delete(temp_samples);
            cJSON_Delete(ambi_temp_samples);
            cJSON_Delete(pwr_temp_samples);
            cJSON_Delete(fan_samples);
            cJSON_Delete(voltage_samples);
            cJSON_Delete(current_samples);
            aging_temp_history_free_page(&page);
            return ESP_ERR_NO_MEM;
        }
        cJSON_AddItemToArray(temp_samples, temp_value);
        cJSON_AddItemToArray(ambi_temp_samples, ambi_temp_value);
        if (page.pwr_temp_history_enabled) {
            cJSON_AddItemToArray(pwr_temp_samples, pwr_temp_value);
        }
        cJSON_AddItemToArray(fan_samples, fan_value);
        cJSON_AddItemToArray(voltage_samples, voltage_value);
        cJSON_AddItemToArray(current_samples, current_value);
    }
    if (page.pwr_temp_history_enabled) {
        cJSON_AddItemToObject(param, "pwr_temp_x100", pwr_temp_samples);
    }
    cJSON_AddItemToObject(param, "temp_x100", temp_samples);
    cJSON_AddItemToObject(param, "ambi_temp_x100", ambi_temp_samples);
    cJSON_AddItemToObject(param, "fan_rpm", fan_samples);
    cJSON_AddItemToObject(param, "core_voltage_actual_mv", voltage_samples);
    cJSON_AddItemToObject(param, "current_ma", current_samples);
    aging_temp_history_free_page(&page);
    *out_param = param;
    return ESP_OK;
}

static cJSON *factory_build_ft2_config_param(void)
{
    FactoryFt2Config cfg;
    FactoryFt2Result result;
    cJSON *param = cJSON_CreateObject();

    if (param == NULL || factory_settings_load_ft2(&cfg) != ESP_OK ||
        factory_settings_load_ft2_result(&result) != ESP_OK) {
        cJSON_Delete(param);
        return NULL;
    }

    cJSON_AddStringToObject(param, "start_mode",
                            cfg.start_mode == FACTORY_FT2_START_AUTO ? "AUTO" : "MANUAL");
    cJSON_AddNumberToObject(param, "time", cfg.duration_min);
    cJSON_AddFloatToObject(param, "freq", cfg.freq_mhz);
    cJSON_AddNumberToObject(param, "vol", cfg.voltage_mv);
    cJSON_AddNumberToObject(param, "startup_prepare_s", cfg.startup_prepare_s);
    cJSON_AddNumberToObject(param, "startup_cooling_s", cfg.startup_cooling_s);
    cJSON_AddNumberToObject(param, "startup_cooling_mode", cfg.startup_cooling_mode);
    cJSON_AddNumberToObject(param, "startup_cooling_temp_c", cfg.startup_cooling_temp_c);
    cJSON_AddFloatToObject(param, "power_min", cfg.power_min_w);
    cJSON_AddFloatToObject(param, "power_max", cfg.power_max_w);
    cJSON_AddFloatToObject(param, "ghs_min", cfg.ghs_min);
    cJSON_AddFloatToObject(param, "ghs_max", cfg.ghs_max);
    cJSON_AddFloatToObject(param, "errorPercentage_min", cfg.error_percentage_min);
    cJSON_AddFloatToObject(param, "errorPercentage_max", cfg.error_percentage_max);
    cJSON_AddNumberToObject(param, "errorPercentage_delay", cfg.error_percentage_delay_s);
    cJSON_AddNumberToObject(param, "error_percentage_target_err_count", cfg.error_percentage_target_err_count);
    cJSON_AddFloatToObject(param, "error_percentage_hashrate_min", cfg.error_percentage_hashrate_min);
    cJSON_AddNumberToObject(param, "power_target_err_count", cfg.power_target_err_count);
    cJSON_AddNumberToObject(param, "fan_rpm_min", cfg.fan_rpm_min);
    cJSON_AddNumberToObject(param, "fan_rpm_max", cfg.fan_rpm_max);
    cJSON_AddNumberToObject(param, "fan_target_err_count", cfg.fan_target_err_count);
    cJSON_AddNumberToObject(param, "target_temp", cfg.target_temp_c);
    cJSON_AddNumberToObject(param, "temp_target_err_count", cfg.temp_target_err_count);
    cJSON_AddBoolToObject(param, "temp_history_enabled", cfg.temp_history_enabled);
    cJSON_AddNumberToObject(param, "temp_history_interval_s", cfg.temp_history_interval_s);
    cJSON_AddBoolToObject(param, "pwr_temp_history_enabled", cfg.pwr_temp_history_enabled);
    cJSON_AddBoolToObject(param, "retry_on_failure", cfg.retry_on_failure);
    cJSON_AddNumberToObject(param, "vtEvalSec", nvs_config_get_u16(NVS_CONFIG_FACTORY_FT2_VOLTAGE_TUNING_EVAL_S));
    voltage_tuning_config_add_json(param, VT_CONFIG_FT2);
    cJSON_AddBoolToObject(param, "voltageTuningEnabled", nvs_config_get_bool(NVS_CONFIG_FACTORY_FT2_VOLTAGE_TUNING_ENABLED));
    cJSON_AddBoolToObject(param, "pid_autofanspeed", nvs_config_get_bool(NVS_CONFIG_AUTO_FAN_SPEED));
    cJSON_AddNumberToObject(param, "pid_temptarget", nvs_config_get_u16(NVS_CONFIG_TEMP_TARGET));
    cJSON_AddNumberToObject(param, "pid_manualFanSpeed", nvs_config_get_u16(NVS_CONFIG_MANUAL_FAN_SPEED));
    cJSON_AddBoolToObject(param, "is_finished", result.finished);
    cJSON_AddBoolToObject(param, "is_success", result.success);
    cJSON_AddNumberToObject(param, "error_code", result.error_code);
    const GlobalState *state = factory_session_get_global_state();
    const bool running = state && state->SELF_TEST_MODULE.is_active && state->SELF_TEST_MODULE.is_offline &&
                         !state->SELF_TEST_MODULE.is_all_finished;
    float initial = running ? startup_cooling_get_initial(state)
                            : (result.ambi_temp_init_valid ? result.ambi_temp_init : NAN);
    factory_add_aging_diagnostics(param, result.error_msg, initial, false, 0);
    factory_add_ft2_rise_config(param, &cfg.rise);
    cJSON_AddFloatToObject(param, "last_power", result.last_power_w);
    cJSON_AddFloatToObject(param, "last_ghs", result.last_ghs);
    cJSON_AddNumberToObject(param, "aging_elapsed", result.elapsed_s);
    return param;
}

static cJSON *factory_build_ft_config_param(void)
{
    FinalTestConfig cfg;
    FinalTestResult result;
    cJSON *param = cJSON_CreateObject();

    if (param == NULL || factory_settings_load_final(&cfg) != ESP_OK ||
        factory_settings_load_final_result(&result) != ESP_OK) {
        cJSON_Delete(param);
        return NULL;
    }

    cJSON_AddNumberToObject(param, "time", cfg.duration_min);
    cJSON_AddFloatToObject(param, "freq", cfg.freq_mhz);
    cJSON_AddNumberToObject(param, "vol", cfg.voltage_mv);
    cJSON_AddFloatToObject(param, "power_min", cfg.power_min_w);
    cJSON_AddFloatToObject(param, "power_max", cfg.power_max_w);
    cJSON_AddFloatToObject(param, "ghs_min", cfg.ghs_min);
    cJSON_AddFloatToObject(param, "ghs_max", cfg.ghs_max);
    cJSON_AddFloatToObject(param, "errorPercentage_min", cfg.error_percentage_min);
    cJSON_AddFloatToObject(param, "errorPercentage_max", cfg.error_percentage_max);
    cJSON_AddNumberToObject(param, "errorPercentage_delay", cfg.error_percentage_delay_s);
    cJSON_AddNumberToObject(param, "error_percentage_target_err_count",
                            cfg.error_percentage_target_err_count);
    cJSON_AddFloatToObject(param, "error_percentage_hashrate_min",
                           cfg.error_percentage_hashrate_min);
    cJSON_AddNumberToObject(param, "power_target_err_count", cfg.power_target_err_count);
    cJSON_AddNumberToObject(param, "fan_rpm_min", cfg.fan_rpm_min);
    cJSON_AddNumberToObject(param, "fan_rpm_max", cfg.fan_rpm_max);
    cJSON_AddNumberToObject(param, "fan_target_err_count", cfg.fan_target_err_count);
    cJSON_AddNumberToObject(param, "pool_detect_timeout", cfg.pool_detect_timeout_s);
    cJSON_AddNumberToObject(param, "wifi_disconnect_timeout", cfg.wifi_disconnect_timeout_s);
    cJSON_AddNumberToObject(param, "target_temp", cfg.target_temp_c);
    cJSON_AddNumberToObject(param, "temp_target_err_count", cfg.temp_target_err_count);
    cJSON_AddBoolToObject(param, "temp_history_enabled", cfg.temp_history_enabled);
    cJSON_AddNumberToObject(param, "temp_history_interval_s", cfg.temp_history_interval_s);
    cJSON_AddBoolToObject(param, "is_auto_clear", cfg.auto_clear);
    cJSON_AddNumberToObject(param, "startup_cooling_s", cfg.startup_cooling_s);
    cJSON_AddNumberToObject(param, "startup_cooling_mode", cfg.startup_cooling_mode);
    cJSON_AddNumberToObject(param, "startup_cooling_temp_c", cfg.startup_cooling_temp_c);
    cJSON_AddNumberToObject(param, "vtEvalSec", nvs_config_get_u16(NVS_CONFIG_FACTORY_FINAL_TEST_VOLTAGE_TUNING_EVAL_S));
    voltage_tuning_config_add_json(param, VT_CONFIG_FT);
    cJSON_AddBoolToObject(param, "voltageTuningEnabled", nvs_config_get_bool(NVS_CONFIG_FACTORY_FINAL_TEST_VOLTAGE_TUNING_ENABLED));
    cJSON_AddBoolToObject(param, "pid_autofanspeed", nvs_config_get_bool(NVS_CONFIG_AUTO_FAN_SPEED));
    cJSON_AddNumberToObject(param, "pid_temptarget", nvs_config_get_u16(NVS_CONFIG_TEMP_TARGET));
    cJSON_AddNumberToObject(param, "pid_manualFanSpeed", nvs_config_get_u16(NVS_CONFIG_MANUAL_FAN_SPEED));
    cJSON_AddBoolToObject(param, "is_finished", result.finished);
    cJSON_AddBoolToObject(param, "is_success", result.success);
    cJSON_AddFloatToObject(param, "last_power", result.last_power_w);
    cJSON_AddFloatToObject(param, "last_ghs", result.last_ghs);
    return param;
}

static void factory_cmd_cur_status(uint32_t tick, const char *cmd)
{
    factory_test_mode_t active_mode = factory_session_get_active_mode();
    bool final_test_mode = active_mode == FACTORY_TEST_MODE_FT ||
                           active_mode == FACTORY_TEST_MODE_FT2;
    factory_test_item_t current_item = TEST_WAIT_SIGNAL;
    factory_test_result_t current_result;
    FactoryTelemetry telemetry;

    if (!final_test_mode &&
        !factory_session_get_current_result(&current_item, &current_result)) {
        factory_send_cmd_response(tick, cmd, false, ERR_INVALID_STATE, NULL);
        return;
    }

    cJSON *param = cJSON_CreateObject();
    if (!param) {
        factory_send_cmd_response(tick, cmd, false, ERR_INVALID_PARAM, NULL);
        return;
    }

    char sn[32];
    char duid[DUID_RAW_LEN + 1];
    telemetry = factory_session_get_telemetry();
    factory_get_sn(sn, sizeof(sn));
    factory_get_duid(duid, sizeof(duid));
    cJSON_AddStringToObject(param, "sn", sn);
    cJSON_AddStringToObject(param, "duid", duid);
    cJSON_AddStringToObject(param, "mode", factory_test_mode_to_str(active_mode));
    if (!final_test_mode) {
        cJSON_AddStringToObject(param, "item", factory_test_item_to_str(current_item));
        cJSON_AddStringToObject(param, "progress", factory_progress_to_str(current_result.progress));
        cJSON_AddNumberToObject(param, "code", current_result.code);
        cJSON_AddFloatToObject(param, "c_value", current_result.value);
    } else {
        GlobalState *state = factory_session_get_global_state();
        SelfTestModule *test = state != NULL ? &state->SELF_TEST_MODULE : NULL;
        factory_test_progress_t progress = TEST_PROGRESS_NONE;
        if (test != NULL && test->is_active) {
            progress = test->is_all_finished
                           ? (test->is_success ? TEST_PROGRESS_PASS : TEST_PROGRESS_FAILED)
                           : TEST_PROGRESS_START;
        }
        cJSON_AddStringToObject(param, "item", factory_test_mode_to_str(active_mode));
        cJSON_AddStringToObject(param, "progress", factory_progress_to_str(progress));
        cJSON_AddNumberToObject(param, "code", test != NULL ? test->error_code : 0);
        cJSON_AddNumberToObject(param, "c_value", test != NULL ? test->aging_elapsed_seconds : 0);
    }
    cJSON_AddFloatToObject(param, "asic_temp_c", telemetry.asic_temp_c);
    if (isfinite(telemetry.ambi_temp)) {
        cJSON_AddFloatToObject(param, "ambi_temp", telemetry.ambi_temp);
    } else {
        cJSON_AddNullToObject(param, "ambi_temp");
    }
    cJSON_AddNumberToObject(param, "fan_speed_rpm", telemetry.fan_speed_rpm);
    cJSON_AddNumberToObject(param, "core_voltage_mv", telemetry.core_voltage_mv);
    cJSON_AddFloatToObject(param, "core_power_w", telemetry.core_power_w);
    cJSON_AddNumberToObject(param, "rssi", telemetry.rssi);
    factory_send_cmd_response(tick, cmd, true, 0, param);
}

static bool factory_parse_temperature_history_param(void *root_ptr,
                                                    uint32_t *out_offset,
                                                    uint32_t *out_limit)
{
    cJSON *root = (cJSON *)root_ptr;
    cJSON *param;
    cJSON *value;

    if (root == NULL || out_offset == NULL || out_limit == NULL) {
        return false;
    }
    *out_offset = 0;
    *out_limit = 128;

    param = cJSON_GetObjectItem(root, "param");
    if (param == NULL) {
        return true;
    }
    if (!cJSON_IsObject(param)) {
        return false;
    }

    value = cJSON_GetObjectItem(param, "offset");
    if (value != NULL) {
        if (!cJSON_IsNumber(value) || value->valuedouble < 0.0 ||
            value->valuedouble > (double)UINT32_MAX ||
            (double)(uint32_t)value->valuedouble != value->valuedouble) {
            return false;
        }
        *out_offset = (uint32_t)value->valuedouble;
    }

    value = cJSON_GetObjectItem(param, "limit");
    if (value != NULL) {
        if (!cJSON_IsNumber(value) || value->valuedouble < 1.0 ||
            value->valuedouble > (double)AGING_TEMP_HISTORY_PAGE_MAX_SAMPLES ||
            (double)(uint32_t)value->valuedouble != value->valuedouble) {
            return false;
        }
        *out_limit = (uint32_t)value->valuedouble;
    }
    return true;
}

bool factory_command_query_execute(uint32_t tick, const char *cmd, void *root_ptr)
{
    if (strcmp(cmd, "/factory/protocol_status") == 0) {
        cJSON *param = factory_build_protocol_status_param();
        if (param == NULL) {
            factory_send_cmd_response(tick, cmd, false, ERR_NO_MEMORY, NULL);
        } else {
            factory_send_cmd_response(tick, cmd, true, ERR_OK, param);
        }
        return true;
    }

    if (strcmp(cmd, "/factory/status") == 0) {
        cJSON *param = factory_build_test_status_param();
        if (param == NULL) {
            factory_send_cmd_response(tick, cmd, false, ERR_NO_MEMORY, NULL);
            return true;
        }
        factory_send_cmd_response(tick, cmd, true, ERR_OK, param);
        return true;
    }

    if (strcmp(cmd, "/factory/cur_status") == 0) {
        factory_cmd_cur_status(tick, cmd);
        return true;
    }

    if (strcmp(cmd, "/factory/info") == 0) {
        cJSON *param = factory_build_info_param();
        factory_send_cmd_response(tick, cmd, true, ERR_OK, param);
        return true;
    }

    if (strcmp(cmd, "/factory/ft_result") == 0) {
        cJSON *param = factory_build_ft_result_param(factory_session_get_global_state(), NULL);
        if (param == NULL) {
            factory_send_cmd_response(tick, cmd, false, ERR_NO_MEMORY, NULL);
        } else {
            factory_send_cmd_response(tick, cmd, true, ERR_OK, param);
        }
        return true;
    }

    if (strcmp(cmd, "/factory/ft2_result") == 0) {
        cJSON *param = factory_build_ft2_result_param();
        if (param == NULL) {
            factory_send_cmd_response(tick, cmd, false, ERR_NO_MEMORY, NULL);
        } else {
            factory_send_cmd_response(tick, cmd, true, ERR_OK, param);
        }
        return true;
    }

    if (strcmp(cmd, "/factory/temperature_history") == 0) {
        uint32_t offset;
        uint32_t limit;
        cJSON *param = NULL;
        esp_err_t err;

        if (!factory_parse_temperature_history_param(root_ptr, &offset, &limit)) {
            factory_send_cmd_response(tick, cmd, false, ERR_INVALID_PARAM, NULL);
            return true;
        }
        err = factory_build_temperature_history_param(offset, limit, &param);
        if (err != ESP_OK) {
            factory_send_cmd_response(tick, cmd, false,
                                      err == ESP_ERR_NO_MEM ? ERR_NO_MEMORY : ERR_INVALID_STATE,
                                      NULL);
        } else {
            factory_send_cmd_response(tick, cmd, true, ERR_OK, param);
        }
        return true;
    }

    if (strcmp(cmd, "/factory/config_get") == 0) {
        cJSON *param = factory_build_pt_config_param();
        if (param == NULL) {
            factory_send_cmd_response(tick, cmd, false, ERR_NO_MEMORY, NULL);
        } else {
            factory_send_cmd_response(tick, cmd, true, ERR_OK, param);
        }
        return true;
    }

    if (strcmp(cmd, "/factory/config_ft2_get") == 0) {
        cJSON *param = factory_build_ft2_config_param();
        if (param == NULL) {
            factory_send_cmd_response(tick, cmd, false, ERR_NO_MEMORY, NULL);
        } else {
            factory_send_cmd_response(tick, cmd, true, ERR_OK, param);
        }
        return true;
    }

    if (strcmp(cmd, "/factory/config_ft_get") == 0) {
        cJSON *param = factory_build_ft_config_param();
        if (param == NULL) {
            factory_send_cmd_response(tick, cmd, false, ERR_NO_MEMORY, NULL);
        } else {
            factory_send_cmd_response(tick, cmd, true, ERR_OK, param);
        }
        return true;
    }

    if (strcmp(cmd, "/factory/fan_calibrate_result") == 0) {
        cJSON *param = factory_build_fan_calibrate_result_param();
        if (param == NULL) {
            factory_send_cmd_response(tick, cmd, false, ERR_INVALID_STATE, NULL);
        } else {
            factory_send_cmd_response(tick, cmd, true, ERR_OK, param);
        }
        return true;
    }

    if (strcmp(cmd, "/factory/sn_get") == 0) {
        cJSON *obj = cJSON_CreateObject();
        char sn[SN_EFUSE_SN_BUFFER_SIZE] = {0};
        esp_err_t ret = sn_efuse_read(sn);
        if (ret == ESP_OK && obj != NULL) {
            cJSON_AddStringToObject(obj, "sn", sn);
            factory_send_cmd_response(tick, cmd, true, ERR_INVALID_STATE, obj);
        } else {
            if (obj) {
                cJSON_Delete(obj);
            }
            factory_send_cmd_response(tick, cmd, false, ERR_INVALID_STATE, NULL);
        }
        return true;
    }

    if (strcmp(cmd, "/factory/duid_get") == 0) {
        cJSON *obj = cJSON_CreateObject();
        char *duid = nvs_config_get_string(NVS_CONFIG_DUID);
        if (duid) {
            cJSON_AddStringToObject(obj, "duid", duid);
            factory_send_cmd_response(tick, cmd, true, ERR_INVALID_STATE, obj);
            free(duid);
        } else {
            if (obj) {
                cJSON_Delete(obj);
            }
            factory_send_cmd_response(tick, cmd, true, ERR_INVALID_STATE, NULL);
        }
        return true;
    }

    return false;
}
