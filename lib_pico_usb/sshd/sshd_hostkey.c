/*
 * Copyright (c) 2026 Serialcomms (GitHub).
 *
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * The server's ECDSA P-256 host key: loaded from its storage record, or
 * created and stored on first use, then used to sign each exchange hash.
 *
 * Record (SSHD_STORAGE_SIZE bytes):
 *
 *   0    "PICOSSH1"
 *   8    private scalar d, 32 bytes big-endian
 *   40   public point Q, 65 bytes uncompressed
 *   105  zeros
 *   224  SHA-256 of bytes 0-223
 *
 * The check catches an erased, foreign or half-written sector; the key's
 * own checks (d in range, Q on the curve) catch the rest. Q is stored
 * rather than recomputed so that start-up costs no scalar multiplication.
 */

#include "sshd_internal.h"
#include "sshd_codec.h"

#include "mbedtls/ecdsa.h"
#include "mbedtls/ecp.h"

#include <string.h>

#define RECORD_MAGIC            "PICOSSH1"
#define RECORD_MAGIC_LEN        8
#define RECORD_D_OFFSET         8
#define RECORD_Q_OFFSET         40
#define RECORD_CHECK_OFFSET     (SSHD_STORAGE_SIZE - 32)

#define KEY_D_LEN               32
#define KEY_Q_LEN               65

#define HOSTKEY_ALGORITHM       "ecdsa-sha2-nistp256"
#define HOSTKEY_CURVE           "nistp256"

static uint8_t private_d[KEY_D_LEN];
static uint8_t blob[SSHD_HOSTKEY_BLOB_SIZE];

/* ------------------------------------------------------------------------- */
/* Record                                                                    */
/* ------------------------------------------------------------------------- */

static bool record_intact(const uint8_t *record) {
    uint8_t check[32];

    if (memcmp(record, RECORD_MAGIC, RECORD_MAGIC_LEN) != 0) {
        return false;
    }

    sshd_sha256(record, RECORD_CHECK_OFFSET, check);
    return memcmp(check, record + RECORD_CHECK_OFFSET, sizeof check) == 0;
}

static void record_build(uint8_t *record, const uint8_t *d, const uint8_t *q) {
    memset(record, 0, SSHD_STORAGE_SIZE);
    memcpy(record, RECORD_MAGIC, RECORD_MAGIC_LEN);
    memcpy(record + RECORD_D_OFFSET, d, KEY_D_LEN);
    memcpy(record + RECORD_Q_OFFSET, q, KEY_Q_LEN);
    sshd_sha256(record, RECORD_CHECK_OFFSET, record + RECORD_CHECK_OFFSET);
}

/* ------------------------------------------------------------------------- */
/* Key                                                                       */
/* ------------------------------------------------------------------------- */

/* d in [1, n-1] and Q a point on the curve */
static bool key_valid(const uint8_t *d, const uint8_t *q) {
    mbedtls_ecp_group grp;
    mbedtls_ecp_point point;
    mbedtls_mpi scalar;
    bool valid;

    mbedtls_ecp_group_init(&grp);
    mbedtls_ecp_point_init(&point);
    mbedtls_mpi_init(&scalar);

    valid = mbedtls_ecp_group_load(&grp, MBEDTLS_ECP_DP_SECP256R1) == 0
         && mbedtls_mpi_read_binary(&scalar, d, KEY_D_LEN) == 0
         && mbedtls_ecp_check_privkey(&grp, &scalar) == 0
         && mbedtls_ecp_point_read_binary(&grp, &point, q, KEY_Q_LEN) == 0
         && mbedtls_ecp_check_pubkey(&grp, &point) == 0;

    mbedtls_mpi_free(&scalar);
    mbedtls_ecp_point_free(&point);
    mbedtls_ecp_group_free(&grp);
    return valid;
}

static bool key_generate(uint8_t *d, uint8_t *q) {
    mbedtls_ecp_group grp;
    mbedtls_ecp_point point;
    mbedtls_mpi scalar;
    size_t q_len = 0;
    bool made;

    mbedtls_ecp_group_init(&grp);
    mbedtls_ecp_point_init(&point);
    mbedtls_mpi_init(&scalar);

    made = mbedtls_ecp_group_load(&grp, MBEDTLS_ECP_DP_SECP256R1) == 0
        && mbedtls_ecp_gen_keypair(&grp, &scalar, &point, sshd_rng, sshd_drbg()) == 0
        && mbedtls_mpi_write_binary(&scalar, d, KEY_D_LEN) == 0
        && mbedtls_ecp_point_write_binary(&grp, &point, MBEDTLS_ECP_PF_UNCOMPRESSED, &q_len, q,
                                          KEY_Q_LEN) == 0
        && q_len == KEY_Q_LEN;

    mbedtls_mpi_free(&scalar);
    mbedtls_ecp_point_free(&point);
    mbedtls_ecp_group_free(&grp);
    return made;
}

