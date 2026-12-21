#include "upgrade/upgrade_param.h"
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "cJSON.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "mbedtls/md5.h"
#include "http_server.h"
#include "nvs_config.h"
#include "upgrade/upgrade_config.h"
#include "upgrade/upgrade_transport.h"
#include "errcode.h"

static const char *TAG = "upgrade_param";
static const int OTA_CHUNK_YIELD_EVERY = 16;

void set_upgrade_report_bytes(SystemModule *module,
                              const char *status,
                              int errcode,
                              int progress,
                              uint64_t current_bytes,
                              uint64_t total_bytes);
bool should_log_progress_step(int prev, int now);
void log_upgrade_tracef(const upgrade_image_info_t *upgrade, const char *stage, const char *fmt, ...);
void upgrade_begin_common(SystemModule *module,
                          const upgrade_image_info_t *upgrade,
                          const char *filename,
                          const char *stage);
void upgrade_mark_checking(SystemModule *module);
void upgrade_mark_success(SystemModule *module,
                          const upgrade_image_info_t *upgrade,
                          const char *stage,
                          const char *fmt, ...);
void upgrade_mark_failed(SystemModule *module,
                         const upgrade_image_info_t *upgrade,
                         int errcode,
                         const char *stage);
void upgrade_md5_to_hex(const unsigned char md5[16], char out[33]);
bool upgrade_verify_md5_hex(const char *expected, const char *actual, bool allow_empty_expected);

static int upgrade_apply_param_text(const char *param_text)
{
    if (!param_text) {
        return ERR_INVALID_PARAM;
    }

    cJSON *root = cJSON_Parse(param_text);
    if (!root) {
        return ERR_INVALID_PARAM;
    }

    int ret = ERR_OK;
    cJSON *settings_obj = cJSON_GetObjectItem(root, "param");
    if (!cJSON_IsObject(settings_obj)) {
        settings_obj = root;
    }
    char timezone_buf[32] = {0};
    bool has_timezone = false;
    if (cJSON_IsObject(settings_obj)) {
        cJSON *timezone = cJSON_GetObjectItem(settings_obj, "timezone");
        if (cJSON_IsString(timezone) && timezone->valuestring && timezone->valuestring[0] != '\0') {
            snprintf(timezone_buf, sizeof(timezone_buf), "%s", timezone->valuestring);
            has_timezone = true;
            (void)cJSON_DeleteItemFromObjectCaseSensitive(settings_obj, "timezone");
        }
    }

    if (!cJSON_IsObject(settings_obj) || !check_settings_and_update(settings_obj)) {
        ret = ERR_INVALID_PARAM;
        goto done;
    }
    if (has_timezone) {
        nvs_config_set_string(NVS_CONFIG_COMMON_TIMEZONE, timezone_buf);
    }

done:
    cJSON_Delete(root);
    return ret;
}

