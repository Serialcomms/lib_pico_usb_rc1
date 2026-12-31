/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

/** \file ipv4_sockets.h
 *  \defgroup pico_ipv4_sockets pico_ipv4_sockets
 *  \ingroup pico_ipv4
 *
 * \brief Berkeley sockets over the stack's TCP, UDP and resolver, for code being ported
 *
 * New code is smaller on the callback APIs.
 *
 * \code
 *   ipv4_tcp_init();                    // if stream sockets are used
 *   ipv4_sockets_init();
 *
 *   int s = ipv4_socket(IPV4_AF_INET, IPV4_SOCK_STREAM, 0);
 *   ipv4_socket_connect(s, (struct ipv4_sockaddr *) &address, sizeof(address));
 *   ipv4_socket_send(s, "hello", 5, 0);
 *   ipv4_socket_close(s);
 * \endcode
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
 *
 * Each ipv4_socket call returns -1 with errno set on failure, as its POSIX
 * namesake does: EBADF if the descriptor is not an open socket.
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

/*! \brief The size of an address or option value, in bytes
 *  \ingroup pico_ipv4_sockets
 */
typedef uint32_t ipv4_socklen_t;

/*! \brief An IPv4 address in network byte order
 *  \ingroup pico_ipv4_sockets
 */
struct ipv4_in_addr {
    uint32_t s_addr;                    /*!< Network byte order */
};

/*! \brief An address of any family: cast a struct ipv4_sockaddr_in to it
 *  \ingroup pico_ipv4_sockets
 */
struct ipv4_sockaddr {
    uint16_t sa_family;                 /*!< IPV4_AF_INET */
    char sa_data[14];
};

/*! \brief An IPv4 address and port, in network byte order
 *  \ingroup pico_ipv4_sockets
 */
struct ipv4_sockaddr_in {
    uint16_t sin_family;                /*!< IPV4_AF_INET */
    uint16_t sin_port;                  /*!< Network byte order */
    struct ipv4_in_addr sin_addr;
    char sin_zero[8];                   /*!< Padding to the size of struct ipv4_sockaddr */
};

#define IPV4_INADDR_ANY                 0x00000000u     /*!< 0.0.0.0: every address */
#define IPV4_INADDR_BROADCAST           0xFFFFFFFFu     /*!< 255.255.255.255 */
#define IPV4_INADDR_LOOPBACK            0x7F000001u     /*!< 127.0.0.1; host byte order, as INADDR_LOOPBACK is */

/*! \brief Convert 16 bits between host and network byte order
 *  \ingroup pico_ipv4_sockets
 *
 * The same function serves both directions.
 *
 * \param value Value in either order
 * \return value with its bytes swapped
 */
static inline uint16_t ipv4_htons(uint16_t value) {
    return __builtin_bswap16(value);
}

/*! \brief Convert 32 bits between host and network byte order
 *  \ingroup pico_ipv4_sockets
 *
 * The same function serves both directions.
 *
 * \param value Value in either order
 * \return value with its bytes swapped
 */
static inline uint32_t ipv4_htonl(uint32_t value) {
    return __builtin_bswap32(value);
}

/* ---- constants ---- */

#define IPV4_AF_UNSPEC                  0               /*!< Address family: any, in getaddrinfo() hints */
#define IPV4_AF_INET                    2               /*!< Address family: IPv4 */

#define IPV4_SOCK_STREAM                1               /*!< Socket type: TCP */
#define IPV4_SOCK_DGRAM                 2               /*!< Socket type: UDP */

#define IPV4_IPPROTO_IP                 0               /*!< Protocol: the socket type's own */
#define IPV4_IPPROTO_TCP                6               /*!< Protocol, and the option level of IPV4_TCP_NODELAY */
#define IPV4_IPPROTO_UDP                17              /*!< Protocol */

#define IPV4_SOL_SOCKET                 0xFFF           /*!< Option level of the IPV4_SO_ options */

/* Level IPV4_SOL_SOCKET */
#define IPV4_SO_REUSEADDR               0x0004          /*!< int; accepted, and always so */
#define IPV4_SO_BROADCAST               0x0020          /*!< int; accepted, and always so */
#define IPV4_SO_SNDTIMEO                0x1005          /*!< struct timeval; zero: no limit */
#define IPV4_SO_RCVTIMEO                0x1006          /*!< struct timeval; zero: no limit */
#define IPV4_SO_ERROR                   0x1007          /*!< int, read only; reading clears it */
#define IPV4_SO_TYPE                    0x1008          /*!< int, read only */

