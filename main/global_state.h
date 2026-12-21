#ifndef GLOBAL_STATE_H_
#define GLOBAL_STATE_H_

#include <stdbool.h>
#include <stdint.h>
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "asic_task.h"
#include "common.h"
#include "power_management_task.h"
#include "hashrate_monitor_task.h"
#include "serial.h"
#include "stratum_api.h"
#include "work_queue.h"
#include "device_config.h"
#include "display.h"
#include "esp_transport.h"

#define STRATUM_USER CONFIG_STRATUM_USER
#define FALLBACK_STRATUM_USER CONFIG_FALLBACK_STRATUM_USER

#define HISTORY_LENGTH 100
#define DIFF_STRING_SIZE 10
#define FINAL_TEST_POOL_URL_SIZE 128
#define FINAL_TEST_MAX_HASH_DOMAINS 4

typedef struct {
    char message[64];
    uint32_t count;
} RejectedReasonStat;

typedef enum
{
    LED_STATUS_NORMAL = 0,
    LED_STATUS_FLASH,
    LED_STATUS_WARNING,
    LED_STATUS_ERROR,
} LedStatus;

typedef struct
{
    float current_hashrate;
    float hashrate_average;
    float hashrate_1m;
    float hashrate_10m;
    float hashrate_1h;
    float hashrate_8c;
    float hashrate_8c_average;
    float error_percentage;
    float error_percentage_average;
    float error_percentage_1m;
    float error_percentage_10m;
    int64_t start_time;
    uint64_t shares_accepted;
    uint64_t shares_rejected;
    uint64_t work_received;
    RejectedReasonStat rejected_reason_stats[10];
    int rejected_reason_stats_count;
    int screen_page;
    uint64_t best_nonce_diff;
    char best_diff_string[DIFF_STRING_SIZE];
    uint64_t best_session_nonce_diff;
    char best_session_diff_string[DIFF_STRING_SIZE];
    bool block_found;
    char * ssid;
    char wifi_status[256];
    char ip_addr_str[16]; // IP4ADDR_STRLEN_MAX
    char ipv6_addr_str[64]; // IPv6 address string with zone identifier (INET6_ADDRSTRLEN=46 + % + interface=15)
    char ap_ssid[12];
    bool ap_enabled;
    bool is_connected;
    int8_t wifi_rssi_dbm;
    bool control_enable;
    bool sleep_mode_active;
    bool manual_power_restart_pending;
    int64_t identify_deadline_us;
    int sleep_fan_fullspeed_time_ms;
    LedStatus base_led_status;
    char * pool_url;
    char * fallback_pool_url;
    uint16_t pool_port;
    uint16_t fallback_pool_port;
    char * pool_user;
    char * fallback_pool_user;
    char * pool_pass;
    char * fallback_pool_pass;
    uint16_t pool_difficulty;
    uint16_t fallback_pool_difficulty;
    bool pool_extranonce_subscribe;
    bool fallback_pool_extranonce_subscribe;
    double response_time;
    bool use_fallback_stratum;
    uint16_t pool_is_tls;
    uint16_t fallback_pool_is_tls;
    uint16_t pool_tls;
    uint16_t fallback_pool_tls;
    char * pool_cert;
    char * fallback_pool_cert;
    bool pool_is_other_coin;
    bool fallback_pool_is_other_coin;
    bool is_using_fallback;
    char pool_connection_info[64];
    bool pool_connected;
    uint64_t last_pool_rx_ms;
    uint64_t last_pool_error_ms;
    uint32_t pool_error_count;
    bool overheat_mode;
    uint16_t power_fault;
    uint32_t lastClockSync;
    bool boot_time_valid;
    bool is_screen_active;
    bool is_firmware_update;
    bool upgrade_report_to_server;
    char firmware_update_filename[20];
    char firmware_update_status[20];
    char upgrade_status[16];
    int32_t upgrade_errcode;
    int32_t upgrade_progress;
    uint64_t upgrade_current_bytes;
    uint64_t upgrade_total_bytes;
    char upgrade_hw_version[32];
    char upgrade_sdk_version[32];
    char upgrade_app_version[32];
    char upgrade_model[32];
    char * asic_status;
} SystemModule;

typedef struct {
    int status;
    int status_vout;
    int status_iout;
    int status_input;
    int status_temperature;
    int status_cml;
    int status_other;
    int status_mfr_specific;
} FinalTestPowerStatus;

