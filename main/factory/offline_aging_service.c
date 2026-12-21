#include "startup_cooling.h"
#include <stdint.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "asic.h"
#include "asic_init.h"
#include "factory/factory_self_test_support.h"
#include "factory/factory_settings.h"
#include "factory/final_test_service.h"
#include "factory/offline_aging_service.h"
#include "input.h"
#include "nvs_config.h"
#include "power/asic_reset.h"
#include "power/vcore.h"
#include "power/voltage_tuning_status.h"
#include "system.h"
#include "tasks/asic_result_task.h"
#include "tasks/hashrate_monitor_task.h"
#include "tasks/power_management_task.h"

#define OFFLINE_AGING_WORK_TASK_STACK_BYTES 8192U
#define OFFLINE_AGING_WORK_TASK_PRIORITY 5U
#define OFFLINE_AGING_WORK_STOP_TIMEOUT_MS 3000U
#define OFFLINE_AGING_RESULT_STOP_TIMEOUT_MS 12000U
#define OFFLINE_AGING_IDLE_JOB_DELAY_MS 1000U
static const char *TAG = "offline_aging";

typedef struct {
    bool work_started;
    bool work_joined;
    bool result_started;
    bool monitor_started;
    bool runtime_stopped;
    bool runtime_tasks_stopped;
} offline_aging_stop_context_t;

typedef struct {
    GlobalState *state;
    bool asic_runtime_ready;
} offline_aging_work_context_t;

static SemaphoreHandle_t s_offline_work_done_sem;

static bool offline_aging_execute(GlobalState *state, bool manual_request);

bool offline_aging_auto_required(void)
{
    FactoryFt2Config cfg = {0};
    bool finished;
    bool success;

    if (factory_settings_load_ft2(&cfg) != ESP_OK ||
        cfg.start_mode != FACTORY_FT2_START_AUTO ||
        !factory_settings_validate_ft2(&cfg)) {
        return false;
    }

    finished = nvs_config_get_bool(NVS_CONFIG_FACTORY_FT2_FINISHED);
    success = nvs_config_get_bool(NVS_CONFIG_FACTORY_FT2_SUCCESS);
    if (!finished) {
        return true;
    }
    if (success) {
        return false;
    }
    return cfg.retry_on_failure;
}

static void offline_aging_save_init_failure(GlobalState *state, const char *message)
{
    const uint32_t offline_code = final_test_service_error_code_for_mode(true, FINAL_TEST_ERROR_INITIALIZATION);
    FactoryFt2Result *result = calloc(1, sizeof(*result));
    if (result != NULL) {
        result->finished = true;
        result->success = false;
        result->error_code = offline_code;
        result->voltage_tuning_status = voltage_tuning_status_pack(0, 0, 0,
            nvs_config_get_bool(NVS_CONFIG_FACTORY_FT2_VOLTAGE_TUNING_ENABLED));
        snprintf(result->error_msg,
                 sizeof(result->error_msg),
                 "%s",
                 message != NULL ? message : "offline aging init failed");
        esp_err_t err = factory_settings_save_ft2_result(result);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "failed to persist init failure: %s", esp_err_to_name(err));
        }
        free(result);
    } else {
        ESP_LOGE(TAG, "failed to allocate FT2 failure result");
    }

    if (state != NULL && state->SELF_TEST_MODULE.is_active) {
        SelfTestModule *test = &state->SELF_TEST_MODULE;
        test->is_success = false;
        test->is_finished = true;
        test->is_all_finished = true;
        test->error_code = offline_code;
        test->pending_error_code = 0;
        test->aging_ready = true;
    }
}

static void offline_aging_publish_init_failure(GlobalState *state, const char *message)
{
    offline_aging_save_init_failure(state, message);
    if (state == NULL) {
        return;
    }

    state->POWER_MANAGEMENT_MODULE.disabled = true;
    if (VCORE_set_voltage(state, 0.0f) != ESP_OK) {
        ESP_LOGE(TAG, "failed to disable VCORE after init failure");
    }
    if (asic_hold_reset_low() != ESP_OK) {
        ESP_LOGE(TAG, "failed to hold ASIC reset low after init failure");
    }
}

