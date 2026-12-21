#ifndef FINAL_TEST_SERVICE_H_
#define FINAL_TEST_SERVICE_H_

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"
#include "global_state.h"

#ifdef __cplusplus
extern "C" {
#endif

esp_err_t final_test_service_init(GlobalState *state);
esp_err_t final_test_service_prepare_session(GlobalState *state, bool screen_active, size_t message_len);
esp_err_t final_test_service_force_finish(uint16_t errcode, const char *errmsg);
esp_err_t final_test_service_confirm_result(void);
esp_err_t final_test_service_tick(GlobalState *state, size_t message_len);
void final_test_service_get_power_status(const GlobalState *state, FinalTestPowerStatus *out);

#ifdef __cplusplus
}
#endif

#endif
