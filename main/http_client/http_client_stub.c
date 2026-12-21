/*
 * Local edition: placeholder for the cloud HTTP client.
 *
 * This firmware build runs without the StarMiner cloud service. The
 * functions below keep the interface declared in http_client.h, so the
 * other source files need no changes. Each function returns what the client
 * returns while no cloud session exists: the device does not register with
 * or log in to a cloud service.
 *
 * The device status report in http_client_payload.c stays in use: the local
 * TCP service returns it to clients on the local network.
 */

#include <string.h>

#include "http_client.h"
#include "http_client_internal.h"

static http_result_t http_client_not_started(void)
{
    http_result_t result = { .http_code = -1, .err = HTTP_ERROR_INIT };
    return result;
}

int http_client_init_with_url(const char *base_url, GlobalState *global_state)
{
    if (!base_url || !*base_url || !global_state) {
        return -1;
    }
    /* The status report builder reads the device state through this pointer. */
    http_payload_set_global_state(global_state);
    return 0;
}

void http_client_deinit(void)
{
}

int http_set_base_url(const char *base_url)
{
    if (!base_url || !*base_url) {
        return -1;
    }
    return 0;
}

void http_client_update_base_url(const char *base_url)
{
    (void)base_url;
}

int http_set_task_short_heart(void)
{
    return -1;
}

int http_client_publish_heart_now(uint32_t wait_ms)
{
    (void)wait_ms;
    return -1;
}

HTTP_CLIENT_STATUS_E http_client_get_status(void)
{
    return HTTP_CLIENT_STATUS_OFFLINE;
}

bool http_client_get_diagnostics(http_client_diagnostics_t *out)
{
    if (!out) {
        return false;
    }
    memset(out, 0, sizeof(*out));
    out->status = HTTP_CLIENT_STATUS_OFFLINE;
    return false;
}

http_result_t http_get_api(const char *api_path,
                           char *resp,
                           size_t max_len,
                           int timeout_s)
{
    (void)api_path;
    (void)timeout_s;
    if (resp && max_len) {
        resp[0] = 0;
    }
    return http_client_not_started();
}

http_result_t http_post_api(const char *api_path,
                            const char *json_body,
                            char *resp,
                            size_t max_len,
                            int timeout_s)
{
    (void)api_path;
    (void)json_body;
    (void)timeout_s;
    if (resp && max_len) {
        resp[0] = 0;
    }
    return http_client_not_started();
}

http_result_t http_download_api_file(const char *api_path,
                                     const char *dest_path,
                                     int timeout_s)
{
    (void)api_path;
    (void)dest_path;
    (void)timeout_s;
    return http_client_not_started();
}

http_result_t http_download_file(const char *url,
                                 const char *dest_path,
                                 int timeout_s)
{
    (void)url;
    (void)dest_path;
    (void)timeout_s;
    return http_client_not_started();
}

http_result_t http_request_cookie(const char *method,
                                  const char *url,
                                  const char *body,
                                  const char *content_type,
                                  const char *cookie_file,
                                  char *resp,
                                  size_t max_len,
                                  int timeout_s)
{
    (void)method;
    (void)url;
    (void)body;
    (void)content_type;
    (void)cookie_file;
    (void)timeout_s;
    if (resp && max_len) {
        resp[0] = 0;
    }
    return http_client_not_started();
}
