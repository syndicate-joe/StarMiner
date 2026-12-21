#include "upgrade/upgrade_manager.h"
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <inttypes.h>
#include <time.h>

#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "mbedtls/md5.h"
#include "http_client/http_client.h"
#include "http_server.h"
#include "app_version.h"
#include "device_config.h"
#include "nvs_config.h"
#include "system.h"
#include "vcore.h"
#include "asic_reset.h"
#include "stratum_task.h"
#include "work_queue.h"
#include "upgrade/upgrade_bundle.h"
#include "upgrade/upgrade_config.h"
#include "upgrade/upgrade_transfer.h"
#include "upgrade/upgrade_transport.h"
#include "upgrade/upgrade_param.h"

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "errcode.h"

static const char *TAG = "upgrade_mgr";
static SemaphoreHandle_t s_upgrade_lock = NULL;
static bool s_upgrade_busy = false;

typedef struct {
    GlobalState *global_state;
    upgrade_image_info_t info;
} upgrade_task_arg_t;

static int perform_https_lt_bundle_with_md5_range(GlobalState *global_state, const upgrade_image_info_t *upgrade);
static int perform_http_lt_bundle_with_md5_stream(GlobalState *global_state, const upgrade_image_info_t *upgrade);
static BaseType_t create_upgrade_worker_task(upgrade_task_arg_t *arg, uint32_t *used_stack_bytes);
void set_upgrade_report_bytes(SystemModule *module,
                              const char *status,
                              int errcode,
                              int progress,
                              uint64_t current_bytes,
                              uint64_t total_bytes);
static void set_upgrade_report(SystemModule *module, const char *status, int errcode, int progress);
bool should_log_progress_step(int prev, int now);
void log_upgrade_tracef(const upgrade_image_info_t *upgrade, const char *stage, const char *fmt, ...);
static void update_upgrade_meta(SystemModule *module, const upgrade_image_info_t *upgrade);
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
static int upgrade_ota_set_boot_partition_internal(const esp_partition_t *partition);
void upgrade_md5_to_hex(const unsigned char md5[16], char out[33]);
bool upgrade_verify_md5_hex(const char *expected, const char *actual, bool allow_empty_expected);
static bool upgrade_verify_md5_bin(const unsigned char expected[16], const unsigned char actual[16]);

static void enter_sleep_for_upgrade(GlobalState *global_state)
{
    if (!global_state) {
        return;
    }
    SystemModule *module = &global_state->SYSTEM_MODULE;

    module->is_firmware_update = true;
    SYSTEM_prepare_for_sleep(global_state, false);
}

static void quiesce_system_for_upgrade(GlobalState *global_state)
{
    if (!global_state) {
        return;
    }
    ESP_LOGI(TAG, "quiesce begin");
    http_server_stop_for_upgrade();
    global_state->abandon_work = 1;
    global_state->ASIC_initalized = false;
    global_state->POWER_MANAGEMENT_MODULE.disabled = true;

    // Do not force close transport here; it may block in some states.
    // Sleep-mode task logic will exit stratum path and restart will cleanly recover.
    queue_clear(&global_state->stratum_queue);
    ASIC_jobs_queue_clear(&global_state->ASIC_jobs_queue);
    if (global_state->valid_jobs) {
        struct timespec ts = {0};
        clock_gettime(CLOCK_REALTIME, &ts);
        ts.tv_nsec += (UPGRADE_VALID_JOBS_LOCK_WAIT_MS % 1000) * 1000000L;
        ts.tv_sec += UPGRADE_VALID_JOBS_LOCK_WAIT_MS / 1000 + ts.tv_nsec / 1000000000L;
        ts.tv_nsec %= 1000000000L;
        if (pthread_mutex_timedlock(&global_state->valid_jobs_lock, &ts) == 0) {
            for (int i = 0; i < 128; i += 4) {
                global_state->valid_jobs[i] = 0;
            }
            pthread_mutex_unlock(&global_state->valid_jobs_lock);
        } else {
            ESP_LOGW(TAG, "valid_jobs lock timeout during upgrade quiesce, skip valid_jobs clear");
        }
    }
    if (VCORE_set_voltage(global_state, 0.0f) != ESP_OK) {
        ESP_LOGW(TAG, "VCORE_set_voltage(0) failed before OTA");
    }
    if (asic_hold_reset_low() != ESP_OK) {
        ESP_LOGW(TAG, "asic_hold_reset_low failed before OTA");
    }
    ESP_LOGI(TAG, "quiesce done");
}

static bool url_has_suffix(const char *url, const char *suffix)
{
    if (!url || !suffix) {
        return false;
    }
    const char *end = url + strlen(url);
    const char *q = strchr(url, '?');
    if (q && q < end) {
        end = q;
    }
    const char *h = strchr(url, '#');
    if (h && h < end) {
        end = h;
    }
    size_t path_len = (size_t)(end - url);
    size_t suffix_len = strlen(suffix);
    if (path_len < suffix_len) {
        return false;
    }
    return strncasecmp(url + path_len - suffix_len, suffix, suffix_len) == 0;
}

static bool url_has_prefix(const char *url, const char *prefix)
{
    if (!url || !prefix) {
        return false;
    }
    size_t n = strlen(prefix);
    return strncasecmp(url, prefix, n) == 0;
}

static void publish_final_heart_before_restart(const char *reason)
{
    (void)http_set_task_short_heart();

    for (int attempt = 1; attempt <= UPGRADE_FINAL_HEART_RETRY_MAX; attempt++) {
        int rc = http_client_publish_heart_now(0);
        if (rc == 0) {
            ESP_LOGI(TAG,
                     "final heart publish ok before restart reason=%s attempt=%d",
                     reason ? reason : "",
                     attempt);
            vTaskDelay(pdMS_TO_TICKS(UPGRADE_FINAL_HEART_SECOND_PUBLISH_DELAY_MS));

            int second_rc = http_client_publish_heart_now(0);
            if (second_rc == 0) {
                ESP_LOGI(TAG, "second final heart publish ok before restart reason=%s", reason ? reason : "");
            } else {
                ESP_LOGW(TAG,
                         "second final heart publish before restart failed reason=%s rc=%d",
                         reason ? reason : "",
                         second_rc);
            }

            vTaskDelay(pdMS_TO_TICKS(UPGRADE_FINAL_HEART_RESTART_DELAY_MS));
            return;
        }

        ESP_LOGW(TAG,
                 "final heart publish before restart failed reason=%s attempt=%d/%d rc=%d",
                 reason ? reason : "",
                 attempt,
                 UPGRADE_FINAL_HEART_RETRY_MAX,
                 rc);
        if (attempt < UPGRADE_FINAL_HEART_RETRY_MAX) {
            vTaskDelay(pdMS_TO_TICKS(UPGRADE_FINAL_HEART_RETRY_DELAY_MS));
        }
    }

    ESP_LOGW(TAG,
             "final heart publish before restart exhausted reason=%s attempts=%d",
             reason ? reason : "",
             UPGRADE_FINAL_HEART_RETRY_MAX);
}

static bool upgrade_worker_can_use_psram_stack(const upgrade_image_info_t *upgrade)
{
    return upgrade &&
           (url_has_prefix(upgrade->url, "http://") ||
            url_has_prefix(upgrade->url, "https://")) &&
           (url_has_suffix(upgrade->url, ".bin") ||
            url_has_suffix(upgrade->url, ".tar.gz") ||
            url_has_suffix(upgrade->url, ".www") ||
            url_has_suffix(upgrade->url, ".param"));
}

static const esp_partition_t *upgrade_get_www_partition_checked(size_t image_size, int *errcode)
{
    const esp_partition_t *partition = esp_partition_find_first(ESP_PARTITION_TYPE_DATA,
                                                               ESP_PARTITION_SUBTYPE_DATA_SPIFFS,
                                                               "www");
    if (!partition) {
        ESP_LOGE(TAG, "WWW partition not found");
        if (errcode) {
            *errcode = ERR_NOT_FOUND;
        }
        return NULL;
    }
    if (image_size > partition->size) {
        ESP_LOGE(TAG, "WWW image too large: %u > %u", (unsigned)image_size, (unsigned)partition->size);
        if (errcode) {
            *errcode = ERR_INVALID_PARAM;
        }
        return NULL;
    }
    if (errcode) {
        *errcode = ERR_OK;
    }
    return partition;
}

