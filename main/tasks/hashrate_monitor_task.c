#include <string.h>
#include <inttypes.h>
#include <esp_heap_caps.h>
#include <math.h>
#include "esp_log.h"
#include "esp_timer.h"
#include "system.h"
#include "common.h"
#include "asic.h"
#include "utils.h"
#include "voltage_tuning.h"

#define EPSILON 0.0001f

#define HASHRATE_UNIT 0x100000uLL // Hashrate register unit (2^24 hashes)

#define HASHRATE_1M_SIZE (60000 / HASHRATE_MONITOR_POLL_RATE_MS)  // 12
#define HASHRATE_10M_SIZE 10
#define ERROR_PERCENTAGE_10M_SIZE (600000 / HASHRATE_MONITOR_POLL_RATE_MS)
#define HASHRATE_1H_SIZE 6
#define DIV_10M (HASHRATE_1M_SIZE)
#define DIV_1H (HASHRATE_10M_SIZE * DIV_10M)
#define MIN_COUNTER_SAMPLE_MS 1000
#define HASHRATE_REASONABLE_MULTIPLIER 3.0f

static unsigned long poll_count = 0;
static double hashrate_average_sum = 0.0;
static uint32_t hashrate_average_count = 0;
static double hashrate_8c_average_sum = 0.0;
static uint32_t hashrate_8c_average_count = 0;
static double error_hashrate_sum = 0.0;
static double error_base_hashrate_sum = 0.0;
static float error_hashrate_10m[ERROR_PERCENTAGE_10M_SIZE];
static float error_base_hashrate_10m[ERROR_PERCENTAGE_10M_SIZE];
static float hashrate_1m[HASHRATE_1M_SIZE];
static float hashrate_10m_prev;
static float hashrate_10m[HASHRATE_10M_SIZE];
static float hashrate_1h_prev;
static float hashrate_1h[HASHRATE_1H_SIZE];

static const char *TAG = "hashrate_monitor";
static portMUX_TYPE s_tuning_mux = portMUX_INITIALIZER_UNLOCKED;
static HashrateTuningSample s_tuning_sample;
static uint32_t s_primary_time, s_error_time;
static bool s_reset_averages;
static bool s_fast_poll;

bool hashrate_monitor_tuning_sample(HashrateTuningSample *sample)
{
    portENTER_CRITICAL(&s_tuning_mux);
    *sample = s_tuning_sample;
    portEXIT_CRITICAL(&s_tuning_mux);
    return sample->sequence != 0;
}

void hashrate_monitor_reset_averages(void)
{
    __atomic_store_n(&s_reset_averages, true, __ATOMIC_RELEASE);
}

bool hashrate_monitor_averages_reset_pending(void)
{
    return __atomic_load_n(&s_reset_averages, __ATOMIC_ACQUIRE);
}

