#include "startup_cooling.h"
#include <string.h>
#include <time.h>
#include <ctype.h>
#include <strings.h>
#include "INA260.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "global_state.h"
#include "math.h"
#include "mining.h"
#include "nvs_config.h"
#include "serial.h"
#include "TPS546.h"
#include "vcore.h"
#include "voltage_tuning.h"
#include "voltage_tuning_config.h"
#include "thermal.h"
#include "PID.h"
#include "power.h"
#include "asic.h"
#include "bm1370.h"
#include "utils.h"
#include "asic_init.h"
#include "asic_reset.h"
#include "driver/uart.h"
#include "stratum_task.h"
#include "work_queue.h"
#include "system.h"
#include "factory/factory_settings.h"
#include "usb_serial_jtag/usb_serial_jtag.h"

#define EPSILON 0.0001f
#define POLL_RATE 1800
#define MAX_TEMP 90.0
#define THROTTLE_TEMP 75.0
#define SAFE_TEMP 45.0
#define THROTTLE_TEMP_RANGE (MAX_TEMP - THROTTLE_TEMP)

#define VOLTAGE_START_THROTTLE 4900
#define VOLTAGE_MIN_THROTTLE 3500
#define VOLTAGE_RANGE (VOLTAGE_START_THROTTLE - VOLTAGE_MIN_THROTTLE)

#define TPS546_THROTTLE_TEMP 105.0
#define TPS546_MAX_TEMP 145.0

#define ASIC_REDUCTION 100.0
#define SCHEDULE_TIME_JUMP_GUARD_SECONDS 120

static const char * TAG = "power_management";
static TaskHandle_t s_power_management_task_handle = NULL;
static volatile bool s_schedule_check_requested = false;
static portMUX_TYPE s_tuning_fan_mux = portMUX_INITIALIZER_UNLOCKED;
static bool s_tuning_fan_active;
static float s_tuning_fan_start_temperature = NAN;
static float s_tuning_fan_temperature = NAN;

void POWER_MANAGEMENT_set_tuning_fan_recovery(bool active, float start_temperature)
{
    portENTER_CRITICAL(&s_tuning_fan_mux);
    bool ended = s_tuning_fan_active && !active;
    s_tuning_fan_active = active;
    s_tuning_fan_start_temperature = start_temperature;
    s_tuning_fan_temperature = NAN;
    portEXIT_CRITICAL(&s_tuning_fan_mux);
    if (ended && s_power_management_task_handle) xTaskNotifyGive(s_power_management_task_handle);
}

void POWER_MANAGEMENT_publish_tuning_temperature(float temperature)
{
    if (!isfinite(temperature) || temperature < 0.0f || temperature > THROTTLE_TEMP) return;
    bool resumed = false;
    portENTER_CRITICAL(&s_tuning_fan_mux);
    if (s_tuning_fan_active) {
        const bool tracking = isfinite(s_tuning_fan_temperature);
        resumed = !tracking && isfinite(s_tuning_fan_start_temperature) &&
            temperature > s_tuning_fan_start_temperature;
        if (tracking || resumed) s_tuning_fan_temperature = temperature;
    }
    portEXIT_CRITICAL(&s_tuning_fan_mux);
    if (resumed) {
        ESP_LOGI(TAG, "Tuning fan hold ended during ramp: ASIC %.2f C", temperature);
        if (s_power_management_task_handle) xTaskNotifyGive(s_power_management_task_handle);
    }
}

static bool tuning_fan_temperature(float *temperature)
{
    portENTER_CRITICAL(&s_tuning_fan_mux);
    bool active = s_tuning_fan_active;
    if (active) *temperature = s_tuning_fan_temperature;
    portEXIT_CRITICAL(&s_tuning_fan_mux);
    return active;
}

static bool refresh_asic_temperatures(GlobalState *state)
{
    PowerManagementModule *pm = &state->POWER_MANAGEMENT_MODULE;
    // The recovery owner publishes filtered ramp samples. Do not race its
    // sensor reads; return only overheat observed by this runtime sample.
    if (!ASIC_io_allowed() || !VCORE_control_try_lock()) return false;
    bool overheat = false;
    if (ASIC_io_allowed()) {
        pm->chip_temp_avg = Thermal_get_chip_temp(state);
        pm->chip_temp2_avg = Thermal_get_chip_temp2(state);
        overheat = pm->chip_temp_avg > THROTTLE_TEMP || pm->chip_temp2_avg > THROTTLE_TEMP;
    }
    VCORE_control_unlock();
    return overheat;
}

static uint16_t recovery_voltage_mv(const GlobalState *state, uint16_t previous_mv)
{
    uint16_t reduced = previous_mv > ASIC_REDUCTION ? previous_mv - ASIC_REDUCTION : 1000;
    if (state->DEVICE_CONFIG.TPS546) {
        unsigned domains = state->DEVICE_CONFIG.family.voltage_domains;
        float minimum = ceilf(TPS546_get_vout_min() * 1000.0f / (domains ? domains : 1));
        if (reduced < minimum) reduced = (uint16_t)minimum;
    }
    return reduced;
}

double pid_input = 0.0;
double pid_output = 0.0;
double pid_setPoint;
double pid_p = 15.0;        
double pid_i = 0.2;
double pid_d = 3.0;
double pid_d_startup = 20.0;  // Higher D value for startup

bool pid_startup_phase = true;
int pid_startup_counter = 0;

// Hold and Ramp startup D-term
#define PID_STARTUP_HOLD_DURATION 3  // Number of cycles to HOLD pid_d_startup
#define PID_STARTUP_RAMP_DURATION 17 // Number of cycles to RAMP DOWN D (Total startup duration PID_STARTUP_HOLD_DURATION + PID_STARTUP_RAMP_DURATION)

PIDController pid;
#define SCHEDULE_SLOT_COUNT 6

typedef struct {
    uint16_t on_hour;
    uint16_t on_min;
    uint16_t on_sec;
    uint16_t off_hour;
    uint16_t off_min;
    uint16_t off_sec;
} scheduled_window_t;

typedef struct {
    NvsConfigKey on_hour;
    NvsConfigKey on_min;
    NvsConfigKey on_sec;
    NvsConfigKey off_hour;
    NvsConfigKey off_min;
    NvsConfigKey off_sec;
} scheduled_slot_keys_t;

