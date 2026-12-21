/*************************************************************************
 * File: tcp_handler.c
 * Desc: Lightweight HTTP/local JSON parsing and handler routing.
 ************************************************************************/

#include <string.h>
#include <stdlib.h>
#include <errno.h>
#include <stdbool.h>
#include <ctype.h>
#include <strings.h>
#include <stdio.h>
#include <stdint.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "cJSON.h"
#include "errcode.h"
#include "tcp_handler.h"
#include "request_guard.h"
#include "nvs_config.h"
#include "system.h"
#include "upgrade/upgrade_manager.h"

typedef struct _tcpHandlerType {
    uint8_t Type;
    uint32_t Tick;
    const char Path[64];
    tcpHandlerCmdFunc CmdFunc;
    tcpHandlerCmdFunc CmdExtraFunc;
    const char *Demo;
    uint8_t Status; /* 0 free, 1 busy */
    void *ExtraThrd; /* unused (mock) */
    char *ExtraValue; /* unused (mock) */
    tcpHandlerResult_t ExtraR; /* unused (mock) */
} tcpHandlerType_t;

static tcpHandlerResult_t doSupportFunc(const uint8_t type, const uint32_t tick, const char *path, const char *body);
static tcpHandlerResult_t doCmdFunc(const uint8_t type, const uint32_t tick, const char *path, const char *body);

/* extern concrete handlers implemented in handler/handler.c */
tcpHandlerResult_t doInfoFunc(const uint8_t, const uint32_t, const char *, const char *);
tcpHandlerResult_t doBindFunc(const uint8_t, const uint32_t, const char *, const char *);
tcpHandlerResult_t doSecretKeyFunc(const uint8_t, const uint32_t, const char *, const char *);
tcpHandlerResult_t doResetFunc(const uint8_t, const uint32_t, const char *, const char *);
tcpHandlerResult_t doScheduledFunc(const uint8_t, const uint32_t, const char *, const char *);
tcpHandlerResult_t doScheduledGetFunc(const uint8_t, const uint32_t, const char *, const char *);
tcpHandlerResult_t doPowerModeFunc(const uint8_t, const uint32_t, const char *, const char *);
tcpHandlerResult_t doSleepFunc(const uint8_t, const uint32_t, const char *, const char *);
tcpHandlerResult_t doPowerOffFunc(const uint8_t, const uint32_t, const char *, const char *);
tcpHandlerResult_t doPowerOnFunc(const uint8_t, const uint32_t, const char *, const char *);
tcpHandlerResult_t doPowerRestartFunc(const uint8_t, const uint32_t, const char *, const char *);
tcpHandlerResult_t doHeartFunc(const uint8_t, const uint32_t, const char *, const char *);
tcpHandlerResult_t doPoolsFunc(const uint8_t, const uint32_t, const char *, const char *);
tcpHandlerResult_t doPoolsGetFunc(const uint8_t, const uint32_t, const char *, const char *);
tcpHandlerResult_t doConfigSetFunc(const uint8_t, const uint32_t, const char *, const char *);
tcpHandlerResult_t doConfigGetFunc(const uint8_t, const uint32_t, const char *, const char *);
tcpHandlerResult_t doMinerRebootFunc(const uint8_t, const uint32_t, const char *, const char *);
tcpHandlerResult_t doMinerFactoryFunc(const uint8_t, const uint32_t, const char *, const char *);

