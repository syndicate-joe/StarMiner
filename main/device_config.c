#include <string.h>
#include <stdlib.h>
#include <stdio.h>
#include "device_config.h"
#include "adc.h"
#include "nvs_config.h"
#include "global_state.h"
#include "esp_log.h"
#include "sdkconfig.h"

#define ARRAY_SIZE(arr) (sizeof(arr) / sizeof((arr)[0]))
#define BOARD_DETECT_SAMPLE_COUNT 8
#define BOARD_DETECT_TRIM_COUNT   2
#define BOARD_DETECT_MAX_SPREAD_MV 150
#define BOARD_HW_VERSION_UNKNOWN -1
#define BOARD_HW_VERSION_FALLBACK 0

/*
 * 601a hardware revisions identified from the filtered GPIO6/ADC1_CH5 voltage:
 * V0: Original revision without hardware revision identification. The ADC reading
 *     requires filtering; identification range: 0-250 mV.
 * V1: Second production batch with hardware revision identification. Nominal
 *     voltage: 300 mV; identification range: 251-350 mV.
 * V2: Third production batch using domestic replacement capacitors. Nominal
 *     voltage: 425 mV (to be confirmed); identification range: 351-450 mV.
 * V3: Fourth production batch with 1.5 TH/s parameter support. Nominal voltage:
 *     500 mV; identification range: 451-550 mV.
 * V5: Special revision reported as 602a-5, with web options up to 1125 MHz;
 *     identification range: 651-750 mV.
 */
#define BOARD_HW_VERSION_0_MAX_MV 250
#define BOARD_HW_VERSION_FIRST_CENTER_MV 300
#define BOARD_HW_VERSION_STEP_MV 100
#define BOARD_HW_VERSION_WINDOW_MV 50
#define BOARD_HW_VERSION_MAX_MV 3250

static const char * TAG = "device_config";

#if CONFIG_BOARD_POWER_INPUT_ADC_DETECT_ENABLED
typedef struct {
    int voltage_mv;
    int raw_spread_mv;
    int spread_mv;
    bool stable;
} BoardPowerDetectResult;

static int s_board_adc_hw_version = BOARD_HW_VERSION_UNKNOWN;

static int compare_int(const void *a, const void *b)
{
    const int lhs = *(const int *)a;
    const int rhs = *(const int *)b;

    return (lhs > rhs) - (lhs < rhs);
}

static esp_err_t read_board_detect_voltage_mv(BoardPowerDetectResult *result)
{
    int samples[BOARD_DETECT_SAMPLE_COUNT] = {0};
    int sample_count = 0;

    if (!result) {
        return ESP_ERR_INVALID_ARG;
    }

    memset(result, 0, sizeof(*result));

    for (int i = 0; i < BOARD_DETECT_SAMPLE_COUNT; i++) {
        int sample_mv = 0;
        esp_err_t ret = ADC_get_board_power_detect_mv(&sample_mv);
        if (ret == ESP_OK) {
            ESP_LOGI(TAG, "Board version ADC sample[%d/%d]: %dmV", i + 1, BOARD_DETECT_SAMPLE_COUNT, sample_mv);
            samples[sample_count++] = sample_mv;
        } else {
            ESP_LOGW(TAG, "Board version ADC sample[%d/%d] failed: %s", i + 1, BOARD_DETECT_SAMPLE_COUNT, esp_err_to_name(ret));
        }
    }

    if (sample_count < BOARD_DETECT_SAMPLE_COUNT) {
        ESP_LOGW(TAG, "Board version ADC only got %d/%d valid samples", sample_count, BOARD_DETECT_SAMPLE_COUNT);
        return ESP_FAIL;
    }

    qsort(samples, sample_count, sizeof(samples[0]), compare_int);

    int trim_start = BOARD_DETECT_TRIM_COUNT;
    int trim_end = sample_count - BOARD_DETECT_TRIM_COUNT;
    int sum_mv = 0;

    for (int i = trim_start; i < trim_end; i++) {
        sum_mv += samples[i];
    }

    result->voltage_mv = sum_mv / (trim_end - trim_start);
    result->raw_spread_mv = samples[sample_count - 1] - samples[0];
    result->spread_mv = samples[trim_end - 1] - samples[trim_start];
    result->stable = (result->raw_spread_mv <= BOARD_DETECT_MAX_SPREAD_MV && result->spread_mv <= BOARD_DETECT_MAX_SPREAD_MV);

    ESP_LOGI(TAG,
             "Board version ADC trimmed: voltage=%dmV raw_spread=%dmV trimmed_spread=%dmV stable=%d",
             result->voltage_mv,
             result->raw_spread_mv,
             result->spread_mv,
             result->stable);

    return ESP_OK;
}

