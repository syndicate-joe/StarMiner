#include "nvs_config.h"
#include <esp_err.h>
#include "esp_log.h"
#include <nvs_flash.h>
#include <nvs.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/task.h>
#include <freertos/event_groups.h>
#include <freertos/semphr.h>
#include <string.h>
#include <stddef.h>
#include <stdlib.h>
#include <stdio.h>
#include <math.h>
#include <pthread.h>
#include "esp_mac.h"
#include "esp_efuse.h"
#include "esp_efuse_table.h"
#include "esp_flash.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_rom_crc.h"
#include "display.h"
#include "theme_api.h"
#include "duid.h"
#include "factory/factory_settings.h"

#define NVS_CONFIG_NAMESPACE "main"
bool nvs_config_coin_type_valid(const char *value)
{
    return value && (strcmp(value, "BTC") == 0 || strcmp(value, "OTHER") == 0);
}

const char *nvs_config_get_pool_coin_type(bool fallback)
{
    char *value = nvs_config_get_string(fallback ? NVS_CONFIG_FALLBACK_STRATUM_COIN_TYPE : NVS_CONFIG_STRATUM_COIN_TYPE);
    const char *coin = value && strcmp(value, "BTC") == 0 ? "BTC" : "OTHER";
    free(value);
    return coin;
}

#define NVS_STR_LIMIT (4000 - 1) // See nvs_set_str

#define CERT_HEADER_PARTITION "cert_hdr"
#define CERT_HEADER_OFFSET 0xff7000U
#define CERT_HEADER_SIZE 0x1000U
#define CERT_HEADER_MAGIC UINT32_C(0x48545243)
#define CERT_HEADER_VERSION 1U
#define CERT_NVS_PARTITION "cert_nvs"
#define CERT_NVS_OFFSET 0xff8000U
#define CERT_NVS_SIZE (32U * 1024U)
#define CERT_NVS_INFO_KEY "cert_info"
#define CERT_NVS_INFO_PENDING UINT32_C(0x43520101)
#define CERT_NVS_INFO_DONE UINT32_C(0x43520102)

typedef struct {
    uint32_t magic;
    uint32_t version;
    uint32_t nvs_offset;
    uint32_t nvs_size;
    uint32_t crc;
} CertificatePartitionHeader;

_Static_assert(sizeof(CertificatePartitionHeader) == 20, "Unexpected certificate header size");

#ifdef CONFIG_STRATUM_EXTRANONCE_SUBSCRIBE
    #define STRATUM_EXTRANONCE_SUBSCRIBE 1
#else
    #define STRATUM_EXTRANONCE_SUBSCRIBE 0
#endif

#ifdef CONFIG_FALLBACK_STRATUM_EXTRANONCE_SUBSCRIBE
    #define FALLBACK_STRATUM_EXTRANONCE_SUBSCRIBE 1
#else
    #define FALLBACK_STRATUM_EXTRANONCE_SUBSCRIBE 0
#endif

#define FALLBACK_KEY_ASICFREQUENCY "asicfrequency" // Since v2.10.0 (https://github.com/bitaxeorg/ESP-Miner/pull/1051)
#define FALLBACK_KEY_FANSPEED "fanspeed"           // Since v2.11.0 (https://github.com/bitaxeorg/ESP-Miner/pull/1331)

typedef struct {
    esp_err_t (*operation)(void *);
    void *context;
    SemaphoreHandle_t done;
    esp_err_t result;
} NvsSyncCall;

typedef struct {
    SemaphoreHandle_t done;
    unsigned references;
} NvsQueueWait;

typedef struct {
    enum {
        NVS_OP_SET_VALUE = 0,
        NVS_OP_SET_SN_AND_DUID,
        NVS_OP_RUN_SYNC,
        NVS_OP_WAIT_PENDING,
    } op;
    NvsConfigKey key;
    ConfigType type;
    ConfigValue value;
    union {
        NvsSyncCall *sync_call;
        NvsQueueWait *queue_wait;
    };
} ConfigUpdate;

static const char * TAG = "nvs_config";
static const char DUID_VERSION = '2';

static QueueHandle_t nvs_save_queue = NULL;
static TaskHandle_t s_nvs_task;
static TaskHandle_t s_nvs_init_task;
static nvs_handle_t handle;
static nvs_handle_t s_cert_handle;
static bool s_certs_migrated;
static portMUX_TYPE s_config_publication_mux = portMUX_INITIALIZER_UNLOCKED;
static pthread_mutex_t s_voltage_target_lock = PTHREAD_MUTEX_INITIALIZER;

static esp_err_t init_tuning_ceilings(bool ota_boot);

static char *safe_strdup(const char *s)
{
    return strdup(s ? s : "");
}

