/*
 * SPDX-FileCopyrightText: 2024 Espressif Systems (Shanghai) CO LTD
 *
 * SPDX-License-Identifier: Unlicense OR CC0-1.0
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <inttypes.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_system.h"
#include "esp_wifi.h"
#include "esp_log.h"
#include "app_version.h"
#include "nvs_config.h"
#include "esp_mac.h"
#include "esp_bt.h"
#include "common.h"
#include "esp_random.h"
#include "global_state.h"
#include "system.h"
#include "duid.h"
#include "connect.h"

#include "esp_gap_ble_api.h"
#include "esp_gatts_api.h"
#include "esp_bt_defs.h"
#include "esp_bt_main.h"
#include "esp_bt_device.h"
#include "esp_gatt_common_api.h"
#include "gatt_service.h"
#include "nvs_config.h"
#include "http_client/http_client.h"
#include "request_guard.h"

#define HEART_PROFILE_APP_ID 0
#define MINER_PROFILE_APP_ID 1
#define PROFILE_NUM 2

#define DEVICE_INFORMATION_UUID_ID 0
#define USER_INFORMATION_UUID_ID 1
#define USER_DATA_UUID_ID 2
#define DEVICE_INFORMATION_UUID_NUM 5
#define USER_INFORMATION_UUID_NUM 10
#define USER_DATA_UUID_NUM 7
#define DEVICE_INFORMATION_UUID 0x180A
#define USER_INFORMATION_UUID 0x181A
#define USER_DATA_UUID 0x181B
#define ADV_CONFIG_FLAG      (1 << 0)
#define SCAN_RSP_CONFIG_FLAG (1 << 1)

#define BYTE2BIT_CONFIG_U64(status, bit, val)  do {      \
        if (val) (status) |=  (1ULL << (bit));           \
        else      (status) &= ~(1ULL << (bit));          \
    } while (0)

#define SET_BITS_RANGE64(status, val, start, width)            \
    do {                                                       \
        uint64_t __mask =                                      \
            ((width) >= 64 ? UINT64_MAX                        \
                           : ((1ULL << (width)) - 1ULL)) << (start); \
        (status) = ((status) & ~__mask) |                      \
                  ((((uint64_t)(val) & ((width) >= 64 ?        \
                                         UINT64_MAX            \
                                       : ((1ULL << (width)) - 1ULL))) \
                                << (start)) & __mask);         \
    } while (0)

enum USER_STATUS_TYPE{
    USER_STATUS_NOWORK = 0,
    USER_STATUS_WORK,
    USER_STATUS_TYPE_WAN = 0,
    USER_STATUS_TYPE_LAN,
    USER_STATUS_TYPE_WIRELESS_STATION,
    USER_STATUS_TYPE_WIRELESS_SOFTAP,
    USER_STATUS_TYPE_BT,
    USER_STATUS_TYPE_BT_ADV,
    USER_STATUS_TYPE_APP,
    USER_STATUS_TYPE_MQTT,
    USER_STATUS_TYPE_HTTP_SERVER,
    USER_STATUS_TYPE_HTTP_SERVER_REGISTER,
    USER_STATUS_TYPE_BT_PAIRED,
    USER_STATUS_TYPE_BT_TRUST,
    // Legacy bit position kept for app compatibility. This bit now means
    // "user is not bound yet / BLE pairing is required".
	USER_STATUS_TYPE_BIND_REQUIRED,
	USER_STATUS_TYPE_HARDWARE_BLUETOOTHD,
	USER_STATUS_TYPE_HARDWARE_WIRE_WAN,
	USER_STATUS_TYPE_HARDWARE_WIRE_LAN,
	USER_STATUS_TYPE_HARDWARE_WIRELESS,
	USER_STATUS_TYPE_UPGRADE,
};


enum {
    ENUM_CMD_HEAD = 0xBB,
    ENUM_CMD_WIFI = 0x01,
    ENUM_CMD_WIFI_STATION,
    ENUM_CMD_WIFI_STATION_REALTIME,
    ENUM_CMD_WIFI_SOFTAP,
    ENUM_CMD_WIFI_SOFTAP_REALTIME,
    ENUM_CMD_REBOOT,
    ENUM_CMD_REBOOT_FAULT,
    ENUM_CMD_RESTORE,
    ENUM_CMD_P_TIME_ZONE,
    ENUM_CMD_UTC_TIME,
    ENUM_CMD_HTTP_SERVER_URL,
    ENUM_CMD_BIND_USER,
};


enum SERVICE_STATUS_TYPE{
    SERVICE_STATUS_NOWORK = 0,
    SERVICE_STATUS_WORK,
    SERVICE_STATUS_TYPE_BT_ADV = 0,
    SERVICE_STATUS_TYPE_HTTP_SERVER,
    // Legacy bit position kept for app compatibility. This bit now means
    // "user is not bound yet / BLE pairing is required".
    SERVICE_STATUS_TYPE_BIND_REQUIRED,
	SERVICE_STATUS_TYPE_HARDWARE_BLUETOOTHD,
	SERVICE_STATUS_TYPE_HARDWARE_WIRE_WAN,
	SERVICE_STATUS_TYPE_HARDWARE_WIRELESS,
	SERVICE_STATUS_TYPE_MAC_DEFAULT,
};

typedef struct {
    char ssid[64];
    char psk[64];
    char keymgmt[32];
} wifi_info_t;

typedef struct _notify_param_t{
	uint64_t status;
}notify_param_t;


typedef struct _scheduled_patam_t{
    uint8_t on_hour;
    uint8_t on_min;
    uint8_t on_sec;
    uint8_t off_hour;
    uint8_t off_min;
    uint8_t off_sec;
}scheduled_param_t;

typedef struct _user_param_t{
    uint64_t status;
    int32_t utctime;
    uint8_t wifi_workmode; //2 station, other softap
    int8_t timezone;//UTC+1~8[1-8],UTC-1~8[9-16]
    uint8_t language;
    uint8_t padding;
    char duid[DUID_RAW_LEN];
    char wan_ipaddr[32];
    char wireless_ipaddr[32];
    scheduled_param_t scheduled[6];
}user_param_t;

typedef struct _secret_param_t{
    uint64_t status;
    uint32_t mqtt_id;
    char duid[DUID_RAW_LEN];
    char secret_key[64];
}secret_param_t;


struct gatts_profile_inst {
    esp_gatts_cb_t gatts_cb;
    uint16_t gatts_if;
    uint16_t app_id;
    uint16_t conn_id;
    uint16_t service_handle;
    esp_gatt_srvc_id_t service_id;
    uint16_t char_handle;
    esp_bt_uuid_t char_uuid;
    esp_gatt_perm_t perm;
    esp_gatt_char_prop_t property;
    uint16_t descr_handle;
    esp_bt_uuid_t descr_uuid;
};

static void heart_gatts_profile_event_handler(esp_gatts_cb_event_t event, esp_gatt_if_t gatts_if, esp_ble_gatts_cb_param_t *param);
static void miner_gatts_profile_event_handler(esp_gatts_cb_event_t event, esp_gatt_if_t gatts_if, esp_ble_gatts_cb_param_t *param);

#define DEVICE_NAME_PREFIX "STAR-MINER"
static const char *GATTS_TAG = "GATTS_DEMO";

typedef struct __attribute__((packed)) _manuFactureData_t{
    uint16_t company_id;
    uint8_t device_type;
    uint8_t project_code;
    uint8_t VersionType;
    uint8_t mac[6];
    uint8_t ServiceType;
}manufacturerData_t;

typedef struct _gatt_service_t {
	uint8_t adv_config_done;
	esp_gatt_char_prop_t heart_property;
	bool indicate_enabled;
	bool hrs_create_cmpl;
	bool ccc_enabled[PROFILE_NUM];
	uint16_t miner_service_handle[3];
	uint16_t miner_char_handle_dis[5];
	uint16_t miner_char_handle_ui[USER_INFORMATION_UUID_NUM];
	uint16_t miner_char_handle_ud[7];
	uint16_t miner_ccc_handle_ud_notify;
	uint16_t miner_ud_notify_handle;
	int miner_cur_svc;
	int miner_cur_char;
	bool miner_waiting_ccc;
	esp_bd_addr_t s_remote_bda;
	bool s_has_remote_bda;
	bool s_ble_pair_on_connect;

    uint8_t dis_manufacturer_name[32];
    uint8_t dis_model_numbel[64];
    uint8_t dis_serial_number[32];
    uint8_t dis_firmware_revision[32];
    uint8_t ui_name[32];
    uint8_t ui_model_numbel[64];
    uint8_t ui_firmware_revision[32];
    uint8_t ui_hardware_revision[32];
    uint8_t ui_software_revision[32];
    uint8_t ui_manufacture_name[32];
    uint8_t ui_product_name[32];
    uint8_t ui_product_id[32];
    uint8_t ui_duid[DUID_RAW_LEN];
    uint8_t ui_build_time[128];
    uint8_t ud_softap_url[128];
    uint8_t ud_station_url[128];
    uint8_t ud_http_server_url[64];
    uint8_t write_buffer[512];
    uint16_t write_buffer_len;
    manufacturerData_t manu_data;

    notify_param_t notify_param;
    user_param_t user_param;
    secret_param_t secret_param;
    wifi_info_t wifi_info;
    GlobalState * global_STATE;
}gatt_service_t;

static uint8_t heart_rate_val[2] = {0};
static gatt_service_t *m_gatt_service = NULL;
static bool s_ble_reinit_in_progress = false;

static bool schedule_ble_reinit_if_needed(void);


static void parse_timezone_str(const char *tz_str, int8_t *tz_val)
{
    if (strlen(tz_str) < 4 || tz_str[0] != 'U' || tz_str[1] != 'T' || tz_str[2] != 'C') {
        ESP_LOGE(GATTS_TAG, "Invalid timezone string: %s", tz_str);
        *tz_val = 0;
        return;
    }
    char sign = tz_str[3];
    if (sign != '+' && sign != '-') {
        ESP_LOGE(GATTS_TAG, "Invalid timezone sign in string: %s", tz_str);
        *tz_val = 0;
        return;
    }
    int8_t hours = atoi(tz_str + 4);
    if (hours < 0 || hours > 8) {
        ESP_LOGE(GATTS_TAG, "Invalid timezone hours in string: %s", tz_str);
        *tz_val = 0;
        return;
    }
    *tz_val = (sign == '+') ? hours : -hours;
}

static void copy_fixed_string(uint8_t *dst, size_t dst_size, const char *src)
{
    size_t copy_len;

    if (!dst || dst_size == 0) {
        return;
    }

    memset(dst, 0, dst_size);
    if (!src) {
        return;
    }

    copy_len = strnlen(src, dst_size);
    memcpy(dst, src, copy_len);
}

static bool is_bonded_peer(void)
{
    gatt_service_t *service = m_gatt_service;
    if(!service){
        return false;
    }
    if (!service->s_has_remote_bda) return false;
    int dev_num = esp_ble_get_bond_device_num();
    if (dev_num <= 0) return false;
    esp_ble_bond_dev_t *list = (esp_ble_bond_dev_t *)heap_caps_malloc(sizeof(esp_ble_bond_dev_t) * dev_num, MALLOC_CAP_SPIRAM);
    if (!list) return false;
    memset(list, 0, sizeof(esp_ble_bond_dev_t) * dev_num);
    if (esp_ble_get_bond_device_list(&dev_num, list) != ESP_OK) {
        heap_caps_free(list);
        return false;
    }
    bool found = false;
    for (int i = 0; i < dev_num; ++i) {
        if (memcmp(list[i].bd_addr, service->s_remote_bda, sizeof(esp_bd_addr_t)) == 0) { found = true; break; }
    }
    heap_caps_free(list);
    return found;
}

static void ble_factory_reset_task(void *arg)
{
    (void)arg;
    SYSTEM_factory_reset();
    vTaskDelete(NULL);
}

static bool ble_pair_mode_enabled(void)
{
    return !nvs_config_get_bool(NVS_CONFIG_HTTP_SERVER_BIND_USER);
}

static void ble_reinit_task(void *arg)
{
    GlobalState *global_state = (GlobalState *)arg;

    gatt_service_deinit();
    vTaskDelay(pdMS_TO_TICKS(100));
    gatt_service_init(global_state, ble_pair_mode_enabled());

    s_ble_reinit_in_progress = false;
    vTaskDelete(NULL);
}

static bool schedule_ble_reinit_if_needed(void)
{
    gatt_service_t *service = m_gatt_service;
    if (!service || !service->global_STATE) {
        return false;
    }

    bool desired_pair_mode = ble_pair_mode_enabled();

    if (service->s_ble_pair_on_connect == desired_pair_mode) {
        return false;
    }

    if (s_ble_reinit_in_progress) {
        return true;
    }

    s_ble_reinit_in_progress = true;
    BaseType_t task_ok = xTaskCreateWithCaps(ble_reinit_task,
                                             "BLE Reinit",
                                             8 * 1024,
                                             (void *)service->global_STATE,
                                             5,
                                             NULL,
                                             MALLOC_CAP_SPIRAM);
    if (task_ok != pdPASS) {
        task_ok = xTaskCreate(ble_reinit_task,
                              "BLE Reinit",
                              8 * 1024,
                              (void *)service->global_STATE,
                              5,
                              NULL);
    }

    if (task_ok != pdPASS) {
        s_ble_reinit_in_progress = false;
        ESP_LOGE(GATTS_TAG, "Failed to create BLE reinit task");
        return false;
    }

    return true;
}

static bool timezone_code_to_string(int8_t code, char *out, size_t out_len)
{
    if (!out || out_len < 8) {
        return false;
    }
    if (code == 0) {
        snprintf(out, out_len, "UTC");
        return true;
    }
    if (code >= 1 && code <= 8) {
        snprintf(out, out_len, "UTC+%d", code);
        return true;
    }
    if (code >= 9 && code <= 16) {
        snprintf(out, out_len, "UTC-%d", code - 8);
        return true;
    }
    return false;
}


static void show_bonded_devices(void)
{
    int dev_num = esp_ble_get_bond_device_num();
    if (dev_num == 0) {
        ESP_LOGI(GATTS_TAG, "Bonded devices number zero\n");
        return;
    }

    esp_ble_bond_dev_t *dev_list = (esp_ble_bond_dev_t *)heap_caps_malloc(sizeof(esp_ble_bond_dev_t) * dev_num, MALLOC_CAP_SPIRAM);
    if (!dev_list) {
        ESP_LOGI(GATTS_TAG, "malloc failed, return\n");
        return;
    }
    memset(dev_list, 0, sizeof(esp_ble_bond_dev_t) * dev_num);
    esp_ble_get_bond_device_list(&dev_num, dev_list);
    ESP_LOGI(GATTS_TAG, "Bonded devices number %d", dev_num);
    for (int i = 0; i < dev_num; i++) {
        ESP_LOGI(GATTS_TAG, "[%u] addr_type %u, addr "ESP_BD_ADDR_STR"",
                 i, dev_list[i].bd_addr_type, ESP_BD_ADDR_HEX(dev_list[i].bd_addr));
    }

    heap_caps_free(dev_list);
}

static void __attribute__((unused)) remove_all_bonded_devices(void)
{
    int dev_num = esp_ble_get_bond_device_num();
    if (dev_num == 0) {
        ESP_LOGI(GATTS_TAG, "Bonded devices number zero\n");
        return;
    }

    esp_ble_bond_dev_t *dev_list = (esp_ble_bond_dev_t *)heap_caps_malloc(sizeof(esp_ble_bond_dev_t) * dev_num, MALLOC_CAP_SPIRAM);
    if (!dev_list) {
        ESP_LOGI(GATTS_TAG, "malloc failed, return\n");
        return;
    }
    memset(dev_list, 0, sizeof(esp_ble_bond_dev_t) * dev_num);
    esp_ble_get_bond_device_list(&dev_num, dev_list);
    for (int i = 0; i < dev_num; i++) {
        esp_ble_remove_bond_device(dev_list[i].bd_addr);
    }

    heap_caps_free(dev_list);
}

static esp_attr_value_t heart_rate_attr = {
    .attr_max_len = 2,
    .attr_len     = sizeof(heart_rate_val),
    .attr_value   = heart_rate_val,
};


/* UUIDs are provided inline via 128-bit initializers in gl_profile_tab entries. */

