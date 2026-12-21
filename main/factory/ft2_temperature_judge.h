#ifndef FT2_TEMPERATURE_JUDGE_H
#define FT2_TEMPERATURE_JUDGE_H

#include <stdbool.h>
#include <stdint.h>

#define FT2_RISE_LIMIT_MAX_C 200.0f
#define FT2_RISE_MAX_SECONDS (UINT16_MAX * 60U)

typedef enum {
    FT2_RISE_INIT_AVG,
    FT2_RISE_LOCAL_AVG,
    FT2_RISE_INIT_PEAK,
    FT2_RISE_LOCAL_PEAK,
    FT2_RISE_COUNT
} Ft2RiseMetric;

typedef struct {
    uint32_t start_s;
    uint32_t end_s;
    float limits[FT2_RISE_COUNT];
    uint8_t enabled;
    bool self;
} Ft2RiseConfig;

typedef struct {
    bool self;
    uint8_t valid;
    float values[FT2_RISE_COUNT];
} Ft2RiseResult;

typedef struct {
    uint32_t first;
    uint32_t last;
} Ft2RiseWindow;

typedef struct {
    Ft2RiseConfig config;
    Ft2RiseResult result;
    float *average_samples[2];
    uint32_t sample_count[2];
    Ft2RiseWindow window;
} Ft2TemperatureJudge;

Ft2RiseWindow ft2_rise_average_window(const Ft2RiseConfig *config, uint16_t interval_s);
bool ft2_rise_config_valid(const Ft2RiseConfig *config, uint32_t duration_s, uint16_t interval_s);
void ft2_temperature_judge_sample(Ft2TemperatureJudge *judge, uint32_t sample_number,
                                 float asic, float initial, float local);
void ft2_temperature_judge_finish(Ft2TemperatureJudge *judge);
const char *ft2_rise_limit_field(Ft2RiseMetric metric);
const char *ft2_rise_value_field(Ft2RiseMetric metric);

#endif
