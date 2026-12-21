#include "startup_cooling.h"
#include <stdio.h>
#include <math.h>
#include <string.h>
#include "esp_log.h"

#include "vcore.h"
#include "voltage_tuning.h"
#include "freertos/semphr.h"
#include "adc.h"
#include "DS4432U.h"
#include "TPS546.h"
#include "INA260.h"
#include "driver/gpio.h"

#define GPIO_ASIC_ENABLE CONFIG_GPIO_ASIC_ENABLE
#define GPIO_PLUG_SENSE  CONFIG_GPIO_PLUG_SENSE

static const char *TAG = "vcore";
static SemaphoreHandle_t s_control_lock;

void VCORE_control_lock(void)
{
    if (s_control_lock) xSemaphoreTakeRecursive(s_control_lock, portMAX_DELAY);
}

bool VCORE_control_try_lock(void)
{
    return !s_control_lock || xSemaphoreTakeRecursive(s_control_lock, 0) == pdTRUE;
}

void VCORE_control_unlock(void)
{
    if (s_control_lock) xSemaphoreGiveRecursive(s_control_lock);
}

static TPS546_CONFIG TPS546_CONFIG_GAMMA_V2 = {
    /* vin voltage */
    .TPS546_INIT_VIN_ON = 11.0,
    .TPS546_INIT_VIN_OFF = 10.5,
    .TPS546_INIT_VIN_UV_WARN_LIMIT = 11.0, //Set to 0 to ignore. TI Bug in this register
    .TPS546_INIT_VIN_OV_FAULT_LIMIT = 14.0,
    /* vout voltage */
    .TPS546_INIT_SCALE_LOOP = 0.25,
    .TPS546_INIT_VOUT_MIN = 1,
    .TPS546_INIT_VOUT_MAX = 2,
    .TPS546_INIT_VOUT_COMMAND = 1.2,
    /* iout current */
    .TPS546_INIT_IOUT_OC_WARN_LIMIT = 25.00, /* A */
    .TPS546_INIT_IOUT_OC_FAULT_LIMIT = 30.00 /* A */
};

static TPS546_CONFIG TPS546_CONFIG_DEFAULT = {
    /* vin voltage */
    .TPS546_INIT_VIN_ON = 4.8,
    .TPS546_INIT_VIN_OFF = 4.5,
    .TPS546_INIT_VIN_UV_WARN_LIMIT = 0, //Set to 0 to ignore. TI Bug in this register
    .TPS546_INIT_VIN_OV_FAULT_LIMIT = 6.5,
    /* vout voltage */
    .TPS546_INIT_SCALE_LOOP = 0.25,
    .TPS546_INIT_VOUT_MIN = 1,
    .TPS546_INIT_VOUT_MAX = 2,
    .TPS546_INIT_VOUT_COMMAND = 1.2,
    /* iout current */
    .TPS546_INIT_IOUT_OC_WARN_LIMIT = 25.00, /* A */
    .TPS546_INIT_IOUT_OC_FAULT_LIMIT = 30.00 /* A */
};

static TPS546_CONFIG TPS546_CONFIG_GAMMATURBO = {
    /* vin voltage */
    .TPS546_INIT_VIN_ON = 11.0,
    .TPS546_INIT_VIN_OFF = 10.5,
    .TPS546_INIT_VIN_UV_WARN_LIMIT = 11.0,
    .TPS546_INIT_VIN_OV_FAULT_LIMIT = 14.0,
    /* vout voltage */
    .TPS546_INIT_SCALE_LOOP = 0.25,
    .TPS546_INIT_VOUT_MIN = 1,
    .TPS546_INIT_VOUT_MAX = 3,
    .TPS546_INIT_VOUT_COMMAND = 1.2,
    /* iout current */
    .TPS546_INIT_IOUT_OC_WARN_LIMIT = 50.00, /* A */
    .TPS546_INIT_IOUT_OC_FAULT_LIMIT = 55.00 /* A */
};

