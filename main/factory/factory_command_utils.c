#include <stdio.h>
#include <unistd.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <limits.h>
#include <math.h>

#include "esp_log.h"
#include "esp_mac.h"

#include "app_version.h"
#include "factory/factory_command_utils.h"
#include "factory/factory_config_update.h"
#include "factory/aging_temperature_history.h"
#include "factory/factory_session.h"
#include "voltage_tuning_config.h"

static const char *TAG = "factory_utils";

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

typedef enum {
    FACTORY_FT2_U16,
    FACTORY_FT2_FLOAT,
} factory_ft2_value_type_t;

typedef enum {
    FACTORY_FT2_NO_PAIR = -1,
    FACTORY_FT2_POWER_PAIR,
    FACTORY_FT2_FAN_PAIR,
    FACTORY_FT2_GHS_PAIR,
    FACTORY_FT2_ERROR_PAIR,
} factory_ft2_pair_t;

typedef struct {
    const char *name;
    NvsConfigKey key;
    factory_ft2_value_type_t type;
    double min;
    double max;
    factory_ft2_pair_t pair;
    bool pair_max;
} factory_ft2_field_t;

#define FT2_U16(name, key, min, max, pair, pair_max) \
    {name, key, FACTORY_FT2_U16, min, max, pair, pair_max}
#define FT2_FLOAT(name, key, min, max, pair, pair_max) \
    {name, key, FACTORY_FT2_FLOAT, min, max, pair, pair_max}

static const factory_ft2_field_t s_ft2_config_fields[] = {
    FT2_U16("vtEvalSec", NVS_CONFIG_FACTORY_FT2_VOLTAGE_TUNING_EVAL_S,
            VOLTAGE_TUNING_EVAL_AGING_MIN_S, VOLTAGE_TUNING_EVAL_MAX_S, FACTORY_FT2_NO_PAIR, false),
    FT2_U16("startup_prepare_s", NVS_CONFIG_FACTORY_FT2_STARTUP_PREPARE_S,
            FACTORY_FT2_STARTUP_PREPARE_MIN_S, UINT16_MAX, FACTORY_FT2_NO_PAIR, false),
    FT2_U16("startup_cooling_s", NVS_CONFIG_FACTORY_FT2_STARTUP_COOLING_S,
            FACTORY_AGING_STARTUP_COOLING_MIN_S, FACTORY_AGING_STARTUP_COOLING_MAX_S, FACTORY_FT2_NO_PAIR, false),
    FT2_U16("startup_cooling_mode", NVS_CONFIG_FACTORY_FT2_STARTUP_COOLING_MODE,
            FACTORY_AGING_STARTUP_COOLING_TIME_ONLY, FACTORY_AGING_STARTUP_COOLING_TIME_TEMP, FACTORY_FT2_NO_PAIR, false),
    FT2_FLOAT("startup_cooling_temp_c", NVS_CONFIG_FACTORY_FT2_STARTUP_COOLING_TEMP,
              FACTORY_AGING_STARTUP_COOLING_TEMP_MIN_C, FACTORY_AGING_STARTUP_COOLING_TEMP_MAX_C, FACTORY_FT2_NO_PAIR, false),
    FT2_U16("time", NVS_CONFIG_FACTORY_FT2_TIME_MIN, 1, UINT16_MAX, FACTORY_FT2_NO_PAIR, false),
    FT2_FLOAT("power_min", NVS_CONFIG_FACTORY_FT2_POWER_MIN, 0, 1000, FACTORY_FT2_POWER_PAIR, false),
    FT2_FLOAT("power_max", NVS_CONFIG_FACTORY_FT2_POWER_MAX, 0, 1000, FACTORY_FT2_POWER_PAIR, true),
    FT2_U16("power_target_err_count", NVS_CONFIG_FACTORY_FT2_POWER_TARGET_COUNT, 1, UINT16_MAX, FACTORY_FT2_NO_PAIR, false),
    FT2_U16("fan_rpm_min", NVS_CONFIG_FACTORY_FT2_FAN_RPM_MIN, 0, UINT16_MAX, FACTORY_FT2_FAN_PAIR, false),
    FT2_U16("fan_rpm_max", NVS_CONFIG_FACTORY_FT2_FAN_RPM_MAX, 0, UINT16_MAX, FACTORY_FT2_FAN_PAIR, true),
    FT2_U16("fan_target_err_count", NVS_CONFIG_FACTORY_FT2_FAN_TARGET_COUNT, 1, UINT16_MAX, FACTORY_FT2_NO_PAIR, false),
    FT2_FLOAT("ghs_min", NVS_CONFIG_FACTORY_FT2_GHS_MIN, 0, 100000, FACTORY_FT2_GHS_PAIR, false),
    FT2_FLOAT("ghs_max", NVS_CONFIG_FACTORY_FT2_GHS_MAX, 0, 100000, FACTORY_FT2_GHS_PAIR, true),
    FT2_FLOAT("errorPercentage_min", NVS_CONFIG_FACTORY_FT2_ERROR_PERCENTAGE_MIN, 0, 1000, FACTORY_FT2_ERROR_PAIR, false),
    FT2_FLOAT("errorPercentage_max", NVS_CONFIG_FACTORY_FT2_ERROR_PERCENTAGE_MAX, 0, 1000, FACTORY_FT2_ERROR_PAIR, true),
    FT2_U16("errorPercentage_delay", NVS_CONFIG_FACTORY_FT2_ERROR_PERCENTAGE_DELAY,
            FACTORY_FINAL_TEST_ERROR_PERCENTAGE_DELAY_MIN_S, UINT16_MAX, FACTORY_FT2_NO_PAIR, false),
    FT2_U16("error_percentage_target_err_count", NVS_CONFIG_FACTORY_FT2_ERROR_TARGET_COUNT,
            1, UINT16_MAX, FACTORY_FT2_NO_PAIR, false),
    FT2_FLOAT("error_percentage_hashrate_min", NVS_CONFIG_FACTORY_FT2_ERROR_HASHRATE_MIN,
              0, 100000, FACTORY_FT2_NO_PAIR, false),
    FT2_U16("target_temp", NVS_CONFIG_FACTORY_FT2_TARGET_TEMP, 0, 80, FACTORY_FT2_NO_PAIR, false),
    FT2_U16("temp_target_err_count", NVS_CONFIG_FACTORY_FT2_TEMP_TARGET_COUNT,
            5, UINT16_MAX, FACTORY_FT2_NO_PAIR, false),
};

