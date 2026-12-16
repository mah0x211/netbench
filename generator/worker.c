#include "nbgen.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

void
worker_response_completed(worker_t *worker, connection_t *connection,
                          const pending_request_t *request,
                          uint64_t completed_ns)
{
    const run_t *run = worker->run;
    interval_t *interval;

    worker->last_progress_ns = completed_ns;
    worker->run_totals.bytes_in += run->message_size;
    if (request->preflight || completed_ns < run->measurement_start_ns ||
        completed_ns >= run_measurement_end(run)) {
        return;
    }

    /*
     * Use the completion timestamp even if the event handler crossed a
     * phase boundary mid-batch. Calculate the slot only when a completion
     * reaches a new interval, including when empty intervals were skipped.
     */
    if (completed_ns >= worker->interval_end_ns) {
        uint64_t index = (completed_ns - run->measurement_start_ns) /
            run->interval_ns;
        uint64_t start_ns = run->measurement_start_ns + index * run->interval_ns;

        worker->current_interval = &worker->intervals[index];
        worker->interval_end_ns = add_ns(start_ns, run->interval_ns);
    }
    interval = worker->current_interval;
    connection->measured_messages++;
    interval->messages++;

    if (interval->latency != NULL) {
        uint64_t latency_ns;

        if (request->start_ns == 0 || completed_ns < request->start_ns) {
            worker_fail(worker, ERROR_IO, "invalid request latency timestamp");
            return;
        }
        latency_ns = completed_ns - request->start_ns;
        if (latency_ns > (uint64_t)NBGEN_HISTOGRAM_MAX_NS) {
            latency_ns = (uint64_t)NBGEN_HISTOGRAM_MAX_NS;
        }
        (void)hdr_record_value(interval->latency, (int64_t)latency_ns);
    }
}

static void
wait_at_barrier(worker_t *worker, uint64_t now_ns)
{
    run_t *run = worker->run;

    (void)pthread_mutex_lock(&run->mutex);
    if (++run->workers_ready == run->thread_count) {
        (void)pthread_cond_broadcast(&run->phase_changed);
    }
    while (worker->phase == run->barrier_phase && !run_failed(run)) {
        (void)pthread_cond_wait(&run->phase_changed, &run->mutex);
    }
    if (!run_failed(run)) {
        worker->phase = run->barrier_phase;
    }
    (void)pthread_mutex_unlock(&run->mutex);

    /* The other workers' time spent reaching the barrier is not a stall
     * for this worker. Preserve the time already spent without progress. */
    worker->last_progress_ns += monotonic_ns() - now_ns;
}

static uint64_t
thread_cpu_ns(worker_t *worker)
{
    struct timespec cpu;

    if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &cpu) != 0) {
        worker_fail(worker, ERROR_IO, "sampling thread CPU time: %s",
                    strerror(errno));
        return 0;
    }
    return (uint64_t)cpu.tv_sec * UINT64_C(1000000000) +
        (uint64_t)cpu.tv_nsec;
}

static void
sample_thread_wait(worker_t *worker, bool start)
{
#ifdef __linux__
    uint64_t *wait_ns = start ? &worker->wait_start_ns : &worker->wait_end_ns;
    FILE *stat = fopen("/proc/thread-self/schedstat", "r");
    uint64_t runtime_ns;
    uint64_t timeslices;
    bool available = false;

    if (stat != NULL) {
        /* The fields are time on CPU, runnable wait time and timeslices. */
        available = fscanf(stat, "%" SCNu64 " %" SCNu64 " %" SCNu64,
                           &runtime_ns, wait_ns, &timeslices) == 3;
        (void)fclose(stat);
    }
    if (start) {
        worker->wait_available = available;
    } else {
        /* An all-zero sample indicates disabled scheduler statistics. */
        worker->wait_available = worker->wait_available && available &&
            (runtime_ns != 0 || worker->wait_end_ns != 0 || timeslices != 0) &&
            worker->wait_end_ns >= worker->wait_start_ns;
    }
#else
    (void)worker;
    (void)start;
#endif
}

