#include "frequency_transition_bmXX.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <math.h>

#define EPSILON 0.0001f
#define STEP_SIZE 6.25 // MHz step size

static const char * TAG = "frequency_transition";

static float current_frequency = 50; // Mhz

static frequency_transition_temperature_fn s_read_temperature;
static frequency_transition_cache_fn s_write_cache;
static void *s_context;
static frequency_transition_temperatures_t s_step_temperature;
static frequency_transition_result_t s_result;
static bool s_allow_missing_recovery_temperature;

typedef struct {
    unsigned asic;
    unsigned tps;
} temperature_streaks_t;

void frequency_transition_set_monitor(frequency_transition_temperature_fn callback, void *context)
{
    s_read_temperature = callback;
    s_write_cache = NULL;
    s_context = context;
    s_result = (frequency_transition_result_t){0};
    s_allow_missing_recovery_temperature = false;
}

void frequency_transition_set_cache_writer(frequency_transition_cache_fn callback)
{
    s_write_cache = callback;
}

void frequency_transition_allow_missing_recovery_temperature(bool allow)
{
    s_allow_missing_recovery_temperature = allow;
}

frequency_transition_result_t frequency_transition_get_result(void)
{
    return s_result;
}

void frequency_transition_reset_baseline(void)
{
    current_frequency = 50;
}

void frequency_transition_log_step(const char *tag, float requested_mhz, float actual_mhz)
{
    if (s_read_temperature != NULL) {
        s_step_temperature = s_read_temperature(s_context);
        ESP_LOGI(tag, "Setting Frequency to %g MHz (%g), temp=%.2f C, tps=%.2f C",
                 requested_mhz, actual_mhz, s_step_temperature.asic, s_step_temperature.tps);
    } else {
        ESP_LOGI(tag, "Setting Frequency to %g MHz (%g)", requested_mhz, actual_mhz);
    }
}

static bool fail_temperature(float frequency, float temperature, float limit,
                             frequency_temperature_source_t source)
{
    s_result = (frequency_transition_result_t){
        .error = isfinite(temperature) ? FREQUENCY_TRANSITION_OVERHEAT : FREQUENCY_TRANSITION_TEMP_INVALID,
        .requested_mhz = frequency,
        .temperature = temperature,
        .source = source,
        .limit = limit,
    };
    ESP_LOGE(TAG, "%s temperature check failed: freq=%g MHz temp=%.2f C limit=%.2f C (%s)",
             source == FREQUENCY_TEMPERATURE_TPS ? "TPS" : "ASIC", frequency, temperature, limit,
             s_result.error == FREQUENCY_TRANSITION_OVERHEAT
                 ? "overheat,consecutive=2" : "invalid,retry_ms=800");
    return false;
}

static bool check_sensor(float frequency, float temperature, float limit,
                         frequency_temperature_source_t source, unsigned *consecutive)
{
    // Missing data is retried at the current frequency, not counted as heat.
    if (!isfinite(temperature) || temperature <= limit) {
        *consecutive = 0;
        return true;
    }
    if (++*consecutive < 2) return true;
    return fail_temperature(frequency, temperature, limit, source);
}

static bool check_tps_temperature(float frequency, unsigned *consecutive)
{
    if (!s_read_temperature || !isfinite(s_step_temperature.tps_limit)) {
        *consecutive = 0;
        return true;
    }
    return check_sensor(frequency, s_step_temperature.tps, s_step_temperature.tps_limit,
                        FREQUENCY_TEMPERATURE_TPS, consecutive);
}

static bool check_temperature_readings(float frequency, temperature_streaks_t *consecutive,
                                       bool asic_reset_grace, bool allow_missing_asic)
{
    if (!s_read_temperature) return true;
    // One shared window for both sensors. Do not restart it if the missing
    // reading changes from ASIC to TPS (or back) while retrying.
    for (unsigned waited = 0; ; waited += FREQUENCY_TEMPERATURE_RETRY_INTERVAL_MS) {
        if (s_write_cache) {
            frequency_transition_temperatures_t cached = s_step_temperature;
            if (frequency < 100.0f || (asic_reset_grace && cached.asic > 75.0f)) cached.asic = NAN;
            s_write_cache(s_context, cached);
        }
        if (!check_tps_temperature(frequency, &consecutive->tps)) return false;
        if (frequency < 100.0f || asic_reset_grace) {
            consecutive->asic = 0;
        } else if (!check_sensor(frequency, s_step_temperature.asic, 75.0f,
                                 FREQUENCY_TEMPERATURE_ASIC, &consecutive->asic)) {
            return false;
        }
        bool tps_invalid = isfinite(s_step_temperature.tps_limit) && !isfinite(s_step_temperature.tps);
        bool asic_invalid = !allow_missing_asic && frequency >= 100.0f && !isfinite(s_step_temperature.asic);
        if (!tps_invalid && !asic_invalid) return true;
        if (waited >= FREQUENCY_TEMPERATURE_RETRY_TIMEOUT_MS) {
            return tps_invalid
                ? fail_temperature(frequency, s_step_temperature.tps, s_step_temperature.tps_limit,
                                   FREQUENCY_TEMPERATURE_TPS)
                : fail_temperature(frequency, s_step_temperature.asic, 75.0f,
                                   FREQUENCY_TEMPERATURE_ASIC);
        }
        vTaskDelay(pdMS_TO_TICKS(FREQUENCY_TEMPERATURE_RETRY_INTERVAL_MS));
        s_step_temperature = s_read_temperature(s_context);
    }
}

static bool check_temperature(float frequency, temperature_streaks_t *consecutive)
{
    return check_temperature_readings(frequency, consecutive, false, false);
}

