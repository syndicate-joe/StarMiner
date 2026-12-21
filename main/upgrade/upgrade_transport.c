#include "upgrade/upgrade_transport.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "esp_log.h"
#include "esp_timer.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "upgrade/upgrade_config.h"
#include "errcode.h"

#ifdef CONFIG_MBEDTLS_CERTIFICATE_BUNDLE
#include "esp_crt_bundle.h"
#endif

static const char *TAG = "upgrade_transport";

static bool parse_total_from_content_range(const char *content_range, int *total_len)
{
    if (!content_range || !total_len) {
        return false;
    }
    const char *slash = strchr(content_range, '/');
    if (!slash || *(slash + 1) == '\0') {
        return false;
    }
    if (*(slash + 1) == '*') {
        return false;
    }
    long v = strtol(slash + 1, NULL, 10);
    if (v <= 0 || v > INT32_MAX) {
        return false;
    }
    *total_len = (int)v;
    return true;
}

void tls_http_conn_close(tls_http_conn_t *conn)
{
    if (!conn) {
        return;
    }
    if (conn->tls) {
        esp_tls_conn_destroy(conn->tls);
        conn->tls = NULL;
    }
    conn->host[0] = '\0';
    conn->port = 0;
}

int upgrade_probe_https_range_total(const char *url,
                                    const char *label,
                                    char *host,
                                    size_t host_len,
                                    int *port,
                                    char *path,
                                    size_t path_len,
                                    int min_total_len,
                                    int *total_len,
                                    int *got)
{
    if (total_len) {
        *total_len = 0;
    }
    if (got) {
        *got = 0;
    }
    if (!url || !host || !port || !path || !total_len) {
        return ERR_INVALID_PARAM;
    }
    const char *probe_label = label ? label : "HTTPS";
    if (!upgrade_parse_https_url(url, host, host_len, port, path, path_len)) {
        ESP_LOGE(TAG, "invalid %s upgrade url for tls range", probe_label);
        return ERR_INVALID_PARAM;
    }

    unsigned char *probe_buf = (unsigned char *)heap_caps_malloc(UPGRADE_RANGE_PROBE_STEP, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!probe_buf) {
        probe_buf = (unsigned char *)heap_caps_malloc(UPGRADE_RANGE_PROBE_STEP, MALLOC_CAP_8BIT);
    }
    if (!probe_buf) {
        return ERR_NO_MEMORY;
    }

    tls_http_conn_t conn = {0};
    int status = -1;
    int total = 0;
    int received = 0;
    int ret = ERR_COMM_RECV_FAIL;
    for (int attempt = 1; attempt <= UPGRADE_RANGE_MAX_RETRIES; ++attempt) {
        status = -1;
        total = 0;
        received = 0;
        ret = tls_http_fetch_range_block(url,
                                         &conn,
                                         host,
                                         *port,
                                         path,
                                         0,
                                         0,
                                         probe_buf,
                                         UPGRADE_RANGE_PROBE_STEP,
                                         &received,
                                         &status,
                                         &total,
                                         UPGRADE_TLS_RANGE_IO_TIMEOUT_MS);
        if (ret == ERR_OK && status == 206 && total > min_total_len) {
            break;
        }
        ESP_LOGW(TAG,
                 "%s tls range probe retry %d/%d failed ret=%d status=%d total=%d got=%d",
                 probe_label,
                 attempt,
                 UPGRADE_RANGE_MAX_RETRIES,
                 ret,
                 status,
                 total,
                 received);
        tls_http_conn_close(&conn);
        vTaskDelay(pdMS_TO_TICKS(UPGRADE_RANGE_RETRY_DELAY_MS));
        ret = ERR_COMM_RECV_FAIL;
    }
    tls_http_conn_close(&conn);
    free(probe_buf);

    if (ret != ERR_OK || status != 206 || total <= min_total_len) {
        ESP_LOGE(TAG,
                 "%s tls range probe failed ret=%d status=%d total=%d got=%d",
                 probe_label,
                 ret,
                 status,
                 total,
                 received);
        return ERR_COMM_RECV_FAIL;
    }
    *total_len = total;
    if (got) {
        *got = received;
    }
    ESP_LOGI(TAG, "%s range probe(tls): status=%d total=%d got=%d", probe_label, status, total, received);
    return ERR_OK;
}