static esp_err_t nvs_config_get_identity_mac(uint8_t mac[6])
{
    if (mac == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    return esp_efuse_mac_get_default(mac);
}

static esp_err_t nvs_config_get_identity_chipid(uint8_t chipid[16])
{
    if (chipid == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    return esp_efuse_read_field_blob(ESP_EFUSE_OPTIONAL_UNIQUE_ID, chipid, 16 * 8);
}

static void nvs_config_generate_duid_for_sn(const char *sn_value, char encoded_duid[DUID_RAW_LEN + 1])
{
    uint8_t mac[6] = {0};
    uint8_t chipid[16] = {0};
    char raw_duid[DUID_RAW_LEN + 1] = {0};

    encoded_duid[0] = '\0';

    if (nvs_config_get_identity_mac(mac) != ESP_OK) {
        ESP_LOGE(TAG, "Failed to read default eFuse MAC for DUID generation");
        return;
    }

    if (nvs_config_get_identity_chipid(chipid) != ESP_OK) {
        ESP_LOGE(TAG, "Failed to read chip unique id for DUID generation");
        return;
    }

    if (duid_generate(sn_value ? sn_value : "", mac, chipid, DUID_VERSION, raw_duid, encoded_duid) != 0) {
        ESP_LOGW(TAG, "Failed to generate DUID from current SN, clearing stored DUID");
        encoded_duid[0] = '\0';
    }
}

static bool write_string_setting_to_nvs(Settings *setting, const char *value)
{
    char *new_value = safe_strdup(value);
    esp_err_t ret;

    if (!new_value) {
        ESP_LOGE(TAG, "Failed to allocate string for key %s", setting->nvs_key_name);
        return false;
    }

    ret = nvs_set_str(handle, setting->nvs_key_name, new_value);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to write key %s to NVS (%s)", setting->nvs_key_name, esp_err_to_name(ret));
        free(new_value);
        return false;
    }

    free(setting->value.str);
    setting->value.str = new_value;
    return true;
}

static bool nvs_config_sync_duid_internal(bool persist_if_changed)
{
    Settings *sn_setting = nvs_config_get_settings(NVS_CONFIG_SN);
    Settings *duid_setting = nvs_config_get_settings(NVS_CONFIG_DUID);
    uint8_t mac[6] = {0};
    uint8_t chipid[16] = {0};
    char raw_duid[DUID_RAW_LEN + 1] = {0};
    char encoded_duid[DUID_RAW_LEN + 1] = {0};
    const char *sn_value;
    const char *target_duid = "";

    if (!sn_setting || !duid_setting ||
        sn_setting->type != TYPE_STR || duid_setting->type != TYPE_STR) {
        ESP_LOGE(TAG, "SN/DUID settings are not available for synchronization");
        return false;
    }

    sn_value = sn_setting->value.str ? sn_setting->value.str : "";

    if (nvs_config_get_identity_mac(mac) != ESP_OK) {
        ESP_LOGE(TAG, "Failed to read default eFuse MAC for DUID generation");
    } else if (nvs_config_get_identity_chipid(chipid) != ESP_OK) {
        ESP_LOGE(TAG, "Failed to read chip unique id for DUID generation");
    } else if (duid_generate(sn_value, mac, chipid, DUID_VERSION, raw_duid, encoded_duid) == 0) {
        target_duid = encoded_duid;
    } else {
        ESP_LOGW(TAG, "Failed to generate DUID from current SN, clearing stored DUID");
    }

    if (duid_setting->value.str && strcmp(duid_setting->value.str, target_duid) == 0) {
        return false;
    }

    if (!persist_if_changed) {
        char *new_value = safe_strdup(target_duid);
        if (!new_value) {
            ESP_LOGE(TAG, "Failed to allocate DUID value");
            return false;
        }

        free(duid_setting->value.str);
        duid_setting->value.str = new_value;
        return true;
    }

    if (!write_string_setting_to_nvs(duid_setting, target_duid)) {
        return false;
    }

    ESP_LOGI(TAG, "Synchronized DUID in NVS");
    return true;
}

static esp_err_t nvs_config_set_sn_and_duid_sync_internal(const char *value)
{
    Settings *sn_setting = nvs_config_get_settings(NVS_CONFIG_SN);
    Settings *duid_setting = nvs_config_get_settings(NVS_CONFIG_DUID);
    const char *new_value = value ? value : "";
    char encoded_duid[DUID_RAW_LEN + 1] = {0};
    char *new_sn = NULL;
    char *new_duid = NULL;
    char *old_sn = NULL;
    char *old_duid = NULL;
    esp_err_t ret = ESP_OK;

    if (!sn_setting || !duid_setting ||
        sn_setting->type != TYPE_STR || duid_setting->type != TYPE_STR) {
        return ESP_ERR_INVALID_ARG;
    }

    nvs_config_generate_duid_for_sn(new_value, encoded_duid);

    if (sn_setting->value.str && duid_setting->value.str &&
        strcmp(sn_setting->value.str, new_value) == 0 &&
        strcmp(duid_setting->value.str, encoded_duid) == 0) {
        return ESP_OK;
    }

    new_sn = safe_strdup(new_value);
    new_duid = safe_strdup(encoded_duid);
    if (!new_sn || !new_duid) {
        free(new_sn);
        free(new_duid);
        return ESP_ERR_NO_MEM;
    }

    old_sn = sn_setting->value.str;
    old_duid = duid_setting->value.str;
    sn_setting->value.str = new_sn;
    duid_setting->value.str = new_duid;

    ret = nvs_set_str(handle, sn_setting->nvs_key_name, sn_setting->value.str);
    if (ret == ESP_OK) {
        ret = nvs_set_str(handle, duid_setting->nvs_key_name, duid_setting->value.str);
    }
    if (ret == ESP_OK) {
        ret = nvs_commit(handle);
    }
    if (ret != ESP_OK) {
        sn_setting->value.str = old_sn;
        duid_setting->value.str = old_duid;
        free(new_sn);
        free(new_duid);
        return ret;
    }

    free(old_sn);
    free(old_duid);
    return ESP_OK;
}

static Settings settings[NVS_CONFIG_COUNT] = {
    [NVS_CONFIG_WIFI_SSID]                             = {.nvs_key_name = "wifissid",        .type = TYPE_STR,   .default_value = {.str = (char *)CONFIG_ESP_WIFI_SSID},                .rest_name = "ssid",                               .min = 1,  .max = 32},
    [NVS_CONFIG_WIFI_PASS]                             = {.nvs_key_name = "wifipass",        .type = TYPE_STR,   .default_value = {.str = (char *)CONFIG_ESP_WIFI_PASSWORD},            .rest_name = "wifiPass",                           .min = 0,  .max = 63},
    [NVS_CONFIG_HOSTNAME]                              = {.nvs_key_name = "hostname",        .type = TYPE_STR,   .default_value = {.str = (char *)CONFIG_LWIP_LOCAL_HOSTNAME},          .rest_name = "hostname",                           .min = 1,  .max = 32},

    [NVS_CONFIG_STRATUM_URL]                           = {.nvs_key_name = "stratumurl",      .type = TYPE_STR,   .default_value = {.str = (char *)CONFIG_STRATUM_URL},                  .rest_name = "stratumURL",                         .min = 0,  .max = NVS_STR_LIMIT},
    [NVS_CONFIG_STRATUM_PORT]                          = {.nvs_key_name = "stratumport",     .type = TYPE_U16,   .default_value = {.u16 = CONFIG_STRATUM_PORT},                         .rest_name = "stratumPort",                        .min = 0,  .max = UINT16_MAX},
    [NVS_CONFIG_STRATUM_USER]                          = {.nvs_key_name = "stratumuser",     .type = TYPE_STR,   .default_value = {.str = (char *)CONFIG_STRATUM_USER},                 .rest_name = "stratumUser",                        .min = 0,  .max = NVS_STR_LIMIT},
    [NVS_CONFIG_STRATUM_PASS]                          = {.nvs_key_name = "stratumpass",     .type = TYPE_STR,   .default_value = {.str = (char *)CONFIG_STRATUM_PW},                   .rest_name = "stratumPassword",                    .min = 0,  .max = NVS_STR_LIMIT},
    [NVS_CONFIG_STRATUM_DIFFICULTY]                    = {.nvs_key_name = "stratumdiff",     .type = TYPE_U16,   .default_value = {.u16 = CONFIG_STRATUM_DIFFICULTY},                   .rest_name = "stratumSuggestedDifficulty",         .min = 0,  .max = UINT16_MAX},
    [NVS_CONFIG_STRATUM_EXTRANONCE_SUBSCRIBE]          = {.nvs_key_name = "stratumxnsub",    .type = TYPE_BOOL,  .default_value = {.b   = (bool)STRATUM_EXTRANONCE_SUBSCRIBE},          .rest_name = "stratumExtranonceSubscribe",         .min = 0,  .max = 1},
    [NVS_CONFIG_STRATUM_TLS]                           = {.nvs_key_name = "stratumtls",      .type = TYPE_U16,   .default_value = {.u16 = (uint16_t)CONFIG_STRATUM_TLS},                .rest_name = "stratumTLS",                         .min = 0,  .max = 3},
    [NVS_CONFIG_STRATUM_CERT]                          = {.nvs_key_name = "stratumcert",     .type = TYPE_STR,   .default_value = {.str = (char *)CONFIG_STRATUM_CERT},                 .rest_name = "stratumCert",                        .min = 0,  .max = NVS_STR_LIMIT},
    [NVS_CONFIG_FALLBACK_STRATUM_URL]                  = {.nvs_key_name = "fbstratumurl",    .type = TYPE_STR,   .default_value = {.str = (char *)CONFIG_FALLBACK_STRATUM_URL},         .rest_name = "fallbackStratumURL",                 .min = 0,  .max = NVS_STR_LIMIT},
    [NVS_CONFIG_FALLBACK_STRATUM_PORT]                 = {.nvs_key_name = "fbstratumport",   .type = TYPE_U16,   .default_value = {.u16 = CONFIG_FALLBACK_STRATUM_PORT},                .rest_name = "fallbackStratumPort",                .min = 0,  .max = UINT16_MAX},
    [NVS_CONFIG_FALLBACK_STRATUM_USER]                 = {.nvs_key_name = "fbstratumuser",   .type = TYPE_STR,   .default_value = {.str = (char *)CONFIG_FALLBACK_STRATUM_USER},        .rest_name = "fallbackStratumUser",                .min = 0,  .max = NVS_STR_LIMIT},
    [NVS_CONFIG_FALLBACK_STRATUM_PASS]                 = {.nvs_key_name = "fbstratumpass",   .type = TYPE_STR,   .default_value = {.str = (char *)CONFIG_FALLBACK_STRATUM_PW},          .rest_name = "fallbackStratumPassword",            .min = 0,  .max = NVS_STR_LIMIT},
    [NVS_CONFIG_FALLBACK_STRATUM_DIFFICULTY]           = {.nvs_key_name = "fbstratumdiff",   .type = TYPE_U16,   .default_value = {.u16 = CONFIG_FALLBACK_STRATUM_DIFFICULTY},          .rest_name = "fallbackStratumSuggestedDifficulty", .min = 0,  .max = UINT16_MAX},
    [NVS_CONFIG_FALLBACK_STRATUM_EXTRANONCE_SUBSCRIBE] = {.nvs_key_name = "stratumfbxnsub",  .type = TYPE_BOOL,  .default_value = {.b   = (bool)FALLBACK_STRATUM_EXTRANONCE_SUBSCRIBE}, .rest_name = "fallbackStratumExtranonceSubscribe", .min = 0,  .max = 1},
    [NVS_CONFIG_FALLBACK_STRATUM_TLS]                  = {.nvs_key_name = "fbstratumtls",    .type = TYPE_U16,   .default_value = {.u16 = (uint16_t)CONFIG_FALLBACK_STRATUM_TLS},       .rest_name = "fallbackStratumTLS",                 .min = 0,  .max = 3},
    [NVS_CONFIG_FALLBACK_STRATUM_CERT]                 = {.nvs_key_name = "fbstratumcert",   .type = TYPE_STR,   .default_value = {.str = (char *)CONFIG_FALLBACK_STRATUM_CERT},        .rest_name = "fallbackStratumCert",                .min = 0,  .max = NVS_STR_LIMIT},
    [NVS_CONFIG_STRATUM_COIN_TYPE] = {.nvs_key_name = "stratumcoin", .type = TYPE_STR, .default_value = {.str = "BTC"}, .rest_name = "stratumCoinType", .min = 3, .max = 5},
    [NVS_CONFIG_FALLBACK_STRATUM_COIN_TYPE] = {.nvs_key_name = "fbstratumcoin", .type = TYPE_STR, .default_value = {.str = "BTC"}, .rest_name = "fallbackStratumCoinType", .min = 3, .max = 5},
    [NVS_CONFIG_USE_FALLBACK_STRATUM]                  = {.nvs_key_name = "usefbstartum",    .type = TYPE_BOOL,                                                                         .rest_name = "useFallbackStratum",                 .min = 0,  .max = 1},

    [NVS_CONFIG_ASIC_FREQUENCY]                        = {.nvs_key_name = "asicfrequency_f", .type = TYPE_FLOAT, .default_value = {.f   = CONFIG_ASIC_FREQUENCY},                       .rest_name = "frequency",                          .min = 1,  .max = UINT16_MAX},
    [NVS_CONFIG_ASIC_VOLTAGE]                          = {.nvs_key_name = "asicvoltage",     .type = TYPE_U16,   .default_value = {.u16 = CONFIG_ASIC_VOLTAGE},                         .rest_name = "coreVoltage",                        .min = 1,  .max = UINT16_MAX},
    [NVS_CONFIG_OVERCLOCK_ENABLED]                     = {.nvs_key_name = "oc_enabled",      .type = TYPE_BOOL,                                                                         .rest_name = "overclockEnabled",                   .min = 0,  .max = 1},
    
    [NVS_CONFIG_DISPLAY]                               = {.nvs_key_name = "display",         .type = TYPE_STR,   .default_value = {.str = DEFAULT_DISPLAY},                             .rest_name = "display",                            .min = 0,  .max = NVS_STR_LIMIT},
    [NVS_CONFIG_ROTATION]                              = {.nvs_key_name = "rotation",        .type = TYPE_U16,                                                                          .rest_name = "rotation",                           .min = 0,  .max = 270},
    [NVS_CONFIG_INVERT_SCREEN]                         = {.nvs_key_name = "invertscreen",    .type = TYPE_BOOL,                                                                         .rest_name = "invertscreen",                       .min = 0,  .max = 1},
    [NVS_CONFIG_DISPLAY_OFFSET]                        = {.nvs_key_name = "displayOffset",   .type = TYPE_U16,   .default_value = {.u16 = LCD_SH1107_PARAM_DEFAULT_DISP_OFFSET },       .rest_name = "displayOffset",                      .min = 0,  .max = UINT8_MAX},
    [NVS_CONFIG_DISPLAY_TIMEOUT]                       = {.nvs_key_name = "displayTimeout",  .type = TYPE_I32,   .default_value = {.i32 = -1},                                          .rest_name = "displayTimeout",                     .min = -1, .max = UINT16_MAX},

    [NVS_CONFIG_AUTO_FAN_SPEED]                        = {.nvs_key_name = "autofanspeed",    .type = TYPE_BOOL,  .default_value = {.b   = true},                                        .rest_name = "autofanspeed",                       .min = 0,  .max = 1},
    [NVS_CONFIG_MANUAL_FAN_SPEED]                      = {.nvs_key_name = "manualfanspeed",  .type = TYPE_U16,   .default_value = {.u16 = 100},                                         .rest_name = "manualFanSpeed",                     .min = 0,  .max = 100},
    [NVS_CONFIG_MIN_FAN_SPEED]                         = {.nvs_key_name = "minfanspeed",     .type = TYPE_U16,   .default_value = {.u16 = FAN_DEFAULT_MIN_PERCENT},                     .rest_name = "minFanSpeed",                        .min = 0,  .max = 99},
    [NVS_CONFIG_TEMP_TARGET]                           = {.nvs_key_name = "temptarget",      .type = TYPE_U16,   .default_value = {.u16 = FAN_DEFAULT_TARGET_C},                        .rest_name = "temptarget",                         .min = 35, .max = 66},
    [NVS_CONFIG_OVERHEAT_MODE]                         = {.nvs_key_name = "overheat_mode",   .type = TYPE_BOOL,                                                                         .rest_name = "overheat_mode",                      .min = 0,  .max = 0},

    [NVS_CONFIG_STATISTICS_FREQUENCY]                  = {.nvs_key_name = "statsFrequency",  .type = TYPE_U16,                                                                          .rest_name = "statsFrequency",                     .min = 0,  .max = UINT16_MAX},

    [NVS_CONFIG_BEST_DIFF]                             = {.nvs_key_name = "bestdiff",        .type = TYPE_U64},
    [NVS_CONFIG_SELF_TEST]                             = {.nvs_key_name = "selftest",        .type = TYPE_BOOL},
    [NVS_CONFIG_SWARM]                                 = {.nvs_key_name = "swarmconfig",     .type = TYPE_STR,   .default_value = {.str = ""}},
    [NVS_CONFIG_THEME_SCHEME]                          = {.nvs_key_name = "themescheme",     .type = TYPE_STR,   .default_value = {.str = DEFAULT_THEME}},
    [NVS_CONFIG_THEME_COLORS]                          = {.nvs_key_name = "themecolors",     .type = TYPE_STR,   .default_value = {.str = DEFAULT_COLORS}},
    
    [NVS_CONFIG_BOARD_VERSION]                         = {.nvs_key_name = "boardversion",    .type = TYPE_STR,   .default_value = {.str = "000"}, .rest_name = "boardVersion", .min = 0, .max = 32},
    [NVS_CONFIG_DEVICE_MODEL]                          = {.nvs_key_name = "devicemodel",     .type = TYPE_STR,   .default_value = {.str = "unknown"}},
    [NVS_CONFIG_ASIC_MODEL]                            = {.nvs_key_name = "asicmodel",       .type = TYPE_STR,   .default_value = {.str = "unknown"}},
    [NVS_CONFIG_PLUG_SENSE]                            = {.nvs_key_name = "plug_sense",      .type = TYPE_BOOL},
    [NVS_CONFIG_ASIC_ENABLE]                           = {.nvs_key_name = "asic_enable",     .type = TYPE_BOOL},
    [NVS_CONFIG_EMC2101]                               = {.nvs_key_name = "EMC2101",         .type = TYPE_BOOL},
    [NVS_CONFIG_EMC2103]                               = {.nvs_key_name = "EMC2103",         .type = TYPE_BOOL},
    [NVS_CONFIG_EMC2302]                               = {.nvs_key_name = "EMC2302",         .type = TYPE_BOOL},
    [NVS_CONFIG_EMC_INTERNAL_TEMP]                     = {.nvs_key_name = "emc_int_temp",    .type = TYPE_BOOL},
    [NVS_CONFIG_EMC_IDEALITY_FACTOR]                   = {.nvs_key_name = "emc_ideality_f",  .type = TYPE_U16},
    [NVS_CONFIG_EMC_BETA_COMPENSATION]                 = {.nvs_key_name = "emc_beta_comp",   .type = TYPE_U16},
    [NVS_CONFIG_TEMP_OFFSET]                           = {.nvs_key_name = "temp_offset",     .type = TYPE_I32},
    [NVS_CONFIG_DS4432U]                               = {.nvs_key_name = "DS4432U",         .type = TYPE_BOOL},
    [NVS_CONFIG_INA260]                                = {.nvs_key_name = "INA260",          .type = TYPE_BOOL},
    [NVS_CONFIG_TPS546]                                = {.nvs_key_name = "TPS546",          .type = TYPE_BOOL},
    [NVS_CONFIG_TMP1075]                               = {.nvs_key_name = "TMP1075",         .type = TYPE_BOOL},
    [NVS_CONFIG_POWER_CONSUMPTION_TARGET]              = {.nvs_key_name = "power_cons_tgt",  .type = TYPE_U16},
    [NVS_CONFIG_SN]                                    = {.nvs_key_name = "sn",    .type = TYPE_STR, .default_value = {.str = "000000000000"}},
    [NVS_CONFIG_DUID]                                  = {.nvs_key_name = "duid",  .type = TYPE_STR, .default_value = {.str = ""}},
    [NVS_CONFIG_PN]                                    = {.nvs_key_name = "pn",    .type = TYPE_STR, .default_value = {.str = "000000000000"}},
    [NVS_CONFIG_MANUAL_FACTORY_AUTO_START]             = {.nvs_key_name = "pt_auto_start",  .type = TYPE_BOOL},
    [NVS_CONFIG_FACTORY_PT_FREQ]                       = {.nvs_key_name = "pt_freq",      .type = TYPE_FLOAT, .default_value = {.f = FACTORY_AGING_DEFAULT_FREQUENCY_MHZ}},
    [NVS_CONFIG_FACTORY_PT_VOLTAGE]                    = {.nvs_key_name = "pt_vol",       .type = TYPE_U16, .default_value = {.u16 = FACTORY_AGING_DEFAULT_VOLTAGE_MV}},
    [NVS_CONFIG_FACTORY_PT_FAN_SPEED_MIN]              = {.nvs_key_name = "pt_fan_min",  .type = TYPE_U16, .default_value = {.u16 = 7200}},
    [NVS_CONFIG_FACTORY_PT_FAN_SPEED_MAX]              = {.nvs_key_name = "pt_fan_max",  .type = TYPE_U16, .default_value = {.u16 = 10800}},
    [NVS_CONFIG_FACTORY_PT_POWER_MIN]                  = {.nvs_key_name = "pt_power_min",  .type = TYPE_U16, .default_value = {.u16 = 0}},
    [NVS_CONFIG_FACTORY_PT_POWER_MAX]                  = {.nvs_key_name = "pt_power_max",  .type = TYPE_U16, .default_value = {.u16 = 0}},
    [NVS_CONFIG_FACTORY_PT_TEMP_MAX]                   = {.nvs_key_name = "pt_temp_max",   .type = TYPE_U16, .default_value = {.u16 = FACTORY_PT_DEFAULT_TEMP_MAX_C}},
    [NVS_CONFIG_FACTORY_PT_HASHRATE_MIN_PERCENT]       = {.nvs_key_name = "pt_hr_min_pct", .type = TYPE_U16, .default_value = {.u16 = FACTORY_PT_DEFAULT_HASHRATE_MIN_PERCENT}},
    [NVS_CONFIG_FACTORY_PT_LEAKAGE]                    = {.nvs_key_name = "pt_leak",      .type = TYPE_U64, .default_value = {.u64 = FACTORY_PT_LEAKAGE_DEFAULT}},
    [NVS_CONFIG_FACTORY_CONFIG_MIGRATED]                = {.nvs_key_name = "fac_cfg_migr", .type = TYPE_U16},
    [NVS_CONFIG_PT_RESET_MV]                           = {.nvs_key_name = "pt_reset_mv",   .type = TYPE_U16, .default_value = {.u16 = FACTORY_PT_LEAKAGE_DEFAULT_VOLTAGE_MV}},
    [NVS_CONFIG_PT_RESET_MIN_MA]                       = {.nvs_key_name = "pt_reset_min",  .type = TYPE_I32},
    [NVS_CONFIG_PT_RESET_MAX_MA]                       = {.nvs_key_name = "pt_reset_max",  .type = TYPE_I32, .default_value = {.i32 = UINT16_MAX}},
    [NVS_CONFIG_PT_RESET_SETTLE_MS]                    = {.nvs_key_name = "pt_reset_ms",   .type = TYPE_U16, .default_value = {.u16 = FACTORY_PT_LEAKAGE_DEFAULT_SETTLE_MS}},
    [NVS_CONFIG_FT2_JUDGE_SELF]                        = {.nvs_key_name = "ft2_judge_self", .type = TYPE_BOOL},
    [NVS_CONFIG_FT2_RISE_START_S]                      = {.nvs_key_name = "ft2_rise_start", .type = TYPE_I32},
    [NVS_CONFIG_FT2_RISE_END_S]                        = {.nvs_key_name = "ft2_rise_end",   .type = TYPE_I32},
    [NVS_CONFIG_FT2_RISE_INIT_AVG]                     = {.nvs_key_name = "ft2_ri_avg",     .type = TYPE_FLOAT, .default_value = {.f = -1.0f}},
    [NVS_CONFIG_FT2_RISE_LOCAL_AVG]                    = {.nvs_key_name = "ft2_rl_avg",     .type = TYPE_FLOAT, .default_value = {.f = -1.0f}},
    [NVS_CONFIG_FT2_RISE_INIT_PEAK]                    = {.nvs_key_name = "ft2_ri_peak",    .type = TYPE_FLOAT, .default_value = {.f = -1.0f}},
    [NVS_CONFIG_FT2_RISE_LOCAL_PEAK]                   = {.nvs_key_name = "ft2_rl_peak",    .type = TYPE_FLOAT, .default_value = {.f = -1.0f}},
    [NVS_CONFIG_FACTORY_FAN_CURVE_TARGET_RPM]          = {.nvs_key_name = "fan_curve",     .type = TYPE_STR, .default_value = {.str = "629,1699,2780,4178,5336,6390,7577,8028,8139,8219"}},
    [NVS_CONFIG_FACTORY_FAN_CURVE_MIN_RPM]             = {.nvs_key_name = "fan_curve_min", .type = TYPE_STR, .default_value = {.str = "100,100,100,100,100,100,100,100,100,100"}},
    [NVS_CONFIG_FACTORY_FAN_CURVE_MAX_RPM]             = {.nvs_key_name = "fan_curve_max", .type = TYPE_STR, .default_value = {.str = "9000,9000,9000,9000,9000,9000,9000,9000,9000,9000"}},
    [NVS_CONFIG_FACTORY_FAN_CURVE_DUTY_POINTS]         = {.nvs_key_name = "fan_curve_duty", .type = TYPE_STR, .default_value = {.str = "10,20,30,40,50,60,70,80,90,100"}},
    [NVS_CONFIG_FACTORY_MULTI_FAN]                     = {.nvs_key_name = "pt_multi_fan",  .type = TYPE_BOOL, .default_value = {.b = false}},
    [NVS_CONFIG_FACTORY_PT_FINISHED]                   = {.nvs_key_name = "pt_finished", .type = TYPE_BOOL, .default_value = {.b = false}},
    [NVS_CONFIG_FACTORY_PT_SUCCESS]                    = {.nvs_key_name = "pt_success", .type = TYPE_BOOL, .default_value = {.b = false}},
    [NVS_CONFIG_FACTORY_FINAL_TEST]                    = {.nvs_key_name = "ft_b",  .type = TYPE_BOOL},
    [NVS_CONFIG_FACTORY_FINAL_TEST_FINISHED]           = {.nvs_key_name = "ft_finished", .type = TYPE_BOOL, .default_value = {.b = false}},
    [NVS_CONFIG_FACTORY_FINAL_TEST_SUCCESS]            = {.nvs_key_name = "ft_success", .type = TYPE_BOOL, .default_value = {.b = false}},
    [NVS_CONFIG_FACTORY_FINAL_TEST_AUTO_CLEAR]                    = {.nvs_key_name = "ft_b_clear",  .type = TYPE_BOOL, .default_value = {.b = true}},
    [NVS_CONFIG_FACTORY_FINAL_TEST_TIME_MIN]           = {.nvs_key_name = "ft_time",  .type = TYPE_U16, .default_value = {.u16 = FACTORY_AGING_DEFAULT_DURATION_MIN}},
    [NVS_CONFIG_FACTORY_FINAL_TEST_FREQ]               = {.nvs_key_name = "ft_freq",  .type = TYPE_FLOAT, .default_value = {.f = FACTORY_AGING_DEFAULT_FREQUENCY_MHZ}},
    [NVS_CONFIG_FACTORY_FINAL_TEST_VOLTAGE]            = {.nvs_key_name = "ft_vol",  .type = TYPE_U16, .default_value = {.u16 = FACTORY_AGING_DEFAULT_VOLTAGE_MV}},
    [NVS_CONFIG_FACTORY_FINAL_TEST_POWER_MIN]          = {.nvs_key_name = "ft_power_min",  .type = TYPE_FLOAT, .default_value = {.f = FACTORY_AGING_DEFAULT_POWER_MIN_W}},
    [NVS_CONFIG_FACTORY_FINAL_TEST_POWER_MAX]          = {.nvs_key_name = "ft_power_max",  .type = TYPE_FLOAT, .default_value = {.f = FACTORY_AGING_DEFAULT_POWER_MAX_W}},
    [NVS_CONFIG_FACTORY_FINAL_TEST_GHS_MIN]            = {.nvs_key_name = "ft_ghs_min",  .type = TYPE_FLOAT, .default_value = {.f = FACTORY_AGING_DEFAULT_GHS_MIN}},
    [NVS_CONFIG_FACTORY_FINAL_TEST_GHS_MAX]            = {.nvs_key_name = "ft_ghs_max",  .type = TYPE_FLOAT, .default_value = {.f = FACTORY_AGING_DEFAULT_GHS_MAX}},
    [NVS_CONFIG_FACTORY_FINAL_TEST_ERROR_PERCENTAGE_MIN] = {.nvs_key_name = "ft_errp_min", .type = TYPE_FLOAT, .default_value = {.f = FACTORY_AGING_DEFAULT_ERROR_PERCENTAGE_MIN}},
    [NVS_CONFIG_FACTORY_FINAL_TEST_ERROR_PERCENTAGE_MAX] = {.nvs_key_name = "ft_errp_max", .type = TYPE_FLOAT, .default_value = {.f = FACTORY_AGING_DEFAULT_ERROR_PERCENTAGE_MAX}},
    [NVS_CONFIG_FACTORY_FINAL_TEST_ERROR_PERCENTAGE_DELAY] = {.nvs_key_name = "ft_errp_delay", .type = TYPE_U16, .default_value = {.u16 = 120}},
    [NVS_CONFIG_FACTORY_FINAL_TEST_ERROR_PERCENTAGE_TARGET_ERR_COUNT] = {.nvs_key_name = "ft_ecnt", .type = TYPE_U16, .default_value = {.u16 = 15}},
    [NVS_CONFIG_FACTORY_FINAL_TEST_ERROR_PERCENTAGE_HASHRATE_MIN] = {.nvs_key_name = "ft_ehrmin", .type = TYPE_FLOAT, .default_value = {.f = -1.0f}},
    [NVS_CONFIG_FACTORY_FINAL_TEST_POWER_TARGET_ERR_COUNT] = {.nvs_key_name = "ft_pcnt", .type = TYPE_U16, .default_value = {.u16 = 15}},
    [NVS_CONFIG_FACTORY_FINAL_TEST_FAN_RPM_MIN]         = {.nvs_key_name = "ft_fan_min", .type = TYPE_U16, .default_value = {.u16 = FACTORY_AGING_DEFAULT_FAN_RPM_MIN}},
    [NVS_CONFIG_FACTORY_FINAL_TEST_FAN_RPM_MAX]         = {.nvs_key_name = "ft_fan_max", .type = TYPE_U16, .default_value = {.u16 = FACTORY_AGING_DEFAULT_FAN_RPM_MAX}},
    [NVS_CONFIG_FACTORY_FINAL_TEST_FAN_TARGET_ERR_COUNT] = {.nvs_key_name = "ft_fan_cnt", .type = TYPE_U16, .default_value = {.u16 = FACTORY_FINAL_TEST_TARGET_ERR_COUNT_DEFAULT}},
    [NVS_CONFIG_FACTORY_FINAL_TEST_POOL_DETECT_TIMEOUT]  = {.nvs_key_name = "ft_pto", .type = TYPE_U16, .default_value = {.u16 = 60}},
    [NVS_CONFIG_FACTORY_FINAL_TEST_WIFI_DISCONNECT_TIMEOUT] = {.nvs_key_name = "ft_wifi_to", .type = TYPE_U16, .default_value = {.u16 = FACTORY_FINAL_TEST_WIFI_DISCONNECT_TIMEOUT_DEFAULT_S}},
    [NVS_CONFIG_FACTORY_FINAL_TEST_TARGET_TEMP]         = {.nvs_key_name = "ft_target_temp", .type = TYPE_U16, .default_value = {.u16 = 60}},
    [NVS_CONFIG_FACTORY_FINAL_TEST_POWER]              = {.nvs_key_name = "ft_power",  .type = TYPE_FLOAT},
    [NVS_CONFIG_FACTORY_FINAL_TEST_GHS]                = {.nvs_key_name = "ft_ghs",  .type = TYPE_FLOAT},
    [NVS_CONFIG_FACTORY_FINAL_TEST_TEMP_TARGET_ERR_COUNT]                = {.nvs_key_name = "ft_temp_count",  .type = TYPE_U16, .default_value = {.u16 = 5}},
    [NVS_CONFIG_FACTORY_FINAL_TEST_TEMP_HISTORY_ENABLED]                 = {.nvs_key_name = "ft_hist_en", .type = TYPE_BOOL, .default_value = {.b = false}},
    [NVS_CONFIG_FACTORY_FINAL_TEST_TEMP_HISTORY_INTERVAL]                = {.nvs_key_name = "ft_hist_int", .type = TYPE_U16, .default_value = {.u16 = 5}},
    [NVS_CONFIG_FACTORY_FT2_START_MODE]                 = {.nvs_key_name = "ft2_mode", .type = TYPE_U16, .default_value = {.u16 = FACTORY_FT2_START_MANUAL}},
    [NVS_CONFIG_FACTORY_FT2_TIME_MIN]                   = {.nvs_key_name = "ft2_time", .type = TYPE_U16, .default_value = {.u16 = FACTORY_AGING_DEFAULT_DURATION_MIN}},
    [NVS_CONFIG_FACTORY_FT2_FREQ]                       = {.nvs_key_name = "ft2_freq", .type = TYPE_FLOAT, .default_value = {.f = FACTORY_AGING_DEFAULT_FREQUENCY_MHZ}},
    [NVS_CONFIG_FACTORY_FT2_VOLTAGE]                    = {.nvs_key_name = "ft2_vol", .type = TYPE_U16, .default_value = {.u16 = FACTORY_AGING_DEFAULT_VOLTAGE_MV}},
    [NVS_CONFIG_FACTORY_FT2_POWER_MIN]                  = {.nvs_key_name = "ft2_pwr_min", .type = TYPE_FLOAT, .default_value = {.f = FACTORY_AGING_DEFAULT_POWER_MIN_W}},
    [NVS_CONFIG_FACTORY_FT2_POWER_MAX]                  = {.nvs_key_name = "ft2_pwr_max", .type = TYPE_FLOAT, .default_value = {.f = FACTORY_AGING_DEFAULT_POWER_MAX_W}},
    [NVS_CONFIG_FACTORY_FT2_GHS_MIN]                    = {.nvs_key_name = "ft2_ghs_min", .type = TYPE_FLOAT, .default_value = {.f = FACTORY_AGING_DEFAULT_GHS_MIN}},
    [NVS_CONFIG_FACTORY_FT2_GHS_MAX]                    = {.nvs_key_name = "ft2_ghs_max", .type = TYPE_FLOAT, .default_value = {.f = FACTORY_AGING_DEFAULT_GHS_MAX}},
    [NVS_CONFIG_FACTORY_FT2_ERROR_PERCENTAGE_MIN]       = {.nvs_key_name = "ft2_err_min", .type = TYPE_FLOAT, .default_value = {.f = FACTORY_AGING_DEFAULT_ERROR_PERCENTAGE_MIN}},
    [NVS_CONFIG_FACTORY_FT2_ERROR_PERCENTAGE_MAX]       = {.nvs_key_name = "ft2_err_max", .type = TYPE_FLOAT, .default_value = {.f = FACTORY_AGING_DEFAULT_ERROR_PERCENTAGE_MAX}},
    [NVS_CONFIG_FACTORY_FT2_ERROR_PERCENTAGE_DELAY]     = {.nvs_key_name = "ft2_err_delay", .type = TYPE_U16, .default_value = {.u16 = 120}},
    [NVS_CONFIG_FACTORY_FT2_ERROR_TARGET_COUNT]         = {.nvs_key_name = "ft2_err_cnt", .type = TYPE_U16, .default_value = {.u16 = FACTORY_FINAL_TEST_TARGET_ERR_COUNT_DEFAULT}},
    [NVS_CONFIG_FACTORY_FT2_ERROR_HASHRATE_MIN]         = {.nvs_key_name = "ft2_ehr_min", .type = TYPE_FLOAT, .default_value = {.f = FACTORY_FT2_DEFAULT_ERROR_HASHRATE_MIN}},
    [NVS_CONFIG_FACTORY_FT2_POWER_TARGET_COUNT]         = {.nvs_key_name = "ft2_pwr_cnt", .type = TYPE_U16, .default_value = {.u16 = 20}},
    [NVS_CONFIG_FACTORY_FT2_FAN_RPM_MIN]                = {.nvs_key_name = "ft2_fan_min", .type = TYPE_U16, .default_value = {.u16 = FACTORY_AGING_DEFAULT_FAN_RPM_MIN}},
    [NVS_CONFIG_FACTORY_FT2_FAN_RPM_MAX]                = {.nvs_key_name = "ft2_fan_max", .type = TYPE_U16, .default_value = {.u16 = FACTORY_AGING_DEFAULT_FAN_RPM_MAX}},
    [NVS_CONFIG_FACTORY_FT2_FAN_TARGET_COUNT]           = {.nvs_key_name = "ft2_fan_cnt", .type = TYPE_U16, .default_value = {.u16 = FACTORY_FINAL_TEST_TARGET_ERR_COUNT_DEFAULT}},
    [NVS_CONFIG_FACTORY_FT2_TARGET_TEMP]                = {.nvs_key_name = "ft2_temp", .type = TYPE_U16, .default_value = {.u16 = 60}},
    [NVS_CONFIG_FACTORY_FT2_TEMP_TARGET_COUNT]          = {.nvs_key_name = "ft2_tmp_cnt", .type = TYPE_U16, .default_value = {.u16 = 5}},
    [NVS_CONFIG_FACTORY_FT2_TEMP_HISTORY_ENABLED]       = {.nvs_key_name = "ft2_hist_en", .type = TYPE_BOOL, .default_value = {.b = false}},
    [NVS_CONFIG_FACTORY_FT2_PWR_TEMP_HISTORY_ENABLED]   = {.nvs_key_name = "ft2_pwr_hist_en", .type = TYPE_BOOL, .default_value = {.b = false}},
    [NVS_CONFIG_FACTORY_FT2_TEMP_HISTORY_INTERVAL]      = {.nvs_key_name = "ft2_hist_int", .type = TYPE_U16, .default_value = {.u16 = 5}},
    [NVS_CONFIG_FACTORY_FT2_RETRY_ON_FAILURE]           = {.nvs_key_name = "ft2_retry", .type = TYPE_BOOL, .default_value = {.b = true}},
    [NVS_CONFIG_FACTORY_FT2_FINISHED]                   = {.nvs_key_name = "ft2_finished", .type = TYPE_BOOL},
    [NVS_CONFIG_FACTORY_FT2_SUCCESS]                    = {.nvs_key_name = "ft2_success", .type = TYPE_BOOL},
    [NVS_CONFIG_FACTORY_FT2_ERROR_CODE]                 = {.nvs_key_name = "ft2_code", .type = TYPE_U64},
    [NVS_CONFIG_FACTORY_FT2_ERROR_MSG]                  = {.nvs_key_name = "ft2_msg", .type = TYPE_STR, .default_value = {.str = ""}},
    [NVS_CONFIG_FACTORY_FT2_POWER]                      = {.nvs_key_name = "ft2_power", .type = TYPE_FLOAT},
    [NVS_CONFIG_FACTORY_FT2_GHS]                        = {.nvs_key_name = "ft2_ghs", .type = TYPE_FLOAT},
    [NVS_CONFIG_FACTORY_FT2_ELAPSED]                    = {.nvs_key_name = "ft2_elapsed", .type = TYPE_U64},
    [NVS_CONFIG_FACTORY_FT2_RISE_RESULT_FLAGS]          = {.nvs_key_name = "ft2_rise_flags", .type = TYPE_U16, .default_value = {.u16 = UINT16_MAX}},
    [NVS_CONFIG_FACTORY_FT2_RISE_RESULT_INIT_AVG]       = {.nvs_key_name = "ft2_ri_avg_res", .type = TYPE_FLOAT},
    [NVS_CONFIG_FACTORY_FT2_RISE_RESULT_LOCAL_AVG]      = {.nvs_key_name = "ft2_rl_avg_res", .type = TYPE_FLOAT},
    [NVS_CONFIG_FACTORY_FT2_RISE_RESULT_INIT_PEAK]      = {.nvs_key_name = "ft2_ri_peak_res", .type = TYPE_FLOAT},
    [NVS_CONFIG_FACTORY_FT2_RISE_RESULT_LOCAL_PEAK]     = {.nvs_key_name = "ft2_rl_peak_res", .type = TYPE_FLOAT},
    [NVS_CONFIG_SECRET_KEY]                            = {.nvs_key_name = "sec_key",  .type = TYPE_STR},
    [NVS_CONFIG_HTTP_SERVER_URL]                       = {.nvs_key_name = "http_server",  .type = TYPE_STR, .default_value = {.str = "https://warranty.ustarminer.com"}, .rest_name = "http_server", .min = 0, .max = NVS_STR_LIMIT},
    [NVS_CONFIG_HTTP_SERVER_REGISTER]                  = {.nvs_key_name = "http_register",  .type = TYPE_BOOL, .default_value = {.b = false}, .rest_name = "http_register", .min = 0, .max = 1},
    [NVS_CONFIG_COMMON_TIMEZONE]                       = {.nvs_key_name = "timezone",  .type = TYPE_STR, .default_value = {.str = "UTC"}, .rest_name = "timezone", .min = 1, .max = 8},
    [NVS_CONFIG_COMMON_NTP_SERVER]                     = {.nvs_key_name = "ntp_server", .type = TYPE_STR, .default_value = {.str = "time1.aliyun.com,time.google.com,0.pool.ntp.org,1.pool.ntp.org"}, .rest_name = "ntp_server", .min = 1, .max = NVS_STR_LIMIT},
    [NVS_CONFIG_COMMON_SCHEDULED_ON_HOUR]              = {.nvs_key_name = "sch_on_hour",  .type = TYPE_U16, .default_value = {.u16 = 0}, .rest_name = "sch_on_hour", .min = 0,  .max = 23},
    [NVS_CONFIG_COMMON_SCHEDULED_ON_MIN]               = {.nvs_key_name = "sch_on_min",  .type = TYPE_U16, .default_value = {.u16 = 0}, .rest_name = "sch_on_min", .min = 0,  .max = 59},
    [NVS_CONFIG_COMMON_SCHEDULED_ON_SEC]               = {.nvs_key_name = "sch_on_sec",  .type = TYPE_U16, .default_value = {.u16 = 0}, .rest_name = "sch_on_sec", .min = 0,  .max = 59},
    [NVS_CONFIG_COMMON_SCHEDULED_OFF_HOUR]             = {.nvs_key_name = "sch_off_hour",  .type = TYPE_U16, .default_value = {.u16 = 0}, .rest_name = "sch_off_hour", .min = 0,  .max = 23},
    [NVS_CONFIG_COMMON_SCHEDULED_OFF_MIN]              = {.nvs_key_name = "sch_off_min",  .type = TYPE_U16, .default_value = {.u16 = 0}, .rest_name = "sch_off_min", .min = 0,  .max = 59},
    [NVS_CONFIG_COMMON_SCHEDULED_OFF_SEC]              = {.nvs_key_name = "sch_off_sec",  .type = TYPE_U16, .default_value = {.u16 = 0}, .rest_name = "sch_off_sec", .min = 0,  .max = 59},
    [NVS_CONFIG_COMMON_SCHEDULED1_ON_HOUR]             = {.nvs_key_name = "sch1_on_hour",  .type = TYPE_U16, .default_value = {.u16 = 0}, .rest_name = "sch1_on_hour", .min = 0,  .max = 23},
    [NVS_CONFIG_COMMON_SCHEDULED1_ON_MIN]              = {.nvs_key_name = "sch1_on_min",  .type = TYPE_U16, .default_value = {.u16 = 0}, .rest_name = "sch1_on_min", .min = 0,  .max = 59},
    [NVS_CONFIG_COMMON_SCHEDULED1_ON_SEC]              = {.nvs_key_name = "sch1_on_sec",  .type = TYPE_U16, .default_value = {.u16 = 0}, .rest_name = "sch1_on_sec", .min = 0,  .max = 59},
    [NVS_CONFIG_COMMON_SCHEDULED1_OFF_HOUR]            = {.nvs_key_name = "sch1_off_hour",  .type = TYPE_U16, .default_value = {.u16 = 0}, .rest_name = "sch1_off_hour", .min = 0,  .max = 23},
    [NVS_CONFIG_COMMON_SCHEDULED1_OFF_MIN]             = {.nvs_key_name = "sch1_off_min",  .type = TYPE_U16, .default_value = {.u16 = 0}, .rest_name = "sch1_off_min", .min = 0,  .max = 59},
    [NVS_CONFIG_COMMON_SCHEDULED1_OFF_SEC]             = {.nvs_key_name = "sch1_off_sec",  .type = TYPE_U16, .default_value = {.u16 = 0}, .rest_name = "sch1_off_sec", .min = 0,  .max = 59},
    [NVS_CONFIG_COMMON_SCHEDULED2_ON_HOUR]             = {.nvs_key_name = "sch2_on_hour",  .type = TYPE_U16, .default_value = {.u16 = 0}, .rest_name = "sch2_on_hour", .min = 0,  .max = 23},
    [NVS_CONFIG_COMMON_SCHEDULED2_ON_MIN]              = {.nvs_key_name = "sch2_on_min",  .type = TYPE_U16, .default_value = {.u16 = 0}, .rest_name = "sch2_on_min", .min = 0,  .max = 59},
    [NVS_CONFIG_COMMON_SCHEDULED2_ON_SEC]              = {.nvs_key_name = "sch2_on_sec",  .type = TYPE_U16, .default_value = {.u16 = 0}, .rest_name = "sch2_on_sec", .min = 0,  .max = 59},
    [NVS_CONFIG_COMMON_SCHEDULED2_OFF_HOUR]            = {.nvs_key_name = "sch2_off_hour",  .type = TYPE_U16, .default_value = {.u16 = 0}, .rest_name = "sch2_off_hour", .min = 0,  .max = 23},
    [NVS_CONFIG_COMMON_SCHEDULED2_OFF_MIN]             = {.nvs_key_name = "sch2_off_min",  .type = TYPE_U16, .default_value = {.u16 = 0}, .rest_name = "sch2_off_min", .min = 0,  .max = 59},
    [NVS_CONFIG_COMMON_SCHEDULED2_OFF_SEC]             = {.nvs_key_name = "sch2_off_sec",  .type = TYPE_U16, .default_value = {.u16 = 0}, .rest_name = "sch2_off_sec", .min = 0,  .max = 59},
    [NVS_CONFIG_COMMON_SCHEDULED3_ON_HOUR]             = {.nvs_key_name = "sch3_on_hour",  .type = TYPE_U16, .default_value = {.u16 = 0}, .rest_name = "sch3_on_hour", .min = 0,  .max = 23},
    [NVS_CONFIG_COMMON_SCHEDULED3_ON_MIN]              = {.nvs_key_name = "sch3_on_min",   .type = TYPE_U16, .default_value = {.u16 = 0}, .rest_name = "sch3_on_min", .min = 0,  .max = 59},
    [NVS_CONFIG_COMMON_SCHEDULED3_ON_SEC]              = {.nvs_key_name = "sch3_on_sec",   .type = TYPE_U16, .default_value = {.u16 = 0}, .rest_name = "sch3_on_sec", .min = 0,  .max = 59},
    [NVS_CONFIG_COMMON_SCHEDULED3_OFF_HOUR]            = {.nvs_key_name = "sch3_off_hour", .type = TYPE_U16, .default_value = {.u16 = 0}, .rest_name = "sch3_off_hour", .min = 0,  .max = 23},
    [NVS_CONFIG_COMMON_SCHEDULED3_OFF_MIN]             = {.nvs_key_name = "sch3_off_min",  .type = TYPE_U16, .default_value = {.u16 = 0}, .rest_name = "sch3_off_min", .min = 0,  .max = 59},
    [NVS_CONFIG_COMMON_SCHEDULED3_OFF_SEC]             = {.nvs_key_name = "sch3_off_sec",  .type = TYPE_U16, .default_value = {.u16 = 0}, .rest_name = "sch3_off_sec", .min = 0,  .max = 59},
    [NVS_CONFIG_COMMON_SCHEDULED4_ON_HOUR]             = {.nvs_key_name = "sch4_on_hour",  .type = TYPE_U16, .default_value = {.u16 = 0}, .rest_name = "sch4_on_hour", .min = 0,  .max = 23},
    [NVS_CONFIG_COMMON_SCHEDULED4_ON_MIN]              = {.nvs_key_name = "sch4_on_min",   .type = TYPE_U16, .default_value = {.u16 = 0}, .rest_name = "sch4_on_min", .min = 0,  .max = 59},
    [NVS_CONFIG_COMMON_SCHEDULED4_ON_SEC]              = {.nvs_key_name = "sch4_on_sec",   .type = TYPE_U16, .default_value = {.u16 = 0}, .rest_name = "sch4_on_sec", .min = 0,  .max = 59},
    [NVS_CONFIG_COMMON_SCHEDULED4_OFF_HOUR]            = {.nvs_key_name = "sch4_off_hour", .type = TYPE_U16, .default_value = {.u16 = 0}, .rest_name = "sch4_off_hour", .min = 0,  .max = 23},
    [NVS_CONFIG_COMMON_SCHEDULED4_OFF_MIN]             = {.nvs_key_name = "sch4_off_min",  .type = TYPE_U16, .default_value = {.u16 = 0}, .rest_name = "sch4_off_min", .min = 0,  .max = 59},
    [NVS_CONFIG_COMMON_SCHEDULED4_OFF_SEC]             = {.nvs_key_name = "sch4_off_sec",  .type = TYPE_U16, .default_value = {.u16 = 0}, .rest_name = "sch4_off_sec", .min = 0,  .max = 59},
    [NVS_CONFIG_COMMON_SCHEDULED5_ON_HOUR]             = {.nvs_key_name = "sch5_on_hour",  .type = TYPE_U16, .default_value = {.u16 = 0}, .rest_name = "sch5_on_hour", .min = 0,  .max = 23},
    [NVS_CONFIG_COMMON_SCHEDULED5_ON_MIN]              = {.nvs_key_name = "sch5_on_min",   .type = TYPE_U16, .default_value = {.u16 = 0}, .rest_name = "sch5_on_min", .min = 0,  .max = 59},
    [NVS_CONFIG_COMMON_SCHEDULED5_ON_SEC]              = {.nvs_key_name = "sch5_on_sec",   .type = TYPE_U16, .default_value = {.u16 = 0}, .rest_name = "sch5_on_sec", .min = 0,  .max = 59},
    [NVS_CONFIG_COMMON_SCHEDULED5_OFF_HOUR]            = {.nvs_key_name = "sch5_off_hour", .type = TYPE_U16, .default_value = {.u16 = 0}, .rest_name = "sch5_off_hour", .min = 0,  .max = 23},
    [NVS_CONFIG_COMMON_SCHEDULED5_OFF_MIN]             = {.nvs_key_name = "sch5_off_min",  .type = TYPE_U16, .default_value = {.u16 = 0}, .rest_name = "sch5_off_min", .min = 0,  .max = 59},
    [NVS_CONFIG_COMMON_SCHEDULED5_OFF_SEC]             = {.nvs_key_name = "sch5_off_sec",  .type = TYPE_U16, .default_value = {.u16 = 0}, .rest_name = "sch5_off_sec", .min = 0,  .max = 59},
    [NVS_CONFIG_COMMON_WORK_MODE]                      = {.nvs_key_name = "work_mode",  .type = TYPE_U16, .default_value = {.u16 = 0}, .rest_name = "work_mode", .min = 0, .max = 16},
    [NVS_CONFIG_COMMON_POWER_MODE]                     = {.nvs_key_name = "power_mode", .type = TYPE_U16, .default_value = {.u16 = 1}, .rest_name = "power_mode", .min = 0, .max = 16},
    [NVS_CONFIG_FACTORY_SKIP_ITEMS]                    = {.nvs_key_name = "ft_skip_items",  .type = TYPE_STR, .default_value = {.str = ""}},
    [NVS_CONFIG_HTTP_SERVER_BIND_USER]                  = {.nvs_key_name = "http_bind",  .type = TYPE_BOOL, .default_value = {.b = false}, .rest_name = "http_bind", .min = 0, .max = 1},
    [NVS_CONFIG_VOLTAGE_TUNING_ENABLED]                  = {.nvs_key_name = "vcore_tune_en", .type = TYPE_BOOL, .default_value = {.b = true}, .rest_name = "voltageTuningEnabled", .min = 0, .max = 1},
    [NVS_CONFIG_FACTORY_SERIAL_ENABLED]                  = {.nvs_key_name = "factory_usb_en", .type = TYPE_BOOL, .default_value = {.b = true}, .rest_name = "factorySerialEnabled", .min = 0, .max = 1},
    [NVS_CONFIG_FACTORY_FINAL_TEST_VOLTAGE_TUNING_ENABLED] = {.nvs_key_name = "ft_tune_en", .type = TYPE_BOOL, .default_value = {.b = true}},
    [NVS_CONFIG_FACTORY_FT2_VOLTAGE_TUNING_ENABLED] = {.nvs_key_name = "ft2_tune_en", .type = TYPE_BOOL, .default_value = {.b = true}},
    [NVS_CONFIG_AMBI_TEMP_INIT] = {.nvs_key_name = "ambi_init", .type = TYPE_FLOAT},
    [NVS_CONFIG_AMBI_TEMP_INIT_VALID] = {.nvs_key_name = "ambi_init_ok", .type = TYPE_BOOL},
    [NVS_CONFIG_FACTORY_FINAL_TEST_AMBI_TEMP_INIT] = {.nvs_key_name = "ft_ambi_init", .type = TYPE_FLOAT},
    [NVS_CONFIG_FACTORY_FINAL_TEST_AMBI_TEMP_INIT_VALID] = {.nvs_key_name = "ft_ambi_ok", .type = TYPE_BOOL},
    [NVS_CONFIG_FACTORY_FT2_AMBI_TEMP_INIT] = {.nvs_key_name = "ft2_ambi_init", .type = TYPE_FLOAT},
    [NVS_CONFIG_FACTORY_FT2_AMBI_TEMP_INIT_VALID] = {.nvs_key_name = "ft2_ambi_ok", .type = TYPE_BOOL},
    [NVS_CONFIG_FACTORY_FINAL_TEST_VT_STATUS] = {.nvs_key_name = "ft_vt_status", .type = TYPE_U64},
    [NVS_CONFIG_FACTORY_FT2_VT_STATUS] = {.nvs_key_name = "ft2_vt_status", .type = TYPE_U64},
    [NVS_CONFIG_FACTORY_FT2_STARTUP_COOLING_S] = {.nvs_key_name = "ft2_cool_s", .type = TYPE_U16,
        .default_value = {.u16 = FACTORY_AGING_STARTUP_COOLING_DEFAULT_S}},
    [NVS_CONFIG_FACTORY_FINAL_TEST_STARTUP_COOLING_S] = {.nvs_key_name = "ft_cool_s", .type = TYPE_U16,
        .default_value = {.u16 = FACTORY_AGING_STARTUP_COOLING_DEFAULT_S}},
    [NVS_CONFIG_FACTORY_FINAL_TEST_STARTUP_COOLING_MODE] = {.nvs_key_name = "ft_cool_mode", .type = TYPE_U16,
        .default_value = {.u16 = FACTORY_AGING_STARTUP_COOLING_TIME_ONLY}},
    [NVS_CONFIG_FACTORY_FINAL_TEST_STARTUP_COOLING_TEMP] = {.nvs_key_name = "ft_cool_temp", .type = TYPE_FLOAT,
        .default_value = {.f = FACTORY_AGING_STARTUP_COOLING_TEMP_DEFAULT_C}},
    [NVS_CONFIG_FACTORY_FT2_STARTUP_COOLING_MODE] = {.nvs_key_name = "ft2_cool_mode", .type = TYPE_U16,
        .default_value = {.u16 = FACTORY_AGING_STARTUP_COOLING_TIME_ONLY}},
    [NVS_CONFIG_FACTORY_FT2_STARTUP_COOLING_TEMP] = {.nvs_key_name = "ft2_cool_temp", .type = TYPE_FLOAT,
        .default_value = {.f = FACTORY_AGING_STARTUP_COOLING_TEMP_DEFAULT_C}},
    [NVS_CONFIG_VOLTAGE_TUNING_EVAL_S] = {.nvs_key_name = "vt_eval_s", .type = TYPE_U16,
        .default_value = {.u16 = VOLTAGE_TUNING_EVAL_NORMAL_MIN_S}},
    [NVS_CONFIG_FACTORY_FINAL_TEST_VOLTAGE_TUNING_EVAL_S] = {.nvs_key_name = "ft_vt_eval_s", .type = TYPE_U16,
        .default_value = {.u16 = VOLTAGE_TUNING_EVAL_AGING_MIN_S}},
    [NVS_CONFIG_FACTORY_FT2_VOLTAGE_TUNING_EVAL_S] = {.nvs_key_name = "ft2_vt_eval_s", .type = TYPE_U16,
        .default_value = {.u16 = VOLTAGE_TUNING_EVAL_AGING_MIN_S}},
    [NVS_CONFIG_FACTORY_FT2_STARTUP_PREPARE_S] = {.nvs_key_name = "ft2_prepare_s", .type = TYPE_U16,
        .default_value = {.u16 = FACTORY_FT2_STARTUP_PREPARE_MIN_S}},
    [NVS_CONFIG_VT_DIRECTION] = {.nvs_key_name = "vt_dir", .type = TYPE_U16},
    [NVS_CONFIG_FT_VT_DIRECTION] = {.nvs_key_name = "ft_vt_dir", .type = TYPE_U16},
    [NVS_CONFIG_FT2_VT_DIRECTION] = {.nvs_key_name = "ft2_vt_dir", .type = TYPE_U16},
    [NVS_CONFIG_VT_MIN_MV] = {.nvs_key_name = "vt_min_mv", .type = TYPE_U16,
        .default_value = {.u16 = VOLTAGE_TUNING_MIN_MV}},
    [NVS_CONFIG_FT_VT_MIN_MV] = {.nvs_key_name = "ft_vt_min_mv", .type = TYPE_U16,
        .default_value = {.u16 = VOLTAGE_TUNING_MIN_MV}},
    [NVS_CONFIG_FT2_VT_MIN_MV] = {.nvs_key_name = "ft2_vt_min_mv", .type = TYPE_U16,
        .default_value = {.u16 = VOLTAGE_TUNING_MIN_MV}},
    [NVS_CONFIG_VT_MAX_MV] = {.nvs_key_name = "vt_max_mv", .type = TYPE_U16,
        .default_value = {.u16 = VOLTAGE_TUNING_DEFAULT_MAX_MV}},
    [NVS_CONFIG_FT_VT_MAX_MV] = {.nvs_key_name = "ft_vt_max_mv", .type = TYPE_U16,
        .default_value = {.u16 = VOLTAGE_TUNING_DEFAULT_MAX_MV}},
    [NVS_CONFIG_FT2_VT_MAX_MV] = {.nvs_key_name = "ft2_vt_max_mv", .type = TYPE_U16,
        .default_value = {.u16 = VOLTAGE_TUNING_DEFAULT_MAX_MV}},
    [NVS_CONFIG_FT_VT_REPROBE] = {.nvs_key_name = "ft_vt_reprobe", .type = TYPE_BOOL},
    [NVS_CONFIG_FT2_VT_REPROBE] = {.nvs_key_name = "ft2_vt_reprobe", .type = TYPE_BOOL},
    [NVS_CONFIG_VT_WARMUP_S] = {.nvs_key_name = "vt_warmup_s", .type = TYPE_U16,
        .default_value = {.u16 = VOLTAGE_TUNING_WARMUP_DEFAULT_S}},
    [NVS_CONFIG_FT_VT_WARMUP_S] = {.nvs_key_name = "ft_vt_warmup_s", .type = TYPE_U16,
        .default_value = {.u16 = VOLTAGE_TUNING_WARMUP_DEFAULT_S}},
    [NVS_CONFIG_FT2_VT_WARMUP_S] = {.nvs_key_name = "ft2_vt_warmup_s", .type = TYPE_U16,
        .default_value = {.u16 = VOLTAGE_TUNING_WARMUP_DEFAULT_S}},
    [NVS_CONFIG_VT_TARGET_TEMP] = {.nvs_key_name = "vt_target_c", .type = TYPE_U16,
        .default_value = {.u16 = VOLTAGE_TUNING_TARGET_DEFAULT_C}},
    [NVS_CONFIG_FT_VT_TARGET_TEMP] = {.nvs_key_name = "ft_vt_target_c", .type = TYPE_U16,
        .default_value = {.u16 = VOLTAGE_TUNING_TARGET_DEFAULT_C}},
    [NVS_CONFIG_FT2_VT_TARGET_TEMP] = {.nvs_key_name = "ft2_vt_target_c", .type = TYPE_U16,
        .default_value = {.u16 = VOLTAGE_TUNING_TARGET_DEFAULT_C}},
    [NVS_CONFIG_FT_VT_DEFAULT_FAN] = {.nvs_key_name = "ft_vt_def_fan", .type = TYPE_BOOL,
        .default_value = {.b = true}},
    [NVS_CONFIG_FT2_VT_DEFAULT_FAN] = {.nvs_key_name = "ft2_vt_def_fan", .type = TYPE_BOOL,
        .default_value = {.b = true}},
    [NVS_CONFIG_FT_VT_FORCE_SCREENING] = {.nvs_key_name = "ft_vt_force", .type = TYPE_BOOL},
};

Settings *nvs_config_get_settings(NvsConfigKey key)
{
    if (key < 0 || key >= NVS_CONFIG_COUNT) {
        ESP_LOGE(TAG, "Invalid key enum %d", key);
        return NULL;
    }
    return &settings[key];
}

static bool is_certificate_key(NvsConfigKey key)
{
    return key == NVS_CONFIG_STRATUM_CERT || key == NVS_CONFIG_FALLBACK_STRATUM_CERT;
}

static const NvsConfigKey certificate_keys[] = {NVS_CONFIG_STRATUM_CERT, NVS_CONFIG_FALLBACK_STRATUM_CERT};

static nvs_handle_t setting_handle(NvsConfigKey key)
{
    return s_certs_migrated && is_certificate_key(key) ? s_cert_handle : handle;
}

static esp_err_t check_certificate_partition_empty(const esp_partition_t *partition)
{
    uint8_t block[128];
    for (size_t offset = 0; offset < partition->size; offset += sizeof(block)) {
        esp_err_t err = esp_partition_read(partition, offset, block, sizeof(block));
        if (err != ESP_OK) return err;
        for (size_t i = 0; i < sizeof(block); ++i) {
            if (block[i] != 0xff) return ESP_ERR_INVALID_STATE;
        }
    }
    return ESP_OK;
}

static esp_err_t claim_certificate_storage(bool *already_claimed)
{
    uint32_t physical_size, usable_size;
    esp_err_t err = esp_flash_get_physical_size(NULL, &physical_size);
    if (err == ESP_OK) err = esp_flash_get_size(NULL, &usable_size);
    if (err != ESP_OK) return err;
    if (physical_size < CERT_NVS_OFFSET + CERT_NVS_SIZE ||
        usable_size < CERT_NVS_OFFSET + CERT_NVS_SIZE) return ESP_ERR_INVALID_SIZE;

    const esp_partition_t *header_partition, *nvs_partition;
    // Register both regions at boot so the same layout works with the shipped partition table.
    err = esp_partition_register_external(NULL, CERT_HEADER_OFFSET, CERT_HEADER_SIZE, CERT_HEADER_PARTITION,
                                          ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_UNDEFINED,
                                          &header_partition);
    if (err != ESP_OK) return err;
    err = esp_partition_register_external(NULL, CERT_NVS_OFFSET, CERT_NVS_SIZE, CERT_NVS_PARTITION,
                                          ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_NVS, &nvs_partition);
    if (err != ESP_OK) {
        esp_partition_deregister_external(header_partition);
        return err;
    }

    CertificatePartitionHeader expected = {
        .magic = CERT_HEADER_MAGIC, .version = CERT_HEADER_VERSION,
        .nvs_offset = CERT_NVS_OFFSET, .nvs_size = CERT_NVS_SIZE,
    };
    expected.crc = esp_rom_crc32_le(UINT32_MAX, (const uint8_t *)&expected, offsetof(CertificatePartitionHeader, crc));
    CertificatePartitionHeader actual;
    err = esp_partition_read(header_partition, 0, &actual, sizeof(actual));
    if (err != ESP_OK) return err;
    *already_claimed = memcmp(&actual, &expected, sizeof(actual)) == 0;
    if (*already_claimed) return ESP_OK;

    err = check_certificate_partition_empty(header_partition);
    if (err == ESP_OK) err = check_certificate_partition_empty(nvs_partition);
    if (err == ESP_OK) err = esp_partition_write(header_partition, 0, &expected, sizeof(expected));
    if (err == ESP_OK) err = esp_partition_read(header_partition, 0, &actual, sizeof(actual));
    if (err == ESP_OK && memcmp(&actual, &expected, sizeof(actual)) != 0) return ESP_FAIL;
    return err;
}

static esp_err_t read_certificate_info(nvs_handle_t cert, uint32_t *info)
{
    esp_err_t err = nvs_get_u32(cert, CERT_NVS_INFO_KEY, info);
    if (err == ESP_OK && *info != CERT_NVS_INFO_PENDING && *info != CERT_NVS_INFO_DONE) {
        return ESP_ERR_INVALID_STATE;
    }
    return err;
}

static esp_err_t save_certificate_info(uint32_t info)
{
    esp_err_t err = nvs_set_u32(s_cert_handle, CERT_NVS_INFO_KEY, info);
    return err == ESP_OK ? nvs_commit(s_cert_handle) : err;
}

static esp_err_t migrate_certificate(NvsConfigKey key)
{
    const Settings *setting = &settings[key];
    size_t length = 0;
    esp_err_t err = nvs_get_str(handle, setting->nvs_key_name, NULL, &length);
    if (err == ESP_ERR_NVS_NOT_FOUND) length = strlen(setting->default_value.str) + 1;
    else if (err != ESP_OK) return err;
    if (length == 0 || length > NVS_STR_LIMIT + 1) return ESP_ERR_INVALID_SIZE;

    char *buffers = malloc(length * 2);
    if (!buffers) return ESP_ERR_NO_MEM;
    char *actual = buffers + length;
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        memcpy(buffers, setting->default_value.str, length);
        err = ESP_OK;
    } else {
        err = nvs_get_str(handle, setting->nvs_key_name, buffers, &length);
    }
    if (err == ESP_OK) err = nvs_set_str(s_cert_handle, setting->nvs_key_name, buffers);
    if (err == ESP_OK) err = nvs_commit(s_cert_handle);
    if (err == ESP_OK) {
        size_t actual_length = length;
        err = nvs_get_str(s_cert_handle, setting->nvs_key_name, actual, &actual_length);
        if (err == ESP_OK && (actual_length != length || memcmp(actual, buffers, length) != 0)) err = ESP_FAIL;
    }
    free(buffers);
    return err;
}