static const scheduled_slot_keys_t s_sched_keys[SCHEDULE_SLOT_COUNT] = {
    {NVS_CONFIG_COMMON_SCHEDULED_ON_HOUR,  NVS_CONFIG_COMMON_SCHEDULED_ON_MIN,  NVS_CONFIG_COMMON_SCHEDULED_ON_SEC,
     NVS_CONFIG_COMMON_SCHEDULED_OFF_HOUR, NVS_CONFIG_COMMON_SCHEDULED_OFF_MIN, NVS_CONFIG_COMMON_SCHEDULED_OFF_SEC},
    {NVS_CONFIG_COMMON_SCHEDULED1_ON_HOUR,  NVS_CONFIG_COMMON_SCHEDULED1_ON_MIN,  NVS_CONFIG_COMMON_SCHEDULED1_ON_SEC,
     NVS_CONFIG_COMMON_SCHEDULED1_OFF_HOUR, NVS_CONFIG_COMMON_SCHEDULED1_OFF_MIN, NVS_CONFIG_COMMON_SCHEDULED1_OFF_SEC},
    {NVS_CONFIG_COMMON_SCHEDULED2_ON_HOUR,  NVS_CONFIG_COMMON_SCHEDULED2_ON_MIN,  NVS_CONFIG_COMMON_SCHEDULED2_ON_SEC,
     NVS_CONFIG_COMMON_SCHEDULED2_OFF_HOUR, NVS_CONFIG_COMMON_SCHEDULED2_OFF_MIN, NVS_CONFIG_COMMON_SCHEDULED2_OFF_SEC},
    {NVS_CONFIG_COMMON_SCHEDULED3_ON_HOUR,  NVS_CONFIG_COMMON_SCHEDULED3_ON_MIN,  NVS_CONFIG_COMMON_SCHEDULED3_ON_SEC,
     NVS_CONFIG_COMMON_SCHEDULED3_OFF_HOUR, NVS_CONFIG_COMMON_SCHEDULED3_OFF_MIN, NVS_CONFIG_COMMON_SCHEDULED3_OFF_SEC},
    {NVS_CONFIG_COMMON_SCHEDULED4_ON_HOUR,  NVS_CONFIG_COMMON_SCHEDULED4_ON_MIN,  NVS_CONFIG_COMMON_SCHEDULED4_ON_SEC,
     NVS_CONFIG_COMMON_SCHEDULED4_OFF_HOUR, NVS_CONFIG_COMMON_SCHEDULED4_OFF_MIN, NVS_CONFIG_COMMON_SCHEDULED4_OFF_SEC},
    {NVS_CONFIG_COMMON_SCHEDULED5_ON_HOUR,  NVS_CONFIG_COMMON_SCHEDULED5_ON_MIN,  NVS_CONFIG_COMMON_SCHEDULED5_ON_SEC,
     NVS_CONFIG_COMMON_SCHEDULED5_OFF_HOUR, NVS_CONFIG_COMMON_SCHEDULED5_OFF_MIN, NVS_CONFIG_COMMON_SCHEDULED5_OFF_SEC},
};

static bool has_any_scheduled_config(void)
{
    for (int i = 0; i < SCHEDULE_SLOT_COUNT; ++i) {
        if (nvs_config_get_u16(s_sched_keys[i].on_hour) != 0 ||
            nvs_config_get_u16(s_sched_keys[i].on_min) != 0 ||
            nvs_config_get_u16(s_sched_keys[i].on_sec) != 0 ||
            nvs_config_get_u16(s_sched_keys[i].off_hour) != 0 ||
            nvs_config_get_u16(s_sched_keys[i].off_min) != 0 ||
            nvs_config_get_u16(s_sched_keys[i].off_sec) != 0) {
            return true;
        }
    }
    return false;
}

static bool is_scheduled_work_mode_enabled(void)
{
    return nvs_config_get_u16(NVS_CONFIG_COMMON_WORK_MODE) == 1 && has_any_scheduled_config();
}

void POWER_MANAGEMENT_get_active_settings(const GlobalState *GLOBAL_STATE, float *frequency_out, uint16_t *voltage_out)
{
    const VoltageTuningConfig config = voltage_tuning_config_active(GLOBAL_STATE);
    float frequency = config.frequency;
    uint16_t voltage = config.target;
    if (GLOBAL_STATE->SELF_TEST_MODULE.is_active && GLOBAL_STATE->SELF_TEST_MODULE.is_pt) {
        const VoltageTuningConfig normal = voltage_tuning_config_get(VT_CONFIG_NORMAL);
        FactoryPtConfig pt_cfg = {0};
        factory_settings_load_pt(&pt_cfg);
        frequency = pt_cfg.freq_mhz > 0.0f ? pt_cfg.freq_mhz : normal.frequency;
        voltage = pt_cfg.voltage_mv > 0 ? pt_cfg.voltage_mv : normal.fixed_voltage;
    }
    if (frequency_out) *frequency_out = frequency;
    if (voltage_out) *voltage_out = voltage;
}

static void read_scheduled_window(int index, scheduled_window_t *window)
{
    if (!window) {
        return;
    }

    if (index < 0 || index >= SCHEDULE_SLOT_COUNT) {
        memset(window, 0, sizeof(*window));
        return;
    }
    window->on_hour = nvs_config_get_u16(s_sched_keys[index].on_hour);
    window->on_min  = nvs_config_get_u16(s_sched_keys[index].on_min);
    window->on_sec  = nvs_config_get_u16(s_sched_keys[index].on_sec);
    window->off_hour = nvs_config_get_u16(s_sched_keys[index].off_hour);
    window->off_min  = nvs_config_get_u16(s_sched_keys[index].off_min);
    window->off_sec  = nvs_config_get_u16(s_sched_keys[index].off_sec);
}

static bool scheduled_window_valid(const scheduled_window_t *window)
{
    if (!window) {
        return false;
    }
    if (window->on_hour >= 24 || window->off_hour >= 24 ||
        window->on_min >= 60 || window->off_min >= 60 ||
        window->on_sec >= 60 || window->off_sec >= 60) {
        return false;
    }
    int on_sod = window->on_hour * 3600 + window->on_min * 60 + window->on_sec;
    int off_sod = window->off_hour * 3600 + window->off_min * 60 + window->off_sec;
    return on_sod != off_sod;
}