static const factory_ft2_field_t s_ft2_interval_field =
    FT2_U16("temp_history_interval_s", NVS_CONFIG_FACTORY_FT2_TEMP_HISTORY_INTERVAL,
            AGING_TEMP_HISTORY_INTERVAL_MIN_S, AGING_TEMP_HISTORY_INTERVAL_MAX_S,
            FACTORY_FT2_NO_PAIR, false);

#undef FT2_U16
#undef FT2_FLOAT

typedef enum {
    FACTORY_FT2_FIELD_ABSENT,
    FACTORY_FT2_FIELD_VALID,
    FACTORY_FT2_FIELD_INVALID,
} factory_ft2_field_state_t;

static void factory_ft2_report_applied(cJSON *applied, const char *name)
{
    if (cJSON_IsArray(applied)) {
        cJSON_AddItemToArray(applied, cJSON_CreateString(name));
    }
}

static void factory_ft2_report_skipped(cJSON *skipped, const char *name, const char *reason)
{
    if (cJSON_IsObject(skipped) && cJSON_GetObjectItemCaseSensitive(skipped, name) == NULL) {
        cJSON_AddStringToObject(skipped, name, reason);
    }
}

static const char *factory_ft2_judge_field(unsigned index)
{
    static const char *const fields[] = {"judge_mode", "rise_start_s", "rise_end_s"};
    return index < FT2_FIRST_LIMIT ? fields[index] : ft2_rise_limit_field(index - FT2_FIRST_LIMIT);
}

