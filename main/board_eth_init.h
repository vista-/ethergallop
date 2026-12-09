#pragma once
#include "esp_eth.h"
#include "board_profile.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Board-specific Ethernet MAC/PHY bring-up. Two implementations
 * exist -- board_eth_init_esp32p4.c (Waveshare ESP32-P4-ETH, RMII,
 * IP101GRI PHY, internal EMAC) and board_eth_init_esp32s3_w5500.c
 * (ESP32-S3 + WIZnet W5500 over SPI, MAC-Raw mode) -- selected by
 * main/CMakeLists.txt based on CONFIG_IDF_TARGET. Both export this
 * same signature, so nothing outside main/ needs to know which
 * board it's talking to.
 *
 * The W5500 path deliberately runs in MAC-Raw mode, not the chip's
 * own onboard hardware TCP/IP stack -- its raw frames still go
 * through esp_eth -> esp_netif -> lwIP exactly like the P4's
 * internal EMAC, which is what keeps every L2TAP-based component
 * (lldp, rfc2544) and raw-socket component (connect's RA/DHCPv6,
 * netdiag's PMTUD) portable across both targets unchanged.
 *
 * Performs esp_netif_init()/esp_event_loop_create_default(),
 * installs the driver, and attaches the netif glue. Does NOT call
 * esp_eth_start() -- that's connect_start()'s job.
 */
esp_eth_handle_t board_eth_init(void);

#ifdef __cplusplus
}
#endif
