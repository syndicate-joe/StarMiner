#include "esp_log.h"
#include "esp_err.h"
#include "esp_check.h"
#include "lvgl.h"
#include "esp_lvgl_port.h"
#include "driver/gpio.h"
#include "input.h"
#include <stdbool.h>

#define GPIO_BUTTON_BOOT CONFIG_GPIO_BUTTON_BOOT

#define LONG_PRESS_DURATION_MS 5000

static const char * TAG = "input";

static lv_indev_state_t button_state = LV_INDEV_STATE_RELEASED;
static bool button_press_active = false;
static bool button_long_press_armed = false;
static bool button_long_press_consumed = false;
static bool button_suppress_current_sequence = false;
static bool button_suppress_release_seen = false;

static void (*button_short_clicked_fn)(void) = NULL;
static void (*button_long_pressed_fn)(void) = NULL;
static lv_indev_t *button_indev = NULL;
static lv_group_t *button_group = NULL;
static lv_obj_t *button_dummy_obj = NULL;
static bool button_isr_installed = false;
static bool input_upgrade_deinit = false;

static void button_read(lv_indev_t *indev, lv_indev_data_t *data) 
{
    data->key = LV_KEY_ENTER;
    data->state = button_state;
}

static void IRAM_ATTR button_isr_handler(void *arg) 
{
    bool pressed = gpio_get_level(GPIO_BUTTON_BOOT) == 0; // LOW when pressed
    button_state = pressed ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;
}

static void button_short_clicked_event_cb(lv_event_t *e)
{
    if (button_suppress_current_sequence) {
        ESP_LOGI(TAG, "Ignoring boot-menu trigger click");
        button_suppress_current_sequence = false;
        button_suppress_release_seen = false;
        return;
    }
    if (input_upgrade_deinit || !button_short_clicked_fn) {
        return;
    }
    if (button_long_press_consumed) {
        return;
    }
    ESP_LOGI(TAG, "Short button click detected");
    button_short_clicked_fn();
}

static void button_pressed_event_cb(lv_event_t *e)
{
    if (input_upgrade_deinit) {
        return;
    }
    if (button_suppress_current_sequence && button_suppress_release_seen) {
        button_suppress_current_sequence = false;
        button_suppress_release_seen = false;
    }
    button_press_active = true;
    button_long_press_armed = false;
    button_long_press_consumed = false;
}

static void button_long_pressed_event_cb(lv_event_t *e)
{
    if (input_upgrade_deinit || !button_long_pressed_fn) {
        return;
    }
    ESP_LOGI(TAG, "Long button press armed, waiting for release");
    button_long_press_armed = true;
    button_long_press_consumed = true;
}

static void button_released_event_cb(lv_event_t *e)
{
    if (input_upgrade_deinit) {
        return;
    }
    if (!button_press_active) {
        return;
    }

    button_press_active = false;
    if (button_suppress_current_sequence) {
        button_suppress_release_seen = true;
    }
    if (button_long_press_armed) {
        button_long_press_armed = false;
        ESP_LOGI(TAG, "Long button press confirmed on release");
        button_long_pressed_fn();
        return;
    }

    button_long_press_consumed = false;
}

esp_err_t input_init(void (*button_short_clicked_cb)(void), void (*button_long_pressed_cb)(void))
{
    if (button_indev != NULL) {
        input_set_callbacks(button_short_clicked_cb, button_long_pressed_cb);
        return ESP_OK;
    }

    ESP_LOGI(TAG, "Install button driver");
    input_upgrade_deinit = false;

    // Button handling
    gpio_config_t io_conf = {
        .pin_bit_mask = (1ULL << GPIO_BUTTON_BOOT),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .intr_type = GPIO_INTR_ANYEDGE
    };
    ESP_RETURN_ON_ERROR(gpio_config(&io_conf), TAG, "Error configuring BOOT button");
    button_state = gpio_get_level(GPIO_BUTTON_BOOT) == 0 ? LV_INDEV_STATE_PRESSED : LV_INDEV_STATE_RELEASED;

    // Install ISR service and hook the interrupt handler
    ESP_RETURN_ON_ERROR(gpio_isr_handler_add(GPIO_BUTTON_BOOT, button_isr_handler, NULL), TAG, "Error adding ISR handler");
    button_isr_installed = true;

    button_group = lv_group_create();
    lv_group_set_default(button_group);
    button_dummy_obj = lv_obj_create(NULL); // dummy screen for event handling, in case no display is attached
    lv_group_add_obj(button_group, button_dummy_obj);

    // Create input device
    button_indev = lv_indev_create();
    lv_indev_set_type(button_indev, LV_INDEV_TYPE_KEYPAD);
    lv_indev_set_long_press_time(button_indev, LONG_PRESS_DURATION_MS);
    lv_indev_set_read_cb(button_indev, button_read);
    lv_indev_set_group(button_indev, button_group);
    lv_indev_add_event_cb(button_indev, button_pressed_event_cb, LV_EVENT_PRESSED, NULL);
    lv_indev_add_event_cb(button_indev, button_released_event_cb, LV_EVENT_RELEASED, NULL);
    lv_indev_add_event_cb(button_indev, button_short_clicked_event_cb, LV_EVENT_SHORT_CLICKED, NULL);
    lv_indev_add_event_cb(button_indev, button_long_pressed_event_cb, LV_EVENT_LONG_PRESSED, NULL);
    input_set_callbacks(button_short_clicked_cb, button_long_pressed_cb);

    return ESP_OK;
}

void input_set_callbacks(void (*button_short_clicked_cb)(void), void (*button_long_pressed_cb)(void))
{
    button_short_clicked_fn = button_short_clicked_cb;
    button_long_pressed_fn = button_long_pressed_cb;
    button_long_press_armed = false;
    button_long_press_consumed = false;
}

void input_suppress_current_click(void)
{
    button_suppress_current_sequence = true;
    button_suppress_release_seen = false;
}

bool input_is_pressed(void)
{
    return gpio_get_level(GPIO_BUTTON_BOOT) == 0;
}

bool input_is_idle(void)
{
    return !input_is_pressed() && button_state == LV_INDEV_STATE_RELEASED && !button_press_active;
}

bool input_is_initialized(void)
{
    return button_indev != NULL && button_isr_installed && !input_upgrade_deinit;
}

esp_err_t input_deinit_for_upgrade(void)
{
    ESP_LOGI(TAG, "Deinit input for upgrade");
    input_upgrade_deinit = true;
    button_short_clicked_fn = NULL;
    button_long_pressed_fn = NULL;
    button_press_active = false;
    button_long_press_armed = false;
    button_long_press_consumed = false;
    button_suppress_current_sequence = false;
    button_suppress_release_seen = false;
    button_state = LV_INDEV_STATE_RELEASED;

    if (button_isr_installed) {
        (void)gpio_isr_handler_remove(GPIO_BUTTON_BOOT);
        button_isr_installed = false;
    }

    if (!lvgl_port_lock(pdMS_TO_TICKS(1000))) {
        ESP_LOGW(TAG, "Failed to lock LVGL for input deinit");
        return ESP_FAIL;
    }

    if (button_indev) {
        lv_indev_delete(button_indev);
        button_indev = NULL;
    }
    if (button_dummy_obj && lv_obj_is_valid(button_dummy_obj)) {
        lv_obj_delete(button_dummy_obj);
        button_dummy_obj = NULL;
    }
    if (button_group) {
        lv_group_delete(button_group);
        button_group = NULL;
        lv_group_set_default(NULL);
    }

    lvgl_port_unlock();
    return ESP_OK;
}
