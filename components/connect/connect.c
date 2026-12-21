#include <string.h>
#include <inttypes.h>
#include <time.h>
#include <ctype.h>
#include <stdlib.h>
#include "esp_event.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_wifi.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "freertos/timers.h"
#include "lwip/err.h"
#include "esp_wifi_types_generic.h"
#include "esp_timer.h"
#include "esp_sntp.h"

#include "connect.h"
#include "global_state.h"
#include "nvs_config.h"

// Maximum number of access points to scan
#define MAX_AP_COUNT 10
#define NTP_SERVER_NAME_MAX_LEN 64

#if CONFIG_ESP_WPA3_SAE_PWE_HUNT_AND_PECK
#define ESP_WIFI_SAE_MODE WPA3_SAE_PWE_HUNT_AND_PECK
#define EXAMPLE_H2E_IDENTIFIER ""

#elif CONFIG_ESP_WPA3_SAE_PWE_HASH_TO_ELEMENT
#define ESP_WIFI_SAE_MODE WPA3_SAE_PWE_HASH_TO_ELEMENT
#define EXAMPLE_H2E_IDENTIFIER CONFIG_ESP_WIFI_PW_ID

#elif CONFIG_ESP_WPA3_SAE_PWE_BOTH
#define ESP_WIFI_SAE_MODE WPA3_SAE_PWE_BOTH
#define EXAMPLE_H2E_IDENTIFIER CONFIG_ESP_WIFI_PW_ID
#endif

#if CONFIG_ESP_WIFI_AUTH_OPEN
#define ESP_WIFI_SCAN_AUTH_MODE_THRESHOLD WIFI_AUTH_OPEN
#elif CONFIG_ESP_WIFI_AUTH_WEP
#define ESP_WIFI_SCAN_AUTH_MODE_THRESHOLD WIFI_AUTH_WEP
#elif CONFIG_ESP_WIFI_AUTH_WPA_PSK
#define ESP_WIFI_SCAN_AUTH_MODE_THRESHOLD WIFI_AUTH_WPA_PSK
#elif CONFIG_ESP_WIFI_AUTH_WPA2_PSK
#define ESP_WIFI_SCAN_AUTH_MODE_THRESHOLD WIFI_AUTH_WPA2_PSK
#elif CONFIG_ESP_WIFI_AUTH_WPA_WPA2_PSK
#define ESP_WIFI_SCAN_AUTH_MODE_THRESHOLD WIFI_AUTH_WPA_WPA2_PSK
#elif CONFIG_ESP_WIFI_AUTH_WPA3_PSK
#define ESP_WIFI_SCAN_AUTH_MODE_THRESHOLD WIFI_AUTH_WPA3_PSK
#elif CONFIG_ESP_WIFI_AUTH_WPA2_WPA3_PSK
#define ESP_WIFI_SCAN_AUTH_MODE_THRESHOLD WIFI_AUTH_WPA2_WPA3_PSK
#elif CONFIG_ESP_WIFI_AUTH_WAPI_PSK
#define ESP_WIFI_SCAN_AUTH_MODE_THRESHOLD WIFI_AUTH_WAPI_PSK
#endif

static const char * TAG = "connect";

static const char *DEFAULT_NTP_SERVERS[] = {
    "time1.aliyun.com",
    "time.google.com",
    "0.pool.ntp.org",
    "1.pool.ntp.org",
};

static TimerHandle_t ip_acquire_timer = NULL;
static TimerHandle_t wifi_reconnect_timer = NULL;

static bool is_auto_opening_ap = true;
// Fail closed until app_main has explicitly selected ordinary operation.
// Written once before Wi-Fi tasks start; never inferred from an unset test mode.
static bool s_softap_allowed = false;
static bool is_reinit_sta_in_progress = false;
static bool is_scanning = false;
static bool restore_ap_mode_after_scan = false;
static bool s_ip_acquire_timed_out = false;
static uint16_t ap_number = 0;
static wifi_ap_record_t ap_info[MAX_AP_COUNT];
static int s_retry_num = 0;
static int clients_connected_to_ap = 0;
static bool s_sntp_started = false;
static GlobalState *s_sntp_global_state = NULL;
static char s_ntp_server_storage[SNTP_MAX_SERVERS][NTP_SERVER_NAME_MAX_LEN];
static portMUX_TYPE s_wifi_diag_mux = portMUX_INITIALIZER_UNLOCKED;
static uint32_t s_wifi_reconnect_attempt_count = 0;
static wifi_diag_snapshot_t s_wifi_diag = {
    .state = WIFI_DIAG_NOT_CONFIGURED,
    .reason_code = 0,
    .rssi = -128,
    .reason = "wifi is not configured",
};

static const uint32_t CLOCK_SYNC_VALID_EPOCH = 1700000000U;
static const int WIFI_RETRY_ENABLE_AP_THRESHOLD = 3;

static const char *get_wifi_reason_string(int reason);
static const char *get_wifi_reconnect_status_text(int reason);
static wifi_diag_state_t wifi_diag_state_from_reason(int reason);
static bool has_configured_sta_ssid(const GlobalState *global_state);
static uint32_t get_wifi_retry_delay_ms(int retry_num);
static void cancel_wifi_reconnect(void);
static void reset_wifi_timers(void);
static void schedule_wifi_reconnect(GlobalState *global_state, uint32_t delay_ms, const char *reason);
static void wifi_reconnect_timer_cb(TimerHandle_t xTimer);
static void wifi_softap_on(void);
static void wifi_softap_off(void);

void wifi_allow_softap_in_normal_mode(void)
{
    s_softap_allowed = true;
}

// All mode changes go through this gate, including scan restoration and reinit.
static esp_err_t wifi_set_mode_with_ap_policy(wifi_mode_t mode)
{
    if (!s_softap_allowed && (mode == WIFI_MODE_AP || mode == WIFI_MODE_APSTA)) {
        mode = WIFI_MODE_STA;
    }
    return esp_wifi_set_mode(mode);
}

static void wifi_diag_set(wifi_diag_state_t state, int reason_code, int8_t rssi, const char *reason)
{
    wifi_diag_snapshot_t snapshot = {
        .state = state,
        .reason_code = reason_code,
        .rssi = rssi,
    };
    if (reason) {
        snprintf(snapshot.reason, sizeof(snapshot.reason), "%s", reason);
    }

    portENTER_CRITICAL(&s_wifi_diag_mux);
    s_wifi_diag = snapshot;
    portEXIT_CRITICAL(&s_wifi_diag_mux);
}

bool wifi_get_diag_snapshot(wifi_diag_snapshot_t *out)
{
    if (!out) {
        return false;
    }

    portENTER_CRITICAL(&s_wifi_diag_mux);
    *out = s_wifi_diag;
    portEXIT_CRITICAL(&s_wifi_diag_mux);
    return true;
}

static esp_netif_dns_info_t make_ipv4_dns(uint32_t addr)
{
    esp_netif_dns_info_t dns = {0};
    dns.ip.type = ESP_IPADDR_TYPE_V4;
    dns.ip.u_addr.ip4.addr = addr;
    return dns;
}

