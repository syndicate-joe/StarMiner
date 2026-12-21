#include "upgrade/upgrade_transfer.h"
#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "mbedtls/md5.h"
#include "upgrade/upgrade_bundle.h"
#include "upgrade/upgrade_transport.h"
#include "errcode.h"

static const char *TAG = "upgrade_pipe";
static const char *DOWNLOADER_TAG = "upgrade_downloader";

void set_upgrade_report_bytes(SystemModule *module,
                              const char *status,
                              int errcode,
                              int progress,
                              uint64_t current_bytes,
                              uint64_t total_bytes);
bool should_log_progress_step(int prev, int now);
void log_upgrade_tracef(const upgrade_image_info_t *upgrade, const char *stage, const char *fmt, ...);
void upgrade_md5_to_hex(const unsigned char md5[16], char out[33]);

void upgrade_pipe_request_abort(upgrade_pipe_ctx_t *ctx)
{
    if (ctx) {
        ctx->abort = true;
    }
}

void upgrade_pipe_send_error(upgrade_pipe_ctx_t *ctx, int errcode)
{
    if (!ctx || !ctx->data_queue) {
        return;
    }
    upgrade_pipe_msg_t msg = {
        .type = UPGRADE_PIPE_MSG_ERROR,
        .errcode = errcode,
    };
    (void)xQueueSend(ctx->data_queue, &msg, pdMS_TO_TICKS(UPGRADE_QUEUE_WAIT_MS));
}

int upgrade_pipe_init(upgrade_pipe_ctx_t *ctx)
{
    if (!ctx) {
        return ERR_INVALID_PARAM;
    }
    ctx->free_queue = xQueueCreate(UPGRADE_PIPE_SLOT_COUNT, sizeof(unsigned char *));
    ctx->data_queue = xQueueCreate(UPGRADE_PIPE_SLOT_COUNT + 2, sizeof(upgrade_pipe_msg_t));
    if (!ctx->free_queue || !ctx->data_queue) {
        upgrade_pipe_deinit(ctx);
        return ERR_NO_MEMORY;
    }

    for (size_t i = 0; i < UPGRADE_PIPE_SLOT_COUNT; i++) {
        ctx->slots[i] = (unsigned char *)heap_caps_malloc(UPGRADE_PIPE_SLOT_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        if (!ctx->slots[i]) {
            upgrade_pipe_deinit(ctx);
            return ERR_NO_MEMORY;
        }
        if (xQueueSend(ctx->free_queue, &ctx->slots[i], 0) != pdTRUE) {
            upgrade_pipe_deinit(ctx);
            return ERR_QUEUE_FULL;
        }
    }

    return ERR_OK;
}

void upgrade_pipe_deinit(upgrade_pipe_ctx_t *ctx)
{
    if (!ctx) {
        return;
    }
    if (ctx->free_queue) {
        vQueueDelete(ctx->free_queue);
        ctx->free_queue = NULL;
    }
    if (ctx->data_queue) {
        vQueueDelete(ctx->data_queue);
        ctx->data_queue = NULL;
    }
    for (size_t i = 0; i < UPGRADE_PIPE_SLOT_COUNT; i++) {
        if (ctx->slots[i]) {
            free(ctx->slots[i]);
            ctx->slots[i] = NULL;
        }
    }
}

bool upgrade_pipe_stop_and_wait(upgrade_pipe_ctx_t *ctx, TickType_t max_wait_ticks)
{
    if (!ctx) {
        return true;
    }
    upgrade_pipe_request_abort(ctx);
    upgrade_pipe_send_error(ctx, ERR_FAIL);

    TickType_t start = xTaskGetTickCount();
    TickType_t last_log = start;
    while ((ctx->downloader_task && !ctx->downloader_done) ||
           (ctx->writer_task && !ctx->writer_done)) {
        (void)ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(UPGRADE_QUEUE_WAIT_MS));
        TickType_t now = xTaskGetTickCount();
        if ((now - start) >= max_wait_ticks) {
            ESP_LOGE(TAG,
                     "OTA pipe stop timeout: downloader_done=%d writer_done=%d",
                     ctx->downloader_done ? 1 : 0,
                     ctx->writer_done ? 1 : 0);
            return false;
        }
        if ((now - last_log) >= pdMS_TO_TICKS(UPGRADE_QUEUE_WAIT_MS)) {
            ESP_LOGW(TAG,
                     "OTA pipe waiting for tasks: downloader_done=%d writer_done=%d",
                     ctx->downloader_done ? 1 : 0,
                     ctx->writer_done ? 1 : 0);
            last_log = now;
        }
    }
    return true;
}

