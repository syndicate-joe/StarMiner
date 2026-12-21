#include "thermal.h"
#include <math.h>

#include "esp_log.h"
#include "esp_check.h"

#include "EMC2101.h"
#include "EMC2103.h"
#include "EMC2302.h"
#include "TMP1075.h"

static const char * TAG = "thermal";
static const float MIN_RUNNING_FAN_PERCENT = 0.12f;

static float clamp_running_fan_percent(float percent)
{
    if (percent < MIN_RUNNING_FAN_PERCENT) {
        return MIN_RUNNING_FAN_PERCENT;
    }
    if (percent > 1.0f) {
        return 1.0f;
    }
    return percent;
}

esp_err_t Thermal_init(DeviceConfig * DEVICE_CONFIG)
{
    if (DEVICE_CONFIG->EMC2101) {
        ESP_RETURN_ON_ERROR(EMC2101_init(DEVICE_CONFIG->temp_offset), TAG, "Failed to initialise EMC2101");
        // TODO: Improve this check.
        if (DEVICE_CONFIG->emc_ideality_factor != 0x00) {
            ESP_LOGI(TAG, "EMC2101 configuration: Ideality Factor: %02x, Beta Compensation: %02x", DEVICE_CONFIG->emc_ideality_factor, DEVICE_CONFIG->emc_beta_compensation);
            EMC2101_set_ideality_factor(DEVICE_CONFIG->emc_ideality_factor);
            EMC2101_set_beta_compensation(DEVICE_CONFIG->emc_beta_compensation);
        }
    }
    if (DEVICE_CONFIG->EMC2103) {
        ESP_RETURN_ON_ERROR(EMC2103_init(DEVICE_CONFIG->temp_offset), TAG, "Failed to initialise EMC2103");
    }
    if (DEVICE_CONFIG->EMC2302) {
        ESP_RETURN_ON_ERROR(EMC2302_init(), TAG, "Failed to initialise EMC2302");
    }
    if (DEVICE_CONFIG->TMP1075) {
        ESP_RETURN_ON_ERROR(TMP1075_init(DEVICE_CONFIG->temp_offset), TAG, "Failed to initialise TMP1075");
    }

    return ESP_OK;
}

//percent is a float between 0.0 and 1.0
esp_err_t Thermal_set_fan_percent(DeviceConfig * DEVICE_CONFIG, float percent)
{
    percent = clamp_running_fan_percent(percent);

    if (DEVICE_CONFIG->EMC2101) {
        return EMC2101_set_fan_speed(percent);
    }
    if (DEVICE_CONFIG->EMC2103) {
        return EMC2103_set_fan_speed(percent);
    }
    if (DEVICE_CONFIG->EMC2302) {
        EMC2302_set_fan_speed(percent);
    }
    return ESP_OK;
}

esp_err_t Thermal_stop_fan(DeviceConfig * DEVICE_CONFIG)
{
    if (DEVICE_CONFIG->EMC2101) {
        return EMC2101_set_fan_speed(0.0f);
    }
    if (DEVICE_CONFIG->EMC2103) {
        return EMC2103_set_fan_speed(0.0f);
    }
    if (DEVICE_CONFIG->EMC2302) {
        EMC2302_set_fan_speed(0.0f);
    }
    return ESP_OK;
}

esp_err_t Thermal_set_factory_fan_percent(DeviceConfig * DEVICE_CONFIG, float percent)
{
    if (DEVICE_CONFIG->EMC2101) {
        return EMC2101_set_factory_fan_speed(percent);
    }
    if (DEVICE_CONFIG->EMC2103) {
        return EMC2103_set_fan_speed(percent);
    }
    if (DEVICE_CONFIG->EMC2302) {
        EMC2302_set_fan_speed(percent);
    }
    return ESP_OK;
}

uint16_t Thermal_get_fan_speed(DeviceConfig * DEVICE_CONFIG) 
{
    if (DEVICE_CONFIG->EMC2101) {
        return EMC2101_get_fan_speed();
    }
    if (DEVICE_CONFIG->EMC2103) {
        return EMC2103_get_fan_speed();
    }
    if (DEVICE_CONFIG->EMC2302) {
        return EMC2302_get_fan_speed();
    }
    return 0;
}

uint16_t Thermal_get_fan2_speed(DeviceConfig * DEVICE_CONFIG) 
{
    if (DEVICE_CONFIG->EMC2302) {
        return EMC2302_get_fan2_speed();
    }
    return 0;
}

float Thermal_get_chip_temp(GlobalState * GLOBAL_STATE)
{
    if (!GLOBAL_STATE->ASIC_initalized) {
        return -1;
    }

    return Thermal_get_chip_temp_sensor(GLOBAL_STATE);
}

float Thermal_get_chip_temp_sensor(GlobalState * GLOBAL_STATE)
{
    if (GLOBAL_STATE->DEVICE_CONFIG.EMC2101) {
        if (GLOBAL_STATE->DEVICE_CONFIG.emc_internal_temp) {
            return EMC2101_get_internal_temp();
        } else {
            return EMC2101_get_external_temp();
        }
    }
    if (GLOBAL_STATE->DEVICE_CONFIG.EMC2103) {
        return EMC2103_get_external_temp();
    }
    if (GLOBAL_STATE->DEVICE_CONFIG.TMP1075) {
        return TMP1075_read_temperature(0);
    }
    return -1;
}

float Thermal_get_ambient_temp(const DeviceConfig *device_config)
{
    return device_config->EMC2101 ? EMC2101_get_ambient_temp() : NAN;
}

float Thermal_get_chip_temp2(GlobalState * GLOBAL_STATE)
{
    if (!GLOBAL_STATE->ASIC_initalized) {
        return -1;
    }
    if (GLOBAL_STATE->DEVICE_CONFIG.EMC2103) {
        return EMC2103_get_external_temp2();
    }
    if (GLOBAL_STATE->DEVICE_CONFIG.TMP1075) {
        return TMP1075_read_temperature(1);
    }
    return -1;
}
