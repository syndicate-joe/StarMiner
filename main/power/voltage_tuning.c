#include "voltage_tuning.h"
#include "voltage_tuning_search.h"
#include "voltage_tuning_config.h"
#include "vcore.h"
#include "asic_init.h"
#include "startup_cooling.h"
#include "asic.h"
#include "TPS546.h"
#include "hashrate_monitor_task.h"
#include "utils.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "nvs.h"
#include "nvs_config.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include <math.h>
#include <stdlib.h>
#include <string.h>

#define TUNING_STACK_BYTES 4096
#define TUNING_SAMPLE_TIMEOUT_MS 30000U
#define TUNING_MEMORY_VERSION 0xA706U
#define TUNING_LEGACY_FLOOR_MV 1000U
#define TUNING_QUICK_SETTLE_MS 5000U
#define TUNING_QUICK_WINDOW_MS 15000U
#define TUNING_QUICK_CONFIRM_MS 30000U
#define TUNING_EVAL_NORMAL_SETTLE_MS 60000U
#define TUNING_EVAL_AGING_SETTLE_MS 10000U
#define TUNING_MONITOR_SETTLE_MS 15000U
#define TUNING_MONITOR_WINDOW_MS 600000U
#define TUNING_GAIN_PERCENT 3U
#define TUNING_NO_GAIN_POINTS 3U
#define TUNING_SCREEN_PERCENT 85U
#define TUNING_SCREEN_NORMAL_PERCENT 90U
#define TUNING_EVAL_PERCENT 95U
#define TUNING_REOBSERVE_PERCENT 90U
#define TUNING_SCREEN_MAX_ERROR_PERCENT 10.0f
#define TUNING_REOBSERVE_MAX_ERROR_PERCENT 2.0f
#define TUNING_DIAG_INTERVAL_MS 5000U

static const char *TAG = "voltage_tuning";
static TaskHandle_t s_task;
static uint32_t s_generation = 1, s_ready_generation;
static uint32_t s_startup_warmup_generation;
static const char *s_failure;
static bool s_reset_blocked, s_hardware_ready;
static uint32_t s_prepared_generation;
static uint32_t s_frequency_generation;
static float s_prepared_frequency;
static uint16_t s_prepared_ceiling;
static portMUX_TYPE s_nonce_mux = portMUX_INITIALIZER_UNLOCKED;
static uint32_t s_nonce_work;
// Publish QUICK targets across recovery, without exposing the resident task's stack.
static uint32_t s_screening_generation, s_screening_context, s_screening_point;
// Atomically published presentation snapshot; never expose the resident task's stack.
static uint32_t s_stage_generation, s_stage_context;
static uint32_t s_aging_status;

// Only the initial screening point is persistent. Later voltages are runtime-only.
typedef struct {
    uint32_t frequency_x100;
    float baseline;
    uint16_t voltage, ceiling, version, floor;
} tuning_memory_t;
_Static_assert(sizeof(tuning_memory_t) == 16, "Unexpected voltage memory layout");

#define TUNING_MEMORY_CAPACITY VOLTAGE_TUNING_MEMORY_CAPACITY
#define TUNING_TABLE_MAGIC 0x56544D31U
typedef struct {
    uint32_t magic;
    uint16_t version, count;
    tuning_memory_t points[TUNING_MEMORY_CAPACITY]; // Oldest saved/updated first.
} tuning_memory_table_t;
_Static_assert(sizeof(tuning_memory_table_t) == 520, "Unexpected tuning table layout");

typedef enum { TUNING_QUICK, TUNING_EVALUATE, TUNING_MONITOR, TUNING_FIXED } tuning_stage_t;
typedef enum { MONITOR_IDLE, MONITOR_STEP, MONITOR_CEILING, MONITOR_RESUME } monitor_phase_t;
typedef struct { uint16_t voltage; float hashrate; } tuning_point_t;
typedef struct {
    bool active, enabled, tune, restart_pending;
    uint8_t mode; // 0: normal, 1: FT, 2: FT2; never combine samples across modes.
    tuning_stage_t stage;
    uint32_t generation, revision, sequence, changed_ms, last_sample_ms, quick_settle_ms, work_ms;
    float frequency, baseline, last_rate;
    uint16_t ceiling, baseline_ceiling, resume_voltage;
    uint16_t screening_voltage, applied_voltage, written_voltage;
    voltage_search_t search;
    bool window_open, stream_valid;
    bool quick_extended, quick_verifying, quick_save_memory, quick_warming;
    uint32_t window_error_counter, window_error_ms, window_error_end_ms, max_gap_ms;
    unsigned sample_retries;
    bool retry_pending;
    bool evaluation_confirming;
    uint32_t evaluation_window_ms;
    float last_error_percent;
    bool gain_valid;
    float gain_error_percent;
    monitor_phase_t monitor_phase;
    tuning_point_t gain_point;
    uint16_t gain_ceiling, monitor_return_voltage; // Runtime-only monitor limit and pre-jump voltage.
    uint32_t window_ms, window_counter, window_epoch, window_end_ms;
    unsigned count, no_gain_points, point_count, point_capacity, monitor_windows;
    double monitor_sum;
    tuning_point_t *points; // Bounded to ceil((ceiling - start) / 5) + 1; not on the NVS task stack.
    uint32_t diag_ms, diag_work, diag_sequence;
    bool diag_mixed;
} tuning_session_t;

static uint32_t quick_window_ms(const tuning_session_t *session)
{
    return session->quick_verifying || session->quick_extended
        ? TUNING_QUICK_CONFIRM_MS : TUNING_QUICK_WINDOW_MS;
}

static bool quick_is_borderline(float rate, double standard)
{
    return (double)rate >= standard * 0.88 && (double)rate <= standard * 0.92;
}

static bool point_error_valid(float error_percent)
{
    return isfinite(error_percent) && error_percent >= 0;
}

static bool point_passes(float rate, double standard, unsigned target_percent, float error_percent, float max_error_percent)
{
    return isfinite(rate) && isfinite(standard) && standard > 0 &&
        (double)rate * 100 >= standard * target_percent &&
        point_error_valid(error_percent) && error_percent <= max_error_percent;
}

static bool screening_passes(float rate, double standard, float error_percent)
{
    // Both tiers require valid data. Only the >=90% tier has no numeric error ceiling.
    return point_passes(rate, standard, TUNING_SCREEN_PERCENT, error_percent, TUNING_SCREEN_MAX_ERROR_PERCENT) ||
           point_passes(rate, standard, TUNING_SCREEN_NORMAL_PERCENT, error_percent, INFINITY);
}

static bool evaluation_passes(float rate, double standard)
{
    return isfinite(rate) && isfinite(standard) && standard > 0 &&
           (double)rate * 100 >= standard * TUNING_EVAL_PERCENT;
}

static bool evaluation_needs_confirmation(const tuning_session_t *session, float rate,
                                          double standard)
{
    return !session->evaluation_confirming &&
           point_passes(rate, standard, TUNING_REOBSERVE_PERCENT, session->last_error_percent, INFINITY) &&
           (double)rate * 100 < standard * TUNING_EVAL_PERCENT &&
           session->last_error_percent < TUNING_REOBSERVE_MAX_ERROR_PERCENT;
}

static uint8_t operating_mode(const GlobalState *state)
{
    return !state->SELF_TEST_MODULE.is_active ? 0 : state->SELF_TEST_MODULE.is_offline ? 2 : 1;
}

void voltage_tuning_reset_aging_status(bool enabled)
{
    __atomic_store_n(&s_aging_status, voltage_tuning_status_pack(0, 0, 0, enabled), __ATOMIC_RELEASE);
}

uint32_t voltage_tuning_get_aging_status(void)
{
    return __atomic_load_n(&s_aging_status, __ATOMIC_ACQUIRE);
}

static void publish_aging_status(const tuning_session_t *session)
{
    if (!session->mode || !session->active) return;
    unsigned stage = session->stage == TUNING_FIXED ? 0 : (unsigned)session->stage + 1;
    uint32_t status = voltage_tuning_status_pack(session->screening_voltage, session->applied_voltage,
                                                  stage, session->enabled);
    __atomic_store_n(&s_aging_status, status, __ATOMIC_RELEASE);
}

static bool tuning_enabled(const GlobalState *state)
{
    if (!state->SELF_TEST_MODULE.is_active) return nvs_config_get_bool(NVS_CONFIG_VOLTAGE_TUNING_ENABLED);
    const VoltageTuningMode mode = state->SELF_TEST_MODULE.is_offline ? VT_CONFIG_FT2 : VT_CONFIG_FT;
    return voltage_tuning_config_aging_boot(mode)->enabled;
}

bool voltage_tuning_is_enabled(const GlobalState *state)
{
    return state && !(state->SELF_TEST_MODULE.is_active && state->SELF_TEST_MODULE.is_pt) &&
           tuning_enabled(state);
}

static uint32_t generation(void)
{
    return __atomic_load_n(&s_generation, __ATOMIC_ACQUIRE);
}

void voltage_tuning_voltage_changed(void)
{
    s_prepared_generation = 0;
}

