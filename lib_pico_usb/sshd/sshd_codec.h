/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * SSH wire encodings (RFC 4251 section 5) for the server: bounds-checked
 * writers and readers that latch an error instead of overrunning, name-list
 * matching, and base64 for the fingerprint. No TCP, no mbedTLS.
 */

#ifndef SSHD_CODEC_H
#define SSHD_CODEC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint8_t *p;
    size_t cap;
    size_t len;
    bool ok;                    /* false once anything did not fit */
} sshd_wbuf_t;

typedef struct {
    const uint8_t *p;
    size_t len;
    size_t pos;
    bool ok;                    /* false once anything was missing */
} sshd_rbuf_t;

void sshd_w_init(sshd_wbuf_t *w, uint8_t *p, size_t cap);
void sshd_w_bytes(sshd_wbuf_t *w, const void *d, size_t n);
void sshd_w_u8(sshd_wbuf_t *w, uint8_t v);
void sshd_w_u32(sshd_wbuf_t *w, uint32_t v);
void sshd_w_str(sshd_wbuf_t *w, const void *d, size_t n);
void sshd_w_cstr(sshd_wbuf_t *w, const char *s);

/* Unsigned big-endian magnitude as an mpint: leading zeros dropped, and a
 * zero byte added where the top bit would read as a sign */
void sshd_w_mpint(sshd_wbuf_t *w, const uint8_t *d, size_t n);

void sshd_r_init(sshd_rbuf_t *r, const uint8_t *p, size_t len);
uint8_t sshd_r_u8(sshd_rbuf_t *r);
uint32_t sshd_r_u32(sshd_rbuf_t *r);
const uint8_t *sshd_r_str(sshd_rbuf_t *r, size_t *n);
void sshd_r_skip(sshd_rbuf_t *r, size_t n);

/* A string field equals text */
bool sshd_str_is(const uint8_t *s, size_t n, const char *text);

void sshd_put_u32(uint8_t *p, uint32_t v);
uint32_t sshd_get_u32(const uint8_t *p);

/* A comma-separated name-list contains name */
bool sshd_list_has(const uint8_t *list, size_t n, const char *name);

/* The first name of a name-list is name */
bool sshd_list_first_is(const uint8_t *list, size_t n, const char *name);

/* Base64 without padding, as OpenSSH prints fingerprints. out needs
 * 4 * ceil(n / 3) + 1 bytes; returns the length written, excluding the NUL. */
size_t sshd_base64_unpadded(const uint8_t *in, size_t n, char *out);

/* Constant-time equality */
bool sshd_equal_ct(const uint8_t *a, const uint8_t *b, size_t n);

#endif /* SSHD_CODEC_H */