static void publish_tuning_sample(GlobalState *state)
{
    HashrateMonitorModule *m = &state->HASHRATE_MONITOR_MODULE;
    if (state->DEVICE_CONFIG.family.asic_count != 1) return;
    measurement_t *primary = m->primary_measurement;
    measurement_t *error = m->error_measurement;
    // Detect discontinuities before pairing. A reset reply must invalidate the
    // epoch even if the other register is missing and the next rate recovers.
    bool primary_bad = primary->counter_valid && primary->time_ms != s_primary_time &&
        (!isfinite(primary->hashrate) || primary->hashrate < 0 ||
         primary->hashrate > state->POWER_MANAGEMENT_MODULE.expected_hashrate * 3);
    // A large forward increase is valid error data. A backwards jump whose
    // modular delta spans over half the counter is a reset, not a normal wrap.
    uint32_t previous_error = error->value - error->delta;
    bool error_reset = error->value < previous_error && error->delta > UINT32_MAX / 2U;
    bool error_bad = error->counter_valid && error->time_ms != s_error_time &&
        (!isfinite(error->hashrate) || error->hashrate < 0 || error_reset);
    if (primary_bad || error_bad) {
        if (primary_bad) s_primary_time = primary->time_ms;
        if (error_bad) s_error_time = error->time_ms;
        portENTER_CRITICAL(&s_tuning_mux);
        s_tuning_sample.epoch++;
        s_tuning_sample.sequence = 0;
        portEXIT_CRITICAL(&s_tuning_mux);
        return;
    }
    if (!primary->counter_valid || !error->counter_valid || primary->fast_poll != error->fast_poll ||
        primary->time_ms == s_primary_time || error->time_ms == s_error_time) return;
    // Only one complete, fresh hardware polling cycle may produce a sample.
    uint32_t slop = primary->fast_poll ? 100U : 500U;
    if ((uint32_t)(primary->time_ms - error->time_ms + slop) > 2 * slop) return;
    s_primary_time = primary->time_ms;
    s_error_time = error->time_ms;
    uint32_t error_duration = error->time_ms - error->start_ms;
    bool error_valid =
        (uint32_t)(primary->start_ms - error->start_ms + slop) <= 2 * slop &&
        error_duration >= (primary->fast_poll ? 250U : 4000U) &&
        error_duration <= (primary->fast_poll ? 2000U : 10000U) &&
        isfinite(error->hashrate) && error->hashrate >= 0;
    portENTER_CRITICAL(&s_tuning_mux);
    uint32_t poll_ms = primary->fast_poll ? HASHRATE_MONITOR_QUICK_POLL_MS : HASHRATE_MONITOR_POLL_RATE_MS;
    if (s_tuning_sample.poll_ms != poll_ms) s_tuning_sample.epoch++;
    s_tuning_sample.sequence++;
    if (s_tuning_sample.sequence == 0) s_tuning_sample.sequence++;
    s_tuning_sample.time_ms = primary->time_ms;
    s_tuning_sample.start_ms = primary->start_ms;
    s_tuning_sample.counter = primary->value;
    s_tuning_sample.delta = primary->delta;
    s_tuning_sample.poll_ms = poll_ms;
    s_tuning_sample.hashrate = primary->hashrate;
    s_tuning_sample.error_valid = error_valid;
    s_tuning_sample.error_counter = error->value;
    s_tuning_sample.error_delta = error->delta;
    s_tuning_sample.error_time_ms = error->time_ms;
    s_tuning_sample.error_start_ms = error->start_ms;
    portEXIT_CRITICAL(&s_tuning_mux);
}

static float sum_hashrates(measurement_t * measurement, int asic_count)
{
    if (asic_count == 1) return measurement[0].hashrate;

    float total = 0;
    for (int asic_nr = 0; asic_nr < asic_count; asic_nr++) {
        total += measurement[asic_nr].hashrate;
    }
    return total;
}

static bool use_nonce_total_90_as_primary(const GlobalState *GLOBAL_STATE)
{
    if (!GLOBAL_STATE) {
        return false;
    }

    switch (GLOBAL_STATE->DEVICE_CONFIG.family.asic.id) {
        case BM1366:
        case BM1368:
        case BM1370:
            return true;
        case BM1397:
        default:
            return false;
    }
}

static float get_primary_hashrate(const GlobalState *GLOBAL_STATE,
                                  const HashrateMonitorModule *HASHRATE_MONITOR_MODULE,
                                  int asic_count)
{
    (void)GLOBAL_STATE;

    if (HASHRATE_MONITOR_MODULE->primary_measurement) {
        return sum_hashrates(HASHRATE_MONITOR_MODULE->primary_measurement, asic_count);
    }

    return 0.0f;
}

bool hashrate_monitor_counter_pair_valid(const measurement_t *primary, const measurement_t *error)
{
    const uint32_t slop = primary->fast_poll ? 100U : 500U;
    return primary->counter_valid && error->counter_valid && primary->fast_poll == error->fast_poll &&
           (uint32_t)(primary->start_ms - error->start_ms + slop) <= 2 * slop &&
           (uint32_t)(primary->time_ms - error->time_ms + slop) <= 2 * slop;
}

float hashrate_monitor_error_percentage(float current_hashrate, float error_hashrate)
{
    if (!isfinite(error_hashrate) || error_hashrate <= 0.0f) {
        return 0.0f;
    }

    if (isfinite(current_hashrate) && current_hashrate > 0.0f) {
        return error_hashrate / current_hashrate * 100.0f;
    }

    return 100.0f;
}

static float clamp_error_percentage(float error_percentage)
{
    if (!isfinite(error_percentage)) {
        return 0.0f;
    }
    if (error_percentage < 0.0f) {
        return 0.0f;
    }
    if (error_percentage > 100.0f) {
        return 100.0f;
    }
    return error_percentage;
}

static void clear_measurements(GlobalState * GLOBAL_STATE)
{
    HashrateMonitorModule * HASHRATE_MONITOR_MODULE = &GLOBAL_STATE->HASHRATE_MONITOR_MODULE;

    int asic_count = GLOBAL_STATE->DEVICE_CONFIG.family.asic_count;
    int hash_domains = GLOBAL_STATE->DEVICE_CONFIG.family.asic.hash_domains;

    memset(HASHRATE_MONITOR_MODULE->total_measurement, 0, asic_count * sizeof(measurement_t));
    memset(HASHRATE_MONITOR_MODULE->domain_measurements[0], 0, asic_count * hash_domains * sizeof(measurement_t));
    memset(HASHRATE_MONITOR_MODULE->error_measurement, 0, asic_count * sizeof(measurement_t));
    memset(HASHRATE_MONITOR_MODULE->nonce_total_90_measurement, 0, asic_count * sizeof(measurement_t));
}

