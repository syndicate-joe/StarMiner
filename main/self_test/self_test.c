#include <string.h>
#include <stdlib.h>
#include <stdarg.h>

// #include "freertos/event_groups.h"
// #include "freertos/timers.h"
#include "driver/gpio.h"

#include "esp_log.h"
#include "esp_timer.h"

#include "i2c_bitaxe.h"
#include "DS4432U.h"
#include "thermal.h"
#include "adc.h"
#include "global_state.h"
#include "nvs_config.h"
#include "nvs_flash.h"
#include "display.h"
#include "screen.h"
#include "input.h"
#include "vcore.h"
#include "utils.h"
#include "TPS546.h"
#include "esp_psram.h"
#include "power.h"
#include "system.h"
#include "connect.h"
#include "power_management_task.h"

#include "bm1397.h"
#include "bm1366.h"
#include "bm1368.h"
#include "bm1370.h"
#include "asic.h"
#include "device_config.h"
#include "asic_reset.h"
#include "usb_serial_jtag/usb_serial_jtag.h"
#include "self_test/factory_protocol.h"
#include "factory/factory_settings.h"
#include "factory/factory_command_utils.h"
#include "factory/factory_self_test_support.h"
#include "factory/factory_session.h"

#define GPIO_ASIC_ENABLE CONFIG_GPIO_ASIC_ENABLE
#define GPIO_BUTTON_BOOT CONFIG_GPIO_BUTTON_BOOT
#define SELF_TEST_BOOT_BUTTON_DEBOUNCE_MS 50
#define SELF_TEST_BOOT_BUTTON_RELEASE_TIMEOUT_MS 5000
#define SELF_TEST_BOOT_BUTTON_POLL_MS 100
#define FACTORY_FAN_CONTROL_LOW_DUTY_DEFAULT 30
#define FACTORY_FAN_CONTROL_HIGH_DUTY_DEFAULT 100
#define FACTORY_FAN_CONTROL_MIN_DELTA_RPM_DEFAULT 1500

/////Test Constants/////
//Test Difficulty
#define DIFFICULTY 8

static const char * TAG = "self_test";

static SemaphoreHandle_t buttonConfirmSemaphore;
static SemaphoreHandle_t startSemaphore;
static SemaphoreHandle_t snSemaphore;
static SemaphoreHandle_t confirmSemaphore;
static bool isFactoryTest = false;
static bool isFactoryFinalTest = false;
static bool self_test_button_isr_registered = false;

//local function prototypes
static void tests_done(GlobalState * GLOBAL_STATE, bool test_result);
static esp_err_t test_voltage_regulator(GlobalState * GLOBAL_STATE);
static esp_err_t test_vreg_faults_status(GlobalState * GLOBAL_STATE, uint16_t *out_status);
static esp_err_t test_init_peripherals(GlobalState * GLOBAL_STATE);
static esp_err_t test_psram(GlobalState * GLOBAL_STATE);
static esp_err_t run_screen_stage(GlobalState *GLOBAL_STATE, bool screen_skipped);
static esp_err_t run_input_stage(GlobalState *GLOBAL_STATE, bool screen_skipped);
static esp_err_t run_precheck_stages(GlobalState *GLOBAL_STATE);
static esp_err_t run_fan_validity_stage(GlobalState *GLOBAL_STATE, bool fan_skipped);
static esp_err_t run_fan_control_stage(GlobalState *GLOBAL_STATE, bool fan_skipped);
static esp_err_t run_fan_curve_stage(GlobalState *GLOBAL_STATE, bool fan_skipped);
static void self_test_fail(GlobalState *GLOBAL_STATE, factory_test_item_t item, int16_t code, double value);
static void self_test_fail_with_log(GlobalState *GLOBAL_STATE, factory_test_item_t item, int16_t code, double value, const char *log_msg);
static void self_test_fail_with_logf(GlobalState *GLOBAL_STATE, factory_test_item_t item, int16_t code, double value, const char *fmt, ...);

static void self_test_set_stage_detail(factory_test_item_t item, const char *stage)
{
    char detail[FACTORY_TEST_DETAIL_JSON_LEN];

    if (stage == NULL) {
        factory_session_clear_detail(item);
        return;
    }

    snprintf(detail, sizeof(detail), "{\"stage\":\"%s\"}", stage);
    factory_session_set_detail(item, detail);
}

static void self_test_set_power_detail(const char *stage, int status)
{
    char detail[FACTORY_TEST_DETAIL_JSON_LEN];

    snprintf(detail,
             sizeof(detail),
             "{\"stage\":\"%s\",\"status\":%d}",
             stage != NULL ? stage : "unknown",
             status);
    factory_session_set_detail(TEST_POWER, detail);
}

static void self_test_set_fan_detail_from_rpm(uint16_t rpm, int err_index)
{
    char detail[FACTORY_TEST_DETAIL_JSON_LEN];

    snprintf(detail, sizeof(detail), "{\"rpm\":[%u],\"err_i\":%d}", rpm, err_index);
    factory_session_set_detail(TEST_FAN, detail);
}