static bm_job *offline_aging_clone_job(const bm_job *template)
{
    bm_job *job;

    if (template == NULL) {
        return NULL;
    }
    job = bm_job_alloc();
    if (job == NULL) {
        return NULL;
    }
    *job = *template;
    // The template's identifiers are borrowed; the clone owns separate copies.
    job->jobid = NULL;
    job->extranonce2 = NULL;
    if (!bm_job_set_identifiers(job, "ft2", "")) {
        free_bm_job(job);
        return NULL;
    }
    return job;
}

static void offline_aging_free_active_jobs(GlobalState *state)
{
    if (state == NULL || state->ASIC_TASK_MODULE.active_jobs == NULL) {
        return;
    }
    for (size_t i = 0; i < 128; ++i) {
        if (state->ASIC_TASK_MODULE.active_jobs[i] != NULL) {
            free_bm_job(state->ASIC_TASK_MODULE.active_jobs[i]);
            state->ASIC_TASK_MODULE.active_jobs[i] = NULL;
        }
    }
}

static void offline_aging_reset_stats(GlobalState *state)
{
    if (state != NULL) {
        state->SYSTEM_MODULE.current_hashrate = 0.0f;
        state->SYSTEM_MODULE.hashrate_average = 0.0f;
        state->SYSTEM_MODULE.error_percentage = 0.0f;
        state->SYSTEM_MODULE.error_percentage_average = 0.0f;
        state->SYSTEM_MODULE.work_received = 0;
    }
}

static bool offline_aging_wait_runtime_tasks(GlobalState *state,
                                             bool result_task_started,
                                             bool monitor_task_started)
{
    TickType_t start_tick;
    const TickType_t timeout_ticks = pdMS_TO_TICKS(OFFLINE_AGING_RESULT_STOP_TIMEOUT_MS);

    if (state == NULL) {
        return true;
    }

    start_tick = xTaskGetTickCount();
    while ((result_task_started && state->ASIC_TASK_MODULE.result_task_running) ||
           (monitor_task_started && state->HASHRATE_MONITOR_MODULE.task_running)) {
        if ((xTaskGetTickCount() - start_tick) >= timeout_ticks) {
            return false;
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
    return true;
}

static void offline_aging_work_task(void *pvParameters)
{
    offline_aging_work_context_t *context = (offline_aging_work_context_t *)pvParameters;
    GlobalState *state = context->state;
    bool asic_runtime_ready = context->asic_runtime_ready;
    bm_job job = {0};
    uint32_t work_sequence = 0;
    uint32_t job_interval_ms = asic_runtime_ready
                                   ? (uint32_t)ASIC_get_asic_job_frequency_ms(state)
                                   : OFFLINE_AGING_IDLE_JOB_DELAY_MS;
    TickType_t wake_time = xTaskGetTickCount();

    if (job_interval_ms == 0) {
        job_interval_ms = 1;
    }

    factory_self_test_prepare_asic_job(&job);
    ESP_LOGI(TAG,
             "FT2 offline work sender started interval_ms=%lu",
             (unsigned long)job_interval_ms);
    while (!state->SELF_TEST_MODULE.is_finished &&
           !state->SELF_TEST_MODULE.is_all_finished) {
        if (asic_runtime_ready && state->ASIC_initalized && ASIC_io_allowed()) {
            job.ntime = 0x647025b5U + work_sequence;
            bm_job *work = offline_aging_clone_job(&job);
            if (work == NULL) {
                ESP_LOGE(TAG, "FT2 work allocation failed");
            } else {
                if (state->ASIC_initalized && ASIC_send_work(state, work)) {
                    work_sequence++;
                    state->SYSTEM_MODULE.work_received = work_sequence;
                } else {
                    free_bm_job(work);
                }
            }
        }
        vTaskDelayUntil(&wake_time, pdMS_TO_TICKS(job_interval_ms));
    }

    ESP_LOGI(TAG, "FT2 offline work sender stopped work=%lu", (unsigned long)work_sequence);
    xSemaphoreGive(s_offline_work_done_sem);
    free(context);
    vTaskDelete(NULL);
}

static void offline_aging_persist_result(GlobalState *state, const FactoryFt2Config *cfg)
{
    FactoryFt2Result *result = calloc(1, sizeof(*result));
    SelfTestModule *test = &state->SELF_TEST_MODULE;

    if (result == NULL) {
        ESP_LOGE(TAG, "failed to allocate FT2 result");
        return;
    }

    result->finished = test->is_all_finished;
    result->success = test->is_success;
    result->error_code = test->error_code;
    result->last_power_w = test->last_power;
    result->last_ghs = test->last_ghs;
    float initial = startup_cooling_get_initial(state);
    result->ambi_temp_init_valid = isfinite(initial);
    result->ambi_temp_init = isfinite(initial) ? initial : 0.0f;
    result->elapsed_s = test->aging_elapsed_seconds;
    result->voltage_tuning_status = test->runtime_snapshot.voltage_tuning_status;
    result->rise = final_test_service_get_ft2_rise_result();
    const char *message = final_test_service_error_message(state);
    if (message != NULL) {
        snprintf(result->error_msg, sizeof(result->error_msg), "%s", message);
    }

    esp_err_t err = factory_settings_save_ft2_result(result);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "failed to persist result: %s", esp_err_to_name(err));
        free(result);
        return;
    }
    ESP_LOGI(TAG, "result persisted success=%d code=%lu mode=%s elapsed=%u",
             result->success ? 1 : 0,
             (unsigned long)result->error_code,
             cfg->start_mode == FACTORY_FT2_START_AUTO ? "AUTO" : "MANUAL",
             (unsigned)result->elapsed_s);
    free(result);
}

