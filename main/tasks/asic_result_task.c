#include <lwip/tcpip.h>

#include "system.h"
#include "work_queue.h"
#include "serial.h"
#include <string.h>
#include "esp_log.h"
#include "nvs_config.h"
#include "utils.h"
#include "stratum_task.h"
#include "hashrate_monitor_task.h"
#include "asic.h"
#include "voltage_tuning.h"

static const char *TAG = "asic_result";

void ASIC_result_task(void *pvParameters)
{
    GlobalState *GLOBAL_STATE = (GlobalState *)pvParameters;

    GLOBAL_STATE->ASIC_TASK_MODULE.result_task_running = true;

    while (1)
    {
        if (GLOBAL_STATE->SYSTEM_MODULE.sleep_mode_active) {
            ESP_LOGI(TAG, "Sleep mode active, asic result task exit");
            GLOBAL_STATE->ASIC_TASK_MODULE.result_task_running = false;
            vTaskDelete(NULL);
            return;
        }

        // Check if ASIC is initialized before trying to process work
        if (!GLOBAL_STATE->ASIC_initalized) {
            vTaskDelay(100 / portTICK_PERIOD_MS);
            continue;
        }
        
        if (!ASIC_io_enter()) {
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }
        // Keep returned jobs/register data protected until this response is fully consumed.
        do {
            task_result *asic_result = ASIC_process_work(GLOBAL_STATE);

            if (asic_result == NULL)
            {
                break;
            }

            if (asic_result->register_type != REGISTER_INVALID) {
                hashrate_monitor_register_read(GLOBAL_STATE, asic_result->register_type, asic_result->asic_nr, asic_result->value);
                break;
            }

            uint8_t job_id = asic_result->job_id;

            if (GLOBAL_STATE->valid_jobs[job_id] == 0)
            {
                ESP_LOGW(TAG, "Invalid job nonce found, 0x%02X", job_id);
                break;
            }

            bm_job *active_job = GLOBAL_STATE->ASIC_TASK_MODULE.active_jobs[job_id];
            if (active_job == NULL) {
                ESP_LOGW(TAG, "Active job missing for nonce, job_id=0x%02X", job_id);
                break;
            }
            // check the nonce difficulty
            double nonce_diff = test_nonce_value(active_job, asic_result->nonce, asic_result->rolled_version);
            voltage_tuning_record_nonce(GLOBAL_STATE, nonce_diff);

            // Screening (including old pool nonces), FT2 and local startup work
            // never submit shares. Aging measurements still use ASIC registers.
            if (!voltage_tuning_ready(GLOBAL_STATE) || GLOBAL_STATE->SELF_TEST_MODULE.is_offline ||
                (active_job->jobid && strcmp(active_job->jobid, "startup-offline") == 0)) break;

            //log the ASIC response
            ESP_LOGI(TAG, "ID: %s, ASIC nr: %d, ver: %08" PRIX32 " Nonce %08" PRIX32 " diff %.1f of %ld.", active_job->jobid, asic_result->asic_nr, asic_result->rolled_version, asic_result->nonce, nonce_diff, active_job->pool_diff);

            if (nonce_diff >= active_job->pool_diff)
            {
                char * user = GLOBAL_STATE->SYSTEM_MODULE.is_using_fallback ? GLOBAL_STATE->SYSTEM_MODULE.fallback_pool_user : GLOBAL_STATE->SYSTEM_MODULE.pool_user;
                int ret = -1;
                bool had_transport = false;

                pthread_mutex_lock(&GLOBAL_STATE->transport_lock);
                if (GLOBAL_STATE->transport != NULL) {
                    had_transport = true;
                    ret = STRATUM_V1_submit_share(
                        GLOBAL_STATE->transport,
                        GLOBAL_STATE->send_uid++,
                        user,
                        active_job->jobid,
                        active_job->extranonce2,
                        active_job->ntime,
                        asic_result->nonce,
                        asic_result->rolled_version ^ active_job->version);
                }
                pthread_mutex_unlock(&GLOBAL_STATE->transport_lock);

                if (!had_transport) {
                    ESP_LOGW(TAG, "Unable to write share to socket. No active transport.");
                } else if (ret < 0) {
                    ESP_LOGI(TAG, "Unable to write share to socket. Closing connection. Ret: %d (errno %d: %s)", ret, errno, strerror(errno));
                    stratum_close_connection(GLOBAL_STATE);
                }
            }

            SYSTEM_notify_found_nonce(GLOBAL_STATE, nonce_diff, job_id, asic_result->nonce, asic_result->rolled_version);
        } while (0);
        ASIC_io_exit();
    }
}