static bool factory_ft2_is_known_field(const char *name)
{
    if (name == NULL) {
        return false;
    }
    if (strcasecmp(name, "start_mode") == 0 || strcasecmp(name, "pid_autofanspeed") == 0 ||
        strcasecmp(name, "pid_temptarget") == 0 || strcasecmp(name, "pid_manualFanSpeed") == 0 ||
        strcasecmp(name, "temp_history_enabled") == 0 ||
        strcasecmp(name, s_ft2_interval_field.name) == 0 ||
        strcasecmp(name, "pwr_temp_history_enabled") == 0 ||
        strcasecmp(name, "retry_on_failure") == 0 ||
        strcasecmp(name, "vol") == 0 || strcasecmp(name, "freq") == 0 ||
        strcasecmp(name, VT_MAX_VOLTAGE_FIELD) == 0 || strcasecmp(name, VT_ENABLED_FIELD) == 0 ||
        strcasecmp(name, VT_DIRECTION_FIELD) == 0 || strcasecmp(name, VT_MIN_VOLTAGE_FIELD) == 0 ||
        strcasecmp(name, VT_WARMUP_SECONDS_FIELD) == 0 ||
        strcasecmp(name, VT_TARGET_TEMP_FIELD) == 0 ||
        strcasecmp(name, VT_DEFAULT_FAN_FIELD) == 0 ||
        strcasecmp(name, "clear") == 0) {
        return true;
    }
    for (unsigned i = 0; i < FT2_JUDGE_FIELD_COUNT; ++i) {
        if (strcasecmp(name, factory_ft2_judge_field(i)) == 0) return true;
    }
    for (size_t i = 0; i < sizeof(s_ft2_config_fields) / sizeof(s_ft2_config_fields[0]); i++) {
        if (strcasecmp(name, s_ft2_config_fields[i].name) == 0) {
            return true;
        }
    }
    return false;
}

static factory_ft2_field_state_t factory_ft2_parse_value(const cJSON *param,
                                                          const factory_ft2_field_t *field,
                                                          double *value)
{
    const cJSON *item = cJSON_GetObjectItem(param, field->name);
    if (item == NULL) {
        return FACTORY_FT2_FIELD_ABSENT;
    }
    if (!cJSON_IsNumber(item) || !isfinite(item->valuedouble) ||
        item->valuedouble < field->min || item->valuedouble > field->max ||
        (field->type == FACTORY_FT2_U16 && trunc(item->valuedouble) != item->valuedouble)) {
        return FACTORY_FT2_FIELD_INVALID;
    }
    *value = field->type == FACTORY_FT2_FLOAT
                 ? (double)(float)item->valuedouble : item->valuedouble;
    return FACTORY_FT2_FIELD_VALID;
}

static double factory_ft2_get_saved_value(const factory_ft2_field_t *field)
{
    return field->type == FACTORY_FT2_U16
               ? (double)nvs_config_get_u16(field->key)
               : (double)nvs_config_get_float(field->key);
}

static void factory_ft2_save_value(const factory_ft2_field_t *field, double value)
{
    if (field->type == FACTORY_FT2_U16) {
        nvs_config_set_u16(field->key, (uint16_t)value);
    } else {
        nvs_config_set_float(field->key, (float)value);
    }
}

static bool factory_ft2_read_judge_fields(Ft2RiseConfig *cfg, const cJSON *const fields[])
{
    const cJSON *mode = fields[FT2_JUDGE_MODE];
    if (mode) {
        if (!cJSON_IsString(mode) || !mode->valuestring) return false;
        if (strcmp(mode->valuestring, "self") == 0) cfg->self = true;
        else if (strcmp(mode->valuestring, "external") == 0) cfg->self = false;
        else return false;
    }

    for (unsigned i = FT2_RISE_START; i <= FT2_RISE_END; ++i) {
        const cJSON *item = fields[i];
        if (!item) continue;
        if (!cJSON_IsNumber(item) || !isfinite(item->valuedouble) || item->valuedouble < 0 ||
            item->valuedouble > FT2_RISE_MAX_SECONDS || trunc(item->valuedouble) != item->valuedouble) {
            return false;
        }
        uint32_t *seconds = i == FT2_RISE_START ? &cfg->start_s : &cfg->end_s;
        *seconds = (uint32_t)item->valuedouble;
    }

    for (unsigned i = 0; i < FT2_RISE_COUNT; ++i) {
        const cJSON *item = fields[FT2_FIRST_LIMIT + i];
        if (!item) continue;
        if (cJSON_IsNull(item)) {
            cfg->enabled &= ~(1U << i);
            cfg->limits[i] = 0.0f;
        } else {
            if (!cJSON_IsNumber(item) || !isfinite(item->valuedouble) ||
                item->valuedouble < 0 || item->valuedouble > FT2_RISE_LIMIT_MAX_C) return false;
            cfg->enabled |= 1U << i;
            cfg->limits[i] = (float)item->valuedouble;
        }
    }
    return true;
}