/* Default supported endpoints (can be overridden by TCP_HANDLER_REGISTER) */
static tcpHandlerType_t s_handlerList[] = {
    {TH_TYPE_HTTP_GET, 0, "/api/v1/support",    doSupportFunc, NULL, "cmd /api/v1/support null", 0, NULL, NULL, {NULL, 0}},
    {TH_TYPE_HTTP_GET, 0, "/api/v1/info",       doInfoFunc,    NULL, "cmd /api/v1/info null",    0, NULL, NULL, {NULL, 0}},
    {TH_TYPE_HTTP_GET, 0, "/api/v1/secret_key", doSecretKeyFunc, NULL, "cmd /api/v1/secret_key null", 0, NULL, NULL, {NULL, 0}},
    {TH_TYPE_HTTP_POST,0, "/api/v1/bind",       doBindFunc,     NULL, "cmd /api/v1/bind json", 0, NULL, NULL, {NULL, 0}},
    {TH_TYPE_HTTP_POST,0, "/api/v1/reset",      doResetFunc,    NULL, "cmd /api/v1/reset null", 0, NULL, NULL, {NULL, 0}},
    {TH_TYPE_HTTP_POST,0, "/api/v1/power_mode", doPowerModeFunc,NULL, "cmd /api/v1/power_mode low", 0, NULL, NULL, {NULL, 0}},
    {TH_TYPE_HTTP_POST,0, "/api/v1/power_off",  doPowerOffFunc, NULL, "cmd /api/v1/power_off null", 0, NULL, NULL, {NULL, 0}},
    {TH_TYPE_HTTP_POST,0, "/api/v1/power_on",   doPowerOnFunc,  NULL, "cmd /api/v1/power_on null", 0, NULL, NULL, {NULL, 0}},
    {TH_TYPE_HTTP_POST,0, "/api/v1/power_restart", doPowerRestartFunc,  NULL, "cmd /api/v1/power_restart null", 0, NULL, NULL, {NULL, 0}},
    {TH_TYPE_HTTP_POST,0, "/api/v1/scheduled",  doScheduledFunc,     NULL, "cmd /api/v1/scheduled json", 0, NULL, NULL, {NULL, 0}},
    {TH_TYPE_HTTP_POST,0, "/api/v1/scheduled_get", doScheduledGetFunc,  NULL, "cmd /api/v1/scheduled_get json", 0, NULL, NULL, {NULL, 0}},
    {TH_TYPE_HTTP_GET, 0, "/api/v1/heart",      doHeartFunc,     NULL, "cmd /api/v1/heart null", 0, NULL, NULL, {NULL, 0}},
    {TH_TYPE_HTTP_POST,0, "/api/v1/led_start",  doCmdFunc,     NULL, "cmd /api/v1/led_start null", 0, NULL, NULL, {NULL, 0}},
    {TH_TYPE_HTTP_POST,0, "/api/v1/led_stop",   doCmdFunc,     NULL, "cmd /api/v1/led_stop null", 0, NULL, NULL, {NULL, 0}},
    {TH_TYPE_HTTP_POST,0, "/api/v1/sleep",      doSleepFunc,     NULL, "cmd /api/v1/sleep null", 0, NULL, NULL, {NULL, 0}},
    {TH_TYPE_HTTP_GET, 0, "/api/v1/time_get",   doCmdFunc,     NULL, "cmd /api/v1/time_get null", 0, NULL, NULL, {NULL, 0}},
    {TH_TYPE_HTTP_POST,0, "/api/v1/time_set",   doCmdFunc,     NULL, "cmd /api/v1/time_set json", 0, NULL, NULL, {NULL, 0}},
    {TH_TYPE_HTTP_GET, 0, "/api/v1/wifi_get",   doCmdFunc,     NULL, "cmd /api/v1/wifi_get null", 0, NULL, NULL, {NULL, 0}},
    {TH_TYPE_HTTP_POST,0, "/api/v1/wifi_set",   doCmdFunc,     NULL, "cmd /api/v1/wifi_set json", 0, NULL, NULL, {NULL, 0}},
    {TH_TYPE_HTTP_POST,0, "/api/v1/wifi_start", doCmdFunc,     NULL, "cmd /api/v1/wifi_start null", 0, NULL, NULL, {NULL, 0}},
    {TH_TYPE_HTTP_POST,0, "/api/v1/wifi_stop",  doCmdFunc,     NULL, "cmd /api/v1/wifi_stop null", 0, NULL, NULL, {NULL, 0}},
    {TH_TYPE_HTTP_POST,0, "/api/v1/upgrade",    doCmdFunc,     NULL, "cmd /api/v1/upgrade json", 0, NULL, NULL, {NULL, 0}},
    {TH_TYPE_HTTP_POST,0, "/api/v1/wifi_config_station", doCmdFunc, NULL, "cmd /api/v1/wifi_config_station json", 0, NULL, NULL, {NULL, 0}},
    {TH_TYPE_HTTP_POST,0, "/api/v1/wifi_config_softap",  doCmdFunc, NULL, "cmd /api/v1/wifi_config_softap json", 0, NULL, NULL, {NULL, 0}},
    {TH_TYPE_HTTP_POST,0, "/api/v1/wifi_config_station_", doCmdFunc, NULL, "cmd /api/v1/wifi_config_station_ json", 0, NULL, NULL, {NULL, 0}},
    {TH_TYPE_HTTP_POST,0, "/api/v1/wifi_config_softap_",  doCmdFunc, NULL, "cmd /api/v1/wifi_config_softap_ json", 0, NULL, NULL, {NULL, 0}},
    {TH_TYPE_HTTP_POST,0, "/api/v1/pools",      doPoolsFunc,     NULL, "cmd /api/v1/pools json", 0, NULL, NULL, {NULL, 0}},
    {TH_TYPE_HTTP_POST,0, "/api/v1/pools_get",  doPoolsGetFunc,     NULL, "cmd /api/v1/pools_get json", 0, NULL, NULL, {NULL, 0}},
    {TH_TYPE_HTTP_POST,0, "/api/v1/config_set", doConfigSetFunc, NULL, "cmd /api/v1/config_set json-object", 0, NULL, NULL, {NULL, 0}},
    {TH_TYPE_HTTP_POST,0, "/api/v1/config_get", doConfigGetFunc, NULL, "cmd /api/v1/config_get json-array", 0, NULL, NULL, {NULL, 0}},
    {TH_TYPE_HTTP_GET, 0, "/local/product/duid", doCmdFunc,     NULL, "cmd /local/product/duid null", 0, NULL, NULL, {NULL, 0}},
    {TH_TYPE_HTTP_GET, 0, "/local/product/pn1",  doCmdFunc,     NULL, "cmd /local/product/pn1 null", 0, NULL, NULL, {NULL, 0}},
    {TH_TYPE_HTTP_POST,0, "/local/miner/reboot", doMinerRebootFunc,    NULL, "cmd /local/miner/reboot null", 0, NULL, NULL, {NULL, 0}},
    {TH_TYPE_HTTP_POST,0, "/local/miner/factory", doMinerFactoryFunc,   NULL, "cmd /local/miner/factory null", 0, NULL, NULL, {NULL, 0}},
};

