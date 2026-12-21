#ifndef SN_EFUSE_H_
#define SN_EFUSE_H_

#include <stdbool.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SN_EFUSE_SN_LENGTH 19
#define SN_EFUSE_SN_BUFFER_SIZE (SN_EFUSE_SN_LENGTH + 1)

esp_err_t sn_efuse_normalize(const char *input, char out[SN_EFUSE_SN_BUFFER_SIZE]);
bool sn_efuse_is_valid(const char *sn);
esp_err_t sn_efuse_read(char out[SN_EFUSE_SN_BUFFER_SIZE]);
esp_err_t sn_efuse_program_once(const char *sn);
esp_err_t sn_efuse_sync_nvs(void);
esp_err_t sn_efuse_sync_boot(void);

#ifdef __cplusplus
}
#endif

#endif /* SN_EFUSE_H_ */