static void self_test_set_fan_detail_from_points(const factory_fan_calibration_point_t *points, size_t point_count, int err_index)
{
    char detail[FACTORY_TEST_DETAIL_JSON_LEN];
    size_t offset = 0;

    if (points == NULL || point_count == 0) {
        factory_session_clear_detail(TEST_FAN);
        return;
    }

    offset += snprintf(detail + offset, sizeof(detail) - offset, "{\"rpm\":[");
    for (size_t i = 0; i < point_count && offset < sizeof(detail); i++) {
        offset += snprintf(detail + offset,
                           sizeof(detail) - offset,
                           "%s%u",
                           i == 0 ? "" : ",",
                           points[i].avg_rpm);
    }
    snprintf(detail + offset, sizeof(detail) - offset, "],\"err_i\":%d}", err_index);
    factory_session_set_detail(TEST_FAN, detail);
}

static void self_test_set_fan_control_detail(const factory_fan_control_test_result_t *result)
{
    char detail[FACTORY_TEST_DETAIL_JSON_LEN];

    if (result == NULL) {
        factory_session_clear_detail(TEST_FAN);
        return;
    }

    snprintf(detail,
             sizeof(detail),
             "{\"rpm\":[%u,%u],\"delta_rpm\":%u}",
             result->low_avg_rpm,
             result->high_avg_rpm,
             result->delta_rpm);
    factory_session_set_detail(TEST_FAN, detail);
}

static void self_test_set_asic_detail(const char *stage,
                                      int chips,
                                      int expected,
                                      float hashrate,
                                      float min_hashrate,
                                      float temp,
                                      int baud)
{
    char detail[FACTORY_TEST_DETAIL_JSON_LEN];
    int offset = 0;

    offset += snprintf(detail + offset,
                       sizeof(detail) - offset,
                       "{\"stage\":\"%s\"",
                       stage != NULL ? stage : "unknown");
    if (chips >= 0) {
        offset += snprintf(detail + offset, sizeof(detail) - offset, ",\"chips\":%d", chips);
    }
    if (expected >= 0) {
        offset += snprintf(detail + offset, sizeof(detail) - offset, ",\"expect\":%d", expected);
    }
    if (hashrate >= 0.0f) {
        offset += snprintf(detail + offset, sizeof(detail) - offset, ",\"hr\":%.1f", hashrate);
    }
    if (min_hashrate >= 0.0f) {
        offset += snprintf(detail + offset, sizeof(detail) - offset, ",\"min\":%.1f", min_hashrate);
    }
    if (temp > -100.0f) {
        offset += snprintf(detail + offset, sizeof(detail) - offset, ",\"temp\":%.1f", temp);
    }
    if (baud >= 0) {
        offset += snprintf(detail + offset, sizeof(detail) - offset, ",\"baud\":%d", baud);
    }
    snprintf(detail + offset, sizeof(detail) - offset, "}");
    factory_session_set_detail(TEST_ASIC, detail);
}

static bool manual_self_test_requested(void)
{
    gpio_config_t io_conf = {
        .pin_bit_mask = (1ULL << GPIO_BUTTON_BOOT),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };

    if (gpio_config(&io_conf) != ESP_OK) {
        ESP_LOGW(TAG, "Failed to configure BOOT button GPIO for self-test detection");
        return false;
    }

    if (gpio_get_level(GPIO_BUTTON_BOOT) != 0) {
        return false;
    }

    vTaskDelay(pdMS_TO_TICKS(SELF_TEST_BOOT_BUTTON_DEBOUNCE_MS));
    if (gpio_get_level(GPIO_BUTTON_BOOT) != 0) {
        return false;
    }

    ESP_LOGI(TAG, "BOOT button detected at boot, waiting up to %d ms for release to confirm self-test",
             SELF_TEST_BOOT_BUTTON_RELEASE_TIMEOUT_MS);

    uint32_t release_wait_ms = 0;
    while (release_wait_ms < SELF_TEST_BOOT_BUTTON_RELEASE_TIMEOUT_MS) {
        if (gpio_get_level(GPIO_BUTTON_BOOT) != 0) {
            ESP_LOGI(TAG, "BOOT button release confirmed, entering manual self-test");
            return true;
        }
        vTaskDelay(pdMS_TO_TICKS(SELF_TEST_BOOT_BUTTON_POLL_MS));
        release_wait_ms += SELF_TEST_BOOT_BUTTON_POLL_MS;
    }

    ESP_LOGW(TAG, "BOOT button remained pressed too long, ignoring manual self-test request");
    return false;
}

static bool should_test() {
    bool is_self_test_flag_set = nvs_config_get_bool(NVS_CONFIG_SELF_TEST);
    isFactoryFinalTest = nvs_config_get_bool(NVS_CONFIG_FACTORY_FINAL_TEST);
    ESP_LOGI(TAG, "Factory final test flag[%s]", isFactoryFinalTest ? "true" : "false");
    ESP_LOGI(TAG, "is_self_test_flag_set[%s]",
             is_self_test_flag_set ? "true" : "false");

#if CONFIG_EFUSE_BACKFILL_ONLY
    ESP_LOGW(TAG, "EFUSE_BACKFILL_ONLY enabled, forcing factory self-test entry");
    isFactoryTest = true;
    return true;
#endif

    if (is_self_test_flag_set) {
        isFactoryTest = true;
        return true;
    }
    // Manual entry requires a deliberate hold-and-release sequence to avoid
    // false triggers from a stuck BOOT button during power-on.
    return manual_self_test_requested();
}

static void reset_self_test_short() {
    ESP_LOGI(TAG, "Short press detected...");
    // Give the semaphore back
    xSemaphoreGive(buttonConfirmSemaphore);
}