static bool second_crossed(int previous_sod, int now_sod, int target_sod)
{
    if (previous_sod < 0 || now_sod < 0 || target_sod < 0) {
        return false;
    }
    if (previous_sod == now_sod) {
        return false;
    }
    if (previous_sod < now_sod) {
        return (target_sod > previous_sod && target_sod <= now_sod);
    }
    return (target_sod > previous_sod || target_sod <= now_sod);
}

static bool schedule_time_discontinuous(int previous_sod, int now_sod)
{
    if (previous_sod < 0 || now_sod < 0) {
        return true;
    }

    int diff = now_sod - previous_sod;
    if (diff < 0) {
        diff = -diff;
    }

    return diff > SCHEDULE_TIME_JUMP_GUARD_SECONDS;
}

static bool parse_timezone_offset_seconds(const char *tz, int *offset_seconds)
{
    if (!offset_seconds) {
        return false;
    }
    *offset_seconds = 0;
    if (!tz || !*tz) {
        return true;
    }

    if (strcasecmp(tz, "Asia/Shanghai") == 0 ||
        strcasecmp(tz, "PRC") == 0 ||
        strcasecmp(tz, "CST") == 0) {
        *offset_seconds = 8 * 3600;
        return true;
    }

    // Compatibility with BLE numeric timezone codes:
    // 1..8 => UTC+1..+8, 9..16 => UTC-1..-8
    bool all_digit = true;
    for (const char *c = tz; *c; ++c) {
        if (!isdigit((unsigned char)*c)) {
            all_digit = false;
            break;
        }
    }
    if (all_digit) {
        int code = atoi(tz);
        if (code >= 1 && code <= 8) {
            *offset_seconds = code * 3600;
            return true;
        }
        if (code >= 9 && code <= 16) {
            *offset_seconds = -(code - 8) * 3600;
            return true;
        }
    }

    const char *p = tz;
    if (strncasecmp(p, "UTC", 3) == 0 || strncasecmp(p, "GMT", 3) == 0) {
        p += 3;
    }
    while (*p == ' ') {
        p++;
    }
    if (*p == '\0') {
        *offset_seconds = 0;
        return true;
    }

    int sign = 1;
    if (*p == '+') {
        sign = 1;
        p++;
    } else if (*p == '-') {
        sign = -1;
        p++;
    } else {
        return false;
    }

    char *endptr = NULL;
    long hour = strtol(p, &endptr, 10);
    if (endptr == p || hour < 0 || hour > 14) {
        return false;
    }
    p = endptr;

    long minute = 0;
    if (*p == ':') {
        p++;
        minute = strtol(p, &endptr, 10);
        if (endptr == p || minute < 0 || minute > 59) {
            return false;
        }
        p = endptr;
    } else if (*p != '\0') {
        // Also accept HHMM (e.g. +0530)
        if (isdigit((unsigned char)p[0]) && isdigit((unsigned char)p[1]) && p[2] == '\0') {
            minute = (p[0] - '0') * 10 + (p[1] - '0');
            if (minute > 59) {
                return false;
            }
            p += 2;
        } else {
            return false;
        }
    }

    if (*p != '\0') {
        return false;
    }

    *offset_seconds = sign * (int)(hour * 3600 + minute * 60);
    return true;
}

static bool is_time_in_window(int now_sod, int on_sod, int off_sod)
{
    if (on_sod == off_sod) {
        return false;
    }
    if (on_sod < off_sod) {
        return now_sod >= on_sod && now_sod < off_sod;
    }
    return (now_sod >= on_sod || now_sod < off_sod);
}

static bool scheduled_should_sleep_now(int now_sod)
{
    bool has_valid = false;
    bool in_any_on = false;
    bool in_any_off = false;
    for (int i = 0; i < SCHEDULE_SLOT_COUNT; i++) {
        scheduled_window_t window = {0};
        read_scheduled_window(i, &window);
        if (!scheduled_window_valid(&window)) {
            continue;
        }
        has_valid = true;
        int on_sod = window.on_hour * 3600 + window.on_min * 60 + window.on_sec;
        int off_sod = window.off_hour * 3600 + window.off_min * 60 + window.off_sec;
        if (is_time_in_window(now_sod, on_sod, off_sod)) {
            in_any_on = true;
        } else {
            in_any_off = true;
        }
    }
    // Rule:
    // 1) If current time hits any ON window, keep/restore ON.
    // 2) Else if in OFF window(s), keep/enter SLEEP.
    if (in_any_on) {
        return false;
    }
    if (in_any_off) {
        return true;
    }
    return has_valid;
}

static int get_timezone_offset_seconds_cached(char *tz_buf, size_t tz_buf_len)
{
    static int cached_offset_seconds = 0;
    static uint32_t last_read_ms = 0;
    static char cached_tz[32] = "UTC";
    static bool cache_initialized = false;

    uint32_t now_ms = (uint32_t)(esp_timer_get_time() / 1000ULL);
    if (cache_initialized && (now_ms - last_read_ms) < 10000U) {
        if (tz_buf && tz_buf_len > 0) {
            snprintf(tz_buf, tz_buf_len, "%s", cached_tz);
        }
        return cached_offset_seconds;
    }

    char *tz = nvs_config_get_string(NVS_CONFIG_COMMON_TIMEZONE);
    if (tz && *tz) {
        int parsed = 0;
        if (parse_timezone_offset_seconds(tz, &parsed)) {
            if (strcmp(cached_tz, tz) != 0 || parsed != cached_offset_seconds) {
                ESP_LOGI(TAG, "scheduler timezone=%s offset=%d sec", tz, parsed);
            }
            cached_offset_seconds = parsed;
            snprintf(cached_tz, sizeof(cached_tz), "%s", tz);
        } else {
            ESP_LOGW(TAG, "scheduler timezone parse failed: %s, fallback UTC", tz);
            cached_offset_seconds = 0;
            snprintf(cached_tz, sizeof(cached_tz), "%s", "UTC");
        }
    } else {
        cached_offset_seconds = 0;
        snprintf(cached_tz, sizeof(cached_tz), "%s", "UTC");
    }
    if (tz) {
        free(tz);
    }

    cache_initialized = true;
    last_read_ms = now_ms;

    if (tz_buf && tz_buf_len > 0) {
        snprintf(tz_buf, tz_buf_len, "%s", cached_tz);
    }
    return cached_offset_seconds;
}