static const esp_partition_t *upgrade_get_ota_partition_checked(size_t image_size, int *errcode)
{
    const esp_partition_t *partition = esp_ota_get_next_update_partition(NULL);
    if (!partition) {
        if (errcode) {
            *errcode = ERR_NOT_FOUND;
        }
        return NULL;
    }
    if (image_size > 0 && image_size > partition->size) {
        ESP_LOGE(TAG, "OTA image too large: %u > %u", (unsigned)image_size, (unsigned)partition->size);
        if (errcode) {
            *errcode = ERR_INVALID_PARAM;
        }
        return NULL;
    }
    if (errcode) {
        *errcode = ERR_OK;
    }
    return partition;
}

static int perform_https_www_upgrade_with_md5_range(GlobalState *global_state, const upgrade_image_info_t *upgrade)
{
    if (!global_state || !upgrade) {
        return ERR_INVALID_PARAM;
    }

    int ret = ERR_FAIL;
    int total_len = 0;
    const esp_partition_t *www_partition = NULL;
    char host[96] = {0};
    char path[256] = {0};
    int port = 443;
    int probe_got = 0;
    upgrade_pipe_ctx_t pipe_ctx = {0};
    https_ota_range_downloader_arg_t downloader_arg = {0};
    SystemModule *module = &global_state->SYSTEM_MODULE;

    upgrade_begin_common(module, upgrade, "www.bin", "start");

    ret = upgrade_probe_https_range_total(upgrade->url,
                                          "WWW",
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
    log_upgrade_tracef(upgrade, "probe", "status=206 total=%d got=%d", total_len, probe_got);
    log_upgrade_tracef(upgrade, "begin", "total=%d step=%u", total_len, (unsigned)UPGRADE_RANGE_PROBE_STEP);

    www_partition = upgrade_get_www_partition_checked((size_t)total_len, &ret);
    if (!www_partition) {
        goto fail;
    }

    pipe_ctx.global_state = global_state;
    pipe_ctx.upgrade = upgrade;
    pipe_ctx.www_partition = www_partition;
    pipe_ctx.content_length = total_len;
    downloader_arg.pipe = &pipe_ctx;
    downloader_arg.url = upgrade->url;
    snprintf(downloader_arg.host, sizeof(downloader_arg.host), "%s", host);
    snprintf(downloader_arg.path, sizeof(downloader_arg.path), "%s", path);
    downloader_arg.port = port;
    downloader_arg.total_len = total_len;

    const upgrade_pipe_run_config_t run_config = {
        .downloader_task = https_www_range_downloader_task,
        .downloader_name = "www_https_down",
        .downloader_arg = &downloader_arg,
        .writer_name = "www_writer",
    };
    ret = upgrade_pipe_run_transfer_checked(&pipe_ctx, &run_config, total_len, ERR_INVALID_PARAM, "WWW range write");
    if (ret != ERR_OK) {
        goto fail;
    }

    upgrade_mark_checking(module);
    ESP_LOGI(TAG, "WWW(range,tls) md5 expected=%s actual=%s", upgrade->md5sum, pipe_ctx.md5_actual_hex);
    log_upgrade_tracef(upgrade, "md5", "expected=%s actual=%s", upgrade->md5sum, pipe_ctx.md5_actual_hex);
    if (!upgrade_verify_md5_hex(upgrade->md5sum, pipe_ctx.md5_actual_hex, true)) {
        ret = ERR_DATA_CORRUPTED;
        goto fail;
    }

    upgrade_mark_success(module, upgrade, "success", "total=%d", pipe_ctx.total_written);
    ret = ERR_OK;

fail:
    (void)upgrade_pipe_cleanup_after_run(&pipe_ctx, &ret);
    if (ret != ERR_OK) {
        upgrade_mark_failed(module, upgrade, ret, "failed");
    }
    return ret;
}

static int perform_https_ota_with_md5_range(GlobalState *global_state, const upgrade_image_info_t *upgrade)
{
    if (!global_state || !upgrade) {
        return ERR_INVALID_PARAM;
    }
    SystemModule *module = &global_state->SYSTEM_MODULE;
    int ret = ERR_FAIL;
    int total_len = 0;
    const esp_partition_t *ota_partition = NULL;
    char host[96] = {0};
    char path[256] = {0};
    int port = 443;
    int probe_got = 0;
    upgrade_pipe_ctx_t pipe_ctx = {0};
    https_ota_range_downloader_arg_t downloader_arg = {0};

    upgrade_begin_common(module, upgrade, "esp-miner.bin", "start");

    ret = upgrade_probe_https_range_total(upgrade->url,
                                          "OTA",
                                          host,
                                          sizeof(host),
                                          &port,
                                          path,
                                          sizeof(path),
                                          0,
                                          &total_len,
                                          &probe_got);
    if (ret != ERR_OK) {
        goto done;
    }
    log_upgrade_tracef(upgrade, "probe", "status=206 total=%d got=%d", total_len, probe_got);

    ota_partition = upgrade_get_ota_partition_checked((size_t)total_len, &ret);
    if (!ota_partition) {
        goto done;
    }
    ESP_LOGI(TAG, "OTA range begin(tls) total=%d step=%u", total_len, (unsigned int)UPGRADE_RANGE_PROBE_STEP);
    log_upgrade_tracef(upgrade,
                       "begin",
                       "total=%d pipe_slot=%u slot_count=%u writer_bounce=%u",
                       total_len,
                       (unsigned)UPGRADE_PIPE_SLOT_SIZE,
                       (unsigned)UPGRADE_PIPE_SLOT_COUNT,
                       (unsigned)UPGRADE_WRITER_BOUNCE_SIZE);

    pipe_ctx.global_state = global_state;
    pipe_ctx.upgrade = upgrade;
    pipe_ctx.ota_partition = ota_partition;
    pipe_ctx.content_length = total_len;

    downloader_arg.pipe = &pipe_ctx;
    downloader_arg.url = upgrade->url;
    snprintf(downloader_arg.host, sizeof(downloader_arg.host), "%s", host);
    snprintf(downloader_arg.path, sizeof(downloader_arg.path), "%s", path);
    downloader_arg.port = port;
    downloader_arg.total_len = total_len;
    upgrade_pipe_run_config_t pipe_run = {
        .downloader_task = https_ota_range_downloader_task,
        .downloader_name = "ota_tls_downloader",
        .downloader_arg = &downloader_arg,
        .writer_name = "ota_writer",
    };
    ret = upgrade_pipe_run_transfer_checked(&pipe_ctx, &pipe_run, total_len, ERR_COMM_RECV_FAIL, "OTA(range,tls)");
    if (ret != ERR_OK) {
        goto done;
    }

    upgrade_mark_checking(module);
    ESP_LOGI(TAG, "OTA(range,tls) md5 expected=%s actual=%s", upgrade->md5sum, pipe_ctx.md5_actual_hex);
    log_upgrade_tracef(upgrade, "md5", "expected=%s actual=%s", upgrade->md5sum, pipe_ctx.md5_actual_hex);
    if (!upgrade_verify_md5_hex(upgrade->md5sum, pipe_ctx.md5_actual_hex, false)) {
        ret = ERR_DATA_CORRUPTED;
        goto done;
    }
    ret = upgrade_ota_set_boot_partition_internal(ota_partition);
    if (ret != ERR_OK) {
        goto done;
    }
    upgrade_mark_success(module, upgrade, "success", "total=%d", pipe_ctx.total_written);
    ret = ERR_OK;

done:
    (void)upgrade_pipe_cleanup_after_run(&pipe_ctx, &ret);
    if (ret != ERR_OK) {
        upgrade_mark_failed(module, upgrade, ret, "failed");
    }
    return ret;
}

static int perform_http_ota_with_md5_stream(GlobalState *global_state, const upgrade_image_info_t *upgrade)
{
    if (!global_state || !upgrade) {
        return ERR_INVALID_PARAM;
    }

    int ret = ERR_FAIL;
    esp_http_client_handle_t client = NULL;
    const esp_partition_t *ota_partition = NULL;
    int content_length = -1;
    upgrade_pipe_ctx_t pipe_ctx = {0};
    bool pipe_stopped = false;
    SystemModule *module = &global_state->SYSTEM_MODULE;
    upgrade_http_diag_t diag = {
        .op = "ota_bin_http",
        .url = upgrade->url,
    };

    upgrade_begin_common(module, upgrade, "esp-miner.bin", "start");

    int status = -1;
    client = upgrade_open_stream_client(upgrade->url,
                                        &diag,
                                        UPGRADE_WWW_CHUNK_BUF_SIZE,
                                        "ota_http_open_failed",
                                        NULL,
                                        &status,
                                        &content_length,
                                        &ret);
    if (!client) {
        goto done;
    }
    ESP_LOGI(TAG, "OTA(http) headers: status=%d len=%d", status, content_length);
    log_upgrade_tracef(upgrade, "headers", "status=%d len=%d", status, content_length);
    if (status != 200 || content_length <= 0) {
        upgrade_log_http_diag_snapshot(client, "ota_http_fetch_headers_failed", upgrade->url);
        ret = ERR_COMM_RECV_FAIL;
        goto done;
    }

    ota_partition = upgrade_get_ota_partition_checked((size_t)content_length, &ret);
    if (!ota_partition) {
        goto done;
    }
    log_upgrade_tracef(upgrade,
                       "begin",
                       "total=%d pipe_slot=%u slot_count=%u writer_bounce=%u",
                       content_length,
                       (unsigned)UPGRADE_PIPE_SLOT_SIZE,
                       (unsigned)UPGRADE_PIPE_SLOT_COUNT,
                       (unsigned)UPGRADE_WRITER_BOUNCE_SIZE);

    pipe_ctx.global_state = global_state;
    pipe_ctx.upgrade = upgrade;
    pipe_ctx.client = client;
    pipe_ctx.ota_partition = ota_partition;
    pipe_ctx.content_length = content_length;

    upgrade_pipe_run_config_t pipe_run = {
        .downloader_task = http_ota_downloader_task,
        .downloader_name = "ota_downloader",
        .downloader_arg = &pipe_ctx,
        .writer_name = "ota_writer",
    };
    ret = upgrade_pipe_run_transfer_checked(&pipe_ctx,
                                            &pipe_run,
                                            pipe_ctx.content_length > 0 ? pipe_ctx.content_length : -1,
                                            ERR_COMM_RECV_FAIL,
                                            "OTA(http)");
    if (ret != ERR_OK) {
        if (pipe_ctx.downloader_done && pipe_ctx.downloader_result != ERR_OK) {
            upgrade_log_http_diag_snapshot(client, "ota_http_read_failed", upgrade->url);
        }
        goto done;
    }

    upgrade_mark_checking(module);
    ESP_LOGI(TAG, "OTA(http) md5 expected=%s actual=%s", upgrade->md5sum, pipe_ctx.md5_actual_hex);
    log_upgrade_tracef(upgrade, "md5", "expected=%s actual=%s", upgrade->md5sum, pipe_ctx.md5_actual_hex);
    if (!upgrade_verify_md5_hex(upgrade->md5sum, pipe_ctx.md5_actual_hex, false)) {
        ret = ERR_DATA_CORRUPTED;
        goto done;
    }

    ret = upgrade_ota_set_boot_partition_internal(ota_partition);
    if (ret != ERR_OK) {
        goto done;
    }
    upgrade_mark_success(module, upgrade, "success", "total=%d", pipe_ctx.total_written);
    ret = ERR_OK;

done:
    pipe_stopped = upgrade_pipe_cleanup_after_run(&pipe_ctx, &ret);
    if (client && pipe_stopped) {
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
    }
    if (ret != ERR_OK) {
        upgrade_mark_failed(module, upgrade, ret, "failed");
    }
    return ret;
}

static int lt_bundle_read_exact(esp_http_client_handle_t client,
                                unsigned char *buf,
                                size_t len,
                                mbedtls_md5_context *whole_md5,
                                int *total_read,
                                int content_length,
                                SystemModule *module)
{
    size_t done = 0;

    while (done < len) {
        int r = esp_http_client_read(client, (char *)buf + done, (int)(len - done));
        if (r < 0) {
            return ERR_COMM_RECV_FAIL;
        }
        if (r == 0) {
            return ERR_COMM_RECV_FAIL;
        }
        if (whole_md5) {
            mbedtls_md5_update(whole_md5, buf + done, (size_t)r);
        }
        done += (size_t)r;
        if (total_read) {
            int prev_total = *total_read;
            *total_read += r;
            if (content_length > 0 && module) {
                int progress = (*total_read * 100) / content_length;
                set_upgrade_report_bytes(module, "downloading", 0, progress, *total_read, content_length);
                if (should_log_progress_step(prev_total, *total_read)) {
                    snprintf(module->firmware_update_status, sizeof(module->firmware_update_status), "W(%dKB)", *total_read / 1024);
                }
            }
        }
    }

    return ERR_OK;
}

static int perform_https_lt_bundle_with_md5_range(GlobalState *global_state, const upgrade_image_info_t *upgrade)
{
    int ret = ERR_FAIL;
    const esp_partition_t *www_partition = NULL;
    const esp_partition_t *ota_partition = NULL;
    char whole_actual_hex[33] = {0};
    lt_bundle_header_t header = {0};
    int total_len = 0;
    char host[96] = {0};
    char path[256] = {0};
    int port = 443;
    int probe_got = 0;
    tls_http_conn_t conn = {0};
    upgrade_pipe_ctx_t pipe_ctx = {0};
    https_bundle_range_downloader_arg_t downloader_arg = {0};
    SystemModule *module = NULL;

    if (!global_state || !upgrade) {
        return ERR_INVALID_PARAM;
    }

    module = &global_state->SYSTEM_MODULE;
    upgrade_begin_common(module, upgrade, "bundle.bin", "bundle_range_start");

    ret = upgrade_probe_https_range_total(upgrade->url,
                                          "BUNDLE",
                                          host,
                                          sizeof(host),
                                          &port,
                                          path,
                                          sizeof(path),
                                          (int)sizeof(header),
                                          &total_len,
                                          &probe_got);
    if (ret != ERR_OK) {
        goto done;
    }
    log_upgrade_tracef(upgrade, "bundle_probe", "status=206 total=%d got=%d", total_len, probe_got);

    for (int attempt = 1; attempt <= UPGRADE_RANGE_MAX_RETRIES; ++attempt) {
        int got = 0;
        int status = -1;
        ret = tls_http_fetch_range_block(upgrade->url, &conn, host, port, path, 0, (int)sizeof(header) - 1,
                                         (unsigned char *)&header, sizeof(header), &got, &status, NULL,
                                         UPGRADE_TLS_RANGE_IO_TIMEOUT_MS);
        if (ret == ERR_OK && status == 206 && got == (int)sizeof(header)) {
            break;
        }
        ESP_LOGW(TAG,
                 "BUNDLE(tls) header retry %d/%d failed ret=%d status=%d got=%d",
                 attempt,
                 UPGRADE_RANGE_MAX_RETRIES,
                 ret,
                 status,
                 got);
        tls_http_conn_close(&conn);
        vTaskDelay(pdMS_TO_TICKS(UPGRADE_RANGE_RETRY_DELAY_MS));
        ret = ERR_COMM_RECV_FAIL;
    }
    if (ret != ERR_OK) {
        goto done;
    }
    tls_http_conn_close(&conn);

    if (!lt_bundle_header_valid(&header, total_len)) {
        ESP_LOGE(TAG, "invalid LT bundle header");
        ret = ERR_INVALID_PARAM;
        goto done;
    }
    ESP_LOGI(TAG, "BUNDLE range header www size=%" PRIu32 " bin size=%" PRIu32, header.www_size, header.bin_size);

    www_partition = upgrade_get_www_partition_checked(header.www_size, &ret);
    if (!www_partition) {
        goto done;
    }

    ota_partition = upgrade_get_ota_partition_checked(header.bin_size, &ret);
    if (!ota_partition) {
        goto done;
    }
    pipe_ctx.global_state = global_state;
    pipe_ctx.upgrade = upgrade;
    pipe_ctx.www_partition = www_partition;
    pipe_ctx.ota_partition = ota_partition;
    pipe_ctx.content_length = total_len;
    pipe_ctx.total_written = (int)sizeof(header);
    memcpy(pipe_ctx.md5_prefix, &header, sizeof(header));
    pipe_ctx.md5_prefix_len = sizeof(header);

    downloader_arg.pipe = &pipe_ctx;
    downloader_arg.url = upgrade->url;
    snprintf(downloader_arg.host, sizeof(downloader_arg.host), "%s", host);
    snprintf(downloader_arg.path, sizeof(downloader_arg.path), "%s", path);
    downloader_arg.port = port;
    downloader_arg.www_size = header.www_size;
    downloader_arg.bin_size = header.bin_size;
    downloader_arg.header_size = sizeof(header);
    upgrade_pipe_run_config_t pipe_run = {
        .downloader_task = https_bundle_range_downloader_task,
        .downloader_name = "bundle_tls_downloader",
        .downloader_arg = &downloader_arg,
        .writer_name = "bundle_writer",
    };
    ret = upgrade_pipe_run_transfer_checked(&pipe_ctx, &pipe_run, total_len, ERR_COMM_RECV_FAIL, "BUNDLE range");
    if (ret != ERR_OK) {
        goto done;
    }

    upgrade_mark_checking(module);
    ESP_LOGI(TAG, "BUNDLE range WWW md5 actual=%s", pipe_ctx.www_md5_actual_hex);
    if (!upgrade_verify_md5_bin(header.www_md5, pipe_ctx.www_md5_actual)) {
        ret = ERR_DATA_CORRUPTED;
        goto done;
    }
    ESP_LOGI(TAG, "BUNDLE range BIN md5 actual=%s", pipe_ctx.bin_md5_actual_hex);
    if (!upgrade_verify_md5_bin(header.bin_md5, pipe_ctx.bin_md5_actual)) {
        ret = ERR_DATA_CORRUPTED;
        goto done;
    }

    snprintf(whole_actual_hex, sizeof(whole_actual_hex), "%s", pipe_ctx.md5_actual_hex);
    ESP_LOGI(TAG, "BUNDLE range md5 expected=%s actual=%s", upgrade->md5sum, whole_actual_hex);
    log_upgrade_tracef(upgrade, "bundle_md5", "expected=%s actual=%s", upgrade->md5sum, whole_actual_hex);
    if (!upgrade_verify_md5_hex(upgrade->md5sum, whole_actual_hex, true)) {
        ret = ERR_DATA_CORRUPTED;
        goto done;
    }

    ret = upgrade_ota_set_boot_partition_internal(ota_partition);
    if (ret != ERR_OK) {
        goto done;
    }
    upgrade_mark_success(module,
                         upgrade,
                         "bundle_success",
                         "www=%u bin=%u total=%d",
                         (unsigned)header.www_size,
                         (unsigned)header.bin_size,
                         pipe_ctx.total_written);
    ret = ERR_OK;

done:
    (void)upgrade_pipe_cleanup_after_run(&pipe_ctx, &ret);
    tls_http_conn_close(&conn);
    if (ret != ERR_OK) {
        upgrade_mark_failed(module, upgrade, ret, "bundle_failed");
    }
    return ret;
}

static int perform_http_lt_bundle_with_md5_stream(GlobalState *global_state, const upgrade_image_info_t *upgrade)
{
    int ret = ERR_FAIL;
    esp_http_client_handle_t client = NULL;
    const esp_partition_t *www_partition = NULL;
    const esp_partition_t *ota_partition = NULL;
    char whole_actual_hex[33] = {0};
    lt_bundle_header_t header = {0};
    int content_length = -1;
    upgrade_pipe_ctx_t pipe_ctx = {0};
    http_bundle_downloader_arg_t downloader_arg = {0};
    bool pipe_stopped = false;
    SystemModule *module = NULL;
    upgrade_http_diag_t diag = {
        .op = "ota_bundle_http",
        .url = upgrade ? upgrade->url : "",
    };

    if (!global_state || !upgrade) {
        return ERR_INVALID_PARAM;
    }

    module = &global_state->SYSTEM_MODULE;
    upgrade_begin_common(module, upgrade, "bundle.bin", "bundle_start");

    int status_code = -1;
    client = upgrade_open_stream_client(upgrade->url,
                                        &diag,
                                        UPGRADE_WWW_CHUNK_BUF_SIZE,
                                        "bundle_open_failed",
                                        NULL,
                                        &status_code,
                                        &content_length,
                                        &ret);
    if (!client) {
        goto done;
    }
    ESP_LOGI(TAG, "BUNDLE upgrade http status=%d len=%d", status_code, content_length);
    log_upgrade_tracef(upgrade, "bundle_headers", "status=%d len=%d", status_code, content_length);
    if (status_code != 200 || content_length <= (int)sizeof(header)) {
        ret = ERR_COMM_RECV_FAIL;
        goto done;
    }

    ret = lt_bundle_read_exact(client, (unsigned char *)&header, sizeof(header), NULL, NULL, content_length, NULL);
    if (ret != ERR_OK) {
        goto done;
    }
    if (!lt_bundle_header_valid(&header, content_length)) {
        ESP_LOGE(TAG, "invalid LT bundle header");
        ret = ERR_INVALID_PARAM;
        goto done;
    }
    ESP_LOGI(TAG, "BUNDLE header www size=%" PRIu32 " bin size=%" PRIu32, header.www_size, header.bin_size);

    www_partition = upgrade_get_www_partition_checked(header.www_size, &ret);
    if (!www_partition) {
        goto done;
    }

    ota_partition = upgrade_get_ota_partition_checked(header.bin_size, &ret);
    if (!ota_partition) {
        goto done;
    }
    pipe_ctx.global_state = global_state;
    pipe_ctx.upgrade = upgrade;
    pipe_ctx.client = client;
    pipe_ctx.www_partition = www_partition;
    pipe_ctx.ota_partition = ota_partition;
    pipe_ctx.content_length = content_length;
    pipe_ctx.total_written = (int)sizeof(header);
    memcpy(pipe_ctx.md5_prefix, &header, sizeof(header));
    pipe_ctx.md5_prefix_len = sizeof(header);

    downloader_arg.pipe = &pipe_ctx;
    downloader_arg.www_size = header.www_size;
    downloader_arg.bin_size = header.bin_size;
    upgrade_pipe_run_config_t pipe_run = {
        .downloader_task = http_bundle_downloader_task,
        .downloader_name = "bundle_downloader",
        .downloader_arg = &downloader_arg,
        .writer_name = "bundle_writer",
    };
    ret = upgrade_pipe_run_transfer_checked(&pipe_ctx, &pipe_run, content_length, ERR_COMM_RECV_FAIL, "BUNDLE");
    if (ret != ERR_OK) {
        if (pipe_ctx.downloader_done && pipe_ctx.downloader_result != ERR_OK) {
            upgrade_log_http_diag_snapshot(client, "bundle_http_read_failed", upgrade->url);
        }
        goto done;
    }

    upgrade_mark_checking(module);
    ESP_LOGI(TAG, "BUNDLE WWW md5 actual=%s", pipe_ctx.www_md5_actual_hex);
    if (!upgrade_verify_md5_bin(header.www_md5, pipe_ctx.www_md5_actual)) {
        ret = ERR_DATA_CORRUPTED;
        goto done;
    }
    ESP_LOGI(TAG, "BUNDLE BIN md5 actual=%s", pipe_ctx.bin_md5_actual_hex);
    if (!upgrade_verify_md5_bin(header.bin_md5, pipe_ctx.bin_md5_actual)) {
        ret = ERR_DATA_CORRUPTED;
        goto done;
    }

    snprintf(whole_actual_hex, sizeof(whole_actual_hex), "%s", pipe_ctx.md5_actual_hex);
    ESP_LOGI(TAG, "BUNDLE md5 expected=%s actual=%s", upgrade->md5sum, whole_actual_hex);
    log_upgrade_tracef(upgrade, "bundle_md5", "expected=%s actual=%s", upgrade->md5sum, whole_actual_hex);
    if (!upgrade_verify_md5_hex(upgrade->md5sum, whole_actual_hex, true)) {
        ret = ERR_DATA_CORRUPTED;
        goto done;
    }

    ret = upgrade_ota_set_boot_partition_internal(ota_partition);
    if (ret != ERR_OK) {
        goto done;
    }
    upgrade_mark_success(module,
                         upgrade,
                         "bundle_success",
                         "www=%u bin=%u total=%d",
                         (unsigned)header.www_size,
                         (unsigned)header.bin_size,
                         pipe_ctx.total_written);
    ret = ERR_OK;

done:
    pipe_stopped = upgrade_pipe_cleanup_after_run(&pipe_ctx, &ret);
    if (client && pipe_stopped) {
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
    }
    if (ret != ERR_OK) {
        upgrade_mark_failed(module, upgrade, ret, "bundle_failed");
    }
    return ret;
}

static void set_busy(bool busy)
{
    if (!s_upgrade_lock) {
        s_upgrade_lock = xSemaphoreCreateMutex();
    }
    if (!s_upgrade_lock) {
        return;
    }
    if (xSemaphoreTake(s_upgrade_lock, pdMS_TO_TICKS(UPGRADE_BUSY_LOCK_WAIT_MS)) != pdTRUE) {
        ESP_LOGW(TAG, "upgrade busy lock timeout while setting busy=%d", busy ? 1 : 0);
        return;
    }
    s_upgrade_busy = busy;
    xSemaphoreGive(s_upgrade_lock);
}

bool upgrade_manager_is_busy(void)
{
    bool busy = false;
    if (!s_upgrade_lock) {
        return false;
    }
    if (xSemaphoreTake(s_upgrade_lock, pdMS_TO_TICKS(UPGRADE_BUSY_LOCK_WAIT_MS)) != pdTRUE) {
        ESP_LOGW(TAG, "upgrade busy lock timeout while reading busy");
        return true;
    }
    busy = s_upgrade_busy;
    xSemaphoreGive(s_upgrade_lock);
    return busy;
}

static int perform_www_upgrade(GlobalState *global_state, const upgrade_image_info_t *upgrade)
{
    if (!global_state || !upgrade) {
        return ERR_INVALID_PARAM;
    }

    int ret = ERR_FAIL;
    esp_http_client_handle_t client = NULL;
    const esp_partition_t *www_partition = NULL;
    int content_length = 0;
    upgrade_pipe_ctx_t pipe_ctx = {0};
    bool pipe_stopped = false;
    SystemModule *module = &global_state->SYSTEM_MODULE;
    upgrade_http_diag_t diag = {
        .op = "ota_www",
        .url = upgrade->url,
    };

    upgrade_begin_common(module, upgrade, "www.bin", "start");

    int status_code = -1;
    client = upgrade_open_stream_client(upgrade->url,
                                        &diag,
                                        UPGRADE_WWW_CHUNK_BUF_SIZE,
                                        "www_open_failed",
                                        "www_fetch_headers_failed",
                                        &status_code,
                                        &content_length,
                                        &ret);
    if (!client) {
        goto fail;
    }
    ESP_LOGI(TAG, "WWW upgrade http status=%d len=%d", status_code, content_length);
    log_upgrade_tracef(upgrade, "headers", "status=%d len=%d", status_code, content_length);
    if (status_code != 200) {
        ret = ERR_COMM_DISCONNECTED;
        goto fail;
    }
    if (content_length <= 0) {
        ret = ERR_INVALID_PARAM;
        goto fail;
    }

    www_partition = upgrade_get_www_partition_checked((size_t)content_length, &ret);
    if (!www_partition) {
        goto fail;
    }

    pipe_ctx.global_state = global_state;
    pipe_ctx.upgrade = upgrade;
    pipe_ctx.client = client;
    pipe_ctx.www_partition = www_partition;
    pipe_ctx.content_length = content_length;
    pipe_ctx.www_erase_size = www_partition->size;

    const upgrade_pipe_run_config_t run_config = {
        .downloader_task = http_www_downloader_task,
        .downloader_name = "www_http_down",
        .downloader_arg = &pipe_ctx,
        .writer_name = "www_writer",
    };
    log_upgrade_tracef(upgrade, "begin", "total=%d chunk=%u", content_length, (unsigned)UPGRADE_PIPE_SLOT_SIZE);
    ret = upgrade_pipe_run_transfer_checked(&pipe_ctx, &run_config, content_length, ERR_INVALID_PARAM, "WWW write");
    if (ret != ERR_OK) {
        goto fail;
    }

    upgrade_mark_checking(module);
    ESP_LOGI(TAG, "WWW md5 expected=%s actual=%s", upgrade->md5sum, pipe_ctx.md5_actual_hex);
    log_upgrade_tracef(upgrade, "md5", "expected=%s actual=%s", upgrade->md5sum, pipe_ctx.md5_actual_hex);
    if (!upgrade_verify_md5_hex(upgrade->md5sum, pipe_ctx.md5_actual_hex, true)) {
        ESP_LOGE(TAG, "WWW md5 mismatch expected=%s actual=%s", upgrade->md5sum, pipe_ctx.md5_actual_hex);
        ret = ERR_DATA_CORRUPTED;
        goto fail;
    }

    upgrade_mark_success(module, upgrade, "success", "total=%d", pipe_ctx.total_written);
    ret = ERR_OK;

fail:
    pipe_stopped = upgrade_pipe_cleanup_after_run(&pipe_ctx, &ret);
    if (client && pipe_stopped) {
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
    }
    if (ret != ERR_OK) {
        upgrade_mark_failed(module, upgrade, ret, "failed");
    }
    return ret;
}

static void upgrade_task(void *arg)
{
    upgrade_task_arg_t *task_arg = (upgrade_task_arg_t *)arg;
    if (!task_arg || !task_arg->global_state) {
        if (task_arg) {
            free(task_arg);
        }
        set_busy(false);
        vTaskDelete(NULL);
        return;
    }

    ESP_LOGI(TAG, "upgrade task start");
    quiesce_system_for_upgrade(task_arg->global_state);
    ESP_LOGI(TAG, "upgrade task quiesce complete");

    int r = ERR_INVALID_PARAM;
    if (url_has_suffix(task_arg->info.url, ".param")) {
        if (url_has_prefix(task_arg->info.url, "https://")) {
            r = upgrade_perform_https_param_with_md5_range(task_arg->global_state, &task_arg->info);
        } else if (url_has_prefix(task_arg->info.url, "http://")) {
            r = upgrade_perform_param(task_arg->global_state, &task_arg->info);
        } else {
            ESP_LOGE(TAG, "unsupported param scheme");
            r = ERR_INVALID_PARAM;
        }
    } else if (url_has_suffix(task_arg->info.url, ".www")) {
        if (url_has_prefix(task_arg->info.url, "https://")) {
            r = perform_https_www_upgrade_with_md5_range(task_arg->global_state, &task_arg->info);
        } else if (url_has_prefix(task_arg->info.url, "http://")) {
            r = perform_www_upgrade(task_arg->global_state, &task_arg->info);
        } else {
            ESP_LOGE(TAG, "unsupported www scheme");
            r = ERR_INVALID_PARAM;
        }
    } else if (url_has_suffix(task_arg->info.url, ".tar.gz")) {
        if (url_has_prefix(task_arg->info.url, "https://")) {
            r = perform_https_lt_bundle_with_md5_range(task_arg->global_state, &task_arg->info);
        } else if (url_has_prefix(task_arg->info.url, "http://")) {
            r = perform_http_lt_bundle_with_md5_stream(task_arg->global_state, &task_arg->info);
        } else {
            ESP_LOGE(TAG, "unsupported bundle scheme");
            r = ERR_INVALID_PARAM;
        }
    } else if (url_has_suffix(task_arg->info.url, ".bin")) {
        if (url_has_prefix(task_arg->info.url, "https://")) {
            r = perform_https_ota_with_md5_range(task_arg->global_state, &task_arg->info);
        } else if (url_has_prefix(task_arg->info.url, "http://")) {
            r = perform_http_ota_with_md5_stream(task_arg->global_state, &task_arg->info);
        } else {
            ESP_LOGE(TAG, "unsupported ota scheme");
            r = ERR_INVALID_PARAM;
        }
    } else {
        ESP_LOGE(TAG, "unsupported upgrade url");
        set_upgrade_report(&task_arg->global_state->SYSTEM_MODULE, "failed", ERR_INVALID_PARAM, 0);
        r = ERR_INVALID_PARAM;
    }
    GlobalState *restart_state = task_arg->global_state;
    publish_final_heart_before_restart("upgrade finished");
    free(task_arg);
    set_busy(false);
    ESP_LOGW(TAG, "OTA finished rc=%d, restarting", r);
    SYSTEM_restart(restart_state);
    vTaskDelete(NULL);
}

static BaseType_t create_upgrade_worker_task(upgrade_task_arg_t *arg, uint32_t *used_stack_bytes)
{
    if (arg && upgrade_worker_can_use_psram_stack(&arg->info)) {
        ESP_LOGI(TAG,
                 "upgrade task create(psram): stack_bytes=%u free_heap=%u largest_8bit=%u free_internal=%u largest_internal=%u free_psram=%u largest_psram=%u",
                 (unsigned)UPGRADE_PSRAM_TASK_STACK_BYTES,
                 (unsigned)esp_get_free_heap_size(),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT),
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM));
        BaseType_t ok = xTaskCreateWithCaps(upgrade_task,
                                            "upgrade_task",
                                            UPGRADE_PSRAM_TASK_STACK_BYTES,
                                            arg,
                                            tskIDLE_PRIORITY + 2,
                                            NULL,
                                            MALLOC_CAP_SPIRAM);
        if (ok == pdPASS) {
            if (used_stack_bytes) {
                *used_stack_bytes = UPGRADE_PSRAM_TASK_STACK_BYTES;
            }
            return pdPASS;
        }
        ESP_LOGW(TAG, "upgrade task psram create failed; not falling back for migrated upgrade path");
        return pdFAIL;
    }

    const uint32_t stack_candidates[] = {
        UPGRADE_TASK_STACK_BYTES_HIGH,
        UPGRADE_TASK_STACK_BYTES_MID,
    };
    for (size_t i = 0; i < sizeof(stack_candidates) / sizeof(stack_candidates[0]); ++i) {
        const uint32_t stack_bytes = stack_candidates[i];
        ESP_LOGI(TAG, "upgrade task create: stack_bytes=%u free_heap=%u largest_8bit=%u free_internal=%u largest_internal=%u",
                 (unsigned)stack_bytes,
                 (unsigned)esp_get_free_heap_size(),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT),
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
        BaseType_t ok = xTaskCreate(upgrade_task, "upgrade_task", stack_bytes, arg, tskIDLE_PRIORITY + 2, NULL);
        if (ok == pdPASS) {
            if (used_stack_bytes) {
                *used_stack_bytes = stack_bytes;
            }
            return pdPASS;
        }
    }
    return pdFAIL;
}

