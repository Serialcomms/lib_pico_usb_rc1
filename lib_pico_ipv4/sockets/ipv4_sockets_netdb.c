/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Names to addresses: dotted decimal here, anything else by the resolver,
 * whose answer is waited for. One lookup at a time.
 */

#include <stdio.h>
#include <string.h>

#include "ipv4_dns.h"

#include "ipv4_sockets_internal.h"

/* ------------------------------------------------------------------------- */
/* Dotted decimal                                                            */
/* ------------------------------------------------------------------------- */

/* One number of 0 to 255, moving *text past it. False if there is none. */
static bool read_octet(const char **text, uint32_t *octet) {
    const char *at = *text;
    uint32_t value = 0;

    while (*at >= '0' && *at <= '9' && value <= 255u) {
        value = value * 10u + (uint32_t) (*at - '0');
        at++;
    }

    if (at == *text || value > 255u) {
        return false;
    }

    *text = at;
    *octet = value;
    return true;
}

/* Four numbers and three dots, nothing else: the older forms inet_aton()
 * also takes ("127.1", hexadecimal) are not addresses here */
static bool read_dotted(const char *text, ipv4_address_t *address) {
    ipv4_address_t value = 0;

    for (int i = 0; i < 4; i++) {
        uint32_t octet;

        if ((i > 0 && *text++ != '.') || !read_octet(&text, &octet)) {
            return false;
        }

        value = (value << 8) | octet;
    }

    *address = value;
    return *text == '\0';
}

int ipv4_inet_aton(const char *text, struct ipv4_in_addr *address) {
    ipv4_address_t value;

    if (text == NULL || !read_dotted(text, &value)) {
        return 0;
    }

    if (address != NULL) {
        address->s_addr = ipv4_htonl(value);
    }

    return 1;
}

char *ipv4_inet_ntoa_r(struct ipv4_in_addr address, char *text, size_t size) {
    ipv4_address_t value = ipv4_htonl(address.s_addr);

    snprintf(text, size, "%u.%u.%u.%u", (unsigned) (value >> 24), (unsigned) ((value >> 16) & 0xFF),
             (unsigned) ((value >> 8) & 0xFF), (unsigned) (value & 0xFF));
    return text;
}

/* ------------------------------------------------------------------------- */
/* The resolver, waited for                                                  */
/* ------------------------------------------------------------------------- */

static struct {
    bool busy;
    bool answered;
    uintptr_t asked;                    /* counts the questions: an answer names its own */
    ipv4_dns_result_t result;
    ipv4_address_t address;
} lookup;

/* Longer than the resolver takes to give up. It answers by then unless
 * ipv4_init() replaced the stack, which forgets the question. */
#define LOOKUP_WAIT_LIMIT_MS            20000u

/* In the async context. An answer to a question no longer waited for is
 * dropped. */
static void on_resolved(ipv4_dns_result_t result, ipv4_address_t address, void *context) {
    if ((uintptr_t) context != lookup.asked) {
        return;
    }

    lookup.result = result;
    lookup.address = address;
    lookup.answered = true;
    sockets_platform_signal(SOCKETS_LOOKUP_WAITER);
}

/* Lock held. False if no answer came. */
static bool wait_for_answer(void) {
    bool signalled = true;

    while (!lookup.answered && signalled) {
        sockets_unlock();
        signalled = sockets_platform_wait(SOCKETS_LOOKUP_WAITER, LOOKUP_WAIT_LIMIT_MS);
        sockets_lock();
    }

    return lookup.answered;
}

static int lookup_error(ipv4_dns_result_t result) {
    switch (result) {
        case IPV4_DNS_FOUND:
            return 0;
        case IPV4_DNS_NO_SUCH_NAME:
            return IPV4_EAI_NONAME;
        case IPV4_DNS_TIMED_OUT:
            return IPV4_EAI_AGAIN;
        default:
            return IPV4_EAI_FAIL;
    }
}

/* Lock held. Zero, or an IPV4_EAI_ code. */
static int resolve_name(const char *name, ipv4_address_t *address) {
    bool answered;

    if (lookup.busy || !sockets_can_wait()) {
        return IPV4_EAI_AGAIN;
    }

    lookup.answered = false;
    lookup.asked++;

    if (!ipv4_dns_resolve(name, on_resolved, (void *) lookup.asked)) {
        return IPV4_EAI_FAIL;
    }

    lookup.busy = true;
    answered = wait_for_answer();
    lookup.busy = false;

    if (!answered) {
        lookup.asked++;                 /* a late answer is to no question */
        return IPV4_EAI_AGAIN;
    }

    *address = lookup.address;
    return lookup_error(lookup.result);
}

static int address_of(const char *node, bool numeric_only, ipv4_address_t *address) {
    int error;

    if (read_dotted(node, address)) {
        return 0;
    }

    if (numeric_only) {
        return IPV4_EAI_NONAME;
    }

    sockets_lock();
    error = resolve_name(node, address);
    sockets_unlock();

    return error;
}

/* ------------------------------------------------------------------------- */
/* getaddrinfo                                                               */
/* ------------------------------------------------------------------------- */

typedef struct {
    bool in_use;
    struct ipv4_addrinfo info;
    struct ipv4_sockaddr_in address;
} addrinfo_slot_t;