static void log_scheduled_windows_once_per_minute(const struct tm *tm_now)
{
    static int last_minute_key = -1;
    if (!tm_now) {
        return;
    }
    int minute_key = tm_now->tm_year * 600000 + tm_now->tm_yday * 1440 + tm_now->tm_hour * 60 + tm_now->tm_min;
    if (minute_key == last_minute_key) {
        return;
    }
    last_minute_key = minute_key;

    ESP_LOGI(TAG, "scheduler now=%04d-%02d-%02d %02d:%02d:%02d (wday=%d)",
             tm_now->tm_year + 1900, tm_now->tm_mon + 1, tm_now->tm_mday,
             tm_now->tm_hour, tm_now->tm_min, tm_now->tm_sec, tm_now->tm_wday);

    for (int i = 0; i < SCHEDULE_SLOT_COUNT; ++i) {
        scheduled_window_t window = {0};
        read_scheduled_window(i, &window);
        bool valid = scheduled_window_valid(&window);
        ESP_LOGI(TAG, "scheduler slot=%d valid=%d on=%02u:%02u:%02u off=%02u:%02u:%02u",
                 i, valid ? 1 : 0,
                 window.on_hour, window.on_min, window.on_sec,
                 window.off_hour, window.off_min, window.off_sec);
    }
}

static bool aging_ignores_schedule(const GlobalState *state)
{
    return state != NULL && state->SELF_TEST_MODULE.is_active && !state->SELF_TEST_MODULE.is_pt;
}

static void apply_sleep_state_from_scheduler(GlobalState *GLOBAL_STATE)
{
    if (!GLOBAL_STATE || aging_ignores_schedule(GLOBAL_STATE) || GLOBAL_STATE->SYSTEM_MODULE.sleep_mode_active ||
        GLOBAL_STATE->SYSTEM_MODULE.is_firmware_update) {
        return;
    }

    ESP_LOGI(TAG, "Scheduled OFF triggered, entering sleep mode");
    SYSTEM_prepare_for_sleep(GLOBAL_STATE, false);
}

static void apply_power_on_from_scheduler(GlobalState *GLOBAL_STATE)
{
    if (!GLOBAL_STATE || aging_ignores_schedule(GLOBAL_STATE) ||
        GLOBAL_STATE->SYSTEM_MODULE.is_firmware_update || startup_cooling_blocks_power(GLOBAL_STATE)) {
        return;
    }

    const bool resume_startup = startup_cooling_is_starting(GLOBAL_STATE);
    if (resume_startup && !GLOBAL_STATE->SYSTEM_MODULE.is_connected) return;
    if (!SYSTEM_resume_scheduled_power_on(GLOBAL_STATE)) return;

    // On the first boot main is still waiting to initialize the ASIC. Wake it
    // directly instead of rebooting and repeating startup setup.
    if (resume_startup) {
        ESP_LOGI(TAG, "Scheduled ON triggered, continuing initial startup");
        return;
    }

    ESP_LOGI(TAG, "Scheduled ON triggered, restarting system");

    GLOBAL_STATE->POWER_MANAGEMENT_MODULE.fan_perc = 100;
    if (Thermal_set_fan_percent(&GLOBAL_STATE->DEVICE_CONFIG, 1.0f) != ESP_OK) {
        ESP_LOGW(TAG, "Failed to set fan to 100%% before scheduled restart");
    }
    SYSTEM_restart_after_delay_ms(3000);
}

static void reconcile_scheduled_state_now_with_time(GlobalState *GLOBAL_STATE,
                                                    const char *source,
                                                    const struct tm *tm_now,
                                                    int now_sod,
                                                    const char *tz_name,
                                                    int tz_offset_seconds)
{
    if (!GLOBAL_STATE || aging_ignores_schedule(GLOBAL_STATE) || !tm_now || !tz_name) {
        return;
    }

    SystemModule *sys_module = &GLOBAL_STATE->SYSTEM_MODULE;
    if (!is_scheduled_work_mode_enabled()) {
        ESP_LOGI(TAG, "scheduler reconcile skipped (%s): scheduled mode disabled or no slots", source ? source : "unknown");
        return;
    }
    if (sys_module->lastClockSync <= 0) {
        ESP_LOGW(TAG, "scheduler reconcile skipped (%s): clock not synced", source ? source : "unknown");
        return;
    }

    bool should_sleep = scheduled_should_sleep_now(now_sod);
    ESP_LOGI(TAG,
             "scheduler reconcile (%s): now=%02d:%02d:%02d tz=%s(%d) should_sleep=%d current_sleep=%d",
             source ? source : "unknown",
             tm_now->tm_hour,
             tm_now->tm_min,
             tm_now->tm_sec,
             tz_name,
             tz_offset_seconds,
             should_sleep ? 1 : 0,
             sys_module->sleep_mode_active ? 1 : 0);

    if (should_sleep && !sys_module->sleep_mode_active) {
        apply_sleep_state_from_scheduler(GLOBAL_STATE);
    } else if (!should_sleep && sys_module->sleep_mode_active) {
        apply_power_on_from_scheduler(GLOBAL_STATE);
    }
}

static void reconcile_scheduled_state_now(GlobalState *GLOBAL_STATE, const char *source)
{
    time_t now_utc = time(NULL);
    char tz_name[32] = {0};
    int tz_offset_seconds = get_timezone_offset_seconds_cached(tz_name, sizeof(tz_name));
    time_t now = now_utc + tz_offset_seconds;
    struct tm tm_now = {0};
    gmtime_r(&now, &tm_now);
    int now_sod = tm_now.tm_hour * 3600 + tm_now.tm_min * 60 + tm_now.tm_sec;

    reconcile_scheduled_state_now_with_time(GLOBAL_STATE,
                                            source,
                                            &tm_now,
                                            now_sod,
                                            tz_name,
                                            tz_offset_seconds);
}

bool POWER_MANAGEMENT_should_sleep_now(void)
{
    if (!is_scheduled_work_mode_enabled()) {
        return false;
    }

    time_t now_utc = time(NULL);
    char tz_name[32] = {0};
    int tz_offset_seconds = get_timezone_offset_seconds_cached(tz_name, sizeof(tz_name));
    time_t now = now_utc + tz_offset_seconds;
    struct tm tm_now = {0};
    gmtime_r(&now, &tm_now);
    int now_sod = tm_now.tm_hour * 3600 + tm_now.tm_min * 60 + tm_now.tm_sec;

    return scheduled_should_sleep_now(now_sod);
}

