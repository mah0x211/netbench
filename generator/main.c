#include "nbgen.h"

#include "nbp.h"

#include <errno.h>
#include <getopt.h>
#include <limits.h>
#include <math.h>
#include <signal.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>

static void
usage(FILE *stream)
{
    (void)fprintf(stream,
        "usage: nbgen --host H --port P --mode stream|rr --size BYTES "
        "--conns N\n"
        "             [--window BYTES] [--warmup SEC] [--duration SEC]\n"
        "             [--interval SEC] [--timeout SEC] "
        "[--validate full|header]\n"
        "             [--label TEXT] [--out FILE]\n");
}

static int
parse_u64(const char *text, uint64_t minimum, uint64_t maximum,
          uint64_t *value)
{
    char *end = NULL;
    unsigned long long parsed;

    if (text[0] == '\0' || text[0] == '-') {
        return -1;
    }
    errno = 0;
    parsed = strtoull(text, &end, 10);
    if (errno != 0 || end == text || *end != '\0' ||
        parsed < minimum || parsed > maximum) {
        return -1;
    }
    *value = (uint64_t)parsed;
    return 0;
}

static int
parse_seconds(const char *text, bool allow_zero, double *value)
{
    char *end = NULL;
    double parsed;

    if (text[0] == '\0') {
        return -1;
    }
    errno = 0;
    parsed = strtod(text, &end);
    if (errno != 0 || end == text || *end != '\0' || !isfinite(parsed) ||
        parsed < 0.0 || (!allow_zero && parsed < 0.000000001) ||
        parsed > (double)UINT64_MAX / 1000000000.0) {
        return -1;
    }
    *value = parsed;
    return 0;
}

static int
parse_arguments(int argc, char **argv, config_t *config)
{
    enum {
        OPT_HOST = 1000,
        OPT_PORT,
        OPT_MODE,
        OPT_SIZE,
        OPT_CONNS,
        OPT_WINDOW,
        OPT_WARMUP,
        OPT_DURATION,
        OPT_INTERVAL,
        OPT_TIMEOUT,
        OPT_VALIDATE,
        OPT_LABEL,
        OPT_OUT
    };
    static const struct option options[] = {
        {"host", required_argument, NULL, OPT_HOST},
        {"port", required_argument, NULL, OPT_PORT},
        {"mode", required_argument, NULL, OPT_MODE},
        {"size", required_argument, NULL, OPT_SIZE},
        {"conns", required_argument, NULL, OPT_CONNS},
        {"window", required_argument, NULL, OPT_WINDOW},
        {"warmup", required_argument, NULL, OPT_WARMUP},
        {"duration", required_argument, NULL, OPT_DURATION},
        {"interval", required_argument, NULL, OPT_INTERVAL},
        {"timeout", required_argument, NULL, OPT_TIMEOUT},
        {"validate", required_argument, NULL, OPT_VALIDATE},
        {"label", required_argument, NULL, OPT_LABEL},
        {"out", required_argument, NULL, OPT_OUT},
        {NULL, 0, NULL, 0}
    };
    bool port_set = false;
    bool mode_set = false;
    bool size_set = false;
    bool window_set = false;
    uint64_t parsed;
    int option;

    *config = (config_t){
        .host = "127.0.0.1",
        .connections = 1,
        .warmup_s = 10.0,
        .duration_s = 30.0,
        .interval_s = 1.0,
        .timeout_s = 10.0,
        .validate = VALIDATE_HEADER
    };

    opterr = 0;
    while ((option = getopt_long(argc, argv, "", options, NULL)) != -1) {
        switch (option) {
        case OPT_HOST:
            if (optarg[0] == '\0') {
                return -1;
            }
            config->host = optarg;
            break;
        case OPT_PORT:
            if (parse_u64(optarg, 1, 65535, &parsed) != 0) {
                return -1;
            }
            config->port = (uint16_t)parsed;
            port_set = true;
            break;
        case OPT_MODE:
            if (strcmp(optarg, "rr") == 0) {
                config->mode = MODE_RR;
            } else if (strcmp(optarg, "stream") == 0) {
                config->mode = MODE_STREAM;
            } else {
                return -1;
            }
            mode_set = true;
            break;
        case OPT_SIZE:
            if (parse_u64(optarg, 0, NBP_MAX_PAYLOAD, &parsed) != 0) {
                return -1;
            }
            config->payload_size = (uint32_t)parsed;
            size_set = true;
            break;
        case OPT_CONNS:
            if (parse_u64(optarg, 1, UINT64_C(0x1000000), &parsed) != 0) {
                return -1;
            }
            config->connections = (uint32_t)parsed;
            break;
        case OPT_WINDOW:
            if (parse_u64(optarg, 1, UINT64_MAX, &config->window) != 0) {
                return -1;
            }
            window_set = true;
            break;
        case OPT_WARMUP:
            if (parse_seconds(optarg, true, &config->warmup_s) != 0) {
                return -1;
            }
            break;
        case OPT_DURATION:
            if (parse_seconds(optarg, false, &config->duration_s) != 0) {
                return -1;
            }
            break;
        case OPT_INTERVAL:
            if (parse_seconds(optarg, false, &config->interval_s) != 0) {
                return -1;
            }
            break;
        case OPT_TIMEOUT:
            if (parse_seconds(optarg, false, &config->timeout_s) != 0) {
                return -1;
            }
            break;
        case OPT_VALIDATE:
            if (strcmp(optarg, "full") == 0) {
                config->validate = VALIDATE_FULL;
            } else if (strcmp(optarg, "header") == 0) {
                config->validate = VALIDATE_HEADER;
            } else {
                return -1;
            }
            break;
        case OPT_LABEL:
            config->label = optarg;
            break;
        case OPT_OUT:
            if (optarg[0] == '\0') {
                return -1;
            }
            config->out_path = optarg;
            break;
        default:
            return -1;
        }
    }
    if (optind != argc || !port_set || !mode_set || !size_set) {
        return -1;
    }

    parsed = (uint64_t)NBP_HDR_LEN + config->payload_size;
    if (!window_set) {
        config->window = 4 * parsed;
        if (config->window < 65536) {
            config->window = 65536;
        }
    }
    if (config->mode == MODE_STREAM && config->window < parsed) {
        return -1;
    }
    return 0;
}

