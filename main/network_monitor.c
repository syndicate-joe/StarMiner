#include "network_monitor.h"

#include <ctype.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "http_client/http_client.h"
#include "connect.h"
#include "nvs_config.h"

static const char *TAG = "network_monitor";

#define BLOCK_CONFIRM_LOG_PREFIX "[BLOCK_CONFIRM]"
#define BLOCK_CONFIRM_HASH_HEX_LEN 65
#define BLOCK_CONFIRM_API_URL_MAX_LEN 160
#define BLOCK_CONFIRM_TIME_STRING_LEN 24
#define BLOCK_CONFIRM_HTTP_TIMEOUT_MS 5000
#define BLOCK_CONFIRM_REGULAR_INTERVAL_MS (10ULL * 60ULL * 1000ULL)
#define BLOCK_CONFIRM_FAST_INTERVAL_MS (10ULL * 1000ULL)
#define BLOCK_CONFIRM_SLOW_INTERVAL_MS (60ULL * 1000ULL)
#define BLOCK_CONFIRM_FAST_WINDOW_MS (10ULL * 60ULL * 1000ULL)
#define BLOCK_CONFIRM_TOTAL_WINDOW_MS (60ULL * 60ULL * 1000ULL)
#define BLOCK_CONFIRM_RETRY_INTERVAL_MS (10ULL * 1000ULL)
#define BLOCK_CONFIRM_HEART_RETRY_MS (5ULL * 1000ULL)
#define BLOCK_CONFIRM_CANDIDATE_RING_SIZE 3
#define BLOCK_CONFIRM_HEIGHT_FALLBACK_RANGE 1
#define BLOCK_CONFIRM_HASH_CACHE_SIZE (BLOCK_CONFIRM_CANDIDATE_RING_SIZE * 3)
#define NETWORK_MONITOR_TASK_STACK_BYTES 8192

#define BLOCK_CONFIRM_LOCAL_CHAIN_DEBUG 0

typedef struct chain_api_profile chain_api_profile_t;
typedef int (*chain_tip_query_fn)(const chain_api_profile_t *api, uint32_t *height, int *http_status);
typedef int (*chain_hash_query_fn)(const chain_api_profile_t *api,
                                   uint32_t height,
                                   char hash[BLOCK_CONFIRM_HASH_HEX_LEN],
                                   int *http_status);

struct chain_api_profile {
    const char *name;
    const char *base_url;
    chain_tip_query_fn query_tip;
    chain_hash_query_fn query_hash;
};

typedef struct {
    bool valid;
    uint32_t height;
    char hash[BLOCK_CONFIRM_HASH_HEX_LEN];
    int http_status;
} block_hash_cache_entry_t;

typedef struct {
    bool in_use;
    bool confirmed;
    bool not_on_main_chain;
    bool expired;
    bool query_error;
    bool heart_pending;
    uint32_t slot;
    uint64_t sequence;
    char last_chain_hash[BLOCK_CONFIRM_HASH_HEX_LEN];
    uint32_t candidate_height;
    uint32_t confirmed_height;
    char candidate_hash[BLOCK_CONFIRM_HASH_HEX_LEN];
    double nonce_diff;
    uint64_t candidate_found_ms;
    time_t candidate_found_utc;
    uint64_t last_check_ms;
    uint64_t next_check_ms;
    uint64_t next_heart_ms;
    uint32_t confirm_rounds;
    char heart_reason[24];
} block_candidate_state_t;

typedef struct {
    uint32_t last_chain_height;
    uint64_t next_tip_check_ms;
    block_candidate_state_t candidates[BLOCK_CONFIRM_CANDIDATE_RING_SIZE];
    block_hash_cache_entry_t hash_cache[BLOCK_CONFIRM_HASH_CACHE_SIZE];
    uint32_t next_slot;
    uint32_t next_hash_cache_slot;
    uint64_t next_sequence;
} block_confirm_state_t;

typedef struct {
    GlobalState *state;
    network_probe_state_t probe;
    block_confirm_state_t block;
    TaskHandle_t task;
    const chain_api_profile_t *active_api;
} network_monitor_ctx_t;

static network_monitor_ctx_t *s_ctx = NULL;

static uint64_t monitor_now_ms(void)
{
    return (uint64_t)(esp_timer_get_time() / 1000ULL);
}

static bool network_ready(const network_monitor_ctx_t *ctx)
{
    if (!ctx || !ctx->state) {
        return false;
    }
    const SystemModule *module = &ctx->state->SYSTEM_MODULE;
    if (module->is_firmware_update) {
        return false;
    }
    return module->is_connected && module->ip_addr_str[0] != '\0';
}

static void network_monitor_update_wifi_rssi(network_monitor_ctx_t *ctx, bool ready)
{
    if (!ctx || !ctx->state) {
        return;
    }

    int8_t rssi = -128;
    if (ready && get_wifi_current_rssi(&rssi) != ESP_OK) {
        rssi = -128;
    }
    ctx->state->SYSTEM_MODULE.wifi_rssi_dbm = rssi;
}

static bool block_confirm_parse_timezone_offset_seconds(const char *tz, int *offset_seconds)
{
    if (!offset_seconds) {
        return false;
    }
    *offset_seconds = 0;
    if (!tz || !*tz) {
        return true;
    }

    if (strcasecmp(tz, "Asia/Shanghai") == 0 ||
        strcasecmp(tz, "PRC") == 0 ||
        strcasecmp(tz, "CST") == 0) {
        *offset_seconds = 8 * 3600;
        return true;
    }

    bool all_digit = true;
    for (const char *c = tz; *c; ++c) {
        if (!isdigit((unsigned char)*c)) {
            all_digit = false;
            break;
        }
    }
    if (all_digit) {
        int code = atoi(tz);
        if (code >= 1 && code <= 8) {
            *offset_seconds = code * 3600;
            return true;
        }
        if (code >= 9 && code <= 16) {
            *offset_seconds = -(code - 8) * 3600;
            return true;
        }
    }

    const char *p = tz;
    if (strncasecmp(p, "UTC", 3) == 0 || strncasecmp(p, "GMT", 3) == 0) {
        p += 3;
    }
    while (*p == ' ') {
        p++;
    }
    if (*p == '\0') {
        *offset_seconds = 0;
        return true;
    }

    int sign = 1;
    if (*p == '+') {
        p++;
    } else if (*p == '-') {
        sign = -1;
        p++;
    } else {
        return false;
    }

    char *endptr = NULL;
    long hour = strtol(p, &endptr, 10);
    if (endptr == p || hour < 0 || hour > 14) {
        return false;
    }
    p = endptr;

    long minute = 0;
    if (*p == ':') {
        p++;
        minute = strtol(p, &endptr, 10);
        if (endptr == p || minute < 0 || minute > 59) {
            return false;
        }
        p = endptr;
    } else if (*p != '\0') {
        if (isdigit((unsigned char)p[0]) && isdigit((unsigned char)p[1]) && p[2] == '\0') {
            minute = (p[0] - '0') * 10 + (p[1] - '0');
            if (minute > 59) {
                return false;
            }
            p += 2;
        } else {
            return false;
        }
    }

    if (*p != '\0') {
        return false;
    }

    *offset_seconds = sign * (int)(hour * 3600 + minute * 60);
    return true;
}

