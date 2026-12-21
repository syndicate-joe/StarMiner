#ifndef FINAL_TEST_SERVICE_H_
#define FINAL_TEST_SERVICE_H_

#include "factory/ft2_temperature_judge.h"
#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"
#include "global_state.h"

// Aging initialization/infrastructure failure; error_msg identifies the stage.
#define FINAL_TEST_ERROR_INITIALIZATION 904U
#define FINAL_TEST_ERROR_STARTUP_COOLING 957U
#define FINAL_TEST_ERROR_TEMPERATURE_RISE_LIMIT 958U
#define FINAL_TEST_ERROR_TEMPERATURE_RISE_NO_SAMPLE 959U

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t final_test_service_init(GlobalState *state);
typedef void (*FinalTestTaskEntry)(GlobalState *state, bool manual_request);
typedef void (*FinalTestStopHook)(GlobalState *state, void *context);
// One internal-RAM task owns startup, judging, history writes and shutdown.
esp_err_t final_test_service_start_task(GlobalState *state, FinalTestTaskEntry entry, bool manual_request);
void final_test_service_run_judge(GlobalState *state, FinalTestStopHook stop_hook, void *context);
bool final_test_service_stop_requested(void);
bool final_test_service_wait_for_network(GlobalState *state);
// Short critical section for runtime numeric configuration only. No I/O/waits inside.
void final_test_service_config_lock(void);
void final_test_service_config_unlock(void);
esp_err_t final_test_service_prepare_session(GlobalState *state, bool screen_active, size_t message_len);
esp_err_t final_test_service_prepare_offline_session(GlobalState *state, size_t message_len);
// FT2 counts from successful ASIC initialization plus the configured wait.
// Online FT continues to wait for initial voltage tuning.
void final_test_service_asic_initialization_started(GlobalState *state, size_t message_len);
void final_test_service_asic_initialization_completed(GlobalState *state, bool success);
void final_test_service_format_elapsed(uint32_t elapsed_s, char *out, size_t out_size);
esp_err_t final_test_service_force_finish(uint32_t errcode, const char *errmsg);
esp_err_t final_test_service_confirm_result(void);
const char *final_test_service_error_message(const GlobalState *state);
Ft2RiseResult final_test_service_get_ft2_rise_result(void);
void final_test_service_get_power_status(const GlobalState *state, FinalTestPowerStatus *out);
uint32_t final_test_service_error_code_for_mode(bool offline, uint32_t base_error_code);

#ifdef __cplusplus
}
#endif

#endif
