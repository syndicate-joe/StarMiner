/*************************************************************************
    > File Name: factory_protocol.c
    > Author: vincent
    > Mail: vincent@vincent.mail
    > Created Time: Fri Jan 23 11:11:10 2026
 ************************************************************************/

#include <stdio.h>
#include <string.h>

#include "cJSON.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_log.h"
#include "esp_system.h"

#include "self_test/errcode.h"
#include "self_test/factory_protocol.h"
#include "factory/factory_commands.h"
#include "factory/factory_command_utils.h"
#include "factory/factory_session.h"
#include "factory/factory_settings.h"
#include "nvs_config.h"

extern cJSON *cJSON_AddFloatToObject(cJSON * const object, const char * const name, const float number);
extern cJSON *cJSON_CreateFloat(float number);

static bool factory_session_ready(void)
{
    return factory_session_results() != NULL && factory_session_get_global_state() != NULL;
}

static void factory_protocol_handle_restart_only(uint32_t tick, const char *cmd, cJSON *root)
{
    cJSON *param = cJSON_GetObjectItem(root, "param");

    if (param != NULL && !cJSON_IsObject(param)) {
        factory_send_cmd_response(tick, cmd, false, ERR_INVALID_PARAM, NULL);
        return;
    }

    if (param != NULL) {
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
    }

    nvs_config_set_bool(NVS_CONFIG_SELF_TEST, true);
    factory_send_cmd_response(tick, cmd, true, ERR_OK, NULL);
    vTaskDelay(pdMS_TO_TICKS(1000));
    esp_restart();
}

static uint16_t factory_current_report_seq(void)
{
    return factory_session_get_report_seq(true);
}

static void factory_update_screen_message(factory_test_item_t item, int16_t code)
{
    char message[128];

    snprintf(message, sizeof(message), "%s - %d", factory_test_item_to_str(item), code);
    factory_session_set_screen_message(message);
}

static void factory_add_detail_if_available(cJSON *obj, factory_test_item_t item)
{
    char detail_json[FACTORY_TEST_DETAIL_JSON_LEN];
    cJSON *detail = NULL;

    if (obj == NULL || !factory_session_copy_detail(item, detail_json, sizeof(detail_json))) {
        return;
    }

    detail = cJSON_Parse(detail_json);
    if (detail != NULL && cJSON_IsObject(detail)) {
        cJSON_AddItemToObject(obj, "detail", detail);
    } else {
        cJSON_Delete(detail);
    }
}

const char *factory_test_item_to_str(factory_test_item_t item)
{
    switch (item) {
        case TEST_WAIT_SIGNAL: return "WAIT_SIGNAL";
        case TEST_PSRAM: return "PSRAM";
        case TEST_SCREEN: return "SCREEN";
        case TEST_PERIPHERALS: return "PERIPHERALS";
        case TEST_POWER: return "POWER";
        case TEST_ASIC: return "ASIC";
        case TEST_FAN: return "FAN";
        case TEST_INPUT: return "INPUT";
        case TEST_SN: return "SN";
        case TEST_CONFIRM: return "CONFIRM";
        case TEST_ALL: return "ALL";
        default: return "UNKNOWN";
    }
}

const char *factory_progress_to_str(factory_test_progress_t p)
{
    switch (p) {
        case TEST_PROGRESS_START: return "START";
        case TEST_PROGRESS_PASS: return "PASS";
        case TEST_PROGRESS_FAILED: return "FAILED";
        default: return "NONE";
    }
}

void factory_protocol_init(void *pvParameters)
{
    if (factory_session_init((GlobalState *)pvParameters) != ESP_OK) {
        ESP_LOGE("FACTORY_PROTOCOL", "init factory session failed");
        return;
    }
}

void factory_test_update_start()
{
    factory_test_result_t all_result;

    if (!factory_session_set_result(TEST_ALL, TEST_PROGRESS_START, TEST_NODE, 0) ||
        !factory_session_get_result(TEST_ALL, &all_result)) {
        ESP_LOGE("FACTORY_PROTOCOL", "factory session not ready");
        return;
    }

    factory_send_auto_report(factory_current_report_seq(), TEST_ALL, TEST_ITEM_MAX - 1, TEST_ALL, all_result.progress, all_result.code);
}