// Caller has paused and drained both result processing and counter polling.
void hashrate_monitor_rebase(void *context)
{
    GlobalState *state = context;
    if (state->HASHRATE_MONITOR_MODULE.is_initialized) clear_measurements(state);
    s_primary_time = s_error_time = 0;
    portENTER_CRITICAL(&s_tuning_mux);
    uint32_t epoch = s_tuning_sample.epoch + 1;
    s_tuning_sample = (HashrateTuningSample){.epoch = epoch};
    portEXIT_CRITICAL(&s_tuning_mux);
}

static void free_monitor_measurements(HashrateMonitorModule *HASHRATE_MONITOR_MODULE)
{
    if (HASHRATE_MONITOR_MODULE->total_measurement) {
        heap_caps_free(HASHRATE_MONITOR_MODULE->total_measurement);
        HASHRATE_MONITOR_MODULE->total_measurement = NULL;
    }
    if (HASHRATE_MONITOR_MODULE->domain_measurements) {
        if (HASHRATE_MONITOR_MODULE->domain_measurements[0]) {
            heap_caps_free(HASHRATE_MONITOR_MODULE->domain_measurements[0]);
        }
        heap_caps_free(HASHRATE_MONITOR_MODULE->domain_measurements);
        HASHRATE_MONITOR_MODULE->domain_measurements = NULL;
    }
    if (HASHRATE_MONITOR_MODULE->error_measurement) {
        heap_caps_free(HASHRATE_MONITOR_MODULE->error_measurement);
        HASHRATE_MONITOR_MODULE->error_measurement = NULL;
    }
    if (HASHRATE_MONITOR_MODULE->nonce_total_90_measurement) {
        heap_caps_free(HASHRATE_MONITOR_MODULE->nonce_total_90_measurement);
        HASHRATE_MONITOR_MODULE->nonce_total_90_measurement = NULL;
    }
    HASHRATE_MONITOR_MODULE->primary_measurement = NULL;
    HASHRATE_MONITOR_MODULE->has_8c_diagnostics = false;
}

static void update_hashrate(measurement_t * measurement, uint32_t value)
{
    uint8_t flag_long = (value & 0x80000000) >> 31;
    uint32_t hashrate_value = value & 0x7FFFFFFF;    

    if (hashrate_value != 0x007FFFFF && !flag_long) {
        float hashrate = hashrate_value * (float)HASHRATE_UNIT; // Make sure it stays in float
        measurement->hashrate =  hashrate / 1e9f; // Convert to Gh/s
    }
}

static void update_hash_counter(measurement_t * measurement, uint32_t value, uint32_t time_ms)
{
    bool fast = __atomic_load_n(&s_fast_poll, __ATOMIC_ACQUIRE);
    if (measurement->fast_poll != fast) {
        measurement->fast_poll = fast;
        measurement->time_ms = 0;
        measurement->counter_valid = false;
    }
    uint32_t previous_time_ms = measurement->time_ms;
    if (previous_time_ms != 0) {
        uint32_t duration_ms = time_ms - previous_time_ms;
        if (duration_ms < (fast ? 250U : MIN_COUNTER_SAMPLE_MS)) {
            ESP_LOGW(TAG, "Ignore hashrate counter sample: duration=%" PRIu32 "ms value=%" PRIu32 " prev=%" PRIu32,
                     duration_ms,
                     value,
                     measurement->value);
            return;
        }
        uint32_t counter = value - measurement->value; // Compute counter difference, handling uint32_t wraparound
        measurement->delta = counter;
        measurement->start_ms = previous_time_ms;
        measurement->hashrate = hashCounterToGhs(duration_ms, counter);
        measurement->counter_valid = true;
    }

    measurement->value = value;
    measurement->time_ms = time_ms;
}