static int tls_http_conn_open(tls_http_conn_t *conn, const char *host, int port, const char *url)
{
    if (!conn || !host || !*host || port <= 0) {
        return ERR_INVALID_PARAM;
    }
    if (conn->tls && conn->port == port && strcmp(conn->host, host) == 0) {
        return ERR_OK;
    }
    tls_http_conn_close(conn);

    esp_tls_cfg_t cfg = {
        .timeout_ms = UPGRADE_TLS_CONNECT_TIMEOUT_MS,
        .skip_common_name = false,
        .tls_version = ESP_TLS_VER_TLS_1_2,
#ifdef CONFIG_MBEDTLS_CERTIFICATE_BUNDLE
        .crt_bundle_attach = esp_crt_bundle_attach,
#endif
    };

    conn->tls = esp_tls_init();
    if (!conn->tls) {
        return ERR_NO_MEMORY;
    }
    if (esp_tls_conn_new_sync(host, (int)strlen(host), port, &cfg, conn->tls) != 1) {
        esp_tls_error_handle_t eh = NULL;
        int tls_code = 0;
        int tls_flags = 0;
        if (esp_tls_get_error_handle(conn->tls, &eh) == ESP_OK && eh) {
            (void)esp_tls_get_and_clear_last_error(eh, &tls_code, &tls_flags);
        }
        ESP_LOGW(TAG, "tls connect failed tls_code=0x%x tls_flags=0x%x", tls_code, tls_flags);
        tls_http_conn_close(conn);
        return ERR_COMM_DISCONNECTED;
    }

    snprintf(conn->host, sizeof(conn->host), "%s", host);
    conn->port = port;
    (void)url;
    return ERR_OK;
}

bool upgrade_parse_https_url(const char *url, char *host, size_t host_len, int *port, char *path, size_t path_len)
{
    if (!url || !host || !port || !path || host_len == 0 || path_len == 0) {
        return false;
    }
    if (strncasecmp(url, "https://", 8) != 0) {
        return false;
    }
    const char *p = url + 8;
    const char *host_start = p;
    while (*p && *p != ':' && *p != '/' && *p != '?' && *p != '#') {
        p++;
    }
    size_t hlen = (size_t)(p - host_start);
    if (hlen == 0 || hlen >= host_len) {
        return false;
    }
    memcpy(host, host_start, hlen);
    host[hlen] = '\0';

    *port = 443;
    if (*p == ':') {
        p++;
        long pv = strtol(p, (char **)&p, 10);
        if (pv <= 0 || pv > 65535) {
            return false;
        }
        *port = (int)pv;
    }

    if (*p == '\0') {
        snprintf(path, path_len, "/");
    } else {
        snprintf(path, path_len, "%s", p);
    }
    return true;
}

static int parse_http_status_code(const char *headers)
{
    if (!headers) {
        return -1;
    }
    int status = -1;
    (void)sscanf(headers, "HTTP/%*d.%*d %d", &status);
    return status;
}

static bool tls_range_io_timed_out(int64_t start_ms, int timeout_ms)
{
    int effective_timeout_ms = timeout_ms > 0 ? timeout_ms : UPGRADE_TLS_RANGE_IO_TIMEOUT_MS;
    return ((esp_timer_get_time() / 1000) - start_ms) >= effective_timeout_ms;
}

static bool get_header_value_ci(const char *headers, const char *key, char *out, size_t out_len)
{
    if (!headers || !key || !out || out_len == 0) {
        return false;
    }
    out[0] = '\0';
    size_t key_len = strlen(key);
    const char *p = headers;
    while (*p) {
        const char *line_end = strstr(p, "\r\n");
        if (!line_end) {
            break;
        }
        if (line_end == p) {
            break;
        }
        const char *colon = memchr(p, ':', (size_t)(line_end - p));
        if (colon) {
            size_t name_len = (size_t)(colon - p);
            while (name_len > 0 && (p[name_len - 1] == ' ' || p[name_len - 1] == '\t')) {
                name_len--;
            }
            if (name_len == key_len && strncasecmp(p, key, key_len) == 0) {
                const char *v = colon + 1;
                while (v < line_end && (*v == ' ' || *v == '\t')) {
                    v++;
                }
                size_t vlen = (size_t)(line_end - v);
                if (vlen >= out_len) {
                    vlen = out_len - 1;
                }
                memcpy(out, v, vlen);
                out[vlen] = '\0';
                return true;
            }
        }
        p = line_end + 2;
    }
    return false;
}

