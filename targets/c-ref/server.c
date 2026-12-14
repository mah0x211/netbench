#include "ev.h"
#include "nbp.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

/* Large enough for the largest message, so one message never wraps. */
#define BUFFER_CAPACITY ((size_t)NBP_HDR_LEN + (size_t)NBP_MAX_PAYLOAD)
#define DEFAULT_RECV_SIZE 16384
#define MAX_RECV_SIZE (1L << 30)
#define EVENT_CAPACITY 256
#define ACCEPT_LIMIT 64
#define WAIT_TIMEOUT_MS 100
#define MAX_WORKERS 1024

typedef struct connection connection_t;

typedef struct {
    uint64_t connections;
    uint64_t messages;
    uint64_t bytes_in;
    uint64_t bytes_out;
} stats_t;

struct connection {
    int fd;
    unsigned interest; /* registered directions (level-triggered only) */
    bool closed;
    /*
     * Whether a read or a write may make progress. They are set when the
     * loop reports the direction ready and cleared when the direction is
     * exhausted, so with edge-triggered notification they carry readiness
     * from one report to the next.
     */
    bool readable;
    bool writable;
    /* The peer closed or an error is pending: read until EOF or EAGAIN. */
    bool hung_up;
    connection_t *previous;
    connection_t *next;
    connection_t *dead_next;

    /*
     * buffer[start, received) holds bytes not yet handled. While
     * response_len is nonzero, the message at buffer[start] is being echoed
     * and response_sent of its bytes have been written.
     */
    size_t start;
    size_t received;
    size_t response_len;
    size_t response_sent;
    uint8_t buffer[BUFFER_CAPACITY];
};

/*
 * The listener thread accepts connections and hands them, in turn, to the
 * workers, each of which serves its connections on its own event loop. A
 * connection is queued for a worker and the worker is woken through its pipe
 * when its queue was empty; the worker takes the whole queue when woken.
 */
typedef struct queued queued_t;

struct queued {
    int fd;
    queued_t *next;
};

typedef struct {
    pthread_t thread;
    ev_t *ev;
    size_t recv_size;
    int wake_read;
    int wake_write;
    bool lock_ready;
    pthread_mutex_t lock;
    queued_t *queue_head; /* guarded by lock */
    queued_t *queue_tail; /* guarded by lock */
    uint64_t enqueued;    /* guarded by lock */
    /* Written by the worker only, and read after it has been joined. */
    uint64_t dequeued;
    uint64_t closed; /* closed before shutdown, by the peer or on an error */
    stats_t stats;
    int status;
} worker_t;

/* Set by the signal handler, so it must be lock-free; checked by every
 * thread to stop promptly. */
static atomic_int stop_requested;
/* Set by the listener once it accepts no more connections: then a worker
 * can take its queue for the last time and exit. */
static atomic_int listener_done;
static char listener_tag;
static char wake_tag;

/*
 * Connections are registered once for both directions, edge-triggered, when
 * the backend supports it, as event-driven servers usually do; otherwise
 * (poll) the registration follows what the connection waits for. With
 * epoll a short read or write on a stream socket shows that the direction
 * is exhausted; kqueue gives no such guarantee, so there the direction is
 * used until it fails with EAGAIN.
 */
static bool edge_triggered;
static bool short_io_exhausts;

static void
handle_signal(int signum)
{
    (void)signum;
    atomic_store_explicit(&stop_requested, 1, memory_order_relaxed);
}

static bool
stopping(void)
{
    return atomic_load_explicit(&stop_requested, memory_order_relaxed) != 0;
}

static int
install_signal_handlers(void)
{
    struct sigaction action;

    memset(&action, 0, sizeof(action));
    if (sigemptyset(&action.sa_mask) < 0) {
        return -1;
    }
    action.sa_handler = handle_signal;
    if (sigaction(SIGINT, &action, NULL) < 0 ||
        sigaction(SIGTERM, &action, NULL) < 0) {
        return -1;
    }

    action.sa_handler = SIG_IGN;
    if (sigaction(SIGPIPE, &action, NULL) < 0) {
        return -1;
    }
    return 0;
}

static int
set_nonblocking(int fd)
{
    int flags = fcntl(fd, F_GETFL, 0);

    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) {
        return -1;
    }
    return 0;
}

