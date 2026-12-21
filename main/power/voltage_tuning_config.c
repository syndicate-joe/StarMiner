#include "voltage_tuning_config.h"

#include <math.h>
#include <string.h>

#include "TPS546.h"
#include "factory/factory_settings.h"
#include "nvs_config.h"
#include "voltage_tuning.h"

typedef enum {
    DIRECTION, FLOOR, CEILING, ENABLED, FIXED_VOLTAGE, FREQUENCY, WARMUP_SECONDS, TARGET_TEMP, DEFAULT_FAN,
    FORCE_SCREENING, PROFILE_KEY_COUNT,
} ProfileKey;

static const NvsConfigKey keys[][PROFILE_KEY_COUNT] = {
    [VT_CONFIG_NORMAL] = {NVS_CONFIG_VT_DIRECTION, NVS_CONFIG_VT_MIN_MV, NVS_CONFIG_VT_MAX_MV,
                          NVS_CONFIG_VOLTAGE_TUNING_ENABLED, NVS_CONFIG_ASIC_VOLTAGE, NVS_CONFIG_ASIC_FREQUENCY,
                          NVS_CONFIG_VT_WARMUP_S, NVS_CONFIG_VT_TARGET_TEMP},
    [VT_CONFIG_FT] = {NVS_CONFIG_FT_VT_DIRECTION, NVS_CONFIG_FT_VT_MIN_MV, NVS_CONFIG_FT_VT_MAX_MV,
                      NVS_CONFIG_FACTORY_FINAL_TEST_VOLTAGE_TUNING_ENABLED, NVS_CONFIG_FACTORY_FINAL_TEST_VOLTAGE,
                      NVS_CONFIG_FACTORY_FINAL_TEST_FREQ, NVS_CONFIG_FT_VT_WARMUP_S, NVS_CONFIG_FT_VT_TARGET_TEMP,
                      NVS_CONFIG_FT_VT_DEFAULT_FAN, NVS_CONFIG_FT_VT_FORCE_SCREENING},
    [VT_CONFIG_FT2] = {NVS_CONFIG_FT2_VT_DIRECTION, NVS_CONFIG_FT2_VT_MIN_MV, NVS_CONFIG_FT2_VT_MAX_MV,
                       NVS_CONFIG_FACTORY_FT2_VOLTAGE_TUNING_ENABLED, NVS_CONFIG_FACTORY_FT2_VOLTAGE,
                       NVS_CONFIG_FACTORY_FT2_FREQ, NVS_CONFIG_FT2_VT_WARMUP_S, NVS_CONFIG_FT2_VT_TARGET_TEMP,
                       NVS_CONFIG_FT2_VT_DEFAULT_FAN},
};
static uint32_t revisions[sizeof(keys) / sizeof(keys[0])];
static const NvsConfigKey evaluation_keys[] = {
    [VT_CONFIG_NORMAL] = NVS_CONFIG_VOLTAGE_TUNING_EVAL_S,
    [VT_CONFIG_FT] = NVS_CONFIG_FACTORY_FINAL_TEST_VOLTAGE_TUNING_EVAL_S,
    [VT_CONFIG_FT2] = NVS_CONFIG_FACTORY_FT2_VOLTAGE_TUNING_EVAL_S,
};
static const NvsConfigKey reprobe_keys[] = {
    [VT_CONFIG_FT] = NVS_CONFIG_FT_VT_REPROBE,
    [VT_CONFIG_FT2] = NVS_CONFIG_FT2_VT_REPROBE,
};
// Populated once before the boot menu and protocol tasks start.
static VoltageTuningConfig aging_boot[2];

static uint16_t valid_target_temp(uint16_t temperature)
{
    return temperature >= VOLTAGE_TUNING_TARGET_MIN_C && temperature <= VOLTAGE_TUNING_TARGET_MAX_C
        ? temperature : VOLTAGE_TUNING_TARGET_DEFAULT_C;
}

