/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * The socket table, waiting, and the calls that are the same for both
 * types or only choose between them.
 */

#include <string.h>

#include "ipv4_platform.h"
#include "ipv4_sockets_internal.h"

static socket_t sockets[PICO_IPV4_SOCKETS];

/* Counts the times each descriptor has been closed, so that a call woken
 * from its wait can tell that the socket it waited on has gone */
static uint8_t times_closed[PICO_IPV4_SOCKETS];

_Static_assert(PICO_IPV4_SOCKETS <= 127, "descriptors and backlog counts are kept in a byte");
_Static_assert(PICO_IPV4_SOCKET_RECEIVE_BUFFER <= UINT16_MAX, "receive ring offsets are 16-bit");

/* ------------------------------------------------------------------------- */
/* The table                                                                 */
/* ------------------------------------------------------------------------- */

void sockets_lock(void) {
    async_context_acquire_lock_blocking(ipv4_context());
}

void sockets_unlock(void) {
    async_context_release_lock(ipv4_context());
}

void ipv4_sockets_init(void) {
    memset(sockets, 0, sizeof(sockets));
    sockets_platform_init();
}

socket_t *socket_at(unsigned index) {
    return &sockets[index];
}

int socket_descriptor(const socket_t *socket) {
    return (int) (socket - sockets);
}

socket_t *socket_from_descriptor(int descriptor) {
    if (descriptor < 0 || descriptor >= PICO_IPV4_SOCKETS || sockets[descriptor].kind == SOCKET_FREE) {
        errno = EBADF;
        return NULL;
    }

    return &sockets[descriptor];
}

socket_t *socket_take_free(socket_kind_t kind) {
    for (unsigned i = 0; i < PICO_IPV4_SOCKETS; i++) {
        if (sockets[i].kind == SOCKET_FREE) {
            memset(&sockets[i], 0, offsetof(socket_t, rx));
            sockets[i].kind = (uint8_t) kind;
            return &sockets[i];
        }
    }

    return NULL;
}

void socket_free(socket_t *socket) {
    socket->kind = SOCKET_FREE;
    times_closed[socket_descriptor(socket)]++;
    socket_signal(socket);
}

/* ------------------------------------------------------------------------- */
/* Waiting                                                                   */
/* ------------------------------------------------------------------------- */

static unsigned waiter_of(const socket_t *socket, socket_wait_side_t side) {
    return 2u * (unsigned) socket_descriptor(socket) + (unsigned) side;
}

/* A thread in poll() may be waiting on this socket among others */
void socket_signal(const socket_t *socket) {
    sockets_platform_signal(waiter_of(socket, SOCKET_WAIT_RECEIVE));
    sockets_platform_signal(waiter_of(socket, SOCKET_WAIT_SEND));

    for (unsigned thread = 0; thread < SOCKETS_THREADS; thread++) {
        sockets_platform_signal(SOCKETS_POLL_WAITER + thread);
    }
}

bool sockets_can_wait(void) {
    return sockets_platform_can_wait() && !ipv4_context_lock_is_nested();
}

bool sockets_wait_ms(unsigned waiter, uint32_t ms) {
    bool signalled;

    if (!sockets_can_wait()) {
        return false;
    }

    sockets_unlock();
    signalled = sockets_platform_wait(waiter, ms);
    sockets_lock();

    return signalled;
}

bool socket_wait_ms(const socket_t *socket, socket_wait_side_t side, uint32_t ms) {
    return sockets_wait_ms(waiter_of(socket, side), ms);
}

/* Counts the closes of this socket's descriptor: a caller that has waited
 * compares it with the count from before */
uint8_t socket_times_closed(const socket_t *socket) {
    return times_closed[socket_descriptor(socket)];
}

/* A signal may be left from an event already dealt with, so each wake is
 * only a reason to try again. Closed from elsewhere during the wait, the
 * descriptor is no longer this call's, even if it is in use again. */