/* Level IPV4_IPPROTO_TCP */
#define IPV4_TCP_NODELAY                0x01            /*!< int */

#define IPV4_MSG_PEEK                   0x01            /*!< Receive flag: leave the data to be received again */
#define IPV4_MSG_DONTWAIT               0x08            /*!< Flag: do not wait, for this call alone */
#define IPV4_MSG_NOSIGNAL               0x4000          /*!< Send flag; accepted: there are no signals */

#define IPV4_SHUT_RD                    0               /*!< shutdown(): no more receiving */
#define IPV4_SHUT_WR                    1               /*!< shutdown(): no more sending */
#define IPV4_SHUT_RDWR                  2               /*!< shutdown(): neither */

#define IPV4_FIONBIO                    0x8004667Eu     /*!< ioctl() request; int: nonzero for non-blocking */

/* ---- sockets ---- */

/*! \brief Initialise the sockets layer
 *  \ingroup pico_ipv4_sockets
 *
 * Call once, after ipv4_init() and, for stream sockets, ipv4_tcp_init(). Every
 * socket is forgotten.
 */
void ipv4_sockets_init(void);

/*! \brief Open a socket
 *  \ingroup pico_ipv4_sockets
 *
 * \param domain IPV4_AF_INET
 * \param type IPV4_SOCK_STREAM or IPV4_SOCK_DGRAM
 * \param protocol 0, or the type's own: IPV4_IPPROTO_TCP or IPV4_IPPROTO_UDP
 * \return The descriptor, 0 to PICO_IPV4_SOCKETS - 1; -1 with errno EAFNOSUPPORT, EPROTONOSUPPORT, or EMFILE if
 *         every socket is in use
 */
int ipv4_socket(int domain, int type, int protocol);

/*! \brief Close a socket
 *  \ingroup pico_ipv4_sockets
 *
 * A call waiting on it in another thread fails with EBADF.
 *
 * \param socket The socket's descriptor
 * \return 0; -1 with errno EBADF
 */
int ipv4_socket_close(int socket);

/*! \brief Give a socket its local port
 *  \ingroup pico_ipv4_sockets
 *
 * The address part is not used: the socket is bound on every address. A datagram socket may be given port 0
 * for one of the stack's choosing. A stream socket needs a port, which listen() claims; connect() does not
 * use it.
 *
 * \param socket The socket's descriptor
 * \param address A struct ipv4_sockaddr_in
 * \param address_len Size of address in bytes
 * \return 0; -1 with errno EINVAL if the socket has a port already, address is too short or a stream socket's port
 *         is 0; EAFNOSUPPORT; EADDRINUSE
 */
int ipv4_socket_bind(int socket, const struct ipv4_sockaddr *address, ipv4_socklen_t address_len);

/*! \brief Accept connections to a bound stream socket
 *  \ingroup pico_ipv4_sockets
 *
 * A connection request over the backlog, or with no socket free, is ignored: the client sends it again and
 * connects once accept() has made room. Calling again on a listening socket changes the backlog.
 *
 * \param socket The socket's descriptor
 * \param backlog How many connections may wait for accept(), counting those still in their handshake; 1 to
 *                PICO_IPV4_SOCKETS - 1, and brought within that range. Set it to the number of clients that may
 *                connect at the same moment
 * \return 0; -1 with errno EOPNOTSUPP if not a stream socket, EINVAL if not bound or already connecting or connected,
 *         EADDRINUSE
 */
int ipv4_socket_listen(int socket, int backlog);

/*! \brief Take a waiting connection from a listening socket
 *  \ingroup pico_ipv4_sockets
 *
 * Waits for one, for at most the listening socket's IPV4_SO_RCVTIMEO, unless the socket is non-blocking.
 *
 * \param socket The listening socket's descriptor
 * \param address Receives the peer's address; may be NULL
 * \param address_len In: the size of address. Out: the size of the address, of which no more than the given size is
 *                    written. May be NULL
 * \return The new connection's descriptor; -1 with errno EAGAIN if none is waiting and the call cannot wait or timed
 *         out, EINVAL if not listening, EOPNOTSUPP if not a stream socket
 */
int ipv4_socket_accept(int socket, struct ipv4_sockaddr *address, ipv4_socklen_t *address_len);