static int
parse_port(const char *value)
{
    const char *digit;
    char *end;
    long port;

    if (value == NULL || *value == '\0') {
        return -1;
    }
    for (digit = value; *digit != '\0'; digit++) {
        if (*digit < '0' || *digit > '9') {
            return -1;
        }
    }
    errno = 0;
    end = NULL;
    port = strtol(value, &end, 10);
    if (errno != 0 || end == value || *end != '\0' ||
        port < 1 || port > 65535) {
        return -1;
    }
    return 0;
}

/* Returns the read size, DEFAULT_RECV_SIZE when unset, or -1 if invalid. */
static long
parse_recv_size(const char *value)
{
    const char *digit;
    char *end;
    long size;

    if (value == NULL || *value == '\0') {
        return DEFAULT_RECV_SIZE;
    }
    for (digit = value; *digit != '\0'; digit++) {
        if (*digit < '0' || *digit > '9') {
            return -1;
        }
    }
    errno = 0;
    end = NULL;
    size = strtol(value, &end, 10);
    if (errno != 0 || end == value || *end != '\0' || size < 1 ||
        size > MAX_RECV_SIZE) {
        return -1;
    }
    return size;
}

static int
open_listener(const char *host, const char *port)
{
    struct addrinfo hints;
    struct addrinfo *addresses;
    struct addrinfo *address;
    int listen_fd = -1;
    int saved_errno = EADDRNOTAVAIL;
    int gai_error;

    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_flags = AI_NUMERICSERV;

    gai_error = getaddrinfo(host, port, &hints, &addresses);
    if (gai_error != 0) {
        fprintf(stderr, "getaddrinfo: %s\n", gai_strerror(gai_error));
        return -1;
    }

    for (address = addresses; address != NULL; address = address->ai_next) {
        int reuse = 1;

        listen_fd = socket(address->ai_family, address->ai_socktype,
                           address->ai_protocol);
        if (listen_fd < 0) {
            saved_errno = errno;
            continue;
        }
        if (setsockopt(listen_fd, SOL_SOCKET, SO_REUSEADDR, &reuse,
                       sizeof(reuse)) < 0 ||
            bind(listen_fd, address->ai_addr, address->ai_addrlen) < 0 ||
            listen(listen_fd, SOMAXCONN) < 0 ||
            set_nonblocking(listen_fd) < 0) {
            saved_errno = errno;
            close(listen_fd);
            listen_fd = -1;
            continue;
        }
        break;
    }

    freeaddrinfo(addresses);
    if (listen_fd < 0) {
        errno = saved_errno;
        perror("listen");
    }
    return listen_fd;
}

static void
link_connection(connection_t **connections, connection_t *connection)
{
    connection->next = *connections;
    connection->previous = NULL;
    if (*connections != NULL) {
        (*connections)->previous = connection;
    }
    *connections = connection;
}

static void
unlink_connection(connection_t **connections, connection_t *connection)
{
    if (connection->previous != NULL) {
        connection->previous->next = connection->next;
    } else {
        *connections = connection->next;
    }
    if (connection->next != NULL) {
        connection->next->previous = connection->previous;
    }
}

static void
close_connection(ev_t *ev, connection_t **connections,
                 connection_t **dead, connection_t *connection)
{
    if (connection->closed) {
        return;
    }
    connection->closed = true;
    unlink_connection(connections, connection);
    (void)ev_del(ev, connection->fd);
    (void)close(connection->fd);

    /* ev_wait may have returned another event holding this same pointer. */
    connection->dead_next = *dead;
    *dead = connection;
}

static void
free_dead_connections(connection_t *dead)
{
    while (dead != NULL) {
        connection_t *next = dead->dead_next;

        free(dead);
        dead = next;
    }
}

/*
 * Find the next complete message. Returns its size, 0 when the buffer holds
 * only part of one, or -1 when the header is invalid.
 */
static long
next_message(const connection_t *connection)
{
    size_t available = connection->received - connection->start;
    size_t message_size;
    nbp_hdr_t header;

    if (available < NBP_HDR_LEN) {
        return 0;
    }
    if (nbp_decode_hdr(connection->buffer + connection->start, &header) !=
        NBP_OK) {
        return -1;
    }
    message_size = (size_t)NBP_HDR_LEN + (size_t)header.len;
    return available < message_size ? 0 : (long)message_size;
}

typedef enum {
    IO_DONE,  /* the call transferred what was asked */
    IO_SHORT, /* the call transferred less than was asked */
    IO_WAIT,  /* the call failed with EAGAIN */
    IO_CLOSE,
} io_result_t;

