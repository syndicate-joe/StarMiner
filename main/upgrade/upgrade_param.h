#ifndef UPGRADE_PARAM_H_
#define UPGRADE_PARAM_H_

#include "global_state.h"
#include "upgrade/upgrade_manager.h"

int upgrade_perform_https_param_with_md5_range(GlobalState *global_state, const upgrade_image_info_t *upgrade);
int upgrade_perform_param(GlobalState *global_state, const upgrade_image_info_t *upgrade);

#endif /* UPGRADE_PARAM_H_ */