ssize_t socket_attempt_until_done(socket_t *socket, socket_wait_side_t side, uint32_t timeout_ms, bool dont_wait,
                                  socket_attempt_t attempt, void *arguments) {
    uint32_t started_ms = ipv4_now_ms();
    uint8_t closed_before = times_closed[socket_descriptor(socket)];

    for (;;) {
        ssize_t result;
        uint32_t waited_ms;
        uint32_t wait_ms;

        if (times_closed[socket_descriptor(socket)] != closed_before) {
            errno = EBADF;
            return -1;
        }

        result = attempt(socket, arguments);
        waited_ms = ipv4_now_ms() - started_ms;
        wait_ms = timeout_ms == 0 ? SOCKETS_WAIT_FOREVER : timeout_ms - waited_ms;

        if (result != SOCKET_WOULD_BLOCK) {
            return result;
        }

        if (socket->nonblocking || dont_wait || (timeout_ms != 0 && waited_ms >= timeout_ms)
            || !socket_wait_ms(socket, side, wait_ms)) {
            errno = EAGAIN;
            return -1;
        }
    }
}

/* ------------------------------------------------------------------------- */
/* The receive ring                                                          */
/* ------------------------------------------------------------------------- */

uint16_t socket_rx_free(const socket_t *socket) {
    return (uint16_t) (PICO_IPV4_SOCKET_RECEIVE_BUFFER - socket->rx_len);
}

static uint16_t rx_index(const socket_t *socket, uint32_t offset) {
    return (uint16_t) ((socket->rx_head + offset) % PICO_IPV4_SOCKET_RECEIVE_BUFFER);
}

/* The bytes from index to the end of the buffer, len at most */
static uint16_t run_to_end(uint16_t index, uint16_t len) {
    uint16_t to_end = (uint16_t) (PICO_IPV4_SOCKET_RECEIVE_BUFFER - index);

    return len < to_end ? len : to_end;
}

void socket_rx_write(socket_t *socket, const void *data, uint16_t len) {
    uint16_t at = rx_index(socket, socket->rx_len);
    uint16_t first = run_to_end(at, len);

    memcpy(socket->rx + at, data, first);
    memcpy(socket->rx, (const uint8_t *) data + first, (size_t) (len - first));
    socket->rx_len = (uint16_t) (socket->rx_len + len);
}

void socket_rx_peek(const socket_t *socket, uint16_t offset, void *to, uint16_t len) {
    uint16_t at = rx_index(socket, offset);
    uint16_t first = run_to_end(at, len);

    if (to != NULL) {
        memcpy(to, socket->rx + at, first);
        memcpy((uint8_t *) to + first, socket->rx, (size_t) (len - first));
    }
}

void socket_rx_discard(socket_t *socket, uint16_t len) {
    socket->rx_head = rx_index(socket, len);
    socket->rx_len = (uint16_t) (socket->rx_len - len);
}

/* ------------------------------------------------------------------------- */
/* Addresses                                                                 */
/* ------------------------------------------------------------------------- */

bool socket_address_read(const struct ipv4_sockaddr *address, ipv4_socklen_t address_len, ipv4_address_t *host,
                         uint16_t *port) {
    struct ipv4_sockaddr_in in;

    if (address == NULL || address_len < sizeof(in)) {
        errno = EINVAL;
        return false;
    }

    memcpy(&in, address, sizeof(in));

    if (in.sin_family != IPV4_AF_INET) {
        errno = EAFNOSUPPORT;
        return false;
    }

    *host = ipv4_htonl(in.sin_addr.s_addr);
    *port = ipv4_htons(in.sin_port);
    return true;
}

void socket_address_write(struct ipv4_sockaddr *address, ipv4_socklen_t *address_len, ipv4_address_t host,
                          uint16_t port) {
    struct ipv4_sockaddr_in in = {
        .sin_family = IPV4_AF_INET,
        .sin_port = ipv4_htons(port),
        .sin_addr.s_addr = ipv4_htonl(host),
    };

    if (address == NULL || address_len == NULL) {
        return;
    }

    memcpy(address, &in, *address_len < sizeof(in) ? *address_len : sizeof(in));
    *address_len = sizeof(in);
}

/* ------------------------------------------------------------------------- */
/* Opening and closing                                                       */
/* ------------------------------------------------------------------------- */

static bool protocol_suits(int type, int protocol) {
    int natural = type == IPV4_SOCK_STREAM ? IPV4_IPPROTO_TCP : IPV4_IPPROTO_UDP;

    return protocol == 0 || protocol == natural;
}