/* Write the rest of the current response with one write call. */
static io_result_t
write_response(connection_t *connection, stats_t *stats)
{
    for (;;) {
        size_t remaining = connection->response_len - connection->response_sent;
        ssize_t count = write(connection->fd,
                              connection->buffer + connection->start +
                                  connection->response_sent,
                              remaining);

        if (count > 0) {
            stats->bytes_out += (uint64_t)count;
            connection->response_sent += (size_t)count;
            if (connection->response_sent < connection->response_len) {
                return IO_SHORT;
            }
            connection->start += connection->response_len;
            connection->response_len = 0;
            connection->response_sent = 0;
            return IO_DONE;
        }
        if (count < 0 && errno == EINTR && !stopping()) {
            continue;
        }
        if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            return IO_WAIT;
        }
        return IO_CLOSE;
    }
}

/* Read at most recv_size bytes with one read call. */
static io_result_t
read_more(connection_t *connection, size_t recv_size, stats_t *stats)
{
    size_t wanted;

    if (connection->start == connection->received) {
        connection->start = 0;
        connection->received = 0;
    } else if (connection->start > 0) {
        /* Move the partial message to the front so the whole of it fits. */
        memmove(connection->buffer, connection->buffer + connection->start,
                connection->received - connection->start);
        connection->received -= connection->start;
        connection->start = 0;
    }
    wanted = BUFFER_CAPACITY - connection->received;
    if (wanted > recv_size) {
        wanted = recv_size;
    }

    for (;;) {
        ssize_t count = read(connection->fd,
                             connection->buffer + connection->received, wanted);

        if (count > 0) {
            stats->bytes_in += (uint64_t)count;
            connection->received += (size_t)count;
            return (size_t)count < wanted ? IO_SHORT : IO_DONE;
        }
        if (count < 0 && errno == EINTR && !stopping()) {
            continue;
        }
        if (count < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            return IO_WAIT;
        }
        return IO_CLOSE;
    }
}

/*
 * Handle one message at a time, as a request/response server does: echo the
 * current message with one write, take the next complete message from the
 * buffer without reading again, and read only when no complete message is
 * left. Messages are never coalesced into one write.
 */
static bool
service_connection(ev_t *ev, connection_t *connection, unsigned events,
                   size_t recv_size, stats_t *stats)
{
    unsigned interest;

    if (edge_triggered) {
        /* Readiness persists until a call shows the direction exhausted. */
        connection->readable |= (events & EV_READ) != 0;
        connection->writable |= (events & EV_WRITE) != 0;
        connection->hung_up |= (events & EV_HUP) != 0;
    } else {
        /* Write interest is registered only while a write is blocked, so a
         * report for anything else leaves the connection writable. */
        connection->readable = (events & EV_READ) != 0;
        connection->writable = true;
    }

    while (!stopping()) {
        if (connection->response_len != 0) {
            io_result_t result;

            if (!connection->writable) {
                break;
            }
            result = write_response(connection, stats);
            if (result == IO_CLOSE) {
                return false;
            }
            if (result == IO_WAIT ||
                (result == IO_SHORT && short_io_exhausts)) {
                connection->writable = false;
                break;
            }
            continue;
        }

        {
            long message_size = next_message(connection);

            if (message_size < 0) {
                return false;
            }
            if (message_size > 0) {
                connection->response_len = (size_t)message_size;
                connection->response_sent = 0;
                stats->messages++;
                continue;
            }
        }

        if (!connection->readable) {
            break;
        }
        {
            io_result_t result = read_more(connection, recv_size, stats);

            if (result == IO_CLOSE) {
                return false;
            }
            /* Stopping at a short read saves a read call that would only
             * fail with EAGAIN, unless the close of the peer is still to be
             * read: it is reported once, maybe with the last data. */
            if (result == IO_WAIT ||
                (result == IO_SHORT && short_io_exhausts &&
                 !connection->hung_up)) {
                connection->readable = false;
            }
        }
    }

    if (edge_triggered) {
        return true;
    }
    /* Do not read further while a response is waiting to be written. */
    interest = connection->response_len != 0 ? EV_WRITE : EV_READ;
    if (interest != connection->interest) {
        if (ev_mod(ev, connection->fd, interest) < 0) {
            return false;
        }
        connection->interest = interest;
    }
    return true;
}

static int
wake_worker(worker_t *worker)
{
    char byte = 0;

    for (;;) {
        if (write(worker->wake_write, &byte, 1) == 1) {
            return 0;
        }
        if (errno == EINTR) {
            continue;
        }
        /* A full pipe already holds a wakeup. */
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            return 0;
        }
        /* Any other failure loses the wakeup, and the worker would never
         * take what is queued for it. */
        perror("write wake");
        return -1;
    }
}