static esp_err_t nvs_config_init_certificates(void)
{
    bool already_claimed;
    esp_err_t err = claim_certificate_storage(&already_claimed);
    if (err != ESP_OK) return err;

    // A previously claimed partition may already hold the only valid certificates.
    s_certs_migrated = already_claimed;

    err = nvs_flash_init_partition(CERT_NVS_PARTITION);
    if (err != ESP_OK) return err;
    err = nvs_open_from_partition(CERT_NVS_PARTITION, NVS_CONFIG_NAMESPACE, NVS_READWRITE, &s_cert_handle);
    if (err != ESP_OK) return err;

    uint32_t info;
    err = read_certificate_info(s_cert_handle, &info);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        // New storage can be opened before the first metadata write. Certificates cannot precede it.
        err = ESP_OK;
        for (size_t i = 0; err == ESP_OK && i < sizeof(certificate_keys) / sizeof(certificate_keys[0]); ++i) {
            err = nvs_find_key(s_cert_handle, settings[certificate_keys[i]].nvs_key_name, NULL);
            if (err == ESP_OK) err = ESP_ERR_INVALID_STATE;
            else if (err == ESP_ERR_NVS_NOT_FOUND) err = ESP_OK;
        }
        info = CERT_NVS_INFO_PENDING;
        if (err == ESP_OK) {
            s_certs_migrated = false;
            err = save_certificate_info(info);
        }
    }
    if (err == ESP_OK) s_certs_migrated = info == CERT_NVS_INFO_DONE;

    if (!s_certs_migrated) {
        for (size_t i = 0; err == ESP_OK && i < sizeof(certificate_keys) / sizeof(certificate_keys[0]); ++i) {
            err = migrate_certificate(certificate_keys[i]);
        }
        if (err == ESP_OK) err = save_certificate_info(CERT_NVS_INFO_DONE);
    }
    if (err != ESP_OK) {
        nvs_close(s_cert_handle);
        s_cert_handle = 0;
        return err;
    }
    s_certs_migrated = true;

    for (size_t i = 0; i < sizeof(certificate_keys) / sizeof(certificate_keys[0]); ++i) {
        err = nvs_erase_key(handle, settings[certificate_keys[i]].nvs_key_name);
        if (err != ESP_OK && err != ESP_ERR_NVS_NOT_FOUND) return err;
    }
    return nvs_commit(handle);
}

