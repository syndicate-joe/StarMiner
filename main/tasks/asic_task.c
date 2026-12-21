#include "system.h"
#include "work_queue.h"
#include "serial.h"
#include <string.h>
#include "esp_log.h"
#include "esp_heap_caps.h"

#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "asic.h"
#include "voltage_tuning.h"

static const char *TAG = "asic_task";

// static bm_job ** active_jobs; is required to keep track of the active jobs since the

void ASIC_task(void *pvParameters)
{
    GlobalState *GLOBAL_STATE = (GlobalState *)pvParameters;

    // ASIC initialization already allocated buffers and sent the first offline work.
    if (!GLOBAL_STATE->ASIC_TASK_MODULE.semaphore)
        GLOBAL_STATE->ASIC_TASK_MODULE.semaphore = xSemaphoreCreateBinary();
    if (!GLOBAL_STATE->ASIC_TASK_MODULE.semaphore || !GLOBAL_STATE->ASIC_TASK_MODULE.active_jobs ||
        !GLOBAL_STATE->valid_jobs) {
        ESP_LOGE(TAG, "ASIC work buffers unavailable");
        vTaskDelete(NULL);
        return;
    }

    double asic_job_frequency_ms = ASIC_get_asic_job_frequency_ms(GLOBAL_STATE);

    ESP_LOGI(TAG, "ASIC Job Interval: %.2f ms", asic_job_frequency_ms);
    ESP_LOGI(TAG, "ASIC Ready!");

    while (1)
    {
        if (GLOBAL_STATE->SYSTEM_MODULE.sleep_mode_active) {
            ESP_LOGI(TAG, "Sleep mode active, asic task exit");
            vTaskDelete(NULL);
            return;
        }

        // Check if ASIC is initialized before trying to send work
        if (!GLOBAL_STATE->ASIC_initalized || !voltage_tuning_ready(GLOBAL_STATE)) {
            vTaskDelay(100 / portTICK_PERIOD_MS);
            continue;
        }
        
        bm_job *next_bm_job = (bm_job *)queue_dequeue(&GLOBAL_STATE->ASIC_jobs_queue);
        if (!next_bm_job) continue;
    
        //(*GLOBAL_STATE->ASIC_functions.send_work_fn)(GLOBAL_STATE, next_bm_job); // send the job to the ASIC
        if (!GLOBAL_STATE->ASIC_initalized || !ASIC_send_work(GLOBAL_STATE, next_bm_job))
            free_bm_job(next_bm_job);

        // Time to execute the above code is ~0.3ms
        // Delay for ASIC(s) to finish the job
        //vTaskDelay((asic_job_frequency_ms - 0.3) / portTICK_PERIOD_MS);
        xSemaphoreTake(GLOBAL_STATE->ASIC_TASK_MODULE.semaphore, asic_job_frequency_ms / portTICK_PERIOD_MS);
    }
}