/* Returns 0, -1 when the connection could not be queued, or -2 when it was
 * queued but its worker could not be woken. */
static int
queue_connection(worker_t *worker, int fd)
{
    queued_t *queued = malloc(sizeof(*queued));
    bool was_empty;

    if (queued == NULL) {
        return -1;
    }
    queued->fd = fd;
    queued->next = NULL;
    pthread_mutex_lock(&worker->lock);
    was_empty = worker->queue_head == NULL;
    if (was_empty) {
        worker->queue_head = queued;
    } else {
        worker->queue_tail->next = queued;
    }
    worker->queue_tail = queued;
    worker->enqueued++;
    pthread_mutex_unlock(&worker->lock);
    /* A worker drains its pipe before it takes the queue, so a connection
     * queued after that finds the queue empty and wakes it again. */
    if (was_empty && wake_worker(worker) < 0) {
        return -2;
    }
    return 0;
}

static queued_t *
take_queue(worker_t *worker)
{
    queued_t *queued;
    char drain[64];

    while (read(worker->wake_read, drain, sizeof(drain)) > 0) {
    }
    pthread_mutex_lock(&worker->lock);
    queued = worker->queue_head;
    worker->queue_head = NULL;
    worker->queue_tail = NULL;
    pthread_mutex_unlock(&worker->lock);
    return queued;
}

static int
add_connection(ev_t *ev, connection_t **connections, int fd)
{
    connection_t *connection = calloc(1, sizeof(*connection));

    if (connection == NULL) {
        return -1;
    }
    connection->fd = fd;
    connection->interest = EV_READ;
    connection->writable = true;
    if (ev_add(ev, fd, edge_triggered ? EV_READ | EV_WRITE | EV_EDGE : EV_READ,
               connection) < 0) {
        free(connection);
        return -1;
    }
    link_connection(connections, connection);
    return 0;
}

/* Serve the connections queued for this worker. With serve false, or once
 * the server is stopping, close them instead. */
static void
take_connections(worker_t *worker, connection_t **connections, bool serve)
{
    queued_t *queued = take_queue(worker);

    while (queued != NULL) {
        queued_t *next = queued->next;

        worker->dequeued++;
        if (!serve || stopping()) {
            (void)close(queued->fd);
        } else if (add_connection(worker->ev, connections, queued->fd) < 0) {
            (void)close(queued->fd);
            worker->closed++;
        }
        free(queued);
        queued = next;
    }
}

static void
close_all_connections(ev_t *ev, connection_t *connections)
{
    while (connections != NULL) {
        connection_t *next = connections->next;

        (void)ev_del(ev, connections->fd);
        (void)close(connections->fd);
        free(connections);
        connections = next;
    }
}

static void *
run_worker(void *argument)
{
    worker_t *worker = argument;
    connection_t *connections = NULL;
    ev_event_t events[EVENT_CAPACITY];

    while (!atomic_load_explicit(&listener_done, memory_order_acquire)) {
        connection_t *dead = NULL;
        int count = ev_wait(worker->ev, events, EVENT_CAPACITY,
                            WAIT_TIMEOUT_MS);
        int i;

        if (count < 0) {
            if (errno == EINTR) {
                continue;
            }
            perror("ev_wait");
            worker->status = 1;
            atomic_store_explicit(&stop_requested, 1, memory_order_relaxed);
            break;
        }
        for (i = 0; i < count; i++) {
            connection_t *connection;

            if (events[i].udata == (void *)&wake_tag) {
                take_connections(worker, &connections, true);
                continue;
            }
            connection = events[i].udata;
            if (connection->closed) {
                continue;
            }
            if (!service_connection(worker->ev, connection, events[i].events,
                                    worker->recv_size, &worker->stats)) {
                close_connection(worker->ev, &connections, &dead, connection);
                worker->closed++;
            }
        }
        free_dead_connections(dead);
    }
    /* The listener closes what is still queued once every worker is done. */
    close_all_connections(worker->ev, connections);
    return NULL;
}

