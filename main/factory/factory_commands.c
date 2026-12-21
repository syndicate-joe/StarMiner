#include "esp_log.h"
#include "self_test/errcode.h"
#include "factory/factory_command_utils.h"
#include "factory/factory_commands.h"
#include "factory/factory_command_control.h"
#include "factory/factory_command_query.h"
#include "factory/factory_session.h"
void factory_commands_execute(uint32_t tick, const char *cmd, void *root_ptr)
{
    if (factory_session_results() == NULL || factory_session_get_global_state() == NULL) {
        ESP_LOGE("FACTORY_COMMANDS", "factory session not ready");
        factory_send_cmd_response(tick, cmd, false, ERR_INVALID_STATE, NULL);
        return;
    }

    if (factory_command_query_execute(tick, cmd, root_ptr)) {
        return;
    }

    if (factory_command_control_execute(tick, cmd, root_ptr)) {
        return;
    }

    factory_send_cmd_response(tick, cmd, false, ERR_UNSUPPORTED, NULL);
}
