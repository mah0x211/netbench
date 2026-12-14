/*
 * Minimal readiness interface over epoll, kqueue or poll.
 *
 * Exactly one backend (ev_epoll.c, ev_kqueue.c or ev_poll.c) is linked into
 * a program.
 *
 * - Interest persists until changed or removed. It is level-triggered by
 *   default, so readiness is reported for as long as it lasts.
 * - EV_EDGE opts into edge-triggered readiness on epoll and kqueue. New
 *   activity (data arriving, send space freeing up, peer close or error)
 *   can trigger a report. Readiness alone does not cause repeat reports.
 *   Use nonblocking descriptors and read or write until EAGAIN before
 *   relying on another report. On epoll, a short read or write on a stream
 *   socket also indicates exhaustion in that direction. Kqueue gives no
 *   such guarantee, so keep reading until EAGAIN or end of stream.
 * - An error or hang-up on a descriptor is reported as EV_READ, so the read
 *   path observes the end of stream or the error from read()/recv(), and
 *   also as EV_HUP. A short read does not show exhaustion once EV_HUP has
 *   been reported: data and the peer's close can arrive in one report, and
 *   an edge-triggered loop reports the close no more than that once.
 * - A descriptor may be reported in two entries (one per direction) by
 *   backends that keep separate filters; callers handle each entry.
 * - Descriptors must be non-negative and smaller than INT_MAX.
 * - Entries returned by one ev_wait() may name a descriptor that the caller
 *   removed while handling an earlier entry of the same batch; callers
 *   must defer releasing per-descriptor state until the batch is done.
 */
#ifndef NETBENCH_EV_H
#define NETBENCH_EV_H

enum {
    EV_READ = 0x1,
    EV_WRITE = 0x2,
    EV_EDGE = 0x4,
    EV_HUP = 0x8, /* reported only, with EV_READ: hang-up or error */
};

typedef struct ev ev_t;

typedef struct {
    int fd;
    unsigned events; /* EV_READ and/or EV_WRITE */
    void *udata;
} ev_event_t;

/* Name of the linked backend: "epoll", "kqueue" or "poll". */
const char *ev_backend(void);

/* Return 1 if the linked backend supports EV_EDGE, or 0 otherwise. */
int ev_edge_supported(void);

/* Create a loop sized for about nfds descriptors (it grows as needed).
 * Returns NULL and sets errno on failure. */
ev_t *ev_new(int nfds);
void ev_free(ev_t *ev);

/* Register fd with an interest set (may be 0) and user data.
 * Returns 0, or -1 with errno set (EEXIST if fd is already registered,
 * EINVAL if EV_EDGE is requested on poll). */
int ev_add(ev_t *ev, int fd, unsigned events, void *udata);

/* Replace the interest set and triggering mode of a registered fd.
 * Returns 0, or -1 with errno set. Poll rejects EV_EDGE with EINVAL and
 * preserves the existing registration. */
int ev_mod(ev_t *ev, int fd, unsigned events);

/* Unregister fd; call before close(fd). Returns 0 or -1 (ENOENT). */
int ev_del(ev_t *ev, int fd);

/* Wait up to timeout_ms (-1 waits forever) and store at most max ready
 * entries in out. Returns the number stored, 0 on timeout, or -1 with
 * errno set (EINTR is returned to the caller). */
int ev_wait(ev_t *ev, ev_event_t *out, int max, int timeout_ms);

#endif