static void upgrade_kickoff_task(void *arg)
{
    upgrade_task_arg_t *task_arg = (upgrade_task_arg_t *)arg;
    if (!task_arg || !task_arg->global_state) {
        if (task_arg) {
            free(task_arg);
        }
        set_busy(false);
        vTaskDelete(NULL);
        return;
    }

    enter_sleep_for_upgrade(task_arg->global_state);

    uint32_t used_stack = 0;
    bool created = false;
    uint32_t waited_ms = 0;

    while (waited_ms < UPGRADE_KICKOFF_WAIT_TIMEOUT_MS) {
        uint32_t largest_internal = (uint32_t)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL);
        ESP_LOGI(TAG, "upgrade kickoff poll: waited=%ums free_heap=%u largest_8bit=%u free_internal=%u largest_internal=%u free_psram=%u largest_psram=%u",
                 (unsigned)waited_ms,
                 (unsigned)esp_get_free_heap_size(),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT),
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                 (unsigned)largest_internal,
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM));
        if (largest_internal >= UPGRADE_WRITER_STACK_BYTES) {
            if (create_upgrade_worker_task(task_arg, &used_stack) == pdPASS) {
                created = true;
                break;
            }
            ESP_LOGW(TAG, "upgrade task create retry after threshold met: largest_internal=%u", (unsigned)largest_internal);
        }
        vTaskDelay(pdMS_TO_TICKS(UPGRADE_KICKOFF_POLL_MS));
        waited_ms += UPGRADE_KICKOFF_POLL_MS;
    }

    if (!created) {
        ESP_LOGW(TAG, "upgrade kickoff timeout (%ums), force create with adaptive stack",
                 (unsigned)UPGRADE_KICKOFF_WAIT_TIMEOUT_MS);
        ESP_LOGI(TAG, "upgrade task force create: free_heap=%u largest_8bit=%u free_internal=%u largest_internal=%u",
                 (unsigned)esp_get_free_heap_size(),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT),
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
        if (create_upgrade_worker_task(task_arg, &used_stack) == pdPASS) {
            created = true;
        }
    }

    if (!created) {
        ESP_LOGE(TAG, "upgrade task create failed after timeout: free_heap=%u largest_8bit=%u free_internal=%u largest_internal=%u",
                 (unsigned)esp_get_free_heap_size(),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT),
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
        set_upgrade_report(&task_arg->global_state->SYSTEM_MODULE, "failed", ERR_THREAD_CREATE_FAIL, 0);
        GlobalState *restart_state = task_arg->global_state;
        publish_final_heart_before_restart("upgrade kickoff failed");
        free(task_arg);
        set_busy(false);
        ESP_LOGW(TAG, "upgrade kickoff failed, restarting");
        SYSTEM_restart(restart_state);
        vTaskDelete(NULL);
        return;
    }

    ESP_LOGI(TAG, "upgrade task created with stack_bytes=%u waited_ms=%u", (unsigned)used_stack, (unsigned)waited_ms);
    vTaskDelete(NULL);
}

