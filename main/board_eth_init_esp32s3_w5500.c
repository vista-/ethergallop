#include "driver/gpio.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_event.h"
#include "esp_eth.h"
#include "esp_eth_netif_glue.h"
#include "esp_eth_mac_w5500.h" // from the espressif/w5500 registry component
#include "esp_eth_phy_w5500.h"
#include "esp_log.h"
#include "driver/spi_master.h"
#include "board_eth_init.h"
#include "capture.h"

// GPIO assignments are selected in board_profile.h; the W5500 uses SPI2.
#define W5500_SPI_HOST      SPI2_HOST
#define W5500_PIN_MOSI      ETHERGALLOP_W5500_MOSI_GPIO
#define W5500_PIN_MISO      ETHERGALLOP_W5500_MISO_GPIO
#define W5500_PIN_SCLK      ETHERGALLOP_W5500_SCLK_GPIO
#define W5500_PIN_CS        ETHERGALLOP_W5500_CS_GPIO
#define W5500_PIN_INT       ETHERGALLOP_W5500_INT_GPIO
#define W5500_PIN_RST       ETHERGALLOP_W5500_RESET_GPIO
#define W5500_SPI_CLOCK_MHZ 33 // W5500 supports faster depending on board layout/revision; start conservative
#define W5500_POLL_PERIOD_MS 10 // only used if W5500_PIN_INT is -1 above

esp_eth_handle_t board_eth_init(void)
{
    esp_log_level_set("esp_eth", ESP_LOG_VERBOSE);
    esp_log_level_set("esp_eth.netif.netif_glue", ESP_LOG_VERBOSE);
    ESP_LOGI("BOARD_ETH", "***** %s W5500 board_eth_init *****", ETHERGALLOP_BOARD_VERSION);
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    esp_netif_config_t netif_cfg = ESP_NETIF_DEFAULT_ETH();
    esp_netif_t *eth_netif = esp_netif_new(&netif_cfg);

    spi_bus_config_t buscfg = {
        .mosi_io_num = W5500_PIN_MOSI,
        .miso_io_num = W5500_PIN_MISO,
        .sclk_io_num = W5500_PIN_SCLK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
    };
    ESP_ERROR_CHECK(spi_bus_initialize(W5500_SPI_HOST, &buscfg, SPI_DMA_CH_AUTO));

    spi_device_interface_config_t spi_devcfg = {
        .mode = 0,
        .clock_speed_hz = W5500_SPI_CLOCK_MHZ * 1000 * 1000,
        .queue_size = 20,
        .spics_io_num = W5500_PIN_CS,
    };

    eth_w5500_config_t w5500_cfg = ETH_W5500_DEFAULT_CONFIG(W5500_SPI_HOST, &spi_devcfg);
    w5500_cfg.base.int_gpio_num = W5500_PIN_INT;
    if (W5500_PIN_INT < 0) {
        w5500_cfg.base.poll_period_ms = W5500_POLL_PERIOD_MS;
    }

    eth_mac_config_t mac_cfg = ETH_MAC_DEFAULT_CONFIG();
    mac_cfg.rx_task_stack_size = 4096; // per espressif/w5500's own README, avoids stack overflow
    esp_eth_mac_t *mac = esp_eth_mac_new_w5500(&w5500_cfg, &mac_cfg);

    eth_phy_config_t phy_cfg = ETH_PHY_DEFAULT_CONFIG();
    phy_cfg.reset_gpio_num = W5500_PIN_RST;
    esp_eth_phy_t *phy = esp_eth_phy_new_w5500(&phy_cfg);

    esp_eth_config_t eth_cfg = ETH_DEFAULT_CONFIG(mac, phy);
    esp_eth_handle_t eth_handle = NULL;

    esp_err_t isr_err = gpio_install_isr_service(0);
    if (isr_err != ESP_OK && isr_err != ESP_ERR_INVALID_STATE) ESP_ERROR_CHECK(isr_err);
    ESP_ERROR_CHECK(esp_eth_driver_install(&eth_cfg, &eth_handle));

    uint8_t mac_addr[6];
    ESP_ERROR_CHECK(esp_read_mac(mac_addr, ESP_MAC_ETH));

    ESP_ERROR_CHECK(esp_eth_ioctl(eth_handle, ETH_CMD_S_MAC_ADDR, mac_addr));

    esp_eth_netif_glue_handle_t glue = esp_eth_new_netif_glue(eth_handle);

    ESP_ERROR_CHECK(esp_netif_attach(eth_netif, glue));

    // Install passive capture hooks after the netif glue and before
    // connect_start starts the Ethernet driver.
    ESP_ERROR_CHECK(capture_init(eth_handle, eth_netif, mac));
    
    return eth_handle;
}
