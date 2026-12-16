#include "nbgen.h"

#include "stop.h"

#include <inttypes.h>
#include <math.h>
#include <string.h>
#include <sys/utsname.h>
#include <time.h>

static void
json_string_bytes(FILE *out, const char *value, size_t length)
{
    size_t i;

    (void)fputc('"', out);
    for (i = 0; i < length; i++) {
        unsigned char byte = (unsigned char)value[i];

        switch (byte) {
        case '"':
            (void)fputs("\\\"", out);
            break;
        case '\\':
            (void)fputs("\\\\", out);
            break;
        case '\b':
            (void)fputs("\\b", out);
            break;
        case '\f':
            (void)fputs("\\f", out);
            break;
        case '\n':
            (void)fputs("\\n", out);
            break;
        case '\r':
            (void)fputs("\\r", out);
            break;
        case '\t':
            (void)fputs("\\t", out);
            break;
        default:
            if (byte < 0x20) {
                (void)fprintf(out, "\\u%04x", (unsigned)byte);
            } else {
                (void)fputc(byte, out);
            }
            break;
        }
    }
    (void)fputc('"', out);
}

static void
json_string(FILE *out, const char *value)
{
    if (value == NULL) {
        (void)fputs("null", out);
    } else {
        json_string_bytes(out, value, strlen(value));
    }
}

static void
report_cpu_list(FILE *out, const int *cpus, size_t count)
{
    size_t i;

    if (count == 0) {
        (void)fputs("null", out);
        return;
    }
    (void)fputc('[', out);
    for (i = 0; i < count; i++) {
        (void)fprintf(out, "%s%d", i == 0 ? "" : ",", cpus[i]);
    }
    (void)fputc(']', out);
}

void
report_metadata(run_t *run, int send_buffer, int receive_buffer)
{
    struct utsname os;
    const char *sysname = "unknown";
    const char *release = "unknown";
    const char *machine = "unknown";
    char start_time[32] = "1970-01-01T00:00:00Z";
    time_t wall_time = time(NULL);
    struct tm utc;
    FILE *out = run->out;

    if (uname(&os) == 0) {
        sysname = os.sysname;
        release = os.release;
        machine = os.machine;
    }
    if (wall_time != (time_t)-1 && gmtime_r(&wall_time, &utc) != NULL) {
        (void)strftime(start_time, sizeof(start_time),
                       "%Y-%m-%dT%H:%M:%SZ", &utc);
    }

    (void)fputs("{\"type\":\"metadata\",\"schema\":1,\"tool\":\"nbgen\","
                "\"backend\":", out);
    json_string(out, ev_backend());
    (void)fputs(",\"os\":{\"sysname\":", out);
    json_string(out, sysname);
    (void)fputs(",\"release\":", out);
    json_string(out, release);
    (void)fputs(",\"machine\":", out);
    json_string(out, machine);
    (void)fputs("},\"compiler\":", out);
#ifdef __VERSION__
    json_string(out, __VERSION__);
#else
    json_string(out, "unknown");
#endif
    (void)fprintf(out, ",\"threads\":%u,\"busy_poll\":%s,\"label\":",
                  run->thread_count, run->config.busy_poll ? "true" : "false");
    json_string(out, run->config.label);
    (void)fputs(",\"args\":{\"host\":", out);
    json_string(out, run->config.host);
    (void)fprintf(out, ",\"port\":%u,\"mode\":",
                  (unsigned)run->config.port);
    json_string(out, mode_name(run->config.mode));
    (void)fprintf(out,
                  ",\"size\":%u,\"conns\":%u,\"window\":%" PRIu64
                  ",\"warmup\":%.9g,\"duration\":%.9g,\"interval\":%.9g,"
                  "\"rciw\":%.9g,\"confidence\":%.9g,\"samples\":%" PRIu64
                  ",\"timeout\":%.9g,\"validate\":",
                  (unsigned)run->message_size, run->config.connections,
                  run->config.window, run->config.warmup_s,
                  run->config.duration_s, run->config.interval_s,
                  run->config.rciw, run->config.confidence,
                  run->config.samples, run->config.timeout_s);
    json_string(out, validate_name(run->config.validate));
    (void)fputs(",\"label\":", out);
    json_string(out, run->config.label);
    (void)fputs(",\"out\":", out);
    json_string(out, run->config.out_path);
    (void)fputs("},\"cpu_affinity\":", out);
    report_cpu_list(out, run->affinity_cpus, run->affinity_count);
    (void)fputs(",\"worker_cpus\":", out);
    report_cpu_list(out, run->affinity_cpus,
                    run->affinity_count >= run->thread_count ?
                    run->thread_count : 0);
    (void)fprintf(out,
                  ",\"sockopt\":{\"tcp_nodelay\":1,\"so_sndbuf\":%d,"
                  "\"so_rcvbuf\":%d},\"start_time\":",
                  send_buffer, receive_buffer);
    json_string(out, start_time);
    (void)fputs("}\n", out);
}