bool upgrade_info_parse_from_update_response(cJSON *obj, upgrade_image_info_t *upgrade)
{
    if (!obj || !upgrade) {
        return false;
    }
    memset(upgrade, 0, sizeof(*upgrade));

    const cJSON *code = cJSON_GetObjectItem(obj, "code");
    if (!cJSON_IsNumber(code) || code->valueint != 0) {
        return false;
    }

    const cJSON *param = cJSON_GetObjectItem(obj, "upgrade");
    return upgrade_info_parse_from_param((cJSON *)param, upgrade);
}

bool upgrade_info_parse_from_param(cJSON *param, upgrade_image_info_t *upgrade)
{
    if (!param || !upgrade || !cJSON_IsObject(param)) {
        return false;
    }
    memset(upgrade, 0, sizeof(*upgrade));

    const cJSON *name = cJSON_GetObjectItem(param, "name");
    const cJSON *build_time = cJSON_GetObjectItem(param, "build_time");
    const cJSON *hw_version = cJSON_GetObjectItem(param, "hw_version");
    const cJSON *sdk_version = cJSON_GetObjectItem(param, "sdk_version");
    const cJSON *app_version = cJSON_GetObjectItem(param, "app_version");
    const cJSON *model = cJSON_GetObjectItem(param, "model");
    const cJSON *project_name = cJSON_GetObjectItem(param, "project_name");
    const cJSON *product_name = cJSON_GetObjectItem(param, "product_name");
    const cJSON *url = cJSON_GetObjectItem(param, "url");
    const cJSON *md5sum = cJSON_GetObjectItem(param, "md5sum");

    if (cJSON_IsString(name) && name->valuestring) snprintf(upgrade->name, sizeof(upgrade->name), "%s", name->valuestring);
    if (cJSON_IsString(build_time) && build_time->valuestring) snprintf(upgrade->build_time, sizeof(upgrade->build_time), "%s", build_time->valuestring);
    if (cJSON_IsString(hw_version) && hw_version->valuestring) snprintf(upgrade->hw_version, sizeof(upgrade->hw_version), "%s", hw_version->valuestring);
    if (cJSON_IsString(sdk_version) && sdk_version->valuestring) snprintf(upgrade->sdk_version, sizeof(upgrade->sdk_version), "%s", sdk_version->valuestring);
    if (cJSON_IsString(app_version) && app_version->valuestring) snprintf(upgrade->app_version, sizeof(upgrade->app_version), "%s", app_version->valuestring);
    if (cJSON_IsString(model) && model->valuestring) snprintf(upgrade->model, sizeof(upgrade->model), "%s", model->valuestring);
    if (cJSON_IsString(project_name) && project_name->valuestring) snprintf(upgrade->project_name, sizeof(upgrade->project_name), "%s", project_name->valuestring);
    if (cJSON_IsString(product_name) && product_name->valuestring) snprintf(upgrade->product_name, sizeof(upgrade->product_name), "%s", product_name->valuestring);
    if (cJSON_IsString(url) && url->valuestring) snprintf(upgrade->url, sizeof(upgrade->url), "%s", url->valuestring);
    if (cJSON_IsString(md5sum) && md5sum->valuestring) snprintf(upgrade->md5sum, sizeof(upgrade->md5sum), "%s", md5sum->valuestring);

    return (upgrade->url[0] != '\0' && upgrade->md5sum[0] != '\0');
}

