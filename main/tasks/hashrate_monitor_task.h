#ifndef HASHRATE_MONITOR_TASK_H_
#define HASHRATE_MONITOR_TASK_H_

#include "common.h"

#define HASHRATE_MONITOR_POLL_RATE_MS 5000U
#define HASHRATE_MONITOR_QUICK_POLL_MS 500U

typedef struct {
    uint32_t value;
    uint32_t delta;
    uint32_t time_ms;
    uint32_t start_ms;
    float hashrate;
    bool counter_valid;
    bool fast_poll;
} measurement_t;

typedef struct {
    measurement_t* total_measurement;
    measurement_t** domain_measurements;
    measurement_t* error_measurement;
    measurement_t* nonce_total_90_measurement;
    measurement_t* primary_measurement;
    bool has_8c_diagnostics;

    volatile bool is_initialized;
    volatile bool task_running;
} HashrateMonitorModule;

typedef struct {
    uint32_t sequence, time_ms, start_ms, counter, delta, epoch, poll_ms;
    float hashrate;
    // Raw error endpoints allow a consumer to recover missed snapshots without
    // losing errors. error_valid only describes the optional first interval.
    uint32_t error_counter, error_delta, error_time_ms, error_start_ms;
    bool error_valid;
} HashrateTuningSample;
bool hashrate_monitor_counter_pair_valid(const measurement_t *primary, const measurement_t *error);
float hashrate_monitor_error_percentage(float current_hashrate, float error_hashrate);
bool hashrate_monitor_tuning_sample(HashrateTuningSample *sample);
void hashrate_monitor_rebase(void *state);
void hashrate_monitor_reset_averages(void);
bool hashrate_monitor_averages_reset_pending(void);

void hashrate_monitor_task(void *pvParameters);
void hashrate_monitor_register_read(void *pvParameters, register_type_t register_type, uint8_t asic_nr, uint32_t value);

#endif /* HASHRATE_MONITOR_TASK_H_ */
