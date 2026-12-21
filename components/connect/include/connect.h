#ifndef CONNECT_H_
#define CONNECT_H_

#include <stdbool.h>
#include "lwip/sys.h"
#include <arpa/inet.h>
#include <lwip/netdb.h>

#include "esp_err.h"
#include "esp_wifi_types.h"
#include "global_state.h"

// Structure to hold WiFi scan results
typedef struct {
    char ssid[33];  // 32 chars + null terminator
    int8_t rssi;
    wifi_auth_mode_t authmode;
} wifi_ap_record_simple_t;

typedef enum {
    WIFI_DIAG_OK = 0,
    WIFI_DIAG_CONNECTING,
    WIFI_DIAG_NOT_CONFIGURED,
    WIFI_DIAG_AUTH_FAILED,
    WIFI_DIAG_AP_NOT_FOUND,
    WIFI_DIAG_LINK_LOST,
    WIFI_DIAG_IP_LOST,
    WIFI_DIAG_DISCONNECTED_OTHER,
} wifi_diag_state_t;

typedef struct {
    wifi_diag_state_t state;
    int reason_code;
    int8_t rssi;
    char reason[64];
} wifi_diag_snapshot_t;

void toggle_wifi_softap(void);
// Boot policy: set before Wi-Fi initialization, only after normal mode is selected.
void wifi_allow_softap_in_normal_mode(void);
void wifi_init(void * GLOBAL_STATE);
esp_err_t wifi_scan(wifi_ap_record_simple_t *ap_records, uint16_t *ap_count);
esp_err_t get_wifi_current_rssi(int8_t *rssi);
esp_err_t wifi_reinit_sta(GlobalState *GLOBAL_STATE, const char * wifi_ssid, const char * wifi_pass);
bool wifi_get_diag_snapshot(wifi_diag_snapshot_t *out);
uint32_t wifi_get_reconnect_attempt_count(void);

#endif /* CONNECT_H_ */
