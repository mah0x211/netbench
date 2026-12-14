#include "ev.h"
#include "nbp.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <signal.h>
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

static volatile sig_atomic_t stop_requested;
static char listener_tag;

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
    stop_requested = 1;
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
        if (count < 0 && errno == EINTR && !stop_requested) {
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
        if (count < 0 && errno == EINTR && !stop_requested) {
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

    while (!stop_requested) {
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
accept_connections(ev_t *ev, int listen_fd, connection_t **connections,
                   stats_t *stats)
{
    int accepted = 0;

    while (accepted < ACCEPT_LIMIT) {
        connection_t *connection;
        int client_fd = accept(listen_fd, NULL, NULL);
        int nodelay = 1;

        if (client_fd < 0) {
            if (errno == EINTR) {
                if (stop_requested) {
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
        stats->connections++;
        if (set_nonblocking(client_fd) < 0 ||
            setsockopt(client_fd, IPPROTO_TCP, TCP_NODELAY, &nodelay,
                       sizeof(nodelay)) < 0) {
            (void)close(client_fd);
            continue;
        }

        connection = calloc(1, sizeof(*connection));
        if (connection == NULL) {
            (void)close(client_fd);
            continue;
        }
        connection->fd = client_fd;
        connection->interest = EV_READ;
        connection->writable = true;
        if (ev_add(ev, client_fd,
                   edge_triggered ? EV_READ | EV_WRITE | EV_EDGE : EV_READ,
                   connection) < 0) {
            (void)close(client_fd);
            free(connection);
            continue;
        }
        link_connection(connections, connection);
    }
    return 0;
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

static void
print_stats(const stats_t *stats)
{
    fprintf(stderr,
            "{\"netbench_stats\":1,\"connections\":%" PRIu64
            ",\"messages\":%" PRIu64 ",\"bytes_in\":%" PRIu64
            ",\"bytes_out\":%" PRIu64 "}\n",
            stats->connections, stats->messages, stats->bytes_in,
            stats->bytes_out);
}

int
main(void)
{
    const char *host = getenv("NETBENCH_HOST");
    const char *port = getenv("NETBENCH_PORT");
    const char *stats_value = getenv("NETBENCH_STATS");
    long recv_size = parse_recv_size(getenv("NETBENCH_RECV_SIZE"));
    bool stats_enabled = stats_value != NULL && strcmp(stats_value, "1") == 0;
    stats_t stats = {0, 0, 0, 0};
    connection_t *connections = NULL;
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

    listen_fd = open_listener(host, port);
    if (listen_fd < 0) {
        status = 1;
        goto done;
    }
    ev = ev_new(128);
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

    while (!stop_requested) {
        connection_t *dead = NULL;
        int count = ev_wait(ev, events, EVENT_CAPACITY, WAIT_TIMEOUT_MS);
        int i;

        if (count < 0) {
            if (errno == EINTR) {
                continue;
            }
            perror("ev_wait");
            status = 1;
            break;
        }
        for (i = 0; i < count; i++) {
            if (events[i].udata == (void *)&listener_tag) {
                if (accept_connections(ev, listen_fd, &connections,
                                       &stats) < 0) {
                    status = 1;
                    break;
                }
            } else {
                connection_t *connection = events[i].udata;

                if (connection->closed) {
                    continue;
                }
                if (!service_connection(ev, connection, events[i].events,
                                        (size_t)recv_size, &stats)) {
                    close_connection(ev, &connections, &dead, connection);
                }
            }
        }
        free_dead_connections(dead);
        if (status != 0) {
            break;
        }
    }

done:
    if (ev != NULL) {
        close_all_connections(ev, connections);
        if (listen_fd >= 0) {
            (void)ev_del(ev, listen_fd);
        }
        ev_free(ev);
    }
    if (listen_fd >= 0) {
        (void)close(listen_fd);
    }
    if (stats_enabled) {
        print_stats(&stats);
    }
    return status;
}