static int board_adc_hw_version_from_voltage(int voltage_mv)
{
    if (voltage_mv < 0) {
        return BOARD_HW_VERSION_UNKNOWN;
    }

    if (voltage_mv <= BOARD_HW_VERSION_0_MAX_MV) {
        return BOARD_HW_VERSION_FALLBACK;
    }

    if (voltage_mv > BOARD_HW_VERSION_MAX_MV) {
        return BOARD_HW_VERSION_UNKNOWN;
    }

    int shifted_mv = voltage_mv - (BOARD_HW_VERSION_FIRST_CENTER_MV - BOARD_HW_VERSION_WINDOW_MV) - 1;
    return (shifted_mv / BOARD_HW_VERSION_STEP_MV) + 1;
}

static int detect_adc_hw_version(void)
{
    BoardPowerDetectResult detect = {0};
    int hw_version = BOARD_HW_VERSION_UNKNOWN;

    esp_err_t ret = read_board_detect_voltage_mv(&detect);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG,
                 "Board version ADC failed, fallback to version %d",
                 BOARD_HW_VERSION_FALLBACK);
        return BOARD_HW_VERSION_FALLBACK;
    }

    if (!detect.stable) {
        ESP_LOGW(TAG,
                 "Board version ADC GPIO6/ADC1_CH5 unstable: voltage=%dmV raw_spread=%dmV trimmed_spread=%dmV, fallback to version %d",
                 detect.voltage_mv,
                 detect.raw_spread_mv,
                 detect.spread_mv,
                 BOARD_HW_VERSION_FALLBACK);
        return BOARD_HW_VERSION_FALLBACK;
    }

    hw_version = board_adc_hw_version_from_voltage(detect.voltage_mv);
    if (hw_version == BOARD_HW_VERSION_UNKNOWN) {
        ESP_LOGW(TAG,
                 "Board version ADC GPIO6/ADC1_CH5 out of range: %dmV, fallback to version %d",
                 detect.voltage_mv,
                 BOARD_HW_VERSION_FALLBACK);
        return BOARD_HW_VERSION_FALLBACK;
    }

    ESP_LOGI(TAG,
             "Board version ADC GPIO6/ADC1_CH5: %dmV -> version %d",
             detect.voltage_mv,
             hw_version);
    return hw_version;
}

static bool board_adc_is_hw_version_v1_or_later(void)
{
    return s_board_adc_hw_version >= 1;
}

static bool board_adc_is_hw_version_v2_or_later(void)
{
    return s_board_adc_hw_version >= 2;
}

static bool board_adc_is_hw_version_v3(void)
{
    return s_board_adc_hw_version == 3;
}

bool device_config_is_hw_version_v5(void)
{
    return s_board_adc_hw_version == 5;
}
#else
static bool board_adc_is_hw_version_v1_or_later(void)
{
    return false;
}

static bool board_adc_is_hw_version_v2_or_later(void)
{
    return false;
}

static bool board_adc_is_hw_version_v3(void)
{
    return false;
}

bool device_config_is_hw_version_v5(void)
{
    return false;
}
#endif

static void apply_board_runtime_overrides(DeviceConfig *config)
{
    if (config == NULL || config->board_version == NULL) {
        return;
    }
    if (!config->hw_ver_detect) {
        return;
    }

    if (config->family.id == GAMMA_V2 && !board_adc_is_hw_version_v1_or_later()) {
        config->family = FAMILY_GAMMA;
        ESP_LOGI(TAG, "Board Version without HW_VERSION_V1_OR_LATER, using %s family", config->family.name);
        return;
    }

    if (config->family.id == GAMMA_V2 && board_adc_is_hw_version_v3()) {
        config->family.asic.frequency_options = BM1370_HW_VERSION_3_FREQUENCY_OPTIONS;
        config->family.asic.voltage_options = BM1370_HW_VERSION_3_VOLTAGE_OPTIONS;
        ESP_LOGI(TAG,
                 "Board Version %s HW_VERSION_3, using extended BM1370 frequency and voltage options",
                 config->board_version);
    }

    if (strcmp(config->board_version, "601a") == 0 && device_config_is_hw_version_v5()) {
        config->family.asic.default_frequency_mhz = 1000;
        config->family.asic.default_voltage_mv = 1320;
        config->family.asic.frequency_options = BM1370_HW_VERSION_5_FREQUENCY_OPTIONS;
        config->family.asic.voltage_options = BM1370_HW_VERSION_5_VOLTAGE_OPTIONS;
        ESP_LOGI(TAG, "Board Version 601a HW_VERSION_5, using BM1370 web options up to 1125 MHz and 1400 mV");
    }
}

