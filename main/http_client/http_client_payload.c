#include "startup_cooling.h"
/*************************************************************************
 * Payload builder for the device status report (heart)
 ************************************************************************/

#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include <math.h>
#include "esp_system.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "app_version.h"
#include "http_server.h"
#include "nvs_config.h"
#include "cJSON.h"
#include "http_client_internal.h"
#include "runtime_error.h"
#include "network_monitor.h"
#include "system.h"
#include "voltage_tuning.h"

static GlobalState *s_global_state = NULL;
static const char HEART_STATIC_FALLBACK[] = "{\"code\":0,\"tick\":0,\"control_enable\":false,\"wan_ip\":\"0.0.0.0\",\"wireless_ip\":\"0.0.0.0\",\"work_mode\":\"unknow\",\"power_mode\":\"unknow\",\"error-code\":[]}";

#define SCHEDULE_SLOT_COUNT 6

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

static const char *work_mode_to_string(uint16_t mode);
static uint16_t get_effective_work_mode(void);
static const char *power_mode_to_string(uint16_t mode);
static void get_ip_string(char *wan_ip, size_t wan_len, char *wlan_ip, size_t wlan_len);

#define CONTROL_ENABLE_BOOT_DELAY_US (60ULL * 1000000ULL)

static double round_to_2dp(double value)
{
    double scaled = value * 100.0;
    int64_t rounded = (int64_t)(scaled + (scaled >= 0.0 ? 0.5 : -0.5));
    return ((double)rounded) / 100.0;
}

static double round_to_3dp(double value)
{
    double scaled = value * 1000.0;
    int64_t rounded = (int64_t)(scaled + (scaled >= 0.0 ? 0.5 : -0.5));
    return ((double)rounded) / 1000.0;
}

static double round_to_1dp(double value)
{
    double scaled = value * 10.0;
    int64_t rounded = (int64_t)(scaled + (scaled >= 0.0 ? 0.5 : -0.5));
    return ((double)rounded) / 10.0;
}

static void add_number_or_zero(cJSON *obj, const char *name, bool supported, double value, int precision)
{
    if (!supported || !isfinite(value)) {
        value = 0.0;
    }

    if (precision == 2) {
        value = round_to_2dp(value);
    } else if (precision == 3) {
        value = round_to_3dp(value);
    }
    cJSON_AddNumberToObject(obj, name, value);
}

static double format_hashrate_for_report(double gh)
{
    /* Internal hashrate is in GH/s, report requires TH/s. */
    return round_to_3dp(gh / 1000.0);
}

static cJSON *runtime_error_create_item(const char *code, const char *first_seen, const char *reason)
{
    cJSON *item = cJSON_CreateObject();
    if (!item) {
        return NULL;
    }

    cJSON *time_node = cJSON_CreateString(first_seen);
    cJSON *reason_node = cJSON_CreateString(reason);
    if (!time_node || !reason_node) {
        if (time_node) {
            cJSON_Delete(time_node);
        }
        if (reason_node) {
            cJSON_Delete(reason_node);
        }
        cJSON_Delete(item);
        return NULL;
    }
    if (!cJSON_AddItemToObject(item, code, time_node)) {
        cJSON_Delete(time_node);
        cJSON_Delete(reason_node);
        cJSON_Delete(item);
        return NULL;
    }
    if (!cJSON_AddItemToObject(item, "reason", reason_node)) {
        cJSON_Delete(reason_node);
        cJSON_Delete(item);
        return NULL;
    }

    return item;
}

static bool heart_control_enable_value(uint64_t now_us)
{
    const SystemModule *system = s_global_state ? &s_global_state->SYSTEM_MODULE : NULL;
    bool control_enable = system ? system->control_enable : true;

    if (system && system->start_time > 0 && now_us > system->start_time &&
        (now_us - system->start_time) < CONTROL_ENABLE_BOOT_DELAY_US) {
        control_enable = false;
    }
    return control_enable;
}

