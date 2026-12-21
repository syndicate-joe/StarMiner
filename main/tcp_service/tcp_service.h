/*************************************************************************
 * File: tcp_service.h
 * Desc: Lightweight TCP server (port 10800) with mock handlers.
 ************************************************************************/

#ifndef __TCP_SERVICE_H__
#define __TCP_SERVICE_H__

#ifdef __cplusplus
extern "C" {
#endif

#include <stdint.h>

#ifndef LOG_TCP_SERVICE
#define LOG_TCP_SERVICE
#include "esp_log.h"
#define LOG_TCP_TAG "tcp_service"
#define LOG_TCP_INFO(fmt, ...)  ESP_LOGI(LOG_TCP_TAG, fmt, ##__VA_ARGS__)
#define LOG_TCP_DEBUG(fmt, ...) ESP_LOGD(LOG_TCP_TAG, fmt, ##__VA_ARGS__)
#define LOG_TCP_WARN(fmt, ...)  ESP_LOGW(LOG_TCP_TAG, fmt, ##__VA_ARGS__)
#define LOG_TCP_ERROR(fmt, ...) ESP_LOGE(LOG_TCP_TAG, fmt, ##__VA_ARGS__)
#endif

int tcp_service_init(void);
int tcp_service_deinit(void);

#ifdef __cplusplus
}
#endif

#endif /* __TCP_SERVICE_H__ */

