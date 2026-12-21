#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "esp_mac.h"

#include "app_version.h"
#include "factory/factory_command_utils.h"

static const uint16_t FACTORY_FAN_CURVE_TARGET_RPM_DEFAULT[FACTORY_FAN_CURVE_POINT_COUNT] = {
    629, 1699, 2780, 4178, 5336, 6390, 7577, 8028, 8139, 8219
};
static const uint16_t FACTORY_FAN_CURVE_MIN_RPM_DEFAULT[FACTORY_FAN_CURVE_POINT_COUNT] = {
    100, 100, 100, 100, 100, 100, 100, 100, 100, 100
};
static const uint16_t FACTORY_FAN_CURVE_MAX_RPM_DEFAULT[FACTORY_FAN_CURVE_POINT_COUNT] = {
    9000, 9000, 9000, 9000, 9000, 9000, 9000, 9000, 9000, 9000
};
static const uint8_t FACTORY_FAN_DUTY_POINTS_DEFAULT[FACTORY_FAN_CURVE_POINT_COUNT] = {
    10, 20, 30, 40, 50, 60, 70, 80, 90, 100
};
static FactoryFanSampleConfig s_fan_sample_config = {
    .initial_settle_delay_ms = FACTORY_FAN_SAMPLE_INITIAL_SETTLE_MS_DEFAULT,
    .settle_delay_ms = FACTORY_FAN_SAMPLE_SETTLE_MS_DEFAULT,
    .sample_interval_ms = FACTORY_FAN_SAMPLE_INTERVAL_MS_DEFAULT,
    .sample_count = FACTORY_FAN_SAMPLE_COUNT_DEFAULT,
};
static const char *FACTORY_SKIP_ITEM_SCREEN = "SCREEN";
static const char *FACTORY_SKIP_ITEM_FAN = "FAN";

static bool factory_parse_u32_json_field(cJSON *param, const char *name, uint32_t min_value, uint32_t max_value, uint32_t *out_value)
{
    cJSON *value = cJSON_GetObjectItem(param, name);
    if (value == NULL) {
        return true;
    }

    if (!cJSON_IsNumber(value) || value->valuedouble < (double)min_value || value->valuedouble > (double)max_value) {
        return false;
    }

    if (out_value != NULL) {
        *out_value = (uint32_t)value->valueint;
    }
    return true;
}

void factory_send_cmd_response(uint32_t tick, const char *cmd, bool success, int32_t code, void *param_obj)
{
    cJSON *root = cJSON_CreateObject();
    if (!root) {
        printf("{\"tick\":%u,\"cmd\":\"%s\",\"result\":\"FAILED\",\"code\":-100}\n",
               (unsigned)tick, cmd ? cmd : "");
        return;
    }

    cJSON_AddNumberToObject(root, "tick", tick);
    cJSON_AddStringToObject(root, "cmd", cmd ? cmd : "");
    cJSON_AddStringToObject(root, "result", success ? "SUCCESS" : "FAILED");
    cJSON_AddNumberToObject(root, "code", success ? 0 : code);

    if (success) {
        if (param_obj) {
            cJSON_AddItemToObject(root, "param", (cJSON *)param_obj);
        } else {
            cJSON_AddItemToObject(root, "param", cJSON_CreateObject());
        }
    }

    char *out = cJSON_PrintUnformatted(root);
    if (out) {
        printf("%s\n", out);
        free(out);
    } else {
        printf("{\"tick\":%u,\"cmd\":\"%s\",\"result\":\"FAILED\",\"code\":-101}\n",
               (unsigned)tick, cmd ? cmd : "");
    }

    cJSON_Delete(root);
}

void factory_get_string_config(NvsConfigKey key, const char *fallback, char *out, size_t out_size)
{
    if (out == NULL || out_size == 0) {
        return;
    }

    memset(out, 0, out_size);
    char *value = nvs_config_get_string(key);
    if (value != NULL) {
        snprintf(out, out_size, "%s", value);
        free(value);
        return;
    }

    if (fallback != NULL) {
        snprintf(out, out_size, "%s", fallback);
    }
}

