#include "nbp.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#define CHECK(condition, message)        \
    do {                                 \
        if (!(condition)) {              \
            fprintf(stderr, "FAIL: %s\n", message); \
            return 1;                    \
        }                                \
    } while (0)

static int
test_headers(void)
{
    static const uint8_t header_empty[NBP_HDR_LEN] = {
        0x4e, 0x45, 0x54, 0x42, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00
    };
    static const uint8_t header_five[NBP_HDR_LEN] = {
        0x4e, 0x45, 0x54, 0x42, 0x00, 0x00, 0x00, 0x05,
        0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08
    };
    uint8_t encoded[NBP_HDR_LEN];
    nbp_hdr_t decoded;

    nbp_encode_hdr(encoded, 0, UINT64_C(0));
    CHECK(memcmp(encoded, header_empty, sizeof(encoded)) == 0,
          "encode empty header golden vector");
    CHECK(nbp_decode_hdr(header_empty, &decoded) == NBP_OK,
          "decode empty header");
    CHECK(decoded.magic == NBP_MAGIC, "decoded empty header magic");
    CHECK(decoded.len == 0, "decoded empty header length");
    CHECK(decoded.id == UINT64_C(0), "decoded empty header request ID");

    nbp_encode_hdr(encoded, 5, UINT64_C(0x0102030405060708));
    CHECK(memcmp(encoded, header_five, sizeof(encoded)) == 0,
          "encode five-byte header golden vector");
    CHECK(nbp_decode_hdr(header_five, &decoded) == NBP_OK,
          "decode five-byte header");
    CHECK(decoded.len == 5, "decoded five-byte header length");
    CHECK(decoded.id == UINT64_C(0x0102030405060708),
          "decoded five-byte header request ID");

    return 0;
}

static int
test_decode_boundaries(void)
{
    static const uint8_t bad_magic[NBP_HDR_LEN] = {
        0x4e, 0x45, 0x54, 0x41, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00
    };
    static const uint8_t length_65521[NBP_HDR_LEN] = {
        0x4e, 0x45, 0x54, 0x42, 0x00, 0x00, 0xff, 0xf1,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00
    };
    static const uint8_t length_65520[NBP_HDR_LEN] = {
        0x4e, 0x45, 0x54, 0x42, 0x00, 0x00, 0xff, 0xf0,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00
    };
    nbp_hdr_t decoded;

    CHECK(nbp_decode_hdr(bad_magic, &decoded) == NBP_EMAGIC,
          "reject bad magic");
    CHECK(nbp_decode_hdr(length_65521, &decoded) == NBP_ELEN,
          "reject payload length 65521");
    CHECK(nbp_decode_hdr(length_65520, &decoded) == NBP_OK,
          "accept payload length 65520");
    CHECK(decoded.len == 65520u, "decode payload length 65520");

    return 0;
}

static int
test_payload(void)
{
    static const uint8_t id_one_first_four[4] = {
        0x9e, 0x9f, 0xa0, 0xa1
    };
    uint8_t payload[16];
    uint32_t i;

    for (i = 0; i < 4; i++) {
        CHECK(nbp_payload_byte(UINT64_C(1), i) == id_one_first_four[i],
              "payload byte golden vector for ID 1");
    }

    nbp_fill_payload(payload, (uint32_t)sizeof(payload),
                      UINT64_C(0x0102030405060708), 251);
    CHECK(nbp_check_payload(payload, (uint32_t)sizeof(payload),
                            UINT64_C(0x0102030405060708), 251) == 0,
          "fill and check payload with nonzero offset");

    payload[6] ^= 0x01u;
    CHECK(nbp_check_payload(payload, (uint32_t)sizeof(payload),
                            UINT64_C(0x0102030405060708), 251) == 7,
          "report first payload mismatch index plus one");

    return 0;
}

int
main(void)
{
    if (test_headers() != 0) {
        return 1;
    }
    if (test_decode_boundaries() != 0) {
        return 1;
    }
    if (test_payload() != 0) {
        return 1;
    }
    return 0;
}