/*! \brief Connect a stream socket, or name a datagram socket's peer
 *  \ingroup pico_ipv4_sockets
 *
 * Stream: waits for the connection, for at most IPV4_SO_SNDTIMEO. A non-blocking socket fails with EINPROGRESS
 * and connects in the background: poll for IPV4_POLLOUT, then read IPV4_SO_ERROR. The local port is one of
 * the stack's.
 *
 * Datagram: send() goes to the peer and datagrams are taken from it alone. What is already waiting from
 * others stays. Binds the socket to a port of the stack's if it has none.
 *
 * \param socket The socket's descriptor
 * \param address The peer, a struct ipv4_sockaddr_in
 * \param address_len Size of address in bytes
 * \return 0; -1 with errno EINVAL, EAFNOSUPPORT, EISCONN, EALREADY, EINPROGRESS, ENETUNREACH if the stack has no
 *         address, ENOBUFS if no connection is free, EAGAIN on timeout, ECONNABORTED or the error that ended the
 *         attempt
 */
int ipv4_socket_connect(int socket, const struct ipv4_sockaddr *address, ipv4_socklen_t address_len);

/*! \brief Send on a connected socket
 *  \ingroup pico_ipv4_sockets
 *
 * Stream: waits, for at most IPV4_SO_SNDTIMEO, until all of it is queued; if the call cannot wait or the
 * connection fails, returns what was queued, if anything was. Datagram: one datagram to the peer named by
 * connect().
 *
 * \param socket The socket's descriptor
 * \param data The bytes to send
 * \param len Number of bytes; a datagram takes at most IPV4_UDP_MAX_PAYLOAD
 * \param flags IPV4_MSG_DONTWAIT, IPV4_MSG_NOSIGNAL or 0
 * \return Bytes taken; -1 with errno EAGAIN, ENOTCONN, EPIPE after shutdown or the end of the connection, the error
 *         that ended the connection, or as ipv4_socket_sendto() gives for a datagram
 */
ssize_t ipv4_socket_send(int socket, const void *data, size_t len, int flags);

/*! \brief Receive from a socket
 *  \ingroup pico_ipv4_sockets
 *
 * Waits for data, for at most IPV4_SO_RCVTIMEO. Stream: what has arrived, up to len. Datagram: one datagram
 * for each call; what does not fit data is discarded.
 *
 * \param socket The socket's descriptor
 * \param data Receives the bytes
 * \param len Size of data in bytes
 * \param flags IPV4_MSG_PEEK, IPV4_MSG_DONTWAIT or 0
 * \return Bytes received; 0 at the end of the data (the peer closed, or receiving was shut down); -1 with errno EAGAIN
 *         if there is none and the call cannot wait or timed out, ENOTCONN, or the error that ended the connection
 */
ssize_t ipv4_socket_recv(int socket, void *data, size_t len, int flags);

/*! \brief Send a datagram to an address
 *  \ingroup pico_ipv4_sockets
 *
 * Binds the socket to a port of the stack's if it has none. The first datagram to a neighbour is lost to an
 * ARP request: a send that may wait is tried again until the neighbour answers, for up to half a second. On a
 * stream socket to and to_len are ignored: as ipv4_socket_send().
 *
 * \param socket The socket's descriptor
 * \param data The bytes to send
 * \param len Number of bytes; at most IPV4_UDP_MAX_PAYLOAD
 * \param flags IPV4_MSG_DONTWAIT, IPV4_MSG_NOSIGNAL or 0
 * \param to The destination, a struct ipv4_sockaddr_in; NULL for the peer named by connect()
 * \param to_len Size of to in bytes
 * \return len; -1 with errno EMSGSIZE, EDESTADDRREQ if to is NULL and there is no peer, EPIPE after shutdown, ENETDOWN
 *         if the link is down, ENETUNREACH if the stack has no address, EAGAIN if the stack did not take it and the
 *         call cannot wait, EHOSTUNREACH if it did not after the retries, EADDRINUSE if no port is free
 */
ssize_t ipv4_socket_sendto(int socket, const void *data, size_t len, int flags, const struct ipv4_sockaddr *to,
                           ipv4_socklen_t to_len);

/*! \brief Receive from a socket, and learn the sender
 *  \ingroup pico_ipv4_sockets
 *
 * As ipv4_socket_recv(). A stream socket reports its peer.
 *
 * \param socket The socket's descriptor
 * \param data Receives the bytes
 * \param len Size of data in bytes
 * \param flags IPV4_MSG_PEEK, IPV4_MSG_DONTWAIT or 0
 * \param from Receives the sender's address; may be NULL
 * \param from_len In: the size of from. Out: the size of the address, of which no more than the given size is written.
 *                 May be NULL
 * \return As ipv4_socket_recv()
 */
