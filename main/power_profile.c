#include "power_profile.h"

#include "sdkconfig.h"

static const char *s_power_profile = "unknown";

#if CONFIG_EFUSE_BACKFILL_ONLY

#include <stdbool.h>
#include <stdint.h>

#include "driver/i2c_master.h"
#include "esp_err.h"
#include "esp_log.h"

#define SINGLE_I2C_SDA GPIO_NUM_47
#define SINGLE_I2C_SCL GPIO_NUM_48
#define MULTI_I2C_SDA GPIO_NUM_44
#define MULTI_I2C_SCL GPIO_NUM_43

#define TPS546_ADDRESS 0x24
#define TPS536X7_ADDRESS 0x71
#define TPS536X7_DEVICE_CODE_COMMAND 0xFC
#define TPS53647_DEVICE_CODE 0x01F0
#define TPS53667_DEVICE_CODE 0x01F8

#define POWER_PROFILE_I2C_PORT 0
#define POWER_PROFILE_I2C_FREQ_HZ 100000
#define POWER_PROFILE_TIMEOUT_MS 100

static const char *TAG = "power_profile";

typedef struct {
    bool address_acked;
    bool device_code_valid;
    uint16_t device_code;
} power_profile_probe_result_t;

static esp_err_t probe_address(gpio_num_t sda,
                               gpio_num_t scl,
                               uint8_t address,
                               bool read_device_code,
                               power_profile_probe_result_t *result)
{
    i2c_master_bus_handle_t bus = NULL;
    i2c_master_dev_handle_t device = NULL;
    esp_err_t ret = ESP_OK;

    if (result == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    *result = (power_profile_probe_result_t){0};

    i2c_master_bus_config_t bus_config = {
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .i2c_port = POWER_PROFILE_I2C_PORT,
        .scl_io_num = scl,
        .sda_io_num = sda,
        .glitch_ignore_cnt = 7,
        .flags.enable_internal_pullup = true,
    };

    ret = i2c_new_master_bus(&bus_config, &bus);
    if (ret != ESP_OK) {
        return ret;
    }

    ret = i2c_master_probe(bus, address, POWER_PROFILE_TIMEOUT_MS);
    result->address_acked = ret == ESP_OK;
    if (result->address_acked && read_device_code) {
        i2c_device_config_t device_config = {
            .dev_addr_length = I2C_ADDR_BIT_LEN_7,
            .device_address = address,
            .scl_speed_hz = POWER_PROFILE_I2C_FREQ_HZ,
        };
        ret = i2c_master_bus_add_device(bus, &device_config, &device);
        if (ret == ESP_OK) {
            uint8_t command = TPS536X7_DEVICE_CODE_COMMAND;
            uint8_t data[2] = {0};
            ret = i2c_master_transmit_receive(device,
                                              &command,
                                              sizeof(command),
                                              data,
                                              sizeof(data),
                                              POWER_PROFILE_TIMEOUT_MS);
            if (ret == ESP_OK) {
                result->device_code = (uint16_t)data[0] | ((uint16_t)data[1] << 8);
                result->device_code_valid = true;
            }
        }
    }

    esp_err_t cleanup_ret = ESP_OK;
    if (device != NULL) {
        cleanup_ret = i2c_master_bus_rm_device(device);
        if (cleanup_ret != ESP_OK) {
            ESP_LOGE(TAG, "Failed to remove temporary I2C device 0x%02x: %s", address, esp_err_to_name(cleanup_ret));
        }
    }

    esp_err_t bus_cleanup_ret = i2c_del_master_bus(bus);
    if (bus_cleanup_ret != ESP_OK) {
        ESP_LOGE(TAG, "Failed to delete temporary I2C bus for 0x%02x: %s", address, esp_err_to_name(bus_cleanup_ret));
        if (cleanup_ret == ESP_OK) {
            cleanup_ret = bus_cleanup_ret;
        }
    }

    if (cleanup_ret != ESP_OK) {
        return cleanup_ret;
    }
    if (result->address_acked && read_device_code && !result->device_code_valid) {
        ESP_LOGW(TAG, "I2C address 0x%02x responded but device code read failed: %s", address, esp_err_to_name(ret));
    }
    return ESP_OK;
}

esp_err_t power_profile_detect(void)
{
    power_profile_probe_result_t tps546 = {0};
    power_profile_probe_result_t tps536x7 = {0};

    esp_err_t ret = probe_address(SINGLE_I2C_SDA, SINGLE_I2C_SCL, TPS546_ADDRESS, false, &tps546);
    if (ret != ESP_OK) {
        s_power_profile = "unknown";
        return ret;
    }
    ret = probe_address(MULTI_I2C_SDA, MULTI_I2C_SCL, TPS536X7_ADDRESS, true, &tps536x7);
    if (ret != ESP_OK) {
        s_power_profile = "unknown";
        return ret;
    }

    if (tps536x7.address_acked && !tps536x7.device_code_valid) {
        s_power_profile = "unknown";
    } else if (tps546.address_acked && tps536x7.address_acked) {
        s_power_profile = "conflict";
    } else if (tps546.address_acked) {
        s_power_profile = "tps546";
    } else if (tps536x7.device_code_valid && tps536x7.device_code == TPS53647_DEVICE_CODE) {
        s_power_profile = "tps53647";
    } else if (tps536x7.device_code_valid && tps536x7.device_code == TPS53667_DEVICE_CODE) {
        s_power_profile = "tps53667";
    } else if (tps536x7.device_code_valid) {
        s_power_profile = "tps536x7";
    } else {
        s_power_profile = "unknown";
    }

    ESP_LOGI(TAG,
             "Detected power profile: %s (TPS546 ack=%d, TPS536x7 ack=%d code_valid=%d device_code=0x%04x)",
             s_power_profile,
             tps546.address_acked,
             tps536x7.address_acked,
             tps536x7.device_code_valid,
             tps536x7.device_code);
    return ESP_OK;
}

#else

esp_err_t power_profile_detect(void)
{
    return ESP_OK;
}

#endif

const char *power_profile_get(void)
{
    return s_power_profile;
}
