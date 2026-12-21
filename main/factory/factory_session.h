#ifndef FACTORY_SESSION_H_
#define FACTORY_SESSION_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "factory/factory_command_utils.h"
#include "factory/factory_self_test_support.h"
#include "global_state.h"
#include "self_test/factory_protocol.h"

#ifdef __cplusplus
extern "C" {
#endif

#define FACTORY_TEST_DETAIL_JSON_LEN 256

typedef enum {
    FACTORY_TEST_MODE_NONE = 0,
    FACTORY_TEST_MODE_PT = 1U << 0,
    FACTORY_TEST_MODE_FT = 1U << 1,
    FACTORY_TEST_MODE_FT2 = 1U << 2,
} factory_test_mode_t;

typedef struct {
    float asic_temp_c;
    float ambi_temp;
    uint16_t core_voltage_mv;
    uint16_t fan_speed_rpm;
    float core_power_w;
    int8_t rssi;
} FactoryTelemetry;

typedef enum {
    FACTORY_FAN_CAL_RESULT_IDLE = 0,
    FACTORY_FAN_CAL_RESULT_RUNNING,
    FACTORY_FAN_CAL_RESULT_PASS,
    FACTORY_FAN_CAL_RESULT_FAILED,
} factory_fan_cal_result_state_t;

typedef struct {
    bool has_result;
    uint32_t initial_settle_delay_ms;
    uint32_t settle_delay_ms;
    uint32_t sample_interval_ms;
    uint32_t sample_count;
    size_t total_points;
    size_t completed_points;
    int32_t code;
    bool all_points_valid;
    factory_fan_cal_result_state_t state;
    factory_fan_calibration_point_t points[FACTORY_FAN_CALIBRATION_POINT_COUNT];
} FactoryFanCalibrationResult;

esp_err_t factory_session_init(GlobalState *global_state);
GlobalState *factory_session_get_global_state(void);
void factory_session_set_active_mode(factory_test_mode_t mode);
factory_test_mode_t factory_session_get_active_mode(void);
const char *factory_test_mode_to_str(factory_test_mode_t mode);

factory_test_result_t *factory_session_results(void);
factory_test_result_t *factory_session_result(factory_test_item_t item);
bool factory_session_get_result(factory_test_item_t item, factory_test_result_t *out_result);
bool factory_session_set_result(factory_test_item_t item, factory_test_progress_t progress, int16_t code, double value);
void factory_session_set_detail(factory_test_item_t item, const char *json);
bool factory_session_copy_detail(factory_test_item_t item, char *out, size_t out_size);
void factory_session_clear_detail(factory_test_item_t item);

factory_test_item_t factory_session_get_current_item(void);
void factory_session_set_current_item(factory_test_item_t item);
bool factory_session_get_current_result(factory_test_item_t *out_item, factory_test_result_t *out_result);

uint16_t factory_session_get_report_seq(bool auto_increment);

void factory_session_set_screen_message(const char *message);
const char *factory_session_screen_message_buffer(void);

FactoryTelemetry factory_session_get_telemetry(void);
void factory_session_set_telemetry(float temp_c, uint16_t fan_speed, uint16_t core_voltage_mv, float power, int8_t rssi);
void factory_session_reset_fan_calibration_result(uint32_t initial_settle_delay_ms,
                                                  uint32_t settle_delay_ms,
                                                  uint32_t sample_interval_ms,
                                                  uint32_t sample_count,
                                                  size_t total_points);
void factory_session_update_fan_calibration_point(size_t index,
                                                  size_t total_points,
                                                  const factory_fan_calibration_point_t *point);
void factory_session_finish_fan_calibration_result(bool success, int32_t code, bool all_points_valid);
void factory_session_abort_fan_calibration_result(int32_t code);
bool factory_session_get_fan_calibration_result(FactoryFanCalibrationResult *out_result);

#ifdef __cplusplus
}
#endif

#endif