void
report_phase(run_t *run, const char *phase, uint64_t timestamp_ns,
             const phase_sample_t *sample)
{
    FILE *out = run->out;

    (void)fputs("{\"type\":\"phase\",\"phase\":", out);
    json_string(out, phase);
    (void)fprintf(out, ",\"t_ns\":%" PRIu64 ",\"lag_s\":%.9g",
                  timestamp_ns, (double)sample->lag_ns / 1000000000.0);
    if (run->config.cpu_file_path != NULL) {
        (void)fputs(",\"cpu_file\":", out);
        json_string_bytes(out, sample->cpu_file, sample->cpu_file_length);
        (void)fprintf(out, ",\"read_s\":%.9g",
                      (double)sample->read_ns / 1000000000.0);
    }
    (void)fputs("}\n", out);
}

static void
report_interval_latency(FILE *out, const struct hdr_histogram *histogram)
{
    (void)fprintf(out,
                  "{\"p50\":%" PRId64 ",\"p99\":%" PRId64
                  ",\"max\":%" PRId64 "}",
                  hdr_value_at_percentile(histogram, 50.0),
                  hdr_value_at_percentile(histogram, 99.0),
                  hdr_max(histogram));
}

static void
report_interval(FILE *out, double elapsed_s, const counters_t *counts,
                const struct hdr_histogram *latency)
{
    (void)fprintf(out,
                  "{\"type\":\"interval\",\"t\":%.9g,\"messages\":%" PRIu64
                  ",\"bytes_out\":%" PRIu64 ",\"bytes_in\":%" PRIu64,
                  elapsed_s, counts->messages, counts->bytes_out,
                  counts->bytes_in);
    if (latency != NULL) {
        (void)fputs(",\"latency_ns\":", out);
        report_interval_latency(out, latency);
    }
    (void)fputs("}\n", out);
}

static double
timeval_difference(const struct timeval *end, const struct timeval *start)
{
    return (double)(end->tv_sec - start->tv_sec) +
        (double)(end->tv_usec - start->tv_usec) / 1000000.0;
}

static void
report_summary_latency(FILE *out, const struct hdr_histogram *histogram)
{
    (void)fprintf(out,
                  "{\"count\":%" PRId64 ",\"mean\":%.9g,"
                  "\"p50\":%" PRId64 ",\"p90\":%" PRId64
                  ",\"p99\":%" PRId64 ",\"p999\":%" PRId64
                  ",\"max\":%" PRId64 "}",
                  hdr_total_count(histogram), hdr_mean(histogram),
                  hdr_value_at_percentile(histogram, 50.0),
                  hdr_value_at_percentile(histogram, 90.0),
                  hdr_value_at_percentile(histogram, 99.0),
                  hdr_value_at_percentile(histogram, 99.9),
                  hdr_max(histogram));
}

static void
report_histogram(FILE *out, const struct hdr_histogram *histogram)
{
    struct hdr_iter iterator;
    bool first = true;

    (void)fputc('[', out);
    hdr_iter_recorded_init(&iterator, histogram);
    while (hdr_iter_next(&iterator)) {
        if (iterator.count == 0) {
            continue;
        }
        (void)fprintf(out, "%s[%" PRId64 ",%" PRId64 "]",
                      first ? "" : ",", iterator.value, iterator.count);
        first = false;
    }
    (void)fputc(']', out);
}

static void
report_thread_wait(const run_t *run)
{
    FILE *out = run->out;
    uint32_t i;

    for (i = 0; i < run->thread_count; i++) {
        if (!run->workers[i]->wait_available) {
            (void)fputs("null", out);
            return;
        }
    }
    (void)fputc('[', out);
    for (i = 0; i < run->thread_count; i++) {
        const worker_t *worker = run->workers[i];
        double wait_s = (double)(worker->wait_end_ns - worker->wait_start_ns) /
            1000000000.0;

        (void)fprintf(out, "%s%.9g", i == 0 ? "" : ",", wait_s);
    }
    (void)fputc(']', out);
}

