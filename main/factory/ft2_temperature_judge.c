#include <math.h>
#include <stdlib.h>

#include "factory/ft2_temperature_judge.h"

static const char *const s_limit_fields[] = {
    "rise_init_avg_max", "rise_local_avg_max", "rise_init_peak_max", "rise_local_peak_max",
};
static const char *const s_value_fields[] = {
    "rise_init_avg", "rise_local_avg", "rise_init_peak", "rise_local_peak",
};

const char *ft2_rise_limit_field(Ft2RiseMetric metric)
{
    return s_limit_fields[metric];
}

const char *ft2_rise_value_field(Ft2RiseMetric metric)
{
    return s_value_fields[metric];
}

Ft2RiseWindow ft2_rise_average_window(const Ft2RiseConfig *config, uint16_t interval_s)
{
    // Point 1 represents the first nominal interval. Start is exclusive, end inclusive.
    return (Ft2RiseWindow){.first = config->start_s / interval_s + 1,
                          .last = config->end_s / interval_s};
}

bool ft2_rise_config_valid(const Ft2RiseConfig *config, uint32_t duration_s, uint16_t interval_s)
{
    if (config->start_s > FT2_RISE_MAX_SECONDS || config->end_s > FT2_RISE_MAX_SECONDS ||
        config->enabled >= (1U << FT2_RISE_COUNT)) {
        return false;
    }
    for (unsigned i = 0; i < FT2_RISE_COUNT; ++i) {
        if (!(config->enabled & (1U << i))) continue;
        if (!isfinite(config->limits[i]) || config->limits[i] < 0.0f ||
            config->limits[i] > FT2_RISE_LIMIT_MAX_C) return false;
    }
    if (!config->self) return true;
    if (!config->enabled || !interval_s) return false;
    const unsigned averages = (1U << FT2_RISE_INIT_AVG) | (1U << FT2_RISE_LOCAL_AVG);
    if (!(config->enabled & averages)) return true;
    const Ft2RiseWindow window = ft2_rise_average_window(config, interval_s);
    return window.first <= window.last && config->end_s <= duration_s;
}

static void sample_rise(Ft2TemperatureJudge *judge, Ft2RiseMetric metric,
                        float rise, bool in_window)
{
    if (!isfinite(rise)) return;
    Ft2RiseMetric peak = metric + FT2_RISE_INIT_PEAK;
    if ((judge->config.enabled & (1U << peak)) &&
        (!(judge->result.valid & (1U << peak)) || rise > judge->result.values[peak])) {
        judge->result.values[peak] = rise;
        judge->result.valid |= 1U << peak;
    }
    if (in_window && judge->average_samples[metric]) {
        judge->average_samples[metric][judge->sample_count[metric]++] = rise;
    }
}

void ft2_temperature_judge_sample(Ft2TemperatureJudge *judge, uint32_t sample_number,
                                 float asic, float initial, float local)
{
    if (!isfinite(asic) || asic == -1.0f) return; // Invalid ASIC sensor sentinel.
    const bool in_window = sample_number >= judge->window.first && sample_number <= judge->window.last;
    sample_rise(judge, FT2_RISE_INIT_AVG, asic - initial, in_window);
    sample_rise(judge, FT2_RISE_LOCAL_AVG, asic - local, in_window);
}

static int compare_samples(const void *left, const void *right)
{
    const float a = *(const float *)left;
    const float b = *(const float *)right;
    return (a > b) - (a < b);
}

void ft2_temperature_judge_finish(Ft2TemperatureJudge *judge)
{
    for (unsigned i = FT2_RISE_INIT_AVG; i <= FT2_RISE_LOCAL_AVG; ++i) {
        float *samples = judge->average_samples[i];
        const uint32_t count = judge->sample_count[i];
        if (count == 0) continue;
        qsort(samples, count, sizeof(*samples), compare_samples);
        const uint32_t trim = count / 20;
        double sum = 0.0;
        for (uint32_t j = trim; j < count - trim; ++j) sum += samples[j];
        judge->result.values[i] = (float)(sum / (count - 2 * trim));
        judge->result.valid |= 1U << i;
    }
}
