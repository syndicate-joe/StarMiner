#ifndef UPGRADE_BUNDLE_H_
#define UPGRADE_BUNDLE_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"
#include "esp_partition.h"

typedef struct __attribute__((packed)) {
    uint32_t www_size;
    uint32_t bin_size;
    uint8_t www_md5[16];
    uint8_t bin_md5[16];
} lt_bundle_header_t;

bool lt_bundle_header_valid(const lt_bundle_header_t *header, int content_length);
esp_err_t lt_bundle_erase_www_for_write(const esp_partition_t *partition, size_t write_end, size_t *erased_upto);

#endif /* UPGRADE_BUNDLE_H_ */