static char *http_payload_build_heart_fallback(void)
{
    uint64_t now_us = (uint64_t)esp_timer_get_time();
    uint64_t tick = now_us / 1000ULL;
    bool control_enable = heart_control_enable_value(now_us);
    char wan_ip[16] = "0.0.0.0";
    char wlan_ip[16] = "0.0.0.0";

    get_ip_string(wan_ip, sizeof(wan_ip), wlan_ip, sizeof(wlan_ip));

    const char *work_mode = work_mode_to_string(get_effective_work_mode());
    const char *power_mode = power_mode_to_string(nvs_config_get_u16(NVS_CONFIG_COMMON_POWER_MODE));
    int needed = snprintf(NULL,
                          0,
                          "{\"code\":0,\"tick\":%llu,\"control_enable\":%s,"
                          "\"wan_ip\":\"%s\",\"wireless_ip\":\"%s\","
                          "\"work_mode\":\"%s\",\"power_mode\":\"%s\",\"error-code\":[]}",
                          (unsigned long long)tick,
                          control_enable ? "true" : "false",
                          wan_ip,
                          wlan_ip,
                          work_mode,
                          power_mode);
    if (needed < 0) {
        return NULL;
    }

    char *payload = (char *)malloc((size_t)needed + 1);
    if (!payload) {
        return NULL;
    }

    snprintf(payload,
             (size_t)needed + 1,
             "{\"code\":0,\"tick\":%llu,\"control_enable\":%s,"
             "\"wan_ip\":\"%s\",\"wireless_ip\":\"%s\","
             "\"work_mode\":\"%s\",\"power_mode\":\"%s\",\"error-code\":[]}",
             (unsigned long long)tick,
             control_enable ? "true" : "false",
             wan_ip,
             wlan_ip,
             work_mode,
             power_mode);
    return payload;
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
        if (nvs_config_get_u16(s_sched_on_hour_keys[i]) != 0 ||
            nvs_config_get_u16(s_sched_on_min_keys[i]) != 0 ||
            nvs_config_get_u16(s_sched_on_sec_keys[i]) != 0 ||
            nvs_config_get_u16(s_sched_off_hour_keys[i]) != 0 ||
            nvs_config_get_u16(s_sched_off_min_keys[i]) != 0 ||
            nvs_config_get_u16(s_sched_off_sec_keys[i]) != 0) {
            return true;
        }
    }
    return false;
}

