/* ev backend for kqueue. */
#include "ev.h"
#include "ev_slots.h"

#include <sys/types.h>
#include <sys/event.h>
#include <sys/time.h>
#include <unistd.h>

struct ev {
    int kq;
    ev_slots_t slots;
    struct kevent *buf;
    int bufcap;
};

const char *ev_backend(void)
{
    return "kqueue";
}

int ev_edge_supported(void)
{
    return 1;
}

/* Update the filters to match the new interest set and triggering mode. */
static int apply(ev_t *ev, int fd, unsigned from, unsigned to)
{
    static const struct {
        unsigned event;
        short filter;
    } filters[] = {{EV_READ, EVFILT_READ}, {EV_WRITE, EVFILT_WRITE}};
    struct kevent ch[4];
    unsigned short add = EV_ADD | ((to & EV_EDGE) ? EV_CLEAR : 0);
    unsigned changed = from ^ to;
    int n = 0;

    /* Add new directions before changing existing filters. */
    for (size_t i = 0; i < sizeof(filters) / sizeof(filters[0]); i++) {
        if (to & changed & filters[i].event) {
            EV_SET(&ch[n++], (uintptr_t)fd, filters[i].filter, add, 0, 0, NULL);
        }
    }
    /* On kqueue, changing EV_CLEAR requires deleting the old filter. */
    for (size_t i = 0; i < sizeof(filters) / sizeof(filters[0]); i++) {
        unsigned event = filters[i].event;
        short filter = filters[i].filter;

        if ((from & event) && (changed & (event | EV_EDGE))) {
            EV_SET(&ch[n++], (uintptr_t)fd, filter, EV_DELETE, 0, 0, NULL);
            if (to & event) {
                EV_SET(&ch[n++], (uintptr_t)fd, filter, add, 0, 0, NULL);
            }
        }
    }
    if (n && kevent(ev->kq, ch, n, NULL, 0, NULL) < 0) {
        return -1;
    }
    return 0;
}

ev_t *ev_new(int nfds)
{
    ev_t *ev = calloc(1, sizeof(*ev));

    if (!ev) {
        return NULL;
    }
    ev->kq = kqueue();
    if (ev->kq < 0 || ev_slots_reserve(&ev->slots, nfds > 0 ? nfds : 1)) {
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
        if (ev->kq >= 0) {
            close(ev->kq);
        }
        free(ev->slots.slot);
        free(ev->buf);
        free(ev);
    }
}

int ev_add(ev_t *ev, int fd, unsigned events, void *udata)
{
    if (ev_slots_reserve(&ev->slots, fd)) {
        return -1;
    }
    if (ev->slots.slot[fd].used) {
        errno = EEXIST;
        return -1;
    }
    if (apply(ev, fd, 0, events)) {
        return -1;
    }
    ev->slots.slot[fd] = (ev_slot_t){.udata = udata, .events = events,
                                     .used = 1};
    return 0;
}

int ev_mod(ev_t *ev, int fd, unsigned events)
{
    ev_slot_t *s = ev_slots_get(&ev->slots, fd);

    if (!s) {
        return -1;
    }
    if (apply(ev, fd, s->events, events)) {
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
    if (apply(ev, fd, s->events, 0)) {
        return -1;
    }
    s->used = 0;
    return 0;
}

int ev_wait(ev_t *ev, ev_event_t *out, int max, int timeout_ms)
{
    struct timespec ts;
    struct timespec *tsp = NULL;
    int n = 0;

    if (max <= 0) {
        errno = EINVAL;
        return -1;
    }
    if (ev->bufcap < max) {
        struct kevent *p = realloc(ev->buf, (size_t)max * sizeof(*p));
        if (!p) {
            return -1;
        }
        ev->buf = p;
        ev->bufcap = max;
    }
    if (timeout_ms >= 0) {
        ts.tv_sec = timeout_ms / 1000;
        ts.tv_nsec = (long)(timeout_ms % 1000) * 1000000L;
        tsp = &ts;
    }
    n = kevent(ev->kq, NULL, 0, ev->buf, max, tsp);
    for (int i = 0; i < n; i++) {
        int fd = (int)ev->buf[i].ident;
        unsigned events = 0;

        /* EV_EOF and EV_ERROR surface through the read path. */
        if (ev->buf[i].filter == EVFILT_READ ||
            (ev->buf[i].flags & (EV_EOF | EV_ERROR))) {
            events |= EV_READ;
        }
        if (ev->buf[i].flags & (EV_EOF | EV_ERROR)) {
            events |= EV_HUP;
        }
        if (ev->buf[i].filter == EVFILT_WRITE) {
            events |= EV_WRITE;
        }
        out[i] = (ev_event_t){.fd = fd, .events = events,
                              .udata = ev->slots.slot[fd].udata};
    }
    return n;
}