void factory_test_update_finish_pass()
{
    factory_test_result_t all_result;

    if (!factory_session_set_result(TEST_ALL, TEST_PROGRESS_PASS, TEST_OK, 0) ||
        !factory_session_get_result(TEST_ALL, &all_result)) {
        ESP_LOGE("FACTORY_PROTOCOL", "factory session not ready");
        return;
    }

    factory_send_auto_report(factory_current_report_seq(), TEST_ALL, TEST_ITEM_MAX - 1, TEST_ALL, all_result.progress, all_result.code);
    factory_update_screen_message(TEST_ALL, all_result.code);
}

void factory_test_update_finish_failed()
{
    factory_test_item_t current_item = factory_session_get_current_item();
    factory_test_result_t all_result;
    factory_test_result_t current_result;

    if (!factory_session_set_result(TEST_ALL, TEST_PROGRESS_FAILED, TEST_OK, 0) ||
        !factory_session_get_result(TEST_ALL, &all_result) ||
        !factory_session_get_result(current_item, &current_result)) {
        ESP_LOGE("FACTORY_PROTOCOL", "factory session not ready");
        return;
    }

    factory_session_set_current_item(current_item);
    factory_send_auto_report(factory_current_report_seq(), TEST_ALL, TEST_ITEM_MAX - 1, TEST_ALL, all_result.progress, all_result.code);
    factory_update_screen_message(current_item, current_result.code);
}

void factory_test_update(factory_test_item_t item, factory_test_progress_t progress, int16_t code, double value)
{
    if (!factory_session_set_result(item, progress, code, value)) {
        ESP_LOGE("FACTORY_PROTOCOL", "factory session not ready");
        return;
    }

    factory_send_auto_report(factory_current_report_seq(), item, TEST_ITEM_MAX - 1, item, progress, code);
    factory_update_screen_message(item, code);
}

void factory_test_update_item(factory_test_item_t item)
{
    factory_test_result_t result;

    if (!factory_session_get_result(item, &result)) {
        ESP_LOGE("FACTORY_PROTOCOL", "factory session not ready");
        return;
    }

    factory_send_auto_report(factory_current_report_seq(), item, TEST_ITEM_MAX - 1, item, result.progress, result.code);
}

factory_test_progress_t factory_test_get_progress(factory_test_item_t item)
{
    factory_test_result_t result;

    if (!factory_session_get_result(item, &result)) {
        ESP_LOGE("FACTORY_PROTOCOL", "factory session not ready");
        return TEST_PROGRESS_NONE;
    }

    return result.progress;
}

int16_t factory_test_get_cur_code()
{
    factory_test_result_t result;

    if (!factory_session_get_current_result(NULL, &result)) {
        ESP_LOGE("FACTORY_PROTOCOL", "factory session not ready");
        return -1;
    }

    return result.code;
}

int16_t factory_test_get_code(factory_test_item_t item)
{
    factory_test_result_t result;

    if (!factory_session_get_result(item, &result)) {
        ESP_LOGE("FACTORY_PROTOCOL", "factory session not ready");
        return -1;
    }

    return result.code;
}

bool factory_test_should_skip(factory_test_item_t item)
{
    FactorySkipConfig skip_cfg;

    if (!factory_session_ready()) {
        return false;
    }

    memset(&skip_cfg, 0, sizeof(skip_cfg));
    factory_settings_load_skip(&skip_cfg);

    if (item == TEST_SCREEN) {
        return skip_cfg.skip_screen;
    }
    if (item == TEST_FAN) {
        return skip_cfg.skip_fan;
    }

    return false;
}

