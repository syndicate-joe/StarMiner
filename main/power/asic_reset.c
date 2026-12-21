#include "freertos/FreeRTOS.h"
#include "voltage_tuning.h"
#include "vcore.h"
#include "esp_check.h"
#include "driver/gpio.h"

#define GPIO_ASIC_RESET CONFIG_GPIO_ASIC_RESET

static const char *TAG = "asic_reset";

static esp_err_t reset_unlocked(bool invalidate) {
    if (invalidate) voltage_tuning_invalidate();
    esp_rom_gpio_pad_select_gpio(GPIO_ASIC_RESET);
    ESP_RETURN_ON_ERROR(gpio_set_direction(GPIO_ASIC_RESET, GPIO_MODE_OUTPUT), TAG, "Can't set GPIO_ASIC_RESET direction");
    ESP_RETURN_ON_ERROR(gpio_set_level(GPIO_ASIC_RESET, 0), TAG, "Can't set GPIO_ASIC_RESET level to LOW");
    vTaskDelay(100 / portTICK_PERIOD_MS);
    ESP_RETURN_ON_ERROR(gpio_set_level(GPIO_ASIC_RESET, 1), TAG, "Can't set GPIO_ASIC_RESET level to HIGH");
    vTaskDelay(100 / portTICK_PERIOD_MS);

    return ESP_OK;
}
static esp_err_t hold_reset_unlocked(void) {
    esp_rom_gpio_pad_select_gpio(GPIO_ASIC_RESET);
    ESP_RETURN_ON_ERROR(gpio_set_direction(GPIO_ASIC_RESET, GPIO_MODE_OUTPUT), TAG, "Can't set GPIO_ASIC_RESET direction");
    ESP_RETURN_ON_ERROR(gpio_set_level(GPIO_ASIC_RESET, 0), TAG, "Can't set GPIO_ASIC_RESET level to LOW");
    return ESP_OK;
}

// Serialize reset with tuning writes; never allow a stale tuning write after reset.
esp_err_t asic_reset(void)
{
    VCORE_control_lock();
    esp_err_t err = reset_unlocked(true);
    VCORE_control_unlock();
    return err;
}

esp_err_t asic_hold_reset_low(void)
{
    VCORE_control_lock();
    voltage_tuning_invalidate();
    esp_err_t err = hold_reset_unlocked();
    VCORE_control_unlock();
    return err;
}

// Caller owns VCORE control and has drained runtime ASIC I/O.
esp_err_t asic_hold_reset_low_for_tuning(void)
{
    return hold_reset_unlocked();
}

esp_err_t asic_reset_for_tuning(void)
{
    return reset_unlocked(false);
}