static TPS546_CONFIG TPS546_CONFIG_HEX = {
    /* vin voltage */
    .TPS546_INIT_VIN_ON = 11.5,
    .TPS546_INIT_VIN_OFF = 11.0,
    .TPS546_INIT_VIN_UV_WARN_LIMIT = 11.0,
    .TPS546_INIT_VIN_OV_FAULT_LIMIT = 14.0,
    /* vout voltage */
    .TPS546_INIT_SCALE_LOOP = 0.125,
    .TPS546_INIT_VOUT_MIN = 2.5,
    .TPS546_INIT_VOUT_MAX = 4.5,
    .TPS546_INIT_VOUT_COMMAND = 3.6,
    /* iout current */
    .TPS546_INIT_IOUT_OC_WARN_LIMIT = 25.00, /* A */
    .TPS546_INIT_IOUT_OC_FAULT_LIMIT = 30.00 /* A */
};

esp_err_t VCORE_init(GlobalState * GLOBAL_STATE)
{
    if (!s_control_lock) s_control_lock = xSemaphoreCreateRecursiveMutex();
    if (!s_control_lock) return ESP_ERR_NO_MEM;
    ESP_RETURN_ON_FALSE(GLOBAL_STATE->DEVICE_CONFIG.family.voltage_domains != 0, ESP_FAIL, TAG, "voltage_domains not defined");

    if (GLOBAL_STATE->DEVICE_CONFIG.DS4432U) {
        ESP_RETURN_ON_ERROR(DS4432U_init(), TAG, "DS4432 init failed!");
    }
    if (GLOBAL_STATE->DEVICE_CONFIG.INA260) {
        ESP_RETURN_ON_ERROR(INA260_init(), TAG, "INA260 init failed!");
    }
    if (GLOBAL_STATE->DEVICE_CONFIG.TPS546) {
        bool apply_ovf_fix = device_config_requires_ovf_fix(&GLOBAL_STATE->DEVICE_CONFIG);
        char hardware_version[48] = {0};
        device_config_format_hardware_version(&GLOBAL_STATE->DEVICE_CONFIG,
                                              hardware_version,
                                              sizeof(hardware_version));
        ESP_LOGI(TAG, "TPS546 OVF fix hardware=%s enabled=%d",
                 hardware_version,
                 apply_ovf_fix ? 1 : 0);

        switch (GLOBAL_STATE->DEVICE_CONFIG.family.id) {
            case GAMMA_TURBO:
                ESP_RETURN_ON_ERROR(TPS546_init(TPS546_CONFIG_GAMMATURBO, apply_ovf_fix), TAG, "TPS546 init failed!");
                break;
            case HEX:
            case SUPRA_HEX:
                ESP_RETURN_ON_ERROR(TPS546_init(TPS546_CONFIG_HEX, apply_ovf_fix), TAG, "TPS546 init failed!");
                break;
            case GAMMA:
                if (GLOBAL_STATE->DEVICE_CONFIG.family.nominal_voltage >= 12) {
                    ESP_RETURN_ON_ERROR(TPS546_init(TPS546_CONFIG_GAMMA_V2, apply_ovf_fix), TAG, "TPS546 init failed!");
                    ESP_LOGI(TAG, "Using GAMMA 12V TPS546 configuration");
                } else {
                    ESP_RETURN_ON_ERROR(TPS546_init(TPS546_CONFIG_DEFAULT, apply_ovf_fix), TAG, "TPS546 init failed!");
                    ESP_LOGI(TAG, "Using GAMMA 5V TPS546 configuration");
                }
                break;
            case GAMMA_V2: {
                TPS546_CONFIG config = TPS546_CONFIG_GAMMA_V2;
                if (GLOBAL_STATE->DEVICE_CONFIG.board_version &&
                    strcmp(GLOBAL_STATE->DEVICE_CONFIG.board_version, "601a") == 0 &&
                    GLOBAL_STATE->DEVICE_CONFIG.hw_ver_detect && device_config_is_hw_version_v5()) {
                    config.TPS546_INIT_IOUT_OC_WARN_LIMIT = 35.0;
                    config.TPS546_INIT_IOUT_OC_FAULT_LIMIT = 40.0;
                }
                ESP_RETURN_ON_ERROR(TPS546_init(config, apply_ovf_fix), TAG, "TPS546 init failed!");
                ESP_LOGI(TAG, "Using GAMMA_V2 TPS546 configuration");
                break;
            }
            default:
                ESP_RETURN_ON_ERROR(TPS546_init(TPS546_CONFIG_DEFAULT, apply_ovf_fix), TAG, "TPS546 init failed!");
                break;
        }
    }

    if (GLOBAL_STATE->DEVICE_CONFIG.plug_sense) {
        gpio_config_t barrel_jack_conf = {
            .pin_bit_mask = (1ULL << GPIO_PLUG_SENSE),
            .mode = GPIO_MODE_INPUT,
        };
        gpio_config(&barrel_jack_conf);
        int barrel_jack_plugged_in = gpio_get_level(GPIO_PLUG_SENSE);

        gpio_set_direction(GPIO_ASIC_ENABLE, GPIO_MODE_OUTPUT);
        if (barrel_jack_plugged_in == 1 || GLOBAL_STATE->DEVICE_CONFIG.asic_enable) {
            gpio_set_level(GPIO_ASIC_ENABLE, 0);
        } else {
            // turn ASIC off
            gpio_set_level(GPIO_ASIC_ENABLE, 1);
        }
    }
    if (device_config_supports_asic_enable_gpio(&GLOBAL_STATE->DEVICE_CONFIG)) {
        gpio_set_direction(GPIO_ASIC_ENABLE, GPIO_MODE_OUTPUT);
        //enable
        gpio_set_level(GPIO_ASIC_ENABLE, 1);
        ESP_LOGI(TAG, "GPIO_ASIC_ENABLE set output high.");
    }

    return ESP_OK;
}

