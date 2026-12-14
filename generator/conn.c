#include "nbgen.h"

#include "nbp.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>

#define IO_BUDGET (4U * 1024U * 1024U)
/* Responses are read in bulk and split in user space; the generator is not a
 * target, so it reads as much as the kernel has queued in one call. */
#define RECV_CAPACITY (256U * 1024U)
#define PREFLIGHT_ROUNDS 8U

static bool
phase_allows_new_request(const app_t *app, uint64_t now_ns)
{
    switch (app->phase) {
    case PHASE_PREFLIGHT:
        return true;
    case PHASE_WARMUP:
    {
        long double nanoseconds =
            (long double)app->config.warmup_s * 1000000000.0L;
        uint64_t duration_ns = nanoseconds >= (long double)UINT64_MAX ?
            UINT64_MAX : (uint64_t)nanoseconds;

        return now_ns >= app->phase_start_ns &&
            now_ns - app->phase_start_ns < duration_ns;
    }
    case PHASE_MEASURE:
        return now_ns < app->measurement_end_ns;
    case PHASE_CONNECT:
    case PHASE_DRAIN:
    case PHASE_DONE:
        return false;
    }
    return false;
}

static bool
connection_can_issue(const connection_t *connection)
{
    const app_t *app = connection->app;

    if (!connection->connected || connection->send_active || app->fatal ||
        !phase_allows_new_request(app, monotonic_ns())) {
        return false;
    }
    if (app->phase == PHASE_PREFLIGHT &&
        connection->preflight_sent >= PREFLIGHT_ROUNDS) {
        return false;
    }
    if (app->config.mode == MODE_RR) {
        return connection->pending_count == 0;
    }
    return connection->pending_count < connection->pending_capacity &&
        connection->outstanding_bytes <= app->config.window -
            app->message_size;
}

static void
connection_refresh_state(connection_t *connection)
{
    if (!connection->connected) {
        connection->state = CONN_CONNECTING;
    } else if (connection->send_active) {
        connection->state = CONN_WRITING;
    } else if (connection->pending_count == 0) {
        connection->state = CONN_READY;
    } else if (connection->response_header_have < NBP_HDR_LEN) {
        connection->state = CONN_READING_HEADER;
    } else {
        connection->state = CONN_READING_PAYLOAD;
    }
}

void
connection_update_interest(connection_t *connection)
{
    unsigned events;

    if (connection->fd < 0 || connection->app->fatal) {
        return;
    }
    if (!connection->connected) {
        events = EV_WRITE;
    } else {
        events = EV_READ;
        if (connection->send_active || connection_can_issue(connection)) {
            events |= EV_WRITE;
        }
    }
    if (events == connection->interest) {
        return;
    }
    if (ev_mod(connection->app->ev, connection->fd, events) != 0) {
        app_fail(connection->app, ERROR_IO,
                 "connection %u: updating event interest: %s",
                 connection->index, strerror(errno));
        return;
    }
    connection->interest = events;
}

static pending_request_t *
connection_pending_tail(connection_t *connection)
{
    size_t index = (connection->pending_head + connection->pending_count - 1) %
        connection->pending_capacity;

    return &connection->pending[index];
}

static pending_request_t *
connection_pending_head(connection_t *connection)
{
    if (connection->pending_count == 0) {
        return NULL;
    }
    return &connection->pending[connection->pending_head];
}