static void reset_self_test_long() {
    ESP_LOGI(TAG, "Long press detected...");
    // Give the semaphore back
    xSemaphoreGive(buttonConfirmSemaphore);
}

static void IRAM_ATTR self_test_button_isr_handler(void *arg)
{
    if (gpio_get_level(GPIO_BUTTON_BOOT) == 0 && buttonConfirmSemaphore != NULL) {
        BaseType_t task_woken = pdFALSE;
        xSemaphoreGiveFromISR(buttonConfirmSemaphore, &task_woken);
        if (task_woken == pdTRUE) {
            portYIELD_FROM_ISR();
        }
    }
}

esp_err_t test_display(GlobalState * GLOBAL_STATE) {
    // Display testing
    if (display_init(GLOBAL_STATE) != ESP_OK) {
        return ESP_FAIL;
    }

    if (GLOBAL_STATE->SYSTEM_MODULE.is_screen_active) {
        ESP_LOGI(TAG, "DISPLAY init success!");
    } else {
        ESP_LOGW(TAG, "DISPLAY not found!");
        return ESP_FAIL;
    }

    return ESP_OK;
}

static esp_err_t test_input_without_screen(void)
{
    gpio_config_t io_conf = {
        .pin_bit_mask = (1ULL << GPIO_BUTTON_BOOT),
        .mode = GPIO_MODE_INPUT,
        .pull_up_en = GPIO_PULLUP_ENABLE,
        .intr_type = GPIO_INTR_NEGEDGE,
    };

    if (gpio_config(&io_conf) != ESP_OK) {
        return ESP_FAIL;
    }

    if (!self_test_button_isr_registered) {
        if (gpio_isr_handler_add(GPIO_BUTTON_BOOT, self_test_button_isr_handler, NULL) != ESP_OK) {
            return ESP_FAIL;
        }
        self_test_button_isr_registered = true;
    }

    ESP_LOGI(TAG, "INPUT test GPIO init success without screen");
    return ESP_OK;
}

esp_err_t test_input(GlobalState * GLOBAL_STATE) {
    // Input testing
    if (input_init(reset_self_test_short, reset_self_test_long) != ESP_OK) {
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "INPUT init success!");

    return ESP_OK;
}

esp_err_t test_screen(GlobalState * GLOBAL_STATE) {
    // Screen testing
    if (screen_start(GLOBAL_STATE) != ESP_OK) {
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "SCREEN start success!");
    return ESP_OK;
}

static esp_err_t run_screen_stage(GlobalState *GLOBAL_STATE, bool screen_skipped)
{
    factory_session_clear_detail(TEST_SCREEN);
    factory_test_update(TEST_SCREEN, TEST_PROGRESS_START, TEST_NODE, 0);
    if (screen_skipped) {
        ESP_LOGW(TAG, "Skipping screen test via factory command");
        self_test_set_stage_detail(TEST_SCREEN, "skip");
        factory_test_update(TEST_SCREEN, TEST_PROGRESS_PASS, TEST_OK, 0);
        return ESP_OK;
    }

    if (test_display(GLOBAL_STATE) != ESP_OK) {
        self_test_set_stage_detail(TEST_SCREEN, "comm");
        factory_test_update(TEST_SCREEN, TEST_PROGRESS_FAILED, ERR_SCREEN_COMM, 0);
        return ESP_FAIL;
    }

    if (test_screen(GLOBAL_STATE) != ESP_OK) {
        self_test_set_stage_detail(TEST_SCREEN, "pixel");
        factory_test_update(TEST_SCREEN, TEST_PROGRESS_FAILED, ERR_SCREEN_PIXEL, 0);
        return ESP_FAIL;
    }

    self_test_set_stage_detail(TEST_SCREEN, "ok");
    factory_test_update(TEST_SCREEN, TEST_PROGRESS_PASS, TEST_OK, 0);
    return ESP_OK;
}

static esp_err_t run_input_stage(GlobalState *GLOBAL_STATE, bool screen_skipped)
{
    factory_test_update(TEST_INPUT, TEST_PROGRESS_START, TEST_NODE, 0);

    if (screen_skipped) {
        if (test_input_without_screen() != ESP_OK) {
            factory_test_update(TEST_INPUT, TEST_PROGRESS_FAILED, ERR_INPUT, 0);
            return ESP_FAIL;
        }
    } else {
        if (test_input(GLOBAL_STATE) != ESP_OK) {
            factory_test_update(TEST_INPUT, TEST_PROGRESS_FAILED, ERR_INPUT, 0);
            return ESP_FAIL;
        }
    }
    return ESP_OK;
}

static void run_wait_signal_stage(void)
{
    factory_test_update(TEST_WAIT_SIGNAL, TEST_PROGRESS_START, TEST_NODE, 0);
    factory_self_test_wait_for_start_signal(startSemaphore, true);
    factory_test_update(TEST_WAIT_SIGNAL, TEST_PROGRESS_PASS, TEST_OK, 0);
}

