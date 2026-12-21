#include <pthread.h>
#include <fcntl.h>
#include <ctype.h>
#include <string.h>
#include <limits.h>
#include <math.h>
#include <sys/param.h>
#include <sys/stat.h>
#include <esp_heap_caps.h>

#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "esp_chip_info.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_spiffs.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "esp_vfs.h"

#include "dns_server.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_ota_ops.h"
#include "esp_wifi.h"
#include "lwip/err.h"
#include "lwip/inet.h"
#include "lwip/lwip_napt.h"
#include "lwip/netdb.h"
#include "lwip/sockets.h"
#include "lwip/sys.h"

#include "cJSON.h"
#include "app_version.h"
#include "global_state.h"
#include "http_client/http_client.h"
#include "mqtt/mqtt_client.h"
#include "nvs_config.h"
#include "vcore.h"
#include "power.h"
#include "connect.h"
#include "asic.h"
#include "TPS546.h"
#include "statistics_task.h"
#include "theme_api.h"  // Add theme API include
#include "axe-os/api/system/asic_settings.h"
#include "display.h"
#include "http_server.h"
#include "screen.h"
#include "system.h"
#include "runtime_error.h"
#include "websocket.h"
#include "self_test/errcode.h"
#include "factory/factory_settings.h"
#include "factory/final_test_service.h"
#include "sn_efuse.h"
#include "upgrade/upgrade_config.h"
#include "upgrade/upgrade_manager.h"

static const char * TAG = "http_server";
static const char * CORS_TAG = "CORS";

static char axeOSVersion[64];

static const char * STATS_LABEL_HASHRATE = "hashrate";
static const char * STATS_LABEL_HASHRATE_1m = "hashrate_1m";
static const char * STATS_LABEL_HASHRATE_10m = "hashrate_10m";
static const char * STATS_LABEL_HASHRATE_1h = "hashrate_1h";
static const char * STATS_LABEL_ERROR_PERCENTAGE = "errorPercentage";
static const char * STATS_LABEL_ERROR_PERCENTAGE_AVG = "errorPercentageAvg";
static const char * STATS_LABEL_ERROR_PERCENTAGE_1m = "errorPercentage1m";
static const char * STATS_LABEL_ERROR_PERCENTAGE_10m = "errorPercentage10m";
static const char * STATS_LABEL_ASIC_TEMP = "asicTemp";
static const char * STATS_LABEL_VR_TEMP = "vrTemp";
static const char * STATS_LABEL_ASIC_VOLTAGE = "asicVoltage";
static const char * STATS_LABEL_VOLTAGE = "voltage";
static const char * STATS_LABEL_POWER = "power";
static const char * STATS_LABEL_CURRENT = "current";
static const char * STATS_LABEL_FAN_SPEED = "fanSpeed";
static const char * STATS_LABEL_FAN_RPM = "fanRpm";
static const char * STATS_LABEL_FAN2_RPM = "fan2Rpm";
static const char * STATS_LABEL_WIFI_RSSI = "wifiRssi";
static const char * STATS_LABEL_FREE_HEAP = "freeHeap";
static const char * STATS_LABEL_RESPONSE_TIME = "responseTime";

static const char * STATS_LABEL_TIMESTAMP = "timestamp";

static int system_info_prebuffer_len = 256;
static int system_binding_prebuffer_len = 64;
static int system_statistics_prebuffer_len = 256;
static int system_wifi_scan_prebuffer_len = 256;
static int api_common_prebuffer_len = 256;

typedef enum
{
    SRC_HASHRATE,
    SRC_HASHRATE_1m,
    SRC_HASHRATE_10m,
    SRC_HASHRATE_1h,
    SRC_ERROR_PERCENTAGE,
    SRC_ERROR_PERCENTAGE_AVG,
    SRC_ERROR_PERCENTAGE_1m,
    SRC_ERROR_PERCENTAGE_10m,
    SRC_ASIC_TEMP,
    SRC_VR_TEMP,
    SRC_ASIC_VOLTAGE,
    SRC_VOLTAGE,
    SRC_POWER,
    SRC_CURRENT,
    SRC_FAN_SPEED,
    SRC_FAN_RPM,
    SRC_FAN2_RPM,
    SRC_WIFI_RSSI,
    SRC_FREE_HEAP,
    SRC_RESPONSE_TIME,
    SRC_NONE // last
} DataSource;

DataSource strToDataSource(const char * sourceStr)
{
    if (NULL != sourceStr) {
        if (strcmp(sourceStr, STATS_LABEL_HASHRATE) == 0)     return SRC_HASHRATE;
        if (strcmp(sourceStr, STATS_LABEL_HASHRATE_1m) == 0)  return SRC_HASHRATE_1m;
        if (strcmp(sourceStr, STATS_LABEL_HASHRATE_10m) == 0) return SRC_HASHRATE_10m;
        if (strcmp(sourceStr, STATS_LABEL_HASHRATE_1h) == 0)  return SRC_HASHRATE_1h;
        if (strcmp(sourceStr, STATS_LABEL_ERROR_PERCENTAGE) == 0)  return SRC_ERROR_PERCENTAGE;
        if (strcmp(sourceStr, STATS_LABEL_ERROR_PERCENTAGE_AVG) == 0)  return SRC_ERROR_PERCENTAGE_AVG;
        if (strcmp(sourceStr, STATS_LABEL_ERROR_PERCENTAGE_1m) == 0)  return SRC_ERROR_PERCENTAGE_1m;
        if (strcmp(sourceStr, STATS_LABEL_ERROR_PERCENTAGE_10m) == 0)  return SRC_ERROR_PERCENTAGE_10m;
        if (strcmp(sourceStr, STATS_LABEL_VOLTAGE) == 0)      return SRC_VOLTAGE;
        if (strcmp(sourceStr, STATS_LABEL_POWER) == 0)        return SRC_POWER;
        if (strcmp(sourceStr, STATS_LABEL_CURRENT) == 0)      return SRC_CURRENT;
        if (strcmp(sourceStr, STATS_LABEL_ASIC_TEMP) == 0)    return SRC_ASIC_TEMP;
        if (strcmp(sourceStr, STATS_LABEL_VR_TEMP) == 0)      return SRC_VR_TEMP;
        if (strcmp(sourceStr, STATS_LABEL_ASIC_VOLTAGE) == 0) return SRC_ASIC_VOLTAGE;
        if (strcmp(sourceStr, STATS_LABEL_FAN_SPEED) == 0)    return SRC_FAN_SPEED;
        if (strcmp(sourceStr, STATS_LABEL_FAN_RPM) == 0)      return SRC_FAN_RPM;
        if (strcmp(sourceStr, STATS_LABEL_FAN2_RPM) == 0)     return SRC_FAN2_RPM;
        if (strcmp(sourceStr, STATS_LABEL_WIFI_RSSI) == 0)    return SRC_WIFI_RSSI;
        if (strcmp(sourceStr, STATS_LABEL_FREE_HEAP) == 0)    return SRC_FREE_HEAP;
        if (strcmp(sourceStr, STATS_LABEL_RESPONSE_TIME) == 0) return SRC_RESPONSE_TIME;
    }
    return SRC_NONE;
}

static GlobalState * GLOBAL_STATE;
static httpd_handle_t server = NULL;

void http_server_stop_for_upgrade(void)
{
    if (server) {
        ESP_LOGI(TAG, "Stopping HTTP server for upgrade");
        httpd_stop(server);
        server = NULL;
    }
}

esp_err_t HTTP_send_json(httpd_req_t * req, const cJSON * item, int * prebuffer_len)
{
    const char * response = cJSON_PrintUnformatted(item);
    if (!response) {
        ESP_LOGE(TAG, "Failed to serialize JSON response");
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Failed to serialize JSON");
    }
    int len = strlen(response);
    esp_err_t res = httpd_resp_send(req, response, len);
    if (len > *prebuffer_len) *prebuffer_len = len * 1.2;
    free((void *)response);
    return res;
}

static const double FACTOR = 10000.0;

static void http_upgrade_report(const char *status, int errcode, uint64_t current_bytes, uint64_t total_bytes, int progress)
{
    SystemModule *module = &GLOBAL_STATE->SYSTEM_MODULE;

    if (status && status[0] != '\0') {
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

static esp_err_t http_upgrade_send_err_and_restart(httpd_req_t *req, httpd_err_code_t error, const char *message)
{
    esp_err_t ret = httpd_resp_send_err(req, error, message);
    ESP_LOGW(TAG, "Restarting after failed web upgrade: %s", message);
    SYSTEM_restart(GLOBAL_STATE);
    return ret;
}

cJSON* cJSON_AddFloatToObject(cJSON * const object, const char * const name, const float number) {
    double d_value = round((double)number * FACTOR) / FACTOR;
    return cJSON_AddNumberToObject(object, name, d_value);
}

cJSON* cJSON_CreateFloat(float number) {
    double d_value = round((double)number * FACTOR) / FACTOR;
    return cJSON_CreateNumber(d_value);
}

static cJSON *runtime_error_create_payload_item(const runtime_error_item_t *runtime_error)
{
    if (!runtime_error) {
        return NULL;
    }

    cJSON *item = cJSON_CreateObject();
    if (!item) {
        return NULL;
    }

    cJSON *time_node = cJSON_CreateString(runtime_error->first_seen);
    cJSON *reason_node = cJSON_CreateString(runtime_error->reason);
    if (!time_node || !reason_node) {
        if (time_node) {
            cJSON_Delete(time_node);
        }
        if (reason_node) {
            cJSON_Delete(reason_node);
        }
        cJSON_Delete(item);
        return NULL;
    }

    if (!cJSON_AddItemToObject(item, runtime_error->code, time_node)) {
        cJSON_Delete(time_node);
        cJSON_Delete(reason_node);
        cJSON_Delete(item);
        return NULL;
    }
    if (!cJSON_AddItemToObject(item, "reason", reason_node)) {
        cJSON_Delete(reason_node);
        cJSON_Delete(item);
        return NULL;
    }

    return item;
}

/* Handler for WiFi scan endpoint */
static esp_err_t GET_wifi_scan(httpd_req_t *req)
{
    httpd_resp_set_type(req, "application/json");
    
    // Give some time for the connected flag to take effect
    vTaskDelay(100 / portTICK_PERIOD_MS);
    
    wifi_ap_record_simple_t ap_records[20];
    uint16_t ap_count = 0;

    esp_err_t err = wifi_scan(ap_records, &ap_count);
    if (err != ESP_OK) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "WiFi scan failed");
        return ESP_OK;
    }

    cJSON *root = cJSON_CreateObject();
    cJSON *networks = cJSON_CreateArray();

    for (int i = 0; i < ap_count; i++) {
        cJSON *network = cJSON_CreateObject();
        cJSON_AddStringToObject(network, "ssid", (char *)ap_records[i].ssid);
        cJSON_AddNumberToObject(network, "rssi", ap_records[i].rssi);
        cJSON_AddNumberToObject(network, "authmode", ap_records[i].authmode);
        cJSON_AddItemToArray(networks, network);
    }

    cJSON_AddItemToObject(root, "networks", networks);

    esp_err_t res = HTTP_send_json(req, root, &system_wifi_scan_prebuffer_len);

    cJSON_Delete(root);

    return res;
}


#define REST_CHECK(a, str, goto_tag, ...)                                                                                          \
    do {                                                                                                                           \
        if (!(a)) {                                                                                                                \
            ESP_LOGE(TAG, "%s(%d): " str, __FUNCTION__, __LINE__, ##__VA_ARGS__);                                                  \
            goto goto_tag;                                                                                                         \
        }                                                                                                                          \
    } while (0)

#define FILE_PATH_MAX (ESP_VFS_PATH_MAX + 128)
#define SCRATCH_BUFSIZE (10240)
#define MESSAGE_QUEUE_SIZE (128)

typedef struct rest_server_context
{
    char base_path[ESP_VFS_PATH_MAX + 1];
    char scratch[SCRATCH_BUFSIZE];
} rest_server_context_t;

#define CHECK_FILE_EXTENSION(filename, ext) (strcasecmp(&filename[strlen(filename) - strlen(ext)], ext) == 0)

static esp_err_t ip_in_private_range(uint32_t address) {
    uint32_t ip_address = ntohl(address);

    // 10.0.0.0 - 10.255.255.255 (Class A)
    if ((ip_address >= 0x0A000000) && (ip_address <= 0x0AFFFFFF)) {
        return ESP_OK;
    }

    // 172.16.0.0 - 172.31.255.255 (Class B)
    if ((ip_address >= 0xAC100000) && (ip_address <= 0xAC1FFFFF)) {
        return ESP_OK;
    }

    // 192.168.0.0 - 192.168.255.255 (Class C)
    if ((ip_address >= 0xC0A80000) && (ip_address <= 0xC0A8FFFF)) {
        return ESP_OK;
    }

    return ESP_FAIL;
}

static uint32_t extract_origin_ip_addr(char *origin)
{
    char ip_str[16];
    uint32_t origin_ip_addr = 0;

    // Find the start of the IP address in the Origin header
    const char *prefix = "http://";
    char *ip_start = strstr(origin, prefix);
    if (ip_start) {
        ip_start += strlen(prefix); // Move past "http://"

        // Extract the IP address portion (up to the next '/')
        char *ip_end = strchr(ip_start, '/');
        size_t ip_len = ip_end ? (size_t)(ip_end - ip_start) : strlen(ip_start);
        if (ip_len < sizeof(ip_str)) {
            strncpy(ip_str, ip_start, ip_len);
            ip_str[ip_len] = '\0'; // Null-terminate the string

            // Convert the IP address string to uint32_t
            origin_ip_addr = inet_addr(ip_str);
            if (origin_ip_addr == INADDR_NONE) {
                ESP_LOGW(CORS_TAG, "Invalid IP address: %s", ip_str);
            } else {
                ESP_LOGD(CORS_TAG, "Extracted IP address %lu", origin_ip_addr);
            }
        } else {
            ESP_LOGW(CORS_TAG, "IP address string is too long: %s", ip_start);
        }
    }

    return origin_ip_addr;
}

esp_err_t is_network_allowed(httpd_req_t * req)
{
    if (GLOBAL_STATE->SYSTEM_MODULE.ap_enabled == true) {
        ESP_LOGI(CORS_TAG, "Device in AP mode. Allowing CORS.");
        return ESP_OK;
    }

    int sockfd = httpd_req_to_sockfd(req);
    char ipstr[INET6_ADDRSTRLEN];
    struct sockaddr_in6 addr;   // esp_http_server uses IPv6 addressing
    socklen_t addr_size = sizeof(addr);

    if (getpeername(sockfd, (struct sockaddr *)&addr, &addr_size) < 0) {
        ESP_LOGE(CORS_TAG, "Error getting client IP");
        return ESP_FAIL;
    }

    uint32_t request_ip_addr = addr.sin6_addr.un.u32_addr[3];

    // // Convert to IPv6 string
    // inet_ntop(AF_INET, &addr.sin6_addr, ipstr, sizeof(ipstr));

    // Convert to IPv4 string
    inet_ntop(AF_INET, &request_ip_addr, ipstr, sizeof(ipstr));

    // Attempt to get the Origin header.
    char origin[128];
    uint32_t origin_ip_addr;
    if (httpd_req_get_hdr_value_str(req, "Origin", origin, sizeof(origin)) == ESP_OK) {
        ESP_LOGD(CORS_TAG, "Origin header: %s", origin);
        origin_ip_addr = extract_origin_ip_addr(origin);
    } else {
        ESP_LOGD(CORS_TAG, "No origin header found.");
        origin_ip_addr = request_ip_addr;
    }

    if (ip_in_private_range(origin_ip_addr) == ESP_OK && ip_in_private_range(request_ip_addr) == ESP_OK) {
        return ESP_OK;
    }

    ESP_LOGI(CORS_TAG, "Client is NOT in the private ip ranges or same range as server.");
    return ESP_FAIL;
}

static void readAxeOSVersion(void) {
    FILE* f = fopen("/version.txt", "r");
    if (f != NULL) {
        size_t n = fread(axeOSVersion, 1, sizeof(axeOSVersion) - 1, f);
        axeOSVersion[n] = '\0';
        while (n > 0 && isspace((unsigned char)axeOSVersion[n - 1])) {
            axeOSVersion[--n] = '\0';
        }
        if (n == sizeof(axeOSVersion) - 1) {
            ESP_LOGW(TAG, "AxeOS version may be truncated (buffer=%d)", sizeof(axeOSVersion));
        }
        fclose(f);

        ESP_LOGI(TAG, "AxeOS version: %s", axeOSVersion);

        if (strcmp(axeOSVersion, esp_app_get_description()->version) != 0) {
            ESP_LOGE(TAG, "Firmware (%s) and AxeOS (%s) versions do not match. Please make sure to update both www.bin and esp-miner.bin.", esp_app_get_description()->version, axeOSVersion);
        }
    } else {
        strcpy(axeOSVersion, "unknown");
        ESP_LOGE(TAG, "Failed to open AxeOS version.txt");
    }
}

esp_err_t init_fs(void)
{
    esp_vfs_spiffs_conf_t conf = {.base_path = "", .partition_label = NULL, .max_files = 5, .format_if_mount_failed = false};
    esp_err_t ret = esp_vfs_spiffs_register(&conf);

    if (ret != ESP_OK) {
        if (ret == ESP_FAIL) {
            ESP_LOGE(TAG, "Failed to mount or format filesystem");
        } else if (ret == ESP_ERR_NOT_FOUND) {
            ESP_LOGE(TAG, "Failed to find SPIFFS partition");
        } else {
            ESP_LOGE(TAG, "Failed to initialize SPIFFS (%s)", esp_err_to_name(ret));
        }
        return ESP_FAIL;
    }

    size_t total = 0, used = 0;
    ret = esp_spiffs_info(NULL, &total, &used);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to get SPIFFS partition information (%s)", esp_err_to_name(ret));
    } else {
        ESP_LOGI(TAG, "Partition size: total: %d, used: %d", total, used);
    }

    readAxeOSVersion();

    return ESP_OK;
}