void factory_test_set_skip_items(const char *skip_items_csv)
{
    FactorySkipConfig cfg;

    if (!factory_session_ready()) {
        return;
    }

    memset(&cfg, 0, sizeof(cfg));
    if (skip_items_csv != NULL) {
        if (strstr(skip_items_csv, "SCREEN") != NULL) {
            cfg.skip_screen = true;
        }
        if (strstr(skip_items_csv, "FAN") != NULL) {
            cfg.skip_fan = true;
        }
    }

    factory_settings_save_skip(&cfg);
}

void factory_send_auto_report(uint32_t tick, uint16_t id, uint16_t num,
                              factory_test_item_t item,
                              factory_test_progress_t progress,
                              int16_t code)
{
    factory_test_result_t result;
    FactoryTelemetry telemetry = factory_session_get_telemetry();
    cJSON *root = cJSON_CreateObject();

    if (root == NULL || !factory_session_get_result(item, &result)) {
        cJSON_Delete(root);
        return;
    }

    cJSON_AddNumberToObject(root, "tick", tick);
    cJSON_AddNumberToObject(root, "id", id);
    cJSON_AddNumberToObject(root, "num", num);
    cJSON_AddStringToObject(root, "item", factory_test_item_to_str(item));
    cJSON_AddStringToObject(root, "progress", factory_progress_to_str(progress));
    cJSON_AddNumberToObject(root, "code", code);
    cJSON_AddFloatToObject(root, "c_value", result.value);
    cJSON_AddFloatToObject(root, "asic_temp_c", telemetry.asic_temp_c);
    cJSON_AddNumberToObject(root, "fan_speed_rpm", telemetry.fan_speed_rpm);
    cJSON_AddNumberToObject(root, "core_voltage_mv", telemetry.core_voltage_mv);
    cJSON_AddFloatToObject(root, "core_power_w", telemetry.core_power_w);
    cJSON_AddNumberToObject(root, "rssi", telemetry.rssi);
    if (progress == TEST_PROGRESS_PASS || progress == TEST_PROGRESS_FAILED) {
        factory_add_detail_if_available(root, item);
    }

    char *out = cJSON_PrintUnformatted(root);
    if (out != NULL) {
        printf("%s\n", out);
        free(out);
    } else {
        printf("{\"tick\":%u,\"item\":\"%s\",\"progress\":\"FAILED\",\"code\":-100}\n",
               (unsigned)tick,
               factory_test_item_to_str(item));
    }
    cJSON_Delete(root);
}

void factory_protocol_handle_json(const char *json_str)
{
    cJSON *root = cJSON_Parse(json_str);
    if (!root) {
        return;
    }

    cJSON *tick = cJSON_GetObjectItem(root, "tick");
    cJSON *cmd = cJSON_GetObjectItem(root, "cmd");

    if (!cJSON_IsNumber(tick) || !cJSON_IsString(cmd)) {
        cJSON_Delete(root);
        return;
    }

    if (!factory_session_ready()) {
        if (strcmp(cmd->valuestring, "/factory/restart") == 0) {
            factory_protocol_handle_restart_only((uint32_t)tick->valuedouble, cmd->valuestring, root);
        }
        cJSON_Delete(root);
        return;
    }

    factory_commands_execute((uint32_t)tick->valuedouble, cmd->valuestring, root);
    cJSON_Delete(root);
}

void factory_protocol_update_asic_info(float temp_c, uint16_t fan_speed, uint16_t core_voltage_mv, float power, int8_t rssi, bool send_now)
{
    factory_test_item_t current_item = TEST_WAIT_SIGNAL;
    factory_test_result_t current_result;
    factory_test_result_t all_result;

    if (!factory_session_get_current_result(&current_item, &current_result) ||
        !factory_session_get_result(TEST_ALL, &all_result)) {
        ESP_LOGE("FACTORY_PROTOCOL", "factory session not ready");
        return;
    }

    factory_session_set_telemetry(temp_c, fan_speed, core_voltage_mv, power, rssi);
    if (send_now) {
        factory_send_auto_report(factory_current_report_seq(), current_item, TEST_ITEM_MAX - 1, current_item, current_result.progress, current_result.code);
    }
}
