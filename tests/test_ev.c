/* Behavioural test of the linked ev backend. Exit status 0 on success. */
#include "ev.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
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
        if (out[i].fd == fd) {
            events |= out[i].events;
            if (udata) {
                *udata = out[i].udata;
            }
        }
    }
    return events;
}

int main(void)
{
    ev_t *ev = ev_new(4);
    int sv[NPAIR][2];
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

    /* Hang-up surfaces as EV_READ. */
    {
        char c;
        CHECK(read(sv[0][0], &c, 1) == 1);
        CHECK(ev_mod(ev, sv[0][0], EV_READ) == 0);
        CHECK(ready(ev, sv[0][0], NULL) == 0);
        CHECK(close(sv[0][1]) == 0);
        CHECK(ready(ev, sv[0][0], NULL) & EV_READ);
        CHECK(ev_del(ev, sv[0][0]) == 0);
    }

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