void voltage_tuning_frequency_applied(void)
{
    voltage_tuning_voltage_changed();
    s_frequency_generation = __atomic_add_fetch(&s_generation, 1, __ATOMIC_ACQ_REL);
    __atomic_store_n(&s_ready_generation, 0, __ATOMIC_RELEASE);
}

void voltage_tuning_invalidate(void)
{
    __atomic_store_n(&s_hardware_ready, false, __ATOMIC_RELEASE);
    __atomic_add_fetch(&s_generation, 1, __ATOMIC_ACQ_REL);
    __atomic_store_n(&s_ready_generation, 0, __ATOMIC_RELEASE);
}

bool voltage_tuning_supported(const GlobalState *state)
{
    return state && state->DEVICE_CONFIG.TPS546 && state->DEVICE_CONFIG.family.asic_count == 1 &&
        state->DEVICE_CONFIG.family.voltage_domains == 1 &&
        (state->DEVICE_CONFIG.family.asic.id == BM1370 ||
         state->DEVICE_CONFIG.family.asic.id == BM1368 ||
         state->DEVICE_CONFIG.family.asic.id == BM1366);
}

void voltage_tuning_record_nonce(const GlobalState *state, double nonce_difficulty)
{
    if (!tuning_enabled(state) ||
        !voltage_tuning_supported(state) || state->SELF_TEST_MODULE.is_pt ||
        !__atomic_load_n(&s_hardware_ready, __ATOMIC_ACQUIRE)) return;
    // get_difficulty_mask rounds the ASIC ticket difficulty down to a power of two.
    // Pool share difficulty does not control the frequency of UART nonce responses.
    unsigned configured = state->DEVICE_CONFIG.family.asic.difficulty;
    if (!configured) return;
    uint32_t ticket = 1;
    while (configured >>= 1) ticket <<= 1;
    if (!isfinite(nonce_difficulty) || nonce_difficulty < ticket) return;
    portENTER_CRITICAL(&s_nonce_mux);
    s_nonce_work += ticket;
    portEXIT_CRITICAL(&s_nonce_mux);
}

static uint32_t nonce_work(void)
{
    portENTER_CRITICAL(&s_nonce_mux);
    uint32_t work = s_nonce_work;
    portEXIT_CRITICAL(&s_nonce_mux);
    return work;
}

bool voltage_tuning_ready(const GlobalState *state)
{
    return state->SELF_TEST_MODULE.is_pt || !voltage_tuning_supported(state) ||
        __atomic_load_n(&s_ready_generation, __ATOMIC_ACQUIRE) == generation();
}

const char *voltage_tuning_failure(void)
{
    return __atomic_load_n(&s_failure, __ATOMIC_ACQUIRE);
}

bool voltage_tuning_quick_sampling(const GlobalState *state)
{
    return !state->SELF_TEST_MODULE.is_pt && state->ASIC_initalized &&
        voltage_tuning_config_active(state).tune &&
        __atomic_load_n(&s_hardware_ready, __ATOMIC_ACQUIRE) &&
        !state->POWER_MANAGEMENT_MODULE.disabled && !state->SYSTEM_MODULE.sleep_mode_active &&
        !(state->SELF_TEST_MODULE.is_active && state->SELF_TEST_MODULE.is_finished) &&
        !voltage_tuning_ready(state) && !voltage_tuning_failure();
}

static bool tuning_ui_target(const GlobalState *state, float *frequency_mhz, uint16_t *voltage_mv, bool screening)
{
    // Read-only presentation: only a published QUICK point denotes actual screening.
    if (!voltage_tuning_is_enabled(state) || !voltage_tuning_supported(state) ||
        state->POWER_MANAGEMENT_MODULE.disabled || state->SYSTEM_MODULE.sleep_mode_active ||
        (state->SELF_TEST_MODULE.is_active && state->SELF_TEST_MODULE.is_finished) ||
        voltage_tuning_failure()) return false;
    uint32_t gen = generation();
    const VoltageTuningConfig config = voltage_tuning_config_active(state);
    if (!config.tune) return false;
    const float frequency = config.frequency;
    const uint16_t ceiling = config.target;
    if (voltage_tuning_ready(state) && frequency == state->POWER_MANAGEMENT_MODULE.frequency_value) return false;
    uint16_t voltage = ceiling;
    bool has_point = false;
    if (__atomic_load_n(&s_screening_generation, __ATOMIC_ACQUIRE) == gen) {
        uint32_t context = __atomic_load_n(&s_screening_context, __ATOMIC_RELAXED);
        uint32_t point = __atomic_load_n(&s_screening_point, __ATOMIC_RELAXED);
        if (context == ((uint32_t)lroundf(frequency * 100) << 2 | operating_mode(state)) &&
            frequency == state->POWER_MANAGEMENT_MODULE.frequency_value && ceiling == (point >> 16) &&
            __atomic_load_n(&s_screening_generation, __ATOMIC_ACQUIRE) == gen) {
            voltage = (uint16_t)point;
            has_point = true;
        }
    }
    if (generation() != gen || has_point != screening) return false;
    *frequency_mhz = frequency;
    *voltage_mv = voltage;
    return true;
}

bool voltage_tuning_get_screening(const GlobalState *state, float *frequency_mhz, uint16_t *voltage_mv)
{
    return tuning_ui_target(state, frequency_mhz, voltage_mv, true);
}

bool voltage_tuning_get_starting(const GlobalState *state, float *frequency_mhz, uint16_t *voltage_mv)
{
    return tuning_ui_target(state, frequency_mhz, voltage_mv, false);
}

bool voltage_tuning_frequency_ready(GlobalState *state, float frequency)
{
    float configured_frequency;
    uint16_t ceiling;
    POWER_MANAGEMENT_get_active_settings(state, &configured_frequency, &ceiling);
    return state->SELF_TEST_MODULE.is_pt ||
        (configured_frequency == frequency &&
         (frequency < state->POWER_MANAGEMENT_MODULE.frequency_value ||
          (s_prepared_frequency == frequency && s_prepared_ceiling == ceiling &&
           s_prepared_generation == generation())));
}

static uint16_t memory_floor(const tuning_memory_t *memory)
{
    return memory->floor ? memory->floor : TUNING_LEGACY_FLOOR_MV;
}

static bool memory_valid(const tuning_memory_t *memory)
{
    return memory->version == TUNING_MEMORY_VERSION && memory->frequency_x100 > 0 &&
        memory->frequency_x100 <= UINT16_MAX * 100U &&
        isfinite(memory->baseline) && memory->baseline > 0 &&
        memory_floor(memory) >= VOLTAGE_TUNING_MIN_MV &&
        memory->voltage >= memory_floor(memory) && memory->voltage <= memory->ceiling;
}

static bool memory_table_valid(const tuning_memory_table_t *table)
{
    if (table->magic != TUNING_TABLE_MAGIC || table->version != 1 ||
        table->count > TUNING_MEMORY_CAPACITY) return false;
    for (unsigned i = 0; i < table->count; ++i) {
        if (!memory_valid(&table->points[i])) return false;
        for (unsigned j = 0; j < i; ++j)
            if (table->points[i].frequency_x100 == table->points[j].frequency_x100) return false;
    }
    return true;
}

static esp_err_t read_memory_table(nvs_handle_t handle, tuning_memory_table_t *table, bool *legacy)
{
    *legacy = false;
    size_t length = sizeof(*table);
    esp_err_t err = nvs_get_blob(handle, "points", table, &length);
    if (err == ESP_OK && length == sizeof(*table) && memory_table_valid(table)) return ESP_OK;
    // A present but damaged/newer table never resurrects the obsolete single-point key.
    if (err != ESP_ERR_NVS_NOT_FOUND && err != ESP_ERR_NVS_INVALID_LENGTH && err != ESP_OK) return err;
    memset(table, 0, sizeof(*table));
    table->magic = TUNING_TABLE_MAGIC;
    table->version = 1;
    if (err != ESP_ERR_NVS_NOT_FOUND) return ESP_OK;
    length = sizeof(table->points[0]);
    err = nvs_get_blob(handle, "point", &table->points[0], &length);
    if (err == ESP_OK && length == sizeof(table->points[0]) && memory_valid(&table->points[0])) {
        table->count = 1;
        *legacy = true;
    }
    return err == ESP_ERR_NVS_NOT_FOUND || err == ESP_ERR_NVS_INVALID_LENGTH ? ESP_OK : err;
}

static uint16_t remembered_voltage(float frequency, uint16_t ceiling, tuning_memory_t *memory)
{
    nvs_handle_t handle;
    *memory = (tuning_memory_t){0};
    if (nvs_open("vcore_tune", NVS_READONLY, &handle) != ESP_OK) return 0;
    // Keep the larger table off the small internal task stack; no resident allocation.
    size_t length = 0;
    esp_err_t err = nvs_get_blob(handle, "points", NULL, &length);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        length = sizeof(*memory);
        err = nvs_get_blob(handle, "point", memory, &length);
        if (err != ESP_OK || length != sizeof(*memory)) *memory = (tuning_memory_t){0};
    } else if (err == ESP_OK && length == sizeof(tuning_memory_table_t)) {
        tuning_memory_table_t *table = heap_caps_calloc(1, sizeof(*table), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (table) {
            bool legacy;
            if (read_memory_table(handle, table, &legacy) == ESP_OK) {
                for (unsigned i = 0; i < table->count; ++i)
                    if (table->points[i].frequency_x100 == (uint32_t)lroundf(frequency * 100))
                        *memory = table->points[i];
            }
            heap_caps_free(table);
        }
    }
    nvs_close(handle);
    return memory_valid(memory) && memory->frequency_x100 == (uint32_t)lroundf(frequency * 100) &&
        memory->voltage <= ceiling ? memory->voltage : 0;
}

