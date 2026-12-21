#ifndef POWER_MANAGEMENT_TASK_H_
#define POWER_MANAGEMENT_TASK_H_

#include <stdbool.h>

typedef struct
{
    bool disabled;
    float fan_perc;
    uint16_t fan_rpm;
    uint16_t fan2_rpm;
    float chip_temp_avg;
    float chip_temp2_avg;
    float vr_temp;
    float voltage;
    int16_t core_voltage_mv;
    float frequency_value;
    float expected_hashrate;
    float power;
    float current;
    float target_temp;
    uint16_t min_duty;
    bool auto_ctrl;
} PowerManagementModule;

void POWER_MANAGEMENT_init_frequency(void * pvParameters);

void POWER_MANAGEMENT_task(void * pvParameters);

void POWER_MANAGEMENT_trigger_schedule_check(void * pvParameters);

bool POWER_MANAGEMENT_should_sleep_now(void);

#endif
