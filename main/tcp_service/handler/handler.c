/*************************************************************************
	> File Name: status_handler.c
	> Author: vincent
	> Mail: vincent@vincent.mail 
	> Created Time: Thu 16 Jan 2025 04:02:47 AM UTC
 ************************************************************************/

#include <string.h>
#include <stdlib.h>
#include <math.h>
#include "cJSON.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "app_version.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "errcode.h"
#include "tcp_handler.h"
#include "request_guard.h"
#include "nvs_config.h"
#include "voltage_tuning_config.h"
#include "http_client/http_client.h"
#include "mqtt/mqtt_client.h"
#include "thermal.h"
#include "system.h"
#include "startup_cooling.h"
#include "device_config.h"
#include "display.h"
#include "tasks/power_management_task.h"
#include "upgrade/upgrade_manager.h"

char *http_payload_build_heart(void);
static const char *TAG = "tcp_handler_impl";
#define SCHEDULE_SLOT_COUNT 6
#define RESTART_FEEDBACK_DELAY_MS 3000

static bool external_restart_is_blocked(void)
{
    GlobalState *global_state = tcp_handler_get_global_state();
    return (global_state && global_state->SYSTEM_MODULE.is_firmware_update) || upgrade_manager_is_busy();
}

static void add_external_restart_result(cJSON *obj, bool blocked)
{
    const int code = blocked ? ERR_BUSY : ERR_OK;
    cJSON_AddItemToObject(obj, "code", cJSON_CreateNumber(code));
    cJSON_AddItemToObject(obj, "msg", cJSON_CreateString(err_str(code)));
}

static bool config_key_is_password(NvsConfigKey key)
{
    return key == NVS_CONFIG_WIFI_PASS || key == NVS_CONFIG_STRATUM_PASS ||
           key == NVS_CONFIG_FALLBACK_STRATUM_PASS;
}

static bool config_find_setting(const char *name, NvsConfigKey *key_out, Settings **setting_out)
{
    if (!name || !name[0]) {
        return false;
    }

    for (NvsConfigKey key = 0; key < NVS_CONFIG_COUNT; key++) {
        Settings *setting = nvs_config_get_settings(key);
        if (!setting || !setting->rest_name) {
            continue;
        }
        if (strcmp(setting->rest_name, name) == 0) {
            if (key_out) {
                *key_out = key;
            }
            if (setting_out) {
                *setting_out = setting;
            }
            return true;
        }
    }
    return false;
}

static bool config_number_is_integer(const cJSON *item)
{
    return cJSON_IsNumber(item) && isfinite(item->valuedouble) && trunc(item->valuedouble) == item->valuedouble;
}

static bool config_validate_value(NvsConfigKey key, const Settings *setting, const cJSON *item)
{
    if (!setting || !item) {
        return false;
    }

    switch (setting->type) {
        case TYPE_STR: {
            if (!cJSON_IsString(item) || !item->valuestring) {
                return false;
            }
            size_t len = strlen(item->valuestring);
            if (len < (size_t)setting->min || len > (size_t)setting->max) {
                return false;
            }
            break;
        }
        case TYPE_U16:
            if (!config_number_is_integer(item) ||
                item->valuedouble < setting->min || item->valuedouble > setting->max ||
                item->valuedouble < 0.0 || item->valuedouble > UINT16_MAX) {
                return false;
            }
            break;
        case TYPE_I32:
            if (!config_number_is_integer(item) ||
                item->valuedouble < setting->min || item->valuedouble > setting->max ||
                item->valuedouble < INT32_MIN || item->valuedouble > INT32_MAX) {
                return false;
            }
            break;
        case TYPE_U64:
            if (!config_number_is_integer(item) || item->valuedouble < 0.0 ||
                item->valuedouble < setting->min || item->valuedouble > setting->max) {
                return false;
            }
            break;
        case TYPE_FLOAT:
            if (!cJSON_IsNumber(item) || !isfinite(item->valuedouble) ||
                item->valuedouble < setting->min || item->valuedouble > setting->max) {
                return false;
            }
            break;
        case TYPE_BOOL: {
            bool bool_value = cJSON_IsBool(item);
            bool number_value = config_number_is_integer(item) &&
                                (item->valuedouble == 0.0 || item->valuedouble == 1.0);
            if (!bool_value && !number_value) {
                return false;
            }
            int value = cJSON_IsTrue(item) ? 1 : (cJSON_IsFalse(item) ? 0 : item->valueint);
            if (value < setting->min || value > setting->max) {
                return false;
            }
            break;
        }
        default:
            return false;
    }

    if ((key == NVS_CONFIG_STRATUM_COIN_TYPE || key == NVS_CONFIG_FALLBACK_STRATUM_COIN_TYPE) &&
        !nvs_config_coin_type_valid(item->valuestring)) {
        return false;
    }
    if (key == NVS_CONFIG_DISPLAY && get_display_config(item->valuestring) == NULL) {
        return false;
    }
    if (key == NVS_CONFIG_ROTATION &&
        item->valueint != 0 && item->valueint != 90 && item->valueint != 180 && item->valueint != 270) {
        return false;
    }
    return true;
}

static void config_set_value(NvsConfigKey key, const Settings *setting, const cJSON *item)
{
    switch (setting->type) {
        case TYPE_STR:
            if (!(config_key_is_password(key) && request_guard_is_mask(item->valuestring))) {
                nvs_config_set_string(key, item->valuestring);
            }
            break;
        case TYPE_U16:
            nvs_config_set_u16(key, (uint16_t)item->valuedouble);
            break;
        case TYPE_I32:
            nvs_config_set_i32(key, (int32_t)item->valuedouble);
            break;
        case TYPE_U64:
            nvs_config_set_u64(key, (uint64_t)item->valuedouble);
            break;
        case TYPE_FLOAT:
            nvs_config_set_float(key, (float)item->valuedouble);
            break;
        case TYPE_BOOL:
            nvs_config_set_bool(key, cJSON_IsTrue(item) || (cJSON_IsNumber(item) && item->valueint != 0));
            break;
    }
}

static bool config_add_current_value(cJSON *param, NvsConfigKey key, const Settings *setting)
{
    switch (setting->type) {
        case TYPE_STR: {
            char *value = nvs_config_get_string(key);
            cJSON *node = cJSON_CreateString(config_key_is_password(key) ? request_guard_masked(value) : (value ? value : ""));
            free(value);
            return node && cJSON_AddItemToObject(param, setting->rest_name, node);
        }
        case TYPE_U16:
            return cJSON_AddNumberToObject(param, setting->rest_name, nvs_config_get_u16(key)) != NULL;
        case TYPE_I32:
            return cJSON_AddNumberToObject(param, setting->rest_name, nvs_config_get_i32(key)) != NULL;
        case TYPE_U64:
            return cJSON_AddNumberToObject(param, setting->rest_name, (double)nvs_config_get_u64(key)) != NULL;
        case TYPE_FLOAT:
            return cJSON_AddNumberToObject(param, setting->rest_name, nvs_config_get_float(key)) != NULL;
        case TYPE_BOOL:
            return cJSON_AddBoolToObject(param, setting->rest_name, nvs_config_get_bool(key)) != NULL;
        default:
            return false;
    }
}

static tcpHandlerResult_t config_build_response(uint8_t type,
                                                uint32_t tick,
                                                const char *path,
                                                int code,
                                                cJSON *param)
{
    tcpHandlerResult_t result = {0};
    cJSON *root = tcp_createJsonHead(path, tick);
    if (!root) {
        cJSON_Delete(param);
        return result;
    }

    cJSON_AddNumberToObject(root, "code", code);
    cJSON_AddStringToObject(root, "msg", err_str(code));
    if (param) {
        cJSON_AddItemToObject(root, "param", param);
    }

    if (type == TH_TYPE_HTTP_GET || type == TH_TYPE_HTTP_POST) {
        result.Result = tcp_json_to_http_response(root, 200);
    } else {
        result.Result = cJSON_PrintUnformatted(root);
    }
    result.Size = result.Result ? strlen(result.Result) : 0;
    cJSON_Delete(root);
    return result;
}

