#include "network_probe.h"

#include <errno.h>
#include <stdio.h>
#include <string.h>
#include "esp_log.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"

static const char *TAG = "network_probe";

static const char *DNS_PROBE_TARGETS[] = {
    "223.5.5.5",
    "114.114.114.114",
    "1.1.1.1",
    "8.8.8.8",
};

static const uint8_t DNS_QUERY_TEMPLATE[] = {
    0x00, 0x00, /* transaction id, filled at runtime */
    0x01, 0x00, /* standard query, recursion desired */
    0x00, 0x01, /* qdcount */
    0x00, 0x00, /* ancount */
    0x00, 0x00, /* nscount */
    0x00, 0x00, /* arcount */
    0x03, 'w', 'w', 'w',
    0x06, 'g', 'o', 'o', 'g', 'l', 'e',
    0x03, 'c', 'o', 'm',
    0x00,
    0x00, 0x01, /* A */
    0x00, 0x01, /* IN */
};

void network_probe_init(network_probe_state_t *state)
{
    if (state) {
        memset(state, 0, sizeof(*state));
    }
}

static bool dns_probe_once(const char *server_ip, uint16_t txid)
{
    bool ok = false;
    int sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_IP);
    if (sock < 0) {
        ESP_LOGW(TAG, "dns probe socket failed errno=%d", errno);
        return false;
    }

    struct timeval timeout = {
        .tv_sec = NETWORK_PROBE_TIMEOUT_MS / 1000U,
        .tv_usec = (NETWORK_PROBE_TIMEOUT_MS % 1000U) * 1000U,
    };
    (void)setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
    (void)setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));

    struct sockaddr_in dest = {0};
    dest.sin_family = AF_INET;
    dest.sin_port = htons(53);
    if (inet_pton(AF_INET, server_ip, &dest.sin_addr) != 1) {
        closesocket(sock);
        return false;
    }

    uint8_t query[sizeof(DNS_QUERY_TEMPLATE)];
    memcpy(query, DNS_QUERY_TEMPLATE, sizeof(query));
    query[0] = (uint8_t)(txid >> 8);
    query[1] = (uint8_t)(txid & 0xff);

    int sent = sendto(sock, query, sizeof(query), 0, (struct sockaddr *)&dest, sizeof(dest));
    if (sent == (int)sizeof(query)) {
        uint8_t resp[256] = {0};
        int n = recv(sock, resp, sizeof(resp), 0);
        if (n >= 12 &&
            resp[0] == query[0] &&
            resp[1] == query[1] &&
            (resp[2] & 0x80) != 0) {
            ok = true;
        }
    }

    closesocket(sock);
    return ok;
}

bool network_probe_poll_dns(network_probe_state_t *state, uint64_t now_ms, bool network_ready)
{
    if (!state) {
        return false;
    }
    if (!network_ready) {
        state->first_fail_ms = 0;
        state->last_probe_ms = 0;
        return false;
    }
    if (state->last_probe_ms > 0 &&
        now_ms >= state->last_probe_ms &&
        (now_ms - state->last_probe_ms) < NETWORK_PROBE_INTERVAL_MS) {
        return state->first_fail_ms == 0;
    }

    uint8_t idx = state->next_target % (sizeof(DNS_PROBE_TARGETS) / sizeof(DNS_PROBE_TARGETS[0]));
    state->next_target = (uint8_t)((idx + 1) % (sizeof(DNS_PROBE_TARGETS) / sizeof(DNS_PROBE_TARGETS[0])));
    state->last_probe_ms = now_ms;
    snprintf(state->last_target, sizeof(state->last_target), "%s", DNS_PROBE_TARGETS[idx]);

    uint16_t txid = (uint16_t)((now_ms ^ (now_ms >> 16) ^ idx) & 0xffffU);
    bool ok = dns_probe_once(DNS_PROBE_TARGETS[idx], txid);
    if (ok) {
        state->ok_count++;
        state->last_ok_ms = now_ms;
        state->first_fail_ms = 0;
        ESP_LOGI(TAG, "dns probe ok target=%s ok=%lu fail=%lu",
                 DNS_PROBE_TARGETS[idx],
                 (unsigned long)state->ok_count,
                 (unsigned long)state->fail_count);
    } else {
        state->fail_count++;
        if (state->first_fail_ms == 0) {
            state->first_fail_ms = now_ms;
        }
        ESP_LOGW(TAG, "dns probe failed target=%s fail_for=%llums ok=%lu fail=%lu",
                 DNS_PROBE_TARGETS[idx],
                 (unsigned long long)network_probe_failure_ms(state, now_ms),
                 (unsigned long)state->ok_count,
                 (unsigned long)state->fail_count);
    }

    return ok;
}

bool network_probe_failed_for(const network_probe_state_t *state, uint64_t now_ms, uint64_t duration_ms)
{
    return state &&
           state->first_fail_ms > 0 &&
           now_ms >= state->first_fail_ms &&
           (now_ms - state->first_fail_ms) >= duration_ms;
}

uint64_t network_probe_failure_ms(const network_probe_state_t *state, uint64_t now_ms)
{
    if (!state || state->first_fail_ms == 0 || now_ms < state->first_fail_ms) {
        return 0;
    }
    return now_ms - state->first_fail_ms;
}
