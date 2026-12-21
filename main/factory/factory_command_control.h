#ifndef FACTORY_COMMAND_CONTROL_H_
#define FACTORY_COMMAND_CONTROL_H_

#include <stdbool.h>
#include <stdint.h>

bool factory_command_control_execute(uint32_t tick, const char *cmd, void *root_ptr);

#endif
