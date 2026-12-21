#include "TPS546.h"
#include "INA260.h"
#include "DS4432U.h"

#include "power.h"
#include "device_config.h"
#include <string.h>

static bool is_v5_tps(const GlobalState *state)
{
    const DeviceConfig *config = &state->DEVICE_CONFIG;
    return config->TPS546 && config->family.id == GAMMA_V2 &&
           config->board_version && strcmp(config->board_version, "601a") == 0 &&
           config->hw_ver_detect && device_config_is_hw_version_v5();
}

float Power_get_vreg_temp_limit(const GlobalState *state)
{
    return is_v5_tps(state) ? 125.0f : 105.0f;
}

float Power_get_vreg_temp_warn_limit(const GlobalState *state)
{
    return is_v5_tps(state) ? 105.0f : 90.0f;
}

float Power_get_current(GlobalState * GLOBAL_STATE)
{
    if (GLOBAL_STATE->DEVICE_CONFIG.TPS546) {
        return TPS546_get_iout() * 1000.0;
    }
    if (GLOBAL_STATE->DEVICE_CONFIG.INA260) {
        return INA260_read_current();
    }

    return 0.0;
}

float Power_get_power(GlobalState * GLOBAL_STATE)
{
    float power = 0.0;
    float current = 0.0;

    if (GLOBAL_STATE->DEVICE_CONFIG.TPS546) {
        current = TPS546_get_iout() * 1000.0;
        // calculate regulator power (in milliwatts)
        power = TPS546_get_vout() * current / 1000.0;
        // The power reading from the TPS546 is only it's output power. So the rest of the Bitaxe power is not accounted for.
        power += GLOBAL_STATE->DEVICE_CONFIG.family.power_offset; // Add offset for the rest of the Bitaxe power. TODO: this better.
    }
    if (GLOBAL_STATE->DEVICE_CONFIG.INA260) {
        power = INA260_read_power() / 1000.0;
    }    

    return power;
}

float Power_get_input_voltage(GlobalState * GLOBAL_STATE)
{
    if (GLOBAL_STATE->DEVICE_CONFIG.TPS546) {
        return TPS546_get_vin() * 1000.0;
    }
    if (GLOBAL_STATE->DEVICE_CONFIG.INA260) {
        return INA260_read_voltage();
    }
    
    return 0.0;
}

float Power_get_vreg_temp(GlobalState * GLOBAL_STATE)
{
    if (GLOBAL_STATE->DEVICE_CONFIG.TPS546) {
        return TPS546_get_temperature();
    }

    return 0.0;
}