static esp_err_t run_fan_validity_stage(GlobalState *GLOBAL_STATE, bool fan_skipped)
{
    factory_session_clear_detail(TEST_FAN);
    factory_test_update(TEST_FAN, TEST_PROGRESS_START, TEST_NODE, 0);
    if (fan_skipped) {
        ESP_LOGW(TAG, "Skipping fan test via factory command");
        self_test_set_fan_detail_from_rpm(0, -1);
        factory_test_update(TEST_FAN, TEST_PROGRESS_PASS, TEST_OK, 0);
        return ESP_OK;
    }

    vTaskDelay(2000 / portTICK_PERIOD_MS);

    uint16_t fan_speed = Thermal_get_fan_speed(&GLOBAL_STATE->DEVICE_CONFIG);
    FactoryPtConfig pt_cfg = {0};
    factory_settings_load_pt(&pt_cfg);

    if (fan_speed == 0) {
        self_test_set_fan_detail_from_rpm(fan_speed, 0);
        self_test_fail(GLOBAL_STATE, TEST_FAN, ERR_FAN_RPM_ZERO, 0);
        return ESP_FAIL;
    }

    if (fan_speed <= pt_cfg.fan_min_rpm || fan_speed >= pt_cfg.fan_max_rpm) {
        self_test_set_fan_detail_from_rpm(fan_speed, 0);
        self_test_fail(GLOBAL_STATE, TEST_FAN, ERR_FAN_RPM_RANGE, (double)fan_speed);
        return ESP_FAIL;
    }

    self_test_set_fan_detail_from_rpm(fan_speed, -1);
    factory_test_update(TEST_FAN, TEST_PROGRESS_PASS, TEST_OK, fan_speed);
    return ESP_OK;
}

static esp_err_t run_fan_control_stage(GlobalState *GLOBAL_STATE, bool fan_skipped)
{
    if (fan_skipped) {
        return ESP_OK;
    }

    factory_test_update(TEST_FAN, TEST_PROGRESS_START, TEST_NODE, FACTORY_FAN_CONTROL_LOW_DUTY_DEFAULT);

    factory_fan_control_test_result_t result = {0};
    if (factory_self_test_run_fan_control_test(GLOBAL_STATE,
                                               FACTORY_FAN_CONTROL_LOW_DUTY_DEFAULT,
                                               FACTORY_FAN_CONTROL_HIGH_DUTY_DEFAULT,
                                               FACTORY_FAN_CONTROL_MIN_DELTA_RPM_DEFAULT,
                                               FACTORY_FAN_SAMPLE_INITIAL_SETTLE_MS_DEFAULT,
                                               FACTORY_FAN_SAMPLE_INTERVAL_MS_DEFAULT,
                                               FACTORY_FAN_SAMPLE_COUNT_DEFAULT,
                                               &result) != ESP_OK) {
        self_test_set_fan_control_detail(&result);
        self_test_fail(GLOBAL_STATE, TEST_FAN, ERR_FAN_SPEED_UNCONTROLLABLE, (double)result.delta_rpm);
        return ESP_FAIL;
    }

    self_test_set_fan_control_detail(&result);
    factory_test_update(TEST_FAN, TEST_PROGRESS_PASS, TEST_OK, result.delta_rpm);
    return ESP_OK;
}

static esp_err_t run_fan_curve_stage(GlobalState *GLOBAL_STATE, bool fan_skipped)
{
    if (fan_skipped) {
        return ESP_OK;
    }

    factory_test_update(TEST_FAN, TEST_PROGRESS_START, TEST_NODE, 0);

    uint16_t r_speed = 0;
    factory_fan_calibration_point_t fan_points[FACTORY_FAN_CALIBRATION_POINT_COUNT] = {0};
    size_t fan_point_count = 0;
    int fan_err_index = -1;
    if (factory_self_test_run_fan_sense_detail(GLOBAL_STATE,
                                               &r_speed,
                                               fan_points,
                                               FACTORY_FAN_CALIBRATION_POINT_COUNT,
                                               &fan_point_count,
                                               &fan_err_index) != ESP_OK) {
        self_test_set_fan_detail_from_points(fan_points, fan_point_count, fan_err_index);
        self_test_fail(GLOBAL_STATE, TEST_FAN, ERR_FAN_CURVE_RANGE, (double)r_speed);
        return ESP_FAIL;
    }

    self_test_set_fan_detail_from_points(fan_points, fan_point_count, -1);
    factory_test_update(TEST_FAN, TEST_PROGRESS_PASS, TEST_OK, r_speed);
    return ESP_OK;
}

static void run_sn_stage(void)
{
    self_test_set_stage_detail(TEST_SN, "wait");
    factory_test_update(TEST_SN, TEST_PROGRESS_START, TEST_NODE, 0);
    factory_self_test_wait_for_start_signal(snSemaphore, false);
    self_test_set_stage_detail(TEST_SN, "ok");
    factory_test_update(TEST_SN, TEST_PROGRESS_PASS, TEST_OK, 0);
}

static void run_confirm_stage(void)
{
    factory_session_clear_detail(TEST_CONFIRM);
    factory_test_update(TEST_CONFIRM, TEST_PROGRESS_START, TEST_NODE, 0);
    factory_self_test_wait_for_start_signal(confirmSemaphore, false);
    self_test_set_stage_detail(TEST_CONFIRM, "ok");
    factory_test_update(TEST_CONFIRM, TEST_PROGRESS_PASS, TEST_OK, 0);
}

