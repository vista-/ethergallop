#include "board_eth_init.h"
#include "connect.h"
#include "lldp.h"
#include "netdiag.h"
#include "rfc2544.h"

#include "esp_heap_caps.h"
#include "esp_log.h"

#include "esp_heap_caps.h"
#include "esp_log.h"

void app_main(void)
{
    esp_eth_handle_t eth_handle = board_eth_init();

    ESP_ERROR_CHECK(connect_start(eth_handle));

    // LLDP is link-layer only -- doesn't wait for or need IP, so it
    // starts right away rather than after a lease is obtained.
    lldp_start(eth_handle);
    //rfc2544_start(eth_handle);

    // Event-driven: runs its first pass once GOT_IP fires, and again
    // on every subsequent lease after a link flap. Doesn't block.
    netdiag_start();
}