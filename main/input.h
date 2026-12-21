#ifndef INPUT_H_
#define INPUT_H_

#include <stdbool.h>
#include "esp_err.h"

esp_err_t input_init(void (*button_short_clicked_cb)(void), void (*button_long_pressed_cb)(void));
void input_set_callbacks(void (*button_short_clicked_cb)(void), void (*button_long_pressed_cb)(void));
void input_suppress_current_click(void);
bool input_is_pressed(void);
bool input_is_idle(void);
bool input_is_initialized(void);
esp_err_t input_deinit_for_upgrade(void);

#endif /* INPUT_H_ */
