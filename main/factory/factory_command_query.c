#include <stdlib.h>
#include <string.h>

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
#include "device_config.h"
#include "duid.h"
#include "sn_efuse.h"
#include "power_profile.h"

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
    FinalTestConfig final_cfg;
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

    memset(&pt_cfg, 0, sizeof(pt_cfg));
    memset(&final_cfg, 0, sizeof(final_cfg));
    factory_settings_load_pt(&pt_cfg);
    factory_settings_load_final(&final_cfg);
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
#if CONFIG_EFUSE_BACKFILL_ONLY
    cJSON_AddStringToObject(param, "power_profile", power_profile_get());
#endif
    cJSON_AddNumberToObject(param, "vol", final_cfg.voltage_mv);
    cJSON_AddFloatToObject(param, "freq", final_cfg.freq_mhz);
    cJSON_AddNumberToObject(param, "fan_min", pt_cfg.fan_min_rpm);
    cJSON_AddNumberToObject(param, "fan_max", pt_cfg.fan_max_rpm);
    cJSON_AddNumberToObject(param, "power_min", pt_cfg.power_min_w);
    cJSON_AddNumberToObject(param, "power_max", pt_cfg.power_max_w);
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

    cJSON_AddBoolToObject(param, "factory", is_self_test_flag_set);
    cJSON_AddBoolToObject(param, "test_active", all_result.progress == TEST_PROGRESS_START);
    cJSON_AddBoolToObject(param, "test_finish", all_result.progress == TEST_PROGRESS_PASS || all_result.progress == TEST_PROGRESS_FAILED);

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

    cJSON_AddItemToObject(param, "test_result", arr);
    return param;
}

static void factory_cmd_cur_status(uint32_t tick, const char *cmd)
{
    factory_test_item_t current_item = TEST_WAIT_SIGNAL;
    factory_test_result_t current_result;
    FactoryTelemetry telemetry;

    if (!factory_session_get_current_result(&current_item, &current_result)) {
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
    cJSON_AddStringToObject(param, "item", factory_test_item_to_str(current_item));
    cJSON_AddStringToObject(param, "progress", factory_progress_to_str(current_result.progress));
    cJSON_AddNumberToObject(param, "code", current_result.code);
    cJSON_AddFloatToObject(param, "c_value", current_result.value);
    cJSON_AddFloatToObject(param, "asic_temp_c", telemetry.asic_temp_c);
    cJSON_AddNumberToObject(param, "fan_speed_rpm", telemetry.fan_speed_rpm);
    cJSON_AddNumberToObject(param, "core_voltage_mv", telemetry.core_voltage_mv);
    cJSON_AddFloatToObject(param, "core_power_w", telemetry.core_power_w);
    cJSON_AddNumberToObject(param, "rssi", telemetry.rssi);
    factory_send_cmd_response(tick, cmd, true, 0, param);
}

bool factory_command_query_execute(uint32_t tick, const char *cmd, void *root_ptr)
{
    (void)root_ptr;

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