tcpHandlerResult_t doConfigSetFunc(const uint8_t type,
                                   const uint32_t tick,
                                   const char *path,
                                   const char *body)
{
    cJSON *root = body ? cJSON_Parse(body) : NULL;
    if (!cJSON_IsObject(root) || !root->child) {
        cJSON_Delete(root);
        return config_build_response(type, tick, path, ERR_INVALID_PARAM, NULL);
    }

    for (cJSON *item = root->child, *next; item; item = next) {
        next = item->next;
        NvsConfigKey key;
        Settings *setting = NULL;
        if (!config_find_setting(item->string, &key, &setting)) {
            // Only registered fields may reach the shared tuning configuration parser.
            cJSON_Delete(cJSON_DetachItemViaPointer(root, item));
            continue;
        }
        if (item != cJSON_GetObjectItemCaseSensitive(root, item->string) ||
            !config_validate_value(key, setting, item)) {
            ESP_LOGW(TAG, "config_set invalid parameter: %s", item->string ? item->string : "(null)");
            cJSON_Delete(root);
            return config_build_response(type, tick, path, ERR_INVALID_PARAM, NULL);
        }
    }

    VoltageTuningConfig tuning;
    const char *tuning_error = voltage_tuning_config_apply(tcp_handler_get_global_state(), VT_CONFIG_NORMAL,
                                                           root, UINT16_MAX, &tuning);
    if (tuning_error) {
        cJSON_Delete(root);
        return config_build_response(type, tick, path,
                                     strcmp(tuning_error, "storage_error") == 0 ? ERR_FAIL : ERR_INVALID_PARAM, NULL);
    }

    for (cJSON *item = root->child; item; item = item->next) {
        NvsConfigKey key;
        Settings *setting = NULL;
        if (config_find_setting(item->string, &key, &setting) &&
            key != NVS_CONFIG_ASIC_VOLTAGE && key != NVS_CONFIG_ASIC_FREQUENCY &&
            key != NVS_CONFIG_VOLTAGE_TUNING_ENABLED) {
            config_set_value(key, setting, item);
        }
    }

    cJSON_Delete(root);
    return config_build_response(type, tick, path, ERR_OK, NULL);
}

tcpHandlerResult_t doConfigGetFunc(const uint8_t type,
                                   const uint32_t tick,
                                   const char *path,
                                   const char *body)
{
    cJSON *keys = body ? cJSON_Parse(body) : NULL;
    if (!cJSON_IsArray(keys) || cJSON_GetArraySize(keys) <= 0) {
        cJSON_Delete(keys);
        return config_build_response(type, tick, path, ERR_INVALID_PARAM, NULL);
    }

    cJSON *param = cJSON_CreateObject();
    if (!param) {
        cJSON_Delete(keys);
        return config_build_response(type, tick, path, ERR_NO_MEMORY, NULL);
    }

    int count = cJSON_GetArraySize(keys);
    for (int i = 0; i < count; i++) {
        cJSON *name = cJSON_GetArrayItem(keys, i);
        NvsConfigKey key;
        Settings *setting = NULL;
        if (!cJSON_IsString(name) || !name->valuestring || !name->valuestring[0]) {
            cJSON_Delete(param);
            cJSON_Delete(keys);
            return config_build_response(type, tick, path, ERR_INVALID_PARAM, NULL);
        }
        if (!config_find_setting(name->valuestring, &key, &setting)) continue;
        if (cJSON_GetObjectItemCaseSensitive(param, name->valuestring) != NULL ||
            !config_add_current_value(param, key, setting)) {
            ESP_LOGW(TAG, "config_get invalid parameter at index %d", i);
            cJSON_Delete(param);
            cJSON_Delete(keys);
            return config_build_response(type, tick, path, ERR_INVALID_PARAM, NULL);
        }
    }

    cJSON_Delete(keys);
    return config_build_response(type, tick, path, ERR_OK, param);
}

static const NvsConfigKey s_sched_on_hour_keys[SCHEDULE_SLOT_COUNT] = {
    NVS_CONFIG_COMMON_SCHEDULED_ON_HOUR,
    NVS_CONFIG_COMMON_SCHEDULED1_ON_HOUR,
    NVS_CONFIG_COMMON_SCHEDULED2_ON_HOUR,
    NVS_CONFIG_COMMON_SCHEDULED3_ON_HOUR,
    NVS_CONFIG_COMMON_SCHEDULED4_ON_HOUR,
    NVS_CONFIG_COMMON_SCHEDULED5_ON_HOUR,
};

static const NvsConfigKey s_sched_on_min_keys[SCHEDULE_SLOT_COUNT] = {
    NVS_CONFIG_COMMON_SCHEDULED_ON_MIN,
    NVS_CONFIG_COMMON_SCHEDULED1_ON_MIN,
    NVS_CONFIG_COMMON_SCHEDULED2_ON_MIN,
    NVS_CONFIG_COMMON_SCHEDULED3_ON_MIN,
    NVS_CONFIG_COMMON_SCHEDULED4_ON_MIN,
    NVS_CONFIG_COMMON_SCHEDULED5_ON_MIN,
};

static const NvsConfigKey s_sched_on_sec_keys[SCHEDULE_SLOT_COUNT] = {
    NVS_CONFIG_COMMON_SCHEDULED_ON_SEC,
    NVS_CONFIG_COMMON_SCHEDULED1_ON_SEC,
    NVS_CONFIG_COMMON_SCHEDULED2_ON_SEC,
    NVS_CONFIG_COMMON_SCHEDULED3_ON_SEC,
    NVS_CONFIG_COMMON_SCHEDULED4_ON_SEC,
    NVS_CONFIG_COMMON_SCHEDULED5_ON_SEC,
};

static const NvsConfigKey s_sched_off_hour_keys[SCHEDULE_SLOT_COUNT] = {
    NVS_CONFIG_COMMON_SCHEDULED_OFF_HOUR,
    NVS_CONFIG_COMMON_SCHEDULED1_OFF_HOUR,
    NVS_CONFIG_COMMON_SCHEDULED2_OFF_HOUR,
    NVS_CONFIG_COMMON_SCHEDULED3_OFF_HOUR,
    NVS_CONFIG_COMMON_SCHEDULED4_OFF_HOUR,
    NVS_CONFIG_COMMON_SCHEDULED5_OFF_HOUR,
};

static const NvsConfigKey s_sched_off_min_keys[SCHEDULE_SLOT_COUNT] = {
    NVS_CONFIG_COMMON_SCHEDULED_OFF_MIN,
    NVS_CONFIG_COMMON_SCHEDULED1_OFF_MIN,
    NVS_CONFIG_COMMON_SCHEDULED2_OFF_MIN,
    NVS_CONFIG_COMMON_SCHEDULED3_OFF_MIN,
    NVS_CONFIG_COMMON_SCHEDULED4_OFF_MIN,
    NVS_CONFIG_COMMON_SCHEDULED5_OFF_MIN,
};

static const NvsConfigKey s_sched_off_sec_keys[SCHEDULE_SLOT_COUNT] = {
    NVS_CONFIG_COMMON_SCHEDULED_OFF_SEC,
    NVS_CONFIG_COMMON_SCHEDULED1_OFF_SEC,
    NVS_CONFIG_COMMON_SCHEDULED2_OFF_SEC,
    NVS_CONFIG_COMMON_SCHEDULED3_OFF_SEC,
    NVS_CONFIG_COMMON_SCHEDULED4_OFF_SEC,
    NVS_CONFIG_COMMON_SCHEDULED5_OFF_SEC,
};

static void scheduled_slot_clear(int slot)
{
    if (slot < 0 || slot >= SCHEDULE_SLOT_COUNT) {
        return;
    }
    nvs_config_set_u16(s_sched_on_hour_keys[slot], 0);
    nvs_config_set_u16(s_sched_on_min_keys[slot], 0);
    nvs_config_set_u16(s_sched_on_sec_keys[slot], 0);
    nvs_config_set_u16(s_sched_off_hour_keys[slot], 0);
    nvs_config_set_u16(s_sched_off_min_keys[slot], 0);
    nvs_config_set_u16(s_sched_off_sec_keys[slot], 0);
}

static bool scheduled_slot_is_empty(int slot)
{
    if (slot < 0 || slot >= SCHEDULE_SLOT_COUNT) {
        return true;
    }
    return nvs_config_get_u16(s_sched_on_hour_keys[slot]) == 0 &&
           nvs_config_get_u16(s_sched_on_min_keys[slot]) == 0 &&
           nvs_config_get_u16(s_sched_on_sec_keys[slot]) == 0 &&
           nvs_config_get_u16(s_sched_off_hour_keys[slot]) == 0 &&
           nvs_config_get_u16(s_sched_off_min_keys[slot]) == 0 &&
           nvs_config_get_u16(s_sched_off_sec_keys[slot]) == 0;
}

