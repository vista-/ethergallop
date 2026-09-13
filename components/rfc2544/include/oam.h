#pragma once
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Sends a single IEEE 802.3 Clause 57 (802.3ah "EFM OAM"/link fault
 * management, LFM) Loopback Control PDU with the Enable command,
 * addressed to the Slow Protocols multicast address. This is a
 * direct command, not the full OAM discovery handshake the spec
 * normally runs before loopback control is expected -- see the note
 * in oam.c. Many loopback-capable DUTs (especially dedicated
 * loopback testers/responders) honor it anyway; if yours doesn't, it
 * needs to be pre-configured for loopback manually, same as before
 * this feature existed.
 *
 * Fire-and-forget: Loopback Control PDUs aren't acknowledged by the
 * OAM protocol itself, so this doesn't wait for or check a reply --
 * rfc2544_probe_loopback(), called right after, is what actually
 * confirms the loopback took effect. Returns whether the frame was
 * sent, not whether the remote end acted on it.
 */
bool rfc2544_oam_trigger_remote_loopback(void);

#ifdef __cplusplus
}
#endif