static esp_ble_adv_data_t adv_data = {
    .set_scan_rsp = false,
    .include_name = false,
    .include_txpower = false,
    .min_interval = 0x0006,
    .max_interval = 0x0010,
    .appearance = 0x00,
    .manufacturer_len = 0,
    .p_manufacturer_data =  NULL,
    .service_data_len = 0,
    .p_service_data = NULL,
    .service_uuid_len = 0,
    .p_service_uuid = NULL,
    .flag = (ESP_BLE_ADV_FLAG_GEN_DISC | ESP_BLE_ADV_FLAG_BREDR_NOT_SPT),
};

static esp_ble_adv_data_t scan_rsp_data = {
    .set_scan_rsp = true,
    .include_name = true,
    .include_txpower = false,
    .appearance = 0x00,
    .manufacturer_len = 0,
    .p_manufacturer_data = NULL,
    .service_data_len = 0,
    .p_service_data = NULL,
    .service_uuid_len = 0,
    .p_service_uuid = NULL,
};

static esp_ble_adv_params_t adv_params = {
    .adv_int_min        = 0x20,  // 20ms
    .adv_int_max        = 0x40,  // 40ms
    .adv_type           = ADV_TYPE_IND,
    .own_addr_type      = BLE_ADDR_TYPE_PUBLIC,
    .channel_map        = ADV_CHNL_ALL,
    .adv_filter_policy  = ADV_FILTER_ALLOW_SCAN_ANY_CON_ANY,
};

// Configure GAP security (pairing/bonding)
static void ble_security_init(void)
{
    gatt_service_t *service = m_gatt_service;
    if(!service){
        return;
    }
    // Configure bonding/pairing per compile-time policy
    esp_ble_auth_req_t auth_req = ESP_LE_AUTH_BOND; // allow bonded devices, do not initiate pairing
    if(service->s_ble_pair_on_connect){
    	auth_req = ESP_LE_AUTH_REQ_SC_ONLY | ESP_LE_AUTH_BOND; // auto pair + bond
    }
    esp_ble_io_cap_t iocap = ESP_IO_CAP_NONE; // NoInputNoOutput
    uint8_t key_size = 16;
    uint8_t init_key = ESP_BLE_ENC_KEY_MASK | ESP_BLE_ID_KEY_MASK;
    uint8_t resp_key = ESP_BLE_ENC_KEY_MASK | ESP_BLE_ID_KEY_MASK;

    esp_ble_gap_set_security_param(ESP_BLE_SM_AUTHEN_REQ_MODE, &auth_req, sizeof(auth_req));
    esp_ble_gap_set_security_param(ESP_BLE_SM_IOCAP_MODE, &iocap, sizeof(iocap));
    esp_ble_gap_set_security_param(ESP_BLE_SM_MAX_KEY_SIZE, &key_size, sizeof(key_size));
    esp_ble_gap_set_security_param(ESP_BLE_SM_SET_INIT_KEY, &init_key, sizeof(init_key));
    esp_ble_gap_set_security_param(ESP_BLE_SM_SET_RSP_KEY, &resp_key, sizeof(resp_key));
}

static struct gatts_profile_inst gl_profile_tab[PROFILE_NUM] = {
    [HEART_PROFILE_APP_ID] = {
        .gatts_cb = heart_gatts_profile_event_handler,
        .gatts_if = ESP_GATT_IF_NONE,
    },
    [MINER_PROFILE_APP_ID] = {
        .gatts_cb = miner_gatts_profile_event_handler,
        .gatts_if = ESP_GATT_IF_NONE,
        .service_id.id.uuid.len = ESP_UUID_LEN_16,
        .service_id.id.uuid.uuid.uuid16 = DEVICE_INFORMATION_UUID, // initial; will change per service
    },
};

static void print_notify_status(uint64_t status)
{
    printf("Notify Status: 0x%016" PRIx64 " [\n", status);
    for (int i = 0; i < 64; ++i) {
        if (status & (1ULL << i)) {
            printf("1 ");
        }else{
            printf("0 ");
        }
        if(i % 16 == 15) printf("| \n");
    }
    printf("\n]\n");
}

