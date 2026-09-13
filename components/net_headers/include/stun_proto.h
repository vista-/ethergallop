#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define STUN_MSG_TYPE_BINDING_REQUEST 0x0001
#define STUN_MSG_TYPE_BINDING_SUCCESS 0x0101
#define STUN_MAGIC_COOKIE              0x2112A442u

/* RFC 5389 6: fixed 20-byte STUN message header (no attributes) */
typedef struct {
    uint16_t msg_type;     // big-endian
    uint16_t msg_length;   // big-endian, length of attributes that follow
    uint32_t magic_cookie; // big-endian, STUN_MAGIC_COOKIE
    uint8_t transaction_id[12];
} __attribute__((packed)) stun_msg_hdr_t;

#ifdef __cplusplus
}
#endif
