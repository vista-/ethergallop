#pragma once
#include "esp_eth.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Board-specific Ethernet MAC/PHY bring-up. Currently targets the
 * Waveshare ESP32-P4-ETH (RMII, IP101GRI PHY). This is deliberately
 * the ONLY file that should need rewriting when porting to a
 * different board/target (e.g. S31 + RGMII) -- everything in
 * components/ is target-agnostic.
 *
 * Performs esp_netif_init()/esp_event_loop_create_default(),
 * installs the driver, and attaches the netif glue. Does NOT call
 * esp_eth_start() -- that's connect_start()'s job.
 */
esp_eth_handle_t board_eth_init(void);

#ifdef __cplusplus
}
#endif
