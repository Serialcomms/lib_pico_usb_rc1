/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Berkeley sockets over the stack's TCP, UDP and resolver, for code being
 * ported. New code is smaller on the callback APIs.
 *
 *   ipv4_tcp_init();                    // if stream sockets are used
 *   ipv4_sockets_init();
 *
 *   int s = ipv4_socket(IPV4_AF_INET, IPV4_SOCK_STREAM, 0);
 *   ipv4_socket_connect(s, (struct ipv4_sockaddr *) &address, sizeof(address));
 *   ipv4_socket_send(s, "hello", 5, 0);
 *   ipv4_socket_close(s);
 *
 * Names here carry a prefix so that they cannot collide with a C
 * library's. Link pico_ipv4_sockets_posix and include <sys/socket.h>,
 * <netinet/in.h>, <arpa/inet.h> and <netdb.h> for the usual ones.
 *
 * CALLED FROM THREAD CODE. A call that has to wait sleeps until the stack,
 * in its async context, has something for it: so these are for main() and
 * for code on the other core, not for callbacks. From an async context
 * worker or callback a call does not wait: it fails with EAGAIN where it
 * would have. (On a context other than ipv4_default_context() that is only
 * detected in the context's interrupt.) Not for other interrupt handlers.
 *
 * A call waiting on a socket that another thread closes fails with EBADF.
 *
 * Two threads may use different sockets freely, and one may receive on a
 * socket while another sends on it. Anything else on one socket from two
 * threads is not supported, but for closing it.
 * errno is the C library's and is not per core.
 *
 * Differences from POSIX: IPv4 only; no out-of-band
 * data; a datagram socket is bound to a port on every address;
 * a port given to bind() is not used by connect() on a stream socket,
 * which takes one of the stack's.
 */

#ifndef PICO_IPV4_SOCKETS_H
#define PICO_IPV4_SOCKETS_H

#include <errno.h>
#include <fcntl.h>                      /* F_GETFL, F_SETFL, O_NONBLOCK */
#include <stddef.h>
#include <sys/select.h>                 /* fd_set and its macros: the C library's are used */
#include <sys/time.h>                   /* struct timeval */
#include <sys/types.h>                  /* ssize_t */

#include "ipv4.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ---- addresses, in network byte order ---- */

typedef uint32_t ipv4_socklen_t;

struct ipv4_in_addr {
    uint32_t s_addr;
};

struct ipv4_sockaddr {
    uint16_t sa_family;
    char sa_data[14];
};

struct ipv4_sockaddr_in {
    uint16_t sin_family;                /* IPV4_AF_INET */
    uint16_t sin_port;
    struct ipv4_in_addr sin_addr;
    char sin_zero[8];
};

#define IPV4_INADDR_ANY                 0x00000000u
#define IPV4_INADDR_BROADCAST           0xFFFFFFFFu
#define IPV4_INADDR_LOOPBACK            0x7F000001u     /* host byte order, as INADDR_LOOPBACK is */

static inline uint16_t ipv4_htons(uint16_t value) {
    return __builtin_bswap16(value);
}

static inline uint32_t ipv4_htonl(uint32_t value) {
    return __builtin_bswap32(value);
}

/* ---- constants ---- */

#define IPV4_AF_UNSPEC                  0
#define IPV4_AF_INET                    2

#define IPV4_SOCK_STREAM                1
#define IPV4_SOCK_DGRAM                 2

#define IPV4_IPPROTO_IP                 0
#define IPV4_IPPROTO_TCP                6
#define IPV4_IPPROTO_UDP                17

#define IPV4_SOL_SOCKET                 0xFFF

/* Level IPV4_SOL_SOCKET */
#define IPV4_SO_REUSEADDR               0x0004          /* int; accepted, and always so */
#define IPV4_SO_BROADCAST               0x0020          /* int; accepted, and always so */
#define IPV4_SO_SNDTIMEO                0x1005          /* struct timeval; zero: no limit */
#define IPV4_SO_RCVTIMEO                0x1006          /* struct timeval; zero: no limit */
#define IPV4_SO_ERROR                   0x1007          /* int, read only; reading clears it */
#define IPV4_SO_TYPE                    0x1008          /* int, read only */

/* Level IPV4_IPPROTO_TCP */
#define IPV4_TCP_NODELAY                0x01            /* int */

#define IPV4_MSG_PEEK                   0x01
#define IPV4_MSG_DONTWAIT               0x08
#define IPV4_MSG_NOSIGNAL               0x4000          /* accepted: there are no signals */

#define IPV4_SHUT_RD                    0
#define IPV4_SHUT_WR                    1
#define IPV4_SHUT_RDWR                  2

#define IPV4_FIONBIO                    0x8004667Eu     /* int: nonzero for non-blocking */

/* ---- sockets ---- */

/* Once, after ipv4_init() and, for stream sockets, ipv4_tcp_init(). Every
 * socket is forgotten. */
void ipv4_sockets_init(void);

/* Each returns -1 with errno set on failure, as its POSIX namesake does */

int ipv4_socket(int domain, int type, int protocol);
int ipv4_socket_close(int socket);

int ipv4_socket_bind(int socket, const struct ipv4_sockaddr *address, ipv4_socklen_t address_len);

/* backlog: how many connections may wait for accept(), counting those still
 * in their handshake; 1 to PICO_IPV4_SOCKETS - 1. A connection request over
 * it, or with no socket free, is ignored: the client sends it again and
 * connects once accept() has made room. Set it to the number of clients
 * that may connect at the same moment. */
int ipv4_socket_listen(int socket, int backlog);
int ipv4_socket_accept(int socket, struct ipv4_sockaddr *address, ipv4_socklen_t *address_len);
int ipv4_socket_connect(int socket, const struct ipv4_sockaddr *address, ipv4_socklen_t address_len);

ssize_t ipv4_socket_send(int socket, const void *data, size_t len, int flags);
ssize_t ipv4_socket_recv(int socket, void *data, size_t len, int flags);
ssize_t ipv4_socket_sendto(int socket, const void *data, size_t len, int flags, const struct ipv4_sockaddr *to,
                           ipv4_socklen_t to_len);
ssize_t ipv4_socket_recvfrom(int socket, void *data, size_t len, int flags, struct ipv4_sockaddr *from,
                             ipv4_socklen_t *from_len);

/* recv() and send() with no flags */
ssize_t ipv4_socket_read(int socket, void *data, size_t len);
ssize_t ipv4_socket_write(int socket, const void *data, size_t len);

int ipv4_socket_shutdown(int socket, int how);

int ipv4_socket_setsockopt(int socket, int level, int option, const void *value, ipv4_socklen_t value_len);
int ipv4_socket_getsockopt(int socket, int level, int option, void *value, ipv4_socklen_t *value_len);

int ipv4_socket_getsockname(int socket, struct ipv4_sockaddr *address, ipv4_socklen_t *address_len);
int ipv4_socket_getpeername(int socket, struct ipv4_sockaddr *address, ipv4_socklen_t *address_len);

/* ---- waiting on several sockets ---- */

struct ipv4_pollfd {
    int fd;                             /* negative: passed over */
    short events;                       /* IPV4_POLLIN, IPV4_POLLOUT */
    short revents;                      /* those, and the three that are always reported */
};

#define IPV4_POLLIN                     0x0001  /* data, a connection to accept, or the end of the data */
#define IPV4_POLLPRI                    0x0002  /* never: there is no out-of-band data */
#define IPV4_POLLOUT                    0x0004  /* a send would take something; a connect() has finished */
#define IPV4_POLLERR                    0x0008  /* the connection failed: SO_ERROR says how */
#define IPV4_POLLHUP                    0x0010  /* the connection is over, or was never made */
#define IPV4_POLLNVAL                   0x0020  /* not a socket */

/* Waits until one of count sockets has something to report, or timeout_ms
 * pass (negative: no limit; 0: no wait). The number of entries with revents
 * set; 0 if the time ran out. From an async context worker or callback it
 * does not wait: -1 with EAGAIN where it would have. A socket closed by
 * another thread during the wait reports IPV4_POLLNVAL. */
int ipv4_poll(struct ipv4_pollfd *entries, unsigned count, int timeout_ms);

/* With the C library's fd_set, FD_ZERO, FD_SET, FD_CLR and FD_ISSET.
 * Descriptors are 0 to PICO_IPV4_SOCKETS - 1. A socket whose connection has
 * failed is both readable and writable. Nothing is ever exceptional. The
 * timeout is not changed. -1 with EBADF if a set names what is not a
 * socket, EINVAL if descriptors is more than FD_SETSIZE. */
int ipv4_select(int descriptors, fd_set *readable, fd_set *writable, fd_set *exceptional, struct timeval *timeout);

/* F_GETFL and F_SETFL, for O_NONBLOCK alone */
int ipv4_socket_fcntl(int socket, int command, int value);

/* IPV4_FIONBIO alone */
int ipv4_socket_ioctl(int socket, unsigned long request, void *argument);

/* ---- names and addresses ---- */

struct ipv4_addrinfo {
    int ai_flags;
    int ai_family;
    int ai_socktype;
    int ai_protocol;
    ipv4_socklen_t ai_addrlen;
    struct ipv4_sockaddr *ai_addr;
    char *ai_canonname;                 /* always NULL */
    struct ipv4_addrinfo *ai_next;      /* always NULL: one result */
};

#define IPV4_AI_PASSIVE                 0x01
#define IPV4_AI_NUMERICHOST             0x04

#define IPV4_EAI_AGAIN                  2       /* no answer, or the lookup cannot wait here */
#define IPV4_EAI_FAIL                   4       /* no server, or the server failed */
#define IPV4_EAI_SOCKTYPE               7       /* ai_socktype is neither stream nor datagram */
#define IPV4_EAI_MEMORY                 6       /* PICO_IPV4_SOCKET_ADDRINFOS results are out */
#define IPV4_EAI_NONAME                 8
#define IPV4_EAI_SERVICE                9       /* service is not a port number */
#define IPV4_EAI_FAMILY                 10

/* node is a dotted address, or a name for the resolver (ipv4_dns), which
 * is waited for: up to seven seconds. service is a port number in decimal,
 * or NULL. Zero, or an IPV4_EAI_ code. */
int ipv4_getaddrinfo(const char *node, const char *service, const struct ipv4_addrinfo *hints,
                     struct ipv4_addrinfo **result);
void ipv4_freeaddrinfo(struct ipv4_addrinfo *result);

struct ipv4_hostent {
    char *h_name;
    char **h_aliases;                   /* empty */
    int h_addrtype;
    int h_length;
    char **h_addr_list;                 /* one struct ipv4_in_addr */
};

/* One static answer, overwritten by the next call from any thread. NULL if
 * the name has no address. */
struct ipv4_hostent *ipv4_gethostbyname(const char *name);

/* Dotted decimal to an address and back. inet_aton: nonzero if valid.
 * inet_ntoa_r: text needs 16 bytes. */
int ipv4_inet_aton(const char *text, struct ipv4_in_addr *address);
char *ipv4_inet_ntoa_r(struct ipv4_in_addr address, char *text, size_t size);

#ifdef __cplusplus
}
#endif

#endif /* PICO_IPV4_SOCKETS_H */