static bool
sample_phase(worker_t *worker, uint64_t start_ns, phase_sample_t *sample)
{
    const char *path = worker->run->config.cpu_file_path;

    if (path != NULL) {
        int fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC);
        struct stat file_stat;
        size_t length = 0;
        int read_error = 0;
        int close_error;
        uint64_t end_ns;

        if (fd < 0) {
            worker_fail(worker, ERROR_IO, "opening --cpu-file %s: %s", path,
                        strerror(errno));
            return false;
        }
        if (fstat(fd, &file_stat) != 0) {
            int stat_error = errno;

            (void)close(fd);
            worker_fail(worker, ERROR_IO, "stat of --cpu-file %s: %s", path,
                        strerror(stat_error));
            return false;
        }
        if (!S_ISREG(file_stat.st_mode)) {
            (void)close(fd);
            worker_fail(worker, ERROR_IO, "--cpu-file %s must be a regular file",
                        path);
            return false;
        }
        while (length < sizeof(sample->cpu_file)) {
            ssize_t bytes = read(fd, sample->cpu_file + length,
                                 sizeof(sample->cpu_file) - length);

            if (bytes < 0) {
                if (errno == EINTR) {
                    continue;
                }
                read_error = errno;
                break;
            }
            if (bytes == 0) {
                break;
            }
            length += (size_t)bytes;
        }
        close_error = close(fd) == 0 ? 0 : errno;
        end_ns = monotonic_ns();
        if (read_error != 0 || close_error != 0) {
            worker_fail(worker, ERROR_IO, "%s --cpu-file %s: %s",
                        read_error != 0 ? "reading" : "closing", path,
                        strerror(read_error != 0 ? read_error : close_error));
            return false;
        }
        if (length > NBGEN_CPU_FILE_MAX) {
            worker_fail(worker, ERROR_IO, "--cpu-file %s exceeds %d bytes",
                        path, NBGEN_CPU_FILE_MAX);
            return false;
        }
        if (end_ns < start_ns) {
            worker_fail(worker, ERROR_IO, "sampling --cpu-file read time");
            return false;
        }
        sample->cpu_file_length = length;
        sample->read_ns = end_ns - start_ns;
    }
    return true;
}

static void
cross_measurement_boundary(worker_t *worker, run_phase_t phase)
{
    run_t *run = worker->run;
    bool start = phase == PHASE_MEASURE;
    uint64_t deadline_ns = start ? run->measurement_start_ns :
        run_measurement_end(run);
    uint64_t *thread_cpu = start ? &worker->cpu_start_ns : &worker->cpu_end_ns;
    uint64_t crossed_ns = monotonic_ns();
    uint64_t lag_ns;
    phase_sample_t sample;

    if (crossed_ns < deadline_ns) {
        worker_fail(worker, ERROR_IO, "sampling measurement edge time");
        return;
    }
    lag_ns = crossed_ns - deadline_ns;
    if (lag_ns > worker->max_lag_ns) {
        worker->max_lag_ns = lag_ns;
    }

    /* Worker 0 samples the server before collecting local stats or formatting
     * the record, so output and coordinator scheduling cannot delay the read. */
    if (worker->index == 0) {
        sample.lag_ns = lag_ns;
        if (!sample_phase(worker, crossed_ns, &sample)) {
            return;
        }
        if (getrusage(RUSAGE_SELF, start ? &run->cpu_start : &run->cpu_end) != 0) {
            worker_fail(worker, ERROR_IO, "getrusage at measurement %s: %s",
                        start ? "start" : "end", strerror(errno));
            return;
        }
    }
    *thread_cpu = thread_cpu_ns(worker);
    if (run_failed(run)) {
        return;
    }
    sample_thread_wait(worker, start);
    worker->phase = phase;
    if (worker->index == 0) {
        report_phase(run, start ? "measure_start" : "measure_end", deadline_ns,
                     &sample);
        if (fflush(run->out) != 0) {
            worker_fail(worker, ERROR_IO, "flushing output: %s", strerror(errno));
        }
    }
}

/*
 * Completions are timestamped after now_ns was taken, so none can still count
 * into an interval that ended by now_ns. Publishing that lets the coordinator
 * read those intervals while this worker goes on measuring.
 */
static void
publish_closed_intervals(worker_t *worker, uint64_t now_ns)
{
    const run_t *run = worker->run;
    uint64_t closed = run->interval_count;

    if (worker->phase == PHASE_MEASURE) {
        closed = (now_ns - run->measurement_start_ns) / run->interval_ns;
    }
    if (closed > atomic_load_explicit(&worker->closed_intervals,
                                      memory_order_relaxed)) {
        atomic_store_explicit(&worker->closed_intervals, closed,
                              memory_order_release);
    }
}

