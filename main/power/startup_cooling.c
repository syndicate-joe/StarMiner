#include "startup_cooling.h"
#include "voltage_tuning.h"
#include "asic_reset.h"
#include "vcore.h"
#include "thermal.h"
#include "power.h"
#include "nvs_config.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "factory/final_test_service.h"
#include "factory/factory_settings.h"
#include "freertos/task.h"
#include <math.h>
#include <stdio.h>

static const char *TAG = "startup_cooling";
enum { COLD_IDLE, COLD_RUNNING, COLD_CAPTURED, COLD_FAILED, COLD_TEMP_FAILED };
#define STARTUP_AMBIENT_MAX_ATTEMPTS 30

startup_status_snapshot_t startup_status_get(const GlobalState *state)
{
    startup_status_snapshot_t snapshot = {.asic_temp_c = NAN};
    if (!state || state->SELF_TEST_MODULE.is_pt ||
        (state->SELF_TEST_MODULE.is_active &&
            (state->SELF_TEST_MODULE.is_finished || state->SELF_TEST_MODULE.is_all_finished)) ||
        state->POWER_MANAGEMENT_MODULE.disabled || state->POWER_MANAGEMENT_MODULE.power_task_failed ||
        state->SYSTEM_MODULE.is_firmware_update || state->SYSTEM_MODULE.asic_status || state->SYSTEM_MODULE.overheat_mode ||
        state->SYSTEM_MODULE.power_fault ||
        (!(state->SELF_TEST_MODULE.is_active && state->SELF_TEST_MODULE.is_offline) &&
         !state->SYSTEM_MODULE.is_connected)) return snapshot;
    int phase = __atomic_load_n(&state->POWER_MANAGEMENT_MODULE.startup_cooling_state, __ATOMIC_ACQUIRE);
    if (phase == COLD_RUNNING) snapshot.status = STARTUP_STATUS_COOLING;
    else if (phase == COLD_CAPTURED && !state->SYSTEM_MODULE.sleep_mode_active) {
        if (voltage_tuning_get_screening(state, &snapshot.frequency_mhz, &snapshot.voltage_mv))
            snapshot.status = STARTUP_STATUS_VOLTAGE_SCREENING;
        else if (voltage_tuning_get_starting(state, &snapshot.frequency_mhz, &snapshot.voltage_mv))
            snapshot.status = STARTUP_STATUS_STARTING;
    }
    float temperature = state->POWER_MANAGEMENT_MODULE.chip_temp_avg;
    if (isfinite(temperature) && temperature > 0 && temperature < 127)
        snapshot.asic_temp_c = temperature;
    return snapshot;
}

const char *startup_status_name(startup_status_t status)
{
    switch (status) {
        case STARTUP_STATUS_COOLING: return "cooling";
        case STARTUP_STATUS_STARTING: return "starting";
        case STARTUP_STATUS_VOLTAGE_SCREENING: return "voltage_screening";
        default: return "none";
    }
}

bool startup_cooling_blocks_power(const GlobalState *state)
{
    if (!state) return false;
    int phase = __atomic_load_n(&state->POWER_MANAGEMENT_MODULE.startup_cooling_state, __ATOMIC_ACQUIRE);
    return phase == COLD_RUNNING || phase == COLD_FAILED || phase == COLD_TEMP_FAILED;
}

float startup_cooling_get_initial(const GlobalState *state)
{
    if (!state) return NAN;
    int phase = __atomic_load_n(&state->POWER_MANAGEMENT_MODULE.startup_cooling_state, __ATOMIC_ACQUIRE);
    // A later startup fault must not erase a temperature already captured.
    if (phase != COLD_CAPTURED && phase != COLD_FAILED && phase != COLD_TEMP_FAILED) return NAN;
    return state->POWER_MANAGEMENT_MODULE.ambi_temp_init;
}

static void save_initial_ambient(PowerManagementModule *pm, float temperature)
{
    const bool valid = isfinite(temperature);
    pm->ambi_temp_init = valid ? temperature : NAN;
    // Invalidate first so power loss cannot expose the prior boot's value.
    esp_err_t err = nvs_config_set_bool_sync(NVS_CONFIG_AMBI_TEMP_INIT_VALID, false);
    if (err == ESP_OK) err = nvs_config_set_float_sync(NVS_CONFIG_AMBI_TEMP_INIT, valid ? temperature : 0.0f);
    if (err == ESP_OK) err = nvs_config_set_bool_sync(NVS_CONFIG_AMBI_TEMP_INIT_VALID, valid);
    if (err != ESP_OK) ESP_LOGE(TAG, "Initial ambient NVS save failed: %s", esp_err_to_name(err));
}

