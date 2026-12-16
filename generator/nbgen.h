#ifndef NBGEN_H
#define NBGEN_H

#include "ev.h"
#include "hdr/hdr_histogram.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/resource.h>

#define NBGEN_HISTOGRAM_MAX_NS INT64_C(60000000000)
#define NBGEN_MAX_HISTOGRAMS 1024
#define NBGEN_MAX_THREADS 256
#define NBGEN_RECV_CAPACITY (256U * 1024U)
#define NBGEN_CPU_FILE_MAX 4096
/* Responses still outstanding at the end of measurement get this long. */
#define NBGEN_DRAIN_NS UINT64_C(5000000000)

typedef enum {
    MODE_RR,
    MODE_STREAM
} run_mode_t;

typedef enum {
    VALIDATE_FULL,
    VALIDATE_HEADER
} validate_mode_t;

typedef enum {
    PHASE_CONNECT,
    PHASE_PREFLIGHT,
    PHASE_WARMUP,
    PHASE_MEASURE,
    PHASE_DRAIN,
    PHASE_DONE
} run_phase_t;

typedef enum {
    STOP_FIXED,        /* Adaptive stopping was off: the window is --duration. */
    STOP_RCIW,         /* The confidence interval became narrow enough. */
    STOP_MAX_DURATION  /* It did not, and --duration ended the window. */
} stop_reason_t;

typedef enum {
    ERROR_CONNECT,
    ERROR_IO,
    ERROR_PROTOCOL,
    ERROR_KINDS
} error_kind_t;

typedef struct {
    const char *host;
    uint16_t port;
    run_mode_t mode;
    uint32_t payload_size;
    uint32_t connections;
    uint32_t threads;
    uint64_t window;
    double warmup_s;
    double duration_s;
    double interval_s;
    double timeout_s;
    /* With rciw > 0, measurement ends at the first interval boundary after
     * at least `samples` intervals give a mean interval throughput whose
     * confidence interval, relative to the mean, is narrower than rciw. */
    double rciw;
    double confidence;
    uint64_t samples;
    validate_mode_t validate;
    bool busy_poll;
    const char *label;
    const char *out_path;
    const char *cpu_file_path;
} config_t;

typedef struct {
    uint64_t lag_ns;
    uint64_t read_ns;
    size_t cpu_file_length;
    /* The extra byte detects input that would otherwise be truncated. */
    char cpu_file[NBGEN_CPU_FILE_MAX + 1];
} phase_sample_t;

typedef struct {
    uint64_t messages;
    uint64_t bytes_out;
    uint64_t bytes_in;
} counters_t;

typedef struct {
    uint64_t id;
    uint64_t start_ns;
    bool full_validation;
    bool preflight;
} pending_request_t;

struct worker;
struct addrinfo;

typedef struct connection {
    struct worker *worker;
    uint32_t index;
    int fd;
    bool connected;
    /* Event interest last registered, so unchanged interest costs no call. */
    unsigned interest;

    uint64_t sequence;
    uint64_t measured_messages;
    uint32_t preflight_sent;
    uint32_t preflight_completed;

    pending_request_t *pending;
    pending_request_t rr_pending;
    size_t pending_capacity;
    size_t pending_head;
    size_t pending_count;

    bool send_active;
    size_t send_offset;
    uint8_t send_header[16];
    const uint8_t *send_payload;

    uint8_t response_header[16];
    size_t response_header_have;
    uint32_t response_payload_have;
} connection_t;

typedef struct {
    uint64_t messages;
    struct hdr_histogram *latency;
} interval_t;

