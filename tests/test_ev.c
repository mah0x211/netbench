/* Behavioural test of the linked ev backend. Exit status 0 on success. */
#include "ev.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#define CHECK(cond)                                                        \
    do {                                                                   \
        if (!(cond)) {                                                     \
            fprintf(stderr, "%s: %s:%d: %s\n", ev_backend(), __FILE__,     \
                    __LINE__, #cond);                                      \
            exit(1);                                                       \
        }                                                                  \
    } while (0)

enum { NPAIR = 300 };

static unsigned ready(ev_t *ev, int fd, void **udata)
{
    ev_event_t out[2 * NPAIR];
    unsigned events = 0;
    int n = ev_wait(ev, out, 2 * NPAIR, 100);

    CHECK(n >= 0);
    for (int i = 0; i < n; i++) {
        CHECK((out[i].events & ~(EV_READ | EV_WRITE | EV_HUP)) == 0);
        if (out[i].fd == fd) {
            events |= out[i].events;
            if (udata) {
                *udata = out[i].udata;
            }
        }
    }
    return events;
}

static void drain(int fd)
{
    char buf[4096];
    ssize_t n;

    do {
        n = read(fd, buf, sizeof(buf));
    } while (n > 0);
    CHECK(n == -1 && errno == EAGAIN);
}

static void test_edge_ready(ev_t *ev, int fd, int peer)
{
    char buf[4096] = {0};
    ssize_t n;

    CHECK(fcntl(fd, F_SETFL, O_NONBLOCK) == 0);
    CHECK(fcntl(peer, F_SETFL, O_NONBLOCK) == 0);
    CHECK(ev_add(ev, fd, EV_READ | EV_WRITE | EV_EDGE, NULL) == 0);
    CHECK(ready(ev, fd, NULL) == EV_WRITE);
    CHECK(ready(ev, fd, NULL) == 0);

    CHECK(write(peer, "x", 1) == 1);
    CHECK(ready(ev, fd, NULL) & EV_READ);
    CHECK(ready(ev, fd, NULL) == 0);
    CHECK(write(peer, "y", 1) == 1);
    CHECK(ready(ev, fd, NULL) & EV_READ);
    drain(fd);

    /* Writability is reported again once the peer frees send space. */
    do {
        n = write(fd, buf, sizeof(buf));
    } while (n > 0);
    CHECK(n == -1 && errno == EAGAIN);
    CHECK(ready(ev, fd, NULL) == 0);
    drain(peer);
    CHECK(ready(ev, fd, NULL) == EV_WRITE);
    CHECK(ready(ev, fd, NULL) == 0);

    /* Change only EV_EDGE with both directions ready. */
    CHECK(write(peer, "z", 1) == 1);
    CHECK(ev_mod(ev, fd, EV_READ | EV_WRITE) == 0);
    CHECK(ready(ev, fd, NULL) == (EV_READ | EV_WRITE));
    CHECK(ready(ev, fd, NULL) == (EV_READ | EV_WRITE));
    CHECK(ev_mod(ev, fd, EV_READ | EV_WRITE | EV_EDGE) == 0);
    CHECK(ready(ev, fd, NULL) == (EV_READ | EV_WRITE));
    CHECK(ready(ev, fd, NULL) == 0);

    /* Switch to level-triggered read interest with data still pending. */
    CHECK(ev_mod(ev, fd, EV_READ) == 0);
    CHECK(ready(ev, fd, NULL) == EV_READ);
    CHECK(ready(ev, fd, NULL) == EV_READ);
    CHECK(ev_del(ev, fd) == 0);
}

static void test_edge_rejected(ev_t *ev, int fd, int peer)
{
    int marker = 0;
    void *udata = NULL;

    CHECK(ev_add(ev, fd, EV_WRITE | EV_EDGE, NULL) == -1 && errno == EINVAL);
    CHECK(ev_add(ev, fd, EV_READ, &marker) == 0);
    CHECK(ev_add(ev, fd, EV_WRITE | EV_EDGE, NULL) == -1 && errno == EINVAL);
    CHECK(ev_mod(ev, fd, EV_WRITE | EV_EDGE) == -1 && errno == EINVAL);
    CHECK(ready(ev, fd, NULL) == 0);
    CHECK(write(peer, "x", 1) == 1);
    CHECK(ready(ev, fd, &udata) == EV_READ && udata == &marker);
    CHECK(ready(ev, fd, NULL) == EV_READ);
    CHECK(ev_del(ev, fd) == 0);
}

static void test_half_close(ev_t *ev, unsigned mode)
{
    int sv[2];

    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv) == 0);
    CHECK(ev_add(ev, sv[0], EV_READ | mode, NULL) == 0);
    CHECK(write(sv[1], "x", 1) == 1);
    CHECK(ready(ev, sv[0], NULL) == EV_READ);

    /* Leave the byte queued when the peer shuts down writing. */
    CHECK(shutdown(sv[1], SHUT_WR) == 0);
    CHECK(ready(ev, sv[0], NULL) == (EV_READ | EV_HUP));
    CHECK(ev_del(ev, sv[0]) == 0);
    CHECK(close(sv[0]) == 0);
    CHECK(close(sv[1]) == 0);
}