static void user_notify_task(void* param)
{
    gatt_service_t *service = m_gatt_service;
    if(!service){
        return;
    }
    ESP_LOGI(GATTS_TAG, "User Notify Task Start (miner)");
    while (1) {
        if (service->ccc_enabled[MINER_PROFILE_APP_ID] && service->miner_ud_notify_handle != 0 && gl_profile_tab[MINER_PROFILE_APP_ID].gatts_if != ESP_GATT_IF_NONE) {

            ESP_LOGI(GATTS_TAG, "is_connected=%d, ap_enabled=%d", service->global_STATE->SYSTEM_MODULE.is_connected ? 1 : 0, service->global_STATE->SYSTEM_MODULE.ap_enabled ? 1 : 0);
            BYTE2BIT_CONFIG_U64(service->notify_param.status, USER_STATUS_TYPE_WIRELESS_STATION, service->global_STATE->SYSTEM_MODULE.is_connected ? 1 : 0);
            BYTE2BIT_CONFIG_U64(service->notify_param.status, USER_STATUS_TYPE_WIRELESS_SOFTAP, service->global_STATE->SYSTEM_MODULE.ap_enabled ? 1 : 0);
            BYTE2BIT_CONFIG_U64(service->notify_param.status, USER_STATUS_TYPE_MQTT, 0);
            BYTE2BIT_CONFIG_U64(service->notify_param.status, USER_STATUS_TYPE_HTTP_SERVER, 1);
            BYTE2BIT_CONFIG_U64(service->notify_param.status, USER_STATUS_TYPE_HTTP_SERVER_REGISTER, nvs_config_get_bool(NVS_CONFIG_HTTP_SERVER_REGISTER) ? 1 : 0);
            BYTE2BIT_CONFIG_U64(service->notify_param.status, USER_STATUS_TYPE_BIND_REQUIRED, !nvs_config_get_bool(NVS_CONFIG_HTTP_SERVER_BIND_USER) ? 1 : 0);
            BYTE2BIT_CONFIG_U64(service->notify_param.status, USER_STATUS_TYPE_UPGRADE, service->global_STATE->SYSTEM_MODULE.is_firmware_update ? 1 : 0);

            if ( (service->global_STATE->SYSTEM_MODULE.is_connected || service->global_STATE->SYSTEM_MODULE.ap_enabled) && strcmp(service->user_param.wireless_ipaddr, service->global_STATE->SYSTEM_MODULE.ip_addr_str) != 0) {
                memset(service->user_param.wireless_ipaddr, 0, sizeof(service->user_param.wireless_ipaddr));
                snprintf(service->user_param.wireless_ipaddr, sizeof(service->user_param.wireless_ipaddr), "%s", service->global_STATE->SYSTEM_MODULE.ip_addr_str);
            }

            esp_err_t r = esp_ble_gatts_send_indicate(
                gl_profile_tab[MINER_PROFILE_APP_ID].gatts_if,
                gl_profile_tab[MINER_PROFILE_APP_ID].conn_id,
                service->miner_ud_notify_handle,
                sizeof(notify_param_t), (uint8_t *)&service->notify_param, false);
            if (r != ESP_OK) {
                ESP_LOGD(GATTS_TAG, "notify send failed: %s", esp_err_to_name(r));
            }
            print_notify_status(service->notify_param.status);
        }
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

static void gap_event_handler(esp_gap_ble_cb_event_t event, esp_ble_gap_cb_param_t *param)
{
    gatt_service_t *service = m_gatt_service;
    if(!service){
        return;
    }
    switch (event) {
    case ESP_GAP_BLE_ADV_DATA_SET_COMPLETE_EVT:
        ESP_LOGI(GATTS_TAG, "Advertising data set, status %d", param->adv_data_cmpl.status);
        service->adv_config_done &= (~ADV_CONFIG_FLAG);
        if (service->adv_config_done == 0) {
            esp_ble_gap_start_advertising(&adv_params);
        }
        break;
    case ESP_GAP_BLE_SCAN_RSP_DATA_SET_COMPLETE_EVT:
        ESP_LOGI(GATTS_TAG, "Scan response data set, status %d", param->scan_rsp_data_cmpl.status);
        service->adv_config_done &= (~SCAN_RSP_CONFIG_FLAG);
        if (service->adv_config_done == 0) {
            esp_ble_gap_start_advertising(&adv_params);
        }
        break;
    case ESP_GAP_BLE_ADV_START_COMPLETE_EVT:
        if (param->adv_start_cmpl.status != ESP_BT_STATUS_SUCCESS) {
            ESP_LOGE(GATTS_TAG, "Advertising start failed, status %d", param->adv_start_cmpl.status);
            break;
        }
        ESP_LOGI(GATTS_TAG, "Advertising start successfully");
        break;
    case ESP_GAP_BLE_UPDATE_CONN_PARAMS_EVT:
        ESP_LOGI(GATTS_TAG, "Connection params update, status %d, conn_int %d, latency %d, timeout %d",
                 param->update_conn_params.status,
                 param->update_conn_params.conn_int,
                 param->update_conn_params.latency,
                 param->update_conn_params.timeout);
        break;
    case ESP_GAP_BLE_SET_PKT_LENGTH_COMPLETE_EVT:
        ESP_LOGI(GATTS_TAG, "Packet length update, status %d, rx %d, tx %d",
                 param->pkt_data_length_cmpl.status,
                 param->pkt_data_length_cmpl.params.rx_len,
                 param->pkt_data_length_cmpl.params.tx_len);
        break;
    default:
        break;
    }
}

// Miner multi-service (DIS/UI/UD) implementation
static void heart_rate_task(void* param)
{
    static uint8_t heart_rate;
    gatt_service_t *service = m_gatt_service;
    if(!service){
        return;
    }
    ESP_LOGI(GATTS_TAG, "Heart Rate Task Start");
    while (1) {
        if (service->hrs_create_cmpl) {
            heart_rate = 60 + (uint8_t)(esp_random() % 21);
            heart_rate_val[1] = heart_rate;
            if (gl_profile_tab[HEART_PROFILE_APP_ID].char_handle) {
                esp_ble_gatts_set_attr_value(gl_profile_tab[HEART_PROFILE_APP_ID].char_handle, 2, heart_rate_val);
            }
        }
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}
static inline void fill_uuid128_from_u16(uint8_t out[16], uint16_t u16)
{
    const uint8_t base[16] = {0xfb,0x34,0x9b,0x5f,0x80,0x00,0x00,0x80,0x00,0x10,0x00,0x00,0x00,0x00,0x00,0x00};
    memcpy(out, base, 16);
    out[12] = (uint8_t)(u16 & 0xFF);
    out[13] = (uint8_t)(u16 >> 8);
}

static int miner_get_char_count(int svc)
{
    switch (svc) {
        case DEVICE_INFORMATION_UUID_ID: return DEVICE_INFORMATION_UUID_NUM; // DIS
        case USER_INFORMATION_UUID_ID: return USER_INFORMATION_UUID_NUM; // UI
        case USER_DATA_UUID_ID: return USER_DATA_UUID_NUM; // UD
        default: return 0;
    }
}

static int miner_get_ccc_count(int svc)
{
    return (svc == USER_DATA_UUID_ID) ? 1 : 0; // UD notify only
}

static uint16_t miner_get_service_uuid16(int svc)
{
    switch (svc) {
        case DEVICE_INFORMATION_UUID_ID: return DEVICE_INFORMATION_UUID;
        case USER_INFORMATION_UUID_ID: return USER_INFORMATION_UUID;
        case USER_DATA_UUID_ID: return USER_DATA_UUID;
        default: return 0;
    }
}

static uint16_t miner_get_char_code(int svc, int idx)
{
    if (svc == DEVICE_INFORMATION_UUID_ID) {
        static const uint16_t codes[DEVICE_INFORMATION_UUID_NUM] = {0x2A29,0x2A24,0x2A25,0x2A26,0x2A27};
        return codes[idx];
    } else if (svc == USER_INFORMATION_UUID_ID) {
        static const uint16_t codes[USER_INFORMATION_UUID_NUM] = {0x3001,0x3002,0x3003,0x3004,0x3005,0x3006,0x3007,0x3008,0x3009,0x300A};
        return codes[idx];
    } else if (svc == USER_DATA_UUID_ID) {
        static const uint16_t codes[USER_DATA_UUID_NUM] = {0x3101,0x3102,0x3103,0x3104,0x3105,0x3106,0x3107};
        return codes[idx];
    }
    return 0;
}

static esp_gatt_perm_t miner_get_char_perm(int svc, int idx)
{
    if (svc == USER_DATA_UUID_ID) {
        if (idx <= 4) return ESP_GATT_PERM_READ_ENCRYPTED;      // 3101..3105 READ with encryption
        if (idx == 5) return ESP_GATT_PERM_WRITE_ENCRYPTED;     // 3106 COMMAND WRITE with encryption
        if (idx == 6) return ESP_GATT_PERM_READ;               // 3107 notify value (optional read)
        return ESP_GATT_PERM_READ_ENCRYPTED;        
    }
    if (svc == USER_INFORMATION_UUID_ID) {
        return ESP_GATT_PERM_READ_ENCRYPTED; // USER INFORMATION read requires encryption
    }
    return ESP_GATT_PERM_READ; // DIS/UI(0) read-only, no encryption
}

static esp_gatt_char_prop_t miner_get_char_prop(int svc, int idx)
{
    if (svc == USER_DATA_UUID_ID && idx == 6) return ESP_GATT_CHAR_PROP_BIT_NOTIFY;     // 3107 notify
    if (svc == USER_DATA_UUID_ID && idx == 5) return ESP_GATT_CHAR_PROP_BIT_WRITE;      // 3106 command
    return ESP_GATT_CHAR_PROP_BIT_READ;                                  // others read-only
}

static void miner_add_next_char(esp_gatt_if_t gatts_if)
{
    gatt_service_t *service = m_gatt_service;
    if(!service){
        return;
    }
    uint16_t code = miner_get_char_code(service->miner_cur_svc, service->miner_cur_char);
    gl_profile_tab[MINER_PROFILE_APP_ID].char_uuid.len = ESP_UUID_LEN_128;
    fill_uuid128_from_u16(gl_profile_tab[MINER_PROFILE_APP_ID].char_uuid.uuid.uuid128, code);
    gl_profile_tab[MINER_PROFILE_APP_ID].property = miner_get_char_prop(service->miner_cur_svc, service->miner_cur_char);
    gl_profile_tab[MINER_PROFILE_APP_ID].perm = miner_get_char_perm(service->miner_cur_svc, service->miner_cur_char);
    // Do not attach initial attribute value to avoid deep-copy length issues.
    // Reads use explicit responses; writes update in handler.
    esp_err_t ret = esp_ble_gatts_add_char(gl_profile_tab[MINER_PROFILE_APP_ID].service_handle,
                                           &gl_profile_tab[MINER_PROFILE_APP_ID].char_uuid,
                                           gl_profile_tab[MINER_PROFILE_APP_ID].perm,
                                           gl_profile_tab[MINER_PROFILE_APP_ID].property,
                                           NULL, NULL);
    if (ret) {
        ESP_LOGE(GATTS_TAG, "miner add char failed, svc %d, idx %d, err=%x", service->miner_cur_svc, service->miner_cur_char, ret);
    }
}

static void miner_start_next_service(esp_gatt_if_t gatts_if)
{
    gatt_service_t *service = m_gatt_service;
    if(!service){
        return;
    }
    if (service->miner_cur_svc >= 3) return;
    gl_profile_tab[MINER_PROFILE_APP_ID].service_id.is_primary = true;
    gl_profile_tab[MINER_PROFILE_APP_ID].service_id.id.inst_id = 0x00;
    gl_profile_tab[MINER_PROFILE_APP_ID].service_id.id.uuid.len = ESP_UUID_LEN_16;
    gl_profile_tab[MINER_PROFILE_APP_ID].service_id.id.uuid.uuid.uuid16 = miner_get_service_uuid16(service->miner_cur_svc);
    int nchar = miner_get_char_count(service->miner_cur_svc);
    int nccc = miner_get_ccc_count(service->miner_cur_svc);
    int handles = 1 + nchar * 2 + nccc; // svc + (decl+val) per char + ccc
    esp_ble_gatts_create_service(gatts_if, &gl_profile_tab[MINER_PROFILE_APP_ID].service_id, handles);
}


static int parse_wifi_info(const char *src, wifi_info_t *info)
{
    if (!src || !info)
        return -1;

    memset(info, 0, sizeof(*info));

    // 查找 SSID
    const char *s = strstr(src, "S:");
    const char *t = strstr(src, "T:");
    const char *p = strstr(src, "P:");
    if (s && t && s < t) {
        int len = t - (s + 2) - 1;
        if (len > 0 && len < (int)sizeof(info->ssid))
            sscanf(s, "S:%63[^;];", info->ssid);
    }

    // 查找加密方式 T:
    if (t) {
        sscanf(t, "T:%31[^;];", info->keymgmt);
    }

    // 查找密码 P:
    if (p) {
        sscanf(p, "P:%63[^;];", info->psk);
    }

    /* the masked password, as the station setting carries it, keeps the stored one */
    if (request_guard_is_mask(info->psk)) {
        char *stored = nvs_config_get_string(NVS_CONFIG_WIFI_PASS);
        snprintf(info->psk, sizeof(info->psk), "%s", stored ? stored : "");
        free(stored);
    }

    return 0;
}

static esp_gatt_status_t do_data_command(const uint8_t *data, uint16_t data_len)
{
    gatt_service_t *service = m_gatt_service;
    if(!service){
        return ESP_GATT_ERROR;
    }
    esp_gatt_status_t status = ESP_GATT_OK;
    uint8_t i = 0;

    if (!data || data_len < 4) {
        return ESP_GATT_INVALID_ATTR_LEN;
    }
    if(data[0] == ENUM_CMD_HEAD){

        uint8_t cmd = data[1];
        uint8_t len = data[2];
        if (!request_guard_frame_complete(data_len, len)) {
            return ESP_GATT_INVALID_ATTR_LEN;
        }
        uint8_t crc = data[len+3];
        uint8_t check_crc;
        int32_t value = 0;
        /* a copy with a closing zero: commands arrive one at a time, on the Bluetooth task */
        static uint8_t s_cmd_payload[256];
        memcpy(s_cmd_payload, &data[3], len);
        s_cmd_payload[len] = '\0';
        const uint8_t *p_value = s_cmd_payload;
        /* the numeric value of a command is at most four bytes long */
        for(i = 0; i < len && i < 4; i++){
            value |= (int32_t)((uint32_t)data[i + 3] << (i * 8));
        }
        check_crc = cmd ^ len;
        for(i = 0; i < len; i++){
            check_crc ^= data[i+3];
        }

        ESP_LOGI(GATTS_TAG, "Command received, cmd[%02x], len[%02x], value[%" PRId32 "]\n", cmd, len, value);
        ESP_LOGI(GATTS_TAG, "crc[%02x], check_crc[%02x]\n", crc, check_crc);
        if(crc == check_crc){
            switch(cmd){
                case ENUM_CMD_WIFI_STATION_REALTIME:
                                    if(len){
						                ESP_LOGI(GATTS_TAG, "WIFI_STATION_REALTIME command received\n");
                                        memset(&service->wifi_info, 0, sizeof(wifi_info_t));
                                        if(!parse_wifi_info((const char *)p_value, &service->wifi_info)){
                                            ESP_LOGI(GATTS_TAG, "Parsed WIFI_STATION_REALTIME info\n");
                                            nvs_config_set_string(NVS_CONFIG_WIFI_SSID, service->wifi_info.ssid);
                                            nvs_config_set_string(NVS_CONFIG_WIFI_PASS, service->wifi_info.psk);
                                            if (service->global_STATE->SYSTEM_MODULE.is_firmware_update) {
                                                ESP_LOGW(GATTS_TAG, "skip WIFI_STATION_REALTIME reinit during firmware upgrade");
                                            } else {
                                                vTaskDelay(100 / portTICK_PERIOD_MS);
                                                wifi_reinit_sta(service->global_STATE, service->wifi_info.ssid, service->wifi_info.psk);
                                            }
                                            memset(service->ud_station_url, 0, sizeof(service->ud_station_url));
                                            snprintf((char *)service->ud_station_url, sizeof(service->ud_station_url), "WIFI:S:%s;T:WPA-PSK;P:%s;H:false;;root", 
                                                     service->wifi_info.ssid, request_guard_masked(service->wifi_info.psk));
                                        }
		                                    }
		                                    break;
                case ENUM_CMD_WIFI_SOFTAP_REALTIME:
	                                    if(len){
						                ESP_LOGI(GATTS_TAG, "WIFI_SOFTAP_REALTIME command received\n");
	                                    }
	                                    break;
                case ENUM_CMD_WIFI_STATION:
	                                    if(len){
						                ESP_LOGI(GATTS_TAG, "WIFI_STATION command received\n");
	                                        memset(&service->wifi_info, 0, sizeof(wifi_info_t));
	                                        if(!parse_wifi_info((const char *)p_value, &service->wifi_info)){
	                                            ESP_LOGI(GATTS_TAG, "Parsed WIFI_STATION info\n");
                                            nvs_config_set_string(NVS_CONFIG_WIFI_SSID, service->wifi_info.ssid);
                                            nvs_config_set_string(NVS_CONFIG_WIFI_PASS, service->wifi_info.psk);
                                            if (service->global_STATE->SYSTEM_MODULE.is_firmware_update) {
                                                ESP_LOGW(GATTS_TAG, "skip WIFI_STATION reinit during firmware upgrade");
                                            } else {
                                                vTaskDelay(100 / portTICK_PERIOD_MS);
                                                wifi_reinit_sta(service->global_STATE, service->wifi_info.ssid, service->wifi_info.psk);
                                            }
                                            memset(service->ud_station_url, 0, sizeof(service->ud_station_url));
                                            snprintf((char *)service->ud_station_url, sizeof(service->ud_station_url), "WIFI:S:%s;T:WPA-PSK;P:%s;H:false;;root", 
                                                     service->wifi_info.ssid, request_guard_masked(service->wifi_info.psk));
                                        }
	                                    }
	                                    break;
                case ENUM_CMD_WIFI_SOFTAP:
	                                    if(len){
						                ESP_LOGI(GATTS_TAG, "WIFI_SOFTAP command received\n");
	                                    }
	                                    break;
                case ENUM_CMD_WIFI:
                                    if(len && value == 0x01){
    					                ESP_LOGI(GATTS_TAG, "WIFI START command received\n");
                                    }else if(len && value == 0){
    					                ESP_LOGI(GATTS_TAG, "WIFI STOP command received\n");
                                    }
                                    break;
                case ENUM_CMD_REBOOT:
    				                ESP_LOGI(GATTS_TAG, "REBOOT command received\n");
                                    esp_restart();
                                    break;
                case ENUM_CMD_REBOOT_FAULT:
    				                ESP_LOGI(GATTS_TAG, "REBOOT_FAULT command received\n");
                                    esp_restart();
                                    break;
                case ENUM_CMD_RESTORE:
    				                ESP_LOGI(GATTS_TAG, "RESTORE command received\n");
                                    if (xTaskCreate(ble_factory_reset_task, "ble_factory_reset", 3072, NULL, tskIDLE_PRIORITY + 1, NULL) != pdPASS) {
                                        ESP_LOGW(GATTS_TAG, "failed to create ble_factory_reset task");
                                        status = ESP_GATT_NO_RESOURCES;
                                    }
                                    break;
                case ENUM_CMD_P_TIME_ZONE:
                                    if(len == 1){
                                        int8_t tz_code = (int8_t)p_value[0];
                                        char tz_str[16] = {0};
                                        if (timezone_code_to_string(tz_code, tz_str, sizeof(tz_str))) {
                                            nvs_config_set_string(NVS_CONFIG_COMMON_TIMEZONE, tz_str);
                                            service->user_param.timezone = tz_code;
                                            ESP_LOGI(GATTS_TAG, "P_TIME_ZONE command received, code=%d tz=%s\n", (int)tz_code, tz_str);
                                        } else {
                                            status = ESP_GATT_INVALID_ATTR_LEN;
                                        }
                                    }
                                    break;
                case ENUM_CMD_UTC_TIME:
                                    if(len == 4){
                                        if (service->global_STATE) {
                                            SYSTEM_notify_new_ntime(service->global_STATE, (uint32_t)value);
                                        }
                                        service->user_param.utctime = value;
                                        ESP_LOGI(GATTS_TAG, "UTC_TIME command received, utc=%" PRId32 "\n", value);
                                    } else {
                                        status = ESP_GATT_INVALID_ATTR_LEN;
                                    }
                                    break;
                case ENUM_CMD_HTTP_SERVER_URL:
                                    if(len){
                                        nvs_config_set_string(NVS_CONFIG_HTTP_SERVER_URL, (char *)p_value);
                                        // Registration is scoped to the configured backend URL.
                                        nvs_config_set_bool(NVS_CONFIG_HTTP_SERVER_REGISTER, false);
                                        http_client_update_base_url((const char *)p_value);
					                ESP_LOGI(GATTS_TAG, "HTTP_SERVER_URL command received\n");
                                    }
                                    break;
                case ENUM_CMD_BIND_USER:
                                    if(len && value == 0x01){
                                        nvs_config_set_bool(NVS_CONFIG_HTTP_SERVER_BIND_USER, true);
    					                ESP_LOGI(GATTS_TAG, "BIND USER command received\n");
                                    }else if(len && value == 0){
                                        nvs_config_set_bool(NVS_CONFIG_HTTP_SERVER_BIND_USER, false);
    					                ESP_LOGI(GATTS_TAG, "BIND USER command received\n");
                                    }
                                    break;
                default:
				    status = ESP_GATT_NOT_FOUND;
                                    break;
            }
        }else{
		status = ESP_GATT_INVALID_ATTR_LEN;
        }
    }else{
	    status = ESP_GATT_ERROR;
    }

    if(status == ESP_GATT_OK){
    	ESP_LOGI(GATTS_TAG, "Command processed successfully\n");
    }else{
    	ESP_LOGI(GATTS_TAG, "Command processing failed, code: %02X\n", status);
    }
    return status;
}

static void miner_gatts_profile_event_handler(esp_gatts_cb_event_t event, esp_gatt_if_t gatts_if, esp_ble_gatts_cb_param_t *param)
{
    gatt_service_t *service = m_gatt_service;
    if(!service){
        return;
    }
    esp_gatt_status_t status = ESP_GATT_OK;
    switch (event) {
    case ESP_GATTS_REG_EVT:
        ESP_LOGI(GATTS_TAG, "MINER reg, status %d, app_id %d", param->reg.status, param->reg.app_id);
        service->miner_cur_svc = 0;
        service->miner_cur_char = 0;
        service->miner_waiting_ccc = false;
        service->miner_ccc_handle_ud_notify = 0;
        service->miner_ud_notify_handle = 0;
        miner_start_next_service(gatts_if);
        break;
    case ESP_GATTS_CREATE_EVT:
        if (param->create.status != ESP_GATT_OK) break;
        ESP_LOGI(GATTS_TAG, "MINER svc create, svc=%d handle=%d", service->miner_cur_svc, param->create.service_handle);
        gl_profile_tab[MINER_PROFILE_APP_ID].service_handle = param->create.service_handle;
        service->miner_service_handle[service->miner_cur_svc] = param->create.service_handle;
        esp_ble_gatts_start_service(param->create.service_handle);
        service->miner_cur_char = 0;
        miner_add_next_char(gatts_if);
        break;
    case ESP_GATTS_ADD_CHAR_EVT:
        if (param->add_char.status != ESP_GATT_OK) break;
        if (service->miner_cur_svc == DEVICE_INFORMATION_UUID_ID) service->miner_char_handle_dis[service->miner_cur_char] = param->add_char.attr_handle;
        else if (service->miner_cur_svc == USER_INFORMATION_UUID_ID) service->miner_char_handle_ui[service->miner_cur_char] = param->add_char.attr_handle;
        else service->miner_char_handle_ud[service->miner_cur_char] = param->add_char.attr_handle;
        if (miner_get_char_prop(service->miner_cur_svc, service->miner_cur_char) & ESP_GATT_CHAR_PROP_BIT_NOTIFY) {
            service->miner_waiting_ccc = true;
            gl_profile_tab[MINER_PROFILE_APP_ID].descr_uuid.len = ESP_UUID_LEN_16;
            gl_profile_tab[MINER_PROFILE_APP_ID].descr_uuid.uuid.uuid16 = ESP_GATT_UUID_CHAR_CLIENT_CONFIG;
            esp_ble_gatts_add_char_descr(gl_profile_tab[MINER_PROFILE_APP_ID].service_handle,
                                         &gl_profile_tab[MINER_PROFILE_APP_ID].descr_uuid,
                                         ESP_GATT_PERM_READ | ESP_GATT_PERM_WRITE,
                                         NULL, NULL);
            service->miner_ud_notify_handle = param->add_char.attr_handle;
            break;
        }
        service->miner_cur_char++;
        if (service->miner_cur_char < miner_get_char_count(service->miner_cur_svc)) {
            miner_add_next_char(gatts_if);
        } else {
            service->miner_cur_svc++;
            if (service->miner_cur_svc < 3) {
                miner_start_next_service(gatts_if);
            }
        }
        break;
    case ESP_GATTS_ADD_CHAR_DESCR_EVT:
        if (service->miner_waiting_ccc) {
            service->miner_ccc_handle_ud_notify = param->add_char_descr.attr_handle;
            service->miner_waiting_ccc = false;
            service->miner_cur_char++;
            if (service->miner_cur_char < miner_get_char_count(service->miner_cur_svc)) {
                miner_add_next_char(gatts_if);
            } else {
                service->miner_cur_svc++;
                if (service->miner_cur_svc < 3) {
                    miner_start_next_service(gatts_if);
                }
            }
        }
        break;
    case ESP_GATTS_READ_EVT: {
        esp_gatt_rsp_t rsp = {0};
        rsp.attr_value.handle = param->read.handle;
        // UD reads return stored buffers; DIS/UI return code
        // Enforce: when auto-pair disabled, only bonded peers can access protected attributes
        if(!service->s_ble_pair_on_connect){
            if ((service->miner_char_handle_ud[6] != param->read.handle) && !is_bonded_peer()) {
                esp_ble_gatts_send_response(gatts_if, param->read.conn_id, param->read.trans_id, ESP_GATT_INSUF_AUTHORIZATION, NULL);
                return;
            }
        }
        for (int i = 0; i < DEVICE_INFORMATION_UUID_NUM; ++i){
            if (service->miner_char_handle_dis[i] == param->read.handle) {
                const uint8_t *p = NULL; uint16_t len = 0;
                switch (i) {
                    case 0: p = service->dis_manufacturer_name; len = strnlen((const char *)service->dis_manufacturer_name, sizeof(service->dis_manufacturer_name)); break;
                    case 4:
                    case 1: p = service->dis_model_numbel; len = strnlen((const char *)service->dis_model_numbel, sizeof(service->dis_model_numbel)); break;
                    case 2: p = service->dis_serial_number; len = strnlen((const char *)service->dis_serial_number, sizeof(service->dis_serial_number)); break;
                    case 3: p = service->dis_firmware_revision; len = strnlen((const char *)service->dis_firmware_revision, sizeof(service->dis_firmware_revision)); break;
		            default: break;
                }

                if (param->read.is_long) {
                    int remaining_read = (len - param->read.offset);
                    rsp.attr_value.len = (remaining_read) > 22 ? 22: remaining_read;
                    memcpy(rsp.attr_value.value, p + param->read.offset, rsp.attr_value.len);
                }else{
                    rsp.attr_value.len = len;
                    if (len > 0 && len <= sizeof(rsp.attr_value.value)) memcpy(rsp.attr_value.value, p, len);
                }

        	    ESP_LOGI(GATTS_TAG, "app_id %d, i %d, code %x, is_long %s, len %d", param->reg.app_id, i, miner_get_char_code(DEVICE_INFORMATION_UUID_ID, i), param->read.is_long ? "true" : "false", rsp.attr_value.len);
                if(len){
                    ESP_LOG_BUFFER_HEX(GATTS_TAG, rsp.attr_value.value, rsp.attr_value.len);
                }
                esp_ble_gatts_send_response(gatts_if, param->read.conn_id, param->read.trans_id, ESP_GATT_OK, &rsp);
                return;
            }
        }
        for (int i = 0; i < USER_INFORMATION_UUID_NUM; ++i) {
            if (service->miner_char_handle_ui[i] == param->read.handle) {
                const uint8_t *p = NULL; uint16_t len = 0;
                switch (i) {
                    case 0: p = service->ui_name; len = strnlen((const char *)service->ui_name, sizeof(service->ui_name)); break;
                    case 1: p = service->ui_model_numbel; len = strnlen((const char *)service->ui_model_numbel, sizeof(service->ui_model_numbel)); break;
                    case 2: p = service->ui_firmware_revision; len = strnlen((const char *)service->ui_firmware_revision, sizeof(service->ui_firmware_revision)); break;
                    case 3: p = service->ui_hardware_revision; len = strnlen((const char *)service->ui_hardware_revision, sizeof(service->ui_hardware_revision)); break;
                    case 4: p = service->ui_software_revision; len = strnlen((const char *)service->ui_software_revision, sizeof(service->ui_software_revision)); break;
                    case 5: p = service->ui_manufacture_name; len = strnlen((const char *)service->ui_manufacture_name, sizeof(service->ui_manufacture_name)); break;
                    case 6: p = service->ui_product_name; len = strnlen((const char *)service->ui_product_name, sizeof(service->ui_product_name)); break;
                    case 7: p = service->ui_product_id; len = strnlen((const char *)service->ui_product_id, sizeof(service->ui_product_id)); break;
                    case 8: p = service->ui_build_time; len = strnlen((const char *)service->ui_build_time, sizeof(service->ui_build_time)); break;
                    case 9: p = service->ui_duid; len = strnlen((const char *)service->ui_duid, sizeof(service->ui_duid)); break;
        	            default: break;
                }
                if (param->read.is_long) {
                    int remaining_read = (len - param->read.offset);
                    rsp.attr_value.len = (remaining_read) > 22 ? 22: remaining_read;
                    memcpy(rsp.attr_value.value, p + param->read.offset, rsp.attr_value.len);
                }else{
                    rsp.attr_value.len = len;
                    if (len > 0 && len <= sizeof(rsp.attr_value.value)) memcpy(rsp.attr_value.value, p, len);
                }

        	    ESP_LOGI(GATTS_TAG, "app_id %d, i %d, code %x, is_long %s, len %d", param->reg.app_id, i, miner_get_char_code(USER_INFORMATION_UUID_ID, i), param->read.is_long ? "true" : "false", rsp.attr_value.len);
                if(len){
                    ESP_LOG_BUFFER_HEX(GATTS_TAG, rsp.attr_value.value, rsp.attr_value.len);
                }
                esp_ble_gatts_send_response(gatts_if, param->read.conn_id, param->read.trans_id, ESP_GATT_OK, &rsp);
                return;
            }
        }
        for (int i = 0; i < USER_DATA_UUID_NUM; ++i) {
            if (service->miner_char_handle_ud[i] == param->read.handle) {
                const uint8_t *p = NULL; uint16_t len = 0;
                switch (i) {
                    case 0: p = service->ud_softap_url; len = strnlen((const char *)service->ud_softap_url, sizeof(service->ud_softap_url)); break;
                    case 1: p = service->ud_station_url; len = strnlen((const char *)service->ud_station_url, sizeof(service->ud_station_url)); break;
                    case 2: p = service->ud_http_server_url; len = strnlen((const char *)service->ud_http_server_url, sizeof(service->ud_http_server_url)); break;
                    case 3: {
                                service->user_param.status = service->notify_param.status; 

                                service->user_param.scheduled[0].on_hour = nvs_config_get_u16(NVS_CONFIG_COMMON_SCHEDULED_ON_HOUR);
                                service->user_param.scheduled[0].on_min = nvs_config_get_u16(NVS_CONFIG_COMMON_SCHEDULED_ON_MIN);
                                service->user_param.scheduled[0].on_sec = nvs_config_get_u16(NVS_CONFIG_COMMON_SCHEDULED_ON_SEC);
                                service->user_param.scheduled[0].off_hour = nvs_config_get_u16(NVS_CONFIG_COMMON_SCHEDULED_OFF_HOUR);
                                service->user_param.scheduled[0].off_min = nvs_config_get_u16(NVS_CONFIG_COMMON_SCHEDULED_OFF_MIN);
                                service->user_param.scheduled[0].off_sec = nvs_config_get_u16(NVS_CONFIG_COMMON_SCHEDULED_OFF_SEC);

                                service->user_param.scheduled[1].on_hour = nvs_config_get_u16(NVS_CONFIG_COMMON_SCHEDULED1_ON_HOUR);
                                service->user_param.scheduled[1].on_min = nvs_config_get_u16(NVS_CONFIG_COMMON_SCHEDULED1_ON_MIN);
                                service->user_param.scheduled[1].on_sec = nvs_config_get_u16(NVS_CONFIG_COMMON_SCHEDULED1_ON_SEC);
                                service->user_param.scheduled[1].off_hour = nvs_config_get_u16(NVS_CONFIG_COMMON_SCHEDULED1_OFF_HOUR);
                                service->user_param.scheduled[1].off_min = nvs_config_get_u16(NVS_CONFIG_COMMON_SCHEDULED1_OFF_MIN);
                                service->user_param.scheduled[1].off_sec = nvs_config_get_u16(NVS_CONFIG_COMMON_SCHEDULED1_OFF_SEC);

                                service->user_param.scheduled[2].on_hour = nvs_config_get_u16(NVS_CONFIG_COMMON_SCHEDULED2_ON_HOUR);
                                service->user_param.scheduled[2].on_min = nvs_config_get_u16(NVS_CONFIG_COMMON_SCHEDULED2_ON_MIN);
                                service->user_param.scheduled[2].on_sec = nvs_config_get_u16(NVS_CONFIG_COMMON_SCHEDULED2_ON_SEC);
                                service->user_param.scheduled[2].off_hour = nvs_config_get_u16(NVS_CONFIG_COMMON_SCHEDULED2_OFF_HOUR);
                                service->user_param.scheduled[2].off_min = nvs_config_get_u16(NVS_CONFIG_COMMON_SCHEDULED2_OFF_MIN);
                                service->user_param.scheduled[2].off_sec = nvs_config_get_u16(NVS_CONFIG_COMMON_SCHEDULED2_OFF_SEC);

                                service->user_param.scheduled[3].on_hour = nvs_config_get_u16(NVS_CONFIG_COMMON_SCHEDULED3_ON_HOUR);
                                service->user_param.scheduled[3].on_min = nvs_config_get_u16(NVS_CONFIG_COMMON_SCHEDULED3_ON_MIN);
                                service->user_param.scheduled[3].on_sec = nvs_config_get_u16(NVS_CONFIG_COMMON_SCHEDULED3_ON_SEC);
                                service->user_param.scheduled[3].off_hour = nvs_config_get_u16(NVS_CONFIG_COMMON_SCHEDULED3_OFF_HOUR);
                                service->user_param.scheduled[3].off_min = nvs_config_get_u16(NVS_CONFIG_COMMON_SCHEDULED3_OFF_MIN);
                                service->user_param.scheduled[3].off_sec = nvs_config_get_u16(NVS_CONFIG_COMMON_SCHEDULED3_OFF_SEC);

                                service->user_param.scheduled[4].on_hour = nvs_config_get_u16(NVS_CONFIG_COMMON_SCHEDULED4_ON_HOUR);
                                service->user_param.scheduled[4].on_min = nvs_config_get_u16(NVS_CONFIG_COMMON_SCHEDULED4_ON_MIN);
                                service->user_param.scheduled[4].on_sec = nvs_config_get_u16(NVS_CONFIG_COMMON_SCHEDULED4_ON_SEC);
                                service->user_param.scheduled[4].off_hour = nvs_config_get_u16(NVS_CONFIG_COMMON_SCHEDULED4_OFF_HOUR);
                                service->user_param.scheduled[4].off_min = nvs_config_get_u16(NVS_CONFIG_COMMON_SCHEDULED4_OFF_MIN);
                                service->user_param.scheduled[4].off_sec = nvs_config_get_u16(NVS_CONFIG_COMMON_SCHEDULED4_OFF_SEC);

                                service->user_param.scheduled[5].on_hour = nvs_config_get_u16(NVS_CONFIG_COMMON_SCHEDULED5_ON_HOUR);
                                service->user_param.scheduled[5].on_min = nvs_config_get_u16(NVS_CONFIG_COMMON_SCHEDULED5_ON_MIN);
                                service->user_param.scheduled[5].on_sec = nvs_config_get_u16(NVS_CONFIG_COMMON_SCHEDULED5_ON_SEC);
                                service->user_param.scheduled[5].off_hour = nvs_config_get_u16(NVS_CONFIG_COMMON_SCHEDULED5_OFF_HOUR);
                                service->user_param.scheduled[5].off_min = nvs_config_get_u16(NVS_CONFIG_COMMON_SCHEDULED5_OFF_MIN);
                                service->user_param.scheduled[5].off_sec = nvs_config_get_u16(NVS_CONFIG_COMMON_SCHEDULED5_OFF_SEC);

                                p = (const uint8_t *)&service->user_param; 
                                len = sizeof(user_param_t); 
                                break;
                            }
                    case 4: {
                                service->secret_param.status = service->notify_param.status; 
                                p = (const uint8_t *)&service->secret_param; 
                                len = sizeof(secret_param_t); 
                                break;
                            }
                    case 6: p = (const uint8_t *)&service->notify_param; len = sizeof(notify_param_t); break;
		            default: break;
                }
                if (param->read.is_long) {
                    int remaining_read = (len - param->read.offset);
                    rsp.attr_value.len = (remaining_read) > 22 ? 22: remaining_read;
                    memcpy(rsp.attr_value.value, p + param->read.offset, rsp.attr_value.len);
                }else{
                    rsp.attr_value.len = len;
                    if (len > 0 && len <= sizeof(rsp.attr_value.value)) memcpy(rsp.attr_value.value, p, len);
                }

        	    ESP_LOGI(GATTS_TAG, "app_id %d, i %d, code %x, is_long %s, len %d", param->reg.app_id, i, miner_get_char_code(USER_DATA_UUID_ID, i), param->read.is_long ? "true" : "false", rsp.attr_value.len);
                if(len){
                    ESP_LOG_BUFFER_HEX(GATTS_TAG, rsp.attr_value.value, rsp.attr_value.len);
                }
                esp_ble_gatts_send_response(gatts_if, param->read.conn_id, param->read.trans_id, ESP_GATT_OK, &rsp);
                return;
            }
        }
        esp_ble_gatts_send_response(gatts_if, param->read.conn_id, param->read.trans_id, ESP_GATT_NOT_FOUND, NULL);
        break; }
    case ESP_GATTS_WRITE_EVT:
        ESP_LOGI(GATTS_TAG, "Write event, conn_id %d, trans_id %d, handle %d, offset %d, need_rsp %s, is_prep %s, len %d",
                 param->write.conn_id, param->write.trans_id, param->write.handle, param->write.offset, param->write.need_rsp ? "true" : "false", param->write.is_prep ? "true" : "false", param->write.len);

        if(param->write.is_prep){

            if(!service){
                status = ESP_GATT_NO_RESOURCES;
            }
            else if (!service->s_ble_pair_on_connect && !is_bonded_peer()) {
                status = ESP_GATT_INSUF_AUTHORIZATION;
            }
            else if (param->write.offset > sizeof(service->write_buffer)) {
                status = ESP_GATT_INVALID_OFFSET;
            } else if ((param->write.offset + param->write.len) > sizeof(service->write_buffer)) {
                status = ESP_GATT_INVALID_ATTR_LEN;
            }
            // Allocate and configure the GATT response
            esp_gatt_rsp_t *gatt_rsp = (esp_gatt_rsp_t *)heap_caps_malloc(sizeof(esp_gatt_rsp_t), MALLOC_CAP_SPIRAM);
            if (gatt_rsp != NULL) {
                gatt_rsp->attr_value.len = param->write.len;
                gatt_rsp->attr_value.handle = param->write.handle;
                gatt_rsp->attr_value.offset = param->write.offset;
                gatt_rsp->attr_value.auth_req = ESP_GATT_AUTH_REQ_NONE;
                memcpy(gatt_rsp->attr_value.value, param->write.value, param->write.len);
                esp_err_t response_err = esp_ble_gatts_send_response(gatts_if, param->write.conn_id, param->write.trans_id, status, gatt_rsp);
                if (param->write.need_rsp) esp_ble_gatts_send_response(gatts_if, param->write.conn_id, param->write.trans_id, ESP_GATT_INSUF_AUTHORIZATION, NULL);
                if (response_err != ESP_OK) {
                    ESP_LOGE(GATTS_TAG, "Send response error");
                }
                heap_caps_free(gatt_rsp);
            } else {
                ESP_LOGE(GATTS_TAG, "%s, malloc failed, and no resource to send response", __func__);
                status = ESP_GATT_NO_RESOURCES;
            }

            if (status != ESP_GATT_OK) {
                break;
            }

            if(param->write.len + param->write.offset > sizeof(service->write_buffer)){
                ESP_LOGE(GATTS_TAG, "Write value too long, offset %d, len %d", param->write.offset, param->write.len);
            }else{
                ESP_LOGI(GATTS_TAG, "Prepared write, offset %d, len %d", param->write.offset, param->write.len);
                memcpy(service->write_buffer + param->write.offset, param->write.value, param->write.len);
                service->write_buffer_len = param->write.offset + param->write.len;
            }
            if(param->write.len == 0){
                ESP_LOGI(GATTS_TAG, "Write with zero length, offset %d", param->write.offset);
            }
            break;
        }

        if (param->write.handle == service->miner_ccc_handle_ud_notify && param->write.len == 2) {
            uint16_t v = param->write.value[1] << 8 | param->write.value[0];
            service->ccc_enabled[MINER_PROFILE_APP_ID] = (v & 0x0003) != 0;
            gl_profile_tab[MINER_PROFILE_APP_ID].conn_id = param->write.conn_id;
            if (param->write.need_rsp) {
                esp_ble_gatts_send_response(gatts_if, param->write.conn_id, param->write.trans_id, ESP_GATT_OK, NULL);
            }
            break;
        }

	    status = ESP_GATT_ERROR;

	    if(!service->s_ble_pair_on_connect){
            if (!is_bonded_peer()) {
                if (param->write.need_rsp) esp_ble_gatts_send_response(gatts_if, param->write.conn_id, param->write.trans_id, ESP_GATT_INSUF_AUTHORIZATION, NULL);
                return;
            }
	    }

        if (service->miner_char_handle_ud[5] == param->write.handle) {
            const uint8_t *src = param->write.value;
            uint16_t wlen = param->write.len;
        	ESP_LOGI(GATTS_TAG, "ud write len=%u, app_id %d, code %x", wlen, param->reg.app_id, miner_get_char_code(USER_DATA_UUID_ID, 5));
            ESP_LOG_BUFFER_HEX(GATTS_TAG, src, wlen);
		    status = do_data_command(src, wlen);
        }

	    if (param->write.need_rsp) {
	        esp_ble_gatts_send_response(gatts_if, param->write.conn_id, param->write.trans_id, status, NULL);
	    }
        break;
    case ESP_GATTS_EXEC_WRITE_EVT:
        if (!service->s_ble_pair_on_connect && !is_bonded_peer()) {
            status = ESP_GATT_INSUF_AUTHORIZATION;
        } else {
            status = do_data_command(service->write_buffer, service->write_buffer_len);
        }
        ESP_LOGI(GATTS_TAG, "EXEC Write event, conn_id %d, trans_id %d, handle %d, offset %d, need_rsp %s, is_prep %s, len %d",
                 param->write.conn_id, param->write.trans_id, param->write.handle, param->write.offset, param->write.need_rsp ? "true" : "false", param->write.is_prep ? "true" : "false", param->write.len);
        ESP_LOG_BUFFER_HEX(GATTS_TAG, service->write_buffer, service->write_buffer_len);
	    //if (param->write.need_rsp) 
        {
	        esp_ble_gatts_send_response(gatts_if, param->write.conn_id, param->write.trans_id, status, NULL);
	    }
        memset(service->write_buffer, 0, sizeof(service->write_buffer));
        service->write_buffer_len = 0;
        break;
    case ESP_GATTS_CONNECT_EVT:
        if(is_bonded_peer())
        {
            ESP_LOGI(GATTS_TAG, "Connected with bonded peer");
            BYTE2BIT_CONFIG_U64(service->notify_param.status, USER_STATUS_TYPE_BT_PAIRED, 1);
            BYTE2BIT_CONFIG_U64(service->notify_param.status, USER_STATUS_TYPE_BT_TRUST, 1);
        }else{
            ESP_LOGI(GATTS_TAG, "Connected without bonded peer");
            BYTE2BIT_CONFIG_U64(service->notify_param.status, USER_STATUS_TYPE_BT_PAIRED, 0);
            BYTE2BIT_CONFIG_U64(service->notify_param.status, USER_STATUS_TYPE_BT_TRUST, 0);
        }
        gl_profile_tab[MINER_PROFILE_APP_ID].conn_id = param->connect.conn_id;
        memcpy(service->s_remote_bda, param->connect.remote_bda, sizeof(esp_bd_addr_t));
        service->s_has_remote_bda = true;
        if(service->s_ble_pair_on_connect){
                esp_ble_set_encryption(param->connect.remote_bda, ESP_BLE_SEC_ENCRYPT);
        }
        break;
    case ESP_GATTS_DISCONNECT_EVT:
        service->ccc_enabled[MINER_PROFILE_APP_ID] = false;
        schedule_ble_reinit_if_needed();
        break;
    default:
        break;
    }
}

static void gatts_event_handler(esp_gatts_cb_event_t event, esp_gatt_if_t gatts_if, esp_ble_gatts_cb_param_t *param)
{
    if (event == ESP_GATTS_REG_EVT) {
        if (param->reg.status == ESP_GATT_OK) {
            gl_profile_tab[param->reg.app_id].gatts_if = gatts_if;

        } else {
            ESP_LOGI(GATTS_TAG, "Reg app failed, app_id %04x, status %d",
                    param->reg.app_id,
                    param->reg.status);
            return;
        }
    }

    //gatts_if registered complete, call cb handlers
    do {
        int idx;
        for (idx = 0; idx < PROFILE_NUM; idx++) {
            if (gatts_if == ESP_GATT_IF_NONE || /* ESP_GATT_IF_NONE, not specify a certain gatt_if, need to call every profile cb function */
                    gatts_if == gl_profile_tab[idx].gatts_if) {
                if (gl_profile_tab[idx].gatts_cb) {
                    gl_profile_tab[idx].gatts_cb(event, gatts_if, param);
                }
            }
        }
    } while(0);
}


static void heart_gatts_profile_event_handler(esp_gatts_cb_event_t event, esp_gatt_if_t gatts_if, esp_ble_gatts_cb_param_t *param)
{
    gatt_service_t *service = m_gatt_service;
    if(!service){
        return;
    }
    switch (event) {
    case ESP_GATTS_REG_EVT:
        ESP_LOGI(GATTS_TAG, "GATT server register, status %d, app_id %d", param->reg.status, param->reg.app_id);
        gl_profile_tab[HEART_PROFILE_APP_ID].service_id.is_primary = true;
        gl_profile_tab[HEART_PROFILE_APP_ID].service_id.id.inst_id = 0x00;
        gl_profile_tab[HEART_PROFILE_APP_ID].service_id.id.uuid.len = ESP_UUID_LEN_16;
        gl_profile_tab[HEART_PROFILE_APP_ID].service_id.id.uuid.uuid.uuid16 = 0x180D; // HEART_RATE_SVC_UUID
        // Configure ADV and SCAN_RSP so manufacturer data fits in ADV and name in SCAN_RSP
        service->adv_config_done = ADV_CONFIG_FLAG | SCAN_RSP_CONFIG_FLAG;
        esp_ble_gap_config_adv_data(&adv_data);
        esp_ble_gap_config_adv_data(&scan_rsp_data);
        esp_ble_gatts_create_service(gatts_if, &gl_profile_tab[HEART_PROFILE_APP_ID].service_id, 4);
        break;
    case ESP_GATTS_CREATE_EVT:
        ESP_LOGI(GATTS_TAG, "Service create, status %d, service_handle %d", param->create.status, param->create.service_handle);
        gl_profile_tab[HEART_PROFILE_APP_ID].service_handle = param->create.service_handle;
        gl_profile_tab[HEART_PROFILE_APP_ID].char_uuid.len = ESP_UUID_LEN_16;
        gl_profile_tab[HEART_PROFILE_APP_ID].char_uuid.uuid.uuid16 = 0x2A37; // HEART_RATE_CHAR_UUID
        esp_ble_gatts_start_service(gl_profile_tab[HEART_PROFILE_APP_ID].service_handle);
        service->heart_property = ESP_GATT_CHAR_PROP_BIT_READ | ESP_GATT_CHAR_PROP_BIT_INDICATE;
        esp_ble_gatts_add_char(gl_profile_tab[HEART_PROFILE_APP_ID].service_handle,
                               &gl_profile_tab[HEART_PROFILE_APP_ID].char_uuid,
                               ESP_GATT_PERM_READ,
                               service->heart_property,
                               &heart_rate_attr, NULL);
        break;
    case ESP_GATTS_ADD_CHAR_EVT:
        ESP_LOGI(GATTS_TAG, "Characteristic add, status %d, attr_handle %d, char_uuid %x",
                 param->add_char.status, param->add_char.attr_handle, param->add_char.char_uuid.uuid.uuid16);
        gl_profile_tab[HEART_PROFILE_APP_ID].char_handle = param->add_char.attr_handle;
        gl_profile_tab[HEART_PROFILE_APP_ID].descr_uuid.len = ESP_UUID_LEN_16;
        gl_profile_tab[HEART_PROFILE_APP_ID].descr_uuid.uuid.uuid16 = ESP_GATT_UUID_CHAR_CLIENT_CONFIG;
        esp_ble_gatts_add_char_descr(gl_profile_tab[HEART_PROFILE_APP_ID].service_handle,
                                     &gl_profile_tab[HEART_PROFILE_APP_ID].descr_uuid,
                                     ESP_GATT_PERM_READ | ESP_GATT_PERM_WRITE, NULL, NULL);
        break;
    case ESP_GATTS_ADD_CHAR_DESCR_EVT:
        ESP_LOGI(GATTS_TAG, "Descriptor add, status %d, attr_handle %u",
                 param->add_char_descr.status, param->add_char_descr.attr_handle);
        gl_profile_tab[HEART_PROFILE_APP_ID].descr_handle = param->add_char_descr.attr_handle;
        service->hrs_create_cmpl = true;
        break;
    case ESP_GATTS_READ_EVT: {
        esp_gatt_rsp_t rsp = {0};
        rsp.attr_value.handle = param->read.handle;
        rsp.attr_value.len = 2;
        memcpy(rsp.attr_value.value, heart_rate_val, 2);
        esp_ble_gatts_send_response(gatts_if, param->read.conn_id, param->read.trans_id, ESP_GATT_OK, &rsp);
        break; }
    case ESP_GATTS_WRITE_EVT: {
        if (gl_profile_tab[HEART_PROFILE_APP_ID].descr_handle == param->write.handle && param->write.len == 2) {
            uint16_t v = param->write.value[1] << 8 | param->write.value[0];
            service->indicate_enabled = (v == 0x0002);
            if (v == 0x0001 && (service->heart_property & ESP_GATT_CHAR_PROP_BIT_NOTIFY)) {
                uint8_t notify_data[4] = {0,1,2,3};
                esp_ble_gatts_send_indicate(gatts_if, param->write.conn_id,
                                            gl_profile_tab[HEART_PROFILE_APP_ID].char_handle,
                                            sizeof(notify_data), notify_data, false);
            } else if (v == 0x0002 && (service->heart_property & ESP_GATT_CHAR_PROP_BIT_INDICATE)) {
                uint8_t indicate_data[2] = {heart_rate_val[0], heart_rate_val[1]};
                esp_ble_gatts_send_indicate(gatts_if, param->write.conn_id,
                                            gl_profile_tab[HEART_PROFILE_APP_ID].char_handle,
                                            sizeof(indicate_data), indicate_data, true);
            }
        }
        if (param->write.need_rsp) {
            esp_ble_gatts_send_response(gatts_if, param->write.conn_id, param->write.trans_id, ESP_GATT_OK, NULL);
        }
        break; }
    case ESP_GATTS_SET_ATTR_VAL_EVT:
        //ESP_LOGI(GATTS_TAG, "Attribute value set, status %d", param->set_attr_val.status);
        if (service->indicate_enabled) {
            uint8_t indicate_data[2] = {heart_rate_val[0], heart_rate_val[1]};
            esp_ble_gatts_send_indicate(gatts_if, gl_profile_tab[HEART_PROFILE_APP_ID].conn_id,
                                        gl_profile_tab[HEART_PROFILE_APP_ID].char_handle,
                                        sizeof(indicate_data), indicate_data, true);
        }
        break;
    case ESP_GATTS_CONNECT_EVT:
        if(is_bonded_peer())
        {
            ESP_LOGI(GATTS_TAG, "Connected with bonded peer");
            BYTE2BIT_CONFIG_U64(service->notify_param.status, USER_STATUS_TYPE_BT_PAIRED, 1);
            BYTE2BIT_CONFIG_U64(service->notify_param.status, USER_STATUS_TYPE_BT_TRUST, 1);
        }else{
            ESP_LOGI(GATTS_TAG, "Connected without bonded peer");
            BYTE2BIT_CONFIG_U64(service->notify_param.status, USER_STATUS_TYPE_BT_PAIRED, 0);
            BYTE2BIT_CONFIG_U64(service->notify_param.status, USER_STATUS_TYPE_BT_TRUST, 0);
        }
        gl_profile_tab[HEART_PROFILE_APP_ID].conn_id = param->connect.conn_id;
        memcpy(service->s_remote_bda, param->connect.remote_bda, sizeof(esp_bd_addr_t));
        service->s_has_remote_bda = true;
	    if(service->s_ble_pair_on_connect){
        	esp_ble_set_encryption(param->connect.remote_bda, ESP_BLE_SEC_ENCRYPT);
	    }
        break;
    case ESP_GATTS_DISCONNECT_EVT:
        service->indicate_enabled = false;
        if (!schedule_ble_reinit_if_needed()) {
            esp_ble_gap_start_advertising(&adv_params);
        }
        break;
    default:
        break;
    }
}

void gatt_service_init(void *pvParameters, bool s_ble_pair)
{
    esp_err_t ret;

    ESP_ERROR_CHECK(esp_bt_controller_mem_release(ESP_BT_MODE_CLASSIC_BT));

    esp_bt_controller_config_t bt_cfg = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
    ret = esp_bt_controller_init(&bt_cfg);
    if (ret) {
        ESP_LOGE(GATTS_TAG, "%s initialize controller failed: %s", __func__, esp_err_to_name(ret));
        return;
    }

    ret = esp_bt_controller_enable(ESP_BT_MODE_BLE);
    if (ret) {
        ESP_LOGE(GATTS_TAG, "%s enable controller failed: %s", __func__, esp_err_to_name(ret));
        return;
    }

    ret = esp_bluedroid_init();
    if (ret) {
        ESP_LOGE(GATTS_TAG, "%s init bluetooth failed: %s", __func__, esp_err_to_name(ret));
        return;
    }

    ret = esp_bluedroid_enable();
    if (ret) {
        ESP_LOGE(GATTS_TAG, "%s enable bluetooth failed: %s", __func__, esp_err_to_name(ret));
        return;
    }

    if(m_gatt_service){
        free(m_gatt_service);
        m_gatt_service = NULL;
    }


    char *ssid = nvs_config_get_string(NVS_CONFIG_WIFI_SSID);
    char *pass = nvs_config_get_string(NVS_CONFIG_WIFI_PASS);
    char *duid = nvs_config_get_string(NVS_CONFIG_DUID);
    char *pn = nvs_config_get_string(NVS_CONFIG_PN);
    char *http_server_url = nvs_config_get_string(NVS_CONFIG_HTTP_SERVER_URL);
    char *secret_key = nvs_config_get_string(NVS_CONFIG_SECRET_KEY);
    char *devicemodel = nvs_config_get_string(NVS_CONFIG_DEVICE_MODEL);
    char appversion[32] = {0};
    char *boardversion = nvs_config_get_string(NVS_CONFIG_BOARD_VERSION);
    char *timezone = nvs_config_get_string(NVS_CONFIG_COMMON_TIMEZONE);
    app_version_get(appversion, sizeof(appversion));


    gatt_service_t *service = (gatt_service_t *)heap_caps_malloc(sizeof(gatt_service_t), MALLOC_CAP_SPIRAM);
    memset(service, 0, sizeof(gatt_service_t));
    service->global_STATE = (GlobalState *) pvParameters;
    service->s_ble_pair_on_connect = s_ble_pair;
    service->manu_data.company_id = 0x1A1A;
    service->manu_data.device_type = 0x02;
    service->manu_data.project_code = 0x04;
    service->manu_data.VersionType = 0x01;
    service->manu_data.ServiceType = 0;
    BYTE2BIT_CONFIG_U64(service->manu_data.ServiceType, SERVICE_STATUS_TYPE_BT_ADV, s_ble_pair ? 1 : 0);
    BYTE2BIT_CONFIG_U64(service->manu_data.ServiceType, SERVICE_STATUS_TYPE_HTTP_SERVER, 1);
    BYTE2BIT_CONFIG_U64(service->manu_data.ServiceType, SERVICE_STATUS_TYPE_BIND_REQUIRED, !nvs_config_get_bool(NVS_CONFIG_HTTP_SERVER_BIND_USER) ? 1 : 0);
    BYTE2BIT_CONFIG_U64(service->manu_data.ServiceType, SERVICE_STATUS_TYPE_HARDWARE_BLUETOOTHD, 1);
    BYTE2BIT_CONFIG_U64(service->manu_data.ServiceType, SERVICE_STATUS_TYPE_HARDWARE_WIRE_WAN, 0);
    BYTE2BIT_CONFIG_U64(service->manu_data.ServiceType, SERVICE_STATUS_TYPE_HARDWARE_WIRELESS, 1);
    BYTE2BIT_CONFIG_U64(service->manu_data.ServiceType, SERVICE_STATUS_TYPE_MAC_DEFAULT, 1);
    ESP_LOGI(GATTS_TAG, "ServiceType: 0x%02X", service->manu_data.ServiceType);
    ESP_LOGI(GATTS_TAG, "Reading default MAC address for Bluetooth advertisement...bind_user=%d", nvs_config_get_bool(NVS_CONFIG_HTTP_SERVER_BIND_USER) ? 1 : 0);

    ret = esp_efuse_mac_get_default(service->manu_data.mac);
    if(ESP_OK == ret){
        adv_data.p_manufacturer_data = (uint8_t *)&service->manu_data;
        adv_data.manufacturer_len = sizeof(manufacturerData_t);

        char m_device_name[32] = {0};
        snprintf(m_device_name, sizeof(m_device_name), DEVICE_NAME_PREFIX"-%s-%02X%02X",
             devicemodel, service->manu_data.mac[4], service->manu_data.mac[5]);
        ret = esp_ble_gap_set_device_name(m_device_name);
        if (ret) {
            ESP_LOGE(GATTS_TAG, "set device name failed, error code = %x", ret);
            return;
        }
        ESP_LOGI(GATTS_TAG, "m_device_name: %s", m_device_name);
    }

    snprintf((char *)service->ud_softap_url, sizeof(service->ud_softap_url), "WIFI:S:%s;T:nopass;H:false;;root", service->global_STATE->SYSTEM_MODULE.ap_ssid);
    if(pass && strlen(pass) > 0){
        snprintf((char *)service->ud_station_url, sizeof(service->ud_station_url), "WIFI:S:%s;T:WPA-PSK;P:%s;H:false;;root", ssid, request_guard_masked(pass));
    }
    else if(ssid && strlen(ssid) > 0){
        snprintf((char *)service->ud_station_url, sizeof(service->ud_station_url), "WIFI:S:%s;T:nopass;H:false;;root", ssid);
    }
    snprintf((char *)service->ud_http_server_url, sizeof(service->ud_http_server_url), "%s", http_server_url ? http_server_url : "NULL");

    copy_fixed_string((uint8_t *)service->user_param.duid, sizeof(service->user_param.duid), duid ? duid : "");
    if (timezone && timezone[0] != '\0') {
        parse_timezone_str(timezone, &service->user_param.timezone);
    } else {
        service->user_param.timezone = 0;
    }
    service->user_param.scheduled[0].on_hour = nvs_config_get_u16(NVS_CONFIG_COMMON_SCHEDULED_ON_HOUR);
    service->user_param.scheduled[0].on_min = nvs_config_get_u16(NVS_CONFIG_COMMON_SCHEDULED_ON_MIN);
    service->user_param.scheduled[0].on_sec = nvs_config_get_u16(NVS_CONFIG_COMMON_SCHEDULED_ON_SEC);
    service->user_param.scheduled[0].off_hour = nvs_config_get_u16(NVS_CONFIG_COMMON_SCHEDULED_OFF_HOUR);
    service->user_param.scheduled[0].off_min = nvs_config_get_u16(NVS_CONFIG_COMMON_SCHEDULED_OFF_MIN);
    service->user_param.scheduled[0].off_sec = nvs_config_get_u16(NVS_CONFIG_COMMON_SCHEDULED_OFF_SEC);

    service->user_param.scheduled[1].on_hour = nvs_config_get_u16(NVS_CONFIG_COMMON_SCHEDULED1_ON_HOUR);
    service->user_param.scheduled[1].on_min = nvs_config_get_u16(NVS_CONFIG_COMMON_SCHEDULED1_ON_MIN);
    service->user_param.scheduled[1].on_sec = nvs_config_get_u16(NVS_CONFIG_COMMON_SCHEDULED1_ON_SEC);
    service->user_param.scheduled[1].off_hour = nvs_config_get_u16(NVS_CONFIG_COMMON_SCHEDULED1_OFF_HOUR);
    service->user_param.scheduled[1].off_min = nvs_config_get_u16(NVS_CONFIG_COMMON_SCHEDULED1_OFF_MIN);
    service->user_param.scheduled[1].off_sec = nvs_config_get_u16(NVS_CONFIG_COMMON_SCHEDULED1_OFF_SEC);

    service->user_param.scheduled[2].on_hour = nvs_config_get_u16(NVS_CONFIG_COMMON_SCHEDULED2_ON_HOUR);
    service->user_param.scheduled[2].on_min = nvs_config_get_u16(NVS_CONFIG_COMMON_SCHEDULED2_ON_MIN);
    service->user_param.scheduled[2].on_sec = nvs_config_get_u16(NVS_CONFIG_COMMON_SCHEDULED2_ON_SEC);
    service->user_param.scheduled[2].off_hour = nvs_config_get_u16(NVS_CONFIG_COMMON_SCHEDULED2_OFF_HOUR);
    service->user_param.scheduled[2].off_min = nvs_config_get_u16(NVS_CONFIG_COMMON_SCHEDULED2_OFF_MIN);
    service->user_param.scheduled[2].off_sec = nvs_config_get_u16(NVS_CONFIG_COMMON_SCHEDULED2_OFF_SEC);

    service->user_param.scheduled[3].on_hour = nvs_config_get_u16(NVS_CONFIG_COMMON_SCHEDULED3_ON_HOUR);
    service->user_param.scheduled[3].on_min = nvs_config_get_u16(NVS_CONFIG_COMMON_SCHEDULED3_ON_MIN);
    service->user_param.scheduled[3].on_sec = nvs_config_get_u16(NVS_CONFIG_COMMON_SCHEDULED3_ON_SEC);
    service->user_param.scheduled[3].off_hour = nvs_config_get_u16(NVS_CONFIG_COMMON_SCHEDULED3_OFF_HOUR);
    service->user_param.scheduled[3].off_min = nvs_config_get_u16(NVS_CONFIG_COMMON_SCHEDULED3_OFF_MIN);
    service->user_param.scheduled[3].off_sec = nvs_config_get_u16(NVS_CONFIG_COMMON_SCHEDULED3_OFF_SEC);

    service->user_param.scheduled[4].on_hour = nvs_config_get_u16(NVS_CONFIG_COMMON_SCHEDULED4_ON_HOUR);
    service->user_param.scheduled[4].on_min = nvs_config_get_u16(NVS_CONFIG_COMMON_SCHEDULED4_ON_MIN);
    service->user_param.scheduled[4].on_sec = nvs_config_get_u16(NVS_CONFIG_COMMON_SCHEDULED4_ON_SEC);
    service->user_param.scheduled[4].off_hour = nvs_config_get_u16(NVS_CONFIG_COMMON_SCHEDULED4_OFF_HOUR);
    service->user_param.scheduled[4].off_min = nvs_config_get_u16(NVS_CONFIG_COMMON_SCHEDULED4_OFF_MIN);
    service->user_param.scheduled[4].off_sec = nvs_config_get_u16(NVS_CONFIG_COMMON_SCHEDULED4_OFF_SEC);

    service->user_param.scheduled[5].on_hour = nvs_config_get_u16(NVS_CONFIG_COMMON_SCHEDULED5_ON_HOUR);
    service->user_param.scheduled[5].on_min = nvs_config_get_u16(NVS_CONFIG_COMMON_SCHEDULED5_ON_MIN);
    service->user_param.scheduled[5].on_sec = nvs_config_get_u16(NVS_CONFIG_COMMON_SCHEDULED5_ON_SEC);
    service->user_param.scheduled[5].off_hour = nvs_config_get_u16(NVS_CONFIG_COMMON_SCHEDULED5_OFF_HOUR);
    service->user_param.scheduled[5].off_min = nvs_config_get_u16(NVS_CONFIG_COMMON_SCHEDULED5_OFF_MIN);
    service->user_param.scheduled[5].off_sec = nvs_config_get_u16(NVS_CONFIG_COMMON_SCHEDULED5_OFF_SEC);



    copy_fixed_string((uint8_t *)service->secret_param.duid, sizeof(service->secret_param.duid), duid ? duid : "");
    snprintf((char *)service->secret_param.secret_key, sizeof(service->secret_param.secret_key), "%s", secret_key ? secret_key : "NULL");

    snprintf((char *)service->dis_manufacturer_name, sizeof(service->dis_manufacturer_name), DEVICE_NAME_PREFIX"-%s", devicemodel ? devicemodel : "NULL");
    snprintf((char *)service->dis_model_numbel, sizeof(service->dis_model_numbel), DEVICE_NAME_PREFIX"-%s", devicemodel ? devicemodel : "NULL");
    service->dis_serial_number[0] = '\0';
    snprintf((char *)service->dis_firmware_revision, sizeof(service->dis_firmware_revision), "%s", appversion[0] ? appversion : "v0.0.0");
    snprintf((char *)service->ui_name, sizeof(service->ui_name), DEVICE_NAME_PREFIX);
    snprintf((char *)service->ui_model_numbel, sizeof(service->ui_model_numbel), DEVICE_NAME_PREFIX"-%s", devicemodel ? devicemodel : "NULL");
    snprintf((char *)service->ui_firmware_revision, sizeof(service->ui_firmware_revision), "%s", appversion[0] ? appversion : "v0.0.0");
    const char *hardware_revision = boardversion;
    if (boardversion && strcmp(boardversion, "601a") == 0 && device_config_is_hw_version_v5()) {
        hardware_revision = "602a";
    }
    snprintf((char *)service->ui_hardware_revision, sizeof(service->ui_hardware_revision), "%s", hardware_revision ? hardware_revision : "v0.0.0");
    snprintf((char *)service->ui_software_revision, sizeof(service->ui_software_revision), "%s", appversion[0] ? appversion : "v0.0.0");
    snprintf((char *)service->ui_manufacture_name, sizeof(service->ui_manufacture_name), DEVICE_NAME_PREFIX"-%s", devicemodel ? devicemodel : "NULL");
    snprintf((char *)service->ui_product_name, sizeof(service->ui_product_name), devicemodel ? devicemodel : "NULL");
    service->ui_product_id[0] = '\0';
    copy_fixed_string(service->ui_duid, sizeof(service->ui_duid), duid ? duid : "");
    snprintf((char *)service->ui_build_time, sizeof(service->ui_build_time), "%s %s", __DATE__, __TIME__);

    BYTE2BIT_CONFIG_U64(service->notify_param.status, USER_STATUS_TYPE_WAN, 0);
    BYTE2BIT_CONFIG_U64(service->notify_param.status, USER_STATUS_TYPE_LAN, 0);
    BYTE2BIT_CONFIG_U64(service->notify_param.status, USER_STATUS_TYPE_WIRELESS_STATION, service->global_STATE->SYSTEM_MODULE.is_connected ? 1 : 0);
    BYTE2BIT_CONFIG_U64(service->notify_param.status, USER_STATUS_TYPE_WIRELESS_SOFTAP, service->global_STATE->SYSTEM_MODULE.ap_enabled ? 1 : 0);
    BYTE2BIT_CONFIG_U64(service->notify_param.status, USER_STATUS_TYPE_BT, 1);
    BYTE2BIT_CONFIG_U64(service->notify_param.status, USER_STATUS_TYPE_BT_ADV, s_ble_pair ? 1 : 0);
    BYTE2BIT_CONFIG_U64(service->notify_param.status, USER_STATUS_TYPE_APP, 1);
    BYTE2BIT_CONFIG_U64(service->notify_param.status, USER_STATUS_TYPE_MQTT, 0);
    BYTE2BIT_CONFIG_U64(service->notify_param.status, USER_STATUS_TYPE_HTTP_SERVER, 0);
    BYTE2BIT_CONFIG_U64(service->notify_param.status, USER_STATUS_TYPE_HTTP_SERVER_REGISTER, nvs_config_get_bool(NVS_CONFIG_HTTP_SERVER_REGISTER) ? 1 : 0);
    BYTE2BIT_CONFIG_U64(service->notify_param.status, USER_STATUS_TYPE_BT_PAIRED, 0);
    BYTE2BIT_CONFIG_U64(service->notify_param.status, USER_STATUS_TYPE_BT_TRUST, 0);
    BYTE2BIT_CONFIG_U64(service->notify_param.status, USER_STATUS_TYPE_BIND_REQUIRED, !nvs_config_get_bool(NVS_CONFIG_HTTP_SERVER_BIND_USER) ? 1 : 0);

    BYTE2BIT_CONFIG_U64(service->notify_param.status, USER_STATUS_TYPE_HARDWARE_BLUETOOTHD, 1);
    BYTE2BIT_CONFIG_U64(service->notify_param.status, USER_STATUS_TYPE_HARDWARE_WIRE_WAN, 0);
    BYTE2BIT_CONFIG_U64(service->notify_param.status, USER_STATUS_TYPE_HARDWARE_WIRE_LAN, 0);
    BYTE2BIT_CONFIG_U64(service->notify_param.status, USER_STATUS_TYPE_HARDWARE_WIRELESS, 1);
    BYTE2BIT_CONFIG_U64(service->notify_param.status, USER_STATUS_TYPE_UPGRADE, service->global_STATE->SYSTEM_MODULE.is_firmware_update ? 1 : 0);

    if(ssid) free(ssid);
    if(pass) free(pass);
    if(duid) free(duid);
    if(pn) free(pn);
    if(http_server_url) free(http_server_url);
    if(secret_key) free(secret_key);
    if(devicemodel) free(devicemodel);
    if(boardversion) free(boardversion);
    if(timezone) free(timezone);
    ssid = NULL;
    pass = NULL;
    pn = NULL;
    http_server_url = NULL;
    secret_key = NULL;
    devicemodel = NULL;
    boardversion = NULL;

    m_gatt_service = service;
    

    ret = esp_ble_gap_register_callback(gap_event_handler);
    if (ret) {
        ESP_LOGE(GATTS_TAG, "gap register error, error code = %x", ret);
        return;
    }

    ret = esp_ble_gatts_register_callback(gatts_event_handler);
    if (ret) {
        ESP_LOGE(GATTS_TAG, "gatts register error, error code = %x", ret);
        return;
    }
    // Initialize GAP security parameters for pairing/bonding
    ble_security_init();

    for (uint16_t i = 0; i < PROFILE_NUM; i++) {
        ret = esp_ble_gatts_app_register(i);
        if (ret) {
            ESP_LOGE(GATTS_TAG, "app register error, app_id=%u, error code = %x", i, ret);
        }
    }

    ret = esp_ble_gatt_set_local_mtu(517);
    if (ret) {
        ESP_LOGE(GATTS_TAG, "set local  MTU failed, error code = %x", ret);
    }

    /* BLE GATT stacks: allocate >= 8KB (in PSRAM) */
    xTaskCreateWithCaps(heart_rate_task, "Heart Rate", 8 * 1024, NULL, 5, NULL, MALLOC_CAP_SPIRAM);
    xTaskCreateWithCaps(user_notify_task, "User Notify", 8 * 1024, NULL, 5, NULL, MALLOC_CAP_SPIRAM);

    show_bonded_devices();
    //remove_all_bonded_devices();
}

void gatt_service_deinit(void)
{
    // best-effort stop advertising and disable BT
    esp_ble_gap_stop_advertising();
    esp_bluedroid_disable();
    esp_bluedroid_deinit();
    esp_bt_controller_disable();
    esp_bt_controller_deinit();
}
