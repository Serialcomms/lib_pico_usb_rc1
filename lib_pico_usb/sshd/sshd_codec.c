/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * SSH wire encodings for the server. See sshd_codec.h.
 */

#include "sshd_codec.h"

#include <string.h>

/* ------------------------------------------------------------------------- */
/* Writing                                                                   */
/* ------------------------------------------------------------------------- */

void sshd_w_init(sshd_wbuf_t *w, uint8_t *p, size_t cap) {
    w->p = p;
    w->cap = cap;
    w->len = 0;
    w->ok = true;
}

void sshd_w_bytes(sshd_wbuf_t *w, const void *d, size_t n) {
    if (!w->ok || n > w->cap - w->len) {
        w->ok = false;
        return;
    }

    memcpy(w->p + w->len, d, n);
    w->len += n;
}

void sshd_w_u8(sshd_wbuf_t *w, uint8_t v) {
    sshd_w_bytes(w, &v, 1);
}

void sshd_w_u32(sshd_wbuf_t *w, uint32_t v) {
    uint8_t b[4];

    sshd_put_u32(b, v);
    sshd_w_bytes(w, b, sizeof b);
}

void sshd_w_str(sshd_wbuf_t *w, const void *d, size_t n) {
    sshd_w_u32(w, (uint32_t) n);
    sshd_w_bytes(w, d, n);
}

void sshd_w_cstr(sshd_wbuf_t *w, const char *s) {
    sshd_w_str(w, s, strlen(s));
}

void sshd_w_mpint(sshd_wbuf_t *w, const uint8_t *d, size_t n) {
    while (n > 0 && *d == 0) {
        d++;
        n--;
    }

    if (n > 0 && (d[0] & 0x80u)) {
        sshd_w_u32(w, (uint32_t) n + 1);
        sshd_w_u8(w, 0);
    } else {
        sshd_w_u32(w, (uint32_t) n);
    }

    sshd_w_bytes(w, d, n);
}

/* ------------------------------------------------------------------------- */
/* Reading                                                                   */
/* ------------------------------------------------------------------------- */

void sshd_r_init(sshd_rbuf_t *r, const uint8_t *p, size_t len) {
    r->p = p;
    r->len = len;
    r->pos = 0;
    r->ok = true;
}

uint8_t sshd_r_u8(sshd_rbuf_t *r) {
    if (!r->ok || r->len - r->pos < 1) {
        r->ok = false;
        return 0;
    }

    return r->p[r->pos++];
}

uint32_t sshd_r_u32(sshd_rbuf_t *r) {
    uint32_t v;

    if (!r->ok || r->len - r->pos < 4) {
        r->ok = false;
        return 0;
    }

    v = sshd_get_u32(r->p + r->pos);
    r->pos += 4;
    return v;
}

const uint8_t *sshd_r_str(sshd_rbuf_t *r, size_t *n) {
    uint32_t len = sshd_r_u32(r);
    const uint8_t *d;

    if (!r->ok || len > r->len - r->pos) {
        r->ok = false;
        *n = 0;
        return NULL;
    }

    d = r->p + r->pos;
    r->pos += len;
    *n = len;
    return d;
}

void sshd_r_skip(sshd_rbuf_t *r, size_t n) {
    if (!r->ok || n > r->len - r->pos) {
        r->ok = false;
        return;
    }

    r->pos += n;
}

bool sshd_str_is(const uint8_t *s, size_t n, const char *text) {
    size_t text_len = strlen(text);

    return s != NULL && n == text_len && memcmp(s, text, n) == 0;
}

void sshd_put_u32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t) (v >> 24);
    p[1] = (uint8_t) (v >> 16);
    p[2] = (uint8_t) (v >> 8);
    p[3] = (uint8_t) v;
}

uint32_t sshd_get_u32(const uint8_t *p) {
    return ((uint32_t) p[0] << 24) | ((uint32_t) p[1] << 16) | ((uint32_t) p[2] << 8) | p[3];
}

/* ------------------------------------------------------------------------- */
/* Name-lists                                                                */
/* ------------------------------------------------------------------------- */

bool sshd_list_has(const uint8_t *list, size_t n, const char *name) {
    size_t start = 0;

    for (size_t i = 0; i <= n; i++) {
        if (i == n || list[i] == ',') {
            if (sshd_str_is(list + start, i - start, name)) {
                return true;
            }
            start = i + 1;
        }
    }

    return false;
}

bool sshd_list_first_is(const uint8_t *list, size_t n, const char *name) {
    size_t end = 0;

    while (end < n && list[end] != ',') {
        end++;
    }

    return sshd_str_is(list, end, name);
}

/* ------------------------------------------------------------------------- */
/* Misc                                                                      */
/* ------------------------------------------------------------------------- */

size_t sshd_base64_unpadded(const uint8_t *in, size_t n, char *out) {
    static const char alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    size_t o = 0;

    for (size_t i = 0; i < n; i += 3) {
        uint32_t v = (uint32_t) in[i] << 16;
        size_t chars = 2;

        if (i + 1 < n) {
            v |= (uint32_t) in[i + 1] << 8;
            chars++;
        }
        if (i + 2 < n) {
            v |= in[i + 2];
            chars++;
        }

        for (size_t c = 0; c < chars; c++) {
            out[o++] = alphabet[(v >> (18 - 6 * c)) & 0x3F];
        }
    }

    out[o] = '\0';
    return o;
}

bool sshd_equal_ct(const uint8_t *a, const uint8_t *b, size_t n) {
    uint8_t diff = 0;

    for (size_t i = 0; i < n; i++) {
        diff |= (uint8_t) (a[i] ^ b[i]);
    }

    return diff == 0;
}
