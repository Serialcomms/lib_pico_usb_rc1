/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * poll() and select(): one thread waiting on several sockets.
 *
 * Every event on any socket wakes every thread that is polling, which then
 * looks at its own sockets again. A thread is a core, so there are two
 * waiters at most and the looking is a few comparisons for each socket.
 */

#include "ipv4_platform.h"
#include "ipv4_sockets_internal.h"

_Static_assert(PICO_IPV4_SOCKETS <= FD_SETSIZE, "a descriptor must fit the C library's fd_set");

/* ------------------------------------------------------------------------- */
/* What is ready                                                             */
/* ------------------------------------------------------------------------- */

#define ALWAYS_REPORTED                 (IPV4_POLLERR | IPV4_POLLHUP | IPV4_POLLNVAL)

static short events_of_descriptor(int descriptor) {
    const socket_t *socket;

    if (descriptor < 0 || descriptor >= PICO_IPV4_SOCKETS) {
        return IPV4_POLLNVAL;
    }

    socket = socket_at((unsigned) descriptor);

    switch (socket->kind) {
        case SOCKET_STREAM:
            return socket->awaiting_accept ? IPV4_POLLNVAL : stream_socket_events(socket);

        case SOCKET_DATAGRAM:
            return datagram_socket_events(socket);

        default:
            return IPV4_POLLNVAL;
    }
}

/* A negative descriptor is an entry to be passed over */
static short events_wanted(const struct ipv4_pollfd *entry) {
    if (entry->fd < 0) {
        return 0;
    }

    return (short) (events_of_descriptor(entry->fd) & (entry->events | ALWAYS_REPORTED));
}

/* Lock held. How many entries have something to report. */
static int look(struct ipv4_pollfd *entries, unsigned count) {
    int ready = 0;

    for (unsigned i = 0; i < count; i++) {
        entries[i].revents = events_wanted(&entries[i]);

        if (entries[i].revents != 0) {
            ready++;
        }
    }

    return ready;
}

/* ------------------------------------------------------------------------- */
/* poll                                                                      */
/* ------------------------------------------------------------------------- */

static bool time_is_up(int timeout_ms, uint32_t waited_ms) {
    return timeout_ms >= 0 && waited_ms >= (uint32_t) timeout_ms;
}

static uint32_t time_left(int timeout_ms, uint32_t waited_ms) {
    return timeout_ms < 0 ? SOCKETS_WAIT_FOREVER : (uint32_t) timeout_ms - waited_ms;
}

/* Lock held. A signal may be left from an event already seen, or be for
 * another thread's sockets, so each wake is only a reason to look again. */
static int poll_locked(struct ipv4_pollfd *entries, unsigned count, int timeout_ms) {
    uint32_t started_ms = ipv4_now_ms();

    for (;;) {
        int ready = look(entries, count);
        uint32_t waited_ms = ipv4_now_ms() - started_ms;

        if (ready != 0 || time_is_up(timeout_ms, waited_ms)) {
            return ready;
        }

        if (!sockets_can_wait()) {
            errno = EAGAIN;
            return -1;
        }

        (void) sockets_wait_ms(SOCKETS_POLL_WAITER + sockets_platform_thread(), time_left(timeout_ms, waited_ms));
    }
}

int ipv4_poll(struct ipv4_pollfd *entries, unsigned count, int timeout_ms) {
    int ready;

    if (entries == NULL && count != 0) {
        errno = EFAULT;
        return -1;
    }

    sockets_lock();
    ready = poll_locked(entries, count, timeout_ms);
    sockets_unlock();

    return ready;
}

/* ------------------------------------------------------------------------- */
/* select, by way of poll                                                    */
/* ------------------------------------------------------------------------- */

#define SELECT_READ_EVENTS              (IPV4_POLLIN | IPV4_POLLHUP | IPV4_POLLERR)
#define SELECT_WRITE_EVENTS             (IPV4_POLLOUT | IPV4_POLLERR)

static bool is_in(const fd_set *set, int descriptor) {
    return set != NULL && FD_ISSET(descriptor, set);
}

static short events_asked_of(int descriptor, const fd_set *readable, const fd_set *writable) {
    return (short) ((is_in(readable, descriptor) ? IPV4_POLLIN : 0) | (is_in(writable, descriptor) ? IPV4_POLLOUT : 0));
}

/* An entry for each descriptor in any set. False, with errno EBADF, if one
 * of them is not a socket. */
static bool entries_from_sets(int descriptors, const fd_set *readable, const fd_set *writable,
                              const fd_set *exceptional, struct ipv4_pollfd *entries, unsigned *count) {
    *count = 0;

    for (int descriptor = 0; descriptor < descriptors; descriptor++) {
        if (!is_in(readable, descriptor) && !is_in(writable, descriptor) && !is_in(exceptional, descriptor)) {
            continue;
        }

        if (events_of_descriptor(descriptor) == IPV4_POLLNVAL) {
            errno = EBADF;
            return false;
        }

        entries[*count].fd = descriptor;
        entries[*count].events = events_asked_of(descriptor, readable, writable);
        (*count)++;
    }

    return true;
}

static void clear_set(fd_set *set) {
    if (set != NULL) {
        FD_ZERO(set);
    }
}

/* 1 if the descriptor was put in the set */
static int mark(fd_set *set, const struct ipv4_pollfd *entry, short asked, short events) {
    if (set == NULL || (entry->events & asked) == 0 || (entry->revents & events) == 0) {
        return 0;
    }

    FD_SET(entry->fd, set);
    return 1;
}

/* Nothing is ever exceptional: there is no out-of-band data. The number of
 * descriptors left in the sets, one counted in two sets counted twice. */
static int sets_from_entries(const struct ipv4_pollfd *entries, unsigned count, fd_set *readable, fd_set *writable,
                             fd_set *exceptional) {
    int marked = 0;

    clear_set(readable);
    clear_set(writable);
    clear_set(exceptional);

    for (unsigned i = 0; i < count; i++) {
        marked += mark(readable, &entries[i], IPV4_POLLIN, SELECT_READ_EVENTS);
        marked += mark(writable, &entries[i], IPV4_POLLOUT, SELECT_WRITE_EVENTS);
    }

    return marked;
}

/* -1: no limit. A part of a millisecond is a whole one, so that a short
 * wait is not no wait. */
static int timeout_in_ms(const struct timeval *timeout) {
    int64_t ms;

    if (timeout == NULL) {
        return -1;
    }

    ms = (int64_t) timeout->tv_sec * 1000 + (timeout->tv_usec + 999) / 1000;
    return ms > INT32_MAX ? INT32_MAX : (int) ms;
}

static bool timeout_is_valid(const struct timeval *timeout) {
    return timeout == NULL || (timeout->tv_sec >= 0 && timeout->tv_usec >= 0 && timeout->tv_usec < 1000000);
}

int ipv4_select(int descriptors, fd_set *readable, fd_set *writable, fd_set *exceptional, struct timeval *timeout) {
    struct ipv4_pollfd entries[PICO_IPV4_SOCKETS];
    unsigned count;
    int ready = -1;

    if (descriptors < 0 || descriptors > FD_SETSIZE || !timeout_is_valid(timeout)) {
        errno = EINVAL;
        return -1;
    }

    sockets_lock();

    if (entries_from_sets(descriptors, readable, writable, exceptional, entries, &count)) {
        ready = poll_locked(entries, count, timeout_in_ms(timeout));
    }

    sockets_unlock();

    return ready < 0 ? ready : sets_from_entries(entries, count, readable, writable, exceptional);
}