int ipv4_socket(int domain, int type, int protocol) {
    socket_t *socket;

    if (domain != IPV4_AF_INET) {
        errno = EAFNOSUPPORT;
        return -1;
    }

    if ((type != IPV4_SOCK_STREAM && type != IPV4_SOCK_DGRAM) || !protocol_suits(type, protocol)) {
        errno = EPROTONOSUPPORT;
        return -1;
    }

    sockets_lock();
    socket = socket_take_free(type == IPV4_SOCK_STREAM ? SOCKET_STREAM : SOCKET_DATAGRAM);
    sockets_unlock();

    if (socket == NULL) {
        errno = EMFILE;
        return -1;
    }

    return socket_descriptor(socket);
}

int ipv4_socket_close(int descriptor) {
    socket_t *socket;

    sockets_lock();
    socket = socket_from_descriptor(descriptor);

    if (socket != NULL && socket->kind == SOCKET_STREAM) {
        stream_socket_close(socket);
    } else if (socket != NULL) {
        datagram_socket_close(socket);
    }

    sockets_unlock();
    return socket != NULL ? 0 : -1;
}

/* ------------------------------------------------------------------------- */
/* Calls that choose by type                                                 */
/* ------------------------------------------------------------------------- */

/* Any address is taken to mean every address: there is one interface */
int ipv4_socket_bind(int descriptor, const struct ipv4_sockaddr *address, ipv4_socklen_t address_len) {
    ipv4_address_t host;
    uint16_t port;
    socket_t *socket;
    int result = -1;

    sockets_lock();
    socket = socket_from_descriptor(descriptor);

    if (socket != NULL && socket_address_read(address, address_len, &host, &port)) {
        if (socket->local_port != 0) {
            errno = EINVAL;
        } else if (socket->kind == SOCKET_STREAM) {
            result = stream_socket_bind(socket, port);
        } else {
            result = datagram_socket_bind(socket, port);
        }
    }

    sockets_unlock();
    return result;
}

int ipv4_socket_connect(int descriptor, const struct ipv4_sockaddr *address, ipv4_socklen_t address_len) {
    ipv4_address_t host;
    uint16_t port;
    socket_t *socket;
    int result = -1;

    sockets_lock();
    socket = socket_from_descriptor(descriptor);

    if (socket != NULL && socket_address_read(address, address_len, &host, &port)) {
        if (socket->kind == SOCKET_STREAM) {
            result = stream_socket_connect(socket, host, port);
        } else {
            result = datagram_socket_connect(socket, host, port);
        }
    }

    sockets_unlock();
    return result;
}

ssize_t ipv4_socket_sendto(int descriptor, const void *data, size_t len, int flags, const struct ipv4_sockaddr *to,
                           ipv4_socklen_t to_len) {
    socket_t *socket;
    ssize_t result = -1;

    sockets_lock();
    socket = socket_from_descriptor(descriptor);

    if (socket != NULL && socket->kind == SOCKET_STREAM) {
        result = stream_socket_send(socket, data, len, flags);
    } else if (socket != NULL) {
        result = datagram_socket_send(socket, data, len, flags, to, to_len);
    }

    sockets_unlock();
    return result;
}

ssize_t ipv4_socket_send(int descriptor, const void *data, size_t len, int flags) {
    return ipv4_socket_sendto(descriptor, data, len, flags, NULL, 0);
}

ssize_t ipv4_socket_recvfrom(int descriptor, void *data, size_t len, int flags, struct ipv4_sockaddr *from,
                             ipv4_socklen_t *from_len) {
    socket_t *socket;
    ssize_t result = -1;

    sockets_lock();
    socket = socket_from_descriptor(descriptor);

    if (socket != NULL && socket->kind == SOCKET_STREAM) {
        result = stream_socket_receive(socket, data, len, flags);

        if (result >= 0) {
            socket_address_write(from, from_len, socket->peer_address, socket->peer_port);
        }
    } else if (socket != NULL) {
        result = datagram_socket_receive(socket, data, len, flags, from, from_len);
    }

    sockets_unlock();
    return result;
}

ssize_t ipv4_socket_recv(int descriptor, void *data, size_t len, int flags) {
    return ipv4_socket_recvfrom(descriptor, data, len, flags, NULL, NULL);
}

ssize_t ipv4_socket_read(int descriptor, void *data, size_t len) {
    return ipv4_socket_recv(descriptor, data, len, 0);
}