static void nvs_config_init_fallback(NvsConfigKey key, Settings * setting)
{
    esp_err_t ret;
    if (key == NVS_CONFIG_ASIC_FREQUENCY) {
        if (nvs_find_key(handle, setting->nvs_key_name, NULL) == ESP_ERR_NVS_NOT_FOUND) {
            uint16_t val;
            ret = nvs_get_u16(handle, FALLBACK_KEY_ASICFREQUENCY, &val);
            if (ret == ESP_OK) {
                ESP_LOGI(TAG, "Migrating NVS config %s to %s (%d)", FALLBACK_KEY_ASICFREQUENCY, setting->nvs_key_name, val);
                char buf[32];
                snprintf(buf, sizeof(buf), "%d", val);
                nvs_set_str(handle, setting->nvs_key_name, buf);
            }
        }
    }
    if (key == NVS_CONFIG_MANUAL_FAN_SPEED) {
        if (nvs_find_key(handle, setting->nvs_key_name, NULL) == ESP_ERR_NVS_NOT_FOUND) {
            uint16_t val;
            ret = nvs_get_u16(handle, FALLBACK_KEY_FANSPEED, &val);
            if (ret == ESP_OK) {
                ESP_LOGI(TAG, "Migrating NVS config %s to %s (%d)", FALLBACK_KEY_FANSPEED, setting->nvs_key_name, val);
                nvs_set_u16(handle, setting->nvs_key_name, val);
            }
        }
    }
}

