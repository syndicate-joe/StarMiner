#ifndef VCORE_H_
#define VCORE_H_

#include "global_state.h"

void VCORE_control_lock(void);
bool VCORE_control_try_lock(void);
void VCORE_control_unlock(void);

esp_err_t VCORE_init(GlobalState * GLOBAL_STATE);
esp_err_t VCORE_set_voltage(GlobalState * GLOBAL_STATE, float core_voltage);
int16_t VCORE_get_voltage_mv(GlobalState * GLOBAL_STATE);
esp_err_t VCORE_check_fault(GlobalState * GLOBAL_STATE);
esp_err_t VCORE_check_fault_status(GlobalState * GLOBAL_STATE, uint16_t *out_status);
const char* VCORE_get_fault_string(GlobalState * GLOBAL_STATE);

#endif /* VCORE_H_ */
