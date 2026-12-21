#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include <esp_log.h>

#include "bm1397.h"
#include "bm1366.h"
#include "bm1368.h"
#include "bm1370.h"

#include "asic.h"
#include "device_config.h"
#include "frequency_transition_bmXX.h"
#include "power/asic_init.h"
#include "power/voltage_tuning.h"

static const double NONCE_SPACE = 4294967296.0; //  2^32

static const char *TAG = "asic";

static portMUX_TYPE s_io_mux = portMUX_INITIALIZER_UNLOCKED;
static TaskHandle_t s_io_owner;
static unsigned s_io_users;

bool ASIC_io_allowed(void)
{
    TaskHandle_t self = xTaskGetCurrentTaskHandle();
    portENTER_CRITICAL(&s_io_mux);
    bool allowed = !s_io_owner || s_io_owner == self;
    portEXIT_CRITICAL(&s_io_mux);
    return allowed;
}

bool ASIC_io_enter(void)
{
    TaskHandle_t self = xTaskGetCurrentTaskHandle();
    portENTER_CRITICAL(&s_io_mux);
    bool allowed = !s_io_owner || s_io_owner == self;
    if (allowed) s_io_users++;
    portEXIT_CRITICAL(&s_io_mux);
    return allowed;
}

void ASIC_io_exit(void)
{
    portENTER_CRITICAL(&s_io_mux);
    s_io_users--;
    portEXIT_CRITICAL(&s_io_mux);
}

bool ASIC_io_pause(void)
{
    TaskHandle_t self = xTaskGetCurrentTaskHandle();
    portENTER_CRITICAL(&s_io_mux);
    bool acquired = !s_io_owner;
    if (acquired) s_io_owner = self;
    portEXIT_CRITICAL(&s_io_mux);
    return acquired;
}

bool ASIC_io_idle(void)
{
    portENTER_CRITICAL(&s_io_mux);
    bool idle = s_io_users == 0;
    portEXIT_CRITICAL(&s_io_mux);
    return idle;
}

void ASIC_io_resume(void)
{
    TaskHandle_t self = xTaskGetCurrentTaskHandle();
    portENTER_CRITICAL(&s_io_mux);
    if (s_io_owner == self) s_io_owner = NULL;
    portEXIT_CRITICAL(&s_io_mux);
}

uint8_t ASIC_init_for_tuning(GlobalState *state, float frequency, bool ordinary_voltage_change)
{
    asic_frequency_monitor_init(state);
    frequency_transition_allow_missing_recovery_temperature(ordinary_voltage_change);
    frequency_transition_reset_baseline();
    uint16_t count = state->DEVICE_CONFIG.family.asic_count;
    uint16_t difficulty = state->DEVICE_CONFIG.family.asic.difficulty;
    switch (state->DEVICE_CONFIG.family.asic.id) {
        case BM1370: return BM1370_init_for_tuning(frequency, count, difficulty);
        case BM1368: return BM1368_init_for_tuning(frequency, count, difficulty);
        case BM1366: return BM1366_init_for_tuning(frequency, count, difficulty);
        default: return 0;
    }
}

uint8_t ASIC_init(GlobalState * GLOBAL_STATE)
{
    asic_frequency_monitor_init(GLOBAL_STATE);
    frequency_transition_reset_baseline();
    ESP_LOGI(TAG, "Initializing %dx %s", GLOBAL_STATE->DEVICE_CONFIG.family.asic_count, GLOBAL_STATE->DEVICE_CONFIG.family.asic.name);

    switch (GLOBAL_STATE->DEVICE_CONFIG.family.asic.id) {
        case BM1397:
            return BM1397_init(GLOBAL_STATE->POWER_MANAGEMENT_MODULE.frequency_value, GLOBAL_STATE->DEVICE_CONFIG.family.asic_count, GLOBAL_STATE->DEVICE_CONFIG.family.asic.difficulty);
        case BM1366:
            return BM1366_init(GLOBAL_STATE->POWER_MANAGEMENT_MODULE.frequency_value, GLOBAL_STATE->DEVICE_CONFIG.family.asic_count, GLOBAL_STATE->DEVICE_CONFIG.family.asic.difficulty);
        case BM1368:
            return BM1368_init(GLOBAL_STATE->POWER_MANAGEMENT_MODULE.frequency_value, GLOBAL_STATE->DEVICE_CONFIG.family.asic_count, GLOBAL_STATE->DEVICE_CONFIG.family.asic.difficulty);
        case BM1370:
            return BM1370_init(GLOBAL_STATE->POWER_MANAGEMENT_MODULE.frequency_value, GLOBAL_STATE->DEVICE_CONFIG.family.asic_count, GLOBAL_STATE->DEVICE_CONFIG.family.asic.difficulty);
    }
    return ESP_OK;
}