static void
advance_phase(worker_t *worker, uint64_t now_ns)
{
    const run_t *run = worker->run;
    bool barrier_released = false;

    if ((worker->phase == PHASE_CONNECT &&
         worker->connected_count == worker->connection_count) ||
        (worker->phase == PHASE_PREFLIGHT &&
         worker->preflight_count == worker->connection_count)) {
        wait_at_barrier(worker, now_ns);
        if (run_failed(run)) {
            return;
        }
        now_ns = monotonic_ns();
        barrier_released = true;
    }
    if (worker->phase == PHASE_WARMUP && now_ns >= run->measurement_start_ns) {
        cross_measurement_boundary(worker, PHASE_MEASURE);
    }
    if (worker->phase == PHASE_MEASURE &&
        now_ns >= run_measurement_end(run) && !run_failed(run)) {
        uint32_t i;

        cross_measurement_boundary(worker, PHASE_DRAIN);
        for (i = 0; i < worker->connection_count && !run_failed(run); i++) {
            connection_stop_issuing(&worker->connections[i]);
        }
    }
    /* Only adaptive stopping reads the closed intervals. */
    if (run->config.rciw > 0.0 &&
        (worker->phase == PHASE_MEASURE || worker->phase == PHASE_DRAIN)) {
        publish_closed_intervals(worker, now_ns);
    }
    if (worker->phase == PHASE_DRAIN) {
        if (connections_drained(worker)) {
            worker->phase = PHASE_DONE;
        } else if (now_ns >= run_drain_deadline(run)) {
            worker_fail(worker, ERROR_IO,
                        "outstanding responses did not drain within 5 seconds");
        }
    } else if (barrier_released) {
        uint32_t i;

        for (i = 0; i < worker->connection_count && !run_failed(run); i++) {
            connection_update_interest(&worker->connections[i]);
        }
    }
}

static int
wait_timeout_ms(const worker_t *worker, uint64_t now_ns)
{
    const run_t *run = worker->run;
    uint64_t deadline = add_ns(worker->last_progress_ns, run->timeout_ns);
    uint64_t delta;
    uint64_t milliseconds;

    switch (worker->phase) {
    case PHASE_WARMUP:
        if (run->measurement_start_ns < deadline) {
            deadline = run->measurement_start_ns;
        }
        break;
    case PHASE_MEASURE: {
        uint64_t end = run_measurement_end(run);

        if (end < deadline) {
            deadline = end;
        }
        /* With adaptive stopping, wake at every interval boundary to publish
         * the closed interval and to notice an end moved earlier. */
        if (run->config.rciw > 0.0) {
            uint64_t boundary = run->measurement_start_ns +
                ((now_ns - run->measurement_start_ns) / run->interval_ns + 1) *
                run->interval_ns;

            if (boundary < deadline) {
                deadline = boundary;
            }
        }
        break;
    }
    case PHASE_DRAIN:
        deadline = run_drain_deadline(run);
        break;
    case PHASE_CONNECT:
    case PHASE_PREFLIGHT:
    case PHASE_DONE:
        break;
    }
    if (deadline <= now_ns) {
        return 0;
    }
    delta = deadline - now_ns;
    milliseconds = delta / 1000000 + (delta % 1000000 != 0);
    return milliseconds > INT_MAX ? INT_MAX : (int)milliseconds;
}

static int
worker_setup(worker_t *worker, int event_capacity)
{
    const run_t *run = worker->run;

    worker->ev = ev_new((int)worker->connection_count + 1);
    if (worker->ev == NULL ||
        ev_add(worker->ev, run->abort_pipe[0], EV_READ, NULL) != 0) {
        worker_fail(worker, ERROR_IO, "creating event loop: %s", strerror(errno));
        return -1;
    }
    worker->events = calloc((size_t)event_capacity, sizeof(*worker->events));
    if (worker->events == NULL) {
        worker_fail(worker, ERROR_IO, "allocating event buffer: %s",
                    strerror(errno));
        return -1;
    }
    /* Keep completed interval histograms for reporting after the joins. */
    if (run->interval_count > SIZE_MAX / sizeof(*worker->intervals)) {
        worker_fail(worker, ERROR_IO, "too many measurement intervals");
        return -1;
    }
    worker->intervals = calloc((size_t)run->interval_count,
                               sizeof(*worker->intervals));
    if (worker->intervals == NULL) {
        worker_fail(worker, ERROR_IO, "allocating intervals: %s",
                    strerror(errno));
        return -1;
    }
    if (run->config.mode == MODE_RR) {
        uint64_t i;

        for (i = 0; i < run->interval_count; i++) {
            int error;

            if (run_failed(run)) {
                return -1;
            }
            error = hdr_init(1, NBGEN_HISTOGRAM_MAX_NS, 3,
                             &worker->intervals[i].latency);
            if (error != 0) {
                worker_fail(worker, ERROR_IO, "initializing latency histogram: %s",
                            strerror(error));
                return -1;
            }
        }
    }
    worker->last_progress_ns = monotonic_ns();
    return connections_open(worker);
}