static void scheduled_slot_to_json(int slot, cJSON *obj)
{
    if (!obj || slot < 0 || slot >= SCHEDULE_SLOT_COUNT) {
        return;
    }
    cJSON_AddNumberToObject(obj, "on_hour",  nvs_config_get_u16(s_sched_on_hour_keys[slot]));
    cJSON_AddNumberToObject(obj, "on_min",   nvs_config_get_u16(s_sched_on_min_keys[slot]));
    cJSON_AddNumberToObject(obj, "on_sec",   nvs_config_get_u16(s_sched_on_sec_keys[slot]));
    cJSON_AddNumberToObject(obj, "off_hour", nvs_config_get_u16(s_sched_off_hour_keys[slot]));
    cJSON_AddNumberToObject(obj, "off_min",  nvs_config_get_u16(s_sched_off_min_keys[slot]));
    cJSON_AddNumberToObject(obj, "off_sec",  nvs_config_get_u16(s_sched_off_sec_keys[slot]));
}

/* True when the entry holds the six numbers of a schedule and each time is a clock time. */
static bool scheduled_slot_json_valid(cJSON *item)
{
    cJSON *on_hour = cJSON_GetObjectItem(item, "on_hour");
    cJSON *on_min = cJSON_GetObjectItem(item, "on_min");
    cJSON *on_sec = cJSON_GetObjectItem(item, "on_sec");
    cJSON *off_hour = cJSON_GetObjectItem(item, "off_hour");
    cJSON *off_min = cJSON_GetObjectItem(item, "off_min");
    cJSON *off_sec = cJSON_GetObjectItem(item, "off_sec");
    if (!cJSON_IsNumber(on_hour) || !cJSON_IsNumber(on_min) || !cJSON_IsNumber(on_sec) ||
        !cJSON_IsNumber(off_hour) || !cJSON_IsNumber(off_min) || !cJSON_IsNumber(off_sec)) {
        return false;
    }
    return request_guard_is_clock_time(on_hour->valueint, on_min->valueint, on_sec->valueint) &&
           request_guard_is_clock_time(off_hour->valueint, off_min->valueint, off_sec->valueint);
}

static bool scheduled_slot_from_json(int slot, cJSON *item)
{
    if (!item || slot < 0 || slot >= SCHEDULE_SLOT_COUNT) {
        return false;
    }

    cJSON *on_hour = cJSON_GetObjectItem(item, "on_hour");
    cJSON *on_min = cJSON_GetObjectItem(item, "on_min");
    cJSON *on_sec = cJSON_GetObjectItem(item, "on_sec");
    cJSON *off_hour = cJSON_GetObjectItem(item, "off_hour");
    cJSON *off_min = cJSON_GetObjectItem(item, "off_min");
    cJSON *off_sec = cJSON_GetObjectItem(item, "off_sec");
    if (!cJSON_IsNumber(on_hour) || !cJSON_IsNumber(on_min) || !cJSON_IsNumber(on_sec) ||
        !cJSON_IsNumber(off_hour) || !cJSON_IsNumber(off_min) || !cJSON_IsNumber(off_sec)) {
        return false;
    }

    nvs_config_set_u16(s_sched_on_hour_keys[slot], (uint16_t)on_hour->valueint);
    nvs_config_set_u16(s_sched_on_min_keys[slot], (uint16_t)on_min->valueint);
    nvs_config_set_u16(s_sched_on_sec_keys[slot], (uint16_t)on_sec->valueint);
    nvs_config_set_u16(s_sched_off_hour_keys[slot], (uint16_t)off_hour->valueint);
    nvs_config_set_u16(s_sched_off_min_keys[slot], (uint16_t)off_min->valueint);
    nvs_config_set_u16(s_sched_off_sec_keys[slot], (uint16_t)off_sec->valueint);
    return true;
}

static void restart_task(void *arg)
{
    GlobalState *global_state = (GlobalState *)arg;
    if (global_state) {
        global_state->SYSTEM_MODULE.control_enable = false;
        ESP_LOGI(TAG, "control_enable -> false (source=restart task)");
    }
    ESP_LOGI(TAG, "restart task waiting %d ms before reboot", RESTART_FEEDBACK_DELAY_MS);
    SYSTEM_restart_after_delay_ms(RESTART_FEEDBACK_DELAY_MS);
}

static void power_on_restart_task(void *arg)
{
    GlobalState *global_state = (GlobalState *)arg;
    if (global_state) {
        global_state->SYSTEM_MODULE.control_enable = false;
        ESP_LOGI(TAG, "control_enable -> false (source=power_on restart task)");
        if (Thermal_set_fan_percent(&global_state->DEVICE_CONFIG, 1.0f) != ESP_OK) {
            ESP_LOGW(TAG, "failed to set fan to 100%% before power_on restart");
        } else {
            global_state->POWER_MANAGEMENT_MODULE.fan_perc = 100;
        }
    }
    ESP_LOGI(TAG, "power_on restart task waiting %d ms before reboot", RESTART_FEEDBACK_DELAY_MS);
    SYSTEM_restart_after_delay_ms(RESTART_FEEDBACK_DELAY_MS);
}

static void schedule_power_on_restart(GlobalState *state, const char *task_name)
{
    if (xTaskCreate(power_on_restart_task, task_name, 3072, state, tskIDLE_PRIORITY + 1, NULL) == pdPASS) {
        return;
    }

    ESP_LOGW(TAG, "Unable to create %s task, restarting directly", task_name);
    SYSTEM_restart_now();
}

static void apply_sleep_state(GlobalState *global_state)
{
    SYSTEM_prepare_for_sleep(global_state, true);
}

static void apply_normal_state(GlobalState *global_state)
{
    SYSTEM_prepare_for_power_restart(global_state);
}

static void force_normal_work_mode(void)
{
    if (nvs_config_get_u16(NVS_CONFIG_COMMON_WORK_MODE) != 0) {
        nvs_config_set_u16(NVS_CONFIG_COMMON_WORK_MODE, 0);
        ESP_LOGI(TAG, "work_mode switched to normal due to manual power/sleep command");
    }
}

static const char *work_mode_to_string(uint16_t mode)
{
    switch (mode) {
        case 0: return "normal";
        case 1: return "scheduled";
        case 2: return "sleep";
        default: return "unknow";
    }
}

static bool has_any_scheduled_config(void)
{
    for (int i = 0; i < SCHEDULE_SLOT_COUNT; ++i) {
        if (!scheduled_slot_is_empty(i)) {
            return true;
        }
    }
    return false;
}

static uint16_t get_effective_work_mode(void)
{
    GlobalState *global = tcp_handler_get_global_state();
    uint16_t wm = nvs_config_get_u16(NVS_CONFIG_COMMON_WORK_MODE);
    if (wm == 1 && !has_any_scheduled_config()) {
        return 0; /* fallback to normal when no schedule exists */
    }
    // In scheduled mode, keep reporting scheduled even when currently sleeping.
    if (wm == 1) {
        return 1;
    }
    if (global && global->SYSTEM_MODULE.sleep_mode_active) {
        return 2;
    }
    return wm;
}

static const char *power_mode_to_string(uint16_t mode)
{
    switch (mode) {
        case 0: return "low";
        case 1: return "normal";
        case 2: return "high";
        default: return "unknow";
    }
}

static const char *led_status_to_string(LedStatus status)
{
    switch (status) {
        case LED_STATUS_FLASH: return "flash";
        case LED_STATUS_WARNING: return "warning";
        case LED_STATUS_ERROR: return "error";
        case LED_STATUS_NORMAL:
        default: return "normal";
    }
}

static void get_ip_string(char *wan_ip, size_t wan_len, char *wireless_ip, size_t wireless_len)
{
    if (wan_ip && wan_len > 0) {
        snprintf(wan_ip, wan_len, "0.0.0.0");
    }
    if (wireless_ip && wireless_len > 0) {
        snprintf(wireless_ip, wireless_len, "0.0.0.0");
    }

    esp_netif_t *sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (sta && wireless_ip && wireless_len > 0) {
        esp_netif_ip_info_t ip;
        if (esp_netif_get_ip_info(sta, &ip) == ESP_OK) {
            snprintf(wireless_ip, wireless_len, "%u.%u.%u.%u",
                     (unsigned int)(ip.ip.addr & 0xFF),
                     (unsigned int)((ip.ip.addr >> 8) & 0xFF),
                     (unsigned int)((ip.ip.addr >> 16) & 0xFF),
                     (unsigned int)((ip.ip.addr >> 24) & 0xFF));
        }
    }

    esp_netif_t *eth = esp_netif_get_handle_from_ifkey("ETH_DEF");
    if (eth && wan_ip && wan_len > 0) {
        esp_netif_ip_info_t ip;
        if (esp_netif_get_ip_info(eth, &ip) == ESP_OK) {
            snprintf(wan_ip, wan_len, "%u.%u.%u.%u",
                     (unsigned int)(ip.ip.addr & 0xFF),
                     (unsigned int)((ip.ip.addr >> 8) & 0xFF),
                     (unsigned int)((ip.ip.addr >> 16) & 0xFF),
                     (unsigned int)((ip.ip.addr >> 24) & 0xFF));
        }
    }
}

