#include "nbgen.h"

#include "nbp.h"
#include "stop.h"

#include <errno.h>
#include <getopt.h>
#include <math.h>
#include <signal.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>

static void
usage(FILE *stream)
{
    (void)fprintf(stream,
        "usage: nbgen --host H --port P --mode stream|rr --size BYTES "
        "--conns N\n"
        "             [--window BYTES] [--warmup SEC] [--duration SEC]\n"
        "             [--interval SEC] [--rciw R] [--confidence C] "
        "[--samples N]\n"
        "             [--timeout SEC] [--validate full|header]\n"
        "             [--threads N] [--no-busy-poll] [--label TEXT] [--out FILE]\n"
        "             [--cpu-file PATH]\n");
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
parse_fraction(const char *text, double *value)
{
    char *end = NULL;
    double parsed;

    if (text[0] == '\0') {
        return -1;
    }
    errno = 0;
    parsed = strtod(text, &end);
    if (errno != 0 || end == text || *end != '\0' || !isfinite(parsed) ||
        parsed < 0.0 || parsed >= 1.0) {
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
        OPT_THREADS,
        OPT_WINDOW,
        OPT_WARMUP,
        OPT_DURATION,
        OPT_INTERVAL,
        OPT_RCIW,
        OPT_CONFIDENCE,
        OPT_SAMPLES,
        OPT_TIMEOUT,
        OPT_VALIDATE,
        OPT_NO_BUSY_POLL,
        OPT_LABEL,
        OPT_OUT,
        OPT_CPU_FILE
    };
    static const struct option options[] = {
        {"host", required_argument, NULL, OPT_HOST},
        {"port", required_argument, NULL, OPT_PORT},
        {"mode", required_argument, NULL, OPT_MODE},
        {"size", required_argument, NULL, OPT_SIZE},
        {"conns", required_argument, NULL, OPT_CONNS},
        {"threads", required_argument, NULL, OPT_THREADS},
        {"window", required_argument, NULL, OPT_WINDOW},
        {"warmup", required_argument, NULL, OPT_WARMUP},
        {"duration", required_argument, NULL, OPT_DURATION},
        {"interval", required_argument, NULL, OPT_INTERVAL},
        {"rciw", required_argument, NULL, OPT_RCIW},
        {"confidence", required_argument, NULL, OPT_CONFIDENCE},
        {"samples", required_argument, NULL, OPT_SAMPLES},
        {"timeout", required_argument, NULL, OPT_TIMEOUT},
        {"validate", required_argument, NULL, OPT_VALIDATE},
        {"no-busy-poll", no_argument, NULL, OPT_NO_BUSY_POLL},
        {"label", required_argument, NULL, OPT_LABEL},
        {"out", required_argument, NULL, OPT_OUT},
        {"cpu-file", required_argument, NULL, OPT_CPU_FILE},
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
        .threads = 1,
        .warmup_s = 10.0,
        .duration_s = 30.0,
        .interval_s = 1.0,
        .confidence = 0.95,
        .samples = 15,
        .timeout_s = 10.0,
        .validate = VALIDATE_HEADER,
        .busy_poll = true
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
            /* The size of a whole message, header included. */
            if (parse_u64(optarg, NBP_HDR_LEN, NBP_MAX_MESSAGE, &parsed) != 0) {
                return -1;
            }
            config->payload_size = (uint32_t)parsed - NBP_HDR_LEN;
            size_set = true;
            break;
        case OPT_CONNS:
            if (parse_u64(optarg, 1, UINT64_C(0x1000000), &parsed) != 0) {
                return -1;
            }
            config->connections = (uint32_t)parsed;
            break;
        case OPT_THREADS:
            if (parse_u64(optarg, 1, NBGEN_MAX_THREADS, &parsed) != 0) {
                return -1;
            }
            config->threads = (uint32_t)parsed;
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
        case OPT_RCIW:
            if (parse_fraction(optarg, &config->rciw) != 0) {
                return -1;
            }
            break;
        case OPT_CONFIDENCE:
            if (parse_fraction(optarg, &config->confidence) != 0 ||
                !stop_confidence_supported(config->confidence)) {
                return -1;
            }
            break;
        case OPT_SAMPLES:
            /* One sample has no variance to estimate. */
            if (parse_u64(optarg, 2, NBGEN_MAX_HISTOGRAMS, &config->samples) != 0) {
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
        case OPT_NO_BUSY_POLL:
            config->busy_poll = false;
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
        case OPT_CPU_FILE:
            config->cpu_file_path = optarg;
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
    if (config->mode == MODE_STREAM) {
        if (config->window < parsed) {
            return -1;
        }
        config->connections = 1;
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

static void
fail(run_t *run, run_phase_t phase, error_kind_t kind, const char *format,
     va_list arguments)
{
    if (atomic_exchange_explicit(&run->fatal, true, memory_order_relaxed)) {
        return;
    }
    run->errors[kind]++;
    run->fatal_phase = phase;
    (void)vsnprintf(run->fatal_message, sizeof(run->fatal_message), format,
                    arguments);

    /* A single byte left in the pipe wakes every event loop. The coordinator
     * reads the winning error only after joining all started workers. */
    if (run->abort_pipe[1] >= 0) {
        ssize_t written;

        do {
            written = write(run->abort_pipe[1], "!", 1);
        } while (written < 0 && errno == EINTR);
    }
    (void)pthread_mutex_lock(&run->mutex);
    (void)pthread_cond_broadcast(&run->phase_changed);
    (void)pthread_mutex_unlock(&run->mutex);
}

void
run_fail(run_t *run, error_kind_t kind, const char *format, ...)
{
    va_list arguments;

    va_start(arguments, format);
    fail(run, run->phase, kind, format, arguments);
    va_end(arguments);
}

void
worker_fail(worker_t *worker, error_kind_t kind, const char *format, ...)
{
    va_list arguments;

    va_start(arguments, format);
    fail(worker->run, worker->phase, kind, format, arguments);
    va_end(arguments);
}

static uint64_t
seconds_to_ns(double seconds)
{
    long double nanoseconds = roundl((long double)seconds * 1000000000.0L);

    if (nanoseconds >= (long double)UINT64_MAX) {
        return UINT64_MAX;
    }
    return (uint64_t)nanoseconds;
}

uint64_t
add_ns(uint64_t start, uint64_t delta)
{
    if (UINT64_MAX - start < delta) {
        return UINT64_MAX;
    }
    return start + delta;
}

static bool
flush_output(run_t *run)
{
    if (fflush(run->out) != 0) {
        run_fail(run, ERROR_IO, "flushing output: %s", strerror(errno));
        return false;
    }
    return !run_failed(run);
}

static bool
wait_for_workers(run_t *run)
{
    (void)pthread_mutex_lock(&run->mutex);
    while (run->workers_ready < run->thread_count && !run_failed(run)) {
        (void)pthread_cond_wait(&run->phase_changed, &run->mutex);
    }
    (void)pthread_mutex_unlock(&run->mutex);
    return !run_failed(run);
}

static void
release_workers(run_t *run, run_phase_t phase)
{
    run->phase = phase;
    (void)pthread_mutex_lock(&run->mutex);
    run->workers_ready = 0;
    run->barrier_phase = phase;
    (void)pthread_cond_broadcast(&run->phase_changed);
    (void)pthread_mutex_unlock(&run->mutex);
}

static bool
write_metadata(run_t *run)
{
    int send_buffer;
    int receive_buffer;
    socklen_t length;
    int fd = run->workers[0]->connections[0].fd;

    length = sizeof(send_buffer);
    if (getsockopt(fd, SOL_SOCKET, SO_SNDBUF, &send_buffer, &length) != 0) {
        run_fail(run, ERROR_IO, "getsockopt(SO_SNDBUF): %s", strerror(errno));
        return false;
    }
    length = sizeof(receive_buffer);
    if (getsockopt(fd, SOL_SOCKET, SO_RCVBUF, &receive_buffer, &length) != 0) {
        run_fail(run, ERROR_IO, "getsockopt(SO_RCVBUF): %s", strerror(errno));
        return false;
    }
    report_metadata(run, send_buffer, receive_buffer);
    return flush_output(run);
}

/* Sleeps in slices so that a failing worker does not keep the coordinator
 * from returning for up to a whole interval. */
static void
sleep_until(const run_t *run, uint64_t deadline_ns)
{
    const uint64_t slice_ns = UINT64_C(100000000);
    uint64_t now_ns;

    while (!run_failed(run) && (now_ns = monotonic_ns()) < deadline_ns) {
        uint64_t delta = deadline_ns - now_ns < slice_ns ?
            deadline_ns - now_ns : slice_ns;
        struct timespec pause = {
            .tv_sec = (time_t)(delta / UINT64_C(1000000000)),
            .tv_nsec = (long)(delta % UINT64_C(1000000000))
        };

        (void)nanosleep(&pause, NULL);
    }
}

static uint64_t
closed_intervals(const run_t *run)
{
    uint64_t closed = UINT64_MAX;
    uint32_t i;

    for (i = 0; i < run->thread_count; i++) {
        uint64_t value = atomic_load_explicit(
            &run->workers[i]->closed_intervals, memory_order_acquire);

        if (value < closed) {
            closed = value;
        }
    }
    return closed;
}

/*
 * Add each interval's throughput as a sample once every worker has closed
 * the interval. When the samples are enough, end the window at the next
 * interval boundary rather than at the one just passed: worker 0 reads the
 * server's CPU time when it crosses the end, which must lie ahead of it.
 */
static void
watch_measurement(run_t *run)
{
    const uint64_t poll_ns = UINT64_C(1000000);
    double interval_s = (double)run->interval_ns / 1000000000.0;
    uint64_t end = run_measurement_end(run);
    stop_stats_t stats = {0};
    uint64_t index;

    for (index = 0; !run_failed(run); index++) {
        uint64_t closes_ns = add_ns(run->measurement_start_ns,
                                    (index + 1) * run->interval_ns);
        uint64_t messages = 0;
        uint64_t now_ns;
        uint64_t boundary;
        uint32_t i;

        if (closes_ns >= end) {
            return;
        }
        sleep_until(run, add_ns(closes_ns, poll_ns));
        while (!run_failed(run) && closed_intervals(run) <= index) {
            sleep_until(run, add_ns(monotonic_ns(), poll_ns));
        }
        if (run_failed(run)) {
            return;
        }
        for (i = 0; i < run->thread_count; i++) {
            messages += run->workers[i]->intervals[index].messages;
        }
        stop_stats_add(&stats, (double)messages / interval_s);
        if (stats.count < run->config.samples ||
            !(stop_rciw(&stats, run->config.confidence) < run->config.rciw)) {
            continue;
        }
        now_ns = monotonic_ns();
        boundary = add_ns(run->measurement_start_ns,
                          ((now_ns - run->measurement_start_ns) /
                           run->interval_ns + 1) * run->interval_ns);
        if (boundary < end) {
            atomic_store_explicit(&run->measurement_end_ns, boundary,
                                  memory_order_relaxed);
        }
        run->stop_reason = STOP_RCIW;
        return;
    }
}

static void
coordinate_run(run_t *run)
{
    if (!wait_for_workers(run) || !write_metadata(run)) {
        return;
    }
    release_workers(run, PHASE_PREFLIGHT);
    if (!wait_for_workers(run)) {
        return;
    }

    run->warmup_start_ns = monotonic_ns();
    run->measurement_start_ns = add_ns(run->warmup_start_ns,
                                       seconds_to_ns(run->config.warmup_s));
    atomic_store_explicit(&run->measurement_end_ns,
                          add_ns(run->measurement_start_ns, run->duration_ns),
                          memory_order_relaxed);
    run->stop_reason = run->config.rciw > 0.0 ? STOP_MAX_DURATION : STOP_FIXED;
    /* Worker 0 now owns phase output until the coordinator joins all workers. */
    release_workers(run, PHASE_WARMUP);
    if (run->config.rciw > 0.0) {
        watch_measurement(run);
    }
}

static uint32_t
start_workers(run_t *run)
{
    uint32_t i;

    run->workers = calloc(run->thread_count, sizeof(*run->workers));
    if (run->workers == NULL) {
        run_fail(run, ERROR_IO, "allocating worker list: %s", strerror(errno));
        return 0;
    }
    for (i = 0; i < run->thread_count && !run_failed(run); i++) {
        worker_t *worker = calloc(1, sizeof(*worker));
        int error;

        if (worker == NULL) {
            run_fail(run, ERROR_IO, "allocating worker %u: %s", i,
                     strerror(errno));
            break;
        }
        worker->run = run;
        worker->index = i;
        worker->connection_count = run->config.connections / run->thread_count +
            (i < run->config.connections % run->thread_count);
        error = pthread_create(&worker->thread, NULL, worker_run, worker);
        if (error != 0) {
            run_fail(run, ERROR_IO, "starting worker %u: %s", i, strerror(error));
            free(worker);
            break;
        }
        run->workers[i] = worker;
    }
    return i;
}

static void
execute(run_t *run)
{
    uint32_t started = 0;
    uint32_t i;

    if (signal(SIGPIPE, SIG_IGN) == SIG_ERR) {
        run_fail(run, ERROR_IO, "ignoring SIGPIPE: %s", strerror(errno));
    } else if (pipe(run->abort_pipe) != 0) {
        run_fail(run, ERROR_IO, "creating wakeup pipe: %s", strerror(errno));
    } else if (affinity_setup(run) == 0 && connection_setup(run) == 0) {
        started = start_workers(run);
        if (started == run->thread_count) {
            coordinate_run(run);
        }
    }

    for (i = 0; i < started; i++) {
        (void)pthread_join(run->workers[i]->thread, NULL);
    }
    if (!run_failed(run)) {
        run->phase = PHASE_DONE;
        report_results(run);
        (void)flush_output(run);
    }
    if (run_failed(run)) {
        report_error(run, phase_name(run->fatal_phase), run->fatal_message);
        (void)fflush(run->out);
    }
    for (i = 0; i < started; i++) {
        worker_cleanup(run->workers[i]);
    }
    free(run->workers);
    free(run->affinity_cpus);
    connection_cleanup(run);
    if (run->abort_pipe[0] >= 0) {
        (void)close(run->abort_pipe[0]);
        (void)close(run->abort_pipe[1]);
    }
}

int
main(int argc, char **argv)
{
    run_t run = {.mutex = PTHREAD_MUTEX_INITIALIZER, .abort_pipe = {-1, -1}};
    int error;

    if (parse_arguments(argc, argv, &run.config) != 0) {
        usage(stderr);
        return 2;
    }
    atomic_init(&run.fatal, false);
    run.thread_count = run.config.threads < run.config.connections ?
        run.config.threads : run.config.connections;
    run.message_size = NBP_HDR_LEN + run.config.payload_size;
    run.duration_ns = seconds_to_ns(run.config.duration_s);
    run.interval_ns = seconds_to_ns(run.config.interval_s);
    run.interval_count = run.duration_ns / run.interval_ns +
        (run.duration_ns % run.interval_ns != 0);
    /* Bound the total across workers, including in stream mode. */
    if (run.interval_count > NBGEN_MAX_HISTOGRAMS / run.thread_count) {
        (void)fprintf(stderr, "nbgen: --threads, --duration and --interval "
                      "give more than %d interval histograms\n",
                      NBGEN_MAX_HISTOGRAMS);
        return 2;
    }
    if (run.config.rciw > 0.0 && run.config.samples > run.interval_count) {
        (void)fprintf(stderr, "nbgen: --samples exceeds the intervals in "
                      "--duration\n");
        return 2;
    }
    run.timeout_ns = seconds_to_ns(run.config.timeout_s);
    run.out = stdout;
    if (run.config.out_path != NULL) {
        run.out = fopen(run.config.out_path, "w");
        if (run.out == NULL) {
            run.out = stderr;
            report_error(&run, "connect", strerror(errno));
            (void)fflush(run.out);
            return 1;
        }
    }

    error = pthread_cond_init(&run.phase_changed, NULL);
    if (error == 0) {
        execute(&run);
        (void)pthread_cond_destroy(&run.phase_changed);
    } else {
        report_error(&run, "connect", strerror(error));
        (void)fflush(run.out);
    }
    (void)pthread_mutex_destroy(&run.mutex);
    if (run.out != stdout) {
        (void)fclose(run.out);
    }
    return error != 0 || run_failed(&run) ? 1 : 0;
}