static int
connection_prepare_request(connection_t *connection)
{
    app_t *app = connection->app;
    pending_request_t *request;
    size_t tail;
    uint64_t id;
    uint8_t payload_base;

    if (connection->sequence >= (UINT64_C(1) << 40)) {
        app_fail(app, ERROR_IO, "connection %u: request sequence exhausted",
                 connection->index);
        return -1;
    }
    id = ((uint64_t)connection->index << 40) | connection->sequence;
    connection->sequence++;

    tail = (connection->pending_head + connection->pending_count) %
        connection->pending_capacity;
    request = &connection->pending[tail];
    request->id = id;
    request->start_ns = 0;
    request->preflight = app->phase == PHASE_PREFLIGHT;
    request->full_validation = request->preflight ||
        app->config.validate == VALIDATE_FULL;
    connection->pending_count++;
    connection->outstanding_bytes += app->message_size;
    if (request->preflight) {
        connection->preflight_sent++;
    }

    nbp_encode_hdr(connection->send_header, app->config.payload_size, id);
    payload_base = nbp_payload_byte(id, 0);
    connection->send_payload = app->config.payload_size == 0 ? NULL :
        app->payload_templates +
            (size_t)payload_base * app->config.payload_size;
    connection->send_offset = 0;
    connection->send_active = true;
    connection_refresh_state(connection);
    return 0;
}

static ssize_t
connection_write_once(connection_t *connection)
{
    struct iovec vectors[2];
    int vector_count = 0;
    size_t offset = connection->send_offset;
    size_t payload_size = connection->app->config.payload_size;

    if (offset < NBP_HDR_LEN) {
        vectors[vector_count].iov_base = connection->send_header + offset;
        vectors[vector_count].iov_len = NBP_HDR_LEN - offset;
        vector_count++;
        if (payload_size != 0) {
            vectors[vector_count].iov_base = (void *)connection->send_payload;
            vectors[vector_count].iov_len = payload_size;
            vector_count++;
        }
    } else {
        offset -= NBP_HDR_LEN;
        vectors[vector_count].iov_base =
            (void *)(connection->send_payload + offset);
        vectors[vector_count].iov_len = payload_size - offset;
        vector_count++;
    }
    return writev(connection->fd, vectors, vector_count);
}

static void
connection_write(connection_t *connection)
{
    size_t written_this_call = 0;

    while (!connection->app->fatal && written_this_call < IO_BUDGET) {
        pending_request_t *request;
        uint64_t attempt_ns;
        ssize_t written;

        if (!connection->send_active) {
            if (!connection_can_issue(connection)) {
                break;
            }
            if (connection_prepare_request(connection) != 0) {
                break;
            }
        }

        request = connection_pending_tail(connection);
        attempt_ns = monotonic_ns();
        written = connection_write_once(connection);
        if (written > 0) {
            if (request->start_ns == 0) {
                request->start_ns = attempt_ns;
            }
            connection->send_offset += (size_t)written;
            written_this_call += (size_t)written;
            if (connection->send_offset == connection->app->message_size) {
                connection->app->run_totals.messages++;
                connection->app->run_totals.bytes_out +=
                    connection->app->message_size;
                connection->send_active = false;
                connection->send_offset = 0;
                connection->send_payload = NULL;
                connection_refresh_state(connection);
            }
            continue;
        }
        if (written < 0 && errno == EINTR) {
            continue;
        }
        if (written < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            if (connection->app->phase == PHASE_MEASURE &&
                attempt_ns < connection->app->measurement_end_ns) {
                connection->app->eagain_writes++;
            }
            break;
        }
        app_fail(connection->app, ERROR_IO,
                 "connection %u: write: %s", connection->index,
                 written == 0 ? "zero-length write" : strerror(errno));
        break;
    }
    connection_refresh_state(connection);
}

static void
connection_pop_response(connection_t *connection, uint64_t completed_ns)
{
    pending_request_t completed = *connection_pending_head(connection);

    app_response_completed(connection->app, connection, &completed,
                           completed_ns);
    if (completed.preflight) {
        connection->preflight_completed++;
    }
    connection->pending_head =
        (connection->pending_head + 1) % connection->pending_capacity;
    connection->pending_count--;
    connection->outstanding_bytes -= connection->app->message_size;
    connection->response_header_have = 0;
    connection->response_payload_have = 0;
    connection_refresh_state(connection);
}

