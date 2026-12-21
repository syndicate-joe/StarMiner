#ifndef ASIC_RESET_H_
#define ASIC_RESET_H_

esp_err_t asic_reset(void);
esp_err_t asic_reset_for_tuning(void);
esp_err_t asic_hold_reset_low(void);
esp_err_t asic_hold_reset_low_for_tuning(void);

#endif /* ASIC_RESET_H_ */