static esp_err_t run_precheck_stages(GlobalState *GLOBAL_STATE)
{
    factory_test_update(TEST_PERIPHERALS, TEST_PROGRESS_START, TEST_NODE, 0);
    if (test_init_peripherals(GLOBAL_STATE) != ESP_OK) {
        factory_test_update(TEST_PERIPHERALS, TEST_PROGRESS_FAILED, ERR_PERIPHERALS, 0);
    }
    factory_test_update(TEST_PERIPHERALS, TEST_PROGRESS_PASS, TEST_OK, 0);

    factory_test_update(TEST_POWER, TEST_PROGRESS_START, TEST_NODE, 0);
    if (test_voltage_regulator(GLOBAL_STATE) != ESP_OK) {
        self_test_set_power_detail("detect", -1);
        factory_test_update(TEST_POWER, TEST_PROGRESS_FAILED, ERR_POWER_DETECT, 0);
    }

    VCORE_set_voltage(GLOBAL_STATE, 0.0f);
    asic_hold_reset_low();
    Thermal_set_fan_percent(&GLOBAL_STATE->DEVICE_CONFIG, 1.0f);

    if(factory_test_get_code(TEST_PERIPHERALS) != TEST_OK) {
        factory_test_update_item(TEST_PERIPHERALS);
        return ESP_FAIL;
    }
    factory_test_update_item(TEST_PERIPHERALS);

    if(factory_test_get_code(TEST_POWER) != TEST_NODE) {
        factory_test_update_item(TEST_POWER);
        return ESP_FAIL;
    }
    factory_test_update_item(TEST_POWER);

    factory_test_update(TEST_PSRAM, TEST_PROGRESS_START, TEST_NODE, 0);
    if(test_psram(GLOBAL_STATE) != ESP_OK) {
        factory_test_update(TEST_PSRAM, TEST_PROGRESS_FAILED, ERR_PSRAM_RW, 0);
        return ESP_FAIL;
    }
    factory_test_update(TEST_PSRAM, TEST_PROGRESS_PASS, TEST_OK, 0);

    return ESP_OK;
}

static void self_test_fail(GlobalState *GLOBAL_STATE, factory_test_item_t item, int16_t code, double value)
{
    factory_test_update(item, TEST_PROGRESS_FAILED, code, value);
    tests_done(GLOBAL_STATE, false);
}

static void self_test_fail_with_log(GlobalState *GLOBAL_STATE, factory_test_item_t item, int16_t code, double value, const char *log_msg)
{
    factory_test_update(item, TEST_PROGRESS_FAILED, code, value);
    if (log_msg != NULL) {
        ESP_LOGE(TAG, "%s", log_msg);
    }
    tests_done(GLOBAL_STATE, false);
}

static void self_test_fail_with_logf(GlobalState *GLOBAL_STATE, factory_test_item_t item, int16_t code, double value, const char *fmt, ...)
{
    factory_test_update(item, TEST_PROGRESS_FAILED, code, value);
    if (fmt != NULL) {
        va_list args;
        va_start(args, fmt);
        esp_log_writev(ESP_LOG_ERROR, TAG, fmt, args);
        va_end(args);
    }
    tests_done(GLOBAL_STATE, false);
}

static void self_test_abort_with_log(GlobalState *GLOBAL_STATE, const char *log_msg)
{
    if (log_msg != NULL) {
        ESP_LOGE(TAG, "%s", log_msg);
    }
    tests_done(GLOBAL_STATE, false);
}

static void self_test_abort(GlobalState *GLOBAL_STATE)
{
    tests_done(GLOBAL_STATE, false);
}

static void self_test_prepare_pass_ui(GlobalState *GLOBAL_STATE)
{
    factory_test_update_finish_pass();
    factory_self_test_apply_pass_settings(isFactoryTest);
    ESP_LOGI(TAG, "SELF-TEST PASS! -- Press RESET button to restart.");
    GLOBAL_STATE->SELF_TEST_UI_MODULE.result = "SELF-TEST PASS!";
    GLOBAL_STATE->SELF_TEST_UI_MODULE.finished = "Press RESET button to restart.";
}

esp_err_t init_voltage_regulator(GlobalState * GLOBAL_STATE) {
    ESP_RETURN_ON_ERROR(VCORE_init(GLOBAL_STATE), TAG, "VCORE init failed!");

    uint16_t initial_voltage = factory_self_test_get_initial_voltage_mv(GLOBAL_STATE);
    ESP_RETURN_ON_ERROR(VCORE_set_voltage(GLOBAL_STATE, initial_voltage / 1000.0), TAG, "VCORE set voltage failed!");
    
    return ESP_OK;
}

esp_err_t test_vreg_faults(GlobalState * GLOBAL_STATE) {
    return test_vreg_faults_status(GLOBAL_STATE, NULL);
}

static esp_err_t test_vreg_faults_status(GlobalState * GLOBAL_STATE, uint16_t *out_status) {
    //check for faults on the voltage regulator
    ESP_RETURN_ON_ERROR(VCORE_check_fault_status(GLOBAL_STATE, out_status), TAG, "VCORE check fault failed!");

    if (GLOBAL_STATE->SYSTEM_MODULE.power_fault) {
        return ESP_FAIL;
    }
    return ESP_OK;
}

esp_err_t test_voltage_regulator(GlobalState * GLOBAL_STATE) {
    
    //enable the voltage regulator GPIO on HW that supports it
    if (GLOBAL_STATE->DEVICE_CONFIG.asic_enable) {
        gpio_set_direction(GPIO_ASIC_ENABLE, GPIO_MODE_OUTPUT);
        gpio_set_level(GPIO_ASIC_ENABLE, 0);
    }

    if (init_voltage_regulator(GLOBAL_STATE) != ESP_OK) {
        ESP_LOGE(TAG, "VCORE init failed!");
        return ESP_FAIL;
    }

    // VCore regulator testing
    if (GLOBAL_STATE->DEVICE_CONFIG.DS4432U) {
        if (DS4432U_test() != ESP_OK) {
            ESP_LOGE(TAG, "DS4432 test failed!");
            return ESP_FAIL;
        }
    }

    ESP_LOGI(TAG, "Voltage Regulator test success!");
    return ESP_OK;
}