static int block_confirm_get_timezone_offset_seconds(void)
{
    int offset_seconds = 0;
    char *tz = nvs_config_get_string(NVS_CONFIG_COMMON_TIMEZONE);
    if (tz && *tz && !block_confirm_parse_timezone_offset_seconds(tz, &offset_seconds)) {
        ESP_LOGW(TAG, BLOCK_CONFIRM_LOG_PREFIX " timezone parse failed: %s, fallback UTC", tz);
        offset_seconds = 0;
    }
    if (tz) {
        free(tz);
    }
    return offset_seconds;
}

static void block_confirm_format_local_time(time_t utc_time, char *out, size_t out_len)
{
    if (!out || out_len == 0) {
        return;
    }
    out[0] = '\0';

    int offset_seconds = block_confirm_get_timezone_offset_seconds();
    time_t local_time = utc_time + offset_seconds;
    struct tm tm_local = {0};
    gmtime_r(&local_time, &tm_local);
    if (strftime(out, out_len, "%Y-%m-%d %H:%M:%S", &tm_local) == 0) {
        out[0] = '\0';
    }
}

static bool block_candidate_active(const block_candidate_state_t *candidate)
{
    return candidate && candidate->in_use && !candidate->confirmed && !candidate->not_on_main_chain && !candidate->expired;
}

static uint64_t elapsed_since_ms(uint64_t now, uint64_t since)
{
    return (now >= since) ? (now - since) : 0;
}

static uint64_t block_confirm_candidate_elapsed_ms(const block_candidate_state_t *candidate, uint64_t now)
{
    return candidate ? elapsed_since_ms(now, candidate->candidate_found_ms) : 0;
}

static bool block_confirm_candidate_expired(const block_candidate_state_t *candidate, uint64_t now)
{
    return block_confirm_candidate_elapsed_ms(candidate, now) >= BLOCK_CONFIRM_TOTAL_WINDOW_MS;
}

static uint64_t block_confirm_candidate_interval_ms(const block_candidate_state_t *candidate, uint64_t now)
{
    uint64_t elapsed = block_confirm_candidate_elapsed_ms(candidate, now);
    return elapsed < BLOCK_CONFIRM_FAST_WINDOW_MS ? BLOCK_CONFIRM_FAST_INTERVAL_MS
                                                  : BLOCK_CONFIRM_SLOW_INTERVAL_MS;
}

static const char *block_confirm_status(const block_candidate_state_t *candidate)
{
    if (!candidate || !candidate->in_use) {
        return "idle";
    }
    if (candidate->confirmed) {
        return "onchain_success";
    }
    if (candidate->not_on_main_chain) {
        return "onchain_failed";
    }
    if (candidate->expired) {
        return "onchain_failed";
    }
    if (candidate->query_error) {
        return "onchain_pre";
    }
    if (candidate->in_use) {
        return "onchain_pre";
    }
    return "idle";
}

static void block_confirm_mark_heart_pending(block_candidate_state_t *candidate, const char *reason)
{
    if (!candidate) {
        return;
    }
    candidate->heart_pending = true;
    candidate->next_heart_ms = 0;
    snprintf(candidate->heart_reason, sizeof(candidate->heart_reason), "%s", reason ? reason : "unknown");
    ESP_LOGW(TAG, BLOCK_CONFIRM_LOG_PREFIX " heart pending slot=%" PRIu32 " seq=%" PRIu64 " reason=%s",
             candidate->slot, candidate->sequence, candidate->heart_reason);
}

static bool block_confirm_append_candidate_json(cJSON *blocks_json, const block_candidate_state_t *candidate)
{
    if (!blocks_json || !candidate || !candidate->in_use) {
        return false;
    }

    cJSON *item = cJSON_CreateObject();
    if (!item) {
        return false;
    }

    char trigger_time[BLOCK_CONFIRM_TIME_STRING_LEN] = {0};
    block_confirm_format_local_time(candidate->candidate_found_utc, trigger_time, sizeof(trigger_time));
    cJSON_AddStringToObject(item, "status", block_confirm_status(candidate));
    cJSON_AddNumberToObject(item, "height", candidate->confirmed_height > 0 ? candidate->confirmed_height : candidate->candidate_height);
    cJSON_AddNumberToObject(item, "nonce_diff", (uint64_t)candidate->nonce_diff);
    cJSON_AddStringToObject(item, "time", trigger_time);
    cJSON_AddItemToArray(blocks_json, item);
    return true;
}

static bool block_confirm_has_active_candidate(const block_confirm_state_t *block)
{
    if (!block) {
        return false;
    }
    for (size_t i = 0; i < BLOCK_CONFIRM_CANDIDATE_RING_SIZE; i++) {
        if (block_candidate_active(&block->candidates[i])) {
            return true;
        }
    }
    return false;
}

static bool block_confirm_has_due_candidate(const block_confirm_state_t *block, uint64_t now)
{
    if (!block) {
        return false;
    }
    for (size_t i = 0; i < BLOCK_CONFIRM_CANDIDATE_RING_SIZE; i++) {
        const block_candidate_state_t *candidate = &block->candidates[i];
        if (block_candidate_active(candidate) && (candidate->next_check_ms == 0 || now >= candidate->next_check_ms)) {
            return true;
        }
    }
    return false;
}

