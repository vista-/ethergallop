#pragma once
#include "esp_err.h"
#include "esp_eth.h"
#include "freertos/FreeRTOS.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Starts Ethernet + IPv4/IPv6 connectivity handling for an already
 * installed esp_eth_handle_t: registers link/DHCPv4-lease logging,
 * starts the driver, and launches the IPv6 RA monitor (which
 * triggers DHCPv6 automatically based on the M/O bits it observes).
 *
 * Board-specific MAC/PHY bring-up happens before this call, not
 * inside it -- see board_eth_init() in main/, kept separate so it's
 * the only thing that needs to change when porting to a different
 * target (e.g. P4 -> S31).
 */
esp_err_t connect_start(esp_eth_handle_t eth_handle);

/** Blocks until a DHCPv4 lease is obtained, or times out. */
esp_err_t connect_wait_for_ip(TickType_t timeout);

#ifdef __cplusplus
}
#endif