static bool finish_temperature_check(temperature_streaks_t consecutive, bool allow_missing_asic)
{
    // Confirm an abnormal short/last step before declaring success.
    // Confirm the last step once, as for the original single-sensor check.
    // Alternating isolated faults in two sensors must not make this an endless wait.
    if (consecutive.asic != 0 || consecutive.tps != 0) {
        vTaskDelay(200 / portTICK_PERIOD_MS);
        s_step_temperature = s_read_temperature(s_context);
        return check_temperature_readings(current_frequency, &consecutive, false, allow_missing_asic);
    }
    return true;
}

bool do_frequency_transition(float target_frequency, set_hash_frequency_fn set_frequency_fn)
{
    temperature_streaks_t consecutive = {0};
    s_result = (frequency_transition_result_t){0};
    if (fabs(current_frequency - target_frequency) < EPSILON) {
        return true;
    }

    if (fabs(target_frequency - current_frequency) < STEP_SIZE) {
        current_frequency = target_frequency;
        set_frequency_fn(current_frequency);
        return check_temperature(current_frequency, &consecutive) && finish_temperature_check(consecutive, false);
    }

    ESP_LOGI(TAG, "Ramping up frequency from %g MHz to %g MHz", current_frequency, target_frequency);

    int current_step = (target_frequency > current_frequency) ? (int)floor(current_frequency / STEP_SIZE) : (int)ceil(current_frequency / STEP_SIZE);
    int target_step = (target_frequency > current_frequency) ? (int)floor(target_frequency / STEP_SIZE) : (int)ceil(target_frequency / STEP_SIZE);

    if (current_step != target_step) {
        int signum = (target_frequency > current_frequency) ? 1 : -1;
        
        while ((signum > 0 && current_step < target_step) ||
               (signum < 0 && current_step > target_step)) {
            current_step += signum;

            current_frequency = current_step * STEP_SIZE;
            set_frequency_fn(current_frequency);
            if (!check_temperature(current_frequency, &consecutive)) return false;
            
            // The tail checker supplies this delay when the last step is abnormal.
            if (fabs(current_frequency - target_frequency) > EPSILON ||
                (consecutive.asic == 0 && consecutive.tps == 0))
                vTaskDelay((current_frequency < 100.0f ? 100 : 200) / portTICK_PERIOD_MS);
        }
    }
    
    if (fabs(current_frequency - target_frequency) > EPSILON) {
        current_frequency = target_frequency;
        set_frequency_fn(current_frequency);
        if (!check_temperature(current_frequency, &consecutive)) return false;
    }
    if (!finish_temperature_check(consecutive, false)) return false;
    ESP_LOGI(TAG, "Successfully transitioned to %g MHz", target_frequency);
    return true;
}

// Tuning RESET recovery only. Ordinary transitions retain their existing cadence.
bool do_frequency_recovery(float target_frequency, set_hash_frequency_fn set_frequency_fn)
{
    temperature_streaks_t consecutive = {0};
    s_result = (frequency_transition_result_t){0};
    current_frequency = fminf(target_frequency, 200.0f);
    set_frequency_fn(current_frequency);
    const bool allow_missing_asic = s_allow_missing_recovery_temperature;
    if (s_read_temperature && current_frequency == 200.0f &&
        (!allow_missing_asic || (isfinite(s_step_temperature.asic) && s_step_temperature.asic > 75.0f))) {
        if (!isfinite(s_step_temperature.asic) ||
            (isfinite(s_step_temperature.tps_limit) && !isfinite(s_step_temperature.tps))) {
            if (!check_temperature_readings(current_frequency, &consecutive, true, allow_missing_asic)) return false;
            if (s_step_temperature.asic <= 75.0f || (allow_missing_asic && !isfinite(s_step_temperature.asic))) goto ramp;
        }
        // A high reading at the first 200 MHz write may be a diode RESET transient.
        for (unsigned elapsed = 50; elapsed <= 600; elapsed += 50) {
            vTaskDelay(pdMS_TO_TICKS(50));
            s_step_temperature = s_read_temperature(s_context);
            // The ASIC diode grace period does not mask a TPS failure.
            if (!check_temperature_readings(current_frequency, &consecutive, true, allow_missing_asic)) return false;
            if (allow_missing_asic && !isfinite(s_step_temperature.asic)) goto ramp;
            if (isfinite(s_step_temperature.asic) && s_step_temperature.asic <= 75.0f) {
                // This sample was already counted for TPS. Check ASIC below
                // without counting the same TPS reading a second time.
                if (!check_sensor(current_frequency, s_step_temperature.asic, 75.0f,
                                  FREQUENCY_TEMPERATURE_ASIC, &consecutive.asic)) return false;
                goto ramp;
            }
            if (elapsed == 600) {
                // Publish the existing failure type for the caller's shutdown path.
                consecutive.asic = 1;
                return check_sensor(current_frequency, s_step_temperature.asic, 75.0f,
                                    FREQUENCY_TEMPERATURE_ASIC, &consecutive.asic);
            }
        }
    }
    if (!check_temperature_readings(current_frequency, &consecutive, false, allow_missing_asic)) return false;
ramp:
    while (target_frequency - current_frequency > EPSILON) {
        vTaskDelay(pdMS_TO_TICKS(allow_missing_asic ? 50 : 100));
        current_frequency = fminf(current_frequency + 100.0f, target_frequency);
        set_frequency_fn(current_frequency);
        if (!check_temperature_readings(current_frequency, &consecutive, false, allow_missing_asic)) return false;
    }
    return finish_temperature_check(consecutive, allow_missing_asic);
}
