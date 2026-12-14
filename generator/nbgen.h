#ifndef NBGEN_H
#define NBGEN_H

#include "ev.h"
#include "hdr/hdr_histogram.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/resource.h>

#define NBGEN_HISTOGRAM_MAX_NS INT64_C(60000000000)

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
    CONN_CONNECTING,
    CONN_READY,
    CONN_WRITING,
    CONN_READING_HEADER,
    CONN_READING_PAYLOAD,
    CONN_CLOSED
} conn_state_t;

typedef enum {
    ERROR_CONNECT,
    ERROR_IO,
    ERROR_PROTOCOL
} error_kind_t;

typedef struct {
    const char *host;
    uint16_t port;
    run_mode_t mode;
    uint32_t payload_size;
    uint32_t connections;
    uint64_t window;
    double warmup_s;
    double duration_s;
    double interval_s;
    double timeout_s;
    validate_mode_t validate;
    const char *label;
    const char *out_path;
} config_t;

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

struct app;

typedef struct connection {
    struct app *app;
    uint32_t index;
    int fd;
    conn_state_t state;
    bool connected;
    /* Event interest last registered, so unchanged interest costs no call. */
    unsigned interest;

    uint64_t sequence;
    uint32_t preflight_sent;
    uint32_t preflight_completed;

    pending_request_t *pending;
    size_t pending_capacity;
    size_t pending_head;
    size_t pending_count;
    uint64_t outstanding_bytes;

    bool send_active;
    size_t send_offset;
    uint8_t send_header[16];
    const uint8_t *send_payload;

    uint8_t response_header[16];
    size_t response_header_have;
    uint32_t response_payload_have;
} connection_t;

typedef struct app {
    config_t config;
    FILE *out;
    bool close_out;
    ev_t *ev;
    connection_t *connections;
    ev_event_t *events;
    uint32_t connected_count;

    uint8_t *payload_templates;
    size_t message_size;

    run_phase_t phase;
    uint64_t phase_start_ns;
    uint64_t measurement_start_ns;
    uint64_t measurement_end_ns;
    uint64_t next_interval_ns;
    uint64_t drain_deadline_ns;
    /* Last connection establishment or completed response; a run with no
     * progress for config.timeout_s fails instead of waiting forever. */
    uint64_t last_progress_ns;

    counters_t total;
    counters_t interval;
    counters_t run_totals;
    struct hdr_histogram *latency;
    struct hdr_histogram *interval_latency;
    struct rusage cpu_start;
    struct rusage cpu_end;

    uint64_t eagain_writes;
    uint64_t connect_errors;
    uint64_t io_errors;
    uint64_t protocol_errors;

    bool fatal;
    char fatal_message[512];
} app_t;

uint64_t monotonic_ns(void);
const char *phase_name(run_phase_t phase);
const char *mode_name(run_mode_t mode);
const char *validate_name(validate_mode_t validate);

void app_fail(app_t *app, error_kind_t kind, const char *format, ...);
void app_response_completed(app_t *app, connection_t *connection,
                            const pending_request_t *request,
                            uint64_t completed_ns);

int connections_open(app_t *app);
void connections_close(app_t *app);
void connection_handle_event(connection_t *connection, unsigned events);
void connection_update_interest(connection_t *connection);
void connection_stop_issuing(connection_t *connection);
bool connections_preflight_complete(const app_t *app);
bool connections_drained(const app_t *app);

void report_metadata(app_t *app, int send_buffer, int receive_buffer);
void report_phase(app_t *app, const char *phase, uint64_t timestamp_ns);
void report_interval(app_t *app, double elapsed_s);
void report_summary(app_t *app);
void report_error(app_t *app, const char *phase, const char *message);

#endif