static inline uint32_t th_now_tick(void) {
    return (uint32_t)(esp_timer_get_time() / 1000ULL);
}

static bool th_json_u32(cJSON *item, uint32_t *out)
{
    if (!cJSON_IsNumber(item) || !out) {
        return false;
    }
    double value = item->valuedouble;
    if (value < 0 || value > UINT32_MAX) {
        return false;
    }
    uint32_t parsed = (uint32_t)value;
    if ((double)parsed != value) {
        return false;
    }
    *out = parsed;
    return true;
}

static const char *http_status_text(int code)
{
    switch (code) {
        case 200: return "OK";
        case 204: return "No Content";
        default:  return "OK";
    }
}

char *tcp_payload_to_http_response(const char *json, int status_code)
{
    if (!json) return NULL;

    const char *status_text = http_status_text(status_code);
    const char *tpl =
        "HTTP/1.1 %d %s\r\n"
        "Content-Type: application/json\r\n"
        "Access-Control-Allow-Origin: *\r\n"
        "Connection: close\r\n"
        "Content-Length: %d\r\n"
        "\r\n"
        "%s";

    int len = snprintf(NULL, 0, tpl, status_code, status_text, (int)strlen(json), json);
    char *resp = (char *)malloc(len + 1);
    if (!resp) return NULL;
    snprintf(resp, len + 1, tpl, status_code, status_text, (int)strlen(json), json);
    return resp;
}

char *tcp_json_to_http_response(cJSON *body, int status_code)
{
    char *json = cJSON_PrintUnformatted(body);
    if (!json) return NULL;

    char *resp = tcp_payload_to_http_response(json, status_code);
    free(json);
    return resp;
}

