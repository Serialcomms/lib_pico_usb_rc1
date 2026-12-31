/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 */

/** \file ipv4_sockets_posix.h
 *  \defgroup pico_ipv4_sockets_posix pico_ipv4_sockets_posix
 *  \ingroup pico_ipv4
 *
 * \brief The usual names for ipv4_sockets.h, as macros
 *
 * Reached through
 * <sys/socket.h>, <netinet/in.h>, <netinet/tcp.h>, <arpa/inet.h>, <netdb.h>
 * and <poll.h> by linking pico_ipv4_sockets_posix. <sys/select.h> is the C
 * library's; its select() becomes this stack's once one of those is
 * included too.
 *
 * close(), read(), write(), fcntl() and ioctl() become the socket calls
 * too, unless PICO_IPV4_SOCKETS_POSIX_IO_NAMES is 0: then use closesocket(),
 * recv(), send() and ioctlsocket(). A source file that also uses these on
 * files needs it to be 0.
 *
 * The calls are function-like macros, so a structure member with one of
 * these names (a "send" or "close" function pointer, say) is renamed where
 * it is called. Such code uses the ipv4_socket_ names directly.
 */

#ifndef PICO_IPV4_SOCKETS_POSIX_H
#define PICO_IPV4_SOCKETS_POSIX_H

#include <fcntl.h>                      /* before its fcntl() is renamed */
#include <sys/select.h>                 /* before its select() is renamed */
#include <unistd.h>                     /* before its close(), read() and write() are renamed */

#include "ipv4_sockets.h"

#ifndef PICO_IPV4_SOCKETS_POSIX_IO_NAMES
#define PICO_IPV4_SOCKETS_POSIX_IO_NAMES 1
#endif

/* ---- types ---- */

typedef ipv4_socklen_t socklen_t;
typedef uint16_t sa_family_t;
typedef uint16_t in_port_t;
typedef uint32_t in_addr_t;

typedef unsigned int nfds_t;

#define pollfd                          ipv4_pollfd
#define in_addr                         ipv4_in_addr
#define sockaddr                        ipv4_sockaddr
#define sockaddr_in                     ipv4_sockaddr_in
#define addrinfo                        ipv4_addrinfo
#define hostent                         ipv4_hostent
#define h_addr                          h_addr_list[0]

/* Room for any address this stack has, and aligned for it: code casts a
 * pointer to one of these to struct sockaddr_in */
struct sockaddr_storage {
    sa_family_t ss_family;
    uint16_t ss_pad;
    uint32_t ss_data[3];
};

_Static_assert(sizeof(struct sockaddr_storage) >= sizeof(struct ipv4_sockaddr_in)
               && _Alignof(struct sockaddr_storage) >= _Alignof(struct ipv4_sockaddr_in),
               "sockaddr_storage must hold a sockaddr_in");

/* ---- constants ---- */

#define AF_UNSPEC                       IPV4_AF_UNSPEC
#define AF_INET                         IPV4_AF_INET
#define PF_INET                         IPV4_AF_INET
#define SOCK_STREAM                     IPV4_SOCK_STREAM
#define SOCK_DGRAM                      IPV4_SOCK_DGRAM
#define IPPROTO_IP                      IPV4_IPPROTO_IP
#define IPPROTO_TCP                     IPV4_IPPROTO_TCP
#define IPPROTO_UDP                     IPV4_IPPROTO_UDP
#define SOL_SOCKET                      IPV4_SOL_SOCKET
#define SO_REUSEADDR                    IPV4_SO_REUSEADDR
#define SO_BROADCAST                    IPV4_SO_BROADCAST
#define SO_SNDTIMEO                     IPV4_SO_SNDTIMEO
#define SO_RCVTIMEO                     IPV4_SO_RCVTIMEO
#define SO_ERROR                        IPV4_SO_ERROR
#define SO_TYPE                         IPV4_SO_TYPE
#define TCP_NODELAY                     IPV4_TCP_NODELAY
#define MSG_PEEK                        IPV4_MSG_PEEK
#define MSG_DONTWAIT                    IPV4_MSG_DONTWAIT
#define MSG_NOSIGNAL                    IPV4_MSG_NOSIGNAL
#define SOMAXCONN                       PICO_IPV4_SOCKETS
#define POLLIN                          IPV4_POLLIN
#define POLLRDNORM                      IPV4_POLLIN
#define POLLPRI                         IPV4_POLLPRI
#define POLLOUT                         IPV4_POLLOUT
#define POLLWRNORM                      IPV4_POLLOUT
#define POLLERR                         IPV4_POLLERR
#define POLLHUP                         IPV4_POLLHUP
#define POLLNVAL                        IPV4_POLLNVAL
#define SHUT_RD                         IPV4_SHUT_RD
#define SHUT_WR                         IPV4_SHUT_WR
#define SHUT_RDWR                       IPV4_SHUT_RDWR
#define FIONBIO                         IPV4_FIONBIO
#define INADDR_ANY                      IPV4_INADDR_ANY
#define INADDR_BROADCAST                IPV4_INADDR_BROADCAST
#define INADDR_LOOPBACK                 IPV4_INADDR_LOOPBACK
#define INADDR_NONE                     0xFFFFFFFFu
#define INET_ADDRSTRLEN                 16
#define AI_PASSIVE                      IPV4_AI_PASSIVE
#define AI_NUMERICHOST                  IPV4_AI_NUMERICHOST
#define EAI_AGAIN                       IPV4_EAI_AGAIN
#define EAI_FAIL                        IPV4_EAI_FAIL
#define EAI_MEMORY                      IPV4_EAI_MEMORY
#define EAI_SOCKTYPE                    IPV4_EAI_SOCKTYPE
#define EAI_NONAME                      IPV4_EAI_NONAME
#define EAI_SERVICE                     IPV4_EAI_SERVICE
#define EAI_FAMILY                      IPV4_EAI_FAMILY