uint16_t voltage_tuning_hardware_floor(void)
{
    return (uint16_t)fmaxf(VOLTAGE_TUNING_MIN_MV, ceilf(TPS546_get_vout_min() * 1000.0f));
}

uint16_t voltage_tuning_config_ceiling_limit(const GlobalState *state, VoltageTuningMode mode)
{
    const uint16_t limit = mode == VT_CONFIG_NORMAL ? UINT16_MAX : FACTORY_TEST_CORE_VOLTAGE_MAX_MV;
    const float hardware_max = voltage_tuning_supported(state) ? TPS546_get_vout_max() * 1000.0f : 0.0f;
    return hardware_max > 0 && hardware_max < limit ? (uint16_t)hardware_max : limit;
}

VoltageTuningConfig voltage_tuning_config_get(VoltageTuningMode mode)
{
    ConfigValue values[PROFILE_KEY_COUNT];
    const bool normal = mode == VT_CONFIG_NORMAL;
    const size_t count = normal ? DEFAULT_FAN : mode == VT_CONFIG_FT2 ? FORCE_SCREENING : PROFILE_KEY_COUNT;
    const uint32_t revision = nvs_config_get_group(keys[mode], values, count, &revisions[mode]);
    return (VoltageTuningConfig){
        .revision = revision,
        .floor = values[FLOOR].u16,
        .ceiling = values[CEILING].u16,
        .fixed_voltage = values[FIXED_VOLTAGE].u16,
        .frequency = values[FREQUENCY].f,
        .upward = values[DIRECTION].u16 == 1,
        .enabled = values[ENABLED].b,
        .evaluation_s = nvs_config_get_u16(evaluation_keys[mode]),
        .warmup_s = values[WARMUP_SECONDS].u16 <= VOLTAGE_TUNING_WARMUP_MAX_S ?
            values[WARMUP_SECONDS].u16 : VOLTAGE_TUNING_WARMUP_DEFAULT_S,
        .target_temp_c = valid_target_temp(values[TARGET_TEMP].u16),
        .use_default_fan = normal || values[DEFAULT_FAN].b,
        .force_screening = mode == VT_CONFIG_FT && values[FORCE_SCREENING].b,
    };
}

void voltage_tuning_config_load_aging_boot(void)
{
    const VoltageTuningConfig normal = voltage_tuning_config_get(VT_CONFIG_NORMAL);
    for (VoltageTuningMode mode = VT_CONFIG_FT; mode <= VT_CONFIG_FT2; ++mode) {
        VoltageTuningConfig config = voltage_tuning_config_get(mode);
        if (!(config.frequency > 0.0f)) config.frequency = normal.frequency;
        if (config.fixed_voltage == 0) config.fixed_voltage = normal.fixed_voltage;
        config.reprobe_pending = nvs_config_get_bool(reprobe_keys[mode]);
        aging_boot[mode - VT_CONFIG_FT] = config;
    }
}

const VoltageTuningConfig *voltage_tuning_config_aging_boot(VoltageTuningMode mode)
{
    return &aging_boot[mode - VT_CONFIG_FT];
}

bool voltage_tuning_forces_auto_fan(const GlobalState *state)
{
    if (!voltage_tuning_is_enabled(state)) return false;
    if (!state->SELF_TEST_MODULE.is_active) return true;
    const VoltageTuningMode mode = state->SELF_TEST_MODULE.is_offline ? VT_CONFIG_FT2 : VT_CONFIG_FT;
    return voltage_tuning_config_aging_boot(mode)->use_default_fan;
}

uint16_t voltage_tuning_config_target_temp(const GlobalState *state)
{
    if (!state->SELF_TEST_MODULE.is_active) return valid_target_temp(nvs_config_get_u16(NVS_CONFIG_VT_TARGET_TEMP));
    const VoltageTuningMode mode = state->SELF_TEST_MODULE.is_offline ? VT_CONFIG_FT2 : VT_CONFIG_FT;
    return voltage_tuning_config_aging_boot(mode)->target_temp_c;
}