int tcpHandlerParseHttpRequest(const char *buf, size_t len, tcp_handler_request_t *req)
{
    memset(req, 0, sizeof(*req));
    req->tick = th_now_tick();

    const char *p = strstr(buf, " ");
    if (!p) return TCP_HTTP_PARSE_INCOMPLETE;
    if ((size_t)(p - buf) >= sizeof(req->method)) return TCP_HTTP_PARSE_INVALID;
    memcpy(req->method, buf, p - buf);
    req->method[p - buf] = '\0';

    const char *path_beg = p + 1;
    const char *path_end = strstr(path_beg, " ");
    if (!path_end) return TCP_HTTP_PARSE_INCOMPLETE;
    size_t path_len = (size_t)(path_end - path_beg);
    if (path_len >= sizeof(req->path)) return TCP_HTTP_PARSE_INVALID;
    memcpy(req->path, path_beg, path_len);
    req->path[path_len] = '\0';

    const char *hdr_end = strstr(buf, "\r\n\r\n");
    if (!hdr_end) return TCP_HTTP_PARSE_INCOMPLETE;

    size_t content_len = 0;
    bool content_len_seen = false;
    const char *hbeg = buf;
    const char *hend = hdr_end;
    while (hbeg < hend) {
        const char *nl = strstr(hbeg, "\r\n");
        if (!nl || nl > hend) break;
        size_t hlen = (size_t)(nl - hbeg);
        if (hlen >= 15 && strncasecmp(hbeg, "Content-Length:", 15) == 0) {
            if (content_len_seen) return TCP_HTTP_PARSE_INVALID;
            const char *q = hbeg + 15;
            while (q < nl && isspace((unsigned char)*q)) q++;
            if (q == nl || !isdigit((unsigned char)*q)) return TCP_HTTP_PARSE_INVALID;
            char *parse_end = NULL;
            errno = 0;
            unsigned long parsed = strtoul(q, &parse_end, 10);
            while (parse_end < nl && isspace((unsigned char)*parse_end)) parse_end++;
            if (errno != 0 || parse_end == q || parse_end != nl || parsed >= sizeof(req->body)) {
                return TCP_HTTP_PARSE_INVALID;
            }
            content_len = (size_t)parsed;
            content_len_seen = true;
        }
        hbeg = nl + 2;
    }

    const char *body_ptr = hdr_end + 4;
    size_t header_size = (size_t)(body_ptr - buf);
    if (header_size > len) return TCP_HTTP_PARSE_INCOMPLETE;
    size_t have = len - header_size;
    if (have < content_len) return TCP_HTTP_PARSE_INCOMPLETE;
    if (content_len > 0) memcpy(req->body, body_ptr, content_len);
    req->body[content_len] = '\0';

    if (!strcmp(req->method, "GET")) req->type = TH_TYPE_HTTP_GET;
    else if (!strcmp(req->method, "POST")) req->type = TH_TYPE_HTTP_POST;
    else if (!strcmp(req->method, "OPTIONS")) req->type = TH_TYPE_HTTP_OPTIONS;
    else return TCP_HTTP_PARSE_INVALID;

    return TCP_HTTP_PARSE_COMPLETE;
}

cJSON *tcp_createJsonHead(const char *path, const uint32_t tick)
{
    cJSON *obj = cJSON_CreateObject();
    if (obj) {
        cJSON_AddItemToObject(obj, "path", cJSON_CreateString(path));
        cJSON_AddItemToObject(obj, "tick", cJSON_CreateNumber(tick));
    }
    return obj;
}

static tcpHandlerType_t *find_handler(const char *path)
{
    for (size_t i = 0; i < sizeof(s_handlerList)/sizeof(s_handlerList[0]); ++i) {
        if (strlen(s_handlerList[i].Path) == strlen(path) && strcmp(s_handlerList[i].Path, path) == 0)
            return &s_handlerList[i];
    }
    return NULL;
}

static const char *TAG_TCPH = "tcp_handler";
static GlobalState *s_global_state = NULL;

void tcp_handler_set_global_state(GlobalState *state)
{
    s_global_state = state;
}

GlobalState *tcp_handler_get_global_state(void)
{
    return s_global_state;
}