void POWER_MANAGEMENT_trigger_schedule_check(void * pvParameters)
{
    (void)pvParameters;
    s_schedule_check_requested = true;
    if (s_power_management_task_handle) {
        xTaskNotifyGive(s_power_management_task_handle);
    }
}

static float expected_hashrate(GlobalState * GLOBAL_STATE, float frequency)
{
    return frequency * GLOBAL_STATE->DEVICE_CONFIG.family.asic.small_core_count * GLOBAL_STATE->DEVICE_CONFIG.family.asic_count / 1000.0;
}

void POWER_MANAGEMENT_init_frequency(void * pvParameters)
{
    GlobalState * GLOBAL_STATE = (GlobalState *) pvParameters;
    float frequency = 0.0f;

    POWER_MANAGEMENT_get_active_settings(GLOBAL_STATE, &frequency, NULL);

    GLOBAL_STATE->POWER_MANAGEMENT_MODULE.frequency_value = frequency;
    GLOBAL_STATE->POWER_MANAGEMENT_MODULE.expected_hashrate = expected_hashrate(GLOBAL_STATE, frequency);
    
    char expected_hashrate_str[16] = {0};
    suffixString(GLOBAL_STATE->POWER_MANAGEMENT_MODULE.expected_hashrate * 1e6, expected_hashrate_str, sizeof(expected_hashrate_str), 0);
    ESP_LOGI(TAG, "ASIC Frequency: %g MHz, Expected hashrate: %sH/s", frequency, expected_hashrate_str);
}

static void update_fan_control_settings(GlobalState *state, bool live_min_fan, uint16_t startup_min_fan)
{
    PowerManagementModule *pm = &state->POWER_MANAGEMENT_MODULE;
    const bool forced_auto = voltage_tuning_forces_auto_fan(state);

    pm->auto_ctrl = forced_auto || nvs_config_get_bool(NVS_CONFIG_AUTO_FAN_SPEED);
    pm->target_temp = forced_auto ? voltage_tuning_config_target_temp(state) : nvs_config_get_u16(NVS_CONFIG_TEMP_TARGET);
    pid_setPoint = pm->target_temp;
    if (forced_auto) {
        pm->min_duty = live_min_fan ? FAN_DEFAULT_MIN_PERCENT_V5 : FAN_DEFAULT_MIN_PERCENT;
    } else {
        pm->min_duty = live_min_fan && !state->SELF_TEST_MODULE.is_active
            ? nvs_config_get_u16(NVS_CONFIG_MIN_FAN_SPEED) : startup_min_fan;
    }
}