esp_err_t test_init_peripherals(GlobalState * GLOBAL_STATE) {
    
    ESP_RETURN_ON_ERROR(Thermal_init(&GLOBAL_STATE->DEVICE_CONFIG), TAG, "THERMAL init failed");

    ESP_RETURN_ON_ERROR(Thermal_set_fan_percent(&GLOBAL_STATE->DEVICE_CONFIG, 1), TAG, "THERMAL set fan percent failed");

    ESP_LOGI(TAG, "Peripherals init success!");
    return ESP_OK;
}

esp_err_t test_psram(GlobalState * GLOBAL_STATE){
    if(!esp_psram_is_initialized()) {
        ESP_LOGE(TAG, "No PSRAM available on ESP32!");
        return ESP_FAIL;
    }
    return ESP_OK;
}

void give_self_test_start_signal() 
{
    ESP_LOGI(TAG, "extern start signal detected...");
    xSemaphoreGive(startSemaphore);
}

void give_self_test_sn_signal()
{
    ESP_LOGI(TAG, "extern SN signal detected...");
    xSemaphoreGive(snSemaphore);
}

void give_self_test_confirm_signal()
{
    ESP_LOGI(TAG, "extern confirm signal detected...");
    xSemaphoreGive(confirmSemaphore);
}
/**
 * @brief Perform a self-test of the system.
 *
 * This function is intended to be run as a task and will execute a series of 
 * diagnostic tests to ensure the system is functioning correctly.
 *
 * @param pvParameters Pointer to the parameters passed to the task (if any).
 * @return true if the self-test was run, false if it was skipped.
 */
static void self_test_feed_back(void *arg)
{
    if(arg == NULL) {
        ESP_LOGE(TAG, "self_test_feed_back arg is NULL");
        return;
    }
    GlobalState * GLOBAL_STATE = (GlobalState *) arg;
    while(1) {
        vTaskDelay(1000 / portTICK_PERIOD_MS);
        if (GLOBAL_STATE->SELF_TEST_MODULE.is_active) {
            uint16_t fan_speed = 0;
            uint16_t core_voltage = 0;
            float asic_temp = 0;
            float power = 0;

#if !CONFIG_EFUSE_BACKFILL_ONLY
            fan_speed = Thermal_get_fan_speed(&GLOBAL_STATE->DEVICE_CONFIG);
            core_voltage = VCORE_get_voltage_mv(GLOBAL_STATE);
            asic_temp = Thermal_get_chip_temp_sensor(GLOBAL_STATE);
            power = Power_get_power(GLOBAL_STATE);
#endif
            int8_t rssi_value = -128;
            get_wifi_current_rssi(&rssi_value);

            factory_protocol_update_asic_info(asic_temp, fan_speed, core_voltage, power, rssi_value, true);
        }
    }

}