static void save_memory(const tuning_session_t *session)
{
    tuning_memory_t record = {.version = TUNING_MEMORY_VERSION,
        .frequency_x100 = (uint32_t)lroundf(session->frequency * 100),
        .voltage = session->search.voltage, .ceiling = session->baseline_ceiling, .baseline = session->baseline,
        .floor = session->search.floor};
    if (!memory_valid(&record)) return;
    tuning_memory_table_t *table = heap_caps_calloc(1, sizeof(*table), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!table) { ESP_LOGE(TAG, "Initial voltage save failed: no memory for table"); return; }
    nvs_handle_t handle;
    esp_err_t err = nvs_open("vcore_tune", NVS_READWRITE, &handle);
    if (err == ESP_OK) {
        bool legacy;
        err = read_memory_table(handle, table, &legacy);
        unsigned slot = 0;
        while (err == ESP_OK && slot < table->count && table->points[slot].frequency_x100 != record.frequency_x100) ++slot;
        bool identical = err == ESP_OK && slot < table->count &&
            !memcmp(&table->points[slot], &record, sizeof(record));
        if (err == ESP_OK && (!identical || legacy)) {
            if (slot == table->count && table->count == TUNING_MEMORY_CAPACITY) slot = 0;
            if (slot < table->count) {
                memmove(&table->points[slot], &table->points[slot + 1],
                        (table->count - slot - 1) * sizeof(record));
                --table->count;
            }
            table->points[table->count++] = record;
            err = nvs_set_blob(handle, "points", table, sizeof(*table));
            if (err == ESP_OK) err = nvs_commit(handle);
            // Migration is durable before removing the old key. Cleanup failure is harmless.
            if (err == ESP_OK && legacy) {
                esp_err_t cleanup = nvs_erase_key(handle, "point");
                if (cleanup == ESP_OK) cleanup = nvs_commit(handle);
                if (cleanup != ESP_OK) ESP_LOGW(TAG, "Legacy tuning memory cleanup failed: %s", esp_err_to_name(cleanup));
            }
        }
        nvs_close(handle);
    }
    heap_caps_free(table);
    if (err != ESP_OK) ESP_LOGE(TAG, "Initial voltage save failed: %s", esp_err_to_name(err));
    else ESP_LOGI(TAG, "Initial voltage saved: %.2f MHz %u mV baseline=%.2f, stack_free=%u bytes",
                  session->frequency, record.voltage, record.baseline, (unsigned)uxTaskGetStackHighWaterMark(NULL));
}

static esp_err_t erase_memory(void)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open("vcore_tune", NVS_READWRITE, &handle);
    if (err == ESP_OK) {
        err = nvs_erase_all(handle);
        if (err == ESP_OK) err = nvs_commit(handle);
        nvs_close(handle);
    }
    return err;
}

typedef struct {
    enum { MEMORY_LIST, MEMORY_DELETE, MEMORY_CLEAR } action;
    uint32_t frequency_x100;
    VoltageTuningMemoryList *list;
} memory_operation_t;

static esp_err_t memory_operation_locked(memory_operation_t *operation)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open("vcore_tune", operation->action == MEMORY_LIST ? NVS_READONLY : NVS_READWRITE, &handle);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        return operation->action == MEMORY_DELETE ? err : ESP_OK;
    }
    if (err != ESP_OK) return err;
    if (operation->action == MEMORY_CLEAR) {
        err = nvs_erase_all(handle);
        if (err == ESP_OK) err = nvs_commit(handle);
    } else {
        tuning_memory_table_t *table = heap_caps_calloc(1, sizeof(*table), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!table) err = ESP_ERR_NO_MEM;
        else {
            bool legacy;
            err = read_memory_table(handle, table, &legacy);
            if (err == ESP_OK && operation->action == MEMORY_LIST) {
                operation->list->count = table->count;
                for (unsigned i = 0; i < table->count; ++i) {
                    const tuning_memory_t *point = &table->points[i];
                    operation->list->points[i] = (VoltageTuningMemoryPoint){
                        .frequency_mhz = point->frequency_x100 / 100.0, .voltage_mv = point->voltage,
                        .ceiling_mv = point->ceiling, .floor_mv = memory_floor(point), .baseline_ghs = point->baseline,
                    };
                }
                // Presentation order must not change the persistent eviction order.
                for (unsigned i = 1; i < table->count; ++i) {
                    VoltageTuningMemoryPoint point = operation->list->points[i];
                    unsigned j = i;
                    while (j && operation->list->points[j - 1].frequency_mhz > point.frequency_mhz) {
                        operation->list->points[j] = operation->list->points[j - 1];
                        --j;
                    }
                    operation->list->points[j] = point;
                }
            } else if (err == ESP_OK) {
                unsigned slot = 0;
                while (slot < table->count && table->points[slot].frequency_x100 != operation->frequency_x100) ++slot;
                if (slot == table->count) err = ESP_ERR_NVS_NOT_FOUND;
                else {
                    memmove(&table->points[slot], &table->points[slot + 1],
                            (table->count - slot - 1) * sizeof(table->points[0]));
                    memset(&table->points[--table->count], 0, sizeof(table->points[0]));
                    // Keep an authoritative empty table when deleting the last point.
                    err = nvs_set_blob(handle, "points", table, sizeof(*table));
                    if (err == ESP_OK) err = nvs_commit(handle);
                    if (err == ESP_OK) {
                        esp_err_t cleanup = nvs_erase_key(handle, "point");
                        if (cleanup == ESP_OK) cleanup = nvs_commit(handle);
                        if (cleanup != ESP_OK && cleanup != ESP_ERR_NVS_NOT_FOUND)
                            ESP_LOGW(TAG, "Legacy tuning memory cleanup failed: %s", esp_err_to_name(cleanup));
                    }
                }
            }
            heap_caps_free(table);
        }
    }
    nvs_close(handle);
    return err;
}

static esp_err_t memory_operation_on_worker(void *argument)
{
    nvs_config_voltage_target_lock();
    esp_err_t err = memory_operation_locked(argument);
    nvs_config_voltage_target_unlock();
    return err;
}

esp_err_t voltage_tuning_memory_list(VoltageTuningMemoryList *list)
{
    if (!list) return ESP_ERR_INVALID_ARG;
    memset(list, 0, sizeof(*list));
    memory_operation_t operation = {.action = MEMORY_LIST, .list = list};
    return nvs_config_run_sync(memory_operation_on_worker, &operation);
}

esp_err_t voltage_tuning_memory_delete(double frequency_mhz)
{
    if (!isfinite(frequency_mhz) || frequency_mhz <= 0 || frequency_mhz > UINT16_MAX) return ESP_ERR_INVALID_ARG;
    double scaled = frequency_mhz * 100;
    uint32_t frequency = (uint32_t)lround(scaled);
    if (!frequency || fabs(scaled - frequency) > 0.0001) return ESP_ERR_INVALID_ARG;
    memory_operation_t operation = {.action = MEMORY_DELETE, .frequency_x100 = frequency};
    return nvs_config_run_sync(memory_operation_on_worker, &operation);
}

esp_err_t voltage_tuning_memory_remove_target_locked(float frequency_mhz)
{
    memory_operation_t operation = {.action = MEMORY_DELETE, .frequency_x100 = (uint32_t)lroundf(frequency_mhz * 100)};
    esp_err_t err = memory_operation_locked(&operation);
    return err == ESP_ERR_NVS_NOT_FOUND ? ESP_OK : err;
}

esp_err_t voltage_tuning_memory_clear(void)
{
    memory_operation_t operation = {.action = MEMORY_CLEAR};
    return nvs_config_run_sync(memory_operation_on_worker, &operation);
}

esp_err_t voltage_tuning_clear_memory(void)
{
    VCORE_control_lock();
    s_reset_blocked = true;
    voltage_tuning_invalidate();
    nvs_config_voltage_target_lock();
    esp_err_t err = erase_memory();
    nvs_config_voltage_target_unlock();
    VCORE_control_unlock();
    return err;
}

esp_err_t voltage_tuning_forget_memory(void)
{
    VCORE_control_lock();
    nvs_config_voltage_target_lock();
    esp_err_t err = erase_memory();
    nvs_config_voltage_target_unlock();
    if (err == ESP_OK) {
        // Cancel the old writer without turning off hardware or blocking the resident task.
        __atomic_add_fetch(&s_generation, 1, __ATOMIC_ACQ_REL);
        __atomic_store_n(&s_ready_generation, 0, __ATOMIC_RELEASE);
    }
    VCORE_control_unlock();
    return err;
}

