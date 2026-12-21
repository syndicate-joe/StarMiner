#include "factory/aging_temperature_history.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "esp_partition.h"

#define AGING_HISTORY_PARTITION "aging_nvs"
#define AGING_HISTORY_NAMESPACE "aging_hist"
#define AGING_HISTORY_META_KEY "meta"
#define AGING_HISTORY_MAGIC 0x41474854U
#define AGING_HISTORY_CHUNK_MAGIC 0x41474348U
#define AGING_HISTORY_VERSION 5U
#define AGING_HISTORY_POWER_VERSION 4U
#define AGING_HISTORY_AMBIENT_VERSION 3U
#define AGING_HISTORY_LEGACY_VERSION 2U
#define AGING_HISTORY_META_WRAPPED 0x01U
#define AGING_HISTORY_META_POWER_TEMP 0x02U
#define AGING_HISTORY_CHUNK_SAMPLES 75U
#define AGING_HISTORY_CHUNK_COUNT 18U
#define AGING_HISTORY_CHECKPOINT_S 30U
#define AGING_HISTORY_LOCK_TIMEOUT_MS 1000U
#define AGING_HISTORY_CACHE_BYTES (32U * 1024U)
/* IDF NVS entries are 32 bytes. available_entries already excludes its GC page.
 * Keep another page's entries for ordinary settings/result updates. */
#define AGING_HISTORY_NVS_ENTRY_BYTES 32U
#define AGING_HISTORY_CONFIG_RESERVE_ENTRIES 126U

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint16_t size;
    uint32_t generation;
    uint32_t interval_s;
    uint32_t requested_samples;
    uint32_t capacity_samples;
    uint32_t total_samples;
    uint32_t stored_samples;
    uint32_t first_sequence;
    uint32_t first_elapsed_s;
    uint32_t last_elapsed_s;
    uint8_t mode;
    uint8_t complete;
    uint8_t capacity_limited;
    uint8_t flags; // V2-V4 used this byte solely for wrapped (0 or 1).
    uint32_t crc32;
} AgingHistoryMeta;

typedef struct {
    uint32_t magic;
    uint32_t generation;
    uint32_t first_sequence;
    uint16_t sample_count;
    uint16_t reserved;
} AgingHistoryChunkHeader;

typedef struct {
    AgingHistoryChunkHeader header;
    AgingTempHistorySample samples[AGING_HISTORY_CHUNK_SAMPLES];
    uint32_t crc32;
} AgingHistoryChunk;

typedef struct {
    int16_t temp_x100;
    uint16_t fan_rpm;
    uint16_t core_voltage_actual_mv;
    int16_t current_ma;
    int16_t ambi_temp_x100;
    int16_t pwr_temp_x100;
} AgingHistorySampleV4;

typedef struct {
    AgingHistoryChunkHeader header;
    AgingHistorySampleV4 samples[AGING_HISTORY_CHUNK_SAMPLES];
    uint32_t crc32;
} AgingHistoryChunkV4;

// Version 3 records contain ambient temperature but no power-chip temperature.
typedef struct {
    int16_t temp_x100;
    uint16_t fan_rpm;
    uint16_t core_voltage_actual_mv;
    int16_t current_ma;
    int16_t ambi_temp_x100;
} AgingHistorySampleV3;

typedef struct {
    AgingHistoryChunkHeader header;
    AgingHistorySampleV3 samples[AGING_HISTORY_CHUNK_SAMPLES];
    uint32_t crc32;
} AgingHistoryChunkV3;

// Version 2 records predate ambient-temperature sampling. Read only.
typedef struct {
    int16_t temp_x100;
    uint16_t fan_rpm;
    uint16_t core_voltage_actual_mv;
    int16_t current_ma;
} AgingHistorySampleV2;

typedef struct {
    AgingHistoryChunkHeader header;
    AgingHistorySampleV2 samples[AGING_HISTORY_CHUNK_SAMPLES];
    uint32_t crc32;
} AgingHistoryChunkV2;

typedef union {
    AgingHistoryChunk current;
    AgingHistoryChunkV4 v4;
    AgingHistoryChunkV3 v3;
    AgingHistoryChunkV2 v2;
} AgingHistoryChunkBuffer;

typedef struct {
    SemaphoreHandle_t mutex;
    StaticSemaphore_t mutex_storage;
    const char *partition; // NULL preserves the original layout and capacity checks.
    esp_err_t storage_error;
    AgingTempHistorySample *samples;
    uint32_t capacity;
    uint32_t count;
    uint32_t write_index;
    uint32_t total_samples;
    uint32_t requested_samples;
    uint32_t interval_s;
    uint32_t duration_s;
    uint32_t first_elapsed_s;
    uint32_t last_elapsed_s;
    uint32_t last_checkpoint_elapsed_s;
    uint32_t generation;
    AgingTempHistoryMode mode;
    AgingTempHistoryFault fault;
    char init_reason[192];
    bool initialized;
    bool available;
    bool enabled;
    bool sampling;
    bool complete;
    bool capacity_limited;
    bool wrapped;
    bool dirty;
    bool pwr_temp_enabled;
} AgingHistoryContext;

static const char *TAG = "aging_temp_history";
static AgingHistoryContext s_history;

static esp_err_t history_open(const char *partition, int mode, nvs_handle_t *handle)
{
    return partition ? nvs_open_from_partition(partition, AGING_HISTORY_NAMESPACE, mode, handle)
                     : nvs_open(AGING_HISTORY_NAMESPACE, mode, handle);
}

