/* Remote <-> receiver protocol over ESP-NOW, version 1. One copy of this file in each firmware.
 * Both sides sit on one fixed radio channel.
 *
 * Pairing (only while the receiver has its pairing window open):
 *   remote   -> broadcast: PAIR_REQ { hdr, remote public key }
 *   receiver -> remote   : PAIR_RSP { hdr, receiver public key, name, tag }
 *   Both derive key = SHA-256(X25519 shared secret)[0..15]. The key itself never goes over the air.
 * Commands:
 *   remote   -> receiver : CMD { hdr(counter), cmd, tag }      counter must be higher than the last one accepted from this remote
 *   receiver -> remote   : ACK { hdr(same counter), percent, state, result, tag }
 *   A repeated counter (the remote did not hear the ACK) is answered again but not carried out twice.
 * tag = first 8 bytes of HMAC-SHA256(key, packet up to the tag || remote MAC || receiver MAC).
 * PAIR_WAIT and QUERY belong to the full firmware (channel search, position polling); the basic code does not send them. */
#pragma once
#include <stdint.h>

#define RC_MAGIC 0x4352          /* "RC" */
#define RC_VER 1
enum { RC_PAIR_REQ = 1, RC_PAIR_RSP = 2, RC_CMD = 3, RC_ACK = 4, RC_PAIR_WAIT = 5 };
enum { RC_OPEN = 1, RC_STOP = 2, RC_CLOSE = 3, RC_QUERY = 4 };          /* QUERY: no action, answer with the state */
enum { RC_RES_OK = 0, RC_RES_REFUSED = 1 };                            /* refused: not calibrated, supply too low, ... */
#define RC_PCT_UNKNOWN 255
#define RC_NAME_LEN 24
#define RC_KEY_LEN 16
#define RC_TAG_LEN 8

typedef struct __attribute__((packed)) { uint16_t magic; uint8_t ver, type; uint32_t counter; } rc_hdr_t;
typedef struct __attribute__((packed)) { rc_hdr_t h; uint8_t pub[32]; } rc_pair_req_t;
typedef struct __attribute__((packed)) { rc_hdr_t h; uint8_t pub[32]; char name[RC_NAME_LEN]; uint8_t tag[RC_TAG_LEN]; } rc_pair_rsp_t;
typedef struct __attribute__((packed)) { rc_hdr_t h; uint8_t cmd; uint8_t tag[RC_TAG_LEN]; } rc_cmd_t;
typedef struct __attribute__((packed)) { rc_hdr_t h; uint8_t pct, moving, result; uint8_t tag[RC_TAG_LEN]; } rc_ack_t;
