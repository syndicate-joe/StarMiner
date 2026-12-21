#pragma once

#include "esp_err.h"

esp_err_t power_profile_detect(void);
const char *power_profile_get(void);