ssize_t ipv4_socket_recvfrom(int socket, void *data, size_t len, int flags, struct ipv4_sockaddr *from,
                             ipv4_socklen_t *from_len);

/*! \brief ipv4_socket_recv() with no flags
 *  \ingroup pico_ipv4_sockets
 *
 * \param socket The socket's descriptor
 * \param data Receives the bytes
 * \param len Size of data in bytes
 * \return As ipv4_socket_recv()
 */
ssize_t ipv4_socket_read(int socket, void *data, size_t len);

/*! \brief ipv4_socket_send() with no flags
 *  \ingroup pico_ipv4_sockets
 *
 * \param socket The socket's descriptor
 * \param data The bytes to send
 * \param len Number of bytes
 * \return As ipv4_socket_send()
 */
ssize_t ipv4_socket_write(int socket, const void *data, size_t len);

/*! \brief End receiving, sending or both, keeping the descriptor
 *  \ingroup pico_ipv4_sockets
 *
 * Ending receiving discards what has arrived; later receives return 0. Ending sending on a stream closes this
 * end's half of the connection; later sends fail with EPIPE. Calls waiting on the socket are woken.
 *
 * \param socket The socket's descriptor
 * \param how IPV4_SHUT_RD, IPV4_SHUT_WR or IPV4_SHUT_RDWR
 * \return 0; -1 with errno EINVAL if how is none of those, ENOTCONN if a stream socket was never connected
 */
int ipv4_socket_shutdown(int socket, int how);

/*! \brief Set an option
 *  \ingroup pico_ipv4_sockets
 *
 * \param socket The socket's descriptor
 * \param level IPV4_SOL_SOCKET or IPV4_IPPROTO_TCP
 * \param option IPV4_SO_REUSEADDR, IPV4_SO_BROADCAST, IPV4_SO_SNDTIMEO or IPV4_SO_RCVTIMEO; IPV4_TCP_NODELAY on a
 *               stream socket
 * \param value The value, of the type the option's description gives
 * \param value_len Size of value in bytes
 * \return 0; -1 with errno ENOPROTOOPT if the level or option is not known or cannot be set, EINVAL if value is NULL,
 *         too short or not a valid time
 */
int ipv4_socket_setsockopt(int socket, int level, int option, const void *value, ipv4_socklen_t value_len);

/*! \brief Read an option
 *  \ingroup pico_ipv4_sockets
 *
 * Level IPV4_SOL_SOCKET only: IPV4_TCP_NODELAY cannot be read.
 *
 * \param socket The socket's descriptor
 * \param level IPV4_SOL_SOCKET
 * \param option An IPV4_SO_ option
 * \param value Receives the value
 * \param value_len In: the size of value. Out: the bytes written, which is no more than was given
 * \return 0; -1 with errno ENOPROTOOPT if the level or option is not known, EINVAL if value or value_len is NULL
 */
int ipv4_socket_getsockopt(int socket, int level, int option, void *value, ipv4_socklen_t *value_len);

/*! \brief Get a socket's own address
 *  \ingroup pico_ipv4_sockets
 *
 * The stack's address and the socket's local port, which is 0 if it has none yet.
 *
 * \param socket The socket's descriptor
 * \param address Receives the address; may be NULL
 * \param address_len In: the size of address. Out: the size of the address, of which no more than the given size is
 *                    written. May be NULL
 * \return 0; -1 with errno EBADF
 */
int ipv4_socket_getsockname(int socket, struct ipv4_sockaddr *address, ipv4_socklen_t *address_len);

/*! \brief Get the address of a socket's peer
 *  \ingroup pico_ipv4_sockets
 *
 * \param socket The socket's descriptor
 * \param address Receives the address; may be NULL
 * \param address_len In: the size of address. Out: the size of the address, of which no more than the given size is
 *                    written. May be NULL
 * \return 0; -1 with errno ENOTCONN if a stream socket is not connected or a datagram socket has no peer
 */
int ipv4_socket_getpeername(int socket, struct ipv4_sockaddr *address, ipv4_socklen_t *address_len);

/* ---- waiting on several sockets ---- */

/*! \brief One socket for ipv4_poll() to watch, and what it found
 *  \ingroup pico_ipv4_sockets
 */
