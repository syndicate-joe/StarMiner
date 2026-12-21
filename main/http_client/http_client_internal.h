/*************************************************************************
 * Internal header for http_client: logging and the status report builder
 ************************************************************************/

#ifndef HTTP_CLIENT_INTERNAL_H
#define HTTP_CLIENT_INTERNAL_H

#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>
#include "esp_log.h"
#include "global_state.h"
#include "http_client.h"
#include "mqtt/mqtt_client.h"

#define LOG_HTTP_TAG "http_client"
#define LOG_HTTP_INFO(fmt, ...)  ESP_LOGI(LOG_HTTP_TAG, fmt, ##__VA_ARGS__)
#define LOG_HTTP_WARN(fmt, ...)  ESP_LOGW(LOG_HTTP_TAG, fmt, ##__VA_ARGS__)
#define LOG_HTTP_ERROR(fmt, ...) ESP_LOGE(LOG_HTTP_TAG, fmt, ##__VA_ARGS__)
#define LOG_HTTP_DEBUG(fmt, ...) ESP_LOGD(LOG_HTTP_TAG, fmt, ##__VA_ARGS__)

const char *http_payload_build_heart_or_static(char **owned_payload);
void http_payload_set_global_state(GlobalState *global_state);

#endif /* HTTP_CLIENT_INTERNAL_H */
