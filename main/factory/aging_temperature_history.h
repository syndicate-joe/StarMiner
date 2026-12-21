#ifndef AGING_TEMPERATURE_HISTORY_H
#define AGING_TEMPERATURE_HISTORY_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

#define AGING_TEMP_HISTORY_INTERVAL_MIN_S 5U
#define AGING_TEMP_HISTORY_INTERVAL_MAX_S 3600U
/* Format ceiling; begin also checks NVS space for the full requested history. */
#define AGING_TEMP_HISTORY_MAX_SAMPLES 1275U
#define AGING_TEMP_HISTORY_PAGE_MAX_SAMPLES 256U
#define AGING_TEMP_HISTORY_INVALID_SAMPLE INT16_MIN

typedef struct {
    uint32_t temp_x100;
    uint32_t fan_rpm;
    uint32_t core_voltage_actual_mv;
    uint32_t current_ma;
    uint32_t ambi_temp_x100;
    uint32_t pwr_temp_x100;
} AgingTempHistorySample;

// V5 stores signed temperatures and current as their 32-bit unsigned representation.
static inline int32_t aging_temp_history_decode_signed(uint32_t value)
{
    return value <= INT32_MAX ? (int32_t)value : -1 - (int32_t)(UINT32_MAX - value);
}

typedef enum {
    AGING_TEMP_HISTORY_MODE_NONE = 0,
    AGING_TEMP_HISTORY_MODE_FT = 1,
    AGING_TEMP_HISTORY_MODE_FT2 = 2,
} AgingTempHistoryMode;

typedef enum {
    AGING_TEMP_HISTORY_FAULT_NONE = 0,
    AGING_TEMP_HISTORY_FAULT_INIT,
    AGING_TEMP_HISTORY_FAULT_PERSIST,
    AGING_TEMP_HISTORY_FAULT_CORRUPT,
} AgingTempHistoryFault;

typedef struct {
    bool available;
    bool source_psram;
    bool running;
    bool complete;
    bool capacity_limited;
    bool wrapped;
    bool pwr_temp_history_enabled;
    AgingTempHistoryMode mode;
    AgingTempHistoryFault fault;
    uint32_t interval_s;
    uint32_t requested_samples;
    uint32_t capacity_samples;
    uint32_t total_samples;
    uint32_t stored_samples;
    uint32_t first_sequence;
    uint32_t first_elapsed_s;
    uint32_t last_elapsed_s;
    uint32_t offset;
    uint32_t count;
    AgingTempHistorySample *samples;
} AgingTempHistoryPage;

esp_err_t aging_temp_history_init(void);
// Boot only: call after NVS initialization on an internal-RAM stack, before readers start.
esp_err_t aging_temp_history_load_boot_cache(void);
esp_err_t aging_temp_history_begin(bool enabled,
                                   bool pwr_temp_enabled,
                                   uint16_t interval_s,
                                   uint16_t duration_min,
                                   AgingTempHistoryMode mode);
void aging_temp_history_start_sampling(void);
// Called once per due cycle by final_test_service; scheduling is owned by that service.
esp_err_t aging_temp_history_sample(float temp_c,
                                    float ambi_temp_c,
                                    float pwr_temp_c,
                                    uint32_t fan_rpm,
                                    int32_t core_voltage_actual_mv,
                                    float current_ma,
                                    uint32_t elapsed_s);
esp_err_t aging_temp_history_finish(uint32_t elapsed_s);
esp_err_t aging_temp_history_clear(void);
AgingTempHistoryFault aging_temp_history_fault(void);
const char *aging_temp_history_fault_reason(void);
const char *aging_temp_history_fault_name(AgingTempHistoryFault fault);
esp_err_t aging_temp_history_get_page(uint32_t offset,
                                      uint32_t limit,
                                      AgingTempHistoryPage *page);
void aging_temp_history_free_page(AgingTempHistoryPage *page);

#endif
