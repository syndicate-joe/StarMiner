#include <stdio.h>
#include <string.h>

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include "factory/factory_session.h"

typedef struct {
    char screen_msg[128];
    factory_test_result_t test_results[TEST_ITEM_MAX];
    char detail_json[TEST_ITEM_MAX][FACTORY_TEST_DETAIL_JSON_LEN];
    uint16_t report_seq;
    FactoryTelemetry telemetry;
    FactoryFanCalibrationResult fan_calibration_result;
    factory_test_item_t current_test_item;
    SemaphoreHandle_t lock;
    GlobalState *global_state;
} FactorySession;

static FactorySession s_factory_session;
static bool s_factory_session_initialized = false;

static bool factory_session_lock(void)
{
    return s_factory_session.lock != NULL && xSemaphoreTake(s_factory_session.lock, portMAX_DELAY) == pdTRUE;
}

static void factory_session_unlock(void)
{
    if (s_factory_session.lock != NULL) {
        xSemaphoreGive(s_factory_session.lock);
    }
}

esp_err_t factory_session_init(GlobalState *global_state)
{
    SemaphoreHandle_t lock = s_factory_session.lock;

    if (lock == NULL) {
        lock = xSemaphoreCreateMutex();
        if (lock == NULL) {
            return ESP_ERR_NO_MEM;
        }
    }

    memset(&s_factory_session, 0, sizeof(FactorySession));
    s_factory_session.lock = lock;
    s_factory_session.global_state = global_state;
    s_factory_session_initialized = true;
    for (int i = 0; i < TEST_ITEM_MAX; i++) {
        s_factory_session.test_results[i].item = (factory_test_item_t)i;
        s_factory_session.test_results[i].progress = TEST_PROGRESS_NONE;
        s_factory_session.test_results[i].code = 0;
        s_factory_session.test_results[i].value = 0;
    }

    return ESP_OK;
}

GlobalState *factory_session_get_global_state(void)
{
    return s_factory_session_initialized ? s_factory_session.global_state : NULL;
}

factory_test_result_t *factory_session_results(void)
{
    return s_factory_session_initialized ? s_factory_session.test_results : NULL;
}

factory_test_result_t *factory_session_result(factory_test_item_t item)
{
    if (!s_factory_session_initialized || item >= TEST_ITEM_MAX) {
        return NULL;
    }

    return &s_factory_session.test_results[item];
}

bool factory_session_get_result(factory_test_item_t item, factory_test_result_t *out_result)
{
    if (!s_factory_session_initialized || item >= TEST_ITEM_MAX || out_result == NULL || !factory_session_lock()) {
        return false;
    }

    *out_result = s_factory_session.test_results[item];
    factory_session_unlock();
    return true;
}

bool factory_session_set_result(factory_test_item_t item, factory_test_progress_t progress, int16_t code, double value)
{
    if (!s_factory_session_initialized || item >= TEST_ITEM_MAX || !factory_session_lock()) {
        return false;
    }

    s_factory_session.test_results[item].progress = progress;
    s_factory_session.test_results[item].code = code;
    s_factory_session.test_results[item].value = value;
    s_factory_session.current_test_item = item;
    factory_session_unlock();
    return true;
}

void factory_session_set_detail(factory_test_item_t item, const char *json)
{
    if (!s_factory_session_initialized || item >= TEST_ITEM_MAX || !factory_session_lock()) {
        return;
    }

    memset(s_factory_session.detail_json[item], 0, sizeof(s_factory_session.detail_json[item]));
    if (json != NULL) {
        snprintf(s_factory_session.detail_json[item], sizeof(s_factory_session.detail_json[item]), "%s", json);
    }
    factory_session_unlock();
}

bool factory_session_copy_detail(factory_test_item_t item, char *out, size_t out_size)
{
    bool copied = false;

    if (out == NULL || out_size == 0) {
        return false;
    }
    out[0] = '\0';

    if (!s_factory_session_initialized || item >= TEST_ITEM_MAX || !factory_session_lock()) {
        return false;
    }

    if (s_factory_session.detail_json[item][0] != '\0') {
        snprintf(out, out_size, "%s", s_factory_session.detail_json[item]);
        copied = true;
    }

    factory_session_unlock();
    return copied;
}

void factory_session_clear_detail(factory_test_item_t item)
{
    factory_session_set_detail(item, NULL);
}

factory_test_item_t factory_session_get_current_item(void)
{
    factory_test_item_t item = TEST_WAIT_SIGNAL;

    if (!s_factory_session_initialized || !factory_session_lock()) {
        return item;
    }

    item = s_factory_session.current_test_item;
    factory_session_unlock();
    return item;
}

void factory_session_set_current_item(factory_test_item_t item)
{
    if (!s_factory_session_initialized || item >= TEST_ITEM_MAX || !factory_session_lock()) {
        return;
    }

    s_factory_session.current_test_item = item;
    factory_session_unlock();
}

bool factory_session_get_current_result(factory_test_item_t *out_item, factory_test_result_t *out_result)
{
    factory_test_item_t item;

    if (!s_factory_session_initialized || out_result == NULL || !factory_session_lock()) {
        return false;
    }

    item = s_factory_session.current_test_item;
    if (item >= TEST_ITEM_MAX) {
        factory_session_unlock();
        return false;
    }
    if (out_item != NULL) {
        *out_item = item;
    }
    *out_result = s_factory_session.test_results[item];
    factory_session_unlock();
    return true;
}