int upgrade_pipe_run_transfer(upgrade_pipe_ctx_t *pipe_ctx, const upgrade_pipe_run_config_t *config)
{
    if (!pipe_ctx || !config || !config->downloader_task || !config->downloader_arg) {
        return ERR_INVALID_PARAM;
    }

    pipe_ctx->owner_task = xTaskGetCurrentTaskHandle();
    pipe_ctx->downloader_result = ERR_FAIL;
    pipe_ctx->writer_result = ERR_FAIL;
    int64_t transfer_start_us = 0;
    int ret = ERR_OK;

    ret = upgrade_pipe_init(pipe_ctx);
    if (ret != ERR_OK) {
        return ret;
    }

    transfer_start_us = esp_timer_get_time();
    bool timed_out = false;
    log_upgrade_tracef(pipe_ctx->upgrade,
                       "transfer_start",
                       "total=%d pipe_slot=%u slot_count=%u writer_bounce=%u",
                       pipe_ctx->content_length,
                       (unsigned)UPGRADE_PIPE_SLOT_SIZE,
                       (unsigned)UPGRADE_PIPE_SLOT_COUNT,
                       (unsigned)UPGRADE_WRITER_BOUNCE_SIZE);

    BaseType_t ok = xTaskCreate(upgrade_writer_task,
                                config->writer_name ? config->writer_name : "ota_writer",
                                UPGRADE_WRITER_STACK_BYTES,
                                pipe_ctx,
                                tskIDLE_PRIORITY + 3,
                                &pipe_ctx->writer_task);
    if (ok != pdPASS) {
        log_upgrade_tracef(pipe_ctx->upgrade,
                           "transfer_done",
                           "rc=%d elapsed_ms=0 bytes=%d avg_kib_s=0 free_q=%u data_q=%u",
                           ERR_THREAD_CREATE_FAIL,
                           pipe_ctx->total_written,
                           (unsigned)uxQueueMessagesWaiting(pipe_ctx->free_queue),
                           (unsigned)uxQueueMessagesWaiting(pipe_ctx->data_queue));
        upgrade_pipe_deinit(pipe_ctx);
        return ERR_THREAD_CREATE_FAIL;
    }

    ok = xTaskCreateWithCaps(config->downloader_task,
                             config->downloader_name ? config->downloader_name : "ota_downloader",
                             UPGRADE_DOWNLOADER_STACK_BYTES,
                             config->downloader_arg,
                             tskIDLE_PRIORITY + 2,
                             &pipe_ctx->downloader_task,
                             MALLOC_CAP_SPIRAM);
    if (ok != pdPASS) {
        upgrade_pipe_request_abort(pipe_ctx);
        upgrade_pipe_send_error(pipe_ctx, ERR_THREAD_CREATE_FAIL);
        bool pipe_stopped = upgrade_pipe_stop_and_wait(pipe_ctx, pdMS_TO_TICKS(UPGRADE_PIPE_STOP_WAIT_MS));
        log_upgrade_tracef(pipe_ctx->upgrade,
                           "transfer_done",
                           "rc=%d elapsed_ms=%lld bytes=%d avg_kib_s=0 free_q=%u data_q=%u",
                           ERR_THREAD_CREATE_FAIL,
                           (long long)((esp_timer_get_time() - transfer_start_us) / 1000),
                           pipe_ctx->total_written,
                           (unsigned)uxQueueMessagesWaiting(pipe_ctx->free_queue),
                           (unsigned)uxQueueMessagesWaiting(pipe_ctx->data_queue));
        if (pipe_stopped) {
            upgrade_pipe_deinit(pipe_ctx);
        }
        return ERR_THREAD_CREATE_FAIL;
    }

    while (!pipe_ctx->downloader_done || !pipe_ctx->writer_done) {
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(UPGRADE_HEADER_WAIT_MS));
        if (!pipe_ctx->downloader_done || !pipe_ctx->writer_done) {
            // Long millisecond intervals overflow the SDK's 32-bit tick conversion.
            if ((esp_timer_get_time() - transfer_start_us) >= (int64_t)UPGRADE_PIPE_TRANSFER_TIMEOUT_MS * 1000) {
                timed_out = true;
                ret = ERR_TIMEOUT;
                ESP_LOGE(TAG,
                         "OTA pipe transfer timeout: timeout_ms=%u downloader_done=%d writer_done=%d bytes=%d",
                         (unsigned)UPGRADE_PIPE_TRANSFER_TIMEOUT_MS,
                         pipe_ctx->downloader_done ? 1 : 0,
                         pipe_ctx->writer_done ? 1 : 0,
                         pipe_ctx->total_written);
                upgrade_pipe_request_abort(pipe_ctx);
                upgrade_pipe_send_error(pipe_ctx, ERR_TIMEOUT);
                break;
            }
        }
        if (pipe_ctx->abort && (!pipe_ctx->downloader_done || !pipe_ctx->writer_done)) {
            upgrade_pipe_send_error(pipe_ctx,
                                    pipe_ctx->downloader_result != ERR_OK ? pipe_ctx->downloader_result : pipe_ctx->writer_result);
        }
    }

    if (timed_out) {
        ret = ERR_TIMEOUT;
    } else if (pipe_ctx->downloader_result != ERR_OK) {
        ret = pipe_ctx->downloader_result;
    } else if (pipe_ctx->writer_result != ERR_OK) {
        ret = pipe_ctx->writer_result;
    } else if (pipe_ctx->ota_partition && !pipe_ctx->ota_finalized) {
        ret = ERR_FAIL;
    } else {
        ret = ERR_OK;
    }

    int64_t elapsed_us = esp_timer_get_time() - transfer_start_us;
    int64_t elapsed_ms = elapsed_us / 1000;
    uint32_t avg_kib_s = 0;
    if (elapsed_us > 0 && pipe_ctx->total_written > 0) {
        avg_kib_s = (uint32_t)(((uint64_t)pipe_ctx->total_written * 1000000ULL) /
                               (uint64_t)elapsed_us / 1024ULL);
    }
    log_upgrade_tracef(pipe_ctx->upgrade,
                       "transfer_done",
                       "rc=%d elapsed_ms=%lld bytes=%d avg_kib_s=%u free_q=%u data_q=%u",
                       ret,
                       (long long)elapsed_ms,
                       pipe_ctx->total_written,
                       (unsigned)avg_kib_s,
                       (unsigned)uxQueueMessagesWaiting(pipe_ctx->free_queue),
                       (unsigned)uxQueueMessagesWaiting(pipe_ctx->data_queue));

    if (timed_out) {
        return ERR_TIMEOUT;
    }
    if (pipe_ctx->downloader_result != ERR_OK) {
        return pipe_ctx->downloader_result;
    }
    if (pipe_ctx->writer_result != ERR_OK) {
        return pipe_ctx->writer_result;
    }
    if (pipe_ctx->ota_partition && !pipe_ctx->ota_finalized) {
        return ERR_FAIL;
    }

    return ERR_OK;
}

