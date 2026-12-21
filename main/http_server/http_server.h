#ifndef HTTP_SERVER_H_
#define HTTP_SERVER_H_

#include <esp_http_server.h>

#include "cJSON.h"

// Copy the startup WWW version cache; no filesystem/Flash I/O, safe on PSRAM stacks.
void http_server_get_web_version(char *version, size_t size);
esp_err_t is_network_allowed(httpd_req_t * req);
esp_err_t start_rest_server(void *pvParameters);
void http_server_stop_for_upgrade(void);
esp_err_t HTTP_send_json(httpd_req_t * req, const cJSON * item, int * prebuffer_len);
bool check_settings_and_update(const cJSON * const root);

#endif /* HTTP_SERVER_H_ */