/* ---- calls ---- */

#define socket(domain, type, protocol)  ipv4_socket(domain, type, protocol)
#define closesocket(s)                  ipv4_socket_close(s)
#define bind(s, address, len)           ipv4_socket_bind(s, address, len)
#define listen(s, backlog)              ipv4_socket_listen(s, backlog)
#define accept(s, address, len)         ipv4_socket_accept(s, address, len)
#define connect(s, address, len)        ipv4_socket_connect(s, address, len)
#define send(s, data, len, flags)       ipv4_socket_send(s, data, len, flags)
#define recv(s, data, len, flags)       ipv4_socket_recv(s, data, len, flags)
#define sendto(s, data, len, flags, to, to_len) ipv4_socket_sendto(s, data, len, flags, to, to_len)
#define recvfrom(s, data, len, flags, from, from_len) ipv4_socket_recvfrom(s, data, len, flags, from, from_len)
#define shutdown(s, how)                ipv4_socket_shutdown(s, how)
#define setsockopt(s, level, option, value, len) ipv4_socket_setsockopt(s, level, option, value, len)
#define getsockopt(s, level, option, value, len) ipv4_socket_getsockopt(s, level, option, value, len)
#define getsockname(s, address, len)    ipv4_socket_getsockname(s, address, len)
#define getpeername(s, address, len)    ipv4_socket_getpeername(s, address, len)
#define ioctlsocket(s, request, argument) ipv4_socket_ioctl(s, request, argument)

/* fd_set, FD_SET and the rest are the C library's own, from <sys/select.h> */
#define select(n, readable, writable, exceptional, timeout) ipv4_select(n, readable, writable, exceptional, timeout)
#define poll(entries, count, timeout)   ipv4_poll(entries, count, timeout)

#define getaddrinfo(node, service, hints, result) ipv4_getaddrinfo(node, service, hints, result)
#define freeaddrinfo(result)            ipv4_freeaddrinfo(result)
#define gethostbyname(name)             ipv4_gethostbyname(name)

#if PICO_IPV4_SOCKETS_POSIX_IO_NAMES
#define close(s)                        ipv4_socket_close(s)
#define read(s, data, len)              ipv4_socket_read(s, data, len)
#define write(s, data, len)             ipv4_socket_write(s, data, len)
/* fcntl(s, F_GETFL) has no third argument */
#define fcntl(s, ...)                   IPV4_POSIX_FCNTL(s, __VA_ARGS__, 0, )
#define IPV4_POSIX_FCNTL(s, command, value, ...) ipv4_socket_fcntl(s, command, value)
#define ioctl(s, request, argument)     ipv4_socket_ioctl(s, request, argument)
#endif

/* ---- byte order and text ---- */

/* The builtins, not the functions: constant for a constant, so usable in
 * the initialiser of a static address */
#define htons(value)                    ((uint16_t) __builtin_bswap16((uint16_t) (value)))
#define ntohs(value)                    ((uint16_t) __builtin_bswap16((uint16_t) (value)))
#define htonl(value)                    ((uint32_t) __builtin_bswap32((uint32_t) (value)))
#define ntohl(value)                    ((uint32_t) __builtin_bswap32((uint32_t) (value)))

#define inet_aton(text, address)        ipv4_inet_aton(text, address)

/* INADDR_NONE if text is not an address, as for 255.255.255.255 */
static inline in_addr_t ipv4_posix_inet_addr(const char *text) {
    struct ipv4_in_addr address;

    return ipv4_inet_aton(text, &address) ? address.s_addr : INADDR_NONE;
}

/* One static answer, overwritten by the next call from any thread */
static inline char *ipv4_posix_inet_ntoa(struct ipv4_in_addr address) {
    static char text[INET_ADDRSTRLEN];

    return ipv4_inet_ntoa_r(address, text, sizeof(text));
}

static inline int ipv4_posix_inet_pton(int family, const char *text, void *address) {
    if (family != IPV4_AF_INET) {
        errno = EAFNOSUPPORT;
        return -1;
    }

    return ipv4_inet_aton(text, (struct ipv4_in_addr *) address);
}

static inline const char *ipv4_posix_inet_ntop(int family, const void *address, char *text, socklen_t size) {
    if (family != IPV4_AF_INET) {
        errno = EAFNOSUPPORT;
        return NULL;
    }

    if (size < INET_ADDRSTRLEN) {
        errno = ENOSPC;
        return NULL;
    }

    return ipv4_inet_ntoa_r(*(const struct ipv4_in_addr *) address, text, size);
}

#define inet_addr(text)                 ipv4_posix_inet_addr(text)
#define inet_ntoa(address)              ipv4_posix_inet_ntoa(address)
#define inet_pton(family, text, address) ipv4_posix_inet_pton(family, text, address)
#define inet_ntop(family, address, text, size) ipv4_posix_inet_ntop(family, address, text, size)

#endif /* PICO_IPV4_SOCKETS_POSIX_H */