VoltageTuningConfig voltage_tuning_config_aging_result(const GlobalState *state, VoltageTuningMode mode)
{
    if (state && state->SELF_TEST_MODULE.is_active && !state->SELF_TEST_MODULE.is_pt &&
        state->SELF_TEST_MODULE.is_offline == (mode == VT_CONFIG_FT2)) {
        return *voltage_tuning_config_aging_boot(mode);
    }
    return voltage_tuning_config_get(mode);
}

static esp_err_t prepare_aging_on_worker(void *argument)
{
    const VoltageTuningMode mode = *(const VoltageTuningMode *)argument;
    const VoltageTuningConfig *boot = voltage_tuning_config_aging_boot(mode);
    // A save since boot belongs to the next boot, even if it preceded ASIC startup.
    if (revisions[mode] != boot->revision || !nvs_config_get_bool(reprobe_keys[mode])) return ESP_OK;

    nvs_config_voltage_target_lock();
    esp_err_t result = voltage_tuning_memory_remove_target_locked(boot->frequency);
    if (result == ESP_OK) {
        const NvsSettingWrite clear = {reprobe_keys[mode], {.b = false}};
        result = nvs_config_set_group_on_worker(&clear, 1, NULL);
    }
    nvs_config_voltage_target_unlock();
    return result;
}

esp_err_t voltage_tuning_config_prepare_aging(VoltageTuningMode mode)
{
    const VoltageTuningConfig *boot = voltage_tuning_config_aging_boot(mode);
    if (!boot->enabled || !boot->reprobe_pending) return ESP_OK;
    return nvs_config_run_sync(prepare_aging_on_worker, &mode);
}

VoltageTuningConfig voltage_tuning_config_active(const GlobalState *state)
{
    VoltageTuningMode mode = !state->SELF_TEST_MODULE.is_active ? VT_CONFIG_NORMAL :
        state->SELF_TEST_MODULE.is_offline ? VT_CONFIG_FT2 : VT_CONFIG_FT;
    VoltageTuningConfig config = mode == VT_CONFIG_NORMAL ? voltage_tuning_config_get(mode) :
        *voltage_tuning_config_aging_boot(mode);
    const uint16_t hardware_floor = voltage_tuning_hardware_floor();
    if (config.floor < hardware_floor) config.floor = hardware_floor;
    // Thermal recovery retains the existing derated fixed target as a safety ceiling.
    if (mode == VT_CONFIG_NORMAL && state->SYSTEM_MODULE.overheat_mode && config.fixed_voltage < config.ceiling) {
        config.ceiling = config.fixed_voltage;
    }
    config.tune = config.enabled && voltage_tuning_supported(state) &&
                  config.floor < config.ceiling && config.ceiling <= voltage_tuning_config_ceiling_limit(state, mode);
    config.target = config.tune ? config.ceiling : config.fixed_voltage;
    return config;
}

static bool valid_u16_setting(const cJSON *item, uint16_t minimum, uint16_t maximum, bool integer)
{
    return cJSON_IsNumber(item) && isfinite(item->valuedouble) &&
           item->valueint >= minimum && item->valueint <= maximum &&
           (!integer || item->valuedouble == item->valueint);
}

static bool config_has_fields(const VoltageTuningConfig *config)
{
    return config->direction_item || config->floor_item || config->ceiling_item ||
           config->enabled_item || config->fixed_item || config->frequency_item ||
           config->warmup_seconds_item || config->target_temp_item || config->default_fan_item ||
           config->force_screening_item;
}

