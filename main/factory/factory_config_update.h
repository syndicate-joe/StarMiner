#ifndef FACTORY_CONFIG_UPDATE_H_
#define FACTORY_CONFIG_UPDATE_H_

#include <stddef.h>

#include "cJSON.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Validate and asynchronously persist a partial FT2 configuration object.
 *
 * applied may be an array and skipped may be an object to collect the HTTP
 * per-field result. Passing NULL for both preserves the serial command's
 * legacy response format. The function only writes NVS; it never mutates an
 * active SelfTestModule.
 */
size_t factory_apply_ft2_config_json(const cJSON *param, cJSON *applied, cJSON *skipped);

#ifdef __cplusplus
}
#endif

#endif
