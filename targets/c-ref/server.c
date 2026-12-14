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

#define BUFFER_CAPACITY (256u * 1024u)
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
    unsigned interest;
    bool write_waiting;
    bool closed;
    connection_t *previous;
    connection_t *next;
    connection_t *dead_next;

    /*
     * The buffer is split at these marks into:
     *   [already sent | validated, not sent | received, not validated].
     */
    size_t sent;
    size_t validated;
    size_t received;
    uint8_t buffer[BUFFER_CAPACITY];
};

static volatile sig_atomic_t stop_requested;
static char listener_tag;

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

static void
compact_if_full(connection_t *connection)
{
    size_t prefix;

    if (connection->received != BUFFER_CAPACITY || connection->sent == 0) {
        return;
    }
    prefix = connection->sent;
    memmove(connection->buffer, connection->buffer + prefix,
            connection->received - prefix);
    connection->sent = 0;
    connection->validated -= prefix;
    connection->received -= prefix;
}

static bool
parse_messages(connection_t *connection, stats_t *stats)
{
    while (connection->received - connection->validated >= NBP_HDR_LEN) {
        nbp_hdr_t header;
        size_t message_size;

        if (nbp_decode_hdr(connection->buffer + connection->validated,
                           &header) != NBP_OK) {
            return false;
        }
        message_size = (size_t)NBP_HDR_LEN + (size_t)header.len;
        if (connection->received - connection->validated < message_size) {
            break;
        }
        connection->validated += message_size;
        stats->messages++;
    }
    return true;
}

static bool
read_connection(connection_t *connection, stats_t *stats)
{
    for (;;) {
        ssize_t count;

        compact_if_full(connection);
        if (connection->received == BUFFER_CAPACITY) {
            break;
        }

        count = read(connection->fd, connection->buffer + connection->received,
                     BUFFER_CAPACITY - connection->received);
        if (count > 0) {
            connection->received += (size_t)count;
            stats->bytes_in += (uint64_t)count;
            continue;
        }
        if (count == 0) {
            return false;
        }
        if (errno == EINTR) {
            if (stop_requested) {
                break;
            }
            continue;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            break;
        }
        return false;
    }
    return parse_messages(connection, stats);
}

static bool
write_connection(connection_t *connection, stats_t *stats)
{
    connection->write_waiting = false;
    while (connection->sent < connection->validated) {
        size_t available = connection->validated - connection->sent;
        ssize_t count = write(connection->fd,
                              connection->buffer + connection->sent,
                              available);

        if (count > 0) {
            connection->sent += (size_t)count;
            stats->bytes_out += (uint64_t)count;
            if ((size_t)count < available) {
                connection->write_waiting = true;
                break;
            }
            continue;
        }
        if (count == 0) {
            return false;
        }
        if (errno == EINTR) {
            if (stop_requested) {
                break;
            }
            continue;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            connection->write_waiting = true;
            break;
        }
        return false;
    }
    if (connection->sent == connection->received) {
        /* Everything received has been echoed: restart at the front so the
         * common request/response pattern never needs compaction. */
        connection->sent = 0;
        connection->validated = 0;
        connection->received = 0;
    } else {
        compact_if_full(connection);
    }
    return true;
}

static bool
update_interest(ev_t *ev, connection_t *connection)
{
    unsigned interest = 0;

    if (connection->received < BUFFER_CAPACITY) {
        interest |= EV_READ;
    }
    if (connection->sent < connection->validated &&
        connection->write_waiting) {
        interest |= EV_WRITE;
    }
    if (interest != connection->interest) {
        if (ev_mod(ev, connection->fd, interest) < 0) {
            return false;
        }
        connection->interest = interest;
    }
    return true;
}

static bool
service_connection(ev_t *ev, connection_t *connection, unsigned events,
                   stats_t *stats)
{
    bool read_ready = (events & EV_READ) != 0;

    if (read_ready && !read_connection(connection, stats)) {
        return false;
    }
    if ((read_ready || (events & EV_WRITE) != 0) &&
        connection->sent < connection->validated &&
        !write_connection(connection, stats)) {
        return false;
    }
    return update_interest(ev, connection);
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
        if (ev_add(ev, client_fd, EV_READ, connection) < 0) {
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
    bool stats_enabled = stats_value != NULL && strcmp(stats_value, "1") == 0;
    stats_t stats = {0, 0, 0, 0};
    connection_t *connections = NULL;
    ev_event_t events[EVENT_CAPACITY];
    ev_t *ev = NULL;
    int listen_fd = -1;
    int status = 0;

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
                                        &stats)) {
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
