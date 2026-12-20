/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Pieces of the SSH server shared between its files.
 */

#ifndef SSHD_INTERNAL_H
#define SSHD_INTERNAL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "mbedtls/ctr_drbg.h"
#include "mbedtls/md.h"

/* ------------------------------------------------------------------------- */
/* sshd_crypto.c                                                             */
/* ------------------------------------------------------------------------- */

/* Seeds the DRBG on first use; false if the entropy source failed */
bool sshd_rng_ready(void);

/* mbedTLS's f_rng signature, on the server's DRBG */
int sshd_rng(void *context, unsigned char *out, size_t n);
void sshd_random(uint8_t *out, size_t n);

/* Reseed now, from a shallow point in the call stack, so that the DRBG's
 * own periodic reseed cannot fall inside the key exchange's elliptic-curve
 * work, the deepest path in the server (usb_ncm_sshd.h, STACK) */
void sshd_rng_reseed(void);

/* Reseed if enough requests have been served since the last one; from
 * usb_ncm_sshd_poll() only, never below a packet write */
void sshd_rng_reseed_if_due(void);

mbedtls_ctr_drbg_context *sshd_drbg(void);

void sshd_sha256(const uint8_t *d, size_t n, uint8_t out[32]);

/* HMAC-SHA-256 over seq (big-endian) then data, as RFC 4253 section 6.4.
 * Keyed once per direction when keys are installed. */
bool sshd_mac_key(mbedtls_md_context_t *md, const uint8_t key[32]);
void sshd_mac_compute(mbedtls_md_context_t *md, uint32_t seq, const uint8_t *data, size_t n, uint8_t out[32]);

/* ------------------------------------------------------------------------- */
/* sshd_hostkey.c                                                            */
/* ------------------------------------------------------------------------- */

/* Public key blob: string "ecdsa-sha2-nistp256", string "nistp256",
 * string point (65 bytes, uncompressed) */
#define SSHD_HOSTKEY_BLOB_SIZE  104

/* Signature blob: string "ecdsa-sha2-nistp256", string (mpint r, mpint s) */
#define SSHD_HOSTKEY_SIG_MAX    (4 + 19 + 4 + 2 * (4 + 33))

/* Load the stored key, or create and store one. False on failure. */
bool sshd_hostkey_init(void);

const uint8_t *sshd_hostkey_blob(void);

/* Sign the exchange hash H (32 bytes) into sig; returns its length, 0 on
 * failure */
size_t sshd_hostkey_sign(const uint8_t h[32], uint8_t sig[SSHD_HOSTKEY_SIG_MAX]);

/* ------------------------------------------------------------------------- */
/* Key storage: sshd_storage_flash.c on the device                           */
/* ------------------------------------------------------------------------- */

/* The stored record, SSHD_STORAGE_SIZE bytes; all 0xFF when erased */
#define SSHD_STORAGE_SIZE       256

const uint8_t *sshd_storage_read(void);

/* Replace the record. Must not run with the USB interrupt live (it would
 * stall on flash for the length of a sector erase). */
bool sshd_storage_write(const uint8_t record[SSHD_STORAGE_SIZE]);

/* ------------------------------------------------------------------------- */
/* usb_ncm_sshd.c                                                            */
/* ------------------------------------------------------------------------- */

/* True on the core that called usb_ncm_sshd_init(), outside interrupts:
 * the thread that runs usb_ncm_sshd_poll() */
bool sshd_on_poll_context(void);

/* usb_ncm_sshd_poll() limited to console data in an open session: no
 * accept, key exchange or login, so none of their stack depth */
void sshd_poll_console(void);

#endif /* SSHD_INTERNAL_H */
