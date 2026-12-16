#pragma once
#include <math.h>
#include <stddef.h>

typedef struct {
    double min, avg, max, jitter;
} rtt_stats_t;

// Preserve two-pass population standard deviation and sample ordering.
static inline rtt_stats_t rtt_stats(const double *samples, size_t count)
{
    if (!count) return (rtt_stats_t){0};
    rtt_stats_t stats = { .min = samples[0], .max = samples[0] };
    for (size_t i = 0; i < count; ++i) {
        double value = samples[i];
        if (value < stats.min) stats.min = value;
        if (value > stats.max) stats.max = value;
        stats.avg += value;
    }
    stats.avg /= count;
    double sum = 0;
    for (size_t i = 0; i < count; ++i) {
        double deviation = samples[i] - stats.avg;
        sum += deviation * deviation;
    }
    stats.jitter = sqrt(sum / count);
    return stats;
}