struct ipv4_pollfd {
    int fd;                             /*!< The socket's descriptor; negative: passed over */
    short events;                       /*!< Asked for: IPV4_POLLIN, IPV4_POLLOUT */
    short revents;                      /*!< Found: those, and the three that are always reported */
};

#define IPV4_POLLIN                     0x0001  /*!< Data, a connection to accept, or the end of the data */
#define IPV4_POLLPRI                    0x0002  /*!< Never: there is no out-of-band data */
#define IPV4_POLLOUT                    0x0004  /*!< A send would take something; a connect() has finished */
#define IPV4_POLLERR                    0x0008  /*!< Always reported. The connection failed: SO_ERROR says how */
#define IPV4_POLLHUP                    0x0010  /*!< Always reported. The connection is over, or was never made */
#define IPV4_POLLNVAL                   0x0020  /*!< Always reported. Not a socket */

/*! \brief Wait until one of several sockets has something to report
 *  \ingroup pico_ipv4_sockets
 *
 * From an async context worker or callback it does not wait: -1 with EAGAIN where it would have. A socket
 * closed by another thread during the wait reports IPV4_POLLNVAL.
 *
 * \param entries The sockets and the events asked of each; revents is set in every entry
 * \param count Number of entries
 * \param timeout_ms Longest wait; negative: no limit; 0: no wait
 * \return The number of entries with revents set; 0 if the time ran out; -1 with errno EAGAIN, or EFAULT if entries is
 *         NULL and count is not 0
 */
int ipv4_poll(struct ipv4_pollfd *entries, unsigned count, int timeout_ms);

/*! \brief Wait until one of the sockets in the sets is readable or writable
 *  \ingroup pico_ipv4_sockets
 *
 * With the C library's fd_set, FD_ZERO, FD_SET, FD_CLR and FD_ISSET.
 * Descriptors are 0 to PICO_IPV4_SOCKETS - 1. A socket whose connection has
 * failed is both readable and writable. Nothing is ever exceptional. The
 * timeout is not changed. Waits as ipv4_poll() does.
 *
 * \param descriptors One more than the highest descriptor in any set
 * \param readable In: sockets to watch for reading. Out: those that are readable. May be NULL
 * \param writable In: sockets to watch for writing. Out: those that are writable. May be NULL
 * \param exceptional Checked for sockets, then cleared. May be NULL
 * \param timeout Longest wait, rounded up to a millisecond; NULL: no limit; zero: no wait
 * \return The number of descriptors left in the sets, one in two sets counted twice; 0 if the time ran out; -1 with
 *         errno EBADF if a set names what is not a socket, EINVAL if descriptors is negative or more than FD_SETSIZE
 *         or timeout is not a valid time, EAGAIN as ipv4_poll()
 */
int ipv4_select(int descriptors, fd_set *readable, fd_set *writable, fd_set *exceptional, struct timeval *timeout);

/*! \brief Read or set a socket's non-blocking flag
 *  \ingroup pico_ipv4_sockets
 *
 * F_GETFL and F_SETFL, for O_NONBLOCK alone.
 *
 * \param socket The socket's descriptor
 * \param command F_GETFL or F_SETFL
 * \param value F_SETFL: the flags, of which O_NONBLOCK is used. F_GETFL: not used
 * \return F_GETFL: O_NONBLOCK or 0. F_SETFL: 0. -1 with errno EINVAL for any other command
 */
int ipv4_socket_fcntl(int socket, int command, int value);

/*! \brief Set a socket's non-blocking flag
 *  \ingroup pico_ipv4_sockets
 *
 * IPV4_FIONBIO alone.
 *
 * \param socket The socket's descriptor
 * \param request IPV4_FIONBIO
 * \param argument Points to an int: nonzero for non-blocking
 * \return 0; -1 with errno EINVAL for any other request or a NULL argument
 */
int ipv4_socket_ioctl(int socket, unsigned long request, void *argument);

/* ---- names and addresses ---- */

/*! \brief Hints to ipv4_getaddrinfo(), and its result
 *  \ingroup pico_ipv4_sockets
 */
