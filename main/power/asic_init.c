#include "startup_cooling.h"
#include "asic_init.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "asic.h"
#include "serial.h"
#include "asic_reset.h"
#include "frequency_transition_bmXX.h"
#include "thermal.h"
#include "vcore.h"
#include "power.h"
#include "TPS546.h"
#include "utils.h"
#include "voltage_tuning.h"
#include "nvs_config.h"
#include "hashrate_monitor_task.h"
#include "esp_timer.h"
#include "factory/factory_self_test_support.h"
#include <stdlib.h>
#include <string.h>
#include "factory/final_test_service.h"
#include <math.h>
#include <stdio.h>

static const char *TAG = "asic_init";

static bool s_frequency_overheat_pending;

bool asic_take_frequency_overheat(void)
{
    return __atomic_exchange_n(&s_frequency_overheat_pending, false, __ATOMIC_ACQ_REL);
}

static bool valid_temperature(const GlobalState *state, float temperature)
{
    if (!isfinite(temperature) || temperature == -1.0f) return false;
    float raw = temperature - state->DEVICE_CONFIG.temp_offset;
    if (state->DEVICE_CONFIG.EMC2101 && !state->DEVICE_CONFIG.emc_internal_temp &&
        (raw == 127.0f || raw == 127.875f)) return false;
    if (state->DEVICE_CONFIG.EMC2103 && raw == -128.0f) return false;
    return true;
}

float asic_read_valid_temperature(GlobalState *state)
{
    float temperature = Thermal_get_chip_temp_sensor(state);
    return valid_temperature(state, temperature) ? temperature : NAN;
}

static frequency_transition_temperatures_t asic_frequency_temperature_sample(void *context)
{
    GlobalState *state = context;
    float temperature = asic_read_valid_temperature(state);
    float tps = state->DEVICE_CONFIG.TPS546 ? Power_get_vreg_temp(state) : NAN;
    return (frequency_transition_temperatures_t){
        .asic = temperature,
        .tps = tps,
        .tps_limit = state->DEVICE_CONFIG.TPS546 ? Power_get_vreg_temp_limit(state) : NAN,
    };
}

static void asic_frequency_update_cache(void *context, frequency_transition_temperatures_t sample)
{
    GlobalState *state = context;
    state->POWER_MANAGEMENT_MODULE.chip_temp_avg = isfinite(sample.asic) ? sample.asic : -1.0f;
    if (state->DEVICE_CONFIG.TPS546)
        state->POWER_MANAGEMENT_MODULE.vr_temp = isfinite(sample.tps) ? sample.tps : -1.0f;
    POWER_MANAGEMENT_publish_tuning_temperature(sample.asic);
}

void asic_frequency_monitor_init(GlobalState *state)
{
    frequency_transition_set_monitor(asic_frequency_temperature_sample, state);
    frequency_transition_set_cache_writer(asic_frequency_update_cache);
}

bool asic_handle_frequency_failure(GlobalState *state)
{
    frequency_transition_result_t result = frequency_transition_get_result();
    if (result.error == FREQUENCY_TRANSITION_OK) return false;

    bool hot = result.error == FREQUENCY_TRANSITION_OVERHEAT;
    bool tps = result.source == FREQUENCY_TEMPERATURE_TPS;
    // Live overheat uses the existing cooling path. Startup failures remain
    // initialization failures; invalid sensors are not reported as overheat.
    bool live_overheat = hot && state->ASIC_initalized && !state->SELF_TEST_MODULE.is_active;
    if (tps) state->POWER_MANAGEMENT_MODULE.vr_temp = result.temperature;
    else state->POWER_MANAGEMENT_MODULE.chip_temp_avg = hot ? result.temperature : -1.0f;
    state->POWER_MANAGEMENT_MODULE.disabled = !live_overheat;
    state->ASIC_initalized = false;
    state->SYSTEM_MODULE.asic_status = tps
        ? (hot ? "TPS frequency overtemperature" : "TPS frequency temperature invalid")
        : (hot ? "Frequency overtemperature" : "Frequency temperature invalid");
    if (hot) state->SYSTEM_MODULE.overheat_mode = true;
    char reason[128];
    snprintf(reason, sizeof(reason), "stage=ramp,source=%s,freq=%.2f,temp=%.2f,limit=%.2f,last=%s,%s",
             tps ? "TPS" : "ASIC", result.requested_mhz, result.temperature,
             result.limit, hot ? "overheat" : "temp_invalid",
             hot ? "consecutive=2" : "retry_ms=800");
    ESP_LOGE(TAG, "%s", reason);
    if (state->SELF_TEST_MODULE.is_active && !state->SELF_TEST_MODULE.is_pt)
        (void)final_test_service_force_finish(hot ? 902 : FINAL_TEST_ERROR_INITIALIZATION, reason);
    esp_err_t power_err = VCORE_set_voltage(state, 0);
    esp_err_t reset_err = asic_hold_reset_low();
    esp_err_t fan_err = Thermal_set_fan_percent(&state->DEVICE_CONFIG, 1.0f);
    state->POWER_MANAGEMENT_MODULE.fan_perc = 100;
    if (power_err != ESP_OK || reset_err != ESP_OK || fan_err != ESP_OK)
        ESP_LOGE(TAG, "Temperature shutdown errors power=%d reset=%d fan=%d", power_err, reset_err, fan_err);
    if (live_overheat)
        __atomic_store_n(&s_frequency_overheat_pending, true, __ATOMIC_RELEASE);
    return true;
}