static bool
connection_check_response_header(connection_t *connection)
{
    app_t *app = connection->app;
    pending_request_t *request = connection_pending_head(connection);
    nbp_hdr_t header;

    if (request == NULL) {
        app_fail(app, ERROR_PROTOCOL,
                 "connection %u: response arrived with no outstanding request",
                 connection->index);
        return false;
    }
    if (nbp_decode_hdr(connection->response_header, &header) != NBP_OK) {
        app_fail(app, ERROR_PROTOCOL,
                 "connection %u: invalid response header", connection->index);
        return false;
    }
    if (header.id != request->id || header.len != app->config.payload_size) {
        app_fail(app, ERROR_PROTOCOL,
                 "connection %u: response header mismatch: expected id=%llu "
                 "length=%u, got id=%llu length=%u",
                 connection->index, (unsigned long long)request->id,
                 app->config.payload_size, (unsigned long long)header.id,
                 header.len);
        return false;
    }
    return true;
}

/*
 * Feed received bytes to the response parser. Every response completed by
 * these bytes is timestamped with received_ns, the time they were read.
 */
static bool
connection_consume(connection_t *connection, const uint8_t *data, size_t size,
                   uint64_t received_ns)
{
    app_t *app = connection->app;
    uint32_t payload_size = app->config.payload_size;

    while (size > 0 && !app->fatal) {
        pending_request_t *request;
        size_t take;

        if (connection->response_header_have < NBP_HDR_LEN) {
            take = NBP_HDR_LEN - connection->response_header_have;
            if (take > size) {
                take = size;
            }
            memcpy(connection->response_header +
                       connection->response_header_have,
                   data, take);
            connection->response_header_have += take;
            data += take;
            size -= take;
            if (connection->response_header_have < NBP_HDR_LEN) {
                break;
            }
            if (!connection_check_response_header(connection)) {
                return false;
            }
            if (payload_size == 0) {
                connection_pop_response(connection, received_ns);
            }
            continue;
        }

        request = connection_pending_head(connection);
        take = payload_size - connection->response_payload_have;
        if (take > size) {
            take = size;
        }
        if (request->full_validation) {
            int mismatch = nbp_check_payload(data, (uint32_t)take, request->id,
                                             connection->response_payload_have);

            if (mismatch != 0) {
                uint32_t offset = connection->response_payload_have +
                    (uint32_t)mismatch - 1;
                uint8_t actual = data[mismatch - 1];
                uint8_t expected = nbp_payload_byte(request->id, offset);

                app_fail(app, ERROR_PROTOCOL,
                         "connection %u: payload mismatch for id=%llu "
                         "at offset=%u: expected=%u got=%u",
                         connection->index, (unsigned long long)request->id,
                         offset, (unsigned)expected, (unsigned)actual);
                return false;
            }
        }
        connection->response_payload_have += (uint32_t)take;
        data += take;
        size -= take;
        if (connection->response_payload_have == payload_size) {
            connection_pop_response(connection, received_ns);
        }
    }
    return !app->fatal;
}

static void
connection_read(connection_t *connection)
{
    static uint8_t buffer[RECV_CAPACITY];
    size_t read_this_call = 0;

    while (!connection->app->fatal && read_this_call < IO_BUDGET) {
        ssize_t received = recv(connection->fd, buffer, sizeof(buffer), 0);

        if (received > 0) {
            read_this_call += (size_t)received;
            if (!connection_consume(connection, buffer, (size_t)received,
                                    monotonic_ns())) {
                break;
            }
            if ((size_t)received < sizeof(buffer)) {
                /* A short read means the receive queue is empty. */
                break;
            }
            continue;
        }
        if (received == 0) {
            app_fail(connection->app, ERROR_IO,
                     "connection %u: unexpected EOF", connection->index);
            break;
        }
        if (errno == EINTR) {
            continue;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            break;
        }
        app_fail(connection->app, ERROR_IO,
                 "connection %u: read: %s", connection->index,
                 strerror(errno));
        break;
    }
    connection_refresh_state(connection);
}

