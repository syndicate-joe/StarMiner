/*************************************************************************
 * File: tcp_service.c
 * Desc: TCP server on port 10800; short-lived request per connection.
 ************************************************************************/

#include <string.h>
#include <errno.h>
#include <stdlib.h>
#include <sys/param.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <unistd.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "lwip/sockets.h"
#include "lwip/inet.h"
#include "esp_timer.h"
#include "cJSON.h"
#include "errcode.h"
#include "esp_heap_caps.h"
#include "tcp_service.h"
#include "tcp_handler.h"
#include "request_guard.h"

#define TCP_PORT                 10800
#define LISTEN_STACK             (8 * 1024)
#define LISTEN_BACKLOG           6
#define RECV_BUF_SIZE            8192
#define RECV_FOLLOWUP_TIMEOUT_MS 2000
#define RECV_FIRST_TIMEOUT_MS    5000
#define RECV_TOTAL_TIMEOUT_MS    10000

static TaskHandle_t s_listen_task = NULL;
static int s_listen_fd = -1;
static SemaphoreHandle_t s_lock;
static char *s_conn_buf = NULL; /* preallocated per-connection RX buffer */

static inline uint32_t now_ms(void) { return (uint32_t)(esp_timer_get_time() / 1000ULL); }

static bool is_http_prefix(const char *buf, size_t len)
{
    static const char *methods[] = {"GET ", "POST ", "OPTIONS "};
    for (size_t i = 0; i < sizeof(methods) / sizeof(methods[0]); ++i) {
        size_t method_len = strlen(methods[i]);
        size_t compare_len = MIN(len, method_len);
        if (memcmp(buf, methods[i], compare_len) == 0) {
            return true;
        }
    }
    return false;
}

static int receive_request(int sock, char *buf, size_t capacity,
                           tcp_handler_request_t *req, bool *is_http_request)
{
    size_t received = 0;
    bool followup_timeout_set = false;
    const uint32_t started_ms = now_ms();
    struct timeval first_timeout = {
        .tv_sec = RECV_FIRST_TIMEOUT_MS / 1000,
        .tv_usec = (RECV_FIRST_TIMEOUT_MS % 1000) * 1000,
    };
    if (setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &first_timeout, sizeof(first_timeout)) != 0) {
        LOG_TCP_WARN("failed to set request timeout: %d", errno);
    }

    while (received < capacity - 1) {
        if ((uint32_t)(now_ms() - started_ms) > RECV_TOTAL_TIMEOUT_MS) {
            LOG_TCP_WARN("request not complete within %u ms", (unsigned)RECV_TOTAL_TIMEOUT_MS);
            return -1;
        }
        int chunk = recv(sock, buf + received, capacity - 1 - received, 0);
        if (chunk <= 0) {
            if (chunk < 0) {
                LOG_TCP_WARN("request recv failed after %u bytes: %d", (unsigned)received, errno);
            }
            return -1;
        }
        received += (size_t)chunk;
        buf[received] = '\0';

        bool is_http = is_http_prefix(buf, received);
        if (is_http) {
            int parse_status = tcpHandlerParseHttpRequest(buf, received, req);
            if (parse_status == TCP_HTTP_PARSE_COMPLETE) {
                *is_http_request = true;
                return (int)received;
            }
            if (parse_status == TCP_HTTP_PARSE_INVALID) {
                LOG_TCP_WARN("invalid or oversized HTTP request after %u bytes", (unsigned)received);
                return -1;
            }
        } else {
            cJSON *json = cJSON_ParseWithLengthOpts(buf, received + 1, NULL, true);
            if (json) {
                cJSON_Delete(json);
                return (int)received;
            }
        }

        if (!followup_timeout_set) {
            struct timeval timeout = {
                .tv_sec = RECV_FOLLOWUP_TIMEOUT_MS / 1000,
                .tv_usec = (RECV_FOLLOWUP_TIMEOUT_MS % 1000) * 1000,
            };
            if (setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) != 0) {
                LOG_TCP_WARN("failed to set request follow-up timeout: %d", errno);
            }
            followup_timeout_set = true;
        }
        LOG_TCP_INFO("request incomplete: received=%u http=%d", (unsigned)received, is_http ? 1 : 0);
    }
    LOG_TCP_WARN("request exceeds receive buffer");
    return -1;
}