int upgrade_perform_https_param_with_md5_range(GlobalState *global_state, const upgrade_image_info_t *upgrade)
{
    if (!global_state || !upgrade) {
        return ERR_INVALID_PARAM;
    }

    int ret = ERR_FAIL;
    int total_len = 0;
    int total_read = 0;
    size_t cap = 0;
    char *param_text = NULL;
    unsigned char *chunk = NULL;
    char host[96] = {0};
    char path[256] = {0};
    int port = 443;
    int probe_got = 0;
    char md5_actual_hex[33] = {0};
    unsigned char md5_actual[16] = {0};
    tls_http_conn_t conn = {0};
    bool md5_inited = false;
    mbedtls_md5_context md5;
    SystemModule *module = &global_state->SYSTEM_MODULE;

    upgrade_begin_common(module, upgrade, "settings.param", "start");

    ret = upgrade_probe_https_range_total(upgrade->url,
                                          "PARAM",
                                          host,
                                          sizeof(host),
                                          &port,
                                          path,
                                          sizeof(path),
                                          0,
                                          &total_len,
                                          &probe_got);
    if (ret != ERR_OK) {
        goto fail;
    }
    if ((size_t)total_len > UPGRADE_PARAM_MAX_SIZE) {
        ESP_LOGE(TAG, "param file too large: %d", total_len);
        ret = ERR_INVALID_PARAM;
        goto fail;
    }
    log_upgrade_tracef(upgrade, "probe", "status=206 total=%d got=%d", total_len, probe_got);

    chunk = (unsigned char *)heap_caps_malloc(UPGRADE_RANGE_PROBE_STEP, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!chunk) {
        chunk = (unsigned char *)heap_caps_malloc(UPGRADE_RANGE_PROBE_STEP, MALLOC_CAP_8BIT);
    }
    if (!chunk) {
        ret = ERR_NO_MEMORY;
        goto fail;
    }
    log_upgrade_tracef(upgrade, "begin", "total=%d step=%u", total_len, (unsigned)UPGRADE_RANGE_PROBE_STEP);

    mbedtls_md5_init(&md5);
    mbedtls_md5_starts(&md5);
    md5_inited = true;

    int offset = 0;
    int chunk_count = 0;
    while (offset < total_len) {
        int req_end = offset + (int)UPGRADE_RANGE_PROBE_STEP - 1;
        if (req_end >= total_len) {
            req_end = total_len - 1;
        }
        int expected = req_end - offset + 1;
        bool piece_ok = false;
        int got_ok = 0;

        for (int attempt = 1; attempt <= UPGRADE_RANGE_MAX_RETRIES; ++attempt) {
            int got = 0;
            int status = -1;
            ret = tls_http_fetch_range_block(upgrade->url, &conn, host, port, path, offset, req_end,
                                             chunk, UPGRADE_RANGE_PROBE_STEP, &got, &status, NULL,
                                             UPGRADE_TLS_RANGE_IO_TIMEOUT_MS);
            if (ret != ERR_OK || (status != 206 && status != 200)) {
                ESP_LOGW(TAG, "PARAM(tls) range retry %d/%d fetch failed offset=%d end=%d ret=%d status=%d",
                         attempt, UPGRADE_RANGE_MAX_RETRIES, offset, req_end, ret, status);
                tls_http_conn_close(&conn);
                vTaskDelay(pdMS_TO_TICKS(UPGRADE_RANGE_RETRY_DELAY_MS));
                continue;
            }
            if (got <= 0 || got > expected) {
                ESP_LOGW(TAG, "PARAM(tls) range invalid got=%d expected=%d", got, expected);
                vTaskDelay(pdMS_TO_TICKS(UPGRADE_RANGE_RETRY_DELAY_MS));
                continue;
            }

            if ((size_t)(total_read + got + 1) > UPGRADE_PARAM_MAX_SIZE) {
                ret = ERR_INVALID_PARAM;
                goto fail;
            }
            if ((size_t)(total_read + got + 1) > cap) {
                size_t new_cap = cap ? (cap * 2) : 4096;
                while (new_cap < (size_t)(total_read + got + 1)) {
                    new_cap *= 2;
                }
                char *new_buf = (char *)heap_caps_realloc(param_text, new_cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
                if (!new_buf) {
                    new_buf = (char *)realloc(param_text, new_cap);
                }
                if (!new_buf) {
                    ret = ERR_NO_MEMORY;
                    goto fail;
                }
                param_text = new_buf;
                cap = new_cap;
            }
            memcpy(param_text + total_read, chunk, (size_t)got);
            int prev_total = total_read;
            total_read += got;
            mbedtls_md5_update(&md5, chunk, (size_t)got);
            int progress = (total_read * 100) / total_len;
            set_upgrade_report_bytes(module, "downloading", 0, progress, total_read, total_len);
            snprintf(module->firmware_update_status, sizeof(module->firmware_update_status), "W(%dB)", total_read);
            if (should_log_progress_step(prev_total, total_read)) {
                log_upgrade_tracef(upgrade, "chunk", "offset=%d got=%d total=%d/%d", offset, got, total_read, total_len);
            }
            piece_ok = true;
            got_ok = got;
            break;
        }

        if (!piece_ok) {
            ret = ERR_COMM_RECV_FAIL;
            goto fail;
        }
        offset += got_ok;
        chunk_count++;
        if ((chunk_count % OTA_CHUNK_YIELD_EVERY) == 0) {
            vTaskDelay(pdMS_TO_TICKS(1));
        }
    }

    if (!param_text || total_read <= 0) {
        ret = ERR_INVALID_PARAM;
        goto fail;
    }
    param_text[total_read] = '\0';

    upgrade_mark_checking(module);
    mbedtls_md5_finish(&md5, md5_actual);
    upgrade_md5_to_hex(md5_actual, md5_actual_hex);
    ESP_LOGI(TAG, "PARAM(range,tls) md5 expected=%s actual=%s", upgrade->md5sum, md5_actual_hex);
    log_upgrade_tracef(upgrade, "md5", "expected=%s actual=%s", upgrade->md5sum, md5_actual_hex);
    if (!upgrade_verify_md5_hex(upgrade->md5sum, md5_actual_hex, true)) {
        ret = ERR_DATA_CORRUPTED;
        goto fail;
    }

    ret = upgrade_apply_param_text(param_text);
    if (ret != ERR_OK) {
        goto fail;
    }

    upgrade_mark_success(module, upgrade, "success", "total=%d", total_read);
    ret = ERR_OK;

fail:
    tls_http_conn_close(&conn);
    if (md5_inited) {
        mbedtls_md5_free(&md5);
    }
    if (chunk) {
        free(chunk);
    }
    if (param_text) {
        free(param_text);
    }
    if (ret != ERR_OK) {
        upgrade_mark_failed(module, upgrade, ret, "failed");
    }
    return ret;
}

int upgrade_perform_param(GlobalState *global_state, const upgrade_image_info_t *upgrade)
{
    if (!global_state || !upgrade) {
        return ERR_INVALID_PARAM;
    }

    int ret = ERR_FAIL;
    esp_http_client_handle_t client = NULL;
    unsigned char *chunk = NULL;
    char *param_text = NULL;
    size_t total = 0;
    size_t cap = 0;
    unsigned char md5_actual[16] = {0};
    char md5_actual_hex[33] = {0};
    bool md5_inited = false;
    mbedtls_md5_context md5;
    SystemModule *module = &global_state->SYSTEM_MODULE;
    upgrade_http_diag_t diag = {
        .op = "param",
        .url = upgrade->url,
    };

    upgrade_begin_common(module, upgrade, "settings.param", "start");

    chunk = (unsigned char *)heap_caps_malloc(UPGRADE_PARAM_CHUNK_BUF_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!chunk) {
        chunk = (unsigned char *)heap_caps_malloc(UPGRADE_PARAM_CHUNK_BUF_SIZE, MALLOC_CAP_8BIT);
    }
    if (!chunk) {
        ret = ERR_NO_MEMORY;
        goto fail;
    }

    int status_code = -1;
    int content_length = -1;
    client = upgrade_open_stream_client(upgrade->url,
                                        &diag,
                                        UPGRADE_PARAM_CHUNK_BUF_SIZE,
                                        "param_open_failed",
                                        "param_fetch_headers_failed",
                                        &status_code,
                                        &content_length,
                                        &ret);
    if (!client) {
        goto fail;
    }
    ESP_LOGI(TAG, "PARAM headers: status=%d len=%d", status_code, content_length);
    log_upgrade_tracef(upgrade, "headers", "status=%d len=%d", status_code, content_length);
    if (content_length > 0 && (size_t)content_length > UPGRADE_PARAM_MAX_SIZE) {
        ESP_LOGE(TAG, "param file too large: %d", content_length);
        ret = ERR_INVALID_PARAM;
        goto fail;
    }

    mbedtls_md5_init(&md5);
    md5_inited = true;
    mbedtls_md5_starts(&md5);
    log_upgrade_tracef(upgrade, "begin", "total=%d chunk=%u", content_length, (unsigned)UPGRADE_PARAM_CHUNK_BUF_SIZE);

    while (1) {
        int r = esp_http_client_read(client, (char *)chunk, UPGRADE_PARAM_CHUNK_BUF_SIZE);
        if (r < 0) {
            upgrade_log_http_diag_snapshot(client, "param_read_failed", upgrade->url);
            ret = ERR_COMM_RECV_FAIL;
            goto fail;
        }
        if (r == 0) {
            break;
        }
        if (total + (size_t)r > UPGRADE_PARAM_MAX_SIZE) {
            ESP_LOGE(TAG, "param payload overflow: %u", (unsigned int)(total + (size_t)r));
            ret = ERR_INVALID_PARAM;
            goto fail;
        }
        if (total + (size_t)r + 1 > cap) {
            size_t new_cap = cap ? (cap * 2) : 4096;
            while (new_cap < total + (size_t)r + 1) {
                new_cap *= 2;
            }
            char *new_buf = (char *)heap_caps_realloc(param_text, new_cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
            if (!new_buf) {
                new_buf = (char *)realloc(param_text, new_cap);
            }
            if (!new_buf) {
                ret = ERR_NO_MEMORY;
                goto fail;
            }
            param_text = new_buf;
            cap = new_cap;
        }
        memcpy(param_text + total, chunk, (size_t)r);
        int prev_total = (int)total;
        total += (size_t)r;
        mbedtls_md5_update(&md5, chunk, (size_t)r);
        int progress = (content_length > 0) ? (int)((total * 100) / (size_t)content_length) : (int)((total / 256) % 100);
        set_upgrade_report_bytes(module, "downloading", 0, progress, total, content_length > 0 ? (uint64_t)content_length : 0);
        snprintf(module->firmware_update_status, sizeof(module->firmware_update_status), "W(%dB)", (int)total);
        if (should_log_progress_step(prev_total, (int)total)) {
            log_upgrade_tracef(upgrade, "chunk", "got=%d total=%d/%d", r, (int)total, content_length);
        }
        vTaskDelay(pdMS_TO_TICKS(UPGRADE_STREAM_CHUNK_DELAY_MS));
    }

    if (!param_text) {
        ret = ERR_INVALID_PARAM;
        goto fail;
    }
    param_text[total] = '\0';

    upgrade_mark_checking(module);
    mbedtls_md5_finish(&md5, md5_actual);
    upgrade_md5_to_hex(md5_actual, md5_actual_hex);
    log_upgrade_tracef(upgrade, "md5", "expected=%s actual=%s", upgrade->md5sum, md5_actual_hex);
    if (!upgrade_verify_md5_hex(upgrade->md5sum, md5_actual_hex, true)) {
        ESP_LOGE(TAG, "PARAM md5 mismatch expected=%s actual=%s", upgrade->md5sum, md5_actual_hex);
        ret = ERR_DATA_CORRUPTED;
        goto fail;
    }

    ret = upgrade_apply_param_text(param_text);
    if (ret != ERR_OK) {
        goto fail;
    }

    upgrade_mark_success(module, upgrade, "success", "total=%d", (int)total);
    ret = ERR_OK;

fail:
    if (md5_inited) {
        mbedtls_md5_free(&md5);
    }
    if (client) {
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
    }
    if (chunk) {
        free(chunk);
    }
    if (param_text) {
        free(param_text);
    }
    if (ret != ERR_OK) {
        upgrade_mark_failed(module, upgrade, ret, "failed");
    }
    return ret;
}
