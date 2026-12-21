#include <stdio.h>
#include <math.h>
#include "esp_log.h"
#include "esp_check.h"

#include "i2c_bitaxe.h"
#include "EMC2101.h"

static const char * TAG = "EMC2101";

#if CONFIG_EMC2101_700HZ_PWM || CONFIG_EMC2101_5K8_PWM || CONFIG_EMC2101_7K2_PWM
#define EMC2101_PWM_FREQ_CODE_700HZ 0x01
#define EMC2101_PWM_FREQ_CODE_5K8HZ 0x1F
#define EMC2101_PWM_FREQ_CODE_7K2HZ 0x19
#define EMC2101_HIGH_PWM_CLOCK_HZ 360000
#define EMC2101_LOW_PWM_CLOCK_HZ 1400

#if CONFIG_EMC2101_700HZ_PWM
#define EMC2101_SELECTED_PWM_FREQ_CODE EMC2101_PWM_FREQ_CODE_700HZ
#define CTF2301B_SELECTED_PWM_FREQ_CODE CTF2301B_PWM_FREQ_CODE_700HZ
#define EMC2101_SELECTED_PWM_MODE_NAME "700Hz"
#define EMC2101_SELECTED_PWM_CLOCK_HZ EMC2101_LOW_PWM_CLOCK_HZ
#define EMC2101_SELECTED_PWM_CONFIG (EMC2101_DIRECT_PWM_CONFIG | 0x08)
#elif CONFIG_EMC2101_5K8_PWM
#define EMC2101_SELECTED_PWM_FREQ_CODE EMC2101_PWM_FREQ_CODE_5K8HZ
#define CTF2301B_SELECTED_PWM_FREQ_CODE CTF2301B_PWM_FREQ_CODE_5K8HZ
#define EMC2101_SELECTED_PWM_MODE_NAME "5.8kHz"
#define EMC2101_SELECTED_PWM_CLOCK_HZ EMC2101_HIGH_PWM_CLOCK_HZ
#define EMC2101_SELECTED_PWM_CONFIG EMC2101_DIRECT_PWM_CONFIG
#else
#define EMC2101_SELECTED_PWM_FREQ_CODE EMC2101_PWM_FREQ_CODE_7K2HZ
#define CTF2301B_SELECTED_PWM_FREQ_CODE CTF2301B_PWM_FREQ_CODE_7K2HZ
#define EMC2101_SELECTED_PWM_MODE_NAME "7.2kHz"
#define EMC2101_SELECTED_PWM_CLOCK_HZ EMC2101_HIGH_PWM_CLOCK_HZ
#define EMC2101_SELECTED_PWM_CONFIG EMC2101_DIRECT_PWM_CONFIG
#endif
#endif
static const uint8_t EMC2101_DIRECT_PWM_CONFIG = 0x23;
static const uint8_t EMC2101_LEGACY_FAN_SETTING_MAX = 63;
#if !(CONFIG_EMC2101_700HZ_PWM || CONFIG_EMC2101_5K8_PWM || CONFIG_EMC2101_7K2_PWM)
static const uint8_t EMC2101_DEFAULT_PWM_EFFECTIVE_SETTING_MAX = 0x17 * 2;
#endif

static i2c_master_dev_handle_t emc2101_dev_handle;
static bool local_temp_ready;

static int temp_offset;

static emc2101_chip_type_t chip_type = CHIP_EMC2101;

