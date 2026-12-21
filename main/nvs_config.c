#include "nvs_config.h"
#include <esp_err.h>
#include "esp_log.h"
#include <nvs_flash.h>
#include <nvs.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/task.h>
#include <freertos/event_groups.h>
#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include <math.h>
#include "esp_mac.h"
#include "esp_efuse.h"
#include "esp_efuse_table.h"
#include "display.h"
#include "theme_api.h"
#include "duid.h"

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
    enum {
        NVS_OP_SET_VALUE = 0,
        NVS_OP_SET_SN_AND_DUID,
    } op;
    NvsConfigKey key;
    ConfigType type;
    ConfigValue value;
} ConfigUpdate;

static const char * TAG = "nvs_config";
static const char DUID_VERSION = '2';

static QueueHandle_t nvs_save_queue = NULL;
static nvs_handle_t handle;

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
    [NVS_CONFIG_MIN_FAN_SPEED]                         = {.nvs_key_name = "minfanspeed",     .type = TYPE_U16,   .default_value = {.u16 = 25},                                          .rest_name = "minFanSpeed",                        .min = 0,  .max = 99},
    [NVS_CONFIG_TEMP_TARGET]                           = {.nvs_key_name = "temptarget",      .type = TYPE_U16,   .default_value = {.u16 = 60},                                          .rest_name = "temptarget",                         .min = 35, .max = 66},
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
    [NVS_CONFIG_FACTORY_PT_FAN_SPEED_MIN]              = {.nvs_key_name = "pt_fan_min",  .type = TYPE_U16, .default_value = {.u16 = 7200}},
    [NVS_CONFIG_FACTORY_PT_FAN_SPEED_MAX]              = {.nvs_key_name = "pt_fan_max",  .type = TYPE_U16, .default_value = {.u16 = 10800}},
    [NVS_CONFIG_FACTORY_PT_POWER_MIN]                  = {.nvs_key_name = "pt_power_min",  .type = TYPE_U16, .default_value = {.u16 = 0}},
    [NVS_CONFIG_FACTORY_PT_POWER_MAX]                  = {.nvs_key_name = "pt_power_max",  .type = TYPE_U16, .default_value = {.u16 = 0}},
    [NVS_CONFIG_FACTORY_FAN_CURVE_TARGET_RPM]          = {.nvs_key_name = "fan_curve",     .type = TYPE_STR, .default_value = {.str = "629,1699,2780,4178,5336,6390,7577,8028,8139,8219"}},
    [NVS_CONFIG_FACTORY_FAN_CURVE_MIN_RPM]             = {.nvs_key_name = "fan_curve_min", .type = TYPE_STR, .default_value = {.str = "100,100,100,100,100,100,100,100,100,100"}},
    [NVS_CONFIG_FACTORY_FAN_CURVE_MAX_RPM]             = {.nvs_key_name = "fan_curve_max", .type = TYPE_STR, .default_value = {.str = "9000,9000,9000,9000,9000,9000,9000,9000,9000,9000"}},
    [NVS_CONFIG_FACTORY_FAN_CURVE_DUTY_POINTS]         = {.nvs_key_name = "fan_curve_duty", .type = TYPE_STR, .default_value = {.str = "10,20,30,40,50,60,70,80,90,100"}},
    [NVS_CONFIG_FACTORY_MULTI_FAN]                     = {.nvs_key_name = "pt_multi_fan",  .type = TYPE_BOOL, .default_value = {.b = false}},
    [NVS_CONFIG_FACTORY_FINAL_TEST]                    = {.nvs_key_name = "ft_b",  .type = TYPE_BOOL},
    [NVS_CONFIG_FACTORY_FINAL_TEST_AUTO_CLEAR]                    = {.nvs_key_name = "ft_b_clear",  .type = TYPE_BOOL, .default_value = {.b = true}},
    [NVS_CONFIG_FACTORY_FINAL_TEST_TIME_MIN]           = {.nvs_key_name = "ft_time",  .type = TYPE_U16},
    [NVS_CONFIG_FACTORY_FINAL_TEST_FREQ]               = {.nvs_key_name = "ft_freq",  .type = TYPE_FLOAT},
    [NVS_CONFIG_FACTORY_FINAL_TEST_VOLTAGE]            = {.nvs_key_name = "ft_vol",  .type = TYPE_U16},
    [NVS_CONFIG_FACTORY_FINAL_TEST_POWER_MIN]          = {.nvs_key_name = "ft_power_min",  .type = TYPE_FLOAT},
    [NVS_CONFIG_FACTORY_FINAL_TEST_POWER_MAX]          = {.nvs_key_name = "ft_power_max",  .type = TYPE_FLOAT},
    [NVS_CONFIG_FACTORY_FINAL_TEST_GHS_MIN]            = {.nvs_key_name = "ft_ghs_min",  .type = TYPE_FLOAT},
    [NVS_CONFIG_FACTORY_FINAL_TEST_GHS_MAX]            = {.nvs_key_name = "ft_ghs_max",  .type = TYPE_FLOAT},
    [NVS_CONFIG_FACTORY_FINAL_TEST_ERROR_PERCENTAGE_MIN] = {.nvs_key_name = "ft_errp_min", .type = TYPE_FLOAT, .default_value = {.f = 0.0f}},
    [NVS_CONFIG_FACTORY_FINAL_TEST_ERROR_PERCENTAGE_MAX] = {.nvs_key_name = "ft_errp_max", .type = TYPE_FLOAT, .default_value = {.f = 1000.0f}},
    [NVS_CONFIG_FACTORY_FINAL_TEST_ERROR_PERCENTAGE_DELAY] = {.nvs_key_name = "ft_errp_delay", .type = TYPE_U16, .default_value = {.u16 = 120}},
    [NVS_CONFIG_FACTORY_FINAL_TEST_ERROR_PERCENTAGE_TARGET_ERR_COUNT] = {.nvs_key_name = "ft_ecnt", .type = TYPE_U16, .default_value = {.u16 = 15}},
    [NVS_CONFIG_FACTORY_FINAL_TEST_ERROR_PERCENTAGE_HASHRATE_MIN] = {.nvs_key_name = "ft_ehrmin", .type = TYPE_FLOAT, .default_value = {.f = -1.0f}},
    [NVS_CONFIG_FACTORY_FINAL_TEST_POWER_TARGET_ERR_COUNT] = {.nvs_key_name = "ft_pcnt", .type = TYPE_U16, .default_value = {.u16 = 15}},
    [NVS_CONFIG_FACTORY_FINAL_TEST_POOL_DETECT_TIMEOUT]  = {.nvs_key_name = "ft_pto", .type = TYPE_U16, .default_value = {.u16 = 60}},
    [NVS_CONFIG_FACTORY_FINAL_TEST_TARGET_TEMP]         = {.nvs_key_name = "ft_target_temp", .type = TYPE_U16, .default_value = {.u16 = 60}},
    [NVS_CONFIG_FACTORY_FINAL_TEST_POWER]              = {.nvs_key_name = "ft_power",  .type = TYPE_FLOAT},
    [NVS_CONFIG_FACTORY_FINAL_TEST_GHS]                = {.nvs_key_name = "ft_ghs",  .type = TYPE_FLOAT},
    [NVS_CONFIG_FACTORY_FINAL_TEST_TEMP_TARGET_ERR_COUNT]                = {.nvs_key_name = "ft_temp_count",  .type = TYPE_U16, .default_value = {.u16 = 5}},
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
};