/* Function for stopping the webserver */
void stop_webserver(httpd_handle_t server)
{
    if (server) {
        /* Stop the httpd server */
        httpd_stop(server);
    }
}

/* Set HTTP response content type according to file extension */
static esp_err_t set_content_type_from_file(httpd_req_t * req, const char * filepath)
{
    const char * type = "text/plain";
    if (CHECK_FILE_EXTENSION(filepath, ".html")) {
        type = "text/html";
    } else if (CHECK_FILE_EXTENSION(filepath, ".js")) {
        type = "application/javascript";
    } else if (CHECK_FILE_EXTENSION(filepath, ".css")) {
        type = "text/css";
    } else if (CHECK_FILE_EXTENSION(filepath, ".png")) {
        type = "image/png";
    } else if (CHECK_FILE_EXTENSION(filepath, ".ico")) {
        type = "image/x-icon";
    } else if (CHECK_FILE_EXTENSION(filepath, ".svg")) {
        type = "image/svg+xml";
    } else if (CHECK_FILE_EXTENSION(filepath, ".pdf")) {
        type = "application/pdf";
    } else if (CHECK_FILE_EXTENSION(filepath, ".woff2")) {
        type = "font/woff2";
    }
    return httpd_resp_set_type(req, type);
}

esp_err_t set_cors_headers(httpd_req_t * req)
{
    esp_err_t err;

    err = httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    if (err != ESP_OK) {
        return ESP_FAIL;
    }

    err = httpd_resp_set_hdr(req, "Access-Control-Allow-Methods", "GET, POST, PUT, PATCH, DELETE, OPTIONS");
    if (err != ESP_OK) {
        return ESP_FAIL;
    }

    err = httpd_resp_set_hdr(req, "Access-Control-Allow-Headers", "Content-Type");
    if (err != ESP_OK) {
        return ESP_FAIL;
    }

    return ESP_OK;
}

/* Recovery handler */
static esp_err_t rest_recovery_handler(httpd_req_t * req)
{
    if (is_network_allowed(req) != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_401_UNAUTHORIZED, "Unauthorized");
    }

    extern const unsigned char recovery_page_start[] asm("_binary_recovery_page_html_start");
    extern const unsigned char recovery_page_end[] asm("_binary_recovery_page_html_end");
    const size_t recovery_page_size = (recovery_page_end - recovery_page_start);
    httpd_resp_send_chunk(req, (const char*)recovery_page_start, recovery_page_size);
    httpd_resp_send_chunk(req, NULL, 0);
    return ESP_OK;
}

/* Send a 404 as JSON for unhandled api routes */
static esp_err_t rest_api_common_handler(httpd_req_t * req)
{
    if (is_network_allowed(req) != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_401_UNAUTHORIZED, "Unauthorized");
    }

    httpd_resp_set_status(req, "404 Not Found");

    httpd_resp_set_type(req, "application/json");

    // Set CORS headers
    if (set_cors_headers(req) != ESP_OK) {
        httpd_resp_send_500(req);
        return ESP_OK;
    }

    cJSON * root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "error", "unknown route");

    esp_err_t res = HTTP_send_json(req, root, &api_common_prebuffer_len);

    cJSON_Delete(root);

    return res;
}

static bool file_exists(const char *path) {
    struct stat buffer;
    return (stat(path, &buffer) == 0);
}

/* Send HTTP response with the contents of the requested file */
static esp_err_t rest_common_get_handler(httpd_req_t * req)
{
    char filepath[FILE_PATH_MAX];
    char gz_file[FILE_PATH_MAX];
    uint8_t filePathLength = sizeof(filepath);

    rest_server_context_t * rest_context = (rest_server_context_t *) req->user_ctx;
    strlcpy(filepath, rest_context->base_path, filePathLength);
    if (req->uri[strlen(req->uri) - 1] == '/') {
        strlcat(filepath, "/index.html", filePathLength);
    } else {
        strlcat(filepath, req->uri, filePathLength);
    }
    set_content_type_from_file(req, filepath);

    strlcpy(gz_file, filepath, filePathLength);
    strlcat(gz_file, ".gz", filePathLength);

    bool serve_gz = file_exists(gz_file);
    const char *file_to_open = serve_gz ? gz_file : filepath;

    int fd = open(file_to_open, O_RDONLY, 0);
    if (fd == -1) {
        // Set status
        httpd_resp_set_status(req, "302 Temporary Redirect");
        // Redirect to the "/" root directory
        httpd_resp_set_hdr(req, "Location", "/");
        // iOS requires content in the response to detect a captive portal, simply redirecting is not sufficient.
        httpd_resp_send(req, "Redirect to the captive portal", HTTPD_RESP_USE_STRLEN);

        ESP_LOGI(TAG, "Redirecting to root");
        return ESP_OK;
    }
    if (req->uri[strlen(req->uri) - 1] != '/') {
        httpd_resp_set_hdr(req, "Cache-Control", "max-age=2592000");
    }

    if (serve_gz) {
        httpd_resp_set_hdr(req, "Content-Encoding", "gzip");
    }

    char *chunk = (char *)heap_caps_malloc(SCRATCH_BUFSIZE, MALLOC_CAP_SPIRAM);
    if (!chunk) {
        close(fd);
        ESP_LOGE(TAG, "Failed to allocate file send buffer");
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Failed to allocate response buffer");
        return ESP_OK;
    }
    ssize_t read_bytes;
    do {
        /* Read file in chunks into the scratch buffer */
        read_bytes = read(fd, chunk, SCRATCH_BUFSIZE);
        if (read_bytes == -1) {
            close(fd);
            free(chunk);
            ESP_LOGE(TAG, "Failed to read file : %s", file_to_open);
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Failed to read file");
            return ESP_OK;
        } else if (read_bytes > 0) {
            /* Send the buffer contents as HTTP response chunk */
            if (httpd_resp_send_chunk(req, chunk, read_bytes) != ESP_OK) {
                close(fd);
                free(chunk);
                ESP_LOGE(TAG, "File sending failed!");
                /* Abort sending file */
                httpd_resp_sendstr_chunk(req, NULL);
                /* Respond with 500 Internal Server Error */
                httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Failed to send file");
                return ESP_OK;
            }
        }
    } while (read_bytes > 0);
    /* Close file after sending complete */
    close(fd);
    free(chunk);
    ESP_LOGI(TAG, "File sending complete");
    /* Respond with an empty chunk to signal HTTP response completion */
    httpd_resp_send_chunk(req, NULL, 0);
    return ESP_OK;
}

static esp_err_t handle_options_request(httpd_req_t * req)
{
    if (is_network_allowed(req) != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_401_UNAUTHORIZED, "Unauthorized");
    }

    // Set CORS headers for OPTIONS request
    if (set_cors_headers(req) != ESP_OK) {
        httpd_resp_send_500(req);
        return ESP_OK;
    }

    // Send a blank response for OPTIONS request
    httpd_resp_send(req, NULL, 0);

    return ESP_OK;
}

bool check_settings_and_update(const cJSON * const root)
{
    bool result = true;

    for (NvsConfigKey key = 0; key < NVS_CONFIG_COUNT; key++) {
        Settings *setting = nvs_config_get_settings(key);
        if (!setting->rest_name) continue;

        cJSON * item = cJSON_GetObjectItem(root, setting->rest_name);
        if (!item) continue;

        switch (setting->type) {
            case TYPE_STR: {
                if (!cJSON_IsString(item)) {
                    ESP_LOGW(TAG, "Invalid type for '%s', expected string", setting->rest_name);                            
                    result = false;
                } else {
                    const size_t str_value_len = strlen(item->valuestring);
                    if ((str_value_len < setting->min) || (str_value_len > setting->max)) {
                        ESP_LOGW(TAG, "Value '%s' for '%s' is out of length (%d-%d)", item->valuestring, setting->rest_name, setting->min, setting->max);
                        result = false;
                    }
                }
                break;
            }
            case TYPE_U16:
            case TYPE_I32: {
                if (!cJSON_IsNumber(item)) {
                    ESP_LOGW(TAG, "Invalid type for '%s', expected number", setting->rest_name);                            
                    result = false;
                } else if ((item->valueint < setting->min) || (item->valueint > setting->max)) {
                    ESP_LOGW(TAG, "Value '%d' for '%s' is out of range", item->valueint, setting->rest_name);
                    result = false;
                }
                break;
            }
            case TYPE_U64: {
                if (!cJSON_IsNumber(item)) {
                    ESP_LOGW(TAG, "Invalid type for '%s', expected number", setting->rest_name);                            
                    result = false;
                } else if ((item->valuedouble < setting->min) || (item->valuedouble > setting->max)) {
                    ESP_LOGW(TAG, "Value '%lld' for '%s' is out of range", (long long)item->valuedouble, setting->rest_name);
                    result = false;
                }
                break;
            }
            case TYPE_FLOAT: {
                if (!cJSON_IsNumber(item)) {
                    ESP_LOGW(TAG, "Invalid type for '%s', expected number", setting->rest_name);                            
                    result = false;
                } else if ((item->valuedouble < setting->min) || (item->valuedouble > setting->max)) {
                    ESP_LOGW(TAG, "Value '%f' for '%s' is out of range", item->valuedouble, setting->rest_name);
                    result = false;
                }
                break;
            }
            case TYPE_BOOL: {
                if (!cJSON_IsNumber(item) && !cJSON_IsBool(item) && !cJSON_IsTrue(item) && !cJSON_IsFalse(item)) {
                    ESP_LOGW(TAG, "Invalid type for '%s', expected bool", setting->rest_name);                            
                    result = false;
                } else if ((item->valueint < setting->min) || (item->valueint > setting->max)) {
                    ESP_LOGW(TAG, "Value '%d' for '%s' is out of range", item->valueint, setting->rest_name);
                    result = false;
                }
                break;
            }
        }

        if (key == NVS_CONFIG_DISPLAY && get_display_config(item->valuestring) == NULL) {
            ESP_LOGW(TAG, "Invalid display config: '%s'", item->valuestring);
            result = false;
        }
        if ((key == NVS_CONFIG_STRATUM_COIN_TYPE || key == NVS_CONFIG_FALLBACK_STRATUM_COIN_TYPE) &&
            (!cJSON_IsString(item) || !nvs_config_coin_type_valid(item->valuestring))) {
            result = false;
        }
        if (key == NVS_CONFIG_ROTATION && item->valueint != 0 && item->valueint != 90 && item->valueint != 180 && item->valueint != 270) {
            ESP_LOGW(TAG, "Invalid display rotation: '%d'", item->valueint);
            result = false;
        }
    }

    if (result) {
        // update NVS (if result is okay) and clean up    
        for (NvsConfigKey key = 0; key < NVS_CONFIG_COUNT; key++) {
            Settings *setting = nvs_config_get_settings(key);
            if (!setting || !setting->rest_name) continue;

            cJSON * item = cJSON_GetObjectItem(root, setting->rest_name);
            if (!item) continue;

            switch(setting->type) {
                case TYPE_STR:
                    nvs_config_set_string(key, item->valuestring);
                    break;
                case TYPE_U16:
                    nvs_config_set_u16(key, (uint16_t)item->valueint);
                    break;
                case TYPE_I32:
                    nvs_config_set_i32(key, item->valueint);
                    break;
                case TYPE_U64:
                    nvs_config_set_u64(key, (uint64_t)item->valuedouble);
                    break;
                case TYPE_BOOL:
                    nvs_config_set_bool(key, item->valueint != 0 || cJSON_IsTrue(item));
                    break;
                case TYPE_FLOAT:
                    nvs_config_set_float(key, (float)item->valuedouble);
                    break;
            }
        }
    }

    return result;
}

