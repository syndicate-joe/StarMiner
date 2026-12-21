#ifndef OFFLINE_AGING_SERVICE_H_
#define OFFLINE_AGING_SERVICE_H_

#include <stdbool.h>

#include "global_state.h"

bool offline_aging_auto_required(void);
bool offline_aging_run(GlobalState *state, bool manual_request);

#endif