static void
report_connection_messages(const run_t *run)
{
    uint64_t min = UINT64_MAX;
    uint64_t max = 0;
    uint32_t i;

    for (i = 0; i < run->thread_count; i++) {
        const worker_t *worker = run->workers[i];
        uint32_t j;

        for (j = 0; j < worker->connection_count; j++) {
            uint64_t messages = worker->connections[j].measured_messages;

            if (messages < min) {
                min = messages;
            }
            if (messages > max) {
                max = messages;
            }
        }
    }
    (void)fprintf(run->out, "{\"min\":%" PRIu64 ",\"max\":%" PRIu64 "}", min, max);
}

static const char *
stop_reason_name(stop_reason_t reason)
{
    switch (reason) {
    case STOP_FIXED:
        return "fixed";
    case STOP_RCIW:
        return "rciw";
    case STOP_MAX_DURATION:
        return "max_duration";
    }
    return "unknown";
}

static void
report_stop(const run_t *run, const stop_stats_t *stats)
{
    double rciw = stop_rciw(stats, run->config.confidence);

    (void)fputs(",\"stop\":{\"reason\":", run->out);
    json_string(run->out, stop_reason_name(run->stop_reason));
    (void)fprintf(run->out, ",\"intervals\":%" PRIu64
                  ",\"mean_msgs_per_s\":%.9g,\"confidence\":%.9g,\"rciw\":",
                  stats->count, stats->mean, run->config.confidence);
    if (isfinite(rciw)) {
        (void)fprintf(run->out, "%.9g}", rciw);
    } else {
        (void)fputs("null}", run->out);
    }
}

static void
report_summary(run_t *run, const counters_t *total, const counters_t *run_totals,
               const struct hdr_histogram *latency, uint64_t eagain_writes,
               const stop_stats_t *stats)
{
    double duration = (double)(run_measurement_end(run) -
                               run->measurement_start_ns) / 1000000000.0;
    double user_s = timeval_difference(&run->cpu_end.ru_utime,
                                       &run->cpu_start.ru_utime);
    double system_s = timeval_difference(&run->cpu_end.ru_stime,
                                         &run->cpu_start.ru_stime);
    FILE *out = run->out;
    uint32_t i;

    (void)fprintf(out,
                  "{\"type\":\"summary\","
                  "\"counting\":\"completed_in_window\","
                  "\"duration_s\":%.9g,\"messages\":%" PRIu64
                  ",\"bytes_out\":%" PRIu64 ",\"bytes_in\":%" PRIu64
                  ",\"totals\":{\"messages\":%" PRIu64
                  ",\"bytes_out\":%" PRIu64 ",\"bytes_in\":%" PRIu64 "}"
                  ",\"msgs_per_s\":%.9g,\"mib_per_s_in\":%.9g,"
                  "\"latency_ns\":",
                  duration, total->messages, total->bytes_out,
                  total->bytes_in, run_totals->messages,
                  run_totals->bytes_out, run_totals->bytes_in,
                  (double)total->messages / duration,
                  (double)total->bytes_in / (1024.0 * 1024.0) / duration);
    if (latency != NULL) {
        report_summary_latency(out, latency);
        (void)fputs(",\"histogram\":", out);
        report_histogram(out, latency);
    } else {
        (void)fputs("null,\"histogram\":null", out);
    }
    (void)fprintf(out,
                  ",\"errors\":{\"connect\":%" PRIu64
                  ",\"io\":%" PRIu64 ",\"protocol\":%" PRIu64
                  "},\"eagain_writes\":%" PRIu64 ",\"validate\":",
                  run->errors[ERROR_CONNECT], run->errors[ERROR_IO],
                  run->errors[ERROR_PROTOCOL], eagain_writes);
    json_string(out, validate_name(run->config.validate));
    (void)fprintf(out,
                  ",\"cpu\":{\"user_s\":%.9g,\"sys_s\":%.9g},"
                  "\"thread_cpu_s\":[",
                  user_s, system_s);
    for (i = 0; i < run->thread_count; i++) {
        const worker_t *worker = run->workers[i];
        double cpu_s = (double)(worker->cpu_end_ns - worker->cpu_start_ns) /
            1000000000.0;

        (void)fprintf(out, "%s%.9g", i == 0 ? "" : ",", cpu_s);
    }
    (void)fputs("],\"thread_busy_s\":[", out);
    for (i = 0; i < run->thread_count; i++) {
        double busy_s = (double)run->workers[i]->busy_ns / 1000000000.0;

        (void)fprintf(out, "%s%.9f", i == 0 ? "" : ",", busy_s);
    }
    (void)fputs("],\"thread_lag_s\":[", out);
    for (i = 0; i < run->thread_count; i++) {
        double lag_s = (double)run->workers[i]->max_lag_ns / 1000000000.0;

        (void)fprintf(out, "%s%.9g", i == 0 ? "" : ",", lag_s);
    }
    (void)fputs("],\"thread_wait_s\":", out);
    report_thread_wait(run);
    (void)fputs(",\"connection_messages\":", out);
    report_connection_messages(run);
    report_stop(run, stats);
    (void)fputs("}\n", out);
}