static addrinfo_slot_t addrinfo_slots[PICO_IPV4_SOCKET_ADDRINFOS];

static addrinfo_slot_t *take_addrinfo_slot(void) {
    addrinfo_slot_t *taken = NULL;

    sockets_lock();

    for (unsigned i = 0; i < PICO_IPV4_SOCKET_ADDRINFOS && taken == NULL; i++) {
        if (!addrinfo_slots[i].in_use) {
            taken = &addrinfo_slots[i];
            memset(taken, 0, sizeof(*taken));
            taken->in_use = true;
        }
    }

    sockets_unlock();
    return taken;
}

void ipv4_freeaddrinfo(struct ipv4_addrinfo *result) {
    sockets_lock();

    for (unsigned i = 0; i < PICO_IPV4_SOCKET_ADDRINFOS; i++) {
        if (result == &addrinfo_slots[i].info) {
            addrinfo_slots[i].in_use = false;
        }
    }

    sockets_unlock();
}

static bool read_port(const char *service, uint16_t *port) {
    uint32_t value = 0;

    if (service == NULL) {
        *port = 0;
        return true;
    }

    if (*service == '\0') {
        return false;
    }

    for (; *service != '\0'; service++) {
        if (*service < '0' || *service > '9' || value > UINT16_MAX) {
            return false;
        }

        value = value * 10u + (uint32_t) (*service - '0');
    }

    *port = (uint16_t) value;
    return value <= UINT16_MAX;
}

static bool socktype_is_known(const struct ipv4_addrinfo *hints) {
    return hints == NULL || hints->ai_socktype == 0 || hints->ai_socktype == IPV4_SOCK_STREAM
           || hints->ai_socktype == IPV4_SOCK_DGRAM;
}

static void fill_addrinfo(addrinfo_slot_t *slot, const struct ipv4_addrinfo *hints, ipv4_address_t address,
                          uint16_t port) {
    int socktype = hints != NULL && hints->ai_socktype != 0 ? hints->ai_socktype : IPV4_SOCK_STREAM;

    slot->address.sin_family = IPV4_AF_INET;
    slot->address.sin_port = ipv4_htons(port);
    slot->address.sin_addr.s_addr = ipv4_htonl(address);

    slot->info.ai_family = IPV4_AF_INET;
    slot->info.ai_socktype = socktype;
    slot->info.ai_protocol = socktype == IPV4_SOCK_STREAM ? IPV4_IPPROTO_TCP : IPV4_IPPROTO_UDP;
    slot->info.ai_addrlen = sizeof(slot->address);
    slot->info.ai_addr = (struct ipv4_sockaddr *) &slot->address;
}

/* No node: every address for a socket that will bind(), this host
 * otherwise - which has no loopback, so its own address */
static ipv4_address_t address_without_node(int flags) {
    return (flags & IPV4_AI_PASSIVE) != 0 ? IPV4_INADDR_ANY : ipv4_address();
}

int ipv4_getaddrinfo(const char *node, const char *service, const struct ipv4_addrinfo *hints,
                     struct ipv4_addrinfo **result) {
    int flags = hints != NULL ? hints->ai_flags : 0;
    ipv4_address_t address;
    uint16_t port;
    addrinfo_slot_t *slot;
    int error = 0;

    if (hints != NULL && hints->ai_family != IPV4_AF_UNSPEC && hints->ai_family != IPV4_AF_INET) {
        return IPV4_EAI_FAMILY;
    }

    if (!socktype_is_known(hints)) {
        return IPV4_EAI_SOCKTYPE;
    }

    if (result == NULL || (node == NULL && service == NULL)) {
        return IPV4_EAI_NONAME;
    }

    if (!read_port(service, &port)) {
        return IPV4_EAI_SERVICE;
    }

    /* Before the lookup, which may take seconds to find there is nowhere
     * to put its answer */
    slot = take_addrinfo_slot();

    if (slot == NULL) {
        return IPV4_EAI_MEMORY;
    }

    if (node == NULL) {
        address = address_without_node(flags);
    } else {
        error = address_of(node, (flags & IPV4_AI_NUMERICHOST) != 0, &address);
    }

    if (error != 0) {
        ipv4_freeaddrinfo(&slot->info);
        return error;
    }

    fill_addrinfo(slot, hints, address, port);
    *result = &slot->info;
    return 0;
}

/* ------------------------------------------------------------------------- */
/* gethostbyname                                                             */
/* ------------------------------------------------------------------------- */

struct ipv4_hostent *ipv4_gethostbyname(const char *name) {
    static char host_name[PICO_IPV4_DNS_NAME_BYTES];
    static struct ipv4_in_addr host_address;
    static char *no_aliases[] = { NULL };
    static char *addresses[] = { (char *) &host_address, NULL };
    static struct ipv4_hostent host = {
        .h_name = host_name,
        .h_aliases = no_aliases,
        .h_addrtype = IPV4_AF_INET,
        .h_length = sizeof(host_address),
        .h_addr_list = addresses,
    };
    ipv4_address_t address;

    if (name == NULL || address_of(name, false, &address) != 0) {
        return NULL;
    }

    snprintf(host_name, sizeof(host_name), "%s", name);
    host_address.s_addr = ipv4_htonl(address);
    return &host;
}