static bool operating(const GlobalState *state)
{
    return __atomic_load_n(&s_hardware_ready, __ATOMIC_ACQUIRE) &&
        state->ASIC_initalized && !state->POWER_MANAGEMENT_MODULE.disabled &&
        !state->SYSTEM_MODULE.sleep_mode_active && !state->SELF_TEST_MODULE.is_pt &&
        !(state->SELF_TEST_MODULE.is_active && state->SELF_TEST_MODULE.is_finished) &&
        !s_reset_blocked && !voltage_tuning_failure();
}

static bool same_settings(const VoltageTuningConfig *config, const tuning_session_t *session)
{
    return config->revision == session->revision && config->enabled == session->enabled &&
        config->tune == session->tune && config->frequency == session->frequency &&
        config->target == session->ceiling && (!config->tune || config->floor == session->search.floor);
}

static bool same_session(GlobalState *state, const tuning_session_t *session)
{
    const VoltageTuningConfig config = voltage_tuning_config_active(state);
    return operating(state) && session->generation == generation() &&
        session->mode == operating_mode(state) && same_settings(&config, session) &&
        config.frequency == state->POWER_MANAGEMENT_MODULE.frequency_value;
}

unsigned voltage_tuning_get_stage(const GlobalState *state)
{
    if (!state) return 0;
    float frequency;
    uint16_t ceiling;
    // QUICK remains visible during its own RESET/recovery before the step returns.
    if (voltage_tuning_get_screening(state, &frequency, &ceiling)) return 1;
    if (!voltage_tuning_is_enabled(state) || !voltage_tuning_supported(state) || !operating(state)) return 0;
    uint32_t gen = generation();
    if (__atomic_load_n(&s_stage_generation, __ATOMIC_ACQUIRE) != gen) return 0;
    uint32_t context = __atomic_load_n(&s_stage_context, __ATOMIC_RELAXED);
    POWER_MANAGEMENT_get_active_settings(state, &frequency, &ceiling);
    uint32_t expected = (uint32_t)lroundf(frequency * 100) << 4 | operating_mode(state) << 2;
    unsigned stage = context & 3U;
    if ((context & ~3U) != expected || frequency != state->POWER_MANAGEMENT_MODULE.frequency_value ||
        generation() != gen || __atomic_load_n(&s_stage_generation, __ATOMIC_ACQUIRE) != gen) return 0;
    return stage >= 2 ? stage : 0;
}

static void fail(const char *reason)
{
    ESP_LOGE(TAG, "%s", reason);
    __atomic_store_n(&s_failure, reason, __ATOMIC_RELEASE);
    __atomic_store_n(&s_ready_generation, 0, __ATOMIC_RELEASE);
}

static void release_points(tuning_session_t *session)
{
    heap_caps_free(session->points);
    session->points = NULL;
    session->point_count = session->point_capacity = 0;
}

static void reset_statistics(tuning_session_t *session)
{
    session->window_open = session->stream_valid = false;
    session->quick_extended = false;
    session->count = session->monitor_windows = 0;
    session->monitor_sum = 0;
    session->max_gap_ms = 0;
}

static void reset_gain_comparison(tuning_session_t *session)
{
    session->gain_valid = false;
    session->gain_error_percent = NAN;
    session->monitor_phase = MONITOR_IDLE;
    session->monitor_return_voltage = 0;
    session->no_gain_points = 0;
}

static void discard_samples(tuning_session_t *session)
{
    reset_statistics(session);
    // Missing data is not evidence of an unproductive voltage increase.
    reset_gain_comparison(session);
}

static void discard_window(tuning_session_t *session, const char *reason,
                           const HashrateTuningSample *sample, uint32_t age)
{
    if (session->window_open || session->monitor_windows) {
        ESP_LOGW(TAG, "Discard tuning window: reason=%s stage=%d voltage=%u window_ms=%lu monitor_windows=%u "
                 "sample_seq=%lu window_seq=%lu epoch=%lu window_epoch=%lu start_ms=%lu time_ms=%lu "
                 "window_end_ms=%lu age_ms=%lu poll_ms=%lu",
                 reason, session->stage, session->search.voltage,
                 (unsigned long)(session->window_open ? session->window_end_ms - session->window_ms : 0),
                 session->monitor_windows, (unsigned long)sample->sequence, (unsigned long)session->sequence,
                 (unsigned long)sample->epoch, (unsigned long)session->window_epoch,
                 (unsigned long)sample->start_ms, (unsigned long)sample->time_ms,
                 (unsigned long)session->window_end_ms, (unsigned long)age, (unsigned long)sample->poll_ms);
    }
    bool partial = session->window_open;
    bool extended = session->quick_extended;
    discard_samples(session);
    session->quick_extended = extended;
    if (partial && session->stage != TUNING_MONITOR) session->retry_pending = true;
}

static bool has_gain(const tuning_session_t *session, float rate, double standard)
{
    return ((double)rate - session->gain_point.hashrate) * 100 >= standard * TUNING_GAIN_PERCENT;
}

static void record_gain(tuning_session_t *session, float rate, double standard)
{
    if (!session->gain_valid || has_gain(session, rate, standard)) {
        session->gain_point = (tuning_point_t){session->search.voltage, rate};
        session->gain_error_percent = session->last_error_percent;
        session->gain_valid = true;
        session->no_gain_points = 0;
    } else if (session->search.voltage > session->gain_point.voltage) {
        ++session->no_gain_points;
    }
}

static uint32_t settle_ms(const tuning_session_t *session)
{
    if (session->stage == TUNING_QUICK) return session->quick_settle_ms;
    if (session->stage == TUNING_EVALUATE)
        return session->evaluation_confirming ? 0 :
            session->mode ? TUNING_EVAL_AGING_SETTLE_MS : TUNING_EVAL_NORMAL_SETTLE_MS;
    return TUNING_MONITOR_SETTLE_MS;
}

static double standard_hashrate(const GlobalState *state, const tuning_session_t *session)
{
    return (double)session->frequency * state->DEVICE_CONFIG.family.asic.small_core_count *
        state->DEVICE_CONFIG.family.asic_count / 1000.0;
}

typedef struct {
    GlobalState *state;
    tuning_session_t *session;
    bool overridden;
} tuning_recovery_context_t;

static bool refresh_recovery_target(void *context, AsicTuningTarget *target, bool restoring)
{
    tuning_recovery_context_t *recovery = context;
    GlobalState *state = recovery->state;
    tuning_session_t *session = recovery->session;
    if (!operating(state) || session->generation != generation() || session->mode != operating_mode(state)) return false;

    const VoltageTuningConfig config = voltage_tuning_config_active(state);
    if (recovery->overridden || !same_settings(&config, session)) {
        session->restart_pending = true;
        if (!restoring) return false;
        recovery->overridden = true;
        target->voltage_mv = target->ceiling_mv = config.target;
        target->frequency = config.frequency;
        target->revision = config.revision;
    }
    return true;
}

static void publish_screening_point(const tuning_session_t *session)
{
    __atomic_store_n(&s_screening_generation, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&s_screening_context,
        (uint32_t)lroundf(session->frequency * 100) << 2 | session->mode, __ATOMIC_RELAXED);
    __atomic_store_n(&s_screening_point,
        (uint32_t)session->ceiling << 16 | session->search.voltage, __ATOMIC_RELAXED);
    __atomic_store_n(&s_screening_generation, session->generation, __ATOMIC_RELEASE);
}

static uint16_t recovery_next_voltage(void *context)
{
    tuning_recovery_context_t *recovery = context;
    tuning_session_t *session = recovery->session;
    if (recovery->overridden) return 0;
    if (!session->search.good) return 0;

    uint16_t failed = session->search.voltage;
    if (session->quick_verifying) {
        if (!session->search.upward || failed == session->ceiling) return 0;
        session->search.voltage = session->ceiling;
    } else {
        voltage_search_result(&session->search, false);
    }
    if (session->search.phase == VT_DONE) {
        session->quick_verifying = true;
        session->quick_save_memory = true;
    }
    publish_screening_point(session);
    ESP_LOGW(TAG, "Screen search %u mV: pass=0 reason=chip_not_detected next=%u mV",
             failed, session->search.voltage);
    return session->search.voltage;
}

