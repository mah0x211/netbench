/* ev backend for poll(2): scans every registered descriptor per wait. */
#include "ev.h"
#include "ev_slots.h"

#include <poll.h>

struct ev {
    ev_slots_t slots;
    struct pollfd *pfd; /* dense array of registered descriptors */
    int npfd;
    int pfdcap;
};

const char *ev_backend(void)
{
    return "poll";
}

int ev_edge_supported(void)
{
    return 0;
}

static short to_poll(unsigned events)
{
    return (short)(((events & EV_READ) ? POLLIN : 0) |
                   ((events & EV_WRITE) ? POLLOUT : 0));
}

ev_t *ev_new(int nfds)
{
    ev_t *ev = calloc(1, sizeof(*ev));

    if (!ev) {
        return NULL;
    }
    if (ev_slots_reserve(&ev->slots, nfds > 0 ? nfds : 1)) {
        int err = errno;
        ev_free(ev);
        errno = err;
        return NULL;
    }
    return ev;
}

void ev_free(ev_t *ev)
{
    if (ev) {
        free(ev->slots.slot);
        free(ev->pfd);
        free(ev);
    }
}

int ev_add(ev_t *ev, int fd, unsigned events, void *udata)
{
    if (events & EV_EDGE) {
        errno = EINVAL;
        return -1;
    }
    if (ev_slots_reserve(&ev->slots, fd)) {
        return -1;
    }
    if (ev->slots.slot[fd].used) {
        errno = EEXIST;
        return -1;
    }
    if (ev->npfd == ev->pfdcap) {
        int cap = ev->pfdcap ? ev->pfdcap * 2 : 64;
        struct pollfd *p = realloc(ev->pfd, (size_t)cap * sizeof(*p));
        if (!p) {
            return -1;
        }
        ev->pfd = p;
        ev->pfdcap = cap;
    }
    ev->pfd[ev->npfd] = (struct pollfd){.fd = fd, .events = to_poll(events)};
    ev->slots.slot[fd] = (ev_slot_t){.udata = udata, .events = events,
                                     .index = ev->npfd, .used = 1};
    ev->npfd++;
    return 0;
}

int ev_mod(ev_t *ev, int fd, unsigned events)
{
    ev_slot_t *s;

    if (events & EV_EDGE) {
        errno = EINVAL;
        return -1;
    }
    s = ev_slots_get(&ev->slots, fd);
    if (!s) {
        return -1;
    }
    ev->pfd[s->index].events = to_poll(events);
    s->events = events;
    return 0;
}

int ev_del(ev_t *ev, int fd)
{
    ev_slot_t *s = ev_slots_get(&ev->slots, fd);
    int last = ev->npfd - 1;

    if (!s) {
        return -1;
    }
    /* Keep the array dense: move the last entry into the freed position. */
    if (s->index != last) {
        ev->pfd[s->index] = ev->pfd[last];
        ev->slots.slot[ev->pfd[s->index].fd].index = s->index;
    }
    ev->npfd--;
    s->used = 0;
    return 0;
}

int ev_wait(ev_t *ev, ev_event_t *out, int max, int timeout_ms)
{
    int n = 0;
    int nready = 0;

    if (max <= 0) {
        errno = EINVAL;
        return -1;
    }
    nready = poll(ev->pfd, (nfds_t)ev->npfd, timeout_ms);
    if (nready <= 0) {
        return nready;
    }
    for (int i = 0; i < ev->npfd && n < max; i++) {
        short re = ev->pfd[i].revents;
        unsigned events = 0;

        if (!re) {
            continue;
        }
        if (re & (POLLIN | POLLERR | POLLHUP | POLLNVAL)) {
            events |= EV_READ;
        }
        if (re & (POLLERR | POLLHUP | POLLNVAL)) {
            events |= EV_HUP;
        }
        if (re & POLLOUT) {
            events |= EV_WRITE;
        }
        out[n++] = (ev_event_t){.fd = ev->pfd[i].fd, .events = events,
                                .udata = ev->slots.slot[ev->pfd[i].fd].udata};
    }
    return n;
}
