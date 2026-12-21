#include "sn_efuse.h"

#include <ctype.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "sdkconfig.h"
#include "esp_efuse.h"
#include "esp_log.h"
#include "nvs_config.h"

#define SN_EFUSE_BLOCK EFUSE_BLK3
#define SN_EFUSE_OFFSET_BITS 0
#define SN_EFUSE_PAYLOAD_BYTES 25
#define SN_EFUSE_PAYLOAD_BITS (SN_EFUSE_PAYLOAD_BYTES * 8)
#define SN_EFUSE_VERSION 0x01
#define SN_EFUSE_FLAG_VALID 0x01
static const char *TAG = "sn_efuse";
static const char *const s_sn_placeholder_list[] = {
    "000000000000",
    "AAA00A000AAAA0000A0",
};

static bool sn_efuse_is_upper_hex_char(char c)
{
    return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'F');
}

static bool sn_efuse_is_upper_alpha_char(char c)
{
    return c >= 'A' && c <= 'Z';
}

typedef struct __attribute__((packed)) {
    uint8_t version;
    uint8_t flags;
    uint8_t sn_len;
    uint8_t reserved0;
    char sn[SN_EFUSE_SN_LENGTH];
    uint8_t crc8;
    uint8_t reserved1;
} sn_efuse_payload_t;

static uint8_t sn_efuse_crc8(const uint8_t *data, size_t len)
{
    uint8_t crc = 0;

    for (size_t i = 0; i < len; ++i) {
        crc ^= data[i];
        for (int bit = 0; bit < 8; ++bit) {
            crc = (crc & 0x80) ? (uint8_t)((crc << 1) ^ 0x07) : (uint8_t)(crc << 1);
        }
    }

    return crc;
}

static bool sn_efuse_payload_is_blank(const sn_efuse_payload_t *payload)
{
    const uint8_t *raw = (const uint8_t *)payload;

    for (size_t i = 0; i < sizeof(*payload); ++i) {
        if (raw[i] != 0) {
            return false;
        }
    }

    return true;
}