void factory_get_sn(char *out, size_t out_size)
{
    factory_get_string_config(NVS_CONFIG_SN, "UNKNOWN_SN", out, out_size);
}

void factory_get_duid(char *out, size_t out_size)
{
    factory_get_string_config(NVS_CONFIG_DUID, "", out, out_size);
}

void factory_get_model(char *out, size_t out_size)
{
    factory_get_string_config(NVS_CONFIG_DEVICE_MODEL, "LT-001", out, out_size);
}

void factory_get_app_version(char *out, size_t out_size)
{
    app_version_get(out, out_size);
}

void factory_get_wifi_ssid(char *out, size_t out_size)
{
    factory_get_string_config(NVS_CONFIG_WIFI_SSID, "", out, out_size);
}

void factory_get_wifi_password(char *out, size_t out_size)
{
    factory_get_string_config(NVS_CONFIG_WIFI_PASS, "", out, out_size);
}

void factory_get_mac(char *out, size_t out_size)
{
    if (out == NULL || out_size == 0) {
        return;
    }

    memset(out, 0, out_size);
    uint8_t mac[6] = {0};
    if (esp_efuse_mac_get_default(mac) == ESP_OK) {
        snprintf(out, out_size, "%02X:%02X:%02X:%02X:%02X:%02X",
                 mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
        return;
    }

    snprintf(out, out_size, "%s", "01:02:03:04:05:06");
}

FactorySkipConfig factory_get_skip_config(void)
{
    FactorySkipConfig cfg;

    memset(&cfg, 0, sizeof(cfg));
    factory_settings_load_skip(&cfg);
    return cfg;
}

void factory_apply_skip_items_csv(const char *skip_items_csv)
{
    FactorySkipConfig cfg;

    memset(&cfg, 0, sizeof(cfg));
    if (skip_items_csv != NULL) {
        if (strstr(skip_items_csv, FACTORY_SKIP_ITEM_SCREEN) != NULL) {
            cfg.skip_screen = true;
        }
        if (strstr(skip_items_csv, FACTORY_SKIP_ITEM_FAN) != NULL) {
            cfg.skip_fan = true;
        }
    }
    factory_settings_save_skip(&cfg);
}

char *factory_build_skip_items_csv_from_array(cJSON *skip_items)
{
    if (skip_items == NULL) {
        return NULL;
    }
    if (!cJSON_IsArray(skip_items)) {
        return (char *)-1;
    }

    bool skip_screen = false;
    bool skip_fan = false;
    cJSON *item = NULL;
    cJSON_ArrayForEach(item, skip_items) {
        if (!cJSON_IsString(item) || item->valuestring == NULL) {
            return (char *)-1;
        }

        if (strcasecmp(item->valuestring, FACTORY_SKIP_ITEM_SCREEN) == 0) {
            skip_screen = true;
        } else if (strcasecmp(item->valuestring, FACTORY_SKIP_ITEM_FAN) == 0) {
            skip_fan = true;
        } else {
            return (char *)-1;
        }
    }

    char csv[32] = {0};
    if (skip_screen && skip_fan) {
        snprintf(csv, sizeof(csv), "%s,%s", FACTORY_SKIP_ITEM_SCREEN, FACTORY_SKIP_ITEM_FAN);
    } else if (skip_screen) {
        snprintf(csv, sizeof(csv), "%s", FACTORY_SKIP_ITEM_SCREEN);
    } else if (skip_fan) {
        snprintf(csv, sizeof(csv), "%s", FACTORY_SKIP_ITEM_FAN);
    }

    return strdup(csv);
}

bool factory_parse_fan_curve_csv(const char *curve_csv, uint16_t *out_curve, size_t out_size)
{
    if (curve_csv == NULL || out_curve == NULL || out_size == 0) {
        return false;
    }

    size_t count = 0;
    const char *cursor = curve_csv;
    while (*cursor != '\0' && count < out_size) {
        while (*cursor == ' ' || *cursor == '\t' || *cursor == ',') {
            cursor++;
        }

        if (*cursor == '\0') {
            break;
        }

        char *end_ptr = NULL;
        unsigned long rpm = strtoul(cursor, &end_ptr, 10);
        if (end_ptr == cursor || rpm == 0 || rpm > 65535UL) {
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

bool factory_validate_fan_curve_monotonic(const uint16_t *curve, size_t curve_size)
{
    if (curve == NULL || curve_size == 0) {
        return false;
    }

    for (size_t i = 1; i < curve_size; i++) {
        if (curve[i] <= curve[i - 1]) {
            return false;
        }
    }

    return true;
}

static void factory_load_fan_curve_config(NvsConfigKey key,
                                          const uint16_t *default_curve,
                                          uint16_t *out_curve,
                                          size_t out_size,
                                          bool require_monotonic)
{
    memcpy(out_curve, default_curve, out_size * sizeof(uint16_t));

    char *curve_csv = nvs_config_get_string(key);
    if (curve_csv == NULL) {
        return;
    }

    if (!factory_parse_fan_curve_csv(curve_csv, out_curve, out_size) ||
        (require_monotonic && !factory_validate_fan_curve_monotonic(out_curve, out_size))) {
        memcpy(out_curve, default_curve, out_size * sizeof(uint16_t));
    }

    free(curve_csv);
}

void factory_load_fan_curve_for_validation(uint16_t *out_curve, size_t out_size)
{
    factory_load_fan_curve_config(NVS_CONFIG_FACTORY_FAN_CURVE_TARGET_RPM,
                                  FACTORY_FAN_CURVE_TARGET_RPM_DEFAULT,
                                  out_curve,
                                  out_size,
                                  true);
}

void factory_load_fan_curve_min_for_validation(uint16_t *out_curve, size_t out_size)
{
    factory_load_fan_curve_config(NVS_CONFIG_FACTORY_FAN_CURVE_MIN_RPM,
                                  FACTORY_FAN_CURVE_MIN_RPM_DEFAULT,
                                  out_curve,
                                  out_size,
                                  false);
}

void factory_load_fan_curve_max_for_validation(uint16_t *out_curve, size_t out_size)
{
    factory_load_fan_curve_config(NVS_CONFIG_FACTORY_FAN_CURVE_MAX_RPM,
                                  FACTORY_FAN_CURVE_MAX_RPM_DEFAULT,
                                  out_curve,
                                  out_size,
                                  false);
}

bool factory_parse_fan_duty_points_csv(const char *duty_csv, uint8_t *out_duty_points, size_t out_capacity, size_t *out_count)
{
    if (duty_csv == NULL || out_duty_points == NULL || out_capacity == 0 || out_count == NULL) {
        return false;
    }

    size_t count = 0;
    int previous_duty = 0;
    const char *cursor = duty_csv;
    while (*cursor != '\0' && count < out_capacity) {
        while (*cursor == ' ' || *cursor == '\t' || *cursor == ',') {
            cursor++;
        }

        if (*cursor == '\0') {
            break;
        }

        char *end_ptr = NULL;
        unsigned long duty = strtoul(cursor, &end_ptr, 10);
        if (end_ptr == cursor || duty < 10 || duty > 100 || (duty % 10) != 0 || (int)duty <= previous_duty) {
            return false;
        }

        out_duty_points[count++] = (uint8_t)duty;
        previous_duty = (int)duty;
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

    if (count == 0 || *cursor != '\0') {
        return false;
    }

    *out_count = count;
    return true;
}

void factory_load_fan_duty_points_for_validation(uint8_t *out_duty_points, size_t out_capacity, size_t *out_count)
{
    if (out_duty_points == NULL || out_capacity < FACTORY_FAN_CURVE_POINT_COUNT || out_count == NULL) {
        return;
    }

    memcpy(out_duty_points, FACTORY_FAN_DUTY_POINTS_DEFAULT, sizeof(FACTORY_FAN_DUTY_POINTS_DEFAULT));
    *out_count = FACTORY_FAN_CURVE_POINT_COUNT;

    char *duty_csv = nvs_config_get_string(NVS_CONFIG_FACTORY_FAN_CURVE_DUTY_POINTS);
    if (duty_csv == NULL) {
        return;
    }

    uint8_t parsed_duty_points[FACTORY_FAN_CURVE_POINT_COUNT] = {0};
    size_t parsed_count = 0;
    if (factory_parse_fan_duty_points_csv(duty_csv, parsed_duty_points, FACTORY_FAN_CURVE_POINT_COUNT, &parsed_count)) {
        memcpy(out_duty_points, parsed_duty_points, parsed_count * sizeof(parsed_duty_points[0]));
        *out_count = parsed_count;
    }

    free(duty_csv);
}

void factory_format_fan_duty_points_csv(const uint8_t *duty_points, size_t duty_point_count, char *out_csv, size_t out_size)
{
    if (duty_points == NULL || duty_point_count == 0 || out_csv == NULL || out_size == 0) {
        return;
    }

    out_csv[0] = '\0';
    size_t used = 0;
    for (size_t i = 0; i < duty_point_count; i++) {
        int written = snprintf(out_csv + used,
                               out_size - used,
                               "%s%u",
                               i == 0 ? "" : ",",
                               duty_points[i]);
        if (written < 0 || (size_t)written >= out_size - used) {
            out_csv[out_size - 1] = '\0';
            return;
        }
        used += (size_t)written;
    }
}

void factory_get_fan_sample_config(FactoryFanSampleConfig *out_config)
{
    if (out_config == NULL) {
        return;
    }

    *out_config = s_fan_sample_config;
}

void factory_set_fan_sample_config(const FactoryFanSampleConfig *config)
{
    if (config == NULL) {
        return;
    }

    s_fan_sample_config = *config;
}

bool factory_apply_fan_sample_config_json(cJSON *param, FactoryFanSampleConfig *config)
{
    if (param == NULL || config == NULL) {
        return false;
    }

    return factory_parse_u32_json_field(param,
                                        "initial_settle_delay_ms",
                                        0,
                                        UINT16_MAX,
                                        &config->initial_settle_delay_ms) &&
           factory_parse_u32_json_field(param, "settle_delay_ms", 0, UINT16_MAX, &config->settle_delay_ms) &&
           factory_parse_u32_json_field(param, "sample_interval_ms", 1, UINT16_MAX, &config->sample_interval_ms) &&
           factory_parse_u32_json_field(param,
                                        "sample_count",
                                        1,
                                        FACTORY_FAN_SAMPLE_COUNT_MAX,
                                        &config->sample_count);
}

bool factory_validate_fan_limits(const uint16_t *curve, size_t curve_size, uint16_t fan_min, uint16_t fan_max)
{
    (void)curve;
    (void)curve_size;

    if (fan_min <= 100) {
        return false;
    }

    if (fan_max <= fan_min) {
        return false;
    }

    return true;
}

bool factory_validate_fan_curve_bounds(const uint16_t *target_curve,
                                       const uint16_t *min_curve,
                                       const uint16_t *max_curve,
                                       size_t curve_size)
{
    if (target_curve == NULL || min_curve == NULL || max_curve == NULL || curve_size == 0) {
        return false;
    }

    if (!factory_validate_fan_curve_monotonic(target_curve, curve_size)) {
        return false;
    }

    for (size_t i = 0; i < curve_size; i++) {
        if (min_curve[i] >= target_curve[i] || target_curve[i] >= max_curve[i]) {
            return false;
        }
    }

    return true;
}