bool asic_handle_voltage_tuning_failure(GlobalState *state)
{
    const char *reason = voltage_tuning_failure();
    if (!reason || state->POWER_MANAGEMENT_MODULE.disabled) return false;
    state->POWER_MANAGEMENT_MODULE.disabled = true;
    state->ASIC_initalized = false;
    state->SYSTEM_MODULE.asic_status = "Voltage tuning failed";
    ESP_LOGE(TAG, "%s", reason);
    if (state->SELF_TEST_MODULE.is_active && !state->SELF_TEST_MODULE.is_pt)
        (void)final_test_service_force_finish(FINAL_TEST_ERROR_INITIALIZATION, reason);
    (void)VCORE_set_voltage(state, 0);
    (void)asic_hold_reset_low();
    (void)Thermal_set_fan_percent(&state->DEVICE_CONFIG, 1.0f);
    state->POWER_MANAGEMENT_MODULE.fan_perc = 100;
    return true;
}

bool asic_send_startup_work(GlobalState *state)
{
    if (!state->ASIC_TASK_MODULE.active_jobs && factory_self_test_alloc_asic_buffers(state, 128) != ESP_OK)
        return false;
    if (!state->ASIC_TASK_MODULE.active_jobs || !state->valid_jobs) return false;
    bm_job *job = bm_job_alloc();
    if (!job) return false;
    factory_self_test_prepare_asic_job(job);
    static uint32_t work_sequence;
    job->ntime += __atomic_add_fetch(&work_sequence, 1, __ATOMIC_RELAXED);
    if (!bm_job_set_identifiers(job, "startup-offline", "")) {
        free_bm_job(job);
        return false;
    }
    // Driver takes ownership. Pool work can replace it after screening finishes.
    if (ASIC_send_work(state, job)) return true;
    free_bm_job(job);
    return false;
}