static int
init_worker(worker_t *worker, size_t recv_size)
{
    int fds[2];

    worker->wake_read = -1;
    worker->wake_write = -1;
    worker->recv_size = recv_size;
    if (pthread_mutex_init(&worker->lock, NULL) != 0) {
        fprintf(stderr, "pthread_mutex_init failed\n");
        return -1;
    }
    worker->lock_ready = true;
    worker->ev = ev_new(128);
    if (worker->ev == NULL) {
        perror("ev_new");
        return -1;
    }
    if (pipe(fds) < 0) {
        perror("pipe");
        return -1;
    }
    worker->wake_read = fds[0];
    worker->wake_write = fds[1];
    if (set_nonblocking(fds[0]) < 0 || set_nonblocking(fds[1]) < 0) {
        perror("fcntl");
        return -1;
    }
    if (ev_add(worker->ev, worker->wake_read, EV_READ, (void *)&wake_tag) <
        0) {
        perror("ev_add wake");
        return -1;
    }
    return 0;
}

static void
free_worker(worker_t *worker)
{
    if (!worker->lock_ready) {
        return;
    }
    if (worker->ev != NULL) {
        ev_free(worker->ev);
    }
    if (worker->wake_read >= 0) {
        (void)close(worker->wake_read);
    }
    if (worker->wake_write >= 0) {
        (void)close(worker->wake_write);
    }
    pthread_mutex_destroy(&worker->lock);
}

static int
accept_connections(int listen_fd, worker_t *workers, long worker_count,
                   long *next_worker, uint64_t *connections)
{
    int accepted = 0;

    while (accepted < ACCEPT_LIMIT) {
        int client_fd = accept(listen_fd, NULL, NULL);
        int nodelay = 1;
        int queued;

        if (client_fd < 0) {
            if (errno == EINTR) {
                if (stopping()) {
                    return 0;
                }
                continue;
            }
            if (errno == EAGAIN || errno == EWOULDBLOCK) {
                return 0;
            }
            if (errno == ECONNABORTED) {
                continue;
            }
            perror("accept");
            return -1;
        }

        accepted++;
        (*connections)++;
        if (set_nonblocking(client_fd) < 0 ||
            setsockopt(client_fd, IPPROTO_TCP, TCP_NODELAY, &nodelay,
                       sizeof(nodelay)) < 0) {
            (void)close(client_fd);
            continue;
        }
        queued = queue_connection(&workers[*next_worker], client_fd);
        if (queued == -1) {
            (void)close(client_fd);
            continue;
        }
        if (queued == -2) {
            return -1;
        }
        *next_worker = (*next_worker + 1) % worker_count;
    }
    return 0;
}

static long
parse_workers(const char *value)
{
    char *end;
    long workers;

    if (value == NULL || *value == '\0') {
        return 1;
    }
    errno = 0;
    workers = strtol(value, &end, 10);
    if (errno != 0 || *end != '\0' || workers < 1 || workers > MAX_WORKERS) {
        return -1;
    }
    return workers;
}

static void
print_stats(uint64_t connections, const worker_t *workers, long worker_count)
{
    stats_t total = {connections, 0, 0, 0};
    long i;

    for (i = 0; i < worker_count; i++) {
        total.messages += workers[i].stats.messages;
        total.bytes_in += workers[i].stats.bytes_in;
        total.bytes_out += workers[i].stats.bytes_out;
    }
    fprintf(stderr,
            "{\"netbench_stats\":1,\"connections\":%" PRIu64
            ",\"messages\":%" PRIu64 ",\"bytes_in\":%" PRIu64
            ",\"bytes_out\":%" PRIu64 ",\"workers\":[",
            total.connections, total.messages, total.bytes_in,
            total.bytes_out);
    for (i = 0; i < worker_count; i++) {
        fprintf(stderr,
                "%s{\"enqueued\":%" PRIu64 ",\"dequeued\":%" PRIu64
                ",\"closed\":%" PRIu64 ",\"messages\":%" PRIu64 "}",
                i == 0 ? "" : ",", workers[i].enqueued, workers[i].dequeued,
                workers[i].closed, workers[i].stats.messages);
    }
    fprintf(stderr, "]}\n");
}