static uint64_t block_confirm_next_due_ms(const block_confirm_state_t *block, uint64_t fallback_ms)
{
    if (!block) {
        return fallback_ms;
    }

    uint64_t next_due = 0;
    for (size_t i = 0; i < BLOCK_CONFIRM_CANDIDATE_RING_SIZE; i++) {
        const block_candidate_state_t *candidate = &block->candidates[i];
        if (!block_candidate_active(candidate)) {
            continue;
        }
        if (candidate->next_check_ms == 0) {
            return 0;
        }
        if (next_due == 0 || candidate->next_check_ms < next_due) {
            next_due = candidate->next_check_ms;
        }
    }

    return next_due > 0 ? next_due : fallback_ms;
}

void network_monitor_reset_block_confirm(void)
{
    if (!s_ctx) {
        return;
    }
    memset(&s_ctx->block, 0, sizeof(s_ctx->block));
}

static void trim_text(char *text)
{
    if (!text) {
        return;
    }

    char *start = text;
    while (*start && isspace((unsigned char)*start)) {
        start++;
    }
    if (start != text) {
        memmove(text, start, strlen(start) + 1);
    }

    size_t len = strlen(text);
    while (len > 0 && isspace((unsigned char)text[len - 1])) {
        text[--len] = '\0';
    }
}

static int http_get_text(const char *url, char *out, size_t out_len, int *status_code)
{
    if (!url || !out || out_len == 0) {
        return -1;
    }

    out[0] = '\0';
    if (status_code) {
        *status_code = -1;
    }

    esp_http_client_config_t config = {
        .url = url,
        .timeout_ms = BLOCK_CONFIRM_HTTP_TIMEOUT_MS,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .keep_alive_enable = false,
    };
    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (!client) {
        return -2;
    }

    esp_http_client_set_method(client, HTTP_METHOD_GET);
    esp_http_client_set_header(client, "Accept", "text/plain");
    esp_http_client_set_header(client, "Connection", "close");

    esp_err_t err = esp_http_client_open(client, 0);
    if (err != ESP_OK) {
        esp_http_client_cleanup(client);
        return -3;
    }

    int64_t content_len = esp_http_client_fetch_headers(client);
    int http_status = esp_http_client_get_status_code(client);
    if (status_code) {
        *status_code = http_status;
    }

    size_t total = 0;
    size_t max_read = out_len - 1;
    if (content_len > 0 && (uint64_t)content_len < max_read) {
        max_read = (size_t)content_len;
    }

    while (total < max_read) {
        int read_len = esp_http_client_read(client, out + total, max_read - total);
        if (read_len > 0) {
            total += (size_t)read_len;
            if (content_len > 0 && total >= (size_t)content_len) {
                break;
            }
        } else if (read_len == 0) {
            break;
        } else {
            esp_http_client_close(client);
            esp_http_client_cleanup(client);
            return -4;
        }
    }

    out[total] = '\0';
    trim_text(out);
    esp_http_client_close(client);
    esp_http_client_cleanup(client);

    if (http_status != 200) {
        return -5;
    }
    if (total == 0) {
        return -6;
    }
    return 0;
}

static bool parse_height(const char *text, uint32_t *height)
{
    if (!text || !height || text[0] == '\0') {
        return false;
    }

    char *end = NULL;
    unsigned long value = strtoul(text, &end, 10);
    if (end == text || *end != '\0' || value == 0 || value > UINT32_MAX) {
        return false;
    }
    *height = (uint32_t)value;
    return true;
}

static bool is_hash_hex(const char *text)
{
    if (!text || strlen(text) != 64) {
        return false;
    }
    for (int i = 0; i < 64; i++) {
        if (!isxdigit((unsigned char)text[i])) {
            return false;
        }
    }
    return true;
}

static int text_api_query_tip(const chain_api_profile_t *api, uint32_t *height, int *http_status)
{
    if (!api || !api->base_url || !height) {
        return -1;
    }

    char url[BLOCK_CONFIRM_API_URL_MAX_LEN] = {0};
    char response[32] = {0};
    int written = snprintf(url, sizeof(url), "%s/blocks/tip/height", api->base_url);
    if (written <= 0 || written >= (int)sizeof(url)) {
        ESP_LOGW(TAG, BLOCK_CONFIRM_LOG_PREFIX " tip query url too long api=%s", api->name);
        return -2;
    }

    ESP_LOGI(TAG, BLOCK_CONFIRM_LOG_PREFIX " tip query start api=%s url=%s", api->name, url);
    int rc = http_get_text(url, response, sizeof(response), http_status);
    if (rc != 0) {
        ESP_LOGW(TAG, BLOCK_CONFIRM_LOG_PREFIX " tip query failed api=%s rc=%d http=%d",
                 api->name, rc, http_status ? *http_status : -1);
        return rc;
    }
    if (!parse_height(response, height)) {
        ESP_LOGW(TAG, BLOCK_CONFIRM_LOG_PREFIX " tip query parse failed api=%s body=%s", api->name, response);
        return -7;
    }
    ESP_LOGI(TAG, BLOCK_CONFIRM_LOG_PREFIX " tip query ok api=%s height=%" PRIu32, api->name, *height);
    return 0;
}