char *create_register_string(bool response)
{
    return NULL;
}

tcpHandlerResult_t doSecretKeyFunc(const uint8_t type, const uint32_t tick_id, const char *path, const char *body){
    tcpHandlerResult_t R = (tcpHandlerResult_t){0};
	cJSON *obj = tcp_createJsonHead(path, tick_id);
    char *secret_key = nvs_config_get_string(NVS_CONFIG_SECRET_KEY);
    if(obj && secret_key){
        cJSON_AddItemToObject(obj, "code", cJSON_CreateNumber(ERR_OK));
        cJSON_AddItemToObject(obj, "msg", cJSON_CreateString(err_str(ERR_OK)));
        cJSON_AddItemToObject(obj, "secret_key", cJSON_CreateString(secret_key));
        if(type == TH_TYPE_HTTP_GET || type == TH_TYPE_HTTP_POST){
            R.Result = tcp_json_to_http_response(obj, 200);
        }else{
            R.Result = cJSON_PrintUnformatted(obj);
        }
        cJSON_Delete(obj);
        obj = NULL;
        free(secret_key);
        secret_key = NULL;
        R.Size = R.Result ? strlen(R.Result) : 0;
    }else{
        if(obj){
            cJSON_Delete(obj);
            obj = NULL;
        }
        if(secret_key){
            free(secret_key);
            secret_key = NULL;
        }
    }
    return R;
}

tcpHandlerResult_t doInfoFunc(const uint8_t type, const uint32_t tick_id, const char *path, const char *body){
    tcpHandlerResult_t R = (tcpHandlerResult_t){0};
    cJSON *obj = tcp_createJsonHead(path, tick_id);
    if (!obj) return R;

    cJSON_AddNumberToObject(obj, "code", ERR_OK);

    // IDs / versions
    char *duid = nvs_config_get_string(NVS_CONFIG_DUID);
    char *dev = nvs_config_get_string(NVS_CONFIG_DEVICE_MODEL);
    char hw_version[48] = {0};
    char app[32] = {0};
    char *tz  = nvs_config_get_string(NVS_CONFIG_COMMON_TIMEZONE);
    app_version_get(app, sizeof(app));
    char wan_ip[16] = {0};
    char wireless_ip[16] = {0};
    get_ip_string(wan_ip, sizeof(wan_ip), wireless_ip, sizeof(wireless_ip));
    GlobalState *global = tcp_handler_get_global_state();
    device_config_format_hardware_version(global ? &global->DEVICE_CONFIG : NULL, hw_version, sizeof(hw_version));

    cJSON_AddStringToObject(obj, "duid", duid ? duid : "");
    cJSON_AddStringToObject(obj, "wan_ip", wan_ip);
    cJSON_AddStringToObject(obj, "wireless_ip", wireless_ip);
    cJSON_AddStringToObject(obj, "model", dev ? dev : "");
    cJSON_AddStringToObject(obj, "assembly_model", dev ? dev : "");
    cJSON_AddStringToObject(obj, "hw_version", hw_version);
    cJSON_AddStringToObject(obj, "sdk_version", esp_get_idf_version());
    cJSON_AddStringToObject(obj, "app_version", app);
    cJSON_AddStringToObject(obj, "timezone", tz ? tz : "");
    if (duid) free(duid);
    if (dev) free(dev);
    if (tz) free(tz);

    // modes
    uint16_t wm = get_effective_work_mode();
    cJSON_AddStringToObject(obj, "work_mode", work_mode_to_string(wm));
    cJSON_AddStringToObject(obj, "power_mode", power_mode_to_string(nvs_config_get_u16(NVS_CONFIG_COMMON_POWER_MODE)));
    cJSON_AddStringToObject(obj, "led_status",
                            led_status_to_string(SYSTEM_get_led_status(global ? &global->SYSTEM_MODULE : NULL)));

    // scheduleds (6 items)
    cJSON *scheduleds = cJSON_CreateArray();
    if (scheduleds) {
        for (int i = 0; i < SCHEDULE_SLOT_COUNT; ++i) {
            cJSON *slot = cJSON_CreateObject();
            if (!slot) {
                continue;
            }
            scheduled_slot_to_json(i, slot);
            cJSON_AddItemToArray(scheduleds, slot);
        }
        cJSON_AddItemToObject(obj, "scheduleds", scheduleds);
    }

    // pools (main + fallback)
    cJSON *pools = cJSON_CreateArray();
    if (pools) {
        char *p0url = nvs_config_get_string(NVS_CONFIG_STRATUM_URL);
        char *p0usr = nvs_config_get_string(NVS_CONFIG_STRATUM_USER);
        char *p0pwd = nvs_config_get_string(NVS_CONFIG_STRATUM_PASS);
        cJSON *p0 = cJSON_CreateObject();
        if (p0) {
            cJSON_AddStringToObject(p0, "url",    p0url ? p0url : "");
            cJSON_AddNumberToObject(p0, "port",   nvs_config_get_u16(NVS_CONFIG_STRATUM_PORT));
            cJSON_AddStringToObject(p0, "user",   p0usr ? p0usr : "");
            cJSON_AddStringToObject(p0, "passwd", request_guard_masked(p0pwd));
            cJSON_AddNumberToObject(p0, "tls",    nvs_config_get_u16(NVS_CONFIG_STRATUM_TLS));
            cJSON_AddStringToObject(p0, "coin_type", nvs_config_get_pool_coin_type(false));
            cJSON_AddItemToArray(pools, p0);
        }
        if (p0url) free(p0url);
        if (p0usr) free(p0usr);
        if (p0pwd) free(p0pwd);
        char *p1url = nvs_config_get_string(NVS_CONFIG_FALLBACK_STRATUM_URL);
        char *p1usr = nvs_config_get_string(NVS_CONFIG_FALLBACK_STRATUM_USER);
        char *p1pwd = nvs_config_get_string(NVS_CONFIG_FALLBACK_STRATUM_PASS);
        cJSON *p1 = cJSON_CreateObject();
        if (p1) {
            cJSON_AddStringToObject(p1, "url",    p1url ? p1url : "");
            cJSON_AddNumberToObject(p1, "port",   nvs_config_get_u16(NVS_CONFIG_FALLBACK_STRATUM_PORT));
            cJSON_AddStringToObject(p1, "user",   p1usr ? p1usr : "");
            cJSON_AddStringToObject(p1, "passwd", request_guard_masked(p1pwd));
            cJSON_AddNumberToObject(p1, "tls",    nvs_config_get_u16(NVS_CONFIG_FALLBACK_STRATUM_TLS));
            cJSON_AddStringToObject(p1, "coin_type", nvs_config_get_pool_coin_type(true));
            cJSON_AddItemToArray(pools, p1);
        }
        if (p1url) free(p1url);
        if (p1usr) free(p1usr);
        if (p1pwd) free(p1pwd);
        cJSON_AddItemToObject(obj, "pools", pools);
    }

    // hardware
    cJSON *hwobj = cJSON_CreateObject();
    if (hwobj) {
        cJSON_AddBoolToObject(hwobj, "bluetoothd", true);
        cJSON_AddBoolToObject(hwobj, "wire_wan",   false);
        cJSON_AddBoolToObject(hwobj, "wire_lan",   false);
        cJSON_AddBoolToObject(hwobj, "wireless",   true);
        cJSON_AddItemToObject(obj, "hardware", hwobj);
    }

    // network
    cJSON *net = cJSON_CreateObject();
    if (net) {
        char *ssid = nvs_config_get_string(NVS_CONFIG_WIFI_SSID);
        char *psk  = nvs_config_get_string(NVS_CONFIG_WIFI_PASS);
        cJSON_AddNumberToObject(net, "WorkMode", 2);
        cJSON_AddStringToObject(net, "ap_ssid",     "QX-MINER");
        cJSON_AddStringToObject(net, "ap_psk",      "qixintech");
        cJSON_AddStringToObject(net, "ap_keymgmt",  "WPA-PSK");
        cJSON_AddStringToObject(net, "station_ssid", ssid ? ssid : "");
        cJSON_AddStringToObject(net, "station_psk",  request_guard_masked(psk));
        cJSON_AddStringToObject(net, "station_keymgmt", "WPA-PSK");
        if (ssid) free(ssid);
        if (psk) free(psk);
        cJSON_AddItemToObject(obj, "network", net);
    }

    // flags
    bool bind_user = nvs_config_get_bool(NVS_CONFIG_HTTP_SERVER_BIND_USER);
    cJSON_AddBoolToObject(obj, "bind_user", bind_user);
    cJSON_AddBoolToObject(obj, "pair_required", !bind_user);
    cJSON_AddBoolToObject(obj, "reset_flag", !bind_user); // legacy alias for pair_required
    cJSON_AddBoolToObject(obj, "register",   nvs_config_get_bool(NVS_CONFIG_HTTP_SERVER_REGISTER));
    cJSON_AddNumberToObject(obj, "server_status", 1);
    char *srv = nvs_config_get_string(NVS_CONFIG_HTTP_SERVER_URL);
    cJSON_AddStringToObject(obj, "server_url", srv ? srv : "");
    if (srv) free(srv);

    if (type == TH_TYPE_HTTP_GET || type == TH_TYPE_HTTP_POST) R.Result = tcp_json_to_http_response(obj, 200);
    else R.Result = cJSON_PrintUnformatted(obj);
    R.Size = R.Result ? strlen(R.Result) : 0;
    cJSON_Delete(obj);
    return R;
}