static esp_err_t vcore_set_voltage_unlocked(GlobalState * GLOBAL_STATE, float core_voltage)
{
    ESP_LOGI(TAG, "Set ASIC voltage = %.3fV", core_voltage);
 
    if (GLOBAL_STATE->DEVICE_CONFIG.DS4432U) {
        if (core_voltage != 0.0f) {
            ESP_RETURN_ON_ERROR(DS4432U_set_voltage(core_voltage), TAG, "DS4432U set voltage failed!");
        }
    }
    if (GLOBAL_STATE->DEVICE_CONFIG.TPS546) {
        uint16_t voltage_domains = GLOBAL_STATE->DEVICE_CONFIG.family.voltage_domains;
        ESP_RETURN_ON_ERROR(TPS546_set_vout(core_voltage * voltage_domains), TAG, "TPS546 set voltage failed!");
    }

    return ESP_OK;
}

esp_err_t VCORE_set_voltage(GlobalState *state, float voltage)
{
    VCORE_control_lock();
    if (voltage != 0.0f && startup_cooling_blocks_power(state)) {
        VCORE_control_unlock();
        return ESP_ERR_INVALID_STATE;
    }
    voltage_tuning_voltage_changed();
    // Invalidate even when the hardware write fails: a stop request must cancel tuning.
    if (voltage == 0.0f) voltage_tuning_invalidate();
    esp_err_t err = vcore_set_voltage_unlocked(state, voltage);
    VCORE_control_unlock();
    return err;
}

int16_t VCORE_get_voltage_mv(GlobalState * GLOBAL_STATE) 
{
    if (GLOBAL_STATE->DEVICE_CONFIG.TPS546) {
        return TPS546_get_vout() / GLOBAL_STATE->DEVICE_CONFIG.family.voltage_domains * 1000;
    }
    return ADC_get_vcore();
}

esp_err_t VCORE_check_fault(GlobalState * GLOBAL_STATE) 
{
    return VCORE_check_fault_status(GLOBAL_STATE, NULL);
}

esp_err_t VCORE_check_fault_status(GlobalState * GLOBAL_STATE, uint16_t *out_status)
{
    if (GLOBAL_STATE->DEVICE_CONFIG.TPS546) {
        ESP_RETURN_ON_ERROR(TPS546_check_status(GLOBAL_STATE, out_status), TAG, "TPS546 check status failed!");
    }
    return ESP_OK;
}

const char* VCORE_get_fault_string(GlobalState * GLOBAL_STATE)
{
    if (GLOBAL_STATE->DEVICE_CONFIG.TPS546) {
        return TPS546_get_error_message();
    }
    return NULL;
}