static int text_api_query_hash(const chain_api_profile_t *api,
                               uint32_t height,
                               char hash[BLOCK_CONFIRM_HASH_HEX_LEN],
                               int *http_status)
{
    if (!api || !api->base_url || !hash) {
        return -1;
    }

    char url[BLOCK_CONFIRM_API_URL_MAX_LEN] = {0};
    char response[BLOCK_CONFIRM_HASH_HEX_LEN + 8] = {0};
    int written = snprintf(url, sizeof(url), "%s/block-height/%" PRIu32, api->base_url, height);
    if (written <= 0 || written >= (int)sizeof(url)) {
        ESP_LOGW(TAG, BLOCK_CONFIRM_LOG_PREFIX " candidate hash url too long api=%s height=%" PRIu32,
                 api->name, height);
        return -2;
    }

    ESP_LOGI(TAG, BLOCK_CONFIRM_LOG_PREFIX " candidate hash query start api=%s height=%" PRIu32 " url=%s",
             api->name, height, url);
    int rc = http_get_text(url, response, sizeof(response), http_status);
    if (rc != 0) {
        ESP_LOGW(TAG, BLOCK_CONFIRM_LOG_PREFIX " candidate hash query failed api=%s height=%" PRIu32 " rc=%d http=%d",
                 api->name, height, rc, http_status ? *http_status : -1);
        return rc;
    }
    if (!is_hash_hex(response)) {
        ESP_LOGW(TAG, BLOCK_CONFIRM_LOG_PREFIX " candidate hash parse failed api=%s height=%" PRIu32 " body=%s",
                 api->name, height, response);
        return -8;
    }
    snprintf(hash, BLOCK_CONFIRM_HASH_HEX_LEN, "%s", response);
    ESP_LOGI(TAG, BLOCK_CONFIRM_LOG_PREFIX " candidate hash query ok api=%s height=%" PRIu32 " hash=%s",
             api->name, height, hash);
    return 0;
}

static bool cloud_api_ready(void)
{
    return http_client_get_status() == HTTP_CLIENT_STATUS_ONLINE;
}

static int cloud_api_query_tip(const chain_api_profile_t *api, uint32_t *height, int *http_status)
{
    if (!api || !height) {
        return -1;
    }
    if (!cloud_api_ready()) {
        if (http_status) {
            *http_status = -1;
        }
        ESP_LOGI(TAG, BLOCK_CONFIRM_LOG_PREFIX " tip query skipped api=%s reason=http_client_not_ready", api->name);
        return HTTP_ERROR_INIT;
    }

    char response[32] = {0};
    ESP_LOGI(TAG, BLOCK_CONFIRM_LOG_PREFIX " tip query start api=%s path=/api/v1/device/blocks/tip/height", api->name);
    http_result_t result = http_get_api("/api/v1/device/blocks/tip/height",
                                        response,
                                        sizeof(response),
                                        BLOCK_CONFIRM_HTTP_TIMEOUT_MS / 1000);
    if (http_status) {
        *http_status = result.http_code;
    }
    if (result.err != HTTP_OK || result.http_code != 200) {
        ESP_LOGW(TAG, BLOCK_CONFIRM_LOG_PREFIX " tip query failed api=%s err=%d http=%d",
                 api->name, result.err, result.http_code);
        return result.err != HTTP_OK ? (int)result.err : -5;
    }

    trim_text(response);
    if (!parse_height(response, height)) {
        ESP_LOGW(TAG, BLOCK_CONFIRM_LOG_PREFIX " tip query parse failed api=%s body=%s", api->name, response);
        return -7;
    }
    ESP_LOGI(TAG, BLOCK_CONFIRM_LOG_PREFIX " tip query ok api=%s height=%" PRIu32, api->name, *height);
    return 0;
}

static int cloud_api_query_hash(const chain_api_profile_t *api,
                                uint32_t height,
                                char hash[BLOCK_CONFIRM_HASH_HEX_LEN],
                                int *http_status)
{
    if (!api || !hash) {
        return -1;
    }
    if (!cloud_api_ready()) {
        if (http_status) {
            *http_status = -1;
        }
        ESP_LOGI(TAG, BLOCK_CONFIRM_LOG_PREFIX " candidate hash query skipped api=%s reason=http_client_not_ready",
                 api->name);
        return HTTP_ERROR_INIT;
    }

    char path[96] = {0};
    char response[BLOCK_CONFIRM_HASH_HEX_LEN + 8] = {0};
    int written = snprintf(path, sizeof(path), "/api/v1/device/block-height/%" PRIu32, height);
    if (written <= 0 || written >= (int)sizeof(path)) {
        ESP_LOGW(TAG, BLOCK_CONFIRM_LOG_PREFIX " candidate hash path too long api=%s height=%" PRIu32,
                 api->name, height);
        return -2;
    }

    ESP_LOGI(TAG, BLOCK_CONFIRM_LOG_PREFIX " candidate hash query start api=%s height=%" PRIu32 " path=%s",
             api->name, height, path);
    http_result_t result = http_get_api(path,
                                        response,
                                        sizeof(response),
                                        BLOCK_CONFIRM_HTTP_TIMEOUT_MS / 1000);
    if (http_status) {
        *http_status = result.http_code;
    }
    if (result.err != HTTP_OK || result.http_code != 200) {
        ESP_LOGW(TAG, BLOCK_CONFIRM_LOG_PREFIX " candidate hash query failed api=%s height=%" PRIu32
                                                   " err=%d http=%d",
                 api->name, height, result.err, result.http_code);
        return result.err != HTTP_OK ? (int)result.err : -5;
    }

    trim_text(response);
    if (!is_hash_hex(response)) {
        ESP_LOGW(TAG, BLOCK_CONFIRM_LOG_PREFIX " candidate hash parse failed api=%s height=%" PRIu32
                                                   " body=%s",
                 api->name, height, response);
        return -8;
    }
    snprintf(hash, BLOCK_CONFIRM_HASH_HEX_LEN, "%s", response);
    ESP_LOGI(TAG, BLOCK_CONFIRM_LOG_PREFIX " candidate hash query ok api=%s height=%" PRIu32 " hash=%s",
             api->name, height, hash);
    return 0;
}

static const chain_api_profile_t CHAIN_API_PROFILES[] = {
#if BLOCK_CONFIRM_LOCAL_CHAIN_DEBUG
    {
        .name = "local-public-pool",
        .base_url = "http://192.168.31.235:23334/api",
        .query_tip = text_api_query_tip,
        .query_hash = text_api_query_hash,
    },
#else
    {
        .name = "cloud-http",
        .base_url = "http-client",
        .query_tip = cloud_api_query_tip,
        .query_hash = cloud_api_query_hash,
    },
    {
        .name = "mempool",
        .base_url = "https://mempool.space/api",
        .query_tip = text_api_query_tip,
        .query_hash = text_api_query_hash,
    },
    {
        .name = "blockstream",
        .base_url = "https://blockstream.info/api",
        .query_tip = text_api_query_tip,
        .query_hash = text_api_query_hash,
    },
#endif
};

