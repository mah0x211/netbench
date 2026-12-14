#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif

#include "nbgen.h"

#include <inttypes.h>
#ifdef __linux__
#include <sched.h>
#endif
#include <string.h>
#include <sys/utsname.h>
#include <time.h>

static void
json_string(FILE *out, const char *value)
{
    const unsigned char *cursor;

    if (value == NULL) {
        (void)fputs("null", out);
        return;
    }
    (void)fputc('"', out);
    for (cursor = (const unsigned char *)value; *cursor != '\0'; cursor++) {
        switch (*cursor) {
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
            if (*cursor < 0x20) {
                (void)fprintf(out, "\\u%04x", (unsigned)*cursor);
            } else {
                (void)fputc(*cursor, out);
            }
            break;
        }
    }
    (void)fputc('"', out);
}

static void
report_cpu_affinity(FILE *out)
{
#ifdef __linux__
    cpu_set_t set;
    int cpu;
    bool first = true;

    CPU_ZERO(&set);
    if (sched_getaffinity(0, sizeof(set), &set) != 0) {
        (void)fputs("null", out);
        return;
    }
    (void)fputc('[', out);
    for (cpu = 0; cpu < CPU_SETSIZE; cpu++) {
        if (CPU_ISSET(cpu, &set)) {
            (void)fprintf(out, "%s%d", first ? "" : ",", cpu);
            first = false;
        }
    }
    (void)fputc(']', out);
#else
    (void)fputs("null", out);
#endif
}

void
report_metadata(app_t *app, int send_buffer, int receive_buffer)
{
    struct utsname os;
    const char *sysname = "unknown";
    const char *release = "unknown";
    const char *machine = "unknown";
    char start_time[32] = "1970-01-01T00:00:00Z";
    time_t wall_time = time(NULL);
    struct tm utc;
    FILE *out = app->out;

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
    (void)fputs(",\"label\":", out);
    json_string(out, app->config.label);
    (void)fputs(",\"args\":{\"host\":", out);
    json_string(out, app->config.host);
    (void)fprintf(out, ",\"port\":%u,\"mode\":",
                  (unsigned)app->config.port);
    json_string(out, mode_name(app->config.mode));
    (void)fprintf(out,
                  ",\"size\":%u,\"conns\":%u,\"window\":%" PRIu64
                  ",\"warmup\":%.9g,\"duration\":%.9g,\"interval\":%.9g,"
                  "\"timeout\":%.9g,\"validate\":",
                  app->config.payload_size, app->config.connections,
                  app->config.window, app->config.warmup_s,
                  app->config.duration_s, app->config.interval_s,
                  app->config.timeout_s);
    json_string(out, validate_name(app->config.validate));
    (void)fputs(",\"label\":", out);
    json_string(out, app->config.label);
    (void)fputs(",\"out\":", out);
    json_string(out, app->config.out_path);
    (void)fputs("},\"cpu_affinity\":", out);
    report_cpu_affinity(out);
    (void)fprintf(out,
                  ",\"sockopt\":{\"tcp_nodelay\":1,\"so_sndbuf\":%d,"
                  "\"so_rcvbuf\":%d},\"start_time\":",
                  send_buffer, receive_buffer);
    json_string(out, start_time);
    (void)fputs("}\n", out);
}

void
report_phase(app_t *app, const char *phase, uint64_t timestamp_ns)
{
    (void)fputs("{\"type\":\"phase\",\"phase\":", app->out);
    json_string(app->out, phase);
    (void)fprintf(app->out, ",\"t_ns\":%" PRIu64 "}\n", timestamp_ns);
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

void
report_interval(app_t *app, double elapsed_s)
{
    FILE *out = app->out;

    (void)fprintf(out,
                  "{\"type\":\"interval\",\"t\":%.9g,\"messages\":%" PRIu64
                  ",\"bytes_out\":%" PRIu64 ",\"bytes_in\":%" PRIu64,
                  elapsed_s, app->interval.messages,
                  app->interval.bytes_out, app->interval.bytes_in);
    if (app->config.mode == MODE_RR) {
        (void)fputs(",\"latency_ns\":", out);
        report_interval_latency(out, app->interval_latency);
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

void
report_summary(app_t *app)
{
    double duration = app->config.duration_s;
    double user_s = timeval_difference(&app->cpu_end.ru_utime,
                                       &app->cpu_start.ru_utime);
    double system_s = timeval_difference(&app->cpu_end.ru_stime,
                                         &app->cpu_start.ru_stime);
    FILE *out = app->out;

    (void)fprintf(out,
                  "{\"type\":\"summary\","
                  "\"counting\":\"completed_in_window\","
                  "\"duration_s\":%.9g,\"messages\":%" PRIu64
                  ",\"bytes_out\":%" PRIu64 ",\"bytes_in\":%" PRIu64
                  ",\"totals\":{\"messages\":%" PRIu64
                  ",\"bytes_out\":%" PRIu64 ",\"bytes_in\":%" PRIu64 "}"
                  ",\"msgs_per_s\":%.9g,\"mib_per_s_in\":%.9g,"
                  "\"latency_ns\":",
                  duration, app->total.messages, app->total.bytes_out,
                  app->total.bytes_in, app->run_totals.messages,
                  app->run_totals.bytes_out, app->run_totals.bytes_in,
                  (double)app->total.messages / duration,
                  (double)app->total.bytes_in / (1024.0 * 1024.0) / duration);
    if (app->config.mode == MODE_RR) {
        report_summary_latency(out, app->latency);
        (void)fputs(",\"histogram\":", out);
        report_histogram(out, app->latency);
    } else {
        (void)fputs("null,\"histogram\":null", out);
    }
    (void)fprintf(out,
                  ",\"errors\":{\"connect\":%" PRIu64
                  ",\"io\":%" PRIu64 ",\"protocol\":%" PRIu64
                  "},\"eagain_writes\":%" PRIu64 ",\"validate\":",
                  app->connect_errors, app->io_errors,
                  app->protocol_errors, app->eagain_writes);
    json_string(out, validate_name(app->config.validate));
    (void)fprintf(out,
                  ",\"cpu\":{\"user_s\":%.9g,\"sys_s\":%.9g}}\n",
                  user_s, system_s);
}

void
report_error(app_t *app, const char *phase, const char *message)
{
    (void)fputs("{\"type\":\"error\",\"phase\":", app->out);
    json_string(app->out, phase);
    (void)fputs(",\"message\":", app->out);
    json_string(app->out, message);
    (void)fputs("}\n", app->out);
}