static esp_err_t history_clear_legacy(void)
{
    nvs_handle_t handle;
    esp_err_t err = history_open(NULL, NVS_READWRITE, &handle);
    if (err == ESP_OK) {
        err = nvs_erase_all(handle);
        if (err == ESP_OK) err = nvs_commit(handle);
        nvs_close(handle);
    }
    return err;
}

_Static_assert(sizeof(AgingHistoryMeta) == 52 && sizeof(AgingHistoryChunkHeader) == 16,
               "History headers must remain compatible with earlier records");
_Static_assert(sizeof(AgingTempHistorySample) == 24 && sizeof(AgingHistoryChunk) == 1820,
               "Version 5 temperature history uses 24-byte samples");
_Static_assert(sizeof(AgingHistorySampleV2) == 8 && sizeof(AgingHistoryChunkV2) == 620,
               "Version 2 history layout must remain readable");
_Static_assert(sizeof(AgingHistorySampleV4) == 12 && sizeof(AgingHistoryChunkV4) == 920,
               "Version 4 history layout must remain readable");
_Static_assert(sizeof(AgingHistorySampleV3) == 10 && sizeof(AgingHistoryChunkV3) == 772,
               "Version 3 history layout must remain readable");
_Static_assert(AGING_TEMP_HISTORY_MAX_SAMPLES * sizeof(AgingTempHistorySample) +
                   sizeof(AgingHistoryChunkBuffer) <= AGING_HISTORY_CACHE_BYTES,
               "History samples and boot scratch buffer exceed the shared PSRAM cache");

static AgingHistoryChunkBuffer *history_boot_chunk_buffer_locked(void)
{
    // Reuse the end of the PSRAM allocation to keep the boot task's stack small.
    return (AgingHistoryChunkBuffer *)(s_history.samples + AGING_TEMP_HISTORY_MAX_SAMPLES);
}

static uint32_t history_crc32(const void *data, size_t len)
{
    const uint8_t *bytes = (const uint8_t *)data;
    uint32_t crc = 0xFFFFFFFFU;

    for (size_t i = 0; i < len; ++i) {
        crc ^= bytes[i];
        for (int bit = 0; bit < 8; ++bit) {
            crc = (crc >> 1) ^ (0xEDB88320U & (uint32_t)-(int32_t)(crc & 1U));
        }
    }
    return ~crc;
}

static bool history_take_lock(void)
{
    return s_history.mutex != NULL &&
           xSemaphoreTake(s_history.mutex, pdMS_TO_TICKS(AGING_HISTORY_LOCK_TIMEOUT_MS)) == pdTRUE;
}

static void history_release_lock(void)
{
    xSemaphoreGive(s_history.mutex);
}

static void history_chunk_key(uint32_t slot, char key[8])
{
    snprintf(key, 8, "c%02lu", (unsigned long)slot);
}

static bool history_meta_valid(const AgingHistoryMeta *meta)
{
    if (meta == NULL || meta->magic != AGING_HISTORY_MAGIC ||
        (meta->version < AGING_HISTORY_LEGACY_VERSION || meta->version > AGING_HISTORY_VERSION) ||
        ((meta->version == AGING_HISTORY_POWER_VERSION ||
          (meta->version == AGING_HISTORY_VERSION && (meta->flags & AGING_HISTORY_META_POWER_TEMP))) &&
         meta->mode != AGING_TEMP_HISTORY_MODE_FT2) ||
        meta->size != sizeof(*meta) ||
        meta->interval_s < AGING_TEMP_HISTORY_INTERVAL_MIN_S ||
        meta->interval_s > AGING_TEMP_HISTORY_INTERVAL_MAX_S ||
        meta->capacity_samples == 0 || meta->capacity_samples > AGING_TEMP_HISTORY_MAX_SAMPLES ||
        meta->stored_samples > meta->capacity_samples ||
        meta->stored_samples > meta->total_samples ||
        meta->first_sequence != meta->total_samples - meta->stored_samples ||
        (meta->mode != AGING_TEMP_HISTORY_MODE_FT && meta->mode != AGING_TEMP_HISTORY_MODE_FT2)) {
        return false;
    }
    return meta->crc32 == history_crc32(meta, offsetof(AgingHistoryMeta, crc32));
}

static size_t history_chunk_size(uint16_t version)
{
    switch (version) {
        case AGING_HISTORY_LEGACY_VERSION: return sizeof(AgingHistoryChunkV2);
        case AGING_HISTORY_AMBIENT_VERSION: return sizeof(AgingHistoryChunkV3);
        case AGING_HISTORY_POWER_VERSION: return sizeof(AgingHistoryChunkV4);
        default: return sizeof(AgingHistoryChunk);
    }
}

static bool history_chunk_valid(const AgingHistoryChunkBuffer *chunk, size_t size,
                                uint32_t generation, uint32_t first_sequence)
{
    const AgingHistoryChunkHeader *header = &chunk->current.header;
    if (header->magic != AGING_HISTORY_CHUNK_MAGIC ||
        header->generation != generation || header->first_sequence != first_sequence ||
        header->sample_count == 0 || header->sample_count > AGING_HISTORY_CHUNK_SAMPLES) {
        return false;
    }
    uint32_t expected_crc;
    size_t crc_offset = size - sizeof(expected_crc);
    memcpy(&expected_crc, (const uint8_t *)chunk + crc_offset, sizeof(expected_crc));
    return expected_crc == history_crc32(chunk, crc_offset);
}

static uint32_t history_first_sequence_locked(void)
{
    return s_history.total_samples - s_history.count;
}

