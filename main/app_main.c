#include "esp_log.h"
#include "board_eth_init.h"
#include "connect.h"
#include "lldp.h"
#include "netdiag.h"

static const char *TAG = "app_main";

void app_main(void)
{
    esp_eth_handle_t eth_handle = board_eth_init();

    ESP_ERROR_CHECK(connect_start(eth_handle));

    ESP_LOGI(TAG, "Waiting for DHCPv4 lease...");
    if (connect_wait_for_ip(pdMS_TO_TICKS(10000)) != ESP_OK) {
        ESP_LOGW(TAG, "No DHCPv4 lease after 10s -- continuing anyway");
    }

    lldp_start(eth_handle);

    netdiag_run();
}
