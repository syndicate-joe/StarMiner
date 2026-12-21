#ifndef VOLTAGE_TUNING_H
#define VOLTAGE_TUNING_H

#include "global_state.h"
#include "voltage_tuning_status.h"

#define VOLTAGE_TUNING_MEMORY_CAPACITY 32U
typedef struct {
    double frequency_mhz;
    uint16_t voltage_mv, ceiling_mv, floor_mv;
    float baseline_ghs;
} VoltageTuningMemoryPoint;
typedef struct {
    uint32_t count;
    VoltageTuningMemoryPoint points[VOLTAGE_TUNING_MEMORY_CAPACITY];
} VoltageTuningMemoryList;

// Persisted memory management only: these operations never reset/restart a live tuning session.
esp_err_t voltage_tuning_memory_list(VoltageTuningMemoryList *list);
esp_err_t voltage_tuning_memory_delete(double frequency_mhz);
esp_err_t voltage_tuning_memory_clear(void);
// Config saves remove one target before publishing. Missing records are already invalidated.
esp_err_t voltage_tuning_memory_remove_target_locked(float frequency_mhz);

// One resident task, internal RAM stack. PT never starts a tuning session.
esp_err_t voltage_tuning_start(GlobalState *state, bool cold_boot);
// Current mode's configured switch; false in PT or before state is available.
bool voltage_tuning_is_enabled(const GlobalState *state);
// Called by hardware power-off/reset paths; no allocation, I/O or NVS writes.
void voltage_tuning_invalidate(void);
// The existing ASIC result task is the sole UART reader; nonces are diagnostic only.
void voltage_tuning_record_nonce(const GlobalState *state, double nonce_difficulty);
// Ready after screening or a valid screening-memory hit; evaluation/monitoring never delay aging.
bool voltage_tuning_ready(const GlobalState *state);
bool voltage_tuning_quick_sampling(const GlobalState *state);
// Read-only actual screening and initialization targets; no I/O or control lock.
bool voltage_tuning_get_screening(const GlobalState *state, float *frequency_mhz, uint16_t *voltage_mv);
bool voltage_tuning_get_starting(const GlobalState *state, float *frequency_mhz, uint16_t *voltage_mv);
// Presentation only: 0=inactive, 1=screening, 2=evaluation, 3=monitoring.
unsigned voltage_tuning_get_stage(const GlobalState *state);
void voltage_tuning_reset_aging_status(bool enabled);
uint32_t voltage_tuning_get_aging_status(void);
const char *voltage_tuning_failure(void);
// Called under VCORE control lock before a live frequency transition.
bool voltage_tuning_frequency_ready(GlobalState *state, float frequency);
// Under VCORE control lock: voltage writes cancel preparation; completed transitions cancel old sessions.
void voltage_tuning_voltage_changed(void);
void voltage_tuning_frequency_applied(void);
// All factory-reset entry points share this operation.
esp_err_t voltage_tuning_clear_memory(void);
// Explicit aging clear cancels old tuning writes while leaving hardware available.
esp_err_t voltage_tuning_forget_memory(void);

#endif