ssize_t ipv4_socket_write(int descriptor, const void *data, size_t len) {
    return ipv4_socket_send(descriptor, data, len, 0);
}

int ipv4_socket_shutdown(int descriptor, int how) {
    socket_t *socket;
    int result = -1;

    sockets_lock();
    socket = socket_from_descriptor(descriptor);

    if (socket != NULL && (how < IPV4_SHUT_RD || how > IPV4_SHUT_RDWR)) {
        errno = EINVAL;
    } else if (socket != NULL && socket->kind == SOCKET_STREAM) {
        result = stream_socket_shutdown(socket, how);
    } else if (socket != NULL) {
        socket->receive_shut = socket->receive_shut || how != IPV4_SHUT_WR;
        socket->send_shut = socket->send_shut || how != IPV4_SHUT_RD;
        socket_signal(socket);
        result = 0;
    }

    sockets_unlock();
    return result;
}

/* ------------------------------------------------------------------------- */
/* Names of the two ends                                                     */
/* ------------------------------------------------------------------------- */

int ipv4_socket_getsockname(int descriptor, struct ipv4_sockaddr *address, ipv4_socklen_t *address_len) {
    socket_t *socket;

    sockets_lock();
    socket = socket_from_descriptor(descriptor);

    if (socket != NULL) {
        socket_address_write(address, address_len, ipv4_address(), socket->local_port);
    }

    sockets_unlock();
    return socket != NULL ? 0 : -1;
}

static bool has_peer(const socket_t *socket) {
    return socket->kind == SOCKET_STREAM ? socket->state == STREAM_CONNECTED : socket->has_peer;
}

int ipv4_socket_getpeername(int descriptor, struct ipv4_sockaddr *address, ipv4_socklen_t *address_len) {
    socket_t *socket;
    int result = -1;

    sockets_lock();
    socket = socket_from_descriptor(descriptor);

    if (socket != NULL && !has_peer(socket)) {
        errno = ENOTCONN;
    } else if (socket != NULL) {
        socket_address_write(address, address_len, socket->peer_address, socket->peer_port);
        result = 0;
    }

    sockets_unlock();
    return result;
}

/* ------------------------------------------------------------------------- */
/* Options                                                                   */
/* ------------------------------------------------------------------------- */

#define TIMEOUT_MS_MAX                  0x7FFFFFFFu

static bool read_int(const void *value, ipv4_socklen_t value_len, int *to) {
    if (value == NULL || value_len < sizeof(int)) {
        return false;
    }

    memcpy(to, value, sizeof(int));
    return true;
}

/* Rounded up, so that a timeout shorter than a millisecond is not "none" */
static bool read_timeout(const void *value, ipv4_socklen_t value_len, uint32_t *ms) {
    struct timeval time;
    uint64_t total;

    if (value == NULL || value_len < sizeof(time)) {
        return false;
    }

    memcpy(&time, value, sizeof(time));

    if (time.tv_sec < 0 || time.tv_usec < 0 || time.tv_usec >= 1000000) {
        return false;
    }

    total = (uint64_t) time.tv_sec * 1000u + ((uint64_t) time.tv_usec + 999u) / 1000u;
    *ms = total > TIMEOUT_MS_MAX ? TIMEOUT_MS_MAX : (uint32_t) total;
    return true;
}

static bool set_socket_level_option(socket_t *socket, int option, const void *value, ipv4_socklen_t value_len) {
    int flag;

    switch (option) {
        case IPV4_SO_RCVTIMEO:
            return read_timeout(value, value_len, &socket->receive_timeout_ms);

        case IPV4_SO_SNDTIMEO:
            return read_timeout(value, value_len, &socket->send_timeout_ms);

        case IPV4_SO_REUSEADDR:
        case IPV4_SO_BROADCAST:
            return read_int(value, value_len, &flag);

        default:
            errno = ENOPROTOOPT;
            return false;
    }
}

static bool set_tcp_level_option(socket_t *socket, int option, const void *value, ipv4_socklen_t value_len) {
    int flag;

    if (socket->kind != SOCKET_STREAM || option != IPV4_TCP_NODELAY) {
        errno = ENOPROTOOPT;
        return false;
    }

    if (!read_int(value, value_len, &flag)) {
        return false;
    }

    stream_socket_set_no_delay(socket, flag != 0);
    return true;
}

