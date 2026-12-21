#ifndef STRATUM_TASK_H_
#define STRATUM_TASK_H_

#include <stdbool.h>
#include <stdint.h>

void stratum_task(void *pvParameters);
void stratum_close_connection(GlobalState * GLOBAL_STATE);
bool stratum_close_connection_for_upgrade(GlobalState *GLOBAL_STATE, uint32_t timeout_ms);

#endif