static void configure_sta_dns_servers(esp_netif_t *netif, const esp_netif_ip_info_t *ip_info)
{
    if (netif == NULL || ip_info == NULL) {
        return;
    }

    esp_netif_dns_info_t main_dns = make_ipv4_dns(ip_info->gw.addr);
    esp_netif_dns_info_t backup_dns = make_ipv4_dns(ESP_IP4TOADDR(8, 8, 8, 8));
    esp_netif_dns_info_t fallback_dns = make_ipv4_dns(ESP_IP4TOADDR(1, 1, 1, 1));

    esp_err_t main_err = esp_netif_set_dns_info(netif, ESP_NETIF_DNS_MAIN, &main_dns);
    esp_err_t backup_err = esp_netif_set_dns_info(netif, ESP_NETIF_DNS_BACKUP, &backup_dns);
    esp_err_t fallback_err = esp_netif_set_dns_info(netif, ESP_NETIF_DNS_FALLBACK, &fallback_dns);

    ESP_LOGI(TAG,
             "STA DNS configured: main=" IPSTR "(%s) backup=8.8.8.8(%s) fallback=1.1.1.1(%s)",
             IP2STR(&ip_info->gw),
             esp_err_to_name(main_err),
             esp_err_to_name(backup_err),
             esp_err_to_name(fallback_err));
}

static void trim_spaces(char *text)
{
    if (!text) {
        return;
    }

    size_t length = strlen(text);
    while (length > 0 && isspace((unsigned char)text[length - 1])) {
        text[length - 1] = '\0';
        length--;
    }

    char *start = text;
    while (*start && isspace((unsigned char)*start)) {
        start++;
    }

    if (start != text) {
        memmove(text, start, strlen(start) + 1);
    }
}

static void configure_sntp_servers_from_nvs(void)
{
    char *ntp_server_csv = nvs_config_get_string(NVS_CONFIG_COMMON_NTP_SERVER);
    int configured = 0;

    memset(s_ntp_server_storage, 0, sizeof(s_ntp_server_storage));

    if (ntp_server_csv && ntp_server_csv[0] != '\0') {
        char *save_ptr = NULL;
        char *token = strtok_r(ntp_server_csv, ",", &save_ptr);
        while (token && configured < SNTP_MAX_SERVERS) {
            trim_spaces(token);
            if (token[0] != '\0') {
                snprintf(s_ntp_server_storage[configured],
                         NTP_SERVER_NAME_MAX_LEN,
                         "%s",
                         token);
                esp_sntp_setservername(configured, s_ntp_server_storage[configured]);
                ESP_LOGI(TAG, "SNTP server[%d]=%s (from NVS)", configured, s_ntp_server_storage[configured]);
                configured++;
            }
            token = strtok_r(NULL, ",", &save_ptr);
        }
    }

    if (ntp_server_csv) {
        free(ntp_server_csv);
    }

    if (configured == 0) {
        int defaults = sizeof(DEFAULT_NTP_SERVERS) / sizeof(DEFAULT_NTP_SERVERS[0]);
        for (int i = 0; i < defaults && i < SNTP_MAX_SERVERS; i++) {
            snprintf(s_ntp_server_storage[i],
                     NTP_SERVER_NAME_MAX_LEN,
                     "%s",
                     DEFAULT_NTP_SERVERS[i]);
            esp_sntp_setservername(i, s_ntp_server_storage[i]);
            ESP_LOGI(TAG, "SNTP server[%d]=%s (default)", i, s_ntp_server_storage[i]);
        }
    }
}

static void sntp_time_sync_notification_cb(struct timeval *tv)
{
    if (!tv || tv->tv_sec <= 0) {
        return;
    }

    if (s_sntp_global_state) {
        s_sntp_global_state->SYSTEM_MODULE.lastClockSync = (uint32_t)tv->tv_sec;
    }

    time_t now = tv->tv_sec;
    struct tm tm_now = {0};
    localtime_r(&now, &tm_now);
    ESP_LOGI(TAG,
             "SNTP sync complete: %04d-%02d-%02d %02d:%02d:%02d (epoch=%" PRIu32 ")",
             tm_now.tm_year + 1900,
             tm_now.tm_mon + 1,
             tm_now.tm_mday,
             tm_now.tm_hour,
             tm_now.tm_min,
             tm_now.tm_sec,
             (uint32_t)tv->tv_sec);
}

static void start_sntp_if_needed(GlobalState *global_state)
{
    s_sntp_global_state = global_state;

    if (!s_sntp_started) {
        esp_sntp_setoperatingmode(SNTP_OPMODE_POLL);
        configure_sntp_servers_from_nvs();
        sntp_set_time_sync_notification_cb(sntp_time_sync_notification_cb);
        esp_sntp_init();
        s_sntp_started = true;
        ESP_LOGI(TAG, "SNTP started");
    }

    time_t now = time(NULL);
    if (now >= CLOCK_SYNC_VALID_EPOCH) {
        if (global_state) {
            global_state->SYSTEM_MODULE.lastClockSync = (uint32_t)now;
        }
        ESP_LOGI(TAG, "SNTP clock already valid on startup (epoch=%" PRIu32 ")", (uint32_t)now);
    }
}

static esp_err_t ensure_sta_netif_and_dhcp(void)
{
    esp_netif_t *esp_netif_sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (esp_netif_sta == NULL) {
        esp_netif_sta = esp_netif_create_default_wifi_sta();
        if (esp_netif_sta == NULL) {
            ESP_LOGE(TAG, "Failed to create default STA netif");
            return ESP_FAIL;
        }
        ESP_LOGI(TAG, "Created default STA netif for reinit");
    }

    esp_err_t err = esp_netif_dhcpc_start(esp_netif_sta);
    if (err != ESP_OK && err != ESP_ERR_ESP_NETIF_DHCP_ALREADY_STARTED) {
        ESP_LOGE(TAG, "Failed to start STA DHCP client: %s", esp_err_to_name(err));
        return err;
    }

    return ESP_OK;
}

static bool has_configured_sta_ssid(const GlobalState *global_state)
{
    return global_state &&
           global_state->SYSTEM_MODULE.ssid &&
           global_state->SYSTEM_MODULE.ssid[0] != '\0';
}

static uint32_t get_wifi_retry_delay_ms(int retry_num)
{
    uint32_t delay_ms = 3000;

    for (int i = 0; i < retry_num && delay_ms < 30000; ++i) {
        delay_ms *= 2;
        if (delay_ms >= 30000) {
            delay_ms = 30000;
            break;
        }
    }

    return delay_ms;
}

static void ensure_wifi_apsta_for_recovery(void)
{
    if (!s_softap_allowed) {
        return;
    }
    wifi_mode_t mode = WIFI_MODE_NULL;
    esp_err_t err = esp_wifi_get_mode(&mode);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Failed to get Wi-Fi mode during recovery: %s", esp_err_to_name(err));
        return;
    }

    if (mode == WIFI_MODE_APSTA) {
        return;
    }

    ESP_LOGI(TAG, "Enabling APSTA recovery mode");
    wifi_softap_on();
}

