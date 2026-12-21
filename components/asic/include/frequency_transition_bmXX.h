#ifndef FREQUENCY_TRANSITION_H
#define FREQUENCY_TRANSITION_H

#include <stdbool.h>

#define FREQUENCY_TEMPERATURE_RETRY_INTERVAL_MS 100U
#define FREQUENCY_TEMPERATURE_RETRY_TIMEOUT_MS 800U

extern const char *FREQUENCY_TRANSITION_TAG;

/**
 * @brief Function pointer type for ASIC hash frequency setting functions
 * 
 * This type defines the signature for functions that set the hash frequency
 * for different ASIC types.
 * 
 * @param frequency The frequency to set in MHz
 */
typedef void (*set_hash_frequency_fn)(float frequency);

typedef enum {
    FREQUENCY_TRANSITION_OK,
    FREQUENCY_TRANSITION_TEMP_INVALID,
    FREQUENCY_TRANSITION_OVERHEAT,
} frequency_transition_error_t;

typedef enum {
    FREQUENCY_TEMPERATURE_ASIC,
    FREQUENCY_TEMPERATURE_TPS,
} frequency_temperature_source_t;

typedef struct {
    frequency_transition_error_t error;
    float requested_mhz;
    float temperature;
    frequency_temperature_source_t source;
    float limit;
} frequency_transition_result_t;

typedef struct {
    float asic;
    float tps;
    float tps_limit; // NAN when no TPS is fitted; an invalid TPS reading remains NAN.
} frequency_transition_temperatures_t;

// Read only: use NAN for an invalid sensor reading.
typedef frequency_transition_temperatures_t (*frequency_transition_temperature_fn)(void *context);
void frequency_transition_set_monitor(frequency_transition_temperature_fn callback, void *context);
// Cache publication uses the existing sample after RESET-grace/low-frequency filtering.
typedef void (*frequency_transition_cache_fn)(void *context, frequency_transition_temperatures_t sample);
void frequency_transition_set_cache_writer(frequency_transition_cache_fn callback);

frequency_transition_result_t frequency_transition_get_result(void);
void frequency_transition_log_step(const char *tag, float requested_mhz, float actual_mhz);
void frequency_transition_reset_baseline(void);

/**
 * @brief Transition the ASIC frequency to a target value
 * 
 * This function gradually adjusts the ASIC frequency to reach the target value,
 * stepping up or down in increments to ensure stability.
 * 
 * @param target_frequency The target frequency in MHz
 * @param set_frequency_fn Function pointer to the appropriate ASIC's set_hash_frequency function
 * @return false when the temperature monitor aborts the transition.
 */
bool do_frequency_transition(float target_frequency, set_hash_frequency_fn set_frequency_fn);

// Ordinary screening voltage changes use 50 ms steps and accept missing ASIC
// readings during RESET recovery. A new monitor restores the strict policy.
void frequency_transition_allow_missing_recovery_temperature(bool allow);
// Tuning RESET recovery starts at up to 200 MHz and steps by 100 MHz.
bool do_frequency_recovery(float target_frequency, set_hash_frequency_fn set_frequency_fn);

#endif // FREQUENCY_TRANSITION_H
