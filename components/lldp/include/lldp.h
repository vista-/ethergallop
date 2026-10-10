#pragma once
#include "esp_err.h"
#include "esp_eth.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * Starts LLDP handling on the given interface: an RX monitor that
 * logs neighbor System Name / System Description / Port Description
 * / VLANs (via L2 TAP), and a periodic (30s) TX advertisement
 * identifying this device as System Name "EtherGallop", Port
 * Description "TEST".
 *
 * Call after the interface is up (i.e. after connect_start()) --
 * this registers its own L2 TAP file descriptors against it.
 * Returns an error if setup, task creation, or event registration fails.
 */
esp_err_t lldp_start(esp_eth_handle_t eth_handle);

#ifdef __cplusplus
}
#endif