static int query_tip_height(network_monitor_ctx_t *ctx, uint32_t *height, int *http_status)
{
    int last_rc = -1;
    int last_status = -1;

    for (size_t i = 0; i < sizeof(CHAIN_API_PROFILES) / sizeof(CHAIN_API_PROFILES[0]); i++) {
        const chain_api_profile_t *api = &CHAIN_API_PROFILES[i];
        int api_status = -1;
        int rc = api->query_tip(api, height, &api_status);
        last_rc = rc;
        last_status = api_status;
        if (rc == 0) {
            if (ctx) {
                ctx->active_api = api;
            }
            if (http_status) {
                *http_status = api_status;
            }
            return 0;
        }
    }

    if (http_status) {
        *http_status = last_status;
    }
    return last_rc;
}

static int query_height_hash(network_monitor_ctx_t *ctx,
                             uint32_t height,
                             char hash[BLOCK_CONFIRM_HASH_HEX_LEN],
                             int *http_status)
{
    int last_rc = -1;
    int last_status = -1;
    const chain_api_profile_t *active_api = ctx ? ctx->active_api : NULL;

    if (active_api) {
        int api_status = -1;
        int rc = active_api->query_hash(active_api, height, hash, &api_status);
        if (rc == 0) {
            if (http_status) {
                *http_status = api_status;
            }
            return 0;
        }
        last_rc = rc;
        last_status = api_status;
    }

    for (size_t i = 0; i < sizeof(CHAIN_API_PROFILES) / sizeof(CHAIN_API_PROFILES[0]); i++) {
        const chain_api_profile_t *api = &CHAIN_API_PROFILES[i];
        if (api == active_api) {
            continue;
        }

        int api_status = -1;
        int rc = api->query_hash(api, height, hash, &api_status);
        last_rc = rc;
        last_status = api_status;
        if (rc == 0) {
            if (ctx) {
                ctx->active_api = api;
            }
            if (http_status) {
                *http_status = api_status;
            }
            return 0;
        }
    }

    if (http_status) {
        *http_status = last_status;
    }
    return last_rc;
}

static bool block_confirm_hash_cache_get(const block_confirm_state_t *block,
                                         uint32_t height,
                                         char hash[BLOCK_CONFIRM_HASH_HEX_LEN],
                                         int *http_status)
{
    if (!block || !hash || height == 0) {
        return false;
    }

    for (size_t i = 0; i < BLOCK_CONFIRM_HASH_CACHE_SIZE; i++) {
        const block_hash_cache_entry_t *entry = &block->hash_cache[i];
        if (!entry->valid || entry->height != height) {
            continue;
        }

        snprintf(hash, BLOCK_CONFIRM_HASH_HEX_LEN, "%s", entry->hash);
        if (http_status) {
            *http_status = entry->http_status;
        }
        ESP_LOGI(TAG, BLOCK_CONFIRM_LOG_PREFIX " hash cache hit height=%" PRIu32 " hash=%s",
                 height, hash);
        return true;
    }
    return false;
}

static void block_confirm_hash_cache_put(block_confirm_state_t *block,
                                         uint32_t height,
                                         const char *hash,
                                         int http_status)
{
    if (!block || !hash || height == 0 || hash[0] == '\0') {
        return;
    }

    block_hash_cache_entry_t *entry = NULL;
    for (size_t i = 0; i < BLOCK_CONFIRM_HASH_CACHE_SIZE; i++) {
        if (block->hash_cache[i].valid && block->hash_cache[i].height == height) {
            entry = &block->hash_cache[i];
            break;
        }
    }
    if (!entry) {
        uint32_t slot = block->next_hash_cache_slot % BLOCK_CONFIRM_HASH_CACHE_SIZE;
        entry = &block->hash_cache[slot];
        block->next_hash_cache_slot = (slot + 1) % BLOCK_CONFIRM_HASH_CACHE_SIZE;
    }

    entry->valid = true;
    entry->height = height;
    snprintf(entry->hash, sizeof(entry->hash), "%s", hash);
    entry->http_status = http_status;
    ESP_LOGI(TAG, BLOCK_CONFIRM_LOG_PREFIX " hash cache put height=%" PRIu32 " hash=%s",
             height, entry->hash);
}

static int block_confirm_get_height_hash(network_monitor_ctx_t *ctx,
                                         uint32_t height,
                                         char hash[BLOCK_CONFIRM_HASH_HEX_LEN],
                                         int *http_status,
                                         bool *from_cache)
{
    if (from_cache) {
        *from_cache = false;
    }
    if (!ctx || !hash) {
        return -1;
    }

    if (block_confirm_hash_cache_get(&ctx->block, height, hash, http_status)) {
        if (from_cache) {
            *from_cache = true;
        }
        return 0;
    }

    int rc = query_height_hash(ctx, height, hash, http_status);
    if (rc == 0) {
        block_confirm_hash_cache_put(&ctx->block,
                                     height,
                                     hash,
                                     http_status ? *http_status : 200);
    }
    return rc;
}

static bool block_confirm_candidate_height_for_offset(uint32_t base_height,
                                                      int8_t offset,
                                                      uint32_t tip_height,
                                                      uint32_t *height)
{
    if (!height || base_height == 0) {
        return false;
    }
    if (offset > BLOCK_CONFIRM_HEIGHT_FALLBACK_RANGE || offset < -BLOCK_CONFIRM_HEIGHT_FALLBACK_RANGE) {
        return false;
    }

    int64_t candidate_height = (int64_t)base_height + offset;
    if (candidate_height <= 0 || candidate_height > UINT32_MAX) {
        return false;
    }
    if ((uint32_t)candidate_height > tip_height) {
        return false;
    }

    *height = (uint32_t)candidate_height;
    return true;
}

static const int8_t *block_confirm_height_offsets(size_t *count)
{
    static const int8_t offsets[] = {0, -1, 1};
    if (count) {
        *count = sizeof(offsets) / sizeof(offsets[0]);
    }
    return offsets;
}

