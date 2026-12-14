#include "nbp.h"

#include <stdint.h>

void
nbp_encode_hdr(uint8_t out[NBP_HDR_LEN], uint32_t len, uint64_t id)
{
    out[0] = (uint8_t)(NBP_MAGIC >> 24);
    out[1] = (uint8_t)(NBP_MAGIC >> 16);
    out[2] = (uint8_t)(NBP_MAGIC >> 8);
    out[3] = (uint8_t)NBP_MAGIC;
    out[4] = (uint8_t)(len >> 24);
    out[5] = (uint8_t)(len >> 16);
    out[6] = (uint8_t)(len >> 8);
    out[7] = (uint8_t)len;
    out[8] = (uint8_t)(id >> 56);
    out[9] = (uint8_t)(id >> 48);
    out[10] = (uint8_t)(id >> 40);
    out[11] = (uint8_t)(id >> 32);
    out[12] = (uint8_t)(id >> 24);
    out[13] = (uint8_t)(id >> 16);
    out[14] = (uint8_t)(id >> 8);
    out[15] = (uint8_t)id;
}

int
nbp_decode_hdr(const uint8_t in[NBP_HDR_LEN], nbp_hdr_t *h)
{
    h->magic = ((uint32_t)in[0] << 24) |
               ((uint32_t)in[1] << 16) |
               ((uint32_t)in[2] << 8) |
               (uint32_t)in[3];
    h->len = ((uint32_t)in[4] << 24) |
             ((uint32_t)in[5] << 16) |
             ((uint32_t)in[6] << 8) |
             (uint32_t)in[7];
    h->id = ((uint64_t)in[8] << 56) |
            ((uint64_t)in[9] << 48) |
            ((uint64_t)in[10] << 40) |
            ((uint64_t)in[11] << 32) |
            ((uint64_t)in[12] << 24) |
            ((uint64_t)in[13] << 16) |
            ((uint64_t)in[14] << 8) |
            (uint64_t)in[15];

    if (h->magic != NBP_MAGIC) {
        return NBP_EMAGIC;
    }
    if (h->len > NBP_MAX_PAYLOAD) {
        return NBP_ELEN;
    }
    return NBP_OK;
}

uint8_t
nbp_payload_byte(uint64_t id, uint32_t offset)
{
    uint64_t mixed = id * UINT64_C(0x9e3779b97f4a7c15);

    return (uint8_t)((mixed >> 56) + offset);
}

void
nbp_fill_payload(uint8_t *buf, uint32_t n, uint64_t id, uint32_t offset)
{
    uint32_t i;

    for (i = 0; i < n; i++) {
        buf[i] = nbp_payload_byte(id, offset + i);
    }
}

int
nbp_check_payload(const uint8_t *buf, uint32_t n, uint64_t id,
                   uint32_t offset)
{
    uint32_t i;

    for (i = 0; i < n; i++) {
        if (buf[i] != nbp_payload_byte(id, offset + i)) {
            return (int)(i + 1);
        }
    }
    return 0;
}