static bool history_get_sequence_locked(uint32_t sequence, AgingTempHistorySample *value)
{
    uint32_t first_sequence = history_first_sequence_locked();
    if (value == NULL || sequence < first_sequence || sequence >= s_history.total_samples ||
        s_history.count == 0 || s_history.capacity == 0) {
        return false;
    }

    uint32_t oldest_index = (s_history.write_index + s_history.capacity - s_history.count) % s_history.capacity;
    uint32_t physical_index = (oldest_index + sequence - first_sequence) % s_history.capacity;
    *value = s_history.samples[physical_index];
    return true;
}

static void history_fill_meta_locked(AgingHistoryMeta *meta, bool complete)
{
    memset(meta, 0, sizeof(*meta));
    meta->magic = AGING_HISTORY_MAGIC;
    meta->version = AGING_HISTORY_VERSION;
    meta->size = sizeof(*meta);
    meta->generation = s_history.generation;
    meta->interval_s = s_history.interval_s;
    meta->requested_samples = s_history.requested_samples;
    meta->capacity_samples = s_history.capacity;
    meta->total_samples = s_history.total_samples;
    meta->stored_samples = s_history.count;
    meta->first_sequence = history_first_sequence_locked();
    meta->first_elapsed_s = s_history.count == 0
                                ? 0
                                : s_history.first_elapsed_s;
    meta->last_elapsed_s = s_history.count == 0 ? 0 : s_history.last_elapsed_s;
    meta->mode = (uint8_t)s_history.mode;
    meta->complete = complete ? 1U : 0U;
    meta->capacity_limited = s_history.capacity_limited ? 1U : 0U;
    meta->flags = (s_history.wrapped ? AGING_HISTORY_META_WRAPPED : 0U) |
                  (s_history.pwr_temp_enabled ? AGING_HISTORY_META_POWER_TEMP : 0U);
    meta->crc32 = history_crc32(meta, offsetof(AgingHistoryMeta, crc32));
}

// A zero-sample checkpoint can run on the main task's smaller stack.
static __attribute__((noinline)) esp_err_t history_write_chunk_locked(nvs_handle_t handle)
{
    uint32_t last_sequence = s_history.total_samples - 1U;
    uint32_t chunk_first_sequence =
        (last_sequence / AGING_HISTORY_CHUNK_SAMPLES) * AGING_HISTORY_CHUNK_SAMPLES;
    uint32_t slot = (chunk_first_sequence / AGING_HISTORY_CHUNK_SAMPLES) % AGING_HISTORY_CHUNK_COUNT;
    uint32_t chunk_sample_count = last_sequence + 1U - chunk_first_sequence;

    AgingHistoryChunk chunk = {.header = {
        .magic = AGING_HISTORY_CHUNK_MAGIC, .generation = s_history.generation,
        .first_sequence = chunk_first_sequence, .sample_count = (uint16_t)chunk_sample_count,
    }};
    for (uint32_t i = 0; i < chunk_sample_count; ++i) {
        (void)history_get_sequence_locked(chunk_first_sequence + i, &chunk.samples[i]);
    }
    chunk.crc32 = history_crc32(&chunk, offsetof(AgingHistoryChunk, crc32));

    char key[8];
    history_chunk_key(slot, key);
    return nvs_set_blob(handle, key, &chunk, sizeof(chunk));
}

static esp_err_t history_write_checkpoint_locked(bool complete)
{
    nvs_handle_t handle;
    AgingHistoryMeta meta;
    esp_err_t err = ESP_OK;

    if (!s_history.enabled || s_history.samples == NULL) {
        return ESP_OK;
    }

    err = history_open(s_history.partition, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        return err;
    }

    if (s_history.total_samples > 0) {
        err = history_write_chunk_locked(handle);
    }

    if (err == ESP_OK) {
        history_fill_meta_locked(&meta, complete);
        err = nvs_set_blob(handle, AGING_HISTORY_META_KEY, &meta, sizeof(meta));
    }
    if (err == ESP_OK) {
        err = nvs_commit(handle);
    }
    nvs_close(handle);

    if (err == ESP_OK) {
        s_history.dirty = false;
        s_history.last_checkpoint_elapsed_s = s_history.last_elapsed_s;
    }
    return err;
}

static void history_set_persist_fault_locked(esp_err_t err)
{
    if (s_history.fault == AGING_TEMP_HISTORY_FAULT_NONE) {
        s_history.fault = AGING_TEMP_HISTORY_FAULT_PERSIST;
    }
    ESP_LOGE(TAG, "Temperature history persistence failed: %s", esp_err_to_name(err));
}

