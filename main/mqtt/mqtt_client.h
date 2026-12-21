#ifndef MAIN_MQTT_CLIENT_H_
#define MAIN_MQTT_CLIENT_H_

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    MQTT_STATUS_OFFLINE = 0,
    MQTT_STATUS_ONLINE,
    MQTT_STATUS_CONNECTING,
} mqtt_status_e;

typedef enum {
    /* No usable session. */
    MQTT_HEALTH_OFFLINE = 0,
    /* Connected, but no recent inbound activity inside the active window. */
    MQTT_HEALTH_ONLINE_IDLE,
    /* Connected and recently received data from broker/server. */
    MQTT_HEALTH_ONLINE_ACTIVE,
} mqtt_health_e;

#define MQTT_DIAG_MAX_TOPICS 8
#define MQTT_DIAG_TOPIC_MAX_LEN 128
#define MQTT_DIAG_CLIENT_ID_MAX_LEN 13

/* Buffer sizes include NUL; URI also allows the mqtts:// prefix. */
#define MQTT_HOST_MAX_LEN 256
#define MQTT_URI_MAX_LEN (MQTT_HOST_MAX_LEN + 8)
#define MQTT_USER_MAX_LEN 256
#define MQTT_PASS_MAX_LEN 256

typedef struct {
    mqtt_status_e status;
    mqtt_health_e health;
    char client_id[MQTT_DIAG_CLIENT_ID_MAX_LEN];
    uint32_t keepalive_s;
    uint32_t reconnect_ms;
    uint8_t pub_topic_num;
    uint8_t sub_topic_num;
    char pub_topics[MQTT_DIAG_MAX_TOPICS][MQTT_DIAG_TOPIC_MAX_LEN];
    char sub_topics[MQTT_DIAG_MAX_TOPICS][MQTT_DIAG_TOPIC_MAX_LEN];
    uint64_t last_rx_ms;
    int last_disconnect_errno;
    int last_error_type;
    uint32_t duplicate_cmd_count;
} mqtt_client_diagnostics_t;

int mqtt_client_init(const char *host,
                     int port,
                     const char *user,
                     const char *passwd,
                     const char *const *pub_topics,
                     uint8_t pub_topic_num,
                     const char *const *sub_topics,
                     uint8_t sub_topic_num,
                     const char *ca_cert_pem,
                     bool tls_verify_hostname);

void mqtt_client_deinit(void);

int mqtt_client_publish(const char *topic, const char *payload, int qos, bool retain);

mqtt_status_e mqtt_client_get_status(void);
mqtt_health_e mqtt_client_get_health(void);
bool mqtt_client_is_alive(void);
uint64_t mqtt_client_get_last_rx_ms(void);
bool mqtt_client_get_diagnostics(mqtt_client_diagnostics_t *out);

#ifdef __cplusplus
}
#endif

#endif /* MAIN_MQTT_CLIENT_H_ */