static tcpHandlerResult_t doSupportFunc(const uint8_t type, const uint32_t tick, const char *path, const char *body)
{
    tcpHandlerResult_t R = (tcpHandlerResult_t){0};
    cJSON *obj = tcp_createJsonHead(path, tick ? tick : th_now_tick());
    if (!obj) return R;
    cJSON_AddItemToObject(obj, "code", cJSON_CreateNumber(ERR_OK));
    cJSON *array = cJSON_CreateArray();
    if (array) {
        for (size_t i = 0; i < sizeof(s_handlerList)/sizeof(s_handlerList[0]); ++i) {
            cJSON *o = cJSON_CreateObject();
            if (!o) continue;
            cJSON_AddItemToObject(o, "Path", cJSON_CreateString(s_handlerList[i].Path));
            cJSON_AddItemToObject(o, "Demo", cJSON_CreateString(s_handlerList[i].Demo));
            cJSON_AddItemToArray(array, o);
        }
        cJSON_AddItemToObject(obj, "Support", array);
    }
    if (type == TH_TYPE_HTTP_GET || type == TH_TYPE_HTTP_POST) R.Result = tcp_json_to_http_response(obj, 200);
    else R.Result = cJSON_PrintUnformatted(obj);
    R.Size = R.Result ? strlen(R.Result) : 0;
    cJSON_Delete(obj);
    return R;
}

static void add_network_json(cJSON *obj)
{
    if (!obj) {
        return;
    }
    cJSON *net = cJSON_CreateObject();
    if (!net) {
        return;
    }
    char *ssid = nvs_config_get_string(NVS_CONFIG_WIFI_SSID);
    char *psk = nvs_config_get_string(NVS_CONFIG_WIFI_PASS);
    cJSON_AddItemToObject(net, "WorkMode", cJSON_CreateNumber(2));
    cJSON_AddItemToObject(net, "ap_ssid", cJSON_CreateString("QX-MINER"));
    cJSON_AddItemToObject(net, "ap_psk", cJSON_CreateString("qixintech"));
    cJSON_AddItemToObject(net, "ap_keymgmt", cJSON_CreateString("WPA-PSK"));
    cJSON_AddItemToObject(net, "station_ssid", cJSON_CreateString(ssid ? ssid : ""));
    cJSON_AddItemToObject(net, "station_psk", cJSON_CreateString(request_guard_masked(psk)));
    cJSON_AddItemToObject(net, "station_keymgmt", cJSON_CreateString("WPA-PSK"));
    if (ssid) free(ssid);
    if (psk) free(psk);
    cJSON_AddItemToObject(obj, "network", net);
}

static void parse_wifi_cfg_string_and_save(const char *cfg)
{
    if (!cfg || !strstr(cfg, "WIFI:")) {
        return;
    }
    const char *s = strstr(cfg, "S:");
    const char *p = strstr(cfg, "P:");
    if (s) {
        s += 2;
        const char *end = strchr(s, ';');
        if (end && end > s) {
            size_t n = (size_t)(end - s);
            char ssid[128] = {0};
            if (n >= sizeof(ssid)) n = sizeof(ssid) - 1;
            memcpy(ssid, s, n);
            nvs_config_set_string(NVS_CONFIG_WIFI_SSID, ssid);
        }
    }
    if (p) {
        p += 2;
        const char *end = strchr(p, ';');
        if (end && end > p) {
            size_t n = (size_t)(end - p);
            char pass[128] = {0};
            if (n >= sizeof(pass)) n = sizeof(pass) - 1;
            memcpy(pass, p, n);
            if (!request_guard_is_mask(pass)) {
                nvs_config_set_string(NVS_CONFIG_WIFI_PASS, pass);
            }
        }
    }
}