static esp_err_t ctf2301b_log_registers(const char *stage)
{
    uint8_t reg_00 = 0;
    uint8_t reg_01 = 0;
    uint8_t reg_02 = 0;
    uint8_t reg_03_first = 0;
    uint8_t reg_10 = 0;
    uint8_t reg_11 = 0;
    uint8_t reg_16 = 0;
    uint8_t reg_19 = 0;
    uint8_t reg_21 = 0;
    uint8_t reg_31 = 0;
    uint8_t reg_32 = 0;
    uint8_t reg_45 = 0;
    uint8_t fan_config = 0;
    uint8_t fan_setting = 0;
    uint8_t pwm_freq = 0;
    uint8_t tach_lsb = 0;
    uint8_t tach_msb = 0;

    ESP_RETURN_ON_ERROR(i2c_bitaxe_register_read(emc2101_dev_handle, 0x00, &reg_00, 1), TAG, "Failed to read CTF2301B reg00");
    ESP_RETURN_ON_ERROR(i2c_bitaxe_register_read(emc2101_dev_handle, 0x01, &reg_01, 1), TAG, "Failed to read CTF2301B reg01");
    ESP_RETURN_ON_ERROR(i2c_bitaxe_register_read(emc2101_dev_handle, 0x02, &reg_02, 1), TAG, "Failed to read CTF2301B reg02");
    ESP_RETURN_ON_ERROR(i2c_bitaxe_register_read(emc2101_dev_handle, 0x03, &reg_03_first, 1), TAG, "Failed to read CTF2301B reg03");
    ESP_RETURN_ON_ERROR(i2c_bitaxe_register_read(emc2101_dev_handle, 0x10, &reg_10, 1), TAG, "Failed to read CTF2301B reg10");
    ESP_RETURN_ON_ERROR(i2c_bitaxe_register_read(emc2101_dev_handle, 0x11, &reg_11, 1), TAG, "Failed to read CTF2301B reg11");
    ESP_RETURN_ON_ERROR(i2c_bitaxe_register_read(emc2101_dev_handle, 0x16, &reg_16, 1), TAG, "Failed to read CTF2301B reg16");
    ESP_RETURN_ON_ERROR(i2c_bitaxe_register_read(emc2101_dev_handle, 0x19, &reg_19, 1), TAG, "Failed to read CTF2301B reg19");
    ESP_RETURN_ON_ERROR(i2c_bitaxe_register_read(emc2101_dev_handle, 0x21, &reg_21, 1), TAG, "Failed to read CTF2301B reg21");
    ESP_RETURN_ON_ERROR(i2c_bitaxe_register_read(emc2101_dev_handle, 0x31, &reg_31, 1), TAG, "Failed to read CTF2301B reg31");
    ESP_RETURN_ON_ERROR(i2c_bitaxe_register_read(emc2101_dev_handle, 0x32, &reg_32, 1), TAG, "Failed to read CTF2301B reg32");
    ESP_RETURN_ON_ERROR(i2c_bitaxe_register_read(emc2101_dev_handle, 0x45, &reg_45, 1), TAG, "Failed to read CTF2301B reg45");
    ESP_RETURN_ON_ERROR(i2c_bitaxe_register_read(emc2101_dev_handle, EMC2101_FAN_CONFIG, &fan_config, 1), TAG, "Failed to read CTF2301B reg4A");
    ESP_RETURN_ON_ERROR(i2c_bitaxe_register_read(emc2101_dev_handle, EMC2101_REG_FAN_SETTING, &fan_setting, 1), TAG, "Failed to read CTF2301B reg4C");
    ESP_RETURN_ON_ERROR(i2c_bitaxe_register_read(emc2101_dev_handle, EMC2101_PWM_FREQ, &pwm_freq, 1), TAG, "Failed to read CTF2301B reg4D");
    ESP_RETURN_ON_ERROR(i2c_bitaxe_register_read(emc2101_dev_handle, EMC2101_TACH_LSB, &tach_lsb, 1), TAG, "Failed to read CTF2301B tach LSB");
    ESP_RETURN_ON_ERROR(i2c_bitaxe_register_read(emc2101_dev_handle, EMC2101_TACH_MSB, &tach_msb, 1), TAG, "Failed to read CTF2301B tach MSB");

    uint16_t tach = (uint16_t)tach_lsb | ((uint16_t)tach_msb << 8);
    uint16_t rpm = tach == 0 ? 0 : (uint16_t)(EMC2101_FAN_RPM_NUMERATOR / tach);
    float internal_temp_c = (float)reg_00 + temp_offset;
    uint16_t external_temp_raw = ((uint16_t)reg_01 << 8) | reg_10;
    int16_t external_temp_value = (int16_t)(external_temp_raw >> 5);
    if (external_temp_value & 0x0400) {
        external_temp_value |= (int16_t)0xF800;
    }
    float external_temp_c = ((float)external_temp_value / 8.0f) + temp_offset;

    ESP_LOGI(TAG,
             "[FAN_DBG] %s chip=CTF2301B reg00=0x%02X reg01=0x%02X reg02=0x%02X reg03=0x%02X reg10=0x%02X reg11=0x%02X reg16=0x%02X reg19=0x%02X reg21=0x%02X reg31=0x%02X reg32=0x%02X reg45=0x%02X fan_cfg(0x4A)=0x%02X fan_setting(0x4C)=0x%02X pwm_freq(0x4D)=0x%02X tach=0x%04X rpm=%u temp_internal_raw=0x%02X temp_internal_c=%.3f temp_remote_raw=0x%04X temp_remote_c=%.3f",
             stage,
             reg_00,
             reg_01,
             reg_02,
             reg_03_first,
             reg_10,
             reg_11,
             reg_16,
             reg_19,
             reg_21,
             reg_31,
             reg_32,
             reg_45,
             fan_config,
             fan_setting,
             pwm_freq,
             tach,
             rpm,
             reg_00,
             internal_temp_c,
             external_temp_raw,
             external_temp_c);
    return ESP_OK;
}