uint8_t asic_initialize(GlobalState *GLOBAL_STATE, asic_init_mode_t mode, uint32_t stabilization_delay_ms)
{
    if (startup_cooling_blocks_power(GLOBAL_STATE) ||
        (mode == ASIC_INIT_COLD_BOOT && GLOBAL_STATE->SYSTEM_MODULE.sleep_mode_active)) return 0;
    const char *mode_str = (mode == ASIC_INIT_COLD_BOOT) ? "cold boot" : "recovery";
    ESP_LOGI(TAG, "Starting ASIC initialization (%s mode)", mode_str);

    VCORE_control_lock();
    GLOBAL_STATE->ASIC_initalized = false;
    GLOBAL_STATE->POWER_MANAGEMENT_MODULE.chip_temp_avg = -1.0f;
    GLOBAL_STATE->POWER_MANAGEMENT_MODULE.chip_temp2_avg = -1.0f;
    voltage_tuning_invalidate();
    VCORE_control_unlock();
    float frequency;
    uint16_t voltage;
    POWER_MANAGEMENT_get_active_settings(GLOBAL_STATE, &frequency, &voltage);
    GLOBAL_STATE->POWER_MANAGEMENT_MODULE.frequency_value = frequency;
    GLOBAL_STATE->POWER_MANAGEMENT_MODULE.expected_hashrate = frequency *
        GLOBAL_STATE->DEVICE_CONFIG.family.asic.small_core_count *
        GLOBAL_STATE->DEVICE_CONFIG.family.asic_count / 1000.0f;
    // Serialize the startup check and voltage write with the sleep path's power-off write.
    VCORE_control_lock();
    const bool sleeping = GLOBAL_STATE->SYSTEM_MODULE.sleep_mode_active;
    const bool supply_ready = !GLOBAL_STATE->POWER_MANAGEMENT_MODULE.disabled && !sleeping &&
                              VCORE_set_voltage(GLOBAL_STATE, voltage / 1000.0f) == ESP_OK;
    VCORE_control_unlock();
    if (!supply_ready) {
        if (mode == ASIC_INIT_COLD_BOOT && (sleeping || GLOBAL_STATE->SYSTEM_MODULE.sleep_mode_active)) return 0;
        GLOBAL_STATE->SYSTEM_MODULE.asic_status = "ASIC startup power failed";
        goto failed;
    }
    vTaskDelay(pdMS_TO_TICKS(500));
    if (mode == ASIC_INIT_COLD_BOOT && GLOBAL_STATE->SYSTEM_MODULE.sleep_mode_active) return 0;

    if (asic_reset() != ESP_OK) {
        GLOBAL_STATE->SYSTEM_MODULE.asic_status = "ASIC reset failed";
        ESP_LOGE(TAG, "ASIC reset failed!");
        goto failed;
    }

    // Check actual UART state for safety
    bool uart_initialized = SERIAL_is_initialized();
    
    // Verify mode matches actual state
    if (mode == ASIC_INIT_COLD_BOOT && uart_initialized) {
        ESP_LOGW(TAG, "Cold boot mode but UART already initialized - will reset baud only");
    } else if (mode == ASIC_INIT_RECOVERY && !uart_initialized) {
        ESP_LOGW(TAG, "Recovery mode but UART not initialized - will do full init");
    }
    
    // Use actual state for decision, not just mode
    if (!uart_initialized) {
        // Fresh boot - full UART initialization
        ESP_LOGI(TAG, "Performing full UART initialization");
        SERIAL_init();
    } else {
        // Live recovery - ASIC was reset, UART needs baud reset to 115200
        // This preserves the running system and avoids reboot
        ESP_LOGI(TAG, "UART already initialized, resetting baud to %d", UART_FREQ);
        SERIAL_set_baud(UART_FREQ);
        vTaskDelay(100 / portTICK_PERIOD_MS);
    }

    ESP_LOGI(TAG, "Detecting ASIC chips...");
    uint8_t chip_count = ASIC_init(GLOBAL_STATE);
    
    if (chip_count == 0) {
        if (asic_handle_frequency_failure(GLOBAL_STATE)) {
            startup_cooling_finish_startup(GLOBAL_STATE);
            return 0;
        }
        ESP_LOGE(TAG, "ASIC initialization failed - chip count 0");
        GLOBAL_STATE->SYSTEM_MODULE.asic_status = "Chip count 0";
        goto failed;
    }

    ESP_LOGI(TAG, "Setting max baud rate and clearing buffers");
    SERIAL_set_baud(ASIC_set_max_baud(GLOBAL_STATE));
    SERIAL_clear_buffer();

    if (GLOBAL_STATE->POWER_MANAGEMENT_MODULE.disabled || GLOBAL_STATE->SYSTEM_MODULE.sleep_mode_active)
        goto failed;
    if (!asic_send_startup_work(GLOBAL_STATE)) {
        GLOBAL_STATE->SYSTEM_MODULE.asic_status = "ASIC startup work failed";
        goto failed;
    }
    if (voltage_tuning_start(GLOBAL_STATE, mode == ASIC_INIT_COLD_BOOT) != ESP_OK) {
        GLOBAL_STATE->SYSTEM_MODULE.asic_status = "Voltage tuning task failed";
        goto failed;
    }
    GLOBAL_STATE->ASIC_initalized = true;
    
    if (stabilization_delay_ms > 0) {
        ESP_LOGI(TAG, "Waiting %u ms for tasks to stabilize...", stabilization_delay_ms);
        vTaskDelay(stabilization_delay_ms / portTICK_PERIOD_MS);
    }

    // Cooling may have left a hot cached value; PID must resume with a fresh sample.
    VCORE_control_lock();
    GLOBAL_STATE->POWER_MANAGEMENT_MODULE.chip_temp_avg = Thermal_get_chip_temp(GLOBAL_STATE);
    GLOBAL_STATE->POWER_MANAGEMENT_MODULE.chip_temp2_avg = Thermal_get_chip_temp2(GLOBAL_STATE);
    VCORE_control_unlock();

    ESP_LOGI(TAG, "ASIC initialized successfully with %d chip(s) (%s mode)", chip_count, mode_str);
    startup_cooling_finish_startup(GLOBAL_STATE);
    return chip_count;

failed:
    GLOBAL_STATE->ASIC_initalized = false;
    GLOBAL_STATE->POWER_MANAGEMENT_MODULE.disabled = true;
    (void)VCORE_set_voltage(GLOBAL_STATE, 0);
    (void)asic_hold_reset_low();
    startup_cooling_finish_startup(GLOBAL_STATE);
    return 0;
}

