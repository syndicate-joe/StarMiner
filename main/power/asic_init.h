#ifndef ASIC_INIT_H_
#define ASIC_INIT_H_

#include "global_state.h"
#include <stdint.h>

typedef enum {
    ASIC_INIT_COLD_BOOT,    // Fresh system startup - calls SERIAL_init()
    ASIC_INIT_RECOVERY      // Live recovery - only resets baud rate
} asic_init_mode_t;

/**
 * Initialize or reinitialize ASIC chip(s)
 * 
 * Handles both cold boot initialization and live recovery scenarios.
 * Key difference: Cold boot does full UART init, recovery only resets baud.
 * 
 * @param mode ASIC_INIT_COLD_BOOT for startup, ASIC_INIT_RECOVERY for live recovery
 */
uint8_t asic_initialize(GlobalState *GLOBAL_STATE, asic_init_mode_t mode, uint32_t stabilization_delay_ms);
// Fresh local work for startup/screening; driver owns it only on successful send.
bool asic_send_startup_work(GlobalState *state);
// Screening only, VCORE held. Drain old I/O first; reset only for an actual voltage
// change. An unfinished drain is retryable and performs no hardware writes.
// On a missing chip, next_voltage may supply another candidate. A failure at the
// ceiling receives one final retry with VCORE cycled.
typedef struct {
    uint16_t voltage_mv, ceiling_mv, written_mv;
    float frequency;
    uint32_t revision;
} AsicTuningTarget;

esp_err_t asic_reconfigure_for_tuning(GlobalState *state, AsicTuningTarget *target,
                                    bool (*refresh)(void *, AsicTuningTarget *, bool restoring),
                                    uint16_t (*next_voltage)(void *), void *context);
void asic_frequency_monitor_init(GlobalState *state);
// Call only after a failed ASIC initialization/frequency transition.
bool asic_handle_frequency_failure(GlobalState *state);
// One-shot notification to the existing runtime cooling path, not a latch.
bool asic_take_frequency_overheat(void);
float asic_read_valid_temperature(GlobalState *state);
bool asic_handle_voltage_tuning_failure(GlobalState *state);

#endif /* ASIC_INIT_H_ */