static tcpHandlerResult_t doCmdFunc(const uint8_t type, const uint32_t tick, const char *path, const char *body)
{
    tcpHandlerResult_t R = (tcpHandlerResult_t){0};
    cJSON *obj = tcp_createJsonHead(path, tick ? tick : th_now_tick());
    if (!obj) return R;
    cJSON_AddItemToObject(obj, "code", cJSON_CreateNumber(ERR_OK));
    cJSON_AddItemToObject(obj, "msg", cJSON_CreateString(err_str(ERR_OK)));
    if (!strcmp(path, "/api/v1/time_get")) {
        char *tz = nvs_config_get_string(NVS_CONFIG_COMMON_TIMEZONE);
        char *ntp_server = nvs_config_get_string(NVS_CONFIG_COMMON_NTP_SERVER);
        cJSON_AddItemToObject(obj, "UtcTime", cJSON_CreateNumber((double)(th_now_tick() / 1000ULL)));
        cJSON_AddItemToObject(obj, "TimeArea", cJSON_CreateString(tz ? tz : "UTC"));
        cJSON_AddItemToObject(obj, "NtpServer", cJSON_CreateString(ntp_server ? ntp_server : ""));
        if (tz) free(tz);
        if (ntp_server) free(ntp_server);
    } else if (!strcmp(path, "/api/v1/time_set")) {
        cJSON *in = body ? cJSON_Parse(body) : NULL;
        if (in) {
            cJSON *time_area = cJSON_GetObjectItem(in, "TimeArea");
            cJSON *timezone = cJSON_GetObjectItem(in, "timezone");
            cJSON *ntp_server = cJSON_GetObjectItem(in, "NtpServer");
            if (!ntp_server) {
                ntp_server = cJSON_GetObjectItem(in, "ntp_server");
            }
            if (cJSON_IsString(time_area) && time_area->valuestring) {
                nvs_config_set_string(NVS_CONFIG_COMMON_TIMEZONE, time_area->valuestring);
            } else if (cJSON_IsString(timezone) && timezone->valuestring) {
                nvs_config_set_string(NVS_CONFIG_COMMON_TIMEZONE, timezone->valuestring);
            }
            if (cJSON_IsString(ntp_server) && ntp_server->valuestring) {
                nvs_config_set_string(NVS_CONFIG_COMMON_NTP_SERVER, ntp_server->valuestring);
            }
            cJSON_Delete(in);
        }
    } else if (!strcmp(path, "/api/v1/wifi_get")) {
        add_network_json(obj);
    } else if (!strcmp(path, "/api/v1/wifi_set")) {
        cJSON *in = body ? cJSON_Parse(body) : NULL;
        if (in) {
            cJSON *ssid = cJSON_GetObjectItem(in, "station_ssid");
            cJSON *psk = cJSON_GetObjectItem(in, "station_psk");
            if (cJSON_IsString(ssid) && ssid->valuestring) {
                nvs_config_set_string(NVS_CONFIG_WIFI_SSID, ssid->valuestring);
            }
            if (cJSON_IsString(psk) && psk->valuestring && !request_guard_is_mask(psk->valuestring)) {
                nvs_config_set_string(NVS_CONFIG_WIFI_PASS, psk->valuestring);
            }
            cJSON_Delete(in);
        }
        add_network_json(obj);
    } else if (!strcmp(path, "/api/v1/wifi_config_station") ||
               !strcmp(path, "/api/v1/wifi_config_station_")) {
        if (body && body[0]) {
            if (body[0] == '{') {
                cJSON *in = cJSON_Parse(body);
                if (in) {
                    cJSON *cfg = cJSON_GetObjectItem(in, "wifi");
                    if (cJSON_IsString(cfg) && cfg->valuestring) {
                        parse_wifi_cfg_string_and_save(cfg->valuestring);
                    }
                    cJSON_Delete(in);
                }
            } else {
                parse_wifi_cfg_string_and_save(body);
            }
        }
    } else if (!strcmp(path, "/api/v1/wifi_start") ||
               !strcmp(path, "/api/v1/wifi_stop")) {
        cJSON_AddItemToObject(obj, "status", cJSON_CreateString("ok"));
    } else if (!strcmp(path, "/api/v1/led_start")) {
        if (s_global_state) {
            SYSTEM_set_identify(&s_global_state->SYSTEM_MODULE, true);
        }
        cJSON_AddItemToObject(obj, "led_status", cJSON_CreateString("flash"));
    } else if (!strcmp(path, "/api/v1/led_stop")) {
        if (s_global_state) {
            SYSTEM_set_identify(&s_global_state->SYSTEM_MODULE, false);
        }
        cJSON_AddItemToObject(obj, "led_status", cJSON_CreateString("normal"));
    } else if (!strcmp(path, "/api/v1/upgrade")) {
        cJSON *in = body ? cJSON_Parse(body) : NULL;
        upgrade_image_info_t upg;
        int code = ERR_INVALID_PARAM;
        memset(&upg, 0, sizeof(upg));
        if (in && upgrade_info_parse_from_param(in, &upg)) {
            code = upgrade_manager_trigger(s_global_state, &upg);
            if (code == ERR_BUSY) {
                ESP_LOGW(TAG_TCPH, "upgrade trigger busy");
            } else if (code != ERR_OK) {
                ESP_LOGW(TAG_TCPH, "upgrade trigger failed rc=%d", code);
            }
        }
        if (in) {
            cJSON_Delete(in);
        }
        cJSON_ReplaceItemInObject(obj, "code", cJSON_CreateNumber(code));
        cJSON_ReplaceItemInObject(obj, "msg", cJSON_CreateString(err_str(code)));
        if (code == ERR_OK) {
            cJSON *upgrade = cJSON_CreateObject();
            if (upgrade) {
                cJSON_AddItemToObject(upgrade, "status", cJSON_CreateString("downloading"));
                cJSON_AddItemToObject(upgrade, "progress", cJSON_CreateNumber(0));
                cJSON_AddItemToObject(obj, "upgrade", upgrade);
            }
        }
    } else if (!strcmp(path, "/local/product/duid")) {
        char *duid = nvs_config_get_string(NVS_CONFIG_DUID);
        cJSON_AddItemToObject(obj, "duid", cJSON_CreateString(duid ? duid : ""));
        if (duid) free(duid);
    } else if (!strcmp(path, "/local/product/pn1")) {
        char *pn = nvs_config_get_string(NVS_CONFIG_PN);
        cJSON_AddItemToObject(obj, "pn", cJSON_CreateString(pn ? pn : ""));
        if (pn) free(pn);
    }

    if (type == TH_TYPE_HTTP_GET || type == TH_TYPE_HTTP_POST) R.Result = tcp_json_to_http_response(obj, 200);
    else R.Result = cJSON_PrintUnformatted(obj);
    R.Size = R.Result ? strlen(R.Result) : 0;
    cJSON_Delete(obj);
    return R;
}