static bool apply_voltage(GlobalState *state, tuning_session_t *session, uint32_t now)
{
    if (!same_session(state, session)) return false;
    bool recover = session->stage == TUNING_QUICK && session->enabled && voltage_tuning_supported(state);
    if (recover) {
        // Keep the current target visible while ASIC recovery temporarily stops sampling.
        publish_screening_point(session);
        tuning_recovery_context_t context = {.state = state, .session = session};
        AsicTuningTarget target = {.voltage_mv = session->search.voltage, .ceiling_mv = session->ceiling,
                                   .frequency = session->frequency, .written_mv = session->written_voltage,
                                   .revision = session->revision};
        esp_err_t err = asic_reconfigure_for_tuning(state, &target, refresh_recovery_target,
                                                  recovery_next_voltage, &context);
        if (session->mode && target.written_mv != session->written_voltage) {
            session->applied_voltage = target.written_mv;
            publish_aging_status(session);
        }
        session->written_voltage = target.written_mv;
        if (err != ESP_OK) {
            __atomic_store_n(&s_screening_generation, 0, __ATOMIC_RELEASE);
            // No voltage/RESET was written while draining. Retry entry next tick;
            // an old pool submission still in flight is not an ASIC hardware failure.
            if (err == ESP_ERR_NOT_FINISHED) { session->active = false; return false; }
            if (err != ESP_ERR_INVALID_STATE) fail("voltage_tuning=asic_recovery_failed");
            return false;
        }
        if (context.overridden || !same_session(state, session)) {
            __atomic_store_n(&s_screening_generation, 0, __ATOMIC_RELEASE);
            return false;
        }
        session->search.voltage = target.written_mv;
        publish_screening_point(session);
        HashrateTuningSample sample = {0};
        (void)hashrate_monitor_tuning_sample(&sample);
        session->sequence = sample.sequence;
        session->window_epoch = sample.epoch;
    } else {
        nvs_config_voltage_target_lock();
        if (!same_session(state, session)) {
            nvs_config_voltage_target_unlock();
            return false;
        }
        const float voltage = session->search.voltage / 1000.0f;
        bool written = VCORE_set_voltage(state, voltage) == ESP_OK &&
            (!voltage_tuning_supported(state) || TPS546_verify_vout_command(voltage));
        nvs_config_voltage_target_unlock();
        if (!written) {
            fail("voltage_tuning=vcore_write_failed");
            return false;
        }
        session->written_voltage = session->search.voltage;
    }
    if (session->mode && session->stage != TUNING_FIXED) {
        session->applied_voltage = session->search.voltage;
        publish_aging_status(session);
    }
    if (!recover) __atomic_store_n(&s_screening_generation, 0, __ATOMIC_RELEASE);
    reset_statistics(session);
    now = (uint32_t)(esp_timer_get_time() / 1000);
    session->changed_ms = session->last_sample_ms = now;
    session->sample_retries = 0;
    session->retry_pending = false;
    session->evaluation_confirming = false;
    session->quick_settle_ms = recover ? TUNING_QUICK_SETTLE_MS : 0;
    session->quick_warming = false;
    session->diag_mixed = true;
    ESP_LOGI(TAG, "Frequency %.2f MHz voltage %u mV stage=%d search=%d direction=%s floor=%u mV",
             session->frequency, session->search.voltage, session->stage, session->search.phase,
             session->search.upward ? "up" : "down", session->search.floor);
    return true;
}

static void mark_ready(GlobalState *state, const tuning_session_t *session)
{
    if (session->enabled && !voltage_tuning_ready(state)) hashrate_monitor_reset_averages();
    __atomic_store_n(&s_ready_generation, session->generation, __ATOMIC_RELEASE);
}

static void fallback_to_config(GlobalState *state, tuning_session_t *session, uint32_t now)
{
    session->search.voltage = session->ceiling;
    if (!apply_voltage(state, session, now)) return;
    session->stage = TUNING_FIXED;
    release_points(session);
    mark_ready(state, session);
    ESP_LOGW(TAG, "No usable tuning data; continue at configured %u mV (not saved)", session->ceiling);
}

static bool fallback_if_point_timed_out(GlobalState *state, tuning_session_t *session,
                                       uint32_t now, uint32_t duration_ms)
{
    uint32_t elapsed = now - session->changed_ms;
    uint32_t limit = settle_ms(session) + duration_ms * (1 + session->sample_retries) + TUNING_SAMPLE_TIMEOUT_MS;
    if (elapsed < limit) return false;
    // Only recovered, recent data earns a second full window. Empty streams do
    // not renew their deadline; repeated resets cannot renew it more than once.
    if (!session->sample_retries && session->window_open && elapsed < limit + duration_ms &&
        (uint32_t)((uint32_t)(esp_timer_get_time() / 1000) - session->last_sample_ms) <= TUNING_SAMPLE_TIMEOUT_MS) {
        // The current cumulative baseline is still trustworthy. Keep its work
        // when granting bounded catch-up time, rather than discarding it again.
        session->sample_retries = 1;
        session->retry_pending = false;
        ESP_LOGW(TAG, "Retry tuning point: stage=%d voltage=%u; one extra window=%lu ms",
                 session->stage, session->search.voltage, (unsigned long)duration_ms);
        return false;
    }
    ESP_LOGW(TAG, "Point sampling timeout: stage=%d target_mv=%u elapsed_ms=%lu limit_ms=%lu",
             session->stage, session->search.voltage, (unsigned long)elapsed, (unsigned long)limit);
    fallback_to_config(state, session, now);
    return true;
}

static void begin_evaluation(GlobalState *state, tuning_session_t *session, uint32_t now)
{
    if (session->mode) session->screening_voltage = session->search.voltage;
    double standard = standard_hashrate(state, session);
    if (!isfinite(standard) || standard <= 0) { fallback_to_config(state, session, now); return; }
    release_points(session);
    session->point_capacity = ((unsigned)session->ceiling - session->search.voltage + 4) / 5 + 1;
    // The stack stays internal for NVS. Runtime evaluation data may use PSRAM.
    session->points = heap_caps_calloc(session->point_capacity, sizeof(*session->points),
                                      MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!session->points) {
        ESP_LOGW(TAG, "Evaluation table allocation failed");
        fallback_to_config(state, session, now);
        return;
    }
    uint16_t minimum = session->mode ? VOLTAGE_TUNING_EVAL_AGING_MIN_S : VOLTAGE_TUNING_EVAL_NORMAL_MIN_S;
    uint16_t seconds = voltage_tuning_config_active(state).evaluation_s;
    if (seconds < minimum || seconds > VOLTAGE_TUNING_EVAL_MAX_S) {
        seconds = minimum;
    }
    // Keep the duration fixed through evaluation, including a same-voltage repeat.
    session->evaluation_window_ms = seconds * 1000U;
    session->stage = TUNING_EVALUATE;
    session->evaluation_confirming = false;
    session->gain_ceiling = session->ceiling;
    reset_gain_comparison(session);
    reset_statistics(session);
    session->changed_ms = session->last_sample_ms = now;
    session->sample_retries = 0;
    session->retry_pending = false;
    ESP_LOGI(TAG, "Evaluation starts: mode=%u settle_ms=%lu window_ms=%lu start_mv=%u target=%u%%",
             session->mode, (unsigned long)settle_ms(session),
             (unsigned long)session->evaluation_window_ms,
             session->search.voltage, TUNING_EVAL_PERCENT);
}

static void finish_quick(GlobalState *state, tuning_session_t *session, uint32_t now, bool save)
{
    nvs_config_voltage_target_lock();
    const bool current = same_session(state, session);
    if (current && save) save_memory(session);
    nvs_config_voltage_target_unlock();
    if (!current) return;
    mark_ready(state, session);
    now = (uint32_t)(esp_timer_get_time() / 1000);
    begin_evaluation(state, session, now);
}

// A paired cumulative endpoint can recover skipped polling/consumer samples.
// Only true counter discontinuities invalidate the window and monitoring batch.
static bool collect_window(GlobalState *state, tuning_session_t *session, uint32_t now,
                           uint32_t duration_ms, float *rate)
{
    uint32_t stable = settle_ms(session);
    if ((uint32_t)(now - session->changed_ms) < stable) return false;
    bool quick = session->stage == TUNING_QUICK;
    uint32_t poll_ms = quick ? HASHRATE_MONITOR_QUICK_POLL_MS : HASHRATE_MONITOR_POLL_RATE_MS;
    HashrateTuningSample sample = {0};
    bool valid = hashrate_monitor_tuning_sample(&sample);
    // Read time after copying: the producer may publish after the caller's now.
    uint32_t age = valid ? (uint32_t)(esp_timer_get_time() / 1000) - sample.time_ms : UINT32_MAX;
    if (session->stream_valid && sample.epoch != session->window_epoch)
        discard_window(session, "epoch_changed", &sample, age);
    if (!valid || age > (quick ? 2000U : 10000U)) return false;
    if (sample.poll_ms != poll_ms) {
        discard_window(session, "poll_changed", &sample, age);
        return false;
    }
    if (sample.sequence == session->sequence && sample.epoch == session->window_epoch) return false;
    uint32_t slop = quick ? 100U : 500U;
    if ((uint32_t)(sample.time_ms - sample.error_time_ms + slop) > 2 * slop) return false;
    if ((int32_t)(sample.time_ms - session->changed_ms) < (int32_t)stable ||
        (int32_t)(sample.error_time_ms - session->changed_ms) < (int32_t)stable) return false;
    if (session->window_open && ((int32_t)(sample.time_ms - session->window_end_ms) <= 0 ||
        (int32_t)(sample.error_time_ms - session->window_error_end_ms) <= 0)) return false;
    if (!quick && abs(VCORE_get_voltage_mv(state) - session->search.voltage) > 30) {
        fail("voltage_tuning=vout_feedback_invalid");
        return false;
    }
    if (session->retry_pending) {
        if (!session->sample_retries) {
            session->sample_retries = 1;
            ESP_LOGW(TAG, "Retry tuning point: stage=%d voltage=%u; counters recovered, retry=1/1",
                     session->stage, session->search.voltage);
        }
        session->retry_pending = false;
    }
    session->sequence = sample.sequence;
    session->window_epoch = sample.epoch;
    session->last_sample_ms = sample.time_ms;
    session->stream_valid = true;
    if (!session->window_open) {
        session->window_open = true;
        // Reuse a trustworthy first interval to preserve normal completion time.
        // After a missed read or settling boundary, start at the current endpoints.
        bool interval = sample.error_valid &&
            (int32_t)(sample.start_ms - session->changed_ms) >= (int32_t)stable &&
            (int32_t)(sample.error_start_ms - session->changed_ms) >= (int32_t)stable &&
            (uint32_t)(sample.start_ms - sample.error_start_ms + slop) <= 2 * slop &&
            sample.time_ms - sample.start_ms >= (quick ? 250U : 1000U) &&
            sample.error_time_ms - sample.error_start_ms >= (quick ? 250U : 1000U);
        session->window_ms = interval ? sample.start_ms : sample.time_ms;
        session->window_counter = sample.counter - (interval ? sample.delta : 0);
        session->window_error_ms = interval ? sample.error_start_ms : sample.error_time_ms;
        session->window_error_counter = sample.error_counter - (interval ? sample.error_delta : 0);
        session->max_gap_ms = 0;
        session->window_end_ms = session->window_ms;
    }
    uint32_t gap = sample.time_ms - session->window_end_ms;
    if (gap > session->max_gap_ms) session->max_gap_ms = gap;
    session->window_end_ms = sample.time_ms;
    session->window_error_end_ms = sample.error_time_ms;
    if (gap) session->count++;
    uint32_t elapsed = sample.time_ms - session->window_ms;
    uint32_t error_elapsed = sample.error_time_ms - session->window_error_ms;
    if (!elapsed || !error_elapsed) return false;
    uint32_t work = sample.counter - session->window_counter;
    uint32_t errors = sample.error_counter - session->window_error_counter;
    *rate = hashCounterToGhs(elapsed, work);
    float error_rate = hashCounterToGhs(error_elapsed, errors);
    float maximum = session->frequency * state->DEVICE_CONFIG.family.asic.small_core_count / 1000.0f * 3;
    if (!isfinite(*rate) || *rate < 0 || *rate > maximum ||
        !isfinite(error_rate) || error_rate < 0) {
        discard_window(session, "counter_invalid", &sample, age);
        return false;
    }
    if (quick) duration_ms = quick_window_ms(session);
    if (elapsed < duration_ms || error_elapsed < duration_ms) return false;
    session->last_rate = *rate;
    session->last_error_percent = work > 0
        ? (float)((double)errors * elapsed * 100.0 / ((double)work * error_elapsed)) : NAN;
    return true;
}