tcpHandlerResult_t doBindFunc(const uint8_t type, const uint32_t tick_id, const char *path, const char *body){
    tcpHandlerResult_t R = (tcpHandlerResult_t){0};
	cJSON *head = tcp_createJsonHead(path, tick_id);
    cJSON *obj = cJSON_Parse(body);
    char *secret_key = nvs_config_get_string(NVS_CONFIG_SECRET_KEY);
    if(head && obj && secret_key){
        if(!nvs_config_get_bool(NVS_CONFIG_HTTP_SERVER_REGISTER)){
        cJSON *server_url = cJSON_GetObjectItem(obj, "server_url");
        cJSON *timezone = cJSON_GetObjectItem(obj, "timezone");
        cJSON *server_tz = cJSON_GetObjectItem(obj, "server_time_zone");
        bool server_url_valid = cJSON_IsString(server_url) &&
                                server_url->valuestring &&
                                server_url->valuestring[0] != '\0' &&
                                strlen(server_url->valuestring) < HTTP_CLIENT_BASE_URL_MAX_LEN &&
                                (strncmp(server_url->valuestring, "http://", 7) == 0 ||
                                 strncmp(server_url->valuestring, "https://", 8) == 0);
        bool timezone_valid = (!timezone || (cJSON_IsString(timezone) && timezone->valuestring)) &&
                              (!server_tz || (cJSON_IsString(server_tz) && server_tz->valuestring));
        if(server_url_valid && timezone_valid){
            nvs_config_set_string(NVS_CONFIG_HTTP_SERVER_URL, server_url->valuestring);
            // Registration is scoped to the configured backend URL. A new bind flow
            // may point at a different server, so force register/login to run again.
            nvs_config_set_bool(NVS_CONFIG_HTTP_SERVER_REGISTER, false);
            nvs_config_set_bool(NVS_CONFIG_HTTP_SERVER_BIND_USER, true);
            http_client_update_base_url(server_url->valuestring);
            if (server_tz && cJSON_IsString(server_tz) && server_tz->valuestring){
                nvs_config_set_string(NVS_CONFIG_COMMON_TIMEZONE, server_tz->valuestring);
            } else if(timezone && cJSON_IsString(timezone) && timezone->valuestring){
                nvs_config_set_string(NVS_CONFIG_COMMON_TIMEZONE, timezone->valuestring);
            }
            cJSON_AddItemToObject(head, "code", cJSON_CreateNumber(ERR_OK));
            cJSON_AddItemToObject(head, "msg", cJSON_CreateString(err_str(ERR_OK)));
            cJSON_AddItemToObject(head, "secret_key", cJSON_CreateString(secret_key));
            if(type == TH_TYPE_HTTP_GET || type == TH_TYPE_HTTP_POST){
                R.Result = tcp_json_to_http_response(head, 200);
            }else{
                R.Result = cJSON_PrintUnformatted(head);
            }
        }else{
            cJSON_AddItemToObject(head, "code", cJSON_CreateNumber(ERR_INVALID_PARAM));
            cJSON_AddItemToObject(head, "msg", cJSON_CreateString(err_str(ERR_INVALID_PARAM)));
            if(type == TH_TYPE_HTTP_GET || type == TH_TYPE_HTTP_POST){
                R.Result = tcp_json_to_http_response(head, 200);
            }else{
                R.Result = cJSON_PrintUnformatted(head);
            }
        }
        }else{
            cJSON_AddItemToObject(head, "code", cJSON_CreateNumber(ERR_INVALID_STATE));
            cJSON_AddItemToObject(head, "msg", cJSON_CreateString(err_str(ERR_INVALID_STATE)));
            if(type == TH_TYPE_HTTP_GET || type == TH_TYPE_HTTP_POST){
                R.Result = tcp_json_to_http_response(head, 200);
            }else{
                R.Result = cJSON_PrintUnformatted(head);
            }
        }
        R.Size = R.Result ? strlen(R.Result) : 0;
    }
    if(secret_key){
        free(secret_key);
        secret_key = NULL;
    }
    if(obj){
        cJSON_Delete(obj);
        obj = NULL;
    }
    if(head){
        cJSON_Delete(head);
        head = NULL;
    }
    return R;
}

tcpHandlerResult_t doResetFunc(const uint8_t type, const uint32_t tick_id, const char *path, const char *body){
    tcpHandlerResult_t R = (tcpHandlerResult_t){0};
	cJSON *obj = tcp_createJsonHead(path, tick_id);
    if(obj){
        cJSON_AddItemToObject(obj, "code", cJSON_CreateNumber(ERR_OK));
        cJSON_AddItemToObject(obj, "msg", cJSON_CreateString(err_str(ERR_OK)));
        if(type == TH_TYPE_HTTP_GET || type == TH_TYPE_HTTP_POST){
            R.Result = tcp_json_to_http_response(obj, 200);
        }else{
            R.Result = cJSON_PrintUnformatted(obj);
        }
        cJSON_Delete(obj);
        obj = NULL;
        R.Size = R.Result ? strlen(R.Result) : 0;
    }
    return R;
}

tcpHandlerResult_t doScheduledFunc(const uint8_t type, const uint32_t tick_id, const char *path, const char *body){
    tcpHandlerResult_t R = (tcpHandlerResult_t){0};
    static const char *TAG = "tcp_sched";

    cJSON *head = tcp_createJsonHead(path, tick_id);
    cJSON *obj = cJSON_Parse(body);

    if(obj && head){
        ESP_LOGI(TAG, "scheduled_set request received");
        cJSON *scheduleds = cJSON_GetObjectItem(obj, "scheduleds");
        if (cJSON_IsArray(scheduleds)) {
            int count = cJSON_GetArraySize(scheduleds);
            int max_count = count > SCHEDULE_SLOT_COUNT ? SCHEDULE_SLOT_COUNT : count;
            bool valid = true;
            int i = 0;
            /* every entry is checked before the first one is stored */
            for (i = 0; valid && i < max_count; i++) {
                valid = scheduled_slot_json_valid(cJSON_GetArrayItem(scheduleds, i));
            }
            for (i = 0; valid && i < max_count; i++) {
                cJSON *item = cJSON_GetArrayItem(scheduleds, i);
                if (!scheduled_slot_from_json(i, item)) {
                    valid = false;
                    break;
                }
            }
            if (valid) {
                for (int j = i; j < SCHEDULE_SLOT_COUNT; j++) {
                    scheduled_slot_clear(j);
                }
            }
            
            if(valid && count > 0){
                nvs_config_set_u16(NVS_CONFIG_COMMON_WORK_MODE, 1);
                POWER_MANAGEMENT_trigger_schedule_check(tcp_handler_get_global_state());
            }

            if(valid && count){
                ESP_LOGI(TAG, "scheduled_set OK, count=%d", count);
                if(type == TH_TYPE_HTTP_GET || type == TH_TYPE_HTTP_POST){
                    R.Result = tcp_json_to_http_response(head, 200);
                }else{
                    R.Result = cJSON_PrintUnformatted(head);
                }
                cJSON_Delete(head);
                head = NULL;
            }else{
                ESP_LOGW(TAG, "scheduled_set invalid_param");
                cJSON_AddItemToObject(head, "code", cJSON_CreateNumber(ERR_NOT_READY));
                cJSON_AddItemToObject(head, "msg", cJSON_CreateString(err_str(ERR_NOT_READY)));
                if(type == TH_TYPE_HTTP_GET || type == TH_TYPE_HTTP_POST){
                    R.Result = tcp_json_to_http_response(head, 200);
                }else{
                    R.Result = cJSON_PrintUnformatted(head);
                }
                cJSON_Delete(head);
                head = NULL;
            }
        }
    }
    if(obj){
        cJSON_Delete(obj);
        obj = NULL;
    }
    if(head){
        cJSON_AddItemToObject(head, "code", cJSON_CreateNumber(ERR_INVALID_PARAM));
        cJSON_AddItemToObject(head, "msg", cJSON_CreateString(err_str(ERR_INVALID_PARAM)));
        if(type == TH_TYPE_HTTP_GET || type == TH_TYPE_HTTP_POST){
            R.Result = tcp_json_to_http_response(head, 200);
        }else{
            R.Result = cJSON_PrintUnformatted(head);
        }
        cJSON_Delete(head);
        head = NULL;
    }

    R.Size = R.Result ? strlen(R.Result) : 0;
    return R;
}