static esp_err_t sn_efuse_read_payload(sn_efuse_payload_t *payload)
{
    if (payload == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    memset(payload, 0, sizeof(*payload));
    return esp_efuse_read_block(SN_EFUSE_BLOCK, payload, SN_EFUSE_OFFSET_BITS, SN_EFUSE_PAYLOAD_BITS);
}

static esp_err_t sn_efuse_decode_payload(const sn_efuse_payload_t *payload, char out[SN_EFUSE_SN_BUFFER_SIZE])
{
    uint8_t expected_crc;

    if (payload == NULL || out == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    if (sn_efuse_payload_is_blank(payload)) {
        return ESP_ERR_NOT_FOUND;
    }

    if (payload->version != SN_EFUSE_VERSION ||
        (payload->flags & SN_EFUSE_FLAG_VALID) == 0 ||
        payload->sn_len != SN_EFUSE_SN_LENGTH) {
        return ESP_ERR_INVALID_STATE;
    }

    expected_crc = sn_efuse_crc8((const uint8_t *)payload, offsetof(sn_efuse_payload_t, crc8));
    if (expected_crc != payload->crc8) {
        return ESP_ERR_INVALID_STATE;
    }

    memcpy(out, payload->sn, SN_EFUSE_SN_LENGTH);
    out[SN_EFUSE_SN_LENGTH] = '\0';

    if (!sn_efuse_is_valid(out)) {
        return ESP_ERR_INVALID_STATE;
    }

    return ESP_OK;
}

static void sn_efuse_build_payload(const char sn[SN_EFUSE_SN_BUFFER_SIZE], sn_efuse_payload_t *payload)
{
    memset(payload, 0, sizeof(*payload));
    payload->version = SN_EFUSE_VERSION;
    payload->flags = SN_EFUSE_FLAG_VALID;
    payload->sn_len = SN_EFUSE_SN_LENGTH;
    memcpy(payload->sn, sn, SN_EFUSE_SN_LENGTH);
    payload->crc8 = sn_efuse_crc8((const uint8_t *)payload, offsetof(sn_efuse_payload_t, crc8));
}

static bool sn_efuse_is_default_placeholder(const char *sn)
{
    if (sn == NULL) {
        return false;
    }

    for (size_t i = 0; i < sizeof(s_sn_placeholder_list) / sizeof(s_sn_placeholder_list[0]); ++i) {
        if (strcmp(sn, s_sn_placeholder_list[i]) == 0) {
            return true;
        }
    }

    return false;
}

esp_err_t sn_efuse_normalize(const char *input, char out[SN_EFUSE_SN_BUFFER_SIZE])
{
    size_t out_len = 0;

    if (input == NULL || out == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    memset(out, 0, SN_EFUSE_SN_BUFFER_SIZE);
    for (const char *p = input; *p != '\0'; ++p) {
        unsigned char c = (unsigned char)*p;

        if (isspace(c)) {
            continue;
        }
        if (out_len >= SN_EFUSE_SN_LENGTH) {
            return ESP_ERR_INVALID_SIZE;
        }

        out[out_len++] = (char)toupper(c);
    }

    if (out_len != SN_EFUSE_SN_LENGTH) {
        return ESP_ERR_INVALID_SIZE;
    }

    return ESP_OK;
}

bool sn_efuse_is_valid(const char *sn)
{
    if (sn == NULL || strlen(sn) != SN_EFUSE_SN_LENGTH) {
        return false;
    }

    if (strncmp(sn, "BTX", 3) != 0) {
        return false;
    }

    for (int i = 3; i <= 8; ++i) {
        if (!(sn_efuse_is_upper_alpha_char(sn[i]) || sn_efuse_is_upper_hex_char(sn[i]))) {
            return false;
        }
    }

    for (int i = 9; i <= 12; ++i) {
        if (!sn_efuse_is_upper_alpha_char(sn[i])) {
            return false;
        }
    }

    if (sn[17] == 'V') {
        for (int i = 13; i <= 16; ++i) {
            if (!sn_efuse_is_upper_hex_char(sn[i])) {
                return false;
            }
        }

        if (!sn_efuse_is_upper_hex_char(sn[18])) {
            return false;
        }

        return true;
    }

    if (sn[13] == 'V') {
        if (!sn_efuse_is_upper_hex_char(sn[14])) {
            return false;
        }

        for (int i = 15; i <= 18; ++i) {
            if (!sn_efuse_is_upper_hex_char(sn[i])) {
                return false;
            }
        }

        return true;
    }

    return false;
}

esp_err_t sn_efuse_read(char out[SN_EFUSE_SN_BUFFER_SIZE])
{
    sn_efuse_payload_t payload;
    esp_err_t ret;

    if (out == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    ret = sn_efuse_read_payload(&payload);
    if (ret != ESP_OK) {
        return ret;
    }

    return sn_efuse_decode_payload(&payload, out);
}

esp_err_t sn_efuse_program_once(const char *sn)
{
    char normalized[SN_EFUSE_SN_BUFFER_SIZE] = {0};
    char current[SN_EFUSE_SN_BUFFER_SIZE] = {0};
    sn_efuse_payload_t payload;
    esp_err_t ret;

    ret = sn_efuse_normalize(sn, normalized);
    if (ret != ESP_OK || !sn_efuse_is_valid(normalized)) {
        return ESP_ERR_INVALID_ARG;
    }

    ret = sn_efuse_read(current);
    if (ret == ESP_OK) {
        return (strcmp(current, normalized) == 0) ? ESP_OK : ESP_ERR_INVALID_STATE;
    }
    if (ret != ESP_ERR_NOT_FOUND) {
        return ret;
    }

    sn_efuse_build_payload(normalized, &payload);

    ret = esp_efuse_batch_write_begin();
    if (ret != ESP_OK) {
        return ret;
    }

    ret = esp_efuse_write_block(SN_EFUSE_BLOCK, &payload, SN_EFUSE_OFFSET_BITS, SN_EFUSE_PAYLOAD_BITS);
    if (ret == ESP_OK) {
        ret = esp_efuse_batch_write_commit();
    }
    if (ret != ESP_OK) {
        return ret;
    }

    memset(current, 0, sizeof(current));
    ret = sn_efuse_read(current);
    if (ret != ESP_OK) {
        return ret;
    }
    if (strcmp(current, normalized) != 0) {
        return ESP_FAIL;
    }
    return ESP_OK;
}

esp_err_t sn_efuse_sync_nvs(void)
{
    char efuse_sn[SN_EFUSE_SN_BUFFER_SIZE] = {0};
    esp_err_t ret;

    ret = sn_efuse_read(efuse_sn);

    if (ret != ESP_OK) {
        return ret;
    }

    return nvs_config_set_string_sync(NVS_CONFIG_SN, efuse_sn);
}

esp_err_t sn_efuse_sync_boot(void)
{
    char efuse_sn[SN_EFUSE_SN_BUFFER_SIZE] = {0};
#if CONFIG_EFUSE_BACKFILL_ONLY
    char normalized_sn[SN_EFUSE_SN_BUFFER_SIZE] = {0};
    char *nvs_sn = NULL;
#endif
    esp_err_t ret;

    ret = sn_efuse_read(efuse_sn);
    if (ret == ESP_OK) {
        ESP_LOGI(TAG, "SN found in eFuse, synchronizing to NVS");
        return nvs_config_set_string_sync(NVS_CONFIG_SN, efuse_sn);
    }

    if (ret != ESP_ERR_NOT_FOUND) {
        ESP_LOGW(TAG, "Failed to read SN from eFuse on boot (%s)", esp_err_to_name(ret));
#if !CONFIG_EFUSE_BACKFILL_ONLY
        ESP_LOGI(TAG, "eFuse SN is invalid in normal firmware, syncing default placeholder SN to NVS");
        return nvs_config_set_string_sync(NVS_CONFIG_SN, "000000000000");
#else
        return ret;
#endif
    }

#if !CONFIG_EFUSE_BACKFILL_ONLY
    ESP_LOGI(TAG, "eFuse SN is blank, syncing default placeholder SN to NVS in normal firmware");
    return nvs_config_set_string_sync(NVS_CONFIG_SN, "000000000000");
#else
    nvs_sn = nvs_config_get_string(NVS_CONFIG_SN);
    if (nvs_sn == NULL || nvs_sn[0] == '\0') {
        ESP_LOGI(TAG, "No SN in eFuse and no SN in config, skipping eFuse backfill");
        free(nvs_sn);
        return ESP_ERR_NOT_FOUND;
    }

    ret = sn_efuse_normalize(nvs_sn, normalized_sn);
    if (ret != ESP_OK || !sn_efuse_is_valid(normalized_sn)) {
        ESP_LOGW(TAG, "Config SN is invalid, skipping eFuse backfill");
        free(nvs_sn);
        return ESP_ERR_INVALID_ARG;
    }

    if (sn_efuse_is_default_placeholder(normalized_sn)) {
        ESP_LOGI(TAG, "Config SN is still the default placeholder, skipping eFuse backfill");
        free(nvs_sn);
        return ESP_ERR_NOT_FOUND;
    }

    ESP_LOGI(TAG, "eFuse SN is blank, backfilling from config SN");
    ret = sn_efuse_program_once(normalized_sn);
    free(nvs_sn);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "Failed to backfill SN into eFuse (%s)", esp_err_to_name(ret));
        return ret;
    }

    return nvs_config_set_string_sync(NVS_CONFIG_SN, normalized_sn);
#endif
}
