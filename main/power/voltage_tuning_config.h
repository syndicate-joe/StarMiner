#ifndef VOLTAGE_TUNING_CONFIG_H
#define VOLTAGE_TUNING_CONFIG_H

#include "cJSON.h"
#include "global_state.h"
#include "nvs_config.h"

#define VT_DIRECTION_FIELD "vtSearchDirection"
#define VT_MIN_VOLTAGE_FIELD "vtMinVoltageMv"
#define VT_MAX_VOLTAGE_FIELD "vtMaxVoltageMv"
#define VT_ENABLED_FIELD "voltageTuningEnabled"
#define VT_WARMUP_SECONDS_FIELD "vtWarmupSec"
#define VT_TARGET_TEMP_FIELD "vtTargetTemp"
#define VT_DEFAULT_FAN_FIELD "vtUseDefaultFanControl"
#define VT_FORCE_SCREENING_FIELD "vtForceScreening"

typedef enum {
    VT_CONFIG_NORMAL,
    VT_CONFIG_FT,
    VT_CONFIG_FT2,
} VoltageTuningMode;

typedef struct {
    float frequency;
    uint32_t revision;
    uint16_t floor, ceiling, fixed_voltage, target, evaluation_s, warmup_s, target_temp_c;
    bool upward, enabled, tune, force_screening, use_default_fan, reprobe_pending;
    const cJSON *direction_item, *floor_item, *ceiling_item, *enabled_item, *fixed_item, *frequency_item;
    const cJSON *warmup_seconds_item, *target_temp_item, *default_fan_item, *force_screening_item;
} VoltageTuningConfig;

bool voltage_tuning_supported(const GlobalState *state);
uint16_t voltage_tuning_hardware_floor(void);
uint16_t voltage_tuning_config_ceiling_limit(const GlobalState *state, VoltageTuningMode mode);
VoltageTuningConfig voltage_tuning_config_get(VoltageTuningMode mode);
VoltageTuningConfig voltage_tuning_config_active(const GlobalState *state);
void voltage_tuning_config_load_aging_boot(void);
const VoltageTuningConfig *voltage_tuning_config_aging_boot(VoltageTuningMode mode);
bool voltage_tuning_forces_auto_fan(const GlobalState *state);
uint16_t voltage_tuning_config_target_temp(const GlobalState *state);
VoltageTuningConfig voltage_tuning_config_aging_result(const GlobalState *state, VoltageTuningMode mode);
esp_err_t voltage_tuning_config_prepare_aging(VoltageTuningMode mode);
const char *voltage_tuning_config_parse(const GlobalState *state, VoltageTuningMode mode,
                                        const cJSON *json, uint16_t max_mv, VoltageTuningConfig *config);
const char *voltage_tuning_config_apply(const GlobalState *state, VoltageTuningMode mode,
                                         const cJSON *json, uint16_t max_mv, VoltageTuningConfig *config);
size_t voltage_tuning_config_apply_aging(const GlobalState *state, VoltageTuningMode mode,
                                         const cJSON *json, VoltageTuningConfig *config,
                                         cJSON *applied, cJSON *skipped);
void voltage_tuning_config_add_json(cJSON *json, VoltageTuningMode mode);
void voltage_tuning_config_add_screening_json(cJSON *json, const VoltageTuningConfig *config);
esp_err_t voltage_tuning_config_write_group(VoltageTuningMode mode, const NvsSettingWrite *writes,
                                            size_t count, float invalidated_frequency);
esp_err_t voltage_tuning_config_save_frequency(float frequency_mhz);

#endif