static uint16_t get_effective_work_mode(void)
{
    uint16_t wm = nvs_config_get_u16(NVS_CONFIG_COMMON_WORK_MODE);
    if (wm == 1 && !has_any_scheduled_config()) {
        return 0;
    }
    // In scheduled mode, keep reporting scheduled even when currently sleeping.
    if (wm == 1) {
        return 1;
    }
    if (s_global_state && s_global_state->SYSTEM_MODULE.sleep_mode_active) {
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

void http_payload_set_global_state(GlobalState *global_state)
{
    s_global_state = global_state;
}

static void get_ip_string(char *wan_ip, size_t wan_len, char *wlan_ip, size_t wlan_len)
{
    if (wan_ip && wan_len) { wan_ip[0] = '\0'; }
    if (wlan_ip && wlan_len) { wlan_ip[0] = '\0'; }

    esp_netif_t *sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (sta && wlan_ip) {
        esp_netif_ip_info_t ip;
        if (esp_netif_get_ip_info(sta, &ip) == ESP_OK) {
            snprintf(wlan_ip, wlan_len, "%u.%u.%u.%u",
                     (unsigned int)(ip.ip.addr & 0xFF),
                     (unsigned int)((ip.ip.addr >> 8) & 0xFF),
                     (unsigned int)((ip.ip.addr >> 16) & 0xFF),
                     (unsigned int)((ip.ip.addr >> 24) & 0xFF));
        }
    }

    esp_netif_t *eth = esp_netif_get_handle_from_ifkey("ETH_DEF");
    if (eth && wan_ip) {
        esp_netif_ip_info_t ip;
        if (esp_netif_get_ip_info(eth, &ip) == ESP_OK) {
            snprintf(wan_ip, wan_len, "%u.%u.%u.%u",
                     (unsigned int)(ip.ip.addr & 0xFF),
                     (unsigned int)((ip.ip.addr >> 8) & 0xFF),
                     (unsigned int)((ip.ip.addr >> 16) & 0xFF),
                     (unsigned int)((ip.ip.addr >> 24) & 0xFF));
        }
    }

    if (wan_ip && wan_len && wan_ip[0] == '\0') { snprintf(wan_ip, wan_len, "0.0.0.0"); }
    if (wlan_ip && wlan_len && wlan_ip[0] == '\0') { snprintf(wlan_ip, wlan_len, "0.0.0.0"); }
}

static cJSON *build_scheduleds_json(void)
{
    cJSON *arr = cJSON_CreateArray();
    if (!arr) return NULL;
    for (int i = 0; i < SCHEDULE_SLOT_COUNT; ++i) {
        cJSON *o = cJSON_CreateObject();
        if (!o) {
            continue;
        }
        cJSON_AddNumberToObject(o, "on_hour", nvs_config_get_u16(s_sched_on_hour_keys[i]));
        cJSON_AddNumberToObject(o, "on_min", nvs_config_get_u16(s_sched_on_min_keys[i]));
        cJSON_AddNumberToObject(o, "on_sec", nvs_config_get_u16(s_sched_on_sec_keys[i]));
        cJSON_AddNumberToObject(o, "off_hour", nvs_config_get_u16(s_sched_off_hour_keys[i]));
        cJSON_AddNumberToObject(o, "off_min", nvs_config_get_u16(s_sched_off_min_keys[i]));
        cJSON_AddNumberToObject(o, "off_sec", nvs_config_get_u16(s_sched_off_sec_keys[i]));
        cJSON_AddItemToArray(arr, o);
    }
    return arr;
}

static cJSON *build_pools_json(void)
{
    cJSON *arr = cJSON_CreateArray(); if (!arr) return NULL;
    char *p0url = nvs_config_get_string(NVS_CONFIG_STRATUM_URL); char *p0usr = nvs_config_get_string(NVS_CONFIG_STRATUM_USER); char *p0pwd = nvs_config_get_string(NVS_CONFIG_STRATUM_PASS);
    cJSON *p0 = cJSON_CreateObject(); if (p0){ cJSON_AddStringToObject(p0, "url", p0url ? p0url : ""); cJSON_AddStringToObject(p0, "user", p0usr ? p0usr : ""); cJSON_AddStringToObject(p0, "passwd", p0pwd ? p0pwd : ""); cJSON_AddStringToObject(p0, "coin_type", nvs_config_get_pool_coin_type(false)); cJSON_AddItemToArray(arr, p0);} if (p0url) free(p0url); if (p0usr) free(p0usr); if (p0pwd) free(p0pwd);
    char *p1url = nvs_config_get_string(NVS_CONFIG_FALLBACK_STRATUM_URL); char *p1usr = nvs_config_get_string(NVS_CONFIG_FALLBACK_STRATUM_USER); char *p1pwd = nvs_config_get_string(NVS_CONFIG_FALLBACK_STRATUM_PASS);
    cJSON *p1 = cJSON_CreateObject(); if (p1){ cJSON_AddStringToObject(p1, "url", p1url ? p1url : ""); cJSON_AddStringToObject(p1, "user", p1usr ? p1usr : ""); cJSON_AddStringToObject(p1, "passwd", p1pwd ? p1pwd : ""); cJSON_AddStringToObject(p1, "coin_type", nvs_config_get_pool_coin_type(true)); cJSON_AddItemToArray(arr, p1);} if (p1url) free(p1url); if (p1usr) free(p1usr); if (p1pwd) free(p1pwd);
    cJSON *p2 = cJSON_CreateObject(); if (p2){ cJSON_AddStringToObject(p2, "url", ""); cJSON_AddStringToObject(p2, "user", ""); cJSON_AddStringToObject(p2, "passwd", ""); cJSON_AddItemToArray(arr, p2);}    
    return arr;
}

static cJSON *build_pools_heart_json(void)
{
    cJSON *arr = cJSON_CreateArray();
    if (!arr) return NULL;

    const SystemModule *system = s_global_state ? &s_global_state->SYSTEM_MODULE : NULL;
    bool using_fallback = system ? system->is_using_fallback : false;
    bool stratum_alive = system && (strcmp(system->pool_connection_info, "Not Connected") != 0);
    uint64_t active_getworks = system ? system->work_received : 0;
    uint64_t active_accepted = system ? system->shares_accepted : 0;
    uint64_t active_rejected = system ? system->shares_rejected : 0;

    char *p0url = nvs_config_get_string(NVS_CONFIG_STRATUM_URL);
    char *p0usr = nvs_config_get_string(NVS_CONFIG_STRATUM_USER);
    cJSON *p0 = cJSON_CreateObject();
    if (p0) {
        cJSON_AddNumberToObject(p0, "id", 1);
        cJSON_AddStringToObject(p0, "url", p0url ? p0url : "");
        cJSON_AddStringToObject(p0, "user", p0usr ? p0usr : "");
        cJSON_AddStringToObject(p0, "status", (!using_fallback && stratum_alive) ? "Alive" : "Dead");
        cJSON_AddNumberToObject(p0, "difficulty", !using_fallback ? (system ? system->pool_difficulty : nvs_config_get_u16(NVS_CONFIG_STRATUM_DIFFICULTY)) : 0);
        cJSON_AddNumberToObject(p0, "getworks", !using_fallback ? (double)active_getworks : 0);
        cJSON_AddNumberToObject(p0, "accepted", !using_fallback ? (double)active_accepted : 0);
        cJSON_AddNumberToObject(p0, "rejected", !using_fallback ? (double)active_rejected : 0);
        cJSON_AddItemToArray(arr, p0);
    }
    if (p0url) free(p0url);
    if (p0usr) free(p0usr);

    char *p1url = nvs_config_get_string(NVS_CONFIG_FALLBACK_STRATUM_URL);
    char *p1usr = nvs_config_get_string(NVS_CONFIG_FALLBACK_STRATUM_USER);
    cJSON *p1 = cJSON_CreateObject();
    if (p1) {
        cJSON_AddNumberToObject(p1, "id", 2);
        cJSON_AddStringToObject(p1, "url", p1url ? p1url : "");
        cJSON_AddStringToObject(p1, "user", p1usr ? p1usr : "");
        cJSON_AddStringToObject(p1, "status", (using_fallback && stratum_alive) ? "Alive" : "Dead");
        cJSON_AddNumberToObject(p1, "difficulty", using_fallback ? (system ? system->fallback_pool_difficulty : nvs_config_get_u16(NVS_CONFIG_FALLBACK_STRATUM_DIFFICULTY)) : 0);
        cJSON_AddNumberToObject(p1, "getworks", using_fallback ? (double)active_getworks : 0);
        cJSON_AddNumberToObject(p1, "accepted", using_fallback ? (double)active_accepted : 0);
        cJSON_AddNumberToObject(p1, "rejected", using_fallback ? (double)active_rejected : 0);
        cJSON_AddItemToArray(arr, p1);
    }
    if (p1url) free(p1url);
    if (p1usr) free(p1usr);

    cJSON *p2 = cJSON_CreateObject();
    if (p2) {
        cJSON_AddNumberToObject(p2, "id", 3);
        cJSON_AddStringToObject(p2, "url", "");
        cJSON_AddStringToObject(p2, "user", "");
        cJSON_AddStringToObject(p2, "status", "Dead");
        cJSON_AddNumberToObject(p2, "difficulty", 0);
        cJSON_AddNumberToObject(p2, "getworks", 0);
        cJSON_AddNumberToObject(p2, "accepted", 0);
        cJSON_AddNumberToObject(p2, "rejected", 0);
        cJSON_AddItemToArray(arr, p2);
    }
    return arr;
}

char *http_payload_build_heart(void)
{
    cJSON *obj = cJSON_CreateObject();
    if (!obj) {
        LOG_HTTP_ERROR("heart payload root create failed");
        return http_payload_build_heart_fallback();
    }

    const SystemModule *system = s_global_state ? &s_global_state->SYSTEM_MODULE : NULL;
    const PowerManagementModule *pm = s_global_state ? &s_global_state->POWER_MANAGEMENT_MODULE : NULL;
    uint64_t now_us = (uint64_t)esp_timer_get_time();
    bool control_enable = heart_control_enable_value(now_us);

    cJSON_AddNumberToObject(obj, "code", 0);
    cJSON_AddNumberToObject(obj, "tick", (double)(now_us / 1000ULL));
    cJSON_AddBoolToObject(obj, "control_enable", control_enable);
    cJSON_AddBoolToObject(obj, "boot_time_valid", system ? system->boot_time_valid : false);

    char wan_ip[16], wlan_ip[16];
    get_ip_string(wan_ip, sizeof(wan_ip), wlan_ip, sizeof(wlan_ip));
    cJSON_AddStringToObject(obj, "wan_ip", wan_ip);
    cJSON_AddStringToObject(obj, "wireless_ip", wlan_ip);

    cJSON_AddStringToObject(obj, "led_status", led_status_to_string(SYSTEM_get_led_status(system)));
    cJSON_AddStringToObject(obj, "work_mode",
                            work_mode_to_string(get_effective_work_mode()));
    cJSON_AddStringToObject(obj, "power_mode",
                            power_mode_to_string(nvs_config_get_u16(NVS_CONFIG_COMMON_POWER_MODE)));

    cJSON *miner = cJSON_CreateObject();
    if (miner) {
        bool is_working = !(system && system->sleep_mode_active);
        cJSON_AddStringToObject(miner, "working", is_working ? "true" : "false");
        cJSON_AddStringToObject(miner, "cointype", system &&
            (system->is_using_fallback ? system->fallback_pool_is_other_coin : system->pool_is_other_coin) ? "OTHER" : "BTC");
        cJSON_AddNumberToObject(miner, "best_diff",
                                system ? system->best_nonce_diff : nvs_config_get_u64(NVS_CONFIG_BEST_DIFF));
        cJSON_AddNumberToObject(miner, "freq", round_to_1dp(pm ? pm->frequency_value : 0.0));
        cJSON_AddItemToObject(obj, "miner", miner);
    }

    cJSON *power = cJSON_CreateObject();
    if (power) {
        bool has_input_monitor = s_global_state &&
                                 (s_global_state->DEVICE_CONFIG.TPS546 || s_global_state->DEVICE_CONFIG.INA260);
        cJSON_AddNumberToObject(power, "pin", round_to_2dp(pm ? pm->power : 0.0));
        cJSON_AddNumberToObject(power, "fanspeed", pm ? pm->fan_rpm : 0);
        cJSON_AddNumberToObject(power, "temp0", round_to_2dp(pm ? pm->chip_temp_avg : 0.0));
        add_number_or_zero(power, "vin", has_input_monitor, pm ? pm->voltage / 1000.0 : 0.0, 3);
        add_number_or_zero(power,
                           "vout",
                           pm && pm->core_voltage_mv >= 0,
                           pm ? pm->core_voltage_mv / 1000.0 : 0.0,
                           3);
        add_number_or_zero(power, "iout", has_input_monitor, pm ? pm->current / 1000.0 : 0.0, 3);
        uint16_t configured_voltage_mv = 0;
        if (s_global_state) {
            POWER_MANAGEMENT_get_active_settings(s_global_state, NULL, &configured_voltage_mv);
        }
        cJSON_AddNumberToObject(power, "vout_cfg", configured_voltage_mv / 1000.0);
        cJSON_AddBoolToObject(power, "vt_en", voltage_tuning_is_enabled(s_global_state));
        cJSON_AddItemToObject(obj, "power", power);
    }

    cJSON_AddNumberToObject(obj, "wifi_rssi", system ? system->wifi_rssi_dbm : -128);
    cJSON *ram_free = cJSON_CreateObject();
    if (ram_free) {
        cJSON_AddNumberToObject(ram_free, "Internal", heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
        cJSON_AddNumberToObject(ram_free, "InternalMin", heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL));
        cJSON_AddNumberToObject(ram_free, "InternalLargest", heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
        cJSON_AddNumberToObject(ram_free, "Spiram", heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
        cJSON_AddItemToObject(obj, "ram_free", ram_free);
    }

    cJSON *thermal = cJSON_CreateObject();
    if (thermal) {
        float ambi_temp_init = startup_cooling_get_initial(s_global_state);
        if (isfinite(ambi_temp_init)) {
            cJSON_AddNumberToObject(thermal, "ambi_temp_init", round_to_2dp(ambi_temp_init));
        } else {
            cJSON_AddNullToObject(thermal, "ambi_temp_init");
        }
        float ambi_temp = pm ? pm->ambi_temp : NAN;
        if (isfinite(ambi_temp)) {
            cJSON_AddNumberToObject(thermal, "ambi_temp", round_to_2dp(ambi_temp));
        } else {
            cJSON_AddNullToObject(thermal, "ambi_temp");
        }
        double asic_temp = -1.0;
        if (pm && pm->chip_temp_avg >= 0.0) {
            asic_temp = pm->chip_temp_avg;
        }
        if (pm && pm->chip_temp2_avg >= 0.0 && pm->chip_temp2_avg > asic_temp) {
            asic_temp = pm->chip_temp2_avg;
        }
        add_number_or_zero(thermal, "asic_temp", asic_temp >= 0.0, asic_temp, 2);
        add_number_or_zero(thermal,
                           "pwr_temp",
                           s_global_state && s_global_state->DEVICE_CONFIG.TPS546,
                           pm ? pm->vr_temp : 0.0,
                           2);

        cJSON_AddNumberToObject(thermal, "target_temp", round_to_1dp(pm ? pm->target_temp : 0.0));
        cJSON_AddNumberToObject(thermal, "min_duty", pm ? pm->min_duty : 0);
        cJSON_AddNumberToObject(thermal, "fan_duty", round_to_1dp(pm ? pm->fan_perc : 0.0));
        cJSON_AddNumberToObject(thermal, "sub_fan_duty",
                               round_to_1dp(pm && s_global_state && s_global_state->DEVICE_CONFIG.EMC2302 ? pm->fan_perc : 0.0));
        cJSON_AddBoolToObject(thermal, "auto_ctrl", pm ? pm->auto_ctrl : false);
        cJSON_AddBoolToObject(thermal,
                              "sub_fan_link",
                              s_global_state ? s_global_state->DEVICE_CONFIG.EMC2302 : false);
        cJSON_AddItemToObject(obj, "thermal", thermal);
    }

    cJSON *pools = build_pools_heart_json();
    if (pools) cJSON_AddItemToObject(obj, "pools", pools);

    cJSON *summary = cJSON_CreateObject();
    if (summary) {
        uint64_t elapsed = 0;
        uint64_t bootup_time = now_us / 1000000ULL;
        double chip_temp = round_to_2dp(pm ? pm->chip_temp_avg : 0.0);
        if (system && system->start_time > 0) {
            if (now_us > system->start_time) {
                elapsed = (now_us - system->start_time) / 1000000ULL;
            }
        }
        cJSON_AddNumberToObject(summary, "elapsed", (double)elapsed);
        cJSON_AddNumberToObject(summary, "accepted", system ? (double)system->shares_accepted : 0);
        cJSON_AddNumberToObject(summary, "rejected", system ? (double)system->shares_rejected : 0);
        cJSON_AddNumberToObject(obj, "error-percentage", system ? round_to_2dp(system->error_percentage) : 0.0);
        cJSON_AddNumberToObject(obj, "error-percentage-avg", system ? round_to_2dp(system->error_percentage_average) : 0.0);
        cJSON_AddNumberToObject(summary, "hash-average", format_hashrate_for_report(system ? system->hashrate_average : 0.0));
        cJSON_AddNumberToObject(summary, "hash-1min", format_hashrate_for_report(system ? system->hashrate_1m : 0.0));
        cJSON_AddNumberToObject(summary, "hash-15min", format_hashrate_for_report(system ? system->hashrate_10m : 0.0));
        cJSON_AddNumberToObject(summary, "hash-1h", format_hashrate_for_report(system ? system->hashrate_1h : 0.0));
        cJSON_AddNumberToObject(summary, "hash-realtime", format_hashrate_for_report(system ? system->current_hashrate : 0.0));
        cJSON_AddNumberToObject(summary, "hash-average-8c", format_hashrate_for_report(system ? system->hashrate_8c_average : 0.0));
        cJSON_AddNumberToObject(summary, "hash-realtime-8c", format_hashrate_for_report(system ? system->hashrate_8c : 0.0));
        cJSON_AddNumberToObject(summary, "fan-speed-in", pm ? pm->fan_rpm : 0);
        cJSON_AddNumberToObject(summary, "fan-speed-out", pm ? pm->fan_rpm : 0);
        cJSON *board_temp = cJSON_CreateArray();
        if (board_temp) {
            double ambi_temp = pm ? pm->ambi_temp : NAN;
            for (int i = 0; i < 3; ++i) {
                cJSON_AddItemToArray(board_temp, isfinite(ambi_temp) ?
                    cJSON_CreateNumber(round_to_2dp(ambi_temp)) : cJSON_CreateNull());
            }
            cJSON_AddItemToObject(summary, "board-temperature", board_temp);
        }
        cJSON_AddNumberToObject(summary, "chip-temp-min", chip_temp);
        cJSON_AddNumberToObject(summary, "chip-temp-avg", chip_temp);
        cJSON_AddNumberToObject(summary, "chip-temp-max", chip_temp);
        cJSON_AddNumberToObject(summary, "bootup-time", (double)bootup_time);
        cJSON_AddItemToObject(obj, "summary", summary);
    }

    network_monitor_append_heart_json(obj);

    bool include_upgrade = false;
    if (system) {
        if (system->upgrade_report_to_server && system->is_firmware_update) {
            include_upgrade = true;
        } else if (system->upgrade_report_to_server &&
                   (strcmp(system->upgrade_status, "downloading") == 0 ||
                    strcmp(system->upgrade_status, "checking") == 0 ||
                    strcmp(system->upgrade_status, "cooling") == 0)) {
            include_upgrade = true;
        }
    }

    if (include_upgrade) {
        cJSON *upgrade = cJSON_CreateObject();
        if (!upgrade) {
            cJSON_Delete(obj);
            LOG_HTTP_ERROR("heart payload upgrade create failed");
            return http_payload_build_heart_fallback();
        }
        char app_version[32] = {0};
        char *hw = nvs_config_get_string(NVS_CONFIG_BOARD_VERSION);
        char *model = nvs_config_get_string(NVS_CONFIG_DEVICE_MODEL);
        app_version_get(app_version, sizeof(app_version));

        const char *upgrade_status = (system && system->upgrade_status[0] != '\0') ? system->upgrade_status : "";
        const char *fallback_hw = hw;
        if (hw && strcmp(hw, "601a") == 0 && device_config_is_hw_version_v5()) {
            fallback_hw = "602a";
        }
        const char *upgrade_hw = (system && system->upgrade_hw_version[0] != '\0') ? system->upgrade_hw_version : (fallback_hw ? fallback_hw : "");
        const char *upgrade_sdk = (system && system->upgrade_sdk_version[0] != '\0') ? system->upgrade_sdk_version : esp_get_idf_version();
        const char *upgrade_app = (system && system->upgrade_app_version[0] != '\0') ? system->upgrade_app_version : app_version;
        const char *upgrade_model = (system && system->upgrade_model[0] != '\0') ? system->upgrade_model : (model ? model : "");
        int upgrade_errcode = system ? (int)system->upgrade_errcode : 0;
        int upgrade_progress = system ? (int)system->upgrade_progress : 0;

        cJSON_AddStringToObject(upgrade, "status", upgrade_status);
        cJSON_AddStringToObject(upgrade, "hw_version", upgrade_hw);
        cJSON_AddStringToObject(upgrade, "sdk_version", upgrade_sdk);
        cJSON_AddStringToObject(upgrade, "app_version", upgrade_app);
        cJSON_AddStringToObject(upgrade, "model", upgrade_model);
        cJSON_AddNumberToObject(upgrade, "errcode", upgrade_errcode);
        cJSON_AddNumberToObject(upgrade, "progress", upgrade_progress);
        cJSON_AddItemToObject(obj, "upgrade", upgrade);

        if (hw) free(hw);
        if (model) free(model);
    }

    cJSON *err = cJSON_CreateArray();
    if (!err) {
        cJSON_Delete(obj);
        LOG_HTTP_ERROR("heart payload error-code array create failed");
        return http_payload_build_heart_fallback();
    }
    if (err) {
        runtime_error_snapshot_t runtime_error_snapshot = {0};
        if (runtime_error_snapshot_init(&runtime_error_snapshot)) {
            (void)runtime_error_snapshot_copy(&runtime_error_snapshot);
            for (size_t i = 0; i < runtime_error_snapshot.count; i++) {
                const runtime_error_item_t *runtime_error = &runtime_error_snapshot.items[i];
                cJSON *item = runtime_error_create_item(runtime_error->code,
                                                        runtime_error->first_seen,
                                                        runtime_error->reason);
                if (!item) {
                    LOG_HTTP_ERROR("runtime error item create failed for %s", runtime_error->code);
                    break;
                }
                if (!cJSON_AddItemToArray(err, item)) {
                    cJSON_Delete(item);
                    LOG_HTTP_ERROR("runtime error item append failed for %s", runtime_error->code);
                    break;
                }
            }
            runtime_error_snapshot_deinit(&runtime_error_snapshot);
        } else {
            LOG_HTTP_ERROR("runtime error snapshot init failed");
        }
    }
    if (err) cJSON_AddItemToObject(obj, "error-code", err);

    cJSON *hardware = cJSON_CreateObject();
    if (hardware) {
        cJSON_AddBoolToObject(hardware, "bluetoothd", true);
        cJSON_AddBoolToObject(hardware, "wire_wan", false);
        cJSON_AddBoolToObject(hardware, "wire_lan", false);
        cJSON_AddBoolToObject(hardware, "wireless", true);
        cJSON_AddItemToObject(obj, "hardware", hardware);
    }

    char *out = cJSON_PrintUnformatted(obj);
    cJSON_Delete(obj);
    if (!out) {
        LOG_HTTP_ERROR("heart payload print failed");
        return http_payload_build_heart_fallback();
    }
    return out;
}

const char *http_payload_build_heart_or_static(char **owned_payload)
{
    if (!owned_payload) {
        return HEART_STATIC_FALLBACK;
    }
    *owned_payload = http_payload_build_heart();
    return *owned_payload ? *owned_payload : HEART_STATIC_FALLBACK;
}
