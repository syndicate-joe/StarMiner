#ifndef MAIN_APP_VERSION_H_
#define MAIN_APP_VERSION_H_

#include <stddef.h>

const char *app_version_get_full(void);
void app_version_get(char *out, size_t out_size);

#endif /* MAIN_APP_VERSION_H_ */