esp_err_t startup_cooling_begin(GlobalState *state, esp_err_t peripherals_status)
{
    if (!state || (state->SELF_TEST_MODULE.is_active && state->SELF_TEST_MODULE.is_pt)) return ESP_OK;
    PowerManagementModule *pm = &state->POWER_MANAGEMENT_MODULE;
    if (__atomic_load_n(&pm->startup_cooling_state, __ATOMIC_ACQUIRE) != COLD_IDLE) return ESP_OK;
    pm->ambi_temp_init = NAN;
    pm->startup_ambient_attempts_remaining = 0;
    __atomic_store_n(&pm->startup_cooling_state, COLD_RUNNING, __ATOMIC_RELEASE);
    // Block competing power-on requests before establishing the cold condition.
    esp_err_t off = VCORE_set_voltage(state, 0.0f);
    esp_err_t reset = asic_hold_reset_low();
    esp_err_t fan = Thermal_set_fan_percent(&state->DEVICE_CONFIG, 1.0f);
    pm->fan_perc = 100;
    pm->chip_temp_avg = pm->chip_temp2_avg = -1.0f;
    if (peripherals_status != ESP_OK || off != ESP_OK || reset != ESP_OK || fan != ESP_OK) {
        __atomic_store_n(&pm->startup_cooling_state, COLD_FAILED, __ATOMIC_RELEASE);
        ESP_LOGE(TAG, "Cannot establish safe startup state; ASIC startup blocked");
        return ESP_FAIL;
    }
    if (!state->SELF_TEST_MODULE.is_active) {
        save_initial_ambient(pm, Thermal_get_ambient_temp(&state->DEVICE_CONFIG));
        __atomic_store_n(&pm->startup_cooling_state, COLD_CAPTURED, __ATOMIC_RELEASE);
        ESP_LOGI(TAG, "Startup cooling skipped; initial local temp=%.2f C", (double)pm->ambi_temp_init);
        return ESP_OK;
    }

    pm->startup_cooling_offline = state->SELF_TEST_MODULE.is_offline;
    pm->startup_cooling_duration_s = nvs_config_get_u16(pm->startup_cooling_offline
        ? NVS_CONFIG_FACTORY_FT2_STARTUP_COOLING_S : NVS_CONFIG_FACTORY_FINAL_TEST_STARTUP_COOLING_S);
    if (pm->startup_cooling_duration_s < FACTORY_AGING_STARTUP_COOLING_MIN_S ||
        pm->startup_cooling_duration_s > FACTORY_AGING_STARTUP_COOLING_MAX_S) {
        pm->startup_cooling_duration_s = FACTORY_AGING_STARTUP_COOLING_DEFAULT_S;
    }
    pm->startup_cooling_temp_required = nvs_config_get_u16(pm->startup_cooling_offline
        ? NVS_CONFIG_FACTORY_FT2_STARTUP_COOLING_MODE : NVS_CONFIG_FACTORY_FINAL_TEST_STARTUP_COOLING_MODE)
        == FACTORY_AGING_STARTUP_COOLING_TIME_TEMP;
    pm->startup_cooling_temp_c = nvs_config_get_float(pm->startup_cooling_offline
        ? NVS_CONFIG_FACTORY_FT2_STARTUP_COOLING_TEMP : NVS_CONFIG_FACTORY_FINAL_TEST_STARTUP_COOLING_TEMP);
    if (!isfinite(pm->startup_cooling_temp_c) ||
        pm->startup_cooling_temp_c < FACTORY_AGING_STARTUP_COOLING_TEMP_MIN_C ||
        pm->startup_cooling_temp_c > FACTORY_AGING_STARTUP_COOLING_TEMP_MAX_C) {
        pm->startup_cooling_temp_c = FACTORY_AGING_STARTUP_COOLING_TEMP_DEFAULT_C;
    }
    pm->startup_cooling_started_us = esp_timer_get_time();
    ESP_LOGI(TAG, "Cooling started: %s fixed %u s",
             pm->startup_cooling_offline ? "FT2" : "FT", pm->startup_cooling_duration_s);
    if (pm->startup_cooling_temp_required)
        ESP_LOGI(TAG, "Cooling deadline requires local temp <%.2f C", (double)pm->startup_cooling_temp_c);
    return ESP_OK;
}