uint64_t
monotonic_ns(void)
{
    struct timespec now;

    if (clock_gettime(CLOCK_MONOTONIC, &now) != 0) {
        return 0;
    }
    return (uint64_t)now.tv_sec * UINT64_C(1000000000) +
        (uint64_t)now.tv_nsec;
}

const char *
phase_name(run_phase_t phase)
{
    switch (phase) {
    case PHASE_CONNECT:
        return "connect";
    case PHASE_PREFLIGHT:
        return "preflight";
    case PHASE_WARMUP:
        return "warmup";
    case PHASE_MEASURE:
        return "measurement";
    case PHASE_DRAIN:
        return "drain";
    case PHASE_DONE:
        return "done";
    }
    return "unknown";
}

const char *
mode_name(run_mode_t mode)
{
    return mode == MODE_RR ? "rr" : "stream";
}

const char *
validate_name(validate_mode_t validate)
{
    return validate == VALIDATE_FULL ? "full" : "header";
}

void
app_fail(app_t *app, error_kind_t kind, const char *format, ...)
{
    va_list arguments;

    if (app->fatal) {
        return;
    }
    switch (kind) {
    case ERROR_CONNECT:
        app->connect_errors++;
        break;
    case ERROR_IO:
        app->io_errors++;
        break;
    case ERROR_PROTOCOL:
        app->protocol_errors++;
        break;
    }
    va_start(arguments, format);
    (void)vsnprintf(app->fatal_message, sizeof(app->fatal_message), format,
                    arguments);
    va_end(arguments);
    app->fatal = true;
    report_error(app, phase_name(app->phase), app->fatal_message);
    (void)fflush(app->out);
}

static uint64_t
seconds_to_ns(double seconds)
{
    long double nanoseconds = (long double)seconds * 1000000000.0L;

    if (nanoseconds >= (long double)UINT64_MAX) {
        return UINT64_MAX;
    }
    return (uint64_t)nanoseconds;
}

static uint64_t
deadline_after(uint64_t start, double seconds)
{
    uint64_t delta = seconds_to_ns(seconds);

    if (UINT64_MAX - start < delta) {
        return UINT64_MAX;
    }
    return start + delta;
}