static void cancel_wifi_reconnect(void)
{
    if (wifi_reconnect_timer != NULL) {
        xTimerStop(wifi_reconnect_timer, 0);
    }
}

static void reset_wifi_timers(void)
{
    if (ip_acquire_timer != NULL) {
        xTimerStop(ip_acquire_timer, 0);
        xTimerDelete(ip_acquire_timer, 0);
        ip_acquire_timer = NULL;
    }
    if (wifi_reconnect_timer != NULL) {
        xTimerStop(wifi_reconnect_timer, 0);
        xTimerDelete(wifi_reconnect_timer, 0);
        wifi_reconnect_timer = NULL;
    }
}

static void schedule_wifi_reconnect(GlobalState *global_state, uint32_t delay_ms, const char *reason)
{
    if (!has_configured_sta_ssid(global_state)) {
        return;
    }

    if (wifi_reconnect_timer == NULL) {
        wifi_reconnect_timer = xTimerCreate("wifi_reconnect",
                                            pdMS_TO_TICKS(delay_ms),
                                            pdFALSE,
                                            (void *)global_state,
                                            wifi_reconnect_timer_cb);
        if (wifi_reconnect_timer == NULL) {
            ESP_LOGE(TAG, "Failed to create Wi-Fi reconnect timer");
            return;
        }
    }

    if (global_state != (GlobalState *)pvTimerGetTimerID(wifi_reconnect_timer)) {
        vTimerSetTimerID(wifi_reconnect_timer, (void *)global_state);
    }

    xTimerStop(wifi_reconnect_timer, 0);
    xTimerChangePeriod(wifi_reconnect_timer, pdMS_TO_TICKS(delay_ms), 0);
    xTimerStart(wifi_reconnect_timer, 0);

    ESP_LOGI(TAG, "Scheduled Wi-Fi reconnect in %u ms (%s)", delay_ms, reason ? reason : "unspecified");
}

static void wifi_reconnect_timer_cb(TimerHandle_t xTimer)
{
    GlobalState *global_state = (GlobalState *)pvTimerGetTimerID(xTimer);

    if (!has_configured_sta_ssid(global_state)) {
        return;
    }
    if (global_state->SYSTEM_MODULE.is_connected) {
        return;
    }
    if (is_scanning) {
        ESP_LOGI(TAG, "Deferring Wi-Fi reconnect while scan is in progress");
        schedule_wifi_reconnect(global_state, 1000, "scan in progress");
        return;
    }

    strcpy(global_state->SYSTEM_MODULE.wifi_status, "Reconnecting...");
    ESP_LOGI(TAG, "Retrying Wi-Fi connection...");

    portENTER_CRITICAL(&s_wifi_diag_mux);
    if (s_wifi_reconnect_attempt_count < UINT32_MAX) {
        s_wifi_reconnect_attempt_count++;
    }
    portEXIT_CRITICAL(&s_wifi_diag_mux);

    esp_err_t err = esp_wifi_connect();
    if (err == ESP_OK || err == ESP_ERR_WIFI_CONN || err == ESP_ERR_WIFI_STATE) {
        if (err != ESP_OK) {
            ESP_LOGI(TAG, "esp_wifi_connect already in progress: %s", esp_err_to_name(err));
        }
        return;
    }

    if (err != ESP_OK) {
        ESP_LOGW(TAG, "esp_wifi_connect failed from reconnect timer: %s", esp_err_to_name(err));
        schedule_wifi_reconnect(global_state, get_wifi_retry_delay_ms(s_retry_num), "connect call failed");
    }
}

uint32_t wifi_get_reconnect_attempt_count(void)
{
    uint32_t count;

    portENTER_CRITICAL(&s_wifi_diag_mux);
    count = s_wifi_reconnect_attempt_count;
    portEXIT_CRITICAL(&s_wifi_diag_mux);

    return count;
}

esp_err_t get_wifi_current_rssi(int8_t *rssi)
{
    wifi_ap_record_t current_ap_info;
    esp_err_t err = esp_wifi_sta_get_ap_info(&current_ap_info);

    if (err == ESP_OK) {
        *rssi = current_ap_info.rssi;
        return ERR_OK;
    }

    return err;
}

// Function to scan for available WiFi networks
esp_err_t wifi_scan(wifi_ap_record_simple_t *ap_records, uint16_t *ap_count)
{
    if (!ap_records || !ap_count) {
        return ESP_ERR_INVALID_ARG;
    }

    if (is_scanning) {
        ESP_LOGW(TAG, "Scan already in progress");
        return ESP_ERR_INVALID_STATE;
    }

    ESP_LOGI(TAG, "Starting Wi-Fi scan!");
    is_scanning = true;
    restore_ap_mode_after_scan = false;

    wifi_mode_t mode = WIFI_MODE_NULL;
    esp_err_t err = esp_wifi_get_mode(&mode);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to get Wi-Fi mode before scan: %s", esp_err_to_name(err));
        is_scanning = false;
        return err;
    }

    if (mode == WIFI_MODE_AP) {
        ESP_LOGI(TAG, "Wi-Fi scan requested in AP mode, temporarily switching to APSTA");
        err = ensure_sta_netif_and_dhcp();
        if (err != ESP_OK) {
            is_scanning = false;
            return err;
        }

        err = wifi_set_mode_with_ap_policy(WIFI_MODE_APSTA);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "Failed to switch Wi-Fi mode to APSTA for scan: %s", esp_err_to_name(err));
            is_scanning = false;
            return err;
        }

        restore_ap_mode_after_scan = true;
        vTaskDelay(pdMS_TO_TICKS(200));
    }

    wifi_scan_config_t scan_config = {
        .ssid = 0,
        .bssid = 0,
        .channel = 0,
        .show_hidden = false
    };

    err = esp_wifi_scan_start(&scan_config, false);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Wi-Fi scan start failed with error: %s", esp_err_to_name(err));
        if (restore_ap_mode_after_scan) {
            esp_err_t restore_err = wifi_set_mode_with_ap_policy(WIFI_MODE_AP);
            if (restore_err != ESP_OK) {
                ESP_LOGW(TAG, "Failed to restore Wi-Fi mode to AP after scan failure: %s", esp_err_to_name(restore_err));
            }
            restore_ap_mode_after_scan = false;
        }
        is_scanning = false;
        return err;
    }

    uint16_t retries_remaining = 10;
    while (is_scanning) {
        retries_remaining--;
        if (retries_remaining == 0) {
            if (restore_ap_mode_after_scan) {
                esp_err_t restore_err = wifi_set_mode_with_ap_policy(WIFI_MODE_AP);
                if (restore_err != ESP_OK) {
                    ESP_LOGW(TAG, "Failed to restore Wi-Fi mode to AP after scan timeout: %s", esp_err_to_name(restore_err));
                }
                restore_ap_mode_after_scan = false;
            }
            is_scanning = false;
            return ESP_FAIL;
        }
        vTaskDelay(1000 / portTICK_PERIOD_MS);
    }

    ESP_LOGD(TAG, "Wi-Fi networks found: %d", ap_number);
    if (ap_number == 0) {
        ESP_LOGW(TAG, "No Wi-Fi networks found");
    }

    uint16_t result_count = ap_number;
    if (result_count > MAX_AP_COUNT) {
        ESP_LOGW(TAG, "Clamping Wi-Fi scan results from %u to %u", result_count, MAX_AP_COUNT);
        result_count = MAX_AP_COUNT;
    }

    *ap_count = result_count;
    memset(ap_records, 0, result_count * sizeof(wifi_ap_record_simple_t));
    for (uint16_t i = 0; i < result_count; i++) {
        memcpy(ap_records[i].ssid, ap_info[i].ssid, sizeof(ap_records[i].ssid));
        ap_records[i].rssi = ap_info[i].rssi;
        ap_records[i].authmode = ap_info[i].authmode;
    }

    ESP_LOGD(TAG, "Finished Wi-Fi scan!");

    return ESP_OK;
}

