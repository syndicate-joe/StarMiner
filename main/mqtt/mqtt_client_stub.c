/*
 * Local edition: placeholder for the cloud MQTT client.
 *
 * This firmware build runs without the StarMiner cloud service. The
 * functions below keep the interface declared in mqtt_client.h, so the
 * other source files need no changes. Each function returns what the client
 * returns while no session exists: no MQTT session is opened.
 */

#include <string.h>

#include "mqtt_client.h"

int mqtt_client_init(const char *host,
                     int port,
                     const char *user,
                     const char *passwd,
                     const char *const *pub_topics,
                     uint8_t pub_topic_num,
                     const char *const *sub_topics,
                     uint8_t sub_topic_num,
                     const char *ca_cert_pem,
                     bool tls_verify_hostname)
{
    (void)host;
    (void)port;
    (void)user;
    (void)passwd;
    (void)pub_topics;
    (void)pub_topic_num;
    (void)sub_topics;
    (void)sub_topic_num;
    (void)ca_cert_pem;
    (void)tls_verify_hostname;
    return -1;
}

void mqtt_client_deinit(void)
{
}

int mqtt_client_publish(const char *topic, const char *payload, int qos, bool retain)
{
    (void)topic;
    (void)payload;
    (void)qos;
    (void)retain;
    return -1;
}

mqtt_status_e mqtt_client_get_status(void)
{
    return MQTT_STATUS_OFFLINE;
}

mqtt_health_e mqtt_client_get_health(void)
{
    return MQTT_HEALTH_OFFLINE;
}

bool mqtt_client_is_alive(void)
{
    return false;
}

uint64_t mqtt_client_get_last_rx_ms(void)
{
    return 0;
}

bool mqtt_client_get_diagnostics(mqtt_client_diagnostics_t *out)
{
    if (!out) {
        return false;
    }
    memset(out, 0, sizeof(*out));
    out->status = MQTT_STATUS_OFFLINE;
    out->health = MQTT_HEALTH_OFFLINE;
    return false;
}