static void init_averages()
{
    float nan_val = nanf("");
    for (int i = 0; i < HASHRATE_1M_SIZE; i++) hashrate_1m[i] = nan_val;
    for (int i = 0; i < HASHRATE_10M_SIZE; i++) hashrate_10m[i] = nan_val;
    for (int i = 0; i < HASHRATE_1H_SIZE; i++) hashrate_1h[i] = nan_val;
    for (int i = 0; i < ERROR_PERCENTAGE_10M_SIZE; i++) {
        error_hashrate_10m[i] = nan_val;
        error_base_hashrate_10m[i] = nan_val;
    }
    hashrate_10m_prev = nan_val;
    hashrate_1h_prev = nan_val;
    poll_count = 0;
    hashrate_average_sum = 0.0;
    hashrate_average_count = 0;
    hashrate_8c_average_sum = 0.0;
    hashrate_8c_average_count = 0;
    error_hashrate_sum = 0.0;
    error_base_hashrate_sum = 0.0;
}

static float calculate_avg_nan_safe(const float arr[], int size) {
    float sum = 0.0f;
    int count = 0;
    for (int i = 0; i < size; i++) {
        if (!isnanf(arr[i])) {
            sum += arr[i];
            count++;
        }
    }
    return (count > 0) ? (sum / count) : 0.0f;
}

static float calculate_error_percentage_recent_window(const float error_arr[],
                                                      const float base_arr[],
                                                      int array_size,
                                                      int latest_index,
                                                      int window_size)
{
    float error_sum = 0.0f;
    float base_sum = 0.0f;

    if (window_size > array_size) {
        window_size = array_size;
    }

    for (int offset = 0; offset < window_size; offset++) {
        int index = (latest_index + array_size - offset) % array_size;
        if (!isnanf(error_arr[index]) && !isnanf(base_arr[index])) {
            error_sum += error_arr[index];
            base_sum += base_arr[index];
        }
    }

    return clamp_error_percentage(hashrate_monitor_error_percentage(base_sum, error_sum));
}

static void update_error_percentage_windows(SystemModule *SYSTEM_MODULE,
                                            float current_hashrate,
                                            float error_hashrate)
{
    int window_index = poll_count % ERROR_PERCENTAGE_10M_SIZE;
    if (isfinite(current_hashrate) && current_hashrate > 0.0f &&
        isfinite(error_hashrate) && error_hashrate >= 0.0f) {
        error_hashrate_10m[window_index] = error_hashrate;
        error_base_hashrate_10m[window_index] = current_hashrate;
    } else {
        error_hashrate_10m[window_index] = nanf("");
        error_base_hashrate_10m[window_index] = nanf("");
    }

    SYSTEM_MODULE->error_percentage_1m = calculate_error_percentage_recent_window(error_hashrate_10m,
                                                                                  error_base_hashrate_10m,
                                                                                  ERROR_PERCENTAGE_10M_SIZE,
                                                                                  window_index,
                                                                                  HASHRATE_1M_SIZE);
    SYSTEM_MODULE->error_percentage_10m = calculate_error_percentage_recent_window(error_hashrate_10m,
                                                                                   error_base_hashrate_10m,
                                                                                   ERROR_PERCENTAGE_10M_SIZE,
                                                                                   window_index,
                                                                                   ERROR_PERCENTAGE_10M_SIZE);
}

static float expected_hashrate_limit(const GlobalState *GLOBAL_STATE)
{
    if (!GLOBAL_STATE) {
        return 0.0f;
    }

    float expected = GLOBAL_STATE->POWER_MANAGEMENT_MODULE.expected_hashrate;
    if (expected <= 0.0f) {
        expected = GLOBAL_STATE->POWER_MANAGEMENT_MODULE.frequency_value *
                   GLOBAL_STATE->DEVICE_CONFIG.family.asic.small_core_count *
                   GLOBAL_STATE->DEVICE_CONFIG.family.asic_count / 1000.0f;
    }

    return expected > 0.0f ? expected * HASHRATE_REASONABLE_MULTIPLIER : 0.0f;
}

static bool is_hashrate_reasonable(const GlobalState *GLOBAL_STATE, float hashrate)
{
    if (!isfinite(hashrate) || hashrate < 0.0f) {
        return false;
    }

    float limit = expected_hashrate_limit(GLOBAL_STATE);
    return limit <= 0.0f || hashrate <= limit;
}

static void update_diagnostic_counter(const GlobalState *state, measurement_t *measurement,
                                      uint32_t value, uint32_t time_ms, register_type_t reg)
{
    update_hash_counter(measurement, value, time_ms);
    if (!measurement->counter_valid) {
        measurement->hashrate = 0.0f;
        return;
    }

    float limit = expected_hashrate_limit(state) / state->DEVICE_CONFIG.family.asic_count;
    if (!isfinite(measurement->hashrate) || measurement->hashrate < 0.0f ||
        (limit > 0.0f && measurement->hashrate > limit)) {
        ESP_LOGD(TAG, "Discard diagnostic counter rate: type=%d value=%" PRIu32
                 " delta=%" PRIu32 " rate=%.3fGh/s", reg, measurement->value,
                 measurement->delta, measurement->hashrate);
        measurement->hashrate = 0.0f;
        measurement->counter_valid = false;
    }
}