static void
add_counts(counters_t *total, const counters_t *counts)
{
    total->messages += counts->messages;
    total->bytes_out += counts->bytes_out;
    total->bytes_in += counts->bytes_in;
}

void
report_results(run_t *run)
{
    struct hdr_histogram *latency = NULL;
    struct hdr_histogram *interval_latency = NULL;
    counters_t total = {0};
    counters_t run_totals = {0};
    uint64_t eagain_writes = 0;
    uint64_t duration_ns = run_measurement_end(run) - run->measurement_start_ns;
    stop_stats_t stats = {0};
    uint64_t index = 0;
    uint64_t elapsed_ns = 0;
    uint32_t i;

    if (run->config.mode == MODE_RR) {
        int error = hdr_init(1, NBGEN_HISTOGRAM_MAX_NS, 3, &latency);

        if (error == 0) {
            error = hdr_init(1, NBGEN_HISTOGRAM_MAX_NS, 3, &interval_latency);
        }
        if (error != 0) {
            hdr_close(latency);
            run_fail(run, ERROR_IO, "initializing report histogram: %s",
                     strerror(error));
            return;
        }
    }

    for (i = 0; i < run->thread_count; i++) {
        const worker_t *worker = run->workers[i];

        add_counts(&run_totals, &worker->run_totals);
        eagain_writes += worker->eagain_writes;
    }

    /* Workers have joined. Merge each interval across workers, then add it
     * to the summary. All histograms use the same range and precision. */
    do {
        counters_t counts = {0};

        if (interval_latency != NULL) {
            hdr_reset(interval_latency);
        }
        for (i = 0; i < run->thread_count; i++) {
            const interval_t *interval = &run->workers[i]->intervals[index];

            counts.messages += interval->messages;
            if (interval->latency != NULL && interval->messages != 0) {
                (void)hdr_add(interval_latency, interval->latency);
            }
        }
        if (latency != NULL && counts.messages != 0) {
            (void)hdr_add(latency, interval_latency);
        }
        counts.bytes_in = counts.bytes_out = counts.messages * run->message_size;
        add_counts(&total, &counts);
        {
            /* A fixed window can end with a partial interval. */
            uint64_t start_ns = elapsed_ns;

            elapsed_ns = add_ns(elapsed_ns, run->interval_ns);
            if (elapsed_ns > duration_ns) {
                elapsed_ns = duration_ns;
            }
            stop_stats_add(&stats, (double)counts.messages /
                           ((double)(elapsed_ns - start_ns) / 1000000000.0));
        }
        report_interval(run->out, (double)elapsed_ns / 1000000000.0,
                        &counts, interval_latency);
        index++;
    } while (elapsed_ns < duration_ns && !ferror(run->out));

    if (!ferror(run->out)) {
        report_summary(run, &total, &run_totals, latency, eagain_writes,
                       &stats);
    }
    hdr_close(interval_latency);
    hdr_close(latency);
}

void
report_error(run_t *run, const char *phase, const char *message)
{
    (void)fputs("{\"type\":\"error\",\"phase\":", run->out);
    json_string(run->out, phase);
    (void)fputs(",\"message\":", run->out);
    json_string(run->out, message);
    (void)fputs("}\n", run->out);
}
