#include "app_version.h"

#include <stdbool.h>
#include <ctype.h>
#include <string.h>

#include "esp_ota_ops.h"

const char *app_version_get_full(void)
{
    const esp_app_desc_t *desc = esp_app_get_description();
    return (desc && desc->version[0] != '\0') ? desc->version : "";
}

void app_version_get(char *out, size_t out_size)
{
    const char *full = app_version_get_full();
    size_t len;

    if (!out || out_size == 0) {
        return;
    }

    out[0] = '\0';
    if (!full) {
        return;
    }

    len = strlen(full);
    while (len > 0 && isspace((unsigned char)full[len - 1])) {
        len--;
    }

    if (len > 0) {
        for (size_t i = 0; i + 3 < len; i++) {
            if (full[i] != '-') {
                continue;
            }

            size_t count_start = i + 1;
            size_t count_end = count_start;
            while (count_end < len && isdigit((unsigned char)full[count_end])) {
                count_end++;
            }

            if (count_end == count_start || count_end + 2 >= len ||
                full[count_end] != '-' || full[count_end + 1] != 'g') {
                continue;
            }

            size_t hash_start = count_end + 2;
            size_t hash_end = hash_start;
            while (hash_end < len && isxdigit((unsigned char)full[hash_end])) {
                hash_end++;
            }

            if (hash_end == hash_start) {
                continue;
            }

            len = i;
            break;
        }
    }

    if (len >= out_size) {
        len = out_size - 1;
    }

    memcpy(out, full, len);
    out[len] = '\0';
}