static void
connection_finish_connect(connection_t *connection)
{
    int error = 0;
    socklen_t error_length = sizeof(error);

    if (getsockopt(connection->fd, SOL_SOCKET, SO_ERROR, &error,
                   &error_length) != 0) {
        app_fail(connection->app, ERROR_CONNECT,
                 "connection %u: getsockopt(SO_ERROR): %s",
                 connection->index, strerror(errno));
        return;
    }
    if (error != 0) {
        app_fail(connection->app, ERROR_CONNECT,
                 "connection %u: connect: %s", connection->index,
                 strerror(error));
        return;
    }
    connection->connected = true;
    connection->state = CONN_READY;
    connection->app->connected_count++;
    connection->app->last_progress_ns = monotonic_ns();
    connection_update_interest(connection);
}

void
connection_handle_event(connection_t *connection, unsigned events)
{
    if (connection->app->fatal || connection->fd < 0) {
        return;
    }
    if (!connection->connected) {
        if ((events & (EV_READ | EV_WRITE)) != 0) {
            connection_finish_connect(connection);
        }
        return;
    }
    if ((events & EV_READ) != 0) {
        connection_read(connection);
    }
    /* Send the next request at once instead of waiting for another
     * readiness event: in rr mode a response is followed by a new request
     * on the same connection. */
    if (!connection->app->fatal &&
        ((events & EV_WRITE) != 0 || connection->send_active ||
         connection_can_issue(connection))) {
        connection_write(connection);
    }
    connection_update_interest(connection);
}

void
connection_stop_issuing(connection_t *connection)
{
    if (connection->send_active && connection->send_offset == 0) {
        pending_request_t *request = connection_pending_tail(connection);

        if (request->preflight && connection->preflight_sent != 0) {
            connection->preflight_sent--;
        }
        connection->pending_count--;
        connection->outstanding_bytes -= connection->app->message_size;
        connection->send_active = false;
        connection->send_payload = NULL;
    }
    connection_refresh_state(connection);
    connection_update_interest(connection);
}

bool
connections_preflight_complete(const app_t *app)
{
    uint32_t i;

    for (i = 0; i < app->config.connections; i++) {
        if (app->connections[i].preflight_completed != PREFLIGHT_ROUNDS) {
            return false;
        }
    }
    return true;
}

bool
connections_drained(const app_t *app)
{
    uint32_t i;

    for (i = 0; i < app->config.connections; i++) {
        if (app->connections[i].pending_count != 0 ||
            app->connections[i].send_active) {
            return false;
        }
    }
    return true;
}

static int
set_nonblocking(int fd)
{
    int flags = fcntl(fd, F_GETFL, 0);

    if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) != 0) {
        return -1;
    }
    return 0;
}

static int
build_payload_templates(app_t *app)
{
    bool seen[256] = {false};
    unsigned found = 0;
    uint64_t candidate = 0;

    if (app->config.payload_size == 0) {
        return 0;
    }
    /* payload_size is at most NBP_MAX_PAYLOAD (checked when parsing
     * arguments), so 256 templates take at most 16 MiB and the size
     * computation cannot overflow size_t. */
    app->payload_templates =
        malloc((size_t)app->config.payload_size * 256);
    if (app->payload_templates == NULL) {
        return -1;
    }

    /*
     * The payload convention depends on an ID only through its first mixed
     * byte. Build all 256 equivalent payloads with the authoritative helper;
     * the write hot path can then select an immutable buffer without filling
     * or copying a payload for every request.
     */
    while (found < 256) {
        uint8_t base = nbp_payload_byte(candidate, 0);

        if (!seen[base]) {
            nbp_fill_payload(app->payload_templates +
                                 (size_t)base * app->config.payload_size,
                             app->config.payload_size, candidate, 0);
            seen[base] = true;
            found++;
        }
        candidate++;
        if (candidate == 0) {
            free(app->payload_templates);
            app->payload_templates = NULL;
            errno = EOVERFLOW;
            return -1;
        }
    }
    return 0;
}