static esp_err_t PATCH_update_settings(httpd_req_t * req)
{
    if (is_network_allowed(req) != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_401_UNAUTHORIZED, "Unauthorized");
    }

    // Set CORS headers
    if (set_cors_headers(req) != ESP_OK) {
        httpd_resp_send_500(req);
        return ESP_OK;
    }

    int total_len = req->content_len;
    int cur_len = 0;
    char *buf = NULL;
    int received = 0;
    if (total_len >= SCRATCH_BUFSIZE) {
        /* Respond with 500 Internal Server Error */
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "content too long");
        return ESP_OK;
    }
    buf = (char *)heap_caps_malloc(total_len + 1, MALLOC_CAP_SPIRAM);
    if (!buf) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Failed to allocate request buffer");
        return ESP_OK;
    }
    while (cur_len < total_len) {
        received = httpd_req_recv(req, buf + cur_len, total_len - cur_len);
        if (received <= 0) {
            /* Respond with 500 Internal Server Error */
            free(buf);
            httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Failed to post control value");
            return ESP_OK;
        }
        cur_len += received;
    }
    buf[total_len] = '\0';

    cJSON * root = cJSON_Parse(buf);
    free(buf);
    if (root == NULL) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid JSON");
        return ESP_OK;
    }

    if (!check_settings_and_update(root)) {
        cJSON_Delete(root);
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Wrong API input");
        return ESP_OK;
    }

    cJSON_Delete(root);
    httpd_resp_send_chunk(req, NULL, 0);
    return ESP_OK;
}

static void factory_send_cmd_response(httpd_req_t * req, 
                               uint32_t tick,
                               const char *cmd,
                               bool success,
                               int32_t code,
                               void *param_obj)
{
    char buffer[128] = {0};
    const char *resp_cmd = cmd ? cmd : "";
    cJSON *root = cJSON_CreateObject();
    if (!root) {
        snprintf(buffer, sizeof(buffer), "{\"tick\":%u,\"cmd\":\"%s\",\"result\":\"FAILED\",\"code\":-101}\n",
               (unsigned)tick, resp_cmd);
        httpd_resp_send(req, buffer, HTTPD_RESP_USE_STRLEN);
        return;
    }

    cJSON_AddNumberToObject(root, "tick", tick);
    cJSON_AddStringToObject(root, "cmd", resp_cmd);
    cJSON_AddStringToObject(root, "result", success ? "SUCCESS" : "FAILED");

    /* 关键：无论成功失败都带 code，成功时 code=0 */
    cJSON_AddNumberToObject(root, "code", success ? 0 : code);

    /* 关键：成功时必须带 param（即使空对象） */
    if (success) {
        if (param_obj) {
            /* 注意：把 param_obj 的所有权交给 root，外面不要再 delete */
            cJSON_AddItemToObject(root, "param", (cJSON *)param_obj);
        } else {
            cJSON_AddItemToObject(root, "param", cJSON_CreateObject());
        }
    }

    char *out = cJSON_PrintUnformatted(root);
    if (out) {
        httpd_resp_send(req, out, HTTPD_RESP_USE_STRLEN);
        free(out);
    } else {
        /* 极端兜底 */
        snprintf(buffer, sizeof(buffer), "{\"tick\":%u,\"cmd\":\"%s\",\"result\":\"FAILED\",\"code\":-101}\n",
               (unsigned)tick, resp_cmd);
        httpd_resp_send(req, buffer, HTTPD_RESP_USE_STRLEN);
    }

    cJSON_Delete(root);
}

static uint16_t m_request_tick = 0;


static char *read_req_body(httpd_req_t *req)
{
    int total_len = req->content_len;
    if (total_len <= 0 || total_len > SCRATCH_BUFSIZE) return NULL;

    char *buf = (char *)heap_caps_malloc(total_len + 1, MALLOC_CAP_SPIRAM);
    if (buf) memset(buf, 0, total_len + 1);
    if (!buf) return NULL;

    int received = 0;
    while (received < total_len) {
        int r = httpd_req_recv(req, buf + received, total_len - received);
        if (r <= 0) {
            free(buf);
            return NULL;
        }
        received += r;
    }
    return buf;
}

static esp_err_t POST_factory_start_final_test(httpd_req_t * req)
{
    FinalTestConfig final_cfg;
    if (is_network_allowed(req) != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_401_UNAUTHORIZED, "Unauthorized");
    }

    if (set_cors_headers(req) != ESP_OK) {
        httpd_resp_send_500(req);
        return ESP_OK;
    }

    httpd_resp_set_type(req, "application/json");

    char *body = read_req_body(req);
    if (!body) {
        factory_send_cmd_response(req, m_request_tick++, req->uri,
                                  false, ERR_INVALID_PARAM, NULL);
        return ESP_OK;
    }

    cJSON *root = cJSON_Parse(body);
    free(body);

    if (!root) {
        factory_send_cmd_response(req, m_request_tick++, req->uri,
                                  false, ERR_INVALID_PARAM, NULL);
        return ESP_OK;
    }

    cJSON *j_time = cJSON_GetObjectItem(root, "time");
    cJSON *j_freq = cJSON_GetObjectItem(root, "freq");
    cJSON *j_vol  = cJSON_GetObjectItem(root, "vol");
    cJSON *j_power_min  = cJSON_GetObjectItem(root, "power_min");
    cJSON *j_power_max  = cJSON_GetObjectItem(root, "power_max");
    cJSON *j_ghs_min  = cJSON_GetObjectItem(root, "ghs_min");
    cJSON *j_ghs_max  = cJSON_GetObjectItem(root, "ghs_max");
    cJSON *j_error_percentage_min  = cJSON_GetObjectItem(root, "errorPercentage_min");
    cJSON *j_error_percentage_max  = cJSON_GetObjectItem(root, "errorPercentage_max");
    cJSON *j_error_percentage_delay = cJSON_GetObjectItem(root, "errorPercentage_delay");
    cJSON *j_error_percentage_target_err_count = cJSON_GetObjectItem(root, "error_percentage_target_err_count");
    cJSON *j_error_percentage_hashrate_min = cJSON_GetObjectItem(root, "error_percentage_hashrate_min");
    cJSON *j_power_target_err_count = cJSON_GetObjectItem(root, "power_target_err_count");
    cJSON *j_pool_detect_timeout = cJSON_GetObjectItem(root, "pool_detect_timeout");
    cJSON *j_target_temp = cJSON_GetObjectItem(root, "target_temp");
    cJSON *j_is_auto_clear  = cJSON_GetObjectItem(root, "is_auto_clear");

    cJSON *j_stratum_host  = cJSON_GetObjectItem(root, "stratum_host");
    cJSON *j_stratum_port  = cJSON_GetObjectItem(root, "stratum_port");
    cJSON *j_stratum_user  = cJSON_GetObjectItem(root, "stratum_user");
    cJSON *j_stratum_password  = cJSON_GetObjectItem(root, "stratum_password");
    cJSON *j_tls  = cJSON_GetObjectItem(root, "tls");
    cJSON *j_cert  = cJSON_GetObjectItem(root, "cert");
    cJSON *j_fb_stratum_host  = cJSON_GetObjectItem(root, "fb_stratum_host");
    cJSON *j_fb_stratum_port  = cJSON_GetObjectItem(root, "fb_stratum_port");
    cJSON *j_fb_stratum_user  = cJSON_GetObjectItem(root, "fb_stratum_user");
    cJSON *j_fb_stratum_password  = cJSON_GetObjectItem(root, "fb_stratum_password");
    cJSON *j_fb_tls  = cJSON_GetObjectItem(root, "fb_tls");
    cJSON *j_fb_cert  = cJSON_GetObjectItem(root, "fb_cert");
    cJSON *j_temp_target_err_count = cJSON_GetObjectItem(root, "temp_target_err_count");

    if (!cJSON_IsNumber(j_time) ||
        !cJSON_IsNumber(j_power_min) ||
        !cJSON_IsNumber(j_power_max) ||
        !cJSON_IsNumber(j_ghs_min) ||
        !cJSON_IsNumber(j_ghs_max) ||
        !cJSON_IsNumber(j_error_percentage_min) ||
        !cJSON_IsNumber(j_error_percentage_max)) {

        cJSON_Delete(root);
        factory_send_cmd_response(req, m_request_tick++, req->uri,
                                  false, ERR_INVALID_PARAM, NULL);
        return ESP_OK;
    }

    memset(&final_cfg, 0, sizeof(final_cfg));
    factory_settings_load_final(&final_cfg);

    uint16_t time_min = j_time->valueint;
    int freq_value = j_freq ? j_freq->valueint : (int)final_cfg.freq_mhz;
    int vol_value = j_vol ? j_vol->valueint : final_cfg.voltage_mv;
    float power_min = j_power_min->valuedouble;
    float power_max = j_power_max->valuedouble;
    float ghs_min = j_ghs_min->valuedouble;
    float ghs_max = j_ghs_max->valuedouble;
    float error_percentage_min = j_error_percentage_min->valuedouble;
    float error_percentage_max = j_error_percentage_max->valuedouble;
    uint16_t error_percentage_delay_s = FACTORY_FINAL_TEST_ERROR_PERCENTAGE_DELAY_DEFAULT_S;
    if (j_error_percentage_delay != NULL) {
        error_percentage_delay_s = j_error_percentage_delay->valueint;
    }
    int error_percentage_target_err_count = j_error_percentage_target_err_count
                                                ? j_error_percentage_target_err_count->valueint
                                                : final_cfg.error_percentage_target_err_count;
    float error_percentage_hashrate_min = j_error_percentage_hashrate_min
                                              ? (float)j_error_percentage_hashrate_min->valuedouble
                                              : ghs_min;
    int power_target_err_count = j_power_target_err_count
                                     ? j_power_target_err_count->valueint
                                     : final_cfg.power_target_err_count;
    int pool_detect_timeout_s = j_pool_detect_timeout
                                    ? j_pool_detect_timeout->valueint
                                    : final_cfg.pool_detect_timeout_s;
    int target_temp_c = j_target_temp ? j_target_temp->valueint : final_cfg.target_temp_c;

    if (time_min < 1 ||
        (j_freq && !cJSON_IsNumber(j_freq)) ||
        (j_vol && !cJSON_IsNumber(j_vol)) ||
        freq_value <= 0 || freq_value >= 800 ||
        vol_value <= 0 || vol_value >= 1400 ||
        power_min < 5.0 ||
        power_max <= power_min ||
        ghs_min < 1.0 ||
        ghs_max <= ghs_min ||
        error_percentage_min < 0.0f ||
        error_percentage_max < error_percentage_min ||
        error_percentage_max > 1000.0f ||
        (j_error_percentage_delay &&
         (!cJSON_IsNumber(j_error_percentage_delay) ||
          j_error_percentage_delay->valuedouble < FACTORY_FINAL_TEST_ERROR_PERCENTAGE_DELAY_MIN_S ||
          j_error_percentage_delay->valuedouble > UINT16_MAX)) ||
        (j_error_percentage_target_err_count &&
         (!cJSON_IsNumber(j_error_percentage_target_err_count) ||
          j_error_percentage_target_err_count->valuedouble != (double)j_error_percentage_target_err_count->valueint ||
          error_percentage_target_err_count <= 0 ||
          error_percentage_target_err_count > UINT16_MAX)) ||
        (j_error_percentage_hashrate_min &&
         (!cJSON_IsNumber(j_error_percentage_hashrate_min) ||
          !isfinite(j_error_percentage_hashrate_min->valuedouble) ||
          error_percentage_hashrate_min < 0.0f)) ||
        (j_power_target_err_count &&
         (!cJSON_IsNumber(j_power_target_err_count) ||
          j_power_target_err_count->valuedouble != (double)j_power_target_err_count->valueint ||
          power_target_err_count <= 0 ||
          power_target_err_count > UINT16_MAX)) ||
        (j_pool_detect_timeout &&
         (!cJSON_IsNumber(j_pool_detect_timeout) ||
          j_pool_detect_timeout->valueint <= 0 ||
          j_pool_detect_timeout->valueint > UINT16_MAX)) ||
        (j_target_temp &&
         (!cJSON_IsNumber(j_target_temp) ||
          j_target_temp->valuedouble != (double)j_target_temp->valueint ||
          j_target_temp->valueint <= 0 ||
          j_target_temp->valueint >= 75)) ||
        (j_tls && (!cJSON_IsNumber(j_tls) || j_tls->valueint < 0 || j_tls->valueint > 3)) ||
        (j_cert && (!cJSON_IsString(j_cert) || j_cert->valuestring == NULL)) ||
        (j_fb_tls && (!cJSON_IsNumber(j_fb_tls) || j_fb_tls->valueint < 0 || j_fb_tls->valueint > 3)) ||
        (j_fb_cert && (!cJSON_IsString(j_fb_cert) || j_fb_cert->valuestring == NULL))) {

        cJSON_Delete(root);
        factory_send_cmd_response(req, m_request_tick++, req->uri,
                                  false, ERR_INVALID_PARAM, NULL);
        return ESP_OK;
    }

    float freq = (float)freq_value;
    uint16_t vol = (uint16_t)vol_value;

    final_cfg.enabled = true;
    final_cfg.duration_min = time_min;
    final_cfg.freq_mhz = freq;
    final_cfg.voltage_mv = vol;
    final_cfg.power_min_w = power_min;
    final_cfg.power_max_w = power_max;
    final_cfg.ghs_min = ghs_min;
    final_cfg.ghs_max = ghs_max;
    final_cfg.error_percentage_min = error_percentage_min;
    final_cfg.error_percentage_max = error_percentage_max;
    final_cfg.error_percentage_delay_s = error_percentage_delay_s;
    final_cfg.error_percentage_target_err_count = (uint16_t)error_percentage_target_err_count;
    final_cfg.error_percentage_hashrate_min = error_percentage_hashrate_min;
    final_cfg.power_target_err_count = (uint16_t)power_target_err_count;
    final_cfg.pool_detect_timeout_s = (uint16_t)pool_detect_timeout_s;
    final_cfg.target_temp_c = (uint16_t)target_temp_c;

    if(j_is_auto_clear){
        if(cJSON_IsBool(j_is_auto_clear)) {
            final_cfg.auto_clear = cJSON_IsTrue(j_is_auto_clear);
        } else if(cJSON_IsNumber(j_is_auto_clear)) {
            final_cfg.auto_clear = j_is_auto_clear->valueint != 0;
        }
    }

    if(j_temp_target_err_count && cJSON_IsNumber(j_temp_target_err_count) && j_temp_target_err_count->valueint >= 0) {
        final_cfg.temp_target_err_count = j_temp_target_err_count->valueint;
    }

    factory_settings_save_final(&final_cfg);

    if(cJSON_IsString(j_stratum_host) && j_stratum_host->valuestring != NULL) {
        nvs_config_set_string(NVS_CONFIG_STRATUM_URL, j_stratum_host->valuestring);
    }
    if(cJSON_IsNumber(j_stratum_port) && j_stratum_port->valueint != 0) {
        nvs_config_set_u16(NVS_CONFIG_STRATUM_PORT, j_stratum_port->valueint);
    }
    if(cJSON_IsString(j_stratum_user) && j_stratum_user->valuestring != NULL) {
        nvs_config_set_string(NVS_CONFIG_STRATUM_USER, j_stratum_user->valuestring);
    }
    if(cJSON_IsString(j_stratum_password) && j_stratum_password->valuestring != NULL) {
        nvs_config_set_string(NVS_CONFIG_STRATUM_PASS, j_stratum_password->valuestring);
    }
    if(cJSON_IsNumber(j_tls)) {
        nvs_config_set_u16(NVS_CONFIG_STRATUM_TLS, (uint16_t)j_tls->valueint);
    }
    if(cJSON_IsString(j_cert) && j_cert->valuestring != NULL) {
        nvs_config_set_string_sync(NVS_CONFIG_STRATUM_CERT, j_cert->valuestring);
    }
    if(cJSON_IsString(j_fb_stratum_host) && j_fb_stratum_host->valuestring != NULL) {
        nvs_config_set_string(NVS_CONFIG_FALLBACK_STRATUM_URL, j_fb_stratum_host->valuestring);
    }
    if(cJSON_IsNumber(j_fb_stratum_port) && j_fb_stratum_port->valueint != 0) {
        nvs_config_set_u16(NVS_CONFIG_FALLBACK_STRATUM_PORT, j_fb_stratum_port->valueint);
    }
    if(cJSON_IsString(j_fb_stratum_user) && j_fb_stratum_user->valuestring != NULL) {
        nvs_config_set_string(NVS_CONFIG_FALLBACK_STRATUM_USER, j_fb_stratum_user->valuestring);
    }
    if(cJSON_IsString(j_fb_stratum_password) && j_fb_stratum_password->valuestring != NULL) {
        nvs_config_set_string(NVS_CONFIG_FALLBACK_STRATUM_PASS, j_fb_stratum_password->valuestring);
    }
    if(cJSON_IsNumber(j_fb_tls)) {
        nvs_config_set_u16(NVS_CONFIG_FALLBACK_STRATUM_TLS, (uint16_t)j_fb_tls->valueint);
    }
    if(cJSON_IsString(j_fb_cert) && j_fb_cert->valuestring != NULL) {
        nvs_config_set_string_sync(NVS_CONFIG_FALLBACK_STRATUM_CERT, j_fb_cert->valuestring);
    }

    factory_send_cmd_response(req,
        m_request_tick++,
        req->uri,
        true,
        ERR_OK,
        NULL);

    cJSON_Delete(root);

    vTaskDelay(2000 / portTICK_PERIOD_MS);

    esp_restart();

    return ESP_OK;
}