void network_monitor_record_block_candidate(const bm_job *job,
                                            uint32_t nonce,
                                            uint32_t rolled_version,
                                            double diff,
                                            double network_diff,
                                            uint32_t candidate_height)
{
    if (!s_ctx || !job) {
        return;
    }

    block_confirm_state_t *block = &s_ctx->block;
    char hash[BLOCK_CONFIRM_HASH_HEX_LEN] = {0};
    calculate_block_hash_hex(job, nonce, rolled_version, hash);

    uint64_t now = monitor_now_ms();
    if (candidate_height == 0 && block->last_chain_height > 0) {
        candidate_height = block->last_chain_height + 1;
    }

    uint32_t slot = block->next_slot % BLOCK_CONFIRM_CANDIDATE_RING_SIZE;
    bool update_existing_height = false;
    for (size_t i = 0; i < BLOCK_CONFIRM_CANDIDATE_RING_SIZE; i++) {
        block_candidate_state_t *item = &block->candidates[i];
        if (item->in_use && item->candidate_height == candidate_height) {
            slot = item->slot;
            update_existing_height = true;
            break;
        }
    }

    block_candidate_state_t *candidate = &block->candidates[slot];
    bool keep_active_window = update_existing_height && block_candidate_active(candidate);
    block_candidate_state_t previous_candidate = {0};
    if (keep_active_window) {
        previous_candidate = *candidate;
    }

    if (update_existing_height) {
        ESP_LOGW(TAG, BLOCK_CONFIRM_LOG_PREFIX
                      " PRE_FOUND ring update slot=%" PRIu32 " old_seq=%" PRIu64 " height=%" PRIu32 " old_hash=%s",
                 candidate->slot, candidate->sequence, candidate->candidate_height, candidate->candidate_hash);
    } else if (block_candidate_active(candidate)) {
        ESP_LOGW(TAG, BLOCK_CONFIRM_LOG_PREFIX
                      " PRE_FOUND ring overwrite slot=%" PRIu32 " old_seq=%" PRIu64 " old_height=%" PRIu32 " old_hash=%s",
                 candidate->slot, candidate->sequence, candidate->candidate_height, candidate->candidate_hash);
    }

    memset(candidate, 0, sizeof(*candidate));
    candidate->in_use = true;
    candidate->slot = slot;
    candidate->sequence = ++block->next_sequence;
    candidate->candidate_height = candidate_height;
    snprintf(candidate->candidate_hash, sizeof(candidate->candidate_hash), "%s", hash);
    candidate->nonce_diff = diff > 0 ? diff : 0.0;
    candidate->candidate_found_ms = now;
    candidate->candidate_found_utc = time(NULL);
    if (keep_active_window) {
        candidate->candidate_found_ms = previous_candidate.candidate_found_ms;
        candidate->candidate_found_utc = previous_candidate.candidate_found_utc;
        candidate->last_check_ms = previous_candidate.last_check_ms;
        candidate->next_check_ms = previous_candidate.next_check_ms;
        candidate->next_heart_ms = previous_candidate.next_heart_ms;
        candidate->confirm_rounds = previous_candidate.confirm_rounds;
        candidate->query_error = previous_candidate.query_error;
        candidate->heart_pending = previous_candidate.heart_pending;
        snprintf(candidate->heart_reason, sizeof(candidate->heart_reason), "%s", previous_candidate.heart_reason);
        snprintf(candidate->last_chain_hash, sizeof(candidate->last_chain_hash), "%s", previous_candidate.last_chain_hash);
    }
    if (!update_existing_height) {
        block->next_slot = (slot + 1) % BLOCK_CONFIRM_CANDIDATE_RING_SIZE;
    }
    block->next_tip_check_ms = 0;
    if (!keep_active_window) {
        block_confirm_mark_heart_pending(candidate, "pre_found");
    }

    ESP_LOGW(TAG,
             BLOCK_CONFIRM_LOG_PREFIX
             " PRE_FOUND slot=%" PRIu32 " seq=%" PRIu64 " height=%" PRIu32 " hash=%s nonce=%" PRIu32
             " diff=%" PRIu64 " network=%" PRIu64 " keep_window=%d rounds=%" PRIu32,
             candidate->slot,
             candidate->sequence,
             candidate->candidate_height,
             candidate->candidate_hash,
             nonce,
             (diff > 0) ? (uint64_t)diff : 0,
             (network_diff > 0) ? (uint64_t)network_diff : 0,
             keep_active_window ? 1 : 0,
             candidate->confirm_rounds);
}

static void block_confirm_publish_pending_heart(network_monitor_ctx_t *ctx, uint64_t now, bool ready)
{
    if (!ctx) {
        return;
    }

    block_candidate_state_t *candidate = NULL;
    for (size_t i = 0; i < BLOCK_CONFIRM_CANDIDATE_RING_SIZE; i++) {
        block_candidate_state_t *item = &ctx->block.candidates[i];
        if (!item->in_use || !item->heart_pending || (item->next_heart_ms > 0 && now < item->next_heart_ms)) {
            continue;
        }
        if (!candidate || item->sequence < candidate->sequence) {
            candidate = item;
        }
    }

    if (!candidate) {
        return;
    }

    if (!ready) {
        candidate->next_heart_ms = now + BLOCK_CONFIRM_HEART_RETRY_MS;
        return;
    }

    const char *reason = candidate->heart_reason[0] ? candidate->heart_reason : block_confirm_status(candidate);
    ESP_LOGW(TAG, BLOCK_CONFIRM_LOG_PREFIX " heart publish start slot=%" PRIu32 " seq=%" PRIu64 " reason=%s",
             candidate->slot, candidate->sequence, reason);
    (void)http_set_task_short_heart();
    int rc = http_client_publish_heart_now(0);
    if (rc == 0) {
        candidate->heart_pending = false;
        candidate->next_heart_ms = 0;
        ESP_LOGW(TAG, BLOCK_CONFIRM_LOG_PREFIX " heart publish ok slot=%" PRIu32 " seq=%" PRIu64 " reason=%s",
                 candidate->slot, candidate->sequence, reason);
    } else {
        candidate->next_heart_ms = now + BLOCK_CONFIRM_HEART_RETRY_MS;
        ESP_LOGW(TAG, BLOCK_CONFIRM_LOG_PREFIX " heart publish failed slot=%" PRIu32 " seq=%" PRIu64
                                               " rc=%d retry_ms=%" PRIu64,
                 candidate->slot, candidate->sequence, rc, candidate->next_heart_ms);
    }
}