static void
clear_interval(app_t *app)
{
    app->interval = (counters_t){0};
    if (app->interval_latency != NULL) {
        hdr_reset(app->interval_latency);
    }
}

static void
flush_output(app_t *app)
{
    if (!app->fatal && fflush(app->out) != 0) {
        app_fail(app, ERROR_IO, "flushing output: %s", strerror(errno));
    }
}

static void
emit_elapsed_intervals(app_t *app, uint64_t now_ns)
{
    while (!app->fatal && app->next_interval_ns < app->measurement_end_ns &&
           now_ns >= app->next_interval_ns) {
        double elapsed = (double)(app->next_interval_ns -
                                  app->measurement_start_ns) / 1000000000.0;

        report_interval(app, elapsed);
        clear_interval(app);
        flush_output(app);
        app->next_interval_ns = deadline_after(app->next_interval_ns,
                                               app->config.interval_s);
    }
}

void
app_response_completed(app_t *app, connection_t *connection,
                       const pending_request_t *request,
                       uint64_t completed_ns)
{
    (void)connection;
    app->last_progress_ns = completed_ns;
    app->run_totals.bytes_in += app->message_size;
    if (app->phase != PHASE_MEASURE) {
        return;
    }
    emit_elapsed_intervals(app, completed_ns);
    if (completed_ns >= app->measurement_end_ns || app->fatal) {
        return;
    }

    /*
     * Counting is completion based: a response contributes its request and
     * response wire bytes only when the full response completes inside the
     * measurement window. Requests completed during drain are not counted.
     */
    app->total.messages++;
    app->total.bytes_out += app->message_size;
    app->total.bytes_in += app->message_size;
    app->interval.messages++;
    app->interval.bytes_out += app->message_size;
    app->interval.bytes_in += app->message_size;

    if (app->config.mode == MODE_RR) {
        uint64_t latency_ns;

        if (request->start_ns == 0 || completed_ns < request->start_ns) {
            app_fail(app, ERROR_IO, "invalid request latency timestamp");
            return;
        }
        latency_ns = completed_ns - request->start_ns;
        if (latency_ns > (uint64_t)NBGEN_HISTOGRAM_MAX_NS) {
            latency_ns = (uint64_t)NBGEN_HISTOGRAM_MAX_NS;
        }
        (void)hdr_record_value_capped(app->latency, (int64_t)latency_ns);
        (void)hdr_record_value_capped(app->interval_latency,
                                      (int64_t)latency_ns);
    }
}

static void
refresh_all_connections(app_t *app)
{
    uint32_t i;

    for (i = 0; i < app->config.connections && !app->fatal; i++) {
        connection_update_interest(&app->connections[i]);
    }
}

static void
begin_preflight(app_t *app, uint64_t now_ns)
{
    int send_buffer;
    int receive_buffer;
    socklen_t length;
    int fd = app->connections[0].fd;

    length = sizeof(send_buffer);
    if (getsockopt(fd, SOL_SOCKET, SO_SNDBUF, &send_buffer, &length) != 0) {
        app_fail(app, ERROR_IO, "getsockopt(SO_SNDBUF): %s",
                 strerror(errno));
        return;
    }
    length = sizeof(receive_buffer);
    if (getsockopt(fd, SOL_SOCKET, SO_RCVBUF, &receive_buffer, &length) != 0) {
        app_fail(app, ERROR_IO, "getsockopt(SO_RCVBUF): %s",
                 strerror(errno));
        return;
    }
    report_metadata(app, send_buffer, receive_buffer);
    flush_output(app);
    if (app->fatal) {
        return;
    }
    app->phase = PHASE_PREFLIGHT;
    app->phase_start_ns = now_ns;
    refresh_all_connections(app);
}

static void
begin_warmup(app_t *app, uint64_t now_ns)
{
    flush_output(app);
    app->phase = PHASE_WARMUP;
    app->phase_start_ns = now_ns;
    refresh_all_connections(app);
}

