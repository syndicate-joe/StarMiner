#ifndef NETWORK_MONITOR_H_
#define NETWORK_MONITOR_H_

#include <stdbool.h>
#include <stdint.h>

#include "cJSON.h"
#include "global_state.h"
#include "mining.h"
#include "network_probe.h"

void network_monitor_start(GlobalState *state);
void network_monitor_reset_block_confirm(void);
void network_monitor_record_block_candidate(const bm_job *job,
                                            uint32_t nonce,
                                            uint32_t rolled_version,
                                            double diff,
                                            double network_diff,
                                            uint32_t candidate_height);
void network_monitor_append_heart_json(cJSON *root);
bool network_monitor_dns_failed_for(uint64_t now_ms, uint64_t duration_ms);
uint64_t network_monitor_dns_failure_ms(uint64_t now_ms);
void network_monitor_reset_dns_probe(void);
void network_monitor_get_dns_probe_snapshot(network_probe_state_t *out);

#endif /* NETWORK_MONITOR_H_ */