static esp_err_t POST_factory_force_final_test_result(httpd_req_t *req)
{
    if (is_network_allowed(req) != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_401_UNAUTHORIZED, "Unauthorized");
    }

    if (set_cors_headers(req) != ESP_OK) {
        httpd_resp_send_500(req);
        return ESP_OK;
    }

    httpd_resp_set_type(req, "application/json");

    char *body = read_req_body(req);
    if (!body) {
        factory_send_cmd_response(req, m_request_tick++, req->uri,
                                  false, ERR_INVALID_PARAM, NULL);
        return ESP_OK;
    }

    cJSON *root = cJSON_Parse(body);
    free(body);

    if (!root) {
        factory_send_cmd_response(req, m_request_tick++, req->uri,
                                  false, ERR_INVALID_PARAM, NULL);
        return ESP_OK;
    }

    cJSON *j_errcode = cJSON_GetObjectItem(root, "errcode");
    cJSON *j_errmsg = cJSON_GetObjectItem(root, "errmsg");

    if (!cJSON_IsNumber(j_errcode) || j_errcode->valueint < 0 || j_errcode->valueint > UINT16_MAX) {
        cJSON_Delete(root);
        factory_send_cmd_response(req, m_request_tick++, req->uri,
                                  false, ERR_INVALID_PARAM, NULL);
        return ESP_OK;
    }

    uint16_t errcode = (uint16_t)j_errcode->valueint;
    const char *errmsg = (cJSON_IsString(j_errmsg) && j_errmsg->valuestring) ? j_errmsg->valuestring : NULL;

    esp_err_t err = final_test_service_force_finish(errcode, errmsg);
    cJSON_Delete(root);

    factory_send_cmd_response(req,
                              m_request_tick++,
                              req->uri,
                              err == ESP_OK,
                              err == ESP_OK ? ERR_OK : ERR_INVALID_STATE,
                              NULL);
    return ESP_OK;
}

static esp_err_t POST_factory_confirm_final_test(httpd_req_t *req)
{
    esp_err_t err = ESP_ERR_INVALID_ARG;
    int32_t code = ERR_INVALID_STATE;
    bool update_operating_config = false;
    uint16_t frequency_mhz = 0;
    uint16_t voltage_mv = 0;
    cJSON *root = NULL;

    if (is_network_allowed(req) != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_401_UNAUTHORIZED, "Unauthorized");
    }

    if (set_cors_headers(req) != ESP_OK) {
        httpd_resp_send_500(req);
        return ESP_OK;
    }

    httpd_resp_set_type(req, "application/json");

    if (req->content_len > 0) {
        char *body = read_req_body(req);
        if (body == NULL) {
            code = ERR_INVALID_PARAM;
            goto send_response;
        }

        root = cJSON_Parse(body);
        free(body);
        if (!cJSON_IsObject(root)) {
            code = ERR_INVALID_PARAM;
            goto send_response;
        }

        cJSON *j_freq = cJSON_GetObjectItem(root, "freq");
        cJSON *j_vol = cJSON_GetObjectItem(root, "vol");
        if ((j_freq == NULL) != (j_vol == NULL)) {
            code = ERR_INVALID_PARAM;
            goto send_response;
        }

        if (j_freq != NULL) {
            if (!cJSON_IsNumber(j_freq) ||
                j_freq->valueint <= 0 || j_freq->valueint >= 800 ||
                !cJSON_IsNumber(j_vol) ||
                j_vol->valueint <= 0 || j_vol->valueint >= 1400) {
                code = ERR_INVALID_PARAM;
                goto send_response;
            }

            update_operating_config = true;
            frequency_mhz = (uint16_t)j_freq->valueint;
            voltage_mv = (uint16_t)j_vol->valueint;
        }
    }

    if (update_operating_config) {
        SelfTestModule *self_test = &GLOBAL_STATE->SELF_TEST_MODULE;
        if (!self_test->is_active || self_test->is_pt ||
            !self_test->is_all_finished || !self_test->is_success) {
            goto send_response;
        }

        float old_frequency_mhz = nvs_config_get_float(NVS_CONFIG_ASIC_FREQUENCY);
        uint16_t old_voltage_mv = nvs_config_get_u16(NVS_CONFIG_ASIC_VOLTAGE);
        esp_err_t save_err = nvs_config_set_float_sync(NVS_CONFIG_ASIC_FREQUENCY, frequency_mhz);
        if (save_err == ESP_OK) {
            save_err = nvs_config_set_u16_sync(NVS_CONFIG_ASIC_VOLTAGE, voltage_mv);
        }
        if (save_err != ESP_OK) {
            nvs_config_set_float_sync(NVS_CONFIG_ASIC_FREQUENCY, old_frequency_mhz);
            nvs_config_set_u16_sync(NVS_CONFIG_ASIC_VOLTAGE, old_voltage_mv);
            code = ERR_FAIL;
            goto send_response;
        }
    }

    err = final_test_service_confirm_result();
    if (err == ESP_OK) {
        code = ERR_OK;
    }

send_response:
    cJSON_Delete(root);
    factory_send_cmd_response(req,
                              m_request_tick++,
                              req->uri,
                              err == ESP_OK,
                              code,
                              NULL);
    return ESP_OK;
}

static esp_err_t GET_sn_get(httpd_req_t *req)
{
    char sn[SN_EFUSE_SN_BUFFER_SIZE] = {0};
    cJSON *param = NULL;
    esp_err_t ret;

    if (is_network_allowed(req) != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_401_UNAUTHORIZED, "Unauthorized");
    }

    if (set_cors_headers(req) != ESP_OK) {
        httpd_resp_send_500(req);
        return ESP_OK;
    }

    httpd_resp_set_type(req, "application/json");

    ret = sn_efuse_read(sn);
    if (ret != ESP_OK) {
        factory_send_cmd_response(req,
                                  m_request_tick++,
                                  req->uri,
                                  false,
                                  ERR_INVALID_STATE,
                                  NULL);
        return ESP_OK;
    }

    param = cJSON_CreateObject();
    if (param == NULL) {
        factory_send_cmd_response(req,
                                  m_request_tick++,
                                  req->uri,
                                  false,
                                  ERR_NO_MEMORY,
                                  NULL);
        return ESP_OK;
    }

    cJSON_AddStringToObject(param, "sn", sn);
    factory_send_cmd_response(req,
                              m_request_tick++,
                              req->uri,
                              true,
                              ERR_OK,
                              param);
    return ESP_OK;
}

static esp_err_t POST_led_start(httpd_req_t * req)
{
    if (is_network_allowed(req) != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_401_UNAUTHORIZED, "Unauthorized");
    }

    // Set CORS headers
    if (set_cors_headers(req) != ESP_OK) {
        httpd_resp_send_500(req);
        return ESP_OK;
    }

    ESP_LOGI(TAG, "Identify mode enabled for 30s");

    httpd_resp_set_type(req, "text/plain");

    GLOBAL_STATE->SYSTEM_MODULE.identify_mode_time_ms = 30000;
    GLOBAL_STATE->SYSTEM_MODULE.led_status = LED_STATUS_FLASH;

    factory_send_cmd_response(req,
        m_request_tick++,
        req->uri,
        true,
        ERR_OK,
        NULL);
    return ESP_OK;
}
static esp_err_t POST_led_stop(httpd_req_t * req)
{
    if (is_network_allowed(req) != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_401_UNAUTHORIZED, "Unauthorized");
    }

    // Set CORS headers
    if (set_cors_headers(req) != ESP_OK) {
        httpd_resp_send_500(req);
        return ESP_OK;
    }

    ESP_LOGI(TAG, "Identify mode enabled for 30s");

    httpd_resp_set_type(req, "text/plain");

    GLOBAL_STATE->SYSTEM_MODULE.identify_mode_time_ms = 500;
    GLOBAL_STATE->SYSTEM_MODULE.led_status = LED_STATUS_NORMAL;

    factory_send_cmd_response(req,
        m_request_tick++,
        req->uri,
        true,
        ERR_OK,
        NULL);
    return ESP_OK;
}

static esp_err_t POST_identify(httpd_req_t * req)
{
    if (is_network_allowed(req) != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_401_UNAUTHORIZED, "Unauthorized");
    }

    // Set CORS headers
    if (set_cors_headers(req) != ESP_OK) {
        httpd_resp_send_500(req);
        return ESP_OK;
    }

    ESP_LOGI(TAG, "Identify mode enabled for 30s");

    httpd_resp_set_type(req, "text/plain");

    if (GLOBAL_STATE->SYSTEM_MODULE.identify_mode_time_ms > 0) {
        GLOBAL_STATE->SYSTEM_MODULE.identify_mode_time_ms = 500;
        GLOBAL_STATE->SYSTEM_MODULE.led_status = LED_STATUS_NORMAL;
        httpd_resp_send(req, "The device no longer says \"Hi!\".", HTTPD_RESP_USE_STRLEN);
    } else {
        GLOBAL_STATE->SYSTEM_MODULE.identify_mode_time_ms = 30000;
        GLOBAL_STATE->SYSTEM_MODULE.led_status = LED_STATUS_FLASH;
        httpd_resp_send(req, "The device says \"Hi!\" for 30 seconds.", HTTPD_RESP_USE_STRLEN);
    }

    return ESP_OK;
}

static esp_err_t POST_restart(httpd_req_t * req)
{
    if (is_network_allowed(req) != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_401_UNAUTHORIZED, "Unauthorized");
    }

    if ((GLOBAL_STATE && GLOBAL_STATE->SYSTEM_MODULE.is_firmware_update) || upgrade_manager_is_busy()) {
        ESP_LOGW(TAG, "Restart rejected while upgrade is active");
        httpd_resp_set_type(req, "application/json");
        httpd_resp_set_status(req, "409 Conflict");
        char response[96];
        snprintf(response,
                 sizeof(response),
                 "{\"status\":\"busy\",\"code\":%d,\"message\":\"%s\"}",
                 ERR_BUSY,
                 err_str(ERR_BUSY));
        return httpd_resp_send(req, response, HTTPD_RESP_USE_STRLEN);
    }

    // Set CORS headers
    if (set_cors_headers(req) != ESP_OK) {
        httpd_resp_send_500(req);
        return ESP_OK;
    }

    ESP_LOGI(TAG, "Restarting System because of API Request");

    httpd_resp_set_type(req, "text/plain");

    // Send HTTP response before restarting
    const char* resp_str = "System will restart shortly.";
    httpd_resp_send(req, resp_str, HTTPD_RESP_USE_STRLEN);

    // Delay to ensure the response is sent
    vTaskDelay(1000 / portTICK_PERIOD_MS);

    // Restart the system
    esp_restart();

    // This return statement will never be reached, but it's good practice to include it
    return ESP_OK;
}

static const char* esp_reset_reason_to_string(esp_reset_reason_t reason) {
    switch (reason) {
        case ESP_RST_UNKNOWN:    return "Reset reason can not be determined";
        case ESP_RST_POWERON:    return "Reset due to power-on event";
        case ESP_RST_EXT:        return "Reset by external pin (not applicable for ESP32)";
        case ESP_RST_SW:         return "Software reset via esp_restart";
        case ESP_RST_PANIC:      return "Software reset due to exception/panic";
        case ESP_RST_INT_WDT:    return "Reset (software or hardware) due to interrupt watchdog";
        case ESP_RST_TASK_WDT:   return "Reset due to task watchdog";
        case ESP_RST_WDT:        return "Reset due to other watchdogs";
        case ESP_RST_DEEPSLEEP:  return "Reset after exiting deep sleep mode";
        case ESP_RST_BROWNOUT:   return "Brownout reset (software or hardware)";
        case ESP_RST_SDIO:       return "Reset over SDIO";
        case ESP_RST_USB:        return "Reset by USB peripheral";
        case ESP_RST_JTAG:       return "Reset by JTAG";
        case ESP_RST_EFUSE:      return "Reset due to efuse error";
        case ESP_RST_PWR_GLITCH: return "Reset due to power glitch detected";
        case ESP_RST_CPU_LOCKUP: return "Reset due to CPU lock up (double exception)";
        default:                 return "Unknown reset";
    }
}