static void ip_timeout_callback(TimerHandle_t xTimer)
{
    GlobalState *GLOBAL_STATE = (GlobalState *)pvTimerGetTimerID(xTimer);
    if (!GLOBAL_STATE->SYSTEM_MODULE.is_connected) {
        ESP_LOGI(TAG, "Timeout waiting for IP address. Disconnecting...");
        strcpy(GLOBAL_STATE->SYSTEM_MODULE.wifi_status, "IP Acquire Timeout");
        s_ip_acquire_timed_out = true;
        wifi_diag_set(WIFI_DIAG_IP_LOST, 0, -128, "ip acquire timeout");
        esp_wifi_disconnect();
    }
}

static void event_handler(void * arg, esp_event_base_t event_base, int32_t event_id, void * event_data)
{
    GlobalState *GLOBAL_STATE = (GlobalState *)arg;
    if (event_base == WIFI_EVENT)
    {
        if (event_id == WIFI_EVENT_SCAN_DONE) {
            uint16_t found_ap_count = 0;
            esp_wifi_scan_get_ap_num(&found_ap_count);
            ap_number = found_ap_count;
            ESP_LOGI(TAG, "Wi-Fi Scan Done");
            uint16_t record_count = MAX_AP_COUNT;
            if (esp_wifi_scan_get_ap_records(&record_count, ap_info) != ESP_OK) {
                ESP_LOGI(TAG, "Failed esp_wifi_scan_get_ap_records");
            } else {
                if (found_ap_count > MAX_AP_COUNT) {
                    ESP_LOGW(TAG, "Wi-Fi scan found %u APs, stored first %u", found_ap_count, record_count);
                }
                ap_number = record_count;
            }
            if (restore_ap_mode_after_scan) {
                esp_err_t err = wifi_set_mode_with_ap_policy(WIFI_MODE_AP);
                if (err != ESP_OK) {
                    ESP_LOGW(TAG, "Failed to restore Wi-Fi mode to AP after scan: %s", esp_err_to_name(err));
                } else {
                    ESP_LOGI(TAG, "Restored Wi-Fi mode to AP after scan");
                }
                restore_ap_mode_after_scan = false;
            }
            is_scanning = false;
        }

        if (is_scanning) {
            ESP_LOGI(TAG, "Still scanning, ignore wifi event.");
            return;
        }

        if (event_id == WIFI_EVENT_STA_START) {
            if (!has_configured_sta_ssid(GLOBAL_STATE)) {
                return;
            }
            if (is_reinit_sta_in_progress) {
                ESP_LOGI(TAG, "STA_START during reinit, skip auto-connect");
                return;
            }
            ESP_LOGI(TAG, "Connecting...");
            strcpy(GLOBAL_STATE->SYSTEM_MODULE.wifi_status, "Connecting...");
            wifi_diag_set(WIFI_DIAG_CONNECTING, 0, -128, "connecting");
            esp_wifi_connect();
        }

        if (event_id == WIFI_EVENT_STA_CONNECTED) {
            ESP_LOGI(TAG, "Acquiring IP...");
            strcpy(GLOBAL_STATE->SYSTEM_MODULE.wifi_status, "Acquiring IP...");
            s_ip_acquire_timed_out = false;
            wifi_diag_set(WIFI_DIAG_IP_LOST, 0, -128, "acquiring ip");
            cancel_wifi_reconnect();

            if (ip_acquire_timer == NULL) {
                ip_acquire_timer = xTimerCreate("ip_acquire_timer", pdMS_TO_TICKS(30000), pdFALSE, (void *)GLOBAL_STATE, ip_timeout_callback);
            }
            if (ip_acquire_timer != NULL) {
                xTimerStart(ip_acquire_timer, 0);
            }            
        }

        if (event_id == WIFI_EVENT_STA_DISCONNECTED) {
            wifi_event_sta_disconnected_t* event = (wifi_event_sta_disconnected_t*) event_data;
            if (event->reason == WIFI_REASON_ROAMING) {
                ESP_LOGI(TAG, "We are roaming, nothing to do");
                return;
            }

            ESP_LOGI(TAG, "Could not connect to '%.*s' [rssi %d]: reason %d", event->ssid_len, event->ssid, event->rssi, event->reason);
            GLOBAL_STATE->SYSTEM_MODULE.is_connected = false;
            strcpy(GLOBAL_STATE->SYSTEM_MODULE.ip_addr_str, "");
            if (s_ip_acquire_timed_out) {
                s_ip_acquire_timed_out = false;
                wifi_diag_set(WIFI_DIAG_IP_LOST, event->reason, event->rssi, "ip acquire timeout");
            } else {
                wifi_diag_set(wifi_diag_state_from_reason(event->reason),
                              event->reason,
                              event->rssi,
                              get_wifi_reason_string(event->reason));
            }
            if (is_auto_opening_ap || s_retry_num >= WIFI_RETRY_ENABLE_AP_THRESHOLD) {
                ensure_wifi_apsta_for_recovery();
            }

            sprintf(GLOBAL_STATE->SYSTEM_MODULE.wifi_status,
                    "%s (Error %d, retry #%d)",
                    get_wifi_reconnect_status_text(event->reason),
                    event->reason,
                    s_retry_num + 1);
            ESP_LOGI(TAG, "Wi-Fi status: %s", GLOBAL_STATE->SYSTEM_MODULE.wifi_status);

            if (ip_acquire_timer != NULL) {
                xTimerStop(ip_acquire_timer, 0);
            }

            schedule_wifi_reconnect(GLOBAL_STATE,
                                    get_wifi_retry_delay_ms(s_retry_num),
                                    get_wifi_reason_string(event->reason));
            s_retry_num++;
        }
        
        if (event_id == WIFI_EVENT_AP_START) {
            ESP_LOGI(TAG, "Configuration Access Point enabled");
            GLOBAL_STATE->SYSTEM_MODULE.ap_enabled = true;
        }
                
        if (event_id == WIFI_EVENT_AP_STOP) {
            ESP_LOGI(TAG, "Configuration Access Point disabled");
            GLOBAL_STATE->SYSTEM_MODULE.ap_enabled = false;
        }

        if (event_id == WIFI_EVENT_AP_STACONNECTED) {
            clients_connected_to_ap += 1;
        }
        
        if (event_id == WIFI_EVENT_AP_STADISCONNECTED) {
            if (clients_connected_to_ap > 0) {
                clients_connected_to_ap -= 1;
            }
        }
    }

    if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t * event = (ip_event_got_ip_t *) event_data;
        snprintf(GLOBAL_STATE->SYSTEM_MODULE.ip_addr_str, IP4ADDR_STRLEN_MAX, IPSTR, IP2STR(&event->ip_info.ip));

        ESP_LOGI(TAG, "IPv4 Address: %s", GLOBAL_STATE->SYSTEM_MODULE.ip_addr_str);
        s_retry_num = 0;
        cancel_wifi_reconnect();

        if (ip_acquire_timer != NULL) {
            xTimerStop(ip_acquire_timer, 0);
        }

        GLOBAL_STATE->SYSTEM_MODULE.is_connected = true;
        s_ip_acquire_timed_out = false;

        ESP_LOGI(TAG, "Connected to SSID: %s", GLOBAL_STATE->SYSTEM_MODULE.ssid);
        strcpy(GLOBAL_STATE->SYSTEM_MODULE.wifi_status, "Connected!");
        wifi_diag_set(WIFI_DIAG_OK, 0, -128, "connected");

        wifi_softap_off();

        configure_sta_dns_servers(event->esp_netif, &event->ip_info);

        start_sntp_if_needed(GLOBAL_STATE);
        
        // Create IPv6 link-local address after WiFi connection
        esp_netif_t *netif = event->esp_netif;
        esp_err_t ipv6_err = esp_netif_create_ip6_linklocal(netif);
        if (ipv6_err != ESP_OK) {
            ESP_LOGE(TAG, "Failed to create IPv6 link-local address: %s", esp_err_to_name(ipv6_err));
        }
    }

    if (event_base == IP_EVENT && event_id == IP_EVENT_GOT_IP6) {
        ip_event_got_ip6_t * event = (ip_event_got_ip6_t *) event_data;
        
        // Convert IPv6 address to string
        char ipv6_str[INET6_ADDRSTRLEN];
        inet_ntop(AF_INET6, &event->ip6_info.ip, ipv6_str, sizeof(ipv6_str));
        
        // Check if it's a link-local address (fe80::/10)
        if ((event->ip6_info.ip.addr[0] & 0xFFC0) == 0xFE80) {
            // For link-local addresses, append zone identifier using netif index
            int netif_index = esp_netif_get_netif_impl_index(event->esp_netif);
            if (netif_index >= 0) {
                snprintf(GLOBAL_STATE->SYSTEM_MODULE.ipv6_addr_str,
                        sizeof(GLOBAL_STATE->SYSTEM_MODULE.ipv6_addr_str),
                        "%s%%%d", ipv6_str, netif_index);
                ESP_LOGI(TAG, "IPv6 Link-Local Address: %s", GLOBAL_STATE->SYSTEM_MODULE.ipv6_addr_str);
            } else {
                strncpy(GLOBAL_STATE->SYSTEM_MODULE.ipv6_addr_str, ipv6_str,
                       sizeof(GLOBAL_STATE->SYSTEM_MODULE.ipv6_addr_str) - 1);
                GLOBAL_STATE->SYSTEM_MODULE.ipv6_addr_str[sizeof(GLOBAL_STATE->SYSTEM_MODULE.ipv6_addr_str) - 1] = '\0';
                ESP_LOGW(TAG, "IPv6 Link-Local Address: %s (could not get interface index)", ipv6_str);
            }
        } else {
            // Global or ULA address - no zone identifier needed
            strncpy(GLOBAL_STATE->SYSTEM_MODULE.ipv6_addr_str, ipv6_str,
                   sizeof(GLOBAL_STATE->SYSTEM_MODULE.ipv6_addr_str) - 1);
            GLOBAL_STATE->SYSTEM_MODULE.ipv6_addr_str[sizeof(GLOBAL_STATE->SYSTEM_MODULE.ipv6_addr_str) - 1] = '\0';
            ESP_LOGI(TAG, "IPv6 Address: %s", GLOBAL_STATE->SYSTEM_MODULE.ipv6_addr_str);
        }
    }
}