static bool collect_point_window(GlobalState *state, tuning_session_t *session, uint32_t now,
                                 uint32_t duration_ms, float *rate)
{
    // Only a pending counter recovery needs sampling before its first deadline:
    // the fresh pair may activate the one retry. Keep other timeout paths intact.
    bool recovery_first = session->retry_pending && !session->sample_retries;
    if (!recovery_first && fallback_if_point_timed_out(state, session, now, duration_ms)) return false;
    bool complete = collect_window(state, session, now, duration_ms, rate);
    if (voltage_tuning_failure() ||
        (recovery_first && fallback_if_point_timed_out(state, session, now, duration_ms))) return false;
    return complete;
}

static void close_window(tuning_session_t *session)
{
    session->window_open = false;
    session->count = 0;
}

static bool retry_invalid_error_window(GlobalState *state, tuning_session_t *session, uint32_t now)
{
    if (point_error_valid(session->last_error_percent)) return false;
    // A genuine zero-work screening point still follows the voltage search.
    if (session->stage == TUNING_QUICK && session->last_rate == 0) return false;
    if (session->sample_retries) {
        fallback_to_config(state, session, now);
    } else {
        close_window(session);
        session->sample_retries = 1;
        ESP_LOGW(TAG, "Invalid point error data: stage=%d voltage=%u mV error=%.3f%%; resample at same voltage (1/1)",
                 session->stage, session->search.voltage, session->last_error_percent);
    }
    return true;
}

static void begin_quick_confirmation(GlobalState *state, tuning_session_t *session,
                                     uint32_t now, uint16_t previous, bool save)
{
    session->quick_verifying = true;
    session->quick_save_memory = save;
    if (session->search.voltage != previous) {
        if (!apply_voltage(state, session, now)) return;
    } else {
        // New, independent window at an already settled point. No voltage write or RESET.
        reset_statistics(session);
        session->changed_ms = session->last_sample_ms = now;
        session->sample_retries = 0;
        session->retry_pending = false;
        session->quick_settle_ms = 0;
    }
    ESP_LOGI(TAG, "Screen confirmation starts: %u mV window=%lu ms",
             session->search.voltage, (unsigned long)TUNING_QUICK_CONFIRM_MS);
}

static void quick_step(GlobalState *state, tuning_session_t *session, uint32_t now, const VoltageTuningConfig *config)
{
    if (session->quick_warming) {
        const uint32_t deadline_ms = session->quick_settle_ms;
        float temperature = NAN;
        if (session->mode != VT_CONFIG_FT2 && (uint32_t)(now - session->changed_ms) < deadline_ms) {
            if (ASIC_io_allowed()) temperature = asic_read_valid_temperature(state);
            now = (uint32_t)(esp_timer_get_time() / 1000);
        }
        const uint32_t age_ms = now - session->changed_ms;
        const bool use_configured_pid = session->mode == VT_CONFIG_FT && !config->use_default_fan &&
                                        nvs_config_get_bool(NVS_CONFIG_AUTO_FAN_SPEED);
        const uint16_t target_temp_c = use_configured_pid ? nvs_config_get_u16(NVS_CONFIG_TEMP_TARGET)
                                                          : config->target_temp_c;
        // End warmup one degree below the effective PID target, or the tuning target in manual mode.
        const bool warm = isfinite(temperature) && temperature >= target_temp_c - 1.0f;
        if (age_ms < deadline_ms && !warm) return;

        // Anchor both counters after this point's warmup, including on early exit.
        if (age_ms < deadline_ms) session->quick_settle_ms = age_ms;
        session->quick_warming = false;
        ESP_LOGI(TAG, "Screen warmup ended: %u mV elapsed=%lu ms reason=%s",
                 session->search.voltage, (unsigned long)session->quick_settle_ms,
                 age_ms < deadline_ms ? "temperature" : "duration");
    }
    float rate;
    if (!collect_point_window(state, session, now, quick_window_ms(session), &rate)) {
        if (!voltage_tuning_failure() &&
            (uint32_t)((uint32_t)(esp_timer_get_time() / 1000) - session->last_sample_ms) >
                settle_ms(session) + TUNING_SAMPLE_TIMEOUT_MS)
            fallback_to_config(state, session, now);
        return;
    }
    if (retry_invalid_error_window(state, session, now)) return;
    double standard = standard_hashrate(state, session);
    if (!session->quick_verifying && !session->quick_extended &&
        quick_is_borderline(rate, standard)) {
        // Keep the first 15 seconds' counters, elapsed time and error work.
        session->quick_extended = true;
        ESP_LOGI(TAG, "Screen borderline %u mV: %.2f Gh/s; extend the same window to 30s",
                 session->search.voltage, rate);
        return;
    }
    close_window(session);
    bool pass = screening_passes(rate, standard, session->last_error_percent);
    const char *result = !pass ? "fail" :
        (double)rate * 100 >= standard * TUNING_SCREEN_NORMAL_PERCENT ? "normal" : "relaxed";
    ESP_LOGI(TAG, "Screen %s %u mV: %.2f Gh/s baseline=%.2f target85=%.2f target90=%.2f pass=%d error=%.3f%% result=%s",
             session->quick_verifying ? "confirm" : "search", session->search.voltage,
             rate, session->baseline, standard * TUNING_SCREEN_PERCENT / 100,
             standard * TUNING_SCREEN_NORMAL_PERCENT / 100,
             pass, session->last_error_percent, result);
    if (session->quick_verifying) {
        if (pass) finish_quick(state, session, now, session->quick_save_memory);
        else if (session->search.voltage < session->ceiling) {
            session->search.voltage = voltage_search_raise(session->search.voltage, 5, session->ceiling);
            (void)apply_voltage(state, session, now);
        } else fallback_to_config(state, session, now);
        return;
    }
    if (session->search.phase == VT_BASE) {
        session->baseline = rate;
        session->baseline_ceiling = session->search.voltage;
    }
    if (session->baseline <= 0) { fallback_to_config(state, session, now); return; }
    if (session->resume_voltage) {
        if (!pass) { fallback_to_config(state, session, now); return; }
        // New ceiling: remeasure Hbase, then use the remembered screening voltage without resaving it.
        uint16_t previous = session->search.voltage;
        session->search.voltage = session->resume_voltage;
        session->resume_voltage = 0;
        begin_quick_confirmation(state, session, now, previous, false);
        return;
    }
    uint16_t previous = session->search.voltage;
    voltage_search_result(&session->search, pass);
    if (session->search.phase == VT_FAILED) { fallback_to_config(state, session, now); return; }
    if (session->search.phase == VT_DONE) {
        begin_quick_confirmation(state, session, now, previous, true);
    } else if (session->search.voltage != previous) {
        (void)apply_voltage(state, session, now);
    } else {
        reset_statistics(session);
        session->changed_ms = session->last_sample_ms = now;
        session->sample_retries = 0;
        session->retry_pending = false;
        session->quick_settle_ms = 0;
    }
}