tcpHandlerResult_t doScheduledGetFunc(const uint8_t type, const uint32_t tick_id, const char *path, const char *body){
    tcpHandlerResult_t R = (tcpHandlerResult_t){0};
	cJSON *head = tcp_createJsonHead(path, tick_id);
    if(head){
        static const char *TAG = "tcp_sched";
        cJSON *scheduleds = cJSON_CreateArray();
        if(scheduleds){
            ESP_LOGI(TAG, "scheduled_get read NVS values");
            for (int i = 0; i < SCHEDULE_SLOT_COUNT; i++) {
                if (scheduled_slot_is_empty(i)) {
                    continue;
                }
                cJSON *slot = cJSON_CreateObject();
                if (!slot) {
                    continue;
                }
                scheduled_slot_to_json(i, slot);
                cJSON_AddItemToArray(scheduleds, slot);
            }
            cJSON_AddItemToObject(head, "scheduleds", scheduleds);
        }
        cJSON_AddItemToObject(head, "code", cJSON_CreateNumber(ERR_OK));
        cJSON_AddItemToObject(head, "msg", cJSON_CreateString(err_str(ERR_OK)));
        if(type == TH_TYPE_HTTP_GET || type == TH_TYPE_HTTP_POST){
            R.Result = tcp_json_to_http_response(head, 200);
        }else{
            R.Result = cJSON_PrintUnformatted(head);
        }
        ESP_LOGI(TAG, "scheduled_get response size=%d", (int)strlen(R.Result));
        R.Size = R.Result ? strlen(R.Result) : 0;
    }
    if (!has_any_scheduled_config() &&
        nvs_config_get_u16(NVS_CONFIG_COMMON_WORK_MODE) == 1) {
        nvs_config_set_u16(NVS_CONFIG_COMMON_WORK_MODE, 0);
    }
    if(head){
        cJSON_Delete(head);
        head = NULL;
    }
    return R;
}


tcpHandlerResult_t doPowerModeFunc(const uint8_t type, const uint32_t tick_id, const char *path, const char *body){
    tcpHandlerResult_t R = (tcpHandlerResult_t){0};
	cJSON *head = tcp_createJsonHead(path, tick_id);
    cJSON *obj = cJSON_Parse(body);

    if(obj && head){
        cJSON *power_mode = cJSON_GetObjectItem(obj, "power_mode");
        if (cJSON_IsString(power_mode)) {
            if (strcmp(power_mode->valuestring, "low") == 0) {
            } else if (strcmp(power_mode->valuestring, "normal") == 0) {
            } else if (strcmp(power_mode->valuestring, "high") == 0) {
            } else {
                cJSON_AddItemToObject(head, "code", cJSON_CreateNumber(ERR_INVALID_PARAM));
                cJSON_AddItemToObject(head, "msg", cJSON_CreateString(err_str(ERR_INVALID_PARAM)));
                if(type == TH_TYPE_HTTP_GET || type == TH_TYPE_HTTP_POST){
                    R.Result = tcp_json_to_http_response(head, 200);
                }else{
                    R.Result = cJSON_PrintUnformatted(head);
                }
                R.Size = R.Result ? strlen(R.Result) : 0;
                if(obj){
                    cJSON_Delete(obj);
                    obj = NULL;
                }
                if(head){
                    cJSON_Delete(head);
                    head = NULL;
                }
                return R;
            }
            //nvs_config_set_u16(NVS_CONFIG_COMMON_POWER_MODE, mode);
            cJSON_AddItemToObject(head, "code", cJSON_CreateNumber(ERR_OK));
            cJSON_AddItemToObject(head, "msg", cJSON_CreateString(err_str(ERR_OK)));
            if(type == TH_TYPE_HTTP_GET || type == TH_TYPE_HTTP_POST){
                R.Result = tcp_json_to_http_response(head, 200);
            }else{
                R.Result = cJSON_PrintUnformatted(head);
            }
        }else{
            cJSON_AddItemToObject(head, "code", cJSON_CreateNumber(ERR_INVALID_PARAM));
            cJSON_AddItemToObject(head, "msg", cJSON_CreateString(err_str(ERR_INVALID_PARAM)));
            if(type == TH_TYPE_HTTP_GET || type == TH_TYPE_HTTP_POST){
                R.Result = tcp_json_to_http_response(head, 200);
            }else{
                R.Result = cJSON_PrintUnformatted(head);
            }
        }
        R.Size = R.Result ? strlen(R.Result) : 0;
    }
    if(obj){
        cJSON_Delete(obj);
        obj = NULL;
    }
    if(head){
        cJSON_Delete(head);
        head = NULL;
    }
    return R;
}

tcpHandlerResult_t doSleepFunc(const uint8_t type, const uint32_t tick_id, const char *path, const char *body){
    tcpHandlerResult_t R = (tcpHandlerResult_t){0};
	cJSON *obj = tcp_createJsonHead(path, tick_id);
    if(obj){
        force_normal_work_mode();
        apply_sleep_state(tcp_handler_get_global_state());
        cJSON_AddItemToObject(obj, "code", cJSON_CreateNumber(ERR_OK));
        cJSON_AddItemToObject(obj, "msg", cJSON_CreateString(err_str(ERR_OK)));
        if(type == TH_TYPE_HTTP_GET || type == TH_TYPE_HTTP_POST){
            R.Result = tcp_json_to_http_response(obj, 200);
        }else{
            R.Result = cJSON_PrintUnformatted(obj);
        }
        cJSON_Delete(obj);
        obj = NULL;
        R.Size = R.Result ? strlen(R.Result) : 0;
    }
    return R;
}


tcpHandlerResult_t doPowerOffFunc(const uint8_t type, const uint32_t tick_id, const char *path, const char *body){
    tcpHandlerResult_t R = (tcpHandlerResult_t){0};
	cJSON *obj = tcp_createJsonHead(path, tick_id);
    if(obj){
        force_normal_work_mode();
        apply_sleep_state(tcp_handler_get_global_state());
        cJSON_AddItemToObject(obj, "code", cJSON_CreateNumber(ERR_OK));
        cJSON_AddItemToObject(obj, "msg", cJSON_CreateString(err_str(ERR_OK)));
        if(type == TH_TYPE_HTTP_GET || type == TH_TYPE_HTTP_POST){
            R.Result = tcp_json_to_http_response(obj, 200);
        }else{
            R.Result = cJSON_PrintUnformatted(obj);
        }
        cJSON_Delete(obj);
        obj = NULL;
        R.Size = R.Result ? strlen(R.Result) : 0;
    }
    return R;
}