static void nvs_config_apply_fallback(NvsConfigKey key, Settings * setting)
{
    if (key == NVS_CONFIG_ASIC_FREQUENCY) {
        nvs_set_u16(handle, FALLBACK_KEY_ASICFREQUENCY, (uint16_t) setting->value.f);
    }
    if (key == NVS_CONFIG_MANUAL_FAN_SPEED) {
        nvs_set_u16(handle, FALLBACK_KEY_FANSPEED, setting->value.u16);
    }
}

static void nvs_queue_wait_release(NvsQueueWait *wait)
{
    portENTER_CRITICAL(&s_config_publication_mux);
    const bool last_reference = --wait->references == 0;
    portEXIT_CRITICAL(&s_config_publication_mux);
    if (last_reference) {
        vSemaphoreDelete(wait->done);
        free(wait);
    }
}

static void nvs_task(void *pvParameters)
{
    while (1) {
        ConfigUpdate update;
        if (xQueueReceive(nvs_save_queue, &update, portMAX_DELAY) == pdTRUE) {
            if (update.op == NVS_OP_WAIT_PENDING) {
                xSemaphoreGive(update.queue_wait->done);
                nvs_queue_wait_release(update.queue_wait);
                continue;
            }
            if (update.op == NVS_OP_RUN_SYNC) {
                NvsSyncCall *call = update.sync_call;
                call->result = call->operation(call->context);
                xSemaphoreGive(call->done);
                continue;
            }
            if (update.op == NVS_OP_SET_SN_AND_DUID) {
                Settings *sn_setting = nvs_config_get_settings(NVS_CONFIG_SN);
                Settings *duid_setting = nvs_config_get_settings(NVS_CONFIG_DUID);
                char encoded_duid[DUID_RAW_LEN + 1] = {0};
                char *old_sn = NULL;
                char *old_duid = NULL;
                esp_err_t ret = ESP_OK;

                if (!sn_setting || !duid_setting ||
                    sn_setting->type != TYPE_STR || duid_setting->type != TYPE_STR) {
                    ESP_LOGE(TAG, "SN/DUID settings are not available for queued update");
                    if (update.value.str) {
                        free(update.value.str);
                    }
                    continue;
                }

                nvs_config_generate_duid_for_sn(update.value.str, encoded_duid);

                if (sn_setting->value.str && duid_setting->value.str &&
                    strcmp(sn_setting->value.str, update.value.str) == 0 &&
                    strcmp(duid_setting->value.str, encoded_duid) == 0) {
                    free(update.value.str);
                    continue;
                }

                old_sn = sn_setting->value.str;
                sn_setting->value.str = update.value.str;
                ret = nvs_set_str(handle, sn_setting->nvs_key_name, sn_setting->value.str);
                if (ret == ESP_OK) {
                    old_duid = duid_setting->value.str;
                    duid_setting->value.str = safe_strdup(encoded_duid);
                    if (!duid_setting->value.str) {
                        ret = ESP_ERR_NO_MEM;
                    }
                }
                if (ret == ESP_OK) {
                    ret = nvs_set_str(handle, duid_setting->nvs_key_name, duid_setting->value.str);
                }
                if (ret == ESP_OK) {
                    ret = nvs_commit(handle);
                }

                if (ret != ESP_OK) {
                    ESP_LOGE(TAG, "Failed to update SN/DUID in NVS (%s)", esp_err_to_name(ret));
                    if (sn_setting->value.str != old_sn) {
                        free(sn_setting->value.str);
                        sn_setting->value.str = old_sn;
                    }
                    if (duid_setting->value.str != old_duid) {
                        free(duid_setting->value.str);
                        duid_setting->value.str = old_duid;
                    }
                } else {
                    if (old_sn) {
                        free(old_sn);
                    }
                    if (old_duid) {
                        free(old_duid);
                    }
                    ESP_LOGI(TAG, "Synchronized SN and DUID in NVS");
                }

                continue;
            }

            Settings *setting = nvs_config_get_settings(update.key);
            if (setting && setting->type == update.type) {
                const nvs_handle_t destination = setting_handle(update.key);
                if (!destination) {
                    ESP_LOGE(TAG, "Storage unavailable for %s", setting->nvs_key_name);
                    if (update.type == TYPE_STR) free(update.value.str);
                    continue;
                }
                esp_err_t ret = ESP_OK;
                char *old_str = NULL;
                switch (update.type) {
                    case TYPE_STR:
                        old_str = setting->value.str;
                        setting->value.str = update.value.str;
                        ret = nvs_set_str(destination, setting->nvs_key_name, setting->value.str);
                        break;
                    case TYPE_U16:
                        setting->value.u16 = update.value.u16;
                        ret = nvs_set_u16(handle, setting->nvs_key_name, setting->value.u16);
                        break;
                    case TYPE_I32:
                        setting->value.i32 = update.value.i32;
                        ret = nvs_set_i32(handle, setting->nvs_key_name, setting->value.i32);
                        break;
                    case TYPE_U64:
                        setting->value.u64 = update.value.u64;
                        ret = nvs_set_u64(handle, setting->nvs_key_name, setting->value.u64);
                        break;
                    case TYPE_FLOAT:
                        setting->value.f = update.value.f;
                        char buf[32];
                        snprintf(buf, sizeof(buf), "%f", setting->value.f);
                        ret = nvs_set_str(handle, setting->nvs_key_name, buf);
                        break;
                    case TYPE_BOOL:
                        setting->value.b = update.value.b;
                        ret = nvs_set_u16(handle, setting->nvs_key_name, setting->value.b ? 1 : 0);
                        break;
                }

                nvs_config_apply_fallback(update.key, setting);

                if (ret == ESP_OK) {
                    ret = nvs_commit(destination);
                    if (ret != ESP_OK) {
                        ESP_LOGE(TAG, "Failed to commit data to NVS");
                    }
                }
                if (old_str) free(old_str);
            } 
            else if (update.type == TYPE_STR) {
                free(update.value.str);
            }
        }
    }
}