#if CONFIG_EMC2101_700HZ_PWM || CONFIG_EMC2101_5K8_PWM || CONFIG_EMC2101_7K2_PWM
static uint8_t fan_effective_setting_max = EMC2101_LEGACY_FAN_SETTING_MAX;

static uint32_t emc2101_pwm_frequency_hz(uint32_t pwm_clock_hz, uint8_t pwm_freq_reg)
{
    return pwm_clock_hz / (2 * (uint32_t)pwm_freq_reg);
}

static uint8_t emc2101_effective_setting_max(uint8_t pwm_freq_reg)
{
    uint16_t setting_max = (uint16_t)pwm_freq_reg * 2;
    return setting_max > EMC2101_LEGACY_FAN_SETTING_MAX ? EMC2101_LEGACY_FAN_SETTING_MAX : (uint8_t)setting_max;
}
#endif

/**
 * @brief Initialize the EMC2101 sensor.
 *
 * @return esp_err_t ESP_OK on success, or an error code on failure.
 */
esp_err_t EMC2101_init(int temp_offset_param)
{
    local_temp_ready = false;
    ESP_LOGI(TAG, "Initializing EMC2101 (Temperature offset: %d° C)", temp_offset_param);

    temp_offset = temp_offset_param;

    if (i2c_bitaxe_add_device(EMC2101_I2CADDR_DEFAULT, &emc2101_dev_handle, TAG) != ESP_OK) {
        ESP_LOGE(TAG, "Failed to add device");
        return ESP_FAIL;
    }

    // Read chip ID to detect chip type
    uint8_t chip_id = 0, mfg_id = 0;
    i2c_bitaxe_register_read(emc2101_dev_handle, CTF2301B_REG_CHIP_ID, &chip_id, 1);
    i2c_bitaxe_register_read(emc2101_dev_handle, CTF2301B_REG_MFG_ID, &mfg_id, 1);

    if (chip_id == CTF2301B_CHIP_ID && mfg_id == CTF2301B_MFG_ID) {
        chip_type = CHIP_CTF2301B;
        ESP_LOGI(TAG, "Detected CTF2301B (ChipID=0x%02X, MfgID=0x%02X)", chip_id, mfg_id);
    } else {
        chip_type = CHIP_EMC2101;
        ESP_LOGI(TAG, "Detected EMC2101 (ChipID=0x%02X, MfgID=0x%02X)", chip_id, mfg_id);
    }

    // set the TACH input
    ESP_RETURN_ON_ERROR(i2c_bitaxe_register_write_byte(emc2101_dev_handle, EMC2101_REG_CONFIG, 0x04), TAG, "Failed to set TACH input");


#if CONFIG_EMC2101_700HZ_PWM || CONFIG_EMC2101_5K8_PWM || CONFIG_EMC2101_7K2_PWM
    if (chip_type == CHIP_CTF2301B) {
        uint8_t enhanced_config = 0;
        uint32_t target_pwm_hz = emc2101_pwm_frequency_hz(EMC2101_SELECTED_PWM_CLOCK_HZ, CTF2301B_SELECTED_PWM_FREQ_CODE);
        fan_effective_setting_max = emc2101_effective_setting_max(CTF2301B_SELECTED_PWM_FREQ_CODE);

        ESP_RETURN_ON_ERROR(i2c_bitaxe_register_read(emc2101_dev_handle, CTF2301B_REG_ENHANCED_CONFIG, &enhanced_config, 1), TAG, "Failed to read CTF2301B enhanced config");
        enhanced_config &= ~CTF2301B_ENHANCED_CONFIG_PHR;
        ESP_LOGI(TAG,
                 "Configuring CTF2301B fan PWM: mode=%s freq_code=0x%02X config=0x%02X target=%luHz high_resolution=disabled setting_max=%u",
                 EMC2101_SELECTED_PWM_MODE_NAME,
                 CTF2301B_SELECTED_PWM_FREQ_CODE,
                 EMC2101_SELECTED_PWM_CONFIG,
                 target_pwm_hz,
                 fan_effective_setting_max);


        uint8_t reg_config = 0;
        ESP_RETURN_ON_ERROR(i2c_bitaxe_register_read(emc2101_dev_handle, EMC2101_REG_CONFIG, &reg_config, 1), TAG, "Failed to read config reg");
        ESP_LOGI(TAG, "Set register 0x19 to 0x7F to attempt to maximize fan speed in legacy mode, reg_config=0x%02X", reg_config);
        ESP_RETURN_ON_ERROR(i2c_bitaxe_register_write_byte(emc2101_dev_handle, EMC2101_REG_CONFIG, reg_config | 0x02), TAG, "Failed to configure fan settings reg03");
        ESP_RETURN_ON_ERROR(i2c_bitaxe_register_write_byte(emc2101_dev_handle, 0x19, 0x7F), TAG, "Failed to configure fan settings reg19");
        ESP_RETURN_ON_ERROR(i2c_bitaxe_register_write_byte(emc2101_dev_handle, EMC2101_REG_CONFIG, reg_config), TAG, "Failed to configure fan settings reg03");
        ESP_RETURN_ON_ERROR(i2c_bitaxe_register_write_byte(emc2101_dev_handle, 0x21, 0x02), TAG, "Failed to configure fan settings reg21");

        ESP_RETURN_ON_ERROR(i2c_bitaxe_register_write_byte(emc2101_dev_handle, CTF2301B_REG_ENHANCED_CONFIG, enhanced_config), TAG, "Failed to disable CTF2301B PWM high resolution");
        ESP_RETURN_ON_ERROR(i2c_bitaxe_register_write_byte(emc2101_dev_handle, EMC2101_PWM_FREQ, CTF2301B_SELECTED_PWM_FREQ_CODE), TAG, "Failed to set CTF2301B PWM frequency");
        ESP_RETURN_ON_ERROR(i2c_bitaxe_register_write_byte(emc2101_dev_handle, EMC2101_FAN_CONFIG, EMC2101_SELECTED_PWM_CONFIG), TAG, "Failed to configure CTF2301B fan settings");
    } else {
        uint32_t target_pwm_hz = emc2101_pwm_frequency_hz(EMC2101_SELECTED_PWM_CLOCK_HZ, EMC2101_SELECTED_PWM_FREQ_CODE);
        fan_effective_setting_max = emc2101_effective_setting_max(EMC2101_SELECTED_PWM_FREQ_CODE);

        ESP_LOGI(TAG,
                 "Configuring EMC2101 fan PWM: mode=%s freq_code=0x%02X config=0x%02X target=%luHz setting_max=%u",
                 EMC2101_SELECTED_PWM_MODE_NAME,
                 EMC2101_SELECTED_PWM_FREQ_CODE,
                 EMC2101_SELECTED_PWM_CONFIG,
                 target_pwm_hz,
                 fan_effective_setting_max);
        ESP_RETURN_ON_ERROR(i2c_bitaxe_register_write_byte(emc2101_dev_handle, EMC2101_PWM_FREQ, EMC2101_SELECTED_PWM_FREQ_CODE), TAG, "Failed to set PWM frequency");
        ESP_RETURN_ON_ERROR(i2c_bitaxe_register_write_byte(emc2101_dev_handle, EMC2101_FAN_CONFIG, EMC2101_SELECTED_PWM_CONFIG), TAG, "Failed to configure fan settings");
    }
#else
    ESP_LOGI(TAG,
             "Configuring EMC2101-compatible fan PWM: legacy default frequency config=0x%02X setting_max=%u",
             EMC2101_DIRECT_PWM_CONFIG,
             EMC2101_LEGACY_FAN_SETTING_MAX);
    ESP_RETURN_ON_ERROR(i2c_bitaxe_register_write_byte(emc2101_dev_handle, EMC2101_FAN_CONFIG, EMC2101_DIRECT_PWM_CONFIG), TAG, "Failed to configure fan settings");

    if (chip_type == CHIP_CTF2301B) {
        uint8_t reg_config = 0;
        ESP_RETURN_ON_ERROR(i2c_bitaxe_register_read(emc2101_dev_handle, EMC2101_REG_CONFIG, &reg_config, 1), TAG, "Failed to read config reg");
        ESP_LOGI(TAG, "Set register 0x19 to 0x7F to attempt to maximize fan speed in legacy mode, reg_config=0x%02X", reg_config);
        ESP_RETURN_ON_ERROR(i2c_bitaxe_register_write_byte(emc2101_dev_handle, EMC2101_REG_CONFIG, reg_config | 0x02), TAG, "Failed to configure fan settings reg03");
        ESP_RETURN_ON_ERROR(i2c_bitaxe_register_write_byte(emc2101_dev_handle, 0x19, 0x7F), TAG, "Failed to configure fan settings reg19");
        ESP_RETURN_ON_ERROR(i2c_bitaxe_register_write_byte(emc2101_dev_handle, EMC2101_REG_CONFIG, reg_config), TAG, "Failed to configure fan settings reg03");
        ESP_RETURN_ON_ERROR(i2c_bitaxe_register_write_byte(emc2101_dev_handle, 0x21, 0x02), TAG, "Failed to configure fan settings reg21");
        /*
        ESP_RETURN_ON_ERROR(i2c_bitaxe_register_write_byte(emc2101_dev_handle, 0x03, 0x86), TAG, "Failed to configure fan settings reg03");
        ESP_RETURN_ON_ERROR(i2c_bitaxe_register_write_byte(emc2101_dev_handle, 0x19, 0x7F), TAG, "Failed to configure fan settings reg19");
        ESP_RETURN_ON_ERROR(i2c_bitaxe_register_write_byte(emc2101_dev_handle, 0x03, 0x84), TAG, "Failed to configure fan settings reg03");
        ESP_RETURN_ON_ERROR(i2c_bitaxe_register_write_byte(emc2101_dev_handle, 0x21, 0x02), TAG, "Failed to configure fan settings reg21");
        ESP_RETURN_ON_ERROR(i2c_bitaxe_register_write_byte(emc2101_dev_handle, 0x11, 0xFB), TAG, "Failed to configure fan settings reg11");
        */
    }
#endif


    // We're using default filtering and conversion, no need to set them again.
    // //set filtering
    // ESP_ERROR_CHECK(i2c_bitaxe_register_write_byte(emc2101_dev_handle, EMC2101_TEMP_FILTER, EMC2101_DEFAULT_FILTER));

    // //set conversion rate
    // ESP_ERROR_CHECK(i2c_bitaxe_register_write_byte(emc2101_dev_handle, EMC2101_REG_DATA_RATE, EMC2101_DEFAULT_DATARATE));

    local_temp_ready = true;
    return ESP_OK;
}