tcpHandlerResult_t doPowerOnFunc(const uint8_t type, const uint32_t tick_id, const char *path, const char *body){
    tcpHandlerResult_t R = (tcpHandlerResult_t){0};
	cJSON *obj = tcp_createJsonHead(path, tick_id);
    if(obj){
        const bool blocked = external_restart_is_blocked();
        if (!blocked) {
            GlobalState *global_state = tcp_handler_get_global_state();
            SYSTEM_mark_manual_power_restart(global_state);
            // Hold an unfinished startup in sleep until the delayed reboot.
            if (global_state && !global_state->SYSTEM_MODULE.sleep_mode_active &&
                startup_cooling_is_starting(global_state)) {
                SYSTEM_prepare_for_sleep(global_state, false);
            }
            force_normal_work_mode();
            (void)nvs_config_wait_pending(NVS_CONFIG_ACTION_WAIT_MS);
        }
        add_external_restart_result(obj, blocked);
        if(type == TH_TYPE_HTTP_GET || type == TH_TYPE_HTTP_POST){
            R.Result = tcp_json_to_http_response(obj, 200);
        }else{
            R.Result = cJSON_PrintUnformatted(obj);
        }
        cJSON_Delete(obj);
        obj = NULL;
        R.Size = R.Result ? strlen(R.Result) : 0;
        if (!blocked) {
            schedule_power_on_restart(tcp_handler_get_global_state(), "cmd_power_on_restart");
        }
    }
    return R;
}
tcpHandlerResult_t doMinerRebootFunc(const uint8_t type, const uint32_t tick_id, const char *path, const char *body){
    tcpHandlerResult_t R = (tcpHandlerResult_t){0};
	cJSON *obj = tcp_createJsonHead(path, tick_id);
    if(obj){
        const bool blocked = external_restart_is_blocked();
        if (!blocked) {
            SYSTEM_mark_manual_power_restart(tcp_handler_get_global_state());
            force_normal_work_mode();
            apply_sleep_state(tcp_handler_get_global_state());
            (void)nvs_config_wait_pending(NVS_CONFIG_ACTION_WAIT_MS);
        }
        add_external_restart_result(obj, blocked);
        if(type == TH_TYPE_HTTP_GET || type == TH_TYPE_HTTP_POST){
            R.Result = tcp_json_to_http_response(obj, 200);
        }else{
            R.Result = cJSON_PrintUnformatted(obj);
        }
        cJSON_Delete(obj);
        obj = NULL;
        R.Size = R.Result ? strlen(R.Result) : 0;
        if (!blocked) {
            schedule_power_on_restart(tcp_handler_get_global_state(), "cmd_miner_reboot");
        }
    }
    return R;
}
tcpHandlerResult_t doMinerFactoryFunc(const uint8_t type, const uint32_t tick_id, const char *path, const char *body){
    tcpHandlerResult_t R = (tcpHandlerResult_t){0};
	cJSON *obj = tcp_createJsonHead(path, tick_id);
    if(obj){
        cJSON_AddItemToObject(obj, "code", cJSON_CreateNumber(ERR_OK));
        cJSON_AddItemToObject(obj, "msg", cJSON_CreateString(err_str(ERR_OK)));
        if(type == TH_TYPE_HTTP_GET || type == TH_TYPE_HTTP_POST){
            R.Result = tcp_json_to_http_response(obj, 200);
        }else{
            R.Result = cJSON_PrintUnformatted(obj);
        }
        cJSON_Delete(obj);
        obj = NULL;
        R.Size = R.Result ? strlen(R.Result) : 0;
    }
    return R;
}


tcpHandlerResult_t doPowerRestartFunc(const uint8_t type, const uint32_t tick_id, const char *path, const char *body){
    tcpHandlerResult_t R = (tcpHandlerResult_t){0};
    cJSON *obj = tcp_createJsonHead(path, tick_id);
    if(obj){
        const bool blocked = external_restart_is_blocked();
        if (!blocked) {
            SYSTEM_mark_manual_power_restart(tcp_handler_get_global_state());
            force_normal_work_mode();
            apply_sleep_state(tcp_handler_get_global_state());
            (void)nvs_config_wait_pending(NVS_CONFIG_ACTION_WAIT_MS);
        }
        add_external_restart_result(obj, blocked);
        if(type == TH_TYPE_HTTP_GET || type == TH_TYPE_HTTP_POST){
            R.Result = tcp_json_to_http_response(obj, 200);
        }else{
            R.Result = cJSON_PrintUnformatted(obj);
        }
        cJSON_Delete(obj);
        obj = NULL;
        R.Size = R.Result ? strlen(R.Result) : 0;
        if (!blocked) {
            schedule_power_on_restart(tcp_handler_get_global_state(), "cmd_power_restart");
        }
    }
    return R;
}

tcpHandlerResult_t doHeartFunc(const uint8_t type, const uint32_t tick_id, const char *path, const char *body){
    tcpHandlerResult_t R = (tcpHandlerResult_t){0};
    char *info = http_payload_build_heart();
    if(info){
        if(type == TH_TYPE_HTTP_GET || type == TH_TYPE_HTTP_POST){
            R.Result = tcp_payload_to_http_response(info, 200);
            free(info);
        }else{
            R.Result = info;
        }
    }else{
	    cJSON *obj = tcp_createJsonHead(path, tick_id);
        if(obj){
            cJSON_AddItemToObject(obj, "code", cJSON_CreateNumber(ERR_NOT_READY));
            cJSON_AddItemToObject(obj, "msg", cJSON_CreateString(err_str(ERR_NOT_READY)));
            if(type == TH_TYPE_HTTP_GET || type == TH_TYPE_HTTP_POST){
                R.Result = tcp_json_to_http_response(obj, 200);
            }else{
                R.Result = cJSON_PrintUnformatted(obj);
            }
            cJSON_Delete(obj);
            obj = NULL;
        }
    }
    R.Size = R.Result ? strlen(R.Result) : 0;
    return R;
}



typedef struct {
    bool has_url;
    bool has_port;
    bool has_user;
    bool has_passwd;
    bool has_tls;
    bool has_cert;
    bool has_coin_type;
    const char *url;
    uint16_t port;
    const char *user;
    const char *passwd;
    uint16_t tls;
    const char *cert;
    const char *coin_type;
} pool_config_update_t;

static bool pool_parse_config(cJSON *item, pool_config_update_t *update)
{
    cJSON *value = NULL;

    if (!cJSON_IsObject(item) || update == NULL) {
        return false;
    }

    memset(update, 0, sizeof(*update));

    value = cJSON_GetObjectItem(item, "coin_type");
    if (value != NULL) {
        if (!cJSON_IsString(value) || !nvs_config_coin_type_valid(value->valuestring)) {
            return false;
        }
        update->has_coin_type = true;
        update->coin_type = value->valuestring;
    }

    value = cJSON_GetObjectItem(item, "url");
    if (value != NULL) {
        if (!cJSON_IsString(value) || value->valuestring == NULL) {
            return false;
        }
        update->has_url = true;
        update->url = value->valuestring;
    }

    value = cJSON_GetObjectItem(item, "port");
    if (value != NULL) {
        if (!cJSON_IsNumber(value) || value->valueint < 0 || value->valueint > UINT16_MAX) {
            return false;
        }
        update->has_port = true;
        update->port = (uint16_t)value->valueint;
    }

    value = cJSON_GetObjectItem(item, "user");
    if (value != NULL) {
        if (!cJSON_IsString(value) || value->valuestring == NULL) {
            return false;
        }
        update->has_user = true;
        update->user = value->valuestring;
    }

    value = cJSON_GetObjectItem(item, "passwd");
    if (value != NULL) {
        if (!cJSON_IsString(value) || value->valuestring == NULL) {
            return false;
        }
        update->has_passwd = !request_guard_is_mask(value->valuestring);
        update->passwd = value->valuestring;
    }

    value = cJSON_GetObjectItem(item, "tls");
    if (value != NULL) {
        if (!cJSON_IsNumber(value) || value->valueint < 0 || value->valueint > UINT16_MAX) {
            return false;
        }
        update->has_tls = true;
        update->tls = (uint16_t)value->valueint;
    }

    value = cJSON_GetObjectItem(item, "cert");
    if (value != NULL) {
        if (!cJSON_IsString(value) || value->valuestring == NULL) {
            return false;
        }
        update->has_cert = true;
        update->cert = value->valuestring;
    }

    return true;
}

static void pool_commit_config(const pool_config_update_t *update,
                               NvsConfigKey url_key,
                               NvsConfigKey port_key,
                               NvsConfigKey user_key,
                               NvsConfigKey pass_key,
                               NvsConfigKey tls_key,
                               NvsConfigKey cert_key,
                               NvsConfigKey coin_key)
{
    if (update == NULL) {
        return;
    }

    if (update->has_url) {
        nvs_config_set_string(url_key, update->url);
    }
    if (update->has_port) {
        nvs_config_set_u16(port_key, update->port);
    }
    if (update->has_user) {
        nvs_config_set_string(user_key, update->user);
    }
    if (update->has_passwd) {
        nvs_config_set_string(pass_key, update->passwd);
    }
    if (update->has_tls) {
        nvs_config_set_u16(tls_key, update->tls);
    }
    if (update->has_cert) {
        nvs_config_set_string(cert_key, update->cert);
    }
    if (update->has_coin_type) {
        nvs_config_set_string(coin_key, update->coin_type);
    }
}