// Initialize missing aging switches once, preserving the old shared setting on upgrade.
static void nvs_config_migrate_tuning_settings(void)
{
    const NvsConfigKey keys[] = {NVS_CONFIG_FACTORY_FINAL_TEST_VOLTAGE_TUNING_ENABLED,
                                NVS_CONFIG_FACTORY_FT2_VOLTAGE_TUNING_ENABLED};
    for (unsigned i = 0; i < sizeof(keys) / sizeof(keys[0]); i++) {
        Settings *setting = &settings[keys[i]];
        if (nvs_find_key(handle, setting->nvs_key_name, NULL) != ESP_ERR_NVS_NOT_FOUND) continue;
        setting->value.b = settings[NVS_CONFIG_VOLTAGE_TUNING_ENABLED].value.b;
        esp_err_t err = nvs_set_u16(handle, setting->nvs_key_name, setting->value.b);
        if (err == ESP_OK) err = nvs_commit(handle);
        if (err != ESP_OK) ESP_LOGW(TAG, "Could not persist %s: %s", setting->nvs_key_name, esp_err_to_name(err));
    }
}

esp_err_t nvs_config_init(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        nvs_flash_init();
    }

    err = nvs_open(NVS_CONFIG_NAMESPACE, NVS_READWRITE, &handle);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Could not open nvs");
        return err;
    }

    err = nvs_config_init_certificates();
    if (err != ESP_OK) ESP_LOGW(TAG, "Certificate storage initialization: %s", esp_err_to_name(err));

    // Load all
    for (NvsConfigKey key = 0; key < NVS_CONFIG_COUNT; key++) {
        Settings *setting = &settings[key];

        nvs_config_init_fallback(key, setting);

        esp_err_t ret;
        switch (setting->type) {
            case TYPE_STR: {
                size_t len = 0;
                const nvs_handle_t source = setting_handle(key);
                if (source) nvs_get_str(source, setting->nvs_key_name, NULL, &len);
                char *buf = len > 0 ? malloc(len) : NULL;
                if (buf) {
                    ret = nvs_get_str(source, setting->nvs_key_name, buf, &len);
                    setting->value.str = (ret == ESP_OK) ? buf : safe_strdup(setting->default_value.str);
                    if (ret != ESP_OK) free(buf);
                } else {
                    setting->value.str = safe_strdup(setting->default_value.str);
                }
                break;
            }
            case TYPE_U16: {
                uint16_t val;
                ret = nvs_get_u16(handle, setting->nvs_key_name, &val);
                setting->value.u16 = (ret == ESP_OK) ? val : setting->default_value.u16;
                break;
            }
            case TYPE_I32: {
                int32_t val;
                ret = nvs_get_i32(handle, setting->nvs_key_name, &val);
                setting->value.i32 = (ret == ESP_OK) ? val : setting->default_value.i32;
                break;
            }
            case TYPE_U64: {
                uint64_t val;
                ret = nvs_get_u64(handle, setting->nvs_key_name, &val);
                setting->value.u64 = (ret == ESP_OK) ? val : setting->default_value.u64;
                break;
            }
            case TYPE_FLOAT: {
                char buf[32];
                size_t len = sizeof(buf);
                ret = nvs_get_str(handle, setting->nvs_key_name, buf, &len);
                setting->value.f = (ret == ESP_OK) ? atof(buf) : setting->default_value.f;
                break;
            }
            case TYPE_BOOL: {
                uint16_t val;
                ret = nvs_get_u16(handle, setting->nvs_key_name, &val);
                setting->value.b = (ret == ESP_OK) ? (val != 0) : setting->default_value.b;
                break;
            }
        }
    }

    Settings *duid_setting = nvs_config_get_settings(NVS_CONFIG_DUID);
    if (duid_setting && duid_setting->type == TYPE_STR &&
        (!duid_setting->value.str || duid_setting->value.str[0] == '\0')) {
        nvs_config_sync_duid_internal(true);
    }

    s_nvs_init_task = xTaskGetCurrentTaskHandle();
    err = factory_settings_migrate_config();
    if (err != ESP_OK) ESP_LOGW(TAG, "Factory settings migration: %s", esp_err_to_name(err));
    nvs_config_migrate_tuning_settings();
    const esp_partition_t *running = esp_ota_get_running_partition();
    const bool ota_boot = running && running->subtype >= ESP_PARTITION_SUBTYPE_APP_OTA_MIN &&
                          running->subtype < ESP_PARTITION_SUBTYPE_APP_OTA_MAX;
    err = init_tuning_ceilings(ota_boot);
    if (err != ESP_OK) ESP_LOGW(TAG, "Tuning ceiling initialization: %s", esp_err_to_name(err));
    s_nvs_init_task = NULL;
    ESP_LOGI(TAG, "NVS initialization complete, stack_free_min=%u", (unsigned)uxTaskGetStackHighWaterMark(NULL));

    nvs_save_queue = xQueueCreate(20, sizeof(ConfigUpdate));
    if (!nvs_save_queue) return ESP_ERR_NO_MEM;

    // Flash writes require the worker's task stack to stay in internal RAM.
    BaseType_t task_result = xTaskCreate(nvs_task, "nvs_task", 8192, NULL, 5, &s_nvs_task);
    if (task_result != pdPASS) {
        ESP_LOGE(TAG, "Failed to create nvs_task");
        vQueueDelete(nvs_save_queue);
        nvs_save_queue = NULL;
        return ESP_FAIL;
    }
    return ESP_OK;
}