static void block_confirm_poll(network_monitor_ctx_t *ctx, uint64_t now, bool ready)
{
    if (!ctx || !ready) {
        return;
    }

    block_confirm_state_t *block = &ctx->block;
    for (size_t i = 0; i < BLOCK_CONFIRM_CANDIDATE_RING_SIZE; i++) {
        block_candidate_state_t *candidate = &block->candidates[i];
        if (!block_candidate_active(candidate)) {
            continue;
        }
        if (block_confirm_candidate_expired(candidate, now)) {
            candidate->expired = true;
            candidate->not_on_main_chain = true;
            candidate->next_check_ms = now + BLOCK_CONFIRM_REGULAR_INTERVAL_MS;
            block_confirm_mark_heart_pending(candidate, "expired");
            ESP_LOGW(TAG, BLOCK_CONFIRM_LOG_PREFIX " EXPIRED slot=%" PRIu32 " seq=%" PRIu64
                                                   " height=%" PRIu32 " rounds=%" PRIu32 " elapsed=%" PRIu64,
                     candidate->slot,
                     candidate->sequence,
                     candidate->candidate_height,
                     candidate->confirm_rounds,
                     elapsed_since_ms(now, candidate->candidate_found_ms));
        }
    }

    bool active_candidate = block_confirm_has_active_candidate(block);
    bool due_candidate = block_confirm_has_due_candidate(block, now);
    if (block->next_tip_check_ms > 0 && now < block->next_tip_check_ms && !due_candidate) {
        return;
    }

    int http_status = -1;
    uint32_t tip_height = 0;
    int rc = query_tip_height(ctx, &tip_height, &http_status);
    if (rc != 0) {
        block->next_tip_check_ms = now + BLOCK_CONFIRM_RETRY_INTERVAL_MS;
        for (size_t i = 0; i < BLOCK_CONFIRM_CANDIDATE_RING_SIZE; i++) {
            block_candidate_state_t *candidate = &block->candidates[i];
            if (!block_candidate_active(candidate)) {
                continue;
            }
            candidate->last_check_ms = now;
            candidate->query_error = true;
            candidate->next_check_ms = now + BLOCK_CONFIRM_RETRY_INTERVAL_MS;
            block_confirm_mark_heart_pending(candidate, "query_error");
        }
        return;
    }

    block->last_chain_height = tip_height;

    if (!active_candidate) {
        block->next_tip_check_ms = now + BLOCK_CONFIRM_REGULAR_INTERVAL_MS;
        return;
    }

    for (size_t i = 0; i < BLOCK_CONFIRM_CANDIDATE_RING_SIZE; i++) {
        block_candidate_state_t *candidate = &block->candidates[i];
        if (!block_candidate_active(candidate)) {
            continue;
        }
        if (candidate->next_check_ms > 0 && now < candidate->next_check_ms) {
            continue;
        }

        uint32_t candidate_slot = candidate->slot;
        uint64_t candidate_sequence = candidate->sequence;
        uint32_t candidate_height = candidate->candidate_height;
        uint64_t candidate_found_ms = candidate->candidate_found_ms;
        char candidate_hash[BLOCK_CONFIRM_HASH_HEX_LEN] = {0};
        snprintf(candidate_hash, sizeof(candidate_hash), "%s", candidate->candidate_hash);

        candidate->last_check_ms = now;
        candidate->query_error = false;
        candidate->confirm_rounds++;

        ESP_LOGI(TAG, BLOCK_CONFIRM_LOG_PREFIX " confirm poll slot=%" PRIu32 " seq=%" PRIu64
                                               " round=%" PRIu32 " height=%" PRIu32
                                               " candidate=%" PRIu32 " elapsed=%" PRIu64,
                 candidate_slot,
                 candidate_sequence,
                 candidate->confirm_rounds,
                 tip_height,
                 candidate_height,
                 elapsed_since_ms(now, candidate_found_ms));

        size_t offset_count = 0;
        const int8_t *offsets = block_confirm_height_offsets(&offset_count);
        bool attempted = false;
        bool any_hash_ok = false;
        bool matched = false;
        bool stale_result = false;

        for (size_t j = 0; j < offset_count; j++) {
            uint32_t query_height = 0;
            if (!block_confirm_candidate_height_for_offset(candidate_height,
                                                           offsets[j],
                                                           tip_height,
                                                           &query_height)) {
                continue;
            }

            char chain_hash[BLOCK_CONFIRM_HASH_HEX_LEN] = {0};
            int hash_http_status = -1;
            bool hash_from_cache = false;
            attempted = true;
            rc = block_confirm_get_height_hash(ctx,
                                               query_height,
                                               chain_hash,
                                               &hash_http_status,
                                               &hash_from_cache);

            if (!block_candidate_active(candidate) ||
                candidate->slot != candidate_slot ||
                candidate->sequence != candidate_sequence) {
                ESP_LOGW(TAG, BLOCK_CONFIRM_LOG_PREFIX
                              " stale hash query result discarded slot=%" PRIu32 " seq=%" PRIu64
                              " query_height=%" PRIu32 " current_seq=%" PRIu64,
                         candidate_slot,
                         candidate_sequence,
                         query_height,
                         candidate->sequence);
                stale_result = true;
                break;
            }

            if (rc != 0) {
                continue;
            }

            any_hash_ok = true;
            candidate->query_error = false;
            snprintf(candidate->last_chain_hash, sizeof(candidate->last_chain_hash), "%s", chain_hash);
            ESP_LOGW(TAG, BLOCK_CONFIRM_LOG_PREFIX " candidate hash query ok slot=%" PRIu32 " seq=%" PRIu64
                                                   " query_height=%" PRIu32 " candidate_height=%" PRIu32
                                                   " source=%s"
                                                   " chain_hash=%s candidate_hash=%s",
                     candidate_slot,
                     candidate_sequence,
                     query_height,
                     candidate_height,
                     hash_from_cache ? "cache" : "api",
                     candidate->last_chain_hash,
                     candidate_hash);

            if (strcmp(candidate_hash, chain_hash) == 0) {
                candidate->confirmed = true;
                candidate->confirmed_height = query_height;
                candidate->next_check_ms = now + BLOCK_CONFIRM_REGULAR_INTERVAL_MS;
                block_confirm_mark_heart_pending(candidate, "confirmed");
                ESP_LOGW(TAG, BLOCK_CONFIRM_LOG_PREFIX " CONFIRMED slot=%" PRIu32 " seq=%" PRIu64
                                                       " height=%" PRIu32 " candidate_height=%" PRIu32 " hash=%s",
                         candidate->slot,
                         candidate->sequence,
                         candidate->confirmed_height,
                         candidate->candidate_height,
                         candidate->candidate_hash);
                matched = true;
                break;
            }
        }

        if (matched) {
            continue;
        }

        if (stale_result) {
            continue;
        }

        if (!attempted) {
            candidate->next_check_ms = now + block_confirm_candidate_interval_ms(candidate, now);
            continue;
        }

        if (!any_hash_ok) {
            candidate->query_error = true;
            candidate->next_check_ms = now + BLOCK_CONFIRM_RETRY_INTERVAL_MS;
            block_confirm_mark_heart_pending(candidate, "query_error");
            continue;
        }

        if (block_confirm_candidate_expired(candidate, now)) {
            candidate->not_on_main_chain = true;
            candidate->next_check_ms = now + BLOCK_CONFIRM_REGULAR_INTERVAL_MS;
            block_confirm_mark_heart_pending(candidate, "not_on_main_chain");
            ESP_LOGW(TAG, BLOCK_CONFIRM_LOG_PREFIX " NOT_ON_MAIN_CHAIN slot=%" PRIu32 " seq=%" PRIu64
                                                   " height=%" PRIu32 " rounds=%" PRIu32
                                                   " candidate_hash=%s chain_hash=%s",
                     candidate->slot,
                     candidate->sequence,
                     candidate->candidate_height,
                     candidate->confirm_rounds,
                     candidate->candidate_hash,
                     candidate->last_chain_hash);
            continue;
        }

        candidate->next_check_ms = now + block_confirm_candidate_interval_ms(candidate, now);
    }

    block->next_tip_check_ms = block_confirm_has_active_candidate(block)
                                   ? block_confirm_next_due_ms(block, now + BLOCK_CONFIRM_FAST_INTERVAL_MS)
                                   : now + BLOCK_CONFIRM_REGULAR_INTERVAL_MS;
}

