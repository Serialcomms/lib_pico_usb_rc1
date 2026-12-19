/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * mbedTLS configuration for pico_usb_ncm_ssh: only what the SSH client uses.
 * The SDK's pico_mbedtls_config.h includes "mbedtls_config.h" by name, and
 * this directory is first on the target's include path.
 *
 * An application that also uses mbedTLS for something else (TLS, say) with
 * its own mbedtls_config.h must enable everything below in it, and put its
 * own directory first.
 */

#ifndef PICO_USB_NCM_SSH_MBEDTLS_CONFIG_H
#define PICO_USB_NCM_SSH_MBEDTLS_CONFIG_H

/* Entropy: the SDK's mbedtls_hardware_poll() (pico_mbedtls.c), on pico_rand */
#define MBEDTLS_ENTROPY_C
#define MBEDTLS_NO_PLATFORM_ENTROPY
#define MBEDTLS_ENTROPY_HARDWARE_ALT
#define MBEDTLS_CTR_DRBG_C
/* A seed is at most 32 bytes of entropy, a 16-byte nonce and the
 * personalisation string. 128 rather than the default 384 takes about
 * 380 bytes off the deepest stack path (a reseed inside key exchange). */
#define MBEDTLS_CTR_DRBG_MAX_SEED_INPUT 128
/* One source, the hardware poll: the default 20 slots cost 360 bytes */
#define MBEDTLS_ENTROPY_MAX_SOURCES 2

/* aes128-ctr. Tables in flash rather than built in RAM at first use.
 * 128-bit keys only: each AES context is 96 bytes smaller, and the random
 * generator runs on AES-128 too. CTR mode only encrypts: no decrypt code. */
#define MBEDTLS_AES_C
#define MBEDTLS_CIPHER_MODE_CTR
#define MBEDTLS_AES_ROM_TABLES
#define MBEDTLS_AES_ONLY_128_BIT_KEY_LENGTH
#define MBEDTLS_CTR_DRBG_USE_128_BIT_KEY
#define MBEDTLS_BLOCK_CIPHER_NO_DECRYPT

/* hmac-sha2-256, the exchange hash, key derivation and the entropy pool */
#define MBEDTLS_SHA256_C
#define MBEDTLS_MD_C

/* curve25519-sha256 key exchange, ecdsa-sha2-nistp256 host key. HAVE_ASM:
 * the bignum inner loops in Arm assembly, as in mbedTLS's default config. */
#define MBEDTLS_HAVE_ASM
#define MBEDTLS_BIGNUM_C
#define MBEDTLS_ECP_C
#define MBEDTLS_ECP_DP_CURVE25519_ENABLED
#define MBEDTLS_ECP_DP_SECP256R1_ENABLED
#define MBEDTLS_ECP_NIST_OPTIM
#define MBEDTLS_ECDH_C
#define MBEDTLS_ECDSA_C
#define MBEDTLS_ASN1_PARSE_C
#define MBEDTLS_ASN1_WRITE_C

#endif /* PICO_USB_NCM_SSH_MBEDTLS_CONFIG_H */