static void finish_evaluation(GlobalState *state, tuning_session_t *session, uint32_t now, const char *reason)
{
    double standard = standard_hashrate(state, session);
    unsigned target = TUNING_EVAL_PERCENT;
    if (!session->gain_valid) { fallback_to_config(state, session, now); return; }
    uint16_t selected = session->gain_point.voltage;
    uint16_t previous = session->search.voltage;
    // Monitoring may investigate beyond the evaluation's local plateau.
    session->gain_ceiling = session->ceiling;
    session->search.voltage = selected;
    session->evaluation_confirming = false;
    session->stage = TUNING_MONITOR;
    if (previous != selected) {
        if (!apply_voltage(state, session, now)) return;
    } else {
        reset_statistics(session);
        session->changed_ms = session->last_sample_ms = now;
        session->sample_retries = 0;
        session->retry_pending = false;
    }
    ESP_LOGI(TAG, "Evaluation selected %u mV: rate=%.2f Gh/s target%u=%.2f pass=%d error=%.3f%% points=%u "
             "no_gain=%u runtime_ceiling=%u mV reason=%s (runtime only)",
             selected, session->gain_point.hashrate, target, standard * target / 100,
             evaluation_passes(session->gain_point.hashrate, standard),
             session->gain_error_percent, session->point_count, session->no_gain_points, session->gain_ceiling, reason);
    reset_gain_comparison(session);
}

static void evaluation_step(GlobalState *state, tuning_session_t *session, uint32_t now)
{
    float rate;
    uint32_t duration = session->evaluation_window_ms;
    if (!collect_point_window(state, session, now, duration, &rate)) {
        if (!voltage_tuning_failure() &&
            (uint32_t)((uint32_t)(esp_timer_get_time() / 1000) - session->last_sample_ms) >
                settle_ms(session) + TUNING_SAMPLE_TIMEOUT_MS)
            fallback_to_config(state, session, now);
        return;
    }
    if (retry_invalid_error_window(state, session, now)) return;
    close_window(session);
    double standard = standard_hashrate(state, session);
    unsigned target = TUNING_EVAL_PERCENT;
    bool pass = evaluation_passes(rate, standard);
    if (!session->evaluation_confirming) {
        if (session->point_count >= session->point_capacity) { fallback_to_config(state, session, now); return; }
        session->points[session->point_count++] = (tuning_point_t){session->search.voltage, rate};
        record_gain(session, rate, standard);
    } else if (!session->gain_valid) {
        // A real counter reset discarded the old comparison. Re-anchor from
        // recovered data without counting this observation as another candidate.
        record_gain(session, rate, standard);
    }
    if (evaluation_needs_confirmation(session, rate, standard)) {
        ESP_LOGI(TAG, "Evaluate %u mV: %.2f Gh/s target%u=%.2f pass=0 error=%.3f%% "
                 "points=%u no_gain=%u/%u observation=1; repeat same voltage once for %lu ms",
                 session->search.voltage, rate, target, standard * target / 100,
                 session->last_error_percent, session->point_count, session->no_gain_points,
                 TUNING_NO_GAIN_POINTS, (unsigned long)duration);
        // A second independent observation at this settled voltage. It is not
        // another voltage candidate or the recovery budget for missing samples.
        session->evaluation_confirming = true;
        reset_statistics(session);
        session->changed_ms = session->last_sample_ms = (uint32_t)(esp_timer_get_time() / 1000);
        session->sample_retries = 0;
        session->retry_pending = false;
        return;
    }
    if (pass) {
        // A qualifying point wins even if its incremental gain is below the gain threshold.
        session->gain_point = (tuning_point_t){session->search.voltage, rate};
        session->gain_error_percent = session->last_error_percent;
        session->no_gain_points = 0;
    }
    ESP_LOGI(TAG, "Evaluate %u mV: %.2f Gh/s target%u=%.2f pass=%d gain_at=%u mV "
             "no_gain=%u/%u points=%u error=%.3f%% observation=%u",
             session->search.voltage, rate, target, standard * target / 100, pass,
             session->gain_point.voltage, session->no_gain_points, TUNING_NO_GAIN_POINTS, session->point_count,
             session->last_error_percent, session->evaluation_confirming ? 2U : 1U);
    if (pass || session->search.voltage == session->ceiling || session->no_gain_points >= TUNING_NO_GAIN_POINTS) {
        finish_evaluation(state, session, now, pass ? "qualified" :
                          session->search.voltage == session->ceiling ? "ceiling" : "no_gain");
    } else {
        session->search.voltage = voltage_search_raise(session->search.voltage, 5, session->ceiling);
        (void)apply_voltage(state, session, now);
    }
}

static void finish_monitor_probe(tuning_session_t *session)
{
    if (session->search.voltage > session->gain_point.voltage) {
        session->gain_ceiling = session->gain_point.voltage;
        session->search.voltage = session->gain_point.voltage;
        ESP_LOGI(TAG, "Monitor no gain at ceiling: rollback to %u mV; higher voltages suspended for this configuration",
                 session->search.voltage);
    }
    reset_gain_comparison(session);
}

static void monitor_step(GlobalState *state, tuning_session_t *session, uint32_t now)
{
    float rate;
    if (!collect_window(state, session, now, TUNING_MONITOR_WINDOW_MS, &rate)) return;
    close_window(session);
    ESP_LOGI(TAG, "Monitor window %u mV: %.2f Gh/s error=%.3f%%",
             session->search.voltage, rate, session->last_error_percent);
    session->monitor_sum += rate;
    if (++session->monitor_windows < 3) return;
    double mean = session->monitor_sum / 3;
    double standard = standard_hashrate(state, session);
    uint16_t previous = session->search.voltage;
    if (session->monitor_phase == MONITOR_CEILING) {
        // This is a ceiling probe, not a new low-voltage baseline. Resolve it
        // before the normal 90% hold condition, and keep the original anchor.
        if (has_gain(session, (float)mean, standard)) {
            session->search.voltage = session->monitor_return_voltage;
            session->monitor_return_voltage = 0;
            session->monitor_phase = MONITOR_RESUME;
            session->no_gain_points = 0;
            ESP_LOGI(TAG, "Monitor gain at ceiling: return to %u mV, then resume 5 mV steps",
                     session->search.voltage);
        } else {
            finish_monitor_probe(session);
        }
    } else if (mean * 100 >= standard * 90) {
        reset_gain_comparison(session);
    } else {
        // A fresh low-rate batch starts a new comparison at the present voltage,
        // rather than comparing current conditions with an old evaluation rate.
        bool resuming = session->monitor_phase == MONITOR_RESUME;
        if (session->monitor_phase == MONITOR_IDLE) reset_gain_comparison(session);
        record_gain(session, (float)mean, standard);
        if (resuming) {
            // Re-measuring the pre-jump voltage is not another raised candidate.
            session->monitor_phase = MONITOR_STEP;
            session->no_gain_points = 0;
        }
        if (session->monitor_phase != MONITOR_IDLE && previous == session->gain_ceiling) {
            finish_monitor_probe(session);
        } else if (session->no_gain_points >= TUNING_NO_GAIN_POINTS) {
            session->monitor_return_voltage = previous;
            session->monitor_phase = MONITOR_CEILING;
            session->search.voltage = session->ceiling;
            ESP_LOGI(TAG, "Monitor three points without gain: probe configured ceiling %u mV from %u mV",
                     session->ceiling, previous);
        } else if (previous < session->gain_ceiling) {
            session->monitor_phase = MONITOR_STEP;
            session->search.voltage = voltage_search_raise(previous, 5, session->gain_ceiling);
        }
    }
    ESP_LOGI(TAG, "Monitor 30min: mean=%.2f standard=%.2f voltage=%u -> %u mV "
             "no_gain=%u/%u runtime_ceiling=%u mV phase=%d (runtime only)",
             mean, standard, previous, session->search.voltage,
             session->no_gain_points, TUNING_NO_GAIN_POINTS, session->gain_ceiling, session->monitor_phase);
    reset_statistics(session);
    if (previous != session->search.voltage) (void)apply_voltage(state, session, now);
}