int
main(void)
{
    const char *host = getenv("NETBENCH_HOST");
    const char *port = getenv("NETBENCH_PORT");
    const char *stats_value = getenv("NETBENCH_STATS");
    long recv_size = parse_recv_size(getenv("NETBENCH_RECV_SIZE"));
    long worker_count = parse_workers(getenv("NETBENCH_WORKERS"));
    bool stats_enabled = stats_value != NULL && strcmp(stats_value, "1") == 0;
    uint64_t connections = 0;
    worker_t *workers = NULL;
    long started = 0;
    long next_worker = 0;
    long i;
    ev_event_t events[EVENT_CAPACITY];
    ev_t *ev = NULL;
    int listen_fd = -1;
    int status = 0;

    if (recv_size < 0) {
        fprintf(stderr, "NETBENCH_RECV_SIZE must be an integer from 1 to %ld\n",
                MAX_RECV_SIZE);
        status = 2;
        goto done;
    }
    if (worker_count < 0) {
        fprintf(stderr, "NETBENCH_WORKERS must be an integer from 1 to %d\n",
                MAX_WORKERS);
        status = 2;
        goto done;
    }
    if (parse_port(port) < 0) {
        fprintf(stderr,
                "NETBENCH_PORT is required and must be an integer from 1 to 65535\n");
        status = 2;
        goto done;
    }
    if (host == NULL || *host == '\0') {
        host = "127.0.0.1";
    }
    if (install_signal_handlers() < 0) {
        perror("sigaction");
        status = 1;
        goto done;
    }

    edge_triggered = ev_edge_supported() != 0;
    /* Level-triggered loops report a direction again while it stays ready,
     * so stopping early there costs nothing. */
    short_io_exhausts = !edge_triggered || strcmp(ev_backend(), "epoll") == 0;

    workers = calloc((size_t)worker_count, sizeof(*workers));
    if (workers == NULL) {
        perror("calloc");
        status = 1;
        goto done;
    }
    for (i = 0; i < worker_count; i++) {
        if (init_worker(&workers[i], (size_t)recv_size) < 0) {
            status = 1;
            goto done;
        }
    }
    listen_fd = open_listener(host, port);
    if (listen_fd < 0) {
        status = 1;
        goto done;
    }
    ev = ev_new(1);
    if (ev == NULL) {
        perror("ev_new");
        status = 1;
        goto done;
    }
    if (ev_add(ev, listen_fd, EV_READ, (void *)&listener_tag) < 0) {
        perror("ev_add listener");
        status = 1;
        goto done;
    }

    {
        /* Workers inherit a mask that blocks the stop signals, so that the
         * listener receives them and its wait is interrupted. */
        sigset_t stop_signals;
        sigset_t previous;

        sigemptyset(&stop_signals);
        sigaddset(&stop_signals, SIGINT);
        sigaddset(&stop_signals, SIGTERM);
        pthread_sigmask(SIG_BLOCK, &stop_signals, &previous);
        for (; started < worker_count; started++) {
            if (pthread_create(&workers[started].thread, NULL, run_worker,
                               &workers[started]) != 0) {
                fprintf(stderr, "pthread_create failed\n");
                status = 1;
                break;
            }
        }
        pthread_sigmask(SIG_SETMASK, &previous, NULL);
        if (status != 0) {
            goto done;
        }
    }

    while (!stopping()) {
        int count = ev_wait(ev, events, EVENT_CAPACITY, WAIT_TIMEOUT_MS);

        if (count < 0) {
            if (errno == EINTR) {
                continue;
            }
            perror("ev_wait");
            status = 1;
            break;
        }
        if (count > 0 &&
            accept_connections(listen_fd, workers, worker_count, &next_worker,
                               &connections) < 0) {
            status = 1;
            break;
        }
    }

done:
    /* Whatever ended the loop, the workers stop serving now. */
    atomic_store_explicit(&stop_requested, 1, memory_order_relaxed);
    atomic_store_explicit(&listener_done, 1, memory_order_release);
    for (i = 0; i < started; i++) {
        (void)wake_worker(&workers[i]);
    }
    for (i = 0; i < started; i++) {
        pthread_join(workers[i].thread, NULL);
        if (workers[i].status != 0) {
            status = workers[i].status;
        }
    }
    /* A worker that stopped on an error left its queue: close what is in
     * it, so that every queued connection is accounted for. */
    for (i = 0; workers != NULL && i < worker_count; i++) {
        if (workers[i].lock_ready) {
            take_connections(&workers[i], NULL, false);
        }
    }
    if (ev != NULL) {
        if (listen_fd >= 0) {
            (void)ev_del(ev, listen_fd);
        }
        ev_free(ev);
    }
    if (listen_fd >= 0) {
        (void)close(listen_fd);
    }
    if (stats_enabled && workers != NULL) {
        print_stats(connections, workers, worker_count);
    }
    if (workers != NULL) {
        for (i = 0; i < worker_count; i++) {
            free_worker(&workers[i]);
        }
        free(workers);
    }
    return status;
}
