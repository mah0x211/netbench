#ifndef NBP_H
#define NBP_H

#include <stdint.h>

#define NBP_MAGIC 0x4e455442u
#define NBP_HDR_LEN 16
/* The largest message, header included, and so the largest payload. */
#define NBP_MAX_MESSAGE 65536u
#define NBP_MAX_PAYLOAD (NBP_MAX_MESSAGE - NBP_HDR_LEN)

typedef struct {
    uint32_t magic;
    uint32_t len;
    uint64_t id;
} nbp_hdr_t;

enum {
    NBP_OK = 0,
    NBP_EMAGIC = -1,
    NBP_ELEN = -2
};

/** Encodes a netbench protocol header in network byte order. */
void nbp_encode_hdr(uint8_t out[NBP_HDR_LEN], uint32_t len, uint64_t id);

/** Decodes a netbench protocol header and validates its magic and payload length. */
int nbp_decode_hdr(const uint8_t in[NBP_HDR_LEN], nbp_hdr_t *h);

/** Returns the conventional payload byte for an ID and payload offset. */
uint8_t nbp_payload_byte(uint64_t id, uint32_t offset);

/** Fills bytes for the payload range [offset, offset + n). */
void nbp_fill_payload(uint8_t *buf, uint32_t n, uint64_t id, uint32_t offset);

/** Returns zero on a payload match, or the first mismatch index plus one. */
int nbp_check_payload(const uint8_t *buf, uint32_t n, uint64_t id,
                       uint32_t offset);

#endif