typedef struct run {
    config_t config;
    FILE *out;
    uint32_t thread_count;
    struct worker **workers;
    int *affinity_cpus;
    size_t affinity_count;
    size_t affinity_mask_size;
    struct addrinfo *addresses;
    uint8_t *payload_templates;
    size_t message_size;

    /* The lock protects the CONNECT and PREFLIGHT barriers. The schedule
     * is fixed on release from the PREFLIGHT barrier. */
    pthread_mutex_t mutex;
    pthread_cond_t phase_changed;
    run_phase_t phase; /* Coordinator's phase for error reporting. */
    run_phase_t barrier_phase;
    uint32_t workers_ready;
    uint64_t warmup_start_ns;
    uint64_t measurement_start_ns;
    /* Fixed before the workers start measuring. With adaptive stopping the
     * coordinator moves it earlier while they measure. */
    _Atomic uint64_t measurement_end_ns;
    uint64_t duration_ns;
    uint64_t interval_ns;
    uint64_t interval_count;
    uint64_t timeout_ns;
    /* Written by the coordinator, read after the workers have joined. */
    stop_reason_t stop_reason;

    struct rusage cpu_start;
    struct rusage cpu_end;
    atomic_bool fatal;
    int abort_pipe[2];
    run_phase_t fatal_phase;
    char fatal_message[512];
    uint64_t errors[ERROR_KINDS];
} run_t;

typedef struct worker {
    run_t *run;
    pthread_t thread;
    uint32_t index;
    uint32_t connection_count;
    uint32_t connections_initialized;
    ev_t *ev;
    connection_t *connections;
    ev_event_t *events;
    uint32_t connected_count;
    uint32_t preflight_count;

    run_phase_t phase;
    /* Last connection establishment or completed response; a run with no
     * progress for config.timeout_s fails instead of waiting forever. */
    uint64_t last_progress_ns;

    counters_t run_totals;
    interval_t *intervals;
    interval_t *current_interval;
    uint64_t interval_end_ns;
    /* Intervals this worker will no longer count into. Stored with release
     * after their counts, so the coordinator can read those mid-run. */
    _Atomic uint64_t closed_intervals;
    uint64_t eagain_writes;
    uint64_t cpu_start_ns;
    uint64_t cpu_end_ns;
    uint64_t wait_start_ns;
    uint64_t wait_end_ns;
    bool wait_available;
    uint64_t busy_ns;
    uint64_t max_lag_ns;

    /* Responses are read in bulk and split in user space. */
    uint8_t receive_buffer[NBGEN_RECV_CAPACITY];
} worker_t;

static inline bool
run_failed(const run_t *run)
{
    return atomic_load_explicit(&run->fatal, memory_order_relaxed);
}

/* The end is a deadline, not a publication of other data: relaxed is enough. */
static inline uint64_t
run_measurement_end(const run_t *run)
{
    return atomic_load_explicit(&run->measurement_end_ns, memory_order_relaxed);
}

static inline uint64_t
run_drain_deadline(const run_t *run)
{
    uint64_t end = run_measurement_end(run);

    return UINT64_MAX - end < NBGEN_DRAIN_NS ? UINT64_MAX : end + NBGEN_DRAIN_NS;
}

uint64_t monotonic_ns(void);
uint64_t add_ns(uint64_t start, uint64_t delta);
const char *phase_name(run_phase_t phase);
const char *mode_name(run_mode_t mode);
const char *validate_name(validate_mode_t validate);

void run_fail(run_t *run, error_kind_t kind, const char *format, ...);
void worker_fail(worker_t *worker, error_kind_t kind, const char *format, ...);
void worker_response_completed(worker_t *worker, connection_t *connection,
                               const pending_request_t *request,
                               uint64_t completed_ns);
void *worker_run(void *argument);
void worker_cleanup(worker_t *worker);

int affinity_setup(run_t *run);
int worker_pin(worker_t *worker);

int connection_setup(run_t *run);
void connection_cleanup(run_t *run);
int connections_open(worker_t *worker);
void connections_close(worker_t *worker);
void connection_handle_event(connection_t *connection, unsigned events);
void connection_update_interest(connection_t *connection);
void connection_stop_issuing(connection_t *connection);
bool connections_drained(const worker_t *worker);

void report_metadata(run_t *run, int send_buffer, int receive_buffer);
void report_phase(run_t *run, const char *phase, uint64_t timestamp_ns,
                  const phase_sample_t *sample);
void report_results(run_t *run);
void report_error(run_t *run, const char *phase, const char *message);

#endif