esp_err_t EMC2101_set_ideality_factor(uint8_t ideality){
    if (chip_type == CHIP_CTF2301B) {
        // CTF2301B: NC Factor table differs from EMC2101
        // 0x24(eta=1.0319) -> 0x08(eta=1.0356) closest match
        uint8_t nc_value = (ideality == 0x24) ? 0x08 : ideality;
        ESP_RETURN_ON_ERROR(i2c_bitaxe_register_write_byte(emc2101_dev_handle, CTF2301B_REG_NC, nc_value), TAG, "Failed to set NC factor");
    } else {
        // EMC2101: Write directly
        ESP_RETURN_ON_ERROR(i2c_bitaxe_register_write_byte(emc2101_dev_handle, EMC2101_IDEALITY_FACTOR, ideality), TAG, "Failed to set ideality factor");
    }
    return ESP_OK;
}

esp_err_t EMC2101_set_beta_compensation(uint8_t beta){
    if (chip_type == CHIP_CTF2301B) {
        // CTF2301B: Write 0x30, 0x00 to disable TruTCRIT compensation
        ESP_RETURN_ON_ERROR(i2c_bitaxe_register_write_byte(emc2101_dev_handle, CTF2301B_REG_BETA, beta), TAG, "Failed to disable beta compensation for CTF2301B");
    } else {
        // EMC2101: Write the passed parameter
        ESP_RETURN_ON_ERROR(i2c_bitaxe_register_write_byte(emc2101_dev_handle, EMC2101_BETA_COMPENSATION, beta), TAG, "Failed to set beta compensation");
    }
    return ESP_OK;
}

