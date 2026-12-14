/* ev backend for Linux epoll. */
#include "ev.h"
#include "ev_slots.h"

#include <sys/epoll.h>
#include <unistd.h>

struct ev {
    int epfd;
    ev_slots_t slots;
    struct epoll_event *buf;
    int bufcap;
};

const char *ev_backend(void)
{
    return "epoll";
}

int ev_edge_supported(void)
{
    return 1;
}

static uint32_t to_epoll(unsigned events)
{
    return ((events & EV_READ) ? EPOLLIN | EPOLLRDHUP : 0) |
           ((events & EV_WRITE) ? EPOLLOUT : 0) |
           ((events & EV_EDGE) ? EPOLLET : 0);
}

ev_t *ev_new(int nfds)
{
    ev_t *ev = calloc(1, sizeof(*ev));

    if (!ev) {
        return NULL;
    }
    ev->epfd = epoll_create1(EPOLL_CLOEXEC);
    if (ev->epfd < 0 || ev_slots_reserve(&ev->slots, nfds > 0 ? nfds : 1)) {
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
        if (ev->epfd >= 0) {
            close(ev->epfd);
        }
        free(ev->slots.slot);
        free(ev->buf);
        free(ev);
    }
}

int ev_add(ev_t *ev, int fd, unsigned events, void *udata)
{
    struct epoll_event e = {.events = to_epoll(events), .data.fd = fd};

    if (ev_slots_reserve(&ev->slots, fd)) {
        return -1;
    }
    if (ev->slots.slot[fd].used) {
        errno = EEXIST;
        return -1;
    }
    if (epoll_ctl(ev->epfd, EPOLL_CTL_ADD, fd, &e)) {
        return -1;
    }
    ev->slots.slot[fd] = (ev_slot_t){.udata = udata, .events = events,
                                     .used = 1};
    return 0;
}

int ev_mod(ev_t *ev, int fd, unsigned events)
{
    ev_slot_t *s = ev_slots_get(&ev->slots, fd);
    struct epoll_event e = {.events = to_epoll(events), .data.fd = fd};

    if (!s) {
        return -1;
    }
    if (s->events == events) {
        return 0;
    }
    if (epoll_ctl(ev->epfd, EPOLL_CTL_MOD, fd, &e)) {
        return -1;
    }
    s->events = events;
    return 0;
}

int ev_del(ev_t *ev, int fd)
{
    ev_slot_t *s = ev_slots_get(&ev->slots, fd);

    if (!s) {
        return -1;
    }
    if (epoll_ctl(ev->epfd, EPOLL_CTL_DEL, fd, NULL)) {
        return -1;
    }
    s->used = 0;
    return 0;
}

int ev_wait(ev_t *ev, ev_event_t *out, int max, int timeout_ms)
{
    int n = 0;

    if (max <= 0) {
        errno = EINVAL;
        return -1;
    }
    if (ev->bufcap < max) {
        struct epoll_event *p = realloc(ev->buf, (size_t)max * sizeof(*p));
        if (!p) {
            return -1;
        }
        ev->buf = p;
        ev->bufcap = max;
    }
    n = epoll_wait(ev->epfd, ev->buf, max, timeout_ms);
    for (int i = 0; i < n; i++) {
        int fd = ev->buf[i].data.fd;
        uint32_t e = ev->buf[i].events;
        unsigned events = 0;

        if (e & (EPOLLIN | EPOLLERR | EPOLLHUP | EPOLLRDHUP)) {
            events |= EV_READ;
        }
        if (e & (EPOLLERR | EPOLLHUP | EPOLLRDHUP)) {
            events |= EV_HUP;
        }
        if (e & EPOLLOUT) {
            events |= EV_WRITE;
        }
        out[i] = (ev_event_t){.fd = fd, .events = events,
                              .udata = ev->slots.slot[fd].udata};
    }
    return n;
}