int upgrade_pipe_run_transfer_checked(upgrade_pipe_ctx_t *pipe_ctx,
                                      const upgrade_pipe_run_config_t *config,
                                      int expected_total,
                                      int mismatch_err,
                                      const char *label)
{
    int ret = upgrade_pipe_run_transfer(pipe_ctx, config);
    if (ret != ERR_OK) {
        return ret;
    }
    if (expected_total >= 0 && pipe_ctx->total_written != expected_total) {
        ESP_LOGE(TAG,
                 "%s size mismatch written=%d expected=%d",
                 label ? label : "OTA pipe",
                 pipe_ctx->total_written,
                 expected_total);
        return mismatch_err;
    }
    return ERR_OK;
}

bool upgrade_pipe_cleanup_after_run(upgrade_pipe_ctx_t *pipe_ctx, int *ret)
{
    bool pipe_stopped = upgrade_pipe_stop_and_wait(pipe_ctx, pdMS_TO_TICKS(UPGRADE_PIPE_STOP_WAIT_MS));
    if (!pipe_stopped && ret && *ret == ERR_OK) {
        *ret = ERR_FAIL;
    }
    if (pipe_stopped) {
        upgrade_pipe_deinit(pipe_ctx);
    }
    return pipe_stopped;
}

/* ---- writer task ---- */
void upgrade_writer_task(void *arg)
{
    upgrade_pipe_ctx_t *ctx = (upgrade_pipe_ctx_t *)arg;
    int ret = ERR_OK;
    unsigned char *bounce = NULL;

    if (!ctx || !ctx->data_queue || !ctx->free_queue) {
        ret = ERR_INVALID_PARAM;
        goto done;
    }

    bounce = (unsigned char *)heap_caps_malloc(UPGRADE_WRITER_BOUNCE_SIZE, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!bounce) {
        ret = ERR_NO_MEMORY;
        goto done;
    }
    if (ctx->ota_partition) {
        if (esp_ota_begin(ctx->ota_partition, OTA_WITH_SEQUENTIAL_WRITES, &ctx->ota_handle) != ESP_OK) {
            ret = ERR_FAIL;
            goto done;
        }
        ctx->ota_started = true;
    }

    while (!ctx->abort) {
        upgrade_pipe_msg_t msg = {0};
        if (xQueueReceive(ctx->data_queue, &msg, pdMS_TO_TICKS(UPGRADE_QUEUE_WAIT_MS)) != pdTRUE) {
            continue;
        }

        if (msg.type == UPGRADE_PIPE_MSG_ERROR) {
            ret = msg.errcode != ERR_OK ? msg.errcode : ERR_FAIL;
            goto done;
        }
        if (msg.type == UPGRADE_PIPE_MSG_EOF) {
            if (ctx->www_partition && ctx->www_erase_size > ctx->www_erased_upto) {
                if (lt_bundle_erase_www_for_write(ctx->www_partition,
                                                  ctx->www_erase_size,
                                                  &ctx->www_erased_upto) != ESP_OK) {
                    ret = ERR_FILE_IO;
                    goto done;
                }
            }
            if (ctx->ota_started) {
                if (esp_ota_end(ctx->ota_handle) != ESP_OK) {
                    ret = ERR_FAIL;
                    goto done;
                }
                ctx->ota_started = false;
                ctx->ota_finalized = true;
            }
            break;
        }
        if (msg.type != UPGRADE_PIPE_MSG_DATA || !msg.buf || msg.len == 0) {
            ret = ERR_INVALID_PARAM;
            goto done;
        }

        size_t offset = 0;
        while (offset < msg.len) {
            size_t n = msg.len - offset;
            if (n > UPGRADE_WRITER_BOUNCE_SIZE) {
                n = UPGRADE_WRITER_BOUNCE_SIZE;
            }
            memcpy(bounce, msg.buf + offset, n);
            if (msg.target == UPGRADE_WRITE_TARGET_WWW) {
                if (!ctx->www_partition) {
                    ret = ERR_INVALID_PARAM;
                    (void)xQueueSend(ctx->free_queue, &msg.buf, 0);
                    goto done;
                }
                if (lt_bundle_erase_www_for_write(ctx->www_partition,
                                                  msg.offset + offset + n,
                                                  &ctx->www_erased_upto) != ESP_OK) {
                    ret = ERR_FILE_IO;
                    (void)xQueueSend(ctx->free_queue, &msg.buf, 0);
                    goto done;
                }
                if (esp_partition_write(ctx->www_partition, msg.offset + offset, bounce, n) != ESP_OK) {
                    ret = ERR_FILE_IO;
                    (void)xQueueSend(ctx->free_queue, &msg.buf, 0);
                    goto done;
                }
            } else {
                if (esp_ota_write(ctx->ota_handle, bounce, n) != ESP_OK) {
                    ret = ERR_FILE_IO;
                    (void)xQueueSend(ctx->free_queue, &msg.buf, 0);
                    goto done;
                }
            }
            offset += n;
        }

        int prev_total = ctx->total_written;
        ctx->total_written += (int)msg.len;
        int progress = (ctx->content_length > 0) ? (int)((ctx->total_written * 100) / ctx->content_length) : 0;
        set_upgrade_report_bytes(&ctx->global_state->SYSTEM_MODULE,
                                 "downloading",
                                 0,
                                 progress,
                                 ctx->total_written,
                                 ctx->content_length > 0 ? (uint64_t)ctx->content_length : 0);
        if (should_log_progress_step(prev_total, ctx->total_written)) {
            log_upgrade_tracef(ctx->upgrade,
                               "chunk",
                               "got=%u total=%d/%d free_q=%u data_q=%u writer_hwm=%u",
                               (unsigned)msg.len,
                               ctx->total_written,
                               ctx->content_length,
                               (unsigned)uxQueueMessagesWaiting(ctx->free_queue),
                               (unsigned)uxQueueMessagesWaiting(ctx->data_queue),
                               (unsigned)uxTaskGetStackHighWaterMark(NULL));
        }

        (void)xQueueSend(ctx->free_queue, &msg.buf, pdMS_TO_TICKS(UPGRADE_QUEUE_WAIT_MS));
        vTaskDelay(pdMS_TO_TICKS(UPGRADE_STREAM_CHUNK_DELAY_MS));
    }

done:
    if (ctx && ret != ERR_OK) {
        upgrade_pipe_request_abort(ctx);
    }
    if (ctx && ctx->ota_started) {
        esp_ota_abort(ctx->ota_handle);
        ctx->ota_started = false;
    }
    if (bounce) {
        free(bounce);
    }
    if (ctx && ctx->owner_task) {
        log_upgrade_tracef(ctx->upgrade,
                           "writer_done",
                           "rc=%d hwm=%u free_internal=%u largest_internal=%u free_psram=%u largest_psram=%u",
                           ret,
                           (unsigned)uxTaskGetStackHighWaterMark(NULL),
                           (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                           (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
                           (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
                           (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM));
        ctx->writer_result = ret;
        ctx->writer_done = true;
        xTaskNotifyGive(ctx->owner_task);
    }
    vTaskDelete(NULL);
}

/* ---- downloader tasks ---- */

static void http_stream_downloader_task(void *arg, upgrade_write_target_t target)
{
    upgrade_pipe_ctx_t *ctx = (upgrade_pipe_ctx_t *)arg;
    int ret = ERR_OK;
    size_t offset = 0;
    mbedtls_md5_context md5;
    bool md5_inited = false;
    unsigned char md5_actual[16] = {0};

    if (!ctx || !ctx->client || !ctx->free_queue || !ctx->data_queue) {
        ret = ERR_INVALID_PARAM;
        goto done;
    }

    mbedtls_md5_init(&md5);
    mbedtls_md5_starts(&md5);
    md5_inited = true;

    while (!ctx->abort) {
        unsigned char *slot = NULL;
        if (xQueueReceive(ctx->free_queue, &slot, pdMS_TO_TICKS(UPGRADE_QUEUE_WAIT_MS)) != pdTRUE) {
            continue;
        }
        if (!slot) {
            ret = ERR_INVALID_PARAM;
            goto done;
        }

        int r = esp_http_client_read(ctx->client, (char *)slot, UPGRADE_PIPE_SLOT_SIZE);
        if (r < 0) {
            ret = ERR_COMM_RECV_FAIL;
            (void)xQueueSend(ctx->free_queue, &slot, 0);
            goto done;
        }
        if (r == 0) {
            (void)xQueueSend(ctx->free_queue, &slot, 0);
            mbedtls_md5_finish(&md5, md5_actual);
            upgrade_md5_to_hex(md5_actual, ctx->md5_actual_hex);
            upgrade_pipe_msg_t eof = {
                .type = UPGRADE_PIPE_MSG_EOF,
            };
            while (!ctx->abort &&
                   xQueueSend(ctx->data_queue, &eof, pdMS_TO_TICKS(UPGRADE_QUEUE_WAIT_MS)) != pdTRUE) {
            }
            goto done;
        }

        upgrade_pipe_msg_t msg = {
            .type = UPGRADE_PIPE_MSG_DATA,
            .target = target,
            .buf = slot,
            .len = (size_t)r,
            .offset = offset,
        };
        mbedtls_md5_update(&md5, slot, (size_t)r);
        offset += (size_t)r;
        bool sent = false;
        while (!ctx->abort) {
            if (xQueueSend(ctx->data_queue, &msg, pdMS_TO_TICKS(UPGRADE_QUEUE_WAIT_MS)) == pdTRUE) {
                sent = true;
                break;
            }
        }
        if (!sent) {
            (void)xQueueSend(ctx->free_queue, &slot, 0);
            break;
        }
    }

done:
    if (ctx) {
        ctx->downloader_result = ret;
    }
    if (md5_inited) {
        mbedtls_md5_free(&md5);
    }
    if (ctx && ret != ERR_OK) {
        upgrade_pipe_request_abort(ctx);
        upgrade_pipe_send_error(ctx, ret);
    }
    if (ctx) {
        log_upgrade_tracef(ctx->upgrade,
                           "downloader_done",
                           "rc=%d hwm=%u free_psram=%u largest_psram=%u free_internal=%u largest_internal=%u",
                           ret,
                           (unsigned)uxTaskGetStackHighWaterMark(NULL),
                           (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
                           (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM),
                           (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                           (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    }
    if (ctx && ctx->owner_task) {
        ctx->downloader_done = true;
        xTaskNotifyGive(ctx->owner_task);
    }
    vTaskDelete(NULL);
}

void http_ota_downloader_task(void *arg)
{
    http_stream_downloader_task(arg, UPGRADE_WRITE_TARGET_OTA);
}

void http_www_downloader_task(void *arg)
{
    http_stream_downloader_task(arg, UPGRADE_WRITE_TARGET_WWW);
}

void http_bundle_downloader_task(void *arg)
{
    http_bundle_downloader_arg_t *bundle_arg = (http_bundle_downloader_arg_t *)arg;
    upgrade_pipe_ctx_t *ctx = bundle_arg ? bundle_arg->pipe : NULL;
    int ret = ERR_OK;
    mbedtls_md5_context md5;
    mbedtls_md5_context www_md5;
    mbedtls_md5_context bin_md5;
    bool md5_inited = false;
    bool www_md5_inited = false;
    bool bin_md5_inited = false;
    unsigned char md5_actual[16] = {0};
    const struct {
        upgrade_write_target_t target;
        uint32_t size;
    } sections[] = {
        { UPGRADE_WRITE_TARGET_WWW, bundle_arg ? bundle_arg->www_size : 0 },
        { UPGRADE_WRITE_TARGET_OTA, bundle_arg ? bundle_arg->bin_size : 0 },
    };

    if (!ctx || !ctx->client || !ctx->free_queue || !ctx->data_queue) {
        ret = ERR_INVALID_PARAM;
        goto done;
    }

    mbedtls_md5_init(&md5);
    mbedtls_md5_starts(&md5);
    md5_inited = true;
    if (ctx->md5_prefix_len > 0) {
        mbedtls_md5_update(&md5, ctx->md5_prefix, ctx->md5_prefix_len);
    }
    mbedtls_md5_init(&www_md5);
    mbedtls_md5_starts(&www_md5);
    www_md5_inited = true;
    mbedtls_md5_init(&bin_md5);
    mbedtls_md5_starts(&bin_md5);
    bin_md5_inited = true;

    for (size_t section_index = 0; section_index < sizeof(sections) / sizeof(sections[0]) && !ctx->abort; section_index++) {
        size_t section_read = 0;
        while (section_read < sections[section_index].size && !ctx->abort) {
            unsigned char *slot = NULL;
            if (xQueueReceive(ctx->free_queue, &slot, pdMS_TO_TICKS(UPGRADE_QUEUE_WAIT_MS)) != pdTRUE) {
                continue;
            }
            if (!slot) {
                ret = ERR_INVALID_PARAM;
                goto done;
            }

            size_t need = (size_t)sections[section_index].size - section_read;
            size_t want = need > UPGRADE_PIPE_SLOT_SIZE ? UPGRADE_PIPE_SLOT_SIZE : need;
            size_t got_total = 0;
            while (got_total < want && !ctx->abort) {
                int r = esp_http_client_read(ctx->client, (char *)slot + got_total, (int)(want - got_total));
                if (r < 0) {
                    ret = ERR_COMM_RECV_FAIL;
                    (void)xQueueSend(ctx->free_queue, &slot, 0);
                    goto done;
                }
                if (r == 0) {
                    ret = ERR_COMM_RECV_FAIL;
                    (void)xQueueSend(ctx->free_queue, &slot, 0);
                    goto done;
                }
                got_total += (size_t)r;
            }
            if (ctx->abort) {
                (void)xQueueSend(ctx->free_queue, &slot, 0);
                break;
            }

            mbedtls_md5_update(&md5, slot, got_total);
            if (sections[section_index].target == UPGRADE_WRITE_TARGET_WWW) {
                mbedtls_md5_update(&www_md5, slot, got_total);
            } else {
                mbedtls_md5_update(&bin_md5, slot, got_total);
            }
            upgrade_pipe_msg_t msg = {
                .type = UPGRADE_PIPE_MSG_DATA,
                .target = sections[section_index].target,
                .buf = slot,
                .len = got_total,
                .offset = section_read,
            };
            section_read += got_total;
            bool sent = false;
            while (!ctx->abort) {
                if (xQueueSend(ctx->data_queue, &msg, pdMS_TO_TICKS(UPGRADE_QUEUE_WAIT_MS)) == pdTRUE) {
                    sent = true;
                    break;
                }
            }
            if (!sent) {
                (void)xQueueSend(ctx->free_queue, &slot, 0);
                break;
            }
        }
    }

    if (!ctx->abort) {
        mbedtls_md5_finish(&md5, md5_actual);
        upgrade_md5_to_hex(md5_actual, ctx->md5_actual_hex);
        mbedtls_md5_finish(&www_md5, ctx->www_md5_actual);
        upgrade_md5_to_hex(ctx->www_md5_actual, ctx->www_md5_actual_hex);
        mbedtls_md5_finish(&bin_md5, ctx->bin_md5_actual);
        upgrade_md5_to_hex(ctx->bin_md5_actual, ctx->bin_md5_actual_hex);
        upgrade_pipe_msg_t eof = {
            .type = UPGRADE_PIPE_MSG_EOF,
        };
        while (!ctx->abort &&
               xQueueSend(ctx->data_queue, &eof, pdMS_TO_TICKS(UPGRADE_QUEUE_WAIT_MS)) != pdTRUE) {
        }
    }

done:
    if (ctx) {
        ctx->downloader_result = ret;
    }
    if (md5_inited) {
        mbedtls_md5_free(&md5);
    }
    if (www_md5_inited) {
        mbedtls_md5_free(&www_md5);
    }
    if (bin_md5_inited) {
        mbedtls_md5_free(&bin_md5);
    }
    if (ctx && ret != ERR_OK) {
        upgrade_pipe_request_abort(ctx);
        upgrade_pipe_send_error(ctx, ret);
    }
    if (ctx) {
        log_upgrade_tracef(ctx->upgrade,
                           "downloader_done",
                           "rc=%d hwm=%u free_psram=%u largest_psram=%u free_internal=%u largest_internal=%u",
                           ret,
                           (unsigned)uxTaskGetStackHighWaterMark(NULL),
                           (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
                           (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM),
                           (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                           (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    }
    if (ctx && ctx->owner_task) {
        ctx->downloader_done = true;
        xTaskNotifyGive(ctx->owner_task);
    }
    vTaskDelete(NULL);
}

static void https_range_downloader_task(void *arg, upgrade_write_target_t target)
{
    https_ota_range_downloader_arg_t *range_arg = (https_ota_range_downloader_arg_t *)arg;
    upgrade_pipe_ctx_t *ctx = range_arg ? range_arg->pipe : NULL;
    int ret = ERR_OK;
    tls_http_conn_t conn = {0};
    mbedtls_md5_context md5;
    bool md5_inited = false;
    unsigned char md5_actual[16] = {0};

    if (!ctx || !range_arg || !range_arg->url || !ctx->free_queue || !ctx->data_queue || range_arg->total_len <= 0) {
        ret = ERR_INVALID_PARAM;
        goto done;
    }

    mbedtls_md5_init(&md5);
    mbedtls_md5_starts(&md5);
    md5_inited = true;

    int offset = 0;
    bool weak_network_mode = false;
    int consecutive_retry_failures = 0;
    while (offset < range_arg->total_len && !ctx->abort) {
        bool piece_ok = false;
        int got_ok = 0;
        unsigned char *slot = NULL;

        if (xQueueReceive(ctx->free_queue, &slot, pdMS_TO_TICKS(UPGRADE_QUEUE_WAIT_MS)) != pdTRUE) {
            continue;
        }
        if (!slot) {
            ret = ERR_INVALID_PARAM;
            goto done;
        }

        for (int attempt = 1; attempt <= UPGRADE_RANGE_MAX_RETRIES && !ctx->abort; ++attempt) {
            size_t fetch_size = weak_network_mode ? UPGRADE_HTTPS_RANGE_RETRY_FETCH_SIZE : UPGRADE_HTTPS_RANGE_FETCH_SIZE;
            int io_timeout_ms = weak_network_mode ? UPGRADE_TLS_WEAK_RANGE_IO_TIMEOUT_MS : UPGRADE_TLS_RANGE_IO_TIMEOUT_MS;
            int req_end = offset + (int)fetch_size - 1;
            if (req_end >= range_arg->total_len) {
                req_end = range_arg->total_len - 1;
            }
            int expected = req_end - offset + 1;
            int got = 0;
            int status = -1;
            ret = tls_http_fetch_range_block(range_arg->url,
                                             &conn,
                                             range_arg->host,
                                             range_arg->port,
                                             range_arg->path,
                                             offset,
                                             req_end,
                                             slot,
                                             UPGRADE_PIPE_SLOT_SIZE,
                                             &got,
                                             &status,
                                             NULL,
                                             io_timeout_ms);
            if (ret != ERR_OK || (status != 206 && status != 200)) {
                ESP_LOGW(DOWNLOADER_TAG, "OTA(tls) range retry %d/%d fetch failed offset=%d end=%d ret=%d status=%d",
                         attempt, UPGRADE_RANGE_MAX_RETRIES, offset, req_end, ret, status);
                tls_http_conn_close(&conn);
                consecutive_retry_failures++;
                if (!weak_network_mode && consecutive_retry_failures >= UPGRADE_RANGE_SHRINK_AFTER_RETRIES) {
                    weak_network_mode = true;
                    ESP_LOGW(DOWNLOADER_TAG,
                             "OTA(tls) weak network mode enabled offset=%d failures=%d fetch=%u",
                             offset,
                             consecutive_retry_failures,
                             (unsigned)UPGRADE_HTTPS_RANGE_RETRY_FETCH_SIZE);
                }
                vTaskDelay(pdMS_TO_TICKS(UPGRADE_RANGE_RETRY_DELAY_MS));
                continue;
            }
            if (got <= 0 || got > expected) {
                ESP_LOGW(DOWNLOADER_TAG, "OTA(tls) range invalid got=%d expected=%d", got, expected);
                consecutive_retry_failures++;
                if (!weak_network_mode && consecutive_retry_failures >= UPGRADE_RANGE_SHRINK_AFTER_RETRIES) {
                    weak_network_mode = true;
                    ESP_LOGW(DOWNLOADER_TAG,
                             "OTA(tls) weak network mode enabled offset=%d failures=%d fetch=%u",
                             offset,
                             consecutive_retry_failures,
                             (unsigned)UPGRADE_HTTPS_RANGE_RETRY_FETCH_SIZE);
                }
                vTaskDelay(pdMS_TO_TICKS(UPGRADE_RANGE_RETRY_DELAY_MS));
                continue;
            }
            piece_ok = true;
            got_ok = got;
            consecutive_retry_failures = 0;
            break;
        }

        if (!piece_ok) {
            (void)xQueueSend(ctx->free_queue, &slot, 0);
            if (ctx->abort) {
                ret = ERR_FAIL;
                goto done;
            }
            ESP_LOGW(DOWNLOADER_TAG,
                     "OTA(tls) piece failed offset=%d retries=%d",
                     offset,
                     UPGRADE_RANGE_MAX_RETRIES);
            ret = ERR_COMM_RECV_FAIL;
            goto done;
        }

        mbedtls_md5_update(&md5, slot, (size_t)got_ok);
        upgrade_pipe_msg_t msg = {
            .type = UPGRADE_PIPE_MSG_DATA,
            .target = target,
            .buf = slot,
            .len = (size_t)got_ok,
            .offset = (size_t)offset,
        };
        bool sent = false;
        while (!ctx->abort) {
            if (xQueueSend(ctx->data_queue, &msg, pdMS_TO_TICKS(UPGRADE_QUEUE_WAIT_MS)) == pdTRUE) {
                sent = true;
                break;
            }
        }
        if (!sent) {
            (void)xQueueSend(ctx->free_queue, &slot, 0);
            break;
        }
        offset += got_ok;
    }

    if (!ctx->abort && offset == range_arg->total_len) {
        mbedtls_md5_finish(&md5, md5_actual);
        upgrade_md5_to_hex(md5_actual, ctx->md5_actual_hex);
        upgrade_pipe_msg_t eof = {
            .type = UPGRADE_PIPE_MSG_EOF,
        };
        while (!ctx->abort &&
               xQueueSend(ctx->data_queue, &eof, pdMS_TO_TICKS(UPGRADE_QUEUE_WAIT_MS)) != pdTRUE) {
        }
    }

done:
    tls_http_conn_close(&conn);
    if (ctx) {
        ctx->downloader_result = ret;
    }
    if (md5_inited) {
        mbedtls_md5_free(&md5);
    }
    if (ctx && ret != ERR_OK) {
        upgrade_pipe_request_abort(ctx);
        upgrade_pipe_send_error(ctx, ret);
    }
    if (ctx) {
        log_upgrade_tracef(ctx->upgrade,
                           "downloader_done",
                           "rc=%d hwm=%u free_psram=%u largest_psram=%u free_internal=%u largest_internal=%u",
                           ret,
                           (unsigned)uxTaskGetStackHighWaterMark(NULL),
                           (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
                           (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM),
                           (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                           (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    }
    if (ctx && ctx->owner_task) {
        ctx->downloader_done = true;
        xTaskNotifyGive(ctx->owner_task);
    }
    vTaskDelete(NULL);
}

void https_ota_range_downloader_task(void *arg)
{
    https_range_downloader_task(arg, UPGRADE_WRITE_TARGET_OTA);
}

void https_www_range_downloader_task(void *arg)
{
    https_range_downloader_task(arg, UPGRADE_WRITE_TARGET_WWW);
}

void https_bundle_range_downloader_task(void *arg)
{
    https_bundle_range_downloader_arg_t *range_arg = (https_bundle_range_downloader_arg_t *)arg;
    upgrade_pipe_ctx_t *ctx = range_arg ? range_arg->pipe : NULL;
    int ret = ERR_OK;
    tls_http_conn_t conn = {0};
    mbedtls_md5_context md5;
    mbedtls_md5_context www_md5;
    mbedtls_md5_context bin_md5;
    bool md5_inited = false;
    bool www_md5_inited = false;
    bool bin_md5_inited = false;
    unsigned char md5_actual[16] = {0};
    const int header_size = range_arg ? (int)range_arg->header_size : 0;
    const struct {
        upgrade_write_target_t target;
        uint32_t size;
        int file_base;
    } sections[] = {
        { UPGRADE_WRITE_TARGET_WWW, range_arg ? range_arg->www_size : 0, header_size },
        { UPGRADE_WRITE_TARGET_OTA, range_arg ? range_arg->bin_size : 0, range_arg ? header_size + (int)range_arg->www_size : 0 },
    };

    if (!ctx || !range_arg || !range_arg->url || !ctx->free_queue || !ctx->data_queue || header_size <= 0) {
        ret = ERR_INVALID_PARAM;
        goto done;
    }

    mbedtls_md5_init(&md5);
    mbedtls_md5_starts(&md5);
    md5_inited = true;
    if (ctx->md5_prefix_len > 0) {
        mbedtls_md5_update(&md5, ctx->md5_prefix, ctx->md5_prefix_len);
    }
    mbedtls_md5_init(&www_md5);
    mbedtls_md5_starts(&www_md5);
    www_md5_inited = true;
    mbedtls_md5_init(&bin_md5);
    mbedtls_md5_starts(&bin_md5);
    bin_md5_inited = true;

    bool weak_network_mode = false;
    int consecutive_retry_failures = 0;
    for (size_t section_index = 0; section_index < sizeof(sections) / sizeof(sections[0]) && !ctx->abort; section_index++) {
        size_t section_read = 0;
        while (section_read < sections[section_index].size && !ctx->abort) {
            size_t need = (size_t)sections[section_index].size - section_read;
            bool piece_ok = false;
            int got_ok = 0;
            unsigned char *slot = NULL;

            if (xQueueReceive(ctx->free_queue, &slot, pdMS_TO_TICKS(UPGRADE_QUEUE_WAIT_MS)) != pdTRUE) {
                continue;
            }
            if (!slot) {
                ret = ERR_INVALID_PARAM;
                goto done;
            }

            for (int attempt = 1; attempt <= UPGRADE_RANGE_MAX_RETRIES && !ctx->abort; ++attempt) {
                size_t fetch_size = weak_network_mode ? UPGRADE_HTTPS_RANGE_RETRY_FETCH_SIZE : UPGRADE_HTTPS_RANGE_FETCH_SIZE;
                int io_timeout_ms = weak_network_mode ? UPGRADE_TLS_WEAK_RANGE_IO_TIMEOUT_MS : UPGRADE_TLS_RANGE_IO_TIMEOUT_MS;
                size_t to_read = need > fetch_size ? fetch_size : need;
                int file_offset = sections[section_index].file_base + (int)section_read;
                int req_end = file_offset + (int)to_read - 1;
                int got = 0;
                int status = -1;
                ret = tls_http_fetch_range_block(range_arg->url,
                                                 &conn,
                                                 range_arg->host,
                                                 range_arg->port,
                                                 range_arg->path,
                                                 file_offset,
                                                 req_end,
                                                 slot,
                                                 UPGRADE_PIPE_SLOT_SIZE,
                                                 &got,
                                                 &status,
                                                 NULL,
                                                 io_timeout_ms);
                if (ret != ERR_OK || status != 206 || got != (int)to_read) {
                    ESP_LOGW(DOWNLOADER_TAG,
                             "BUNDLE(tls) range retry %d/%d failed offset=%d end=%d ret=%d status=%d got=%d expected=%u",
                             attempt,
                             UPGRADE_RANGE_MAX_RETRIES,
                             file_offset,
                             req_end,
                             ret,
                             status,
                             got,
                             (unsigned)to_read);
                    tls_http_conn_close(&conn);
                    consecutive_retry_failures++;
                    if (!weak_network_mode && consecutive_retry_failures >= UPGRADE_RANGE_SHRINK_AFTER_RETRIES) {
                        weak_network_mode = true;
                        ESP_LOGW(DOWNLOADER_TAG,
                                 "BUNDLE(tls) weak network mode enabled section_offset=%u failures=%d fetch=%u",
                                 (unsigned)section_read,
                                 consecutive_retry_failures,
                                 (unsigned)UPGRADE_HTTPS_RANGE_RETRY_FETCH_SIZE);
                    }
                    vTaskDelay(pdMS_TO_TICKS(UPGRADE_RANGE_RETRY_DELAY_MS));
                    continue;
                }
                piece_ok = true;
                got_ok = got;
                consecutive_retry_failures = 0;
                break;
            }

            if (!piece_ok) {
                (void)xQueueSend(ctx->free_queue, &slot, 0);
                if (ctx->abort) {
                    ret = ERR_FAIL;
                    goto done;
                }
                ESP_LOGW(DOWNLOADER_TAG,
                         "BUNDLE(tls) piece failed section_offset=%u retries=%d",
                         (unsigned)section_read,
                         UPGRADE_RANGE_MAX_RETRIES);
                ret = ERR_COMM_RECV_FAIL;
                goto done;
            }

            mbedtls_md5_update(&md5, slot, (size_t)got_ok);
            if (sections[section_index].target == UPGRADE_WRITE_TARGET_WWW) {
                mbedtls_md5_update(&www_md5, slot, (size_t)got_ok);
            } else {
                mbedtls_md5_update(&bin_md5, slot, (size_t)got_ok);
            }
            upgrade_pipe_msg_t msg = {
                .type = UPGRADE_PIPE_MSG_DATA,
                .target = sections[section_index].target,
                .buf = slot,
                .len = (size_t)got_ok,
                .offset = section_read,
            };
            section_read += (size_t)got_ok;
            bool sent = false;
            while (!ctx->abort) {
                if (xQueueSend(ctx->data_queue, &msg, pdMS_TO_TICKS(UPGRADE_QUEUE_WAIT_MS)) == pdTRUE) {
                    sent = true;
                    break;
                }
            }
            if (!sent) {
                (void)xQueueSend(ctx->free_queue, &slot, 0);
                break;
            }
        }
    }

    if (!ctx->abort) {
        mbedtls_md5_finish(&md5, md5_actual);
        upgrade_md5_to_hex(md5_actual, ctx->md5_actual_hex);
        mbedtls_md5_finish(&www_md5, ctx->www_md5_actual);
        upgrade_md5_to_hex(ctx->www_md5_actual, ctx->www_md5_actual_hex);
        mbedtls_md5_finish(&bin_md5, ctx->bin_md5_actual);
        upgrade_md5_to_hex(ctx->bin_md5_actual, ctx->bin_md5_actual_hex);
        upgrade_pipe_msg_t eof = {
            .type = UPGRADE_PIPE_MSG_EOF,
        };
        while (!ctx->abort &&
               xQueueSend(ctx->data_queue, &eof, pdMS_TO_TICKS(UPGRADE_QUEUE_WAIT_MS)) != pdTRUE) {
        }
    }

done:
    tls_http_conn_close(&conn);
    if (ctx) {
        ctx->downloader_result = ret;
    }
    if (md5_inited) {
        mbedtls_md5_free(&md5);
    }
    if (www_md5_inited) {
        mbedtls_md5_free(&www_md5);
    }
    if (bin_md5_inited) {
        mbedtls_md5_free(&bin_md5);
    }
    if (ctx && ret != ERR_OK) {
        upgrade_pipe_request_abort(ctx);
        upgrade_pipe_send_error(ctx, ret);
    }
    if (ctx) {
        log_upgrade_tracef(ctx->upgrade,
                           "downloader_done",
                           "rc=%d hwm=%u free_psram=%u largest_psram=%u free_internal=%u largest_internal=%u",
                           ret,
                           (unsigned)uxTaskGetStackHighWaterMark(NULL),
                           (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
                           (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_SPIRAM),
                           (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                           (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
    }
    if (ctx && ctx->owner_task) {
        ctx->downloader_done = true;
        xTaskNotifyGive(ctx->owner_task);
    }
    vTaskDelete(NULL);
}