struct ipv4_addrinfo {
    int ai_flags;                       /*!< Hints: IPV4_AI_ flags. Result: 0 */
    int ai_family;                      /*!< Hints: IPV4_AF_UNSPEC or IPV4_AF_INET. Result: IPV4_AF_INET */
    int ai_socktype;                    /*!< IPV4_SOCK_x. Hints: 0 for either, and the result is then stream */
    int ai_protocol;                    /*!< Result: IPV4_IPPROTO_TCP or IPV4_IPPROTO_UDP, by ai_socktype */
    ipv4_socklen_t ai_addrlen;          /*!< Result: size of ai_addr in bytes */
    struct ipv4_sockaddr *ai_addr;      /*!< Result: a struct ipv4_sockaddr_in */
    char *ai_canonname;                 /*!< Always NULL */
    struct ipv4_addrinfo *ai_next;      /*!< Always NULL: one result */
};

#define IPV4_AI_PASSIVE                 0x01    /*!< With no node: IPV4_INADDR_ANY, for a socket that will bind() */
#define IPV4_AI_NUMERICHOST             0x04    /*!< node is a dotted address: the resolver is not asked */

#define IPV4_EAI_AGAIN                  2       /*!< No answer, or the lookup cannot wait here */
#define IPV4_EAI_FAIL                   4       /*!< No server, or the server failed */
#define IPV4_EAI_SOCKTYPE               7       /*!< ai_socktype is neither stream nor datagram */
#define IPV4_EAI_MEMORY                 6       /*!< PICO_IPV4_SOCKET_ADDRINFOS results are out */
#define IPV4_EAI_NONAME                 8       /*!< No such name; not a dotted address; no node and no service */
#define IPV4_EAI_SERVICE                9       /*!< service is not a port number */
#define IPV4_EAI_FAMILY                 10      /*!< ai_family is neither IPV4_AF_UNSPEC nor IPV4_AF_INET */

/*! \brief Turn a host name or dotted address, and a port number, into a socket address
 *  \ingroup pico_ipv4_sockets
 *
 * A name is put to the resolver (ipv4_dns), which is waited for: up to seven seconds. One lookup at a time:
 * a second thread's fails with IPV4_EAI_AGAIN, as does one from an async context worker or callback.
 *
 * \param node A dotted address or a name. NULL: this host's address, or IPV4_INADDR_ANY with IPV4_AI_PASSIVE
 * \param service A port number in decimal, or NULL for port 0. Not NULL if node is
 * \param hints ai_flags, ai_family and ai_socktype are read; NULL for none
 * \param result Receives the one result; give it to ipv4_freeaddrinfo() when done
 * \return Zero, or an IPV4_EAI_ code
 */
int ipv4_getaddrinfo(const char *node, const char *service, const struct ipv4_addrinfo *hints,
                     struct ipv4_addrinfo **result);

/*! \brief Release a result of ipv4_getaddrinfo()
 *  \ingroup pico_ipv4_sockets
 *
 * \param result The result; anything else is ignored
 */
void ipv4_freeaddrinfo(struct ipv4_addrinfo *result);

/*! \brief What ipv4_gethostbyname() returns
 *  \ingroup pico_ipv4_sockets
 */
struct ipv4_hostent {
    char *h_name;                       /*!< The name asked for */
    char **h_aliases;                   /*!< Empty */
    int h_addrtype;                     /*!< IPV4_AF_INET */
    int h_length;                       /*!< Size of an address: 4 */
    char **h_addr_list;                 /*!< One struct ipv4_in_addr, then NULL */
};

/*! \brief Find the address of a host name or dotted address
 *  \ingroup pico_ipv4_sockets
 *
 * One static answer, overwritten by the next call from any thread. Waits for the resolver as
 * ipv4_getaddrinfo() does.
 *
 * \param name A dotted address or a name
 * \return The answer; NULL if the name has no address or the lookup failed
 */
struct ipv4_hostent *ipv4_gethostbyname(const char *name);

/*! \brief Read an address in dotted decimal
 *  \ingroup pico_ipv4_sockets
 *
 * \param text Four decimal parts, as "192.168.7.1"
 * \param address Receives the address, if valid; may be NULL
 * \return Nonzero if valid
 */
int ipv4_inet_aton(const char *text, struct ipv4_in_addr *address);

/*! \brief Write an address in dotted decimal
 *  \ingroup pico_ipv4_sockets
 *
 * \param address The address
 * \param text Receives the string; needs 16 bytes
 * \param size Size of text in bytes; a longer string is cut short
 * \return text
 */
char *ipv4_inet_ntoa_r(struct ipv4_in_addr address, char *text, size_t size);

#ifdef __cplusplus
}
#endif

#endif /* PICO_IPV4_SOCKETS_H */