static size_t factory_ft2_update_judge(const cJSON *param, const factory_ft2_field_t *time_field,
                                       cJSON *applied, cJSON *skipped, bool *interval_applied,
                                       const char **interval_failure)
{
    const cJSON *requested[FT2_JUDGE_FIELD_COUNT];
    unsigned fields = 0;
    for (unsigned i = 0; i < FT2_JUDGE_FIELD_COUNT; ++i) {
        requested[i] = cJSON_GetObjectItem(param, factory_ft2_judge_field(i));
        if (requested[i]) fields |= 1U << i;
    }
    double time = 0;
    const factory_ft2_field_state_t time_state = factory_ft2_parse_value(param, time_field, &time);
    if (time_state == FACTORY_FT2_FIELD_INVALID) {
        factory_ft2_report_skipped(skipped, time_field->name, "invalid_value");
    }

    double interval = 0;
    const factory_ft2_field_state_t interval_state = factory_ft2_parse_value(
        param, &s_ft2_interval_field, &interval);
    if (interval_state == FACTORY_FT2_FIELD_INVALID) {
        *interval_failure = "invalid_value";
    }
    const bool update_time = time_state == FACTORY_FT2_FIELD_VALID;
    const bool update_interval = interval_state == FACTORY_FT2_FIELD_VALID;
    if (!fields && !update_time && !update_interval) return 0;

    Ft2RiseConfig candidate;
    uint16_t saved_duration, saved_interval;
    factory_settings_load_ft2_judge(&candidate, &saved_duration, &saved_interval);
    const uint16_t duration = update_time ? (uint16_t)time : saved_duration;
    uint16_t interval_s = update_interval ? (uint16_t)interval : saved_interval;
    if (interval_s < AGING_TEMP_HISTORY_INTERVAL_MIN_S) interval_s = AGING_TEMP_HISTORY_INTERVAL_MIN_S;
    const bool valid = factory_ft2_read_judge_fields(&candidate, requested) &&
                       ft2_rise_config_valid(&candidate, (uint32_t)duration * 60U, interval_s);
    if (valid) {
        // Extend time before saving a longer window. Shorten time after saving the window.
        if (update_time && duration > saved_duration) nvs_config_set_u16(time_field->key, duration);
        factory_settings_save_ft2_judge(&candidate, fields);
        if (update_interval) nvs_config_set_u16(s_ft2_interval_field.key, interval_s);
        if (update_time && duration < saved_duration) nvs_config_set_u16(time_field->key, duration);
    }
    if (update_interval) {
        *interval_applied = valid;
        if (!valid) *interval_failure = "invalid_rise_config";
    }
    size_t accepted = 0;
    for (unsigned i = 0; i <= FT2_JUDGE_FIELD_COUNT; ++i) {
        const bool is_time = i == FT2_JUDGE_FIELD_COUNT;
        if (is_time ? !update_time : !requested[i]) continue;
        const char *field = is_time ? time_field->name : factory_ft2_judge_field(i);
        if (valid) {
            factory_ft2_report_applied(applied, field);
            ++accepted;
        } else {
            factory_ft2_report_skipped(skipped, field, "invalid_rise_config");
        }
    }
    return accepted;
}

