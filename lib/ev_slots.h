/*
 * Per-descriptor registration table shared by the ev backends.
 * Indexed by fd; grows on demand. Internal to lib/ev_*.c.
 */
#ifndef NETBENCH_EV_SLOTS_H
#define NETBENCH_EV_SLOTS_H

#include <errno.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    void *udata;
    unsigned events; /* registered interest and triggering mode */
    int index; /* backend specific (poll: position in pollfd array) */
    int used;
} ev_slot_t;

typedef struct {
    ev_slot_t *slot;
    int cap;
} ev_slots_t;

static inline int ev_slots_reserve(ev_slots_t *s, int fd)
{
    int cap = s->cap ? s->cap : 64;
    ev_slot_t *p = NULL;

    if (fd < 0) {
        errno = EBADF;
        return -1;
    }
    if (fd < s->cap) {
        return 0;
    }
    while (cap <= fd) {
        if (cap > (int)(0x3fffffff)) {
            errno = ENOMEM;
            return -1;
        }
        cap *= 2;
    }
    p = realloc(s->slot, (size_t)cap * sizeof(*p));
    if (!p) {
        return -1;
    }
    memset(p + s->cap, 0, (size_t)(cap - s->cap) * sizeof(*p));
    s->slot = p;
    s->cap = cap;
    return 0;
}

/* Return the slot of a registered fd, or NULL with errno = ENOENT. */
static inline ev_slot_t *ev_slots_get(ev_slots_t *s, int fd)
{
    if (fd < 0 || fd >= s->cap || !s->slot[fd].used) {
        errno = ENOENT;
        return NULL;
    }
    return &s->slot[fd];
}

#endif