int tls_http_fetch_range_block(const char *url,
                               tls_http_conn_t *conn,
                               const char *host,
                               int port,
                               const char *path,
                               int range_start,
                               int range_end,
                               unsigned char *out_buf,
                               size_t out_cap,
                               int *out_received,
                               int *out_status,
                               int *out_total_len,
                               int io_timeout_ms)
{
    if (!url || !host || !path || !out_buf || out_cap == 0 || !out_received || !out_status) {
        return ERR_INVALID_PARAM;
    }

    int ret = ERR_FAIL;
    int status = -1;
    int received = 0;
    bool header_done = false;
    int body_content_len = -1;
    int target_body_len = range_end - range_start + 1;
    char header_buf[UPGRADE_TLS_HEADER_BUF_SIZE];
    int header_len = 0;
    char req[512];
    int req_len = snprintf(req, sizeof(req),
                           "GET %s HTTP/1.1\r\n"
                           "Host: %s\r\n"
                           "User-Agent: ESP32 HTTP Client/1.0\r\n"
                           "Accept-Encoding: identity\r\n"
                           "Accept: */*\r\n"
                           "Connection: keep-alive\r\n"
                           "Range: bytes=%d-%d\r\n\r\n",
                           path, host, range_start, range_end);
    if (req_len <= 0 || req_len >= (int)sizeof(req)) {
        return ERR_INVALID_PARAM;
    }

    int open_rc = tls_http_conn_open(conn, host, port, url);
    if (open_rc != ERR_OK) {
        return open_rc;
    }

    esp_tls_t *tls = conn->tls;
    int written = 0;
    int64_t io_start_ms = esp_timer_get_time() / 1000;
    while (written < req_len) {
        ssize_t w = esp_tls_conn_write(tls, req + written, (size_t)(req_len - written));
        if (w > 0) {
            written += (int)w;
            continue;
        }
        if (w == ESP_TLS_ERR_SSL_WANT_READ || w == ESP_TLS_ERR_SSL_WANT_WRITE) {
            if (tls_range_io_timed_out(io_start_ms, io_timeout_ms)) {
                ESP_LOGW(TAG, "tls range write timeout start=%d end=%d written=%d/%d",
                         range_start, range_end, written, req_len);
                tls_http_conn_close(conn);
                return ERR_COMM_SEND_FAIL;
            }
            vTaskDelay(pdMS_TO_TICKS(UPGRADE_TLS_IO_WAIT_MS));
            continue;
        }
        tls_http_conn_close(conn);
        return ERR_COMM_SEND_FAIL;
    }

    io_start_ms = esp_timer_get_time() / 1000;
    while (1) {
        unsigned char tmp[UPGRADE_TLS_READ_TMP_SIZE];
        ssize_t r = esp_tls_conn_read(tls, tmp, sizeof(tmp));
        if (r == ESP_TLS_ERR_SSL_WANT_READ || r == ESP_TLS_ERR_SSL_WANT_WRITE) {
            if (tls_range_io_timed_out(io_start_ms, io_timeout_ms)) {
                ESP_LOGW(TAG, "tls range read timeout start=%d end=%d received=%d target=%d header=%d",
                         range_start, range_end, received, target_body_len, header_done ? 1 : 0);
                tls_http_conn_close(conn);
                return ERR_COMM_RECV_FAIL;
            }
            vTaskDelay(pdMS_TO_TICKS(UPGRADE_TLS_IO_WAIT_MS));
            continue;
        }
        if (r < 0) {
            if (!(header_done && received >= target_body_len)) {
                tls_http_conn_close(conn);
                return ERR_COMM_RECV_FAIL;
            }
            break;
        }
        if (r == 0) {
            break;
        }
        size_t pos = 0;
        if (!header_done) {
            int can = (int)sizeof(header_buf) - header_len - 1;
            int copy = ((int)r < can) ? (int)r : can;
            if (copy <= 0) {
                tls_http_conn_close(conn);
                return ERR_DATA_CORRUPTED;
            }
            memcpy(header_buf + header_len, tmp, (size_t)copy);
            header_len += copy;
            header_buf[header_len] = '\0';
            char *sep = strstr(header_buf, "\r\n\r\n");
            if (sep) {
                header_done = true;
                status = parse_http_status_code(header_buf);
                int header_total = (int)((sep - header_buf) + 4);
                pos = (size_t)header_total;
                char cl[32] = {0};
                if (get_header_value_ci(header_buf, "Content-Length", cl, sizeof(cl))) {
                    long lv = strtol(cl, NULL, 10);
                    if (lv >= 0 && lv <= INT32_MAX) {
                        body_content_len = (int)lv;
                    }
                }
                if (status == 206 && body_content_len > 0 && body_content_len < target_body_len) {
                    target_body_len = body_content_len;
                } else if (status == 200 && body_content_len > 0) {
                    target_body_len = body_content_len;
                }
                if (out_total_len) {
                    char cr[96] = {0};
                    if (get_header_value_ci(header_buf, "Content-Range", cr, sizeof(cr))) {
                        int t = 0;
                        if (parse_total_from_content_range(cr, &t)) {
                            *out_total_len = t;
                        }
                    } else {
                        char cl2[32] = {0};
                        if (get_header_value_ci(header_buf, "Content-Length", cl2, sizeof(cl2))) {
                            long lv = strtol(cl2, NULL, 10);
                            if (lv > 0 && lv <= INT32_MAX) {
                                *out_total_len = (int)lv;
                            }
                        }
                    }
                }
                if (header_len > header_total) {
                    int body_bytes = header_len - header_total;
                    if ((size_t)body_bytes > out_cap) {
                        tls_http_conn_close(conn);
                        return ERR_NO_MEMORY;
                    }
                    memcpy(out_buf, header_buf + header_total, (size_t)body_bytes);
                    received += body_bytes;
                    pos = (size_t)r;
                }
            } else {
                continue;
            }
        }

        if (header_done && pos < (size_t)r) {
            int body_n = (int)((size_t)r - pos);
            if (received + body_n > (int)out_cap) {
                tls_http_conn_close(conn);
                return ERR_NO_MEMORY;
            }
            memcpy(out_buf + received, tmp + pos, (size_t)body_n);
            received += body_n;
        }

        if (header_done && received >= target_body_len) {
            break;
        }
    }

    if (!header_done || status <= 0) {
        tls_http_conn_close(conn);
        return ERR_COMM_RECV_FAIL;
    }
    if (received < target_body_len) {
        tls_http_conn_close(conn);
        return ERR_COMM_RECV_FAIL;
    }
    *out_received = received;
    *out_status = status;
    ret = ERR_OK;
    return ret;
}

