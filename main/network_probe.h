#ifndef NETWORK_PROBE_H_
#define NETWORK_PROBE_H_

#include <stdbool.h>
#include <stdint.h>

#define NETWORK_PROBE_INTERVAL_MS 30000ULL
#define NETWORK_PROBE_TIMEOUT_MS  3000U

typedef struct {
    uint64_t last_probe_ms;
    uint64_t last_ok_ms;
    uint64_t first_fail_ms;
    char last_target[16];
    uint32_t ok_count;
    uint32_t fail_count;
    uint8_t next_target;
} network_probe_state_t;

void network_probe_init(network_probe_state_t *state);
bool network_probe_poll_dns(network_probe_state_t *state, uint64_t now_ms, bool network_ready);
bool network_probe_failed_for(const network_probe_state_t *state, uint64_t now_ms, uint64_t duration_ms);
uint64_t network_probe_failure_ms(const network_probe_state_t *state, uint64_t now_ms);

#endif /* NETWORK_PROBE_H_ */