static void tuning_diagnostics(const GlobalState *state, tuning_session_t *session, uint32_t now)
{
    uint32_t elapsed = now - session->diag_ms;
    if (elapsed < TUNING_DIAG_INTERVAL_MS) return;
    HashrateTuningSample sample = {0};
    bool valid = hashrate_monitor_tuning_sample(&sample);
    uint32_t age = valid ? (uint32_t)(esp_timer_get_time() / 1000) - sample.time_ms : UINT32_MAX;
    bool fresh = valid && age <= (sample.poll_ms == HASHRATE_MONITOR_QUICK_POLL_MS ? 2000U : 10000U);
    static const char *const stages[] = {"screen", "evaluate", "monitor", "fixed"};
    uint32_t stable = settle_ms(session), since_change = now - session->changed_ms;
    uint32_t window = session->window_open ? session->window_end_ms - session->window_ms : 0;
    uint32_t duration = session->stage == TUNING_QUICK ? quick_window_ms(session) :
        session->stage == TUNING_EVALUATE ? session->evaluation_window_ms :
        3 * TUNING_MONITOR_WINDOW_MS;
    if (session->stage == TUNING_MONITOR) window += session->monitor_windows * TUNING_MONITOR_WINDOW_MS;
    ESP_LOGI(TAG, "[5s] stage=%s freq=%.2fMHz set=%umV actual=%dmV max=%umV "
             "rate=%.2fG base=%.2fG window=%lu/%lums wait=%lums samples=%u gap_ms=%lu retry=%u",
             stages[session->stage], session->frequency, session->search.voltage,
             state->POWER_MANAGEMENT_MODULE.core_voltage_mv, session->ceiling,
             fresh ? sample.hashrate : NAN,
             session->stage == TUNING_QUICK ? session->baseline : standard_hashrate(state, session),
             (unsigned long)window, (unsigned long)duration,
             (unsigned long)(since_change < stable ? stable - since_change : 0),
             session->count, (unsigned long)session->max_gap_ms, session->sample_retries);
    session->diag_ms = now;
}

static void tuning_step_internal(GlobalState *state, tuning_session_t *session, uint32_t now)
{
    if (!operating(state)) {
        __atomic_store_n(&s_screening_generation, 0, __ATOMIC_RELEASE);
        release_points(session); session->active = false; return;
    }
    const VoltageTuningConfig config = voltage_tuning_config_active(state);
    const bool enabled = config.enabled;
    const bool tune = config.tune;
    const uint8_t mode = operating_mode(state);
    const float frequency = config.frequency;
    const uint16_t ceiling = config.target;
    if (frequency != state->POWER_MANAGEMENT_MODULE.frequency_value) {
        release_points(session);
        session->active = false;
        __atomic_store_n(&s_ready_generation, 0, __ATOMIC_RELEASE);
        // Before upclocking, prepare configured voltage. Keep voltage until downclocking has finished.
        if (!voltage_tuning_frequency_ready(state, frequency)) {
            nvs_config_voltage_target_lock();
            const VoltageTuningConfig current = voltage_tuning_config_active(state);
            if (current.frequency != frequency || current.target != ceiling) {
                nvs_config_voltage_target_unlock();
                return;
            }
            const float voltage = ceiling / 1000.0f;
            const bool written = VCORE_set_voltage(state, voltage) == ESP_OK &&
                (!voltage_tuning_supported(state) || TPS546_verify_vout_command(voltage));
            nvs_config_voltage_target_unlock();
            if (!written) {
                fail("voltage_tuning=frequency_prepare_failed");
                return;
            }
            session->written_voltage = ceiling;
            s_prepared_frequency = frequency;
            s_prepared_ceiling = ceiling;
            s_prepared_generation = generation();
        }
        return;
    }
    // No transition is pending: a prepared but cancelled target cannot be reused later.
    voltage_tuning_voltage_changed();
    if (!session->active || session->restart_pending || !same_session(state, session)) {
        const uint16_t floor = config.floor;
        uint16_t applied_voltage = tune && session->mode == mode
            ? session->applied_voltage : 0;
        const bool settings_changed = session->active && session->mode == mode &&
            (session->revision != config.revision || session->frequency != frequency ||
             (session->tune && tune && (session->ceiling != ceiling || session->search.floor != floor)));
        const bool full_probe = settings_changed || session->restart_pending || generation() == s_frequency_generation;
        const uint16_t written_voltage = session->written_voltage;
        release_points(session);
        __atomic_store_n(&s_ready_generation, 0, __ATOMIC_RELEASE);
        *session = (tuning_session_t){.active = true, .enabled = enabled, .tune = tune, .mode = mode,
            .generation = generation(), .revision = config.revision, .frequency = frequency,
            .ceiling = ceiling, .baseline_ceiling = ceiling,
            .gain_ceiling = ceiling, .applied_voltage = applied_voltage, .written_voltage = written_voltage,
            .restart_pending = full_probe,
            .stage = tune ? TUNING_QUICK : TUNING_FIXED};
        if (enabled && !tune && voltage_tuning_supported(state)) {
            ESP_LOGW(TAG, "Unavailable tuning range %u..%u mV; use fixed target %u mV",
                     config.floor, config.ceiling, ceiling);
        }
        tuning_memory_t record = {0};
        // Every FT2 run probes from configured voltage, regardless of saved screening memory.
        uint16_t memory = tune && !full_probe && !config.force_screening && !config.reprobe_pending && mode != VT_CONFIG_FT2
            ? remembered_voltage(frequency, ceiling, &record) : 0;
        const uint16_t saved_floor = memory_floor(&record);
        if (memory < floor || (memory == saved_floor && floor < saved_floor)) memory = 0;
        bool baseline_matches = memory && record.ceiling == ceiling;
        if (baseline_matches) session->stage = TUNING_EVALUATE;
        session->baseline = baseline_matches ? record.baseline : 0;
        session->resume_voltage = baseline_matches ? 0 : memory;
        voltage_search_begin(&session->search, tune ? floor : ceiling, ceiling, baseline_matches ? memory : 0);
        session->search.upward = config.upward;
        HashrateTuningSample sample;
        if (hashrate_monitor_tuning_sample(&sample)) {
            session->sequence = sample.sequence;
            session->window_epoch = sample.epoch;
        }
        publish_aging_status(session);
        if (!apply_voltage(state, session, now)) {
            session->active = false;
            return;
        }
        // Consume the cold-boot wait once, even when the first session reuses memory or tuning is off.
        if (s_startup_warmup_generation && session->generation == s_startup_warmup_generation) {
            s_startup_warmup_generation = 0;
            if (session->stage == TUNING_QUICK) {
                session->quick_settle_ms = config.warmup_s * 1000U;
                session->quick_warming = session->quick_settle_ms > 0;
            }
        }
        session->restart_pending = false;
        if (session->generation == s_frequency_generation) s_frequency_generation = 0;
        session->diag_ms = session->changed_ms;
        session->work_ms = session->changed_ms;
        session->diag_work = nonce_work();
        session->diag_mixed = false;
        if (!tune || baseline_matches) {
            mark_ready(state, session);
            if (tune) begin_evaluation(state, session, (uint32_t)(esp_timer_get_time() / 1000));
            else ESP_LOGI(TAG, "Automatic tuning bypassed; using configured %u mV (enabled=%d)", ceiling, enabled);
        }
        return;
    }
    if (!tune || session->stage == TUNING_FIXED) return;
    // The normal sender may be blocked waiting for a pool notification. Screening
    // therefore keeps its own local load, using the existing startup-work sender.
    if (session->stage == TUNING_QUICK && !state->SELF_TEST_MODULE.is_offline &&
        now - session->work_ms >= (uint32_t)ASIC_get_asic_job_frequency_ms(state) && ASIC_io_allowed()) {
        if (asic_send_startup_work(state)) session->work_ms = now;
    }
    tuning_diagnostics(state, session, now);
    switch (session->stage) {
        case TUNING_QUICK: quick_step(state, session, now, &config); break;
        case TUNING_EVALUATE: evaluation_step(state, session, now); break;
        case TUNING_MONITOR: monitor_step(state, session, now); break;
        case TUNING_FIXED: break;
    }
}

static void tuning_step(GlobalState *state, tuning_session_t *session, uint32_t now)
{
    tuning_step_internal(state, session, now);
    publish_aging_status(session);
    __atomic_store_n(&s_stage_generation, 0, __ATOMIC_RELEASE);
    if (!session->active || !session->enabled || session->stage == TUNING_FIXED ||
        !voltage_tuning_supported(state) || !same_session(state, session)) return;
    uint32_t context = (uint32_t)lroundf(session->frequency * 100) << 4 |
                       session->mode << 2 | ((unsigned)session->stage + 1);
    __atomic_store_n(&s_stage_context, context, __ATOMIC_RELAXED);
    __atomic_store_n(&s_stage_generation, session->generation, __ATOMIC_RELEASE);
}

static void tuning_task(void *argument)
{
    GlobalState *state = argument;
    ESP_LOGI(TAG, "Resident task started: internal stack=%u bytes", TUNING_STACK_BYTES);
    tuning_session_t session = {0};
    for (;;) {
        VCORE_control_lock();
        tuning_step(state, &session, (uint32_t)(esp_timer_get_time() / 1000));
        VCORE_control_unlock();
        vTaskDelay(pdMS_TO_TICKS(500));
    }
}

esp_err_t voltage_tuning_start(GlobalState *state, bool cold_boot)
{
    if (state->SELF_TEST_MODULE.is_pt) return ESP_OK;
    VCORE_control_lock();
    s_reset_blocked = false;
    s_startup_warmup_generation = cold_boot ? generation() : 0;
    __atomic_store_n(&s_hardware_ready, true, __ATOMIC_RELEASE);
    __atomic_store_n(&s_failure, NULL, __ATOMIC_RELEASE);
    esp_err_t err = ESP_OK;
    if (!s_task && xTaskCreate(tuning_task, "voltage tuning", TUNING_STACK_BYTES, state, 4, &s_task) != pdPASS)
        err = ESP_ERR_NO_MEM;
    VCORE_control_unlock();
    return err;
}