static int parse_local_json(const char *buf, int len, tcp_handler_request_t *req)
{
    memset(req, 0, sizeof(*req));
    req->tick = now_ms();
    cJSON *parse = cJSON_ParseWithLength(buf, len);
    if (!parse) return -1;
    cJSON *path = cJSON_GetObjectItem(parse, "cmd");
    cJSON *param = cJSON_GetObjectItem(parse, "param");
    if (path && cJSON_IsString(path)) {
        const char *param_str = NULL; bool need_free = false;
        if (param) {
            if (cJSON_IsString(param)) { param_str = param->valuestring; }
            else { param_str = cJSON_PrintUnformatted(param); need_free = (param_str != NULL); }
        }
        snprintf(req->method, sizeof(req->method), "local");
        snprintf(req->path, sizeof(req->path), "%s", path->valuestring ? path->valuestring : "null");
        snprintf(req->body, sizeof(req->body), "%s", param_str ? param_str : "null");
        if (need_free) { free((void *)param_str); }
        cJSON_Delete(parse);
        req->type = TH_TYPE_LOCAL;
        return 0;
    }
    cJSON_Delete(parse);
    return -1;
}

static void listen_task(void *arg)
{
    (void)arg;
    struct sockaddr_in addr;
    memset(&addr, 0, sizeof(addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(TCP_PORT);

    s_listen_fd = socket(AF_INET, SOCK_STREAM, IPPROTO_IP);
    if (s_listen_fd < 0) {
        LOG_TCP_ERROR("socket() failed: %d", errno);
        vTaskDelete(NULL);
        return;
    }
    int yes = 1;
    setsockopt(s_listen_fd, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));
    if (bind(s_listen_fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
        LOG_TCP_ERROR("bind() failed: %d", errno);
        close(s_listen_fd);
        s_listen_fd = -1;
        vTaskDelete(NULL);
        return;
    }
    if (listen(s_listen_fd, LISTEN_BACKLOG) != 0) {
        LOG_TCP_ERROR("listen() failed: %d", errno);
        close(s_listen_fd);
        s_listen_fd = -1;
        vTaskDelete(NULL);
        return;
    }
    LOG_TCP_INFO("TCP service listening on :%d", TCP_PORT);

    while (1) {
        struct sockaddr_in caddr;
        socklen_t alen = sizeof(caddr);
        int cs = accept(s_listen_fd, (struct sockaddr *)&caddr, &alen);
        if (cs < 0) {
            if (errno == EINTR) continue;
            LOG_TCP_WARN("accept error: %d", errno);
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }
        char ipbuf[16];
        inet_ntop(AF_INET, &caddr.sin_addr, ipbuf, sizeof(ipbuf));
        LOG_TCP_INFO("accepted %s:%u (watermark=%u)", ipbuf, ntohs(caddr.sin_port), (unsigned)uxTaskGetStackHighWaterMark(NULL));
        if (!request_guard_ipv4_is_private(ntohl(caddr.sin_addr.s_addr))) {
            LOG_TCP_WARN("peer %s is outside the private address ranges, closed", ipbuf);
            shutdown(cs, SHUT_RDWR);
            closesocket(cs);
            continue;
        }

        char *buf = s_conn_buf;
        if (!buf) {
            LOG_TCP_ERROR("malloc recv buffer failed");
            shutdown(cs, SHUT_RDWR);
            closesocket(cs);
            continue;
        }
        tcp_handler_request_t *req = (tcp_handler_request_t *)heap_caps_malloc(sizeof(tcp_handler_request_t), MALLOC_CAP_SPIRAM);
        if (!req) {
            LOG_TCP_ERROR("malloc request failed");
            shutdown(cs, SHUT_RDWR);
            closesocket(cs);
            continue;
        }
        memset(req, 0, sizeof(*req));
        bool is_http_request = false;
        int rcvd = receive_request(cs, buf, RECV_BUF_SIZE, req, &is_http_request);
        if (rcvd > 0) {
            tcpHandlerResult_t R = (tcpHandlerResult_t){0};
            if (is_http_request && !(request_guard_origin_allowed(buf, (size_t)rcvd) &&
                                     request_guard_host_allowed(buf, (size_t)rcvd))) {
                static const char denied[] = "HTTP/1.1 401 Unauthorized\r\nConnection: close\r\nContent-Length: 0\r\n\r\n";
                LOG_TCP_WARN("request origin or host is not on the local network, rejected");
                (void)send(cs, denied, sizeof(denied) - 1, 0);
            } else if (is_http_request) {
                LOG_TCP_INFO("HTTP request len=%d (watermark=%u)", rcvd, (unsigned)uxTaskGetStackHighWaterMark(NULL));
                R = tcpHandlerDoParsedHttpRequest(req);
            } else if (parse_local_json(buf, rcvd, req) == 0) {
                LOG_TCP_INFO("LOCAL cmd %s (watermark=%u)", req->path, (unsigned)uxTaskGetStackHighWaterMark(NULL));
                R = tcpHandlerDoFunc(req);
            }
            if (R.Result && R.Size > 0) {
                (void)send(cs, R.Result, R.Size, 0);
            }
            if (R.Result) free(R.Result);
        }
        free(req);
        shutdown(cs, SHUT_RDWR);
        closesocket(cs);
    }
}

int tcp_service_init(void)
{
    if (s_listen_task) return 0;
    s_lock = xSemaphoreCreateMutex();
    if (!s_lock) return ERR_NO_MEMORY;
    if (!s_conn_buf) {
        s_conn_buf = (char *)heap_caps_malloc(RECV_BUF_SIZE, MALLOC_CAP_SPIRAM);
        if (!s_conn_buf) {
            vSemaphoreDelete(s_lock); s_lock = NULL;
            return ERR_NO_MEMORY;
        }
    }
    BaseType_t task_ret = xTaskCreateWithCaps(listen_task, "tcp_listen", LISTEN_STACK, NULL, tskIDLE_PRIORITY + 3, &s_listen_task, MALLOC_CAP_SPIRAM);
    if (task_ret != pdPASS) {
        LOG_TCP_WARN("tcp_listen task create with PSRAM failed, fallback to internal RAM");
        task_ret = xTaskCreate(listen_task, "tcp_listen", LISTEN_STACK, NULL, tskIDLE_PRIORITY + 3, &s_listen_task);
    }
    if (task_ret != pdPASS) {
        if (s_conn_buf) { free(s_conn_buf); s_conn_buf = NULL; }
        vSemaphoreDelete(s_lock); s_lock = NULL;
        return ERR_THREAD_CREATE_FAIL;
    }
    return 0;
}

int tcp_service_deinit(void)
{
    if (!s_listen_task) return 0;
    /* Close listening socket to unblock accept */
    if (s_listen_fd >= 0) { close(s_listen_fd); s_listen_fd = -1; }
    vTaskDelete(s_listen_task);
    s_listen_task = NULL;

    // no per-client tasks in single-threaded variant
    vSemaphoreDelete(s_lock);
    s_lock = NULL;
    if (s_conn_buf) { free(s_conn_buf); s_conn_buf = NULL; }
    tcpHandlerClearExtra();
    LOG_TCP_INFO("TCP service stopped");
    return 0;
}