static bool online_aging_cooling_stop_requested(const GlobalState *state)
{
    return state->SELF_TEST_MODULE.is_active && !state->SELF_TEST_MODULE.is_pt &&
           !state->SELF_TEST_MODULE.is_offline &&
           (state->SELF_TEST_MODULE.is_finished || final_test_service_stop_requested());
}

static float startup_ambient_mean(const float *samples)
{
    double sum = 0.0;
    float low = INFINITY;
    float high = -INFINITY;
    for (int i = 0; i < STARTUP_AMBIENT_SAMPLE_COUNT; i++) {
        float sample = samples[i];
        sum += sample;
        low = fminf(low, sample);
        high = fmaxf(high, sample);
    }
    return (float)((sum - low - high) / (STARTUP_AMBIENT_SAMPLE_COUNT - 2));
}

bool startup_cooling_poll(GlobalState *state)
{
    if (!startup_cooling_is_starting(state)) return false;
    PowerManagementModule *pm = &state->POWER_MANAGEMENT_MODULE;
    int phase = __atomic_load_n(&pm->startup_cooling_state, __ATOMIC_ACQUIRE);
    if ((phase == COLD_RUNNING || phase == COLD_CAPTURED) && online_aging_cooling_stop_requested(state)) {
        // The stop path sets sleep mode before the sleep cooldown can take over.
        pm->startup_ambient_attempts_remaining = 0;
        return !state->SYSTEM_MODULE.sleep_mode_active;
    }
    // Let scheduled sleep own the fan while normal startup is pending.
    if (phase == COLD_CAPTURED && !state->SELF_TEST_MODULE.is_active && state->SYSTEM_MODULE.sleep_mode_active) {
        return false;
    }

    pm->fan_perc = 100;
    if (Thermal_set_fan_percent(&state->DEVICE_CONFIG, 1.0f) != ESP_OK) {
        if (phase != COLD_TEMP_FAILED) {
            phase = COLD_FAILED;
            __atomic_store_n(&pm->startup_cooling_state, phase, __ATOMIC_RELEASE);
        }
        pm->startup_ambient_attempts_remaining = 0;
        pm->disabled = true;
        (void)VCORE_set_voltage(state, 0.0f);
        (void)asic_hold_reset_low();
    }
    int64_t sampled_at = esp_timer_get_time();
    pm->ambi_temp = Thermal_get_ambient_temp(&state->DEVICE_CONFIG);
    pm->fan_rpm = Thermal_get_fan_speed(&state->DEVICE_CONFIG);
    pm->fan2_rpm = Thermal_get_fan2_speed(&state->DEVICE_CONFIG);
    pm->vr_temp = Power_get_vreg_temp(state);
    pm->voltage = Power_get_input_voltage(state);
    pm->core_voltage_mv = VCORE_get_voltage_mv(state);
    pm->current = Power_get_current(state);
    pm->power = Power_get_power(state);
    if (phase != COLD_RUNNING) return true;
    // Keep the original boot cooling tick while provisioning. Only capture a
    // fresh initial temperature once online FT startup has a connection.
    if (!pm->startup_cooling_offline && !state->SYSTEM_MODULE.is_connected) {
        pm->startup_ambient_attempts_remaining = 0;
        return true;
    }
    if (state->SELF_TEST_MODULE.is_active &&
        (state->SELF_TEST_MODULE.is_finished || final_test_service_stop_requested())) {
        pm->startup_ambient_attempts_remaining = 0;
        return !state->SYSTEM_MODULE.sleep_mode_active;
    }
    int64_t elapsed = sampled_at - pm->startup_cooling_started_us;
    if (pm->startup_ambient_attempts_remaining == 0) {
        if (elapsed >= (int64_t)pm->startup_cooling_duration_s * 1000000LL) {
            // Stay in COLD_RUNNING until the final ambient samples are collected.
            pm->startup_ambient_sample_count = 0;
            pm->startup_ambient_attempts_remaining = STARTUP_AMBIENT_MAX_ATTEMPTS;
        }
        return true;
    }

    if (isfinite(pm->ambi_temp)) {
        pm->startup_ambient_samples[pm->startup_ambient_sample_count++] = pm->ambi_temp;
    }
    --pm->startup_ambient_attempts_remaining;
    const bool captured = pm->startup_ambient_sample_count == STARTUP_AMBIENT_SAMPLE_COUNT;
    if (!captured && pm->startup_ambient_attempts_remaining > 0) return true;

    const unsigned attempts = STARTUP_AMBIENT_MAX_ATTEMPTS - pm->startup_ambient_attempts_remaining;
    pm->startup_ambient_attempts_remaining = 0;
    save_initial_ambient(pm, captured ? startup_ambient_mean(pm->startup_ambient_samples) : NAN);
    // Never load this boot's initial value from NVS. Publish only this capture.
    bool failed = pm->startup_cooling_temp_required &&
                  (!captured || pm->ambi_temp_init >= pm->startup_cooling_temp_c);
    if (failed) pm->disabled = true;
    __atomic_store_n(&pm->startup_cooling_state, failed ? COLD_TEMP_FAILED : COLD_CAPTURED, __ATOMIC_RELEASE);
    if (failed) startup_cooling_report_failure(state);
    ESP_LOGI(TAG, "Cooling finished after %lld ms, initial local temp=%.2f C (%u/%u valid reads)",
             (long long)(elapsed / 1000), (double)pm->ambi_temp_init,
             (unsigned)pm->startup_ambient_sample_count, attempts);
    return true;
}

