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
#define PREFLIGHT_ROUNDS 8U

static bool
connection_can_issue(const connection_t *connection)
{
    const worker_t *worker = connection->worker;

    /* Capacity is one request for rr and window / message_size for stream. */
    if (!connection->connected || connection->send_active ||
        connection->pending_count >= connection->pending_capacity) {
        return false;
    }
    if (worker->phase == PHASE_PREFLIGHT) {
        return connection->preflight_sent < PREFLIGHT_ROUNDS;
    }
    return worker->phase == PHASE_WARMUP || worker->phase == PHASE_MEASURE;
}

void
connection_update_interest(connection_t *connection)
{
    unsigned events;

    if (connection->fd < 0 || run_failed(connection->worker->run)) {
        return;
    }
    if (!connection->connected) {
        events = EV_WRITE;
    } else {
        /* The write attempt checks the deadline against a fresh timestamp. */
        events = EV_READ;
        if (connection->send_active || connection_can_issue(connection)) {
            events |= EV_WRITE;
        }
    }
    if (events == connection->interest) {
        return;
    }
    if (ev_mod(connection->worker->ev, connection->fd, events) != 0) {
        worker_fail(connection->worker, ERROR_IO,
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
connection_prepare_request(connection_t *connection)
{
    worker_t *worker = connection->worker;
    const run_t *run = worker->run;
    uint32_t payload_size = run->config.payload_size;
    pending_request_t *request;
    size_t tail;
    uint64_t id;

    if (connection->sequence >= (UINT64_C(1) << 40)) {
        worker_fail(worker, ERROR_IO, "connection %u: request sequence exhausted",
                    connection->index);
        return NULL;
    }
    id = ((uint64_t)connection->index << 40) | connection->sequence;
    connection->sequence++;

    tail = connection->pending_head + connection->pending_count;
    if (tail >= connection->pending_capacity) {
        tail -= connection->pending_capacity;
    }
    request = &connection->pending[tail];
    request->id = id;
    request->start_ns = 0;
    request->preflight = worker->phase == PHASE_PREFLIGHT;
    request->full_validation = request->preflight ||
        run->config.validate == VALIDATE_FULL;
    connection->pending_count++;
    if (request->preflight) {
        connection->preflight_sent++;
    }

    nbp_encode_hdr(connection->send_header, payload_size, id);
    connection->send_payload = payload_size == 0 ? NULL :
        run->payload_templates + (size_t)nbp_payload_byte(id, 0) * payload_size;
    connection->send_active = true;
    return request;
}

static ssize_t
connection_write_once(connection_t *connection)
{
    struct iovec vectors[2];
    int vector_count = 0;
    size_t offset = connection->send_offset;
    size_t payload_size = connection->worker->run->config.payload_size;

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
    worker_t *worker = connection->worker;
    const run_t *run = worker->run;
    size_t written_this_call = 0;

    while (!run_failed(run) && written_this_call < IO_BUDGET) {
        pending_request_t *request;
        size_t offset = connection->send_offset;
        uint64_t attempt_ns;
        ssize_t written;

        if (!connection->send_active) {
            if (!connection_can_issue(connection)) {
                break;
            }
            request = connection_prepare_request(connection);
            if (request == NULL) {
                break;
            }
        } else {
            request = connection_pending_tail(connection);
        }

        /* Check the deadline at the write, using the same time for latency. */
        attempt_ns = monotonic_ns();
        if (offset == 0 && !request->preflight &&
            (attempt_ns < run->warmup_start_ns ||
             attempt_ns >= run_measurement_end(run))) {
            /* Leave the unsent request for the drain transition to discard. */
            break;
        }
        written = connection_write_once(connection);
        if (written > 0) {
            if (offset == 0) {
                request->start_ns = attempt_ns;
            }
            connection->send_offset = offset + (size_t)written;
            written_this_call += (size_t)written;
            if (connection->send_offset == run->message_size) {
                worker->run_totals.messages++;
                worker->run_totals.bytes_out += run->message_size;
                connection->send_active = false;
                connection->send_offset = 0;
            }
            continue;
        }
        if (written < 0 && errno == EINTR) {
            continue;
        }
        if (written < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            if (!request->preflight &&
                attempt_ns >= run->measurement_start_ns &&
                attempt_ns < run_measurement_end(run)) {
                worker->eagain_writes++;
            }
            break;
        }
        worker_fail(worker, ERROR_IO,
                    "connection %u: write: %s", connection->index,
                    written == 0 ? "zero-length write" : strerror(errno));
        break;
    }
}

static void
connection_pop_response(connection_t *connection, uint64_t completed_ns)
{
    worker_t *worker = connection->worker;
    const pending_request_t *completed =
        &connection->pending[connection->pending_head];

    worker_response_completed(worker, connection, completed, completed_ns);
    if (completed->preflight &&
        ++connection->preflight_completed == PREFLIGHT_ROUNDS) {
        worker->preflight_count++;
    }
    if (++connection->pending_head == connection->pending_capacity) {
        connection->pending_head = 0;
    }
    connection->pending_count--;
    connection->response_header_have = 0;
    connection->response_payload_have = 0;
}

static bool
connection_check_response_header(connection_t *connection)
{
    worker_t *worker = connection->worker;
    uint32_t payload_size = worker->run->config.payload_size;
    const pending_request_t *request;
    nbp_hdr_t header;

    if (connection->pending_count == 0) {
        worker_fail(worker, ERROR_PROTOCOL,
                    "connection %u: response arrived with no outstanding request",
                    connection->index);
        return false;
    }
    if (nbp_decode_hdr(connection->response_header, &header) != NBP_OK) {
        worker_fail(worker, ERROR_PROTOCOL,
                    "connection %u: invalid response header", connection->index);
        return false;
    }
    request = &connection->pending[connection->pending_head];
    if (header.id != request->id || header.len != payload_size) {
        worker_fail(worker, ERROR_PROTOCOL,
                    "connection %u: response header mismatch: expected id=%llu "
                    "length=%u, got id=%llu length=%u",
                    connection->index, (unsigned long long)request->id,
                    payload_size, (unsigned long long)header.id, header.len);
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
    worker_t *worker = connection->worker;
    uint32_t payload_size = worker->run->config.payload_size;

    while (size > 0 && !run_failed(worker->run)) {
        const pending_request_t *request;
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

        /* The header check confirmed there is a pending request. */
        request = &connection->pending[connection->pending_head];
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

                worker_fail(worker, ERROR_PROTOCOL,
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
    return !run_failed(worker->run);
}

static void
connection_read(connection_t *connection)
{
    worker_t *worker = connection->worker;
    uint8_t *buffer = worker->receive_buffer;
    size_t read_this_call = 0;

    while (!run_failed(worker->run) && read_this_call < IO_BUDGET) {
        ssize_t received = recv(connection->fd, buffer, NBGEN_RECV_CAPACITY, 0);

        if (received > 0) {
            read_this_call += (size_t)received;
            if (!connection_consume(connection, buffer, (size_t)received,
                                    monotonic_ns())) {
                break;
            }
            if ((size_t)received < NBGEN_RECV_CAPACITY) {
                /* A short read means the receive queue is empty. */
                break;
            }
            continue;
        }
        if (received == 0) {
            worker_fail(worker, ERROR_IO,
                        "connection %u: unexpected EOF", connection->index);
            break;
        }
        if (errno == EINTR) {
            continue;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            break;
        }
        worker_fail(worker, ERROR_IO,
                    "connection %u: read: %s", connection->index,
                    strerror(errno));
        break;
    }
}

static void
connection_finish_connect(connection_t *connection)
{
    int error = 0;
    socklen_t error_length = sizeof(error);

    if (getsockopt(connection->fd, SOL_SOCKET, SO_ERROR, &error,
                   &error_length) != 0) {
        worker_fail(connection->worker, ERROR_CONNECT,
                    "connection %u: getsockopt(SO_ERROR): %s",
                    connection->index, strerror(errno));
        return;
    }
    if (error != 0) {
        worker_fail(connection->worker, ERROR_CONNECT,
                    "connection %u: connect: %s", connection->index,
                    strerror(error));
        return;
    }
    connection->connected = true;
    connection->worker->connected_count++;
    connection->worker->last_progress_ns = monotonic_ns();
    connection_update_interest(connection);
}

void
connection_handle_event(connection_t *connection, unsigned events)
{
    if (run_failed(connection->worker->run) || connection->fd < 0) {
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
    connection_write(connection);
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
        connection->send_active = false;
    }
    connection_update_interest(connection);
}

bool
connections_drained(const worker_t *worker)
{
    uint32_t i;

    for (i = 0; i < worker->connection_count; i++) {
        if (worker->connections[i].pending_count != 0 ||
            worker->connections[i].send_active) {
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
build_payload_templates(run_t *run)
{
    uint32_t payload_size = run->config.payload_size;
    bool seen[256] = {false};
    unsigned found = 0;
    uint64_t candidate = 0;

    if (payload_size == 0) {
        return 0;
    }
    /* payload_size is at most NBP_MAX_PAYLOAD (checked when parsing
     * arguments), so 256 templates take at most 16 MiB and the size
     * computation cannot overflow size_t. */
    run->payload_templates = malloc((size_t)payload_size * 256);
    if (run->payload_templates == NULL) {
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
            nbp_fill_payload(run->payload_templates +
                                 (size_t)base * payload_size,
                             payload_size, candidate, 0);
            seen[base] = true;
            found++;
        }
        candidate++;
        if (candidate == 0) {
            free(run->payload_templates);
            run->payload_templates = NULL;
            errno = EOVERFLOW;
            return -1;
        }
    }
    return 0;
}

static int
open_one_connection(worker_t *worker, connection_t *connection,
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
        connection->interest = result == 0 ? EV_READ : EV_WRITE;
        if (ev_add(worker->ev, fd, connection->interest, connection) != 0) {
            last_error = errno;
            close(fd);
            connection->fd = -1;
            break;
        }
        if (result == 0) {
            worker->connected_count++;
            worker->last_progress_ns = monotonic_ns();
        }
        return 0;
    }

    worker_fail(worker, ERROR_CONNECT, "connection %u: connect: %s",
                connection->index, strerror(last_error));
    return -1;
}

int
connection_setup(run_t *run)
{
    struct addrinfo hints;
    char port[16];
    int gai_error;

    if (build_payload_templates(run) != 0) {
        run_fail(run, ERROR_IO, "building payload templates: %s",
                 strerror(errno));
        return -1;
    }

    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    hints.ai_protocol = IPPROTO_TCP;
    (void)snprintf(port, sizeof(port), "%u", (unsigned)run->config.port);
    gai_error = getaddrinfo(run->config.host, port, &hints, &run->addresses);
    if (gai_error != 0) {
        run_fail(run, ERROR_CONNECT, "resolving host %s: %s",
                 run->config.host, gai_strerror(gai_error));
        return -1;
    }
    return 0;
}

void
connection_cleanup(run_t *run)
{
    if (run->addresses != NULL) {
        freeaddrinfo(run->addresses);
    }
    free(run->payload_templates);
}

int
connections_open(worker_t *worker)
{
    const run_t *run = worker->run;
    uint64_t capacity = run->config.mode == MODE_RR ? 1 :
        run->config.window / run->message_size;
    uint32_t i;

    worker->connections = calloc(worker->connection_count,
                                 sizeof(*worker->connections));
    if (worker->connections == NULL) {
        worker_fail(worker, ERROR_IO, "allocating connections: %s",
                    strerror(errno));
        return -1;
    }

    for (i = 0; i < worker->connection_count && !run_failed(run); i++) {
        connection_t *connection = &worker->connections[i];

        connection->worker = worker;
        connection->index = worker->index + i * run->thread_count;
        connection->fd = -1;
        worker->connections_initialized++;
#if SIZE_MAX < UINT64_MAX
        if (capacity > (uint64_t)SIZE_MAX) {
            worker_fail(worker, ERROR_IO,
                        "connection %u: request window is too large",
                        connection->index);
            return -1;
        }
#endif
        connection->pending_capacity = (size_t)capacity;
        connection->pending = capacity == 1 ? &connection->rr_pending :
            calloc(connection->pending_capacity, sizeof(*connection->pending));
        if (connection->pending == NULL) {
            worker_fail(worker, ERROR_IO,
                        "connection %u: allocating request window: %s",
                        connection->index, strerror(errno));
            return -1;
        }
        if (open_one_connection(worker, connection, run->addresses) != 0) {
            return -1;
        }
    }
    return run_failed(run) ? -1 : 0;
}

void
connections_close(worker_t *worker)
{
    uint32_t i;

    for (i = 0; i < worker->connections_initialized; i++) {
        connection_t *connection = &worker->connections[i];

        if (connection->fd >= 0) {
            (void)ev_del(worker->ev, connection->fd);
            (void)close(connection->fd);
        }
        if (connection->pending != &connection->rr_pending) {
            free(connection->pending);
        }
    }
    free(worker->connections);
}
