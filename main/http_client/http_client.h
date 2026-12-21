/*************************************************************************
 * ESP32 HTTP client (ESP-IDF) compatible wrapper to old_design interface
 ************************************************************************/

#ifndef HTTP_CLIENT_H
#define HTTP_CLIENT_H

#include <stddef.h>
#include <stdbool.h>
#include <stdint.h>
#include "global_state.h"
#include "network_probe.h"

#ifdef __cplusplus
extern "C" {
#endif

#define HTTP_CLIENT_BASE_URL_MAX_LEN 192

typedef enum {
    HTTP_OK = 0,
    HTTP_ERROR_INIT = -500,
    HTTP_ERROR_PERFORM = -501,
    HTTP_ERROR_PARAM = -502,
} http_status_t;

typedef enum {
    HTTP_CLIENT_STATUS_OFFLINE,
    HTTP_CLIENT_STATUS_ONLINE,
} HTTP_CLIENT_STATUS_E;

typedef struct {
    int http_code;
    http_status_t err;
} http_result_t;

typedef struct {
    HTTP_CLIENT_STATUS_E status;
    bool login_valid;
    bool request_inflight;
    char last_operation[16];
    uint64_t last_login_ms;
    uint64_t last_update_ms;
    uint64_t next_update_ms;
    int last_http_code;
    int last_err;
    uint32_t last_elapsed_ms;
    uint32_t consecutive_failures;
    network_probe_state_t dns_probe;
} http_client_diagnostics_t;

int http_client_init_with_url(const char *base_url, GlobalState *global_state);
void http_client_deinit(void);

int http_set_base_url(const char *base_url);
void http_client_update_base_url(const char *base_url);
int http_set_task_short_heart(void);
int http_client_publish_heart_now(uint32_t wait_ms);
HTTP_CLIENT_STATUS_E http_client_get_status(void);
bool http_client_get_diagnostics(http_client_diagnostics_t *out);

http_result_t http_get_api(const char *api_path,
                           char *resp,
                           size_t max_len,
                           int timeout_s);

http_result_t http_post_api(const char *api_path,
                            const char *json_body,
                            char *resp,
                            size_t max_len,
                            int timeout_s);

http_result_t http_download_api_file(const char *api_path,
                                     const char *dest_path,
                                     int timeout_s);

http_result_t http_download_file(const char *url,
                                 const char *dest_path,
                                 int timeout_s);

/* legacy helper with cookie file (ignored on ESP) */
http_result_t http_request_cookie(const char *method,
                                  const char *url,
                                  const char *body,
                                  const char *content_type,
                                  const char *cookie_file,
                                  char *resp,
                                  size_t max_len,
                                  int timeout_s);

#ifdef __cplusplus
}
#endif

#endif /* HTTP_CLIENT_H */