/* Simple handler for getting system handler */
static esp_err_t GET_system_info(httpd_req_t * req)
{
    DeviceOperatingConfig device_cfg;
    FinalTestConfig final_cfg;
    FinalTestResult final_result;
    if (is_network_allowed(req) != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_401_UNAUTHORIZED, "Unauthorized");
    }

    httpd_resp_set_type(req, "application/json");

    // Set CORS headers
    if (set_cors_headers(req) != ESP_OK) {
        httpd_resp_send_500(req);
        return ESP_OK;
    }

    char *duid = nvs_config_get_string(NVS_CONFIG_DUID);
    char *model = nvs_config_get_string(NVS_CONFIG_DEVICE_MODEL);
    char * ssid = nvs_config_get_string(NVS_CONFIG_WIFI_SSID);
    char * hostname = nvs_config_get_string(NVS_CONFIG_HOSTNAME);
    char * ipv4 = GLOBAL_STATE->SYSTEM_MODULE.ip_addr_str;
    char * ipv6 = GLOBAL_STATE->SYSTEM_MODULE.ipv6_addr_str;
    char * stratumURL = nvs_config_get_string(NVS_CONFIG_STRATUM_URL);
    char * fallbackStratumURL = nvs_config_get_string(NVS_CONFIG_FALLBACK_STRATUM_URL);
    char * stratumUser = nvs_config_get_string(NVS_CONFIG_STRATUM_USER);
    char * fallbackStratumUser = nvs_config_get_string(NVS_CONFIG_FALLBACK_STRATUM_USER);
    char * stratumCert = nvs_config_get_string(NVS_CONFIG_STRATUM_CERT);
    char * fallbackStratumCert = nvs_config_get_string(NVS_CONFIG_FALLBACK_STRATUM_CERT);
    char * display = nvs_config_get_string(NVS_CONFIG_DISPLAY);
    char app_version[32] = {0};
    float frequency = 0.0f;
    app_version_get(app_version, sizeof(app_version));
    
    SelfTestModule * self_test = &GLOBAL_STATE->SELF_TEST_MODULE;
    SelfTestUiModule * self_test_ui = &GLOBAL_STATE->SELF_TEST_UI_MODULE;

    uint8_t mac[6];
    esp_wifi_get_mac(WIFI_IF_STA, mac);
    char formattedMac[18];
    snprintf(formattedMac, sizeof(formattedMac), "%02X:%02X:%02X:%02X:%02X:%02X", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);

    int8_t wifi_rssi = -90;
    get_wifi_current_rssi(&wifi_rssi);

    memset(&device_cfg, 0, sizeof(device_cfg));
    factory_settings_load_device_operating(&device_cfg);
    frequency = device_cfg.asic_frequency_mhz;
    memset(&final_cfg, 0, sizeof(final_cfg));
    factory_settings_load_final(&final_cfg);
    memset(&final_result, 0, sizeof(final_result));
    factory_settings_load_final_result(&final_result);

    cJSON * root = cJSON_CreateObject();
    if(self_test->is_active == true) {
        cJSON_AddNumberToObject(root, "selfTestActive", 1);
        cJSON *obj = cJSON_CreateObject();
        cJSON_AddNumberToObject(obj, "time", self_test->time_min*60);
        cJSON_AddFloatToObject(obj, "freq", self_test->freq);
        cJSON_AddNumberToObject(obj, "vol", self_test->voltage);
        cJSON_AddFloatToObject(obj, "power_min", self_test->power_min);
        cJSON_AddFloatToObject(obj, "power_max", self_test->power_max);
        cJSON_AddFloatToObject(obj, "ghs_min", self_test->ghs_min);
        cJSON_AddFloatToObject(obj, "ghs_max", self_test->ghs_max);
        cJSON_AddFloatToObject(obj, "errorPercentage_min", self_test->error_percentage_min);
        cJSON_AddFloatToObject(obj, "errorPercentage_max", self_test->error_percentage_max);
        cJSON_AddNumberToObject(obj, "errorPercentage_delay", self_test->error_percentage_delay_s);
        cJSON_AddNumberToObject(obj, "error_percentage_target_err_count", self_test->error_percentage_target_err_count);
        cJSON_AddFloatToObject(obj, "error_percentage_hashrate_min", self_test->error_percentage_hashrate_min);
        cJSON_AddNumberToObject(obj, "power_target_err_count", self_test->power_target_err_count);
        cJSON_AddNumberToObject(obj, "pool_detect_timeout", self_test->pool_detect_timeout_s);
        cJSON_AddNumberToObject(obj, "target_temp", self_test->target_temp_c);
        cJSON_AddNumberToObject(obj, "temp_target_err_count", final_cfg.temp_target_err_count);
        cJSON_AddFloatToObject(obj, "asicFrequency", device_cfg.asic_frequency_mhz);
        cJSON_AddNumberToObject(obj, "asicVoltage", device_cfg.asic_voltage_mv);
        cJSON_AddNumberToObject(obj, "is_auto_clear", self_test->is_auto_clear ? 1 : 0);
        cJSON_AddNumberToObject(obj, "error_code", self_test->error_code);
        if(self_test_ui->error_msg){
            cJSON_AddStringToObject(obj, "error_msg", self_test_ui->error_msg);
        }else{
            cJSON_AddStringToObject(obj, "error_msg", "null");
        }
        cJSON_AddNumberToObject(obj, "is_finished", self_test->is_all_finished);
        cJSON_AddNumberToObject(obj, "is_success", self_test->is_success);
        cJSON_AddNumberToObject(obj, "is_confirm", self_test->is_confirm ? 1 : 0);
        cJSON_AddFloatToObject(obj, "last_ghs", self_test->last_ghs);
        cJSON_AddFloatToObject(obj, "last_power", self_test->last_power);
        cJSON_AddNumberToObject(obj, "aging_elapsed", self_test->aging_elapsed_seconds);
        cJSON_AddItemToObject(root, "selfTestParams", obj);
    } else {
        cJSON_AddNumberToObject(root, "selfTestActive", 0);
        cJSON *obj = cJSON_CreateObject();
        cJSON_AddNumberToObject(obj, "time", final_cfg.duration_min * 60);
        cJSON_AddFloatToObject(obj, "freq", final_cfg.freq_mhz);
        cJSON_AddNumberToObject(obj, "vol", final_cfg.voltage_mv);
        cJSON_AddFloatToObject(obj, "power_min", final_cfg.power_min_w);
        cJSON_AddFloatToObject(obj, "power_max", final_cfg.power_max_w);
        cJSON_AddFloatToObject(obj, "ghs_min", final_cfg.ghs_min);
        cJSON_AddFloatToObject(obj, "ghs_max", final_cfg.ghs_max);
        cJSON_AddFloatToObject(obj, "errorPercentage_min", final_cfg.error_percentage_min);
        cJSON_AddFloatToObject(obj, "errorPercentage_max", final_cfg.error_percentage_max);
        cJSON_AddNumberToObject(obj, "errorPercentage_delay", final_cfg.error_percentage_delay_s);
        cJSON_AddNumberToObject(obj, "error_percentage_target_err_count", final_cfg.error_percentage_target_err_count);
        cJSON_AddFloatToObject(obj, "error_percentage_hashrate_min", final_cfg.error_percentage_hashrate_min);
        cJSON_AddNumberToObject(obj, "power_target_err_count", final_cfg.power_target_err_count);
        cJSON_AddNumberToObject(obj, "pool_detect_timeout", final_cfg.pool_detect_timeout_s);
        cJSON_AddNumberToObject(obj, "target_temp", final_cfg.target_temp_c);
        cJSON_AddNumberToObject(obj, "temp_target_err_count", final_cfg.temp_target_err_count);
        cJSON_AddFloatToObject(obj, "asicFrequency", device_cfg.asic_frequency_mhz);
        cJSON_AddNumberToObject(obj, "asicVoltage", device_cfg.asic_voltage_mv);
        cJSON_AddNumberToObject(obj, "is_auto_clear", final_cfg.auto_clear ? 1 : 0);
        cJSON_AddNumberToObject(obj, "error_code", self_test->error_code);
        if(self_test_ui->error_msg){
            cJSON_AddStringToObject(obj, "error_msg", self_test_ui->error_msg);
        }else{
            cJSON_AddStringToObject(obj, "error_msg", "null");
        }
        cJSON_AddNumberToObject(obj, "is_finished", 0);
        cJSON_AddNumberToObject(obj, "is_success", 0);
        cJSON_AddNumberToObject(obj, "is_confirm", 0);
        cJSON_AddFloatToObject(obj, "last_ghs", final_result.last_ghs);
        cJSON_AddFloatToObject(obj, "last_power", final_result.last_power_w);
        cJSON_AddNumberToObject(obj, "aging_elapsed", 0);
        cJSON_AddItemToObject(root, "selfTestParams", obj);
    }

    FinalTestPowerStatus power_status;
    final_test_service_get_power_status(GLOBAL_STATE, &power_status);
    cJSON *power_status_json = cJSON_AddObjectToObject(cJSON_GetObjectItem(root, "selfTestParams"), "power_status");
    if (power_status_json != NULL) {
        cJSON_AddNumberToObject(power_status_json, "status", power_status.status);
        cJSON_AddNumberToObject(power_status_json, "status_vout", power_status.status_vout);
        cJSON_AddNumberToObject(power_status_json, "status_iout", power_status.status_iout);
        cJSON_AddNumberToObject(power_status_json, "status_input", power_status.status_input);
        cJSON_AddNumberToObject(power_status_json, "status_temperature", power_status.status_temperature);
        cJSON_AddNumberToObject(power_status_json, "status_cml", power_status.status_cml);
        cJSON_AddNumberToObject(power_status_json, "status_other", power_status.status_other);
        cJSON_AddNumberToObject(power_status_json, "status_mfr_specific", power_status.status_mfr_specific);
    }

    cJSON_AddStringToObject(root, "model", model);
    cJSON_AddStringToObject(root, "duid", duid ? duid : "");
    cJSON_AddFloatToObject(root, "power", GLOBAL_STATE->POWER_MANAGEMENT_MODULE.power);
    cJSON_AddFloatToObject(root, "voltage", GLOBAL_STATE->POWER_MANAGEMENT_MODULE.voltage);
    cJSON_AddFloatToObject(root, "current", Power_get_current(GLOBAL_STATE));
    cJSON_AddFloatToObject(root, "temp", GLOBAL_STATE->POWER_MANAGEMENT_MODULE.chip_temp_avg);
    cJSON_AddFloatToObject(root, "temp2", GLOBAL_STATE->POWER_MANAGEMENT_MODULE.chip_temp2_avg);
    cJSON_AddFloatToObject(root, "vrTemp", GLOBAL_STATE->POWER_MANAGEMENT_MODULE.vr_temp);
    cJSON_AddNumberToObject(root, "maxPower", GLOBAL_STATE->DEVICE_CONFIG.family.max_power);
    cJSON_AddNumberToObject(root, "nominalVoltage", GLOBAL_STATE->DEVICE_CONFIG.family.nominal_voltage);
    cJSON_AddFloatToObject(root, "hashRate", GLOBAL_STATE->SYSTEM_MODULE.current_hashrate);
    cJSON_AddFloatToObject(root, "hashRate_avg", GLOBAL_STATE->SYSTEM_MODULE.hashrate_average);
    cJSON_AddFloatToObject(root, "hashRate_1m", GLOBAL_STATE->SYSTEM_MODULE.hashrate_1m);
    cJSON_AddFloatToObject(root, "hashRate_10m", GLOBAL_STATE->SYSTEM_MODULE.hashrate_10m);
    cJSON_AddFloatToObject(root, "hashRate_1h", GLOBAL_STATE->SYSTEM_MODULE.hashrate_1h);
    cJSON_AddFloatToObject(root, "hashRate8c", GLOBAL_STATE->SYSTEM_MODULE.hashrate_8c);
    cJSON_AddFloatToObject(root, "hashRate8c_avg", GLOBAL_STATE->SYSTEM_MODULE.hashrate_8c_average);
    cJSON_AddFloatToObject(root, "expectedHashrate", GLOBAL_STATE->POWER_MANAGEMENT_MODULE.expected_hashrate);
    cJSON_AddFloatToObject(root, "errorPercentage", GLOBAL_STATE->SYSTEM_MODULE.error_percentage);
    cJSON_AddFloatToObject(root, "errorPercentageAvg", GLOBAL_STATE->SYSTEM_MODULE.error_percentage_average);
    cJSON_AddFloatToObject(root, "errorPercentage1m", GLOBAL_STATE->SYSTEM_MODULE.error_percentage_1m);
    cJSON_AddFloatToObject(root, "errorPercentage10m", GLOBAL_STATE->SYSTEM_MODULE.error_percentage_10m);
    cJSON_AddNumberToObject(root, "bestDiff", GLOBAL_STATE->SYSTEM_MODULE.best_nonce_diff);
    cJSON_AddNumberToObject(root, "bestSessionDiff", GLOBAL_STATE->SYSTEM_MODULE.best_session_nonce_diff);
    cJSON_AddNumberToObject(root, "poolDifficulty", GLOBAL_STATE->pool_difficulty);

    cJSON_AddNumberToObject(root, "isUsingFallbackStratum", GLOBAL_STATE->SYSTEM_MODULE.is_using_fallback);
    cJSON_AddStringToObject(root, "poolConnectionInfo", GLOBAL_STATE->SYSTEM_MODULE.pool_connection_info);

    cJSON_AddNumberToObject(root, "isPSRAMAvailable", GLOBAL_STATE->psram_is_available);

    cJSON_AddNumberToObject(root, "freeHeap", esp_get_free_heap_size());

    cJSON_AddNumberToObject(root, "freeHeapInternal", heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    cJSON_AddNumberToObject(root, "freeHeapSpiram", heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    
    cJSON_AddNumberToObject(root, "coreVoltage", device_cfg.asic_voltage_mv);
    cJSON_AddNumberToObject(root, "coreVoltageActual", VCORE_get_voltage_mv(GLOBAL_STATE));
    cJSON_AddNumberToObject(root, "frequency", frequency);
    cJSON_AddStringToObject(root, "ssid", ssid);
    cJSON_AddStringToObject(root, "macAddr", formattedMac);
    cJSON_AddStringToObject(root, "hostname", hostname);
    cJSON_AddStringToObject(root, "ipv4", ipv4);
    cJSON_AddStringToObject(root, "ipv6", ipv6);
    cJSON_AddStringToObject(root, "wifiStatus", GLOBAL_STATE->SYSTEM_MODULE.wifi_status);
    cJSON_AddNumberToObject(root, "wifiRSSI", wifi_rssi);
    cJSON_AddNumberToObject(root, "apEnabled", GLOBAL_STATE->SYSTEM_MODULE.ap_enabled);
    cJSON_AddNumberToObject(root, "sharesAccepted", GLOBAL_STATE->SYSTEM_MODULE.shares_accepted);
    cJSON_AddNumberToObject(root, "sharesRejected", GLOBAL_STATE->SYSTEM_MODULE.shares_rejected);

    cJSON *runtime_error_codes = cJSON_CreateArray();
    if (runtime_error_codes) {
        runtime_error_snapshot_t runtime_error_snapshot = {0};
        if (runtime_error_snapshot_init(&runtime_error_snapshot)) {
            (void)runtime_error_snapshot_copy(&runtime_error_snapshot);
            for (size_t i = 0; i < runtime_error_snapshot.count; i++) {
                const runtime_error_item_t *runtime_error = &runtime_error_snapshot.items[i];
                cJSON *item = runtime_error_create_payload_item(runtime_error);
                if (!item) {
                    ESP_LOGW(TAG, "failed to create runtime error item for system info: %s", runtime_error->code);
                    continue;
                }
                cJSON_AddItemToArray(runtime_error_codes, item);
            }
            runtime_error_snapshot_deinit(&runtime_error_snapshot);
        } else {
            ESP_LOGW(TAG, "failed to init runtime error snapshot for system info");
        }
        cJSON_AddItemToObject(root, "error-code", runtime_error_codes);
    }

    cJSON *error_array = cJSON_CreateArray();
    cJSON_AddItemToObject(root, "sharesRejectedReasons", error_array);
    
    for (int i = 0; i < GLOBAL_STATE->SYSTEM_MODULE.rejected_reason_stats_count; i++) {
        cJSON *error_obj = cJSON_CreateObject();
        cJSON_AddStringToObject(error_obj, "message", GLOBAL_STATE->SYSTEM_MODULE.rejected_reason_stats[i].message);
        cJSON_AddNumberToObject(error_obj, "count", GLOBAL_STATE->SYSTEM_MODULE.rejected_reason_stats[i].count);
        cJSON_AddItemToArray(error_array, error_obj);
    }

    cJSON_AddNumberToObject(root, "uptimeSeconds", (esp_timer_get_time() - GLOBAL_STATE->SYSTEM_MODULE.start_time) / 1000000);
    cJSON_AddNumberToObject(root, "smallCoreCount", GLOBAL_STATE->DEVICE_CONFIG.family.asic.small_core_count);
    cJSON_AddStringToObject(root, "ASICModel", GLOBAL_STATE->DEVICE_CONFIG.family.asic.name);
    cJSON_AddStringToObject(root, "stratumURL", stratumURL);
    cJSON_AddNumberToObject(root, "stratumPort", nvs_config_get_u16(NVS_CONFIG_STRATUM_PORT));
    cJSON_AddStringToObject(root, "stratumUser", stratumUser);
    cJSON_AddNumberToObject(root, "stratumSuggestedDifficulty", nvs_config_get_u16(NVS_CONFIG_STRATUM_DIFFICULTY));
    cJSON_AddNumberToObject(root, "stratumExtranonceSubscribe", nvs_config_get_bool(NVS_CONFIG_STRATUM_EXTRANONCE_SUBSCRIBE));
    cJSON_AddNumberToObject(root, "stratumTLS", nvs_config_get_u16(NVS_CONFIG_STRATUM_TLS));
    cJSON_AddStringToObject(root, "stratumCert", stratumCert);
    cJSON_AddStringToObject(root, "stratumCoinType", nvs_config_get_pool_coin_type(false));
    cJSON_AddStringToObject(root, "fallbackStratumCoinType", nvs_config_get_pool_coin_type(true));
    cJSON_AddStringToObject(root, "fallbackStratumURL", fallbackStratumURL);
    cJSON_AddNumberToObject(root, "fallbackStratumPort", nvs_config_get_u16(NVS_CONFIG_FALLBACK_STRATUM_PORT));
    cJSON_AddStringToObject(root, "fallbackStratumUser", fallbackStratumUser);
    cJSON_AddNumberToObject(root, "fallbackStratumSuggestedDifficulty", nvs_config_get_u16(NVS_CONFIG_FALLBACK_STRATUM_DIFFICULTY));
    cJSON_AddNumberToObject(root, "fallbackStratumExtranonceSubscribe", nvs_config_get_bool(NVS_CONFIG_FALLBACK_STRATUM_EXTRANONCE_SUBSCRIBE));
    cJSON_AddNumberToObject(root, "fallbackStratumTLS", nvs_config_get_u16(NVS_CONFIG_FALLBACK_STRATUM_TLS));
    cJSON_AddStringToObject(root, "fallbackStratumCert", fallbackStratumCert);
    cJSON_AddNumberToObject(root, "responseTime", GLOBAL_STATE->SYSTEM_MODULE.response_time);

    cJSON_AddStringToObject(root, "appVersion", app_version);
    cJSON_AddStringToObject(root, "version", esp_app_get_description()->version);
    cJSON_AddStringToObject(root, "axeOSVersion", axeOSVersion);

    cJSON_AddStringToObject(root, "idfVersion", esp_get_idf_version());
    char hardware_version[48] = {0};
    device_config_format_hardware_version(&GLOBAL_STATE->DEVICE_CONFIG, hardware_version, sizeof(hardware_version));
    cJSON_AddStringToObject(root, "boardVersion", hardware_version);
    cJSON_AddStringToObject(root, "resetReason", esp_reset_reason_to_string(esp_reset_reason()));
    cJSON_AddStringToObject(root, "runningPartition", esp_ota_get_running_partition()->label);

    cJSON_AddBoolToObject(root, "bindUser", nvs_config_get_bool(NVS_CONFIG_HTTP_SERVER_BIND_USER));
    cJSON_AddNumberToObject(root, "overheat_mode", nvs_config_get_bool(NVS_CONFIG_OVERHEAT_MODE));
    cJSON_AddNumberToObject(root, "overclockEnabled", nvs_config_get_bool(NVS_CONFIG_OVERCLOCK_ENABLED));
    cJSON_AddStringToObject(root, "display", display);
    cJSON_AddNumberToObject(root, "rotation", nvs_config_get_u16(NVS_CONFIG_ROTATION));
    cJSON_AddNumberToObject(root, "invertscreen", nvs_config_get_bool(NVS_CONFIG_INVERT_SCREEN));
    cJSON_AddNumberToObject(root, "displayTimeout", nvs_config_get_i32(NVS_CONFIG_DISPLAY_TIMEOUT));

    cJSON_AddNumberToObject(root, "autofanspeed", nvs_config_get_bool(NVS_CONFIG_AUTO_FAN_SPEED));

    cJSON_AddFloatToObject(root, "fanspeed", GLOBAL_STATE->POWER_MANAGEMENT_MODULE.fan_perc);
    cJSON_AddNumberToObject(root, "manualFanSpeed", nvs_config_get_u16(NVS_CONFIG_MANUAL_FAN_SPEED));
    cJSON_AddNumberToObject(root, "minFanSpeed", nvs_config_get_u16(NVS_CONFIG_MIN_FAN_SPEED));
    cJSON_AddNumberToObject(root, "temptarget", device_cfg.temp_target_c);
    cJSON_AddNumberToObject(root, "fanrpm", GLOBAL_STATE->POWER_MANAGEMENT_MODULE.fan_rpm);
    cJSON_AddNumberToObject(root, "fan2rpm", GLOBAL_STATE->POWER_MANAGEMENT_MODULE.fan2_rpm);

    cJSON_AddNumberToObject(root, "statsFrequency", nvs_config_get_u16(NVS_CONFIG_STATISTICS_FREQUENCY));

    cJSON_AddNumberToObject(root, "blockFound", GLOBAL_STATE->SYSTEM_MODULE.block_found);

    if (GLOBAL_STATE->SYSTEM_MODULE.power_fault > 0) {
        cJSON_AddStringToObject(root, "power_fault", VCORE_get_fault_string(GLOBAL_STATE));
    }

    if (GLOBAL_STATE->block_height > 0) {
        cJSON_AddNumberToObject(root, "blockHeight", GLOBAL_STATE->block_height);
        cJSON_AddStringToObject(root, "scriptsig", GLOBAL_STATE->scriptsig);
        cJSON_AddNumberToObject(root, "networkDifficulty", GLOBAL_STATE->network_nonce_diff);
    }

    cJSON *hashrate_monitor = cJSON_CreateObject();
    cJSON_AddItemToObject(root, "hashrateMonitor", hashrate_monitor);
    
    cJSON *asics_array = cJSON_CreateArray();
    cJSON_AddItemToObject(hashrate_monitor, "asics", asics_array);

    if (GLOBAL_STATE->HASHRATE_MONITOR_MODULE.is_initialized) {
        for (int asic_nr = 0; asic_nr < GLOBAL_STATE->DEVICE_CONFIG.family.asic_count; asic_nr++) {
            cJSON *asic = cJSON_CreateObject();
            cJSON_AddItemToArray(asics_array, asic);
            float total8c = GLOBAL_STATE->HASHRATE_MONITOR_MODULE.total_measurement[asic_nr].hashrate;
            float total = GLOBAL_STATE->HASHRATE_MONITOR_MODULE.primary_measurement[asic_nr].hashrate;

            cJSON_AddFloatToObject(asic, "total", total);
            if (GLOBAL_STATE->HASHRATE_MONITOR_MODULE.has_8c_diagnostics) {
                cJSON_AddFloatToObject(asic, "total8c", total8c);
            }

            int hash_domains = GLOBAL_STATE->DEVICE_CONFIG.family.asic.hash_domains;
            cJSON* hash_domain_array = cJSON_CreateArray();
            for (int domain_nr = 0; domain_nr < hash_domains; domain_nr++) {
                cJSON *hashrate = cJSON_CreateFloat(GLOBAL_STATE->HASHRATE_MONITOR_MODULE.domain_measurements[asic_nr][domain_nr].hashrate);
                cJSON_AddItemToArray(hash_domain_array, hashrate);
            }
            cJSON_AddItemToObject(asic, "domains", hash_domain_array);

            cJSON_AddNumberToObject(asic, "errorCount", GLOBAL_STATE->HASHRATE_MONITOR_MODULE.error_measurement[asic_nr].value);
            cJSON_AddNumberToObject(asic, "errorCountDelta", GLOBAL_STATE->HASHRATE_MONITOR_MODULE.error_measurement[asic_nr].delta);
        }
    }

    free(model);
    free(duid);
    free(ssid);
    free(hostname);
    free(stratumURL);
    free(fallbackStratumURL);
    free(stratumCert);
    free(fallbackStratumCert);
    free(stratumUser);
    free(fallbackStratumUser);
    free(display);

    esp_err_t res = HTTP_send_json(req, root, &system_info_prebuffer_len);

    cJSON_Delete(root);

    return res;
}

static esp_err_t GET_system_binding(httpd_req_t * req)
{
    cJSON *root = cJSON_CreateObject();
    if (root == NULL) {
        return ESP_ERR_NO_MEM;
    }

    cJSON_AddNumberToObject(root, "apEnabled", GLOBAL_STATE->SYSTEM_MODULE.ap_enabled);
    cJSON_AddBoolToObject(root, "bindUser", nvs_config_get_bool(NVS_CONFIG_HTTP_SERVER_BIND_USER));

    esp_err_t res = HTTP_send_json(req, root, &system_binding_prebuffer_len);
    cJSON_Delete(root);
    return res;
}

static esp_err_t GET_system_network_diagnostics(httpd_req_t *req)
{
    if (is_network_allowed(req) != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_401_UNAUTHORIZED, "Unauthorized");
    }

    httpd_resp_set_type(req, "application/json");
    if (set_cors_headers(req) != ESP_OK) {
        httpd_resp_send_500(req);
        return ESP_OK;
    }

    http_client_diagnostics_t *http_diag = heap_caps_calloc(1, sizeof(*http_diag), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    mqtt_client_diagnostics_t *mqtt_diag = heap_caps_calloc(1, sizeof(*mqtt_diag), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!http_diag || !mqtt_diag) {
        free(http_diag);
        free(mqtt_diag);
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Failed to allocate diagnostics snapshot");
    }
    (void)http_client_get_diagnostics(http_diag);
    (void)mqtt_client_get_diagnostics(mqtt_diag);

    cJSON *root = cJSON_CreateObject();
    cJSON *server = cJSON_CreateObject();
    cJSON *service = cJSON_CreateObject();
    cJSON *dns = cJSON_CreateObject();
    if (!root || !server || !service || !dns) {
        cJSON_Delete(root);
        cJSON_Delete(server);
        cJSON_Delete(service);
        cJSON_Delete(dns);
        free(http_diag);
        free(mqtt_diag);
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Failed to allocate diagnostics JSON");
    }

    cJSON_AddNumberToObject(server, "status", http_diag->status);
    cJSON_AddBoolToObject(server, "loginValid", http_diag->login_valid);
    cJSON_AddBoolToObject(server, "requestInflight", http_diag->request_inflight);
    cJSON_AddStringToObject(server, "lastOperation", http_diag->last_operation);
    cJSON_AddNumberToObject(server, "lastLoginMs", http_diag->last_login_ms);
    cJSON_AddNumberToObject(server, "lastUpdateMs", http_diag->last_update_ms);
    cJSON_AddNumberToObject(server, "nextUpdateMs", http_diag->next_update_ms);
    cJSON_AddNumberToObject(server, "lastHttpCode", http_diag->last_http_code);
    cJSON_AddNumberToObject(server, "lastErr", http_diag->last_err);
    cJSON_AddNumberToObject(server, "lastElapsedMs", http_diag->last_elapsed_ms);
    cJSON_AddNumberToObject(server, "consecutiveFailures", http_diag->consecutive_failures);
    cJSON_AddItemToObject(root, "server", server);

    cJSON_AddNumberToObject(service, "status", mqtt_diag->status);
    cJSON_AddNumberToObject(service, "health", mqtt_diag->health);
    cJSON_AddStringToObject(service, "clientId", mqtt_diag->client_id);
    cJSON_AddNumberToObject(service, "keepaliveS", mqtt_diag->keepalive_s);
    cJSON_AddNumberToObject(service, "reconnectMs", mqtt_diag->reconnect_ms);
    cJSON_AddNumberToObject(service, "pubTopicNum", mqtt_diag->pub_topic_num);
    cJSON_AddNumberToObject(service, "subTopicNum", mqtt_diag->sub_topic_num);
    cJSON_AddNumberToObject(service, "lastRxMs", mqtt_diag->last_rx_ms);
    cJSON_AddNumberToObject(service, "lastDisconnectErrno", mqtt_diag->last_disconnect_errno);
    cJSON_AddNumberToObject(service, "lastErrorType", mqtt_diag->last_error_type);
    cJSON_AddNumberToObject(service, "duplicateCmdCount", mqtt_diag->duplicate_cmd_count);
    cJSON_AddItemToObject(root, "service", service);

    cJSON_AddStringToObject(dns, "lastTarget", http_diag->dns_probe.last_target);
    cJSON_AddNumberToObject(dns, "lastProbeMs", http_diag->dns_probe.last_probe_ms);
    cJSON_AddNumberToObject(dns, "lastOkMs", http_diag->dns_probe.last_ok_ms);
    cJSON_AddNumberToObject(dns, "firstFailMs", http_diag->dns_probe.first_fail_ms);
    cJSON_AddNumberToObject(dns, "okCount", http_diag->dns_probe.ok_count);
    cJSON_AddNumberToObject(dns, "failCount", http_diag->dns_probe.fail_count);
    cJSON_AddItemToObject(root, "dns", dns);

    esp_err_t res = HTTP_send_json(req, root, &api_common_prebuffer_len);
    cJSON_Delete(root);
    free(http_diag);
    free(mqtt_diag);
    return res;
}

static esp_err_t GET_system_statistics(httpd_req_t * req)
{
    if (is_network_allowed(req) != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_401_UNAUTHORIZED, "Unauthorized");
    }

    httpd_resp_set_type(req, "application/json");

    // Set CORS headers
    if (set_cors_headers(req) != ESP_OK) {
        httpd_resp_send_500(req);
        return ESP_OK;
    }

    size_t bufLen = httpd_req_get_url_query_len(req) + 1;
    bool dataSelection[SRC_NONE] = {false};
    bool selectionCheck = false;

    // Check query parameters
    if (1 < bufLen) {
        char buf[bufLen];
        if (httpd_req_get_url_query_str(req, buf, bufLen) == ESP_OK) {
            char columns[bufLen];
            if (httpd_query_key_value(buf, "columns", columns, bufLen) == ESP_OK) {
                char * param = strtok(columns, ",");
                while (NULL != param) {
                    DataSource sourceParam = strToDataSource(param);
                    if (SRC_NONE != sourceParam) {
                        dataSelection[sourceParam] = true;
                        selectionCheck = true;
                    }
                    param = strtok(NULL, ",");
                }
            }
        }
    }

    if (!selectionCheck) {
        // Enable all
        for (int i = 0; i < SRC_NONE; i++) {
            dataSelection[i] = true;
        }
    }

    // Create object for statistics
    cJSON * root = cJSON_CreateObject();
    cJSON_AddNumberToObject(root, "currentTimestamp", (esp_timer_get_time() / 1000));

    cJSON * labelArray = cJSON_CreateArray();
    if (dataSelection[SRC_HASHRATE]) { cJSON_AddItemToArray(labelArray, cJSON_CreateString(STATS_LABEL_HASHRATE)); }
    if (dataSelection[SRC_HASHRATE_1m]) { cJSON_AddItemToArray(labelArray, cJSON_CreateString(STATS_LABEL_HASHRATE_1m)); }
    if (dataSelection[SRC_HASHRATE_10m]) { cJSON_AddItemToArray(labelArray, cJSON_CreateString(STATS_LABEL_HASHRATE_10m)); }
    if (dataSelection[SRC_HASHRATE_1h]) { cJSON_AddItemToArray(labelArray, cJSON_CreateString(STATS_LABEL_HASHRATE_1h)); }
    if (dataSelection[SRC_ERROR_PERCENTAGE]) { cJSON_AddItemToArray(labelArray, cJSON_CreateString(STATS_LABEL_ERROR_PERCENTAGE)); }
    if (dataSelection[SRC_ERROR_PERCENTAGE_AVG]) { cJSON_AddItemToArray(labelArray, cJSON_CreateString(STATS_LABEL_ERROR_PERCENTAGE_AVG)); }
    if (dataSelection[SRC_ERROR_PERCENTAGE_1m]) { cJSON_AddItemToArray(labelArray, cJSON_CreateString(STATS_LABEL_ERROR_PERCENTAGE_1m)); }
    if (dataSelection[SRC_ERROR_PERCENTAGE_10m]) { cJSON_AddItemToArray(labelArray, cJSON_CreateString(STATS_LABEL_ERROR_PERCENTAGE_10m)); }
    if (dataSelection[SRC_ASIC_TEMP]) { cJSON_AddItemToArray(labelArray, cJSON_CreateString(STATS_LABEL_ASIC_TEMP)); }
    if (dataSelection[SRC_VR_TEMP]) { cJSON_AddItemToArray(labelArray, cJSON_CreateString(STATS_LABEL_VR_TEMP)); }
    if (dataSelection[SRC_ASIC_VOLTAGE]) { cJSON_AddItemToArray(labelArray, cJSON_CreateString(STATS_LABEL_ASIC_VOLTAGE)); }
    if (dataSelection[SRC_VOLTAGE]) { cJSON_AddItemToArray(labelArray, cJSON_CreateString(STATS_LABEL_VOLTAGE)); }
    if (dataSelection[SRC_POWER]) { cJSON_AddItemToArray(labelArray, cJSON_CreateString(STATS_LABEL_POWER)); }
    if (dataSelection[SRC_CURRENT]) { cJSON_AddItemToArray(labelArray, cJSON_CreateString(STATS_LABEL_CURRENT)); }
    if (dataSelection[SRC_FAN_SPEED]) { cJSON_AddItemToArray(labelArray, cJSON_CreateString(STATS_LABEL_FAN_SPEED)); }
    if (dataSelection[SRC_FAN_RPM]) { cJSON_AddItemToArray(labelArray, cJSON_CreateString(STATS_LABEL_FAN_RPM)); }
    if (dataSelection[SRC_FAN2_RPM]) { cJSON_AddItemToArray(labelArray, cJSON_CreateString(STATS_LABEL_FAN2_RPM)); }
    if (dataSelection[SRC_WIFI_RSSI]) { cJSON_AddItemToArray(labelArray, cJSON_CreateString(STATS_LABEL_WIFI_RSSI)); }
    if (dataSelection[SRC_FREE_HEAP]) { cJSON_AddItemToArray(labelArray, cJSON_CreateString(STATS_LABEL_FREE_HEAP)); }
    if (dataSelection[SRC_RESPONSE_TIME]) { cJSON_AddItemToArray(labelArray, cJSON_CreateString(STATS_LABEL_RESPONSE_TIME)); }
    cJSON_AddItemToArray(labelArray, cJSON_CreateString(STATS_LABEL_TIMESTAMP));

    cJSON_AddItemToObject(root, "labels", labelArray);

    cJSON * statsArray = cJSON_AddArrayToObject(root, "statistics");
    struct StatisticsData statsData;
    uint16_t index = 0;

    while (getStatisticData(index++, &statsData)) {
        cJSON * valueArray = cJSON_CreateArray();
        if (dataSelection[SRC_HASHRATE]) { cJSON_AddItemToArray(valueArray, cJSON_CreateFloat(statsData.hashrate)); }
        if (dataSelection[SRC_HASHRATE_1m]) { cJSON_AddItemToArray(valueArray, cJSON_CreateFloat(statsData.hashrate_1m)); }
        if (dataSelection[SRC_HASHRATE_10m]) { cJSON_AddItemToArray(valueArray, cJSON_CreateFloat(statsData.hashrate_10m)); }
        if (dataSelection[SRC_HASHRATE_1h]) { cJSON_AddItemToArray(valueArray, cJSON_CreateFloat(statsData.hashrate_1h)); }
        if (dataSelection[SRC_ERROR_PERCENTAGE]) { cJSON_AddItemToArray(valueArray, cJSON_CreateFloat(statsData.errorPercentage)); }
        if (dataSelection[SRC_ERROR_PERCENTAGE_AVG]) { cJSON_AddItemToArray(valueArray, cJSON_CreateFloat(statsData.errorPercentageAvg)); }
        if (dataSelection[SRC_ERROR_PERCENTAGE_1m]) { cJSON_AddItemToArray(valueArray, cJSON_CreateFloat(statsData.errorPercentage1m)); }
        if (dataSelection[SRC_ERROR_PERCENTAGE_10m]) { cJSON_AddItemToArray(valueArray, cJSON_CreateFloat(statsData.errorPercentage10m)); }
        if (dataSelection[SRC_ASIC_TEMP]) { cJSON_AddItemToArray(valueArray, cJSON_CreateFloat(statsData.chipTemperature)); }
        if (dataSelection[SRC_VR_TEMP]) { cJSON_AddItemToArray(valueArray, cJSON_CreateFloat(statsData.vrTemperature)); }
        if (dataSelection[SRC_ASIC_VOLTAGE]) { cJSON_AddItemToArray(valueArray, cJSON_CreateNumber(statsData.coreVoltageActual)); }
        if (dataSelection[SRC_VOLTAGE]) { cJSON_AddItemToArray(valueArray, cJSON_CreateFloat(statsData.voltage)); }
        if (dataSelection[SRC_POWER]) { cJSON_AddItemToArray(valueArray, cJSON_CreateFloat(statsData.power)); }
        if (dataSelection[SRC_CURRENT]) { cJSON_AddItemToArray(valueArray, cJSON_CreateFloat(statsData.current)); }
        if (dataSelection[SRC_FAN_SPEED]) { cJSON_AddItemToArray(valueArray, cJSON_CreateFloat(statsData.fanSpeed)); }
        if (dataSelection[SRC_FAN_RPM]) { cJSON_AddItemToArray(valueArray, cJSON_CreateNumber(statsData.fanRPM)); }
        if (dataSelection[SRC_FAN2_RPM]) { cJSON_AddItemToArray(valueArray, cJSON_CreateNumber(statsData.fan2RPM)); }
        if (dataSelection[SRC_WIFI_RSSI]) { cJSON_AddItemToArray(valueArray, cJSON_CreateNumber(statsData.wifiRSSI)); }
        if (dataSelection[SRC_FREE_HEAP]) { cJSON_AddItemToArray(valueArray, cJSON_CreateNumber(statsData.freeHeap)); }
        if (dataSelection[SRC_RESPONSE_TIME]) { cJSON_AddItemToArray(valueArray, cJSON_CreateFloat(statsData.responseTime)); }
        cJSON_AddItemToArray(valueArray, cJSON_CreateNumber(statsData.timestamp));

        cJSON_AddItemToArray(statsArray, valueArray);
    }

    esp_err_t res = HTTP_send_json(req, root, &system_statistics_prebuffer_len);

    cJSON_Delete(root);

    return res;
}