static void read_update(VoltageTuningMode mode, const cJSON *json, VoltageTuningConfig *config)
{
    *config = voltage_tuning_config_get(mode);
    const bool normal = mode == VT_CONFIG_NORMAL;
    config->direction_item = cJSON_GetObjectItem(json, VT_DIRECTION_FIELD);
    config->floor_item = cJSON_GetObjectItem(json, VT_MIN_VOLTAGE_FIELD);
    config->ceiling_item = cJSON_GetObjectItem(json, VT_MAX_VOLTAGE_FIELD);
    config->enabled_item = cJSON_GetObjectItem(json, VT_ENABLED_FIELD);
    config->fixed_item = cJSON_GetObjectItem(json, normal ? "coreVoltage" : "vol");
    config->frequency_item = cJSON_GetObjectItem(json, normal ? "frequency" : "freq");
    config->warmup_seconds_item = cJSON_GetObjectItem(json, VT_WARMUP_SECONDS_FIELD);
    config->target_temp_item = cJSON_GetObjectItem(json, VT_TARGET_TEMP_FIELD);
    if (!normal) config->default_fan_item = cJSON_GetObjectItem(json, VT_DEFAULT_FAN_FIELD);
    if (mode == VT_CONFIG_FT) config->force_screening_item = cJSON_GetObjectItem(json, VT_FORCE_SCREENING_FIELD);
}

static void validate_update(const GlobalState *state, VoltageTuningMode mode, uint16_t max_mv,
                            VoltageTuningConfig *config, const char *errors[PROFILE_KEY_COUNT])
{
    const bool normal = mode == VT_CONFIG_NORMAL;
    const uint16_t lower = voltage_tuning_supported(state) ? voltage_tuning_hardware_floor() : VOLTAGE_TUNING_MIN_MV;
    const uint16_t upper = voltage_tuning_config_ceiling_limit(state, mode);
    if (config->direction_item) {
        const char *direction = cJSON_GetStringValue(config->direction_item);
        if (!direction || (strcmp(direction, "up") != 0 && strcmp(direction, "down") != 0)) {
            errors[DIRECTION] = "invalid_value";
        } else {
            config->upward = strcmp(direction, "up") == 0;
        }
    }
    if (config->floor_item) {
        if (!valid_u16_setting(config->floor_item, lower, upper, true)) errors[FLOOR] = "invalid_value";
        else config->floor = (uint16_t)config->floor_item->valueint;
    }
    if (config->ceiling_item) {
        if (!valid_u16_setting(config->ceiling_item, lower, upper, true)) errors[CEILING] = "invalid_value";
        else config->ceiling = (uint16_t)config->ceiling_item->valueint;
    }
    if (config->fixed_item) {
        if (!valid_u16_setting(config->fixed_item, 1, max_mv, !normal)) errors[FIXED_VOLTAGE] = "invalid_value";
        else config->fixed_voltage = (uint16_t)config->fixed_item->valueint;
    }
    if (config->frequency_item) {
        const cJSON *item = config->frequency_item;
        if (!cJSON_IsNumber(item) || !isfinite(item->valuedouble) ||
            item->valuedouble < 1 || item->valuedouble > UINT16_MAX) {
            errors[FREQUENCY] = "invalid_value";
        } else {
            config->frequency = (float)item->valuedouble;
        }
    }
    if (config->enabled_item) {
        const cJSON *item = config->enabled_item;
        if (!cJSON_IsBool(item) &&
            !(normal && cJSON_IsNumber(item) && item->valueint >= 0 && item->valueint <= 1)) {
            errors[ENABLED] = "invalid_value";
        } else {
            config->enabled = cJSON_IsTrue(item) || item->valueint != 0;
        }
    }
    if (config->warmup_seconds_item) {
        if (!valid_u16_setting(config->warmup_seconds_item, 0, VOLTAGE_TUNING_WARMUP_MAX_S, true)) {
            errors[WARMUP_SECONDS] = "invalid_value";
        } else {
            config->warmup_s = (uint16_t)config->warmup_seconds_item->valueint;
        }
    }
    if (config->target_temp_item) {
        if (!valid_u16_setting(config->target_temp_item, VOLTAGE_TUNING_TARGET_MIN_C,
                               VOLTAGE_TUNING_TARGET_MAX_C, true)) {
            errors[TARGET_TEMP] = "invalid_value";
        } else {
            config->target_temp_c = (uint16_t)config->target_temp_item->valueint;
        }
    }
    if (config->default_fan_item) {
        if (!cJSON_IsBool(config->default_fan_item)) errors[DEFAULT_FAN] = "invalid_value";
        else config->use_default_fan = cJSON_IsTrue(config->default_fan_item);
    }
    if (config->force_screening_item) {
        if (!cJSON_IsBool(config->force_screening_item)) errors[FORCE_SCREENING] = "invalid_value";
        else config->force_screening = cJSON_IsTrue(config->force_screening_item);
    }
    // Bounds are a pair. A disable request can still take effect when the pair is invalid.
    if (errors[FLOOR] || errors[CEILING] || config->ceiling <= config->floor ||
        config->floor < lower || config->ceiling > upper) {
        if (config->floor_item && !errors[FLOOR]) errors[FLOOR] = "invalid_range";
        if (config->ceiling_item && !errors[CEILING]) errors[CEILING] = "invalid_range";
        if (config->enabled_item && config->enabled && !errors[ENABLED]) errors[ENABLED] = "invalid_range";
    }
}

