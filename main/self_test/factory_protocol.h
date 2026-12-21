/*************************************************************************
	> File Name: factory_protocol.h
	> Author: vincent
	> Mail: vincent@vincent.mail 
	> Created Time: Fri Jan 23 11:10:26 2026
 ************************************************************************/
#ifndef FACTORY_PROTOCOL_H_
#define FACTORY_PROTOCOL_H_

#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

#define FACTORY_CMD_MAX_LEN   64
#define FACTORY_ITEM_MAX_LEN  32
#define FACTORY_TEST_MAX      16

/* ================= 测试项 ================= */

typedef enum {
    TEST_WAIT_SIGNAL = 0,
    TEST_PSRAM,
    TEST_SCREEN,
    TEST_PERIPHERALS,
    TEST_POWER,
    TEST_ASIC,
    TEST_FAN,
    TEST_INPUT,
    TEST_SN,
    TEST_CONFIRM,
    TEST_ALL,
    TEST_ITEM_MAX
} factory_test_item_t;

typedef enum {
    TEST_PROGRESS_NONE = 0,
    TEST_PROGRESS_START,
    TEST_PROGRESS_PASS,
    TEST_PROGRESS_FAILED
} factory_test_progress_t;

typedef enum {
    TEST_NODE = 0,
    TEST_OK = 0,

    ERR_PSRAM_RW = 100,

    ERR_SCREEN_COMM = 200,
    ERR_SCREEN_PIXEL = 201,

    ERR_PERIPHERALS = 300,

    ERR_POWER_DETECT = 400,
    ERR_POWER_REG = 401,
    ERR_POWER_VOLT = 402,
    ERR_POWER_WATT = 403,

    ERR_ASIC_RESET = 500,
    ERR_ASIC_DETECT = 501,
    ERR_ASIC_COUNT = 502,
    ERR_ASIC_UART = 503,
    ERR_ASIC_TEMP = 504,
    ERR_ASIC_HASHRATE = 505,
    ERR_ASIC_PROCESS_RESULT = 506,
    ERR_ASIC_TEMP_HIGH = 507,
    ERR_ASIC_LEAKAGE = 508,

    ERR_FAN_RPM_ZERO = 600,
    ERR_FAN_RPM_RANGE = 601,
    ERR_FAN_CURVE_RANGE = 602,
    ERR_FAN_SPEED_UNCONTROLLABLE = 603,

    ERR_INPUT = 700,

    ERR_SN_EMPTY = 800

} factory_test_errcode_t;

/* ================= 单项测试结果 ================= */

typedef struct {
    factory_test_item_t item;
    factory_test_progress_t progress;
    int16_t code;
    double value;
} factory_test_result_t;

/* ================= 协议接口 ================= */

void factory_protocol_init(void *pvParameters);
void factory_protocol_disable_logs(void);
void factory_protocol_enable_logs(void);
bool factory_protocol_gate_open(void);
bool factory_protocol_tests_passed(void);

/* 测试项管理 */
void factory_test_update(factory_test_item_t item, factory_test_progress_t progress, int16_t code, double value);
void factory_send_status(uint32_t tick);
void factory_send_auto_report(uint32_t tick, uint16_t id, uint16_t num,
                              factory_test_item_t item,
                              factory_test_progress_t progress,
                              int16_t code);

/* 协议执行入口 */
void factory_protocol_handle_json(const char *json_str);

/* 工具函数 */
const char *factory_test_item_to_str(factory_test_item_t item);
const char *factory_progress_to_str(factory_test_progress_t p);
void factory_test_update_item(factory_test_item_t item);
factory_test_progress_t factory_test_get_progress(factory_test_item_t item);
int16_t factory_test_get_code(factory_test_item_t item);
int16_t factory_test_get_cur_code();
void factory_protocol_update_asic_info(float temp_c, uint16_t fan_speed, uint16_t core_voltage_mv, float power, int8_t rssi, bool send_now);

void factory_test_update_start();
void factory_test_update_finish_pass();
void factory_test_update_finish_failed();
char *factory_protocol_get_cur_test_item_str(void);
bool factory_test_should_skip(factory_test_item_t item);
void factory_test_set_skip_items(const char *skip_items_csv);

#ifdef __cplusplus
}
#endif
#endif
