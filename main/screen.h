#ifndef SCREEN_H_
#define SCREEN_H_

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

#define SCREEN_DISPLAY_TEXT_MAX_CHARS 32U
#define SCREEN_DISPLAY_TEXT_MAX_BYTES (SCREEN_DISPLAY_TEXT_MAX_CHARS * 4U)

/* Up to 32 supported UTF-8 characters on one line. Empty text cancels;
 * timeout_s=0 keeps it visible. Nonempty text must contain a visible glyph. */
esp_err_t screen_display_text(const char *text, uint32_t timeout_s);

typedef enum {
    SCREEN_BOOT_MODE_PT = 0,
    SCREEN_BOOT_MODE_FT2,
    SCREEN_BOOT_MODE_CANCEL,
    SCREEN_BOOT_MODE_COUNT,
} screen_boot_mode_t;

esp_err_t screen_start(void * pvParameters);
esp_err_t screen_deinit_for_upgrade(void);
screen_boot_mode_t screen_select_boot_mode(void *pvParameters);
void screen_button_press(void);

#endif /* SCREEN_H_ */