/* ---- HTTP stream diagnostics ---- */

static const char *HTTP_DIAG_TAG = "upgrade_http_diag";

void upgrade_log_http_diag_snapshot(esp_http_client_handle_t client, const char *stage, const char *url)
{
    (void)url;
    if (!client) {
        ESP_LOGW(HTTP_DIAG_TAG, "diag stage=%s client=null", stage ? stage : "?");
        return;
    }
    int sock_errno = esp_http_client_get_errno(client);
    int tls_code = 0;
    int tls_flags = 0;
    esp_err_t tls_api = esp_http_client_get_and_clear_last_tls_error(client, &tls_code, &tls_flags);
    int status = esp_http_client_get_status_code(client);
    int64_t len = esp_http_client_get_content_length(client);
    esp_http_client_transport_t transport = esp_http_client_get_transport_type(client);
    multi_heap_info_t info = {0};
    heap_caps_get_info(&info, MALLOC_CAP_8BIT);
    ESP_LOGW(HTTP_DIAG_TAG,
             "diag stage=%s status=%d len=%lld transport=%d sock_errno=%d tls_api=%s tls_code=0x%x tls_flags=0x%x heap=%u largest8=%u",
             stage ? stage : "?",
             status,
             (long long)len,
             (int)transport,
             sock_errno,
             esp_err_to_name(tls_api),
             tls_code,
             tls_flags,
             (unsigned int)info.total_free_bytes,
             (unsigned int)info.largest_free_block);
}

