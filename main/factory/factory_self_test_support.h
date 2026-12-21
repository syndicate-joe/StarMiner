#ifndef FACTORY_SELF_TEST_SUPPORT_H_
#define FACTORY_SELF_TEST_SUPPORT_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_err.h"
#include "global_state.h"
#include "mining.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint8_t duty_percent;
    uint16_t min_rpm;
    uint16_t max_rpm;
    uint16_t avg_rpm;
    uint16_t last_rpm;
    uint16_t valid_samples;
} factory_fan_calibration_point_t;

typedef void (*factory_fan_calibration_point_callback_t)(size_t index,
                                                         size_t total,
                                                         const factory_fan_calibration_point_t *point,
                                                         void *user_ctx);

typedef struct {
    uint8_t low_duty_percent;
    uint8_t high_duty_percent;
    uint16_t low_avg_rpm;
    uint16_t high_avg_rpm;
    uint16_t delta_rpm;
    uint16_t min_delta_rpm;
    uint16_t low_valid_samples;
    uint16_t high_valid_samples;
} factory_fan_control_test_result_t;

void factory_self_test_load_fan_curve_target_rpm(const GlobalState *state, uint16_t *out_curve, size_t out_size);
esp_err_t factory_self_test_run_fan_sense(GlobalState *state, uint16_t *rpm);
esp_err_t factory_self_test_run_fan_sense_detail(GlobalState *state,
                                                 uint16_t *rpm,
                                                 factory_fan_calibration_point_t *out_points,
                                                 size_t out_points_capacity,
                                                 size_t *out_point_count,
                                                 int *out_err_index);
esp_err_t factory_self_test_measure_fan_curve(GlobalState *state,
                                              const uint8_t *duty_curve,
                                              size_t duty_curve_size,
                                              uint32_t initial_settle_delay_ms,
                                              uint32_t settle_delay_ms,
                                              uint32_t sample_interval_ms,
                                              uint32_t sample_count,
                                              factory_fan_calibration_point_t *out_points,
                                              bool *out_all_points_valid,
                                              factory_fan_calibration_point_callback_t point_callback,
                                              void *point_callback_ctx);
esp_err_t factory_self_test_run_fan_control_test(GlobalState *state,
                                                 uint8_t low_duty_percent,
                                                 uint8_t high_duty_percent,
                                                 uint16_t min_delta_rpm,
                                                 uint32_t settle_delay_ms,
                                                 uint32_t sample_interval_ms,
                                                 uint32_t sample_count,
                                                 factory_fan_control_test_result_t *out_result);
esp_err_t factory_self_test_run_power_consumption(GlobalState *state, float *power);
esp_err_t factory_self_test_run_core_voltage(GlobalState *state);
uint16_t factory_self_test_get_initial_voltage_mv(GlobalState *state);
void factory_self_test_log_pt_config(void);
void factory_self_test_prepare_asic_job(bm_job *job);
esp_err_t factory_self_test_alloc_asic_buffers(GlobalState *state, size_t job_capacity);
void factory_self_test_free_asic_buffers(GlobalState *state);
float factory_self_test_expected_hashrate_ghs(const GlobalState *state, uint16_t min_percent);
float factory_self_test_measure_hashrate_ghs(GlobalState *state, uint32_t duration_ms, uint32_t difficulty_step);
void factory_self_test_apply_pass_settings(bool clear_self_test_flag);
void factory_self_test_prepare_fail_ui(GlobalState *state, bool is_factory_test);
void factory_self_test_wait_for_failure_restart(SemaphoreHandle_t restart_semaphore);
void factory_self_test_wait_for_start_signal(SemaphoreHandle_t start_semaphore, bool allow_auto_start);
void factory_self_test_wait_for_press_continue(SemaphoreHandle_t wait_semaphore);

#ifdef __cplusplus
}
#endif

#endif