static void
begin_measurement(app_t *app)
{
    uint64_t transition_ns;

    app->total = (counters_t){0};
    app->eagain_writes = 0;
    clear_interval(app);
    if (app->latency != NULL) {
        hdr_reset(app->latency);
    }
    if (getrusage(RUSAGE_SELF, &app->cpu_start) != 0) {
        app_fail(app, ERROR_IO, "getrusage at measurement start: %s",
                 strerror(errno));
        return;
    }

    transition_ns = monotonic_ns();
    app->phase = PHASE_MEASURE;
    app->phase_start_ns = transition_ns;
    app->measurement_start_ns = transition_ns;
    app->measurement_end_ns = deadline_after(transition_ns,
                                              app->config.duration_s);
    app->next_interval_ns = deadline_after(transition_ns,
                                           app->config.interval_s);
    report_phase(app, "measure_start", transition_ns);
    flush_output(app);
    if (app->fatal) {
        return;
    }
    refresh_all_connections(app);
}

static void
end_measurement(app_t *app)
{
    uint64_t transition_ns;
    uint32_t i;

    if (getrusage(RUSAGE_SELF, &app->cpu_end) != 0) {
        app_fail(app, ERROR_IO, "getrusage at measurement end: %s",
                 strerror(errno));
        return;
    }

    transition_ns = monotonic_ns();
    app->phase = PHASE_DRAIN;
    app->phase_start_ns = transition_ns;
    app->drain_deadline_ns = deadline_after(transition_ns, 5.0);
    report_phase(app, "measure_end", transition_ns);
    flush_output(app);
    if (app->fatal) {
        return;
    }

    emit_elapsed_intervals(app, transition_ns);
    report_interval(app, app->config.duration_s);
    clear_interval(app);
    flush_output(app);
    for (i = 0; i < app->config.connections && !app->fatal; i++) {
        connection_stop_issuing(&app->connections[i]);
    }
}

static void
finish_run(app_t *app)
{
    app->phase = PHASE_DONE;
    report_summary(app);
    flush_output(app);
}

static void
advance_phase(app_t *app, uint64_t now_ns)
{
    bool again = true;

    while (again && !app->fatal) {
        again = false;
        switch (app->phase) {
        case PHASE_CONNECT:
            if (app->connected_count == app->config.connections) {
                begin_preflight(app, now_ns);
                again = true;
            }
            break;
        case PHASE_PREFLIGHT:
            if (connections_preflight_complete(app)) {
                begin_warmup(app, now_ns);
                again = true;
            }
            break;
        case PHASE_WARMUP:
            if (now_ns >= deadline_after(app->phase_start_ns,
                                         app->config.warmup_s)) {
                begin_measurement(app);
                again = true;
            }
            break;
        case PHASE_MEASURE:
            if (now_ns >= app->measurement_end_ns) {
                end_measurement(app);
                again = true;
            } else {
                emit_elapsed_intervals(app, now_ns);
            }
            break;
        case PHASE_DRAIN:
            if (connections_drained(app)) {
                finish_run(app);
            } else if (now_ns >= app->drain_deadline_ns) {
                app_fail(app, ERROR_IO,
                         "outstanding responses did not drain within 5 seconds");
            }
            break;
        case PHASE_DONE:
            break;
        }
    }
}

static int
wait_timeout_ms(const app_t *app, uint64_t now_ns)
{
    uint64_t deadline;
    uint64_t delta;
    uint64_t milliseconds;

    switch (app->phase) {
    case PHASE_WARMUP:
        deadline = deadline_after(app->phase_start_ns, app->config.warmup_s);
        break;
    case PHASE_MEASURE:
        deadline = app->next_interval_ns < app->measurement_end_ns ?
            app->next_interval_ns : app->measurement_end_ns;
        break;
    case PHASE_DRAIN:
        deadline = app->drain_deadline_ns;
        break;
    case PHASE_CONNECT:
    case PHASE_PREFLIGHT:
        /* No phase deadline; only the progress timeout below applies. */
        deadline = UINT64_MAX;
        break;
    case PHASE_DONE:
        return -1;
    default:
        return -1;
    }
    if (deadline <= now_ns) {
        return 0;
    }
    delta = deadline - now_ns;
    if (app->phase != PHASE_DRAIN) {
        uint64_t stall = deadline_after(app->last_progress_ns,
                                        app->config.timeout_s);

        if (stall <= now_ns) {
            return 0;
        }
        if (stall - now_ns < delta) {
            delta = stall - now_ns;
        }
    }
    milliseconds = delta / 1000000;
    if (delta % 1000000 != 0) {
        milliseconds++;
    }
    return milliseconds > INT_MAX ? INT_MAX : (int)milliseconds;
}