esp_netif_t * wifi_init_softap(GlobalState * GLOBAL_STATE)
{
    esp_netif_t * esp_netif_ap = esp_netif_create_default_wifi_ap();

    uint8_t mac[6];
    esp_efuse_mac_get_default(mac);
    // Format the last 4 bytes of the MAC address as a hexadecimal string
    snprintf(GLOBAL_STATE->SYSTEM_MODULE.ap_ssid, sizeof(GLOBAL_STATE->SYSTEM_MODULE.ap_ssid), "Bitaxe_%02X%02X", mac[4], mac[5]);

    wifi_config_t wifi_ap_config = { 0 };
    wifi_ap_config.ap.ssid_len = strlen(GLOBAL_STATE->SYSTEM_MODULE.ap_ssid);
    memcpy(wifi_ap_config.ap.ssid, GLOBAL_STATE->SYSTEM_MODULE.ap_ssid, wifi_ap_config.ap.ssid_len);
    wifi_ap_config.ap.channel = 1;
    wifi_ap_config.ap.max_connection = 10;
    wifi_ap_config.ap.authmode = WIFI_AUTH_OPEN;
    wifi_ap_config.ap.pmf_cfg.required = false;

    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &wifi_ap_config));

    return esp_netif_ap;
}

void toggle_wifi_softap(void)
{
    wifi_mode_t mode = WIFI_MODE_NULL;
    ESP_ERROR_CHECK(esp_wifi_get_mode(&mode));

    if (mode == WIFI_MODE_APSTA) {
        wifi_softap_off();
    } else {
        wifi_softap_on();
    }
}

static void wifi_softap_off(void)
{
    esp_err_t err = wifi_set_mode_with_ap_policy(WIFI_MODE_STA);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "wifi_softap_off: esp_wifi_set_mode(STA) failed: %s", esp_err_to_name(err));
    }
}

static void wifi_softap_on(void)
{
    if (!s_softap_allowed) {
        return;
    }
    esp_err_t err = wifi_set_mode_with_ap_policy(WIFI_MODE_APSTA);
    if (err == ESP_ERR_WIFI_STOP_STATE) {
        ESP_LOGW(TAG, "wifi_softap_on: Wi-Fi is stopped, trying esp_wifi_start()");
        esp_err_t start_err = esp_wifi_start();
        if (start_err != ESP_OK && start_err != ESP_ERR_WIFI_CONN) {
            ESP_LOGW(TAG, "wifi_softap_on: esp_wifi_start failed: %s", esp_err_to_name(start_err));
            return;
        }
        err = wifi_set_mode_with_ap_policy(WIFI_MODE_APSTA);
    }

    if (err != ESP_OK) {
        ESP_LOGW(TAG, "wifi_softap_on: esp_wifi_set_mode(APSTA) failed: %s", esp_err_to_name(err));
    }
}

