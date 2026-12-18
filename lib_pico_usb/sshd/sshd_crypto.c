/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Random numbers, SHA-256 and the packet MAC for the SSH server, on mbedTLS.
 * Entropy comes from mbedtls_hardware_poll(), which the SDK implements on
 * pico_rand (the TRNG on RP2350).
 */

#include "sshd_internal.h"

#include "mbedtls/entropy.h"
#include "mbedtls/sha256.h"

#include "sshd_codec.h"

static mbedtls_entropy_context entropy;
static mbedtls_ctr_drbg_context drbg;
static bool drbg_seeded;

bool sshd_rng_ready(void) {
    static const char personal[] = "pico_usb_ncm_sshd";

    if (drbg_seeded) {
        return true;
    }

    mbedtls_entropy_init(&entropy);
    mbedtls_ctr_drbg_init(&drbg);
    drbg_seeded = mbedtls_ctr_drbg_seed(&drbg, mbedtls_entropy_func, &entropy,
                                        (const unsigned char *) personal, sizeof personal - 1) == 0;

    if (!drbg_seeded) {
        mbedtls_ctr_drbg_free(&drbg);
        mbedtls_entropy_free(&entropy);
    }

    return drbg_seeded;
}

int sshd_rng(void *context, unsigned char *out, size_t n) {
    return mbedtls_ctr_drbg_random(context, out, n);
}

void sshd_random(uint8_t *out, size_t n) {
    mbedtls_ctr_drbg_random(&drbg, out, n);
}

void sshd_rng_reseed(void) {
    (void) mbedtls_ctr_drbg_reseed(&drbg, NULL, 0);
}

mbedtls_ctr_drbg_context *sshd_drbg(void) {
    return &drbg;
}

void sshd_sha256(const uint8_t *d, size_t n, uint8_t out[32]) {
    mbedtls_sha256(d, n, out, 0);
}

/* The context keeps the key's inner and outer pads, so each packet costs
 * a reset rather than a fresh setup and allocation */
bool sshd_mac_key(mbedtls_md_context_t *md, const uint8_t key[32]) {
    mbedtls_md_free(md);
    mbedtls_md_init(md);

    return mbedtls_md_setup(md, mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), 1) == 0
        && mbedtls_md_hmac_starts(md, key, 32) == 0;
}

void sshd_mac_compute(mbedtls_md_context_t *md, uint32_t seq, const uint8_t *data, size_t n, uint8_t out[32]) {
    uint8_t seq_be[4];

    sshd_put_u32(seq_be, seq);
    mbedtls_md_hmac_reset(md);
    mbedtls_md_hmac_update(md, seq_be, sizeof seq_be);
    mbedtls_md_hmac_update(md, data, n);
    mbedtls_md_hmac_finish(md, out);
}