esp_err_t nvs_config_run_sync(esp_err_t (*operation)(void *), void *context)
{
    if (!operation) return ESP_ERR_INVALID_ARG;
    if (!nvs_save_queue || !s_nvs_task) return ESP_ERR_INVALID_STATE;
    if (xTaskGetCurrentTaskHandle() == s_nvs_task) return operation(context);

    NvsSyncCall call = {.operation = operation, .context = context, .result = ESP_FAIL};
    call.done = xSemaphoreCreateBinary();
    if (!call.done) return ESP_ERR_NO_MEM;
    ConfigUpdate update = {.op = NVS_OP_RUN_SYNC, .sync_call = &call};
    esp_err_t result = ESP_ERR_TIMEOUT;
    if (xQueueSend(nvs_save_queue, &update, pdMS_TO_TICKS(1000)) == pdTRUE) {
        // Once queued, keep this request/context alive until the worker has finished.
        xSemaphoreTake(call.done, portMAX_DELAY);
        result = call.result;
    }
    vSemaphoreDelete(call.done);
    return result;
}

static esp_err_t nvs_queue_wait_error(esp_err_t err, uint32_t timeout_ms)
{
    ESP_LOGW(TAG, "NVS queue wait failed (timeout %u ms): %s",
             (unsigned)timeout_ms, esp_err_to_name(err));
    return err;
}

esp_err_t nvs_config_wait_pending(uint32_t timeout_ms)
{
    if (!nvs_save_queue || !s_nvs_task || xTaskGetCurrentTaskHandle() == s_nvs_task) {
        return nvs_queue_wait_error(ESP_ERR_INVALID_STATE, timeout_ms);
    }

    NvsQueueWait *wait = malloc(sizeof(*wait));
    if (!wait) return nvs_queue_wait_error(ESP_ERR_NO_MEM, timeout_ms);
    wait->done = xSemaphoreCreateBinary();
    if (!wait->done) {
        free(wait);
        return nvs_queue_wait_error(ESP_ERR_NO_MEM, timeout_ms);
    }
    // The caller and the worker each own a reference once the wait is queued.
    wait->references = 2;
    ConfigUpdate update = {.op = NVS_OP_WAIT_PENDING, .queue_wait = wait};
    TickType_t remaining = pdMS_TO_TICKS(timeout_ms);
    TimeOut_t deadline;
    vTaskSetTimeOutState(&deadline);
    if (xQueueSend(nvs_save_queue, &update, remaining) != pdTRUE) {
        vSemaphoreDelete(wait->done);
        free(wait);
        return nvs_queue_wait_error(ESP_ERR_TIMEOUT, timeout_ms);
    }

    xTaskCheckForTimeOut(&deadline, &remaining);
    const esp_err_t result = xSemaphoreTake(wait->done, remaining) == pdTRUE ? ESP_OK : ESP_ERR_TIMEOUT;
    nvs_queue_wait_release(wait);
    return result == ESP_OK ? ESP_OK : nvs_queue_wait_error(result, timeout_ms);
}

char *nvs_config_get_string(NvsConfigKey key)
{
    Settings *setting = nvs_config_get_settings(key);
    if (!setting || setting->type != TYPE_STR) {
        ESP_LOGE(TAG, "Wrong type for key %d (str)", (int)key);
        return NULL;
    }
    return safe_strdup(setting->value.str);
}

void nvs_config_set_string(NvsConfigKey key, const char *value)
{
    Settings *setting = nvs_config_get_settings(key);
    const char *new_value = value ? value : "";
    // Skip if invalid, wrong type, or value unchanged
    if (!setting || setting->type != TYPE_STR || (setting->value.str && strcmp(setting->value.str, new_value) == 0)) return;

    if (key == NVS_CONFIG_SN) {
        ConfigUpdate update = {
            .op = NVS_OP_SET_SN_AND_DUID,
            .key = key,
            .type = TYPE_STR,
            .value.str = safe_strdup(new_value),
        };
        if (!update.value.str) return;
        xQueueSend(nvs_save_queue, &update, portMAX_DELAY);
        return;
    }

    ConfigUpdate update = { .op = NVS_OP_SET_VALUE, .key = key, .type = TYPE_STR, .value.str = safe_strdup(new_value) };
    if (!update.value.str) return;
    xQueueSend(nvs_save_queue, &update, portMAX_DELAY);
}

esp_err_t nvs_config_set_string_sync(NvsConfigKey key, const char *value)
{
    Settings *setting = nvs_config_get_settings(key);
    const char *new_value = value ? value : "";
    char *new_str = NULL;
    char *old_str = NULL;
    esp_err_t ret;

    if (!setting || setting->type != TYPE_STR) {
        return ESP_ERR_INVALID_ARG;
    }

    if (key == NVS_CONFIG_SN) {
        return nvs_config_set_sn_and_duid_sync_internal(new_value);
    }

    const nvs_handle_t destination = setting_handle(key);
    if (!destination) return ESP_ERR_INVALID_STATE;
    if (setting->value.str && strcmp(setting->value.str, new_value) == 0) {
        return ESP_OK;
    }

    new_str = safe_strdup(new_value);
    if (!new_str) {
        return ESP_ERR_NO_MEM;
    }

    old_str = setting->value.str;
    setting->value.str = new_str;

    ret = nvs_set_str(destination, setting->nvs_key_name, setting->value.str);
    if (ret == ESP_OK) {
        ret = nvs_commit(destination);
    }
    if (ret != ESP_OK) {
        setting->value.str = old_str;
        free(new_str);
        return ret;
    }

    free(old_str);
    return ESP_OK;
}

uint16_t nvs_config_get_u16(NvsConfigKey key)
{
    Settings *setting = nvs_config_get_settings(key);
    if (!setting || setting->type != TYPE_U16) {
        ESP_LOGE(TAG, "Wrong type for key %d (u16)", (int)key);
        return 0;
    }
    return setting->value.u16;
}

esp_err_t nvs_config_init_min_fan_speed(uint16_t default_percent)
{
    Settings *setting = &settings[NVS_CONFIG_MIN_FAN_SPEED];
    uint16_t saved;
    esp_err_t err = nvs_get_u16(handle, setting->nvs_key_name, &saved);
    if (err != ESP_OK && err != ESP_ERR_NVS_NOT_FOUND) return err;
    // Hardware detection runs after the initial NVS load. Apply the board default in RAM.
    setting->value.u16 = err == ESP_OK ? saved : default_percent;
    return ESP_OK;
}

void nvs_config_set_u16(NvsConfigKey key, uint16_t value)
{
    Settings *setting = nvs_config_get_settings(key);
    if (!setting || setting->type != TYPE_U16 || setting->value.u16 == value){
        ESP_LOGE(TAG, "Skipping set u16 for key %d", key);
        return;
    }

    ConfigUpdate update = { .op = NVS_OP_SET_VALUE, .key = key, .type = TYPE_U16, .value.u16 = value };
    xQueueSend(nvs_save_queue, &update, portMAX_DELAY);
}

esp_err_t nvs_config_set_u16_sync(NvsConfigKey key, uint16_t value)
{
    Settings *setting = nvs_config_get_settings(key);
    uint16_t read_value = 0;
    esp_err_t ret;

    if (!setting || setting->type != TYPE_U16) {
        return ESP_ERR_INVALID_ARG;
    }

    ret = nvs_set_u16(handle, setting->nvs_key_name, value);
    if (ret == ESP_OK && key == NVS_CONFIG_MANUAL_FAN_SPEED) {
        ret = nvs_set_u16(handle, FALLBACK_KEY_FANSPEED, value);
    }
    if (ret == ESP_OK) {
        ret = nvs_commit(handle);
    }
    if (ret == ESP_OK) {
        ret = nvs_get_u16(handle, setting->nvs_key_name, &read_value);
    }
    if (ret != ESP_OK || read_value != value) {
        return ret == ESP_OK ? ESP_FAIL : ret;
    }

    setting->value.u16 = value;
    return ESP_OK;
}

static esp_err_t write_group_setting(NvsConfigKey key, ConfigValue value)
{
    const Settings *setting = &settings[key];
    if (setting->type == TYPE_I32) {
        return nvs_set_i32(handle, setting->nvs_key_name, value.i32);
    }
    if (setting->type != TYPE_FLOAT) {
        return nvs_set_u16(handle, setting->nvs_key_name, setting->type == TYPE_BOOL ? value.b : value.u16);
    }
    char number[32];
    snprintf(number, sizeof(number), "%f", value.f);
    esp_err_t err = nvs_set_str(handle, setting->nvs_key_name, number);
    if (err == ESP_OK && key == NVS_CONFIG_ASIC_FREQUENCY) {
        err = nvs_set_u16(handle, FALLBACK_KEY_ASICFREQUENCY, (uint16_t)value.f);
    }
    return err;
}