esp_err_t wifi_reinit_sta(GlobalState *GLOBAL_STATE, const char * wifi_ssid, const char * wifi_pass)
{
    if (!GLOBAL_STATE || !wifi_ssid || !wifi_pass) {
        ESP_LOGE(TAG, "wifi_reinit_sta invalid arg");
        return ESP_ERR_INVALID_ARG;
    }

    if (GLOBAL_STATE->SYSTEM_MODULE.ssid) {
        free(GLOBAL_STATE->SYSTEM_MODULE.ssid);
        GLOBAL_STATE->SYSTEM_MODULE.ssid = NULL;
    }
    size_t ssid_len_copy = strlen(wifi_ssid) + 1;
    GLOBAL_STATE->SYSTEM_MODULE.ssid = malloc(ssid_len_copy);
    if (!GLOBAL_STATE->SYSTEM_MODULE.ssid) {
        ESP_LOGE(TAG, "wifi_reinit_sta: failed to copy ssid");
        return ESP_ERR_NO_MEM;
    }
    memcpy(GLOBAL_STATE->SYSTEM_MODULE.ssid, wifi_ssid, ssid_len_copy);

    is_reinit_sta_in_progress = true;

    wifi_mode_t mode = WIFI_MODE_NULL;
    esp_err_t err = esp_wifi_get_mode(&mode);
    if (err == ESP_ERR_WIFI_NOT_INIT) {
        ESP_LOGW(TAG, "wifi_reinit_sta: Wi-Fi not initialized, init now");
        wifi_init(GLOBAL_STATE);
        vTaskDelay(pdMS_TO_TICKS(200));
        err = esp_wifi_get_mode(&mode);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "wifi_reinit_sta: Wi-Fi init on-demand failed: %s", esp_err_to_name(err));
            is_reinit_sta_in_progress = false;
            return err;
        }
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "wifi_reinit_sta: esp_wifi_get_mode failed: %s", esp_err_to_name(err));
        is_reinit_sta_in_progress = false;
        return err;
    }

    err = ensure_sta_netif_and_dhcp();
    if (err != ESP_OK) {
        is_reinit_sta_in_progress = false;
        return err;
    }

    if (mode != WIFI_MODE_STA && mode != WIFI_MODE_APSTA) {
        ESP_LOGI(TAG, "wifi_reinit_sta: current mode=%d, switching to APSTA", mode);
        err = wifi_set_mode_with_ap_policy(WIFI_MODE_APSTA);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "wifi_reinit_sta: esp_wifi_set_mode(APSTA) failed: %s", esp_err_to_name(err));
            is_reinit_sta_in_progress = false;
            return err;
        }
        mode = WIFI_MODE_APSTA;
    }

    uint32_t cur_seconds = (esp_timer_get_time() - GLOBAL_STATE->SYSTEM_MODULE.start_time) / 1000000;
    ESP_LOGI(TAG, "wifi_reinit_sta called, cur_seconds=%u", cur_seconds);

    wifi_auth_mode_t authmode;
    is_auto_opening_ap = false;

    if (strlen(wifi_pass) == 0) {
        ESP_LOGI(TAG, "No Wi-Fi password provided, using open network");
        authmode = WIFI_AUTH_OPEN;
    } else {
        ESP_LOGI(TAG, "Wi-Fi Password provided, using WPA2");
        authmode = WIFI_AUTH_WPA2_PSK;
    }

    wifi_config_t wifi_sta_config = {
        .sta =
            {
                .threshold.authmode = authmode,
                .btm_enabled = 1,
                .rm_enabled = 1,
                .scan_method = WIFI_ALL_CHANNEL_SCAN,
                .sort_method = WIFI_CONNECT_AP_BY_SIGNAL,
                .pmf_cfg =
                    {
                        .capable = true,
                        .required = false
                    },
        },
    };

    size_t ssid_len = strlen(wifi_ssid);
    if (ssid_len > 32) ssid_len = 32;
    memcpy(wifi_sta_config.sta.ssid, wifi_ssid, ssid_len);
    if (ssid_len < 32) {
        wifi_sta_config.sta.ssid[ssid_len] = '\0';
    }

    if (authmode != WIFI_AUTH_OPEN) {
        strncpy((char *) wifi_sta_config.sta.password, wifi_pass, sizeof(wifi_sta_config.sta.password));
        wifi_sta_config.sta.password[sizeof(wifi_sta_config.sta.password) - 1] = '\0';
    }
    // strncpy((char *) wifi_sta_config.sta.password, wifi_pass, 63);
    // wifi_sta_config.sta.password[63] = '\0';

    err = esp_wifi_set_config(WIFI_IF_STA, &wifi_sta_config);
    if (err == ESP_ERR_WIFI_STATE) {
        // STA may be in connecting state; disconnect first and retry setting config.
        ESP_LOGW(TAG, "wifi_reinit_sta: sta busy, disconnect then retry set_config");
        (void)esp_wifi_disconnect();
        vTaskDelay(pdMS_TO_TICKS(200));
        err = esp_wifi_set_config(WIFI_IF_STA, &wifi_sta_config);
    } else if (err == ESP_ERR_WIFI_NOT_STARTED) {
        ESP_LOGW(TAG, "wifi_reinit_sta: Wi-Fi not started, start and retry set_config");
        (void)esp_wifi_start();
        vTaskDelay(pdMS_TO_TICKS(200));
        err = esp_wifi_set_config(WIFI_IF_STA, &wifi_sta_config);
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "wifi_reinit_sta: esp_wifi_set_config failed: %s", esp_err_to_name(err));
        is_reinit_sta_in_progress = false;
        return err;
    }

    // IPv6 link-local address will be created after WiFi connection
    
    (void)esp_wifi_disconnect();
    vTaskDelay(pdMS_TO_TICKS(100));
    err = esp_wifi_connect();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "wifi_reinit_sta: esp_wifi_connect failed: %s", esp_err_to_name(err));
        is_reinit_sta_in_progress = false;
        return err;
    }
    is_reinit_sta_in_progress = false;
    ESP_LOGI(TAG, "wifi_reinit_sta: esp_wifi_connect called.");
    ESP_LOGI(TAG, "wifi_reinit_sta finished.");

    return ESP_OK;
}
/* Initialize wifi station */
esp_netif_t * wifi_init_sta(const char * wifi_ssid, const char * wifi_pass)
{
    esp_netif_t * esp_netif_sta = esp_netif_create_default_wifi_sta();

    /* Authmode threshold resets to WPA2 as default if password matches WPA2 standards (pasword len => 8).
    * If you want to connect the device to deprecated WEP/WPA networks, Please set the threshold value
    * to WIFI_AUTH_WEP/WIFI_AUTH_WPA_PSK and set the password with length and format matching to
    * WIFI_AUTH_WEP/WIFI_AUTH_WPA_PSK standards.
    */
    wifi_auth_mode_t authmode;

    if (strlen(wifi_pass) == 0) {
        ESP_LOGI(TAG, "No Wi-Fi password provided, using open network");
        authmode = WIFI_AUTH_OPEN;
    } else {
        ESP_LOGI(TAG, "Wi-Fi Password provided, using WPA2");
        authmode = WIFI_AUTH_WPA2_PSK;
    }

    wifi_config_t wifi_sta_config = {
        .sta =
            {
                .threshold.authmode = authmode,
                .btm_enabled = 1,
                .rm_enabled = 1,
                .scan_method = WIFI_ALL_CHANNEL_SCAN,
                .sort_method = WIFI_CONNECT_AP_BY_SIGNAL,
                .pmf_cfg =
                    {
                        .capable = true,
                        .required = false
                    },
        },
    };

    size_t ssid_len = strlen(wifi_ssid);
    if (ssid_len > 32) ssid_len = 32;
    memcpy(wifi_sta_config.sta.ssid, wifi_ssid, ssid_len);
    if (ssid_len < 32) {
        wifi_sta_config.sta.ssid[ssid_len] = '\0';
    }

    if (authmode != WIFI_AUTH_OPEN) {
        strncpy((char *) wifi_sta_config.sta.password, wifi_pass, sizeof(wifi_sta_config.sta.password));
        wifi_sta_config.sta.password[sizeof(wifi_sta_config.sta.password) - 1] = '\0';
    }
    // strncpy((char *) wifi_sta_config.sta.password, wifi_pass, 63);
    // wifi_sta_config.sta.password[63] = '\0';

    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &wifi_sta_config));

    // IPv6 link-local address will be created after WiFi connection
    
    // Start DHCP client for IPv4
    esp_netif_dhcpc_start(esp_netif_sta);

    ESP_LOGI(TAG, "wifi_init_sta finished.");

    return esp_netif_sta;
}

