#ifndef NBGEN_STOP_H
#define NBGEN_STOP_H

#include <stdbool.h>
#include <stdint.h>

typedef struct {
    uint64_t count;
    double mean;
    double m2;   /* Welford sum of squared deviations */
} stop_stats_t;

/* Accepts only confidence levels the quantile table covers: 0.95 and 0.99
 * (compare with a tolerance of 1e-9). */
bool stop_confidence_supported(double confidence);

/* Two-sided Student-t quantile: the t with P(|T| <= t) = confidence for df
 * degrees of freedom (df >= 1). */
double stop_t_quantile(double confidence, uint64_t df);

/* Welford update. */
void stop_stats_add(stop_stats_t *stats, double value);

/* Relative confidence interval width: 2 * t(confidence, n-1) * s / sqrt(n) /
 * mean, where s is the sample standard deviation (n-1 denominator). Returns
 * INFINITY when count < 2 or mean <= 0. */
double stop_rciw(const stop_stats_t *stats, double confidence);

#endif
