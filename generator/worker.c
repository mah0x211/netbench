#include "nbgen.h"

#include <errno.h>
#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

void
worker_response_completed(worker_t *worker,
                          const pending_request_t *request,
                          uint64_t completed_ns)
{
    const run_t *run = worker->run;
    interval_t *interval;
    uint64_t index;

    worker->last_progress_ns = completed_ns;
    worker->run_totals.bytes_in += run->message_size;
    if (request->preflight || completed_ns < run->measurement_start_ns ||
        completed_ns >= run->measurement_end_ns) {
        return;
    }

    /* Use the completion timestamp even if the event handler crossed a
     * phase boundary mid-batch. */
    index = (completed_ns - run->measurement_start_ns) /
        run->interval_ns;
    interval = &worker->intervals[index];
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
        worker->cpu_start_ns = thread_cpu_ns(worker);
        worker->phase = PHASE_MEASURE;
    }
    if (worker->phase == PHASE_MEASURE && now_ns >= run->measurement_end_ns) {
        uint32_t i;

        worker->cpu_end_ns = thread_cpu_ns(worker);
        worker->phase = PHASE_DRAIN;
        for (i = 0; i < worker->connection_count && !run_failed(run); i++) {
            connection_stop_issuing(&worker->connections[i]);
        }
    }
    if (worker->phase == PHASE_DRAIN) {
        if (connections_drained(worker)) {
            worker->phase = PHASE_DONE;
        } else if (now_ns >= run->drain_deadline_ns) {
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
    case PHASE_MEASURE:
        if (run->measurement_end_ns < deadline) {
            deadline = run->measurement_end_ns;
        }
        break;
    case PHASE_DRAIN:
        deadline = run->drain_deadline_ns;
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

    if (run_failed(run) || worker_pin(worker) != 0 ||
        worker_setup(worker, event_capacity) != 0) {
        return NULL;
    }

    while (!run_failed(run)) {
        uint64_t now_ns = monotonic_ns();
        int ready;
        int i;

        advance_phase(worker, now_ns);
        if (run_failed(run) || worker->phase == PHASE_DONE) {
            break;
        }
        now_ns = monotonic_ns();
        /* The drain phase has its own deadline. */
        if (worker->phase != PHASE_DRAIN &&
            now_ns >= add_ns(worker->last_progress_ns, run->timeout_ns)) {
            worker_fail(worker, ERROR_IO, "no progress for %.9g s in phase %s",
                        run->config.timeout_s, phase_name(worker->phase));
            break;
        }
        ready = ev_wait(worker->ev, worker->events, event_capacity,
                        wait_timeout_ms(worker, now_ns));
        if (ready < 0) {
            if (errno == EINTR) {
                continue;
            }
            worker_fail(worker, ERROR_IO, "waiting for events: %s",
                        strerror(errno));
            break;
        }

        /* Apply phase deadlines before dispatching readiness from this batch. */
        if (!run_failed(run)) {
            advance_phase(worker, monotonic_ns());
        }
        for (i = 0; i < ready && !run_failed(run) &&
                    worker->phase != PHASE_DONE; i++) {
            connection_t *connection = worker->events[i].udata;

            if (connection != NULL) {
                connection_handle_event(connection, worker->events[i].events);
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