void wifi_init(void * pvParameters)
{
    GlobalState * GLOBAL_STATE = (GlobalState *) pvParameters;

    reset_wifi_timers();
    s_retry_num = 0;
    clients_connected_to_ap = 0;
    is_scanning = false;
    restore_ap_mode_after_scan = false;

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    esp_event_handler_instance_t instance_any_id;
    esp_event_handler_instance_t instance_got_ip;
    esp_event_handler_instance_t instance_got_ip6;
    ESP_ERROR_CHECK(esp_event_handler_instance_register(WIFI_EVENT, ESP_EVENT_ANY_ID, &event_handler, GLOBAL_STATE, &instance_any_id));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_STA_GOT_IP, &event_handler, GLOBAL_STATE, &instance_got_ip));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(IP_EVENT, IP_EVENT_GOT_IP6, &event_handler, GLOBAL_STATE, &instance_got_ip6));

    /* Initialize Wi-Fi */
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    ESP_ERROR_CHECK(wifi_set_mode_with_ap_policy(WIFI_MODE_APSTA));

    /* Test boots never create or configure a SoftAP interface. */
    if (s_softap_allowed) {
        wifi_init_softap(GLOBAL_STATE);
    }

    GLOBAL_STATE->SYSTEM_MODULE.ssid = nvs_config_get_string(NVS_CONFIG_WIFI_SSID);

    /* Skip connection if SSID is null */
    if (strlen(GLOBAL_STATE->SYSTEM_MODULE.ssid) == 0) {
        ESP_LOGI(TAG, "No WiFi SSID provided, skipping connection");
        strcpy(GLOBAL_STATE->SYSTEM_MODULE.wifi_status, "Wi-Fi not configured");
        wifi_diag_set(WIFI_DIAG_NOT_CONFIGURED, 0, -128, "wifi is not configured");

        if (!s_softap_allowed) {
            ESP_ERROR_CHECK(ensure_sta_netif_and_dhcp());
        }

        ESP_ERROR_CHECK(wifi_set_mode_with_ap_policy(WIFI_MODE_AP));

        /* Start WiFi */
        ESP_ERROR_CHECK(esp_wifi_start());

        /* Disable power savings for best performance */
        ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));

        return;
    } else {

        char * wifi_pass = nvs_config_get_string(NVS_CONFIG_WIFI_PASS);
        wifi_diag_set(WIFI_DIAG_CONNECTING, 0, -128, "connecting");

        /* Initialize STA */
        ESP_LOGI(TAG, "ESP_WIFI_MODE_STA");
        esp_netif_t * esp_netif_sta = wifi_init_sta(GLOBAL_STATE->SYSTEM_MODULE.ssid, wifi_pass);

        free(wifi_pass);

        /* Start Wi-Fi */
        ESP_ERROR_CHECK(esp_wifi_start());

        /* Disable power savings for best performance */
        ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));

        char * hostname  = nvs_config_get_string(NVS_CONFIG_HOSTNAME);

        /* Set Hostname */
        esp_err_t err = esp_netif_set_hostname(esp_netif_sta, hostname);
        if (err != ERR_OK) {
            ESP_LOGW(TAG, "esp_netif_set_hostname failed: %s", esp_err_to_name(err));
        } else {
            ESP_LOGI(TAG, "ESP_WIFI setting hostname to: %s", hostname);
        }

        free(hostname);

        ESP_LOGI(TAG, "wifi_init_sta finished.");

        return;
    }
}

typedef struct {
    int reason;
    const char *description;
} wifi_reason_desc_t;