Settings *nvs_config_get_settings(NvsConfigKey key)
{
    if (key < 0 || key >= NVS_CONFIG_COUNT) {
        ESP_LOGE(TAG, "Invalid key enum %d", key);
        return NULL;
    }
    return &settings[key];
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

static void nvs_task(void *pvParameters)
{
    while (1) {
        ConfigUpdate update;
        if (xQueueReceive(nvs_save_queue, &update, portMAX_DELAY) == pdTRUE) {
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
                esp_err_t ret = ESP_OK;
                char *old_str = NULL;
                switch (update.type) {
                    case TYPE_STR:
                        old_str = setting->value.str;
                        setting->value.str = update.value.str;
                        ret = nvs_set_str(handle, setting->nvs_key_name, setting->value.str);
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
                    ret = nvs_commit(handle);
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

    // Load all
    for (NvsConfigKey key = 0; key < NVS_CONFIG_COUNT; key++) {
        Settings *setting = &settings[key];

        nvs_config_init_fallback(key, setting);

        esp_err_t ret;
        switch (setting->type) {
            case TYPE_STR: {
                size_t len = 0;
                nvs_get_str(handle, setting->nvs_key_name, NULL, &len);
                char *buf = len > 0 ? malloc(len) : NULL;
                if (buf) {
                    ret = nvs_get_str(handle, setting->nvs_key_name, buf, &len);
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

    nvs_save_queue = xQueueCreate(20, sizeof(ConfigUpdate));

    TaskHandle_t task_handle;

    // nvs_task heap _must_ be internal memory
    BaseType_t task_result = xTaskCreate(nvs_task, "nvs_task", 8192, NULL, 5, &task_handle); 
    if (task_result != pdPASS) {
        ESP_LOGE(TAG, "Failed to create nvs_task");

        return ESP_FAIL;
    }
    return ESP_OK;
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

    if (setting->value.str && strcmp(setting->value.str, new_value) == 0) {
        return ESP_OK;
    }

    new_str = safe_strdup(new_value);
    if (!new_str) {
        return ESP_ERR_NO_MEM;
    }

    old_str = setting->value.str;
    setting->value.str = new_str;

    ret = nvs_set_str(handle, setting->nvs_key_name, setting->value.str);
    if (ret == ESP_OK) {
        ret = nvs_commit(handle);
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
    if (!setting || setting->type != TYPE_BOOL || setting->value.b == value) return;

    ConfigUpdate update = { .op = NVS_OP_SET_VALUE, .key = key, .type = TYPE_BOOL, .value.b = value };
    xQueueSend(nvs_save_queue, &update, portMAX_DELAY);
}