static void detect_board_hardware_version(const DeviceConfig *config)
{
#if CONFIG_BOARD_POWER_INPUT_ADC_DETECT_ENABLED
    s_board_adc_hw_version = BOARD_HW_VERSION_UNKNOWN;
    if (config != NULL && config->hw_ver_detect) {
        s_board_adc_hw_version = detect_adc_hw_version();
    }
#else
    (void)config;
#endif
}

static void migrate_board_version_601_to_601a(char **board_version)
{
    esp_err_t ret;
    char *new_board_version;

    if (board_version == NULL || *board_version == NULL || strcmp(*board_version, "601") != 0) {
        return;
    }

    ret = nvs_config_set_string_sync(NVS_CONFIG_BOARD_VERSION, "601a");
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "Failed to migrate boardversion 601 to 601a: %s", esp_err_to_name(ret));
        return;
    }

    ESP_LOGW(TAG, "Migrated boardversion from 601 to 601a");
    new_board_version = strdup("601a");
    if (new_board_version == NULL) {
        new_board_version = nvs_config_get_string(NVS_CONFIG_BOARD_VERSION);
    }
    if (new_board_version != NULL) {
        free(*board_version);
        *board_version = new_board_version;
    }
}

esp_err_t device_config_init(void * pvParameters)
{
    GlobalState * GLOBAL_STATE = (GlobalState *) pvParameters;

    char * board_version = nvs_config_get_string(NVS_CONFIG_BOARD_VERSION);
    migrate_board_version_601_to_601a(&board_version);
    const char *fallback_board_version = board_version ? board_version : "000";

    for (int i = 0 ; i < ARRAY_SIZE(default_configs); i++) {
        if (strcmp(default_configs[i].board_version, fallback_board_version) == 0) {
            GLOBAL_STATE->DEVICE_CONFIG = default_configs[i];
            detect_board_hardware_version(&GLOBAL_STATE->DEVICE_CONFIG);
            apply_board_runtime_overrides(&GLOBAL_STATE->DEVICE_CONFIG);

            ESP_LOGI(TAG, "Device Model: %s", GLOBAL_STATE->DEVICE_CONFIG.family.name);
            ESP_LOGI(TAG, "Board Version: %s", GLOBAL_STATE->DEVICE_CONFIG.board_version);
            ESP_LOGI(TAG, "Nominal Voltage: %uV", GLOBAL_STATE->DEVICE_CONFIG.family.nominal_voltage);
            ESP_LOGI(TAG, "ASIC: %dx %s (%d cores)", GLOBAL_STATE->DEVICE_CONFIG.family.asic_count, GLOBAL_STATE->DEVICE_CONFIG.family.asic.name, GLOBAL_STATE->DEVICE_CONFIG.family.asic.core_count);

            free(board_version);
            return ESP_OK;
        }
    }

    ESP_LOGI(TAG, "Custom Board Version: %s", fallback_board_version);

    GLOBAL_STATE->DEVICE_CONFIG.board_version = strdup(fallback_board_version);

    char * device_model = nvs_config_get_string(NVS_CONFIG_DEVICE_MODEL);

    for (int i = 0 ; i < ARRAY_SIZE(default_families); i++) {
        if (strcasecmp(default_families[i].name, device_model) == 0) {
            GLOBAL_STATE->DEVICE_CONFIG.family = default_families[i];

            ESP_LOGI(TAG, "Device Model: %s", GLOBAL_STATE->DEVICE_CONFIG.family.name);

            break;
        }
    }

    char * asic_model = nvs_config_get_string(NVS_CONFIG_ASIC_MODEL);

    for (int i = 0 ; i < ARRAY_SIZE(default_asic_configs); i++) {
        if (strcasecmp(default_asic_configs[i].name, asic_model) == 0) {
            GLOBAL_STATE->DEVICE_CONFIG.family.asic = default_asic_configs[i];

            ESP_LOGI(TAG, "ASIC: %dx %s (%d cores)", GLOBAL_STATE->DEVICE_CONFIG.family.asic_count, GLOBAL_STATE->DEVICE_CONFIG.family.asic.name, GLOBAL_STATE->DEVICE_CONFIG.family.asic.core_count);

            break;
        }
    }

    GLOBAL_STATE->DEVICE_CONFIG.plug_sense = nvs_config_get_bool(NVS_CONFIG_PLUG_SENSE);
    GLOBAL_STATE->DEVICE_CONFIG.asic_enable = nvs_config_get_bool(NVS_CONFIG_ASIC_ENABLE);
    GLOBAL_STATE->DEVICE_CONFIG.EMC2101 = nvs_config_get_bool(NVS_CONFIG_EMC2101);
    GLOBAL_STATE->DEVICE_CONFIG.EMC2103 = nvs_config_get_bool(NVS_CONFIG_EMC2103);
    GLOBAL_STATE->DEVICE_CONFIG.EMC2302 = nvs_config_get_bool(NVS_CONFIG_EMC2302);
    GLOBAL_STATE->DEVICE_CONFIG.emc_internal_temp = nvs_config_get_bool(NVS_CONFIG_EMC_INTERNAL_TEMP);
    GLOBAL_STATE->DEVICE_CONFIG.emc_ideality_factor = nvs_config_get_u16(NVS_CONFIG_EMC_IDEALITY_FACTOR);
    GLOBAL_STATE->DEVICE_CONFIG.emc_beta_compensation = nvs_config_get_u16(NVS_CONFIG_EMC_BETA_COMPENSATION);
    GLOBAL_STATE->DEVICE_CONFIG.temp_offset = nvs_config_get_i32(NVS_CONFIG_TEMP_OFFSET);
    GLOBAL_STATE->DEVICE_CONFIG.DS4432U = nvs_config_get_bool(NVS_CONFIG_DS4432U);
    GLOBAL_STATE->DEVICE_CONFIG.INA260 = nvs_config_get_bool(NVS_CONFIG_INA260);
    GLOBAL_STATE->DEVICE_CONFIG.TPS546 = nvs_config_get_bool(NVS_CONFIG_TPS546);
    GLOBAL_STATE->DEVICE_CONFIG.TMP1075 = nvs_config_get_bool(NVS_CONFIG_TMP1075);

    // test values
    GLOBAL_STATE->DEVICE_CONFIG.power_consumption_target = nvs_config_get_u16(NVS_CONFIG_POWER_CONSUMPTION_TARGET);
    detect_board_hardware_version(&GLOBAL_STATE->DEVICE_CONFIG);
    apply_board_runtime_overrides(&GLOBAL_STATE->DEVICE_CONFIG);

    free(board_version);
    free(device_model);
    free(asic_model);

    return ESP_OK;
}