esp_err_t aging_temp_history_init(void)
{
    if (s_history.initialized) {
        return s_history.storage_error;
    }

    memset(&s_history, 0, sizeof(s_history));
    s_history.mutex = xSemaphoreCreateMutexStatic(&s_history.mutex_storage);
    if (s_history.mutex == NULL) {
        return ESP_ERR_NO_MEM;
    }
    s_history.initialized = true;
    if (esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_NVS,
                                 AGING_HISTORY_PARTITION)) {
        s_history.partition = AGING_HISTORY_PARTITION;
        s_history.storage_error = nvs_flash_init_partition(AGING_HISTORY_PARTITION);
        if (s_history.storage_error != ESP_OK) {
            s_history.fault = AGING_TEMP_HISTORY_FAULT_INIT;
            ESP_LOGE(TAG, "History partition init failed: %s", esp_err_to_name(s_history.storage_error));
            return s_history.storage_error; // Never erase a partition or silently fall back.
        }
        ESP_LOGI(TAG, "History storage: %s", s_history.partition);
    } else {
        ESP_LOGI(TAG, "History storage: original NVS layout and capacity limits");
    }
    s_history.samples = heap_caps_malloc(AGING_HISTORY_CACHE_BYTES,
                                        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (s_history.samples == NULL) {
        s_history.fault = AGING_TEMP_HISTORY_FAULT_INIT;
        s_history.storage_error = ESP_ERR_NO_MEM;
        ESP_LOGE(TAG, "Failed to allocate 32 KiB history cache in PSRAM");
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

// Keep the single boot-time allocation for the lifetime of the device.
static void history_reset_cache_locked(void)
{
    s_history.init_reason[0] = '\0';
    s_history.available = false;
    s_history.enabled = false;
    s_history.sampling = false;
    s_history.complete = false;
    s_history.capacity_limited = false;
    s_history.wrapped = false;
    s_history.dirty = false;
    s_history.pwr_temp_enabled = false;
    s_history.capacity = 0;
    s_history.count = 0;
    s_history.write_index = 0;
    s_history.total_samples = 0;
    s_history.requested_samples = 0;
    s_history.interval_s = 0;
    s_history.duration_s = 0;
    s_history.first_elapsed_s = 0;
    s_history.last_elapsed_s = 0;
    s_history.last_checkpoint_elapsed_s = 0;
    s_history.generation = 0;
    s_history.mode = AGING_TEMP_HISTORY_MODE_NONE;
    s_history.fault = s_history.samples != NULL ? AGING_TEMP_HISTORY_FAULT_NONE
                                              : AGING_TEMP_HISTORY_FAULT_INIT;
    if (s_history.samples != NULL) {
        memset(s_history.samples, 0, AGING_HISTORY_CACHE_BYTES);
    }
}

static esp_err_t history_check_capacity_locked(uint32_t requested)
{
    nvs_stats_t stats = {0};
    esp_err_t err = nvs_get_stats(s_history.partition, &stats);
    /* One blob index plus up to two blob-data headers for a page split. */
    const size_t chunk_size = sizeof(AgingHistoryChunk);
    const size_t chunk_entries = (chunk_size + 31U) /
                                    AGING_HISTORY_NVS_ENTRY_BYTES + 3U;
    const size_t meta_entries = (sizeof(AgingHistoryMeta) + 31U) /
                                   AGING_HISTORY_NVS_ENTRY_BYTES + 3U;
    const size_t chunks = (requested + AGING_HISTORY_CHUNK_SAMPLES - 1U) /
                          AGING_HISTORY_CHUNK_SAMPLES;
    /* Allow a new checkpoint to coexist with the previous chunk and metadata. */
    const size_t required = chunks * chunk_entries + meta_entries +
                            chunk_entries + meta_entries + AGING_HISTORY_CONFIG_RESERVE_ENTRIES;
    if (err != ESP_OK || requested > AGING_TEMP_HISTORY_MAX_SAMPLES ||
        required > stats.available_entries) {
        snprintf(s_history.init_reason, sizeof(s_history.init_reason),
                 "temp_history_init=failed,reason=%s,points=%lu,max=%u,need_entries=%u,available_entries=%u",
                 err != ESP_OK ? "nvs_stats" :
                     requested > AGING_TEMP_HISTORY_MAX_SAMPLES ? "sample_limit" : "nvs_capacity",
                 (unsigned long)requested, (unsigned)AGING_TEMP_HISTORY_MAX_SAMPLES,
                 (unsigned)required, (unsigned)stats.available_entries);
        ESP_LOGE(TAG, "%s", s_history.init_reason);
        return err != ESP_OK ? err : ESP_ERR_NVS_NOT_ENOUGH_SPACE;
    }
    ESP_LOGI(TAG, "History capacity: points=%lu need_entries=%u available_entries=%u",
             (unsigned long)requested, (unsigned)required, (unsigned)stats.available_entries);
    return ESP_OK;
}

esp_err_t aging_temp_history_clear(void)
{
    esp_err_t err = aging_temp_history_init();
    if (err != ESP_OK) {
        return err;
    }
    if (!history_take_lock()) {
        return ESP_ERR_TIMEOUT;
    }
    nvs_handle_t handle;
    err = history_open(s_history.partition, NVS_READWRITE, &handle);

    if (err == ESP_OK) {
        err = nvs_erase_all(handle);
        if (err == ESP_OK) {
            err = nvs_commit(handle);
        }
        nvs_close(handle);
    }
    if (err == ESP_OK || err == ESP_ERR_NVS_NOT_FOUND) {
        // Also remove the migration source so a later boot cannot resurrect cleared history.
        err = s_history.partition ? history_clear_legacy() : ESP_OK;
    }
    if (err == ESP_OK) {
        history_reset_cache_locked();
    }
    history_release_lock();
    return err;
}

esp_err_t aging_temp_history_begin(bool enabled,
                                   bool pwr_temp_enabled,
                                   uint16_t interval_s,
                                   uint16_t duration_min,
                                   AgingTempHistoryMode mode)
{
    uint64_t requested_samples_64;
    uint32_t requested_samples;
    uint32_t capacity;
    uint32_t duration_s;
    esp_err_t err;

    err = aging_temp_history_init();
    if (err != ESP_OK) {
        return err;
    }

    if (!enabled) {
        return aging_temp_history_clear();
    }

    if (interval_s < AGING_TEMP_HISTORY_INTERVAL_MIN_S ||
        interval_s > AGING_TEMP_HISTORY_INTERVAL_MAX_S || duration_min == 0 ||
        (mode != AGING_TEMP_HISTORY_MODE_FT && mode != AGING_TEMP_HISTORY_MODE_FT2)) {
        return ESP_ERR_INVALID_ARG;
    }

    /* Sampling starts at interval_s after ASIC initialization; there is no t=0 sample. */
    duration_s = (uint32_t)duration_min * 60U;
    requested_samples_64 = ((uint64_t)duration_s + interval_s - 1U) / interval_s;
    if (requested_samples_64 == 0) {
        requested_samples_64 = 1;
    }
    requested_samples = requested_samples_64 > UINT32_MAX ? UINT32_MAX : (uint32_t)requested_samples_64;
    capacity = requested_samples;

    // Clear the previous snapshot before preparing the new session in the same buffer.
    err = aging_temp_history_clear();
    if (!history_take_lock()) {
        return ESP_ERR_TIMEOUT;
    }
    history_reset_cache_locked();
    s_history.capacity = capacity;
    s_history.count = 0;
    s_history.write_index = 0;
    s_history.total_samples = 0;
    s_history.requested_samples = requested_samples;
    s_history.interval_s = interval_s;
    s_history.duration_s = duration_s;
    s_history.first_elapsed_s = 0;
    s_history.last_elapsed_s = 0;
    s_history.last_checkpoint_elapsed_s = 0;
    s_history.generation = esp_random();
    if (s_history.generation == 0) {
        s_history.generation = 1;
    }
    s_history.mode = mode;
    s_history.pwr_temp_enabled = pwr_temp_enabled && mode == AGING_TEMP_HISTORY_MODE_FT2;
    s_history.fault = AGING_TEMP_HISTORY_FAULT_NONE;
    s_history.enabled = true;
    s_history.available = s_history.samples != NULL;
    s_history.sampling = false;
    s_history.complete = false;
    s_history.capacity_limited = requested_samples > capacity;
    s_history.wrapped = false;
    s_history.dirty = false;
    if (err != ESP_OK || s_history.samples == NULL) {
        s_history.fault = AGING_TEMP_HISTORY_FAULT_INIT;
        history_release_lock();
        return err != ESP_OK ? err : ESP_ERR_NO_MEM;
    }
    err = history_check_capacity_locked(requested_samples);
    if (err != ESP_OK) {
        s_history.capacity = 0;
        s_history.fault = AGING_TEMP_HISTORY_FAULT_INIT;
        history_release_lock();
        return err;
    }
    err = history_write_checkpoint_locked(false);
    if (err != ESP_OK) {
        s_history.fault = AGING_TEMP_HISTORY_FAULT_INIT;
    }
    history_release_lock();

    ESP_LOGI(TAG,
             "Temperature history prepared mode=%u duration=%lus interval=%us requested=%lu capacity=%lu limited=%d",
             (unsigned)mode,
             (unsigned long)duration_s,
             (unsigned)interval_s,
             (unsigned long)requested_samples,
             (unsigned long)capacity,
             requested_samples > capacity ? 1 : 0);
    return err;
}

void aging_temp_history_start_sampling(void)
{
    if (history_take_lock()) {
        if (s_history.enabled && s_history.samples != NULL &&
            s_history.fault != AGING_TEMP_HISTORY_FAULT_INIT) {
            s_history.sampling = true;
        }
        history_release_lock();
    }
}

static uint32_t history_encode_temperature(float temp_c)
{
    if (temp_c > -327.68f && temp_c <= 327.67f) {
        return (uint32_t)lroundf(temp_c * 100.0f);
    }
    return (uint32_t)AGING_TEMP_HISTORY_INVALID_SAMPLE;
}

esp_err_t aging_temp_history_sample(float temp_c,
                                    float ambi_temp_c,
                                    float pwr_temp_c,
                                    uint32_t fan_rpm,
                                    int32_t core_voltage_actual_mv,
                                    float current_ma,
                                    uint32_t elapsed_s)
{
    esp_err_t err = ESP_OK;

    if (!history_take_lock()) {
        return ESP_ERR_TIMEOUT;
    }
    if (!s_history.enabled || !s_history.sampling || s_history.samples == NULL ||
        elapsed_s == 0 ||
        s_history.count >= s_history.capacity) {
        history_release_lock();
        return ESP_OK;
    }

    float rounded_ma = roundf(current_ma);
    AgingTempHistorySample value = {
        .temp_x100 = history_encode_temperature(temp_c),
        .ambi_temp_x100 = history_encode_temperature(ambi_temp_c),
        .pwr_temp_x100 = s_history.pwr_temp_enabled ? history_encode_temperature(pwr_temp_c)
                                                  : (uint32_t)AGING_TEMP_HISTORY_INVALID_SAMPLE,
        .fan_rpm = fan_rpm,
        .core_voltage_actual_mv = core_voltage_actual_mv > 0 ? (uint32_t)core_voltage_actual_mv : 0,
        .current_ma = rounded_ma >= -0x1p31f && rounded_ma < 0x1p31f
                          ? (uint32_t)(int32_t)rounded_ma : (uint32_t)AGING_TEMP_HISTORY_INVALID_SAMPLE,
    };
    s_history.samples[s_history.write_index] = value;
    if (s_history.count == 0) {
        s_history.first_elapsed_s = elapsed_s;
    }
    s_history.write_index = (s_history.write_index + 1U) % s_history.capacity;
    s_history.count++;
    s_history.total_samples++;
    s_history.last_elapsed_s = elapsed_s;
    s_history.dirty = true;

    bool chunk_complete = (s_history.total_samples % AGING_HISTORY_CHUNK_SAMPLES) == 0;
    bool checkpoint_due = elapsed_s - s_history.last_checkpoint_elapsed_s >= AGING_HISTORY_CHECKPOINT_S;
    if (s_history.dirty && (chunk_complete || checkpoint_due)) {
        err = history_write_checkpoint_locked(false);
        if (err != ESP_OK) {
            history_set_persist_fault_locked(err);
        }
    }
    history_release_lock();
    return err;
}

esp_err_t aging_temp_history_finish(uint32_t elapsed_s)
{
    esp_err_t err = ESP_OK;

    if (!history_take_lock()) {
        return ESP_ERR_TIMEOUT;
    }
    if (!s_history.enabled || s_history.samples == NULL) {
        history_release_lock();
        return ESP_OK;
    }

    s_history.sampling = false;
    s_history.complete = true;
    /* Never write a rejected session or mask its initialization failure. */
    if (s_history.fault == AGING_TEMP_HISTORY_FAULT_INIT) {
        history_release_lock();
        return ESP_OK;
    }
    if (elapsed_s > s_history.last_elapsed_s && s_history.count == 0) {
        s_history.last_elapsed_s = elapsed_s;
    }
    err = history_write_checkpoint_locked(true);
    if (err != ESP_OK) {
        history_set_persist_fault_locked(err);
    }
    history_release_lock();
    return err;
}

AgingTempHistoryFault aging_temp_history_fault(void)
{
    AgingTempHistoryFault fault = AGING_TEMP_HISTORY_FAULT_NONE;
    if (history_take_lock()) {
        fault = s_history.fault;
        history_release_lock();
    }
    return fault;
}

const char *aging_temp_history_fault_name(AgingTempHistoryFault fault)
{
    switch (fault) {
        case AGING_TEMP_HISTORY_FAULT_INIT:
            return "temp_history_init=failed";
        case AGING_TEMP_HISTORY_FAULT_PERSIST:
            return "temp_history_persist=failed";
        case AGING_TEMP_HISTORY_FAULT_CORRUPT:
            return "temp_history_corrupt";
        default:
            return "";
    }
}

const char *aging_temp_history_fault_reason(void)
{
    switch (aging_temp_history_fault()) {
        case AGING_TEMP_HISTORY_FAULT_INIT:
            if (strstr(s_history.init_reason, "reason=nvs_capacity") != NULL ||
                strstr(s_history.init_reason, "reason=sample_limit") != NULL) {
                return "history_capacity=insufficient";
            }
            return "history_init=failed";
        case AGING_TEMP_HISTORY_FAULT_PERSIST:
            return "history_save=failed";
        case AGING_TEMP_HISTORY_FAULT_CORRUPT:
            return "history_data=corrupt";
        default:
            return "";
    }
}

static void history_fill_page_from_meta(const AgingHistoryMeta *meta, AgingTempHistoryPage *page)
{
    page->available = true;
    page->source_psram = false;
    /* NVS is a persisted snapshot, not proof that a test is still running. */
    page->running = false;
    page->complete = meta->complete != 0;
    page->capacity_limited = meta->capacity_limited != 0;
    page->wrapped = (meta->flags & AGING_HISTORY_META_WRAPPED) != 0;
    page->pwr_temp_history_enabled = meta->version == AGING_HISTORY_POWER_VERSION ||
        (meta->version == AGING_HISTORY_VERSION && (meta->flags & AGING_HISTORY_META_POWER_TEMP));
    page->mode = (AgingTempHistoryMode)meta->mode;
    page->fault = AGING_TEMP_HISTORY_FAULT_NONE;
    page->interval_s = meta->interval_s;
    page->requested_samples = meta->requested_samples;
    page->capacity_samples = meta->capacity_samples;
    page->total_samples = meta->total_samples;
    page->stored_samples = meta->stored_samples;
    page->first_sequence = meta->first_sequence;
    page->first_elapsed_s = meta->first_elapsed_s;
    page->last_elapsed_s = meta->last_elapsed_s;
}

// Boot-only restore into the preallocated cache. page->samples borrows the cache.
static esp_err_t history_restore_nvs_locked(const char *partition, AgingTempHistoryPage *page)
{
    nvs_handle_t handle;
    AgingHistoryMeta meta;
    uint32_t loaded_chunk_first = UINT32_MAX;
    size_t size = sizeof(meta);
    esp_err_t err = history_open(partition, NVS_READONLY, &handle);

    if (err == ESP_ERR_NVS_NOT_FOUND) {
        return ESP_OK;
    }
    if (err != ESP_OK) {
        return err;
    }

    err = nvs_get_blob(handle, AGING_HISTORY_META_KEY, &meta, &size);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        nvs_close(handle);
        return ESP_OK;
    }
    if (err != ESP_OK || size != sizeof(meta) || !history_meta_valid(&meta)) {
        nvs_close(handle);
        page->fault = AGING_TEMP_HISTORY_FAULT_CORRUPT;
        return ESP_OK;
    }

    size_t chunk_size = history_chunk_size(meta.version);
    history_fill_page_from_meta(&meta, page);
    page->offset = 0;
    page->count = meta.stored_samples;
    if (page->count == 0) {
        nvs_close(handle);
        return ESP_OK;
    }

    page->samples = s_history.samples;
    if (page->samples == NULL) {
        nvs_close(handle);
        return ESP_ERR_NO_MEM;
    }
    AgingHistoryChunkBuffer *chunk = history_boot_chunk_buffer_locked();

    for (uint32_t i = 0; i < page->count; ++i) {
        uint32_t sequence = meta.first_sequence + page->offset + i;
        uint32_t chunk_first = (sequence / AGING_HISTORY_CHUNK_SAMPLES) * AGING_HISTORY_CHUNK_SAMPLES;
        if (chunk_first != loaded_chunk_first) {
            char key[8];
            uint32_t slot = (chunk_first / AGING_HISTORY_CHUNK_SAMPLES) % AGING_HISTORY_CHUNK_COUNT;
            size = chunk_size;
            history_chunk_key(slot, key);
            err = nvs_get_blob(handle, key, chunk, &size);
            if (err != ESP_OK || size != chunk_size ||
                !history_chunk_valid(chunk, size, meta.generation, chunk_first)) {
                page->samples = NULL;
                page->available = false;
                page->fault = AGING_TEMP_HISTORY_FAULT_CORRUPT;
                page->count = 0;
                nvs_close(handle);
                return ESP_OK;
            }
            loaded_chunk_first = chunk_first;
        }
        uint32_t chunk_offset = sequence - chunk_first;
        if (chunk_offset >= chunk->current.header.sample_count) {
            page->samples = NULL;
            page->available = false;
            page->fault = AGING_TEMP_HISTORY_FAULT_CORRUPT;
            page->count = 0;
            nvs_close(handle);
            return ESP_OK;
        }
        if (meta.version == AGING_HISTORY_LEGACY_VERSION) {
            const AgingHistorySampleV2 *sample = &chunk->v2.samples[chunk_offset];
            page->samples[i] = (AgingTempHistorySample) {
                .temp_x100 = (uint32_t)sample->temp_x100,
                .fan_rpm = sample->fan_rpm,
                .core_voltage_actual_mv = sample->core_voltage_actual_mv,
                .current_ma = (uint32_t)sample->current_ma,
                .ambi_temp_x100 = (uint32_t)AGING_TEMP_HISTORY_INVALID_SAMPLE,
                .pwr_temp_x100 = (uint32_t)AGING_TEMP_HISTORY_INVALID_SAMPLE,
            };
        } else if (meta.version == AGING_HISTORY_AMBIENT_VERSION) {
            const AgingHistorySampleV3 *sample = &chunk->v3.samples[chunk_offset];
            page->samples[i] = (AgingTempHistorySample) {
                .temp_x100 = (uint32_t)sample->temp_x100,
                .fan_rpm = sample->fan_rpm,
                .core_voltage_actual_mv = sample->core_voltage_actual_mv,
                .current_ma = (uint32_t)sample->current_ma,
                .ambi_temp_x100 = (uint32_t)sample->ambi_temp_x100,
                .pwr_temp_x100 = (uint32_t)AGING_TEMP_HISTORY_INVALID_SAMPLE,
            };
        } else if (meta.version == AGING_HISTORY_POWER_VERSION) {
            const AgingHistorySampleV4 *sample = &chunk->v4.samples[chunk_offset];
            page->samples[i] = (AgingTempHistorySample) {
                .temp_x100 = (uint32_t)sample->temp_x100,
                .fan_rpm = sample->fan_rpm,
                .core_voltage_actual_mv = sample->core_voltage_actual_mv,
                .current_ma = (uint32_t)sample->current_ma,
                .ambi_temp_x100 = (uint32_t)sample->ambi_temp_x100,
                .pwr_temp_x100 = (uint32_t)sample->pwr_temp_x100,
            };
        } else {
            page->samples[i] = chunk->current.samples[chunk_offset];
        }
    }

    nvs_close(handle);
    return ESP_OK;
}

// Boot only, before readers start. Publish metadata last, after all chunks are verified.
static esp_err_t history_migrate_legacy_locked(void)
{
    if (!s_history.partition) return ESP_OK;
    nvs_handle_t target;
    esp_err_t err = history_open(s_history.partition, NVS_READONLY, &target);
    if (err == ESP_OK) {
        AgingHistoryMeta existing;
        size_t size = sizeof(existing);
        err = nvs_get_blob(target, AGING_HISTORY_META_KEY, &existing, &size);
        nvs_close(target);
        if (err != ESP_ERR_NVS_NOT_FOUND) return err; // Existing target is authoritative, even if corrupt.
    } else if (err != ESP_ERR_NVS_NOT_FOUND) return err;

    AgingTempHistoryPage legacy = {0};
    err = history_restore_nvs_locked(NULL, &legacy);
    if (err != ESP_OK || legacy.fault != AGING_TEMP_HISTORY_FAULT_NONE)
        return err != ESP_OK ? err : ESP_FAIL;
    if (!legacy.available) return ESP_OK;

    nvs_handle_t source;
    err = history_open(NULL, NVS_READONLY, &source);
    if (err != ESP_OK) return err;
    err = history_open(s_history.partition, NVS_READWRITE, &target);
    if (err != ESP_OK) { nvs_close(source); return err; }
    AgingHistoryMeta meta = {0};
    size_t size = sizeof(meta);
    err = nvs_get_blob(source, AGING_HISTORY_META_KEY, &meta, &size);
    if (err == ESP_OK) err = nvs_erase_all(target); // Discard any interrupted copy with no metadata.
    AgingHistoryChunkBuffer *chunk = history_boot_chunk_buffer_locked();
    size_t chunk_size = history_chunk_size(meta.version);
    uint32_t end = meta.first_sequence + meta.stored_samples;
    for (uint32_t first = meta.first_sequence / AGING_HISTORY_CHUNK_SAMPLES * AGING_HISTORY_CHUNK_SAMPLES;
         err == ESP_OK && first < end; first += AGING_HISTORY_CHUNK_SAMPLES) {
        char key[8];
        history_chunk_key((first / AGING_HISTORY_CHUNK_SAMPLES) % AGING_HISTORY_CHUNK_COUNT, key);
        size = chunk_size;
        err = nvs_get_blob(source, key, chunk, &size);
        if (err != ESP_OK) break;
        if (size != chunk_size) { err = ESP_FAIL; break; }
        uint32_t crc = history_crc32(chunk, chunk_size);
        err = nvs_set_blob(target, key, chunk, chunk_size);
        size = chunk_size;
        if (err == ESP_OK) err = nvs_get_blob(target, key, chunk, &size);
        if (err == ESP_OK && (size != chunk_size || history_crc32(chunk, chunk_size) != crc)) err = ESP_FAIL;
    }
    if (err == ESP_OK) err = nvs_set_blob(target, AGING_HISTORY_META_KEY, &meta, sizeof(meta));
    if (err == ESP_OK) err = nvs_commit(target);
    nvs_close(source);
    nvs_close(target);
    if (err != ESP_OK) return err; // Keep the complete source on every copy/commit failure.
    AgingTempHistoryPage verified = {0};
    err = history_restore_nvs_locked(s_history.partition, &verified);
    if (err != ESP_OK || !verified.available || verified.fault != AGING_TEMP_HISTORY_FAULT_NONE)
        return err != ESP_OK ? err : ESP_FAIL;
    err = history_clear_legacy();
    if (err != ESP_OK) ESP_LOGE(TAG, "History migration source cleanup failed: %s", esp_err_to_name(err));
    else ESP_LOGI(TAG, "History migrated to %s: %lu points", s_history.partition, (unsigned long)meta.stored_samples);
    return ESP_OK;
}

esp_err_t aging_temp_history_load_boot_cache(void)
{
    esp_err_t err = aging_temp_history_init();
    if (err != ESP_OK) {
        return err;
    }
    if (!history_take_lock()) {
        return ESP_ERR_TIMEOUT;
    }
    // Only app_main calls this, before USB/HTTP tasks can access the cache.
    history_reset_cache_locked();
    err = history_migrate_legacy_locked();
    if (err != ESP_OK) {
        s_history.fault = AGING_TEMP_HISTORY_FAULT_INIT;
        history_release_lock();
        return err;
    }
    AgingTempHistoryPage restored = {0};
    err = history_restore_nvs_locked(s_history.partition, &restored);
    if (err != ESP_OK || restored.fault != AGING_TEMP_HISTORY_FAULT_NONE) {
        s_history.fault = restored.fault != AGING_TEMP_HISTORY_FAULT_NONE
                              ? restored.fault : AGING_TEMP_HISTORY_FAULT_INIT;
        history_release_lock();
        return err != ESP_OK ? err : ESP_FAIL;
    }
    s_history.available = restored.available;
    s_history.pwr_temp_enabled = restored.pwr_temp_history_enabled;
    s_history.capacity = restored.capacity_samples;
    s_history.count = restored.stored_samples;
    s_history.total_samples = restored.total_samples;
    s_history.write_index = s_history.capacity ? s_history.count % s_history.capacity : 0;
    s_history.requested_samples = restored.requested_samples;
    s_history.interval_s = restored.interval_s;
    s_history.first_elapsed_s = restored.first_elapsed_s;
    s_history.last_elapsed_s = restored.last_elapsed_s;
    s_history.mode = restored.mode;
    s_history.complete = restored.complete;
    s_history.capacity_limited = restored.capacity_limited;
    s_history.wrapped = restored.wrapped;
    // A restored snapshot is readable, but never resumes sampling or NVS writes.
    ESP_LOGI(TAG, "History cache: 32768 bytes PSRAM, available=%d samples=%lu complete=%d",
             s_history.available, (unsigned long)s_history.count, s_history.complete);
    history_release_lock();
    return ESP_OK;
}

esp_err_t aging_temp_history_get_page(uint32_t offset,
                                      uint32_t limit,
                                      AgingTempHistoryPage *page)
{
    if (page == NULL || limit == 0 || limit > AGING_TEMP_HISTORY_PAGE_MAX_SAMPLES) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(page, 0, sizeof(*page));

    if (history_take_lock()) {
        if (s_history.available || s_history.fault != AGING_TEMP_HISTORY_FAULT_NONE) {
            page->available = s_history.available;
            page->source_psram = true;
            page->running = s_history.sampling;
            page->complete = s_history.complete;
            page->capacity_limited = s_history.capacity_limited;
            page->wrapped = s_history.wrapped;
            page->pwr_temp_history_enabled = s_history.pwr_temp_enabled;
            page->mode = s_history.mode;
            page->fault = s_history.fault;
            page->interval_s = s_history.interval_s;
            page->requested_samples = s_history.requested_samples;
            page->capacity_samples = s_history.capacity;
            page->total_samples = s_history.total_samples;
            page->stored_samples = s_history.count;
            page->first_sequence = history_first_sequence_locked();
            page->first_elapsed_s = s_history.count == 0
                                        ? 0
                                        : s_history.first_elapsed_s;
            page->last_elapsed_s = s_history.count == 0 ? 0 : s_history.last_elapsed_s;
            page->offset = offset > s_history.count ? s_history.count : offset;
            uint32_t available = s_history.count - page->offset;
            page->count = limit < available ? limit : available;
            if (page->count > 0) {
                page->samples = (AgingTempHistorySample *)heap_caps_malloc(
                    (size_t)page->count * sizeof(AgingTempHistorySample),
                    MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
                if (page->samples == NULL) {
                    history_release_lock();
                    return ESP_ERR_NO_MEM;
                }
                uint32_t first_sequence = page->first_sequence + page->offset;
                for (uint32_t i = 0; i < page->count; ++i) {
                    (void)history_get_sequence_locked(first_sequence + i, &page->samples[i]);
                }
            }
            history_release_lock();
            return ESP_OK;
        }
        // Query paths must never access NVS from a caller's potentially external stack.
        page->source_psram = true;
        history_release_lock();
        return ESP_OK;
    }

    return ESP_ERR_TIMEOUT;
}

void aging_temp_history_free_page(AgingTempHistoryPage *page)
{
    if (page != NULL) {
        free(page->samples);
        page->samples = NULL;
        page->count = 0;
    }
}