int main(void)
{
    ev_t *ev = ev_new(4);
    int sv[NPAIR][2];
    int edge[2];
    int marker = 0;
    void *udata = NULL;
    ev_event_t out[4];

    CHECK(ev != NULL);
    for (int i = 0; i < NPAIR; i++) {
        CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, sv[i]) == 0);
    }

    /* Nothing is ready yet: a zero timeout returns 0. */
    CHECK(ev_add(ev, sv[0][0], EV_READ, &marker) == 0);
    CHECK(ev_wait(ev, out, 4, 0) == 0);

    /* Duplicate registration and unknown descriptors are rejected. */
    CHECK(ev_add(ev, sv[0][0], EV_READ, NULL) == -1 && errno == EEXIST);
    CHECK(ev_mod(ev, sv[1][0], EV_READ) == -1 && errno == ENOENT);
    CHECK(ev_del(ev, sv[1][0]) == -1 && errno == ENOENT);

    /* Readable after the peer writes; level-triggered, so reported again. */
    CHECK(write(sv[0][1], "x", 1) == 1);
    CHECK(ready(ev, sv[0][0], &udata) == EV_READ && udata == &marker);
    CHECK(ready(ev, sv[0][0], NULL) == EV_READ);

    /* Adding write interest reports both directions. */
    CHECK(ev_mod(ev, sv[0][0], EV_READ | EV_WRITE) == 0);
    CHECK(ready(ev, sv[0][0], NULL) == (EV_READ | EV_WRITE));

    /* An empty interest set reports nothing. */
    CHECK(ev_mod(ev, sv[0][0], 0) == 0);
    CHECK(ready(ev, sv[0][0], NULL) == 0);

    /* Use a full close here because poll does not flag a socketpair
     * half-close as POLLHUP. */
    {
        char c;
        CHECK(read(sv[0][0], &c, 1) == 1);
        CHECK(ev_mod(ev, sv[0][0], EV_READ) == 0);
        CHECK(ready(ev, sv[0][0], NULL) == 0);
        CHECK(close(sv[0][1]) == 0);
        CHECK(ready(ev, sv[0][0], NULL) == (EV_READ | EV_HUP));
        CHECK(ev_del(ev, sv[0][0]) == 0);
    }

    CHECK(socketpair(AF_UNIX, SOCK_STREAM, 0, edge) == 0);
    if (strcmp(ev_backend(), "poll") == 0) {
        CHECK(ev_edge_supported() == 0);
        test_edge_rejected(ev, edge[0], edge[1]);
    } else {
        CHECK(ev_edge_supported() == 1);
        test_edge_ready(ev, edge[0], edge[1]);
        test_half_close(ev, 0);
        test_half_close(ev, EV_EDGE);
    }
    CHECK(close(edge[0]) == 0);
    CHECK(close(edge[1]) == 0);

    /* Many descriptors: growth past the initial size and removal of every
     * other one keep the remaining registrations correct. */
    for (int i = 1; i < NPAIR; i++) {
        CHECK(ev_add(ev, sv[i][0], EV_READ, &sv[i][0]) == 0);
        CHECK(write(sv[i][1], "y", 1) == 1);
    }
    for (int i = 1; i < NPAIR; i += 2) {
        CHECK(ev_del(ev, sv[i][0]) == 0);
    }
    for (int i = 1; i < NPAIR; i++) {
        unsigned e = ready(ev, sv[i][0], &udata);
        if (i % 2) {
            CHECK(e == 0);
        } else {
            CHECK(e == EV_READ && udata == &sv[i][0]);
        }
    }

    ev_free(ev);
    printf("ok   ev (%s)\n", ev_backend());
    return 0;
}