bool self_test(void * pvParameters)
{
    GlobalState * GLOBAL_STATE = (GlobalState *) pvParameters;
    FactoryPtConfig pt_cfg;
    FinalTestConfig final_cfg;
    FinalTestResult final_result;

    memset(&pt_cfg, 0, sizeof(pt_cfg));
    memset(&final_cfg, 0, sizeof(final_cfg));
    memset(&final_result, 0, sizeof(final_result));
    factory_settings_load_pt(&pt_cfg);
    factory_settings_load_final(&final_cfg);
    factory_settings_load_final_result(&final_result);

    // Should we run the self-test?
    if (!should_test()){
        if(isFactoryFinalTest){
            vTaskDelay(1000 / portTICK_PERIOD_MS);
            GLOBAL_STATE->SELF_TEST_MODULE.is_pt = false;
            GLOBAL_STATE->SELF_TEST_MODULE.is_active = true;
            nvs_config_set_bool(NVS_CONFIG_FACTORY_FINAL_TEST, false);

        }else{
            ESP_LOGI(TAG, "Skipping self-test, freq: %.2f, voltage: %d, hashrate: %.2f Gh/s, power: %.2f W", final_cfg.freq_mhz,
                                                                                                      final_cfg.voltage_mv,
                                                                                                      final_result.last_ghs,
                                                                                                      final_result.last_power_w);
        }
        return false;
    }

    if (isFactoryTest) {
        ESP_LOGI(TAG, "Running factory self-test");
    } else {
        ESP_LOGI(TAG, "Running manual self-test");
    }

    GLOBAL_STATE->SELF_TEST_MODULE.is_pt = true;
    GLOBAL_STATE->SELF_TEST_MODULE.is_active = true;

    // Create a binary semaphore
    buttonConfirmSemaphore = xSemaphoreCreateBinary();
    startSemaphore = xSemaphoreCreateBinary();
    snSemaphore = xSemaphoreCreateBinary();
    confirmSemaphore = xSemaphoreCreateBinary();

    gpio_install_isr_service(0);

    if (buttonConfirmSemaphore == NULL || startSemaphore == NULL ||
        snSemaphore == NULL || confirmSemaphore == NULL) {
        ESP_LOGE(TAG, "Failed to create semaphore");
        return true;
    }

    factory_self_test_log_pt_config();


    SYSTEM_init_system(pvParameters);

    usb_serial_jtag_init();
    factory_protocol_init(GLOBAL_STATE);

    xTaskCreate(self_test_feed_back, "self_test_feed_back", 4096, pvParameters, 10, NULL);

    factory_test_update_start();

#if CONFIG_EFUSE_BACKFILL_ONLY
    ESP_LOGW(TAG, "EFUSE_BACKFILL_ONLY enabled, waiting at WAIT_SIGNAL for SN write");
    factory_test_update(TEST_WAIT_SIGNAL, TEST_PROGRESS_START, TEST_NODE, 0);
    return true;
#endif

    if (run_precheck_stages(GLOBAL_STATE) != ESP_OK) {
        self_test_abort(GLOBAL_STATE);
    }

    esp_log_level_set("*", ESP_LOG_NONE);
    //esp_log_level_set(TAG, ESP_LOG_VERBOSE);

    bool screen_skipped = factory_test_should_skip(TEST_SCREEN);
    bool fan_skipped = factory_test_should_skip(TEST_FAN);

    if (run_screen_stage(GLOBAL_STATE, screen_skipped) != ESP_OK) {
        self_test_abort(GLOBAL_STATE);
    }

    run_wait_signal_stage();

    char *wifi_ssid = nvs_config_get_string(NVS_CONFIG_WIFI_SSID);
    if (wifi_ssid != NULL) {
        if (strcmp(wifi_ssid, CONFIG_ESP_WIFI_SSID) != 0) {
            wifi_init(GLOBAL_STATE);
        }
        free(wifi_ssid);
    }
    if (run_fan_validity_stage(GLOBAL_STATE, fan_skipped) != ESP_OK) {
        return true;
    }

    uint16_t initial_voltage = factory_self_test_get_initial_voltage_mv(GLOBAL_STATE);
    ESP_RETURN_ON_ERROR(VCORE_set_voltage(GLOBAL_STATE, initial_voltage / 1000.0), TAG, "VCORE set voltage failed!");

    vTaskDelay(500 / portTICK_PERIOD_MS);


    factory_test_update(TEST_ASIC, TEST_PROGRESS_START, TEST_NODE, 0);
    if (asic_reset() != ESP_OK) {
        self_test_set_asic_detail("reset", -1, -1, -1.0f, -1.0f, -101.0f, -1);
        self_test_fail(GLOBAL_STATE, TEST_ASIC, ERR_ASIC_RESET, 0);
    }

    //test for number of ASICs
    if (SERIAL_init() != ESP_OK) {
        self_test_set_asic_detail("detect", -1, -1, -1.0f, -1.0f, -101.0f, -1);
        self_test_fail_with_log(GLOBAL_STATE, TEST_ASIC, ERR_ASIC_DETECT, 0, "SERIAL init failed!");
    }

    POWER_MANAGEMENT_init_frequency(GLOBAL_STATE);

    GLOBAL_STATE->DEVICE_CONFIG.family.asic.difficulty = DIFFICULTY;

    uint8_t chips_detected = ASIC_init(GLOBAL_STATE);
    uint8_t chips_expected = GLOBAL_STATE->DEVICE_CONFIG.family.asic_count;
    ESP_LOGI(TAG, "%u chips detected, %u expected", chips_detected, chips_expected);

    if (chips_detected != chips_expected) {
        self_test_set_asic_detail("count",
                                  chips_detected,
                                  chips_expected,
                                  -1.0f,
                                  -1.0f,
                                  -101.0f,
                                  -1);
        self_test_fail_with_logf(GLOBAL_STATE,
                                 TEST_ASIC,
                                 ERR_ASIC_COUNT,
                                 (double)chips_detected,
                                 "SELF-TEST FAIL, %d of %d CHIPS DETECTED",
                                 chips_detected,
                                 chips_expected);
    }

    //test for voltage regulator faults
    uint16_t power_status = 0;
    int power_status_detail = -1;
    if (test_vreg_faults_status(GLOBAL_STATE, &power_status) != ESP_OK) {
        if (GLOBAL_STATE->DEVICE_CONFIG.TPS546) {
            power_status_detail = power_status;
        }
        self_test_set_power_detail("vreg", power_status_detail);
        self_test_fail_with_log(GLOBAL_STATE, TEST_POWER, ERR_POWER_REG, 0, "VCORE check fault failed!");
    }
    GLOBAL_STATE->ASIC_initalized = true;

    //setup and test hashrate
    int baud = ASIC_set_max_baud(GLOBAL_STATE);
    vTaskDelay(10 / portTICK_PERIOD_MS);

    if (SERIAL_set_baud(baud) != ESP_OK) {
        self_test_set_asic_detail("uart",
                                  chips_detected,
                                  chips_expected,
                                  -1.0f,
                                  -1.0f,
                                  -101.0f,
                                  baud);
        self_test_fail_with_log(GLOBAL_STATE, TEST_ASIC, ERR_ASIC_UART, 0, "SERIAL set baud failed!");
    }

    if (factory_self_test_alloc_asic_buffers(GLOBAL_STATE, 128) != ESP_OK) {
        self_test_set_asic_detail("buf",
                                  chips_detected,
                                  chips_expected,
                                  -1.0f,
                                  -1.0f,
                                  -101.0f,
                                  baud);
        self_test_fail_with_log(GLOBAL_STATE, TEST_ASIC, ERR_ASIC_PROCESS_RESULT, 0, "ASIC test buffer allocation failed!");
    }

    vTaskDelay(1000 / portTICK_PERIOD_MS);

    bm_job job = {0};
    factory_self_test_prepare_asic_job(&job);

    ESP_LOGI(TAG, "Sending work");

    //(*GLOBAL_STATE->ASIC_functions.send_work_fn)(GLOBAL_STATE, &job);
    ASIC_send_work(GLOBAL_STATE, &job);
    float hashrate = factory_self_test_measure_hashrate_ghs(GLOBAL_STATE, &job, 5000, DIFFICULTY);

    vTaskDelay(10 / portTICK_PERIOD_MS);

    float expected_hashrate_mhs = factory_self_test_expected_hashrate_ghs(GLOBAL_STATE);

    ESP_LOGI(TAG, "Hashrate: %.2f Gh/s, Expected: %.2f Gh/s", hashrate, expected_hashrate_mhs);

    if(hashrate <= 0.0f) {
        self_test_set_asic_detail("process",
                                  chips_detected,
                                  chips_expected,
                                  hashrate,
                                  expected_hashrate_mhs,
                                  -101.0f,
                                  baud);
        self_test_fail(GLOBAL_STATE, TEST_ASIC, ERR_ASIC_PROCESS_RESULT, 0);
    }else if (hashrate < expected_hashrate_mhs) {
        self_test_set_asic_detail("hr",
                                  chips_detected,
                                  chips_expected,
                                  hashrate,
                                  expected_hashrate_mhs,
                                  -101.0f,
                                  baud);
        self_test_fail(GLOBAL_STATE, TEST_ASIC, ERR_ASIC_HASHRATE, (double)(hashrate));
    }

    factory_self_test_free_asic_buffers(GLOBAL_STATE);


    float asic_temp = Thermal_get_chip_temp(GLOBAL_STATE);
    ESP_LOGI(TAG, "ASIC Temp: %.2f C", asic_temp);

    // detect open circiut / no result
    if(asic_temp == -1.0 || asic_temp == 127.0){
        self_test_set_asic_detail("temp",
                                  chips_detected,
                                  chips_expected,
                                  hashrate,
                                  expected_hashrate_mhs,
                                  asic_temp,
                                  baud);
        self_test_fail(GLOBAL_STATE, TEST_ASIC, ERR_ASIC_TEMP, (double)(asic_temp));
    }
    self_test_set_asic_detail("ok",
                              chips_detected,
                              chips_expected,
                              hashrate,
                              expected_hashrate_mhs,
                              asic_temp,
                              baud);
    factory_test_update(TEST_ASIC, TEST_PROGRESS_PASS, TEST_OK, (double)(hashrate));

    if (factory_self_test_run_core_voltage(GLOBAL_STATE) != ESP_OK) {
        self_test_set_power_detail("volt", power_status_detail);
        self_test_fail(GLOBAL_STATE, TEST_POWER, ERR_POWER_VOLT, (double)VCORE_get_voltage_mv(GLOBAL_STATE));
    }

    float r_power = 0.0f;
    if (factory_self_test_run_power_consumption(GLOBAL_STATE, &r_power) != ESP_OK) {
        self_test_set_power_detail("watt", power_status_detail);
        self_test_fail(GLOBAL_STATE, TEST_POWER, ERR_POWER_WATT, (double)r_power);
    }
    self_test_set_power_detail("ok", power_status_detail);
    factory_test_update(TEST_POWER, TEST_PROGRESS_PASS, TEST_OK, (double)Power_get_power(GLOBAL_STATE));

    VCORE_set_voltage(GLOBAL_STATE, 0.0f);
    asic_hold_reset_low();

    if (run_fan_control_stage(GLOBAL_STATE, fan_skipped) != ESP_OK) {
        return true;
    }
    if (!fan_skipped) {
        vTaskDelay(3000 / portTICK_PERIOD_MS);
    }

    if (run_fan_curve_stage(GLOBAL_STATE, fan_skipped) != ESP_OK) {
        return true;
    }

    Thermal_set_fan_percent(&GLOBAL_STATE->DEVICE_CONFIG, 1);

    ESP_LOGI(TAG, "Waiting for presses to components...");
    if (run_input_stage(GLOBAL_STATE, screen_skipped) != ESP_OK) {
        self_test_abort_with_log(GLOBAL_STATE, "Input test failed!");
    }

    ESP_LOGI(TAG, "Waiting for presses to continue...");
    factory_self_test_wait_for_press_continue(buttonConfirmSemaphore);

    factory_test_update(TEST_INPUT, TEST_PROGRESS_PASS, TEST_OK, 0);

    run_sn_stage();
    run_confirm_stage();

    tests_done(GLOBAL_STATE, true);

    return true;
}

static void tests_done(GlobalState * GLOBAL_STATE, bool isTestPassed) 
{
    VCORE_set_voltage(GLOBAL_STATE, 0.0f);

    if (isTestPassed) {
        self_test_prepare_pass_ui(GLOBAL_STATE);
    } else {
        factory_test_update_finish_failed();
        factory_self_test_prepare_fail_ui(GLOBAL_STATE, isFactoryTest);
        factory_self_test_wait_for_failure_restart(buttonConfirmSemaphore);
    }
    GLOBAL_STATE->SELF_TEST_MODULE.is_finished = true;
}