size_t factory_apply_ft2_config_json(const cJSON *param, cJSON *applied, cJSON *skipped)
{
    if (!cJSON_IsObject(param)) {
        return 0;
    }

    for (const cJSON *item = param->child; item != NULL; item = item->next) {
        if (!factory_ft2_is_known_field(item->string)) {
            factory_ft2_report_skipped(skipped, item->string, "unknown_field");
        }
    }

    size_t accepted = 0;
    const cJSON *item = cJSON_GetObjectItem(param, "start_mode");
    if (item != NULL) {
        uint16_t mode = 0;
        bool valid = cJSON_IsString(item) && item->valuestring != NULL;
        if (valid && strcmp(item->valuestring, "AUTO") == 0) {
            mode = FACTORY_FT2_START_AUTO;
        } else if (valid && strcmp(item->valuestring, "MANUAL") == 0) {
            mode = FACTORY_FT2_START_MANUAL;
        } else {
            valid = false;
        }
        if (valid) {
            nvs_config_set_u16(NVS_CONFIG_FACTORY_FT2_START_MODE, mode);
            factory_ft2_report_applied(applied, "start_mode");
            accepted++;
        } else {
            factory_ft2_report_skipped(skipped, "start_mode", "invalid_value");
        }
    }

    bool interval_applied = false;
    const char *interval_failure = NULL;
    for (size_t i = 0; i < sizeof(s_ft2_config_fields) / sizeof(s_ft2_config_fields[0]); i++) {
        const factory_ft2_field_t *field = &s_ft2_config_fields[i];
        if (field->key == NVS_CONFIG_FACTORY_FT2_TIME_MIN) {
            accepted += factory_ft2_update_judge(param, field, applied, skipped,
                                                 &interval_applied, &interval_failure);
            continue;
        }
        if (field->pair != FACTORY_FT2_NO_PAIR && field->pair_max) {
            continue;
        }

        const factory_ft2_field_t *upper = field->pair == FACTORY_FT2_NO_PAIR
                                                ? NULL : &s_ft2_config_fields[i + 1];
        double value = 0.0;
        double upper_value = 0.0;
        factory_ft2_field_state_t state = factory_ft2_parse_value(param, field, &value);
        factory_ft2_field_state_t upper_state = upper == NULL
                                                     ? FACTORY_FT2_FIELD_ABSENT
                                                     : factory_ft2_parse_value(param, upper, &upper_value);
        if (state == FACTORY_FT2_FIELD_INVALID) {
            ESP_LOGW(TAG, "Ignoring invalid FT2 field: %s", field->name);
            factory_ft2_report_skipped(skipped, field->name, "invalid_value");
        }
        if (upper_state == FACTORY_FT2_FIELD_INVALID) {
            ESP_LOGW(TAG, "Ignoring invalid FT2 field: %s", upper->name);
            factory_ft2_report_skipped(skipped, upper->name, "invalid_value");
        }
        if (state != FACTORY_FT2_FIELD_VALID && upper_state != FACTORY_FT2_FIELD_VALID) {
            continue;
        }

        if (upper != NULL) {
            double proposed_min = state == FACTORY_FT2_FIELD_VALID
                                      ? value : factory_ft2_get_saved_value(field);
            double proposed_max = upper_state == FACTORY_FT2_FIELD_VALID
                                      ? upper_value : factory_ft2_get_saved_value(upper);
            bool allow_equal = field->pair == FACTORY_FT2_FAN_PAIR ||
                               field->pair == FACTORY_FT2_ERROR_PAIR;
            bool range_valid = allow_equal ? proposed_max >= proposed_min
                                           : proposed_max > proposed_min;
            if (!range_valid) {
                ESP_LOGW(TAG, "Ignoring invalid FT2 range: %s=%.2f %s=%.2f",
                         field->name, proposed_min, upper->name, proposed_max);
                if (state == FACTORY_FT2_FIELD_VALID) {
                    factory_ft2_report_skipped(skipped, field->name, "invalid_range");
                }
                if (upper_state == FACTORY_FT2_FIELD_VALID) {
                    factory_ft2_report_skipped(skipped, upper->name, "invalid_range");
                }
                continue;
            }
        }

        if (state == FACTORY_FT2_FIELD_VALID) {
            factory_ft2_save_value(field, value);
            factory_ft2_report_applied(applied, field->name);
            accepted++;
        }
        if (upper_state == FACTORY_FT2_FIELD_VALID) {
            factory_ft2_save_value(upper, upper_value);
            factory_ft2_report_applied(applied, upper->name);
            accepted++;
        }
    }

    if (interval_applied) {
        factory_ft2_report_applied(applied, s_ft2_interval_field.name);
        ++accepted;
    } else if (interval_failure) {
        factory_ft2_report_skipped(skipped, s_ft2_interval_field.name, interval_failure);
    }

    VoltageTuningConfig tuning;
    accepted += voltage_tuning_config_apply_aging(factory_session_get_global_state(), VT_CONFIG_FT2, param,
                                                  &tuning, applied, skipped);

    item = cJSON_GetObjectItem(param, "pid_autofanspeed");
    if (item != NULL) {
        if (cJSON_IsBool(item)) {
            nvs_config_set_bool(NVS_CONFIG_AUTO_FAN_SPEED, cJSON_IsTrue(item));
            factory_ft2_report_applied(applied, "pid_autofanspeed");
            accepted++;
        } else {
            factory_ft2_report_skipped(skipped, "pid_autofanspeed", "invalid_value");
        }
    }

    item = cJSON_GetObjectItem(param, "temp_history_enabled");
    if (item != NULL) {
        if (cJSON_IsBool(item)) {
            nvs_config_set_bool(NVS_CONFIG_FACTORY_FT2_TEMP_HISTORY_ENABLED, cJSON_IsTrue(item));
            factory_ft2_report_applied(applied, "temp_history_enabled");
            accepted++;
        } else {
            factory_ft2_report_skipped(skipped, "temp_history_enabled", "invalid_value");
        }
    }

    item = cJSON_GetObjectItem(param, "pwr_temp_history_enabled");
    if (item != NULL) {
        // The running history keeps its start-time value; save for the next session.
        if (cJSON_IsBool(item)) {
            nvs_config_set_bool(NVS_CONFIG_FACTORY_FT2_PWR_TEMP_HISTORY_ENABLED, cJSON_IsTrue(item));
            factory_ft2_report_applied(applied, "pwr_temp_history_enabled");
            accepted++;
        } else {
            factory_ft2_report_skipped(skipped, "pwr_temp_history_enabled", "invalid_value");
        }
    }

    item = cJSON_GetObjectItem(param, "retry_on_failure");
    if (item != NULL) {
        if (cJSON_IsBool(item)) {
            nvs_config_set_bool(NVS_CONFIG_FACTORY_FT2_RETRY_ON_FAILURE, cJSON_IsTrue(item));
            factory_ft2_report_applied(applied, "retry_on_failure");
            accepted++;
        } else {
            factory_ft2_report_skipped(skipped, "retry_on_failure", "invalid_value");
        }
    }

    const factory_ft2_field_t pid_target = {
        "pid_temptarget", NVS_CONFIG_TEMP_TARGET, FACTORY_FT2_U16, 35, 66,
        FACTORY_FT2_NO_PAIR, false
    };
    double pid_value = 0.0;
    factory_ft2_field_state_t pid_state = factory_ft2_parse_value(param, &pid_target, &pid_value);
    if (pid_state == FACTORY_FT2_FIELD_VALID) {
        factory_ft2_save_value(&pid_target, pid_value);
        factory_ft2_report_applied(applied, pid_target.name);
        accepted++;
    } else if (pid_state == FACTORY_FT2_FIELD_INVALID) {
        factory_ft2_report_skipped(skipped, pid_target.name, "invalid_value");
    }

    const factory_ft2_field_t manual_fan = {
        "pid_manualFanSpeed", NVS_CONFIG_MANUAL_FAN_SPEED, FACTORY_FT2_U16, 0, 100,
        FACTORY_FT2_NO_PAIR, false
    };
    factory_ft2_field_state_t fan_state = factory_ft2_parse_value(param, &manual_fan, &pid_value);
    if (fan_state == FACTORY_FT2_FIELD_VALID) {
        factory_ft2_save_value(&manual_fan, pid_value);
        factory_ft2_report_applied(applied, manual_fan.name);
        accepted++;
    } else if (fan_state == FACTORY_FT2_FIELD_INVALID) {
        factory_ft2_report_skipped(skipped, manual_fan.name, "invalid_value");
    }

    item = cJSON_GetObjectItem(param, "clear");
    if (item != NULL) {
        if (!cJSON_IsBool(item)) {
            factory_ft2_report_skipped(skipped, "clear", "invalid_value");
        } else if (cJSON_IsTrue(item)) {
            if (factory_settings_clear_aging_result(true) == ESP_OK) {
                factory_ft2_report_applied(applied, "clear");
                accepted++;
            } else {
                factory_ft2_report_skipped(skipped, "clear", "storage_error");
            }
        } else {
            factory_ft2_report_skipped(skipped, "clear", "no_effect");
        }
    }

    return accepted;
}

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
        fflush(stdout);
        fsync(fileno(stdout));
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

    // End USB transfers even when the response occupies complete 64-byte packets.
    fflush(stdout);
    fsync(fileno(stdout));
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
        if (end_ptr == cursor || *cursor == '-' || rpm > 65535UL) {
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

    uint16_t previous_rpm = 0;
    for (size_t i = 0; i < curve_size; i++) {
        if (curve[i] == 0) {
            continue;
        }
        if (curve[i] <= previous_rpm) {
            return false;
        }
        previous_rpm = curve[i];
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
        if (min_curve[i] == 0 || max_curve[i] == 0) {
            continue;
        }
        if (min_curve[i] >= target_curve[i] || target_curve[i] >= max_curve[i]) {
            return false;
        }
    }

    return true;
}