void device_config_format_hardware_version(const DeviceConfig *config, char *out, size_t out_len)
{
    if (out == NULL || out_len == 0) {
        return;
    }

    const char *board_version = (config != NULL && config->board_version != NULL) ? config->board_version : "unknown";

#if CONFIG_BOARD_POWER_INPUT_ADC_DETECT_ENABLED
    if (config != NULL && config->hw_ver_detect) {
        int hw_version = s_board_adc_hw_version == BOARD_HW_VERSION_UNKNOWN ? BOARD_HW_VERSION_FALLBACK : s_board_adc_hw_version;
        if (strcmp(board_version, "601a") == 0 && hw_version == 5) {
            board_version = "602a";
        }
        snprintf(out, out_len, "%s-%d", board_version, hw_version);
        return;
    }
#endif

    snprintf(out, out_len, "%s", board_version);
}

bool device_config_supports_asic_enable_gpio(const DeviceConfig *config)
{
    if (config == NULL || config->board_version == NULL) {
        return false;
    }
    if (!config->power_io_enable || !config->hw_ver_detect) {
        return false;
    }

    return board_adc_is_hw_version_v2_or_later();
}

bool device_config_requires_ovf_fix(const DeviceConfig *config)
{
#if CONFIG_BOARD_POWER_INPUT_ADC_DETECT_ENABLED
    if (config == NULL || config->board_version == NULL || !config->hw_ver_detect) {
        return false;
    }

    return strcmp(config->board_version, "601a") == 0 &&
           s_board_adc_hw_version == 2;
#else
    (void)config;
    return false;
#endif
}