uint32_t nvs_config_get_group(const NvsConfigKey *keys, ConfigValue *values, size_t count, const uint32_t *revision)
{
    portENTER_CRITICAL(&s_config_publication_mux);
    for (size_t i = 0; i < count; ++i) values[i] = settings[keys[i]].value;
    const uint32_t current = revision ? *revision : 0;
    portEXIT_CRITICAL(&s_config_publication_mux);
    return current;
}

void nvs_config_voltage_target_lock(void)
{
    pthread_mutex_lock(&s_voltage_target_lock);
}

void nvs_config_voltage_target_unlock(void)
{
    pthread_mutex_unlock(&s_voltage_target_lock);
}

static esp_err_t store_group(const NvsSettingWrite *writes, size_t count, uint32_t *revision)
{
    for (size_t i = 0; i < count; ++i) {
        const Settings *setting = nvs_config_get_settings(writes[i].key);
        if (!setting || (setting->type != TYPE_U16 && setting->type != TYPE_BOOL && setting->type != TYPE_I32 &&
                         (setting->type != TYPE_FLOAT || !isfinite(writes[i].value.f)))) return ESP_ERR_INVALID_ARG;
    }

    esp_err_t err = ESP_OK;
    size_t attempted = 0;
    while (attempted < count) {
        const NvsSettingWrite write = writes[attempted++];
        err = write_group_setting(write.key, write.value);
        if (err != ESP_OK) break;
    }
    if (err == ESP_OK && count) err = nvs_commit(handle);
    if (err != ESP_OK) {
        while (attempted > 0) {
            const NvsConfigKey key = writes[--attempted].key;
            const Settings *setting = &settings[key];
            if (write_group_setting(key, setting->value) != ESP_OK) {
                ESP_LOGE(TAG, "Could not restore %s after failed grouped write", setting->nvs_key_name);
            }
        }
        if (nvs_commit(handle) != ESP_OK) ESP_LOGE(TAG, "Could not commit grouped write rollback");
        return err;
    }
    portENTER_CRITICAL(&s_config_publication_mux);
    for (size_t i = 0; i < count; ++i) settings[writes[i].key].value = writes[i].value;
    if (revision) ++*revision;
    portEXIT_CRITICAL(&s_config_publication_mux);
    return ESP_OK;
}

esp_err_t nvs_config_set_group_on_worker(const NvsSettingWrite *writes, size_t count, uint32_t *revision)
{
    if (xTaskGetCurrentTaskHandle() != s_nvs_task) return ESP_ERR_INVALID_STATE;
    return store_group(writes, count, revision);
}

static esp_err_t verify_group_setting(NvsConfigKey key)
{
    const Settings *setting = &settings[key];
    const char *name = setting->nvs_key_name;
    if (setting->type == TYPE_I32) {
        int32_t value;
        esp_err_t err = nvs_get_i32(handle, name, &value);
        return err != ESP_OK ? err : (value == setting->value.i32 ? ESP_OK : ESP_FAIL);
    }
    if (setting->type == TYPE_FLOAT) {
        char actual[32], expected[32];
        size_t size = sizeof(actual);
        esp_err_t err = nvs_get_str(handle, name, actual, &size);
        snprintf(expected, sizeof(expected), "%f", setting->value.f);
        return err != ESP_OK ? err : (strcmp(actual, expected) == 0 ? ESP_OK : ESP_FAIL);
    }
    uint16_t value;
    esp_err_t err = nvs_get_u16(handle, name, &value);
    const uint16_t expected = setting->type == TYPE_BOOL ? setting->value.b : setting->value.u16;
    return err != ESP_OK ? err : (value == expected ? ESP_OK : ESP_FAIL);
}

esp_err_t nvs_config_set_group_on_init(const NvsSettingWrite *writes, size_t count)
{
    if (xTaskGetCurrentTaskHandle() != s_nvs_init_task) return ESP_ERR_INVALID_STATE;
    return store_group(writes, count, NULL);
}

esp_err_t nvs_config_migrate_group_on_init(const NvsSettingWrite *writes, size_t count)
{
    esp_err_t err = nvs_config_set_group_on_init(writes, count);
    for (size_t i = 0; err == ESP_OK && i < count; ++i) err = verify_group_setting(writes[i].key);
    return err;
}

esp_err_t nvs_config_reset_group_on_init(const NvsConfigKey *keys, size_t count)
{
    if (xTaskGetCurrentTaskHandle() != s_nvs_init_task) return ESP_ERR_INVALID_STATE;
    esp_err_t result = ESP_OK;
    for (size_t i = 0; i < count; ++i) {
        esp_err_t err = nvs_erase_key(handle, settings[keys[i]].nvs_key_name);
        if (err != ESP_OK && err != ESP_ERR_NVS_NOT_FOUND) result = err;
    }
    esp_err_t commit = nvs_commit(handle);
    portENTER_CRITICAL(&s_config_publication_mux);
    for (size_t i = 0; i < count; ++i) settings[keys[i]].value = settings[keys[i]].default_value;
    portEXIT_CRITICAL(&s_config_publication_mux);
    return result != ESP_OK ? result : commit;
}

esp_err_t nvs_config_get_stored_u64_on_init(NvsConfigKey key, uint64_t *value)
{
    if (xTaskGetCurrentTaskHandle() != s_nvs_init_task) return ESP_ERR_INVALID_STATE;
    return nvs_get_u64(handle, settings[key].nvs_key_name, value);
}

static esp_err_t init_tuning_ceilings(bool ota_boot)
{
    const NvsConfigKey legacy[] = {NVS_CONFIG_ASIC_VOLTAGE, NVS_CONFIG_FACTORY_FINAL_TEST_VOLTAGE,
                                   NVS_CONFIG_FACTORY_FT2_VOLTAGE};
    const NvsConfigKey upper[] = {NVS_CONFIG_VT_MAX_MV, NVS_CONFIG_FT_VT_MAX_MV, NVS_CONFIG_FT2_VT_MAX_MV};
    bool legacy_present = false;
    for (size_t i = 0; i < sizeof(legacy) / sizeof(legacy[0]); ++i) {
        uint16_t stored;
        if (nvs_get_u16(handle, settings[legacy[i]].nvs_key_name, &stored) == ESP_OK) legacy_present = true;
    }
    const bool migrate = ota_boot && legacy_present;
    esp_err_t result = ESP_OK;
    for (size_t i = 0; i < sizeof(upper) / sizeof(upper[0]); ++i) {
        uint16_t stored;
        esp_err_t err = nvs_get_u16(handle, settings[upper[i]].nvs_key_name, &stored);
        if (err == ESP_ERR_NVS_NOT_FOUND) {
            const uint16_t ceiling = migrate ? settings[legacy[i]].value.u16 : VOLTAGE_TUNING_DEFAULT_MAX_MV;
            // Keep the legacy runtime limit on this boot even if persisting it fails. Retry next boot.
            settings[upper[i]].value.u16 = ceiling;
            err = nvs_config_set_u16_sync(upper[i], ceiling);
            if (err == ESP_OK && migrate) {
                ESP_LOGI(TAG, "Migrated %s to %u mV", settings[upper[i]].nvs_key_name, ceiling);
            }
        }
        if (err != ESP_OK && result == ESP_OK) result = err;
    }
    return result;
}

int32_t nvs_config_get_i32(NvsConfigKey key)
{
    Settings *setting = nvs_config_get_settings(key);
    if (!setting || setting->type != TYPE_I32) {
        ESP_LOGE(TAG, "Wrong type for key %d (i32)", (int)key);
        return 0;
    }
    return setting->value.i32;
}

void nvs_config_set_i32(NvsConfigKey key, int32_t value)
{
    Settings *setting = nvs_config_get_settings(key);
    if (!setting || setting->type != TYPE_I32 || setting->value.i32 == value) return;

    ConfigUpdate update = { .op = NVS_OP_SET_VALUE, .key = key, .type = TYPE_I32, .value.i32 = value };
    xQueueSend(nvs_save_queue, &update, portMAX_DELAY);
}

uint64_t nvs_config_get_u64(NvsConfigKey key)
{
    Settings *setting = nvs_config_get_settings(key);
    if (!setting || setting->type != TYPE_U64) {
        ESP_LOGE(TAG, "Wrong type for %s (u64)", setting->nvs_key_name);
        return 0;
    }
    return setting->value.u64;
}

void nvs_config_set_u64(NvsConfigKey key, uint64_t value)
{
    Settings *setting = nvs_config_get_settings(key);
    if (!setting || setting->type != TYPE_U64 || setting->value.u64 == value) return;

    ConfigUpdate update = { .op = NVS_OP_SET_VALUE, .key = key, .type = TYPE_U64, .value.u64 = value };
    xQueueSend(nvs_save_queue, &update, portMAX_DELAY);
}

esp_err_t nvs_config_set_u64_sync(NvsConfigKey key, uint64_t value)
{
    Settings *setting = nvs_config_get_settings(key);
    uint64_t read_value = 0;
    esp_err_t ret;

    if (!setting || setting->type != TYPE_U64) {
        return ESP_ERR_INVALID_ARG;
    }

    ret = nvs_set_u64(handle, setting->nvs_key_name, value);
    if (ret == ESP_OK) ret = nvs_commit(handle);
    if (ret == ESP_OK) ret = nvs_get_u64(handle, setting->nvs_key_name, &read_value);
    if (ret != ESP_OK || read_value != value) {
        return ret == ESP_OK ? ESP_FAIL : ret;
    }
    setting->value.u64 = value;
    return ESP_OK;
}

float nvs_config_get_float(NvsConfigKey key)
{
    Settings *setting = nvs_config_get_settings(key);
    if (!setting || setting->type != TYPE_FLOAT) {
        ESP_LOGE(TAG, "Wrong type for %s (float)", setting->nvs_key_name);
        return 0;
    }
    return setting->value.f;
}

void nvs_config_set_float(NvsConfigKey key, float value)
{
    Settings *setting = nvs_config_get_settings(key);
    // Skip if invalid, wrong type, or value unchanged (use epsilon for float comparison)
    if (!setting || setting->type != TYPE_FLOAT || fabsf(setting->value.f - value) < 0.001f) return;

    ConfigUpdate update = { .op = NVS_OP_SET_VALUE, .key = key, .type = TYPE_FLOAT, .value.f = value };
    xQueueSend(nvs_save_queue, &update, portMAX_DELAY);
}

esp_err_t nvs_config_set_float_sync(NvsConfigKey key, float value)
{
    Settings *setting = nvs_config_get_settings(key);
    char value_buf[32];
    char read_buf[32];
    size_t read_len = sizeof(read_buf);
    char *parse_end = NULL;
    float read_value;
    esp_err_t ret;

    if (!setting || setting->type != TYPE_FLOAT || !isfinite(value)) {
        return ESP_ERR_INVALID_ARG;
    }

    snprintf(value_buf, sizeof(value_buf), "%f", value);
    ret = nvs_set_str(handle, setting->nvs_key_name, value_buf);
    if (ret == ESP_OK && key == NVS_CONFIG_ASIC_FREQUENCY) {
        ret = nvs_set_u16(handle, FALLBACK_KEY_ASICFREQUENCY, (uint16_t)value);
    }
    if (ret == ESP_OK) {
        ret = nvs_commit(handle);
    }
    if (ret == ESP_OK) {
        ret = nvs_get_str(handle, setting->nvs_key_name, read_buf, &read_len);
    }
    if (ret != ESP_OK) {
        return ret;
    }

    read_value = strtof(read_buf, &parse_end);
    if (parse_end == read_buf || *parse_end != '\0' || !isfinite(read_value) ||
        fabsf(read_value - value) >= 0.001f) {
        return ESP_FAIL;
    }

    setting->value.f = value;
    return ESP_OK;
}


bool nvs_config_get_bool(NvsConfigKey key)
{
    Settings *setting = nvs_config_get_settings(key);
    if (!setting || setting->type != TYPE_BOOL) {
        ESP_LOGE(TAG, "Wrong type for %s (bool)", setting->nvs_key_name);
        return false;
    }
    return setting->value.b;
}

void nvs_config_set_bool(NvsConfigKey key, bool value)
{
    Settings *setting = nvs_config_get_settings(key);
    /* Preserve rapid off/on ordering even before the worker applies "off". */
    if (!setting || setting->type != TYPE_BOOL ||
        (setting->value.b == value && key != NVS_CONFIG_FACTORY_SERIAL_ENABLED)) return;

    ConfigUpdate update = { .op = NVS_OP_SET_VALUE, .key = key, .type = TYPE_BOOL, .value.b = value };
    xQueueSend(nvs_save_queue, &update, portMAX_DELAY);
}

esp_err_t nvs_config_set_bool_sync(NvsConfigKey key, bool value)
{
    Settings *setting = nvs_config_get_settings(key);
    uint16_t stored = 0;
    esp_err_t ret;

    if (!setting || setting->type != TYPE_BOOL) {
        return ESP_ERR_INVALID_ARG;
    }
    ret = nvs_set_u16(handle, setting->nvs_key_name, value ? 1 : 0);
    if (ret == ESP_OK) ret = nvs_commit(handle);
    if (ret == ESP_OK) ret = nvs_get_u16(handle, setting->nvs_key_name, &stored);
    if (ret != ESP_OK || (stored != 0) != value) {
        return ret == ESP_OK ? ESP_FAIL : ret;
    }
    setting->value.b = value;
    return ESP_OK;
}
