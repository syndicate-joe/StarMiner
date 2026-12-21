#ifndef MINING_H_
#define MINING_H_

#include <stdbool.h>

#include "stratum_api.h"

typedef struct
{
    uint32_t version;
    uint32_t version_mask;
    uint8_t prev_block_hash[32];
    uint8_t merkle_root[32];
    uint32_t ntime;
    uint32_t target; // aka difficulty, aka nbits
    uint32_t starting_nonce;
    uint32_t block_height;

    uint8_t num_midstates;
    uint8_t midstate[32];
    uint8_t midstate1[32];
    uint8_t midstate2[32];
    uint8_t midstate3[32];
    uint32_t pool_diff;
    char *jobid;
    char *extranonce2;
    bool is_other_coin;
} bm_job;

// Allocate task-owned work in PSRAM. Identifiers must be NULL or owned by this job.
bm_job *bm_job_alloc(void);
// Replace identifiers only after both copies are allocated; leave them unchanged on failure.
bool bm_job_set_identifiers(bm_job *job, const char *jobid, const char *extranonce2);
void free_bm_job(bm_job *job);

void calculate_coinbase_tx_hash(const char *coinbase_1, const char *coinbase_2,
                                const char *extranonce, const char *extranonce_2, uint8_t dest[32]);

void calculate_merkle_root_hash(const uint8_t coinbase_tx_hash[32], const uint8_t merkle_branches[][32], const int num_merkle_branches, uint8_t dest[32]);

bool mining_parse_coinbase_height(const char *coinbase_1, uint32_t *height, uint32_t *payload_offset, uint8_t *height_len);

void construct_bm_job(mining_notify *params, const uint8_t merkle_root[32], const uint32_t version_mask, const uint32_t difficulty, bm_job* new_job);

double test_nonce_value(const bm_job *job, const uint32_t nonce, const uint32_t rolled_version);

void build_block_header(const bm_job *job, const uint32_t nonce, const uint32_t rolled_version, uint8_t header[80]);

void calculate_block_hash_hex(const bm_job *job,
                              const uint32_t nonce,
                              const uint32_t rolled_version,
                              char dest[65]);

void extranonce_2_generate(uint64_t extranonce_2, uint32_t length, char dest[static length * 2 + 1]);

uint32_t increment_bitmask(const uint32_t value, const uint32_t mask);

#endif /* MINING_H_ */
