#pragma once
#include "esp_err.h"
#include "esp_eth.h"
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define LLDP_NEIGHBOR_SYSTEM_NAME_MAX 63
#define LLDP_SYSTEM_NAME_MAX 31
#define LLDP_NEIGHBOR_SYSTEM_DESC_MAX 127
#define LLDP_NEIGHBOR_PORT_DESC_MAX 63
#define LLDP_VLAN_NAME_MAX 32

typedef struct {
    uint32_t link_id;
    bool valid;
    uint16_t ttl_s;
    char system_name[LLDP_NEIGHBOR_SYSTEM_NAME_MAX + 1];
    char system_description[LLDP_NEIGHBOR_SYSTEM_DESC_MAX + 1];
    char port_description[LLDP_NEIGHBOR_PORT_DESC_MAX + 1];
    bool pvid_present;
    uint16_t pvid;
    uint8_t vlan_name_len;
    uint8_t vlan_name[LLDP_VLAN_NAME_MAX];
} lldp_neighbor_t;

typedef void (*lldp_neighbor_cb_t)(void *ctx);

void lldp_copy_neighbor(lldp_neighbor_t *neighbor);
esp_err_t lldp_register_neighbor_cb(lldp_neighbor_cb_t cb, void *ctx);
void lldp_set_system_name(const char *name);

/**
 * Starts LLDP handling on the given interface: an RX monitor that
 * stores and logs neighbor System Name / System Description /
 * Port Description / PVID (via L2 TAP), with TTL expiry, and a
 * periodic (30s) TX advertisement
 * identifying this device using its configured System Name (default
 * "EtherGallop"), Port
 * Description "TEST".
 *
 * Call after the interface is up (i.e. after connect_start()) --
 * this registers its own L2 TAP file descriptors against it.
 * W5500 receive also enables promiscuous MAC mode so reserved LLDP
 * multicast frames reach L2 TAP; other destination MACs may be exposed
 * to the interface as well.
 * Returns an error if setup, task creation, or event registration fails.
 */
esp_err_t lldp_start(esp_eth_handle_t eth_handle);

#ifdef __cplusplus
}
#endif
