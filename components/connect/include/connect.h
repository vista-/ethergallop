#pragma once
#include "esp_err.h"
#include "esp_eth.h"
#include "freertos/FreeRTOS.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Link/IP state transitions other components can subscribe to,
 * instead of each one registering its own raw ESP_EVENT handlers.
 */
typedef enum {
    CONNECT_EVENT_LINK_UP,   // physical link up -- IP not necessarily present yet
    CONNECT_EVENT_LINK_DOWN, // physical link down -- any prior IP is considered invalid
    CONNECT_EVENT_GOT_IP,    // DHCPv4 lease obtained -- IP-based tests may now run
} connect_event_t;

typedef void (*connect_event_cb_t)(connect_event_t event, void *ctx);

/**
 * Registers a callback for link/IP transitions (fixed-size registry,
 * see connect.c). If the state a callback cares about is already
 * true at registration time (e.g. link is already up when a
 * late-starting component subscribes), that state is replayed to it
 * immediately so it can't miss a transition that already happened.
 */
esp_err_t connect_register_event_cb(connect_event_cb_t cb, void *ctx);

/**
 * Starts Ethernet + IPv4/IPv6 connectivity handling for an already
 * installed esp_eth_handle_t: registers link/DHCPv4-lease logging,
 * starts the driver, and launches the IPv6 RA monitor (which
 * triggers DHCPv6 automatically based on the M/O bits it observes).
 * The RA monitor itself is paused/resumed on link down/up, same as
 * any other connect_register_event_cb() subscriber.
 *
 * Board-specific MAC/PHY bring-up happens before this call, not
 * inside it -- see board_eth_init() in main/, kept separate so it's
 * the only thing that needs to change when porting to a different
 * target (e.g. P4 -> S31).
 */
esp_err_t connect_start(esp_eth_handle_t eth_handle);

/** Blocks until a DHCPv4 lease is obtained, or times out. Optional --
 *  most consumers should prefer connect_register_event_cb() instead,
 *  since that reacts to link flaps too, not just the first lease. */
esp_err_t connect_wait_for_ip(TickType_t timeout);

#ifdef __cplusplus
}
#endif