uint16_t factory_session_get_report_seq(bool auto_increment)
{
    uint16_t report_seq = 0;

    if (!s_factory_session_initialized || !factory_session_lock()) {
        return 0;
    }

    report_seq = s_factory_session.report_seq;
    if (auto_increment) {
        s_factory_session.report_seq++;
    }
    factory_session_unlock();

    return report_seq;
}

void factory_session_set_screen_message(const char *message)
{
    if (!s_factory_session_initialized || s_factory_session.global_state == NULL || !factory_session_lock()) {
        return;
    }

    memset(s_factory_session.screen_msg, 0, sizeof(s_factory_session.screen_msg));
    if (message != NULL) {
        snprintf(s_factory_session.screen_msg, sizeof(s_factory_session.screen_msg), "%s", message);
    }

    s_factory_session.global_state->SELF_TEST_UI_MODULE.message = s_factory_session.screen_msg;
    factory_session_unlock();
}

const char *factory_session_screen_message_buffer(void)
{
    return s_factory_session_initialized ? s_factory_session.screen_msg : NULL;
}

FactoryTelemetry factory_session_get_telemetry(void)
{
    FactoryTelemetry telemetry;

    memset(&telemetry, 0, sizeof(telemetry));
    if (s_factory_session_initialized && factory_session_lock()) {
        telemetry = s_factory_session.telemetry;
        factory_session_unlock();
    }

    return telemetry;
}

void factory_session_set_telemetry(float temp_c, uint16_t fan_speed, uint16_t core_voltage_mv, float power, int8_t rssi)
{
    if (!s_factory_session_initialized || !factory_session_lock()) {
        return;
    }

    s_factory_session.telemetry.asic_temp_c = temp_c;
    s_factory_session.telemetry.fan_speed_rpm = fan_speed;
    s_factory_session.telemetry.core_voltage_mv = core_voltage_mv;
    s_factory_session.telemetry.core_power_w = power;
    s_factory_session.telemetry.rssi = rssi;
    factory_session_unlock();
}

void factory_session_reset_fan_calibration_result(uint32_t initial_settle_delay_ms,
                                                  uint32_t settle_delay_ms,
                                                  uint32_t sample_interval_ms,
                                                  uint32_t sample_count,
                                                  size_t total_points)
{
    if (!s_factory_session_initialized || !factory_session_lock()) {
        return;
    }

    memset(&s_factory_session.fan_calibration_result, 0, sizeof(s_factory_session.fan_calibration_result));
    s_factory_session.fan_calibration_result.has_result = true;
    s_factory_session.fan_calibration_result.initial_settle_delay_ms = initial_settle_delay_ms;
    s_factory_session.fan_calibration_result.settle_delay_ms = settle_delay_ms;
    s_factory_session.fan_calibration_result.sample_interval_ms = sample_interval_ms;
    s_factory_session.fan_calibration_result.sample_count = sample_count;
    s_factory_session.fan_calibration_result.total_points = total_points;
    s_factory_session.fan_calibration_result.state = FACTORY_FAN_CAL_RESULT_RUNNING;

    factory_session_unlock();
}

void factory_session_update_fan_calibration_point(size_t index,
                                                  size_t total_points,
                                                  const factory_fan_calibration_point_t *point)
{
    if (!s_factory_session_initialized || point == NULL || !factory_session_lock()) {
        return;
    }

    if (index < FACTORY_FAN_CALIBRATION_POINT_COUNT) {
        s_factory_session.fan_calibration_result.points[index] = *point;
    }
    s_factory_session.fan_calibration_result.has_result = true;
    s_factory_session.fan_calibration_result.total_points = total_points;
    s_factory_session.fan_calibration_result.completed_points = index + 1;
    s_factory_session.fan_calibration_result.state = FACTORY_FAN_CAL_RESULT_RUNNING;

    factory_session_unlock();
}

void factory_session_finish_fan_calibration_result(bool success, int32_t code, bool all_points_valid)
{
    if (!s_factory_session_initialized || !factory_session_lock()) {
        return;
    }

    s_factory_session.fan_calibration_result.has_result = true;
    s_factory_session.fan_calibration_result.code = code;
    s_factory_session.fan_calibration_result.all_points_valid = all_points_valid;
    s_factory_session.fan_calibration_result.state = success ? FACTORY_FAN_CAL_RESULT_PASS : FACTORY_FAN_CAL_RESULT_FAILED;

    factory_session_unlock();
}

void factory_session_abort_fan_calibration_result(int32_t code)
{
    if (!s_factory_session_initialized || !factory_session_lock()) {
        return;
    }

    memset(&s_factory_session.fan_calibration_result, 0, sizeof(s_factory_session.fan_calibration_result));
    s_factory_session.fan_calibration_result.code = code;
    s_factory_session.fan_calibration_result.state = FACTORY_FAN_CAL_RESULT_IDLE;

    factory_session_unlock();
}

bool factory_session_get_fan_calibration_result(FactoryFanCalibrationResult *out_result)
{
    if (!s_factory_session_initialized || out_result == NULL || !factory_session_lock()) {
        return false;
    }

    *out_result = s_factory_session.fan_calibration_result;
    factory_session_unlock();
    return out_result->has_result;
}