static bool upgrade_info_target_matches(const upgrade_image_info_t *upgrade)
{
    if (!upgrade) {
        return false;
    }
    if (upgrade->hw_version[0] == '\0' || upgrade->model[0] == '\0') {
        ESP_LOGW(TAG, "upgrade missing hw_version/model");
        return false;
    }

    char *current_hw = nvs_config_get_string(NVS_CONFIG_BOARD_VERSION);
    char *current_model = nvs_config_get_string(NVS_CONFIG_DEVICE_MODEL);
    const char *ota_hw = current_hw;
    /* Revision 5 reports 602a-5 despite the shared 601a NVS profile.
     * Review this exception when adding future 602a hardware revisions. */
    if (current_hw && strcasecmp(current_hw, "601a") == 0 && device_config_is_hw_version_v5()) {
        ota_hw = "602a";
    }
    bool hw_matches = ota_hw && strcasecmp(ota_hw, upgrade->hw_version) == 0;
    bool model_matches = current_model && strcasecmp(current_model, upgrade->model) == 0;
    if (!hw_matches || !model_matches) {
        ESP_LOGW(TAG,
                 "upgrade skip: target mismatch current_hw=%s ota_hw=%s upgrade_hw=%s current_model=%s upgrade_model=%s",
                 current_hw ? current_hw : "",
                 ota_hw ? ota_hw : "",
                 upgrade->hw_version,
                 current_model ? current_model : "",
                 upgrade->model);
        if (current_hw) {
            free(current_hw);
        }
        if (current_model) {
            free(current_model);
        }
        return false;
    }
    if (current_hw) {
        free(current_hw);
    }
    if (current_model) {
        free(current_model);
    }
    return true;
}