void POWER_MANAGEMENT_task(void * pvParameters)
{
    ESP_LOGI(TAG, "Starting");

    GlobalState * GLOBAL_STATE = (GlobalState *) pvParameters;
    s_power_management_task_handle = xTaskGetCurrentTaskHandle();

    PowerManagementModule * power_management = &GLOBAL_STATE->POWER_MANAGEMENT_MODULE;
    SystemModule * sys_module = &GLOBAL_STATE->SYSTEM_MODULE;

    POWER_MANAGEMENT_init_frequency(GLOBAL_STATE);
    

    DeviceOperatingConfig device_cfg;
    const bool live_min_fan = device_config_is_hw_version_v5();
    const uint16_t startup_min_fan = nvs_config_get_u16(NVS_CONFIG_MIN_FAN_SPEED);
    update_fan_control_settings(GLOBAL_STATE, live_min_fan, startup_min_fan);

    // Initialize PID controller with pid_d_startup and PID_REVERSE directly
    pid_init(&pid, &pid_input, &pid_output, &pid_setPoint, pid_p, pid_i, pid_d_startup, PID_P_ON_E, PID_REVERSE);
    pid_set_sample_time(&pid, POLL_RATE - 1); // Sample time in ms
    pid_set_output_limits(&pid, power_management->min_duty, 100);
    pid_set_mode(&pid, AUTOMATIC);        // This calls pid_initialize() internally

    vTaskDelay(500 / portTICK_PERIOD_MS);

    uint16_t last_known_asic_voltage = 0;
    float last_known_asic_frequency = 0.0;
    bool last_sleep_mode = false;
    int last_on_day_key[SCHEDULE_SLOT_COUNT] = {-1, -1, -1, -1, -1, -1};
    int last_off_day_key[SCHEDULE_SLOT_COUNT] = {-1, -1, -1, -1, -1, -1};
    int previous_sod = -1;
    uint32_t unsynced_log_tick = 0;

    while (1) {
        usb_serial_jtag_poll();

        if (s_schedule_check_requested) {
            s_schedule_check_requested = false;
            reconcile_scheduled_state_now(GLOBAL_STATE, "api_trigger_async");
        }

        if (!aging_ignores_schedule(GLOBAL_STATE) && is_scheduled_work_mode_enabled() && sys_module->lastClockSync > 0) {
            time_t now_utc = time(NULL);
            char tz_name[32] = {0};
            int tz_offset_seconds = get_timezone_offset_seconds_cached(tz_name, sizeof(tz_name));
            time_t now = now_utc + tz_offset_seconds;
            struct tm tm_now = {0};
            gmtime_r(&now, &tm_now);
            int day_key = tm_now.tm_year * 1000 + tm_now.tm_yday;
            int now_sod = tm_now.tm_hour * 3600 + tm_now.tm_min * 60 + tm_now.tm_sec;
            log_scheduled_windows_once_per_minute(&tm_now);

            reconcile_scheduled_state_now_with_time(GLOBAL_STATE,
                                                    "periodic",
                                                    &tm_now,
                                                    now_sod,
                                                    tz_name,
                                                    tz_offset_seconds);

            if (previous_sod >= 0) {
                if (schedule_time_discontinuous(previous_sod, now_sod)) {
                    ESP_LOGW(TAG,
                             "scheduler edge-detect skipped due to time jump prev_sod=%d now_sod=%d",
                             previous_sod,
                             now_sod);
                    previous_sod = now_sod;
                } else {
                bool trigger_off = false;
                bool trigger_on = false;
                for (int i = 0; i < SCHEDULE_SLOT_COUNT; i++) {
                    scheduled_window_t window = {0};
                    read_scheduled_window(i, &window);
                    if (!scheduled_window_valid(&window)) {
                        continue;
                    }

                    int on_sod = window.on_hour * 3600 + window.on_min * 60 + window.on_sec;
                    int off_sod = window.off_hour * 3600 + window.off_min * 60 + window.off_sec;

                    if (second_crossed(previous_sod, now_sod, off_sod) && last_off_day_key[i] != day_key) {
                        ESP_LOGI(TAG, "scheduler hit OFF slot=%d prev_sod=%d now_sod=%d target=%d tz=%s(%d)",
                                 i, previous_sod, now_sod, off_sod, tz_name, tz_offset_seconds);
                        trigger_off = true;
                        last_off_day_key[i] = day_key;
                    }
                    if (second_crossed(previous_sod, now_sod, on_sod) && last_on_day_key[i] != day_key) {
                        ESP_LOGI(TAG, "scheduler hit ON slot=%d prev_sod=%d now_sod=%d target=%d tz=%s(%d)",
                                 i, previous_sod, now_sod, on_sod, tz_name, tz_offset_seconds);
                        trigger_on = true;
                        last_on_day_key[i] = day_key;
                    }
                }

                if (trigger_off) {
                    apply_sleep_state_from_scheduler(GLOBAL_STATE);
                } else if (trigger_on) {
                    apply_power_on_from_scheduler(GLOBAL_STATE);
                }
                }
            }
            previous_sod = now_sod;
        } else {
            if (!aging_ignores_schedule(GLOBAL_STATE) && nvs_config_get_u16(NVS_CONFIG_COMMON_WORK_MODE) == 1 && sys_module->lastClockSync == 0) {
                uint32_t now_ms = (uint32_t)(esp_timer_get_time() / 1000ULL);
                if ((now_ms - unsynced_log_tick) >= 30000U) {
                    ESP_LOGW(TAG, "scheduler waiting clock sync (work_mode=scheduled, lastClockSync=0)");
                    unsynced_log_tick = now_ms;
                }
            }
            previous_sod = -1;
        }

        // Scheduling stays live during cooling. Its ON path respects the same
        // supply gate, and periodic reconciliation retries after capture.
        if (startup_cooling_poll(GLOBAL_STATE)) {
            const int delay_ms = power_management->startup_ambient_attempts_remaining > 0
                ? STARTUP_AMBIENT_SAMPLE_DELAY_MS : STARTUP_COOLING_POLL_MS;
            vTaskDelay(pdMS_TO_TICKS(delay_ms));
            continue;
        }
        (void)asic_handle_voltage_tuning_failure(GLOBAL_STATE);

        update_fan_control_settings(GLOBAL_STATE, live_min_fan, startup_min_fan);
        bool sleep_mode = power_management->disabled || sys_module->sleep_mode_active;

        power_management->voltage = Power_get_input_voltage(GLOBAL_STATE);
        power_management->core_voltage_mv = VCORE_get_voltage_mv(GLOBAL_STATE);
        power_management->current = Power_get_current(GLOBAL_STATE);
        power_management->power = Power_get_power(GLOBAL_STATE);
        power_management->ambi_temp = Thermal_get_ambient_temp(&GLOBAL_STATE->DEVICE_CONFIG);

        if (sleep_mode) {
            const int sleep_poll_ms = POLL_RATE;
            if (!last_sleep_mode && sys_module->sleep_fan_fullspeed_time_ms <= 0) {
                sys_module->sleep_fan_fullspeed_time_ms = 30000;
            }

            if (sys_module->sleep_fan_fullspeed_time_ms > 0) {
                if (sys_module->control_enable) {
                    sys_module->control_enable = false;
                    ESP_LOGI(TAG, "control_enable -> false (source=sleep cooldown)");
                }
                power_management->fan_perc = 100;
                if (Thermal_set_fan_percent(&GLOBAL_STATE->DEVICE_CONFIG, 1.0f) != ESP_OK) {
                    exit(EXIT_FAILURE);
                }
                sys_module->sleep_fan_fullspeed_time_ms -= sleep_poll_ms;
                if (sys_module->sleep_fan_fullspeed_time_ms < 0) {
                    sys_module->sleep_fan_fullspeed_time_ms = 0;
                }
            } else {
                if (!sys_module->control_enable && !sys_module->is_firmware_update) {
                    sys_module->control_enable = true;
                    ESP_LOGI(TAG, "control_enable -> true (source=sleep steady)");
                }
                uint16_t min_fan = nvs_config_get_u16(NVS_CONFIG_MIN_FAN_SPEED);
                power_management->fan_perc = min_fan;
                if (Thermal_set_fan_percent(&GLOBAL_STATE->DEVICE_CONFIG, min_fan / 100.0f) != ESP_OK) {
                    exit(EXIT_FAILURE);
                }
            }

            // Keep telemetry real-time in sleep mode as well.
            power_management->fan_rpm = Thermal_get_fan_speed(&GLOBAL_STATE->DEVICE_CONFIG);
            power_management->fan2_rpm = Thermal_get_fan2_speed(&GLOBAL_STATE->DEVICE_CONFIG);
            refresh_asic_temperatures(GLOBAL_STATE);
            power_management->vr_temp = Power_get_vreg_temp(GLOBAL_STATE);

            last_sleep_mode = true;
            vTaskDelay(pdMS_TO_TICKS(sleep_poll_ms));
            continue;
        }
        if (last_sleep_mode) {
            sys_module->sleep_fan_fullspeed_time_ms = 0;
            last_sleep_mode = false;
        }

        power_management->fan_rpm = Thermal_get_fan_speed(&GLOBAL_STATE->DEVICE_CONFIG);
        power_management->fan2_rpm = Thermal_get_fan2_speed(&GLOBAL_STATE->DEVICE_CONFIG);
        bool asic_overheat = refresh_asic_temperatures(GLOBAL_STATE);

        power_management->vr_temp = Power_get_vreg_temp(GLOBAL_STATE);
        
        bool frequency_overheat = asic_take_frequency_overheat();
        const float vr_shutdown_temp = Power_get_vreg_temp_limit(GLOBAL_STATE);
        if (!power_management->disabled && (frequency_overheat ||
            ((power_management->vr_temp > vr_shutdown_temp || asic_overheat) &&
             (power_management->frequency_value > 50 || power_management->voltage > 1000)))) {
            if (power_management->chip_temp2_avg > 0) {
                ESP_LOGE(TAG, "OVERHEAT! VR: %fC ASIC1: %fC ASIC2: %fC", power_management->vr_temp, power_management->chip_temp_avg, power_management->chip_temp2_avg);
            } else {
                ESP_LOGE(TAG, "OVERHEAT! VR: %fC ASIC: %fC", power_management->vr_temp, power_management->chip_temp_avg);
            }
            power_management->fan_perc = 100;
            Thermal_set_fan_percent(&GLOBAL_STATE->DEVICE_CONFIG, 1);

            VCORE_set_voltage(GLOBAL_STATE, 0.0f);
            
            ESP_LOGI(TAG, "Setting RST pin to low due to overheat condition");
            ESP_ERROR_CHECK(asic_hold_reset_low());

            memset(&device_cfg, 0, sizeof(device_cfg));
            factory_settings_load_device_operating(&device_cfg);
            last_known_asic_voltage = device_cfg.asic_voltage_mv;
            if (!GLOBAL_STATE->SELF_TEST_MODULE.is_active) {
                POWER_MANAGEMENT_get_active_settings(GLOBAL_STATE, NULL, &last_known_asic_voltage);
            }
            last_known_asic_frequency = device_cfg.asic_frequency_mhz;

            nvs_config_set_bool(NVS_CONFIG_AUTO_FAN_SPEED, false);
            nvs_config_set_u16(NVS_CONFIG_MANUAL_FAN_SPEED, 100);
            nvs_config_set_bool(NVS_CONFIG_OVERHEAT_MODE, true);
            sys_module->overheat_mode = true;
            ESP_LOGW(TAG, "Entering safe mode due to overheat condition. System operation halted.");
            
            // Note: ASIC temperature readings are invalid when ASIC is powered down (returns -1)
            // For 600-series boards that use ASIC thermal diode, we rely on VR temp and fixed cooling time
            // For boards with EMC internal temp sensor, readings remain valid
            bool asic_temp_valid = GLOBAL_STATE->DEVICE_CONFIG.emc_internal_temp;
            int cooling_cycles = 0;
            const int MIN_COOLING_CYCLES = 6; // Minimum 30 seconds cooling
            
            // Keep the original 95 C recovery limit even when shutdown is raised.
            while (cooling_cycles < MIN_COOLING_CYCLES || power_management->vr_temp > TPS546_THROTTLE_TEMP - 10) {
                vTaskDelay(5000 / portTICK_PERIOD_MS); // Wait 5 seconds
                cooling_cycles++;
                
                power_management->vr_temp = Power_get_vreg_temp(GLOBAL_STATE);
                power_management->ambi_temp = Thermal_get_ambient_temp(&GLOBAL_STATE->DEVICE_CONFIG);
                
                // Only check ASIC temps if they're valid (not using ASIC thermal diode)
                if (asic_temp_valid) {
                    power_management->chip_temp_avg = Thermal_get_chip_temp(GLOBAL_STATE);
                    power_management->chip_temp2_avg = Thermal_get_chip_temp2(GLOBAL_STATE);
                    ESP_LOGW(TAG, "Safe mode active (cycle %d) - VR: %.1fC ASIC1: %.1fC ASIC2: %.1fC",
                             cooling_cycles, power_management->vr_temp, power_management->chip_temp_avg, power_management->chip_temp2_avg);
                    
                    // Continue if ASIC temps still too high
                    if (power_management->chip_temp_avg >  SAFE_TEMP || power_management->chip_temp2_avg > SAFE_TEMP) {
                        cooling_cycles = 0; // Reset cycle count if still hot
                    }
                } else {
                    // For boards using ASIC thermal diode (600 series), rely on VR temp and time
                    ESP_LOGW(TAG, "Safe mode active (cycle %d/%d) - VR: %.1fC (ASIC temps unavailable while powered down)",
                             cooling_cycles, MIN_COOLING_CYCLES, power_management->vr_temp);
                }
            }
            ESP_LOGI(TAG, "Temperature normalized after %d cooling cycles. Reinitializing ASIC...", cooling_cycles);
            
            uint16_t reduced_voltage = recovery_voltage_mv(GLOBAL_STATE, last_known_asic_voltage);
            float reduced_asic_frequency = last_known_asic_frequency > ASIC_REDUCTION ? last_known_asic_frequency - ASIC_REDUCTION : 400.0;
            
            device_cfg.asic_voltage_mv = reduced_voltage;
            device_cfg.asic_frequency_mhz = reduced_asic_frequency;
            if (factory_settings_save_device_frequency_voltage(&device_cfg) != ESP_OK) {
                ESP_LOGE(TAG, "Could not persist thermal recovery operating point");
                power_management->disabled = true;
                GLOBAL_STATE->ASIC_initalized = false;
                continue;
            }
            
            ESP_LOGI(TAG, "Restoring core voltage to %umV = %.3fV (reduced from %umV = %.3fV)...",
                     reduced_voltage, reduced_voltage/1000.0, last_known_asic_voltage, last_known_asic_voltage/1000.0);
            
            ESP_LOGI(TAG, "Stopping ASIC tasks...");
            // Mark ASIC as uninitialized to stop any tasks from trying to use UART
            GLOBAL_STATE->ASIC_initalized = false;
            // Give tasks time to complete any current UART operation and notice the flag
            vTaskDelay(500 / portTICK_PERIOD_MS);
            ESP_LOGI(TAG, "Flushing UART buffers...");
            // flush driver to clear any stale data
            uart_flush(UART_NUM_1);
            vTaskDelay(100 / portTICK_PERIOD_MS);
            
            // Perform live recovery
            // Stabilization delay of 2000ms prevents race conditions where tasks are just
            // starting to use ASIC while power management loop tries to change frequency
            uint8_t chip_count = asic_initialize(GLOBAL_STATE, ASIC_INIT_RECOVERY, 2000);
            
            if (chip_count > 0) {
                // Frequency reduction will now be applied by normal power management loop
                ESP_LOGI(TAG, "Resuming normal operation. Reduced frequency (%.0f MHz) will be applied automatically.", reduced_asic_frequency);
            } else {
                continue; // Do not apply another voltage/frequency after a failed recovery.
            }
        }

        //enable the PID auto control for the FAN if set
        if (power_management->auto_ctrl) {
            float temperature = power_management->chip_temp_avg;
            const bool io_allowed = ASIC_io_allowed();
            const bool recovering = tuning_fan_temperature(&temperature);
            const bool holding = recovering && !isfinite(temperature);
            if (!holding && pid.outMin != power_management->min_duty) {
                pid_set_output_limits(&pid, power_management->min_duty, 100);
            }
            if (temperature >= 0.0f && (recovering || io_allowed)) {
                if (!recovering && power_management->chip_temp2_avg > temperature) {
                    temperature = power_management->chip_temp2_avg;
                }
                pid_input = temperature;
                
                // Recovery can notify this task between PID samples.
                const unsigned long now_ms = (unsigned long)(esp_timer_get_time() / 1000);
                if (pid_startup_phase && now_ms - pid.lastTime >= pid.sampleTime) {
                    pid_startup_counter++; // Increment counter at the start of each startup phase cycle
                    
                    if (pid_startup_counter >= (PID_STARTUP_HOLD_DURATION + PID_STARTUP_RAMP_DURATION)) {
                        // Transition complete, switch to normal D value
                        pid_set_tunings(&pid, pid_p, pid_i, pid_d); // Use normal pid_d
                        pid_startup_phase = false;
                        ESP_LOGI(TAG, "PID startup phase complete, switching to normal D value: %.1f", pid_d);
                    } else if (pid_startup_counter > PID_STARTUP_HOLD_DURATION) {
                        // In RAMP DOWN phase
                        int ramp_counter = pid_startup_counter - PID_STARTUP_HOLD_DURATION;
                        double current_d = pid_d_startup - ((pid_d_startup - pid_d) * (double)ramp_counter / PID_STARTUP_RAMP_DURATION);
                        pid_set_tunings(&pid, pid_p, pid_i, current_d);
                        ESP_LOGI(TAG, "PID startup ramp phase: %d/%d (Total cycle: %d), current D: %.1f", 
                                 ramp_counter, PID_STARTUP_RAMP_DURATION, pid_startup_counter, current_d);
                    } else {
                        // In HOLD phase, ensure pid_d_startup is used.
                        // pid_init already set it with pid_d_startup. If pid_p or pid_i changed dynamically,
                        // this call ensures pid_d_startup is maintained.
                        pid_set_tunings(&pid, pid_p, pid_i, pid_d_startup);
                        ESP_LOGI(TAG, "PID startup hold phase: %d/%d, holding D at: %.1f", 
                                 pid_startup_counter, PID_STARTUP_HOLD_DURATION, pid_d_startup);
                    }
                }
                // If not in startup_phase, PID tunings remain as set (either normal or last startup value if just exited)
                
                bool updated = pid_compute(&pid);
                // Uncomment for debugging PID output directly after compute
                // ESP_LOGD(TAG, "DEBUG: PID raw output: %.2f%%, Input: %.1f, SetPoint: %.1f", pid_output, pid_input, pid_setPoint);

                if (updated || !recovering) {
                    power_management->fan_perc = pid_output;
                    if (Thermal_set_fan_percent(&GLOBAL_STATE->DEVICE_CONFIG, pid_output / 100.0) != ESP_OK) {
                        exit(EXIT_FAILURE);
                    }
                    ESP_LOGI(TAG, "Temp: %.1f °C, SetPoint: %.1f °C, Output: %.1f%% (P:%.1f I:%.1f D_val:%.1f D_start_val:%.1f)",
                             pid_input, pid_setPoint, pid_output, pid.dispKp, pid.dispKi, pid.dispKd, pid_d_startup);
                }
            } else if (!holding) {
                if (GLOBAL_STATE->SYSTEM_MODULE.ap_enabled) {
                    ESP_LOGW(TAG, "AP mode with invalid temperature reading: %.1f °C - Setting fan to 70%%", power_management->chip_temp_avg);
                    power_management->fan_perc = 70;
                    if (Thermal_set_fan_percent(&GLOBAL_STATE->DEVICE_CONFIG, 0.7) != ESP_OK) {
                        exit(EXIT_FAILURE);
                    }
                } else {
                    ESP_LOGW(TAG, "Ignoring invalid temperature reading: %.1f °C", power_management->chip_temp_avg);
                    if (power_management->fan_perc < 100) {
                        ESP_LOGW(TAG, "Setting fan speed to 100%%");
                        power_management->fan_perc = 100;
                        if (Thermal_set_fan_percent(&GLOBAL_STATE->DEVICE_CONFIG, 1)) {
                            exit(EXIT_FAILURE);
                        }
                    }
                }
            }
        } else { // Manual fan speed
            uint16_t fan_perc = nvs_config_get_u16(NVS_CONFIG_MANUAL_FAN_SPEED);
            if (fabs(power_management->fan_perc - fan_perc) > EPSILON) {
                ESP_LOGI(TAG, "Setting manual fan speed to %d%%", fan_perc);
                power_management->fan_perc = fan_perc;
                if (Thermal_set_fan_percent(&GLOBAL_STATE->DEVICE_CONFIG, fan_perc / 100.0f) != ESP_OK) {
                    exit(EXIT_FAILURE);
                }
            }
        }

        float asic_frequency = 0.0f;
        POWER_MANAGEMENT_get_active_settings(GLOBAL_STATE, &asic_frequency, NULL);

        if (GLOBAL_STATE->ASIC_initalized && !power_management->disabled &&
            asic_frequency != power_management->frequency_value && ASIC_io_allowed()) {
            ESP_LOGI(TAG, "New ASIC frequency requested: %g MHz (current: %g MHz)", asic_frequency, power_management->frequency_value);
            
            VCORE_control_lock();
            bool success = !power_management->disabled && !sys_module->sleep_mode_active &&
                voltage_tuning_frequency_ready(GLOBAL_STATE, asic_frequency) &&
                ASIC_set_frequency(GLOBAL_STATE, asic_frequency);
            
            if (success) {
                power_management->frequency_value = asic_frequency;
                power_management->expected_hashrate = expected_hashrate(GLOBAL_STATE, asic_frequency);
                voltage_tuning_frequency_applied();
            }
            VCORE_control_unlock();
        }

        // Check for changing of overheat mode
        bool new_overheat_mode = nvs_config_get_bool(NVS_CONFIG_OVERHEAT_MODE);
        
        if (new_overheat_mode != sys_module->overheat_mode) {
            sys_module->overheat_mode = new_overheat_mode;
            ESP_LOGI(TAG, "Overheat mode updated to: %d", sys_module->overheat_mode);
        }

        VCORE_check_fault(GLOBAL_STATE);

        // looper: wake up early if explicit schedule-check was requested
        ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(POLL_RATE));
    }

}
