#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define RFC2544_ETHERTYPE 0x88B5 // IEEE 802 Local Experimental Ethertype 1

/* Ad-hoc test-frame header for the rfc2544 component's own raw
 * Ethernet traffic (see rfc2544_engine.c) -- not a standard, just
 * enough to correlate a reply with the trial that sent it. Left in
 * host byte order deliberately: unlike the other protocols in this
 * component, these frames never interoperate with an external
 * implementation -- this device builds them and this same device is
 * the only thing that ever parses them back, after an unmodified L2
 * loopback round trip. */
typedef struct {
    uint32_t run_id;
    uint32_t seq;
} __attribute__((packed)) rfc2544_test_frame_hdr_t;

#ifdef __cplusplus
}
#endif