bool upgrade_info_should_apply(const upgrade_image_info_t *upgrade)
{
    if (!upgrade || upgrade->url[0] == '\0' || upgrade->md5sum[0] == '\0') {
        return false;
    }
    if (!upgrade_info_target_matches(upgrade)) {
        return false;
    }

    if (url_has_suffix(upgrade->url, ".param")) {
        return true;
    }
    if (!url_has_suffix(upgrade->url, ".www") && !url_has_suffix(upgrade->url, ".bin") &&
        !url_has_suffix(upgrade->url, ".tar.gz")) {
        return false;
    }
    if (upgrade->app_version[0] == '\0') {
        ESP_LOGW(TAG, "upgrade missing appVersion");
        return false;
    }
    char cur_app[32] = {0};
    app_version_get(cur_app, sizeof(cur_app));
    bool same = (strcmp(cur_app, upgrade->app_version) == 0);
    if (same) {
        ESP_LOGI(TAG, "upgrade skip: appVersion already current (%s)", cur_app);
    }
    return !same;
}

int upgrade_manager_trigger(GlobalState *global_state, const upgrade_image_info_t *upgrade)
{
    if (!global_state || !upgrade) {
        return ERR_INVALID_PARAM;
    }
    if (!upgrade_info_target_matches(upgrade)) {
        return ERR_INVALID_PARAM;
    }
    if (upgrade_manager_is_busy()) {
        return ERR_BUSY;
    }

    upgrade_task_arg_t *arg = (upgrade_task_arg_t *)heap_caps_malloc(sizeof(*arg), MALLOC_CAP_SPIRAM);
    if (!arg) {
        arg = (upgrade_task_arg_t *)malloc(sizeof(*arg));
    }
    if (!arg) {
        return ERR_NO_MEMORY;
    }
    memset(arg, 0, sizeof(*arg));
    arg->global_state = global_state;
    memcpy(&arg->info, upgrade, sizeof(arg->info));
    global_state->SYSTEM_MODULE.upgrade_report_to_server = true;

    set_busy(true);
    ESP_LOGI(TAG, "upgrade kickoff task create(psram): stack_bytes=%u free_heap=%u largest_8bit=%u free_internal=%u largest_internal=%u free_psram=%u largest_psram=%u",
             (unsigned)UPGRADE_KICKOFF_STACK_BYTES,
             (unsigned)esp_get_free_heap_size(),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM));
    BaseType_t ok = xTaskCreateWithCaps(upgrade_kickoff_task,
                                        "upgrade_kickoff",
                                        UPGRADE_KICKOFF_STACK_BYTES,
                                        arg,
                                        tskIDLE_PRIORITY + 2,
                                        NULL,
                                        MALLOC_CAP_SPIRAM);
    if (ok != pdPASS) {
        ESP_LOGE(TAG, "upgrade kickoff task create failed: free_heap=%u largest_8bit=%u free_internal=%u largest_internal=%u",
                 (unsigned)esp_get_free_heap_size(),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT),
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
        free(arg);
        set_busy(false);
        return ERR_THREAD_CREATE_FAIL;
    }
    return ERR_OK;
}