void *
worker_run(void *argument)
{
    worker_t *worker = argument;
    const run_t *run = worker->run;
    int event_capacity = (int)(worker->connection_count * 2U + 1U);
    uint64_t now_ns;

    if (run_failed(run) || worker_pin(worker) != 0 ||
        worker_setup(worker, event_capacity) != 0) {
        return NULL;
    }

    now_ns = monotonic_ns();
    while (!run_failed(run)) {
        run_phase_t phase = worker->phase;
        bool measure_work;
        bool busy_poll;
        uint64_t work_start_ns;
        int ready;
        int i;

        advance_phase(worker, now_ns);
        if (run_failed(run) || worker->phase == PHASE_DONE) {
            break;
        }
        if (worker->phase != phase) {
            /* A phase transition can wait at a barrier or flush a record. */
            now_ns = monotonic_ns();
        }
        /* The drain phase has its own deadline. */
        if (worker->phase != PHASE_DRAIN &&
            now_ns >= add_ns(worker->last_progress_ns, run->timeout_ns)) {
            worker_fail(worker, ERROR_IO, "no progress for %.9g s in phase %s",
                        run->config.timeout_s, phase_name(worker->phase));
            break;
        }
        measure_work = worker->phase == PHASE_WARMUP ||
            worker->phase == PHASE_MEASURE;
        /* On loopback the server's send() pays to wake a blocked worker.
         * Polling keeps that wakeup cost off the server's CPU. */
        busy_poll = run->config.busy_poll && measure_work;
        work_start_ns = now_ns;
        ready = ev_wait(worker->ev, worker->events, event_capacity,
                        busy_poll ? 0 : wait_timeout_ms(worker, now_ns));
        if (ready < 0) {
            if (errno == EINTR) {
                now_ns = monotonic_ns();
                continue;
            }
            worker_fail(worker, ERROR_IO, "waiting for events: %s",
                        strerror(errno));
            break;
        }

        now_ns = monotonic_ns();
        if (ready == 0 || run_failed(run)) {
            continue;
        }
        if (!busy_poll) {
            work_start_ns = now_ns;
        }
        /* Apply phase deadlines before dispatching readiness from this batch. */
        advance_phase(worker, now_ns);
        for (i = 0; i < ready && !run_failed(run) &&
                    worker->phase != PHASE_DONE; i++) {
            connection_t *connection = worker->events[i].udata;

            if (connection != NULL) {
                connection_handle_event(connection, worker->events[i].events);
            }
        }
        /* Reuse the batch end for the next wait's deadline and start time. */
        now_ns = monotonic_ns();
        if (measure_work) {
            /* A batch can straddle either edge of the measurement window. */
            uint64_t start_ns = work_start_ns > run->measurement_start_ns ?
                work_start_ns : run->measurement_start_ns;
            uint64_t measurement_end_ns = run_measurement_end(run);
            uint64_t end_ns = now_ns < measurement_end_ns ?
                now_ns : measurement_end_ns;

            if (end_ns > start_ns) {
                worker->busy_ns += end_ns - start_ns;
            }
        }
    }
    return NULL;
}

void
worker_cleanup(worker_t *worker)
{
    uint64_t i;

    if (worker->intervals != NULL) {
        for (i = 0; i < worker->run->interval_count &&
                    worker->intervals[i].latency != NULL; i++) {
            hdr_close(worker->intervals[i].latency);
        }
    }
    free(worker->intervals);
    connections_close(worker);
    free(worker->events);
    ev_free(worker->ev);
    free(worker);
}