static void offline_aging_stop_runtime(GlobalState *state, void *context)
{
    offline_aging_stop_context_t *stop = context;
    if (stop->work_started) {
        stop->work_joined = xSemaphoreTake(s_offline_work_done_sem,
            pdMS_TO_TICKS(OFFLINE_AGING_WORK_STOP_TIMEOUT_MS)) == pdTRUE;
        if (!stop->work_joined) {
            ESP_LOGE(TAG, "FT2 work task stop timed out; retain ASIC buffers");
        }
    }
    SYSTEM_prepare_for_sleep(state, false);
    stop->runtime_stopped = true;
    stop->runtime_tasks_stopped = offline_aging_wait_runtime_tasks(
        state, stop->result_started, stop->monitor_started);
    if (!stop->runtime_tasks_stopped) {
        ESP_LOGE(TAG, "FT2 result/monitor task stop timed out; retain ASIC buffers");
    }
    ESP_LOGI(TAG, "FT2 runtime stopped after work/result/monitor synchronization");
}

static bool offline_aging_execute(GlobalState *state, bool manual_request)
{
    FactoryFt2Config cfg = {0};
    bool asic_runtime_ready = false;
    bool asic_buffers_allocated = false;
    bool work_task_started = false;
    bool work_task_joined = false;
    bool result_task_started = false;
    bool monitor_task_started = false;
    bool runtime_stopped = false;
    bool runtime_tasks_stopped = false;

    if (state == NULL || factory_settings_load_ft2(&cfg) != ESP_OK || !factory_settings_validate_ft2(&cfg)) {
        ESP_LOGE(TAG, "invalid FT2 configuration");
        offline_aging_save_init_failure(state, "ft2_config=invalid");
        return true;
    }
    if (!manual_request) {
        const bool finished = nvs_config_get_bool(NVS_CONFIG_FACTORY_FT2_FINISHED);
        const bool success = nvs_config_get_bool(NVS_CONFIG_FACTORY_FT2_SUCCESS);
        if (cfg.start_mode != FACTORY_FT2_START_AUTO ||
            (finished && (success || !cfg.retry_on_failure))) {
            return false;
        }
    }

    if (factory_settings_reset_ft2_result() != ESP_OK) {
        ESP_LOGE(TAG, "failed to reset FT2 result before test entry");
        offline_aging_save_init_failure(state, "ft2_result=reset_failed");
        return true;
    }

    ESP_LOGI(TAG, "starting offline aging source=%s time=%umin freq=%.2fMHz voltage=%umV",
             manual_request ? "button" : "auto", (unsigned)cfg.duration_min,
             cfg.freq_mhz, (unsigned)cfg.voltage_mv);

    state->SELF_TEST_MODULE.is_active = true;
    state->SELF_TEST_MODULE.is_pt = false;
    state->SELF_TEST_MODULE.is_offline = true;
    state->SELF_TEST_MODULE.aging_ready = false;

    if (SYSTEM_init_runtime_peripherals(state) != ESP_OK) {
        ESP_LOGE(TAG, "FT2 runtime peripheral initialization incomplete; continue aging diagnosis");
    }
    input_set_callbacks(NULL, NULL);

    esp_err_t prepare_err = final_test_service_prepare_offline_session(state, 512);
    if (prepare_err != ESP_OK) {
        char reason[80];
        snprintf(reason, sizeof(reason), "aging_prepare=%s", esp_err_to_name(prepare_err));
        offline_aging_publish_init_failure(state, reason);
        return true;
    }
    state->SELF_TEST_MODULE.aging_ready = true;
    if (state->SELF_TEST_MODULE.is_all_finished) {
        state->POWER_MANAGEMENT_MODULE.disabled = true;
        (void)VCORE_set_voltage(state, 0.0f);
        (void)asic_hold_reset_low();
        offline_aging_persist_result(state, &cfg);
        return true;
    }

    if (final_test_service_stop_requested()) {
        offline_aging_stop_context_t stop = {0};
        final_test_service_run_judge(state, offline_aging_stop_runtime, &stop);
        offline_aging_persist_result(state, &cfg);
        return true;
    }

    state->POWER_MANAGEMENT_MODULE.disabled = false;
    ESP_LOGI(TAG, "FT2 starting power management task");
    if (xTaskCreate(POWER_MANAGEMENT_task, "power management", 8192, state, 10, NULL) != pdPASS) {
        ESP_LOGE(TAG, "FT2 power task creation failed");
        (void)final_test_service_force_finish(FINAL_TEST_ERROR_INITIALIZATION, "power_task_create=failed");
        offline_aging_stop_context_t stop = {0};
        final_test_service_run_judge(state, offline_aging_stop_runtime, &stop);
        offline_aging_persist_result(state, &cfg);
        return true;
    }

    if (!startup_cooling_wait(state)) {
        if (!final_test_service_stop_requested()) {
            startup_cooling_report_failure(state);
        }
        offline_aging_stop_context_t stop = {0};
        final_test_service_run_judge(state, offline_aging_stop_runtime, &stop);
        offline_aging_persist_result(state, &cfg);
        return true;
    }

    ESP_LOGI(TAG,
             "FT2 starting ASIC initialization difficulty=%u",
             (unsigned)state->DEVICE_CONFIG.family.asic.difficulty);
    final_test_service_asic_initialization_started(state, 512);
    bool asic_initialization_success = asic_initialize(state, ASIC_INIT_COLD_BOOT, 0) != 0;
    final_test_service_asic_initialization_completed(state, asic_initialization_success);
    if (!asic_initialization_success) {
        ESP_LOGE(TAG, "FT2 ASIC initialization failed; publish 9904 without starting aging timer");
    } else {
        asic_runtime_ready = true;
        asic_buffers_allocated = true;
    }

    offline_aging_reset_stats(state);
    state->ASIC_TASK_MODULE.result_task_running = false;
    state->HASHRATE_MONITOR_MODULE.is_initialized = false;
    state->HASHRATE_MONITOR_MODULE.task_running = false;
    if (asic_runtime_ready && !final_test_service_stop_requested()) {
        if (xTaskCreate(ASIC_result_task, "asic result", 8192, state, 15, NULL) == pdPASS) {
            result_task_started = true;
        } else {
            ESP_LOGE(TAG, "FT2 ASIC result task creation failed; continue aging with zero hashrate");
        }

        if (xTaskCreateWithCaps(hashrate_monitor_task,
                                "hashrate monitor",
                                8192,
                                state,
                                5,
                                NULL,
                                MALLOC_CAP_SPIRAM) == pdPASS ||
            xTaskCreate(hashrate_monitor_task,
                        "hashrate monitor",
                        8192,
                        state,
                        5,
                        NULL) == pdPASS) {
            monitor_task_started = true;
        } else {
            ESP_LOGE(TAG, "FT2 hashrate monitor task creation failed; continue aging with zero hashrate");
        }

        ESP_LOGI(TAG,
                 "FT2 normal runtime statistics result_task=%s monitor_task=%s poll_ms=%u",
                 result_task_started ? "running" : "unavailable",
                 monitor_task_started ? "running" : "unavailable",
                 (unsigned)HASHRATE_MONITOR_POLL_RATE_MS);
    }

    if (s_offline_work_done_sem == NULL) {
        s_offline_work_done_sem = xSemaphoreCreateBinary();
    }
    if (s_offline_work_done_sem != NULL) {
        (void)xSemaphoreTake(s_offline_work_done_sem, 0);
    }

    offline_aging_work_context_t *work_context =
        s_offline_work_done_sem != NULL && !final_test_service_stop_requested()
            ? calloc(1, sizeof(*work_context)) : NULL;
    if (s_offline_work_done_sem == NULL) {
        ESP_LOGE(TAG, "FT2 work completion semaphore allocation failed; judge continues with zero hashrate");
    } else if (work_context == NULL && !final_test_service_stop_requested()) {
        ESP_LOGE(TAG, "FT2 work context allocation failed; judge continues with zero hashrate");
    } else if (work_context != NULL) {
        work_context->state = state;
        work_context->asic_runtime_ready = asic_runtime_ready;

        if (xTaskCreate(offline_aging_work_task,
                        "offline_aging_work",
                        OFFLINE_AGING_WORK_TASK_STACK_BYTES,
                        work_context,
                        OFFLINE_AGING_WORK_TASK_PRIORITY,
                        NULL) == pdPASS) {
            work_task_started = true;
            ESP_LOGI(TAG,
                     "FT2 work sender task created stack=%u",
                     (unsigned)OFFLINE_AGING_WORK_TASK_STACK_BYTES);
        } else {
            ESP_LOGE(TAG, "FT2 work task creation failed; judge continues with zero hashrate");
            free(work_context);
        }
    }

    offline_aging_stop_context_t stop = {
        .work_started = work_task_started,
        .result_started = result_task_started,
        .monitor_started = monitor_task_started,
    };
    final_test_service_run_judge(state, offline_aging_stop_runtime, &stop);
    work_task_joined = stop.work_joined;
    runtime_stopped = stop.runtime_stopped;
    runtime_tasks_stopped = stop.runtime_tasks_stopped;

    if (work_task_started) {
        if (!work_task_joined &&
            xSemaphoreTake(s_offline_work_done_sem,
                           pdMS_TO_TICKS(OFFLINE_AGING_WORK_STOP_TIMEOUT_MS)) != pdTRUE) {
            ESP_LOGE(TAG,
                     "FT2 work task did not stop within %ums; it retains ASIC buffer ownership",
                     (unsigned)OFFLINE_AGING_WORK_STOP_TIMEOUT_MS);
        } else {
            work_task_joined = true;
        }
    }

    bool work_task_stopped = !work_task_started || work_task_joined;
    if (asic_buffers_allocated && runtime_stopped && runtime_tasks_stopped && work_task_stopped) {
        offline_aging_free_active_jobs(state);
        factory_self_test_free_asic_buffers(state);
    } else if (asic_buffers_allocated) {
        ESP_LOGE(TAG, "FT2 runtime ended without full task synchronization; retain ASIC buffers");
    }

    offline_aging_persist_result(state, &cfg);
    ESP_LOGI(TAG, "FT2 judge task completed");
    return true;
}

static void offline_aging_task(GlobalState *state, bool manual_request)
{
    offline_aging_execute(state, manual_request);
}

bool offline_aging_run(GlobalState *state, bool manual_request)
{
    if (state == NULL) {
        return false;
    }

    esp_err_t err = final_test_service_start_task(state, offline_aging_task, manual_request);
    if (err != ESP_OK) {
        if (err == ESP_ERR_INVALID_STATE) {
            return true; // Existing judge owns the mode; never fall through to normal startup.
        }
        ESP_LOGE(TAG, "failed to create FT2 task");
        state->SELF_TEST_MODULE.is_active = true;
        state->SELF_TEST_MODULE.is_pt = false;
        state->SELF_TEST_MODULE.is_offline = true;
        (void)SYSTEM_init_runtime_peripherals(state);
        offline_aging_publish_init_failure(state, "judge_task_create=no_memory");
        return true; // Failure is a handled test result, not permission to start normal mining.
    }

    ESP_LOGI(TAG, "FT2 judge task created source=%s", manual_request ? "button" : "auto");
    return true;
}
