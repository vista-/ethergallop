#pragma once
#include <stdint.h>
#include <stdbool.h>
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
    CONNECT_EVENT_IP_LOST,   // IPv4 lease cleared while physical link remains up
    CONNECT_EVENT_GOT_IP6,   // IPv6 global address configured
    CONNECT_EVENT_IP6_LOST,  // IPv6 global address removed or link lost
    CONNECT_EVENT_IPV6_CHANGED, // IPv6 link-local address or RA/DNS details changed
} connect_event_t;

typedef void (*connect_event_cb_t)(connect_event_t event, void *ctx);

/**
 * All the DHCPv4 options this project extracts, in one place --
 * first of what's meant to become a family of these: DHCPv6,
 * ICMPv6 RA, and PTP details are all planned to get their own
 * equivalent struct alongside this one (see connect_get_dhcp_detail()
 * below), each populated from wherever that protocol's handling
 * already lives (RA/DHCPv6 in this same component; PTP in
 * ptp_probe). This is just the first one.
 *
 * Beyond the named fields (parsed by lwIP's own DHCP client into
 * its internal struct dhcp), raw_options captures literally every
 * option seen while parsing an Offer/ACK, via lwIP's
 * LWIP_HOOK_DHCP_PARSE_OPTION hook -- including vendor-specific
 * options (43, 224-254) and anything else lwIP itself has no
 * built-in use for. Deliberately NOT deduplicated against the named
 * fields above: option 3 (Router) shows up both as .gateway AND as
 * a raw_options entry, since "show me ALL of them" was the point.
 */
#define CONNECT_DHCP_MAX_OPTIONS   16 // generous headroom over what any real DHCP server sends
#define CONNECT_DHCP_MAX_OPT_VALUE 32 // per-option value bytes kept; longer values are truncated (see .len)

typedef struct {
    uint8_t code;                              // DHCP option number, RFC 2132 / RFC 3442 / vendor-specific etc.
    uint8_t len;                                // original on-wire length -- may exceed sizeof(value) if truncated
    uint8_t value[CONNECT_DHCP_MAX_OPT_VALUE];  // first `len` (capped) bytes, raw -- not interpreted/typed here
} connect_dhcp_raw_option_t;

#pragma pack(push, 1)
typedef struct {
    bool valid;             // true once a lease has been obtained; cleared on link down
    char ip[16];
    char gateway[16];
    char netmask[16];
    char dns_main[16];      // empty string if the server didn't offer one
    char dns_backup[16];    // empty string if the server didn't offer one
    uint32_t lease_time_s;  // DHCP option 51 -- see the caveat in connect.c on where this comes from
    uint32_t renew_time_s;  // T1, DHCP option 58
    uint32_t rebind_time_s; // T2, DHCP option 59
    bool capport_option_present;
    bool capport_option_captive; // present and not the unrestricted URN
    uint8_t num_raw_options;
    connect_dhcp_raw_option_t raw_options[CONNECT_DHCP_MAX_OPTIONS];
} connect_dhcp_detail_t;
#pragma pack(pop)

/** Fixed-size snapshot of IPv6 address, RA and DHCPv6 information. */
typedef struct {
    bool global_valid;
    bool link_local_valid;
    bool ra_seen;
    bool ra_router_valid;
    bool ra_managed;
    bool ra_other;
    bool dhcp6_enabled; // lwIP stateless DHCPv6 client enabled; not a reply indicator
    uint16_t ra_router_lifetime_s;
    uint8_t ra_router_scope_id; // ifindex to use with link-local RA router addresses
    char global_addr[46];
    char link_local_addr[46];
    char dns_main[46];
    char dns_backup[46];
    char ra_router[46];
} connect_ipv6_detail_t;

/**
 * Returns the most recently obtained DHCPv4 lease's details.
 *
 * ponytail: single writer (ip_event_handler), no lock -- same
 * reasoning as netdiag_get_report() and friends.
 */
const connect_dhcp_detail_t *connect_get_dhcp_detail(void);
void connect_copy_dhcp_detail(connect_dhcp_detail_t *detail);
void connect_copy_ipv6_detail(connect_ipv6_detail_t *detail);
void connect_copy_report_state(bool *link_up, bool *have_ip, connect_dhcp_detail_t *detail);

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
 * starts the driver, and launches the IPv6 RA monitor. lwIP handles
 * SLAAC and stateless DHCPv6 (O=1, M=0) from received advertisements.
 * ESP-IDF lwIP does not implement stateful DHCPv6 IA_NA (M=1).
 * The RA monitor itself is paused/resumed on link down/up, same as
 * any other connect_register_event_cb() subscriber.
 *
 * Board-specific MAC/PHY bring-up happens before this call, not
 * inside it -- see board_eth_init() in main/, kept separate so it's
 * the only thing that needs to change when porting to a different
 * target (e.g. P4 -> S31).
 *
 * Also enables automatic light sleep and takes over the power
 * policy: an ESP_PM_NO_LIGHT_SLEEP lock is held while link is up and
 * released on link down, so the device powers down when idle and
 * wakes back up on the next PHY poll or any other timer.
 *
 * ESP32-P4 only for now (CONFIG_IDF_TARGET_ESP32P4) -- compiled out
 * entirely on ESP32-S3+W5500 until the wake-on-link-detect mechanism
 * (which assumes the link-poll timer behavior of esp_eth's internal-
 * EMAC path) has been verified against real S3+W5500 hardware. No
 * power-save behavior at all on S3 until then, not a broken one.
 * Returns ESP_ERR_NO_MEM if its event group or RA task cannot be created.
 */
esp_err_t connect_start(esp_eth_handle_t eth_handle);

/** Request an asynchronous Ethernet interface transition. Returns
 * ESP_ERR_INVALID_STATE while another connectivity operation is pending.
 */
esp_err_t connect_set_link(bool enabled);

/** Clear the IPv4 lease and IPv6 SLAAC addresses, then restart acquisition.
 * Ethernet and IPv6 link-local stay up. Returns ESP_ERR_INVALID_STATE while
 * another connectivity operation is pending.
 */
esp_err_t connect_flush_addresses(void);

/** Blocks until a DHCPv4 lease is obtained, or times out. Optional --
 *  most consumers should prefer connect_register_event_cb() instead,
 *  since that reacts to link flaps too, not just the first lease. */
esp_err_t connect_wait_for_ip(TickType_t timeout);

#ifdef __cplusplus
}
#endif