esp_err_t POST_WWW_update(httpd_req_t * req)
{
    if (is_network_allowed(req) != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_401_UNAUTHORIZED, "Unauthorized");
    }

    wifi_mode_t mode;
    esp_wifi_get_mode(&mode);
    if (mode == WIFI_MODE_AP || mode == WIFI_MODE_APSTA)
    {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Not allowed in AP mode");
        return ESP_OK;
    }

    if (req->content_len <= 0) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Empty update file");
    }

    const esp_partition_t * www_partition =
        esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_SPIFFS, "www");
    if (www_partition == NULL) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "WWW partition not found");
        return ESP_OK;
    }

    // Don't attempt to write more than what can be stored in the partition
    if (req->content_len > www_partition->size) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "File provided is too large for device");
        return ESP_OK;
    }

    GLOBAL_STATE->SYSTEM_MODULE.is_firmware_update = true;
    GLOBAL_STATE->SYSTEM_MODULE.upgrade_report_to_server = false;
    snprintf(GLOBAL_STATE->SYSTEM_MODULE.firmware_update_filename, 20, "www.bin");
    snprintf(GLOBAL_STATE->SYSTEM_MODULE.firmware_update_status, 20, "Starting...");
    http_upgrade_report("downloading", 0, 0, req->content_len, 0);

    char buf[1000];
    int remaining = req->content_len;
    int recv_timeouts = 0;

    // Erase the entire www partition before writing.
    if (esp_partition_erase_range(www_partition, 0, www_partition->size) != ESP_OK) {
        snprintf(GLOBAL_STATE->SYSTEM_MODULE.firmware_update_status, 20, "Erase Error");
        http_upgrade_report("failed", -1, 0, req->content_len, 0);
        return http_upgrade_send_err_and_restart(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Erase Error");
    }

    while (remaining > 0) {
        int recv_len = httpd_req_recv(req, buf, MIN(remaining, sizeof(buf)));

        if (recv_len == HTTPD_SOCK_ERR_TIMEOUT) {
            recv_timeouts++;
            if (recv_timeouts >= UPGRADE_LOCAL_HTTP_RECV_TIMEOUT_MAX) {
                snprintf(GLOBAL_STATE->SYSTEM_MODULE.firmware_update_status, 20, "Timeout");
                http_upgrade_report("failed", -1, req->content_len - remaining, req->content_len, GLOBAL_STATE->SYSTEM_MODULE.upgrade_progress);
                return http_upgrade_send_err_and_restart(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Upload Timeout");
            }
            continue;
        } else if (recv_len <= 0) {
            snprintf(GLOBAL_STATE->SYSTEM_MODULE.firmware_update_status, 20, "Protocol Error");
            http_upgrade_report("failed", -1, req->content_len - remaining, req->content_len, GLOBAL_STATE->SYSTEM_MODULE.upgrade_progress);
            return http_upgrade_send_err_and_restart(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Protocol Error");
        }
        recv_timeouts = 0;

        if (esp_partition_write(www_partition, www_partition->size - remaining, (const void *) buf, recv_len) != ESP_OK) {
            snprintf(GLOBAL_STATE->SYSTEM_MODULE.firmware_update_status, 20, "Write Error");
            http_upgrade_report("failed", -1, req->content_len - remaining, req->content_len, GLOBAL_STATE->SYSTEM_MODULE.upgrade_progress);
            return http_upgrade_send_err_and_restart(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Write Error");
        }


        int written = req->content_len - remaining + recv_len;
        uint8_t percentage = (written * 100) / req->content_len;
        snprintf(GLOBAL_STATE->SYSTEM_MODULE.firmware_update_status, 20, "Working (%d%%)", percentage);
        http_upgrade_report("downloading", 0, written, req->content_len, percentage);

        remaining -= recv_len;
    }

    httpd_resp_sendstr(req, "WWW update complete\n");

    readAxeOSVersion();

    snprintf(GLOBAL_STATE->SYSTEM_MODULE.firmware_update_status, 20, "Finished...");
    http_upgrade_report("successed", 0, req->content_len, req->content_len, 100);
    vTaskDelay(1000 / portTICK_PERIOD_MS);
    http_upgrade_report("rebooting", 0, req->content_len, req->content_len, 100);
    ESP_LOGI(TAG, "Restarting System because of WWW update complete");
    SYSTEM_restart(GLOBAL_STATE);

    return ESP_OK;
}

/*
 * Handle OTA file upload
 */
esp_err_t POST_OTA_update(httpd_req_t * req)
{
    if (is_network_allowed(req) != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_401_UNAUTHORIZED, "Unauthorized");
    }

    wifi_mode_t mode;
    esp_wifi_get_mode(&mode);
    if (mode == WIFI_MODE_AP || mode == WIFI_MODE_APSTA)
    {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Not allowed in AP mode");
        return ESP_OK;
    }

    if (req->content_len <= 0) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Empty update file");
    }
    
    GLOBAL_STATE->SYSTEM_MODULE.is_firmware_update = true;
    GLOBAL_STATE->SYSTEM_MODULE.upgrade_report_to_server = false;
    snprintf(GLOBAL_STATE->SYSTEM_MODULE.firmware_update_filename, 20, "esp-miner.bin");
    snprintf(GLOBAL_STATE->SYSTEM_MODULE.firmware_update_status, 20, "Starting...");
    http_upgrade_report("downloading", 0, 0, req->content_len, 0);
    SYSTEM_prepare_for_sleep(GLOBAL_STATE, false);

    char buf[1000];
    esp_ota_handle_t ota_handle;
    int remaining = req->content_len;
    int recv_timeouts = 0;

    const esp_partition_t * ota_partition = esp_ota_get_next_update_partition(NULL);
    if (!ota_partition || esp_ota_begin(ota_partition, OTA_SIZE_UNKNOWN, &ota_handle) != ESP_OK) {
        snprintf(GLOBAL_STATE->SYSTEM_MODULE.firmware_update_status, 20, "OTA Begin Error");
        http_upgrade_report("failed", -1, 0, req->content_len, 0);
        return http_upgrade_send_err_and_restart(req, HTTPD_500_INTERNAL_SERVER_ERROR, "OTA Begin Error");
    }

    while (remaining > 0) {
        int recv_len = httpd_req_recv(req, buf, MIN(remaining, sizeof(buf)));

        // Timeout Error: Just retry
        if (recv_len == HTTPD_SOCK_ERR_TIMEOUT) {
            recv_timeouts++;
            if (recv_timeouts >= UPGRADE_LOCAL_HTTP_RECV_TIMEOUT_MAX) {
                snprintf(GLOBAL_STATE->SYSTEM_MODULE.firmware_update_status, 20, "Timeout");
                esp_ota_abort(ota_handle);
                http_upgrade_report("failed", -1, req->content_len - remaining, req->content_len, GLOBAL_STATE->SYSTEM_MODULE.upgrade_progress);
                return http_upgrade_send_err_and_restart(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Upload Timeout");
            }
            continue;

            // Serious Error: Abort OTA
        } else if (recv_len <= 0) {
            snprintf(GLOBAL_STATE->SYSTEM_MODULE.firmware_update_status, 20, "Protocol Error");
            esp_ota_abort(ota_handle);
            http_upgrade_report("failed", -1, req->content_len - remaining, req->content_len, GLOBAL_STATE->SYSTEM_MODULE.upgrade_progress);
            return http_upgrade_send_err_and_restart(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Protocol Error");
        }
        recv_timeouts = 0;

        // Successful Upload: Flash firmware chunk
        if (esp_ota_write(ota_handle, (const void *) buf, recv_len) != ESP_OK) {
            esp_ota_abort(ota_handle);
            snprintf(GLOBAL_STATE->SYSTEM_MODULE.firmware_update_status, 20, "Write Error");
            http_upgrade_report("failed", -1, req->content_len - remaining, req->content_len, GLOBAL_STATE->SYSTEM_MODULE.upgrade_progress);
            return http_upgrade_send_err_and_restart(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Write Error");
        }

        int written = req->content_len - remaining + recv_len;
        uint8_t percentage = (written * 100) / req->content_len;

        snprintf(GLOBAL_STATE->SYSTEM_MODULE.firmware_update_status, 20, "Working (%d%%)", percentage);
        http_upgrade_report("downloading", 0, written, req->content_len, percentage);

        remaining -= recv_len;
    }

    // Validate and switch to new OTA image and reboot
    if (esp_ota_end(ota_handle) != ESP_OK || esp_ota_set_boot_partition(ota_partition) != ESP_OK) {
        snprintf(GLOBAL_STATE->SYSTEM_MODULE.firmware_update_status, 20, "Validation Error");
        http_upgrade_report("failed", -1, req->content_len, req->content_len, 100);
        return http_upgrade_send_err_and_restart(req, HTTPD_500_INTERNAL_SERVER_ERROR, "Validation / Activation Error");
    }

    snprintf(GLOBAL_STATE->SYSTEM_MODULE.firmware_update_status, 20, "Rebooting...");
    http_upgrade_report("rebooting", 0, req->content_len, req->content_len, 100);

    httpd_resp_sendstr(req, "Firmware update complete, rebooting now!\n");
    ESP_LOGI(TAG, "Restarting System because of Firmware update complete");
    vTaskDelay(1000 / portTICK_PERIOD_MS);
    SYSTEM_restart(GLOBAL_STATE);

    return ESP_OK;
}

// HTTP Error (404) Handler - Redirects all requests to the root page
esp_err_t http_404_error_handler(httpd_req_t * req, httpd_err_code_t err)
{
    // Set status
    httpd_resp_set_status(req, "302 Temporary Redirect");
    // Redirect to the "/" root directory
    httpd_resp_set_hdr(req, "Location", "/");
    // iOS requires content in the response to detect a captive portal, simply redirecting is not sufficient.
    httpd_resp_send(req, "Redirect to the captive portal", HTTPD_RESP_USE_STRLEN);

    ESP_LOGI(TAG, "Redirecting to root");
    return ESP_OK;
}

esp_err_t start_rest_server(void * pvParameters)
{
    GLOBAL_STATE = (GlobalState *) pvParameters;
    
    // Initialize the ASIC API with the global state
    asic_api_init(GLOBAL_STATE);
    const char * base_path = "";

    bool enter_recovery = false;
    if (init_fs() != ESP_OK) {
        // Unable to initialize the web app filesystem.
        // Enter recovery mode
        enter_recovery = true;
    }

    REST_CHECK(base_path, "wrong base path", err);
    rest_server_context_t * rest_context = (rest_server_context_t *)heap_caps_malloc(sizeof(rest_server_context_t), MALLOC_CAP_SPIRAM);
    if (rest_context) memset(rest_context, 0, sizeof(rest_server_context_t));
    REST_CHECK(rest_context, "No memory for rest context", err);
    strlcpy(rest_context->base_path, base_path, sizeof(rest_context->base_path));

    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.uri_match_fn = httpd_uri_match_wildcard;
    config.stack_size = 8192;
    config.max_open_sockets = 20;
    config.max_uri_handlers = 39;
    config.close_fn = websocket_close_fn;
    config.lru_purge_enable = true;

    ESP_LOGI(TAG, "Starting HTTP Server");
    REST_CHECK(httpd_start(&server, &config) == ESP_OK, "Start server failed", err_start);

    httpd_uri_t recovery_explicit_get_uri = {
        .uri = "/recovery", 
        .method = HTTP_GET, 
        .handler = rest_recovery_handler, 
        .user_ctx = rest_context
    };
    httpd_register_uri_handler(server, &recovery_explicit_get_uri);
    
    // Register theme API endpoints
    ESP_ERROR_CHECK(register_theme_api_endpoints(server, rest_context));

    /* URI handler for fetching system info */
    httpd_uri_t system_info_get_uri = {
        .uri = "/api/system/info", 
        .method = HTTP_GET, 
        .handler = GET_system_info, 
        .user_ctx = rest_context
    };
    httpd_register_uri_handler(server, &system_info_get_uri);

    httpd_uri_t system_binding_get_uri = {
        .uri = "/api/system/binding",
        .method = HTTP_GET,
        .handler = GET_system_binding,
        .user_ctx = rest_context
    };
    httpd_register_uri_handler(server, &system_binding_get_uri);

    httpd_uri_t system_network_diagnostics_get_uri = {
        .uri = "/api/system/network-diagnostics",
        .method = HTTP_GET,
        .handler = GET_system_network_diagnostics,
        .user_ctx = rest_context
    };
    httpd_register_uri_handler(server, &system_network_diagnostics_get_uri);

    httpd_uri_t system_network_diagnostics_options_uri = {
        .uri = "/api/system/network-diagnostics",
        .method = HTTP_OPTIONS,
        .handler = handle_options_request,
        .user_ctx = NULL
    };
    httpd_register_uri_handler(server, &system_network_diagnostics_options_uri);

    /* URI handler for fetching system asic values */
    httpd_uri_t system_asic_get_uri = {
        .uri = "/api/system/asic", 
        .method = HTTP_GET, 
        .handler = GET_system_asic, 
        .user_ctx = rest_context
    };
    httpd_register_uri_handler(server, &system_asic_get_uri);

    /* URI handler for fetching system statistic values */
    httpd_uri_t system_statistics_get_uri = {
        .uri = "/api/system/statistics", 
        .method = HTTP_GET, 
        .handler = GET_system_statistics, 
        .user_ctx = rest_context
    };
    httpd_register_uri_handler(server, &system_statistics_get_uri);

    /* URI handler for WiFi scan */
    httpd_uri_t wifi_scan_get_uri = {
        .uri = "/api/system/wifi/scan",
        .method = HTTP_GET,
        .handler = GET_wifi_scan,
        .user_ctx = rest_context
    };
    httpd_register_uri_handler(server, &wifi_scan_get_uri);

    httpd_uri_t factory_start_final_test_uri = {
        .uri = "/api/v1/start_final_test", .method = HTTP_POST, 
        .handler = POST_factory_start_final_test, 
        .user_ctx = rest_context
    };
    httpd_register_uri_handler(server, &factory_start_final_test_uri);

    httpd_uri_t factory_start_final_test_options_uri = {
        .uri = "/api/v1/start_final_test", 
        .method = HTTP_OPTIONS, 
        .handler = handle_options_request, 
        .user_ctx = NULL
    };
    httpd_register_uri_handler(server, &factory_start_final_test_options_uri);

    httpd_uri_t factory_force_final_test_result_uri = {
        .uri = "/api/v1/stop_final_test", .method = HTTP_POST,
        .handler = POST_factory_force_final_test_result,
        .user_ctx = rest_context
    };
    httpd_register_uri_handler(server, &factory_force_final_test_result_uri);

    httpd_uri_t factory_force_final_test_result_options_uri = {
        .uri = "/api/v1/stop_final_test",
        .method = HTTP_OPTIONS,
        .handler = handle_options_request,
        .user_ctx = NULL
    };
    httpd_register_uri_handler(server, &factory_force_final_test_result_options_uri);

    httpd_uri_t factory_confirm_final_test_uri = {
        .uri = "/api/v1/confirm_final_test", .method = HTTP_POST,
        .handler = POST_factory_confirm_final_test,
        .user_ctx = rest_context
    };
    httpd_register_uri_handler(server, &factory_confirm_final_test_uri);

    httpd_uri_t factory_confirm_final_test_options_uri = {
        .uri = "/api/v1/confirm_final_test",
        .method = HTTP_OPTIONS,
        .handler = handle_options_request,
        .user_ctx = NULL
    };
    httpd_register_uri_handler(server, &factory_confirm_final_test_options_uri);

    httpd_uri_t v1_sn_get_uri = {
        .uri = "/api/v1/sn_get",
        .method = HTTP_GET,
        .handler = GET_sn_get,
        .user_ctx = rest_context
    };
    httpd_register_uri_handler(server, &v1_sn_get_uri);

    httpd_uri_t v1_sn_get_options_uri = {
        .uri = "/api/v1/sn_get",
        .method = HTTP_OPTIONS,
        .handler = handle_options_request,
        .user_ctx = NULL
    };
    httpd_register_uri_handler(server, &v1_sn_get_options_uri);

    httpd_uri_t v1_led_start_uri = {
        .uri = "/api/v1/led_start", .method = HTTP_POST, 
        .handler = POST_led_start, 
        .user_ctx = rest_context
    };
    httpd_register_uri_handler(server, &v1_led_start_uri);

    httpd_uri_t v1_led_start_options_uri = {
        .uri = "/api/v1/led_start", 
        .method = HTTP_OPTIONS, 
        .handler = handle_options_request, 
        .user_ctx = NULL
    };
    httpd_register_uri_handler(server, &v1_led_start_options_uri);

    httpd_uri_t v1_led_stop_uri = {
        .uri = "/api/v1/led_stop", .method = HTTP_POST, 
        .handler = POST_led_stop, 
        .user_ctx = rest_context
    };
    httpd_register_uri_handler(server, &v1_led_stop_uri);

    httpd_uri_t v1_led_stop_options_uri = {
        .uri = "/api/v1/led_stop", 
        .method = HTTP_OPTIONS, 
        .handler = handle_options_request, 
        .user_ctx = NULL
    };
    httpd_register_uri_handler(server, &v1_led_stop_options_uri);



    httpd_uri_t system_identify_uri = {
        .uri = "/api/system/identify", .method = HTTP_POST, 
        .handler = POST_identify, 
        .user_ctx = rest_context
    };
    httpd_register_uri_handler(server, &system_identify_uri);

    httpd_uri_t system_identify_options_uri = {
        .uri = "/api/system/identify", 
        .method = HTTP_OPTIONS, 
        .handler = handle_options_request, 
        .user_ctx = NULL
    };
    httpd_register_uri_handler(server, &system_identify_options_uri);

    httpd_uri_t system_restart_uri = {
        .uri = "/api/system/restart", .method = HTTP_POST, 
        .handler = POST_restart, 
        .user_ctx = rest_context
    };
    httpd_register_uri_handler(server, &system_restart_uri);

    httpd_uri_t system_restart_options_uri = {
        .uri = "/api/system/restart", 
        .method = HTTP_OPTIONS, 
        .handler = handle_options_request, 
        .user_ctx = NULL
    };
    httpd_register_uri_handler(server, &system_restart_options_uri);

    httpd_uri_t update_system_settings_uri = {
        .uri = "/api/system", 
        .method = HTTP_PATCH, 
        .handler = PATCH_update_settings, 
        .user_ctx = rest_context
    };
    httpd_register_uri_handler(server, &update_system_settings_uri);

    httpd_uri_t system_options_uri = {
        .uri = "/api/system",
        .method = HTTP_OPTIONS,
        .handler = handle_options_request,
        .user_ctx = NULL,
    };
    httpd_register_uri_handler(server, &system_options_uri);

    httpd_uri_t update_post_ota_firmware = {
        .uri = "/api/system/OTA", 
        .method = HTTP_POST, 
        .handler = POST_OTA_update, 
        .user_ctx = NULL
    };
    httpd_register_uri_handler(server, &update_post_ota_firmware);

    httpd_uri_t update_post_ota_www = {
        .uri = "/api/system/OTAWWW", 
        .method = HTTP_POST, 
        .handler = POST_WWW_update, 
        .user_ctx = NULL
    };
    httpd_register_uri_handler(server, &update_post_ota_www);

    httpd_uri_t ws = {
        .uri = "/api/ws", 
        .method = HTTP_GET, 
        .handler = websocket_handler, 
        .user_ctx = NULL, 
        .is_websocket = true
    };
    httpd_register_uri_handler(server, &ws);

    if (enter_recovery) {
        /* Make default route serve Recovery */
        httpd_uri_t recovery_implicit_get_uri = {
            .uri = "/*", .method = HTTP_GET, 
            .handler = rest_recovery_handler, 
            .user_ctx = rest_context
        };
        httpd_register_uri_handler(server, &recovery_implicit_get_uri);

    } else {
        httpd_uri_t api_common_uri = {
            .uri = "/api/*",
            .method = HTTP_ANY,
            .handler = rest_api_common_handler,
            .user_ctx = rest_context
        };
        httpd_register_uri_handler(server, &api_common_uri);
        /* URI handler for getting web server files */
        httpd_uri_t common_get_uri = {
            .uri = "/*", 
            .method = HTTP_GET, 
            .handler = rest_common_get_handler, 
            .user_ctx = rest_context
        };
        httpd_register_uri_handler(server, &common_get_uri);
    }

    httpd_register_err_handler(server, HTTPD_404_NOT_FOUND, http_404_error_handler);

    // Start websocket log handler thread
    xTaskCreateWithCaps(websocket_task, "websocket_task", 8192, server, 2, NULL, MALLOC_CAP_SPIRAM);

    // Start the DNS server that will redirect all queries to the softAP IP
    dns_server_config_t dns_config = DNS_SERVER_CONFIG_SINGLE("*" /* all A queries */, "WIFI_AP_DEF" /* softAP netif ID */);
    start_dns_server(&dns_config);

    return ESP_OK;
err_start:
    free(rest_context);
err:
    return ESP_FAIL;
}