static const char *first_error(const char *const errors[PROFILE_KEY_COUNT])
{
    for (size_t i = 0; i < PROFILE_KEY_COUNT; ++i) {
        if (errors[i]) return errors[i];
    }
    return NULL;
}

const char *voltage_tuning_config_parse(const GlobalState *state, VoltageTuningMode mode,
                                        const cJSON *json, uint16_t max_mv, VoltageTuningConfig *config)
{
    const char *errors[PROFILE_KEY_COUNT] = {0};
    read_update(mode, json, config);
    validate_update(state, mode, max_mv, config, errors);
    return first_error(errors);
}

static void discard_fields(VoltageTuningConfig *config, const char *const errors[PROFILE_KEY_COUNT])
{
    const cJSON **fields[] = {&config->direction_item, &config->floor_item, &config->ceiling_item,
                              &config->enabled_item, &config->fixed_item, &config->frequency_item,
                              &config->warmup_seconds_item, &config->target_temp_item, &config->default_fan_item,
                              &config->force_screening_item};
    for (size_t i = 0; i < PROFILE_KEY_COUNT; ++i) {
        if (errors[i]) *fields[i] = NULL;
    }
}

typedef struct {
    const GlobalState *state;
    const cJSON *json;
    VoltageTuningConfig *config;
    const char *errors[PROFILE_KEY_COUNT];
    VoltageTuningMode mode;
    uint16_t max_mv;
    bool partial;
} TuningConfigUpdate;

esp_err_t voltage_tuning_config_write_group(VoltageTuningMode mode, const NvsSettingWrite *writes,
                                            size_t count, float invalidated_frequency)
{
    if (!count) return ESP_OK;
    const bool invalidate = invalidated_frequency > 0;
    nvs_config_voltage_target_lock();
    esp_err_t result = invalidate ? voltage_tuning_memory_remove_target_locked(invalidated_frequency) : ESP_OK;
    if (result == ESP_OK) {
        result = nvs_config_set_group_on_worker(writes, count, invalidate ? &revisions[mode] : NULL);
    }
    nvs_config_voltage_target_unlock();
    return result;
}

static esp_err_t save_frequency_on_worker(void *context)
{
    const float frequency = *(const float *)context;
    if (voltage_tuning_config_get(VT_CONFIG_NORMAL).frequency == frequency) return ESP_OK;
    const NvsSettingWrite write = {NVS_CONFIG_ASIC_FREQUENCY, {.f = frequency}};
    return voltage_tuning_config_write_group(VT_CONFIG_NORMAL, &write, 1, frequency);
}