static bool same_recovery_target(const AsicTuningTarget *first, const AsicTuningTarget *second)
{
    return first->voltage_mv == second->voltage_mv && first->frequency == second->frequency &&
        first->revision == second->revision;
}

esp_err_t asic_reconfigure_for_tuning(GlobalState *state, AsicTuningTarget *target,
                                    bool (*refresh)(void *, AsicTuningTarget *, bool restoring),
                                    uint16_t (*next_voltage)(void *), void *context)
{
    const bool same_frequency = target->frequency == state->POWER_MANAGEMENT_MODULE.frequency_value;
    const float start_temperature = same_frequency && state->ASIC_initalized && ASIC_io_allowed()
        ? asic_read_valid_temperature(state) : NAN;
    // Hold fan output before pausing I/O so the power task cannot treat the pause as a sensor fault.
    POWER_MANAGEMENT_set_tuning_fan_recovery(same_frequency, start_temperature);
    if (!ASIC_io_pause()) {
        POWER_MANAGEMENT_set_tuning_fan_recovery(false, NAN);
        return ESP_ERR_INVALID_STATE;
    }
    esp_err_t err = ESP_OK;
    const char *stage = "drain";
    int64_t deadline = esp_timer_get_time() + 5000000;
    // A receiver may be inside UART read, or a sender inside an existing frequency operation.
    // Do not hold VCORE while waiting for those operations to leave.
    while (!ASIC_io_idle()) {
        VCORE_control_unlock();
        vTaskDelay(pdMS_TO_TICKS(50));
        VCORE_control_lock();
        if (!refresh(context, target, false)) { err = ESP_ERR_INVALID_STATE; goto done; }
        if (esp_timer_get_time() >= deadline) { err = ESP_ERR_NOT_FINISHED; goto done; }
    }
    bool restoring = false;
    bool power_cycle = false;
    for (;;) {
        const AsicTuningTarget retry = *target;
        bool switched_off = false;
        if (power_cycle) {
            POWER_MANAGEMENT_set_tuning_fan_recovery(false, NAN);
            nvs_config_voltage_target_lock();
            if (!refresh(context, target, true)) {
                err = ESP_ERR_INVALID_STATE;
            } else if (same_recovery_target(&retry, target)) {
                stage = "power_cycle_off";
                ESP_LOGW(TAG, "Tuning recovery: power cycle ASIC at %u mV", target->voltage_mv);
                err = asic_hold_reset_low_for_tuning();
                if (err == ESP_OK) err = TPS546_set_vout(0.0f);
                switched_off = err == ESP_OK;
            }
            nvs_config_voltage_target_unlock();
            if (err != ESP_OK) goto done;
            if (switched_off) vTaskDelay(pdMS_TO_TICKS(1000));
        }

        // Serialize each target check and voltage write with config publication,
        // leaving the restore delays and PLL ramp open to configuration updates.
        stage = "voltage";
        nvs_config_voltage_target_lock();
        if (!refresh(context, target, restoring)) {
            nvs_config_voltage_target_unlock();
            err = ESP_ERR_INVALID_STATE;
            goto done;
        }
        const float voltage = target->voltage_mv / 1000.0f;
        const bool changing_frequency = target->frequency != state->POWER_MANAGEMENT_MODULE.frequency_value;
        const bool reinitialize = restoring || changing_frequency || !TPS546_verify_vout_command(voltage);
        const bool ordinary_voltage_change = !switched_off && !changing_frequency;
        POWER_MANAGEMENT_set_tuning_fan_recovery(ordinary_voltage_change, start_temperature);
        ESP_LOGI(TAG, "Tuning recovery: voltage=%u mV recovery_freq=%.2f MHz asic_temp_before=%.2f C",
                 target->voltage_mv, target->frequency, ordinary_voltage_change ? start_temperature : NAN);
        if (changing_frequency && !switched_off) err = asic_hold_reset_low_for_tuning();
        if (err == ESP_OK) err = VCORE_set_voltage(state, voltage);
        if (err == ESP_OK && !TPS546_verify_vout_command(voltage)) err = ESP_FAIL;
        if (err == ESP_OK) target->written_mv = target->voltage_mv;
        nvs_config_voltage_target_unlock();
        if (err != ESP_OK) goto done;
        if (!reinitialize) goto done;
        restoring = true;
        if (switched_off) vTaskDelay(pdMS_TO_TICKS(500));

        pthread_mutex_lock(&state->valid_jobs_lock);
        memset(state->valid_jobs, 0, 128);
        pthread_mutex_unlock(&state->valid_jobs_lock);
        stage = "reset";
        state->POWER_MANAGEMENT_MODULE.chip_temp_avg = -1.0f;
        state->POWER_MANAGEMENT_MODULE.chip_temp2_avg = -1.0f;
        err = asic_reset_for_tuning();
        if (err != ESP_OK) goto done;
        vTaskDelay(pdMS_TO_TICKS(1000));
        stage = "uart_default";
        err = SERIAL_set_baud(UART_FREQ);
        if (err != ESP_OK) goto done;
        SERIAL_clear_buffer();
        stage = "registers_frequency";
        if (ASIC_init_for_tuning(state, target->frequency, ordinary_voltage_change) == state->DEVICE_CONFIG.family.asic_count) {
            if (changing_frequency) {
                state->POWER_MANAGEMENT_MODULE.frequency_value = target->frequency;
                state->POWER_MANAGEMENT_MODULE.expected_hashrate = target->frequency *
                    state->DEVICE_CONFIG.family.asic.small_core_count * state->DEVICE_CONFIG.family.asic_count / 1000.0f;
                voltage_tuning_frequency_applied();
            }
            break;
        }
        POWER_MANAGEMENT_set_tuning_fan_recovery(false, NAN);
        if (asic_handle_frequency_failure(state)) { err = ESP_FAIL; goto done; }

        // Leave runtime I/O paused until the next candidate restores the chip.
        const AsicTuningTarget attempt = *target;
        nvs_config_voltage_target_lock();
        if (!refresh(context, target, true)) {
            err = ESP_ERR_INVALID_STATE;
        } else if (!same_recovery_target(&attempt, target)) {
            power_cycle = false;
        } else if (switched_off && same_recovery_target(&retry, target)) {
            err = ESP_FAIL;
        } else {
            uint16_t next = next_voltage(context);
            if (next > target->voltage_mv && next <= target->ceiling_mv) {
                target->voltage_mv = next;
                power_cycle = false;
            } else if (target->voltage_mv == target->ceiling_mv) {
                power_cycle = true;
            } else {
                err = ESP_FAIL;
            }
        }
        if (err == ESP_FAIL) state->ASIC_initalized = false;
        nvs_config_voltage_target_unlock();
        if (err != ESP_OK) goto done;
    }
    ASIC_set_version_mask(state, state->SELF_TEST_MODULE.is_offline || !state->version_mask
                                ? STRATUM_DEFAULT_VERSION_MASK : state->version_mask);
    stage = "uart_runtime";
    err = SERIAL_set_baud(ASIC_set_max_baud(state));
    if (err != ESP_OK) goto done;
    vTaskDelay(pdMS_TO_TICKS(1000));
    SERIAL_clear_buffer();
    hashrate_monitor_rebase(state);
    if (state->POWER_MANAGEMENT_MODULE.disabled || state->SYSTEM_MODULE.sleep_mode_active) {
        err = ESP_ERR_INVALID_STATE;
        goto done;
    }
    state->POWER_MANAGEMENT_MODULE.chip_temp_avg = Thermal_get_chip_temp(state);
    state->POWER_MANAGEMENT_MODULE.chip_temp2_avg = Thermal_get_chip_temp2(state);
    stage = "work";
    if (!asic_send_startup_work(state)) { err = ESP_ERR_NO_MEM; goto done; }
    AsicTuningTarget latest = *target;
    if (!refresh(context, &latest, true) || !same_recovery_target(&latest, target)) err = ESP_ERR_INVALID_STATE;
done:
    if (err == ESP_ERR_NOT_FINISHED) {
        ESP_LOGW(TAG, "Tuning recovery deferred: existing ASIC operation still in flight");
    } else if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "Tuning recovery failed: stage=%s err=%s", stage, esp_err_to_name(err));
        // The existing tuning-failure path reports/stops it; no worker may use a partial restore.
        state->ASIC_initalized = false;
    }
    ASIC_io_resume();
    POWER_MANAGEMENT_set_tuning_fan_recovery(false, NAN);
    return err;
}