task_result * ASIC_process_work(GlobalState * GLOBAL_STATE)
{
    switch (GLOBAL_STATE->DEVICE_CONFIG.family.asic.id) {
        case BM1397:
            return BM1397_process_work(GLOBAL_STATE);
        case BM1366:
            return BM1366_process_work(GLOBAL_STATE);
        case BM1368:
            return BM1368_process_work(GLOBAL_STATE);
        case BM1370:
            return BM1370_process_work(GLOBAL_STATE);
    }
    return NULL;
}

int ASIC_set_max_baud(GlobalState * GLOBAL_STATE)
{
    switch (GLOBAL_STATE->DEVICE_CONFIG.family.asic.id) {
        case BM1397:
            return BM1397_set_max_baud();
        case BM1366:
            return BM1366_set_max_baud();
        case BM1368:
            return BM1368_set_max_baud();
        case BM1370:
            return BM1370_set_max_baud();
    }
    return 0;
}

bool ASIC_send_work(GlobalState * GLOBAL_STATE, void * next_job)
{
    if (!ASIC_io_enter()) {
        return false;
    }
    bm_job *job = next_job;
    // Also covers a pool sender which was already blocked in queue_dequeue when
    // a new screening session started. PT and FT2 keep their existing work paths.
    if (!GLOBAL_STATE->SELF_TEST_MODULE.is_offline && !voltage_tuning_ready(GLOBAL_STATE) &&
        (!job->jobid || strcmp(job->jobid, "startup-offline") != 0)) {
        ASIC_io_exit();
        return false;
    }
    switch (GLOBAL_STATE->DEVICE_CONFIG.family.asic.id) {
        case BM1397:
            BM1397_send_work(GLOBAL_STATE, next_job);
            break;
        case BM1366:
            BM1366_send_work(GLOBAL_STATE, next_job);
            break;
        case BM1368:
            BM1368_send_work(GLOBAL_STATE, next_job);
            break;
        case BM1370:
            BM1370_send_work(GLOBAL_STATE, next_job);
            break;
    }
    ASIC_io_exit();
    return true;
}

bool ASIC_set_version_mask(GlobalState * GLOBAL_STATE, uint32_t mask)
{
    if (!ASIC_io_enter()) {
        return false;
    }
    switch (GLOBAL_STATE->DEVICE_CONFIG.family.asic.id) {
        case BM1397:
            BM1397_set_version_mask(mask);
            break;
        case BM1366:
            BM1366_set_version_mask(mask);
            break;
        case BM1368:
            BM1368_set_version_mask(mask);
            break;
        case BM1370:
            BM1370_set_version_mask(mask);
            break;
    }
    ASIC_io_exit();
    return true;
}

bool ASIC_set_frequency(GlobalState * GLOBAL_STATE, float frequency)
{
    if (!GLOBAL_STATE->ASIC_initalized || GLOBAL_STATE->POWER_MANAGEMENT_MODULE.disabled) return false;
    if (!ASIC_io_enter()) return false;
    bool success = false;
    switch (GLOBAL_STATE->DEVICE_CONFIG.family.asic.id) {
        case BM1397:
            success = do_frequency_transition(frequency, BM1397_send_hash_frequency);
            break;
        case BM1366:
            success = do_frequency_transition(frequency, BM1366_send_hash_frequency);
            break;
        case BM1368:
            success = do_frequency_transition(frequency, BM1368_send_hash_frequency);
            break;
        case BM1370:
            success = do_frequency_transition(frequency, BM1370_send_hash_frequency);
            break;
        default:
            ASIC_io_exit();
            return false;
    }
    // Both power management and BAP use this caller; neither may miss shutdown.
    if (!success) asic_handle_frequency_failure(GLOBAL_STATE);
    ASIC_io_exit();
    return success;
}

double ASIC_get_asic_job_frequency_ms(GlobalState * GLOBAL_STATE)
{
    switch (GLOBAL_STATE->DEVICE_CONFIG.family.asic.id) {
        case BM1397:
            // no version-rolling so same Nonce Space is splitted between Small Cores
            return (NONCE_SPACE / (double) (GLOBAL_STATE->POWER_MANAGEMENT_MODULE.frequency_value * GLOBAL_STATE->DEVICE_CONFIG.family.asic.small_core_count * 1000)) / (double) GLOBAL_STATE->DEVICE_CONFIG.family.asic_count;
        case BM1366:
            return 2000 / GLOBAL_STATE->DEVICE_CONFIG.family.asic_count;
        case BM1368:
        case BM1370:
            return 500 / GLOBAL_STATE->DEVICE_CONFIG.family.asic_count;
    }
    return 500;
}

void ASIC_read_registers(GlobalState * GLOBAL_STATE)
{
    if (!ASIC_io_enter()) {
        return;
    }
    switch (GLOBAL_STATE->DEVICE_CONFIG.family.asic.id) {
        case BM1397:
            BM1397_read_registers();
            break;
        case BM1366:
            BM1366_read_registers();
            break;
        case BM1368:
            BM1368_read_registers();
            break;
        case BM1370:
            BM1370_read_registers();
            break;
    }
    ASIC_io_exit();
}
