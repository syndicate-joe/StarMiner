#ifndef FACTORY_COMMANDS_H_
#define FACTORY_COMMANDS_H_

#include <stdint.h>

void factory_commands_execute(uint32_t tick, const char *cmd, void *root);

#endif
