#ifndef ASIC_H
#define ASIC_H

#include <esp_err.h>
#include "global_state.h"
#include "common.h"

uint8_t ASIC_init(GlobalState * GLOBAL_STATE);
// Tuning recovery only: restore registers and ramp from 200 MHz in 100 MHz steps.
uint8_t ASIC_init_for_tuning(GlobalState *state, float frequency, bool ordinary_voltage_change);
// Runtime users must leave before tuning resets the chip. The pause owner may do I/O.
bool ASIC_io_enter(void);
void ASIC_io_exit(void);
bool ASIC_io_pause(void);
bool ASIC_io_idle(void);
bool ASIC_io_allowed(void);
void ASIC_io_resume(void);
task_result * ASIC_process_work(GlobalState * GLOBAL_STATE);
int ASIC_set_max_baud(GlobalState * GLOBAL_STATE);
// On false the caller retains ownership of next_job.
bool ASIC_send_work(GlobalState * GLOBAL_STATE, void * next_job);
bool ASIC_set_version_mask(GlobalState * GLOBAL_STATE, uint32_t mask);
bool ASIC_set_frequency(GlobalState * GLOBAL_STATE, float target_frequency);
double ASIC_get_asic_job_frequency_ms(GlobalState * GLOBAL_STATE);
void ASIC_read_registers(GlobalState * GLOBAL_STATE);

#endif // ASIC_H