int ipv4_socket_setsockopt(int descriptor, int level, int option, const void *value, ipv4_socklen_t value_len) {
    socket_t *socket;
    bool set = false;

    sockets_lock();
    socket = socket_from_descriptor(descriptor);

    if (socket != NULL) {
        errno = EINVAL;

        if (level == IPV4_SOL_SOCKET) {
            set = set_socket_level_option(socket, option, value, value_len);
        } else if (level == IPV4_IPPROTO_TCP) {
            set = set_tcp_level_option(socket, option, value, value_len);
        } else {
            errno = ENOPROTOOPT;
        }
    }

    sockets_unlock();
    return set ? 0 : -1;
}

/* Cut short to fit, and the length is then what was written: a caller that
 * reads value_len bytes back must not read past its own buffer */
static void write_option(void *value, ipv4_socklen_t *value_len, const void *from, size_t size) {
    if (*value_len > size) {
        *value_len = (ipv4_socklen_t) size;
    }

    memcpy(value, from, *value_len);
}

static void write_int(void *value, ipv4_socklen_t *value_len, int from) {
    write_option(value, value_len, &from, sizeof(from));
}

static void write_timeout(void *value, ipv4_socklen_t *value_len, uint32_t ms) {
    struct timeval time = { .tv_sec = (time_t) (ms / 1000u), .tv_usec = (long) (ms % 1000u) * 1000 };

    write_option(value, value_len, &time, sizeof(time));
}

static bool get_socket_level_option(socket_t *socket, int option, void *value, ipv4_socklen_t *value_len) {
    switch (option) {
        case IPV4_SO_RCVTIMEO:
            write_timeout(value, value_len, socket->receive_timeout_ms);
            return true;

        case IPV4_SO_SNDTIMEO:
            write_timeout(value, value_len, socket->send_timeout_ms);
            return true;

        case IPV4_SO_ERROR:
            write_int(value, value_len, socket->error);
            socket->error = 0;
            return true;

        case IPV4_SO_TYPE:
            write_int(value, value_len, socket->kind == SOCKET_STREAM ? IPV4_SOCK_STREAM : IPV4_SOCK_DGRAM);
            return true;

        case IPV4_SO_REUSEADDR:
        case IPV4_SO_BROADCAST:
            write_int(value, value_len, 1);
            return true;

        default:
            return false;
    }
}

int ipv4_socket_getsockopt(int descriptor, int level, int option, void *value, ipv4_socklen_t *value_len) {
    socket_t *socket;
    bool got = false;

    sockets_lock();
    socket = socket_from_descriptor(descriptor);

    if (socket != NULL && (value == NULL || value_len == NULL)) {
        errno = EINVAL;
    } else if (socket != NULL) {
        got = level == IPV4_SOL_SOCKET && get_socket_level_option(socket, option, value, value_len);

        if (!got) {
            errno = ENOPROTOOPT;
        }
    }

    sockets_unlock();
    return got ? 0 : -1;
}

/* ------------------------------------------------------------------------- */
/* Blocking or not                                                           */
/* ------------------------------------------------------------------------- */

int ipv4_socket_fcntl(int descriptor, int command, int value) {
    socket_t *socket;
    int result = -1;

    sockets_lock();
    socket = socket_from_descriptor(descriptor);

    if (socket != NULL && command == F_GETFL) {
        result = socket->nonblocking ? O_NONBLOCK : 0;
    } else if (socket != NULL && command == F_SETFL) {
        socket->nonblocking = (value & O_NONBLOCK) != 0;
        result = 0;
    } else if (socket != NULL) {
        errno = EINVAL;
    }

    sockets_unlock();
    return result;
}

int ipv4_socket_ioctl(int descriptor, unsigned long request, void *argument) {
    socket_t *socket;
    int flag;
    int result = -1;

    sockets_lock();
    socket = socket_from_descriptor(descriptor);

    if (socket != NULL && (request != IPV4_FIONBIO || argument == NULL)) {
        errno = EINVAL;
    } else if (socket != NULL) {
        memcpy(&flag, argument, sizeof(flag));
        socket->nonblocking = flag != 0;
        result = 0;
    }

    sockets_unlock();
    return result;
}
