#ifndef FACTORY_COMMAND_UTILS_H_
#define FACTORY_COMMAND_UTILS_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cJSON.h"
#include "nvs_config.h"
#include "factory/factory_settings.h"

#ifdef __cplusplus
extern "C" {
#endif

#define FACTORY_FAN_CURVE_POINT_COUNT 10
#define FACTORY_FAN_CALIBRATION_POINT_COUNT 10
#define FACTORY_FAN_SAMPLE_INITIAL_SETTLE_MS_DEFAULT 5000
#define FACTORY_FAN_SAMPLE_SETTLE_MS_DEFAULT 1500
#define FACTORY_FAN_SAMPLE_INTERVAL_MS_DEFAULT 500
#define FACTORY_FAN_SAMPLE_COUNT_DEFAULT 6
#define FACTORY_FAN_SAMPLE_COUNT_MAX 30

typedef struct {
    uint32_t initial_settle_delay_ms;
    uint32_t settle_delay_ms;
    uint32_t sample_interval_ms;
    uint32_t sample_count;
} FactoryFanSampleConfig;

void factory_send_cmd_response(uint32_t tick, const char *cmd, bool success, int32_t code, void *param_obj);

void factory_get_string_config(NvsConfigKey key, const char *fallback, char *out, size_t out_size);
void factory_get_sn(char *out, size_t out_size);
void factory_get_duid(char *out, size_t out_size);
void factory_get_model(char *out, size_t out_size);
void factory_get_app_version(char *out, size_t out_size);
void factory_get_wifi_ssid(char *out, size_t out_size);
void factory_get_wifi_password(char *out, size_t out_size);
void factory_get_mac(char *out, size_t out_size);

FactorySkipConfig factory_get_skip_config(void);
void factory_apply_skip_items_csv(const char *skip_items_csv);
char *factory_build_skip_items_csv_from_array(cJSON *skip_items);

bool factory_parse_fan_curve_csv(const char *curve_csv, uint16_t *out_curve, size_t out_size);
bool factory_validate_fan_curve_monotonic(const uint16_t *curve, size_t curve_size);
void factory_load_fan_curve_for_validation(uint16_t *out_curve, size_t out_size);
void factory_load_fan_curve_min_for_validation(uint16_t *out_curve, size_t out_size);
void factory_load_fan_curve_max_for_validation(uint16_t *out_curve, size_t out_size);
bool factory_parse_fan_duty_points_csv(const char *duty_csv, uint8_t *out_duty_points, size_t out_capacity, size_t *out_count);
void factory_load_fan_duty_points_for_validation(uint8_t *out_duty_points, size_t out_capacity, size_t *out_count);
void factory_format_fan_duty_points_csv(const uint8_t *duty_points, size_t duty_point_count, char *out_csv, size_t out_size);
void factory_get_fan_sample_config(FactoryFanSampleConfig *out_config);
void factory_set_fan_sample_config(const FactoryFanSampleConfig *config);
bool factory_apply_fan_sample_config_json(cJSON *param, FactoryFanSampleConfig *config);
bool factory_validate_fan_limits(const uint16_t *curve, size_t curve_size, uint16_t fan_min, uint16_t fan_max);
bool factory_validate_fan_curve_bounds(const uint16_t *target_curve,
                                       const uint16_t *min_curve,
                                       const uint16_t *max_curve,
                                       size_t curve_size);

#ifdef __cplusplus
}
#endif

#endif