static void blob_build(const uint8_t *q) {
    sshd_wbuf_t w;

    sshd_w_init(&w, blob, sizeof blob);
    sshd_w_cstr(&w, HOSTKEY_ALGORITHM);
    sshd_w_cstr(&w, HOSTKEY_CURVE);
    sshd_w_str(&w, q, KEY_Q_LEN);
}

/* ------------------------------------------------------------------------- */
/* Load or create                                                            */
/* ------------------------------------------------------------------------- */

static bool load_stored(void) {
    const uint8_t *record = sshd_storage_read();

    if (record == NULL || !record_intact(record)) {
        return false;
    }

    if (!key_valid(record + RECORD_D_OFFSET, record + RECORD_Q_OFFSET)) {
        return false;
    }

    memcpy(private_d, record + RECORD_D_OFFSET, KEY_D_LEN);
    blob_build(record + RECORD_Q_OFFSET);
    return true;
}

static bool create_and_store(void) {
    static uint8_t record[SSHD_STORAGE_SIZE];
    uint8_t d[KEY_D_LEN];
    uint8_t q[KEY_Q_LEN];
    bool stored;

    if (!key_generate(d, q)) {
        return false;
    }

    record_build(record, d, q);
    stored = sshd_storage_write(record);
    memset(record, 0, sizeof record);
    memset(d, 0, sizeof d);

    /* Read back through the same path as every later start */
    return stored && load_stored();
}

bool sshd_hostkey_init(void) {
    if (!sshd_rng_ready()) {
        return false;
    }

    return load_stored() || create_and_store();
}

const uint8_t *sshd_hostkey_blob(void) {
    return blob;
}

/* ------------------------------------------------------------------------- */
/* Signing                                                                   */
/* ------------------------------------------------------------------------- */

static void signature_build(uint8_t *sig, size_t *sig_len, const mbedtls_mpi *r, const mbedtls_mpi *s) {
    uint8_t r_bytes[32];
    uint8_t s_bytes[32];
    uint8_t inner[2 * (4 + 33)];
    sshd_wbuf_t w;

    mbedtls_mpi_write_binary(r, r_bytes, sizeof r_bytes);
    mbedtls_mpi_write_binary(s, s_bytes, sizeof s_bytes);

    sshd_w_init(&w, inner, sizeof inner);
    sshd_w_mpint(&w, r_bytes, sizeof r_bytes);
    sshd_w_mpint(&w, s_bytes, sizeof s_bytes);
    size_t inner_len = w.len;

    sshd_w_init(&w, sig, SSHD_HOSTKEY_SIG_MAX);
    sshd_w_cstr(&w, HOSTKEY_ALGORITHM);
    sshd_w_str(&w, inner, inner_len);
    *sig_len = w.ok ? w.len : 0;
}

/* RFC 5656 section 3.1.2: ECDSA over SHA-256 of the data signed, here H */
size_t sshd_hostkey_sign(const uint8_t h[32], uint8_t sig[SSHD_HOSTKEY_SIG_MAX]) {
    mbedtls_ecp_group grp;
    mbedtls_mpi d, r, s;
    uint8_t digest[32];
    size_t sig_len = 0;

    sshd_sha256(h, 32, digest);

    mbedtls_ecp_group_init(&grp);
    mbedtls_mpi_init(&d);
    mbedtls_mpi_init(&r);
    mbedtls_mpi_init(&s);

    if (mbedtls_ecp_group_load(&grp, MBEDTLS_ECP_DP_SECP256R1) == 0
        && mbedtls_mpi_read_binary(&d, private_d, sizeof private_d) == 0
        && mbedtls_ecdsa_sign(&grp, &r, &s, &d, digest, sizeof digest, sshd_rng, sshd_drbg()) == 0) {
        signature_build(sig, &sig_len, &r, &s);
    }

    mbedtls_mpi_free(&s);
    mbedtls_mpi_free(&r);
    mbedtls_mpi_free(&d);
    mbedtls_ecp_group_free(&grp);
    return sig_len;
}
