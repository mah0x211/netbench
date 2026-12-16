#include "stop.h"

#include <math.h>

enum {
    STOP_T_TABLE_SIZE = 30
};

static const double stop_t95[STOP_T_TABLE_SIZE] = {
    12.706204736, 4.302652730, 3.182446305, 2.776445105, 2.570581836,
    2.446911851, 2.364624252, 2.306004135, 2.262157163, 2.228138852,
    2.200985160, 2.178812830, 2.160368656, 2.144786688, 2.131449546,
    2.119905299, 2.109815578, 2.100922040, 2.093024054, 2.085963447,
    2.079613845, 2.073873068, 2.068657610, 2.063898562, 2.059538553,
    2.055529439, 2.051830516, 2.048407142, 2.045229642, 2.042272456
};

static const double stop_t99[STOP_T_TABLE_SIZE] = {
    63.656741163, 9.924843201, 5.840909300, 4.604094871, 4.032142984,
    3.707428021, 3.499483297, 3.355387331, 3.249835544, 3.169272673,
    3.105806516, 3.054539588, 3.012275838, 2.976842734, 2.946712883,
    2.920781622, 2.898230520, 2.878440473, 2.860934606, 2.845339710,
    2.831359558, 2.818756061, 2.807335684, 2.796939505, 2.787435814,
    2.778714533, 2.770682957, 2.763262455, 2.756385904, 2.749995654
};

static bool
confidence_matches(double confidence, double expected)
{
    return fabs(confidence - expected) <= 1e-9;
}

static double
cornish_fisher_t(double z, uint64_t df)
{
    double inverse_df = 1.0 / (double)df;
    double inverse_df2 = inverse_df * inverse_df;
    double inverse_df3 = inverse_df2 * inverse_df;
    double z2 = z * z;
    double z3 = z2 * z;
    double z5 = z3 * z2;
    double z7 = z5 * z2;

    return z + (z3 + z) * inverse_df / 4.0
        + (5.0 * z5 + 16.0 * z3 + 3.0 * z) * inverse_df2 / 96.0
        + (3.0 * z7 + 19.0 * z5 + 17.0 * z3 - 15.0 * z)
          * inverse_df3 / 384.0;
}

bool
stop_confidence_supported(double confidence)
{
    return confidence_matches(confidence, 0.95)
        || confidence_matches(confidence, 0.99);
}

double
stop_t_quantile(double confidence, uint64_t df)
{
    const double *table;
    double z;

    if (df == 0 || !stop_confidence_supported(confidence)) {
        return INFINITY;
    }

    if (confidence_matches(confidence, 0.95)) {
        table = stop_t95;
        z = 1.959963984540054;
    } else {
        table = stop_t99;
        z = 2.5758293035489;
    }

    if (df <= STOP_T_TABLE_SIZE) {
        return table[df - 1];
    }
    return cornish_fisher_t(z, df);
}

void
stop_stats_add(stop_stats_t *stats, double value)
{
    double delta;

    stats->count++;
    delta = value - stats->mean;
    stats->mean += delta / (double)stats->count;
    stats->m2 += delta * (value - stats->mean);
}

double
stop_rciw(const stop_stats_t *stats, double confidence)
{
    double sample_standard_deviation;

    if (stats->count < 2 || stats->mean <= 0.0
        || !stop_confidence_supported(confidence)) {
        return INFINITY;
    }

    sample_standard_deviation = sqrt(stats->m2 / (double)(stats->count - 1));
    return 2.0 * stop_t_quantile(confidence, stats->count - 1)
        * sample_standard_deviation / sqrt((double)stats->count) / stats->mean;
}