static void update_hashrate_averages(SystemModule * SYSTEM_MODULE)
{
    hashrate_average_sum += SYSTEM_MODULE->current_hashrate;
    hashrate_average_count++;
    SYSTEM_MODULE->hashrate_average = (float)(hashrate_average_sum / hashrate_average_count);

    hashrate_1m[poll_count % HASHRATE_1M_SIZE] = SYSTEM_MODULE->current_hashrate;
    SYSTEM_MODULE->hashrate_1m = calculate_avg_nan_safe(hashrate_1m, HASHRATE_1M_SIZE);

    int hashrate_10m_blend = poll_count % HASHRATE_1M_SIZE;
    if (hashrate_10m_blend == 0) {
        hashrate_10m_prev = hashrate_10m[(poll_count / DIV_10M) % HASHRATE_10M_SIZE];
    }
    float hashrate_1m_value = SYSTEM_MODULE->hashrate_1m;
    if (!isnanf(hashrate_10m_prev)) {
        float f = (hashrate_10m_blend + 1.0f) / (float)HASHRATE_1M_SIZE;
        hashrate_1m_value = f * hashrate_1m_value + (1.0f - f) * hashrate_10m_prev;
    }

    hashrate_10m[(poll_count / DIV_10M) % HASHRATE_10M_SIZE] = hashrate_1m_value;
    SYSTEM_MODULE->hashrate_10m = calculate_avg_nan_safe(hashrate_10m, HASHRATE_10M_SIZE);

    int hashrate_1h_blend = poll_count % DIV_1H;
    if (hashrate_1h_blend == 0) {
        hashrate_1h_prev = hashrate_1h[(poll_count / DIV_1H) % HASHRATE_1H_SIZE];
    }
    float hashrate_10m_value = SYSTEM_MODULE->hashrate_10m;
    if (!isnanf(hashrate_1h_prev)) {
        float f = (hashrate_1h_blend + 1.0f) / (float)DIV_1H;
        hashrate_10m_value = f * hashrate_10m_value + (1.0f - f) * hashrate_1h_prev;
    }

    hashrate_1h[(poll_count / DIV_1H) % HASHRATE_1H_SIZE] = hashrate_10m_value;
    SYSTEM_MODULE->hashrate_1h = calculate_avg_nan_safe(hashrate_1h, HASHRATE_1H_SIZE);

    poll_count++;
}

static void update_error_percentage(SystemModule *SYSTEM_MODULE, float current_hashrate, float error_hashrate)
{
    if (!isfinite(current_hashrate) || current_hashrate < 0.0f || !isfinite(error_hashrate)) {
        ESP_LOGW(TAG,
                 "Skip invalid error percentage sample: current=%.3fGh/s error=%.3fGh/s, keep last valid report",
                 current_hashrate,
                 error_hashrate);
        update_error_percentage_windows(SYSTEM_MODULE, 0.0f, -1.0f);
        return;
    }

    float error_percentage = clamp_error_percentage(hashrate_monitor_error_percentage(current_hashrate, error_hashrate));
    SYSTEM_MODULE->error_percentage = error_percentage;
    if (current_hashrate <= 0.0f) {
        update_error_percentage_windows(SYSTEM_MODULE, current_hashrate, -1.0f);
        return;
    }

    float clamped_error_hashrate = current_hashrate * error_percentage / 100.0f;
    error_hashrate_sum += clamped_error_hashrate;
    error_base_hashrate_sum += current_hashrate;
    SYSTEM_MODULE->error_percentage_average = hashrate_monitor_error_percentage((float)error_base_hashrate_sum,
                                                                                (float)error_hashrate_sum);

    update_error_percentage_windows(SYSTEM_MODULE, current_hashrate, clamped_error_hashrate);
}

static void update_hashrate_8c(GlobalState *state, int asic_count, bool fast, uint32_t poll_started_ms)
{
    HashrateMonitorModule *monitor = &state->HASHRATE_MONITOR_MODULE;
    SystemModule *system = &state->SYSTEM_MODULE;
    float total = 0.0f;
    bool complete = true;
    for (int i = 0; i < asic_count; i++) {
        const measurement_t *sample = &monitor->total_measurement[i];
        total += sample->hashrate;
        complete = complete && sample->counter_valid && sample->fast_poll == fast &&
            (int32_t)(sample->time_ms - poll_started_ms) >= 0;
    }
    system->hashrate_8c = complete ? total : 0.0f;
    if (fast || !complete) return;

    hashrate_8c_average_sum += total;
    hashrate_8c_average_count++;
    system->hashrate_8c_average = (float)(hashrate_8c_average_sum / hashrate_8c_average_count);
}