esp_err_t upgrade_http_event_handler(esp_http_client_event_t *evt)
{
    if (!evt) {
        return ESP_OK;
    }
    upgrade_http_diag_t *diag = (upgrade_http_diag_t *)evt->user_data;
    switch (evt->event_id) {
        case HTTP_EVENT_ON_CONNECTED:
            if (diag) {
                diag->connected_count++;
            }
            ESP_LOGI(HTTP_DIAG_TAG, "http evt: connected op=%s", diag && diag->op ? diag->op : "?");
            break;
        case HTTP_EVENT_ON_DATA:
            if (diag) {
                diag->data_events++;
                diag->data_bytes += evt->data_len;
            }
            break;
        case HTTP_EVENT_ON_HEADER:
            if (diag && evt->header_key && evt->header_value &&
                strcasecmp(evt->header_key, "Content-Range") == 0) {
                snprintf(diag->content_range, sizeof(diag->content_range), "%s", evt->header_value);
            }
            break;
        case HTTP_EVENT_ON_FINISH:
            ESP_LOGI(HTTP_DIAG_TAG, "http evt: finish op=%s data_events=%d bytes=%lld",
                     diag && diag->op ? diag->op : "?",
                     diag ? diag->data_events : 0,
                     (long long)(diag ? diag->data_bytes : 0));
            break;
        case HTTP_EVENT_DISCONNECTED:
            ESP_LOGI(HTTP_DIAG_TAG, "http evt: disconnected op=%s", diag && diag->op ? diag->op : "?");
            if (evt->client) {
                upgrade_log_http_diag_snapshot(evt->client, "event_disconnected", diag ? diag->url : NULL);
            }
            break;
        case HTTP_EVENT_ERROR:
            ESP_LOGW(HTTP_DIAG_TAG, "http evt: error op=%s", diag && diag->op ? diag->op : "?");
            if (evt->client) {
                upgrade_log_http_diag_snapshot(evt->client, "event_error", diag ? diag->url : NULL);
            }
            break;
        default:
            break;
    }
    return ESP_OK;
}

esp_http_client_handle_t upgrade_open_stream_client(const char *url,
                                                    upgrade_http_diag_t *diag,
                                                    int rx_buffer_size,
                                                    const char *open_failed_stage,
                                                    const char *fetch_headers_failed_stage,
                                                    int *status_code,
                                                    int *content_length,
                                                    int *errcode)
{
    if (status_code) {
        *status_code = -1;
    }
    if (content_length) {
        *content_length = -1;
    }
    if (errcode) {
        *errcode = ERR_FAIL;
    }
    if (!url || !status_code || !content_length || !errcode) {
        return NULL;
    }

    esp_http_client_config_t cfg = {
        .url = url,
        .timeout_ms = UPGRADE_HTTP_CLIENT_TIMEOUT_MS,
        .buffer_size = rx_buffer_size,
        .buffer_size_tx = 1024,
        .event_handler = upgrade_http_event_handler,
        .user_data = diag,
    };
    if (strncasecmp(url, "https://", 8) == 0) {
#ifdef CONFIG_MBEDTLS_CERTIFICATE_BUNDLE
        cfg.crt_bundle_attach = esp_crt_bundle_attach;
#endif
        cfg.skip_cert_common_name_check = false;
        cfg.tls_version = ESP_HTTP_CLIENT_TLS_VER_TLS_1_2;
    }

    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client) {
        *errcode = ERR_FAIL;
        return NULL;
    }

    esp_http_client_set_method(client, HTTP_METHOD_GET);
    esp_http_client_set_header(client, "Connection", "close");
    esp_http_client_set_header(client, "Accept", "*/*");
    if (esp_http_client_open(client, 0) != ESP_OK) {
        upgrade_log_http_diag_snapshot(client, open_failed_stage, url);
        esp_http_client_close(client);
        esp_http_client_cleanup(client);
        *errcode = ERR_COMM_DISCONNECTED;
        return NULL;
    }

    *content_length = esp_http_client_fetch_headers(client);
    if (*content_length < 0 && fetch_headers_failed_stage) {
        upgrade_log_http_diag_snapshot(client, fetch_headers_failed_stage, url);
    }
    *status_code = esp_http_client_get_status_code(client);
    *errcode = ERR_OK;
    return client;
}