// takes a fan speed percent
esp_err_t EMC2101_set_fan_speed(float percent)
{
    uint8_t speed;

#if CONFIG_EMC2101_700HZ_PWM || CONFIG_EMC2101_5K8_PWM || CONFIG_EMC2101_7K2_PWM
    if (percent < 0.0f) {
        percent = 0.0f;
    } else if (percent > 1.0f) {
        percent = 1.0f;
    }

    speed = (uint8_t) ((fan_effective_setting_max * percent) + 0.5f);
#else
    speed = (uint8_t) (EMC2101_LEGACY_FAN_SETTING_MAX * percent);
#endif
    ESP_RETURN_ON_ERROR(i2c_bitaxe_register_write_byte(emc2101_dev_handle, EMC2101_REG_FAN_SETTING, speed), TAG, "Failed to set fan speed");
    return ESP_OK;
}

esp_err_t EMC2101_set_factory_fan_speed(float percent)
{
    uint8_t speed;

#if CONFIG_EMC2101_700HZ_PWM || CONFIG_EMC2101_5K8_PWM || CONFIG_EMC2101_7K2_PWM
    if (percent < 0.0f) {
        percent = 0.0f;
    } else if (percent > 1.0f) {
        percent = 1.0f;
    }

    speed = (uint8_t) ((fan_effective_setting_max * percent) + 0.5f);
#else
    speed = (uint8_t) (EMC2101_DEFAULT_PWM_EFFECTIVE_SETTING_MAX * percent);
#endif
    ESP_RETURN_ON_ERROR(i2c_bitaxe_register_write_byte(emc2101_dev_handle, EMC2101_REG_FAN_SETTING, speed), TAG, "Failed to set factory fan speed");
    return ESP_OK;
}