void hashrate_monitor_task(void *pvParameters)
{
    GlobalState * GLOBAL_STATE = (GlobalState *)pvParameters;
    HashrateMonitorModule * HASHRATE_MONITOR_MODULE = &GLOBAL_STATE->HASHRATE_MONITOR_MODULE;
    SystemModule * SYSTEM_MODULE = &GLOBAL_STATE->SYSTEM_MODULE;

    HASHRATE_MONITOR_MODULE->is_initialized = false;
    HASHRATE_MONITOR_MODULE->task_running = true;

    int asic_count = GLOBAL_STATE->DEVICE_CONFIG.family.asic_count;
    int hash_domains = GLOBAL_STATE->DEVICE_CONFIG.family.asic.hash_domains;

    HASHRATE_MONITOR_MODULE->total_measurement = heap_caps_malloc(asic_count * sizeof(measurement_t), MALLOC_CAP_SPIRAM);
    measurement_t* data = heap_caps_malloc(asic_count * hash_domains * sizeof(measurement_t), MALLOC_CAP_SPIRAM);
    HASHRATE_MONITOR_MODULE->domain_measurements = heap_caps_malloc(asic_count * sizeof(measurement_t*), MALLOC_CAP_SPIRAM);
    HASHRATE_MONITOR_MODULE->error_measurement = heap_caps_malloc(asic_count * sizeof(measurement_t), MALLOC_CAP_SPIRAM);
    HASHRATE_MONITOR_MODULE->nonce_total_90_measurement = heap_caps_malloc(asic_count * sizeof(measurement_t), MALLOC_CAP_SPIRAM);
    if (!HASHRATE_MONITOR_MODULE->total_measurement ||
        !data ||
        !HASHRATE_MONITOR_MODULE->domain_measurements ||
        !HASHRATE_MONITOR_MODULE->error_measurement ||
        !HASHRATE_MONITOR_MODULE->nonce_total_90_measurement) {
        ESP_LOGE(TAG, "Failed to allocate hashrate monitor measurements");
        if (HASHRATE_MONITOR_MODULE->total_measurement) {
            heap_caps_free(HASHRATE_MONITOR_MODULE->total_measurement);
            HASHRATE_MONITOR_MODULE->total_measurement = NULL;
        }
        if (HASHRATE_MONITOR_MODULE->domain_measurements) {
            heap_caps_free(HASHRATE_MONITOR_MODULE->domain_measurements);
            HASHRATE_MONITOR_MODULE->domain_measurements = NULL;
        }
        if (HASHRATE_MONITOR_MODULE->error_measurement) {
            heap_caps_free(HASHRATE_MONITOR_MODULE->error_measurement);
            HASHRATE_MONITOR_MODULE->error_measurement = NULL;
        }
        if (HASHRATE_MONITOR_MODULE->nonce_total_90_measurement) {
            heap_caps_free(HASHRATE_MONITOR_MODULE->nonce_total_90_measurement);
            HASHRATE_MONITOR_MODULE->nonce_total_90_measurement = NULL;
        }
        heap_caps_free(data);
        HASHRATE_MONITOR_MODULE->task_running = false;
        vTaskDelete(NULL);
        return;
    }
    for (size_t asic_nr = 0; asic_nr < asic_count; asic_nr++) {
        HASHRATE_MONITOR_MODULE->domain_measurements[asic_nr] = data + (asic_nr * hash_domains);
    }
    if (use_nonce_total_90_as_primary(GLOBAL_STATE)) {
        HASHRATE_MONITOR_MODULE->primary_measurement = HASHRATE_MONITOR_MODULE->nonce_total_90_measurement;
        HASHRATE_MONITOR_MODULE->has_8c_diagnostics = true;
    } else {
        HASHRATE_MONITOR_MODULE->primary_measurement = HASHRATE_MONITOR_MODULE->total_measurement;
        HASHRATE_MONITOR_MODULE->has_8c_diagnostics = false;
    }

    s_primary_time = s_error_time = 0;
    portENTER_CRITICAL(&s_tuning_mux);
    uint32_t epoch = s_tuning_sample.epoch + 1;
    s_tuning_sample = (HashrateTuningSample){.epoch = epoch};
    portEXIT_CRITICAL(&s_tuning_mux);
    clear_measurements(GLOBAL_STATE);

    init_averages();

    HASHRATE_MONITOR_MODULE->is_initialized = true;

    TickType_t taskWakeTime = xTaskGetTickCount();
    uint32_t previous_poll_ms = 0;
    while (1) {
        if (!ASIC_io_enter()) {
            vTaskDelay(pdMS_TO_TICKS(100));
            taskWakeTime = xTaskGetTickCount();
            continue;
        }
        if (SYSTEM_MODULE->sleep_mode_active) {
            ESP_LOGI(TAG, "Sleep mode active, hashrate monitor task exit");
            HASHRATE_MONITOR_MODULE->is_initialized = false;
            free_monitor_measurements(HASHRATE_MONITOR_MODULE);
            SYSTEM_MODULE->current_hashrate = 0.0f;
            SYSTEM_MODULE->hashrate_average = 0.0f;
            SYSTEM_MODULE->hashrate_1m = 0.0f;
            SYSTEM_MODULE->hashrate_10m = 0.0f;
            SYSTEM_MODULE->hashrate_1h = 0.0f;
            SYSTEM_MODULE->hashrate_8c = 0.0f;
            SYSTEM_MODULE->hashrate_8c_average = 0.0f;
            SYSTEM_MODULE->error_percentage = 0.0f;
            SYSTEM_MODULE->error_percentage_average = 0.0f;
            SYSTEM_MODULE->error_percentage_1m = 0.0f;
            SYSTEM_MODULE->error_percentage_10m = 0.0f;
            HASHRATE_MONITOR_MODULE->task_running = false;
            ASIC_io_exit();
            vTaskDelete(NULL);
            return;
        }

        bool fast = voltage_tuning_quick_sampling(GLOBAL_STATE);
        uint32_t poll_ms = fast ? HASHRATE_MONITOR_QUICK_POLL_MS : HASHRATE_MONITOR_POLL_RATE_MS;
        if (poll_ms != previous_poll_ms) {
            taskWakeTime = xTaskGetTickCount();
            previous_poll_ms = poll_ms;
            ESP_LOGI(TAG, "Hardware counter polling interval=%lu ms", (unsigned long)poll_ms);
        }
        __atomic_store_n(&s_fast_poll, fast, __ATOMIC_RELEASE);
        uint32_t poll_started_ms = esp_timer_get_time() / 1000;
        ASIC_read_registers(GLOBAL_STATE);

        vTaskDelay(100 / portTICK_PERIOD_MS);

        float error_hashrate = sum_hashrates(HASHRATE_MONITOR_MODULE->error_measurement, asic_count);
        float current_hashrate = get_primary_hashrate(GLOBAL_STATE, HASHRATE_MONITOR_MODULE, asic_count);

        if (HASHRATE_MONITOR_MODULE->has_8c_diagnostics) {
            update_hashrate_8c(GLOBAL_STATE, asic_count, fast, poll_started_ms);
        } else {
            SYSTEM_MODULE->hashrate_8c = 0.0f;
            SYSTEM_MODULE->hashrate_8c_average = 0.0f;
        }

        if (!is_hashrate_reasonable(GLOBAL_STATE, current_hashrate)) {
            ESP_LOGW(TAG, "Skip unreasonable hashrate sample: current=%.3fGh/s limit=%.3fGh/s, keep last valid report",
                     current_hashrate,
                     expected_hashrate_limit(GLOBAL_STATE));
            ASIC_io_exit();
            vTaskDelayUntil(&taskWakeTime, pdMS_TO_TICKS(poll_ms));
            continue;
        }

        SYSTEM_MODULE->current_hashrate = current_hashrate;
        if (fast || !HASHRATE_MONITOR_MODULE->primary_measurement->counter_valid ||
            HASHRATE_MONITOR_MODULE->primary_measurement->fast_poll) {
            // Fast screening samples must not advance the fixed 5-second average windows.
            ASIC_io_exit();
            vTaskDelayUntil(&taskWakeTime, pdMS_TO_TICKS(poll_ms));
            continue;
        }
        if (current_hashrate == 0.0f && error_hashrate > 0.0f) {
            // A cached error rate cannot establish 100% errors during zero work.
            for (int i = 0; i < asic_count; i++) {
                const measurement_t *primary = &HASHRATE_MONITOR_MODULE->primary_measurement[i];
                const measurement_t *error = &HASHRATE_MONITOR_MODULE->error_measurement[i];
                if (!HASHRATE_MONITOR_MODULE->has_8c_diagnostics ||
                    (int32_t)(primary->time_ms - poll_started_ms) < 0 ||
                    (int32_t)(error->time_ms - poll_started_ms) < 0 ||
                    !hashrate_monitor_counter_pair_valid(primary, error)) {
                    error_hashrate = NAN;
                    break;
                }
            }
        }
        update_error_percentage(SYSTEM_MODULE, current_hashrate, error_hashrate);

        if (hashrate_monitor_averages_reset_pending()) {
            init_averages();
            SYSTEM_MODULE->hashrate_average = 0;
            SYSTEM_MODULE->hashrate_8c_average = 0;
            SYSTEM_MODULE->error_percentage_average = 0;
            __atomic_store_n(&s_reset_averages, false, __ATOMIC_RELEASE);
        }
        update_hashrate_averages(SYSTEM_MODULE);

        ASIC_io_exit();
        vTaskDelayUntil(&taskWakeTime, pdMS_TO_TICKS(poll_ms));
    }
}

