#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE
#endif

#include "nbgen.h"

#ifdef __linux__
#include <errno.h>
#include <limits.h>
#include <sched.h>
#include <stdlib.h>
#include <string.h>
#endif

int
affinity_setup(run_t *run)
{
#ifdef __linux__
    int capacity = CPU_SETSIZE;
    cpu_set_t *mask;
    size_t mask_size;
    size_t count;
    size_t index = 0;
    int cpu;

    /* EINVAL means the kernel's mask is larger than the supplied buffer. */
    for (;;) {
        int error;

        mask_size = CPU_ALLOC_SIZE(capacity);
        mask = CPU_ALLOC(capacity);
        if (mask == NULL) {
            run_fail(run, ERROR_IO, "allocating CPU affinity mask: %s",
                     strerror(errno));
            return -1;
        }
        CPU_ZERO_S(mask_size, mask);
        if (sched_getaffinity(0, mask_size, mask) == 0) {
            break;
        }
        error = errno;
        CPU_FREE(mask);
        if (error != EINVAL || capacity > INT_MAX / 2) {
            run_fail(run, ERROR_IO, "sched_getaffinity: %s", strerror(error));
            return -1;
        }
        capacity *= 2;
    }

    count = (size_t)CPU_COUNT_S(mask_size, mask);
    run->affinity_cpus = calloc(count, sizeof(*run->affinity_cpus));
    if (run->affinity_cpus == NULL) {
        run_fail(run, ERROR_IO, "allocating CPU affinity list: %s",
                 strerror(errno));
        CPU_FREE(mask);
        return -1;
    }
    for (cpu = 0; cpu < capacity && index < count; cpu++) {
        if (CPU_ISSET_S(cpu, mask_size, mask)) {
            run->affinity_cpus[index++] = cpu;
        }
    }
    CPU_FREE(mask);
    run->affinity_count = count;
    run->affinity_mask_size = mask_size;
#else
    (void)run;
#endif
    return 0;
}

int
worker_pin(worker_t *worker)
{
#ifdef __linux__
    const run_t *run = worker->run;
    size_t mask_size = run->affinity_mask_size;
    cpu_set_t *mask;
    int cpu;
    int error;

    /* Either all workers get distinct CPUs or all inherit the full mask. */
    if (run->affinity_count < run->thread_count) {
        return 0;
    }
    cpu = run->affinity_cpus[worker->index];
    mask = calloc(1, mask_size);
    if (mask == NULL) {
        worker_fail(worker, ERROR_IO, "allocating worker CPU mask: %s",
                    strerror(errno));
        return -1;
    }
    CPU_SET_S(cpu, mask_size, mask);
    error = pthread_setaffinity_np(pthread_self(), mask_size, mask);
    free(mask);
    if (error != 0) {
        worker_fail(worker, ERROR_IO,
                    "pinning worker %u to CPU %d: %s", worker->index, cpu,
                    strerror(error));
        return -1;
    }
#else
    (void)worker;
#endif
    return 0;
}
