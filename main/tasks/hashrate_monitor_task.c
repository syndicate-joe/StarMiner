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

#define EPSILON 0.0001f

#define HASHRATE_UNIT 0x100000uLL // Hashrate register unit (2^24 hashes)

#define POLL_RATE 5000
#define HASHRATE_1M_SIZE (60000 / POLL_RATE)  // 12
#define HASHRATE_10M_SIZE 10
#define ERROR_PERCENTAGE_10M_SIZE (600000 / POLL_RATE)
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

static float calculate_error_percentage(float current_hashrate, float error_hashrate)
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
    uint32_t previous_time_ms = measurement->time_ms;
    if (previous_time_ms != 0) {
        uint32_t duration_ms = time_ms - previous_time_ms;
        if (duration_ms < MIN_COUNTER_SAMPLE_MS) {
            ESP_LOGW(TAG, "Ignore hashrate counter sample: duration=%" PRIu32 "ms value=%" PRIu32 " prev=%" PRIu32,
                     duration_ms,
                     value,
                     measurement->value);
            return;
        }
        uint32_t counter = value - measurement->value; // Compute counter difference, handling uint32_t wraparound
        measurement->delta = counter;
        measurement->hashrate = hashCounterToGhs(duration_ms, counter);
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

    return clamp_error_percentage(calculate_error_percentage(base_sum, error_sum));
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
    if (!isfinite(current_hashrate) || current_hashrate < 0.0f ||
        !isfinite(error_hashrate) ||
        (current_hashrate <= 0.0f && error_hashrate > 0.0f)) {
        ESP_LOGW(TAG,
                 "Skip invalid error percentage sample: current=%.3fGh/s error=%.3fGh/s, keep last valid report",
                 current_hashrate,
                 error_hashrate);
        update_error_percentage_windows(SYSTEM_MODULE, 0.0f, -1.0f);
        return;
    }

    float error_percentage = clamp_error_percentage(calculate_error_percentage(current_hashrate, error_hashrate));
    SYSTEM_MODULE->error_percentage = error_percentage;
    if (current_hashrate <= 0.0f) {
        update_error_percentage_windows(SYSTEM_MODULE, current_hashrate, -1.0f);
        return;
    }

    float clamped_error_hashrate = current_hashrate * error_percentage / 100.0f;
    error_hashrate_sum += clamped_error_hashrate;
    error_base_hashrate_sum += current_hashrate;
    SYSTEM_MODULE->error_percentage_average = calculate_error_percentage((float)error_base_hashrate_sum,
                                                                         (float)error_hashrate_sum);

    update_error_percentage_windows(SYSTEM_MODULE, current_hashrate, clamped_error_hashrate);
}

static void update_hashrate_8c_average(SystemModule *SYSTEM_MODULE)
{
    if (!isfinite(SYSTEM_MODULE->hashrate_8c) || SYSTEM_MODULE->hashrate_8c < 0.0f) {
        return;
    }

    hashrate_8c_average_sum += SYSTEM_MODULE->hashrate_8c;
    hashrate_8c_average_count++;
    SYSTEM_MODULE->hashrate_8c_average = (float)(hashrate_8c_average_sum / hashrate_8c_average_count);
}

void hashrate_monitor_task(void *pvParameters)
{
    GlobalState * GLOBAL_STATE = (GlobalState *)pvParameters;
    HashrateMonitorModule * HASHRATE_MONITOR_MODULE = &GLOBAL_STATE->HASHRATE_MONITOR_MODULE;
    SystemModule * SYSTEM_MODULE = &GLOBAL_STATE->SYSTEM_MODULE;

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

    clear_measurements(GLOBAL_STATE);

    init_averages();

    HASHRATE_MONITOR_MODULE->is_initialized = true;

    TickType_t taskWakeTime = xTaskGetTickCount();
    while (1) {
        if (SYSTEM_MODULE->sleep_mode_active) {
            ESP_LOGI(TAG, "Sleep mode active, hashrate monitor task exit");
            free_monitor_measurements(HASHRATE_MONITOR_MODULE);
            HASHRATE_MONITOR_MODULE->is_initialized = false;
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
            vTaskDelete(NULL);
            return;
        }

        ASIC_read_registers(GLOBAL_STATE);

        vTaskDelay(100 / portTICK_PERIOD_MS);

        float error_hashrate = sum_hashrates(HASHRATE_MONITOR_MODULE->error_measurement, asic_count);
        float current_hashrate = get_primary_hashrate(GLOBAL_STATE, HASHRATE_MONITOR_MODULE, asic_count);

        if (HASHRATE_MONITOR_MODULE->has_8c_diagnostics) {
            SYSTEM_MODULE->hashrate_8c = sum_hashrates(HASHRATE_MONITOR_MODULE->total_measurement, asic_count);
            update_hashrate_8c_average(SYSTEM_MODULE);
        } else {
            SYSTEM_MODULE->hashrate_8c = 0.0f;
            SYSTEM_MODULE->hashrate_8c_average = 0.0f;
        }

        if (!is_hashrate_reasonable(GLOBAL_STATE, current_hashrate)) {
            ESP_LOGW(TAG, "Skip unreasonable hashrate sample: current=%.3fGh/s limit=%.3fGh/s, keep last valid report",
                     current_hashrate,
                     expected_hashrate_limit(GLOBAL_STATE));
            vTaskDelayUntil(&taskWakeTime, POLL_RATE / portTICK_PERIOD_MS);
            continue;
        }

        SYSTEM_MODULE->current_hashrate = current_hashrate;
        update_error_percentage(SYSTEM_MODULE, current_hashrate, error_hashrate);

        update_hashrate_averages(SYSTEM_MODULE);

        vTaskDelayUntil(&taskWakeTime, POLL_RATE / portTICK_PERIOD_MS);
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
            update_hash_counter(&HASHRATE_MONITOR_MODULE->total_measurement[asic_nr], value, time_ms);
            break;
        case REGISTER_DOMAIN_0_COUNT:
            update_hash_counter(&HASHRATE_MONITOR_MODULE->domain_measurements[asic_nr][0], value, time_ms);
            break;
        case REGISTER_DOMAIN_1_COUNT:
            update_hash_counter(&HASHRATE_MONITOR_MODULE->domain_measurements[asic_nr][1], value, time_ms);
            break;
        case REGISTER_DOMAIN_2_COUNT:
            update_hash_counter(&HASHRATE_MONITOR_MODULE->domain_measurements[asic_nr][2], value, time_ms);
            break;
        case REGISTER_DOMAIN_3_COUNT:
            update_hash_counter(&HASHRATE_MONITOR_MODULE->domain_measurements[asic_nr][3], value, time_ms);
            break;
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