void hashrate_monitor_register_read(void *pvParameters, register_type_t register_type, uint8_t asic_nr, uint32_t value)
{
    uint32_t time_ms = esp_timer_get_time() / 1000;

    GlobalState * GLOBAL_STATE = (GlobalState *)pvParameters;
    HashrateMonitorModule * HASHRATE_MONITOR_MODULE = &GLOBAL_STATE->HASHRATE_MONITOR_MODULE;

    int asic_count = GLOBAL_STATE->DEVICE_CONFIG.family.asic_count;

    if (!HASHRATE_MONITOR_MODULE->is_initialized ||
        !HASHRATE_MONITOR_MODULE->total_measurement ||
        !HASHRATE_MONITOR_MODULE->domain_measurements ||
        !HASHRATE_MONITOR_MODULE->error_measurement ||
        !HASHRATE_MONITOR_MODULE->nonce_total_90_measurement ||
        !HASHRATE_MONITOR_MODULE->primary_measurement) {
        return;
    }

    if (asic_nr >= asic_count) {
        ESP_LOGE(TAG, "Asic nr out of bounds [%d]", asic_nr);
        return;
    }

    switch(register_type) {
        case REGISTER_HASHRATE:
            update_hashrate(&HASHRATE_MONITOR_MODULE->total_measurement[asic_nr], value);
            update_hashrate(&HASHRATE_MONITOR_MODULE->domain_measurements[asic_nr][0], value);
            break;
        case REGISTER_TOTAL_COUNT:
            if (HASHRATE_MONITOR_MODULE->has_8c_diagnostics) {
                update_diagnostic_counter(GLOBAL_STATE, &HASHRATE_MONITOR_MODULE->total_measurement[asic_nr],
                                          value, time_ms, register_type);
            } else {
                update_hash_counter(&HASHRATE_MONITOR_MODULE->total_measurement[asic_nr], value, time_ms);
            }
            break;
        case REGISTER_DOMAIN_0_COUNT:
        case REGISTER_DOMAIN_1_COUNT:
        case REGISTER_DOMAIN_2_COUNT:
        case REGISTER_DOMAIN_3_COUNT: {
            unsigned domain = register_type - REGISTER_DOMAIN_0_COUNT;
            if (domain < GLOBAL_STATE->DEVICE_CONFIG.family.asic.hash_domains) {
                update_diagnostic_counter(GLOBAL_STATE, &HASHRATE_MONITOR_MODULE->domain_measurements[asic_nr][domain],
                                          value, time_ms, register_type);
            }
            break;
        }
        case REGISTER_ERROR_COUNT:
            update_hash_counter(&HASHRATE_MONITOR_MODULE->error_measurement[asic_nr], value, time_ms);
            break;
        case REGISTER_NONCE_TOTAL_COUNT_90:
            update_hash_counter(&HASHRATE_MONITOR_MODULE->nonce_total_90_measurement[asic_nr], value, time_ms);
            break;
        case REGISTER_INVALID:
            ESP_LOGE(TAG, "Invalid register type");
            break;
    }
    publish_tuning_sample(GLOBAL_STATE);
}

/*
    // From NerdAxe codebase, temparature conversion?
    if (asic_result.data & 0x80000000) {
        float ftemp = (float) (asic_result.data & 0x0000ffff) * 0.171342f - 299.5144f;
        ESP_LOGI(TAG, "asic %d temp: %.3f", (int) asic_result.asic_nr, ftemp);
        board->setChipTemp(asic_result.asic_nr, ftemp);
    }
    break;
*/
