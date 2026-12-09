/* Key agreement and packet tags for rc_proto.h (mbedtls). Header-only so both firmwares use exactly the same code. */
#pragma once
#include <string.h>
#include "esp_random.h"
#include "mbedtls/ecdh.h"
#include "mbedtls/ecp.h"
#include "mbedtls/md.h"
#include "mbedtls/sha256.h"
#include "rc_proto.h"

static int rc_rng(void *ctx, unsigned char *out, size_t len) { esp_fill_random(out, len); return 0; }

typedef struct { mbedtls_ecp_group grp; mbedtls_mpi d; mbedtls_ecp_point Q; } rc_kx_t;

/* new key pair; pub = 32 bytes to send */
static inline bool rc_kx_start(rc_kx_t *k, uint8_t pub[32])
{
    mbedtls_ecp_group_init(&k->grp); mbedtls_mpi_init(&k->d); mbedtls_ecp_point_init(&k->Q);
    if (mbedtls_ecp_group_load(&k->grp, MBEDTLS_ECP_DP_CURVE25519)) return false;
    if (mbedtls_ecdh_gen_public(&k->grp, &k->d, &k->Q, rc_rng, NULL)) return false;
    return mbedtls_mpi_write_binary_le(&k->Q.MBEDTLS_PRIVATE(X), pub, 32) == 0;
}

/* shared key from the other side's public key */
static inline bool rc_kx_finish(rc_kx_t *k, const uint8_t peer[32], uint8_t key[RC_KEY_LEN])
{
    mbedtls_ecp_point P; mbedtls_mpi z; uint8_t s[32], h[32];
    mbedtls_ecp_point_init(&P); mbedtls_mpi_init(&z);
    bool ok = mbedtls_mpi_read_binary_le(&P.MBEDTLS_PRIVATE(X), peer, 32) == 0 && mbedtls_mpi_lset(&P.MBEDTLS_PRIVATE(Z), 1) == 0
              && mbedtls_ecdh_compute_shared(&k->grp, &z, &P, &k->d, rc_rng, NULL) == 0 && mbedtls_mpi_write_binary_le(&z, s, 32) == 0;
    if (ok) { mbedtls_sha256(s, 32, h, 0); memcpy(key, h, RC_KEY_LEN); }
    mbedtls_ecp_point_free(&P); mbedtls_mpi_free(&z);
    return ok;
}

static inline void rc_kx_free(rc_kx_t *k) { mbedtls_ecp_group_free(&k->grp); mbedtls_mpi_free(&k->d); mbedtls_ecp_point_free(&k->Q); }

/* tag over the first len bytes of a packet and both addresses */
static inline void rc_tag(const uint8_t key[RC_KEY_LEN], const void *pkt, size_t len, const uint8_t remote[6], const uint8_t ctrl[6], uint8_t tag[RC_TAG_LEN])
{
    uint8_t in[160], out[32];
    if (len > sizeof in - 12) len = sizeof in - 12;
    memcpy(in, pkt, len); memcpy(in + len, remote, 6); memcpy(in + len + 6, ctrl, 6);
    mbedtls_md_hmac(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256), key, RC_KEY_LEN, in, len + 12, out);
    memcpy(tag, out, RC_TAG_LEN);
}