static int
run(app_t *app)
{
    int event_capacity = (int)(app->config.connections * 2U);

    app->phase = PHASE_CONNECT;
    app->message_size = NBP_HDR_LEN + app->config.payload_size;
    app->ev = ev_new((int)app->config.connections);
    if (app->ev == NULL) {
        app_fail(app, ERROR_IO, "creating event loop: %s", strerror(errno));
        return -1;
    }
    app->events = calloc((size_t)event_capacity, sizeof(*app->events));
    if (app->events == NULL) {
        app_fail(app, ERROR_IO, "allocating event buffer: %s",
                 strerror(errno));
        return -1;
    }
    if (app->config.mode == MODE_RR) {
        int error = hdr_init(1, NBGEN_HISTOGRAM_MAX_NS, 3, &app->latency);

        if (error == 0) {
            error = hdr_init(1, NBGEN_HISTOGRAM_MAX_NS, 3,
                             &app->interval_latency);
        }
        if (error != 0) {
            app_fail(app, ERROR_IO, "initializing latency histogram: %s",
                     strerror(error));
            return -1;
        }
    }
    app->last_progress_ns = monotonic_ns();
    if (connections_open(app) != 0) {
        return -1;
    }

    while (!app->fatal && app->phase != PHASE_DONE) {
        uint64_t now_ns = monotonic_ns();
        int ready;
        int i;

        advance_phase(app, now_ns);
        if (app->fatal || app->phase == PHASE_DONE) {
            break;
        }
        /* The drain phase has its own deadline. */
        if (app->phase != PHASE_DRAIN &&
            now_ns >= deadline_after(app->last_progress_ns,
                                     app->config.timeout_s)) {
            app_fail(app, ERROR_IO, "no progress for %.9g s in phase %s",
                     app->config.timeout_s, phase_name(app->phase));
            break;
        }
        ready = ev_wait(app->ev, app->events, event_capacity,
                        wait_timeout_ms(app, now_ns));
        if (ready < 0) {
            if (errno == EINTR) {
                continue;
            }
            app_fail(app, ERROR_IO, "waiting for events: %s",
                     strerror(errno));
            break;
        }

        /* Apply phase deadlines before dispatching readiness from this batch. */
        advance_phase(app, monotonic_ns());
        for (i = 0; i < ready && !app->fatal &&
                    app->phase != PHASE_DONE; i++) {
            connection_t *connection = app->events[i].udata;

            connection_handle_event(connection, app->events[i].events);
        }
        advance_phase(app, monotonic_ns());
    }
    return app->fatal ? -1 : 0;
}

static void
cleanup(app_t *app)
{
    connections_close(app);
    free(app->events);
    app->events = NULL;
    if (app->ev != NULL) {
        ev_free(app->ev);
        app->ev = NULL;
    }
    hdr_close(app->latency);
    app->latency = NULL;
    hdr_close(app->interval_latency);
    app->interval_latency = NULL;
    if (app->close_out && app->out != NULL) {
        (void)fclose(app->out);
        app->out = NULL;
    }
}

int
main(int argc, char **argv)
{
    app_t app;
    config_t config;
    int result;

    if (parse_arguments(argc, argv, &config) != 0) {
        usage(stderr);
        return 2;
    }
    memset(&app, 0, sizeof(app));
    app.config = config;
    app.out = stdout;
    if (config.out_path != NULL) {
        app.out = fopen(config.out_path, "w");
        if (app.out == NULL) {
            app.out = stderr;
            report_error(&app, "connect", strerror(errno));
            (void)fflush(app.out);
            return 1;
        }
        app.close_out = true;
    }
    if (signal(SIGPIPE, SIG_IGN) == SIG_ERR) {
        app_fail(&app, ERROR_IO, "ignoring SIGPIPE: %s", strerror(errno));
        cleanup(&app);
        return 1;
    }

    result = run(&app);
    cleanup(&app);
    return result == 0 ? 0 : 1;
}