/* ---- report helpers ---- */

static const char *REPORT_TAG = "upgrade_report";

static bool report_url_has_suffix(const char *url, const char *suffix)
{
    if (!url || !suffix) {
        return false;
    }
    const char *end = url + strlen(url);
    const char *q = strchr(url, '?');
    if (q && q < end) {
        end = q;
    }
    const char *h = strchr(url, '#');
    if (h && h < end) {
        end = h;
    }
    size_t path_len = (size_t)(end - url);
    size_t suffix_len = strlen(suffix);
    if (path_len < suffix_len) {
        return false;
    }
    return strncasecmp(url + path_len - suffix_len, suffix, suffix_len) == 0;
}

static bool report_url_has_prefix(const char *url, const char *prefix)
{
    if (!url || !prefix) {
        return false;
    }
    size_t n = strlen(prefix);
    return strncasecmp(url, prefix, n) == 0;
}

static const char *upgrade_kind_from_url(const char *url)
{
    if (report_url_has_suffix(url, ".tar.gz")) return "bundle";
    if (report_url_has_suffix(url, ".bin")) return "bin";
    if (report_url_has_suffix(url, ".www")) return "www";
    if (report_url_has_suffix(url, ".param")) return "param";
    return "unknown";
}

static const char *upgrade_scheme_from_url(const char *url)
{
    if (report_url_has_prefix(url, "https://")) return "https";
    if (report_url_has_prefix(url, "http://")) return "http";
    return "unknown";
}

