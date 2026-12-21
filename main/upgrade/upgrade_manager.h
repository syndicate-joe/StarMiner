#ifndef UPGRADE_MANAGER_H_
#define UPGRADE_MANAGER_H_

#include <stdbool.h>
#include <stdint.h>

#include "cJSON.h"
#include "global_state.h"

typedef struct {
    char name[64];
    char build_time[32];
    char hw_version[32];
    char sdk_version[32];
    char app_version[32];
    char model[32];
    char project_name[64];
    char product_name[64];
    char url[192];
    char md5sum[64];
} upgrade_image_info_t;

bool upgrade_info_parse_from_update_response(cJSON *obj, upgrade_image_info_t *upgrade);
bool upgrade_info_parse_from_param(cJSON *param, upgrade_image_info_t *upgrade);
bool upgrade_info_should_apply(const upgrade_image_info_t *upgrade);

int upgrade_manager_trigger(GlobalState *global_state, const upgrade_image_info_t *upgrade);
bool upgrade_manager_is_busy(void);

#endif /* UPGRADE_MANAGER_H_ */
