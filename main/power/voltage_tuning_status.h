#ifndef VOLTAGE_TUNING_STATUS_H
#define VOLTAGE_TUNING_STATUS_H

#include <stdbool.h>
#include <stdint.h>

// A single 32-bit value is published atomically. Zero denotes an unavailable
// result. Each voltage is in mV, with ample range for the aging power rails.
#define VOLTAGE_TUNING_STATUS_MV_MASK 0x3fffU
#define VOLTAGE_TUNING_STATUS_SET_SHIFT 14U
#define VOLTAGE_TUNING_STATUS_STAGE_SHIFT 28U
#define VOLTAGE_TUNING_STATUS_STAGE_MASK 3U
#define VOLTAGE_TUNING_STATUS_ENABLED (1U << 30)
#define VOLTAGE_TUNING_STATUS_VALID (1U << 31)

static inline uint32_t voltage_tuning_status_pack(uint16_t screen_mv, uint16_t set_mv,
                                                  unsigned stage, bool enabled)
{
    return VOLTAGE_TUNING_STATUS_VALID |
        (enabled ? VOLTAGE_TUNING_STATUS_ENABLED : 0U) |
        ((stage & VOLTAGE_TUNING_STATUS_STAGE_MASK) << VOLTAGE_TUNING_STATUS_STAGE_SHIFT) |
        (((uint32_t)set_mv & VOLTAGE_TUNING_STATUS_MV_MASK) << VOLTAGE_TUNING_STATUS_SET_SHIFT) |
        ((uint32_t)screen_mv & VOLTAGE_TUNING_STATUS_MV_MASK);
}

#endif