typedef struct
{
    bool valid;
    bool is_offline;
    uint32_t aging_elapsed_seconds;
    uint32_t voltage_tuning_status;
    float current_hashrate;
    float hashrate_1m;
    float hashrate_average;
    uint8_t hash_domain_count;
    float domain_hashrates[FINAL_TEST_MAX_HASH_DOMAINS];
    float frequency_mhz;
    int16_t core_voltage_mv;
    float power_w;
    float error_percentage;
    float error_percentage_average;
    bool overheat_mode;
    int8_t wifi_rssi_dbm;
    uint32_t dns_ok_count;
    uint32_t dns_fail_count;
    bool pool_connected;
    uint32_t pool_error_count;
    uint64_t work_count;
    bool using_fallback;
    char pool_url[FINAL_TEST_POOL_URL_SIZE];
    uint16_t pool_port;
    uint32_t pool_switch_count;
    uint32_t wifi_offline;
    uint32_t wifi_retries;
    float chip_temp_c;
    float vr_temp_c;
    bool fan_auto;
    float pid_temp_target_c;
    uint16_t manual_fan_percent;
    float fan_percent;
    uint16_t fan_rpm;
    FinalTestPowerStatus power_status;
} FinalTestRuntimeSnapshot;

typedef struct
{
    bool is_pt;
    bool is_offline;
    bool aging_ready;
    bool is_active;
    bool is_success;
    bool is_confirm;
    bool is_finished;
    bool is_breaked;
    bool is_all_finished;
    bool is_auto_clear;
    uint16_t time_min;
    float freq;
    uint16_t voltage;
    uint16_t overheat_error_count;
    uint16_t temp_error_count;
    uint16_t error_percentage_error_count;
    uint16_t power_error_count;
    uint16_t fan_error_count;
    uint32_t error_code;
    uint32_t pending_error_code;
    uint16_t temp_target_err_count;
    float power_min;
    float power_max;
    float ghs_min;
    float ghs_max;
    float error_percentage_min;
    float error_percentage_max;
    uint16_t error_percentage_delay_s;
    uint16_t error_percentage_target_err_count;
    float error_percentage_hashrate_min;
    uint16_t power_target_err_count;
    uint16_t fan_rpm_min;
    uint16_t fan_rpm_max;
    uint16_t fan_target_err_count;
    uint16_t pool_detect_timeout_s;
    uint16_t wifi_disconnect_timeout_s;
    uint16_t target_temp_c;
    bool temp_history_enabled;
    bool ft2_self_judgment;
    uint16_t temp_history_interval_s;
    uint16_t startup_prepare_s;
    uint32_t wifi_offline;
    uint32_t wifi_retries;
    uint32_t aging_elapsed_seconds;
    // RAM-only online-aging job count; survives pool reconnects and failover.
    uint32_t online_job_count;
    float last_power;
    float last_ghs;
    bool stop_prepared;
    FinalTestRuntimeSnapshot runtime_snapshot;
} SelfTestModule;

typedef struct
{
    char *error_msg;
    char *message;
    char *result;
    char *finished;
    SemaphoreHandle_t text_mutex;
    StaticSemaphore_t text_mutex_storage;
} SelfTestUiModule;

#define SELF_TEST_UI_LOCK_TIMEOUT_MS 1000U

static inline bool self_test_ui_text_lock(SelfTestUiModule *ui, TickType_t timeout_ticks)
{
    return ui != NULL && ui->text_mutex != NULL &&
           xSemaphoreTake(ui->text_mutex, timeout_ticks) == pdTRUE;
}

static inline void self_test_ui_text_unlock(SelfTestUiModule *ui)
{
    if (ui != NULL && ui->text_mutex != NULL) {
        xSemaphoreGive(ui->text_mutex);
    }
}

typedef struct
{
    work_queue stratum_queue;
    work_queue ASIC_jobs_queue;

    SystemModule SYSTEM_MODULE;
    DeviceConfig DEVICE_CONFIG;
    DisplayConfig DISPLAY_CONFIG;
    AsicTaskModule ASIC_TASK_MODULE;
    PowerManagementModule POWER_MANAGEMENT_MODULE;
    SelfTestModule SELF_TEST_MODULE;
    SelfTestUiModule SELF_TEST_UI_MODULE;
    HashrateMonitorModule HASHRATE_MONITOR_MODULE;

    char * extranonce_str;
    int extranonce_2_len;
    int abandon_work;

    uint8_t * valid_jobs;
    pthread_mutex_t valid_jobs_lock;

    uint32_t pool_difficulty;
    bool new_set_mining_difficulty_msg;
    uint32_t version_mask;
    bool new_stratum_version_rolling_msg;

    esp_transport_handle_t transport;
    pthread_mutex_t transport_lock;
    
    // A message ID that must be unique per request that expects a response.
    // For requests not expecting a response (called notifications), this is null.
    int send_uid;

    bool ASIC_initalized;
    bool psram_is_available;

    int block_height;
    char * scriptsig;
    uint64_t network_nonce_diff;
    char network_diff_string[DIFF_STRING_SIZE];
} GlobalState;

void POWER_MANAGEMENT_get_active_settings(const GlobalState *state, float *frequency, uint16_t *voltage);

#endif /* GLOBAL_STATE_H_ */