static const wifi_reason_desc_t wifi_reasons[] = {
    {WIFI_REASON_UNSPECIFIED,                        "Unspecified reason"},
    {WIFI_REASON_AUTH_EXPIRE,                        "Authentication expired"},
    {WIFI_REASON_AUTH_LEAVE,                         "Deauthentication due to leaving"},
    {WIFI_REASON_DISASSOC_DUE_TO_INACTIVITY,         "Disassociated due to inactivity"},
    {WIFI_REASON_ASSOC_TOOMANY,                      "Too many associated stations"},
    {WIFI_REASON_CLASS2_FRAME_FROM_NONAUTH_STA,      "Class 2 frame from non-authenticated STA"},
    {WIFI_REASON_CLASS3_FRAME_FROM_NONASSOC_STA,     "Class 3 frame from non-associated STA"},
    {WIFI_REASON_ASSOC_LEAVE,                        "Deassociated due to leaving"},
    {WIFI_REASON_ASSOC_NOT_AUTHED,                   "Association but not authenticated"},
    {WIFI_REASON_DISASSOC_PWRCAP_BAD,                "Disassociated due to poor power capability"},
    {WIFI_REASON_DISASSOC_SUPCHAN_BAD,               "Disassociated due to unsupported channel"},
    {WIFI_REASON_BSS_TRANSITION_DISASSOC,            "Disassociated due to BSS transition"},
    {WIFI_REASON_IE_INVALID,                         "Invalid Information Element"},
    {WIFI_REASON_MIC_FAILURE,                        "MIC failure detected"},
    {WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT,             "Incorrect password entered"}, // 4-way handshake timeout
    {WIFI_REASON_GROUP_KEY_UPDATE_TIMEOUT,           "Group key update timeout"},
    {WIFI_REASON_IE_IN_4WAY_DIFFERS,                 "IE differs in 4-way handshake"},
    {WIFI_REASON_GROUP_CIPHER_INVALID,               "Invalid group cipher"},
    {WIFI_REASON_PAIRWISE_CIPHER_INVALID,            "Invalid pairwise cipher"},
    {WIFI_REASON_AKMP_INVALID,                       "Invalid AKMP"},
    {WIFI_REASON_UNSUPP_RSN_IE_VERSION,              "Unsupported RSN IE version"},
    {WIFI_REASON_INVALID_RSN_IE_CAP,                 "Invalid RSN IE capabilities"},
    {WIFI_REASON_802_1X_AUTH_FAILED,                 "802.1X authentication failed"},
    {WIFI_REASON_CIPHER_SUITE_REJECTED,              "Cipher suite rejected"},
    {WIFI_REASON_TDLS_PEER_UNREACHABLE,              "TDLS peer unreachable"},
    {WIFI_REASON_TDLS_UNSPECIFIED,                   "TDLS unspecified error"},
    {WIFI_REASON_SSP_REQUESTED_DISASSOC,             "SSP requested disassociation"},
    {WIFI_REASON_NO_SSP_ROAMING_AGREEMENT,           "No SSP roaming agreement"},
    {WIFI_REASON_BAD_CIPHER_OR_AKM,                  "Bad cipher or AKM"},
    {WIFI_REASON_NOT_AUTHORIZED_THIS_LOCATION,       "Not authorized in this location"},
    {WIFI_REASON_SERVICE_CHANGE_PERCLUDES_TS,        "Service change precludes TS"},
    {WIFI_REASON_UNSPECIFIED_QOS,                    "Unspecified QoS reason"},
    {WIFI_REASON_NOT_ENOUGH_BANDWIDTH,               "Not enough bandwidth"},
    {WIFI_REASON_MISSING_ACKS,                       "Missing ACKs"},
    {WIFI_REASON_EXCEEDED_TXOP,                      "Exceeded TXOP"},
    {WIFI_REASON_STA_LEAVING,                        "Station leaving"},
    {WIFI_REASON_END_BA,                             "End of Block Ack"},
    {WIFI_REASON_UNKNOWN_BA,                         "Unknown Block Ack"},
    {WIFI_REASON_TIMEOUT,                            "Timeout occured"},
    {WIFI_REASON_PEER_INITIATED,                     "Peer-initiated disassociation"},
    {WIFI_REASON_AP_INITIATED,                       "Access Point-initiated disassociation"},
    {WIFI_REASON_INVALID_FT_ACTION_FRAME_COUNT,      "Invalid FT action frame count"},
    {WIFI_REASON_INVALID_PMKID,                      "Invalid PMKID"},
    {WIFI_REASON_INVALID_MDE,                        "Invalid MDE"},
    {WIFI_REASON_INVALID_FTE,                        "Invalid FTE"},
    {WIFI_REASON_TRANSMISSION_LINK_ESTABLISH_FAILED, "Transmission link establishment failed"},
    {WIFI_REASON_ALTERATIVE_CHANNEL_OCCUPIED,        "Alternative channel occupied"},
    {WIFI_REASON_BEACON_TIMEOUT,                     "Beacon timeout"},
    {WIFI_REASON_NO_AP_FOUND,                        "No access point found"},
    {WIFI_REASON_AUTH_FAIL,                          "Authentication failed"},
    {WIFI_REASON_ASSOC_FAIL,                         "Association failed"},
    {WIFI_REASON_HANDSHAKE_TIMEOUT,                  "Handshake timeout"},
    {WIFI_REASON_CONNECTION_FAIL,                    "Connection failed"},
    {WIFI_REASON_AP_TSF_RESET,                       "Access point TSF reset"},
    {WIFI_REASON_ROAMING,                            "Roaming in progress"},
    {WIFI_REASON_ASSOC_COMEBACK_TIME_TOO_LONG,       "Association comeback time too long"},
    {WIFI_REASON_SA_QUERY_TIMEOUT,                   "SA query timeout"},
    {WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY,  "No access point found with compatible security"},
    {WIFI_REASON_NO_AP_FOUND_IN_AUTHMODE_THRESHOLD,  "No access point found in auth mode threshold"},
    {WIFI_REASON_NO_AP_FOUND_IN_RSSI_THRESHOLD,      "No access point found in RSSI threshold"},
    {0,                                               NULL},
};

static const char *get_wifi_reason_string(int reason) {
    for (int i = 0; wifi_reasons[i].reason != 0; i++) {
        if (wifi_reasons[i].reason == reason) {
            return wifi_reasons[i].description;
        }
    }
    return "Unknown error";
}

static wifi_diag_state_t wifi_diag_state_from_reason(int reason)
{
    switch (reason) {
        case WIFI_REASON_AUTH_FAIL:
        case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
        case WIFI_REASON_HANDSHAKE_TIMEOUT:
        case WIFI_REASON_802_1X_AUTH_FAILED:
            return WIFI_DIAG_AUTH_FAILED;
        case WIFI_REASON_NO_AP_FOUND:
        case WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY:
        case WIFI_REASON_NO_AP_FOUND_IN_AUTHMODE_THRESHOLD:
        case WIFI_REASON_NO_AP_FOUND_IN_RSSI_THRESHOLD:
            return WIFI_DIAG_AP_NOT_FOUND;
        case WIFI_REASON_BEACON_TIMEOUT:
        case WIFI_REASON_TIMEOUT:
        case WIFI_REASON_CONNECTION_FAIL:
            return WIFI_DIAG_LINK_LOST;
        default:
            return WIFI_DIAG_DISCONNECTED_OTHER;
    }
}

static const char *get_wifi_reconnect_status_text(int reason)
{
    switch (reason) {
        case WIFI_REASON_AUTH_FAIL:
        case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
        case WIFI_REASON_HANDSHAKE_TIMEOUT:
        case WIFI_REASON_802_1X_AUTH_FAILED:
            return "Auth failed, retrying";
        case WIFI_REASON_NO_AP_FOUND:
        case WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY:
        case WIFI_REASON_NO_AP_FOUND_IN_AUTHMODE_THRESHOLD:
        case WIFI_REASON_NO_AP_FOUND_IN_RSSI_THRESHOLD:
            return "AP not found, retrying";
        case WIFI_REASON_BEACON_TIMEOUT:
        case WIFI_REASON_TIMEOUT:
        case WIFI_REASON_CONNECTION_FAIL:
            return "Link lost, retrying";
        default:
            return "Wi-Fi disconnected, retrying";
    }
}