static bool pool_append_json(cJSON *pools,
                             NvsConfigKey url_key,
                             NvsConfigKey port_key,
                             NvsConfigKey user_key,
                             NvsConfigKey pass_key,
                             NvsConfigKey tls_key)
{
    bool ok = false;
    cJSON *pool = NULL;
    char *url = NULL;
    char *user = NULL;
    char *passwd = NULL;

    if (pools == NULL) {
        return false;
    }

    pool = cJSON_CreateObject();
    if (pool == NULL) {
        return false;
    }

    url = nvs_config_get_string(url_key);
    user = nvs_config_get_string(user_key);
    passwd = nvs_config_get_string(pass_key);

    cJSON_AddStringToObject(pool, "url", url ? url : "");
    cJSON_AddNumberToObject(pool, "port", nvs_config_get_u16(port_key));
    cJSON_AddStringToObject(pool, "user", user ? user : "");
    cJSON_AddStringToObject(pool, "passwd", request_guard_masked(passwd));
    cJSON_AddNumberToObject(pool, "tls", nvs_config_get_u16(tls_key));
    cJSON_AddStringToObject(pool, "coin_type", nvs_config_get_pool_coin_type(url_key == NVS_CONFIG_FALLBACK_STRATUM_URL));
    cJSON_AddItemToArray(pools, pool);
    ok = true;

    if (url) free(url);
    if (user) free(user);
    if (passwd) free(passwd);

    return ok;
}


tcpHandlerResult_t doPoolsFunc(const uint8_t type, const uint32_t tick_id, const char *path, const char *body){
    tcpHandlerResult_t R = (tcpHandlerResult_t){0};

	cJSON *head = tcp_createJsonHead(path, tick_id);
    cJSON *obj = cJSON_Parse(body);

    if(obj && head){
        cJSON *pools = cJSON_GetObjectItem(obj, "pools");
        if (cJSON_IsArray(pools)) {
            int count = cJSON_GetArraySize(pools);
            if (count >= 2) {
                cJSON *item0 = cJSON_GetArrayItem(pools, 0);
                cJSON *item1 = cJSON_GetArrayItem(pools, 1);
                pool_config_update_t primary_update;
                pool_config_update_t fallback_update;
                bool updated = pool_parse_config(item0, &primary_update)
                               && pool_parse_config(item1, &fallback_update);

                if (!updated) {
                    goto pools_invalid_param;
                }

                pool_commit_config(&primary_update,
                                   NVS_CONFIG_STRATUM_URL,
                                   NVS_CONFIG_STRATUM_PORT,
                                   NVS_CONFIG_STRATUM_USER,
                                   NVS_CONFIG_STRATUM_PASS,
                                   NVS_CONFIG_STRATUM_TLS,
                                   NVS_CONFIG_STRATUM_CERT,
                                   NVS_CONFIG_STRATUM_COIN_TYPE);
                pool_commit_config(&fallback_update,
                                   NVS_CONFIG_FALLBACK_STRATUM_URL,
                                   NVS_CONFIG_FALLBACK_STRATUM_PORT,
                                   NVS_CONFIG_FALLBACK_STRATUM_USER,
                                   NVS_CONFIG_FALLBACK_STRATUM_PASS,
                                   NVS_CONFIG_FALLBACK_STRATUM_TLS,
                                   NVS_CONFIG_FALLBACK_STRATUM_CERT,
                                   NVS_CONFIG_FALLBACK_STRATUM_COIN_TYPE);

                cJSON_AddItemToObject(head, "code", cJSON_CreateNumber(ERR_OK));
                cJSON_AddItemToObject(head, "msg", cJSON_CreateString(err_str(ERR_OK)));

                if(type == TH_TYPE_HTTP_GET || type == TH_TYPE_HTTP_POST){
                    R.Result = tcp_json_to_http_response(head, 200);
                }else{
                    R.Result = cJSON_PrintUnformatted(head);
                }
                cJSON_Delete(head);
                head = NULL;
            }
        }
    }
pools_invalid_param:
    if(obj){
        cJSON_Delete(obj);
        obj = NULL;
    }
    if(head){
        cJSON_AddItemToObject(head, "code", cJSON_CreateNumber(ERR_INVALID_PARAM));
        cJSON_AddItemToObject(head, "msg", cJSON_CreateString(err_str(ERR_INVALID_PARAM)));
        if(type == TH_TYPE_HTTP_GET || type == TH_TYPE_HTTP_POST){
            R.Result = tcp_json_to_http_response(head, 200);
        }else{
            R.Result = cJSON_PrintUnformatted(head);
        }
        cJSON_Delete(head);
        head = NULL;
    }

    R.Size = R.Result ? strlen(R.Result) : 0;
    return R;
}


tcpHandlerResult_t doPoolsGetFunc(const uint8_t type, const uint32_t tick_id, const char *path, const char *body){
    tcpHandlerResult_t R = (tcpHandlerResult_t){0};
	cJSON *head = tcp_createJsonHead(path, tick_id);
    if(head){
        bool ok = false;
        cJSON *pools = cJSON_CreateArray();
        if(pools){
            ok = pool_append_json(pools,
                                  NVS_CONFIG_STRATUM_URL,
                                  NVS_CONFIG_STRATUM_PORT,
                                  NVS_CONFIG_STRATUM_USER,
                                  NVS_CONFIG_STRATUM_PASS,
                                  NVS_CONFIG_STRATUM_TLS)
                 && pool_append_json(pools,
                                     NVS_CONFIG_FALLBACK_STRATUM_URL,
                                     NVS_CONFIG_FALLBACK_STRATUM_PORT,
                                     NVS_CONFIG_FALLBACK_STRATUM_USER,
                                     NVS_CONFIG_FALLBACK_STRATUM_PASS,
                                     NVS_CONFIG_FALLBACK_STRATUM_TLS);

            if (ok) {
                cJSON_AddItemToObject(head, "pools", pools);
                pools = NULL;
            }
        }
        if (pools) {
            cJSON_Delete(pools);
        }

        cJSON_AddItemToObject(head, "code", cJSON_CreateNumber(ok ? ERR_OK : ERR_NO_MEMORY));
        cJSON_AddItemToObject(head, "msg", cJSON_CreateString(err_str(ok ? ERR_OK : ERR_NO_MEMORY)));
        if(type == TH_TYPE_HTTP_GET || type == TH_TYPE_HTTP_POST){
            R.Result = tcp_json_to_http_response(head, 200);
        }else{
            R.Result = cJSON_PrintUnformatted(head);
        }
        R.Size = R.Result ? strlen(R.Result) : 0;
    }
    if(head){
        cJSON_Delete(head);
        head = NULL;
    }
    return R;
}

/* explicit constructor-based registration removed per design */

void tcp_handlers_register_all(void)
{
    tcpHandlerReplaceFunc("/api/v1/info",          doInfoFunc, NULL);
    tcpHandlerReplaceFunc("/api/v1/bind",          doBindFunc, NULL);
    tcpHandlerReplaceFunc("/api/v1/secret_key",    doSecretKeyFunc, NULL);
    tcpHandlerReplaceFunc("/api/v1/reset",         doResetFunc, NULL);
    tcpHandlerReplaceFunc("/api/v1/scheduled",     doScheduledFunc, NULL);
    tcpHandlerReplaceFunc("/api/v1/scheduled_get", doScheduledGetFunc, NULL);
    tcpHandlerReplaceFunc("/api/v1/power_mode",    doPowerModeFunc, NULL);
    tcpHandlerReplaceFunc("/api/v1/sleep",         doSleepFunc, NULL);
    tcpHandlerReplaceFunc("/api/v1/power_off",     doPowerOffFunc, NULL);
    tcpHandlerReplaceFunc("/api/v1/power_on",      doPowerOnFunc, NULL);
    tcpHandlerReplaceFunc("/api/v1/power_restart", doPowerRestartFunc, NULL);
    tcpHandlerReplaceFunc("/api/v1/heart",         doHeartFunc, NULL);
    tcpHandlerReplaceFunc("/api/v1/pools",         doPoolsFunc, NULL);
    tcpHandlerReplaceFunc("/api/v1/pools_get",     doPoolsGetFunc, NULL);
    tcpHandlerReplaceFunc("/api/v1/config_set",    doConfigSetFunc, NULL);
    tcpHandlerReplaceFunc("/api/v1/config_get",    doConfigGetFunc, NULL);
    tcpHandlerReplaceFunc("/local/miner/reboot",   doMinerRebootFunc, NULL);
    tcpHandlerReplaceFunc("/local/miner/factory",  doMinerFactoryFunc, NULL);
}