void set_upgrade_report_bytes(SystemModule *module,
                              const char *status,
                              int errcode,
                              int progress,
                              uint64_t current_bytes,
                              uint64_t total_bytes)
{
    if (!module) {
        return;
    }
    if (status) {
        snprintf(module->upgrade_status, sizeof(module->upgrade_status), "%s", status);
    }
    module->upgrade_errcode = errcode;
    if (progress < 0) {
        progress = 0;
    } else if (progress > 100) {
        progress = 100;
    }
    module->upgrade_progress = progress;
    module->upgrade_current_bytes = current_bytes;
    module->upgrade_total_bytes = total_bytes;
}

static void set_upgrade_report(SystemModule *module, const char *status, int errcode, int progress)
{
    uint64_t current_bytes = module ? module->upgrade_current_bytes : 0;
    uint64_t total_bytes = module ? module->upgrade_total_bytes : 0;
    set_upgrade_report_bytes(module, status, errcode, progress, current_bytes, total_bytes);
}

bool should_log_progress_step(int prev, int now)
{
    if (now <= 0) return false;
    if (prev <= 0) return true;
    return (prev / UPGRADE_PROGRESS_LOG_STEP) != (now / UPGRADE_PROGRESS_LOG_STEP);
}

void log_upgrade_tracef(const upgrade_image_info_t *upgrade, const char *stage, const char *fmt, ...)
{
    char detail[192] = {0};
    if (fmt && fmt[0] != '\0') {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(detail, sizeof(detail), fmt, ap);
        va_end(ap);
    }
    ESP_LOGI(REPORT_TAG, "upgrade trace kind=%s scheme=%s stage=%s %s",
             upgrade_kind_from_url(upgrade ? upgrade->url : NULL),
             upgrade_scheme_from_url(upgrade ? upgrade->url : NULL),
             stage ? stage : "?",
             detail);
}

void persist_versions_after_success(const upgrade_image_info_t *upgrade)
{
    (void)upgrade;
}

static void update_upgrade_meta(SystemModule *module, const upgrade_image_info_t *upgrade)
{
    if (!module || !upgrade) {
        return;
    }
    snprintf(module->upgrade_hw_version, sizeof(module->upgrade_hw_version), "%s", upgrade->hw_version);
    snprintf(module->upgrade_sdk_version, sizeof(module->upgrade_sdk_version), "%s", upgrade->sdk_version);
    snprintf(module->upgrade_app_version, sizeof(module->upgrade_app_version), "%s", upgrade->app_version);
    snprintf(module->upgrade_model, sizeof(module->upgrade_model), "%s", upgrade->model);
}

void upgrade_begin_common(SystemModule *module,
                          const upgrade_image_info_t *upgrade,
                          const char *filename,
                          const char *stage)
{
    if (!module || !upgrade) {
        return;
    }
    module->is_firmware_update = true;
    if (filename) {
        snprintf(module->firmware_update_filename, sizeof(module->firmware_update_filename), "%s", filename);
    }
    snprintf(module->firmware_update_status, sizeof(module->firmware_update_status), "Starting...");
    update_upgrade_meta(module, upgrade);
    set_upgrade_report(module, "downloading", 0, 0);
    log_upgrade_tracef(upgrade, stage ? stage : "start", "begin");
}

void upgrade_mark_checking(SystemModule *module)
{
    set_upgrade_report(module, "checking", 0, 100);
}

void upgrade_mark_success(SystemModule *module,
                          const upgrade_image_info_t *upgrade,
                          const char *stage,
                          const char *fmt, ...)
{
    char detail[192] = {0};
    if (!module || !upgrade) {
        return;
    }
    snprintf(module->firmware_update_status, sizeof(module->firmware_update_status), "Rebooting...");
    set_upgrade_report(module, "successed", 0, 100);
    persist_versions_after_success(upgrade);
    if (fmt && fmt[0] != '\0') {
        va_list ap;
        va_start(ap, fmt);
        vsnprintf(detail, sizeof(detail), fmt, ap);
        va_end(ap);
    }
    log_upgrade_tracef(upgrade, stage ? stage : "success", "%s", detail);
}

void upgrade_mark_failed(SystemModule *module,
                         const upgrade_image_info_t *upgrade,
                         int errcode,
                         const char *stage)
{
    if (!module) {
        return;
    }
    snprintf(module->firmware_update_status, sizeof(module->firmware_update_status), "Upgrade Failed");
    set_upgrade_report(module, "failed", errcode, module->upgrade_progress);
    log_upgrade_tracef(upgrade, stage ? stage : "failed", "rc=%d", errcode);
}

/* ---- OTA boot helpers ---- */

typedef struct {
    const esp_partition_t *partition;
    TaskHandle_t owner_task;
} ota_boot_setter_arg_t;

static void ota_boot_setter_task(void *arg)
{
    ota_boot_setter_arg_t *boot_arg = (ota_boot_setter_arg_t *)arg;
    int result = ERR_INVALID_PARAM;
    if (!boot_arg || !boot_arg->partition) {
        result = ERR_INVALID_PARAM;
    } else {
        result = (esp_ota_set_boot_partition(boot_arg->partition) == ESP_OK) ? ERR_OK : ERR_FAIL;
    }
    if (boot_arg && boot_arg->owner_task) {
        xTaskNotify(boot_arg->owner_task, (uint32_t)(int32_t)result, eSetValueWithOverwrite);
    }
    if (boot_arg) {
        free(boot_arg);
    }
    vTaskDelete(NULL);
}

static int upgrade_ota_set_boot_partition_internal(const esp_partition_t *partition)
{
    if (!partition) {
        return ERR_INVALID_PARAM;
    }

    ota_boot_setter_arg_t *arg = (ota_boot_setter_arg_t *)malloc(sizeof(*arg));
    if (!arg) {
        return ERR_NO_MEMORY;
    }
    arg->partition = partition;
    arg->owner_task = xTaskGetCurrentTaskHandle();

    BaseType_t ok = xTaskCreate(ota_boot_setter_task,
                                "ota_boot_setter",
                                UPGRADE_BOOT_SETTER_STACK_BYTES,
                                arg,
                                tskIDLE_PRIORITY + 3,
                                NULL);
    if (ok != pdPASS) {
        free(arg);
        return ERR_THREAD_CREATE_FAIL;
    }

    uint32_t notify_value = (uint32_t)(int32_t)ERR_TIMEOUT;
    if (xTaskNotifyWait(0, UINT32_MAX, &notify_value, pdMS_TO_TICKS(UPGRADE_BOOT_SETTER_WAIT_MS)) != pdTRUE) {
        return ERR_TIMEOUT;
    }
    return (int)(int32_t)notify_value;
}

/* ---- small upgrade utils ---- */

void upgrade_md5_to_hex(const unsigned char md5[16], char out[33])
{
    for (int i = 0; i < 16; i++) {
        sprintf(out + (i * 2), "%02x", md5[i]);
    }
    out[32] = '\0';
}

bool upgrade_verify_md5_hex(const char *expected, const char *actual, bool allow_empty_expected)
{
    if (!expected || expected[0] == '\0') {
        return allow_empty_expected;
    }
    if (!actual || actual[0] == '\0') {
        return false;
    }
    return strcasecmp(expected, actual) == 0;
}

static bool upgrade_verify_md5_bin(const unsigned char expected[16], const unsigned char actual[16])
{
    if (!expected || !actual) {
        return false;
    }
    return memcmp(expected, actual, 16) == 0;
}