tcpHandlerResult_t tcpHandlerDoFunc(tcp_handler_request_t *req)
{
    tcpHandlerResult_t R = (tcpHandlerResult_t){0};
    ESP_LOGI(TAG_TCPH, "dispatch path=%s type=%u", req->path, (unsigned)req->type);
    tcpHandlerType_t *h = find_handler(req->path);
    if (h && req->type == TH_TYPE_HTTP_GET && h->Type != TH_TYPE_HTTP_GET) {
        /* a GET request reaches the commands that the table lists for GET */
        static const char not_allowed[] =
            "HTTP/1.1 405 Method Not Allowed\r\n"
            "Allow: POST, OPTIONS\r\n"
            "Connection: close\r\n"
            "Content-Length: 0\r\n\r\n";
        ESP_LOGW(TAG_TCPH, "GET is not accepted for path=%s", req->path);
        R.Result = strdup(not_allowed);
        R.Size = R.Result ? sizeof(not_allowed) - 1 : 0;
        return R;
    }
    if (h && h->CmdFunc) {
        h->Status = 1;
        R = h->CmdFunc(req->type, req->tick, req->path, req->body);
        h->Status = 0;
        return R;
    }
    ESP_LOGW(TAG_TCPH, "no handler for path=%s", req->path);
    cJSON *obj = tcp_createJsonHead(req->path, req->tick);
    if (obj) {
        cJSON_AddItemToObject(obj, "code", cJSON_CreateNumber(ERR_INVALID_PARAM));
        cJSON_AddItemToObject(obj, "msg", cJSON_CreateString(err_str(ERR_INVALID_PARAM)));
        if (req->type == TH_TYPE_HTTP_GET || req->type == TH_TYPE_HTTP_POST) R.Result = tcp_json_to_http_response(obj, 200);
        else R.Result = cJSON_PrintUnformatted(obj);
        R.Size = R.Result ? strlen(R.Result) : 0;
        cJSON_Delete(obj);
    }
    return R;
}

