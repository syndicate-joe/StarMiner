#ifndef POWER_MANAGEMENT_TASK_H_
#define POWER_MANAGEMENT_TASK_H_

#include <stdbool.h>
#include <stdint.h>

#define STARTUP_AMBIENT_SAMPLE_COUNT 12

typedef struct
{
    bool disabled;
    bool power_task_failed;
    float fan_perc;
    uint16_t fan_rpm;
    uint16_t fan2_rpm;
    float chip_temp_avg;
    float chip_temp2_avg;
    float ambi_temp; // Local sensor temperature in Celsius; NAN when unavailable.
    float ambi_temp_init;
    float startup_ambient_samples[STARTUP_AMBIENT_SAMPLE_COUNT];
    uint8_t startup_ambient_sample_count;
    uint8_t startup_ambient_attempts_remaining;
    int startup_cooling_state; // 0=idle, 1=cooling, 2=captured, 3=hardware failure, 4=temperature condition failed.
    int64_t startup_cooling_started_us;
    uint16_t startup_cooling_duration_s;
    bool startup_cooling_temp_required;
    float startup_cooling_temp_c;
    bool startup_cooling_offline;
    bool startup_cooling_startup_done;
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

// Screening supplies ramp samples. Hold PWM until a valid sample exceeds the pre-change temperature.
void POWER_MANAGEMENT_set_tuning_fan_recovery(bool active, float start_temperature);
void POWER_MANAGEMENT_publish_tuning_temperature(float temperature);

bool POWER_MANAGEMENT_should_sleep_now(void);

#endif
