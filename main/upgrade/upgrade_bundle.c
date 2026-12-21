#include "upgrade/upgrade_bundle.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

bool lt_bundle_header_valid(const lt_bundle_header_t *header, int content_length)
{
    uint64_t total_len;

    if (!header) {
        return false;
    }
    if (header->www_size == 0 || header->bin_size == 0) {
        return false;
    }
    total_len = sizeof(lt_bundle_header_t) + (uint64_t)header->www_size + (uint64_t)header->bin_size;
    if (total_len > UINT32_MAX) {
        return false;
    }
    if (content_length > 0 && total_len != (uint64_t)content_length) {
        return false;
    }

    return true;
}

esp_err_t lt_bundle_erase_www_for_write(const esp_partition_t *partition, size_t write_end, size_t *erased_upto)
{
    size_t erase_addr;
    size_t need_end;

    if (!partition || !erased_upto || write_end > partition->size) {
        return ESP_ERR_INVALID_ARG;
    }
    if (write_end <= *erased_upto) {
        return ESP_OK;
    }

    erase_addr = *erased_upto & ~(size_t)0xFFF;
    need_end = (write_end + 0xFFF) & ~(size_t)0xFFF;
    if (need_end > partition->size) {
        need_end = partition->size;
    }

    while (erase_addr < need_end) {
        esp_err_t err = esp_partition_erase_range(partition, erase_addr, 0x1000);
        if (err != ESP_OK) {
            return err;
        }
        erase_addr += 0x1000;
        *erased_upto = erase_addr;
        vTaskDelay(pdMS_TO_TICKS(1));
    }

    return ESP_OK;
}
