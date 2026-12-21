#ifndef FACTORY_COMMAND_QUERY_H_
#define FACTORY_COMMAND_QUERY_H_

#include <stdbool.h>
#include <stdint.h>

bool factory_command_query_execute(uint32_t tick, const char *cmd, void *root_ptr);

#endif