tcpHandlerResult_t tcpHandlerDoParsedHttpRequest(tcp_handler_request_t *req)
{
    tcpHandlerResult_t R = (tcpHandlerResult_t){0};
    if (req->type == TH_TYPE_HTTP_OPTIONS) {
        const char *resp =
            "HTTP/1.1 204 No Content\r\n"
            "Access-Control-Allow-Origin: *\r\n"
            "Access-Control-Allow-Methods: GET, POST, OPTIONS\r\n"
            "Access-Control-Allow-Headers: Content-Type\r\n"
            "Connection: close\r\n"
            "Content-Length: 0\r\n\r\n";
        R.Result = strdup(resp);
        R.Size = strlen(resp);
        return R;
    }
    /* Align with net_service: for POST, expect JSON with duid/cmd/tick/param */
    if (req->type == TH_TYPE_HTTP_POST) {
        cJSON *parse = cJSON_Parse(req->body);
        if (parse) {
            cJSON *duid = cJSON_GetObjectItem(parse, "duid");
            cJSON *path = cJSON_GetObjectItem(parse, "cmd");
            cJSON *tick = cJSON_GetObjectItem(parse, "tick");
            cJSON *param = cJSON_GetObjectItem(parse, "param");
            char *local_duid = nvs_config_get_string(NVS_CONFIG_DUID);
            bool duid_ok = false;
            if (cJSON_IsString(duid) && duid->valuestring && local_duid && strcmp(duid->valuestring, local_duid) == 0) {
                duid_ok = true;
            }
            if (!duid_ok) {
                cJSON *obj = tcp_createJsonHead(req->path, req->tick ? req->tick : th_now_tick());
                if (obj) {
                    cJSON_AddItemToObject(obj, "code", cJSON_CreateNumber(ERR_PACKET_INVALID));
                    cJSON_AddItemToObject(obj, "msg", cJSON_CreateString(err_str(ERR_PACKET_INVALID)));
                    R.Result = tcp_json_to_http_response(obj, 200);
                    R.Size = R.Result ? strlen(R.Result) : 0;
                    cJSON_Delete(obj);
                }
                if (local_duid) free(local_duid);
                cJSON_Delete(parse);
                return R;
            }
            if (local_duid) free(local_duid);
            if (path && cJSON_IsString(path)) {
                uint32_t parsed_tick = th_now_tick();
                if (tick && !th_json_u32(tick, &parsed_tick)) {
                    cJSON *obj = tcp_createJsonHead(req->path, req->tick ? req->tick : th_now_tick());
                    if (obj) {
                        cJSON_AddItemToObject(obj, "code", cJSON_CreateNumber(ERR_INVALID_PARAM));
                        cJSON_AddItemToObject(obj, "msg", cJSON_CreateString(err_str(ERR_INVALID_PARAM)));
                        R.Result = tcp_json_to_http_response(obj, 200);
                        R.Size = R.Result ? strlen(R.Result) : 0;
                        cJSON_Delete(obj);
                    }
                    cJSON_Delete(parse);
                    return R;
                }
                memset(req->path, 0, sizeof(req->path));
                snprintf(req->path, sizeof(req->path), "%s", path->valuestring);
                char *param_str = NULL;
                if (param) {
                    if (cJSON_IsString(param)) param_str = param->valuestring;
                    else param_str = cJSON_PrintUnformatted(param);
                }
                memset(req->body, 0, sizeof(req->body));
                if (param_str) {
                    snprintf(req->body, sizeof(req->body), "%s", param_str);
                    if (param_str != (param ? param->valuestring : NULL)) free(param_str);
                }
                req->tick = parsed_tick;
                cJSON_Delete(parse);
                return tcpHandlerDoFunc(req);
            }
            cJSON_Delete(parse);
        }
    }
    return tcpHandlerDoFunc(req);
}

tcpHandlerResult_t tcpHandlerDoFuncByHttpString(const char *String)
{
    tcp_handler_request_t req = {0};
    if (tcpHandlerParseHttpRequest(String, strlen(String), &req) != TCP_HTTP_PARSE_COMPLETE) {
        return (tcpHandlerResult_t){0};
    }
    return tcpHandlerDoParsedHttpRequest(&req);
}

int8_t tcpHandlerReplaceFunc(const char *path, tcpHandlerCmdFunc CmdFunc, tcpHandlerCmdFunc CmdExtraFunc)
{
    tcpHandlerType_t *h = find_handler(path);
    if (h) {
        h->CmdFunc = CmdFunc;
        h->CmdExtraFunc = CmdExtraFunc;
        return 0;
    }
    return -1;
}

void tcpHandlerClearExtra(void)
{
    (void)0; /* no async extras in mock */
}