esp_err_t voltage_tuning_config_save_frequency(float frequency_mhz)
{
    return nvs_config_run_sync(save_frequency_on_worker, &frequency_mhz);
}

static esp_err_t apply_on_nvs_worker(void *argument)
{
    TuningConfigUpdate *update = argument;
    const VoltageTuningMode mode = update->mode;
    VoltageTuningConfig *config = update->config;
    read_update(mode, update->json, config);
    validate_update(update->state, mode, update->max_mv, config, update->errors);
    if (!update->partial && first_error(update->errors)) return ESP_OK;
    discard_fields(config, update->errors);

    const VoltageTuningConfig previous = voltage_tuning_config_get(mode);
    NvsSettingWrite writes[PROFILE_KEY_COUNT + 1];
    size_t count = 0;
    if (config->floor_item && previous.floor > config->floor) {
        writes[count++] = (NvsSettingWrite){keys[mode][FLOOR], {.u16 = config->floor}};
    }
    if (config->ceiling_item) {
        writes[count++] = (NvsSettingWrite){keys[mode][CEILING], {.u16 = config->ceiling}};
    }
    if (config->floor_item && previous.floor < config->floor) {
        writes[count++] = (NvsSettingWrite){keys[mode][FLOOR], {.u16 = config->floor}};
    }
    if (config->direction_item && previous.upward != config->upward) {
        writes[count++] = (NvsSettingWrite){keys[mode][DIRECTION], {.u16 = config->upward}};
    }
    if (config->enabled_item && previous.enabled != config->enabled) {
        writes[count++] = (NvsSettingWrite){keys[mode][ENABLED], {.b = config->enabled}};
    }
    if (config->fixed_item && previous.fixed_voltage != config->fixed_voltage) {
        writes[count++] = (NvsSettingWrite){keys[mode][FIXED_VOLTAGE], {.u16 = config->fixed_voltage}};
    }
    if (config->frequency_item && previous.frequency != config->frequency) {
        writes[count++] = (NvsSettingWrite){keys[mode][FREQUENCY], {.f = config->frequency}};
    }
    if (config->warmup_seconds_item && previous.warmup_s != config->warmup_s) {
        writes[count++] = (NvsSettingWrite){keys[mode][WARMUP_SECONDS], {.u16 = config->warmup_s}};
    }
    if (config->target_temp_item && previous.target_temp_c != config->target_temp_c) {
        writes[count++] = (NvsSettingWrite){keys[mode][TARGET_TEMP], {.u16 = config->target_temp_c}};
    }
    if (config->default_fan_item && previous.use_default_fan != config->use_default_fan) {
        writes[count++] = (NvsSettingWrite){keys[mode][DEFAULT_FAN], {.b = config->use_default_fan}};
    }
    if (config->force_screening_item && previous.force_screening != config->force_screening) {
        writes[count++] = (NvsSettingWrite){keys[mode][FORCE_SCREENING], {.b = config->force_screening}};
    }
    const bool changed = (config->frequency_item && previous.frequency != config->frequency) ||
                         (config->floor_item && previous.floor != config->floor) ||
                         (config->ceiling_item && previous.ceiling != config->ceiling);
    if (mode == VT_CONFIG_NORMAL) {
        const float target = config->frequency_item ? config->frequency : previous.frequency;
        return voltage_tuning_config_write_group(mode, writes, count, changed ? target : 0);
    }
    if (!count) return ESP_OK;
    if (changed) {
        // Persist the obligation to reprobe before any changed operating value reaches flash.
        memmove(writes + 1, writes, count * sizeof(writes[0]));
        writes[0] = (NvsSettingWrite){reprobe_keys[mode], {.b = true}};
        ++count;
    }
    nvs_config_voltage_target_lock();
    esp_err_t result = nvs_config_set_group_on_worker(writes, count, changed ? &revisions[mode] : NULL);
    nvs_config_voltage_target_unlock();
    return result;
}