// RPM = 5400000/reading
uint16_t EMC2101_get_fan_speed(void)
{
    uint8_t tach_lsb = 0, tach_msb = 0;
    uint16_t reading;
    uint16_t RPM;
    esp_err_t err;

    err = i2c_bitaxe_register_read(emc2101_dev_handle, EMC2101_TACH_LSB, &tach_lsb, 1);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to read fan speed LSB: %s", esp_err_to_name(err));
        return 0;
    }
    
    err = i2c_bitaxe_register_read(emc2101_dev_handle, EMC2101_TACH_MSB, &tach_msb, 1);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to read fan speed MSB: %s", esp_err_to_name(err));
        return 0;
    }

    // ESP_LOGI(TAG, "Raw Fan Speed = %02X %02X", tach_msb, tach_lsb);

    reading = tach_lsb | (tach_msb << 8);
    RPM = 5400000 / reading;

    // ESP_LOGI(TAG, "Fan Speed = %d RPM", RPM);
    if (RPM == 82) {
        return 0;
    }
    return RPM;
}

float EMC2101_get_external_temp(void)
{
    uint8_t temp_msb = 0, temp_lsb = 0;
    uint16_t reading;
    esp_err_t err;

    err = i2c_bitaxe_register_read(emc2101_dev_handle, EMC2101_EXTERNAL_TEMP_MSB, &temp_msb, 1);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to read external temperature MSB: %s", esp_err_to_name(err));
        return -1;
    }
    
    err = i2c_bitaxe_register_read(emc2101_dev_handle, EMC2101_EXTERNAL_TEMP_LSB, &temp_lsb, 1);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to read external temperature LSB: %s", esp_err_to_name(err));
        return -1;
    }
    
    // Combine MSB and LSB, and then right shift to get 11 bits
    reading = (temp_msb << 8) | temp_lsb;
    reading >>= 5;  // Now, `reading` contains an 11-bit signed value

    // Cast `reading` to a signed 16-bit integer
    int16_t signed_reading = (int16_t)reading;

    // If the 11th bit (sign bit in 11-bit data) is set, extend the sign
    if (signed_reading & 0x0400) {
        signed_reading |= 0xF800;  // Set upper bits to extend the sign
    }

    if (signed_reading == EMC2101_TEMP_FAULT_OPEN_CIRCUIT) {
        ESP_LOGE(TAG, "EMC2101 TEMP_FAULT_OPEN_CIRCUIT: %04X", signed_reading);
    }
    if (signed_reading == EMC2101_TEMP_FAULT_SHORT) {
        ESP_LOGE(TAG, "EMC2101 TEMP_FAULT_SHORT: %04X", signed_reading);
    }

    // Convert the signed reading to temperature in Celsius
    float result = (float)signed_reading / 8.0;

    return result + temp_offset;
}

float EMC2101_get_internal_temp(void)
{
    uint8_t temp = 0;
    esp_err_t err;
    
    err = i2c_bitaxe_register_read(emc2101_dev_handle, EMC2101_INTERNAL_TEMP, &temp, 1);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to read internal temperature: %s", esp_err_to_name(err));
        return -1;
    }
    return (float) temp + temp_offset;
}

float EMC2101_get_ambient_temp(void)
{
    uint8_t msb = 0, lsb = 0;
    if (!local_temp_ready ||
        i2c_bitaxe_register_read(emc2101_dev_handle, EMC2101_INTERNAL_TEMP, &msb, 1) != ESP_OK) {
        return NAN;
    }
    if (chip_type == CHIP_CTF2301B &&
        i2c_bitaxe_register_read(emc2101_dev_handle, CTF2301B_LOCAL_TEMP_LSB, &lsb, 1) != ESP_OK) {
        return NAN;
    }
    // Local die temperature has its own calibration; do not apply the ASIC offset.
    return (float)(int8_t)msb + (float)(lsb >> 4) / 16.0f;
}
