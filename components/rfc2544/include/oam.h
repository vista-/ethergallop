#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

bool rfc2544_oam_trigger_remote_loopback(void);

/*
 * Called by the Ethernet RX path for received OAMPDUs.
 *
 * Returns true if the frame was an OAM Information PDU and a
 * peer Local Information TLV was learned.
 */
bool rfc2544_oam_handle_rx(
    const uint8_t *frame,
    size_t len);

#ifdef __cplusplus
}
#endif