static int
open_one_connection(app_t *app, connection_t *connection,
                    const struct addrinfo *addresses)
{
    const struct addrinfo *address;
    int last_error = ECONNREFUSED;

    for (address = addresses; address != NULL; address = address->ai_next) {
        int fd = socket(address->ai_family, address->ai_socktype,
                        address->ai_protocol);
        int one = 1;
        int result;

        if (fd < 0) {
            last_error = errno;
            continue;
        }
        if (fd >= INT_MAX || set_nonblocking(fd) != 0 ||
            setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one)) != 0) {
            last_error = errno;
            close(fd);
            continue;
        }

        result = connect(fd, address->ai_addr, address->ai_addrlen);
        if (result != 0 && errno != EINPROGRESS) {
            last_error = errno;
            close(fd);
            continue;
        }

        connection->fd = fd;
        connection->connected = result == 0;
        connection->state = result == 0 ? CONN_READY : CONN_CONNECTING;
        connection->interest = result == 0 ? EV_READ : EV_WRITE;
        if (ev_add(app->ev, fd, connection->interest, connection) != 0) {
            last_error = errno;
            close(fd);
            connection->fd = -1;
            break;
        }
        if (result == 0) {
            app->connected_count++;
            app->last_progress_ns = monotonic_ns();
        }
        return 0;
    }

    app_fail(app, ERROR_CONNECT, "connection %u: connect: %s",
             connection->index, strerror(last_error));
    return -1;
}

int
connections_open(app_t *app)
{
    struct addrinfo hints;
    struct addrinfo *addresses = NULL;
    char port[16];
    uint32_t i;
    int gai_error;

    if (build_payload_templates(app) != 0) {
        app_fail(app, ERROR_IO, "building payload templates: %s",
                 strerror(errno));
        return -1;
    }

    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    (void)snprintf(port, sizeof(port), "%u", (unsigned)app->config.port);
    gai_error = getaddrinfo(app->config.host, port, &hints, &addresses);
    if (gai_error != 0) {
        app_fail(app, ERROR_CONNECT, "resolving host %s: %s",
                 app->config.host, gai_strerror(gai_error));
        return -1;
    }

    app->connections = calloc(app->config.connections,
                              sizeof(*app->connections));
    if (app->connections == NULL) {
        freeaddrinfo(addresses);
        app_fail(app, ERROR_IO, "allocating connections: %s",
                 strerror(errno));
        return -1;
    }

    for (i = 0; i < app->config.connections; i++) {
        connection_t *connection = &app->connections[i];
        uint64_t capacity = app->config.mode == MODE_RR ? 1 :
            app->config.window / app->message_size;

        connection->app = app;
        connection->index = i;
        connection->fd = -1;
        connection->state = CONN_CONNECTING;
#if SIZE_MAX < UINT64_MAX
        if (capacity > (uint64_t)SIZE_MAX) {
            freeaddrinfo(addresses);
            app_fail(app, ERROR_IO,
                     "connection %u: request window is too large", i);
            return -1;
        }
#endif
        connection->pending_capacity = (size_t)capacity;
        connection->pending = calloc(connection->pending_capacity,
                                     sizeof(*connection->pending));
        if (connection->pending == NULL) {
            freeaddrinfo(addresses);
            app_fail(app, ERROR_IO,
                     "connection %u: allocating request window: %s", i,
                     strerror(errno));
            return -1;
        }
        if (open_one_connection(app, connection, addresses) != 0) {
            freeaddrinfo(addresses);
            return -1;
        }
    }
    freeaddrinfo(addresses);
    return 0;
}

void
connections_close(app_t *app)
{
    uint32_t i;

    if (app->connections != NULL) {
        for (i = 0; i < app->config.connections; i++) {
            connection_t *connection = &app->connections[i];

            if (connection->fd >= 0) {
                if (app->ev != NULL) {
                    (void)ev_del(app->ev, connection->fd);
                }
                (void)close(connection->fd);
                connection->fd = -1;
                connection->state = CONN_CLOSED;
            }
            free(connection->pending);
            connection->pending = NULL;
        }
    }
    free(app->connections);
    app->connections = NULL;
    free(app->payload_templates);
    app->payload_templates = NULL;
}