void startup_cooling_report_failure(GlobalState *state)
{
    PowerManagementModule *pm = &state->POWER_MANAGEMENT_MODULE;
    if (__atomic_load_n(&pm->startup_cooling_state, __ATOMIC_ACQUIRE) != COLD_TEMP_FAILED) {
        (void)final_test_service_force_finish(FINAL_TEST_ERROR_INITIALIZATION, "startup_cooling_or_power_task=failed");
        return;
    }
    char reason[192];
    if (isfinite(pm->ambi_temp_init)) {
        snprintf(reason, sizeof(reason), "stage=startup_cooling,ambient=%.2f,limit=%.2f,duration_s=%u,reason=temp_not_below_limit",
                 (double)pm->ambi_temp_init, (double)pm->startup_cooling_temp_c, pm->startup_cooling_duration_s);
    } else {
        snprintf(reason, sizeof(reason), "stage=startup_cooling,ambient=unavailable,limit=%.2f,duration_s=%u,reason=temp_unavailable",
                 (double)pm->startup_cooling_temp_c, pm->startup_cooling_duration_s);
    }
    ESP_LOGE(TAG, "%s", reason);
    (void)final_test_service_force_finish(FINAL_TEST_ERROR_STARTUP_COOLING, reason);
}

bool startup_cooling_wait(GlobalState *state)
{
    if (!state) return false;
    while (__atomic_load_n(&state->POWER_MANAGEMENT_MODULE.startup_cooling_state, __ATOMIC_ACQUIRE) == COLD_RUNNING) {
        if (__atomic_load_n(&state->POWER_MANAGEMENT_MODULE.power_task_failed, __ATOMIC_ACQUIRE) ||
            (state->SELF_TEST_MODULE.is_active && final_test_service_stop_requested())) return false;
        vTaskDelay(pdMS_TO_TICKS(100));
    }
    return __atomic_load_n(&state->POWER_MANAGEMENT_MODULE.startup_cooling_state, __ATOMIC_ACQUIRE) == COLD_CAPTURED &&
           !online_aging_cooling_stop_requested(state);
}

bool startup_cooling_is_starting(const GlobalState *state)
{
    if (!state) return false;
    const PowerManagementModule *pm = &state->POWER_MANAGEMENT_MODULE;
    int phase = __atomic_load_n(&pm->startup_cooling_state, __ATOMIC_ACQUIRE);
    return phase == COLD_RUNNING || phase == COLD_FAILED || phase == COLD_TEMP_FAILED ||
           (phase == COLD_CAPTURED && !__atomic_load_n(&pm->startup_cooling_startup_done, __ATOMIC_ACQUIRE));
}

void startup_cooling_finish_startup(GlobalState *state)
{
    if (state && __atomic_load_n(&state->POWER_MANAGEMENT_MODULE.startup_cooling_state,
                                __ATOMIC_ACQUIRE) == COLD_CAPTURED) {
        __atomic_store_n(&state->POWER_MANAGEMENT_MODULE.startup_cooling_startup_done, true, __ATOMIC_RELEASE);
    }
}
