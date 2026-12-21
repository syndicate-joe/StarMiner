#ifndef UPGRADE_TRANSFER_H_
#define UPGRADE_TRANSFER_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_http_client.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "upgrade/upgrade_config.h"
#include "upgrade/upgrade_manager.h"

typedef enum {
    UPGRADE_PIPE_MSG_DATA = 0,
    UPGRADE_PIPE_MSG_EOF,
    UPGRADE_PIPE_MSG_ERROR,
} upgrade_pipe_msg_type_t;

typedef enum {
    UPGRADE_WRITE_TARGET_OTA = 0,
    UPGRADE_WRITE_TARGET_WWW,
} upgrade_write_target_t;

typedef struct {
    upgrade_pipe_msg_type_t type;
    upgrade_write_target_t target;
    unsigned char *buf;
    size_t len;
    size_t offset;
    int errcode;
} upgrade_pipe_msg_t;

typedef struct {
    GlobalState *global_state;
    const upgrade_image_info_t *upgrade;
    QueueHandle_t free_queue;
    QueueHandle_t data_queue;
    unsigned char *slots[UPGRADE_PIPE_SLOT_COUNT];
    esp_http_client_handle_t client;
    const esp_partition_t *www_partition;
    const esp_partition_t *ota_partition;
    esp_ota_handle_t ota_handle;
    bool ota_started;
    bool ota_finalized;
    TaskHandle_t owner_task;
    TaskHandle_t downloader_task;
    TaskHandle_t writer_task;
    volatile bool abort;
    volatile bool downloader_done;
    volatile bool writer_done;
    int content_length;
    int total_written;
    size_t www_erased_upto;
    size_t www_erase_size;
    int downloader_result;
    int writer_result;
    unsigned char md5_prefix[UPGRADE_PIPE_MD5_PREFIX_MAX];
    size_t md5_prefix_len;
    char md5_actual_hex[33];
    char www_md5_actual_hex[33];
    char bin_md5_actual_hex[33];
    unsigned char www_md5_actual[16];
    unsigned char bin_md5_actual[16];
} upgrade_pipe_ctx_t;

typedef struct {
    TaskFunction_t downloader_task;
    const char *downloader_name;
    void *downloader_arg;
    const char *writer_name;
} upgrade_pipe_run_config_t;

typedef struct {
    upgrade_pipe_ctx_t *pipe;
    uint32_t www_size;
    uint32_t bin_size;
} http_bundle_downloader_arg_t;

typedef struct {
    upgrade_pipe_ctx_t *pipe;
    const char *url;
    char host[96];
    char path[256];
    int port;
    int total_len;
} https_ota_range_downloader_arg_t;

typedef struct {
    upgrade_pipe_ctx_t *pipe;
    const char *url;
    char host[96];
    char path[256];
    int port;
    uint32_t www_size;
    uint32_t bin_size;
    size_t header_size;
} https_bundle_range_downloader_arg_t;

void upgrade_pipe_request_abort(upgrade_pipe_ctx_t *ctx);
void upgrade_pipe_send_error(upgrade_pipe_ctx_t *ctx, int errcode);
int upgrade_pipe_init(upgrade_pipe_ctx_t *ctx);
void upgrade_pipe_deinit(upgrade_pipe_ctx_t *ctx);
bool upgrade_pipe_stop_and_wait(upgrade_pipe_ctx_t *ctx, TickType_t max_wait_ticks);
int upgrade_pipe_run_transfer(upgrade_pipe_ctx_t *pipe_ctx, const upgrade_pipe_run_config_t *config);
int upgrade_pipe_run_transfer_checked(upgrade_pipe_ctx_t *pipe_ctx,
                                      const upgrade_pipe_run_config_t *config,
                                      int expected_total,
                                      int mismatch_err,
                                      const char *label);
bool upgrade_pipe_cleanup_after_run(upgrade_pipe_ctx_t *pipe_ctx, int *ret);

void upgrade_writer_task(void *arg);
void http_ota_downloader_task(void *arg);
void http_www_downloader_task(void *arg);
void http_bundle_downloader_task(void *arg);
void https_ota_range_downloader_task(void *arg);
void https_www_range_downloader_task(void *arg);
void https_bundle_range_downloader_task(void *arg);

#endif /* UPGRADE_TRANSFER_H_ */