const char *voltage_tuning_config_apply(const GlobalState *state, VoltageTuningMode mode,
                                         const cJSON *json, uint16_t max_mv, VoltageTuningConfig *config)
{
    read_update(mode, json, config);
    if (!config_has_fields(config)) return NULL;
    TuningConfigUpdate update = {.state = state, .json = json, .config = config, .mode = mode, .max_mv = max_mv};
    return nvs_config_run_sync(apply_on_nvs_worker, &update) == ESP_OK ? first_error(update.errors) : "storage_error";
}

size_t voltage_tuning_config_apply_aging(const GlobalState *state, VoltageTuningMode mode,
                                         const cJSON *json, VoltageTuningConfig *config,
                                         cJSON *applied, cJSON *skipped)
{
    static const char *const names[PROFILE_KEY_COUNT] = {
        [DIRECTION] = VT_DIRECTION_FIELD, [FLOOR] = VT_MIN_VOLTAGE_FIELD, [CEILING] = VT_MAX_VOLTAGE_FIELD,
        [ENABLED] = VT_ENABLED_FIELD, [FIXED_VOLTAGE] = "vol", [FREQUENCY] = "freq",
        [WARMUP_SECONDS] = VT_WARMUP_SECONDS_FIELD,
        [TARGET_TEMP] = VT_TARGET_TEMP_FIELD,
        [DEFAULT_FAN] = VT_DEFAULT_FAN_FIELD,
        [FORCE_SCREENING] = VT_FORCE_SCREENING_FIELD,
    };
    read_update(mode, json, config);
    if (!config_has_fields(config)) return 0;
    TuningConfigUpdate update = {.state = state, .json = json, .config = config, .mode = mode,
                                 .max_mv = FACTORY_TEST_CORE_VOLTAGE_MAX_MV, .partial = true};
    const esp_err_t result = nvs_config_run_sync(apply_on_nvs_worker, &update);
    size_t accepted = 0;
    for (size_t i = 0; i < PROFILE_KEY_COUNT; ++i) {
        if (i == FORCE_SCREENING && mode != VT_CONFIG_FT) continue;
        if (!cJSON_GetObjectItem(json, names[i])) continue;
        if (!update.errors[i] && result != ESP_OK) update.errors[i] = "storage_error";
        if (update.errors[i]) {
            if (skipped) cJSON_AddStringToObject(skipped, names[i], update.errors[i]);
        } else {
            if (applied) cJSON_AddItemToArray(applied, cJSON_CreateString(names[i]));
            ++accepted;
        }
    }
    discard_fields(config, update.errors);
    return accepted;
}

void voltage_tuning_config_add_screening_json(cJSON *json, const VoltageTuningConfig *config)
{
    cJSON_AddStringToObject(json, VT_DIRECTION_FIELD, config->upward ? "up" : "down");
    cJSON_AddNumberToObject(json, VT_MIN_VOLTAGE_FIELD, config->floor);
    cJSON_AddNumberToObject(json, VT_MAX_VOLTAGE_FIELD, config->ceiling);
    cJSON_AddNumberToObject(json, VT_WARMUP_SECONDS_FIELD, config->warmup_s);
}

void voltage_tuning_config_add_json(cJSON *json, VoltageTuningMode mode)
{
    const VoltageTuningConfig config = voltage_tuning_config_get(mode);
    voltage_tuning_config_add_screening_json(json, &config);
    cJSON_AddNumberToObject(json, VT_TARGET_TEMP_FIELD, config.target_temp_c);
    if (mode != VT_CONFIG_NORMAL) cJSON_AddBoolToObject(json, VT_DEFAULT_FAN_FIELD, config.use_default_fan);
    if (mode == VT_CONFIG_FT) cJSON_AddBoolToObject(json, VT_FORCE_SCREENING_FIELD, config.force_screening);
}
