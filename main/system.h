#ifndef SYSTEM_H_
#define SYSTEM_H_

#include "esp_err.h"
#include "global_state.h"

void SYSTEM_init_system(GlobalState * GLOBAL_STATE);
esp_err_t SYSTEM_init_boot_peripherals(GlobalState *GLOBAL_STATE);
esp_err_t SYSTEM_init_runtime_peripherals(GlobalState *GLOBAL_STATE);

void SYSTEM_set_identify(SystemModule *module, bool enabled);
bool SYSTEM_toggle_identify(SystemModule *module);
bool SYSTEM_identify_active(const SystemModule *module);
LedStatus SYSTEM_get_led_status(const SystemModule *module);

void SYSTEM_notify_accepted_share(GlobalState * GLOBAL_STATE);
void SYSTEM_notify_rejected_share(GlobalState * GLOBAL_STATE, char * error_msg);
void SYSTEM_notify_found_nonce(GlobalState * GLOBAL_STATE,
                               double diff,
                               uint8_t job_id,
                               uint32_t nonce,
                               uint32_t rolled_version);
void SYSTEM_notify_new_ntime(GlobalState * GLOBAL_STATE, uint32_t ntime);
void SYSTEM_factory_reset(void);
void SYSTEM_factory_reset_with_restart(bool restart_after_reset);

void SYSTEM_prepare_for_sleep(GlobalState *GLOBAL_STATE, bool reset_runtime_state);
void SYSTEM_prepare_for_power_restart(GlobalState *GLOBAL_STATE);
void SYSTEM_prepare_for_power_on_restart(GlobalState *GLOBAL_STATE);
void SYSTEM_mark_manual_power_restart(GlobalState *state);
bool SYSTEM_resume_scheduled_power_on(GlobalState *state);
void SYSTEM_restart_now(void);
void SYSTEM_restart(GlobalState *GLOBAL_STATE);
void SYSTEM_restart_after_delay_ms(uint32_t delay_ms);

#endif /* SYSTEM_H_ */