void network_monitor_append_heart_json(cJSON *root)
{
    if (!root) {
        return;
    }

    cJSON *blocks_json = cJSON_CreateArray();
    if (!blocks_json) {
        return;
    }

    if (s_ctx) {
        uint64_t upper_sequence = UINT64_MAX;
        for (size_t count = 0; count < BLOCK_CONFIRM_CANDIDATE_RING_SIZE; count++) {
            block_candidate_state_t *selected = NULL;
            for (size_t i = 0; i < BLOCK_CONFIRM_CANDIDATE_RING_SIZE; i++) {
                block_candidate_state_t *candidate = &s_ctx->block.candidates[i];
                if (!candidate->in_use || candidate->sequence >= upper_sequence) {
                    continue;
                }
                if (!selected || candidate->sequence > selected->sequence) {
                    selected = candidate;
                }
            }
            if (!selected) {
                break;
            }

            upper_sequence = selected->sequence;
            block_confirm_append_candidate_json(blocks_json, selected);
        }
    }

    cJSON_AddItemToObject(root, "blocks", blocks_json);
}

bool network_monitor_dns_failed_for(uint64_t now_ms, uint64_t duration_ms)
{
    return s_ctx && network_probe_failed_for(&s_ctx->probe, now_ms, duration_ms);
}

uint64_t network_monitor_dns_failure_ms(uint64_t now_ms)
{
    if (!s_ctx) {
        return 0;
    }
    return network_probe_failure_ms(&s_ctx->probe, now_ms);
}

void network_monitor_reset_dns_probe(void)
{
    if (s_ctx) {
        network_probe_init(&s_ctx->probe);
    }
}

void network_monitor_get_dns_probe_snapshot(network_probe_state_t *out)
{
    if (!out) {
        return;
    }
    memset(out, 0, sizeof(*out));
    if (s_ctx) {
        *out = s_ctx->probe;
    }
}

static void network_monitor_task(void *pvParameters)
{
    network_monitor_ctx_t *ctx = (network_monitor_ctx_t *)pvParameters;
    if (!ctx) {
        vTaskDelete(NULL);
        return;
    }

    ESP_LOGI(TAG, "network monitor task start");
    network_probe_init(&ctx->probe);

    for (;;) {
        uint64_t now = monitor_now_ms();
        bool ready = network_ready(ctx);

        network_monitor_update_wifi_rssi(ctx, ready);
        (void)network_probe_poll_dns(&ctx->probe, now, ready);
        block_confirm_poll(ctx, now, ready);
        block_confirm_publish_pending_heart(ctx, now, ready);

        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

void network_monitor_start(GlobalState *state)
{
    if (!state) {
        return;
    }
    if (s_ctx) {
        ESP_LOGW(TAG, "network monitor already started");
        return;
    }

    network_monitor_ctx_t *ctx = heap_caps_calloc(1, sizeof(network_monitor_ctx_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!ctx) {
        ESP_LOGW(TAG, "network monitor psram ctx alloc failed, fallback internal");
        ctx = heap_caps_calloc(1, sizeof(network_monitor_ctx_t), MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    }
    if (!ctx) {
        ESP_LOGE(TAG, "network monitor ctx alloc failed");
        return;
    }

    ctx->state = state;
    s_ctx = ctx;

    if (xTaskCreateWithCaps(network_monitor_task, "network monitor", NETWORK_MONITOR_TASK_STACK_BYTES, ctx, 3, &ctx->task, MALLOC_CAP_SPIRAM) != pdPASS &&
        xTaskCreate(network_monitor_task, "network monitor", NETWORK_MONITOR_TASK_STACK_BYTES, ctx, 3, &ctx->task) != pdPASS) {
        ESP_LOGE(TAG, "Error creating network monitor task (PSRAM+internal failed)");
        s_ctx = NULL;
        heap_caps_free(ctx);
    }
}
