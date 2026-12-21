#ifndef VOLTAGE_TUNING_SEARCH_H
#define VOLTAGE_TUNING_SEARCH_H

#include <stdbool.h>
#include <stdint.h>

typedef enum {
    VT_BASE, VT_DOWN60, VT_UP30, VT_DOWN15, VT_UP5, VT_DONE, VT_FAILED, VT_UP60
} voltage_search_phase_t;

typedef struct {
    voltage_search_phase_t phase;
    uint16_t voltage, floor, ceiling, good, bad;
    bool upward;
} voltage_search_t;

static inline uint16_t voltage_search_raise(uint16_t voltage, uint16_t step, uint16_t ceiling)
{
    return ceiling - voltage < step ? ceiling : voltage + step;
}

static inline uint16_t voltage_search_lower(uint16_t voltage, uint16_t step, uint16_t floor)
{
    return voltage - floor < step ? floor : voltage - step;
}

static inline void voltage_search_begin(voltage_search_t *s, uint16_t floor, uint16_t ceiling, uint16_t remembered)
{
    *s = (voltage_search_t){.floor = floor, .ceiling = ceiling,
        .voltage = remembered ? remembered : ceiling, .phase = remembered ? VT_DONE : VT_BASE};
}

// Bounds are already measured. Move directly across them without measuring the same point again.
static inline void voltage_search_refine(voltage_search_t *s)
{
    if (s->phase == VT_UP30) {
        s->voltage = voltage_search_raise(s->bad, 30, s->good);
        if (s->voltage < s->good) return;
        s->phase = VT_DOWN15;
    }
    if (s->phase == VT_DOWN15) {
        s->voltage = voltage_search_lower(s->good, 15, s->floor);
        if (!s->bad || s->voltage > s->bad) return;
        s->phase = VT_UP5;
    }
    if (s->phase == VT_UP5) {
        s->voltage = voltage_search_raise(s->bad, 5, s->good);
        if (s->voltage == s->good) s->phase = VT_DONE;
    }
}

static inline void voltage_search_result(voltage_search_t *s, bool pass)
{
    switch (s->phase) {
    case VT_BASE:
        if (!pass) { s->phase = VT_FAILED; break; }
        s->good = s->voltage;
        if (s->voltage == s->floor) {
            s->phase = VT_DONE;
        } else if (s->upward) {
            s->phase = VT_UP60;
            s->voltage = s->floor;
        } else {
            s->phase = VT_DOWN60;
            s->voltage = voltage_search_lower(s->voltage, 60, s->floor);
        }
        break;
    case VT_UP60:
        if (pass) {
            s->good = s->voltage;
            s->phase = s->bad ? VT_UP30 : VT_DONE;
        } else {
            s->bad = s->voltage;
            s->voltage = voltage_search_raise(s->voltage, 60, s->good);
            if (s->voltage == s->good) s->phase = VT_UP30;
        }
        voltage_search_refine(s);
        break;
    case VT_DOWN60:
        if (pass) {
            s->good = s->voltage;
            if (s->voltage == s->floor) s->phase = VT_DONE;
            else s->voltage = voltage_search_lower(s->voltage, 60, s->floor);
        } else {
            s->bad = s->voltage;
            s->phase = VT_UP30;
            voltage_search_refine(s);
        }
        break;
    case VT_UP30:
        if (pass) { s->good = s->voltage; s->phase = VT_DOWN15; }
        else s->bad = s->voltage;
        voltage_search_refine(s);
        break;
    case VT_DOWN15:
        if (pass) {
            s->good = s->voltage;
            if (s->voltage == s->floor) { s->phase = VT_DONE; break; }
        } else { s->bad = s->voltage; s->phase = VT_UP5; }
        voltage_search_refine(s);
        break;
    case VT_UP5:
        if (pass) { s->good = s->voltage; s->phase = VT_DONE; }
        else { s->bad = s->voltage; voltage_search_refine(s); }
        break;
    case VT_DONE:
    case VT_FAILED:
        break;
    }
}
#endif
