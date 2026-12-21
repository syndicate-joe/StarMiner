#ifndef FACTORY_COMMAND_QUERY_H_
#define FACTORY_COMMAND_QUERY_H_

#include <stdbool.h>
#include <stdint.h>

#include "cJSON.h"
#include "esp_err.h"
#include "global_state.h"

bool factory_command_query_execute(uint32_t tick, const char *cmd, void *root_ptr);
cJSON *factory_build_ft_result_param(GlobalState *state, bool *out_active);
cJSON *factory_build_ft2_result_param(void);
esp_err_t factory_build_temperature_history_param(uint32_t offset,
                                                  uint32_t limit,
                                                  cJSON **out_param);

#endif
